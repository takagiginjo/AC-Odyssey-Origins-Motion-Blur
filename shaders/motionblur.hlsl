// Vector Motion Blur for Assassin's Creed Origins / Odyssey (Direct3D 11).
//
// Runs on the finished frame, before the HUD is drawn. Each pixel is averaged
// along its own motion vector.
//
// The motion vectors are the game's own, decoded exactly as the game's TAA
// shader does it (TemporalAA_Motion, t86): the three 8-bit channels hold a
// 12-bit X and a 12-bit Y,
//     X = R << 4 | G >> 4          Y = (G & 15) << 8 | B
// each mapped to -1..1 and then curved: motion = 0.2 * sign(v) * v^4.
// The result is in UV units. The previous position is uv - motion.
//
// The sky has no valid vectors in that texture. The game's TAA shader works
// out the sky's motion from the camera instead: the point on the far plane is
// taken to world space and projected with last frame's camera. sky_motion()
// below is that code, line for line, fed with copies of the three constant
// buffers the TAA shader reads (b1 = PassParams, b2 = InstanceParams,
// b3 = TemporalAA).

cbuffer constants : register(b0)
{
    float strength;      // shutter: the part of a frame's motion that is blurred, 0 to 1
    float max_length;    // longest blur, as a fraction of the screen height
    float samples;       // 8 or 16 taps
    float frame;         // changes every frame, moves the noise
    float debug;         // 1 = show the motion vectors instead of the image
    float sky_enabled;   // 1 = blur the sky with the camera's motion
    float sky_deadzone;  // sky motion below this many pixels is camera jitter, not motion
    float sky_detect;    // 1 = the sky constants are there, so sky pixels can be found
    // Where things are in the constant buffers, in float4s. They differ between
    // the games, so the add-on reads them from the TAA shader's own layout.
    float4 layout0;      // zFrontBackValue, RevProjParams (ClipXYZToViewPos), viewToWorld, worldViewProjPrevFrame
    float4 layout1;      // MaxViewDepthParams index, rejection, CA intensity, depth available
};

cbuffer pass_params : register(b1)
{
    float4 cb2[72];
};

cbuffer instance_params : register(b2)
{
    float4 cb4[16];
};

cbuffer taa_params : register(b3)
{
    float4 cb6[8];
};

Texture2D<float4> source : register(t0);
Texture2D<float4> motion : register(t1);
Texture2D<float4> depth_tex : register(t2);
SamplerState linear_clamp : register(s0);
RWTexture2D<float4> target : register(u0);

// Returns false where the texture holds nothing (all zero bits), which is
// what a cleared pixel looks like.
bool decode_motion(int2 p, out float2 m)
{
    uint3 q = uint3(round(motion.Load(int3(p, 0)).rgb * 255.0));
    float x = float((q.r << 4) | (q.g >> 4));
    float y = float(((q.g & 15u) << 8) | q.b);
    float2 v = clamp(float2(x, y) * 0.000489 - 1.0, -1.0, 1.0);
    float2 v2 = v * v;
    m = 0.2 * sign(v) * v2 * v2;
    if (!any(q != 0u)) { m = 0; return false; }
    return true;
}

// The game's sky test and sky reprojection. Returns false for anything that
// is not sky, where the motion texture is the one to trust.
bool sky_motion(float2 uv, out float2 m)
{
    m = float2(0.0, 0.0);

    // The nearest depth in the 3x3 around the pixel, as the TAA shader takes it.
    uint dw, dh;
    depth_tex.GetDimensions(dw, dh);
    int2 dmax = int2(int(dw) - 1, int(dh) - 1);
    int2 dp = clamp(int2(uv * float2(dw, dh)), int2(0, 0), dmax);
    float nearest = depth_tex.Load(int3(dp,0)).x;
    int i_far = int(layout0.x), i_view = int(layout0.y), i_world = int(layout0.z), i_prev = int(layout0.w);
    int i_depth = int(layout1.x);
    float4 dp_ = cb6[i_depth];
    if (abs(dp_.z-dp_.w)<1e-8) return false;
    float threshold = (dp_.x - dp_.y) / (dp_.z - dp_.w);
    if (!(nearest >= threshold))
        return false;

    // Far-plane point of this pixel -> view space -> world space.
    float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, cb2[i_far].y, 1.0);
    float4 h = float4(dot(clip, cb2[i_view]), dot(clip, cb2[i_view + 1]), dot(clip, cb2[i_view + 2]),
                      dot(clip, cb2[i_view + 3]));
    if (abs(h.w) < 1.0e-6)
        return false;
    float4 view = float4(h.xyz / h.w, 1.0);
    float4 world = float4(dot(view, cb2[i_world]), dot(view, cb2[i_world + 1]), dot(view, cb2[i_world + 2]), 1.0);

    // Last frame's camera.
    float4 prev = float4(dot(world, cb4[i_prev]), dot(world, cb4[i_prev + 1]), 0.0, dot(world, cb4[i_prev + 3]));
    if (prev.w < 1.0e-6)
        return false;
    float2 prev_uv = (prev.xy / prev.w) * float2(0.5, -0.5) + 0.5;
    m = uv - prev_uv;
    return all(isfinite(m));
}
float3 disperse(float2 uv,float3 center){
    if(layout1.z<=0.0)return center;
    float2 r=uv-0.5;
    float2 o=r*dot(r,r)*(0.006*layout1.z);
    center.r=source.SampleLevel(linear_clamp,saturate(uv+o),0).r;
    center.b=source.SampleLevel(linear_clamp,saturate(uv-o),0).b;
    return center;
}
float depth_at(float2 uv,uint2 dim){
    return depth_tex.Load(int3(clamp(int2(uv*float2(dim)),int2(0,0),int2(dim)-1),0)).x;
}
// Point classification for both center and taps. Use the native threshold;
// avoid the old 3x3 erosion of sky coverage near mountain silhouettes.
bool motion_at(float2 uv,uint2 ms,uint2 ds,out float2 m,out bool sky){
    int2 p=clamp(int2(uv*float2(ms)),int2(0,0),int2(ms)-1);
    bool valid=decode_motion(p,m);sky=false;
    if(sky_detect>.5){
        float2 sm;
        if(sky_motion(uv,sm)){sky=true;m=sky_enabled>.5?sm:float2(0,0);valid=sky_enabled>.5;}
    }
    return valid&&all(isfinite(m));
}

// Interleaved gradient noise: spreads the taps so a few of them don't band.
float noise(uint2 p, float f)
{
    return frac(52.9829189 * frac(dot(float2(p) + f * 5.588238, float2(0.06711056, 0.00583715))));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint width, height;
    target.GetDimensions(width, height);
    if (id.x >= width || id.y >= height)
        return;

    // The motion vectors are at the game's render size, the image at the
    // target's size. Both cover the whole screen, so they share UVs.
    uint mw, mh;
    motion.GetDimensions(mw, mh);
    float2 uv = (float2(id.xy) + 0.5) / float2(width, height);
    uint dw=0,dh=0;
    if(layout1.w>.5)depth_tex.GetDimensions(dw,dh);
    bool hasDepth=dw>0&&dh>0;
    float2 m;bool is_sky;
    bool valid=motion_at(uv,uint2(mw,mh),uint2(dw,dh),m,is_sky);
    if(!valid)m=0;
    float4 here = source[id.xy];

    if (debug > 0.5)
    {
        // Red and green: how far the pixel moved sideways and up or down.
        // Dark blue: sky. Bright blue: nothing written there.
        target[id.xy] = float4(saturate(abs(m) * 20.0), is_sky ? 0.3 : (valid ? 0.0 : 0.6), 1.0);
        return;
    }

    float2 v = valid ? m * strength : float2(0.0, 0.0);
    float aspect = float(width) / float(height);
    float len = length(v * float2(aspect, 1.0));

    // The camera's own jitter moves the sky a fraction of a pixel even when
    // nothing moves. Ignore that much.
    if (is_sky)
    {
        float px = len * float(height);
        float keep = max(px - sky_deadzone, 0.0) / max(px, 1.0e-5);
        v *= keep;
        len *= keep;
    }

    float cap=max_length;
    float limit = len > cap ? cap / len : 1.0;
    v *= limit;
    len *= limit;

    // Less than a pixel of motion: nothing to blur.
    if (len * float(height) < 1.0)
    {
        target[id.xy] = float4(disperse(uv,here.rgb),here.a);
        return;
    }

    // Unified centered shutter, with silhouette-aware color sampling.
    float2 size=float2(width,height);
    const int n=samples>=12.0?16:8;
    float jitter=noise(id.xy,0)-0.5;
    const float reject=0.0;
    float z=hasDepth?depth_at(uv,uint2(dw,dh)):0;
    float3 sum=0;float total=0,nominal=0;
    [loop] for(int i=0;i<n;++i){
        float t=(float(i)+.5+jitter)/n-.5;
        float2 tap=uv+v*t;
        if(any(tap<0)||any(tap>1))continue;
        float shutter=lerp(1.0,.55+.45*cos(3.14159265*t),reject);
        float boundary=0;
        if(reject>0){
            float2 tv;bool tapSky;
            bool tapValid=motion_at(tap,uint2(mw,mh),uint2(dw,dh),tv,tapSky);
            if(sky_detect>.5&&tapSky!=is_sky)continue;
            if(tapValid){
                float2 a=m*size,b=tv*size;
                float mismatch=length(a-b)/max(2.0,max(length(a),length(b)));
                boundary=.85*smoothstep(.30,.95,mismatch);
            }else boundary=.8;
            if(hasDepth){
                float d=depth_at(tap,uint2(dw,dh));
                float edge=abs(d-z)/max(1e-4,max(abs(d),abs(z)));
                boundary=max(boundary,.75*smoothstep(.08,.45,edge));
            }
        }
        // Validate every bilinear footprint at a sky/land boundary, not only
        // the tap center: otherwise linear filtering can reintroduce bleeding.
        float3 color=source.SampleLevel(linear_clamp,tap,0).rgb;
        if(reject>0&&sky_detect>.5){
            float2 q=tap*size-.5;int2 b=int2(floor(q));float2 f=frac(q);
            float3 clean=0;float accepted=0;
            [unroll]for(int y=0;y<2;++y)[unroll]for(int x=0;x<2;++x){
                int2 p=clamp(b+int2(x,y),int2(0,0),int2(width,height)-1);
                float2 puv=(float2(p)+.5)/size;
                float d=depth_at(puv,uint2(dw,dh));
                float4 dp_=cb6[(int)layout1.x];
                bool ps=(d >= (dp_.x-dp_.y)/(dp_.z-dp_.w));
                float k=(x?f.x:1-f.x)*(y?f.y:1-f.y);
                if(ps==is_sky){clean+=source.Load(int3(p,0)).rgb*k;accepted+=k;}
            }
            if(accepted<1e-5)continue;
            color=clean/accepted;
        }
        float keep=1-saturate(boundary);
        float weight=shutter*lerp(1,max(.005,keep*keep),reject);
        int2 pt=clamp(int2(tap*size),int2(0,0),int2(width,height)-1);
        float3 pointColor=source.Load(int3(pt,0)).rgb;
        // At a sky boundary retain the masked bilinear result.
        if(sky_detect<.5)color=lerp(color,pointColor,reject*smoothstep(.15,.65,boundary));
        // Disperse each accepted shutter tap, never the sharp frame after accumulation.
        sum+=disperse(tap,color)*weight;total+=weight;nominal+=shutter;
    }
    float coverage=lerp(1,saturate(total/max(1e-5,nominal*.30)),reject);
    float3 center=disperse(uv,here.rgb);
    float3 color=total>1e-5?lerp(center,sum/total,coverage):center;
    target[id.xy]=float4(max(0.0,color),here.a);
}

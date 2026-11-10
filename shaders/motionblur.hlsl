// Motion blur for Assassin's Creed Origins / Odyssey (Direct3D 11).
//
// Runs on the finished frame (the game's TAA output, DLSS already delivered)
// before the HUD is drawn. Each pixel is averaged along its own motion vector.
//
// The motion vectors are the game's own, decoded exactly as the game's TAA
// shader does it (TemporalAA_Motion, t86): the three 8-bit channels hold a
// 12-bit X and a 12-bit Y,
//     X = R << 4 | G >> 4          Y = (G & 15) << 8 | B
// each mapped to -1..1 and then curved: motion = 0.2 * sign(v) * v^4.
// The result is in UV units. The previous position is uv - motion.

cbuffer constants : register(b0)
{
    float strength;   // shutter: the part of a frame's motion that is blurred, 0 to 1
    float max_length; // longest blur, as a fraction of the screen height
    float samples;    // taps along the blur
    float frame;      // changes every frame, moves the noise
    float debug;      // 1 = show the motion vectors instead of the image
    float3 padding;
};

Texture2D<float4> source : register(t0);
Texture2D<float4> motion : register(t1);
SamplerState linear_clamp : register(s0);
RWTexture2D<float4> target : register(u0);

// Returns false where the texture holds nothing (all zero bits), which is
// what a cleared pixel looks like, for example sky the game never wrote.
bool decode_motion(int2 p, out float2 m)
{
    uint3 q = uint3(round(motion.Load(int3(p, 0)).rgb * 255.0));
    float x = float((q.r << 4) | (q.g >> 4));
    float y = float(((q.g & 15u) << 8) | q.b);
    float2 v = clamp(float2(x, y) * 0.000489 - 1.0, -1.0, 1.0);
    float2 v2 = v * v;
    m = 0.2 * sign(v) * v2 * v2;
    return any(q != 0u);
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
    int2 mp = int2(min(uint2(uv * float2(mw, mh)), uint2(mw - 1, mh - 1)));

    float2 m;
    bool valid = decode_motion(mp, m);
    float4 here = source[id.xy];

    if (debug > 0.5)
    {
        // Red and green: how far the pixel moved sideways and up or down.
        // Blue: nothing written there.
        target[id.xy] = float4(saturate(abs(m) * 20.0), valid ? 0.0 : 0.6, 1.0);
        return;
    }

    float2 v = valid ? m * strength : float2(0.0, 0.0);
    float aspect = float(width) / float(height);
    float len = length(v * float2(aspect, 1.0));
    float limit = len > max_length ? max_length / len : 1.0;
    v *= limit;
    len *= limit;

    // Less than a pixel of motion: nothing to blur.
    if (len * float(height) < 1.0)
    {
        target[id.xy] = here;
        return;
    }

    int n = clamp(int(samples), 2, 32);
    float jitter = noise(id.xy, frame) - 0.5;
    float3 sum = float3(0.0, 0.0, 0.0);
    [loop]
    for (int i = 0; i < n; ++i)
    {
        // From half a blur behind to half ahead, each tap moved a little by
        // the noise inside its own slot.
        float t = (float(i) + 0.5 + jitter) / float(n) - 0.5;
        sum += source.SampleLevel(linear_clamp, uv + v * t, 0.0).rgb;
    }
    target[id.xy] = float4(sum / float(n), here.a);
}

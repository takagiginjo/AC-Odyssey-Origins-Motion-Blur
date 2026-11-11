// Motion blur for Assassin's Creed Origins / Odyssey, as a ReShade add-on that
// sits next to the DLSS mod and blurs its output before the HUD is drawn.
//
// How it works:
//   1. When the game creates a pixel shader whose compiled form names
//      "TemporalAA_Motion", that shader is one of its TAA passes. There are
//      dozens of variants, all of them are remembered.
//   2. On every draw the add-on asks Direct3D 11 which pixel shader is bound.
//      On a TAA draw it takes note of the frame the pass writes, the motion
//      vectors (t86) and depth (t87) it reads, and it copies the three
//      constant buffers the sky's motion is worked out from.
//   3. The blur runs at one of two points, "Blur point" in the overlay:
//        After TAA     right after the TAA draw, on the frame it wrote.
//        At composite  on the draw that reads that frame, on whatever texture
//                      that draw reads once the DLSS mod has had its say. This
//                      is the one that works when DLSS upscales.
//      The frame is copied, blurred along the motion vectors by a compute
//      shader, and copied back.
//
// This add-on is named so that it loads before the DLSS mod. That way it sees
// the TAA draw even when the DLSS mod takes it over. The handlers that must
// run after the DLSS mod's are registered later, once everything has loaded.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include <d3d11_1.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <motionblur.h> // generated from shaders/motionblur.hlsl: motionblur_cs

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace reshade::api;

#ifndef ACMB_GAME
#define ACMB_GAME "Origins and Odyssey"
#endif
#ifndef ACMB_DEFAULT_MODE
#define ACMB_DEFAULT_MODE 0
#endif

extern "C" __declspec(dllexport) const char *NAME = "Motion Blur (" ACMB_GAME ")";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "Camera and object motion blur, drawn on the finished frame before the HUD.";

static const char *SECTION = "MotionBlur";

//----------------------------------------------------------------------------
// Settings

struct settings
{
    std::atomic<bool> enabled{true};
    std::atomic<float> strength{0.5f}; // shutter, 0..1
    std::atomic<float> scale{0.4f};    // overall scale, these games' vectors are longer than Valhalla's
    std::atomic<float> limit{0.04f};   // longest blur, fraction of the screen height
    std::atomic<int> samples{16};
    std::atomic<bool> sky{true};       // blur the sky too
    std::atomic<int> mode{ACMB_DEFAULT_MODE}; // 0 = after TAA, 1 = at composite
    std::atomic<bool> debug{false};    // show the decoded motion vectors
};
static settings g_settings;

static void load_settings()
{
    int enabled = 1, strength = 50, scale = 40, limit = 4, samples = 16, sky = 1, mode = ACMB_DEFAULT_MODE, debug = 0;
    reshade::get_config_value(nullptr, SECTION, "Enabled", enabled);
    reshade::get_config_value(nullptr, SECTION, "MotionBlur", strength);
    reshade::get_config_value(nullptr, SECTION, "MotionScale", scale);
    reshade::get_config_value(nullptr, SECTION, "MotionBlurLimit", limit);
    reshade::get_config_value(nullptr, SECTION, "Samples", samples);
    reshade::get_config_value(nullptr, SECTION, "SkyBlur", sky);
    reshade::get_config_value(nullptr, SECTION, "Mode", mode);
    reshade::get_config_value(nullptr, SECTION, "Debug", debug);
    g_settings.enabled = enabled != 0;
    g_settings.strength = float(std::clamp(strength, 0, 100)) / 100.0f;
    g_settings.scale = float(std::clamp(scale, 10, 100)) / 100.0f;
    g_settings.limit = float(std::clamp(limit, 1, 15)) / 100.0f;
    g_settings.samples = std::clamp(samples, 4, 32);
    g_settings.sky = sky != 0;
    g_settings.mode = std::clamp(mode, 0, 1);
    g_settings.debug = debug != 0;
}

//----------------------------------------------------------------------------
// Log, next to the add-on. Small on purpose: it records what was found and the
// first few times each thing happened.

static FILE *g_log = nullptr;
static std::mutex g_log_mutex;
static int g_log_lines = 0;

static void mb_log(const char *fmt, ...)
{
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (!g_log || g_log_lines >= 400)
        return;
    ++g_log_lines;
    char text[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    fprintf(g_log, "%s\n", text);
    fflush(g_log);
}

static void open_log(HMODULE module)
{
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return;
    std::wstring p(path, n);
    const size_t dot = p.find_last_of(L'.');
    if (dot != std::wstring::npos)
        p.resize(dot);
    p += L".log";
    g_log = _wfopen(p.c_str(), L"w");
}

//----------------------------------------------------------------------------
// The TAA pixel shaders, found when the game creates them. The game has dozens
// of variants, one per quality setting and feature mix, so the set has no
// fixed size.

// Where a TAA shader keeps what the blur needs. The games differ (Origins'
// PassParams buffer is smaller than Odyssey's and everything sits at other
// slots), so it is read from the shader's own reflection data, by name.
struct taa_layout
{
    UINT motion_slot = 86, depth_slot = 87;
    UINT pass_slot = 2, inst_slot = 4, taa_slot = 6;       // constant buffer slots
    UINT pass_bytes = 72 * 16, inst_bytes = 16 * 16, taa_bytes = 8 * 16;
    UINT far_vec = 53, view_vec = 68, world_vec = 5, prev_vec = 12, depth_vec = 7; // in float4s
    bool sky = true;      // all of the sky's constants were found
    bool reflected = false;
};

static std::unordered_map<void *, taa_layout> g_taa_ps;
static std::shared_mutex g_taa_mutex;
static unsigned g_taa_found = 0;

static bool lookup_taa_ps(void *ps, taa_layout *out)
{
    std::shared_lock<std::shared_mutex> lock(g_taa_mutex);
    auto it = g_taa_ps.find(ps);
    if (it == g_taa_ps.end())
        return false;
    if (out)
        *out = it->second;
    return true;
}

static void add_taa_ps(void *ps, const taa_layout &layout)
{
    std::unique_lock<std::shared_mutex> lock(g_taa_mutex);
    g_taa_ps[ps] = layout;
    ++g_taa_found;
}

static void remove_taa_ps(void *ps)
{
    std::unique_lock<std::shared_mutex> lock(g_taa_mutex);
    g_taa_ps.erase(ps);
}

// Reads the layout out of the compiled shader. Anything not found keeps the
// Odyssey defaults and says so.
static taa_layout reflect_layout(const void *code, size_t size)
{
    taa_layout l;
    ComPtr<ID3D11ShaderReflection> refl;
    if (FAILED(D3DReflect(code, size, __uuidof(ID3D11ShaderReflection), reinterpret_cast<void **>(refl.GetAddressOf()))) ||
        !refl)
        return l;
    l.reflected = true;

    auto bind = [&](const char *name, UINT *slot) {
        D3D11_SHADER_INPUT_BIND_DESC d = {};
        if (SUCCEEDED(refl->GetResourceBindingDescByName(name, &d)))
        {
            *slot = d.BindPoint;
            return true;
        }
        return false;
    };
    bind("TemporalAA_Motion", &l.motion_slot);
    bind("TemporalAA_Depth", &l.depth_slot);

    bool ok = true;
    auto buffer = [&](const char *name, UINT *slot, UINT *bytes) -> ID3D11ShaderReflectionConstantBuffer * {
        if (!bind(name, slot))
        {
            ok = false;
            return nullptr;
        }
        ID3D11ShaderReflectionConstantBuffer *cb = refl->GetConstantBufferByName(name);
        D3D11_SHADER_BUFFER_DESC bd = {};
        if (!cb || FAILED(cb->GetDesc(&bd)))
        {
            ok = false;
            return nullptr;
        }
        *bytes = bd.Size;
        return cb;
    };
    auto variable = [&](ID3D11ShaderReflectionConstantBuffer *cb, const char *name, UINT *vec) {
        if (!cb)
        {
            ok = false;
            return;
        }
        ID3D11ShaderReflectionVariable *v = cb->GetVariableByName(name);
        D3D11_SHADER_VARIABLE_DESC vd = {};
        if (!v || FAILED(v->GetDesc(&vd)) || !vd.Name)
        {
            ok = false;
            return;
        }
        *vec = vd.StartOffset / 16;
    };

    ID3D11ShaderReflectionConstantBuffer *pass = buffer("PassParams_cbuffer", &l.pass_slot, &l.pass_bytes);
    ID3D11ShaderReflectionConstantBuffer *inst = buffer("InstanceParams_cbuffer", &l.inst_slot, &l.inst_bytes);
    ID3D11ShaderReflectionConstantBuffer *taa = buffer("TemporalAA_cbuffer", &l.taa_slot, &l.taa_bytes);
    variable(pass, "zFrontBackValue", &l.far_vec);
    variable(pass, "RevProjParams", &l.view_vec);
    variable(pass, "viewToWorld", &l.world_vec);
    variable(inst, "worldViewProjPrevFrame", &l.prev_vec);
    variable(taa, "MaxViewDepthParams", &l.depth_vec);
    l.sky = ok;
    return l;
}

static bool contains(const void *data, size_t size, const char *needle)
{
    const size_t n = strlen(needle);
    if (size < n)
        return false;
    const char *p = static_cast<const char *>(data);
    return std::search(p, p + size, needle, needle + n) != p + size;
}

static void on_init_pipeline(device *dev, pipeline_layout, uint32_t count, const pipeline_subobject *subobjects,
                             pipeline pipe)
{
    if (dev->get_api() != device_api::d3d11 || pipe.handle == 0)
        return;
    for (uint32_t i = 0; i < count; ++i)
    {
        if (subobjects[i].type != pipeline_subobject_type::pixel_shader || subobjects[i].count == 0)
            continue;
        const shader_desc *desc = static_cast<const shader_desc *>(subobjects[i].data);
        if (!desc || !desc->code || desc->code_size == 0)
            continue;
        if (!contains(desc->code, desc->code_size, "TemporalAA_Motion"))
            continue;
        const taa_layout layout = reflect_layout(desc->code, desc->code_size);
        static taa_layout last_logged;
        static bool any_logged = false;
        const bool same = any_logged && last_logged.motion_slot == layout.motion_slot &&
                          last_logged.depth_slot == layout.depth_slot && last_logged.pass_slot == layout.pass_slot &&
                          last_logged.inst_slot == layout.inst_slot && last_logged.taa_slot == layout.taa_slot &&
                          last_logged.pass_bytes == layout.pass_bytes && last_logged.far_vec == layout.far_vec &&
                          last_logged.view_vec == layout.view_vec && last_logged.world_vec == layout.world_vec &&
                          last_logged.prev_vec == layout.prev_vec && last_logged.depth_vec == layout.depth_vec &&
                          last_logged.sky == layout.sky;
        if (!same)
        {
            any_logged = true;
            last_logged = layout;
            mb_log("TAA pixel shader %p: reflection %s; motion t%u depth t%u; PassParams b%u (%u bytes), "
                   "InstanceParams b%u (%u bytes), TemporalAA b%u (%u bytes); sky constants %s "
                   "(far %u, clip-to-view %u, view-to-world %u, previous matrix %u, depth params %u)",
                   reinterpret_cast<void *>(pipe.handle), layout.reflected ? "ok" : "failed", layout.motion_slot,
                   layout.depth_slot, layout.pass_slot, layout.pass_bytes, layout.inst_slot, layout.inst_bytes,
                   layout.taa_slot, layout.taa_bytes, layout.sky ? "found" : "NOT found", layout.far_vec,
                   layout.view_vec, layout.world_vec, layout.prev_vec, layout.depth_vec);
        }
        add_taa_ps(reinterpret_cast<void *>(pipe.handle), layout);
    }
}

static void on_destroy_pipeline(device *, pipeline pipe)
{
    remove_taa_ps(reinterpret_cast<void *>(pipe.handle));
}

//----------------------------------------------------------------------------
// Direct3D 11 objects

static std::mutex g_state_mutex; // the add-on's own state; draws can come from several threads

static ComPtr<ID3D11Device> g_dev;
static ComPtr<ID3D11ComputeShader> g_cs;
static ComPtr<ID3D11Buffer> g_cb;
static ComPtr<ID3D11SamplerState> g_sampler;
static ComPtr<ID3D11Texture2D> g_src, g_dst;
static ComPtr<ID3D11ShaderResourceView> g_src_srv;
static ComPtr<ID3D11UnorderedAccessView> g_dst_uav;
static UINT g_width = 0, g_height = 0;
static DXGI_FORMAT g_tex_format = DXGI_FORMAT_UNKNOWN, g_view_format = DXGI_FORMAT_UNKNOWN;
static bool g_unsupported = false;

// Copies of the constant buffers the TAA shader reads (PassParams,
// InstanceParams, TemporalAA), made at the TAA draw. The sky's motion is worked
// out from them. The copies are always as big as the blur shader declares them;
// a game with smaller buffers fills the start of them.
static const UINT COPY_BYTES[3] = {72 * 16, 16 * 16, 8 * 16};
static ComPtr<ID3D11Buffer> g_ccopy[3];
static bool g_sky_ok = false;
static taa_layout g_layout; // the layout of the TAA shader last captured

// What the TAA draw gave us.
static ComPtr<ID3D11Texture2D> g_target;
static ComPtr<ID3D11ShaderResourceView> g_motion, g_depth;
static DXGI_FORMAT g_target_view_format = DXGI_FORMAT_UNKNOWN;
static bool g_pending = false;
static ID3D11DeviceContext *g_pending_ctx = nullptr; // the context the TAA draw was on, immediate or deferred

// "At composite" mode.
static std::vector<void *> g_taa_targets;                   // the frames the TAA passes have written
static std::unordered_map<void *, UINT> g_composite_slot;   // composite pixel shader -> slot it reads the frame at
static bool g_composite_armed = false;
static ID3D11DeviceContext *g_composite_ctx = nullptr;
static UINT g_composite_cur_slot = 0;
static unsigned g_composite_done_frame = 0;
static unsigned g_rejected_logged = 0;

struct statistics
{
    unsigned draws_immediate = 0, draws_deferred = 0, taa_draws = 0, blurs = 0, composite_blurs = 0;
    unsigned no_render_target = 0, no_motion = 0, not_2d = 0, t86_logged = 0, composite_logged = 0;
};
static statistics g_stats;

static unsigned g_frame = 0;
static unsigned g_display_w = 0, g_display_h = 0; // the swap chain, from the overlay runtime
static int g_probe_left = 0, g_probe_runs = 0;

static DXGI_FORMAT strip_srgb(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
    default: return f;
    }
}

// A typed format for a view of a texture the game may have made typeless.
static DXGI_FORMAT typed_format(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return strip_srgb(f);
    }
}

static void release_resources()
{
    g_pending = false;
    g_pending_ctx = nullptr;
    g_composite_armed = false;
    g_composite_ctx = nullptr;
    g_taa_targets.clear();
    g_target.Reset();
    g_motion.Reset();
    g_depth.Reset();
    for (ComPtr<ID3D11Buffer> &b : g_ccopy)
        b.Reset();
    g_sky_ok = false;
    g_src_srv.Reset();
    g_dst_uav.Reset();
    g_src.Reset();
    g_dst.Reset();
    g_cs.Reset();
    g_cb.Reset();
    g_sampler.Reset();
    g_dev.Reset();
    g_width = g_height = 0;
    g_tex_format = g_view_format = DXGI_FORMAT_UNKNOWN;
    g_unsupported = false;
}

static bool ensure_copies(ID3D11Device *dev)
{
    if (g_dev.Get() != dev)
    {
        // Only a change of device drops what was captured; the first call just
        // notes the device.
        if (g_dev)
            release_resources();
        g_dev = dev;
    }
    for (int i = 0; i < 3; ++i)
    {
        if (g_ccopy[i])
            continue;
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = COPY_BYTES[i];
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, g_ccopy[i].GetAddressOf())))
        {
            mb_log("could not create a constant buffer copy");
            return false;
        }
    }
    return true;
}

static bool ensure_resources(ID3D11Device *dev, const D3D11_TEXTURE2D_DESC &desc, DXGI_FORMAT view_format)
{
    if (g_unsupported)
        return false;

    if (g_dev.Get() != dev)
    {
        // Only a change of device drops what was captured; the first call just
        // notes the device.
        if (g_dev)
            release_resources();
        g_dev = dev;
    }

    if (!g_cs)
    {
        if (FAILED(dev->CreateComputeShader(motionblur_cs, sizeof(motionblur_cs), nullptr, g_cs.GetAddressOf())))
        {
            mb_log("could not create the compute shader");
            g_unsupported = true;
            return false;
        }
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = 64;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, g_cb.GetAddressOf())) ||
            FAILED(dev->CreateSamplerState(&sd, g_sampler.GetAddressOf())))
        {
            mb_log("could not create the constant buffer or sampler");
            g_unsupported = true;
            return false;
        }
    }

    if (g_src && g_width == desc.Width && g_height == desc.Height && g_tex_format == desc.Format &&
        g_view_format == view_format)
        return true;

    g_src_srv.Reset();
    g_dst_uav.Reset();
    g_src.Reset();
    g_dst.Reset();

    if (desc.ArraySize != 1 || desc.MipLevels != 1 || desc.SampleDesc.Count != 1)
    {
        mb_log("the frame texture is an array, has mips or is multisampled (%u/%u/%u), not supported", desc.ArraySize,
               desc.MipLevels, desc.SampleDesc.Count);
        g_unsupported = true;
        return false;
    }

    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fs2 = {};
    fs2.InFormat = view_format;
    if (FAILED(dev->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &fs2, sizeof(fs2))) ||
        !(fs2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE))
    {
        mb_log("format %u cannot be written by a compute shader on this GPU", unsigned(view_format));
        g_unsupported = true;
        return false;
    }

    D3D11_TEXTURE2D_DESC td = desc;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.CPUAccessFlags = 0;
    td.MiscFlags = 0;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_TEXTURE2D_DESC ud = td;
    ud.BindFlags = D3D11_BIND_UNORDERED_ACCESS;

    D3D11_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = view_format;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = view_format;
    uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;

    if (FAILED(dev->CreateTexture2D(&td, nullptr, g_src.GetAddressOf())) ||
        FAILED(dev->CreateTexture2D(&ud, nullptr, g_dst.GetAddressOf())) ||
        FAILED(dev->CreateShaderResourceView(g_src.Get(), &srv, g_src_srv.GetAddressOf())) ||
        FAILED(dev->CreateUnorderedAccessView(g_dst.Get(), &uav, g_dst_uav.GetAddressOf())))
    {
        mb_log("could not create the working textures (%ux%u, format %u)", desc.Width, desc.Height,
               unsigned(desc.Format));
        g_src_srv.Reset();
        g_dst_uav.Reset();
        g_src.Reset();
        g_dst.Reset();
        g_unsupported = true;
        return false;
    }

    g_width = desc.Width;
    g_height = desc.Height;
    g_tex_format = desc.Format;
    g_view_format = view_format;
    mb_log("working textures ready: %ux%u, texture format %u, view format %u", g_width, g_height,
           unsigned(g_tex_format), unsigned(g_view_format));
    return true;
}

//----------------------------------------------------------------------------
// The TAA draw: note what it wrote and what it read.

// Copies the constant buffers the sky's motion is worked out from. The copies
// are recorded in the command stream at the TAA draw, so they hold what the
// game had there at that moment.
static void capture_constants(ID3D11DeviceContext *ctx, const taa_layout &layout)
{
    if (!layout.sky)
    {
        if (g_stats.taa_draws <= 3)
            mb_log("this TAA shader's layout is missing something the sky needs, the sky stays sharp");
        g_sky_ok = false;
        return;
    }
    ComPtr<ID3D11Device> dev;
    ctx->GetDevice(dev.GetAddressOf());
    if (!ensure_copies(dev.Get()))
    {
        g_sky_ok = false;
        return;
    }
    ComPtr<ID3D11DeviceContext1> ctx1;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(ctx1.GetAddressOf()))))
    {
        if (g_sky_ok || g_stats.taa_draws == 1)
            mb_log("no ID3D11DeviceContext1, the sky cannot be blurred");
        g_sky_ok = false;
        return;
    }

    // The first draw: say what is bound in every constant buffer slot.
    if (g_stats.taa_draws == 1)
    {
        for (UINT slot = 0; slot < 14; ++slot)
        {
            ComPtr<ID3D11Buffer> b;
            UINT first = 0, num = 0;
            ctx1->PSGetConstantBuffers1(slot, 1, b.GetAddressOf(), &first, &num);
            D3D11_BUFFER_DESC d = {};
            if (b)
                b->GetDesc(&d);
            mb_log("  TAA draw, constant buffer slot %u: %s, buffer %u bytes, first %u, count %u", slot,
                   b ? "bound" : "empty", d.ByteWidth, first, num);
        }
    }

    const UINT slots[3] = {layout.pass_slot, layout.inst_slot, layout.taa_slot};
    const UINT sizes[3] = {std::min(layout.pass_bytes, COPY_BYTES[0]), std::min(layout.inst_bytes, COPY_BYTES[1]),
                           std::min(layout.taa_bytes, COPY_BYTES[2])};
    bool ok = true;
    for (int i = 0; i < 3 && ok; ++i)
    {
        ComPtr<ID3D11Buffer> buf;
        UINT first = 0, num = 0;
        ctx1->PSGetConstantBuffers1(slots[i], 1, buf.GetAddressOf(), &first, &num);
        if (!buf)
        {
            ok = false;
            break;
        }
        D3D11_BUFFER_DESC bd = {};
        buf->GetDesc(&bd);
        const UINT offset = first * 16;
        if (offset + sizes[i] > bd.ByteWidth)
        {
            ok = false;
            break;
        }
        D3D11_BOX box = {offset, 0, 0, offset + sizes[i], 1, 1};
        ctx->CopySubresourceRegion(g_ccopy[i].Get(), 0, 0, 0, 0, buf.Get(), 0, &box);
    }
    if (ok != g_sky_ok && g_stats.taa_draws <= 3)
        mb_log("constant buffers for the sky: %s", ok ? "copied" : "not available (the sky stays sharp)");
    g_sky_ok = ok;
}

static void capture(ID3D11DeviceContext *ctx, const taa_layout &layout)
{
    ComPtr<ID3D11RenderTargetView> rtv;
    ctx->OMGetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    if (!rtv)
    {
        ++g_stats.no_render_target;
        return;
    }
    ComPtr<ID3D11Resource> res;
    rtv->GetResource(res.GetAddressOf());
    ComPtr<ID3D11Texture2D> tex;
    if (!res || FAILED(res.As(&tex)))
    {
        ++g_stats.not_2d;
        return;
    }

    ComPtr<ID3D11ShaderResourceView> motion;
    ctx->PSGetShaderResources(layout.motion_slot, 1, motion.GetAddressOf());
    if (!motion)
    {
        ++g_stats.no_motion;
        return;
    }
    ComPtr<ID3D11ShaderResourceView> depth;
    ctx->PSGetShaderResources(layout.depth_slot, 1, depth.GetAddressOf());

    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rtv->GetDesc(&rd);
    D3D11_TEXTURE2D_DESC td = {};
    tex->GetDesc(&td);

    g_target = tex;
    g_motion = motion;
    g_depth = depth;
    g_target_view_format = typed_format(rd.Format != DXGI_FORMAT_UNKNOWN ? rd.Format : td.Format);
    ++g_stats.taa_draws;

    void *raw = tex.Get();
    if (std::find(g_taa_targets.begin(), g_taa_targets.end(), raw) == g_taa_targets.end() && g_taa_targets.size() < 8)
        g_taa_targets.push_back(raw);

    g_layout = layout;
    if (g_settings.sky)
        capture_constants(ctx, layout);
    else
        g_sky_ok = false;

    if (g_settings.mode == 0)
    {
        g_pending = true;
        g_pending_ctx = ctx;
    }

    if (g_stats.taa_draws <= 3)
    {
        ComPtr<ID3D11Resource> mres;
        motion->GetResource(mres.GetAddressOf());
        ComPtr<ID3D11Texture2D> mtex;
        D3D11_TEXTURE2D_DESC md = {};
        if (mres && SUCCEEDED(mres.As(&mtex)))
            mtex->GetDesc(&md);
        mb_log("TAA draw #%u (%s context): frame %ux%u format %u (view %u), motion %ux%u format %u, depth %s",
               g_stats.taa_draws, ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "immediate" : "deferred",
               td.Width, td.Height, unsigned(td.Format), unsigned(g_target_view_format), md.Width, md.Height,
               unsigned(md.Format), depth ? "bound" : "missing");
        if (g_probe_runs < 3)
        {
            ++g_probe_runs;
            g_probe_left = 4;
        }
    }
}

// Log what the next few draws after the TAA draw do: which shader, which
// target, and whether they read the frame. Only the first few times.
static void probe(ID3D11DeviceContext *ctx)
{
    --g_probe_left;
    ComPtr<ID3D11PixelShader> ps;
    ctx->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
    ComPtr<ID3D11RenderTargetView> rtv;
    ctx->OMGetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    bool writes_frame = false;
    if (rtv)
    {
        ComPtr<ID3D11Resource> r;
        rtv->GetResource(r.GetAddressOf());
        ComPtr<ID3D11Texture2D> t;
        if (r && SUCCEEDED(r.As(&t)))
            writes_frame = t.Get() == g_target.Get();
    }
    char slots[256] = "";
    ID3D11ShaderResourceView *srvs[128] = {};
    ctx->PSGetShaderResources(0, 128, srvs);
    for (UINT i = 0; i < 128; ++i)
    {
        if (!srvs[i])
            continue;
        ComPtr<ID3D11Resource> r;
        srvs[i]->GetResource(r.GetAddressOf());
        ComPtr<ID3D11Texture2D> t;
        if (r && SUCCEEDED(r.As(&t)) && t.Get() == g_target.Get())
        {
            char one[16];
            snprintf(one, sizeof(one), " t%u", i);
            strncat(slots, one, sizeof(slots) - strlen(slots) - 1);
        }
        srvs[i]->Release();
    }
    mb_log("  draw after TAA: pixel shader %p, writes the frame: %d, reads the frame at:%s",
           static_cast<void *>(ps.Get()), writes_frame, slots[0] ? slots : " (nowhere)");
}

// Logs the first few draws that have something bound at t86, whatever shader
// they use. If the TAA draws never match a known shader, this shows what the
// real one looks like.
static void probe_t86(ID3D11DeviceContext *ctx, bool known_taa)
{
    if (g_stats.t86_logged >= 12)
        return;
    ComPtr<ID3D11ShaderResourceView> srv;
    ctx->PSGetShaderResources(86, 1, srv.GetAddressOf());
    if (!srv)
        return;
    ++g_stats.t86_logged;
    ComPtr<ID3D11PixelShader> ps;
    ctx->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
    mb_log("draw with t86 bound (%s context): pixel shader %p, known TAA shader: %d",
           ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "immediate" : "deferred", static_cast<void *>(ps.Get()),
           known_taa);
}

//----------------------------------------------------------------------------
// The blur

static void blur_texture(ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, DXGI_FORMAT view_format)
{
    if (!tex || !g_motion)
        return;
    const bool debug = g_settings.debug;
    const float strength = g_settings.strength * g_settings.scale;
    if (strength <= 0.0f && !debug)
        return;

    ComPtr<ID3D11Device> dev;
    ctx->GetDevice(dev.GetAddressOf());
    D3D11_TEXTURE2D_DESC desc = {};
    tex->GetDesc(&desc);
    if (!ensure_resources(dev.Get(), desc, view_format) || !g_cs)
        return;
    // ensure_resources can drop everything when the device changes.
    if (!g_motion)
        return;

    const bool sky = g_settings.sky && g_sky_ok && g_depth && g_ccopy[0] && g_ccopy[1] && g_ccopy[2];

    // Constants first, so that nothing is saved before a failure could leave.
    const float constants[16] = {strength,
                                 g_settings.limit.load(),
                                 float(g_settings.samples.load()),
                                 float(g_frame % 64),
                                 debug ? 1.0f : 0.0f,
                                 sky ? 1.0f : 0.0f,
                                 1.5f,
                                 0.0f,
                                 float(g_layout.far_vec),
                                 float(g_layout.view_vec),
                                 float(g_layout.world_vec),
                                 float(g_layout.prev_vec),
                                 float(g_layout.depth_vec),
                                 0.0f,
                                 0.0f,
                                 0.0f};
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(ctx->Map(g_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    {
        if (g_stats.blurs == 0)
            mb_log("could not update the constant buffer");
        return;
    }
    memcpy(mapped.pData, constants, sizeof(constants));
    ctx->Unmap(g_cb.Get(), 0);

    // Save what the compute stage has bound; the game's own state must come
    // back untouched.
    ComPtr<ID3D11ComputeShader> old_cs;
    ctx->CSGetShader(old_cs.GetAddressOf(), nullptr, nullptr);
    ID3D11ShaderResourceView *old_srv[3] = {};
    ctx->CSGetShaderResources(0, 3, old_srv);
    ID3D11UnorderedAccessView *old_uav = nullptr;
    ctx->CSGetUnorderedAccessViews(0, 1, &old_uav);
    ID3D11Buffer *old_cb[4] = {};
    ctx->CSGetConstantBuffers(0, 4, old_cb);
    ID3D11SamplerState *old_smp = nullptr;
    ctx->CSGetSamplers(0, 1, &old_smp);

    ctx->CopyResource(g_src.Get(), tex);

    ID3D11ShaderResourceView *srvs[3] = {g_src_srv.Get(), g_motion.Get(), sky ? g_depth.Get() : nullptr};
    ID3D11UnorderedAccessView *uav = g_dst_uav.Get();
    ID3D11Buffer *cbs[4] = {g_cb.Get(), sky ? g_ccopy[0].Get() : nullptr, sky ? g_ccopy[1].Get() : nullptr,
                            sky ? g_ccopy[2].Get() : nullptr};
    ID3D11SamplerState *smp = g_sampler.Get();
    const UINT keep = 0xFFFFFFFF;
    ctx->CSSetShader(g_cs.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 3, srvs);
    ctx->CSSetUnorderedAccessViews(0, 1, &uav, &keep);
    ctx->CSSetConstantBuffers(0, 4, cbs);
    ctx->CSSetSamplers(0, 1, &smp);
    ctx->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);

    ctx->CSSetShader(old_cs.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 3, old_srv);
    ctx->CSSetUnorderedAccessViews(0, 1, &old_uav, &keep);
    ctx->CSSetConstantBuffers(0, 4, old_cb);
    ctx->CSSetSamplers(0, 1, &old_smp);
    for (ID3D11ShaderResourceView *s : old_srv)
        if (s)
            s->Release();
    if (old_uav)
        old_uav->Release();
    for (ID3D11Buffer *b : old_cb)
        if (b)
            b->Release();
    if (old_smp)
        old_smp->Release();

    ctx->CopyResource(tex, g_dst.Get());

    if (++g_stats.blurs == 1)
        mb_log("first blur ran (shutter %d%%, limit %d%%, sky %s)", int(std::lround(strength * 100.0f)),
               int(std::lround(g_settings.limit * 100.0f)), sky ? "on" : "off");
}

//----------------------------------------------------------------------------
// "At composite": find the draw that reads the TAA frame.

// Early handler, before the DLSS mod's. Learns which pixel shaders read the
// frame the TAA pass wrote and arms the blur for the late handler.
static void find_composite(ID3D11DeviceContext *ctx, ID3D11PixelShader *ps)
{
    if (g_taa_targets.empty() || g_composite_done_frame == g_frame)
        return;

    auto known = g_composite_slot.find(ps);
    if (known != g_composite_slot.end())
    {
        g_composite_armed = true;
        g_composite_ctx = ctx;
        g_composite_cur_slot = known->second;
        return;
    }

    // Learning: only for a while, only a few shaders.
    if (g_frame < 90 || g_frame > 2400 || g_composite_slot.size() >= 8 || g_rejected_logged >= 10)
        return;

    ID3D11ShaderResourceView *srvs[128] = {};
    ctx->PSGetShaderResources(0, 128, srvs);
    int found_slot = -1;
    for (UINT i = 0; i < 128; ++i)
    {
        if (!srvs[i])
            continue;
        if (found_slot < 0)
        {
            ComPtr<ID3D11Resource> r;
            srvs[i]->GetResource(r.GetAddressOf());
            if (std::find(g_taa_targets.begin(), g_taa_targets.end(), static_cast<void *>(r.Get())) !=
                g_taa_targets.end())
                found_slot = int(i);
        }
        srvs[i]->Release();
    }
    if (found_slot < 0)
        return;

    ComPtr<ID3D11RenderTargetView> rtv;
    ctx->OMGetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    unsigned w = 0, h = 0, f = 0;
    bool writes_taa_frame = false;
    if (rtv)
    {
        ComPtr<ID3D11Resource> r;
        rtv->GetResource(r.GetAddressOf());
        ComPtr<ID3D11Texture2D> t;
        if (r && SUCCEEDED(r.As(&t)))
        {
            D3D11_TEXTURE2D_DESC d = {};
            t->GetDesc(&d);
            w = d.Width;
            h = d.Height;
            f = unsigned(d.Format);
            writes_taa_frame = std::find(g_taa_targets.begin(), g_taa_targets.end(), static_cast<void *>(t.Get())) !=
                               g_taa_targets.end();
        }
    }

    // The composite is the pass that turns the TAA frame into a picture of the
    // size of the screen. When the game renders below the screen's size that is
    // the pass that writes a screen-sized target. At full size there is no
    // size to go by, so it has to write a plain 8-bit picture. Passes that
    // write HDR targets, or the TAA frame itself, are other things (history,
    // bloom, depth of field).
    const bool ldr = f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                     f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                     f == DXGI_FORMAT_R10G10B10A2_UNORM;
    D3D11_TEXTURE2D_DESC taa = {};
    if (g_target)
        g_target->GetDesc(&taa);
    const bool upscaling = g_display_w != 0 && taa.Width != 0 && taa.Width < g_display_w;
    const bool accept = !writes_taa_frame && w != 0 && (upscaling ? w == g_display_w : (w == taa.Width && ldr));

    if (!accept)
    {
        ++g_rejected_logged;
        mb_log("not the composite: pixel shader %p reads the TAA frame at t%d, writes %ux%u format %u (screen %ux%u)",
               static_cast<void *>(ps), found_slot, w, h, f, g_display_w, g_display_h);
        return;
    }

    g_composite_slot[ps] = UINT(found_slot);
    mb_log("composite candidate: pixel shader %p reads the TAA frame at t%d, writes %ux%u format %u", static_cast<void *>(ps),
           found_slot, w, h, f);
    g_composite_armed = true;
    g_composite_ctx = ctx;
    g_composite_cur_slot = UINT(found_slot);
}

//----------------------------------------------------------------------------
// Events

static bool d3d11_context(command_list *cmd, ID3D11DeviceContext **out)
{
    if (cmd->get_device()->get_api() != device_api::d3d11)
        return false;
    *out = reinterpret_cast<ID3D11DeviceContext *>(cmd->get_native());
    return *out != nullptr;
}

// Runs before the DLSS mod's handlers.
static void process(command_list *cmd)
{
    ID3D11DeviceContext *ctx = nullptr;
    if (!g_settings.enabled || !d3d11_context(cmd, &ctx))
        return;

    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        ++g_stats.draws_immediate;
    else
        ++g_stats.draws_deferred;

    // "After TAA": the draw after a TAA draw on the same context. The frame is
    // finished and untouched.
    if (g_pending && g_pending_ctx == ctx)
    {
        g_pending = false;
        g_pending_ctx = nullptr;
        blur_texture(ctx, g_target.Get(), g_target_view_format);
        if (g_probe_left > 0)
            probe(ctx);
    }
    else if (g_probe_left > 0 && g_target)
    {
        probe(ctx);
    }

    ComPtr<ID3D11PixelShader> ps;
    ctx->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
    taa_layout layout;
    const bool taa = ps && lookup_taa_ps(ps.Get(), &layout);
    if (taa)
        capture(ctx, layout);
    else if (ps && g_settings.mode == 1)
        find_composite(ctx, ps.Get());
    probe_t86(ctx, taa);
}

// Runs after the DLSS mod's handlers: whatever the composite reads now is what
// the screen will show.
static void process_late(command_list *cmd)
{
    ID3D11DeviceContext *ctx = nullptr;
    if (!g_settings.enabled || g_settings.mode != 1 || !d3d11_context(cmd, &ctx))
        return;

    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (!g_composite_armed || g_composite_ctx != ctx)
        return;
    g_composite_armed = false;
    g_composite_ctx = nullptr;

    ComPtr<ID3D11ShaderResourceView> srv;
    ctx->PSGetShaderResources(g_composite_cur_slot, 1, srv.GetAddressOf());
    if (!srv)
        return;
    ComPtr<ID3D11Resource> res;
    srv->GetResource(res.GetAddressOf());
    ComPtr<ID3D11Texture2D> tex;
    if (!res || FAILED(res.As(&tex)))
        return;
    D3D11_TEXTURE2D_DESC td = {};
    tex->GetDesc(&td);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    srv->GetDesc(&sd);

    g_composite_done_frame = g_frame;
    blur_texture(ctx, tex.Get(), typed_format(sd.Format != DXGI_FORMAT_UNKNOWN ? sd.Format : td.Format));
    if (++g_stats.composite_blurs && g_stats.composite_logged < 3)
    {
        ++g_stats.composite_logged;
        D3D11_TEXTURE2D_DESC gd = {};
        if (g_target)
            g_target->GetDesc(&gd);
        mb_log("composite blur #%u: texture %ux%u format %u, TAA frame was %ux%u, same texture: %d",
               g_stats.composite_blurs, td.Width, td.Height, unsigned(td.Format), gd.Width, gd.Height,
               tex.Get() == g_target.Get());
    }
}

// A deferred context can end right after its TAA draw, with no later draw to
// trigger the blur. Do it as the list closes.
static void on_close_command_list(command_list *cmd)
{
    ID3D11DeviceContext *ctx = nullptr;
    if (!g_settings.enabled || !d3d11_context(cmd, &ctx))
        return;
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (g_pending && g_pending_ctx == ctx)
    {
        g_pending = false;
        g_pending_ctx = nullptr;
        blur_texture(ctx, g_target.Get(), g_target_view_format);
    }
    if (g_composite_armed && g_composite_ctx == ctx)
    {
        g_composite_armed = false;
        g_composite_ctx = nullptr;
    }
}

static bool on_draw(command_list *cmd, uint32_t, uint32_t, uint32_t, uint32_t)
{
    process(cmd);
    return false;
}

static bool on_draw_indexed(command_list *cmd, uint32_t, uint32_t, uint32_t, int32_t, uint32_t)
{
    process(cmd);
    return false;
}

static bool on_draw_indirect(command_list *cmd, indirect_command, resource, uint64_t, uint32_t, uint32_t)
{
    process(cmd);
    return false;
}

static bool on_dispatch(command_list *cmd, uint32_t, uint32_t, uint32_t)
{
    process(cmd);
    return false;
}

static bool on_draw_late(command_list *cmd, uint32_t, uint32_t, uint32_t, uint32_t)
{
    process_late(cmd);
    return false;
}

static bool on_draw_indexed_late(command_list *cmd, uint32_t, uint32_t, uint32_t, int32_t, uint32_t)
{
    process_late(cmd);
    return false;
}

static void on_init_device(device *dev)
{
    if (dev->get_api() == device_api::d3d11)
        mb_log("Direct3D 11 device %p created", reinterpret_cast<void *>(dev->get_native()));

    // Every add-on has registered its events by now. Handlers registered from
    // here on run after the DLSS mod's, which is what "At composite" needs.
    static std::atomic<bool> late_registered{false};
    if (!late_registered.exchange(true))
    {
        reshade::register_event<reshade::addon_event::draw>(on_draw_late);
        reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed_late);
        mb_log("late handlers registered");
    }
}

static void on_destroy_device(device *dev)
{
    // Other Direct3D 11 devices come and go (the DLSS mod and the driver make
    // their own). Only our own resources, made on one device, go with it.
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (dev->get_api() == device_api::d3d11 && g_dev && reinterpret_cast<void *>(dev->get_native()) == g_dev.Get())
    {
        mb_log("the device our resources were made on was destroyed");
        release_resources();
    }
}

static void on_init_effect_runtime(effect_runtime *)
{
    load_settings();
    mb_log("settings: %s, motion blur %d%% (scale %d%%), longest blur %d%%, %d samples, sky %d, mode %d, debug %d",
           g_settings.enabled ? "on" : "off", int(std::lround(g_settings.strength * 100.0f)),
           int(std::lround(g_settings.scale * 100.0f)),
           int(std::lround(g_settings.limit * 100.0f)), g_settings.samples.load(), g_settings.sky ? 1 : 0,
           g_settings.mode.load(), g_settings.debug ? 1 : 0);
}

static void on_present(effect_runtime *runtime)
{
    uint32_t sw = 0, sh = 0;
    runtime->get_screenshot_width_and_height(&sw, &sh);
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_display_w = sw;
    g_display_h = sh;
    ++g_frame;
    g_pending = false; // nothing carries over from one frame to the next
    g_pending_ctx = nullptr;
    g_composite_armed = false;
    g_composite_ctx = nullptr;
    if (g_frame == 300 || g_frame == 1800 || g_frame % 7200 == 0)
        mb_log("frame %u: %u TAA shaders known, draws seen: %u immediate, %u deferred; TAA draws %u, blurs %u "
               "(at composite %u), sky constants %s, composite shaders %u; "
               "TAA draw skipped: no render target %u, no motion texture %u, not a 2D texture %u",
               g_frame, g_taa_found, g_stats.draws_immediate, g_stats.draws_deferred, g_stats.taa_draws,
               g_stats.blurs, g_stats.composite_blurs, g_sky_ok ? "ok" : "missing", unsigned(g_composite_slot.size()),
               g_stats.no_render_target, g_stats.no_motion, g_stats.not_2d);
}

//----------------------------------------------------------------------------
// The overlay window

static void draw_window(effect_runtime *)
{
    bool enabled = g_settings.enabled;
    if (ImGui::Checkbox("Enabled", &enabled))
    {
        g_settings.enabled = enabled;
        reshade::set_config_value(nullptr, SECTION, "Enabled", enabled ? 1 : 0);
    }

    int blur = int(std::lround(g_settings.strength * 100.0f));
    if (ImGui::SliderInt("Motion blur", &blur, 0, 100, "%d%%"))
    {
        g_settings.strength = float(blur) / 100.0f;
        reshade::set_config_value(nullptr, SECTION, "MotionBlur", blur);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Blurs along the game's motion vectors, on the finished frame before the HUD. "
                          "100%% is a shutter open for a whole frame, 0 switches it off.");

    int scale = int(std::lround(g_settings.scale * 100.0f));
    if (ImGui::SliderInt("Overall scale", &scale, 10, 100, "%d%%"))
    {
        g_settings.scale = float(scale) / 100.0f;
        reshade::set_config_value(nullptr, SECTION, "MotionScale", scale);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Multiplies the Motion blur slider. These games' motion vectors give a stronger blur "
                          "than Valhalla's for the same setting, so this starts at 40%%.");

    int limit = int(std::lround(g_settings.limit * 100.0f));
    if (ImGui::SliderInt("Longest blur", &limit, 1, 15, "%d%%"))
    {
        g_settings.limit = float(limit) / 100.0f;
        reshade::set_config_value(nullptr, SECTION, "MotionBlurLimit", limit);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("The longest streak, as a percentage of the screen height. "
                          "Keeps fast turns from smearing.");

    int samples = g_settings.samples;
    if (ImGui::SliderInt("Samples", &samples, 4, 32))
    {
        g_settings.samples = samples;
        reshade::set_config_value(nullptr, SECTION, "Samples", samples);
    }

    bool sky = g_settings.sky;
    if (ImGui::Checkbox("Blur the sky", &sky))
    {
        g_settings.sky = sky;
        reshade::set_config_value(nullptr, SECTION, "SkyBlur", sky ? 1 : 0);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("The sky has no motion vectors of its own, so its motion is worked out from the camera, "
                          "the way the game's TAA does it.");

    int mode = g_settings.mode;
    if (ImGui::Combo("Blur point", &mode, "After TAA\0At composite\0"))
    {
        g_settings.mode = mode;
        reshade::set_config_value(nullptr, SECTION, "Mode", mode);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("After TAA: right after the game's TAA pass. "
                          "At composite: on the texture the final composite reads, which is the one to use "
                          "when the DLSS mod upscales.");

    bool debug = g_settings.debug;
    if (ImGui::Checkbox("Show motion vectors (debug)", &debug))
    {
        g_settings.debug = debug;
        reshade::set_config_value(nullptr, SECTION, "Debug", debug ? 1 : 0);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Replaces the image with the decoded motion: red and green where things move, "
                          "dark blue for the sky, bright blue where the game wrote nothing.");

    ImGui::TextDisabled("%u TAA draws, %u blurs, sky constants %s", g_stats.taa_draws, g_stats.blurs,
                        g_sky_ok ? "ok" : "missing");
}

//----------------------------------------------------------------------------

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    switch (reason)
    {
    case DLL_PROCESS_ATTACH:
        if (!reshade::register_addon(module))
            return FALSE;
        open_log(module);
        mb_log("Motion Blur (%s) v5 loaded", ACMB_GAME);
        reshade::register_event<reshade::addon_event::init_device>(on_init_device);
        reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
        reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
        reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
        reshade::register_event<reshade::addon_event::draw>(on_draw);
        reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
        reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_indirect);
        reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);
        reshade::register_event<reshade::addon_event::close_command_list>(on_close_command_list);
        reshade::register_event<reshade::addon_event::init_effect_runtime>(on_init_effect_runtime);
        reshade::register_event<reshade::addon_event::reshade_present>(on_present);
        reshade::register_overlay("Motion Blur", draw_window);
        break;
    case DLL_PROCESS_DETACH:
        reshade::unregister_addon(module);
        if (g_log)
            fclose(g_log);
        break;
    }
    return TRUE;
}

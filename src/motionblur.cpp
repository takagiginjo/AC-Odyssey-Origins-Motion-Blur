// Motion blur for Assassin's Creed Origins / Odyssey, as a ReShade add-on that
// sits next to the DLSS mod and blurs its output before the HUD is drawn.
//
// How it works:
//   1. When the game creates a pixel shader whose compiled form names
//      "TemporalAA_Motion", that shader is its TAA pass. Several variants
//      exist, all of them are remembered.
//   2. On every draw the add-on asks Direct3D 11 which pixel shader is bound.
//      On a TAA draw it takes note of the render target the pass writes (the
//      frame) and of the motion vector texture the pass reads (slot t86).
//   3. At the next draw after that, the TAA pass and whatever the DLSS mod does
//      with it are finished and nothing has been drawn on the frame yet. The
//      frame is copied, blurred along the motion vectors by a compute shader
//      and copied back.
//
// This add-on is named so that it loads before the DLSS mod. That way it sees
// the TAA draw even when the DLSS mod takes it over.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include <d3d11.h>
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
#include <unordered_set>

using Microsoft::WRL::ComPtr;
using namespace reshade::api;

#ifndef ACMB_GAME
#define ACMB_GAME "Origins and Odyssey"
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
    std::atomic<float> limit{0.04f};   // longest blur, fraction of the screen height
    std::atomic<int> samples{16};
    std::atomic<bool> debug{false};    // show the decoded motion vectors
};
static settings g_settings;

static void load_settings()
{
    int enabled = 1, strength = 50, limit = 4, samples = 16, debug = 0;
    reshade::get_config_value(nullptr, SECTION, "Enabled", enabled);
    reshade::get_config_value(nullptr, SECTION, "MotionBlur", strength);
    reshade::get_config_value(nullptr, SECTION, "MotionBlurLimit", limit);
    reshade::get_config_value(nullptr, SECTION, "Samples", samples);
    reshade::get_config_value(nullptr, SECTION, "Debug", debug);
    g_settings.enabled = enabled != 0;
    g_settings.strength = float(std::clamp(strength, 0, 100)) / 100.0f;
    g_settings.limit = float(std::clamp(limit, 1, 15)) / 100.0f;
    g_settings.samples = std::clamp(samples, 4, 32);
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
// The TAA pixel shaders, found when the game creates them.

// The game has dozens of TAA variants, one per quality setting and feature
// mix, so the set has no fixed size.
static std::unordered_set<void *> g_taa_ps;
static std::shared_mutex g_taa_mutex;
static unsigned g_taa_found = 0;

static bool is_taa_ps(void *ps)
{
    std::shared_lock<std::shared_mutex> lock(g_taa_mutex);
    return g_taa_ps.count(ps) != 0;
}

static void add_taa_ps(void *ps)
{
    std::unique_lock<std::shared_mutex> lock(g_taa_mutex);
    g_taa_ps.insert(ps);
    ++g_taa_found;
}

static void remove_taa_ps(void *ps)
{
    std::unique_lock<std::shared_mutex> lock(g_taa_mutex);
    g_taa_ps.erase(ps);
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
        if (!contains(desc->code, desc->code_size, "TemporalAA"))
            continue;
        const bool motion = contains(desc->code, desc->code_size, "TemporalAA_Motion");
        const bool color = contains(desc->code, desc->code_size, "TemporalAA_Color");
        const bool depth = contains(desc->code, desc->code_size, "TemporalAA_Depth");
        if (motion)
        {
            if (g_taa_found < 6)
                mb_log("TAA pixel shader %p: motion=%d color=%d depth=%d", reinterpret_cast<void *>(pipe.handle),
                       motion, color, depth);
            add_taa_ps(reinterpret_cast<void *>(pipe.handle));
        }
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

// What the TAA draw gave us, used at the next draw.
static ComPtr<ID3D11Texture2D> g_target;
static ComPtr<ID3D11ShaderResourceView> g_motion;
static DXGI_FORMAT g_target_view_format = DXGI_FORMAT_UNKNOWN;
static bool g_pending = false;
static ID3D11DeviceContext *g_pending_ctx = nullptr; // the context the TAA draw was on, immediate or deferred

struct statistics
{
    unsigned draws_immediate = 0, draws_deferred = 0, taa_draws = 0, blurs = 0;
    unsigned no_render_target = 0, no_motion = 0, not_2d = 0, t86_logged = 0;
};
static statistics g_stats;

static unsigned g_frame = 0;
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
    g_target.Reset();
    g_motion.Reset();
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

static bool ensure_resources(ID3D11Device *dev, const D3D11_TEXTURE2D_DESC &desc, DXGI_FORMAT view_format)
{
    if (g_unsupported)
        return false;

    if (g_dev.Get() != dev)
    {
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
        bd.ByteWidth = 32;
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
        mb_log("could not create the working textures (%ux%u, format %u)", desc.Width, desc.Height, unsigned(desc.Format));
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
    mb_log("working textures ready: %ux%u, texture format %u, view format %u", g_width, g_height, unsigned(g_tex_format),
        unsigned(g_view_format));
    return true;
}

//----------------------------------------------------------------------------
// The TAA draw: note what it wrote and what it read.

static void capture(ID3D11DeviceContext *ctx)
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
    ctx->PSGetShaderResources(86, 1, motion.GetAddressOf());
    if (!motion)
    {
        ++g_stats.no_motion;
        return;
    }

    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rtv->GetDesc(&rd);
    D3D11_TEXTURE2D_DESC td = {};
    tex->GetDesc(&td);

    g_target = tex;
    g_motion = motion;
    g_target_view_format = typed_format(rd.Format != DXGI_FORMAT_UNKNOWN ? rd.Format : td.Format);
    g_pending = true;
    g_pending_ctx = ctx;
    ++g_stats.taa_draws;

    if (g_stats.taa_draws <= 3)
    {
        ComPtr<ID3D11Resource> mres;
        motion->GetResource(mres.GetAddressOf());
        ComPtr<ID3D11Texture2D> mtex;
        D3D11_TEXTURE2D_DESC md = {};
        if (mres && SUCCEEDED(mres.As(&mtex)))
            mtex->GetDesc(&md);
        mb_log("TAA draw #%u (%s context): frame %ux%u format %u (view %u), motion %ux%u format %u", g_stats.taa_draws,
               ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "immediate" : "deferred", td.Width, td.Height,
               unsigned(td.Format), unsigned(g_target_view_format), md.Width, md.Height, unsigned(md.Format));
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
    mb_log("  draw after TAA: pixel shader %p, writes the frame: %d, reads the frame at:%s", static_cast<void *>(ps.Get()),
        writes_frame, slots[0] ? slots : " (nowhere)");
}

//----------------------------------------------------------------------------
// The blur

static void run_blur(ID3D11DeviceContext *ctx)
{
    if (!g_target || !g_motion)
        return;
    const bool debug = g_settings.debug;
    const float strength = g_settings.strength;
    if (strength <= 0.0f && !debug)
        return;

    ComPtr<ID3D11Device> dev;
    ctx->GetDevice(dev.GetAddressOf());
    D3D11_TEXTURE2D_DESC desc = {};
    g_target->GetDesc(&desc);
    if (!ensure_resources(dev.Get(), desc, g_target_view_format))
        return;

    // Constants first, so that nothing is saved before a failure could leave.
    const float constants[8] = {strength,
                                g_settings.limit.load(),
                                float(g_settings.samples.load()),
                                float(g_frame % 64),
                                debug ? 1.0f : 0.0f,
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
    ID3D11ShaderResourceView *old_srv[2] = {};
    ctx->CSGetShaderResources(0, 2, old_srv);
    ID3D11UnorderedAccessView *old_uav = nullptr;
    ctx->CSGetUnorderedAccessViews(0, 1, &old_uav);
    ID3D11Buffer *old_cb = nullptr;
    ctx->CSGetConstantBuffers(0, 1, &old_cb);
    ID3D11SamplerState *old_smp = nullptr;
    ctx->CSGetSamplers(0, 1, &old_smp);

    ctx->CopyResource(g_src.Get(), g_target.Get());

    ID3D11ShaderResourceView *srvs[2] = {g_src_srv.Get(), g_motion.Get()};
    ID3D11UnorderedAccessView *uav = g_dst_uav.Get();
    ID3D11Buffer *cb = g_cb.Get();
    ID3D11SamplerState *smp = g_sampler.Get();
    const UINT keep = 0xFFFFFFFF;
    ctx->CSSetShader(g_cs.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 2, srvs);
    ctx->CSSetUnorderedAccessViews(0, 1, &uav, &keep);
    ctx->CSSetConstantBuffers(0, 1, &cb);
    ctx->CSSetSamplers(0, 1, &smp);
    ctx->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);

    ctx->CSSetShader(old_cs.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 2, old_srv);
    ctx->CSSetUnorderedAccessViews(0, 1, &old_uav, &keep);
    ctx->CSSetConstantBuffers(0, 1, &old_cb);
    ctx->CSSetSamplers(0, 1, &old_smp);
    for (ID3D11ShaderResourceView *s : old_srv)
        if (s)
            s->Release();
    if (old_uav)
        old_uav->Release();
    if (old_cb)
        old_cb->Release();
    if (old_smp)
        old_smp->Release();

    ctx->CopyResource(g_target.Get(), g_dst.Get());

    if (++g_stats.blurs == 1)
        mb_log("first blur ran (strength %d%%, limit %d%%)", int(std::lround(strength * 100.0f)),
            int(std::lround(g_settings.limit * 100.0f)));
}

//----------------------------------------------------------------------------
// Events

// Logs the first few draws that have something bound at t86, whatever shader
// they use. If the TAA draws never match a known shader, this shows what the
// real one looks like.
static void probe_t86(ID3D11DeviceContext *ctx, bool known_taa)
{
    if (g_stats.t86_logged >= 24)
        return;
    ComPtr<ID3D11ShaderResourceView> srv;
    ctx->PSGetShaderResources(86, 1, srv.GetAddressOf());
    if (!srv)
        return;
    ++g_stats.t86_logged;
    ComPtr<ID3D11PixelShader> ps;
    ctx->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
    ComPtr<ID3D11RenderTargetView> rtv;
    ctx->OMGetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    unsigned w = 0, h = 0, f = 0;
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
        }
    }
    mb_log("draw with t86 bound (%s context): pixel shader %p, known TAA shader: %d, render target 0: %ux%u format %u",
           ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "immediate" : "deferred", static_cast<void *>(ps.Get()),
           known_taa, w, h, f);
}

static void process(command_list *cmd)
{
    if (!g_settings.enabled || cmd->get_device()->get_api() != device_api::d3d11)
        return;
    ID3D11DeviceContext *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd->get_native());
    if (!ctx)
        return;

    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        ++g_stats.draws_immediate;
    else
        ++g_stats.draws_deferred;

    // The draw after a TAA draw on the same context: the frame is finished
    // and untouched.
    if (g_pending && g_pending_ctx == ctx)
    {
        g_pending = false;
        g_pending_ctx = nullptr;
        run_blur(ctx);
        if (g_probe_left > 0)
            probe(ctx);
    }
    else if (g_probe_left > 0 && g_target)
    {
        probe(ctx);
    }

    ComPtr<ID3D11PixelShader> ps;
    ctx->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
    const bool taa = ps && is_taa_ps(ps.Get());
    if (taa)
        capture(ctx);
    probe_t86(ctx, taa);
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

static void on_init_device(device *dev)
{
    if (dev->get_api() == device_api::d3d11)
        mb_log("Direct3D 11 device %p created", reinterpret_cast<void *>(dev->get_native()));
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
    mb_log("settings: %s, motion blur %d%%, longest blur %d%%, %d samples, debug %d",
        g_settings.enabled ? "on" : "off", int(std::lround(g_settings.strength * 100.0f)),
        int(std::lround(g_settings.limit * 100.0f)), g_settings.samples.load(), g_settings.debug ? 1 : 0);
}

static void on_present(effect_runtime *)
{
    std::lock_guard<std::mutex> lock(g_state_mutex);
    ++g_frame;
    g_pending = false; // nothing carries over from one frame to the next
    g_pending_ctx = nullptr;
    if (g_frame == 300 || g_frame == 1800 || g_frame % 7200 == 0)
        mb_log("frame %u: %u TAA shaders known, draws seen: %u immediate, %u deferred; TAA draws %u, blurs %u; "
               "TAA draw skipped: no render target %u, no motion texture %u, not a 2D texture %u",
               g_frame, g_taa_found, g_stats.draws_immediate, g_stats.draws_deferred, g_stats.taa_draws, g_stats.blurs,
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

    bool debug = g_settings.debug;
    if (ImGui::Checkbox("Show motion vectors (debug)", &debug))
    {
        g_settings.debug = debug;
        reshade::set_config_value(nullptr, SECTION, "Debug", debug ? 1 : 0);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Replaces the image with the decoded motion: red and green where things move, "
                          "blue where the game wrote nothing.");

    ImGui::TextDisabled("%u TAA draws, %u blurs", g_stats.taa_draws, g_stats.blurs);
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
        mb_log("Motion Blur (%s) v2 loaded", ACMB_GAME);
        reshade::register_event<reshade::addon_event::init_device>(on_init_device);
        reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
        reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
        reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
        reshade::register_event<reshade::addon_event::draw>(on_draw);
        reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
        reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_indirect);
        reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);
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

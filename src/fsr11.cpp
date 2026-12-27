// relink_hook built-in FSR: the FSR 3.1.4 upscaler as D3D11 compute passes (see fsr11.h).
//
// This is a port of AMD's host-side logic (FidelityFX SDK v1.1.4, sdk/src/components/fsr3upscaler/
// ffx_fsr3upscaler.cpp: fsr3upscalerCreate / fsr3upscalerDispatch, MIT) onto D3D11:
//   - internal textures: same formats and sizes as internalSurfaceDesc[] + the three "shared" resources
//     (dilated depth / dilated motion / reconstructed previous nearest depth);
//   - per frame: the same clears, constants (Fsr3UpscalerConstants, SPD and RCAS constants) and pass order
//     prepare inputs -> luma pyramid -> shading change pyramid -> shading change -> prepare reactivity ->
//     luma instability -> accumulate (-> RCAS when sharpening);
//   - ping-pong resources (accumulation, internal upscaled colour, luma history, luma) swap on odd frames.
// Shader bindings come from reflection at build time (src/fsr11_shaders.h), matched here by resource name.
// Inputs as in fsr.cpp: colour RGBA8 (gamma-encoded unless [fsr] srgb_input=0: read through an sRGB view of a
// private copy, so FSR sees linear light), depth = the game's depth SRV, motion R16G16_FLOAT render-size UV units.
#define WIN32_LEAN_AND_MEAN
#include "fsr11.h"
#include "hdrmod.h"
#include "margin.h"
#include "overlay.h"
#include "motionsharp.h"
#include <d3d11_1.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <atomic>
#include <algorithm>
#include "fsr11_shaders.h"

enum { kNotTried, kReady, kFailed };
static int g_state = kNotTried;
static char g_status[220] = "FSR (built-in): not initialised yet";
static ID3D11Device* g_dev = nullptr;
static ID3DDeviceContextState* g_ctxState = nullptr;

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

static bool Fail(const char* fmt, ...)
{
    va_list a; va_start(a, fmt); vsnprintf(g_status, sizeof(g_status), fmt, a); va_end(a);
    Log("%s", g_status);
    g_state = kFailed;
    return false;
}

// ---------------------------------------------------------------- resource names used by the shaders
enum Name {
    nInColor, nInMotion, nInDepth, nExposure, nFrameInfoR, nReactive, nTnc, nReconR, nDilMvR, nDilDepthR, nUpR, nAccumR,
    nLumaHistR, nRcasIn, nLut, nSpdMipsR, nDilReactR, nNewLocksR, nFarDepthR, nFarMip1R, nShadingR, nCurLumaR, nPrevLuma,
    nLumaInstR, nPresentIn,
    nReconW, nDilMvW, nDilDepthW, nUpW, nAccumW, nLumaHistW, nOutW, nDilReactW, nFrameInfoW, nSpdAtomicW, nNewLocksW,
    nShadingW, nFarDepthW, nFarMip1W, nCurLumaW, nLumaInstW, nSpdMip0W, nSpdMip1W, nSpdMip2W, nSpdMip3W, nSpdMip4W, nSpdMip5W,
    nCbMain, nCbSpd, nCbRcas, nCbPresent, nSampPoint, nSampLinear, nNameCount
};
static const char* const kNames[nNameCount] = {
    "r_input_color_jittered", "r_input_motion_vectors", "r_input_depth", "r_input_exposure", "r_frame_info", "r_reactive_mask",
    "r_transparency_and_composition_mask", "r_reconstructed_previous_nearest_depth", "r_dilated_motion_vectors",
    "r_dilated_depth", "r_internal_upscaled_color", "r_accumulation", "r_luma_history", "r_rcas_input", "r_lanczos_lut",
    "r_spd_mips", "r_dilated_reactive_masks", "r_new_locks", "r_farthest_depth", "r_farthest_depth_mip1", "r_shading_change",
    "r_current_luma", "r_previous_luma", "r_luma_instability", "tFsrOut",
    "rw_reconstructed_previous_nearest_depth", "rw_dilated_motion_vectors", "rw_dilated_depth", "rw_internal_upscaled_color",
    "rw_accumulation", "rw_luma_history", "rw_upscaled_output", "rw_dilated_reactive_masks", "rw_frame_info",
    "rw_spd_global_atomic", "rw_new_locks", "rw_shading_change", "rw_farthest_depth", "rw_farthest_depth_mip1",
    "rw_current_luma", "rw_luma_instability", "rw_spd_mip0", "rw_spd_mip1", "rw_spd_mip2", "rw_spd_mip3", "rw_spd_mip4",
    "rw_spd_mip5", "cbFSR3Upscaler", "cbSPD", "cbRCAS", "cbPresent", "s_PointClamp", "s_LinearClamp",
};

// ---------------------------------------------------------------- passes
enum Pass { kPrepInputs, kLumaPyr, kShadePyr, kShade, kPrepReact, kLumaInst, kAccum, kAccumSharp, kRcas, kPassCount };
static const char* const kPassNames[kPassCount] = { "prepare inputs", "luma pyramid", "shading change pyramid", "shading change",
                                                    "prepare reactivity", "luma instability", "accumulate", "accumulate (sharpen)", "rcas" };
static const Fsr11Shader* const kPassShaders[kPassCount][2] = { // [pass][inverted depth]
    { &kFsr11_prepare_inputs_std, &kFsr11_prepare_inputs_inv },
    { &kFsr11_luma_pyramid_std, &kFsr11_luma_pyramid_inv },
    { &kFsr11_shading_change_pyramid_std, &kFsr11_shading_change_pyramid_inv },
    { &kFsr11_shading_change_std, &kFsr11_shading_change_inv },
    { &kFsr11_prepare_reactivity_std, &kFsr11_prepare_reactivity_inv },
    { &kFsr11_luma_instability_std, &kFsr11_luma_instability_inv },
    { &kFsr11_accumulate_std, &kFsr11_accumulate_inv },
    { &kFsr11_accumulate_sharpen_std, &kFsr11_accumulate_sharpen_inv },
    { &kFsr11_rcas, &kFsr11_rcas },
};
struct Bind { unsigned char name, kind, slot; };
struct PassState { ID3D11ComputeShader* cs = nullptr; Bind binds[24]; unsigned n = 0; };
static PassState g_pass[kPassCount][2];
static ID3D11VertexShader* g_vs = nullptr;
static ID3D11PixelShader* g_ps = nullptr;
static Bind g_psBinds[4]; static unsigned g_psN = 0;

static bool ResolveBinds(const Fsr11Shader& s, Bind* out, unsigned max, unsigned* n, const char* what)
{
    *n = 0;
    for (unsigned i = 0; i < s.nBinds; ++i) {
        int id = -1;
        for (int k = 0; k < nNameCount; ++k) if (!strcmp(kNames[k], s.binds[i].name)) { id = k; break; }
        if (id < 0) return Fail("FSR (built-in): %s uses an unknown resource '%s'", what, s.binds[i].name);
        if (*n >= max) return Fail("FSR (built-in): %s has too many bindings", what);
        out[(*n)++] = { (unsigned char)id, (unsigned char)s.binds[i].kind, s.binds[i].slot };
    }
    return true;
}

// ---------------------------------------------------------------- textures
struct Tex {
    ID3D11Texture2D* t = nullptr; ID3D11ShaderResourceView* srv = nullptr; ID3D11UnorderedAccessView* uav = nullptr;
    ID3D11UnorderedAccessView* mip[6] = {}; UINT mips = 1;
};
enum TexId { tAccum1, tAccum2, tLuma1, tLuma2, tInterm, tShading, tNewLocks, tUp1, tUp2, tSpdMips, tFarMip1, tLumaHist1,
             tLumaHist2, tDilReact, tDilDepth, tDilMv, tRecon, tOut, tColorLin, tSizedCount,
             tSpdAtomic = tSizedCount, tLut, tDefReact, tExposure, tFrameInfo, tTexCount };
static Tex g_tex[tTexCount];
static void FreeTex(Tex& x) { for (auto& m : x.mip) SafeRelease(m); SafeRelease(x.uav); SafeRelease(x.srv); SafeRelease(x.t); x.mips = 1; }

// fmt: texture format; srvFmt: view format (UNKNOWN = same); uav: create a UAV (per mip when mips > 1)
static bool MakeTex(Tex& x, UINT w, UINT h, DXGI_FORMAT fmt, UINT mips, bool uav, const void* init = nullptr, UINT pitch = 0,
                    DXGI_FORMAT srvFmt = DXGI_FORMAT_UNKNOWN)
{
    FreeTex(x);
    D3D11_TEXTURE2D_DESC d{}; d.Width = w ? w : 1; d.Height = h ? h : 1; d.MipLevels = mips; d.ArraySize = 1; d.Format = fmt;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
    D3D11_SUBRESOURCE_DATA sd{ init, pitch, 0 };
    HRESULT hr = g_dev->CreateTexture2D(&d, init ? &sd : nullptr, &x.t);
    if (FAILED(hr)) { Log("FSR (built-in): texture %ux%u fmt %d failed 0x%08X", w, h, (int)fmt, hr); return false; }
    x.t->GetDesc(&d); x.mips = d.MipLevels;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{}; sv.Format = srvFmt != DXGI_FORMAT_UNKNOWN ? srvFmt : fmt;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sv.Texture2D.MipLevels = (UINT)-1;
    if (FAILED(g_dev->CreateShaderResourceView(x.t, &sv, &x.srv))) { Log("FSR (built-in): SRV fmt %d failed", (int)sv.Format); return false; }
    if (uav) {
        for (UINT m = 0; m < x.mips && m < 6; ++m) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC uv{}; uv.Format = fmt; uv.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D; uv.Texture2D.MipSlice = m;
            ID3D11UnorderedAccessView** dst = m == 0 ? &x.uav : &x.mip[m];
            if (FAILED(g_dev->CreateUnorderedAccessView(x.t, &uv, dst))) { Log("FSR (built-in): UAV fmt %d mip %u failed", (int)fmt, m); return false; }
            if (m == 0) { x.mip[0] = x.uav; x.uav->AddRef(); }
        }
    }
    return true;
}

static UINT g_rw = 0, g_rh = 0, g_ow = 0, g_oh = 0;   // texture sizes the internal resources were made for
static UINT g_wantOW = 0, g_wantOH = 0;               // the game's target size, learnt at the run point
static ID3D11Buffer* g_cb[3] = {};                    // main, SPD, RCAS
static ID3D11Buffer* g_cbPresent = nullptr;
static ID3D11SamplerState* g_samp[2] = {};            // s0 point clamp, s1 linear clamp
// views of game resources, cached by resource (a view holds a reference, so the address stays unique)
struct SrvCache { ID3D11Resource* r = nullptr; DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN; ID3D11ShaderResourceView* v = nullptr; };
static SrvCache g_colorView, g_motionView;
static ID3D11Resource* g_rtvRes = nullptr; static ID3D11RenderTargetView* g_rtv = nullptr; static bool g_rtvSrgb = false;

static void FreeSized()
{
    for (int i = 0; i < tSizedCount; ++i) FreeTex(g_tex[i]);
    g_rw = g_rh = g_ow = g_oh = 0;
}

static bool g_first = true;                           // nothing in the history yet: the textures are new

// rw x rh: room for the largest render size (the part in use is a constant of the shaders)
static bool EnsureSized(UINT rw, UINT rh, UINT ow, UINT oh)
{
    if (rw == g_rw && rh == g_rh && ow == g_ow && oh == g_oh && g_tex[tOut].t) return true;
    FreeSized();
    const UINT rw2 = rw / 2, rh2 = rh / 2;
    UINT spdMips = 1; for (UINT s = rw2 > rh2 ? rw2 : rh2; s > 1; s >>= 1) ++spdMips;
    bool ok = MakeTex(g_tex[tAccum1], rw, rh, DXGI_FORMAT_R8_UNORM, 1, true) && MakeTex(g_tex[tAccum2], rw, rh, DXGI_FORMAT_R8_UNORM, 1, true)
           && MakeTex(g_tex[tLuma1], rw, rh, DXGI_FORMAT_R16_FLOAT, 1, true) && MakeTex(g_tex[tLuma2], rw, rh, DXGI_FORMAT_R16_FLOAT, 1, true)
           && MakeTex(g_tex[tInterm], rw, rh, DXGI_FORMAT_R16_FLOAT, 1, true)
           && MakeTex(g_tex[tShading], rw2, rh2, DXGI_FORMAT_R8_UNORM, 1, true)
           && MakeTex(g_tex[tNewLocks], ow, oh, DXGI_FORMAT_R8_UNORM, 1, true)
           && MakeTex(g_tex[tUp1], ow, oh, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, true) && MakeTex(g_tex[tUp2], ow, oh, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, true)
           && MakeTex(g_tex[tSpdMips], rw2, rh2, DXGI_FORMAT_R16G16_FLOAT, spdMips, true)
           && MakeTex(g_tex[tFarMip1], rw2, rh2, DXGI_FORMAT_R16_FLOAT, 1, true)
           && MakeTex(g_tex[tLumaHist1], rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, true) && MakeTex(g_tex[tLumaHist2], rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, true)
           && MakeTex(g_tex[tDilReact], rw, rh, DXGI_FORMAT_R8G8B8A8_UNORM, 1, true)
           && MakeTex(g_tex[tDilDepth], rw, rh, DXGI_FORMAT_R32_FLOAT, 1, true)
           && MakeTex(g_tex[tDilMv], rw, rh, DXGI_FORMAT_R16G16_FLOAT, 1, true)
           && MakeTex(g_tex[tRecon], rw, rh, DXGI_FORMAT_R32_UINT, 1, true)
           && MakeTex(g_tex[tOut], ow, oh, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, true)
           && (HdrMod_On() ? MakeTex(g_tex[tColorLin], rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, true)
                           : MakeTex(g_tex[tColorLin], rw, rh, DXGI_FORMAT_R8G8B8A8_TYPELESS, 1, false, nullptr, 0, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB));
    if (!ok) { FreeSized(); return Fail("FSR (built-in): internal textures %ux%u -> %ux%u could not be created", rw, rh, ow, oh); }
    g_rw = rw; g_rh = rh; g_ow = ow; g_oh = oh; g_first = true;
    UINT64 bytes = 0;
    for (int i = 0; i < tSizedCount; ++i) {
        D3D11_TEXTURE2D_DESC d; g_tex[i].t->GetDesc(&d);
        const UINT bpp = d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : (d.Format == DXGI_FORMAT_R8_UNORM ? 1 : d.Format == DXGI_FORMAT_R16_FLOAT ? 2 : 4);
        bytes += (UINT64)d.Width * d.Height * bpp * (d.MipLevels > 1 ? 4 : 3) / 3;
    }
    Log("FSR (built-in): internal textures for %ux%u -> %ux%u created (~%llu MB)", rw, rh, ow, oh, bytes >> 20);
    return true;
}

// ---------------------------------------------------------------- GPU timing (timestamp queries, read back late)
struct TimeQ { ID3D11Query* disj = nullptr; ID3D11Query* t0 = nullptr; ID3D11Query* t1 = nullptr; bool pending = false; };
static TimeQ g_tq[4]; static int g_tqNext = 0;
static double g_tSum = 0; static unsigned g_tN = 0;
static std::atomic<float> g_avgMs{ -1.0f };                 // read by the status thread
static std::atomic<unsigned long long> g_measured{ 0 };

static void PollTime(ID3D11DeviceContext* imm, TimeQ& q)
{
    if (!q.pending) return;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj; UINT64 a, b;
    if (imm->GetData(q.disj, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
    if (imm->GetData(q.t0, &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
    if (imm->GetData(q.t1, &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
    q.pending = false;
    if (dj.Disjoint || !dj.Frequency || b < a) return;
    g_tSum += (double)(b - a) * 1000.0 / (double)dj.Frequency; ++g_tN; g_measured.fetch_add(1, std::memory_order_relaxed);
    if (g_tN >= 60) { g_avgMs.store((float)(g_tSum / g_tN), std::memory_order_relaxed); g_tSum = 0; g_tN = 0; }
}

static TimeQ* TimeBegin(ID3D11DeviceContext* imm)
{
    for (auto& q : g_tq) PollTime(imm, q);
    TimeQ& q = g_tq[g_tqNext];
    if (!q.disj || q.pending) return nullptr; // GPU still behind: skip measuring this frame
    g_tqNext = (g_tqNext + 1) % 4;
    imm->Begin(q.disj); imm->End(q.t0);
    return &q;
}
static void TimeEnd(ID3D11DeviceContext* imm, TimeQ* q)
{
    if (!q) return;
    imm->End(q->t1); imm->End(q->disj); q->pending = true;
}

// ---------------------------------------------------------------- init
static uint16_t FloatToHalf(float f)
{
    uint32_t x; memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000; int32_t e = (int32_t)((x >> 23) & 0xFF) - 127 + 15; uint32_t m = x & 0x7FFFFF;
    if (e <= 0) return (uint16_t)sign;                       // tiny: zero (RCAS sharpness never is)
    if (e >= 31) return (uint16_t)(sign | 0x7C00);
    return (uint16_t)(sign | (e << 10) | ((m + 0x1000) >> 13)); // round to nearest
}

bool Fsr11_EnsureInit(ID3D11Device* dev)
{
    if (g_state != kNotTried) return g_state == kReady;
    { wchar_t ev[4]; if (DevEnv(L"RELINK_TEST_FAIL_FSR11", ev, 4) && ev[0] == L'1') return Fail("FSR (built-in): switched off for a test (RELINK_TEST_FAIL_FSR11)"); }
    g_dev = dev; g_dev->AddRef();
    if (dev->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return Fail("FSR (built-in): needs Direct3D feature level 11_0");
    {   // the luma pyramid reads back R16G16_FLOAT mips through a UAV
        D3D11_FEATURE_DATA_D3D11_OPTIONS2 o2{};
        const bool typed = SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &o2, sizeof(o2))) && o2.TypedUAVLoadAdditionalFormats;
        D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fs{ DXGI_FORMAT_R16G16_FLOAT, 0 };
        const bool fmt = SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &fs, sizeof(fs))) && (fs.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD);
        if (!typed || !fmt) return Fail("FSR (built-in): this GPU/driver cannot read R16G16_FLOAT textures through UAVs (typed UAV loads: %s, format: %s)", typed ? "yes" : "no", fmt ? "yes" : "no");
    }
    for (int p = 0; p < kPassCount; ++p)
        for (int inv = 0; inv < 2; ++inv) {
            const Fsr11Shader& s = *kPassShaders[p][inv];
            if (inv && kPassShaders[p][1]->code == kPassShaders[p][0]->code) { g_pass[p][1] = g_pass[p][0]; if (g_pass[p][1].cs) g_pass[p][1].cs->AddRef(); continue; }
            if (FAILED(dev->CreateComputeShader(s.code, s.size, nullptr, &g_pass[p][inv].cs))) return Fail("FSR (built-in): compute shader '%s' could not be created", kPassNames[p]);
            if (!ResolveBinds(s, g_pass[p][inv].binds, 24, &g_pass[p][inv].n, kPassNames[p])) return false;
        }
    if (FAILED(dev->CreateVertexShader(kFsr11_present_vs.code, kFsr11_present_vs.size, nullptr, &g_vs))
        || FAILED(dev->CreatePixelShader(kFsr11_present_ps.code, kFsr11_present_ps.size, nullptr, &g_ps)))
        return Fail("FSR (built-in): present shaders could not be created");
    if (!ResolveBinds(kFsr11_present_ps, g_psBinds, 4, &g_psN, "present")) return false;

    const UINT cbSizes[3] = { kFsr11CbSize_cbFSR3Upscaler, kFsr11CbSize_cbSPD, kFsr11CbSize_cbRCAS };
    for (int i = 0; i < 3; ++i) {
        D3D11_BUFFER_DESC bd{ cbSizes[i], D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &g_cb[i]))) return Fail("FSR (built-in): constant buffer could not be created");
    }
    { D3D11_BUFFER_DESC bd{ kFsr11CbSize_cbPresent, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
      if (FAILED(dev->CreateBuffer(&bd, nullptr, &g_cbPresent))) return Fail("FSR (built-in): constant buffer could not be created"); }
    for (int i = 0; i < 2; ++i) {
        D3D11_SAMPLER_DESC sd{}; sd.Filter = i ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX; sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        if (FAILED(dev->CreateSamplerState(&sd, &g_samp[i]))) return Fail("FSR (built-in): sampler could not be created");
    }
    // fixed small resources
    int16_t lut[128];
    for (int i = 0; i < 128; ++i) {
        const float x = 2.0f * i / 127.0f, pi = 3.14159265358979f;
        const float y = fabsf(x) < 1e-6f ? 1.0f : (sinf(pi * x) / (pi * x)) * (sinf(0.5f * pi * x) / (0.5f * pi * x));
        lut[i] = (int16_t)lroundf(y * 32767.0f);
    }
    const uint8_t zero8 = 0; const float exposure[2] = { 1.0f, 1.0f }; // LDR input: exposure 1 (as the D3D12 path passes)
    bool ok = MakeTex(g_tex[tSpdAtomic], 1, 1, DXGI_FORMAT_R32_UINT, 1, true)
           && MakeTex(g_tex[tLut], 128, 1, DXGI_FORMAT_R16_SNORM, 1, false, lut, sizeof(lut))
           && MakeTex(g_tex[tDefReact], 1, 1, DXGI_FORMAT_R8_UNORM, 1, false, &zero8, 1)
           && MakeTex(g_tex[tExposure], 1, 1, DXGI_FORMAT_R32G32_FLOAT, 1, false, exposure, sizeof(exposure))
           && MakeTex(g_tex[tFrameInfo], 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, true);
    if (!ok) return Fail("FSR (built-in): small textures could not be created");
    for (auto& q : g_tq) {
        D3D11_QUERY_DESC qd{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 }, qt{ D3D11_QUERY_TIMESTAMP, 0 };
        if (FAILED(dev->CreateQuery(&qd, &q.disj)) || FAILED(dev->CreateQuery(&qt, &q.t0)) || FAILED(dev->CreateQuery(&qt, &q.t1))) {
            SafeRelease(q.disj); SafeRelease(q.t0); SafeRelease(q.t1); // timing is optional
        }
    }
    {
        ID3D11Device1* d1 = nullptr;
        if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&d1))) return Fail("FSR (built-in): no ID3D11Device1");
        D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel(), chosen;
        HRESULT hr = d1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &chosen, &g_ctxState);
        d1->Release();
        if (FAILED(hr)) return Fail("FSR (built-in): CreateDeviceContextState failed 0x%08X", hr);
    }
    g_state = kReady;
    snprintf(g_status, sizeof(g_status), "FSR (built-in): ready (waiting for the first frame)");
    Log("FSR (built-in): FSR 3.1.4 as D3D11 compute (%u passes, feature level %X)", (unsigned)kPassCount, (unsigned)dev->GetFeatureLevel());
    return true;
}

bool Fsr11_Ready() { return g_state == kReady; }
bool Fsr11_Failed() { return g_state == kFailed; }
void Fsr11_GetStatus(char* buf, size_t n) { strncpy_s(buf, n, g_status, _TRUNCATE); }
float Fsr11_GpuMs(unsigned long long* frames) { if (frames) *frames = g_measured.load(std::memory_order_relaxed); return g_avgMs.load(std::memory_order_relaxed); }

// Motion-dependent sharpening (motionsharp.h), decided at the capture point, applied at the run point; -1 = not used.
static int g_motionStill = 0, g_motionMoving = -1; static UINT g_motionRW = 0, g_motionRH = 0; static bool g_motionBroken = false;
void Fsr11_Release()
{
    MotionSharp_Release();
    FreeSized();
    SafeRelease(g_colorView.v); g_colorView = {}; SafeRelease(g_motionView.v); g_motionView = {};
    SafeRelease(g_rtv); g_rtvRes = nullptr;
    if (g_state == kReady) snprintf(g_status, sizeof(g_status), "FSR (built-in): ready (idle)");
}

// ---------------------------------------------------------------- per frame
static bool TexDesc(ID3D11Resource* r, D3D11_TEXTURE2D_DESC* d)
{
    ID3D11Texture2D* t = nullptr;
    if (!r || FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) return false;
    t->GetDesc(d); t->Release();
    return true;
}
static bool Rgba8(DXGI_FORMAT f) { return (f >= DXGI_FORMAT_R8G8B8A8_TYPELESS && f <= DXGI_FORMAT_R8G8B8A8_SINT) || HdrMod_Is16(f); } // 16-bit: hdrmod.h

static ID3D11ShaderResourceView* CachedSrv(SrvCache& c, ID3D11Resource* r, DXGI_FORMAT f)
{
    if (c.r == r && c.f == f && c.v) return c.v;
    SafeRelease(c.v); c.r = nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{}; sv.Format = f; sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sv.Texture2D.MipLevels = 1;
    if (FAILED(g_dev->CreateShaderResourceView(r, &sv, &c.v))) return nullptr;
    c.r = r; c.f = f;
    return c.v;
}

// Depth direction, once: majority vote on the top half of the depth buffer (reversed depth is mostly near 0).
static int g_depthReversed = -1;
static void DetectDepthDirection(ID3D11DeviceContext* imm, ID3D11ShaderResourceView* depthSrv)
{
    ID3D11Resource* r = nullptr; depthSrv->GetResource(&r);
    D3D11_TEXTURE2D_DESC d{};
    if (!TexDesc(r, &d) || d.SampleDesc.Count != 1) { SafeRelease(r); g_depthReversed = 1; return; }
    const DXGI_FORMAT f = d.Format;
    const UINT bpp = (f == DXGI_FORMAT_R32G8X24_TYPELESS || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) ? 8
                   : (f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_D32_FLOAT || f == DXGI_FORMAT_R32_FLOAT) ? 4
                   : (f == DXGI_FORMAT_R24G8_TYPELESS || f == DXGI_FORMAT_D24_UNORM_S8_UINT) ? 3 : 0;
    if (!bpp) { SafeRelease(r); g_depthReversed = 1; Log("FSR (built-in): depth format %d not read back; assuming reversed depth", (int)f); return; }
    d.MipLevels = 1; d.ArraySize = 1; d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &st))) { SafeRelease(r); g_depthReversed = 1; return; }
    imm->CopySubresourceRegion(st, 0, 0, 0, 0, r, 0, nullptr); // whole subresource (required for depth formats)
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(imm->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        unsigned long long lo = 0, hi = 0;
        for (UINT y = 0; y < d.Height / 2; y += 4) {
            const uint8_t* row = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
            for (UINT x = 0; x < d.Width; x += 4) {
                float v;
                if (bpp == 3) { uint32_t u; memcpy(&u, row + x * 4, 4); v = (u & 0xFFFFFF) / 16777215.0f; }
                else memcpy(&v, row + (size_t)x * bpp, 4);
                (v < 0.5f ? lo : hi)++;
            }
        }
        imm->Unmap(st, 0);
        g_depthReversed = lo > hi ? 1 : 0;
        Log("FSR (built-in): depth direction auto-detect: <0.5 %llu, >=0.5 %llu -> %s", lo, hi, g_depthReversed ? "reversed" : "standard");
    } else g_depthReversed = 1;
    st->Release(); r->Release();
}

template <class F> static bool InPrivateState(ID3D11DeviceContext* imm, bool preserve, F fn)
{
    // not preserving: start from a clean state too, so none of the game's bindings (its depth as a depth target, its
    // UAVs) conflicts with the views bound here
    if (!preserve) { imm->ClearState(); bool ok = fn(); imm->ClearState(); return ok; }
    ID3D11DeviceContext1* c1 = nullptr;
    if (FAILED(imm->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1))) return Fail("FSR (built-in): no ID3D11DeviceContext1");
    ID3DDeviceContextState* prev = nullptr;
    c1->SwapDeviceContextState(g_ctxState, &prev);
    bool ok = fn();
    c1->SwapDeviceContextState(prev, nullptr);
    if (prev) prev->Release();
    c1->Release();
    return ok;
}

// Constants: Fsr3UpscalerConstants (layout checked against the reflected cbFSR3Upscaler)
struct Consts {
    int32_t renderSize[2], prevRenderSize[2], upscaleSize[2], prevUpscaleSize[2], maxRenderSize[2], maxUpscaleSize[2];
    float deviceToViewDepth[4], jitter[2], prevJitter[2], mvScale[2], downscale[2], mvJitterCancel[2];
    float tanHalfFov, jitterPhaseCount, deltaTime, deltaPreExposure, viewSpaceToMeters, frameIndex;
    float velocityFactor, reactivenessScale, shadingChangeScale, accumulationAddedPerFrame, minDisocclusionAccumulation;
    float pad[3];
};
static_assert(sizeof(Consts) == kFsr11CbSize_cbFSR3Upscaler, "cbFSR3Upscaler size");
static_assert(offsetof(Consts, deviceToViewDepth) == 48 && offsetof(Consts, tanHalfFov) == 104 && offsetof(Consts, minDisocclusionAccumulation) == 144, "cbFSR3Upscaler layout");
struct SpdConsts { uint32_t mips, numWorkGroups, workGroupOffset[2], renderSize[2], pad[2]; };
static_assert(sizeof(SpdConsts) == kFsr11CbSize_cbSPD, "cbSPD size");
static Consts g_c{};
static bool g_reset = false;                          // a history restart asked for, until a frame with it was upscaled
static unsigned g_frameIdx = 0;
static LARGE_INTEGER g_lastEval{}, g_qpf{};
static unsigned long long g_nEval = 0;
static bool g_outValid = false, g_outSrgbEncode = true;

static ID3D11ShaderResourceView* g_srvOf[nNameCount];
static ID3D11UnorderedAccessView* g_uavOf[nNameCount];

static void RunPass(ID3D11DeviceContext* imm, Pass p, bool inv, UINT gx, UINT gy)
{
    const PassState& ps = g_pass[p][inv ? 1 : 0];
    ID3D11ShaderResourceView* srv[16] = {}; ID3D11UnorderedAccessView* uav[8] = {}; ID3D11Buffer* cb[4] = {};
    UINT ns = 0, nu = 0, nc = 0;
    for (unsigned i = 0; i < ps.n; ++i) {
        const Bind& b = ps.binds[i];
        switch (b.kind) {
        case kFsr11Srv: if (b.slot < 16) { srv[b.slot] = g_srvOf[b.name]; if (b.slot + 1u > ns) ns = b.slot + 1; } break;
        case kFsr11Uav: if (b.slot < 8) { uav[b.slot] = g_uavOf[b.name]; if (b.slot + 1u > nu) nu = b.slot + 1; } break;
        case kFsr11Cb: if (b.slot < 4) { cb[b.slot] = b.name == nCbSpd ? g_cb[1] : b.name == nCbRcas ? g_cb[2] : g_cb[0]; if (b.slot + 1u > nc) nc = b.slot + 1; } break;
        default: break; // samplers: both always bound
        }
    }
    imm->CSSetShader(ps.cs, nullptr, 0);
    if (ns) imm->CSSetShaderResources(0, ns, srv);
    if (nu) imm->CSSetUnorderedAccessViews(0, nu, uav, nullptr);
    if (nc) imm->CSSetConstantBuffers(0, nc, cb);
    imm->CSSetSamplers(0, 2, g_samp);
    imm->Dispatch(gx ? gx : 1, gy ? gy : 1, 1);
    // unbind: a resource written here is read by a later pass (an SRV of a still-bound UAV would be set to null)
    static ID3D11ShaderResourceView* const nullSrv[16] = {}; static ID3D11UnorderedAccessView* const nullUav[8] = {};
    if (ns) imm->CSSetShaderResources(0, ns, nullSrv);
    if (nu) imm->CSSetUnorderedAccessViews(0, nu, nullUav, nullptr);
}

static void ClearF(ID3D11DeviceContext* imm, ID3D11UnorderedAccessView* u, float a, float b = 0, float c = 0, float d = 0)
{ const float v[4] = { a, b, c, d }; if (u) imm->ClearUnorderedAccessViewFloat(u, v); }
static void ClearU(ID3D11DeviceContext* imm, ID3D11UnorderedAccessView* u, UINT x)
{ const UINT v[4] = { x, x, x, x }; if (u) imm->ClearUnorderedAccessViewUint(u, v); }

bool Fsr11_Capture(ID3D11DeviceContext* imm, const DlssCapture& in, bool preserveState)
{
    if (g_state != kReady) return false;
    g_outValid = false; g_reset |= in.reset;
    D3D11_TEXTURE2D_DESC cd{}, md{};
    if (!TexDesc(in.color, &cd) || !TexDesc(in.motion, &md) || !in.depthSrv) return false;
    if (!Rgba8(cd.Format) || cd.Width < in.renderW || cd.Height < in.renderH || cd.SampleDesc.Count != 1) {
        static int logs = 0;
        if (logs++ < 10) Log("FSR (built-in): unexpected colour input %ux%u fmt %d (render %ux%u) - frame left to the game's TAA", cd.Width, cd.Height, (int)cd.Format, in.renderW, in.renderH);
        return false;
    }
    if (!g_wantOW) return false; // the target size is learnt at the first run point: this frame stays the game's TAA
    FsrSettings fs{}; Overlay_GetFsrSettings(&fs);
    DlssCalib cal{}; Overlay_GetDlssCalib(&cal);
    const UINT ow = g_wantOW, oh = g_wantOH;
    // Automatic resolution: room for the largest size it may pick, so that its steps re-create nothing and the history goes on. The
    // shaders read the game's own textures only pixel by pixel, those may be smaller.
    UINT rw = cd.Width, rh = cd.Height; { int fps, lo, hi; double start;
      if (Overlay_AutoResConfig(&fps, &lo, &hi, &start)) { const UINT w = (ow * hi + 99) / 100 + 8, h = (oh * hi + 99) / 100 + 8; rw = (std::max)(rw, (std::min)(w, ow)); rh = (std::max)(rh, (std::min)(h, oh)); } }
    if (!EnsureSized(rw, rh, ow, oh)) return false;
    if (!g_qpf.QuadPart) QueryPerformanceFrequency(&g_qpf);

    // input views
    const bool srgbIn = cd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    const bool linearise = fs.srgb && !srgbIn;                 // gamma-encoded in a UNORM texture: read through our sRGB copy
    ID3D11ShaderResourceView* colorSrv = linearise ? g_tex[tColorLin].srv
        : CachedSrv(g_colorView, in.color, cd.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM : cd.Format);
    const DXGI_FORMAT mf = md.Format == DXGI_FORMAT_R16G16_TYPELESS ? DXGI_FORMAT_R16G16_FLOAT : md.Format;
    ID3D11ShaderResourceView* motionSrv = CachedSrv(g_motionView, in.motion, mf);
    if (!colorSrv || !motionSrv) {
        static int logs = 0;
        if (logs++ < 5) Log("FSR (built-in): could not view the game's colour (fmt %d) or motion (fmt %d) - frame left to the game's TAA", (int)cd.Format, (int)md.Format);
        return false;
    }
    g_outSrgbEncode = fs.srgb || srgbIn; // FSR works in linear light whenever the input was gamma-encoded

    return InPrivateState(imm, preserveState, [&]() -> bool {
        if (g_depthReversed < 0 && cal.depthMode == 0) DetectDepthDirection(imm, in.depthSrv);
        const bool inv = cal.depthMode == 2 || (cal.depthMode == 0 && g_depthReversed == 1);
        TimeQ* tq = TimeBegin(imm);
        if (linearise) {
#ifdef RELINK_DEV
            TestBeside(imm, g_tex[tColorLin].t, rw, rh, in.renderW, in.renderH, 0xFFFF00FF);
#endif
            if (!HdrMod_On()) imm->CopySubresourceRegion(g_tex[tColorLin].t, 0, 0, 0, 0, in.color, 0, nullptr);
            else if (!HdrMod_ToLinear(imm, CachedSrv(g_colorView, in.color, cd.Format), g_tex[tColorLin].uav, cd.Width, cd.Height)) return false;
        }

        // ---- constants (fsr3upscalerDispatch)
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        float dtMs = g_lastEval.QuadPart ? (float)((now.QuadPart - g_lastEval.QuadPart) * 1000.0 / g_qpf.QuadPart) : 16.7f;
        {   static const bool fixedDt = [] { wchar_t ev[4]; return DevEnv(L"RELINK_TEST_FIXEDDT", ev, 4) && ev[0] == L'1'; }();
            if (fixedDt) dtMs = 10.0f; }                        // image tests: the same picture in every run
        g_lastEval = now;
        float jx = -in.jitterX, jy = in.jitterY;               // same convention as the DLSS / D3D12 FSR paths
        if (cal.flipJitX) jx = -jx;
        if (cal.flipJitY) jy = -jy;
        if (cal.noJitter) jx = jy = 0;
        const bool reset = g_reset || g_first;
        const bool odd = (g_frameIdx & 1) != 0;
        Consts& c = g_c;
        c.prevJitter[0] = c.jitter[0]; c.prevJitter[1] = c.jitter[1]; c.jitter[0] = jx; c.jitter[1] = jy;
        c.prevRenderSize[0] = c.renderSize[0]; c.prevRenderSize[1] = c.renderSize[1];
        c.renderSize[0] = (int32_t)in.renderW; c.renderSize[1] = (int32_t)in.renderH;
        c.maxRenderSize[0] = (int32_t)rw; c.maxRenderSize[1] = (int32_t)rh;
        c.maxUpscaleSize[0] = (int32_t)ow; c.maxUpscaleSize[1] = (int32_t)oh;
        const float vfov = fs.fovDeg * 3.14159265f / 180.0f, aspect = (float)in.renderW / (float)in.renderH;
        c.tanHalfFov = tanf(atanf(tanf(vfov * 0.5f) * aspect));
        c.viewSpaceToMeters = 1.0f;
        {   // setupDeviceDepthToViewSpaceDepthParams (finite far plane)
            float fMin = fs.camNear < fs.camFar ? fs.camNear : fs.camFar, fMax = fs.camNear < fs.camFar ? fs.camFar : fs.camNear;
            if (inv) { const float t = fMin; fMin = fMax; fMax = t; }
            const float fQ = fMax / (fMin - fMax);
            c.deviceToViewDepth[0] = -fQ; c.deviceToViewDepth[1] = fQ * fMin;
            const float cot = cosf(0.5f * vfov) / sinf(0.5f * vfov);
            c.deviceToViewDepth[2] = aspect / cot; c.deviceToViewDepth[3] = 1.0f / cot;
        }
        c.prevUpscaleSize[0] = c.upscaleSize[0]; c.prevUpscaleSize[1] = c.upscaleSize[1];
        c.upscaleSize[0] = (int32_t)ow; c.upscaleSize[1] = (int32_t)oh;
        c.downscale[0] = (float)in.renderW / ow; c.downscale[1] = (float)in.renderH / oh;
        c.deltaPreExposure = 1.0f;                              // pre-exposure is always 1 (LDR input)
        c.mvScale[0] = cal.flipMvX ? 1.0f : -1.0f;              // (-render size) / render size, as the D3D12 path passes
        c.mvScale[1] = cal.flipMvY ? 1.0f : -1.0f;
        c.mvJitterCancel[0] = c.mvJitterCancel[1] = 0.0f;
        const int phases = (int)(8.0f * powf((float)ow / (float)in.renderW, 2.0f));
        if (reset || c.jitterPhaseCount == 0) c.jitterPhaseCount = (float)phases;
        else if (phases > (int)c.jitterPhaseCount) c.jitterPhaseCount += 1.0f;
        else if (phases < (int)c.jitterPhaseCount) c.jitterPhaseCount -= 1.0f;
        c.deltaTime = dtMs / 1000.0f < 0 ? 0 : dtMs / 1000.0f > 1 ? 1 : dtMs / 1000.0f;
        c.frameIndex = reset ? 0.0f : c.frameIndex + 1.0f;
        c.velocityFactor = 1.0f; c.reactivenessScale = 1.0f; c.shadingChangeScale = fs.shadingChangeScale > 0 ? fs.shadingChangeScale : 1.0f;
        {   static float logged = 1.0f; static int logs = 0; // "Reduce ghosting"
            if (c.shadingChangeScale != logged && logs++ < 20) Log("FSR (built-in): reduce ghosting: shading-change scale %.0f", c.shadingChangeScale);
            logged = c.shadingChangeScale;
        }
        c.accumulationAddedPerFrame = 1.0f / 3.0f; c.minDisocclusionAccumulation = -1.0f / 3.0f;
        imm->UpdateSubresource(g_cb[0], 0, nullptr, &c, 0, 0);

        // SPD (ffxSpdSetup over the render rect)
        SpdConsts spd{};
        const UINT gx = (in.renderW - 1) / 64 + 1, gy = (in.renderH - 1) / 64 + 1;
        spd.numWorkGroups = gx * gy;
        { const UINT res = in.renderW > in.renderH ? in.renderW : in.renderH; UINT m = 0; for (UINT s = res; s > 1; s >>= 1) ++m; spd.mips = m > 12 ? 12 : m; }
        spd.renderSize[0] = in.renderW; spd.renderSize[1] = in.renderH;
        imm->UpdateSubresource(g_cb[1], 0, nullptr, &spd, 0, 0);
        // a separate strength for moving parts: the mod's own pass runs after FSR (at the run point) instead of FSR's
        const int movingPct = Overlay_MovingSharpenPct();
        g_motionStill = fs.sharpenPct; g_motionMoving = !g_motionBroken && movingPct >= 0 && movingPct != fs.sharpenPct ? movingPct : -1;
        if (g_motionMoving < 0) MotionSharp_Release(); // not in use: give its textures back
        g_motionRW = in.renderW; g_motionRH = in.renderH;
        const bool sharpen = fs.sharpenPct > 0 && g_motionMoving < 0;
        if (sharpen) {
            const float s = exp2f(-((-2.0f * (fs.sharpenPct / 100.0f)) + 2.0f));
            uint32_t rc[4]; memcpy(&rc[0], &s, 4); const uint16_t h = FloatToHalf(s); rc[1] = (uint32_t)h | ((uint32_t)h << 16); rc[2] = rc[3] = 0;
            imm->UpdateSubresource(g_cb[2], 0, nullptr, rc, 0, 0);
        }

        // ---- views for this frame (ping-pong)
        memset(g_srvOf, 0, sizeof(g_srvOf)); memset(g_uavOf, 0, sizeof(g_uavOf));
        Tex* T = g_tex;
        const TexId accSrv = odd ? tAccum2 : tAccum1, accUav = odd ? tAccum1 : tAccum2;
        const TexId upSrv = odd ? tUp2 : tUp1, upUav = odd ? tUp1 : tUp2;
        const TexId histSrv = odd ? tLumaHist2 : tLumaHist1, histUav = odd ? tLumaHist1 : tLumaHist2;
        const TexId curLuma = odd ? tLuma2 : tLuma1, prevLuma = odd ? tLuma1 : tLuma2;
        g_srvOf[nInColor] = colorSrv; g_srvOf[nInMotion] = motionSrv; g_srvOf[nInDepth] = in.depthSrv;
        g_srvOf[nExposure] = T[tExposure].srv; g_srvOf[nFrameInfoR] = T[tFrameInfo].srv;
        g_srvOf[nReactive] = g_srvOf[nTnc] = T[tDefReact].srv;
        g_srvOf[nReconR] = T[tRecon].srv; g_srvOf[nDilMvR] = T[tDilMv].srv; g_srvOf[nDilDepthR] = T[tDilDepth].srv;
        g_srvOf[nUpR] = T[upSrv].srv; g_srvOf[nAccumR] = T[accSrv].srv; g_srvOf[nLumaHistR] = T[histSrv].srv;
        g_srvOf[nRcasIn] = T[upUav].srv; g_srvOf[nLut] = T[tLut].srv; g_srvOf[nSpdMipsR] = T[tSpdMips].srv;
        g_srvOf[nDilReactR] = T[tDilReact].srv; g_srvOf[nNewLocksR] = T[tNewLocks].srv; g_srvOf[nFarDepthR] = T[tInterm].srv;
        g_srvOf[nFarMip1R] = T[tFarMip1].srv; g_srvOf[nShadingR] = T[tShading].srv; g_srvOf[nCurLumaR] = T[curLuma].srv;
        g_srvOf[nPrevLuma] = T[prevLuma].srv; g_srvOf[nLumaInstR] = T[tInterm].srv;
        g_uavOf[nReconW] = T[tRecon].uav; g_uavOf[nDilMvW] = T[tDilMv].uav; g_uavOf[nDilDepthW] = T[tDilDepth].uav;
        g_uavOf[nUpW] = T[upUav].uav; g_uavOf[nAccumW] = T[accUav].uav; g_uavOf[nLumaHistW] = T[histUav].uav;
        g_uavOf[nOutW] = T[tOut].uav; g_uavOf[nDilReactW] = T[tDilReact].uav; g_uavOf[nFrameInfoW] = T[tFrameInfo].uav;
        g_uavOf[nSpdAtomicW] = T[tSpdAtomic].uav; g_uavOf[nNewLocksW] = T[tNewLocks].uav; g_uavOf[nShadingW] = T[tShading].uav;
        g_uavOf[nFarDepthW] = T[tInterm].uav; g_uavOf[nFarMip1W] = T[tFarMip1].uav; g_uavOf[nCurLumaW] = T[curLuma].uav;
        g_uavOf[nLumaInstW] = T[tInterm].uav;
        {   // mips past the end of a small chain alias the last one (the shaders do not write them: mips constant)
            const int last = T[tSpdMips].mips >= 6 ? 5 : T[tSpdMips].mips >= 1 ? (int)T[tSpdMips].mips - 1 : 0;
            for (int m = 0; m < 6; ++m) g_uavOf[nSpdMip0W + m] = T[tSpdMips].mip[m < last ? m : last];
        }

        // ---- clears
        if (g_first) { ClearF(imm, T[tAccum1].uav, 0); ClearF(imm, T[tAccum2].uav, 0); ClearF(imm, T[tLuma1].uav, 0); ClearF(imm, T[tLuma2].uav, 0); }
        if (reset) { ClearF(imm, T[accSrv].uav, 0); ClearF(imm, T[tFrameInfo].uav, -1.0f, 1.0f, 0, 0); }
        for (UINT m = 0; m < T[tSpdMips].mips && m < 6; ++m) ClearF(imm, T[tSpdMips].mip[m], 0); // also on reset in the original
        ClearU(imm, T[tRecon].uav, inv ? 0u : 0x3F800000u); // nearest depth via atomic max (reversed) / min (standard)
        ClearU(imm, T[tSpdAtomic].uav, 0);
        g_first = g_reset = false;

        // ---- passes
        const UINT sx = (in.renderW + 7) / 8, sy = (in.renderH + 7) / 8, dx = (ow + 7) / 8, dy = (oh + 7) / 8;
        const UINT hx = ((UINT)(in.renderW * 0.5f) + 7) / 8, hy = ((UINT)(in.renderH * 0.5f) + 7) / 8;
        RunPass(imm, kPrepInputs, inv, sx, sy);
        RunPass(imm, kLumaPyr, inv, gx, gy);
        RunPass(imm, kShadePyr, inv, gx, gy);
        RunPass(imm, kShade, inv, hx, hy);
        RunPass(imm, kPrepReact, inv, sx, sy);
        RunPass(imm, kLumaInst, inv, sx, sy);
        RunPass(imm, sharpen ? kAccumSharp : kAccum, inv, dx, dy);
        if (sharpen) RunPass(imm, kRcas, inv, (ow + 15) / 16, (oh + 15) / 16);
        imm->CSSetShader(nullptr, nullptr, 0);
        TimeEnd(imm, tq);
        g_frameIdx = (g_frameIdx + 1) % 16;
        g_outValid = true;
        if (g_nEval++ < 3 || in.reset)
            Log("FSR (built-in): evaluate #%llu %ux%u -> %ux%u jitter (%.3f, %.3f) reset %d dt %.1f ms%s%s", g_nEval, in.renderW, in.renderH, ow, oh,
                jx, jy, (int)in.reset, dtMs, inv ? ", reversed depth" : "", linearise ? ", sRGB input linearised" : "");
        char gpu[48] = "";
        const float ms = g_avgMs.load(std::memory_order_relaxed);
        if (ms >= 0) snprintf(gpu, sizeof(gpu), ", GPU %.2f ms", ms);
        snprintf(g_status, sizeof(g_status), "FSR 3.1.4 (built-in, experimental): %u x %u -> %u x %u%s%s", in.renderW, in.renderH, ow, oh,
                 sharpen || g_motionMoving >= 0 ? ", sharpened" : "", gpu);
        return true;
    });
}

bool Fsr11_Run(ID3D11DeviceContext* imm, ID3D11Resource* output, bool preserveState)
{
    if (g_state != kReady) return false;
    D3D11_TEXTURE2D_DESC od{};
    if (!TexDesc(output, &od) || !Rgba8(od.Format) || od.SampleDesc.Count != 1 || !(od.BindFlags & D3D11_BIND_RENDER_TARGET)) {
        static int logs = 0;
        if (logs++ < 10) Log("FSR (built-in): unexpected output %ux%u fmt %d bind 0x%X - frame left to the game's TAA", od.Width, od.Height, (int)od.Format, od.BindFlags);
        g_outValid = false;
        return false;
    }
    if (od.Width != g_wantOW || od.Height != g_wantOH) {         // first frame, or the target size changed
        if (g_wantOW) Log("FSR (built-in): target size %ux%u -> %ux%u", g_wantOW, g_wantOH, od.Width, od.Height);
        g_wantOW = od.Width; g_wantOH = od.Height;
        g_outValid = false;
        return false;
    }
    if (!g_outValid || g_ow != od.Width || g_oh != od.Height) return false;
    g_outValid = false;
    // render target view of the game's target (cached)
    const bool srgbRtv = od.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (g_rtvRes != output || !g_rtv) {
        SafeRelease(g_rtv); g_rtvRes = nullptr;
        D3D11_RENDER_TARGET_VIEW_DESC rd{}; rd.Format = od.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM : od.Format;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(g_dev->CreateRenderTargetView(output, &rd, &g_rtv))) { Log("FSR (built-in): render target view of the output failed"); return false; }
        g_rtvRes = output; g_rtvSrgb = srgbRtv;
    }
    const UINT cbv[4] = { (g_outSrgbEncode && !g_rtvSrgb) ? 1u : 0u, 0, 0, 0 };
    return InPrivateState(imm, preserveState, [&]() -> bool {
        imm->UpdateSubresource(g_cbPresent, 0, nullptr, cbv, 0, 0);
        D3D11_VIEWPORT vp{ 0, 0, (float)od.Width, (float)od.Height, 0, 1 };
        imm->OMSetRenderTargets(1, &g_rtv, nullptr);
        imm->RSSetViewports(1, &vp);
        imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        imm->IASetInputLayout(nullptr);
        imm->VSSetShader(g_vs, nullptr, 0);
        imm->PSSetShader(g_ps, nullptr, 0);
        imm->PSSetShaderResources(0, 1, &g_tex[tOut].srv);
        imm->PSSetConstantBuffers(0, 1, &g_cbPresent);
        imm->Draw(3, 0);
        ID3D11ShaderResourceView* nullSrv = nullptr; imm->PSSetShaderResources(0, 1, &nullSrv);
        imm->OMSetRenderTargets(0, nullptr, nullptr);
        // FSR's own dilated motion vectors: UV units like the game's, and still this frame's (the game's may be reused by now)
        if (g_motionMoving >= 0 && !MotionSharp_Run(g_dev, imm, { nullptr, g_tex[tDilMv].t, g_motionRW, g_motionRH, od.Width, od.Height, g_motionStill, g_motionMoving }, output))
            g_motionBroken = true;                              // FSR's own sharpening from the next frame on
        return true;
    });
}

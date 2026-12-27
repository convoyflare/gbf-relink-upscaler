// relink_hook DLSS: NGX DLSS Super Resolution evaluated on the game's immediate context.
//
// Inputs (see relink-dlss-findings.md, "DLSS input conventions"):
//   colour  RGBA8 LDR at render size (copied into our typed texture)
//   depth   R32G8X24 typeless with an R32_FLOAT_X8X24 view -> converted to R32_FLOAT by a fullscreen pass
//   motion  R16G16_FLOAT, UV units, prev = cur - mv          -> MVScale = (-renderW, -renderH), MVLowRes
//   jitter  engine (x, y) = NDC jitter * size / 2, in proj[0][2]/[1][2] with w = -z, so the image moves by (-x, +y)
//           y-down pixels -> DLSS offset (-x, +y) (harness: 2.4x less flicker than (x, -y), sharpest of the 4 signs)
// Inputs are copied at the capture point (right after the TAA draw executes); output goes to our own UAV texture
// and is copied over the game's target at the run point (right after TUP). Optional sharpening ([upscaler]
// dlss_sharpening): AMD's RCAS filter (FidelityFX FSR 1, MIT; the same filter FSR uses) run on that texture before the
// copy, since current DLSS versions no longer sharpen themselves. Everything runs inside a private device-context state (SwapDeviceContextState), so the game's immediate
// context state is untouched whatever ExecuteCommandList restore flag it uses.
#define WIN32_LEAN_AND_MEAN
#include "dlss.h"
#include "verify.h"
#include "overlay.h"
#include "rcas.h"
#include "hdrmod.h"
#include "motionsharp.h"
#include "margin.h"
#include "autores_ctl.h"
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <atomic>
#include <algorithm>
#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers.h"
#include "nvsdk_ngx_helpers_d3d.h"

enum { kNotTried, kReady, kFailed };
static std::atomic<int> g_state{ kNotTried };
static char g_status[200] = "DLSS: not initialised yet";
static ID3D11Device* g_dev = nullptr;
static NVSDK_NGX_Parameter* g_params = nullptr;
static NVSDK_NGX_Handle* g_feature = nullptr;
struct FeatKey { UINT rw, rh, ow, oh; int quality, preset, flags; };

// NVSDK_NGX_DLSS_Hint_Render_Preset_* value -> model and preset, as the menu names them (SDK 310.9.16).
static const char* PresetName(int p)
{
    switch (p) {
    case 0:  return "automatic model";
    case 5:  return "CNN, preset E";
    case 6:  return "CNN, preset F";
    case 10: return "Transformer, preset J";
    case 11: return "Transformer, preset K";
    case 12: return "Transformer 2, preset L";
    case 13: return "Transformer 2, preset M";
    }
    return "unknown preset";
}
static FeatKey g_key{};
static ID3D11Texture2D* g_out = nullptr;      // DLSS output (UAV), output size
static ID3D11Texture2D* g_color = nullptr;    // typed copy of the colour input
static ID3D11Texture2D* g_depth = nullptr;    // R32_FLOAT depth
static ID3D11RenderTargetView* g_depthRtv = nullptr;
static ID3D11Texture2D* g_mv = nullptr;       // R16G16_FLOAT copy of the motion vectors
static UINT g_texRW = 0, g_texRH = 0, g_texOW = 0, g_texOH = 0, g_mvW = 0, g_mvH = 0;
static ID3D11VertexShader* g_vs = nullptr;
static ID3D11PixelShader* g_psDepth = nullptr;
static ID3D11ComputeShader* g_csRcas = nullptr;  // sharpening (null: not available, DLSS output used as is)
static ID3D11Buffer* g_cbRcas = nullptr;
static ID3D11ShaderResourceView* g_outSrv = nullptr;
static ID3D11Texture2D* g_sharp = nullptr;       // sharpened output, output size
static ID3D11UnorderedAccessView* g_sharpUav = nullptr;
static ID3DDeviceContextState* g_ctxState = nullptr;
static int g_depthReversed = -1;               // auto-detected once (-1 unknown)
static LARGE_INTEGER g_lastEval{}, g_qpf{};
static unsigned long long g_nEval = 0;

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

// Driver-side DLSS override (NVIDIA app: "DLSS Override - Model presets"). NGX reports it only through its log, at
// verbose level, when a feature is created, e.g. "Override Reported: ModelPreset, Value: 13, Requested: Yes,
// Applied: Yes". 0 = no override seen; otherwise the NVSDK_NGX_DLSS_Hint_Render_Preset_* value the driver uses.
static std::atomic<int> g_drvPreset{ 0 };
int Dlss_DriverOverridePreset() { return g_drvPreset.load(std::memory_order_relaxed); }

static void NVSDK_CONV NgxLog(const char* msg, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature)
{
    char line[400]; strncpy_s(line, msg, _TRUNCATE);
    for (char* c = line; *c; ++c) if (*c == '\n' || *c == '\r') *c = ' ';
    static int n = 0;
    if (const char* o = strstr(line, "Override Reported: ModelPreset, Value: ")) {
        const int v = atoi(o + 39);
        const bool applied = strstr(o, "Applied: Yes") != nullptr;
        g_drvPreset.store(applied ? v : 0, std::memory_order_relaxed);
        Log("DLSS: the NVIDIA driver %s its own model preset %d (NVIDIA app DLSS override)", applied ? "uses" : "was asked for", v);
        return;
    }
#ifndef RELINK_DEV
    // release: NGX errors only (a DLSS init failure is logged by the mod itself as well). "failed to load NGXCore"
    // is NGX probing the game folder before it finds the driver's copy, and "Feature <x> failed to load from cache"
    // concerns other NGX features - both normal, and they would only alarm someone reading the log.
    if (!strstr(line, "error")) return;
    if (strstr(line, "failed to load NGXCore")) return;
#endif
#ifdef RELINK_DEV
    if (n++ < 3000) Log("NGX: %s", line);
#else
    if (n++ < 200) Log("NGX: %s", line);
#endif
}

static const char* kShaders = R"(
Texture2D<float> tDepth : register(t0);
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float PSDepth(float4 p : SV_Position) : SV_Target { return tDepth.Load(int3(p.xy, 0)); }
)";

// separate source, so a problem here can never stop the depth pass (and DLSS) from compiling
static bool Fail(const char* fmt, ...)
{
    va_list a; va_start(a, fmt); vsnprintf(g_status, sizeof(g_status), fmt, a); va_end(a);
    Log("%s", g_status);
    g_state = kFailed;
    return false;
}

static SRWLOCK g_ngxLock = SRWLOCK_INIT;
NgxGuard::NgxGuard() { AcquireSRWLockExclusive(&g_ngxLock); }
NgxGuard::~NgxGuard() { ReleaseSRWLockExclusive(&g_ngxLock); }

bool Dlss_EnsureInit(ID3D11Device* dev)
{
    if (g_state != kNotTried) return g_state == kReady;
    NgxGuard ngx;
    { wchar_t ev[4]; ev[0] = 0; if (DevEnv(L"RELINK_TEST_FAIL_DLSS", ev, 4) && ev[0] == L'1') return Fail("DLSS: switched off for a test (RELINK_TEST_FAIL_DLSS)");
      if (ev[0] == L'2') return Fail("DLSS: NGX init failed (0x%08X) - NVIDIA RTX GPU and driver required", 0xBAD00001u); } // =2: a real failure's text
    g_dev = dev; g_dev->AddRef();
    QueryPerformanceFrequency(&g_qpf);

    // nvngx_dlss.dll is looked up next to this DLL; it must be NVIDIA-signed (checked in the background at start-up,
    // and locked against changes from then on)
    {
        char why[200];
        const bool ok = Verify_Wait(kVerDlss, why, sizeof(why));
        Log("DLSS: %s", why);
        if (!ok) return Fail("DLSS: not used because %s - reinstall the mod's files", why);
    }
    static const wchar_t* paths[1]; paths[0] = g_dir;
    NVSDK_NGX_FeatureCommonInfo fi{};
    fi.PathListInfo.Path = paths; fi.PathListInfo.Length = 1;
    fi.LoggingInfo.LoggingCallback = &NgxLog;
    // Verbose in every build: the driver's DLSS override is reported only at this level (~850 lines while a feature
    // is created, none per frame; measured with driver 621.1). The release build writes only errors and the override.
    fi.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_VERBOSE;
    fi.LoggingInfo.DisableOtherLoggingSinks = true;
    NVSDK_NGX_Result r = NVSDK_NGX_D3D11_Init_with_ProjectID("6d1b5c7e-1f0a-4c55-9a3e-2b7f4e8d9c01", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0",
                                                            g_dir, dev, &fi);
    if (NVSDK_NGX_FAILED(r)) return Fail("DLSS: NGX init failed (0x%08X) - NVIDIA RTX GPU and driver required", (unsigned)r);
    r = NVSDK_NGX_D3D11_GetCapabilityParameters(&g_params);
    if (NVSDK_NGX_FAILED(r) || !g_params) return Fail("DLSS: NGX capability query failed (0x%08X)", (unsigned)r);
    int avail = 0, needsDriver = 0, initResult = 0;
    NVSDK_NGX_Parameter_GetI(g_params, NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
    NVSDK_NGX_Parameter_GetI(g_params, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
    NVSDK_NGX_Parameter_GetI(g_params, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &initResult);
    if (!avail) return Fail("DLSS: not available (init result 0x%08X%s; %s)", (unsigned)initResult, needsDriver ? ", driver update needed" : "",
                            Hook_WineVersion() ? "under Proton DLSS needs an NVIDIA GPU and the launch option PROTON_ENABLE_NVAPI=1"
                                               : "is nvngx_dlss.dll in the game folder?");

    ID3DBlob* b = nullptr; ID3DBlob* err = nullptr;
    if (FAILED(D3DCompile(kShaders, strlen(kShaders), "relink_dlss", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &b, &err)))
        return Fail("DLSS: VS compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
    dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_vs); b->Release();
    if (FAILED(D3DCompile(kShaders, strlen(kShaders), "relink_dlss", nullptr, nullptr, "PSDepth", "ps_5_0", 0, 0, &b, &err)))
        return Fail("DLSS: PS compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
    dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_psDepth); b->Release();
    // sharpening is optional: if it cannot be set up, DLSS still runs (without it)
    if (SUCCEEDED(D3DCompile(RcasSource().c_str(), RcasSource().size(), "relink_dlss_rcas", nullptr, nullptr, "CSRcas", "cs_5_0", 0, 0, &b, &err))) {
        dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_csRcas); b->Release();
        D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (!g_csRcas || FAILED(dev->CreateBuffer(&bd, nullptr, &g_cbRcas))) SafeRelease(g_csRcas);
    } else {
        Log("DLSS: sharpening shader compile failed (sharpening unavailable): %s", err ? (const char*)err->GetBufferPointer() : "?");
        SafeRelease(err);
    }

    ID3D11Device1* d1 = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&d1))) return Fail("DLSS: no ID3D11Device1");
    D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel(), chosen;
    HRESULT hr = d1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &chosen, &g_ctxState);
    d1->Release();
    if (FAILED(hr)) return Fail("DLSS: CreateDeviceContextState failed 0x%08X", hr);

    g_state = kReady;
    snprintf(g_status, sizeof(g_status), "DLSS: ready (waiting for the first frame)");
    Log("DLSS: NGX initialised, DLSS available (driver ok)");
    {   // test switch: NGX's accepted render-size range per quality value for common and unusual screens (ultrawide, above 4K)
        wchar_t ev[4];
        if (DevEnv(L"RELINK_TEST_DLSSRANGES", ev, 4) && ev[0] == L'1') {
            static const UINT outs[][2] = { { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 }, { 2560, 1080 }, { 3440, 1440 }, { 5120, 1440 }, { 5120, 2160 }, { 5120, 2880 }, { 7680, 4320 } };
            static const int qs[] = { NVSDK_NGX_PerfQuality_Value_DLAA, NVSDK_NGX_PerfQuality_Value_MaxQuality, NVSDK_NGX_PerfQuality_Value_Balanced, NVSDK_NGX_PerfQuality_Value_MaxPerf, NVSDK_NGX_PerfQuality_Value_UltraPerformance };
            for (auto& o : outs) for (int q : qs) {
                unsigned oW = 0, oH = 0, xW = 0, xH = 0, nW = 0, nH = 0; float sh = 0;
                const NVSDK_NGX_Result rr = NGX_DLSS_GET_OPTIMAL_SETTINGS(g_params, o[0], o[1], (NVSDK_NGX_PerfQuality_Value)q, &oW, &oH, &xW, &xH, &nW, &nH, &sh);
                Log("DLSS range test: %ux%u quality %d -> optimal %ux%u, accepted %ux%u .. %ux%u (0x%08X)", o[0], o[1], q, oW, oH, nW, nH, xW, xH, (unsigned)rr);
            }
        }
    }
    return true;
}

static std::atomic<bool> g_aside{ false }, g_newHistory{ false };
bool Dlss_Ready() { return g_state == kReady && !g_aside; }
void Dlss_StepAside(bool on)                     // not on the threads that draw or show
{
    static ULONGLONG since = 0; static bool was = false;
    if (on == g_aside) return;
    const bool ready = g_state == kReady;        // before DLSS has started too: it may start and draw its first frame in the meantime
    if (on) since = GetTickCount64(), was = ready;
    else { g_newHistory = true; if (was || ready) Log("DLSS: stepped aside for %llu ms, the game's TAA showed the picture", GetTickCount64() - since); }
    g_aside = on;
    if (on && ready) Sleep(20);                  // a frame that is about to take the lock comes first
}
bool Dlss_Failed() { return g_state == kFailed; }
bool Dlss_Aside() { return g_aside; }
bool Dlss_Tried() { return g_state != kNotTried; }

void Dlss_ReleaseFeature()
{
    NgxGuard ngx;
    if (g_feature) { NVSDK_NGX_D3D11_ReleaseFeature(g_feature); g_feature = nullptr; Log("DLSS: feature released"); }
    g_key = {};
    MotionSharp_Release();
    SafeRelease(g_outSrv); SafeRelease(g_sharpUav); SafeRelease(g_sharp);
    SafeRelease(g_out); SafeRelease(g_color); SafeRelease(g_depthRtv); SafeRelease(g_depth); SafeRelease(g_mv);
    g_texRW = g_texRH = g_texOW = g_texOH = g_mvW = g_mvH = 0;
    if (g_state == kReady) snprintf(g_status, sizeof(g_status), "DLSS: ready (idle)");
}

void Dlss_GetStatus(char* buf, size_t n) { strncpy_s(buf, n, g_status, _TRUNCATE); }

static ID3D11Texture2D* MakeTex(UINT w, UINT h, DXGI_FORMAT f, UINT bind)
{
    D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = f;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = bind;
    ID3D11Texture2D* t = nullptr;
    HRESULT hr = g_dev->CreateTexture2D(&d, nullptr, &t);
    if (FAILED(hr)) Log("DLSS: CreateTexture2D %ux%u fmt %d failed 0x%08X", w, h, (int)f, hr);
    return t;
}

static bool Rgba8(DXGI_FORMAT f) { return (f >= DXGI_FORMAT_R8G8B8A8_TYPELESS && f <= DXGI_FORMAT_R8G8B8A8_SINT) || HdrMod_Is16(f); } // 16-bit: hdrmod.h

static bool TexDesc(ID3D11Resource* r, D3D11_TEXTURE2D_DESC* d)
{
    ID3D11Texture2D* t = nullptr;
    if (!r || FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) return false;
    t->GetDesc(d); t->Release();
    return true;
}

static int QualityFor(int mode, double ratio)
{
    switch (mode) {
    case kDlssDLAA: return NVSDK_NGX_PerfQuality_Value_DLAA;
    case kDlssQuality: return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    case kDlssBalanced: return NVSDK_NGX_PerfQuality_Value_Balanced;
    case kDlssPerformance: return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    case kDlssUltraPerf: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    default: // custom: nearest standard mode
        return ratio >= 0.99 ? NVSDK_NGX_PerfQuality_Value_DLAA : ratio >= 0.62 ? NVSDK_NGX_PerfQuality_Value_MaxQuality :
               ratio >= 0.54 ? NVSDK_NGX_PerfQuality_Value_Balanced : ratio >= 0.42 ? NVSDK_NGX_PerfQuality_Value_MaxPerf :
               NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    }
}

// Majority vote on the converted depth: perspective depth is mostly near 1 (standard) or near 0 (reversed).
static void DetectDepthDirection(ID3D11DeviceContext* ctx, UINT w, UINT h)
{
    D3D11_TEXTURE2D_DESC d{}; g_depth->GetDesc(&d);
    UINT rows = h / 2;
    d.Height = rows; d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &st))) return;
    D3D11_BOX box{ 0, 0, 0, w, rows, 1 };
    ctx->CopySubresourceRegion(st, 0, 0, 0, 0, g_depth, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        unsigned long long lo = 0, hi = 0, zero = 0, one = 0;
        for (UINT y = 0; y < rows; y += 4) {
            const float* row = (const float*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch);
            for (UINT x = 0; x < w; x += 4) { float v = row[x]; (v < 0.5f ? lo : hi)++; zero += v == 0.0f; one += v == 1.0f; }
        }
        ctx->Unmap(st, 0);
        g_depthReversed = lo > hi ? 1 : 0;
        Log("DLSS: depth direction auto-detect (top half, 1/16 sampled): <0.5 %llu, >=0.5 %llu, ==0 %llu, ==1 %llu -> %s",
            lo, hi, zero, one, g_depthReversed ? "REVERSED (near=1, far=0)" : "standard (near=0, far=1)");
    }
    st->Release();
}

// The last capture (inputs already copied into g_color / g_depth / g_mv).
static struct { bool valid; UINT rw, rh, renderW, renderH; float jx, jy; bool reset; } g_cap{};

// RCAS over g_out into g_sharp (output size). pct 1..100 maps like FSR's slider: stops = 2 - 2 * pct / 100,
// sharpness = exp2(-stops) (0.25 .. 1). False: not available (the caller copies g_out unsharpened).
static bool Sharpen(ID3D11DeviceContext* imm, UINT ow, UINT oh, int pct)
{
    if (!g_csRcas || !g_cbRcas) return false;
    if (!g_sharp) {
        g_sharp = MakeTex(ow, oh, HdrMod_Format(), D3D11_BIND_UNORDERED_ACCESS);
        if (g_sharp) g_dev->CreateUnorderedAccessView(g_sharp, nullptr, &g_sharpUav);
        if (g_out) g_dev->CreateShaderResourceView(g_out, nullptr, &g_outSrv);
        if (!g_sharp || !g_sharpUav || !g_outSrv) {
            SafeRelease(g_outSrv); SafeRelease(g_sharpUav); SafeRelease(g_sharp);
            SafeRelease(g_csRcas); // do not retry every frame
            Log("DLSS: sharpening textures could not be created - sharpening off");
            return false;
        }
        Log("DLSS: sharpening texture %ux%u", ow, oh);
    }
    struct { float sharp; UINT w, h; float pad; } cb{ exp2f(-(2.0f - 2.0f * pct / 100.0f)), ow, oh, 0 };
    imm->UpdateSubresource(g_cbRcas, 0, nullptr, &cb, 0, 0);
    imm->CSSetShader(g_csRcas, nullptr, 0);
    imm->CSSetConstantBuffers(0, 1, &g_cbRcas);
    { ID3D11UnorderedAccessView* none[8] = {}; imm->CSSetUnorderedAccessViews(0, 8, none, nullptr); } // NGX may leave g_out bound as a UAV
    imm->CSSetShaderResources(0, 1, &g_outSrv);
    imm->CSSetUnorderedAccessViews(0, 1, &g_sharpUav, nullptr);
    imm->Dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
    ID3D11ShaderResourceView* ns = nullptr; ID3D11UnorderedAccessView* nu = nullptr; ID3D11Buffer* nb = nullptr;
    imm->CSSetShaderResources(0, 1, &ns); imm->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
    imm->CSSetConstantBuffers(0, 1, &nb); imm->CSSetShader(nullptr, nullptr, 0);
    return true;
}

// Runs fn inside our private device-context state, so the game's immediate-context state is untouched; or, when
// the state does not need keeping, directly followed by ClearState. (SwapDeviceContextState makes the runtime
// rewrite immediate-context vtable slots - ExecuteCommandList included - which can let the game's next
// ExecuteCommandList bypass the hook, so it is only used when required.)
template <class F> static bool InPrivateState(ID3D11DeviceContext* imm, bool preserve, F fn)
{
    if (!preserve) { bool ok = fn(); imm->ClearState(); return ok; }
    ID3D11DeviceContext1* c1 = nullptr;
    if (FAILED(imm->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1))) return Fail("DLSS: no ID3D11DeviceContext1");
    ID3DDeviceContextState* prev = nullptr;
    c1->SwapDeviceContextState(g_ctxState, &prev);
    bool ok = fn();
    c1->SwapDeviceContextState(prev, nullptr);
    if (prev) prev->Release();
    c1->Release();
    return ok;
}

bool Dlss_Capture(ID3D11DeviceContext* imm, const DlssCapture& in, bool preserve)
{
    if (!Dlss_Ready()) return false;
    g_cap.valid = false;
    D3D11_TEXTURE2D_DESC cd{}, md{};
    if (!TexDesc(in.color, &cd) || !TexDesc(in.motion, &md)) return false;
    if (!Rgba8(cd.Format) || cd.Width < in.renderW || cd.Height < in.renderH) {
        static int logs = 0;
        if (logs++ < 10) Log("DLSS: unexpected colour input %ux%u fmt %d (render %ux%u) - frame left to the game's TAA", cd.Width, cd.Height, (int)cd.Format, in.renderW, in.renderH);
        return false;
    }
    // render size can change every frame (mode switch, engine reset): the inputs are kept at the texture size, or with
    // automatic resolution at the largest render size, so the feature is created once (only the subrect changes)
    const UINT sw = cd.Width, sh = cd.Height;
    const bool fixedMax = Overlay_AutoRes() && in.maxW >= sw && in.maxH >= sh;
    const UINT rw = fixedMax ? in.maxW : sw, rh = fixedMax ? in.maxH : sh;
    const UINT mw = fixedMax && in.maxW > md.Width ? in.maxW : md.Width, mh = fixedMax && in.maxH > md.Height ? in.maxH : md.Height;
    return InPrivateState(imm, preserve, [&]() -> bool {
        if (g_texRW != rw || g_texRH != rh || !g_mv || g_mvW != mw || g_mvH != mh) {
            SafeRelease(g_color); SafeRelease(g_depthRtv); SafeRelease(g_depth); SafeRelease(g_mv);
            g_color = MakeTex(rw, rh, HdrMod_Format(), D3D11_BIND_SHADER_RESOURCE);
            g_depth = MakeTex(rw, rh, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
            if (g_depth) g_dev->CreateRenderTargetView(g_depth, nullptr, &g_depthRtv);
            g_mv = MakeTex(mw, mh, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE);
            g_texRW = rw; g_texRH = rh; g_mvW = mw; g_mvH = mh;
            Log("DLSS: input textures %ux%u (motion %ux%u fmt %d, colour fmt %d)%s", rw, rh, mw, mh, (int)md.Format, (int)cd.Format, fixedMax ? ", largest size for automatic resolution" : "");
        }
        if (!g_color || !g_depthRtv || !g_mv) return Fail("DLSS: texture allocation failed");
#ifdef RELINK_DEV
        TestBeside(imm, g_color, rw, rh, in.renderW, in.renderH, 0xFFFF00FF); TestBeside(imm, g_depth, rw, rh, in.renderW, in.renderH, 0x3C23D70A); TestBeside(imm, g_mv, mw, mh, in.renderW, in.renderH, 0xB2663266);
#endif
        imm->CopySubresourceRegion(g_color, 0, 0, 0, 0, in.color, 0, nullptr);
        imm->CopySubresourceRegion(g_mv, 0, 0, 0, 0, in.motion, 0, nullptr);
        // depth R32G8X24 -> R32_FLOAT
        D3D11_VIEWPORT vp{ 0, 0, (float)sw, (float)sh, 0, 1 };
        imm->OMSetRenderTargets(1, &g_depthRtv, nullptr);
        imm->RSSetViewports(1, &vp);
        imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        imm->IASetInputLayout(nullptr);
        imm->VSSetShader(g_vs, nullptr, 0);
        imm->PSSetShader(g_psDepth, nullptr, 0);
        imm->PSSetShaderResources(0, 1, &in.depthSrv);
        imm->Draw(3, 0);
        ID3D11ShaderResourceView* nullSrv = nullptr; imm->PSSetShaderResources(0, 1, &nullSrv);
        imm->OMSetRenderTargets(0, nullptr, nullptr);
        if (g_depthReversed < 0) DetectDepthDirection(imm, sw, sh);
        g_cap.rw = rw; g_cap.rh = rh; g_cap.renderW = in.renderW; g_cap.renderH = in.renderH;
        g_cap.jx = in.jitterX; g_cap.jy = in.jitterY; g_cap.reset |= in.reset; // stays until a frame with it was upscaled
        g_cap.valid = true;
        return true;
    });
}

// Automatic resolution: DLSS accepts a render size (subrect) only within the min..max range of the quality value the
// feature was created with; outside it the evaluate fails with 0xBAD00005 (seen in the fake game: 768x432 in a Quality
// feature for 1920x1080 output). This asks NGX for each quality value's range (logged once per output size) and picks
// the highest-quality value whose range covers automatic resolution's lowest and highest render size; failing that,
// among the values that reach the highest size, the one that goes lowest. Measured (fake game, 1920x1080 output,
// driver 621.01): Quality, Balanced and Performance accept 960x540 .. 1920x1080, Ultra Performance only 640x360,
// DLAA 1901x1069 .. 1920x1080 - so one feature covers 50 .. 100 %. The chosen range is reported to autores.cpp
// (Dlss_AutoRange), which stays inside it; a size outside it is not evaluated (that frame keeps the game's TAA).
static std::atomic<float> g_autoMinS{ 0.0f }, g_autoMaxS{ 0.0f };
static std::atomic<unsigned> g_autoMinW{ 0 }, g_autoMaxW{ 0 }, g_autoMinH{ 0 }, g_autoMaxH{ 0 };
bool Dlss_AutoRange(double* minScale, double* maxScale)
{
    const float a = g_autoMinS.load(), b = g_autoMaxS.load();
    if (a <= 0 || b <= 0) return false;
    *minScale = a; *maxScale = b;
    return true;
}
static int AutoQuality(UINT ow, UINT oh)
{
    int tgt = 0, minPct = 50, maxPct = 100; double start = 1;
    Overlay_AutoResConfig(&tgt, &minPct, &maxPct, &start);
    static UINT cW = 0, cH = 0; static int cMin = -1, cMax = -1, cBest = NVSDK_NGX_PerfQuality_Value_MaxQuality;
    if (cW == ow && cH == oh && cMin == minPct && cMax == maxPct) return cBest; // asked again only when something changed
    cW = ow; cH = oh; cMin = minPct; cMax = maxPct;
    auto px = [](UINT full, int pct) { return (UINT)(int)(full * pct / 100.0 + 0.5) & ~1u; };
    const UINT needMinW = px(ow, minPct), needMaxW = px(ow, maxPct), needMinH = px(oh, minPct), needMaxH = px(oh, maxPct);
    static const int order[] = { NVSDK_NGX_PerfQuality_Value_MaxQuality, NVSDK_NGX_PerfQuality_Value_Balanced, NVSDK_NGX_PerfQuality_Value_MaxPerf,
                                 NVSDK_NGX_PerfQuality_Value_UltraPerformance, NVSDK_NGX_PerfQuality_Value_DLAA };
    static UINT loggedW = 0, loggedH = 0;
    const bool log = loggedW != ow || loggedH != oh;
    loggedW = ow; loggedH = oh;
    int best = -1, lowest = -1; UINT bestMin = 0, bestMax = 0, bestMinH = 0, bestMaxH = 0, lowMin = ~0u, lowMax = 0, lowMinH = 0, lowMaxH = 0, widest = 0;
    for (int q : order) {
        unsigned optW = 0, optH = 0, maxW = 0, maxH = 0, minW = 0, minH = 0; float sh = 0;
        const NVSDK_NGX_Result r = NGX_DLSS_GET_OPTIMAL_SETTINGS(g_params, ow, oh, (NVSDK_NGX_PerfQuality_Value)q, &optW, &optH, &maxW, &maxH, &minW, &minH, &sh);
        if (NVSDK_NGX_FAILED(r) || !minW || !maxW) { if (log) Log("DLSS: size range for quality %d at %ux%u not available (0x%08X)", q, ow, oh, (unsigned)r); continue; }
        if (log) Log("DLSS: quality %d at %ux%u: optimal %ux%u, accepted %ux%u .. %ux%u", q, ow, oh, optW, optH, minW, minH, maxW, maxH);
        // both sides: on ultrawide screens width and height ranges need not scale the same way
        if (best < 0 && minW <= needMinW && maxW >= needMaxW && minH <= needMinH && maxH >= needMaxH) { best = q; bestMin = minW; bestMax = maxW; bestMinH = minH; bestMaxH = maxH; }
        // fallback: reach the highest size (or as high as any value reaches), then go as low as possible
        if (maxW > widest || (maxW == widest && minW < lowMin)) { lowest = q; lowMin = minW; lowMax = maxW; lowMinH = minH; lowMaxH = maxH; widest = maxW; }
    }
    if (best < 0 && lowest >= 0) { best = lowest; bestMin = lowMin; bestMax = lowMax; bestMinH = lowMinH; bestMaxH = lowMaxH; }
    if (best < 0) { g_autoMinS = 0; g_autoMaxS = 0; g_autoMinW = 0; g_autoMaxW = 0; return cBest = NVSDK_NGX_PerfQuality_Value_MaxQuality; }
    g_autoMinW = bestMin; g_autoMaxW = bestMax;
    double lo = 0, hi = 0;
    if (!AutoResRange(ow, oh, bestMin, bestMinH, bestMax, bestMaxH, &lo, &hi)) { // no step fits (not seen): the tighter of the two sides
        lo = (std::max)((double)bestMin / ow, (double)bestMinH / oh); hi = (std::min)((double)bestMax / ow, (double)bestMaxH / oh);
    }
    g_autoMinS = (float)lo; g_autoMaxS = (float)hi;
    g_autoMinH = bestMinH; g_autoMaxH = bestMaxH;
    if (log) Log("DLSS: automatic resolution uses quality %d (accepts %u..%u px wide; wanted %u..%u), steps %.1f%% to %.1f%%", best, bestMin, bestMax, needMinW, needMaxW, lo * 100, hi * 100);
    return cBest = best;
}

// The menu's Automatic model. Preset K (Transformer) in two cases, else 0 = NVIDIA's own choice:
// - automatic resolution: NVIDIA's choice depends on the quality value, which automatic resolution picks for its size
//   range: keep the model NVIDIA's guide names for Quality, as the menu's default would give
// - RTX 20 / 30: NVIDIA's choice at Performance / Ultra Performance is the heavier Transformer 2 (presets M / L)
int Dlss_AutoPreset() { return Overlay_AutoRes() || Hook_OlderRtx() ? NVSDK_NGX_DLSS_Hint_Render_Preset_K : 0; }

bool Dlss_Run(ID3D11DeviceContext* imm, ID3D11Resource* output, bool preserve)
{
    if (!Dlss_Ready() || !g_cap.valid) return false;
    NgxGuard ngx;
    g_cap.valid = false; // one evaluate per capture
    D3D11_TEXTURE2D_DESC od{};
    if (!TexDesc(output, &od) || !Rgba8(od.Format) || od.Width < g_cap.renderW || od.Height < g_cap.renderH) {
        static int logs = 0;
        if (logs++ < 10) Log("DLSS: unexpected output %ux%u fmt %d (render %ux%u) - frame left to the game's TAA", od.Width, od.Height, (int)od.Format, g_cap.renderW, g_cap.renderH);
        return false;
    }
    const UINT ow = od.Width, oh = od.Height, rw = g_cap.rw, rh = g_cap.rh;
    DlssCalib cal{}; Overlay_GetDlssCalib(&cal);
    const int mode = Overlay_DlssMode();
    // automatic resolution: one quality value for every size, so a size change does not re-create the feature
    const bool autoRes = Overlay_AutoRes();
    const int quality = autoRes ? AutoQuality(ow, oh) : QualityFor(mode, (double)g_cap.renderW / ow);
    const int chosen = Overlay_DlssPresetValue(), preset = chosen ? chosen : Dlss_AutoPreset();
    const int sharpPct = Overlay_DlssSharpenPct();
    return InPrivateState(imm, preserve, [&]() -> bool {
        if (g_texOW != ow || g_texOH != oh || !g_out) {
            SafeRelease(g_outSrv); SafeRelease(g_sharpUav); SafeRelease(g_sharp); // recreated at the new size when used
            SafeRelease(g_out);
            g_out = MakeTex(ow, oh, HdrMod_Format(), D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
            g_texOW = ow; g_texOH = oh;
            Log("DLSS: output texture %ux%u (target fmt %d)", ow, oh, (int)od.Format);
        }
        if (!g_out) return Fail("DLSS: texture allocation failed");
        bool reversed = cal.depthMode == 2 || (cal.depthMode == 0 && g_depthReversed == 1);
        int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | (reversed ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0);
        FeatKey key{ rw, rh, ow, oh, quality, preset, flags };
        if (!g_feature || memcmp(&key, &g_key, sizeof(key)) != 0) {
            if (g_feature) { NVSDK_NGX_D3D11_ReleaseFeature(g_feature); g_feature = nullptr; }
            const char* presetKeys[] = { NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
                                         NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
                                         NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality };
            for (auto k : presetKeys) NVSDK_NGX_Parameter_SetUI(g_params, k, (unsigned)preset);
            NVSDK_NGX_DLSS_Create_Params cp{};
            cp.Feature.InWidth = rw; cp.Feature.InHeight = rh; cp.Feature.InTargetWidth = ow; cp.Feature.InTargetHeight = oh;
            cp.Feature.InPerfQualityValue = (NVSDK_NGX_PerfQuality_Value)quality;
            cp.InFeatureCreateFlags = flags;
            NVSDK_NGX_Result r = NGX_D3D11_CREATE_DLSS_EXT(imm, &g_feature, g_params, &cp);
            if (NVSDK_NGX_FAILED(r) || !g_feature) return Fail("DLSS: CreateFeature %ux%u -> %ux%u quality %d failed (0x%08X)", rw, rh, ow, oh, quality, (unsigned)r);
            g_key = key;
            Log("DLSS: feature created %ux%u -> %ux%u, quality %d, preset %d (%s), flags 0x%X", rw, rh, ow, oh, quality, preset, PresetName(preset), flags);
        }
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        float dt = g_lastEval.QuadPart ? (float)((now.QuadPart - g_lastEval.QuadPart) * 1000.0 / g_qpf.QuadPart) : 16.7f;
        g_lastEval = now;
        float jx = -g_cap.jx, jy = g_cap.jy; // engine NDC jitter (w = -z projection) -> image shift in y-down pixels
        if (cal.flipJitX) jx = -jx;
        if (cal.flipJitY) jy = -jy;
        if (cal.noJitter) jx = jy = 0;
        if (autoRes && g_autoMinW && (g_cap.renderW < g_autoMinW || g_cap.renderW > g_autoMaxW || g_cap.renderH < g_autoMinH || g_cap.renderH > g_autoMaxH)) {
            static int logs = 0; // the engine reached a size this feature does not accept: no evaluate (it would fail)
            if (logs++ < 10) Log("DLSS: render size %ux%u outside the automatic-resolution range %u..%u px wide - frame left to the game's TAA", g_cap.renderW, g_cap.renderH, g_autoMinW.load(), g_autoMaxW.load());
            Hook_UpscalerCannot(); return false;
        }
        NVSDK_NGX_D3D11_DLSS_Eval_Params ep{};
        ep.Feature.pInColor = g_color; ep.Feature.pInOutput = g_out;
        ep.pInDepth = g_depth; ep.pInMotionVectors = g_mv;
        ep.InJitterOffsetX = jx; ep.InJitterOffsetY = jy;
        ep.InRenderSubrectDimensions.Width = g_cap.renderW; ep.InRenderSubrectDimensions.Height = g_cap.renderH;
        ep.InReset = g_newHistory.exchange(false) || g_cap.reset ? 1 : 0;
        ep.InMVScaleX = (cal.flipMvX ? 1.0f : -1.0f) * (float)g_cap.renderW;
        ep.InMVScaleY = (cal.flipMvY ? 1.0f : -1.0f) * (float)g_cap.renderH;
        ep.InPreExposure = 1.0f; ep.InExposureScale = 1.0f;
        ep.InFrameTimeDeltaInMsec = dt;
        NVSDK_NGX_Result r = NGX_D3D11_EVALUATE_DLSS_EXT(imm, g_feature, g_params, &ep);
        if (NVSDK_NGX_FAILED(r)) return Fail("DLSS: evaluate failed (0x%08X)", (unsigned)r);
        const int movingPct = Overlay_MovingSharpenPct();
        if (movingPct < 0 || movingPct == sharpPct) MotionSharp_Release(); // not in use: give its textures back
        const bool byMotion = movingPct >= 0 && movingPct != sharpPct &&
            MotionSharp_Run(g_dev, imm, { g_out, g_mv, g_cap.renderW, g_cap.renderH, ow, oh, sharpPct, movingPct }, output);
        const bool sharpened = byMotion || (sharpPct > 0 && Sharpen(imm, ow, oh, sharpPct));
        if (!byMotion) imm->CopySubresourceRegion(output, 0, 0, 0, 0, sharpened ? g_sharp : g_out, 0, nullptr);
        {   static int lastLogged = -1;
            const int shownPct = sharpened ? sharpPct : 0;
            if (shownPct != lastLogged) { if (shownPct) Log("DLSS: sharpening on, %d%%", shownPct); else Log("DLSS: sharpening off"); lastLogged = shownPct; } }
        if (g_nEval++ < 3 || g_cap.reset)
            Log("DLSS: evaluate #%llu %ux%u -> %ux%u jitter (%.3f, %.3f) reset %d dt %.1f ms", g_nEval, g_cap.renderW, g_cap.renderH, ow, oh, jx, jy, (int)g_cap.reset, dt);
        g_cap.reset = false;
        static const char* const modeNames[] = { "DLAA", "Quality", "Balanced", "Performance", "Ultra Performance", "Custom" };
        const int drv = Dlss_DriverOverridePreset();
        snprintf(g_status, sizeof(g_status), "DLSS active: %u x %u -> %u x %u (%s, %s%s%s)", g_cap.renderW, g_cap.renderH, ow, oh,
                 autoRes ? "Automatic resolution" : modeNames[mode < 0 || mode > 5 ? 5 : mode], PresetName(drv ? drv : preset), reversed ? ", reversed depth" : "", sharpened ? ", sharpened" : "");
        return true;
    });
}

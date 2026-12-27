// relink_hook XeSS: Intel XeSS Super Resolution through its D3D12 API (libxess.dll from the XeSS SDK 3.0.2, XeSS-SR
// 2.0.2, next to dinput8.dll), run on a private D3D12 device on the game's adapter. Intel's D3D11 XeSS
// (libxess_dx11.dll) is limited to Intel Arc GPUs; the D3D12 one runs on any GPU with Shader Model 6.4 and DP4a.
//
// Inputs are the same as DLSS / FSR (see dlss.cpp header):
//   colour  RGBA8 LDR at render size                          -> XESS_INIT_FLAG_LDR_INPUT_COLOR, exposure 1
//   depth   R32_FLOAT_X8X24 view, converted to R32_FLOAT by a fullscreen pass on the D3D11 side
//   motion  R16G16_FLOAT, UV units, prev = cur - mv, render size -> low-res motion vectors, velocity scale -render size
//   jitter  engine (x, y) -> (-x, +y) pixels, the same offset as DLSS / FSR (XeSS's convention matches FSR's:
//           projection [2][0] += 2 Jx / w, [2][1] -= 2 Jy / h)
// Per frame (immediate context, in execution order), like the AMD FSR runtime path in fsr.cpp:
//   capture point: D3D11 copies colour/motion and converts depth into textures shared with D3D12
//   run point:     D3D11 Signal(v1) + Flush -> D3D12 queue Wait(v1), XeSS execute, Signal(v2) -> D3D11 Wait(v2),
//                  optional RCAS sharpening on the D3D11 side, copy over the game's target
// The XeSS quality setting is chosen per output size from the render size: the setting whose allowed input range
// (xessGetOptimalInputResolution min..max) contains it, closest to its optimal size. With automatic resolution one setting
// stays for all of its steps (AutoQuality), and the input textures stay at the largest render size: a step makes nothing anew.
#define WIN32_LEAN_AND_MEAN
#include "xess.h"
#include "overlay.h"
#include "verify.h"
#include "rcas.h"
#include "hdrmod.h"
#include "motionsharp.h"
#include "margin.h"
#include "autores_ctl.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <atomic>
#include <utility>
#define XESS_TYPES_ONLY // functions come from GetProcAddress, never from an import library
#include "xess/xess.h"
#include "xess/xess_d3d12.h"

enum { kNotTried, kReady, kFailed };
static int g_state = kNotTried;
static char g_status[220] = "XeSS: not initialised yet";

// D3D11 side
static ID3D11Device* g_dev = nullptr;
static ID3D11Device5* g_dev5 = nullptr;
static ID3D11DeviceContext4* g_imm4 = nullptr;
static ID3D11Fence* g_fence11 = nullptr;
static ID3D11VertexShader* g_vs = nullptr;
static ID3D11PixelShader* g_psDepth = nullptr;
static ID3D11Buffer* g_cbDepth = nullptr;       // the last column and row of the picture (margin.h)
static UINT g_depthLast[2] = {};                 // what is in it
static ID3D11ComputeShader* g_csRcas = nullptr;
static ID3D11Buffer* g_cbRcas = nullptr;
static ID3DDeviceContextState* g_ctxState = nullptr;
// D3D12 side
static ID3D12Device* g_d12 = nullptr;
static ID3D12CommandQueue* g_q = nullptr;
static constexpr int kAllocs = 3;
static ID3D12CommandAllocator* g_alloc[kAllocs] = {};
static UINT64 g_allocFence[kAllocs] = {};
static int g_allocIdx = 0;
static ID3D12GraphicsCommandList* g_cl = nullptr;
static ID3D12Fence* g_fence12 = nullptr;
static UINT64 g_fenceVal = 0;
static HANDLE g_fenceEvent = nullptr;
// XeSS's own GPU time on the D3D12 queue: two timestamps per allocator slot, read when the slot is reused
static ID3D12QueryHeap* g_tsHeap = nullptr;
static ID3D12Resource* g_tsBuf = nullptr;          // readback, kAllocs * 2 UINT64
static UINT64 g_tsFreq = 0;
static bool g_tsPending[3] = {};
static double g_tsSumMs = 0; static int g_tsN = 0;
static float g_xessMs = 0;                          // average of the last 60 frames
// libxess.dll
static HMODULE g_xessDll = nullptr;
using PfnCreate = xess_result_t (*)(ID3D12Device*, xess_context_handle_t*);
using PfnInit = xess_result_t (*)(xess_context_handle_t, const xess_d3d12_init_params_t*);
using PfnExecute = xess_result_t (*)(xess_context_handle_t, ID3D12GraphicsCommandList*, const xess_d3d12_execute_params_t*);
using PfnDestroy = xess_result_t (*)(xess_context_handle_t);
using PfnOptimal = xess_result_t (*)(xess_context_handle_t, const xess_2d_t*, xess_quality_settings_t, xess_2d_t*, xess_2d_t*, xess_2d_t*);
using PfnSetScale = xess_result_t (*)(xess_context_handle_t, float, float);
using PfnGetVersion = xess_result_t (*)(xess_version_t*);
using PfnSetLog = xess_result_t (*)(xess_context_handle_t, xess_logging_level_t, xess_app_log_callback_t);
static PfnCreate pCreate = nullptr;
static PfnInit pInit = nullptr;
static PfnExecute pExecute = nullptr;
static PfnDestroy pDestroy = nullptr;
static PfnOptimal pOptimal = nullptr;
static PfnSetScale pSetVelocityScale = nullptr;
static PfnSetLog pSetLog = nullptr;
static char g_version[32] = "?";
static xess_context_handle_t g_ctx = nullptr;
struct CtxKey {
    UINT ow, oh; int quality; uint32_t flags;
    bool operator==(const CtxKey& o) const { return ow == o.ow && oh == o.oh && quality == o.quality && flags == o.flags; }
};
static CtxKey g_key{};
static UINT g_keyRW = 0, g_keyRH = 0;           // render size the current quality setting was chosen for
static float g_velX = 0, g_velY = 0;            // velocity scale last set on the context
// shared textures (created by D3D11, opened by D3D12)
struct Shared { ID3D12Resource* r12; ID3D11Texture2D* t11; };
static Shared g_color{}, g_depth{}, g_mv{}, g_out{};
static ID3D11RenderTargetView* g_depthRtv = nullptr;
static ID3D11ShaderResourceView* g_outSrv = nullptr;    // sharpening input
static ID3D11Texture2D* g_sharp = nullptr;              // sharpening output
static ID3D11UnorderedAccessView* g_sharpUav = nullptr;
static UINT g_texRW = 0, g_texRH = 0, g_texOW = 0, g_texOH = 0, g_mvW = 0, g_mvH = 0;
static int g_depthReversed = -1;
static unsigned long long g_nEval = 0;

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

static bool Fail(const char* fmt, ...)
{
    va_list a; va_start(a, fmt); vsnprintf(g_status, sizeof(g_status), fmt, a); va_end(a);
    Log("%s", g_status);
    g_state = kFailed;
    return false;
}

static void XessLog(const char* msg, xess_logging_level_t level)
{
    static volatile LONG n = 0;
    if (InterlockedIncrement(&n) <= 100) Log("XeSS runtime %s: %s", level >= XESS_LOGGING_LEVEL_ERROR ? "error" : "warning", msg ? msg : "?");
}

static const char* ResultName(xess_result_t r)
{
    switch (r) {
    case XESS_RESULT_SUCCESS: return "success";
    case XESS_RESULT_WARNING_NONEXISTING_FOLDER: return "warning: folder missing";
    case XESS_RESULT_WARNING_OLD_DRIVER: return "warning: old driver";
    case XESS_RESULT_ERROR_UNSUPPORTED_DEVICE: return "GPU not supported (needs Shader Model 6.4 with DP4a)";
    case XESS_RESULT_ERROR_UNSUPPORTED_DRIVER: return "driver not supported (update the GPU driver)";
    case XESS_RESULT_ERROR_UNINITIALIZED: return "not initialised";
    case XESS_RESULT_ERROR_INVALID_ARGUMENT: return "invalid argument";
    case XESS_RESULT_ERROR_DEVICE_OUT_OF_MEMORY: return "out of GPU memory";
    case XESS_RESULT_ERROR_DEVICE: return "device error";
    case XESS_RESULT_ERROR_NOT_IMPLEMENTED: return "not implemented";
    case XESS_RESULT_ERROR_INVALID_CONTEXT: return "invalid context";
    case XESS_RESULT_ERROR_OPERATION_IN_PROGRESS: return "operation in progress";
    case XESS_RESULT_ERROR_UNSUPPORTED: return "unsupported";
    case XESS_RESULT_ERROR_CANT_LOAD_LIBRARY: return "a library could not be loaded";
    case XESS_RESULT_ERROR_WRONG_CALL_ORDER: return "wrong call order";
    default: return "unknown error";
    }
}

static const char* kShaders = R"(
Texture2D<float> tDepth : register(t0);
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
cbuffer Size : register(b0) { uint2 last; };
float PSDepth(float4 p : SV_Position) : SV_Target { return tDepth.Load(int3(min((uint2)p.xy, last), 0)); }
)";

// Blocks until the D3D12 queue has finished everything submitted so far.
static void WaitIdle()
{
    if (!g_q || !g_fence12) return;
    const UINT64 v = ++g_fenceVal;
    g_q->Signal(g_fence12, v);
    if (g_fence12->GetCompletedValue() < v && SUCCEEDED(g_fence12->SetEventOnCompletion(v, g_fenceEvent)))
        if (WaitForSingleObject(g_fenceEvent, 5000) != WAIT_OBJECT_0) Log("XeSS: D3D12 queue did not go idle within 5 s");
}

XessOffer Xess_Offer()
{
    static const XessOffer o = Hook_WineVersion() ? kXessNoProton : Verify_Missing(kVerXess) ? kXessNotInstalled : kXessOffered;
    return o;
}
static const char* NotOffered() // status text (log and problem report; the menu has its own), null if XeSS is offered
{
    return Xess_Offer() == kXessNoProton ? "XeSS: not available under Wine / Proton (it needs D3D11 / D3D12 resource sharing)"
         : Xess_Offer() == kXessNotInstalled ? "XeSS: not installed (no libxess.dll next to the mod)" : nullptr;
}

bool Xess_EnsureInit(ID3D11Device* dev)
{
    if (g_state != kNotTried) return g_state == kReady;
    { wchar_t ev[4]; if (DevEnv(L"RELINK_TEST_FAIL_XESS", ev, 4) && ev[0] == L'1') return Fail("XeSS: switched off for a test (RELINK_TEST_FAIL_XESS)"); }
    if (const char* why = NotOffered()) return Fail("%s", why); // only reached when screenshots or the benchmark force XeSS
    g_dev = dev; g_dev->AddRef();
    if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device5), (void**)&g_dev5))) return Fail("XeSS: ID3D11Device5 not available (Windows 10 1703 or later needed)");
    {
        ID3D11DeviceContext* imm = nullptr; dev->GetImmediateContext(&imm);
        HRESULT hr = imm ? imm->QueryInterface(__uuidof(ID3D11DeviceContext4), (void**)&g_imm4) : E_FAIL;
        SafeRelease(imm);
        if (FAILED(hr)) return Fail("XeSS: ID3D11DeviceContext4 not available");
    }

    // libxess.dll next to this DLL, Intel-signed (checked in the background at start-up, locked from then on)
    {
        char why[200];
        const bool ok = Verify_Wait(kVerXess, why, sizeof(why));
        Log("XeSS: %s", why);
        if (!ok) return Fail("XeSS: not used because %s - reinstall the mod's files", why);
    }
    wchar_t path[MAX_PATH]; swprintf_s(path, L"%s\\libxess.dll", g_dir);
    g_xessDll = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_xessDll) {
        const DWORD e = GetLastError();
        return Fail(e == ERROR_MOD_NOT_FOUND ? "XeSS: libxess.dll needs the Microsoft Visual C++ 2015-2022 Redistributable (x64) - install it from Microsoft"
                                             : "XeSS: libxess.dll could not be loaded (error %lu)", e);
    }
    pCreate = (PfnCreate)GetProcAddress(g_xessDll, "xessD3D12CreateContext");
    pInit = (PfnInit)GetProcAddress(g_xessDll, "xessD3D12Init");
    pExecute = (PfnExecute)GetProcAddress(g_xessDll, "xessD3D12Execute");
    pDestroy = (PfnDestroy)GetProcAddress(g_xessDll, "xessDestroyContext");
    pOptimal = (PfnOptimal)GetProcAddress(g_xessDll, "xessGetOptimalInputResolution");
    pSetVelocityScale = (PfnSetScale)GetProcAddress(g_xessDll, "xessSetVelocityScale");
    pSetLog = (PfnSetLog)GetProcAddress(g_xessDll, "xessSetLoggingCallback");
    auto pVersion = (PfnGetVersion)GetProcAddress(g_xessDll, "xessGetVersion");
    if (!pCreate || !pInit || !pExecute || !pDestroy || !pOptimal || !pSetVelocityScale) return Fail("XeSS: libxess.dll is missing exports");
    { xess_version_t v{}; if (pVersion && pVersion(&v) == XESS_RESULT_SUCCESS) snprintf(g_version, sizeof(g_version), "%u.%u.%u", v.major, v.minor, v.patch); }

    // the game's adapter
    LUID luid{}; wchar_t adapterName[128] = L"?";
    {
        IDXGIDevice* xd = nullptr; IDXGIAdapter* ad = nullptr; DXGI_ADAPTER_DESC ds{};
        if (FAILED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd)) || FAILED(xd->GetAdapter(&ad)) || FAILED(ad->GetDesc(&ds))) {
            SafeRelease(ad); SafeRelease(xd); return Fail("XeSS: could not query the game's adapter");
        }
        luid = ds.AdapterLuid; wcsncpy_s(adapterName, ds.Description, _TRUNCATE);
        SafeRelease(ad); SafeRelease(xd);
    }
    HMODULE d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); // never a d3d12.dll from the game folder
    auto createDev = d12 ? (PFN_D3D12_CREATE_DEVICE)GetProcAddress(d12, "D3D12CreateDevice") : nullptr;
    if (!createDev) return Fail("XeSS: d3d12.dll not available");
    {
        IDXGIFactory4* f = nullptr; IDXGIAdapter1* ad = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void**)&f)) || FAILED(f->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), (void**)&ad))) {
            SafeRelease(f); return Fail("XeSS: game adapter not found through DXGI");
        }
        HRESULT hr = createDev(ad, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&g_d12);
        SafeRelease(ad); SafeRelease(f);
        if (FAILED(hr)) return Fail("XeSS: D3D12 device creation failed (0x%08X) - DirectX 12 GPU needed", hr);
    }
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(g_d12->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&g_q))) return Fail("XeSS: D3D12 queue creation failed");
    for (auto& a : g_alloc)
        if (FAILED(g_d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&a))) return Fail("XeSS: D3D12 allocator creation failed");
    if (FAILED(g_d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0], nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&g_cl)))
        return Fail("XeSS: D3D12 command list creation failed");
    g_cl->Close();
    if (FAILED(g_d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), (void**)&g_fence12))) return Fail("XeSS: shared fence creation failed");
    {
        HANDLE h = nullptr;
        HRESULT hr = g_d12->CreateSharedHandle(g_fence12, nullptr, GENERIC_ALL, nullptr, &h);
        if (SUCCEEDED(hr)) { hr = g_dev5->OpenSharedFence(h, __uuidof(ID3D11Fence), (void**)&g_fence11); CloseHandle(h); }
        if (FAILED(hr)) return Fail("XeSS: could not share a fence between D3D12 and D3D11 (0x%08X)", hr);
    }
    g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {   // optional: XeSS GPU time (left out if the queue cannot take timestamps)
        D3D12_QUERY_HEAP_DESC hd{}; hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; hd.Count = kAllocs * 2;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = kAllocs * 2 * sizeof(UINT64); rd.Height = 1;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_q->GetTimestampFrequency(&g_tsFreq)) || !g_tsFreq
            || FAILED(g_d12->CreateQueryHeap(&hd, __uuidof(ID3D12QueryHeap), (void**)&g_tsHeap))
            || FAILED(g_d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&g_tsBuf))) {
            SafeRelease(g_tsHeap); SafeRelease(g_tsBuf); g_tsFreq = 0;
            Log("XeSS: GPU timestamps not available (XeSS GPU time not measured)");
        }
    }

    // a first context tells whether this GPU / driver is supported at all (the real one is made per output size)
    {
        xess_context_handle_t probe = nullptr;
        const xess_result_t r = pCreate(g_d12, &probe);
        if (r != XESS_RESULT_SUCCESS || !probe) return Fail("XeSS: not available on %ls: %s (%d)", adapterName, ResultName(r), (int)r);
        pDestroy(probe);
    }

    ID3DBlob* b = nullptr; ID3DBlob* err = nullptr;
    if (FAILED(D3DCompile(kShaders, strlen(kShaders), "relink_xess", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &b, &err)))
        return Fail("XeSS: VS compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
    dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_vs); b->Release();
    if (FAILED(D3DCompile(kShaders, strlen(kShaders), "relink_xess", nullptr, nullptr, "PSDepth", "ps_5_0", 0, 0, &b, &err)))
        return Fail("XeSS: PS compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
    dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_psDepth); b->Release();
    {   D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        g_depthLast[0] = g_depthLast[1] = UINT_MAX;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &g_cbDepth))) return Fail("XeSS: constant buffer could not be created"); }
    // sharpening is optional: if it cannot be set up, XeSS still runs (without it)
    if (SUCCEEDED(D3DCompile(RcasSource().c_str(), RcasSource().size(), "relink_xess_rcas", nullptr, nullptr, "CSRcas", "cs_5_0", 0, 0, &b, &err))) {
        dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_csRcas); b->Release();
        D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (!g_csRcas || FAILED(dev->CreateBuffer(&bd, nullptr, &g_cbRcas))) SafeRelease(g_csRcas);
    } else {
        Log("XeSS: sharpening shader compile failed (sharpening unavailable): %s", err ? (const char*)err->GetBufferPointer() : "?");
        SafeRelease(err);
    }
    {
        ID3D11Device1* d1 = nullptr;
        if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&d1))) return Fail("XeSS: no ID3D11Device1");
        D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel(), chosen;
        HRESULT hr = d1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &chosen, &g_ctxState);
        d1->Release();
        if (FAILED(hr)) return Fail("XeSS: CreateDeviceContextState failed 0x%08X", hr);
    }
    g_state = kReady;
    snprintf(g_status, sizeof(g_status), "XeSS: ready (waiting for the first frame)");
    Log("XeSS: D3D12 device on %ls, shared fence ok, libxess.dll %s loaded", adapterName, g_version);
    return true;
}

bool Xess_Ready() { return g_state == kReady; }
bool Xess_Failed() { return g_state == kFailed; }
void Xess_GetStatus(char* buf, size_t n) { const char* why = NotOffered(); strncpy_s(buf, n, why ? why : g_status, _TRUNCATE); }
float Xess_GpuMs() { return g_state == kReady ? g_xessMs : 0.0f; }

static void ReleaseShared(Shared& s) { SafeRelease(s.t11); SafeRelease(s.r12); }

static void DestroyContext()
{
    if (g_ctx) { WaitIdle(); pDestroy(g_ctx); g_ctx = nullptr; Log("XeSS: context released"); }
    g_key = {}; g_keyRW = g_keyRH = 0;
}

static void ReleaseOutput()
{
    MotionSharp_Release();
    SafeRelease(g_outSrv); SafeRelease(g_sharpUav); SafeRelease(g_sharp);
    ReleaseShared(g_out);
    g_texOW = g_texOH = 0;
}

static UINT g_refused[4];                            // the last size that fits none: asking takes a context of its own, so once, not in every frame
void Xess_ReleaseFeature()
{
    if (g_state == kNotTried) return;                // after a failure there is memory to give back, too
    DestroyContext();
    WaitIdle();
    SafeRelease(g_depthRtv);
    ReleaseShared(g_color); ReleaseShared(g_depth); ReleaseShared(g_mv);
    ReleaseOutput();
    g_texRW = g_texRH = g_mvW = g_mvH = 0; memset(g_refused, 0, sizeof(g_refused));
    if (g_state == kReady) snprintf(g_status, sizeof(g_status), "XeSS: ready (idle)");
}

// Created by D3D11 as an NT-handle shared texture and opened by D3D12 (see fsr.cpp MakeShared for why this direction).
static bool MakeShared(Shared& s, UINT w, UINT h, DXGI_FORMAT f, UINT bind)
{
    D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = f;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE | bind;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
    HRESULT hr = g_dev->CreateTexture2D(&d, nullptr, &s.t11);
    if (FAILED(hr)) { Log("XeSS: shared texture %ux%u fmt %d failed 0x%08X", w, h, (int)f, hr); return false; }
    IDXGIResource1* xr = nullptr; HANDLE hd = nullptr;
    hr = s.t11->QueryInterface(__uuidof(IDXGIResource1), (void**)&xr);
    if (SUCCEEDED(hr)) { hr = xr->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &hd); xr->Release(); }
    if (SUCCEEDED(hr)) { hr = g_d12->OpenSharedHandle(hd, __uuidof(ID3D12Resource), (void**)&s.r12); CloseHandle(hd); }
    if (FAILED(hr)) { Log("XeSS: opening shared texture %ux%u fmt %d in D3D12 failed 0x%08X", w, h, (int)f, hr); ReleaseShared(s); return false; }
    return true;
}

static bool Rgba8(DXGI_FORMAT f) { return (f >= DXGI_FORMAT_R8G8B8A8_TYPELESS && f <= DXGI_FORMAT_R8G8B8A8_SINT) || HdrMod_Is16(f); } // 16-bit: hdrmod.h

static bool TexDesc(ID3D11Resource* r, D3D11_TEXTURE2D_DESC* d)
{
    ID3D11Texture2D* t = nullptr;
    if (!r || FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) return false;
    t->GetDesc(d); t->Release();
    return true;
}

// Majority vote on the converted depth: perspective depth is mostly near 1 (standard) or near 0 (reversed).
static void DetectDepthDirection(ID3D11DeviceContext* ctx, UINT w, UINT h)
{
    D3D11_TEXTURE2D_DESC d{}; g_depth.t11->GetDesc(&d);
    UINT rows = h / 2;
    d.Height = rows; d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &st))) return;
    D3D11_BOX box{ 0, 0, 0, w, rows, 1 };
    ctx->CopySubresourceRegion(st, 0, 0, 0, 0, g_depth.t11, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        unsigned long long lo = 0, hi = 0;
        for (UINT y = 0; y < rows; y += 4) {
            const float* row = (const float*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch);
            for (UINT x = 0; x < w; x += 4) (row[x] < 0.5f ? lo : hi)++;
        }
        ctx->Unmap(st, 0);
        g_depthReversed = lo > hi ? 1 : 0;
        Log("XeSS: depth direction auto-detect: <0.5 %llu, >=0.5 %llu -> %s", lo, hi, g_depthReversed ? "reversed" : "standard");
    }
    st->Release();
}

static struct { bool valid; UINT rw, rh, renderW, renderH; float jx, jy; bool reset; } g_cap{};

// Same rule as dlss.cpp: private state only when the immediate-context state has to be kept.
template <class F> static bool InPrivateState(ID3D11DeviceContext* imm, bool preserve, F fn)
{
    if (!preserve) { bool ok = fn(); imm->ClearState(); return ok; }
    ID3D11DeviceContext1* c1 = nullptr;
    if (FAILED(imm->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1))) return Fail("XeSS: no ID3D11DeviceContext1");
    ID3DDeviceContextState* prev = nullptr;
    c1->SwapDeviceContextState(g_ctxState, &prev);
    bool ok = fn();
    c1->SwapDeviceContextState(prev, nullptr);
    if (prev) prev->Release();
    c1->Release();
    return ok;
}

bool Xess_Capture(ID3D11DeviceContext* imm, const DlssCapture& in, bool preserveState)
{
    if (g_state != kReady) return false;
    g_cap.valid = false;
    // Frame generation works on the same Direct3D 12 device: an error there takes XeSS along, and its last picture would
    // stay on the screen. Failing here leaves the picture to the game's TAA.
    if (const HRESULT lost = g_d12->GetDeviceRemovedReason(); FAILED(lost)) return Fail("XeSS: its Direct3D 12 device was lost (0x%08X) - restart the game to use it again", (unsigned)lost);
    D3D11_TEXTURE2D_DESC cd{}, md{};
    if (!TexDesc(in.color, &cd) || !TexDesc(in.motion, &md)) return false;
    if (!Rgba8(cd.Format) || cd.Width < in.renderW || cd.Height < in.renderH) {
        static int logs = 0;
        if (logs++ < 10) Log("XeSS: unexpected colour input %ux%u fmt %d (render %ux%u) - frame left to the game's TAA", cd.Width, cd.Height, (int)cd.Format, in.renderW, in.renderH);
        return false;
    }
    // with automatic resolution the shared inputs have the largest render size, so a step re-creates nothing: XeSS takes the
    // current size per frame (inputWidth / inputHeight)
    const UINT sw = cd.Width, sh = cd.Height;
    const bool fixedMax = Overlay_AutoRes() && in.maxW >= sw && in.maxH >= sh;
    const UINT rw = fixedMax ? in.maxW : sw, rh = fixedMax ? in.maxH : sh;
    const UINT mw = fixedMax && in.maxW > md.Width ? in.maxW : md.Width, mh = fixedMax && in.maxH > md.Height ? in.maxH : md.Height;
    if (g_texRW != rw || g_texRH != rh || !g_mv.t11 || g_mvW != mw || g_mvH != mh) {
        WaitIdle();
        SafeRelease(g_depthRtv); ReleaseShared(g_color); ReleaseShared(g_depth); ReleaseShared(g_mv);
        bool ok = MakeShared(g_color, rw, rh, HdrMod_Format(), 0)
               && MakeShared(g_depth, rw, rh, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_RENDER_TARGET)
               && MakeShared(g_mv, mw, mh, DXGI_FORMAT_R16G16_FLOAT, 0);
        if (ok) ok = SUCCEEDED(g_dev->CreateRenderTargetView(g_depth.t11, nullptr, &g_depthRtv));
        if (!ok) return Fail("XeSS: shared input textures could not be created");
        g_texRW = rw; g_texRH = rh; g_mvW = mw; g_mvH = mh;
        Log("XeSS: shared input textures %ux%u (motion %ux%u fmt %d, colour fmt %d)%s", rw, rh, mw, mh, (int)md.Format, (int)cd.Format, fixedMax ? ", largest size for automatic resolution" : "");
    }
    return InPrivateState(imm, preserveState, [&]() -> bool {
#ifdef RELINK_DEV
        TestBeside(imm, g_color.t11, rw, rh, in.renderW, in.renderH, 0xFFFF00FF); TestBeside(imm, g_depth.t11, rw, rh, in.renderW, in.renderH, 0x3C23D70A); TestBeside(imm, g_mv.t11, mw, mh, in.renderW, in.renderH, 0xB2663266);
#endif
        imm->CopySubresourceRegion(g_color.t11, 0, 0, 0, 0, in.color, 0, nullptr);
        CopyWithMargin(imm, g_mv.t11, mw, mh, in.motion, in.renderW, in.renderH);
        const UINT last[4] = { in.renderW - 1, in.renderH - 1 };
        if (last[0] != g_depthLast[0] || last[1] != g_depthLast[1]) { imm->UpdateSubresource(g_cbDepth, 0, nullptr, last, 0, 0); g_depthLast[0] = last[0]; g_depthLast[1] = last[1]; }
        const D3D11_VIEWPORT vp{ 0, 0, (float)WithMargin(in.renderW, rw), (float)WithMargin(in.renderH, rh), 0, 1 };
        imm->PSSetConstantBuffers(0, 1, &g_cbDepth);
        imm->OMSetRenderTargets(1, &g_depthRtv, nullptr);
        imm->RSSetViewports(1, &vp);
        imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        imm->IASetInputLayout(nullptr);
        imm->VSSetShader(g_vs, nullptr, 0);
        imm->PSSetShader(g_psDepth, nullptr, 0);
        imm->PSSetShaderResources(0, 1, &in.depthSrv);
        imm->Draw(3, 0);
        ID3D11ShaderResourceView* nullSrv = nullptr; imm->PSSetShaderResources(0, 1, &nullSrv);
        ID3D11Buffer* nullCb = nullptr; imm->PSSetConstantBuffers(0, 1, &nullCb);
        imm->OMSetRenderTargets(0, nullptr, nullptr);
        if (g_depthReversed < 0) DetectDepthDirection(imm, in.renderW, in.renderH);
#ifdef RELINK_DEV
        TestBeside(imm, g_depth.t11, rw, rh, in.renderW, in.renderH, 0x3C23D70A, true); TestBeside(imm, g_mv.t11, mw, mh, in.renderW, in.renderH, 0xB2663266, true);
#endif
        g_cap.rw = rw; g_cap.rh = rh; g_cap.renderW = in.renderW; g_cap.renderH = in.renderH;
        g_cap.jx = in.jitterX; g_cap.jy = in.jitterY; g_cap.reset |= in.reset; // stays until a frame with it was upscaled
        g_cap.valid = true;
        return true;
    });
}

static const char* QualityName(int q)
{
    switch (q) {
    case XESS_QUALITY_SETTING_ULTRA_PERFORMANCE: return "Ultra Performance";
    case XESS_QUALITY_SETTING_PERFORMANCE: return "Performance";
    case XESS_QUALITY_SETTING_BALANCED: return "Balanced";
    case XESS_QUALITY_SETTING_QUALITY: return "Quality";
    case XESS_QUALITY_SETTING_ULTRA_QUALITY: return "Ultra Quality";
    case XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS: return "Ultra Quality Plus";
    case XESS_QUALITY_SETTING_AA: return "Native AA";
    default: return "?";
    }
}

// The input sizes every quality setting accepts at an output size. Asked once per output size, on a temporary context: the
// answers do not depend on initialisation.
struct Range { bool ok; xess_2d_t opt, mn, mx; bool Has(UINT w, UINT h) const { return ok && w >= mn.x && h >= mn.y && w <= mx.x && h <= mx.y; } };
static constexpr int kFirstQ = XESS_QUALITY_SETTING_ULTRA_PERFORMANCE, kLastQ = XESS_QUALITY_SETTING_AA;
static struct { UINT ow, oh; Range q[kLastQ - kFirstQ + 1]; } g_ranges{};
static bool AskRanges(UINT ow, UINT oh)
{
    if (g_ranges.ow == ow && g_ranges.oh == oh) return true;
    { wchar_t ev[4]; if (DevEnv(L"RELINK_TEST_FAIL_XESS", ev, 4) && ev[0] == L'3') return false; } // as with no video memory left
    xess_context_handle_t c = nullptr;
    if (pCreate(g_d12, &c) != XESS_RESULT_SUCCESS || !c) return false;
    const xess_2d_t out{ ow, oh };
    for (int q = kFirstQ; q <= kLastQ; ++q) {
        Range& r = g_ranges.q[q - kFirstQ]; r = {};
        r.ok = pOptimal(c, &out, (xess_quality_settings_t)q, &r.opt, &r.mn, &r.mx) == XESS_RESULT_SUCCESS;
    }
    pDestroy(c);
    g_ranges.ow = ow; g_ranges.oh = oh;
    return true;
}

// The quality setting whose allowed input range contains the render size, closest to its optimal input size.
static int PickQuality(UINT rw, UINT rh, UINT ow, UINT oh) // -1: none fits, -2: could not ask
{
    if (!AskRanges(ow, oh)) return -2;
    int best = -1; double bestD = 1e30;
    for (int q = kFirstQ; q <= kLastQ; ++q) {
        const Range& r = g_ranges.q[q - kFirstQ];
        if (!r.Has(rw, rh)) continue;
        const double d = fabs((double)r.opt.x - rw) + fabs((double)r.opt.y - rh);
        if (d < bestD) { bestD = d; best = q; }
    }
    return best;
}

// Automatic resolution: one setting, so one context, for all of its steps. Measured without the game (libxess 2.0.2, RTX 5070 Ti,
// 3840x2160 output, all eight steps): with the same input every setting gives the same picture bit for bit, in the same GPU time
// (1.7 ms) and with the same memory (256 MB); they differ in the sizes they accept, each from its own optimal size up to the
// full one. A step in the same context keeps the picture's history and takes 0.1 to 0.3 ms of processor time; a new context
// took 42 to 47 ms and began with a coarse picture (67 -> 50 %: 23.4 instead of 28.6 dB in the first frame). Whether the
// settings differ on Intel's own cards is not known (no such card here), so it is the highest one that reaches the lowest
// step the player allows, else the one that goes lowest.
// The range goes to autores.cpp (Xess_AutoRange), which stays inside it.
static std::atomic<float> g_autoMinS{ 0.0f }, g_autoMaxS{ 0.0f };
bool Xess_AutoRange(double* minScale, double* maxScale)
{
    const float a = g_autoMinS.load(), b = g_autoMaxS.load();
    if (a <= 0 || b <= 0) return false;
    *minScale = a; *maxScale = b;
    return true;
}
static int AutoQuality(UINT ow, UINT oh) // as PickQuality
{
    int target = 0, minPct = 50, maxPct = 100; double start = 1;
    Overlay_AutoResConfig(&target, &minPct, &maxPct, &start);
    static UINT cW = 0, cH = 0; static int cMin = -1, cBest = -1;
    if (cW == ow && cH == oh && cMin == minPct) return cBest; // looked for again only when something changed
    if (!AskRanges(ow, oh)) return -2;
    const AutoResCtl c; double low = 1, bestLo = 9, bestHi = 0; int best = -1;
    for (double s : c.steps) if (s >= minPct / 100.0 - 0.005) low = s;                 // from large to small, as AutoResCtl::Lowest
    for (int q = kLastQ; q >= kFirstQ && bestLo > low + 1e-6; --q) {
        const Range& r = g_ranges.q[q - kFirstQ]; double lo = 0, hi = 0;
        if (r.ok && AutoResRange(ow, oh, r.mn.x, r.mn.y, r.mx.x, r.mx.y, &lo, &hi, true) && lo < bestLo) { best = q; bestLo = lo; bestHi = hi; }
    }
    cW = ow; cH = oh; cMin = minPct; cBest = best;
    g_autoMinS = best < 0 ? 0.0f : (float)bestLo; g_autoMaxS = (float)bestHi;
    if (best >= 0) { const Range& r = g_ranges.q[best - kFirstQ];
        Log("XeSS: automatic resolution uses the quality setting %s (accepts %ux%u to %ux%u), steps %.1f%% to %.1f%%", QualityName(best), r.mn.x, r.mn.y, r.mx.x, r.mx.y, bestLo * 100, bestHi * 100); }
    return best;
}

static bool CreateContext(const CtxKey& key)
{
    const ULONGLONG t0 = GetTickCount64();
    xess_result_t r = pCreate(g_d12, &g_ctx);
    if (r != XESS_RESULT_SUCCESS || !g_ctx) { g_ctx = nullptr; return Fail("XeSS: context creation failed: %s (%d)", ResultName(r), (int)r); }
    if (pSetLog) pSetLog(g_ctx, XESS_LOGGING_LEVEL_WARNING, &XessLog);
    xess_d3d12_init_params_t ip{};
    ip.outputResolution = { key.ow, key.oh };
    ip.qualitySetting = (xess_quality_settings_t)key.quality;
    ip.initFlags = key.flags;
    r = pInit(g_ctx, &ip); // builds the pipelines (blocking; can take a moment the first time)
    if (r != XESS_RESULT_SUCCESS) { pDestroy(g_ctx); g_ctx = nullptr; return Fail("XeSS: initialisation for %ux%u failed: %s (%d)", key.ow, key.oh, ResultName(r), (int)r); }
    g_key = key; g_velX = g_velY = 0;
    Log("XeSS: context created for %ux%u, quality %s, flags 0x%X (%llu ms)", key.ow, key.oh, QualityName(key.quality), key.flags, GetTickCount64() - t0);
    return true;
}

static void Barrier(D3D12_RESOURCE_BARRIER* b, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    *b = {}; b->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b->Transition.pResource = r;
    b->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b->Transition.StateBefore = from; b->Transition.StateAfter = to;
}

// RCAS over g_out into g_sharp (D3D11 side). pct 1..100 maps like DLSS / FSR: sharpness = exp2(-(2 - 2 * pct / 100)).
static bool Sharpen(ID3D11DeviceContext* imm, UINT ow, UINT oh, int pct)
{
    if (!g_csRcas || !g_cbRcas) return false;
    if (!g_sharp) {
        D3D11_TEXTURE2D_DESC d{}; d.Width = ow; d.Height = oh; d.MipLevels = 1; d.ArraySize = 1; d.Format = HdrMod_Format();
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        g_dev->CreateTexture2D(&d, nullptr, &g_sharp);
        if (g_sharp) g_dev->CreateUnorderedAccessView(g_sharp, nullptr, &g_sharpUav);
        g_dev->CreateShaderResourceView(g_out.t11, nullptr, &g_outSrv);
        if (!g_sharp || !g_sharpUav || !g_outSrv) {
            SafeRelease(g_outSrv); SafeRelease(g_sharpUav); SafeRelease(g_sharp);
            SafeRelease(g_csRcas); // do not retry every frame
            Log("XeSS: sharpening textures could not be created - sharpening off");
            return false;
        }
        Log("XeSS: sharpening texture %ux%u", ow, oh);
    }
    struct { float sharp; UINT w, h; float pad; } cb{ exp2f(-(2.0f - 2.0f * pct / 100.0f)), ow, oh, 0 };
    imm->UpdateSubresource(g_cbRcas, 0, nullptr, &cb, 0, 0);
    imm->CSSetShader(g_csRcas, nullptr, 0);
    imm->CSSetConstantBuffers(0, 1, &g_cbRcas);
    imm->CSSetShaderResources(0, 1, &g_outSrv);
    imm->CSSetUnorderedAccessViews(0, 1, &g_sharpUav, nullptr);
    imm->Dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
    ID3D11ShaderResourceView* ns = nullptr; ID3D11UnorderedAccessView* nu = nullptr; ID3D11Buffer* nb = nullptr;
    imm->CSSetShaderResources(0, 1, &ns); imm->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
    imm->CSSetConstantBuffers(0, 1, &nb); imm->CSSetShader(nullptr, nullptr, 0);
    return true;
}

bool Xess_Run(ID3D11DeviceContext* imm, ID3D11Resource* output, bool preserveState)
{
    if (g_state != kReady || !g_cap.valid) return false;
    g_cap.valid = false;
    static UINT wasW = 0, wasH = 0; static int since = 0; // frames since the render size changed
    if (g_cap.renderW != wasW || g_cap.renderH != wasH) { wasW = g_cap.renderW; wasH = g_cap.renderH; since = 0; } else if (since < 99) ++since;
    D3D11_TEXTURE2D_DESC od{};
    if (!TexDesc(output, &od) || !Rgba8(od.Format) || od.Width < g_cap.renderW || od.Height < g_cap.renderH) {
        static int logs = 0;
        if (logs++ < 10) Log("XeSS: unexpected output %ux%u fmt %d (render %ux%u) - frame left to the game's TAA", od.Width, od.Height, (int)od.Format, g_cap.renderW, g_cap.renderH);
        return false;
    }
    const UINT ow = od.Width, oh = od.Height;
    DlssCalib cal{}; Overlay_GetDlssCalib(&cal);
    XessSettings xs{}; Overlay_GetXessSettings(&xs);
    if (g_texOW != ow || g_texOH != oh || !g_out.t11) {
        DestroyContext(); WaitIdle(); ReleaseOutput();
        if (!MakeShared(g_out, ow, oh, HdrMod_Format(), D3D11_BIND_UNORDERED_ACCESS)) return Fail("XeSS: shared output texture could not be created");
        g_texOW = ow; g_texOH = oh;
        Log("XeSS: shared output texture %ux%u (target fmt %d)", ow, oh, (int)od.Format);
    }
    const bool reversed = cal.depthMode == 2 || (cal.depthMode == 0 && g_depthReversed == 1);
    const uint32_t flags = XESS_INIT_FLAG_LDR_INPUT_COLOR | (reversed ? XESS_INIT_FLAG_INVERTED_DEPTH : 0);
    // quality setting: chosen again when the render size changes; with automatic resolution one for all of its sizes
    const bool autoRes = Overlay_AutoRes();
    int quality = g_key.quality;
    if (autoRes || !g_ctx || g_keyRW != g_cap.renderW || g_keyRH != g_cap.renderH || g_key.ow != ow || g_key.oh != oh) {
        const UINT size[4] = { g_cap.renderW, g_cap.renderH, ow, oh };
        const bool known = memcmp(g_refused, size, sizeof(size)) == 0; static int logs = 0;
        quality = known ? -1 : autoRes ? AutoQuality(ow, oh) : PickQuality(g_cap.renderW, g_cap.renderH, ow, oh);
        if (quality >= 0 && !g_ranges.q[quality - kFirstQ].Has(g_cap.renderW, g_cap.renderH)) { // a frame before the size is inside the new range
            static int n = 0; if (n++ < 10) Log("XeSS: render size %ux%u is outside what automatic resolution's setting accepts - frame left to the game's TAA", g_cap.renderW, g_cap.renderH);
            g_cap.reset = true; Hook_UpscalerCannot(); return false;
        }
        if (quality < 0) Hook_UpscalerCannot();
        if (quality == -2) {                         // no video memory left for a moment, say
            if (logs++ < 10) Log("XeSS: no context to ask for the quality ranges - frame left to the game's TAA");
            snprintf(g_status, sizeof(g_status), "XeSS: context creation failed"); return false;
        }
        if (quality < 0) {
            memcpy(g_refused, size, sizeof(size));
            if (!known && logs++ < 10) Log("XeSS: render size %ux%u is outside every XeSS quality range for %ux%u - frame left to the game's TAA", g_cap.renderW, g_cap.renderH, ow, oh);
            snprintf(g_status, sizeof(g_status), "XeSS: render scale not supported by XeSS at this resolution - pick another mode");
            return false;
        }
    }
    const CtxKey key{ ow, oh, quality, flags };
    if (!g_ctx || !(key == g_key)) { DestroyContext(); if (!CreateContext(key)) return false; }
    g_keyRW = autoRes ? 0 : g_cap.renderW; g_keyRH = autoRes ? 0 : g_cap.renderH; // 0: chosen again when automatic resolution is switched off
    const float vx = (cal.flipMvX ? 1.0f : -1.0f) * (float)g_cap.renderW, vy = (cal.flipMvY ? 1.0f : -1.0f) * (float)g_cap.renderH;
    if (vx != g_velX || vy != g_velY) { pSetVelocityScale(g_ctx, vx, vy); g_velX = vx; g_velY = vy; }

    // command allocator ring: wait only if this allocator's last use is still on the GPU
    g_allocIdx = (g_allocIdx + 1) % kAllocs;
    if (g_fence12->GetCompletedValue() < g_allocFence[g_allocIdx]) {
        g_fence12->SetEventOnCompletion(g_allocFence[g_allocIdx], g_fenceEvent);
        if (WaitForSingleObject(g_fenceEvent, 2000) != WAIT_OBJECT_0) return Fail("XeSS: D3D12 queue stalled");
    }
    if (g_tsBuf && g_tsPending[g_allocIdx]) { // this slot's previous frame has finished: read its timestamps
        g_tsPending[g_allocIdx] = false;
        D3D12_RANGE rr{ g_allocIdx * 2 * sizeof(UINT64), (g_allocIdx * 2 + 2) * sizeof(UINT64) }; void* p = nullptr;
        if (SUCCEEDED(g_tsBuf->Map(0, &rr, &p))) {
            const UINT64* t = (const UINT64*)p + g_allocIdx * 2;
            if (t[1] > t[0]) { g_tsSumMs += (double)(t[1] - t[0]) * 1000.0 / (double)g_tsFreq; ++g_tsN; }
            D3D12_RANGE none{ 0, 0 }; g_tsBuf->Unmap(0, &none);
        }
        if (g_tsN >= 60) {
            g_xessMs = (float)(g_tsSumMs / g_tsN);
            static int logs = 0;
            if (logs++ < 20) Log("XeSS: GPU time %.2f ms per frame on its D3D12 queue (average of %d frames)", g_xessMs, g_tsN);
            g_tsSumMs = 0; g_tsN = 0;
        }
    }
    float jx = -g_cap.jx, jy = g_cap.jy; // same convention as the DLSS / FSR paths
    if (cal.flipJitX) jx = -jx;
    if (cal.flipJitY) jy = -jy;
    if (cal.noJitter) jx = jy = 0;
    // XeSS refuses a jitter outside +-0.5 px. The game's jitter pattern starts each cycle at exactly (+-0.5, +-0.5)
    // (measured in game: every 63rd frame), which reading it back from the projection matrix can round a hair past
    // 0.5: clamp those. The frame in which the render size grows still has the offset of the old size (up to 1.26 times too
    // large at a step of automatic resolution, 3 times from 33 to 100 %): clamped too, so that one frame lies a fraction of a pixel
    // off instead of the game's own anti-aliasing showing for a moment and the picture's history starting over. Anything else
    // is skipped, and the history restarts on the next frame.
    const float room = !Hook_CameraFollows() ? 3.1f : since < 3 ? 1.56f : 0.52f; // an updated game whose camera was not found: up to the next scene
    const auto nearEdge = [&](float& v) { if (v > 0.5f && v < room) v = 0.5f; else if (v < -0.5f && v > -room) v = -0.5f; };
    nearEdge(jx); nearEdge(jy);
    if (fabsf(jx) > 0.5f || fabsf(jy) > 0.5f) {
        static int n = 0;
        if (n++ < 20) Log("XeSS: jitter (%.3f, %.3f) px is outside +-0.5 at %ux%u - frame skipped", jx, jy, g_cap.renderW, g_cap.renderH);
        g_cap.reset = true;
        return false;
    }
    const bool reset = g_cap.reset;
    g_alloc[g_allocIdx]->Reset();
    g_cl->Reset(g_alloc[g_allocIdx], nullptr);
    if (g_tsHeap) g_cl->EndQuery(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_allocIdx * 2);

    D3D12_RESOURCE_BARRIER b[4];
    const D3D12_RESOURCE_STATES rd = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Barrier(&b[0], g_color.r12, D3D12_RESOURCE_STATE_COMMON, rd); Barrier(&b[1], g_depth.r12, D3D12_RESOURCE_STATE_COMMON, rd);
    Barrier(&b[2], g_mv.r12, D3D12_RESOURCE_STATE_COMMON, rd); Barrier(&b[3], g_out.r12, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_cl->ResourceBarrier(4, b);

    xess_d3d12_execute_params_t ep{};
    ep.pColorTexture = g_color.r12; ep.pVelocityTexture = g_mv.r12; ep.pDepthTexture = g_depth.r12; ep.pOutputTexture = g_out.r12;
    ep.jitterOffsetX = jx; ep.jitterOffsetY = jy;
    ep.exposureScale = 1.0f;
    ep.resetHistory = reset ? 1 : 0;
    ep.inputWidth = g_cap.renderW; ep.inputHeight = g_cap.renderH;
    const xess_result_t r = pExecute(g_ctx, g_cl, &ep);

    for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    g_cl->ResourceBarrier(4, b);
    if (g_tsHeap) {
        g_cl->EndQuery(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_allocIdx * 2 + 1);
        g_cl->ResolveQueryData(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_allocIdx * 2, 2, g_tsBuf, g_allocIdx * 2 * sizeof(UINT64));
        g_tsPending[g_allocIdx] = r == XESS_RESULT_SUCCESS;
    }
    g_cl->Close();
    if (r != XESS_RESULT_SUCCESS) return Fail("XeSS: execute failed: %s (%d)", ResultName(r), (int)r); // recorded list is never executed

    // D3D11 -> D3D12 -> D3D11, all GPU-side waits
    const UINT64 v1 = ++g_fenceVal, v2 = ++g_fenceVal;
    g_imm4->Signal(g_fence11, v1);
    imm->Flush();
    g_q->Wait(g_fence12, v1);
    ID3D12CommandList* lists[] = { g_cl };
    g_q->ExecuteCommandLists(1, lists);
    g_q->Signal(g_fence12, v2);
    g_allocFence[g_allocIdx] = v2;
    g_imm4->Wait(g_fence11, v2);
    const int sharpPct = xs.sharpenPct < 0 ? 0 : xs.sharpenPct > 100 ? 100 : xs.sharpenPct;
    bool sharpened = false;
    InPrivateState(imm, preserveState, [&]() -> bool {
        const int movingPct = Overlay_MovingSharpenPct();
        if (movingPct < 0 || movingPct == sharpPct) MotionSharp_Release(); // not in use: give its textures back
        const bool byMotion = movingPct >= 0 && movingPct != sharpPct &&
            MotionSharp_Run(g_dev, imm, { g_out.t11, g_mv.t11, g_cap.renderW, g_cap.renderH, ow, oh, sharpPct, movingPct }, output);
        sharpened = byMotion || (sharpPct > 0 && Sharpen(imm, ow, oh, sharpPct));
        if (!byMotion) imm->CopySubresourceRegion(output, 0, 0, 0, 0, sharpened ? g_sharp : g_out.t11, 0, nullptr);
        return true;
    });
    {   static int lastLogged = -1;
        const int shownPct = sharpened ? sharpPct : 0;
        if (shownPct != lastLogged) { if (shownPct) Log("XeSS: sharpening on, %d%%", shownPct); else Log("XeSS: sharpening off"); lastLogged = shownPct; } }

    if (g_nEval++ < 3 || reset)
        Log("XeSS: evaluate #%llu %ux%u -> %ux%u jitter (%.3f, %.3f) reset %d", g_nEval, g_cap.renderW, g_cap.renderH, ow, oh, jx, jy, (int)reset);
    g_cap.reset = false;
    snprintf(g_status, sizeof(g_status), "XeSS active: %u x %u -> %u x %u (XeSS %s, %s%s%s)", g_cap.renderW, g_cap.renderH, ow, oh, g_version,
             autoRes ? "Automatic resolution" : QualityName(g_key.quality), sharpened ? ", sharpened" : "", reversed ? ", reversed depth" : "");
    return true;
}

// relink_hook FSR, two backends (chosen by [fsr] backend, see the end of this file):
//   AMD runtime: AMD FidelityFX upscaler (FidelityFX SDK v2.4.0 API, amd_fidelityfx_loader_dx12.dll +
// amd_fidelityfx_upscaler_dx12.dll next to dinput8.dll) run on a private D3D12 device on the game's adapter.
//
// Inputs are the same as DLSS (see dlss.cpp header):
//   colour  RGBA8 LDR at render size, perceptual (8-bit, after tonemapping) -> NON_LINEAR_COLORSPACE by default
//   depth   R32_FLOAT_X8X24 view, converted to R32_FLOAT by a fullscreen pass on the D3D11 side
//   motion  R16G16_FLOAT, UV units, prev = cur - mv                         -> motionVectorScale = -render size
//   jitter  engine (x, y) (NDC * size / 2, w = -z projection)              -> (-x, +y) pixels, like DLSS (harness-verified)
// Camera near/far/vertical FOV come from [fsr] in relink_hook.ini; the defaults are the game's own values in normal play
// (0.1, 30000, 50 degrees). They only affect FSR's disocclusion heuristics; a cutscene's zoom is not followed.
//
// Per frame (immediate context, in execution order):
//   capture point: D3D11 copies colour/motion and converts depth into the shared textures
//   run point:     D3D11 Signal(v1) + Flush -> D3D12 queue Wait(v1), FSR dispatch, Signal(v2) -> D3D11 Wait(v2),
//                  copy the shared output over the game's target
#define WIN32_LEAN_AND_MEAN
#include "fsr.h"
#include "fsr11.h"
#include "hdrmod.h"
#include "motionsharp.h"
#include "margin.h"
#include "overlay.h"
#include "verify.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <utility>
#include "ffx_api.h"
#include "ffx_upscale.h"
#include "dx12/ffx_api_dx12.h"

enum { kNotTried, kReady, kFailed };
static int g_state = kNotTried;
static char g_status[220] = "FSR: not initialised yet";

// D3D11 side
static ID3D11Device* g_dev = nullptr;
static ID3D11Device5* g_dev5 = nullptr;
static ID3D11DeviceContext4* g_imm4 = nullptr;
static ID3D11Fence* g_fence11 = nullptr;
static ID3D11VertexShader* g_vs = nullptr;
static ID3D11PixelShader* g_psDepth = nullptr;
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
// FSR's own GPU time on the D3D12 queue (the D3D11 timer around the run point also counts the cross-queue wait):
// two timestamps per allocator slot, read when the slot is reused
static ID3D12QueryHeap* g_tsHeap = nullptr;
static ID3D12Resource* g_tsBuf = nullptr;
static UINT64 g_tsFreq = 0;
static bool g_tsPending[kAllocs] = {};
static double g_tsSumMs = 0; static int g_tsN = 0;
static float g_amdMs = 0;
// FidelityFX
static HMODULE g_ffxDll = nullptr;
static PfnFfxCreateContext pCreate = nullptr;
static PfnFfxDestroyContext pDestroy = nullptr;
static PfnFfxQuery pQuery = nullptr;
static PfnFfxDispatch pDispatch = nullptr;
static PfnFfxConfigure pConfigure = nullptr;
static float g_scsSet = 1.0f;         // shading-change scale last given to the context (a new context starts at 1)
static ffxContext g_ctx = nullptr;
struct CtxKey {
    UINT rw, rh, ow, oh; uint32_t flags; uint64_t version;
    bool operator==(const CtxKey& o) const { return rw == o.rw && rh == o.rh && ow == o.ow && oh == o.oh && flags == o.flags && version == o.version; }
};
static CtxKey g_key{};
static constexpr int kMaxVersions = 16;
static uint64_t g_versionIds[kMaxVersions] = {};
static const char* g_versionNames[kMaxVersions] = {};
static int g_nVersions = 0;
static char g_provider[64] = "";
// shared textures (created by D3D12, opened by D3D11)
struct Shared { ID3D12Resource* r12; ID3D11Texture2D* t11; };
static Shared g_color{}, g_depth{}, g_mv{}, g_out{}, g_exposure{}; // exposure: 1x1 R32_FLOAT = 1.0 (LDR input)
static ID3D11RenderTargetView* g_depthRtv = nullptr;
static UINT g_texRW = 0, g_texRH = 0, g_texOW = 0, g_texOH = 0, g_mvW = 0, g_mvH = 0, g_picW = 0, g_picH = 0; // pic: the size of the picture in the inputs
static int g_depthReversed = -1;
static LARGE_INTEGER g_lastEval{}, g_qpf{};
static unsigned long long g_nEval = 0;

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

static bool Fail(const char* fmt, ...)
{
    va_list a; va_start(a, fmt); vsnprintf(g_status, sizeof(g_status), fmt, a); va_end(a);
    Log("%s", g_status);
    g_state = kFailed;
    return false;
}

static void FfxMessage(uint32_t type, const wchar_t* msg)
{
    static int n = 0;
    if (n++ < 100) Log("FSR runtime %s: %ls", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", msg);
}

static const char* kShaders = R"(
Texture2D<float> tDepth : register(t0);
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float PSDepth(float4 p : SV_Position) : SV_Target { return tDepth.Load(int3(p.xy, 0)); }
)";

// Blocks until the D3D12 queue has finished everything submitted so far.
static void WaitIdle()
{
    if (!g_q || !g_fence12) return;
    const UINT64 v = ++g_fenceVal;
    g_q->Signal(g_fence12, v);
    if (g_fence12->GetCompletedValue() < v && SUCCEEDED(g_fence12->SetEventOnCompletion(v, g_fenceEvent)))
        if (WaitForSingleObject(g_fenceEvent, 5000) != WAIT_OBJECT_0) Log("FSR: D3D12 queue did not go idle within 5 s");
}

static bool Amd_EnsureInit(ID3D11Device* dev)
{
    if (g_state != kNotTried) return g_state == kReady;
    { wchar_t ev[4]; if (DevEnv(L"RELINK_TEST_FAIL_FSR", ev, 4) && ev[0] == L'1') return Fail("FSR: switched off for a test (RELINK_TEST_FAIL_FSR)"); }
    g_dev = dev; g_dev->AddRef();
    QueryPerformanceFrequency(&g_qpf);
    if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device5), (void**)&g_dev5))) return Fail("FSR: ID3D11Device5 not available (Windows 10 1703 or later needed)");
    {
        ID3D11DeviceContext* imm = nullptr; dev->GetImmediateContext(&imm);
        HRESULT hr = imm ? imm->QueryInterface(__uuidof(ID3D11DeviceContext4), (void**)&g_imm4) : E_FAIL;
        SafeRelease(imm);
        if (FAILED(hr)) return Fail("FSR: ID3D11DeviceContext4 not available");
    }

    // the game's adapter
    LUID luid{}; wchar_t adapterName[128] = L"?";
    {
        IDXGIDevice* xd = nullptr; IDXGIAdapter* ad = nullptr; DXGI_ADAPTER_DESC ds{};
        if (FAILED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd)) || FAILED(xd->GetAdapter(&ad)) || FAILED(ad->GetDesc(&ds))) {
            SafeRelease(ad); SafeRelease(xd); return Fail("FSR: could not query the game's adapter");
        }
        luid = ds.AdapterLuid; wcsncpy_s(adapterName, ds.Description, _TRUNCATE);
        SafeRelease(ad); SafeRelease(xd);
    }
    HMODULE d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); // never a d3d12.dll from the game folder
    auto createDev = d12 ? (PFN_D3D12_CREATE_DEVICE)GetProcAddress(d12, "D3D12CreateDevice") : nullptr;
    if (!createDev) return Fail("FSR: d3d12.dll not available");
    {
        IDXGIFactory4* f = nullptr; IDXGIAdapter1* ad = nullptr;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void**)&f)) || FAILED(f->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), (void**)&ad))) {
            SafeRelease(f); return Fail("FSR: game adapter not found through DXGI");
        }
        HRESULT hr = createDev(ad, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&g_d12);
        SafeRelease(ad); SafeRelease(f);
        if (FAILED(hr)) return Fail("FSR: D3D12 device creation failed (0x%08X) - DirectX 12 GPU needed", hr);
    }
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(g_d12->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&g_q))) return Fail("FSR: D3D12 queue creation failed");
    for (auto& a : g_alloc)
        if (FAILED(g_d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&a))) return Fail("FSR: D3D12 allocator creation failed");
    if (FAILED(g_d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0], nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&g_cl)))
        return Fail("FSR: D3D12 command list creation failed");
    g_cl->Close();
    // shared fence: created by D3D12, opened by D3D11
    if (FAILED(g_d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), (void**)&g_fence12))) return Fail("FSR: shared fence creation failed");
    {
        HANDLE h = nullptr;
        HRESULT hr = g_d12->CreateSharedHandle(g_fence12, nullptr, GENERIC_ALL, nullptr, &h);
        if (SUCCEEDED(hr)) { hr = g_dev5->OpenSharedFence(h, __uuidof(ID3D11Fence), (void**)&g_fence11); CloseHandle(h); }
        if (FAILED(hr)) return Fail("FSR: could not share a fence between D3D12 and D3D11 (0x%08X)", hr);
    }
    g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {   // optional: FSR GPU time (left out if the queue cannot take timestamps)
        D3D12_QUERY_HEAP_DESC hd{}; hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; hd.Count = kAllocs * 2;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = kAllocs * 2 * sizeof(UINT64); rd.Height = 1;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_q->GetTimestampFrequency(&g_tsFreq)) || !g_tsFreq
            || FAILED(g_d12->CreateQueryHeap(&hd, __uuidof(ID3D12QueryHeap), (void**)&g_tsHeap))
            || FAILED(g_d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&g_tsBuf))) {
            SafeRelease(g_tsHeap); SafeRelease(g_tsBuf); g_tsFreq = 0;
            Log("FSR: GPU timestamps not available (FSR GPU time not measured)");
        }
    }

    // FidelityFX runtime, next to this DLL: loader and upscaler must be AMD-signed (checked in the background at
    // start-up, and locked against changes from then on)
    wchar_t path[MAX_PATH]; swprintf_s(path, L"%s\\amd_fidelityfx_loader_dx12.dll", g_dir);
    for (VerifyFile f : { kVerFfxLoader, kVerFfxUpscaler }) {
        char why[200];
        const bool ok = Verify_Wait(f, why, sizeof(why));
        Log("FSR: %s", why);
        if (!ok) return Fail("FSR: not used because %s - reinstall the mod's files", why);
    }
    g_ffxDll = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_ffxDll) return Fail("FSR: amd_fidelityfx_loader_dx12.dll not found next to the mod's DLL (error %lu)", GetLastError());
    pCreate = (PfnFfxCreateContext)GetProcAddress(g_ffxDll, "ffxCreateContext");
    pDestroy = (PfnFfxDestroyContext)GetProcAddress(g_ffxDll, "ffxDestroyContext");
    pQuery = (PfnFfxQuery)GetProcAddress(g_ffxDll, "ffxQuery");
    pDispatch = (PfnFfxDispatch)GetProcAddress(g_ffxDll, "ffxDispatch");
    pConfigure = (PfnFfxConfigure)GetProcAddress(g_ffxDll, "ffxConfigure");
    if (!pCreate || !pDestroy || !pQuery || !pDispatch) return Fail("FSR: amd_fidelityfx_loader_dx12.dll is missing exports");
    {
        ffxQueryDescGetVersions q{}; q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE; q.device = g_d12;
        uint64_t count = kMaxVersions; q.outputCount = &count; q.versionIds = g_versionIds; q.versionNames = g_versionNames;
        ffxReturnCode_t rc = pQuery(nullptr, &q.header);
        g_nVersions = rc == FFX_API_RETURN_OK ? (int)(count < kMaxVersions ? count : kMaxVersions) : 0;
        if (!g_nVersions) return Fail("FSR: no FSR upscaler available (query 0x%X; is amd_fidelityfx_upscaler_dx12.dll in the game folder?)", rc);
        char list[256] = ""; size_t at = 0;
        for (int i = 0; i < g_nVersions && at < sizeof(list); ++i)
            at += snprintf(list + at, sizeof(list) - at, "%s%s", i ? ", " : "", g_versionNames[i] ? g_versionNames[i] : "?");
        Log("FSR: versions offered on %ls: %s", adapterName, list);
    }

    ID3DBlob* b = nullptr; ID3DBlob* err = nullptr;
    if (FAILED(D3DCompile(kShaders, strlen(kShaders), "relink_fsr", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &b, &err)))
        return Fail("FSR: VS compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
    dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_vs); b->Release();
    if (FAILED(D3DCompile(kShaders, strlen(kShaders), "relink_fsr", nullptr, nullptr, "PSDepth", "ps_5_0", 0, 0, &b, &err)))
        return Fail("FSR: PS compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
    dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_psDepth); b->Release();
    {
        ID3D11Device1* d1 = nullptr;
        if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&d1))) return Fail("FSR: no ID3D11Device1");
        D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel(), chosen;
        HRESULT hr = d1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &chosen, &g_ctxState);
        d1->Release();
        if (FAILED(hr)) return Fail("FSR: CreateDeviceContextState failed 0x%08X", hr);
    }
    g_state = kReady;
    snprintf(g_status, sizeof(g_status), "FSR: ready (waiting for the first frame)");
    Log("FSR: D3D12 device on %ls, shared fence ok, FidelityFX runtime loaded", adapterName);
    return true;
}

static bool Amd_Ready() { return g_state == kReady; }
static bool Amd_Failed() { return g_state == kFailed; }

static int Amd_GetVersions(const char** names, int max)
{
    int n = g_state == kReady ? g_nVersions : 0;
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) names[i] = g_versionNames[i] ? g_versionNames[i] : "?";
    return n;
}

static void ReleaseShared(Shared& s) { SafeRelease(s.t11); SafeRelease(s.r12); }

static void DestroyContext()
{
    if (g_ctx) { WaitIdle(); pDestroy(&g_ctx, nullptr); g_ctx = nullptr; Log("FSR: context released"); }
    g_key = {};
}

static void Amd_ReleaseFeature()
{
    DestroyContext();
    WaitIdle();
    MotionSharp_Release();
    SafeRelease(g_depthRtv);
    ReleaseShared(g_color); ReleaseShared(g_depth); ReleaseShared(g_mv); ReleaseShared(g_out); ReleaseShared(g_exposure);
    g_texRW = g_texRH = g_texOW = g_texOH = g_mvW = g_mvH = 0;
    if (g_state == kReady) snprintf(g_status, sizeof(g_status), "FSR: ready (idle)");
}

static void Amd_GetStatus(char* buf, size_t n) { strncpy_s(buf, n, g_status, _TRUNCATE); }

// Created by D3D11 as an NT-handle shared texture and opened by D3D12 (the D3D12 -> D3D11 direction is refused for
// plain committed textures on this driver: OpenSharedResource1 E_INVALIDARG). bind: D3D11_BIND_* (UAV/RT carry over).
static bool MakeShared(Shared& s, UINT w, UINT h, DXGI_FORMAT f, UINT bind, const void* init = nullptr, UINT pitch = 0)
{
    D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = f;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE | bind;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
    D3D11_SUBRESOURCE_DATA sd{ init, pitch, 0 };
    HRESULT hr = g_dev->CreateTexture2D(&d, init ? &sd : nullptr, &s.t11);
    if (FAILED(hr)) { Log("FSR: shared texture %ux%u fmt %d failed 0x%08X", w, h, (int)f, hr); return false; }
    IDXGIResource1* xr = nullptr; HANDLE hd = nullptr;
    hr = s.t11->QueryInterface(__uuidof(IDXGIResource1), (void**)&xr);
    if (SUCCEEDED(hr)) { hr = xr->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &hd); xr->Release(); }
    if (SUCCEEDED(hr)) { hr = g_d12->OpenSharedHandle(hd, __uuidof(ID3D12Resource), (void**)&s.r12); CloseHandle(hd); }
    if (FAILED(hr)) { Log("FSR: opening shared texture %ux%u fmt %d in D3D12 failed 0x%08X", w, h, (int)f, hr); ReleaseShared(s); return false; }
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
        Log("FSR: depth direction auto-detect: <0.5 %llu, >=0.5 %llu -> %s", lo, hi, g_depthReversed ? "reversed" : "standard");
    }
    st->Release();
}

static struct { bool valid; UINT rw, rh, renderW, renderH; float jx, jy; bool reset; } g_cap{};

// Same rule as dlss.cpp: private state only when the immediate-context state has to be kept.
template <class F> static bool InPrivateState(ID3D11DeviceContext* imm, bool preserve, F fn)
{
    if (!preserve) { bool ok = fn(); imm->ClearState(); return ok; }
    ID3D11DeviceContext1* c1 = nullptr;
    if (FAILED(imm->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1))) return Fail("FSR: no ID3D11DeviceContext1");
    ID3DDeviceContextState* prev = nullptr;
    c1->SwapDeviceContextState(g_ctxState, &prev);
    bool ok = fn();
    c1->SwapDeviceContextState(prev, nullptr);
    if (prev) prev->Release();
    c1->Release();
    return ok;
}

static bool Amd_Capture(ID3D11DeviceContext* imm, const DlssCapture& in, bool preserveState)
{
    if (g_state != kReady) return false;
    g_cap.valid = false;
    // Frame generation works on the same Direct3D 12 device: an error there takes FSR along, and its last picture would
    // stay on the screen. Failing here makes the built-in FSR take over (or the game's TAA, if this one was picked by hand).
    if (const HRESULT lost = g_d12->GetDeviceRemovedReason(); FAILED(lost)) return Fail("FSR: its Direct3D 12 device was lost (0x%08X) - restart the game to use it again", (unsigned)lost);
    D3D11_TEXTURE2D_DESC cd{}, md{};
    if (!TexDesc(in.color, &cd) || !TexDesc(in.motion, &md)) return false;
    if (!Rgba8(cd.Format) || cd.Width < in.renderW || cd.Height < in.renderH) {
        static int logs = 0;
        if (logs++ < 10) Log("FSR: unexpected colour input %ux%u fmt %d (render %ux%u) - frame left to the game's TAA", cd.Width, cd.Height, (int)cd.Format, in.renderW, in.renderH);
        return false;
    }
    // with automatic resolution the shared inputs (and FSR's max render size) are the largest render size, so a
    // render-size change re-creates nothing: FSR takes the current size per dispatch (renderSize)
    const UINT sw = cd.Width, sh = cd.Height;
    const bool fixedMax = Overlay_AutoRes() && in.maxW >= sw && in.maxH >= sh;
    const UINT rw = fixedMax ? in.maxW : sw, rh = fixedMax ? in.maxH : sh;
    const UINT mw = fixedMax && in.maxW > md.Width ? in.maxW : md.Width, mh = fixedMax && in.maxH > md.Height ? in.maxH : md.Height;
    if (g_texRW != rw || g_texRH != rh || !g_mv.t11 || g_mvW != mw || g_mvH != mh) {
        DestroyContext(); // max render size changes with the inputs
        WaitIdle();
        SafeRelease(g_depthRtv); ReleaseShared(g_color); ReleaseShared(g_depth); ReleaseShared(g_mv);
        g_picW = g_picH = 0;
        bool ok = MakeShared(g_color, rw, rh, HdrMod_Format(), D3D11_BIND_RENDER_TARGET)
               && MakeShared(g_depth, rw, rh, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_RENDER_TARGET)
               && MakeShared(g_mv, mw, mh, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET);
        if (ok) ok = SUCCEEDED(g_dev->CreateRenderTargetView(g_depth.t11, nullptr, &g_depthRtv));
        if (!ok) return Fail("FSR: shared input textures could not be created%s", Hook_WineVersion()
                                 ? " (Proton: D3D11/D3D12 resource sharing between DXVK and vkd3d-proton is not available on this setup)" : "");
        g_texRW = rw; g_texRH = rh; g_mvW = mw; g_mvH = mh;
        Log("FSR: shared input textures %ux%u (motion %ux%u fmt %d, colour fmt %d)%s", rw, rh, mw, mh, (int)md.Format, (int)cd.Format, fixedMax ? ", largest size for automatic resolution" : "");
    }
    return InPrivateState(imm, preserveState, [&]() -> bool {
        if (g_picW != in.renderW || g_picH != in.renderH) { // a step: nothing of a larger picture beside this one (margin.h)
            g_picW = in.renderW; g_picH = in.renderH;
#ifdef RELINK_DEV
            const auto rubbish = [&](bool after) { TestBeside(imm, g_color.t11, rw, rh, in.renderW, in.renderH, 0xFFFF00FF, after); TestBeside(imm, g_depth.t11, rw, rh, in.renderW, in.renderH, 0x3C23D70A, after); TestBeside(imm, g_mv.t11, mw, mh, in.renderW, in.renderH, 0xB2663266, after); };
            rubbish(false);
#endif
            Blank(g_dev, imm, g_color.t11); Blank(g_dev, imm, g_depth.t11); Blank(g_dev, imm, g_mv.t11);
#ifdef RELINK_DEV
            rubbish(true);
#endif
        }
        imm->CopySubresourceRegion(g_color.t11, 0, 0, 0, 0, in.color, 0, nullptr);
        imm->CopySubresourceRegion(g_mv.t11, 0, 0, 0, 0, in.motion, 0, nullptr);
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

static uint64_t VersionIdFor(const char* name)
{
    if (!name || !name[0] || !_stricmp(name, "auto")) return 0;
    for (int i = 0; i < g_nVersions; ++i) if (g_versionNames[i] && !_stricmp(name, g_versionNames[i])) return g_versionIds[i];
    return 0; // not offered on this GPU: automatic choice
}

static bool CreateContext(const CtxKey& key)
{
    ffxCreateBackendDX12Desc be{}; be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12; be.device = g_d12;
    ffxCreateContextDescUpscaleVersion ver{}; ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION; ver.version = FFX_UPSCALER_VERSION;
    ffxOverrideVersion ov{}; ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION; ov.versionId = key.version;
    ffxCreateContextDescUpscale cd{}; cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    cd.flags = key.flags; cd.maxRenderSize = { key.rw, key.rh }; cd.maxUpscaleSize = { key.ow, key.oh }; cd.fpMessage = &FfxMessage;
    cd.header.pNext = &be.header; be.header.pNext = &ver.header; ver.header.pNext = key.version ? &ov.header : nullptr;
    ffxReturnCode_t rc = pCreate(&g_ctx, &cd.header, nullptr);
    if (rc != FFX_API_RETURN_OK) { // older providers may not know the version descriptor
        g_ctx = nullptr;
        be.header.pNext = key.version ? &ov.header : nullptr;
        rc = pCreate(&g_ctx, &cd.header, nullptr);
    }
    if (rc != FFX_API_RETURN_OK || !g_ctx) { g_ctx = nullptr; return Fail("FSR: context creation %ux%u -> %ux%u failed (0x%X)", key.rw, key.rh, key.ow, key.oh, rc); }
    ffxQueryGetProviderVersion pv{}; pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    snprintf(g_provider, sizeof(g_provider), "%s", pQuery(&g_ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName ? pv.versionName : "FSR");
    g_key = key; g_scsSet = 1.0f;
    Log("FSR: context created %ux%u -> %ux%u, flags 0x%X, provider %s%s", key.rw, key.rh, key.ow, key.oh, key.flags, g_provider, key.version ? " (chosen in the menu)" : " (automatic)");
    return true;
}

static void Barrier(D3D12_RESOURCE_BARRIER* b, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    *b = {}; b->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b->Transition.pResource = r;
    b->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b->Transition.StateBefore = from; b->Transition.StateAfter = to;
}

static bool Amd_Run(ID3D11DeviceContext* imm, ID3D11Resource* output, bool preserveState) // pipeline state is touched only by the motion-dependent sharpening
{
    if (g_state != kReady || !g_cap.valid) return false;
    g_cap.valid = false;
    D3D11_TEXTURE2D_DESC od{};
    if (!TexDesc(output, &od) || !Rgba8(od.Format) || od.Width < g_cap.renderW || od.Height < g_cap.renderH) {
        static int logs = 0;
        if (logs++ < 10) Log("FSR: unexpected output %ux%u fmt %d (render %ux%u) - frame left to the game's TAA", od.Width, od.Height, (int)od.Format, g_cap.renderW, g_cap.renderH);
        return false;
    }
    const UINT ow = od.Width, oh = od.Height;
    DlssCalib cal{}; Overlay_GetDlssCalib(&cal);
    FsrSettings fs{}; Overlay_GetFsrSettings(&fs);
    if (g_texOW != ow || g_texOH != oh || !g_out.t11) {
        DestroyContext(); WaitIdle(); ReleaseShared(g_out);
        if (!MakeShared(g_out, ow, oh, HdrMod_Format(), D3D11_BIND_UNORDERED_ACCESS)) return Fail("FSR: shared output texture could not be created");
        if (!g_exposure.r12) { const float one = 1.0f; if (!MakeShared(g_exposure, 1, 1, DXGI_FORMAT_R32_FLOAT, 0, &one, 4)) return Fail("FSR: exposure texture could not be created"); }
        g_texOW = ow; g_texOH = oh;
        Log("FSR: shared output texture %ux%u (target fmt %d)", ow, oh, (int)od.Format);
    }
    const bool reversed = cal.depthMode == 2 || (cal.depthMode == 0 && g_depthReversed == 1);
    uint32_t flags = (reversed ? FFX_UPSCALE_ENABLE_DEPTH_INVERTED : 0) | (fs.srgb ? FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE : 0);
    { wchar_t ev[4]; if (DevEnv(L"RELINK_HOOK_FSRDEBUG", ev, 4) && ev[0] == L'1') flags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING; }
    CtxKey key{ g_cap.rw, g_cap.rh, ow, oh, flags, VersionIdFor(fs.version) };
    if (!g_ctx || !(key == g_key)) { DestroyContext(); if (!CreateContext(key)) return false; }
    if (pConfigure && fs.shadingChangeScale > 0 && fs.shadingChangeScale != g_scsSet) { // "Reduce ghosting"
        float v = fs.shadingChangeScale;
        ffxConfigureDescUpscaleKeyValue kv{}; kv.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
        kv.key = FFX_API_CONFIGURE_UPSCALE_KEY_FSHADINGCHANGESCALE; kv.ptr = &v;
        const ffxReturnCode_t crc = pConfigure(&g_ctx, &kv.header);
        g_scsSet = fs.shadingChangeScale; // also on failure: do not retry every frame
        static int logs = 0;
        if (logs++ < 20) Log("FSR: reduce ghosting: shading-change scale %.0f (%s)", v, crc == FFX_API_RETURN_OK ? "ok" : "not accepted by this FSR version");
    }

    // command allocator ring: wait only if this allocator's last use is still on the GPU
    g_allocIdx = (g_allocIdx + 1) % kAllocs;
    if (g_fence12->GetCompletedValue() < g_allocFence[g_allocIdx]) {
        g_fence12->SetEventOnCompletion(g_allocFence[g_allocIdx], g_fenceEvent);
        if (WaitForSingleObject(g_fenceEvent, 2000) != WAIT_OBJECT_0) return Fail("FSR: D3D12 queue stalled");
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
            g_amdMs = (float)(g_tsSumMs / g_tsN);
            static int logs = 0;
            if (logs++ < 20) Log("FSR: GPU time %.2f ms per frame on its D3D12 queue (average of %d frames)", g_amdMs, g_tsN);
            g_tsSumMs = 0; g_tsN = 0;
        }
    }
    g_alloc[g_allocIdx]->Reset();
    g_cl->Reset(g_alloc[g_allocIdx], nullptr);
    if (g_tsHeap) g_cl->EndQuery(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_allocIdx * 2);

    D3D12_RESOURCE_BARRIER b[5];
    const D3D12_RESOURCE_STATES rd = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Barrier(&b[0], g_color.r12, D3D12_RESOURCE_STATE_COMMON, rd); Barrier(&b[1], g_depth.r12, D3D12_RESOURCE_STATE_COMMON, rd);
    Barrier(&b[2], g_mv.r12, D3D12_RESOURCE_STATE_COMMON, rd); Barrier(&b[3], g_out.r12, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); Barrier(&b[4], g_exposure.r12, D3D12_RESOURCE_STATE_COMMON, rd);
    g_cl->ResourceBarrier(5, b);

    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    float dt = g_lastEval.QuadPart ? (float)((now.QuadPart - g_lastEval.QuadPart) * 1000.0 / g_qpf.QuadPart) : 16.7f;
    g_lastEval = now;
    float jx = -g_cap.jx, jy = g_cap.jy; // same convention as the DLSS path
    if (cal.flipJitX) jx = -jx;
    if (cal.flipJitY) jy = -jy;
    if (cal.noJitter) jx = jy = 0;
    ffxDispatchDescUpscale dd{}; dd.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dd.commandList = g_cl;
    dd.color = ffxApiGetResourceDX12(g_color.r12, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dd.depth = ffxApiGetResourceDX12(g_depth.r12, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dd.motionVectors = ffxApiGetResourceDX12(g_mv.r12, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dd.output = ffxApiGetResourceDX12(g_out.r12, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    dd.exposure = ffxApiGetResourceDX12(g_exposure.r12, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dd.jitterOffset = { jx, jy };
    dd.motionVectorScale = { (cal.flipMvX ? 1.0f : -1.0f) * (float)g_cap.renderW, (cal.flipMvY ? 1.0f : -1.0f) * (float)g_cap.renderH };
    dd.renderSize = { g_cap.renderW, g_cap.renderH };
    dd.upscaleSize = { ow, oh };
    // a separate strength for moving parts: FSR's own sharpening knows only one, so the mod's pass runs instead
    const int movingPct = Overlay_MovingSharpenPct();
    const bool wantMotion = movingPct >= 0 && movingPct != fs.sharpenPct;
    if (!wantMotion) MotionSharp_Release(); // not in use: give its textures back
    static bool motionBroken = false;                           // it could not be set up: FSR's own from the next frame on
    dd.enableSharpening = fs.sharpenPct > 0 && (!wantMotion || motionBroken);
    dd.sharpness = fs.sharpenPct / 100.0f;
    dd.frameTimeDelta = dt;
    dd.preExposure = 1.0f;
    dd.reset = g_cap.reset;
    dd.cameraNear = fs.camNear; dd.cameraFar = fs.camFar;
    dd.cameraFovAngleVertical = fs.fovDeg * 3.14159265f / 180.0f;
    dd.viewSpaceToMetersFactor = 1.0f;
    dd.flags = fs.srgb ? FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB : 0;
    ffxReturnCode_t rc = pDispatch(&g_ctx, &dd.header);

    for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    g_cl->ResourceBarrier(5, b);
    if (g_tsHeap) {
        g_cl->EndQuery(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_allocIdx * 2 + 1);
        g_cl->ResolveQueryData(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_allocIdx * 2, 2, g_tsBuf, g_allocIdx * 2 * sizeof(UINT64));
        g_tsPending[g_allocIdx] = rc == FFX_API_RETURN_OK;
    }
    g_cl->Close();
    if (rc != FFX_API_RETURN_OK) return Fail("FSR: dispatch failed (0x%X)", rc); // recorded list is never executed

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
    bool byMotion = false;
    if (wantMotion && !motionBroken) {
        byMotion = InPrivateState(imm, preserveState, [&]() -> bool {
            return MotionSharp_Run(g_dev, imm, { g_out.t11, g_mv.t11, g_cap.renderW, g_cap.renderH, ow, oh, fs.sharpenPct, movingPct }, output); });
        motionBroken = !byMotion;
    }
    if (!byMotion) imm->CopySubresourceRegion(output, 0, 0, 0, 0, g_out.t11, 0, nullptr);

    if (g_nEval++ < 3 || g_cap.reset)
        Log("FSR: evaluate #%llu %ux%u -> %ux%u jitter (%.3f, %.3f) reset %d dt %.1f ms", g_nEval, g_cap.renderW, g_cap.renderH, ow, oh, jx, jy, (int)g_cap.reset, dt);
    g_cap.reset = false;
    snprintf(g_status, sizeof(g_status), "FSR active: %u x %u -> %u x %u (%s%s%s)", g_cap.renderW, g_cap.renderH, ow, oh, g_provider,
             fs.sharpenPct > 0 || byMotion ? ", sharpened" : "", reversed ? ", reversed depth" : "");
    return true;
}

// ---------------------------------------------------------------- backend choice
// [fsr] backend: auto | amd_runtime | builtin. auto = the built-in D3D11 port (fsr11.cpp) under Wine/Proton, where the
// AMD runtime's D3D11 <-> D3D12 sharing is unavailable; elsewhere the AMD runtime (FSR 3.1.x, or FSR 4.1.x on Radeon GPUs it supports),
// and the built-in port if the runtime cannot start.
enum { kBeNone, kBeAmd, kBeBuiltin };
static int g_active = kBeNone;
static const char* BeName(int b) { return b == kBeAmd ? "AMD runtime (DirectX 12)" : "built-in (DirectX 11, experimental)"; }

// Reads the menu value directly (Overlay_FsrBackend): Overlay_GetFsrSettings resolves the automatic upscaler, which
// asks Fsr_Failed, so going through it here would recurse.
static int WantedBackend()
{
    const int b = Overlay_FsrBackend();
    if (b == kFsrBackendAmd) return kBeAmd;
    if (b == kFsrBackendBuiltin) return kBeBuiltin;
    if (Hook_WineVersion()) return kBeBuiltin;
    return Amd_Failed() ? kBeBuiltin : kBeAmd;
}

bool Fsr_EnsureInit(ID3D11Device* dev)
{
    int want = WantedBackend();
    bool ok = want == kBeAmd ? Amd_EnsureInit(dev) : Fsr11_EnsureInit(dev);
    if (!ok && want == kBeAmd && WantedBackend() == kBeBuiltin) { // automatic: runtime failed, try the built-in port
        Log("FSR: AMD runtime not available, trying the built-in FSR");
        want = kBeBuiltin; ok = Fsr11_EnsureInit(dev);
    }
    if (ok && g_active != want) Log("FSR: backend %s", BeName(want));
    g_active = ok ? want : kBeNone;
    return ok;
}

// A pending switch (menu change, or the AMD runtime failing on its first frame under automatic) counts as ready unless
// the target already failed: the hook only records capture/run points while this is true, and the switch itself
// happens at the next capture (render thread).
bool Fsr_Ready()
{
    const int want = WantedBackend();
    if (want != g_active) return want == kBeAmd ? !Amd_Failed() : !Fsr11_Failed();
    return g_active == kBeAmd ? Amd_Ready() : g_active == kBeBuiltin ? Fsr11_Ready() : false;
}

bool Fsr_Failed() // called by the automatic upscaler choice: must not call Overlay_GetFsrSettings (see WantedBackend)
{
    const int b = Overlay_FsrBackend();
    if (b == kFsrBackendAmd) return Amd_Failed();
    if (b == kFsrBackendBuiltin || Hook_WineVersion()) return Fsr11_Failed();
    return Amd_Failed() && Fsr11_Failed();
}

int Fsr_GetVersions(const char** names, int max) { return g_active == kBeAmd ? Amd_GetVersions(names, max) : 0; }

void Fsr_ReleaseFeature()
{
    if (g_active == kBeAmd) Amd_ReleaseFeature();
    else if (g_active == kBeBuiltin) Fsr11_Release();
}

bool Fsr_BuiltinActive() { return g_active == kBeBuiltin; }
float Fsr_AmdGpuMs() { return g_active == kBeAmd && g_state == kReady ? g_amdMs : 0.0f; }

void Fsr_GetStatus(char* buf, size_t n)
{
    int b = g_active;
    if (b == kBeNone) b = WantedBackend();
    if (b == kBeAmd) Amd_GetStatus(buf, n); else Fsr11_GetStatus(buf, n);
}

bool Fsr_Capture(ID3D11DeviceContext* imm, const DlssCapture& c, bool preserveState)
{
    const int want = WantedBackend();
    if (want != g_active) { // backend changed in the menu (or the active one failed): switch on the render thread
        Fsr_ReleaseFeature();
        ID3D11Device* d = nullptr; imm->GetDevice(&d);
        if (d) { Fsr_EnsureInit(d); d->Release(); }
    }
    return g_active == kBeAmd ? Amd_Capture(imm, c, preserveState) : g_active == kBeBuiltin ? Fsr11_Capture(imm, c, preserveState) : false;
}

bool Fsr_Run(ID3D11DeviceContext* imm, ID3D11Resource* output, bool preserveState)
{
    return g_active == kBeAmd ? Amd_Run(imm, output, preserveState) : g_active == kBeBuiltin ? Fsr11_Run(imm, output, preserveState) : false;
}

// relink_hook frame generation: Intel XeSS-FG (libxess_fg.dll) with XeLL (libxell.dll), one added picture per frame of
// the game. The two DLLs are an extra download. Off unless relink_hook.ini has [framegen] mode=xefg (the menu writes it);
// read once at start, a change needs a restart. While it is off nothing here loads, hooks or creates anything.
//
// XeSS-FG exists for Direct3D 12 only and brings its own swapchain, and a window takes one flip swapchain. So the game's
// CreateSwapChainForHwnd returns a stand-in (FgSwapChain):
//   back buffer   buffer 0 of a windowless (composition) D3D11 swapchain that is never presented: the game gets a real
//                 back buffer of its own device (same formats, views and resize rules), always the same texture
//   Present       D3D11 copies it into a shared texture and signals a fence -> D3D12 waits, copies it into XeSS-FG's back
//                 buffer, tags the frame's inputs, XeSS-FG presents the generated frame and the game's own
//   inputs        taken at the upscaler's two points (hook.cpp DoMarker): depth and motion at the capture, the upscaler's
//                 output (the picture without HUD) at the run point. A frame without them is shown without a generated one
//   pacing        XeLL: xellSleep after Present and the mod's frame rate limiter, markers as in latency.cpp; no Reflex then
// Any failure: one log line, and the game's picture goes on through a normal D3D11 swapchain. At creation the game simply
// gets that one; later the stand-in stays (the game holds it) and presents through a normal swapchain behind it.
//
// Tests (developer build): RELINK_TEST_FG_FAIL=init|version|context|swapchain|resize|present|inputs makes that step fail;
// RELINK_TEST_FG_SHOW=only|tag shows only the generated frames / marks them; RELINK_TEST_FG_UI=0 leaves the HUD to the
// interpolation; RELINK_TEST_FG_NOHUDLESS=1 withholds the HUD-less picture; RELINK_TEST_FG_LOG=1 full library log;
// RELINK_TEST_FG_HZ2=100: any display but the main one counts as 100 Hz; RELINK_TEST_FG_DRIVERMAX: see latency.cpp.
#define WIN32_LEAN_AND_MEAN
#include "framegen.h"
#include "overlay.h"
#include "latency.h"
#include "verify.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "xess_fg/xefg_swapchain_d3d12.h"
#ifdef RELINK_DEV
#include "xess_fg/xefg_swapchain_debug.h"
#endif
#include "xell/xell_d3d12.h"

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

// ---------------------------------------------------------------- settings
static bool g_want = false;
static int g_iniFps = 0;                             // [framegen] fps_limit: the game's own frames per second, 0 = automatic (SetLimit)

void FrameGen_Init(bool want, int fpsLimit)
{
    g_want = want; g_iniFps = fpsLimit;
    if (want) Log("frame generation: [framegen] mode=xefg fps_limit=%d", fpsLimit);
}
bool FrameGen_Wanted() { return g_want; }
int FrameGen_StartLimit() { return g_iniFps; }
bool FrameGen_FilesMissing() { return Verify_Missing(kVerXefg) || Verify_Missing(kVerXell); }

#ifdef RELINK_DEV
static bool TestIs(const wchar_t* name, const wchar_t* value) { wchar_t ev[32]; return DevEnv(name, ev, 32) && !_wcsicmp(ev, value); }
static constexpr const wchar_t* kFail = L"RELINK_TEST_FG_FAIL";
static constexpr int kMaxNotes = 20;                 // lines per session of the kinds that can repeat
#else
static constexpr bool TestIs(const wchar_t*, const wchar_t*) { return false; }
static constexpr const wchar_t* kFail = nullptr;
static constexpr int kMaxNotes = 5;
#endif

// ---------------------------------------------------------------- libraries, Direct3D 12 side
static struct {
    HMODULE fg, ll;
    decltype(&xefgSwapChainGetVersion) getVersion;
    decltype(&xefgSwapChainD3D12CreateContext) createContext;
    decltype(&xefgSwapChainSetLoggingCallback) setLog;
    decltype(&xefgSwapChainSetLatencyReduction) setLatency;
    decltype(&xefgSwapChainD3D12InitFromSwapChainDesc) initDesc;
    decltype(&xefgSwapChainD3D12GetSwapChainPtr) getPtr;
    decltype(&xefgSwapChainSetEnabled) setEnabled;
    decltype(&xefgSwapChainD3D12TagFrameResource) tagResource;
    decltype(&xefgSwapChainTagFrameConstants) tagConstants;
    decltype(&xefgSwapChainSetPresentId) setPresentId;
    decltype(&xefgSwapChainGetLastPresentStatus) lastStatus;
    decltype(&xefgSwapChainSetUiCompositionState) setUi;
#ifdef RELINK_DEV
    decltype(&xefgSwapChainEnableDebugFeature) debugFeature;
#endif
    decltype(&xefgSwapChainDestroy) destroy;
    decltype(&xellD3D12CreateContext) llCreate;
    decltype(&xellSetSleepMode) llSetSleep;
    decltype(&xellSleep) llSleep;
    decltype(&xellAddMarkerData) llMarker;
    decltype(&xellGetVersion) llVersion;
    decltype(&xellDestroyContext) llDestroy;
} X{};

static ID3D11Device* g_dev = nullptr;
static ID3D11Device5* g_dev5 = nullptr;
static ID3D11DeviceContext4* g_imm4 = nullptr;
static ID3D11Multithread* g_mt = nullptr;
static ID3D11VertexShader* g_vs = nullptr;
static ID3D11PixelShader* g_psDepth = nullptr;
static ID3DDeviceContextState* g_ctxState = nullptr;
static ID3D11Fence* g_in11 = nullptr;                // D3D11 -> D3D12 (shared)
static ID3D12Fence* g_in12 = nullptr;
static UINT64 g_inVal = 0;
static ID3D12Device* g_d12 = nullptr;
static ID3D12CommandQueue* g_q = nullptr;
static ID3D12Fence* g_done = nullptr;                // D3D12 queue progress
static UINT64 g_doneVal = 0;
static HANDLE g_doneEvent = nullptr;
static constexpr int kFinals = 3;                    // frames between the game's Present and the end of their GPU work
static ID3D12CommandAllocator* g_alloc[kFinals][2] = {}; // [0] before XeSS-FG's present, [1] after it (GPU time)
static ID3D12GraphicsCommandList* g_cl = nullptr;
static ID3D12QueryHeap* g_tsHeap = nullptr;
static ID3D12Resource* g_tsBuf = nullptr;
static UINT64 g_tsFreq = 0;

struct Shared { ID3D12Resource* r12; ID3D11Texture2D* t11; };
static void ReleaseShared(Shared& s) { SafeRelease(s.t11); SafeRelease(s.r12); }

// The finished pictures on their way to D3D12, used in turn.
struct Final { Shared tex; UINT64 done; bool ts; };
static Final g_final[kFinals] = {};
static int g_finalAt = 0;

// One frame's inputs. kFilling: captured, the upscaler has not run yet; kFull: complete; kUsed: with D3D12 until `done`.
enum { kFree, kFilling, kFull, kUsed };
struct Inputs {
    int state; uint64_t order; UINT64 done;          // done: 0 while the frame is being presented
    Shared depth, motion, hudless; ID3D11RenderTargetView* depthRtv;
    UINT tw, th;                                     // size of depth / motion
    UINT hw, hh;                                     // size of hudless
    UINT renderW, renderH; float jx, jy; bool reset, haveHudless, haveCam; float view[16], proj[16];
};
static constexpr int kInputs = 4;
static Inputs g_inp[kInputs] = {};
static uint64_t g_order = 0;

// Guards the state shared by the marker thread and the Present thread. Taken after the immediate context's own lock
// (the markers run inside it), never the other way round.
static CRITICAL_SECTION g_lock;
static INIT_ONCE g_lockOnce = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK InitLock(PINIT_ONCE, PVOID, PVOID*) { InitializeCriticalSection(&g_lock); return TRUE; }
struct Guard {
    Guard() { InitOnceExecuteOnce(&g_lockOnce, InitLock, nullptr, nullptr); EnterCriticalSection(&g_lock); }
    ~Guard() { LeaveCriticalSection(&g_lock); }
    Guard(const Guard&) = delete; Guard& operator=(const Guard&) = delete;
};
struct ImmGuard { // both, for work that also touches D3D11 objects
    ImmGuard() { g_mt->Enter(); InitOnceExecuteOnce(&g_lockOnce, InitLock, nullptr, nullptr); EnterCriticalSection(&g_lock); }
    ~ImmGuard() { LeaveCriticalSection(&g_lock); g_mt->Leave(); }
    ImmGuard(const ImmGuard&) = delete; ImmGuard& operator=(const ImmGuard&) = delete;
};

static std::atomic<bool> g_active{ false };          // XeSS-FG's swapchain is in use (false again after a failure)
static xefg_swapchain_handle_t g_xefg = nullptr;
static xell_context_handle_t g_xell = nullptr;
static std::atomic<uint32_t> g_frame{ 1 };           // frame ID, the same for XeLL and XeSS-FG
static std::atomic<int> g_phase{ 0 };                // XeLL markers: 0 none, 1 simulation, 2 render submit, 3 present
static std::atomic<int> g_limit{ 0 };
static uint64_t g_nCapture = 0, g_nNoSlot = 0, g_nDropped = 0, g_nHudSize = 0;
static double g_msSleep = 0, g_msPresent = 0, g_msRoom = 0; // Present thread: time inside xellSleep, XeSS-FG's Present, the wait for a free slot
static double NowMs() { static LARGE_INTEGER f{}; if (!f.QuadPart) QueryPerformanceFrequency(&f); LARGE_INTEGER q; QueryPerformanceCounter(&q); return (double)q.QuadPart * 1000.0 / (double)f.QuadPart; }
static FgStatus g_st{};                              // active is filled in by FrameGen_GetStatus
static std::atomic<bool> g_limitOn{ false };         // pictures are added, or were until a moment ago: the limit counts
static std::atomic<float> g_gpuMs{ 0.0f };
static int g_inputFails = 0;                         // shared textures for the inputs that could not be made

bool FrameGen_Active() { return g_active.load(std::memory_order_relaxed); }
int FrameGen_RealLimit() { return FrameGen_Active() && g_limitOn.load(std::memory_order_relaxed) ? g_limit.load(std::memory_order_relaxed) : 0; }
float FrameGen_GpuMs() { return FrameGen_Active() ? g_gpuMs.load(std::memory_order_relaxed) : 0.0f; }
void FrameGen_GetStatus(FgStatus* s) { Guard g; *s = g_st; s->active = FrameGen_Active(); }

static void FgLog(const char* msg, xefg_swapchain_logging_level_t level, void*)
{
    static std::atomic<int> n{ 0 };
    if (n++ < (level <= XEFG_SWAPCHAIN_LOGGING_LEVEL_INFO ? 400 : 3 * kMaxNotes)) Log("XeSS-FG (%d): %s", (int)level, msg);
}

static bool SmoothMotionLoaded() { return GetModuleHandleW(L"NvPresent64.dll") != nullptr || TestIs(L"RELINK_TEST_FRAMEGEN", L"1"); }

static double RefreshHz(HWND w)
{
    MONITORINFOEXW mi{}; mi.cbSize = sizeof(mi);
    DEVMODEW dm{}; dm.dmSize = sizeof(dm);
    if (!GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY), &mi)) return 60;
    if (!(mi.dwFlags & MONITORINFOF_PRIMARY) && TestIs(L"RELINK_TEST_FG_HZ2", L"100")) return 100;
    return EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 60;
}

// Loads one checked library next to the mod.
static HMODULE LoadChecked(VerifyFile f, const wchar_t* file, char* why, size_t n, FgWhy* plain)
{
    char v[200];
    if (!Verify_Wait(f, v, sizeof(v))) { snprintf(why, n, "%s", v); return nullptr; }
    wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\%s", g_dir, file);
    HMODULE m = LoadLibraryExW(p, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) {
        const DWORD e = GetLastError(); if (e == ERROR_MOD_NOT_FOUND) *plain = kFgRuntime;
        snprintf(why, n, "%ls could not be loaded (error %lu)%s", file, e, e == ERROR_MOD_NOT_FOUND ? ": the Microsoft Visual C++ 2015-2022 Redistributable (x64) is missing" : "");
    }
    return m;
}

static bool LoadLibraries(char* why, size_t n, FgWhy* plain)
{
    static bool ready = false;
    if (ready) return true;
    *plain = kFgFiles;
    for (VerifyFile f : { kVerXefg, kVerXell })      // both or none: nothing is loaded when one is missing
        if (Verify_Missing(f)) { snprintf(why, n, "%s is not next to the mod", f == kVerXefg ? "libxess_fg.dll" : "libxell.dll"); return false; }
    *plain = kFgSignature;
    if (!X.ll && (X.ll = LoadChecked(kVerXell, L"libxell.dll", why, n, plain)) == nullptr) return false;
    if (!X.fg && (X.fg = LoadChecked(kVerXefg, L"libxess_fg.dll", why, n, plain)) == nullptr) return false;
    *plain = kFgVersion;
    bool ok = true;
    auto get = [&](auto& fn, HMODULE m, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(m, name));
        if (!fn) { ok = false; snprintf(why, n, "%s is missing", name); } };
    get(X.getVersion, X.fg, "xefgSwapChainGetVersion"); get(X.createContext, X.fg, "xefgSwapChainD3D12CreateContext");
    get(X.setLog, X.fg, "xefgSwapChainSetLoggingCallback"); get(X.setLatency, X.fg, "xefgSwapChainSetLatencyReduction");
    get(X.initDesc, X.fg, "xefgSwapChainD3D12InitFromSwapChainDesc"); get(X.getPtr, X.fg, "xefgSwapChainD3D12GetSwapChainPtr");
    get(X.setEnabled, X.fg, "xefgSwapChainSetEnabled"); get(X.tagResource, X.fg, "xefgSwapChainD3D12TagFrameResource");
    get(X.tagConstants, X.fg, "xefgSwapChainTagFrameConstants"); get(X.setPresentId, X.fg, "xefgSwapChainSetPresentId");
    get(X.lastStatus, X.fg, "xefgSwapChainGetLastPresentStatus"); get(X.setUi, X.fg, "xefgSwapChainSetUiCompositionState");
    get(X.destroy, X.fg, "xefgSwapChainDestroy");
#ifdef RELINK_DEV
    get(X.debugFeature, X.fg, "xefgSwapChainEnableDebugFeature");
#endif
    get(X.llCreate, X.ll, "xellD3D12CreateContext"); get(X.llSetSleep, X.ll, "xellSetSleepMode"); get(X.llSleep, X.ll, "xellSleep");
    get(X.llMarker, X.ll, "xellAddMarkerData"); get(X.llVersion, X.ll, "xellGetVersion");
    get(X.llDestroy, X.ll, "xellDestroyContext");
    if (!ok) return false;
    // The structures passed to them are those of XeSS-FG 1.3 and XeLL 1.3 (XeSS SDK 3.0.2): the same major version, not older.
    xefg_swapchain_version_t v{}; X.getVersion(&v); xell_version_t lv{}; X.llVersion(&lv);
    if (v.major != 1 || v.minor < 3 || lv.major != 1 || lv.minor < 3 || TestIs(kFail, L"version")) {
        snprintf(why, n, "XeSS-FG %u.%u.%u with XeLL %u.%u.%u is not a version this mod works with (1.3 or newer, below 2)", v.major, v.minor, v.patch, lv.major, lv.minor, lv.patch);
        return false;
    }
    ready = true;
    return true;
}

static const char* kShaders = R"(
Texture2D<float> tDepth : register(t0);
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float PSDepth(float4 p : SV_Position) : SV_Target { return tDepth.Load(int3(p.xy, 0)); }
)";

// D3D12 device and queue on the game's adapter, the shared fence, the depth pass. Kept for the session.
static bool InitDevices(ID3D11Device* dev, char* why, size_t n)
{
    static bool ready = false;
    if (ready && dev == g_dev) return true;
    if (g_dev) { snprintf(why, n, "%s", ready ? "the game made a second Direct3D 11 device" : "an earlier attempt failed"); return false; }
    g_dev = dev; dev->AddRef();
    HRESULT hr = dev->QueryInterface(__uuidof(ID3D11Device5), (void**)&g_dev5);
    ID3D11DeviceContext* imm = nullptr; dev->GetImmediateContext(&imm);
    if (SUCCEEDED(hr)) hr = imm->QueryInterface(__uuidof(ID3D11DeviceContext4), (void**)&g_imm4);
    if (SUCCEEDED(hr)) hr = imm->QueryInterface(__uuidof(ID3D11Multithread), (void**)&g_mt);
    SafeRelease(imm);
    if (FAILED(hr)) { snprintf(why, n, "Direct3D 11.4 interfaces missing (0x%08X)", (unsigned)hr); return false; }
    g_mt->SetMultithreadProtected(TRUE);             // as the overlay does: Present and the command lists come from two threads

    HMODULE d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto createDev = d12 ? (PFN_D3D12_CREATE_DEVICE)GetProcAddress(d12, "D3D12CreateDevice") : nullptr;
    if (!createDev) { snprintf(why, n, "d3d12.dll not available"); return false; }
    {
        IDXGIDevice* xd = nullptr; IDXGIAdapter* ad = nullptr;
        hr = dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd);
        if (SUCCEEDED(hr)) hr = xd->GetAdapter(&ad);
        if (SUCCEEDED(hr)) hr = createDev(ad, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&g_d12);
        SafeRelease(ad); SafeRelease(xd);
        if (FAILED(hr)) { snprintf(why, n, "Direct3D 12 device creation failed (0x%08X)", (unsigned)hr); return false; }
    }
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = g_d12->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&g_q);
    for (auto& pair : g_alloc) for (auto& a : pair)
        if (SUCCEEDED(hr)) hr = g_d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&a);
    if (SUCCEEDED(hr)) hr = g_d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0][0], nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&g_cl);
    if (SUCCEEDED(hr)) hr = g_cl->Close();
    if (SUCCEEDED(hr)) hr = g_d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&g_done);
    if (SUCCEEDED(hr)) hr = g_d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), (void**)&g_in12);
    if (SUCCEEDED(hr)) {
        HANDLE h = nullptr;
        hr = g_d12->CreateSharedHandle(g_in12, nullptr, GENERIC_ALL, nullptr, &h);
        if (SUCCEEDED(hr)) { hr = g_dev5->OpenSharedFence(h, __uuidof(ID3D11Fence), (void**)&g_in11); CloseHandle(h); }
    }
    g_doneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (FAILED(hr) || !g_doneEvent) { snprintf(why, n, "Direct3D 12 queue or shared fence failed (0x%08X)", (unsigned)hr); return false; }
    {   // optional: GPU time of the generation
        D3D12_QUERY_HEAP_DESC hd{}; hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; hd.Count = kFinals * 2;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = kFinals * 2 * sizeof(UINT64); rd.Height = 1;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_q->GetTimestampFrequency(&g_tsFreq)) || FAILED(g_d12->CreateQueryHeap(&hd, __uuidof(ID3D12QueryHeap), (void**)&g_tsHeap))
            || FAILED(g_d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&g_tsBuf))) {
            SafeRelease(g_tsHeap); SafeRelease(g_tsBuf); g_tsFreq = 0;
        }
    }
    ID3DBlob *vs = nullptr, *ps = nullptr;
    hr = D3DCompile(kShaders, strlen(kShaders), "relink_fg", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, nullptr);
    if (SUCCEEDED(hr)) hr = D3DCompile(kShaders, strlen(kShaders), "relink_fg", nullptr, nullptr, "PSDepth", "ps_5_0", 0, 0, &ps, nullptr);
    if (SUCCEEDED(hr)) hr = dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g_vs);
    if (SUCCEEDED(hr)) hr = dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &g_psDepth);
    SafeRelease(vs); SafeRelease(ps);
    if (SUCCEEDED(hr)) {
        D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel(), chosen;
        hr = g_dev5->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &chosen, &g_ctxState);
    }
    if (FAILED(hr)) { snprintf(why, n, "depth pass creation failed (0x%08X)", (unsigned)hr); return false; }
    ready = true;
    return true;
}

// Waits on the CPU until the D3D12 queue has passed `v`.
static bool WaitDone(UINT64 v, DWORD ms)
{
    if (g_done->GetCompletedValue() >= v) return true;
    if (FAILED(g_done->SetEventOnCompletion(v, g_doneEvent))) return false;
    const ULONGLONG end = GetTickCount64() + ms;
    while (g_done->GetCompletedValue() < v) {        // the event may still be set from an earlier wait that timed out
        const ULONGLONG t = GetTickCount64();
        if (t >= end) return false;
        WaitForSingleObject(g_doneEvent, (DWORD)(end - t));
    }
    return true;
}
static bool WaitIdle()
{
    if (!g_q || !g_done) return true;
    g_q->Signal(g_done, ++g_doneVal);
    return WaitDone(g_doneVal, 5000);
}

// D3D11 texture with an NT handle, opened by D3D12 (the direction that works, see fsr.cpp).
static bool MakeShared(Shared& s, UINT w, UINT h, DXGI_FORMAT f, UINT bind)
{
    D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = f;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE | bind;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
    HRESULT hr = g_dev->CreateTexture2D(&d, nullptr, &s.t11);
    IDXGIResource1* xr = nullptr; HANDLE hd = nullptr;
    if (SUCCEEDED(hr)) hr = s.t11->QueryInterface(__uuidof(IDXGIResource1), (void**)&xr);
    if (SUCCEEDED(hr)) hr = xr->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &hd);
    SafeRelease(xr);
    if (SUCCEEDED(hr)) { hr = g_d12->OpenSharedHandle(hd, __uuidof(ID3D12Resource), (void**)&s.r12); CloseHandle(hd); }
    if (FAILED(hr)) { Log("frame generation: shared texture %ux%u fmt %d failed (0x%08X)", w, h, (int)f, (unsigned)hr); ReleaseShared(s); return false; }
    return true;
}

static void ReleaseInputs()
{
    for (Inputs& i : g_inp) { SafeRelease(i.depthRtv); ReleaseShared(i.depth); ReleaseShared(i.motion); ReleaseShared(i.hudless); i = Inputs{}; }
}

// ---------------------------------------------------------------- XeLL
static void Mark(xell_latency_marker_type_t t) { X.llMarker(g_xell, g_frame.load(std::memory_order_relaxed), t); }

void FrameGen_OnFrameStart()
{
    if (!FrameGen_Active() || g_phase.load() != 3) return;
    const double t = NowMs();
    X.llSleep(g_xell, g_frame.load());               // same thread as Present, which alone takes XeLL down
    g_msSleep += NowMs() - t;
    Mark(XELL_SIMULATION_START); g_phase = 1;
}

void FrameGen_OnRenderSubmit()
{
    int ph = 1;
    if (!FrameGen_Active() || !g_phase.compare_exchange_strong(ph, 2)) return;
    Guard g;                                         // not while a failure takes XeLL down
    if (FrameGen_Active()) { Mark(XELL_SIMULATION_END); Mark(XELL_RENDERSUBMIT_START); }
}

// ---------------------------------------------------------------- inputs (immediate context, execution order)
void FrameGen_Capture(ID3D11DeviceContext* imm, const DlssCapture& c, const float* view, const float* proj, bool preserveState)
{
    if (!FrameGen_Active()) return;
    Guard g;
    if (!FrameGen_Active()) return;
    ID3D11Device* d = nullptr; imm->GetDevice(&d); const bool same = d == g_dev; SafeRelease(d);
    D3D11_TEXTURE2D_DESC md{}; ID3D11Texture2D* mt = nullptr;
    if (!same || g_inputFails >= 3 || !c.depthSrv || !c.motion || FAILED(c.motion->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&mt))) return;
    mt->GetDesc(&md); mt->Release();
    ++g_nCapture;
    const UINT64 done = g_done->GetCompletedValue();
    Inputs* in = nullptr;
    for (Inputs& i : g_inp) {                        // the one the last capture left unfinished, else a free one
        if (i.state == kUsed && i.done && i.done <= done) i.state = kFree;
        if (i.state == kFilling || (i.state == kFree && !in)) in = &i;
        if (i.state == kFilling) break;
    }
    if (!in) { ++g_nNoSlot; return; }
    in->state = kFree;
    const UINT tw = c.maxW > md.Width ? c.maxW : md.Width, th = c.maxH > md.Height ? c.maxH : md.Height; // largest render size: made once
    if (in->tw != tw || in->th != th || !in->depthRtv) {
        SafeRelease(in->depthRtv); ReleaseShared(in->depth); ReleaseShared(in->motion); in->tw = in->th = 0;
        if (TestIs(kFail, L"inputs") || !MakeShared(in->depth, tw, th, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_RENDER_TARGET) || !MakeShared(in->motion, tw, th, DXGI_FORMAT_R16G16_FLOAT, 0)
            || FAILED(g_dev->CreateRenderTargetView(in->depth.t11, nullptr, &in->depthRtv))) { ++g_inputFails; return; } // DoPresent gives up after 3
        in->tw = tw; in->th = th;
    }
    imm->CopySubresourceRegion(in->motion.t11, 0, 0, 0, 0, c.motion, 0, nullptr);
    ID3D11DeviceContext1* c1 = nullptr; ID3DDeviceContextState* prev = nullptr;
    if (preserveState) {
        if (FAILED(imm->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1))) return;
        c1->SwapDeviceContextState(g_ctxState, &prev);
    }
    const D3D11_VIEWPORT vp{ 0, 0, (float)c.renderW, (float)c.renderH, 0, 1 };
    imm->OMSetRenderTargets(1, &in->depthRtv, nullptr);
    imm->RSSetViewports(1, &vp);
    imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    imm->IASetInputLayout(nullptr);
    imm->VSSetShader(g_vs, nullptr, 0);
    imm->PSSetShader(g_psDepth, nullptr, 0);
    imm->PSSetShaderResources(0, 1, &c.depthSrv);
    imm->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrv = nullptr; imm->PSSetShaderResources(0, 1, &nullSrv);
    imm->OMSetRenderTargets(0, nullptr, nullptr);
    if (c1) { c1->SwapDeviceContextState(prev, nullptr); if (prev) prev->Release(); c1->Release(); }
    else imm->ClearState();
    in->renderW = c.renderW; in->renderH = c.renderH; in->jx = c.jitterX; in->jy = c.jitterY; in->reset = c.reset;
    in->haveHudless = false; in->haveCam = view && proj;
    if (in->haveCam) for (int r = 0; r < 4; ++r) for (int k = 0; k < 4; ++k) { // column vectors -> XeSS-FG's row vectors
        in->view[k * 4 + r] = view[r * 4 + k]; in->proj[k * 4 + r] = proj[r * 4 + k]; }
    if (in->haveCam) in->proj[8] = in->proj[9] = 0;  // without the jitter (the game's proj[0][2] / proj[1][2])
    in->state = kFilling; in->order = ++g_order;
}

static UINT g_bbW = 0, g_bbH = 0;                    // the game's back buffer

void FrameGen_HudLess(ID3D11DeviceContext* imm, ID3D11Resource* output)
{
    if (!FrameGen_Active()) return;
    Guard g;
    if (!FrameGen_Active()) return;
    Inputs* in = nullptr;
    for (Inputs& i : g_inp) if (i.state == kFilling) in = &i;
    if (!in) return;
    in->state = kFull;
    static const bool withhold = TestIs(L"RELINK_TEST_FG_NOHUDLESS", L"1");
    D3D11_TEXTURE2D_DESC od{}; ID3D11Texture2D* ot = nullptr;
    if (withhold || !output || g_inputFails >= 3 || FAILED(output->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&ot))) return;
    ot->GetDesc(&od); ot->Release();
    const bool rgba8 = od.Format >= DXGI_FORMAT_R8G8B8A8_TYPELESS && od.Format <= DXGI_FORMAT_R8G8B8A8_SINT;
    if (od.Width != g_bbW || od.Height != g_bbH || !rgba8) { // must match the back buffer: that frame's HUD is interpolated
        if (++g_nHudSize <= 3) Log("frame generation: picture without HUD is %ux%u fmt %d, back buffer %ux%u: not used", od.Width, od.Height, (int)od.Format, g_bbW, g_bbH);
        return;
    }
    if (in->hw != od.Width || in->hh != od.Height || !in->hudless.t11) {
        ReleaseShared(in->hudless); in->hw = in->hh = 0;
        if (!MakeShared(in->hudless, od.Width, od.Height, DXGI_FORMAT_R8G8B8A8_UNORM, 0)) { ++g_inputFails; return; }
        in->hw = od.Width; in->hh = od.Height;
    }
    imm->CopySubresourceRegion(in->hudless.t11, 0, 0, 0, 0, output, 0, nullptr);
    in->haveHudless = true;
}

// The HUD is what differs between the finished picture and the picture without HUD. If the game changed the whole picture
// after the upscaler (brightness, a filter), everything would count as HUD and stand still in the generated frames. So now
// and then 64 small places of both are compared and the result is logged. Inside the ImmGuard of Generate. Developer build.
#ifdef RELINK_DEV
static ID3D11Texture2D* g_cmpTex = nullptr; static bool g_cmpWaits = false;
static void CompareHudLess(uint64_t frame, ID3D11Texture2D* hudless, ID3D11Texture2D* final, UINT w, UINT h)
{
    const UINT at = (UINT)(frame % 600);
    if (at == 330 && g_cmpWaits) {                   // copied 30 frames ago
        g_cmpWaits = false; D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(g_imm4->Map(g_cmpTex, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) return;
        int places = 0;
        for (UINT i = 0; i < 64; ++i) {
            bool diff = false;
            for (UINT y = 0; y < 8; ++y) for (UINT x = 0; x < 32; ++x) {
                const uint8_t* a = (const uint8_t*)m.pData + (size_t)y * m.RowPitch + i * 32 + x; const int d = (int)a[0] - (int)a[(size_t)8 * m.RowPitch];
                if (x % 4 != 3 && (d > 2 || d < -2)) diff = true;
            }
            places += diff;
        }
        g_imm4->Unmap(g_cmpTex, 0);
        static int logs = 0;
        if (logs++ < 20 || places > 48) Log("frame generation: the finished picture differs from the one without HUD in %d of 64 places%s", places,
            places > 48 ? ": nearly everywhere, so the scene may stand still in the generated frames" : "");
    }
    if (at != 300 || !hudless || w < 64 || h < 64) return;
    if (!g_cmpTex) {
        D3D11_TEXTURE2D_DESC d{}; d.Width = 64 * 8; d.Height = 16; d.MipLevels = d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &g_cmpTex))) return;
    }
    for (UINT i = 0; i < 64; ++i) {                  // an 8 x 8 grid of places, 8 x 8 pixels each
        const UINT x = (2 * (i % 8) + 1) * w / 16 - 4, y = (2 * (i / 8) + 1) * h / 16 - 4; const D3D11_BOX b{ x, y, 0, x + 8, y + 8, 1 };
        g_imm4->CopySubresourceRegion(g_cmpTex, 0, i * 8, 0, 0, hudless, 0, &b); g_imm4->CopySubresourceRegion(g_cmpTex, 0, i * 8, 8, 0, final, 0, &b);
    }
    g_cmpWaits = true;
}
#endif

// ---------------------------------------------------------------- the stand-in swapchain
namespace {
void Barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b.Transition.StateBefore = from; b.Transition.StateAfter = to;
    cl->ResourceBarrier(1, &b);
}

class FgSwapChain final : public IDXGISwapChain4 {
public:
    FgSwapChain(FgCreateFn orig, IDXGIFactory2* f, HWND w, const DXGI_SWAP_CHAIN_DESC1& d) : m_orig(orig), m_factory(f), m_hwnd(w), m_desc(d)
    {
        f->AddRef();
        m_latencySem = CreateSemaphoreW(nullptr, 1, 64, nullptr); // a waitable swapchain starts with a latency of 1
    }
    bool Start(char* why, size_t n, FgWhy* plain);   // makes everything; false: nothing is left of it

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** o) override
    {
        if (!o) return E_POINTER;
        if (r == __uuidof(IUnknown) || r == __uuidof(IDXGIObject) || r == __uuidof(IDXGIDeviceSubObject) || r == __uuidof(IDXGISwapChain)
            || r == __uuidof(IDXGISwapChain1) || r == __uuidof(IDXGISwapChain2) || r == __uuidof(IDXGISwapChain3) || r == __uuidof(IDXGISwapChain4)) {
            *o = static_cast<IDXGISwapChain4*>(this); AddRef(); return S_OK;
        }
        *o = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_refs); }
    ULONG STDMETHODCALLTYPE Release() override { const LONG n = InterlockedDecrement(&m_refs); if (!n) delete this; return (ULONG)n; }
    // IDXGIObject / IDXGIDeviceSubObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT n, const void* d) override { return m_back->SetPrivateData(g, n, d); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* u) override { return m_back->SetPrivateDataInterface(g, u); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* n, void* d) override { return m_back->GetPrivateData(g, n, d); }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID r, void** o) override { return m_factory->QueryInterface(r, o); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID r, void** o) override { return g_dev->QueryInterface(r, o); }
    // IDXGISwapChain
    HRESULT STDMETHODCALLTYPE Present(UINT sync, UINT flags) override { return DoPresent(sync, flags); }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT i, REFIID r, void** o) override { return i < m_desc.BufferCount ? m_back->GetBuffer(0, r, o) : DXGI_ERROR_INVALID_CALL; }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fs, IDXGIOutput* o) override
    {
        if (m_native) return m_native->SetFullscreenState(fs, o);
        if (!m_fg || Waitable()) return DXGI_ERROR_INVALID_CALL; // as DXGI answers for a waitable swapchain (the game's); XeSS-FG's is none and would go
        WaitIdle();
        const HRESULT hr = m_fg->SetFullscreenState(fs, o);
        Log("frame generation: SetFullscreenState(%d) -> 0x%08X%s", (int)fs, (unsigned)hr, fs ? " (nothing is generated in exclusive full screen)" : "");
        if (SUCCEEDED(hr)) { m_exclusive = fs != FALSE; m_enabled = false; } // XeSS-FG switches itself off: on again with the next frame
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fs, IDXGIOutput** o) override
    {
        if (Shown()) return Shown()->GetFullscreenState(fs, o);
        if (fs) *fs = FALSE;
        if (o) *o = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* d) override
    {
        if (!d) return DXGI_ERROR_INVALID_CALL;
        *d = {}; d->BufferDesc.Width = m_desc.Width; d->BufferDesc.Height = m_desc.Height; d->BufferDesc.Format = m_desc.Format;
        d->BufferDesc.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
        d->SampleDesc = m_desc.SampleDesc; d->BufferUsage = m_desc.BufferUsage; d->BufferCount = m_desc.BufferCount; d->OutputWindow = m_hwnd;
        BOOL fs = FALSE; GetFullscreenState(&fs, nullptr);
        d->Windowed = !fs; d->SwapEffect = m_desc.SwapEffect; d->Flags = m_desc.Flags;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags) override;
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* m) override { return Shown() ? Shown()->ResizeTarget(m) : DXGI_ERROR_INVALID_CALL; }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** o) override { if (Shown()) return Shown()->GetContainingOutput(o); if (o) *o = nullptr; return DXGI_ERROR_INVALID_CALL; }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* s) override { return Shown() ? Shown()->GetFrameStatistics(s) : DXGI_ERROR_FRAME_STATISTICS_DISJOINT; } // counts generated frames too
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* n) override { if (!n) return DXGI_ERROR_INVALID_CALL; *n = (UINT)m_presents; return S_OK; } // the game's own
    // IDXGISwapChain1
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* d) override { if (!d) return DXGI_ERROR_INVALID_CALL; *d = m_desc; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* d) override { return m_native ? m_native->GetFullscreenDesc(d) : m_fg ? m_fg->GetFullscreenDesc(d) : DXGI_ERROR_INVALID_CALL; }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* w) override { if (!w) return DXGI_ERROR_INVALID_CALL; *w = m_hwnd; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void** o) override { if (o) *o = nullptr; return DXGI_ERROR_INVALID_CALL; }
    HRESULT STDMETHODCALLTYPE Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS*) override { return DoPresent(sync, flags); } // always the whole picture
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** o) override { if (!o) return E_INVALIDARG; *o = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* c) override { return m_native ? m_native->SetBackgroundColor(c) : m_fg ? m_fg->SetBackgroundColor(c) : DXGI_ERROR_INVALID_CALL; }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* c) override { return m_native ? m_native->GetBackgroundColor(c) : m_fg ? m_fg->GetBackgroundColor(c) : DXGI_ERROR_INVALID_CALL; }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION) override { return DXGI_ERROR_INVALID_CALL; }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* r) override { if (!r) return E_INVALIDARG; *r = DXGI_MODE_ROTATION_IDENTITY; return S_OK; }
    // IDXGISwapChain2
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT w, UINT h) override { return w == m_desc.Width && h == m_desc.Height ? S_OK : DXGI_ERROR_INVALID_CALL; }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* w, UINT* h) override { if (!w || !h) return E_INVALIDARG; *w = m_desc.Width; *h = m_desc.Height; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT n) override
    {
        if (!(m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) || !n || n > 16) return DXGI_ERROR_INVALID_CALL;
        if (n > m_latency) ReleaseSemaphore(m_latencySem, (LONG)(n - m_latency), nullptr);
        m_latency = n; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* n) override { if (!n) return E_INVALIDARG; *n = m_latency; return S_OK; }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
    {   // a handle of the game's own to a semaphore that every Present raises: it outlives a change of the swapchain behind
        HANDLE h = nullptr;
        if (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)
            DuplicateHandle(GetCurrentProcess(), m_latencySem, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
        return h;
    }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F*) override { return DXGI_ERROR_INVALID_CALL; } // composition swapchains only
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F*) override { return DXGI_ERROR_INVALID_CALL; }
    // IDXGISwapChain3 / 4
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return 0; } // as every Direct3D 11 swapchain
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE c, UINT* s) override
    {
        if (!s) return E_INVALIDARG;
        *s = c == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT : 0; return S_OK; // 8-bit SDR only
    }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE c) override { return c == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? S_OK : DXGI_ERROR_INVALID_CALL; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags, const UINT*, IUnknown* const*) override { return ResizeBuffers(n, w, h, f, flags); }
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE t, UINT, void*) override { return t == DXGI_HDR_METADATA_TYPE_NONE ? S_OK : DXGI_ERROR_INVALID_CALL; }

private:
    ~FgSwapChain() { Stop(); SafeRelease(m_native); SafeRelease(m_back); m_factory->Release(); if (m_latencySem) CloseHandle(m_latencySem); }
    IDXGISwapChain* Shown() { return m_native ? static_cast<IDXGISwapChain*>(m_native) : m_fg; } // the one on the window; null: see NoPicture
    bool Waitable() const { return (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0; }
    HRESULT NoPicture();
    HRESULT DoPresent(UINT sync, UINT flags);
    bool Generate(UINT sync, UINT flags, HRESULT* result, char* why, size_t n);
    void AfterPresent(bool tagged);
    void UpdateStatus(const LARGE_INTEGER& now, const LARGE_INTEGER& qpf, UINT shown);
    bool FallBack(const char* why, FgWhy plain);
    void Stop();
    bool MakeFinals();
    void SetLimit(bool again);
    HMONITOR m_monitor = nullptr; double m_hz = 0;   // the display the limit belongs to

    volatile LONG m_refs = 1;
    FgCreateFn m_orig; IDXGIFactory2* m_factory; HWND m_hwnd; DXGI_SWAP_CHAIN_DESC1 m_desc; // m_desc: as the game asked for it
    IDXGISwapChain3* m_fg = nullptr;                 // XeSS-FG's swapchain
    IDXGISwapChain1* m_back = nullptr;               // windowless: the game's back buffer
    IDXGISwapChain1* m_native = nullptr;             // after a failure: normal swapchain on the window
    UINT m_fgFlags = 0; bool m_enabled = false, m_exclusive = false;
    HANDLE m_latencySem = nullptr; UINT m_latency = 1;
    uint64_t m_presents = 0;
    int m_noInput = 120;                             // frames in a row without inputs (at first: as after a long pause)
    LARGE_INTEGER m_last{}; double m_frameMs = 0;
    struct { uint64_t real, shown; double present, gpuMin; int gpuN, slow; LARGE_INTEGER t0; } m_ui{}; // for the menu, over about 2 s; slow: windows in a row below the limit
    // log figures since the last line
    struct { uint64_t real, shown, tagged, generated, hudless; int lastResult; double gpuMs; int gpuN; LARGE_INTEGER t0; } m_st{};
};

bool FgSwapChain::MakeFinals()
{
    for (Final& f : g_final) { ReleaseShared(f.tex); f.done = 0; f.ts = false; }
    g_bbW = m_desc.Width; g_bbH = m_desc.Height;
    for (Final& f : g_final) if (!MakeShared(f.tex, m_desc.Width, m_desc.Height, m_desc.Format, 0)) return false;
    return true;
}

// The limit is kept by the mod's own frame rate limiter (latency.cpp, through Overlay_FpsLimit). Measured on an RTX 5070 Ti
// at 120 Hz: with vsync XeLL's own limit was ignored (50 asked, 60 drawn), and at exactly half the refresh rate the
// finished frames queue up in front of the display (about 15 ms on the D3D12 queue per frame instead of 1.5 to 2).
// Follows the window to another display and a change of the display's mode (which comes with a resize).
// The driver's "Max Frame Rate" counts the shown frames. Above half of it the finished frames queue up in the same way
// (165 Hz display with that setting at 120: 27.9 ms from input to picture with 82, 17.8 to 18.5 ms with 59).
void FgSwapChain::SetLimit(bool again)
{
    const HMONITOR mon = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTOPRIMARY);
    if (mon == m_monitor && !again) return;
    m_monitor = mon;
    const double hz = RefreshHz(m_hwnd);
    if (hz == m_hz) return;
    m_hz = hz;
    static const int driverMax = Latency_DriverMaxFps(); // read once: it is a setting of the driver, not of the display
    const bool driver = driverMax > 0 && driverMax < hz;
    const int automatic = (int)((driver ? driverMax : hz) / 2 + 0.5) - 1;
    g_limit = g_iniFps ? g_iniFps : automatic < 20 ? 20 : automatic;
    char max[24] = "none"; if (driverMax > 0) snprintf(max, sizeof(max), "%d", driverMax);
    Log("frame generation: at most %d frames per second drawn by the game (%s, display %.0f Hz, NVIDIA Max Frame Rate %s)", g_limit.load(),
        g_iniFps ? "[framegen] fps_limit" : driver ? "just under half the driver's Max Frame Rate" : "just under half the refresh rate", hz, max);
}

bool FgSwapChain::Start(char* why, size_t n, FgWhy* plain)
{
    *plain = kFgCard;
    xell_result_t lr = X.llCreate(g_d12, &g_xell);
    if (lr != XELL_RESULT_SUCCESS || !g_xell) { g_xell = nullptr; snprintf(why, n, "XeLL context: %d", (int)lr); return false; }
    xefg_swapchain_result_t r = X.createContext(g_d12, &g_xefg);
    if (TestIs(kFail, L"context")) r = XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED_DEVICE;
    if (r < 0 || !g_xefg) { snprintf(why, n, "XeSS-FG context: %d", (int)r); Stop(); return false; }
    X.setLog(g_xefg, TestIs(L"RELINK_TEST_FG_LOG", L"1") ? XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG : XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, &FgLog, nullptr);
    r = X.setLatency(g_xefg, g_xell);
    if (r < 0) { snprintf(why, n, "XeSS-FG with XeLL: %d", (int)r); Stop(); return false; }
    *plain = kFgError;

    BOOL tearing = FALSE; IDXGIFactory5* f5 = nullptr;
    if (SUCCEEDED(m_factory->QueryInterface(__uuidof(IDXGIFactory5), (void**)&f5))) {
        if (FAILED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) tearing = FALSE;
        f5->Release();
    }
    if (!m_desc.Width || !m_desc.Height) { RECT rc{}; GetClientRect(m_hwnd, &rc); m_desc.Width = rc.right > 0 ? rc.right : 8; m_desc.Height = rc.bottom > 0 ? rc.bottom : 8; }
    DXGI_SWAP_CHAIN_DESC1 d = m_desc;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; if (d.BufferCount < 3) d.BufferCount = 3;
    d.Flags = m_fgFlags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    xefg_swapchain_d3d12_init_params_t ip{}; ip.maxInterpolatedFrames = 1; ip.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO;
    r = X.initDesc(g_xefg, m_hwnd, &d, nullptr, g_q, m_factory, &ip);
    if (r >= 0) r = X.getPtr(g_xefg, __uuidof(IDXGISwapChain3), (void**)&m_fg);
    if (r < 0 || !m_fg) { snprintf(why, n, "XeSS-FG swapchain: %d", (int)r); Stop(); return false; }
    if (Waitable()) m_factory->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER); // Alt+Enter does nothing to the game's own swapchain either

    d = m_desc; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; d.Flags = 0; d.BufferCount = 2; d.Scaling = DXGI_SCALING_STRETCH; d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    HRESULT hr = m_factory->CreateSwapChainForComposition(g_dev, &d, nullptr, &m_back);
    if (TestIs(kFail, L"swapchain")) hr = E_FAIL;
    if (FAILED(hr)) { snprintf(why, n, "back buffer for the game (0x%08X)", (unsigned)hr); Stop(); return false; }
    if (SmoothMotionLoaded()) { snprintf(why, n, "NVIDIA Smooth Motion is on for this game"); *plain = kFgSmoothMotion; Stop(); return false; }
    { ImmGuard g; if (!MakeFinals()) { snprintf(why, n, "shared textures"); *plain = kFgMemory; Stop(); return false; } }

    static const bool ui = !TestIs(L"RELINK_TEST_FG_UI", L"0");
    if (ui) X.setUi(g_xefg, XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED);
#ifdef RELINK_DEV
    if (TestIs(L"RELINK_TEST_FG_SHOW", L"only")) X.debugFeature(g_xefg, XEFG_SWAPCHAIN_DEBUG_FEATURE_SHOW_ONLY_INTERPOLATION, 1, nullptr);
    if (TestIs(L"RELINK_TEST_FG_SHOW", L"tag")) X.debugFeature(g_xefg, XEFG_SWAPCHAIN_DEBUG_FEATURE_TAG_INTERPOLATED_FRAMES, 1, nullptr);
#endif
    SetLimit(true);
    xell_sleep_params_t sp{}; sp.bLowLatencyMode = 1; // its own frame limit stays off, see SetLimit
    const xell_result_t sr = X.llSetSleep(g_xell, &sp);
    if (sr != XELL_RESULT_SUCCESS) Log("frame generation: XeLL sleep mode -> %d", (int)sr);
    xefg_swapchain_version_t v{}; X.getVersion(&v); xell_version_t lv{}; X.llVersion(&lv);
    Log("frame generation: XeSS-FG %u.%u.%u with XeLL %u.%u.%u on the game's window, %ux%u fmt %d, HUD %s", v.major, v.minor, v.patch, lv.major, lv.minor, lv.patch,
        m_desc.Width, m_desc.Height, (int)m_desc.Format, ui ? "taken from the finished picture" : "interpolated");
    { Guard g; g_st = {}; }
    g_inputFails = 0;
    Mark(XELL_SIMULATION_START); g_phase = 1;
    g_active = true;
    return true;
}

// Takes XeSS-FG off the window. XeSS-FG before XeLL, both after the GPU is done with them.
void FgSwapChain::Stop()
{
    if (!g_xell && !g_xefg && !m_fg) return;
    ImmGuard g;
    g_active = false; g_limitOn = false; g_gpuMs = 0; g_phase = 0;
    if (!WaitIdle()) Log("frame generation: the Direct3D 12 queue did not go idle within 5 s");
    if (g_xefg && m_enabled) X.setEnabled(g_xefg, 0);
    m_enabled = false;
    BOOL fs = FALSE;                                 // DXGI ends the program when a swapchain is released in exclusive full screen
    if (m_fg && SUCCEEDED(m_fg->GetFullscreenState(&fs, nullptr)) && fs) m_fg->SetFullscreenState(FALSE, nullptr);
    SafeRelease(m_fg);
    if (g_xefg) { const xefg_swapchain_result_t r = X.destroy(g_xefg); if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) Log("frame generation: XeSS-FG shutdown -> %d", (int)r); g_xefg = nullptr; }
    if (g_xell) { X.llDestroy(g_xell); g_xell = nullptr; }
    for (Final& f : g_final) { ReleaseShared(f.tex); f.done = 0; f.ts = false; }
    ReleaseInputs();
}

// The normal swapchain on a window XeSS-FG has just left. An overlay can hold the old swapchain a little longer (RTSS and
// others draw on it through D3D11On12, which lets go on a thread of its own), and until then DXGI refuses a second one.
HRESULT CreateNormal(FgCreateFn orig, IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d,
                     const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGISwapChain1** out, ULONGLONG waitMs = 2000)
{
    const ULONGLONG t0 = GetTickCount64();
    HRESULT hr = orig(f, dev, w, d, fd, nullptr, out);
    while (hr == E_ACCESSDENIED && GetTickCount64() - t0 < waitMs) { Sleep(5); hr = orig(f, dev, w, d, fd, nullptr, out); }
    if (GetTickCount64() - t0 > 100) Log("frame generation: waited %llu ms for another tool to let go of the old swapchain -> 0x%08X", (unsigned long long)(GetTickCount64() - t0), (unsigned)hr);
    return hr;
}

// Something failed after the game got this swapchain: a normal one takes over behind it. False: not yet (an overlay still
// holds the old one, say); every Present tries again, see NoPicture.
bool FgSwapChain::FallBack(const char* why, FgWhy plain)
{
    Stop();
    g_imm4->ClearState(); g_imm4->Flush();
    HRESULT hr = CreateNormal(m_orig, m_factory, g_dev, m_hwnd, &m_desc, nullptr, &m_native, 500);
    if (FAILED(hr)) m_native = nullptr;
    Log("frame generation: off for this session, %s; normal swapchain -> 0x%08X", why, (unsigned)hr);
    { Guard g; g_st = {}; g_st.why = plain; }
    return SUCCEEDED(hr);
}

// Neither swapchain is there: the frame is dropped. The game hears of an error only if its own device is gone.
HRESULT FgSwapChain::NoPicture()
{
    ReleaseSemaphore(m_latencySem, 1, nullptr);
    const HRESULT lost = g_dev->GetDeviceRemovedReason();
    return FAILED(lost) ? lost : S_OK;
}

HRESULT FgSwapChain::ResizeBuffers(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags)
{
    DXGI_SWAP_CHAIN_DESC1 d = m_desc;
    if (n) d.BufferCount = n;
    if (f != DXGI_FORMAT_UNKNOWN) d.Format = f;
    if (!w || !h) { RECT rc{}; GetClientRect(m_hwnd, &rc); if (!w) w = rc.right > 0 ? rc.right : 8; if (!h) h = rc.bottom > 0 ? rc.bottom : 8; }
    d.Width = w; d.Height = h; d.Flags = flags;
    HRESULT hr = m_back->ResizeBuffers(2, w, h, d.Format, 0); // fails like any other while the game still holds a view
    if (FAILED(hr)) { Log("frame generation: ResizeBuffers %ux%u fmt %d refused (0x%08X)", w, h, (int)f, (unsigned)hr); return hr; }
    if (m_native) { hr = m_native->ResizeBuffers(n, w, h, f, flags); if (SUCCEEDED(hr)) m_desc = d; return hr; }
    m_desc = d;
    if (!m_fg) return S_OK;                          // the next Present makes one of this size
    char why[160] = ""; FgWhy plain = kFgError;
    if (d.Format != DXGI_FORMAT_R8G8B8A8_UNORM) plain = kFgFormat, snprintf(why, sizeof(why), "back buffer format %d is not handled", (int)d.Format);
    else {
        ImmGuard g;
        if (!WaitIdle()) snprintf(why, sizeof(why), "the Direct3D 12 queue is stuck");
        else {
            hr = m_fg->ResizeBuffers(d.BufferCount < 3 ? 3 : d.BufferCount, w, h, d.Format, m_fgFlags);
            if (TestIs(kFail, L"resize")) hr = E_FAIL;
            if (FAILED(hr)) snprintf(why, sizeof(why), "ResizeBuffers %ux%u failed (0x%08X)", w, h, (unsigned)hr);
            else if (!MakeFinals()) plain = kFgMemory, snprintf(why, sizeof(why), "shared textures for %ux%u failed", w, h);
        }
    }
    if (why[0]) { FallBack(why, plain); return S_OK; }
    Log("frame generation: back buffer now %ux%u", w, h);
    SetLimit(true);
    return S_OK;
}

HRESULT FgSwapChain::DoPresent(UINT sync, UINT flags)
{
    if (flags & DXGI_PRESENT_TEST) return Shown() ? Shown()->Present(0, DXGI_PRESENT_TEST) : S_OK;
    HRESULT hr = S_OK; char why[160] = ""; FgWhy plain = kFgError;
    ++m_presents;
    if (!m_native && !m_fg) {
        if (FAILED(m_orig(m_factory, g_dev, m_hwnd, &m_desc, nullptr, nullptr, &m_native))) { m_native = nullptr; return NoPicture(); }
        Log("frame generation: the normal swapchain is there now");
    }
    if (!m_native) {
        if (m_presents % 64 == 0) {                  // Windows itself (Alt+Enter) can change this without SetFullscreenState
            BOOL fs = FALSE;
            if (SUCCEEDED(m_fg->GetFullscreenState(&fs, nullptr)) && (fs != FALSE) != m_exclusive) { m_exclusive = fs != FALSE; m_enabled = false; }
        }
        if (m_presents % 64 == 0 && SmoothMotionLoaded()) plain = kFgSmoothMotion, snprintf(why, sizeof(why), "NVIDIA Smooth Motion was loaded");
        else if (g_inputFails >= 3) plain = kFgMemory, snprintf(why, sizeof(why), "no shared textures for the frame's inputs");
        else if (TestIs(kFail, L"present") && m_presents == 100) snprintf(why, sizeof(why), "test: Present failed");
        else if (Generate(sync, flags, &hr, why, sizeof(why))) { ReleaseSemaphore(m_latencySem, 1, nullptr); return hr; }
        if (!FallBack(why, plain)) return NoPicture();
    }
    ID3D11Texture2D *from = nullptr, *to = nullptr;
    if (SUCCEEDED(m_back->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&from)) && SUCCEEDED(m_native->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&to)))
        g_imm4->CopyResource(to, from);
    SafeRelease(from); SafeRelease(to);
    if (!(m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)) flags &= ~DXGI_PRESENT_ALLOW_TEARING;
    hr = m_native->Present(sync, flags);
    if (hr != DXGI_ERROR_WAS_STILL_DRAWING) ReleaseSemaphore(m_latencySem, 1, nullptr);
    return hr;
}

// One frame of the game through XeSS-FG. False: `why` says what failed, and nothing was presented.
bool FgSwapChain::Generate(UINT sync, UINT flags, HRESULT* result, char* why, size_t n)
{
    LARGE_INTEGER now, qpf; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&qpf);
    if (m_last.QuadPart) m_frameMs = (now.QuadPart - m_last.QuadPart) * 1000.0 / qpf.QuadPart;
    m_last = now;
    SetLimit(false);
    FrameGen_OnRenderSubmit();                       // no ExecuteCommandList seen this frame: keep the marker order
    const uint32_t id = g_frame.load();
    Final& fin = g_final[g_finalAt];
    Inputs* in = nullptr;

    // Direct3D 11: the finished picture (HUD and menu included) into the shared texture; everything up to here is done
    // when the shared fence reaches the value.
    {
        ImmGuard g;
        ID3D11Texture2D* bb = nullptr;
        if (FAILED(m_back->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) { snprintf(why, n, "back buffer lost"); return false; }
        g_imm4->CopyResource(fin.tex.t11, bb);
        bb->Release();
        g_imm4->Signal(g_in11, ++g_inVal);
        g_imm4->Flush();
        for (Inputs& i : g_inp) if (i.state == kFull) {  // the newest complete inputs belong to this frame
            if (in) { ++g_nDropped; Inputs* old = in->order < i.order ? in : &i; if (old == in) in = &i; old->state = kFree; }
            else in = &i;
        }
        if (in) { in->state = kUsed; in->done = 0; }
#ifdef RELINK_DEV
        CompareHudLess(m_presents, in && in->haveHudless && in->hw == m_desc.Width && in->hh == m_desc.Height ? in->hudless.t11 : nullptr, fin.tex.t11, m_desc.Width, m_desc.Height);
#endif
    }

    // Direct3D 12
    m_noInput = in ? 0 : m_noInput + 1;
    const bool want = !m_exclusive && (in != nullptr || (m_enabled && m_noInput < 8)); // loading, menus, no upscaler: off
    // Nothing added for a while (loading, no upscaler chosen, exclusive full screen): the player's own limit counts again.
    g_limitOn = !m_exclusive && m_noInput < 120;
    if (want != m_enabled) {
        const xefg_swapchain_result_t r = X.setEnabled(g_xefg, want ? 1 : 0);
        static int logs = 0;
        if (logs++ < kMaxNotes || r < 0) Log("frame generation: %s -> %d (frame %u)", want ? "on" : m_exclusive ? "paused, exclusive full screen" : "paused, no upscaler inputs", (int)r, id);
        if (r < 0) { snprintf(why, n, "XeSS-FG could not be switched %s (%d)", want ? "on" : "off", (int)r); return false; }
        m_enabled = want;
    }
    if (fin.ts && g_tsBuf) {                         // this slot's last frame is done (waited for below): its GPU time
        D3D12_RANGE rr{ g_finalAt * 2 * sizeof(UINT64), (g_finalAt * 2 + 2) * sizeof(UINT64) }; void* p = nullptr;
        if (SUCCEEDED(g_tsBuf->Map(0, &rr, &p))) {
            const UINT64* t = (const UINT64*)p + g_finalAt * 2;
            if (t[1] > t[0]) {
                const double ms = (double)(t[1] - t[0]) * 1000.0 / (double)g_tsFreq;
                m_st.gpuMs += ms; ++m_st.gpuN;
                if (!m_ui.gpuN++ || ms < m_ui.gpuMin) m_ui.gpuMin = ms;
            }
            const D3D12_RANGE none{ 0, 0 }; g_tsBuf->Unmap(0, &none);
        }
        fin.ts = false;
    }
    ID3D12Resource* back = nullptr;
    HRESULT hr = m_fg->GetBuffer(m_fg->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&back);
    if (SUCCEEDED(hr)) hr = g_alloc[g_finalAt][0]->Reset();
    if (SUCCEEDED(hr)) hr = g_cl->Reset(g_alloc[g_finalAt][0], nullptr);
    if (FAILED(hr)) { SafeRelease(back); snprintf(why, n, "Direct3D 12 frame start failed (0x%08X)", (unsigned)hr); return false; }
    Barrier(g_cl, back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(g_cl, fin.tex.r12, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g_cl->CopyResource(back, fin.tex.r12);
    Barrier(g_cl, fin.tex.r12, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    Barrier(g_cl, back, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    back->Release();
    xefg_swapchain_result_t bad = XEFG_SWAPCHAIN_RESULT_SUCCESS;
    const bool tagged = in && m_enabled;
    if (tagged) {
        auto tag = [&](xefg_swapchain_resource_type_t type, ID3D12Resource* r, UINT w, UINT h) {
            xefg_swapchain_d3d12_resource_data_t rd{}; rd.type = type; rd.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
            rd.resourceSize = { w, h }; rd.pResource = r; rd.incomingState = D3D12_RESOURCE_STATE_COMMON;
            const xefg_swapchain_result_t t = X.tagResource(g_xefg, g_cl, id, &rd); if (t < 0 && bad >= 0) bad = t; };
        tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, in->motion.r12, in->renderW, in->renderH);
        tag(XEFG_SWAPCHAIN_RES_DEPTH, in->depth.r12, in->renderW, in->renderH);
        if (in->haveHudless && in->hw == m_desc.Width && in->hh == m_desc.Height) { tag(XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, in->hudless.r12, in->hw, in->hh); ++m_st.hudless; }
        // motion: UV, previous = current - mv -> pixels of the render size, current to previous; jitter as for the upscalers
        DlssCalib cal{}; Overlay_GetDlssCalib(&cal);
        xefg_swapchain_frame_constant_data_t k{};
        for (int i = 0; i < 4; ++i) k.viewMatrix[i * 5] = k.projectionMatrix[i * 5] = 1;
        if (in->haveCam) { memcpy(k.viewMatrix, in->view, sizeof(in->view)); memcpy(k.projectionMatrix, in->proj, sizeof(in->proj)); }
        auto half = [](float v) { return v < -0.5f ? -0.5f : v > 0.5f ? 0.5f : v; };
        k.jitterOffsetX = half(cal.flipJitX ? in->jx : -in->jx); k.jitterOffsetY = half(cal.flipJitY ? -in->jy : in->jy);
        k.motionVectorScaleX = (cal.flipMvX ? 1.0f : -1.0f) * (float)in->renderW; k.motionVectorScaleY = (cal.flipMvY ? 1.0f : -1.0f) * (float)in->renderH;
        k.resetHistory = in->reset; k.frameRenderTime = m_frameMs < 200 ? (float)m_frameMs : 0;
        const xefg_swapchain_result_t t = X.tagConstants(g_xefg, id, &k); if (t < 0 && bad >= 0) bad = t;
    }
    if (g_tsHeap) g_cl->EndQuery(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_finalAt * 2);
    hr = g_cl->Close();
    if (FAILED(hr) || bad < 0) { snprintf(why, n, "frame inputs refused (XeSS-FG %d, command list 0x%08X)", (int)bad, (unsigned)hr); return false; }
    g_q->Wait(g_in12, g_inVal);
    ID3D12CommandList* lists[] = { g_cl };
    g_q->ExecuteCommandLists(1, lists);

    X.setPresentId(g_xefg, id);
    Mark(XELL_RENDERSUBMIT_END); Mark(XELL_PRESENT_START); g_phase = 3;
    flags &= ~DXGI_PRESENT_DO_NOT_WAIT;              // this frame's work is submitted: it cannot be tried again
    if (sync || m_exclusive || !m_fgFlags) flags &= ~DXGI_PRESENT_ALLOW_TEARING;
    double t0 = NowMs();
    *result = m_fg->Present(sync ? 1 : 0, flags);    // XeLL allows no other interval
    { const double ms = NowMs() - t0; g_msPresent += ms; m_ui.present += ms; }
    Mark(XELL_PRESENT_END);

    if (g_tsHeap && SUCCEEDED(g_alloc[g_finalAt][1]->Reset()) && SUCCEEDED(g_cl->Reset(g_alloc[g_finalAt][1], nullptr))) {
        g_cl->EndQuery(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_finalAt * 2 + 1);
        g_cl->ResolveQueryData(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_finalAt * 2, 2, g_tsBuf, g_finalAt * 2 * sizeof(UINT64));
        if (SUCCEEDED(g_cl->Close())) { g_q->ExecuteCommandLists(1, lists); fin.ts = tagged; }
    }
    g_q->Signal(g_done, ++g_doneVal);
    { Guard g; fin.done = g_doneVal; if (in) in->done = g_doneVal; }
    if (FAILED(*result)) { snprintf(why, n, "Present -> 0x%08X (device 0x%08X)", (unsigned)*result, (unsigned)g_d12->GetDeviceRemovedReason()); return false; }

    AfterPresent(tagged);
    g_finalAt = (g_finalAt + 1) % kFinals;
    t0 = NowMs();
    const bool room = WaitDone(g_final[g_finalAt].done, 3000); // for the next frame
    g_msRoom += NowMs() - t0;
    if (!room) {
        snprintf(why, n, "the Direct3D 12 queue is stuck (device 0x%08X)", (unsigned)g_d12->GetDeviceRemovedReason());
        return false;
    }
    g_frame.fetch_add(1);
    return true;
}

// The menu's figures, and automatic resolution's: the smallest GPU time of the window, because the measured times also
// hold waits (for the display, for the game's own work on the card).
void FgSwapChain::UpdateStatus(const LARGE_INTEGER& now, const LARGE_INTEGER& qpf, UINT shown)
{
    if (!m_ui.t0.QuadPart) { m_ui.t0 = now; return; }
    ++m_ui.real; m_ui.shown += shown;
    const double sec = (double)(now.QuadPart - m_ui.t0.QuadPart) / qpf.QuadPart;
    if (sec < 2) return;
    const double real = m_ui.real / sec;
    // Frames pile up in XeSS-FG's Present: something else is the brake, and the pile adds input delay.
    const int slow = m_enabled && real < g_limit.load() * 0.95 && m_ui.present / m_ui.real > 5 ? m_ui.slow + 1 : 0;
    const int better = (int)(real + 0.5) - 1 < 20 ? 20 : (int)(real + 0.5) - 1;
    static int hints = 0;
    if (slow == 3 && hints++ < 3)
        Log("frame generation: less than its limit of %d and waiting in Present: the graphics card is fully busy, or another limit counts the shown frames "
            "(NVIDIA \"Max Frame Rate\", RTSS). For less delay set [framegen] fps_limit to %d, or raise that limit", g_limit.load(), better);
    // While they pile up, every measured time holds the wait for the display: the last good one stays.
    if (!m_enabled) g_gpuMs = 0.0f;
    else if (!slow && m_ui.gpuN) g_gpuMs = (float)m_ui.gpuMin;
    { Guard g; g_st.generating = m_enabled; g_st.exclusive = m_exclusive; g_st.real = (float)real; g_st.shown = (float)(m_ui.shown / sec); g_st.hintFps = slow >= 3 ? better : 0; }
    m_ui = {}; m_ui.slow = slow; m_ui.t0 = now;
}

// Counts what was shown and logs it now and then.
void FgSwapChain::AfterPresent(bool tagged)
{
    xefg_swapchain_present_status_t s{};
    X.lastStatus(g_xefg, &s);
    LARGE_INTEGER now, qpf; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&qpf);
    if (!m_st.t0.QuadPart) { m_st.t0 = now; return; }
    ++m_st.real; m_st.shown += s.framesPresented;
    UpdateStatus(now, qpf, s.framesPresented);
    if (tagged) {
        ++m_st.tagged;
        if (s.framesPresented > 1) ++m_st.generated;
        if (s.frameGenResult != XEFG_SWAPCHAIN_RESULT_SUCCESS && s.frameGenResult != m_st.lastResult) {
            static int logs = 0;
            if (logs++ < 2 * kMaxNotes) Log("frame generation: frame %u: result %d, %u frame%s shown", g_frame.load(), (int)s.frameGenResult, s.framesPresented, s.framesPresented == 1 ? "" : "s");
        }
        m_st.lastResult = s.frameGenResult;
    }
    const double sec = (double)(now.QuadPart - m_st.t0.QuadPart) / qpf.QuadPart;
#ifdef RELINK_DEV
    const uint64_t every = m_presents < 2000 ? 300 : 3600;
#else
    const uint64_t every = m_presents < 310 ? 300 : m_presents < 5000 ? 3600 : 36000; // after 300 frames, about a minute, then rarely
#endif
    if (m_st.real < every) return;
    Log("frame generation: %.1f fps drawn by the game, %.1f shown; %llu frames: %llu with inputs, %llu with a picture without HUD, %llu got a generated frame; "
        "%.2f ms per frame on the D3D12 queue (its waits included); waited per frame: XeLL %.2f, Present %.2f, free slot %.2f ms; inputs dropped %llu, no free slot %llu",
        m_st.real / sec, m_st.shown / sec, (unsigned long long)m_st.real, (unsigned long long)m_st.tagged, (unsigned long long)m_st.hudless,
        (unsigned long long)m_st.generated, m_st.gpuN ? m_st.gpuMs / m_st.gpuN : 0.0, g_msSleep / m_st.real, g_msPresent / m_st.real, g_msRoom / m_st.real, (unsigned long long)g_nDropped, (unsigned long long)g_nNoSlot);
    g_msSleep = g_msPresent = g_msRoom = 0;
    const int last = m_st.lastResult; m_st = {}; m_st.lastResult = last; m_st.t0 = now;
}
} // namespace

bool FrameGen_CreateSwapChain(FgCreateFn orig, IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d,
                              const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* o, IDXGISwapChain1** out)
{
    if (!g_want) return false;
    char why[240] = ""; FgWhy plain = kFgError;
    bool tookWindow = false;                         // XeSS-FG's swapchain may have been on the window
    ID3D11Device* d11 = nullptr;
    if (!f || !dev || !d || !out || !w) return false; // let DXGI answer that
    if (Hook_WineVersion()) plain = kFgProton, snprintf(why, sizeof(why), "not under Wine / Proton");
    else if (Hook_D3DWrapped()) plain = kFgWrapped, snprintf(why, sizeof(why), "another tool wraps Direct3D 11");
    else if (SmoothMotionLoaded()) plain = kFgSmoothMotion, snprintf(why, sizeof(why), "NVIDIA Smooth Motion is on for this game");
    else if (g_xefg || g_xell) snprintf(why, sizeof(why), "only one swapchain at a time");
    else if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device), (void**)&d11))) snprintf(why, sizeof(why), "not a Direct3D 11 swapchain");
    else if (d->Format != DXGI_FORMAT_R8G8B8A8_UNORM || d->SampleDesc.Count != 1 || d->Stereo
             || (d->SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD && d->SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) || (fd && !fd->Windowed) || o)
        plain = (fd && !fd->Windowed) || o ? kFgFullscreen : d->Format != DXGI_FORMAT_R8G8B8A8_UNORM ? kFgFormat : kFgError,
        snprintf(why, sizeof(why), "this kind of swapchain is not handled (fmt %d, swap effect %d, exclusive %d)", (int)d->Format, (int)d->SwapEffect, fd && !fd->Windowed);
    else if (TestIs(kFail, L"init")) snprintf(why, sizeof(why), "test: start failed");
    else if (LoadLibraries(why, sizeof(why), &plain) && (plain = kFgCard, InitDevices(d11, why, sizeof(why)))) {
        FgSwapChain* sc = new FgSwapChain(orig, f, w, *d);
        if (sc->Start(why, sizeof(why), &plain)) { *out = sc; SafeRelease(d11); return true; }
        sc->Release();
        tookWindow = true;
    }
    SafeRelease(d11);
    { Guard g; g_st = {}; g_st.why = plain; }
    Log("frame generation: not started, %s; the game gets its normal swapchain", why);
    if (tookWindow && SUCCEEDED(CreateNormal(orig, f, dev, w, d, fd, out))) return true;
    return false;
}

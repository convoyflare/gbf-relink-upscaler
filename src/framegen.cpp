// relink_hook frame generation: Intel XeSS-FG (libxess_fg.dll) with XeLL (libxell.dll), NVIDIA DLSS-FG (nvngx_dlssg.dll) or
// AMD FSR (amd_fidelityfx_framegeneration_dx12.dll), one added picture per frame of the game. The last two only make the
// picture (dlssg.cpp, fsrfg.cpp), showing it is in fgshow.cpp. The DLLs are extra files. Off by default; chosen in the menu at
// any time, kept as [framegen] mode=xefg, dlssg or fsrfg in relink_hook.ini.
// Until a generator is chosen nothing here loads, hooks or creates anything; the libraries and Direct3D 12 come with the first
// switching on (one used before gets ready while the game loads).
//
// XeSS-FG exists for Direct3D 12 only and brings its own swapchain, and a window takes one flip swapchain. So the pictures are
// shown in a window of the mod's own over the game's ("the window over the game's" below). The game keeps its own swapchain,
// untouched; its Present is left out while ours is there. What the two share is FgSwapChain: the way a frame takes from the
// game's back buffer to the generator.
//
// The way it was before, still there for comparing (developer build, RELINK_TEST_FG_LAYER=0): the game's CreateSwapChainForHwnd
// returns FgSwapChain itself as a stand-in, from the start and also while it is off:
//   behind it     off: a normal D3D11 swapchain on the window, the finished picture is copied into it. On: XeSS-FG's or
//                 fgshow.cpp's. Changed between two frames (FollowChoice); the game holds nothing of either
//   back buffer   buffer 0 of a windowless (composition) D3D11 swapchain that is never presented: the game gets a real
//                 back buffer of its own device (same formats, views and resize rules), always the same texture
//   Present       D3D11 copies it into a shared texture and signals a fence -> D3D12 waits, copies it into XeSS-FG's back
//                 buffer, tags the frame's inputs, XeSS-FG presents the generated frame and the game's own
//   inputs        taken at the upscaler's two points (hook.cpp DoMarker): depth and motion at the capture, the upscaler's
//                 output (the picture without HUD) at the run point. A frame without them is shown without a generated one
//   pacing        XeLL: xellSleep after Present and the mod's frame rate limiter, markers as in latency.cpp; no Reflex then
// Any failure: one log line, and the game's picture goes on through the normal D3D11 swapchain until the player chooses again.
//
// Tests (developer build): RELINK_TEST_FG_FAIL=init|version|context|swapchain|resize|present|inputs makes that step fail;
// RELINK_TEST_FG_SHOW=only|tag shows only the generated frames / marks them; RELINK_TEST_FG_UI=0 leaves the HUD to the
// interpolation; RELINK_TEST_FG_NOHUDLESS=1 withholds the HUD-less picture; RELINK_TEST_FG_LOG=1 full library log;
// RELINK_TEST_FG_BEHIND=0 (or F6): without fgbehind.cpp; RELINK_TEST_FG_STILL=0: a repeated frame counts as a new one;
// RELINK_TEST_FG_NOFILES=1: as if the DLLs were not there; RELINK_TEST_FGSEQ (overlay.cpp) switches at given frames;
// RELINK_TEST_FG_HZ2=100: any display but the main one counts as 100 Hz; RELINK_TEST_FG_DRIVERMAX: see latency.cpp.
#define WIN32_LEAN_AND_MEAN
#include "framegen.h"
#include "margin.h"
#include "fgshow.h"
#include "fgbehind.h"
#include "fgunder.h"
#include "overlay.h"
#include "latency.h"
#include "verify.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <atomic>
#include <optional>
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
static std::atomic<int> g_want{ kFgOff };            // the player's choice
static std::atomic<int> g_iniFps{ 0 };               // [framegen] fps_limit: the game's own frames per second, 0 = automatic (SetLimit)
static FgKind g_kind = kFgOff;                       // the generator on the window, or being put there (Present thread)

static const struct { const char *key, *name; } kKinds[kFgKinds] = { { "off", "" }, { "xefg", "XeSS-FG" }, { "dlssg", "DLSS-FG" }, { "fsrfg", "FSR-FG" } };
const char* FrameGen_Key(int kind) { return kKinds[kind > 0 && kind < kFgKinds ? kind : kFgOff].key; }
FgKind FrameGen_FromKey(const char* key) { for (int i = 1; i < kFgKinds; ++i) if (!_stricmp(key, kKinds[i].key)) return (FgKind)i; return kFgOff; }
// The generators that only make the picture. Null: XeSS-FG, which has a swapchain of its own.
static const FgMaker* Maker(int kind) { return kind == kFgDlss ? &kMakeDlss : kind == kFgFsr ? &kMakeFsr : nullptr; }

void FrameGen_Choose(int kind, int fpsLimit)
{
    kind = kind > kFgOff && kind < kFgKinds ? kind : kFgOff;
    g_iniFps.store(fpsLimit, std::memory_order_relaxed); g_want.store(kind, std::memory_order_relaxed);
    static bool first = true;
    if (first && kind) Log("frame generation: [framegen] mode=%s fps_limit=%d", FrameGen_Key(kind), fpsLimit);
    first = false;
}
FgKind FrameGen_Kind() { return (FgKind)g_want.load(std::memory_order_relaxed); }
bool FrameGen_Wanted() { return FrameGen_Kind() != kFgOff; }

#ifdef RELINK_DEV
static bool TestIs(const wchar_t* name, const wchar_t* value) { wchar_t ev[32]; return DevEnv(name, ev, 32) && !_wcsicmp(ev, value); }
static constexpr const wchar_t* kFail = L"RELINK_TEST_FG_FAIL";
static constexpr int kMaxNotes = 20;                 // lines per session of the kinds that can repeat
#else
static constexpr bool TestIs(const wchar_t*, const wchar_t*) { return false; }
static constexpr const wchar_t* kFail = nullptr;
static constexpr int kMaxNotes = 5;
#endif

bool FrameGen_FilesMissing(int kind)
{
    if (TestIs(L"RELINK_TEST_FG_NOFILES", L"1")) return true;
    return kind == kFgDlss ? Verify_Missing(kVerDlssg) : kind == kFgFsr ? Verify_Missing(kVerFsrFg) : Verify_Missing(kVerXefg) || Verify_Missing(kVerXell);
}

// Another tool between the game and Direct3D 11. Underneath ReShade it works, see overlay.h; an HDR mod's 10-bit picture (HDR10) too then.
static bool Between() { return Hook_D3DBetween() && !Hook_FgUnder(); }
static bool NoWayUnder() { return Between() || (Hook_FgUnder() && !Overlay_UnderReady()); } // once the game shows pictures: the real swapchain must be known
static bool FormatOk(DXGI_FORMAT f, int) { return f == DXGI_FORMAT_R8G8B8A8_UNORM || (f == DXGI_FORMAT_R10G10B10A2_UNORM && Hook_FgUnder() && Overlay_UnderHdr10()); }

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
static Shared g_early[kFinals] = {}; static bool g_haveEarly = false; // under ReShade: the same pictures before its effects
static int g_finalAt = 0;

// One frame's inputs. kFilling: captured, the upscaler has not run yet; kFull: complete; kUsed: with D3D12 until `done`.
enum { kFree, kFilling, kFull, kUsed };
struct Inputs {
    int state; uint64_t order; UINT64 done;          // done: 0 while the frame is being presented
    Shared depth, motion, hudless; ID3D11RenderTargetView* depthRtv;
    UINT tw, th;                                     // size of depth / motion
    UINT hw, hh; DXGI_FORMAT hf;                     // size and format of hudless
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

static std::atomic<bool> g_starting{ false };         // one gets ready on a thread of its own, or is about to
static std::atomic<bool> g_active{ false };          // XeSS-FG's swapchain is in use (false again after a failure)
static xefg_swapchain_handle_t g_xefg = nullptr;
static xell_context_handle_t g_xell = nullptr;
static std::atomic<uint32_t> g_frame{ 1 };           // frame ID, the same for XeLL and XeSS-FG
static std::atomic<int> g_phase{ 0 };                // XeLL markers: 0 none, 1 simulation, 2 render submit, 3 present
static std::atomic<int> g_limit{ 0 }, g_most{ 0 };   // the limit that counts; the highest one that makes sense on this screen
static uint64_t g_nCapture = 0, g_nNoSlot = 0, g_nDropped = 0, g_nHudSize = 0;
static double g_msSleep = 0, g_msPresent = 0, g_msRoom = 0; // Present thread: time inside xellSleep, XeSS-FG's Present, the wait for a free slot
static double NowMs() { static LARGE_INTEGER f{}; if (!f.QuadPart) QueryPerformanceFrequency(&f); LARGE_INTEGER q; QueryPerformanceCounter(&q); return (double)q.QuadPart * 1000.0 / (double)f.QuadPart; }
static FgStatus g_st{};                              // active is filled in by FrameGen_GetStatus
static std::atomic<bool> g_limitOn{ false };         // pictures are added, or were until a moment ago: the limit counts
static std::atomic<float> g_gpuMs{ 0.0f };  // -1: generating, but not measured yet
static int g_inputFails = 0;                         // shared textures for the inputs that could not be made

bool FrameGen_Active() { return g_active.load(std::memory_order_relaxed); }
bool FrameGen_Starting() { return g_starting.load(std::memory_order_relaxed); }
FgKind FrameGen_Running() { return FrameGen_Active() ? g_kind : kFgOff; }
int FrameGen_RealLimit() { return FrameGen_Active() && g_limitOn.load(std::memory_order_relaxed) ? g_limit.load(std::memory_order_relaxed) : 0; }
float FrameGen_GpuMs() { return FrameGen_Active() ? g_gpuMs.load(std::memory_order_relaxed) : 0.0f; }
static bool LayerMode();
void FrameGen_GetStatus(FgStatus* s) { Guard g; *s = g_st; s->active = FrameGen_Active() || (g_st.exclusive && LayerMode()); s->starting = g_starting; s->most = g_most; }

static void FgLog(const char* msg, xefg_swapchain_logging_level_t level, void*)
{
    static std::atomic<int> n{ 0 };
    if (n++ < (level <= XEFG_SWAPCHAIN_LOGGING_LEVEL_INFO ? 400 : 3 * kMaxNotes)) Log("XeSS-FG (%d): %s", (int)level, msg);
}

static bool SmoothMotionLoaded() { return GetModuleHandleW(L"NvPresent64.dll") != nullptr || TestIs(L"RELINK_TEST_FRAMEGEN", L"1"); }

double FrameGen_RefreshHz(HWND w)
{
    MONITORINFOEXW mi{}; mi.cbSize = sizeof(mi);
    DEVMODEW dm{}; dm.dmSize = sizeof(dm);
    if (!GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY), &mi)) return 60;
    if (!(mi.dwFlags & MONITORINFOF_PRIMARY) && TestIs(L"RELINK_TEST_FG_HZ2", L"100")) return 100;
    return EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 60;
}

HMODULE FrameGen_Load(VerifyFile f, const wchar_t* file, char* why, size_t n, FgWhy* plain)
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
    if (!X.ll && (X.ll = FrameGen_Load(kVerXell, L"libxell.dll", why, n, plain)) == nullptr) return false;
    if (!X.fg && (X.fg = FrameGen_Load(kVerXefg, L"libxess_fg.dll", why, n, plain)) == nullptr) return false;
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

static IDXGIAdapter* g_adapter = nullptr;            // the graphics card the game draws with: all that getting ready needs of the game
static bool TakeAdapter(ID3D11Device* dev)
{
    IDXGIDevice* xd = nullptr;
    if (!g_adapter && SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd))) { xd->GetAdapter(&g_adapter); xd->Release(); }
    return g_adapter != nullptr;
}

// The game's device. Kept for the session.
static bool InitGame(ID3D11Device* dev, char* why, size_t n)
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
    if (SUCCEEDED(hr)) {
        D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel(), chosen;
        hr = g_dev5->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &chosen, &g_ctxState);
    }
    if (FAILED(hr)) { snprintf(why, n, "Direct3D 11.4 interfaces missing (0x%08X)", (unsigned)hr); return false; }
    if (!TakeAdapter(dev)) { snprintf(why, n, "the game's graphics card is not known"); return false; }
    g_mt->SetMultithreadProtected(TRUE);             // as the overlay does: Present and the command lists come from two threads
    ready = true;
    return true;
}

// Objects that were let go of are only destroyed at a flush, and only when the context does not use them any more. The
// game's own state comes back afterwards.
static void FlushReleased()
{
    ImmGuard g;
    ID3DDeviceContextState* prev = nullptr;
    g_imm4->SwapDeviceContextState(g_ctxState, &prev);
    g_imm4->ClearState(); g_imm4->Flush();
    if (prev) { g_imm4->SwapDeviceContextState(prev, nullptr); prev->Release(); }
}

#ifdef RELINK_DEV
// RELINK_TEST_DRED=1: what the card was doing when the Direct3D 12 device was lost, into the log. Slower: a note for every command.
static void DredOn(HMODULE d12)
{
    if (!TestIs(L"RELINK_TEST_DRED", L"1")) return;
    auto dbg = (PFN_D3D12_GET_DEBUG_INTERFACE)GetProcAddress(d12, "D3D12GetDebugInterface"); ID3D12DeviceRemovedExtendedDataSettings* s = nullptr;
    if (!dbg || FAILED(dbg(__uuidof(ID3D12DeviceRemovedExtendedDataSettings), (void**)&s))) { Log("test: no notes for a lost device"); return; }
    s->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON); s->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON); s->Release();
    Log("test: notes for a lost device are on");
}
static void DredReport()
{
    static bool told = false; const HRESULT why = g_d12 ? g_d12->GetDeviceRemovedReason() : S_OK;
    if (SUCCEEDED(why) || told) return;
    told = true; Log("lost device: reason 0x%08X", (unsigned)why);
    ID3D12DeviceRemovedExtendedData* x = nullptr; if (FAILED(g_d12->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData), (void**)&x))) return;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT b{}; D3D12_DRED_PAGE_FAULT_OUTPUT p{}; int lists = 0;
    if (SUCCEEDED(x->GetAutoBreadcrumbsOutput(&b))) for (auto n = b.pHeadAutoBreadcrumbNode; n; n = n->pNext, ++lists) {
        const UINT at = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0; if (at >= n->BreadcrumbCount || lists > 200) continue;
        char ops[200]; int l = 0; for (UINT i = at > 3 ? at - 3 : 0; i < n->BreadcrumbCount && i < at + 5 && l < 180; ++i) l += snprintf(ops + l, sizeof(ops) - l, "%s%d", i == at ? " >" : " ", (int)n->pCommandHistory[i]);
        Log("lost device: list %ls on queue %ls: %u of %u done, commands%s", n->pCommandListDebugNameW ? n->pCommandListDebugNameW : L"-", n->pCommandQueueDebugNameW ? n->pCommandQueueDebugNameW : L"-", at, n->BreadcrumbCount, ops);
    }
    Log("lost device: %d lists noted", lists);
    if (SUCCEEDED(x->GetPageFaultAllocationOutput(&p))) {
        Log("lost device: page fault at 0x%llX", (unsigned long long)p.PageFaultVA); int k = 0;
        for (auto a = p.pHeadExistingAllocationNode; a && k < 20; a = a->pNext, ++k) Log("lost device:   there: %ls type %d", a->ObjectNameW ? a->ObjectNameW : L"-", (int)a->AllocationType);
        for (auto a = p.pHeadRecentFreedAllocationNode; a && k < 40; a = a->pNext, ++k) Log("lost device:   freed before: %ls type %d", a->ObjectNameW ? a->ObjectNameW : L"-", (int)a->AllocationType);
    }
    x->Release();
}
#else
static void DredReport() {}
#endif

// D3D12 device and queue on the game's adapter, the fence it will share: with the first generator. Kept for the session.
static bool MakeD3D12(char* why, size_t n)
{
    HMODULE d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto createDev = d12 ? (PFN_D3D12_CREATE_DEVICE)GetProcAddress(d12, "D3D12CreateDevice") : nullptr;
    if (!createDev) { snprintf(why, n, "d3d12.dll not available"); return false; }
#ifdef RELINK_DEV
    DredOn(d12);
#endif
    const bool under = Hook_FgUnder(); if (under) Hook_RsWatch(true);
    HRESULT hr = createDev(g_adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&g_d12);
    if (under) {                                     // ReShade puts itself in front of this device as well: the generators get the real one
        Hook_RsWatch(false); ID3D12Device* real = nullptr;
        if (SUCCEEDED(hr) && Hook_RsSeen() && Hook_RsSeen() != g_d12) ((IUnknown*)Hook_RsSeen())->QueryInterface(__uuidof(ID3D12Device), (void**)&real);
        Log("frame generation: Direct3D 12 device %p, the real one under ReShade's %p", g_d12, real);
        if (real) { g_d12->Release(); g_d12 = real; }
    }
    if (FAILED(hr)) { snprintf(why, n, "Direct3D 12 device creation failed (0x%08X)", (unsigned)hr); return false; }
    // First in line on the card: a finished frame's added picture comes before the work for the game's next frame. Side by side with that
    // (same priority) it took longer, and now longer, now less long: the pictures came unevenly.
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT; qd.Priority = TestIs(L"RELINK_TEST_FG_PRIO", L"0") ? D3D12_COMMAND_QUEUE_PRIORITY_NORMAL : D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    hr = g_d12->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&g_q);
    for (auto& pair : g_alloc) for (auto& a : pair)
        if (SUCCEEDED(hr)) hr = g_d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&a);
    if (SUCCEEDED(hr)) hr = g_d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0][0], nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&g_cl);
    if (SUCCEEDED(hr)) hr = g_cl->Close();
    if (SUCCEEDED(hr)) hr = g_d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&g_done);
    if (SUCCEEDED(hr)) hr = g_d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), (void**)&g_in12);
    g_doneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (FAILED(hr) || !g_doneEvent) { snprintf(why, n, "Direct3D 12 queue or fence failed (0x%08X)", (unsigned)hr); return false; }
#ifdef RELINK_DEV
    g_q->SetName(L"ours"); g_cl->SetName(L"ours");
#endif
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
    return true;
}

// What the game's side needs to work with that one: the fence, the depth pass. Once, before the first generator goes on the window.
static bool JoinGame(char* why, size_t n)
{
    static bool done = false; if (done) return true;
    IDXGIDevice* xd = nullptr; IDXGIAdapter* ad = nullptr; DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(g_dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd)) && SUCCEEDED(xd->GetAdapter(&ad))) ad->GetDesc(&desc);
    SafeRelease(ad); SafeRelease(xd);
    const LUID card = g_d12->GetAdapterLuid();       // got ready before the game's device was known
    if (memcmp(&card, &desc.AdapterLuid, sizeof(LUID))) { snprintf(why, n, "the game draws with another graphics card"); return false; }
    HANDLE h = nullptr;
    HRESULT hr = g_d12->CreateSharedHandle(g_in12, nullptr, GENERIC_ALL, nullptr, &h);
    if (SUCCEEDED(hr)) { SafeRelease(g_in11); hr = g_dev5->OpenSharedFence(h, __uuidof(ID3D11Fence), (void**)&g_in11); CloseHandle(h); }
    if (FAILED(hr)) { snprintf(why, n, "Direct3D 12 shared fence failed (0x%08X)", (unsigned)hr); return false; }
    ID3DBlob *vs = nullptr, *ps = nullptr;
    hr = D3DCompile(kShaders, strlen(kShaders), "relink_fg", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, nullptr);
    if (SUCCEEDED(hr)) hr = D3DCompile(kShaders, strlen(kShaders), "relink_fg", nullptr, nullptr, "PSDepth", "ps_5_0", 0, 0, &ps, nullptr);
    if (SUCCEEDED(hr)) hr = g_dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g_vs);
    if (SUCCEEDED(hr)) hr = g_dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &g_psDepth);
    SafeRelease(vs); SafeRelease(ps);
    if (FAILED(hr)) { snprintf(why, n, "depth pass creation failed (0x%08X)", (unsigned)hr); return false; }
    return done = true;
}
static bool InitD3D12(char* why, size_t n)           // tried once
{
    static int state = 0; static char failed[160] = ""; // 0 not tried, 1 ready, 2 failed
    if (!state) state = MakeD3D12(failed, sizeof(failed)) ? 1 : 2;
    if (state == 2) snprintf(why, n, "%s", failed);
    return state == 1;
}

// NVIDIA's Max Frame Rate for the game. Reading the driver's settings takes 0.2 s, so once: they are the driver's, not the display's.
static int DriverMaxFps() { static const int fps = Latency_DriverMaxFps(); return fps; }

// What a generator needs apart from the window and the game's device: its files checked and loaded, Direct3D 12, a graphics card that can do it.
static bool GetReady(FgKind kind, char* why, size_t n, FgWhy* plain)
{
    if (kind == kFgXe && !LoadLibraries(why, n, plain)) return false;
    *plain = kFgCard;
    if (!InitD3D12(why, n) || (Maker(kind) && (!Maker(kind)->init(g_d12, g_q, why, n, plain) || !FgShow_Ready(g_d12, why, n)))) return false;
    FgBehind_Ready(g_d12);                           // goes on without it
    DriverMaxFps();
    return true;
}

// That takes about half a second (Intel) or two and a half (NVIDIA). So the one that is chosen, or else the one the player used
// last, gets ready on a thread of its own while the game loads. Not for everybody: it takes about 150 MB.
static std::atomic<int> g_last{ kFgOff };            // [framegen] last
static std::atomic<int> g_readyKind{ kFgOff };       // the one the thread is for
static HANDLE g_readyThread = nullptr;
void FrameGen_UsedLast(int kind) { g_last = kind > kFgOff && kind < kFgKinds ? kind : kFgOff; }

static DWORD WINAPI ReadyThread(LPVOID)
{
    const FgKind kind = (FgKind)g_readyKind.load(); char why[240] = ""; FgWhy plain = kFgNone;
    for (int i = 0; i < 300 && kind == kFgDlss && Overlay_Upscaler() == kUpDLSS && !Dlss_Tried(); ++i) Sleep(10); // both need NGX: DLSS first, its start is the shorter one and the game waits for it
    const double t0 = NowMs();
    const bool ok = GetReady(kind, why, sizeof(why), &plain);
    Dlss_StepAside(false);
    Log("frame generation: %s %s%s (%.0f ms, while the game loads)", kKinds[kind].name, ok ? "is ready to be switched on" : "did not get ready: ", why, NowMs() - t0);
    return 0;
}
static void StartReady(FgKind kind)                  // once; the game's graphics card is known
{
    static bool done = false;
    if (done || kind == kFgOff || FrameGen_FilesMissing(kind)) return;
    done = true; g_readyKind = kind;
    g_readyThread = CreateThread(nullptr, 0, ReadyThread, nullptr, 0, nullptr);
}
static void WaitReady()
{
    if (!g_readyThread) return;
    WaitForSingleObject(g_readyThread, INFINITE);
    CloseHandle(g_readyThread); g_readyThread = nullptr;
}

// Waits on the CPU until the D3D12 queue has passed `v`.
static bool WaitDone(UINT64 v, DWORD ms)
{
    if (g_done->GetCompletedValue() >= v) return true;
    if (FAILED(g_done->SetEventOnCompletion(v, g_doneEvent))) return false;
    const ULONGLONG end = GetTickCount64() + ms;
    while (g_done->GetCompletedValue() < v) {        // the event may still be set from an earlier wait that timed out
        const ULONGLONG t = GetTickCount64();
        if (t >= end || (g_dev && FAILED(g_dev->GetDeviceRemovedReason()))) return false; // the game's device lost: the queue waits for it for ever
        WaitForSingleObject(g_doneEvent, end - t > 200 ? 200 : (DWORD)(end - t));
    }
    return true;
}
#ifdef RELINK_DEV
// RELINK_TEST_FG_STALL=<ms>: once, with its 100th frame, the card gives no answer for that long (another program keeps it busy).
static void StallOnce(uint64_t frame)
{
    static const int ms = [] { wchar_t v[8]; return DevEnv(L"RELINK_TEST_FG_STALL", v, 8) ? _wtoi(v) : 0; }(); static ID3D12Fence* f = nullptr;
    if (!ms || frame != 100 || f || FAILED(g_d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&f))) return;
    g_q->Wait(f, 1); Log("test: the card gives no answer for %d ms", ms);
    if (HANDLE h = CreateThread(nullptr, 0, [](LPVOID) -> DWORD { Sleep(ms); f->Signal(1); return 0; }, nullptr, 0, nullptr)) CloseHandle(h);
}
#else
#define StallOnce(frame) ((void)0)
#endif
static bool WaitIdle()
{
    if (!g_q || !g_done) return true;
    if (Maker(g_kind) && !FgShow_WaitIdle(g_dev && FAILED(g_dev->GetDeviceRemovedReason()) ? 500 : kFgPatience)) return false;
    g_q->Signal(g_done, ++g_doneVal);
    return WaitDone(g_doneVal, kFgPatience);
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
#ifdef RELINK_DEV
    { wchar_t t[48]; swprintf_s(t, L"shared %ux%u fmt %d", w, h, (int)f); s.r12->SetName(t); }
#endif
    return true;
}

static void ReleaseInputs()
{
    for (Inputs& i : g_inp) { SafeRelease(i.depthRtv); ReleaseShared(i.depth); ReleaseShared(i.motion); ReleaseShared(i.hudless); i = Inputs{}; }
}

// ---------------------------------------------------------------- XeLL
static std::atomic<double> g_startMs{ 0 };           // when the game's current frame began

// NVIDIA's and AMD's generators: when the card is the bottleneck, the game is always a frame ahead of it and each of its frames waits in
// line, which is nothing but delay. The next frame then begins later, and so much so that a frame is handed in shortly before the card has
// finished the one before. How long it still had to wait decides: longer than wanted, and the next one begins a little later; shorter, and
// it begins that much earlier at once. (Intel's generator has XeLL for this.)
static struct { double at, wait, free, frame; } g_line{}; // ms; at: when the next frame begins, 0 = at once; wait: how long after `free`, when the card was done with the frame before
static void PlanStart(double handedIn, double free)
{
    static const bool on = !TestIs(L"RELINK_TEST_FG_LINE", L"0");
    const double inLine = free - handedIn, frame = free - g_line.free, seen = FgShow_ReadyAt(g_doneVal - 1);
    g_line.frame = g_line.free > 0 && frame < 100 ? g_line.frame + (frame - g_line.frame) * 0.1 : g_line.frame > 0 ? g_line.frame : 20;
    g_line.free = free;
    const double over = inLine - (1.5 + 0.08 * g_line.frame);         // the card must not run dry when a frame is a little quicker than the last ones
    if (inLine > 0.2) g_line.wait += over < 0 ? over : over < 10 ? over * 0.15 : 1.5;
    else {                                                            // the card had nothing left to do
        const double idle = seen > 0 ? handedIn - seen : 0, less = g_line.wait * 0.2 + 0.3; // for that long: a lighter scene, and the wait is over at once
        g_line.wait -= idle > less ? idle : less;
    }
    const double most = 0.9 * (g_line.frame < 60 ? g_line.frame : 60);
    g_line.wait = g_line.wait < 0 || !on ? 0 : g_line.wait > most ? most : g_line.wait;
    g_line.at = g_line.wait > 0 ? free + g_line.wait : 0;
}
static void WaitForStart()
{
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const double at = g_line.at, left = at - NowMs(); g_line.at = 0;
    if (left <= 0 || left > 100 || !timer) return;
    if (left > 0.8) {
        LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((left - 0.6) * 10000);
        if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) WaitForSingleObject(timer, 200);
    }
    while (NowMs() < at) YieldProcessor();
}

static void Mark(xell_latency_marker_type_t t) { if (g_xell) X.llMarker(g_xell, g_frame.load(std::memory_order_relaxed), t); }

void FrameGen_OnFrameStart()
{
    if (!FrameGen_Active() || g_phase.load() != 3) return;
    const double t = NowMs();
    if (g_xell) X.llSleep(g_xell, g_frame.load());   // same thread as Present, which alone takes XeLL down
    else if (g_line.at > 0) WaitForStart();
    Latency_FgFrameStart(g_d12);
    const double now = NowMs(); g_msSleep += now - t; g_startMs = now;
#ifdef RELINK_DEV
    { static int every = 0, n = 0; static const double len = [] { wchar_t v[24]; double ms = 0; if (DevEnv(L"RELINK_TEST_FG_HITCH", v, 24)) swscanf_s(v, L"%lf:%d", &ms, &every); return ms; }();
      if (len > 0 && every > 0 && ++n % every == 0) while (NowMs() < now + len) YieldProcessor(); } // <ms>:<frames>: every so many frames one takes that much longer
#endif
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
// While nothing is added: the sizes and the camera of the last frame. A generator is made for these before it is needed.
static struct { bool known, cam; UINT rw, rh, tw, th; float view[16], proj[16]; } g_seen{};
static SRWLOCK g_seenLock = SRWLOCK_INIT; static std::atomic<bool> g_look{ false }; static std::atomic<double> g_seenAt{ 0 };
static void See(const DlssCapture& c, const float* view, const float* proj)
{
    D3D11_TEXTURE2D_DESC md{}; ID3D11Texture2D* mt = nullptr;
    if (!c.motion || FAILED(c.motion->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&mt))) return;
    mt->GetDesc(&md); mt->Release();
    AcquireSRWLockExclusive(&g_seenLock);
    g_seen.known = true; g_seen.cam = view && proj; g_seen.rw = c.renderW; g_seen.rh = c.renderH;
    g_seen.tw = c.maxW > md.Width ? c.maxW : md.Width; g_seen.th = c.maxH > md.Height ? c.maxH : md.Height;
    if (g_seen.cam) for (int r = 0; r < 4; ++r) for (int k = 0; k < 4; ++k) { g_seen.view[k * 4 + r] = view[r * 4 + k]; g_seen.proj[k * 4 + r] = proj[r * 4 + k]; }
    if (g_seen.cam) g_seen.proj[8] = g_seen.proj[9] = 0;
    ReleaseSRWLockExclusive(&g_seenLock);
    g_seenAt = NowMs();
}
void FrameGen_Capture(ID3D11DeviceContext* imm, const DlssCapture& c, const float* view, const float* proj, bool preserveState)
{
    if (!FrameGen_Active()) { if (g_look.load(std::memory_order_relaxed)) See(c, view, proj); return; }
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
        if (TestIs(kFail, L"inputs") || !MakeShared(in->depth, tw, th, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_RENDER_TARGET) || !MakeShared(in->motion, tw, th, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET)
            || FAILED(g_dev->CreateRenderTargetView(in->depth.t11, nullptr, &in->depthRtv))) { ++g_inputFails; return; } // DoPresent gives up after 3
        in->tw = tw; in->th = th; in->renderW = 0;
    }
    if (in->renderW != c.renderW || in->renderH != c.renderH) { Blank(g_dev, imm, in->depth.t11); Blank(g_dev, imm, in->motion.t11); } // nothing of a larger picture beside this one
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
    const bool wide = Hook_FgUnder() && (od.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS || od.Format == DXGI_FORMAT_R16G16B16A16_FLOAT); // an HDR mod's
    const DXGI_FORMAT hf = wide ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    if (od.Width != g_bbW || od.Height != g_bbH || (!rgba8 && !wide)) { // must match the back buffer: that frame's HUD is interpolated
        if (++g_nHudSize <= 3) Log("frame generation: picture without HUD is %ux%u fmt %d, back buffer %ux%u: not used", od.Width, od.Height, (int)od.Format, g_bbW, g_bbH);
        return;
    }
    if (in->hw != od.Width || in->hh != od.Height || in->hf != hf || !in->hudless.t11) {
        ReleaseShared(in->hudless); in->hw = in->hh = 0;
        if (!MakeShared(in->hudless, od.Width, od.Height, hf, 0)) { ++g_inputFails; return; }
        in->hw = od.Width; in->hh = od.Height; in->hf = hf;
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
    if (Hook_FgUnder()) return;                      // other formats and colours, see fgunder.h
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

// F10: what the generator gets and what it makes. Five seconds after the key, so that there is time to start running. Four frames in a
// row go to memory first and are written afterwards: nothing waits in between. With them the last pictures' times (FgTrace_Write).
// Files in relink_dumps next to the game. Inside the ImmGuard of Generate.
struct DumpFrame { ID3D11Texture2D* t[4]; ID3D12Resource* gen; char text[900]; };
static constexpr int kDumpFrames = 4;
static DumpFrame g_dumps[kDumpFrames] = {}; static int g_dumpAt = -1, g_dumpSet = 0; static double g_dumpDue = 0;
static const wchar_t* const kDumpNames[4] = { L"depth", L"motion", L"scene", L"final" };
static void DumpPath(wchar_t (&p)[MAX_PATH], const wchar_t* what)
{
    wchar_t dir[MAX_PATH]; GetModuleFileNameW(nullptr, dir, MAX_PATH);
    if (wchar_t* e = wcsrchr(dir, L'\\')) *e = 0;
    wcscat_s(dir, L"\\relink_dumps"); CreateDirectoryW(dir, nullptr);
    swprintf_s(p, L"%s\\fg%02d_%s", dir, g_dumpSet, what);
}
static void DumpWrite()
{
    wchar_t what[64], path[MAX_PATH]; D3D11_MAPPED_SUBRESOURCE m;
    DumpPath(path, L"times.csv"); FgTrace_Write(path);
    for (int k = 0; k < kDumpFrames; ++k) {
        DumpFrame& x = g_dumps[k];
        for (int i = 0; i < 4; ++i) if (x.t[i]) {
            D3D11_TEXTURE2D_DESC d; x.t[i]->GetDesc(&d); swprintf_s(what, L"f%d_%s.dds", k, kDumpNames[i]); DumpPath(path, what);
            if (SUCCEEDED(g_imm4->Map(x.t[i], 0, D3D11_MAP_READ, 0, &m))) { Hook_WriteDDS(path, d.Format, d.Width, d.Height, (const uint8_t*)m.pData, m.RowPitch); g_imm4->Unmap(x.t[i], 0); }
            SafeRelease(x.t[i]);
        }
        void* p = nullptr; swprintf_s(what, L"f%d_added.dds", k); DumpPath(path, what);
        if (x.gen && SUCCEEDED(x.gen->Map(0, nullptr, &p))) { const D3D12_RESOURCE_DESC d = g_final[0].tex.r12->GetDesc(); D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; g_d12->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
            Hook_WriteDDS(path, d.Format, (UINT)d.Width, d.Height, (const uint8_t*)p, fp.Footprint.RowPitch); x.gen->Unmap(0, nullptr); }
        SafeRelease(x.gen);
        swprintf_s(what, L"f%d.txt", k); DumpPath(path, what); FILE* f = nullptr;
        if (!_wfopen_s(&f, path, L"wb") && f) { fputs(x.text, f); fclose(f); }
    }
    Log("frame generation: dump %d written", g_dumpSet);
}
static void DumpStep(const Inputs* in, ID3D11Texture2D* final, double frameMs)
{
    static bool was = false;
    static int left = [] { wchar_t ev[16]; return DevEnv(L"RELINK_TEST_FG_DUMPAT", ev, 16) ? _wtoi(ev) : 0; }(); // the dump, that many frames after the first with inputs
    // or a file relink_fgdump.txt next to the game (real game, no key press): looked for twice a second, deleted when seen
    static double look = 0; bool file = false;
    if (in && g_dumpAt < 0 && NowMs() > look) { look = NowMs() + 500; wchar_t p[MAX_PATH]; GetModuleFileNameW(nullptr, p, MAX_PATH);
        if (wchar_t* e = wcsrchr(p, L'\\')) { *e = 0; wcscat_s(p, L"\\relink_fgdump.txt"); file = DeleteFileW(p) != FALSE; } }
    const bool auto_ = (in && left > 0 && !--left) || file, k = DevKey(VK_F10) && !DevKey(VK_SHIFT), pressed = (k && !was) || auto_; was = k;
    if (g_dumpAt < 0) {
        if (!pressed || !in) return;
        g_dumpAt = 0; ++g_dumpSet; g_dumpDue = NowMs() + (auto_ ? 200 : 5000);
        ID3D11Texture2D* src[4] = { in->depth.t11, in->motion.t11, in->hudless.t11, final };
        D3D12_RESOURCE_DESC gd = g_final[0].tex.r12->GetDesc(), bd{}; UINT64 size = 0; gd.Flags = D3D12_RESOURCE_FLAG_NONE; g_d12->GetCopyableFootprints(&gd, 0, 1, 0, nullptr, nullptr, nullptr, &size);
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = size; bd.Height = 1; bd.DepthOrArraySize = bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        for (DumpFrame& x : g_dumps) {
            for (int i = 0; i < 4; ++i) if (src[i]) { D3D11_TEXTURE2D_DESC d; src[i]->GetDesc(&d); d.MipLevels = d.ArraySize = 1; d.Usage = D3D11_USAGE_STAGING; d.BindFlags = d.MiscFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                g_dev->CreateTexture2D(&d, nullptr, &x.t[i]); }
            if (Maker(g_kind)) g_d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&x.gen);
        }
        Log("frame generation: dump %d in 5 seconds", g_dumpSet);
        return;
    }
    if (NowMs() < g_dumpDue) return;
    if (g_dumpAt < kDumpFrames) {
        if (!in) return;
        DumpFrame& x = g_dumps[g_dumpAt]; ID3D11Texture2D* src[4] = { in->depth.t11, in->motion.t11, in->haveHudless ? in->hudless.t11 : nullptr, final };
        for (int i = 0; i < 4; ++i) if (x.t[i] && src[i]) g_imm4->CopyResource(x.t[i], src[i]);
        if (x.gen) FgShow_DumpNext(x.gen);
        int n = snprintf(x.text, sizeof(x.text), "render %u %u\njitter %.6f %.6f\nreset %d camera %d order %llu ms %.3f\nview", in->renderW, in->renderH, in->jx, in->jy, in->reset, in->haveCam, (unsigned long long)in->order, frameMs);
        for (float v : in->view) n += snprintf(x.text + n, sizeof(x.text) - n, " %.9g", v);
        n += snprintf(x.text + n, sizeof(x.text) - n, "\nproj"); for (float v : in->proj) n += snprintf(x.text + n, sizeof(x.text) - n, " %.9g", v);
        ++g_dumpAt;
        return;
    }
    if (++g_dumpAt > kDumpFrames + 8) { DumpWrite(); g_dumpAt = -1; }
}
#endif

// F6: without the blurred panels' handling (fgbehind.cpp), and with it again.
#ifdef RELINK_DEV
static bool BehindOn()
{
    static bool on = !TestIs(L"RELINK_TEST_FG_BEHIND", L"0"), was = false;
    const bool k = DevKey(VK_F6); if (k && !was) { on = !on; Log("frame generation: blurred panels %s", on ? "on" : "off"); }
    was = k; return on;
}
#else
constexpr bool BehindOn() { return true; }
#endif

static const char* MissingFile(int kind) { return kind == kFgDlss ? "nvngx_dlssg.dll" : kind == kFgFsr ? "amd_fidelityfx_framegeneration_dx12.dll" : Verify_Missing(kVerXefg) ? "libxess_fg.dll" : "libxell.dll"; }

// ---------------------------------------------------------------- the window over the game's
// The game keeps its own swapchain, and nothing here touches it until the player switches frame generation on. From then on the
// pictures are shown in a window of the mod's own: a child of the game's, exactly over it, without input, and see-through until
// it gets its first picture. The game's own Present is left out meanwhile. RELINK_TEST_FG_LAYER=0: the stand-in instead.
static bool LayerMode() { static const bool on = !TestIs(L"RELINK_TEST_FG_LAYER", L"0"); return on; }

static struct { HWND parent, w; HANDLE thread, made; DWORD error; LONG cx, cy; } g_win{};

static LRESULT CALLBACK OverProc(HWND w, UINT m, WPARAM a, LPARAM b)
{
    switch (m) {
    case WM_NCHITTEST: return HTTRANSPARENT;         // the mouse belongs to the game's window
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: ValidateRect(w, nullptr); return 0;
    case WM_APP: DestroyWindow(w); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;   // also when the game destroys its own window
    }
    return DefWindowProcW(w, m, a, b);
}

// The thread that owns it: whoever makes a window has to answer its messages, and the thread that presents does not.
static DWORD WINAPI OverThread(LPVOID)
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&OverProc, &self);
    if (HMODULE u = GetModuleHandleW(L"user32.dll")) { // a child sees the screen's scaling as its parent does, or it cannot be made (Windows 10 1607 and later)
        auto of = (DPI_AWARENESS_CONTEXT(WINAPI*)(HWND))GetProcAddress(u, "GetWindowDpiAwarenessContext");
        auto set = (DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT))GetProcAddress(u, "SetThreadDpiAwarenessContext");
        if (of && set) set(of(g_win.parent));
    }
    static const wchar_t* const cls = L"relink_hook_frames";
    static const ATOM atom = [&] { WNDCLASSW c{}; c.lpfnWndProc = OverProc; c.hInstance = self; c.lpszClassName = cls; return RegisterClassW(&c); }();
    (void)atom;
    g_win.w = CreateWindowExW(WS_EX_NOPARENTNOTIFY | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP, cls, L"", WS_CHILD | WS_VISIBLE | WS_DISABLED,
                              0, 0, g_win.cx, g_win.cy, g_win.parent, nullptr, self, nullptr);
    g_win.error = g_win.w ? 0 : GetLastError();
    SetEvent(g_win.made);
    MSG m;
    if (g_win.w) while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
    return 0;
}

static void CloseOver()
{
    if (g_win.thread) {
        if (g_win.w) PostMessageW(g_win.w, WM_APP, 0, 0);
        if (WaitForSingleObject(g_win.thread, 2000) != WAIT_OBJECT_0) Log("frame generation: the window over the game's did not close within 2 s");
        CloseHandle(g_win.thread);
    }
    if (g_win.made) CloseHandle(g_win.made);
    g_win = {};
}

static bool OpenOver(HWND parent, UINT w, UINT h, char* why, size_t n)
{
    CloseOver();
    RECT rc{}; GetClientRect(parent, &rc);           // empty while the game is minimised
    g_win.parent = parent; g_win.cx = rc.right > 0 ? rc.right : (LONG)w; g_win.cy = rc.bottom > 0 ? rc.bottom : (LONG)h;
    g_win.made = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_win.thread = g_win.made ? CreateThread(nullptr, 0, OverThread, nullptr, 0, nullptr) : nullptr;
    if (g_win.thread && WaitForSingleObject(g_win.made, 2000) == WAIT_OBJECT_0 && g_win.w) return true;
    snprintf(why, n, "no window over the game's (error %lu)", g_win.error);
    CloseOver();
    return false;
}

static void FitOver()                                // the game's window was resized
{
    RECT rc{};
    if (!g_win.w || !GetClientRect(g_win.parent, &rc) || rc.right <= 0 || rc.bottom <= 0 || (rc.right == g_win.cx && rc.bottom == g_win.cy)) return;
    g_win.cx = rc.right; g_win.cy = rc.bottom;
    SetWindowPos(g_win.w, nullptr, 0, 0, rc.right, rc.bottom, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS | SWP_ASYNCWINDOWPOS);
}

// The game waits for its swapchain's latency object before every frame, and Windows gives nobody else the right to raise it. It is
// raised when a frame was shown, or by the difference when more frames are allowed than before; allowing fewer again takes
// nothing back. So for a frame its own swapchain did not get: one more, and back.
static void RaiseLatency(IDXGISwapChain1* game, UINT scFlags)
{
    IDXGISwapChain2* s2 = nullptr; UINT n = 0;
    if (!(scFlags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) || FAILED(game->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&s2))) return;
    HRESULT hr = s2->GetMaximumFrameLatency(&n);
    if (SUCCEEDED(hr) && n) hr = n < 16 ? s2->SetMaximumFrameLatency(n + 1) : s2->SetMaximumFrameLatency(n - 1);
    if (SUCCEEDED(hr) && n) hr = s2->SetMaximumFrameLatency(n);
    s2->Release();
    static bool logged = false;
    if (FAILED(hr) && !logged) { logged = true; Log("frame generation: the game's latency object could not be raised (0x%08X, %u frames allowed)", (unsigned)hr, n); }
}

// The game's own picture has been presented under ours, which may go once Windows has taken it (else an old one would show for a
// moment): the card is done with it, and the desktop was put together once more.
static void WaitOwnShown(ID3D11Query* q)
{
    static HRESULT(WINAPI* const flush)() = [] { HMODULE m = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); return m ? (HRESULT(WINAPI*)())GetProcAddress(m, "DwmFlush") : nullptr; }();
    const double end = NowMs() + 200;
    for (; q && NowMs() < end; Sleep(1)) { ImmGuard g; if (g_imm4->GetData(q, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_FALSE) break; }
    if (flush) flush();
}

// The frame's textures, before the first frame needs them: nobody else touches them while nothing is added.
static void MakeInputs(UINT tw, UINT th, UINT w, UINT h)
{
    if (TestIs(kFail, L"inputs")) return;
    for (Inputs& i : g_inp) {
        if (!MakeShared(i.depth, tw, th, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_RENDER_TARGET) || !MakeShared(i.motion, tw, th, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET)
            || FAILED(g_dev->CreateRenderTargetView(i.depth.t11, nullptr, &i.depthRtv))) return; // each frame tries again, see FrameGen_Capture
        i.tw = tw; i.th = th; i.renderW = 0;
        if (!MakeShared(i.hudless, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, 0)) return;
        i.hw = w; i.hh = h; i.hf = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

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
        f->AddRef(); ++s_alive;
        m_latencySem = CreateSemaphoreW(nullptr, 1, 64, nullptr); // a waitable swapchain starts with a latency of 1
    }
    static FgSwapChain* ForGame(IDXGISwapChain* game); // over the game's window instead; null: no such swapchain
    bool LayerPresent(IDXGISwapChain* game, UINT sync, UINT flags, HRESULT* hr); // true: shown
    void LayerPresented() { if (m_leaving) LeaveOver(); }
    bool Settle(bool leave);                         // waits for the other thread; leave: and takes ours away
    HWND Window() const { return m_hwnd; }
    void NewSwapChain() { Settle(true); }            // the game makes another one for the same window
    static std::atomic<int> s_alive;                 // the state above belongs to one of them
    bool Begin(char* why, size_t n, FgWhy* plain);   // when the game asks for its swapchain; false: use TakeNormal, else a normal one
    IDXGISwapChain1* TakeNormal() { StopPassing(); IDXGISwapChain1* s = m_native; m_native = nullptr; return s; }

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
        if (n != m_latency) LogDev("frame generation: the game allows %u frame%s in the queue", n, n == 1 ? "" : "s");
        const LONG more = n > m_latency ? (LONG)(n - m_latency) : 0; // as DXGI does it: raised by the difference, never lowered
        IDXGISwapChain2* s2 = nullptr;
        if (m_pass.thread && SUCCEEDED(m_native->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&s2))) {
            const HRESULT hr = s2->SetMaximumFrameLatency(n); s2->Release();
            if (FAILED(hr)) return hr;
            m_pass.sent += more;                     // comes from the normal swapchain's own object, and is passed on
        } else if (more) ReleaseSemaphore(m_latencySem, more, nullptr);
        m_latency = n; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* n) override { if (!n) return E_INVALIDARG; *n = m_latency; return S_OK; }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
    {   // a handle of the game's own to a semaphore: it outlives a change of the swapchain behind. Raised by every Present
        // while pictures are added; else whenever the normal swapchain raises its own (StartPassing)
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
        IDXGISwapChain3* s3 = nullptr;
        if (m_native && SUCCEEDED(m_native->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&s3))) { const HRESULT hr = s3->CheckColorSpaceSupport(c, s); s3->Release(); return hr; }
        *s = c == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT : 0; return S_OK; // 8-bit SDR only
    }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE c) override
    {
        IDXGISwapChain3* s3 = nullptr;
        if (m_native && SUCCEEDED(m_native->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&s3))) {
            const HRESULT hr = s3->SetColorSpace1(c); s3->Release();
            if (SUCCEEDED(hr)) m_space = c;
            return hr;
        }
        return c == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? S_OK : DXGI_ERROR_INVALID_CALL;
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags, const UINT*, IUnknown* const*) override { return ResizeBuffers(n, w, h, f, flags); }
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE t, UINT n, void* d) override
    {
        IDXGISwapChain4* s4 = nullptr;
        if (m_native && SUCCEEDED(m_native->QueryInterface(__uuidof(IDXGISwapChain4), (void**)&s4))) { const HRESULT hr = s4->SetHDRMetaData(t, n, d); s4->Release(); return hr; }
        return t == DXGI_HDR_METADATA_TYPE_NONE ? S_OK : DXGI_ERROR_INVALID_CALL;
    }

private:
    ~FgSwapChain() { if (m_over) Settle(true); Stop(); StopPassing(); if (m_native) { SafeRelease(m_native); FlushReleased(); } SafeRelease(m_back); m_factory->Release(); if (m_latencySem) CloseHandle(m_latencySem); --s_alive; }
    IDXGISwapChain* Shown() { return m_native ? static_cast<IDXGISwapChain*>(m_native) : m_fg; } // the one on the window; null: see NoPicture
    bool Waitable() const { return (m_desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0; }
    HRESULT NoPicture();
    HRESULT DoPresent(UINT sync, UINT flags);
    bool Generate(UINT sync, UINT flags, HRESULT* result, char* why, size_t n);
    void AfterPresent(bool tagged);
    bool GenerateOwn(Inputs* in, Final& fin, UINT sync, UINT flags, HRESULT* result, char* why, size_t n);
    void ReadGpuTime(Final& fin);
    void UpdateStatus(const LARGE_INTEGER& now, const LARGE_INTEGER& qpf, UINT shown);
    bool FallBack(const char* why, FgWhy plain);
    void FollowChoice();
    bool SwitchOn(FgKind kind, bool later, char* why, size_t n, FgWhy* plain);
    bool Start(char* why, size_t n, FgWhy* plain);   // the generator g_kind on the window; false: nothing is left of it
    void Stop();
    bool ShowNormal(ULONGLONG waitMs);
    bool DropNormal(char* why, size_t n);
    bool WindowFree(ULONGLONG waitMs);
    void StartPassing();
    void StopPassing();
    static DWORD WINAPI PassThread(LPVOID p);
    bool MakeFinals();
    void SetLimit(bool again);
    void FollowOver(IDXGISwapChain* game, const DXGI_SWAP_CHAIN_DESC1& d);
    void LeaveOver();
    void Go();                                       // from here on the game's frames are for the generator (Present thread)
    enum Work { kIdle, kStarting, kStopping, kFreeing };
    static DWORD WINAPI FreeThread(LPVOID) { Dlss_StepAside(true); FgDlss_Forget(); Dlss_StepAside(false); return 0; } // DLSS may be back by now
    void Begin(Work w, LPTHREAD_START_ROUTINE f);
    static DWORD WINAPI StartThread(LPVOID p);
    static DWORD WINAPI StopThread(LPVOID p);
    // Over the game's window: a generator comes and goes on a thread of its own, one thing at a time, while the game shows its own
    // pictures. Until m_doing is kIdle again, everything a generator has belongs to that thread.
    HANDLE m_work = nullptr; Work m_doing = kIdle; bool m_on = false; // m_on: ours are shown
    struct { FgKind kind; bool ok; char why[240]; FgWhy plain; double t0; } m_start{};
    ID3D11Query* m_ownDone = nullptr; double m_stopT0 = 0;
    bool ResizeGenerator(const DXGI_SWAP_CHAIN_DESC1& d, char* why, size_t n, FgWhy* plain);
    bool m_over = false, m_leaving = false;          // over the game's window; it goes after the game's next own Present
    bool m_full = false;                             // the same: waits for the game to leave exclusive full screen
    bool m_wasOn = false;                            // the same: the one that goes was shown
    UINT m_sizeW = 0, m_sizeH = 0; double m_sizeAt = 0; // the size of the game's picture, and since when it has it
    IDXGISwapChain1* m_game = nullptr;               // the same: the game's own swapchain, only during its Present
    HMONITOR m_monitor = nullptr; double m_hz = 0; int m_fps = 0; // the display and the player's number the limit belongs to

    volatile LONG m_refs = 1;
    FgCreateFn m_orig; IDXGIFactory2* m_factory; HWND m_hwnd; DXGI_SWAP_CHAIN_DESC1 m_desc; // m_desc: as the game asked for it
    IDXGISwapChain3* m_fg = nullptr;                 // on: the generator's swapchain
    IDXGISwapChain1* m_back = nullptr;               // windowless: the game's back buffer
    IDXGISwapChain1* m_native = nullptr;             // off, or after a failure: normal swapchain on the window
    HRESULT m_nativeHr = S_OK; int m_tried = kFgOff; // m_tried: the choice that was acted on last, whatever came of it
    struct { HANDLE thread, stop, from; LONG sent; std::atomic<LONG> passed; } m_pass{}; // StartPassing
    UINT m_fgFlags = 0; bool m_enabled = false, m_exclusive = false;
    HANDLE m_latencySem = nullptr; UINT m_latency = 1;
    DXGI_COLOR_SPACE_TYPE m_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709; // of the normal swapchain
    uint64_t m_presents = 0, m_frames = 0;           // of the game; shown by a generator since it was switched on
    bool m_gap = true, m_addedNow = false;           // GenerateOwn: nothing before this frame / this frame got an added picture
    struct { bool known; float jx, jy, view[16]; } m_was = {}; // GenerateOwn: the frame before
    FgShowStats m_dl{};                              // since the last log line
    int m_noInput = 120;                             // frames in a row without inputs (at first: as after a long pause)
    LARGE_INTEGER m_last{}; double m_frameMs = 0;
    struct { uint64_t real, shown; double present, gpuMin, lag; int gpuN, slow, lagN; LARGE_INTEGER t0; } m_ui{}; // for the menu, over about 2 s; slow: windows in a row below the limit
    // log figures since the last line
    struct { uint64_t real, shown, tagged, generated, hudless; int lastResult; double gpuMs; int gpuN; LARGE_INTEGER t0; } m_st{};
};

std::atomic<int> FgSwapChain::s_alive{ 0 };
FgSwapChain* g_over = nullptr;                       // over the game's window

bool FgSwapChain::MakeFinals()
{
    for (Final& f : g_final) { ReleaseShared(f.tex); f.done = 0; f.ts = false; }
    g_bbW = m_desc.Width; g_bbH = m_desc.Height;
    for (Final& f : g_final) if (!MakeShared(f.tex, m_desc.Width, m_desc.Height, m_desc.Format, 0)) return false;
    FgBehind_Make(g_d12, m_desc.Width, m_desc.Height, !Maker(g_kind)); // goes on without it
    for (Shared& e : g_early) ReleaseShared(e);
    g_haveEarly = false; FgUnder_Release();
    if (Hook_FgUnder() && FgUnder_Make(g_d12, m_desc.Width, m_desc.Height, m_desc.Format) && m_desc.Format != DXGI_FORMAT_R10G10B10A2_UNORM)
        for (Shared& e : g_early) if (!MakeShared(e, m_desc.Width, m_desc.Height, m_desc.Format, 0)) { for (Shared& x : g_early) ReleaseShared(x); break; }
    return true;
}

// The limit is kept by the mod's own frame rate limiter (latency.cpp, through Overlay_FpsLimit). Measured on an RTX 5070 Ti
// at 120 Hz: with vsync XeLL's own limit was ignored (50 asked, 60 drawn), and at exactly half the refresh rate the
// finished frames queue up in front of the display (about 15 ms on the D3D12 queue per frame instead of 1.5 to 2).
// Follows the window to another display and, looking every two seconds, a change of the display's refresh rate (a laptop on battery, say).
// The driver's "Max Frame Rate" counts the shown frames. Above half of it the finished frames queue up in the same way
// (165 Hz display with that setting at 120: 27.9 ms from input to picture with 82, 17.8 to 18.5 ms with 59).
// So the player's own limit only counts below that. In a play session it stood at 120 with that same setting: 50 ms instead
// of 20, and automatic resolution aimed at 120 frames that no resolution could reach.
void FgSwapChain::SetLimit(bool again)
{
    const HMONITOR mon = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTOPRIMARY); const int fps = g_iniFps.load(std::memory_order_relaxed);
    if (mon == m_monitor && fps == m_fps && !again) return;
    m_monitor = mon;
    const double hz = FrameGen_RefreshHz(m_hwnd);
    if (hz == m_hz && fps == m_fps) return;
    m_hz = hz; m_fps = fps;
    const int driverMax = DriverMaxFps();
    const bool driver = driverMax > 0 && driverMax < hz;
    const int automatic = (int)((driver ? driverMax : hz) / 2 + 0.5) - 1;
    const int most = automatic < 20 ? 20 : automatic;
    const bool own = fps && fps < most;
    g_limit = own ? fps : most; g_most = most;
    char max[24] = "none"; if (driverMax > 0) snprintf(max, sizeof(max), "%d", driverMax);
    Log("frame generation: at most %d frames per second drawn by the game (%s%s, display %.0f Hz, NVIDIA Max Frame Rate %s)", g_limit.load(),
        own ? "[framegen] fps_limit" : driver ? "just under half the driver's Max Frame Rate" : "just under half the refresh rate",
        fps > most ? "; [framegen] fps_limit is above that and not used" : "", hz, max);
}

bool FgSwapChain::Start(char* why, size_t n, FgWhy* plain)
{
    m_noInput = 120; m_gap = true; m_addedNow = m_enabled = m_exclusive = false; m_last = {}; m_frameMs = 0; m_hz = 0; // nothing from an earlier time
    m_dl = {}; m_ui = {}; m_st = {}; g_line = {};
    *plain = kFgCard;
    if (g_kind == kFgXe) {
    xell_result_t lr = X.llCreate(g_d12, &g_xell);
    if (lr != XELL_RESULT_SUCCESS || !g_xell) { g_xell = nullptr; snprintf(why, n, "XeLL context: %d", (int)lr); return false; }
    xefg_swapchain_result_t r = X.createContext(g_d12, &g_xefg);
    if (TestIs(kFail, L"context")) r = XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED_DEVICE;
    if (r < 0 || !g_xefg) { snprintf(why, n, "XeSS-FG context: %d", (int)r); Stop(); return false; }
    X.setLog(g_xefg, TestIs(L"RELINK_TEST_FG_LOG", L"1") ? XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG : XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, &FgLog, nullptr);
    r = X.setLatency(g_xefg, g_xell);
    if (r < 0) { snprintf(why, n, "XeSS-FG with XeLL: %d", (int)r); Stop(); return false; }
    } else if (TestIs(kFail, L"context")) { snprintf(why, n, "test: no generator"); return false; }
    *plain = kFgError;

    BOOL tearing = FALSE; IDXGIFactory5* f5 = nullptr;
    if (SUCCEEDED(m_factory->QueryInterface(__uuidof(IDXGIFactory5), (void**)&f5))) {
        if (FAILED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) tearing = FALSE;
        f5->Release();
    }
    DXGI_SWAP_CHAIN_DESC1 d = m_desc;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; if (d.BufferCount < 3) d.BufferCount = 3;
    d.Flags = m_fgFlags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    const FgMaker* const maker = Maker(g_kind);
    if (maker) {
        if (!FgShow_Start(maker, g_d12, g_q, g_done, m_orig, m_factory, m_over ? g_win.w : m_hwnd, d, kFinals, &m_fg, why, n)) { Stop(); return false; }
    } else {
    xefg_swapchain_d3d12_init_params_t ip{}; ip.maxInterpolatedFrames = 1; ip.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO; // with or without the pictures below
    xefg_swapchain_result_t r = X.initDesc(g_xefg, m_over ? g_win.w : m_hwnd, &d, nullptr, g_q, m_factory, &ip);
    if (r >= 0) r = X.getPtr(g_xefg, __uuidof(IDXGISwapChain3), (void**)&m_fg);
    if (r < 0 || !m_fg) { snprintf(why, n, "XeSS-FG swapchain: %d", (int)r); Stop(); return false; }
    if (d.Format == DXGI_FORMAT_R10G10B10A2_UNORM) { const HRESULT c = m_fg->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020); Log("frame generation: picture format %d (HDR10) -> 0x%08X", (int)d.Format, (unsigned)c); }
    }
    if (m_over) m_factory->MakeWindowAssociation(g_win.w, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
    else if (Waitable()) m_factory->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER); // Alt+Enter does nothing to the game's own swapchain either

    if (TestIs(kFail, L"swapchain")) { snprintf(why, n, "test: swapchain"); Stop(); return false; }
    if (SmoothMotionLoaded()) { snprintf(why, n, "NVIDIA Smooth Motion is on for this game"); *plain = kFgSmoothMotion; Stop(); return false; }
    { std::optional<ImmGuard> g; if (!m_over) g.emplace(); // over the game's window nobody uses them yet, and the game's frames go on
      if (!MakeFinals()) { g.reset(); snprintf(why, n, "shared textures"); *plain = kFgMemory; Stop(); return false; } }

    if (maker) {
        SetLimit(true);
        Log("frame generation: %s on the game's window, %ux%u fmt %d", maker->name, m_desc.Width, m_desc.Height, (int)m_desc.Format);
        { Guard g; g_st = {}; }
        g_inputFails = 0;
        if (!m_over) Go();
        return true;
    }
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
    if (!m_over) Go();
    return true;
}

void FgSwapChain::Go()
{
    if (g_xell) Mark(XELL_SIMULATION_START);
    Latency_FgStart(g_d12, DriverMaxFps());
    m_frames = 0; g_startMs = 0; g_msSleep = g_msPresent = g_msRoom = 0; // not the time it was off
    g_phase = 1; g_gpuMs = -1.0f; g_active = true;
}

// Takes the generator off the window. XeSS-FG before XeLL, both after the GPU is done with them.
void FgSwapChain::Stop()
{
    if (!g_xell && !g_xefg && !m_fg) return;
    std::optional<ImmGuard> g; g.emplace();
    g_active = false; g_limitOn = false; g_gpuMs = 0; g_phase = 0;
    if (m_over) g.reset();                           // on its own thread: nobody uses any of it now, and the game's frames go on
    if (!WaitIdle()) Log("frame generation: the Direct3D 12 queue did not go idle");
    if (g_xefg && m_enabled) X.setEnabled(g_xefg, 0);
    m_enabled = false;
    if (Maker(g_kind)) FgShow_Stop();
    BOOL fs = FALSE;                                 // DXGI ends the program when a swapchain is released in exclusive full screen
    if (m_fg && SUCCEEDED(m_fg->GetFullscreenState(&fs, nullptr)) && fs) m_fg->SetFullscreenState(FALSE, nullptr);
    SafeRelease(m_fg);
    if (g_xefg) { const xefg_swapchain_result_t r = X.destroy(g_xefg); if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) Log("frame generation: XeSS-FG shutdown -> %d", (int)r); g_xefg = nullptr; }
    if (g_xell) { X.llDestroy(g_xell); g_xell = nullptr; }
    for (Final& f : g_final) { ReleaseShared(f.tex); f.done = 0; f.ts = false; }
    FgBehind_Release();
    for (Shared& e : g_early) ReleaseShared(e);
    g_haveEarly = false; FgUnder_Release();
    ReleaseInputs();
    g_kind = kFgOff;
}

// The normal swapchain on a window a generator has just left. An overlay can hold the old swapchain a little longer (RTSS and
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

// The game waits for its swapchain's latency object before every frame; what it has is m_latencySem. While the normal
// swapchain shows the pictures, each signal of that one's own object is passed on, so the game runs as with a swapchain of
// its own. (Raised at every Present instead, the finished frames would queue up: more delay.)
DWORD WINAPI FgSwapChain::PassThread(LPVOID p)
{
    FgSwapChain* s = (FgSwapChain*)p; const HANDLE h[] = { s->m_pass.stop, s->m_pass.from };
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    while (WaitForMultipleObjects(2, h, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) { ++s->m_pass.passed; ReleaseSemaphore(s->m_latencySem, 1, nullptr); }
    return 0;
}

void FgSwapChain::StartPassing()
{
    IDXGISwapChain2* s2 = nullptr;
    if (!Waitable() || FAILED(m_native->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&s2))) return;
    if (m_latency != 1) s2->SetMaximumFrameLatency(m_latency);
    m_pass.from = s2->GetFrameLatencyWaitableObject(); s2->Release();
    if (!m_pass.from) return;
    for (int i = 0; i < 64 && WaitForSingleObject(m_pass.from, 0) == WAIT_OBJECT_0; ++i) {} // the ones it starts with: the game has had them
    m_pass.sent = 0; m_pass.passed = 0;
    m_pass.stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_pass.thread = m_pass.stop ? CreateThread(nullptr, 0, PassThread, this, 0, nullptr) : nullptr;
    if (!m_pass.thread) { if (m_pass.stop) CloseHandle(m_pass.stop); CloseHandle(m_pass.from); m_pass.stop = m_pass.from = nullptr; } // DoPresent raises it then
}

void FgSwapChain::StopPassing()
{
    if (!m_pass.thread) return;
    SetEvent(m_pass.stop);
    if (WaitForSingleObject(m_pass.thread, 5000) != WAIT_OBJECT_0) Log("frame generation: the latency thread did not end within 5 s");
    for (HANDLE* h : { &m_pass.thread, &m_pass.stop, &m_pass.from }) { CloseHandle(*h); *h = nullptr; }
    const LONG open = m_pass.sent - m_pass.passed;   // frames this swapchain still had: nobody else answers for them
    if (open > 0) ReleaseSemaphore(m_latencySem, open, nullptr);
}

// The normal swapchain behind the stand-in.
bool FgSwapChain::ShowNormal(ULONGLONG waitMs)
{
    m_nativeHr = CreateNormal(m_orig, m_factory, g_dev, m_hwnd, &m_desc, nullptr, &m_native, waitMs);
    if (FAILED(m_nativeHr)) { m_native = nullptr; return false; }
    StartPassing();
    return true;
}

// Takes it off the window again. Only when it really goes away: a window whose old swapchain is still held by another
// program takes no new one of either kind and would stay black. Overlays let go of the buffers when they see a resize.
bool FgSwapChain::DropNormal(char* why, size_t n)
{
    if (!m_native) return true;
    const ULONGLONG t0 = GetTickCount64();
    for (;;) {
        FlushReleased();
        const HRESULT hr = m_native->ResizeBuffers(0, m_desc.Width, m_desc.Height, m_desc.Format, m_desc.Flags);
        m_native->AddRef(); const ULONG refs = m_native->Release();
        if (SUCCEEDED(hr) && refs == 1) break;
        if (GetTickCount64() - t0 > 1000) { snprintf(why, n, "another program holds the normal swapchain (0x%08X, %lu references)", (unsigned)hr, refs); return false; }
        Sleep(5);
    }
    StopPassing();
    SafeRelease(m_native);
    FlushReleased();
    return true;
}

// DXGI refuses a second swapchain while the last one is still held (see CreateNormal). Tried with a tiny one that is never
// shown: XeSS-FG makes its own and cannot be asked twice.
bool FgSwapChain::WindowFree(ULONGLONG waitMs)
{
    DXGI_SWAP_CHAIN_DESC1 d{}; d.Width = d.Height = 8; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* s = nullptr;
    const HRESULT hr = CreateNormal(m_orig, m_factory, g_q, m_hwnd, &d, nullptr, &s, waitMs);
    SafeRelease(s);
    return hr != E_ACCESSDENIED;                     // any other error: the real one will tell
}


// Puts a generator on the window. What can be found out beforehand comes first, while the picture goes on as it is.
bool FgSwapChain::SwitchOn(FgKind kind, bool later, char* why, size_t n, FgWhy* plain)
{
    BOOL fs = FALSE;
    if (FrameGen_FilesMissing(kind)) { *plain = kFgFiles; snprintf(why, n, "%s is not next to the mod", MissingFile(kind)); return false; }
    if (SmoothMotionLoaded()) { *plain = kFgSmoothMotion; snprintf(why, n, "NVIDIA Smooth Motion is on for this game"); return false; }
    if (m_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || m_space != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709) {
        *plain = kFgFormat; snprintf(why, n, "back buffer format %d with color space %d is not handled", (int)m_desc.Format, (int)m_space); return false; }
    if (m_native && SUCCEEDED(m_native->GetFullscreenState(&fs, nullptr)) && fs) { *plain = kFgFullscreen; snprintf(why, n, "the game is in exclusive full screen"); return false; }
    *plain = kFgError;
    if (TestIs(kFail, L"init")) { snprintf(why, n, "test: start failed"); return false; }
    WaitReady();
    const bool ready = GetReady(kind, why, n, plain) && JoinGame(why, n);
    Dlss_StepAside(false);
    if (!ready) return false;
    *plain = kFgError;
    if (!DropNormal(why, n)) return false;
    if (later && !WindowFree(1000)) { snprintf(why, n, "another program holds the window's last swapchain"); return false; }
    g_kind = kind;
    if (Start(why, n, plain)) return true;
    g_kind = kFgOff;
    return false;
}

// The player chose something else in the menu: done here, between two frames, before this one is shown.
void FgSwapChain::FollowChoice()
{
    const int want = FrameGen_Kind();
    if (want == m_tried) return;
    m_tried = want;
    const double t0 = NowMs(); char why[240] = ""; FgWhy plain = kFgNone; bool on = false;
    Stop();
    { Guard g; g_st = {}; }
    if (want != kFgOff) {
        Overlay_OwnSwapChains(true);                 // XeSS-FG makes its own through the function the overlay hooks
        on = SwitchOn((FgKind)want, true, why, sizeof(why), &plain);
        Overlay_OwnSwapChains(false);
    }
    if (!on && !m_native) { FlushReleased(); ShowNormal(500); }
    static int logs = 0;
    if (!on && want != kFgOff) {
        Log("frame generation: not switched on, %s; normal swapchain", why);
        Guard g; g_st.why = plain; g_st.kind = (FgKind)want;
    } else if (logs++ < 4 * kMaxNotes) Log("frame generation: switched %s in %.0f ms", on ? "on" : "off", NowMs() - t0);
}

// When the game asks for its swapchain. False: `why`; the normal swapchain may be there already (TakeNormal).
bool FgSwapChain::Begin(char* why, size_t n, FgWhy* plain)
{
    if (!m_desc.Width || !m_desc.Height) { RECT rc{}; GetClientRect(m_hwnd, &rc); m_desc.Width = rc.right > 0 ? rc.right : 8; m_desc.Height = rc.bottom > 0 ? rc.bottom : 8; }
    m_tried = FrameGen_Kind();
    auto normal = [&] {
        *plain = kFgError;
        if (!ShowNormal(2000)) { snprintf(why, n, "normal swapchain (0x%08X)", (unsigned)m_nativeHr); return false; }
        if (SmoothMotionLoaded()) { *plain = kFgSmoothMotion; snprintf(why, n, "NVIDIA Smooth Motion is on for this game"); return false; } // came with it, and works on the game's own swapchain
        return true;
    };
    if (m_tried == kFgOff && !normal()) return false; // first, exactly as the game would make it
    DXGI_SWAP_CHAIN_DESC1 d = m_desc; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; d.Flags = 0; d.BufferCount = 2; d.Scaling = DXGI_SCALING_STRETCH; d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    *plain = kFgError;
    const HRESULT hr = m_factory->CreateSwapChainForComposition(g_dev, &d, nullptr, &m_back);
    if (FAILED(hr)) { snprintf(why, n, "back buffer for the game (0x%08X)", (unsigned)hr); return false; }
    if (m_tried == kFgOff) {
        Log("frame generation: off, can be switched on in the menu (normal swapchain %ux%u fmt %d, %u buffers, swap effect %d, flags 0x%X)",
            m_desc.Width, m_desc.Height, (int)m_desc.Format, m_desc.BufferCount, (int)m_desc.SwapEffect, m_desc.Flags);
        StartReady((FgKind)g_last.load());
        return true;
    }
    if (SwitchOn((FgKind)m_tried, false, why, n, plain)) return true;
    Log("frame generation: not started, %s; normal swapchain", why);
    { Guard g; g_st = {}; g_st.why = *plain; g_st.kind = (FgKind)m_tried; }
    return normal();
}

// Something failed while it was on: the normal swapchain takes over until the player chooses again. False: not yet (an
// overlay still holds the old one, say); every Present tries again, see NoPicture.
bool FgSwapChain::FallBack(const char* why, FgWhy plain)
{
    const FgKind kind = g_kind;
    Stop();
    FlushReleased();
    ShowNormal(500);
    Log("frame generation: stopped, %s; normal swapchain -> 0x%08X", why, (unsigned)m_nativeHr);
    { Guard g; g_st = {}; g_st.why = plain; g_st.kind = kind; }
    return m_native != nullptr;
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
    if (m_native) {
        hr = m_native->ResizeBuffers(n, w, h, f, flags);
        if (SUCCEEDED(hr)) m_desc = d; else m_back->ResizeBuffers(2, m_desc.Width, m_desc.Height, m_desc.Format, 0); // the two must match
        return hr;
    }
    m_desc = d;
    if (!m_fg) return S_OK;                          // the next Present makes one of this size
    char why[160] = ""; FgWhy plain = kFgError;
    if (!ResizeGenerator(d, why, sizeof(why), &plain)) FallBack(why, plain);
    return S_OK;
}

bool FgSwapChain::ResizeGenerator(const DXGI_SWAP_CHAIN_DESC1& d, char* why, size_t n, FgWhy* plain)
{
    *plain = kFgError;
    if (!FormatOk(d.Format, g_kind)) { *plain = kFgFormat; snprintf(why, n, "back buffer format %d is not handled", (int)d.Format); return false; }
    {
        ImmGuard g;
        if (!WaitIdle()) { snprintf(why, n, "the Direct3D 12 queue is stuck"); return false; }
        HRESULT hr = m_fg->ResizeBuffers(d.BufferCount < 3 ? 3 : d.BufferCount, d.Width, d.Height, d.Format, m_fgFlags);
        if (TestIs(kFail, L"resize")) hr = E_FAIL;
        if (FAILED(hr)) { snprintf(why, n, "ResizeBuffers %ux%u failed (0x%08X)", d.Width, d.Height, (unsigned)hr); return false; }
        if (!MakeFinals() || (Maker(g_kind) && !FgShow_Resize(d.Width, d.Height, d.Format))) { *plain = kFgMemory; snprintf(why, n, "shared textures for %ux%u failed", d.Width, d.Height); return false; }
    }
    Log("frame generation: back buffer now %ux%u", d.Width, d.Height);
    SetLimit(true);
    return true;
}

// ---- over the game's window
HRESULT STDMETHODCALLTYPE CreateOwn(IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* o, IDXGISwapChain1** out)
{
    Overlay_OwnSwapChains(true);
    const HRESULT hr = f->CreateSwapChainForHwnd(dev, w, d, fd, o, out);
    Overlay_OwnSwapChains(false);
    return hr;
}

FgSwapChain* FgSwapChain::ForGame(IDXGISwapChain* game)
{
    IDXGISwapChain1* s1 = nullptr; IDXGIFactory2* f = nullptr; HWND w = nullptr; DXGI_SWAP_CHAIN_DESC1 d{}; FgSwapChain* r = nullptr;
    if (FAILED(game->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&s1))) return nullptr;
    if (SUCCEEDED(s1->GetDesc1(&d)) && SUCCEEDED(s1->GetHwnd(&w)) && SUCCEEDED(s1->GetParent(__uuidof(IDXGIFactory2), (void**)&f))) {
        r = new FgSwapChain(&CreateOwn, f, w, d); r->m_over = true;
        f->Release();
    }
    s1->Release();
    return r;
}

// The player's choice, before a frame is shown. Off first, also from one generator to another: the game's own Present shows this frame,
// then ours goes, and the other one comes with the next frame.
void FgSwapChain::FollowOver(IDXGISwapChain* game, const DXGI_SWAP_CHAIN_DESC1& d)
{
    const FgKind want = FrameGen_Kind();
    if (d.Width != m_sizeW || d.Height != m_sizeH) { m_sizeW = d.Width; m_sizeH = d.Height; m_sizeAt = NowMs(); }
    const auto exclusive = [game] { BOOL fs = FALSE; return SUCCEEDED(game->GetFullscreenState(&fs, nullptr)) && fs; }; // nothing can lie over it there
    if (m_work) {
        if (WaitForSingleObject(m_work, 0) != WAIT_OBJECT_0) return; // at it: the game goes on with its own pictures
        const bool started = m_doing == kStarting; Settle(false);
        static int logs = 0;
        if (started && m_start.ok) {
            // The player thought better of it, or the game's picture has another size by now: away with it, nobody has seen it, and once more if it is wanted.
            const bool fits = d.Width == m_desc.Width && d.Height == m_desc.Height && d.Format == m_desc.Format;
            if (!fits) Log("frame generation: ready for %ux%u, but the game's picture is %ux%u by now: once more", m_desc.Width, m_desc.Height, d.Width, d.Height);
            if (want != m_start.kind || !fits || exclusive()) { m_leaving = true; m_tried = kFgOff; return; }
            if (logs++ < 4 * kMaxNotes) Log("frame generation: switched on in %.0f ms, the game went on meanwhile", NowMs() - m_start.t0);
            m_on = true; Go();
            return;
        }
        if (started) { Log("frame generation: not switched on, %s; normal swapchain", m_start.why); Guard g; g_st = {}; g_st.why = m_start.plain; g_st.kind = m_start.kind; }
    }
    g_starting = false;
    if (want != kFgOff && (m_on || m_full || want != m_tried) && exclusive()) {
        if (m_on) m_leaving = true;
        if (!m_full) { Log("frame generation: paused, exclusive full screen"); Guard g; g_st = {}; g_st.exclusive = true; }
        m_full = true; m_tried = kFgOff;
        return;
    }
    if (m_full) { m_full = false; Guard g; g_st = {}; }
    // Off, and the upscaler has not run for half a second (a loading screen): the moment to give NVIDIA's memory back, nobody waits.
    if (!m_on && want == kFgOff && FgDlss_Kept() && NowMs() - g_seenAt > 500) { Begin(kFreeing, FreeThread); return; }
    if (want == m_tried) return;
    if (m_on) { m_leaving = true; m_tried = kFgOff; return; }
    { Guard g; g_st = {}; }
    if (want == kFgOff) { m_tried = kFgOff; return; }
    if (NowMs() - m_sizeAt < 500) { g_starting = true; return; } // Relink starts with 1920x1080 and changes to the display's size a moment later: once is enough
    m_desc = d;                                      // for the other thread
    char why[240] = ""; FgWhy plain = kFgError;
    ID3D11Device* d11 = nullptr;
    if (Hook_WineVersion()) plain = kFgProton, snprintf(why, sizeof(why), "not under Wine / Proton");
    else if (NoWayUnder()) plain = kFgWrapped, snprintf(why, sizeof(why), "another tool wraps Direct3D 11");
    else if (FrameGen_FilesMissing(want)) plain = kFgFiles, snprintf(why, sizeof(why), "%s is not next to the mod", MissingFile(want));
    else if (SmoothMotionLoaded()) plain = kFgSmoothMotion, snprintf(why, sizeof(why), "NVIDIA Smooth Motion is on for this game");
    else if (!FormatOk(m_desc.Format, want) || m_desc.SampleDesc.Count != 1) plain = kFgFormat, snprintf(why, sizeof(why), "back buffer format %d is not handled", (int)m_desc.Format);
    else if (FAILED(game->GetDevice(__uuidof(ID3D11Device), (void**)&d11))) snprintf(why, sizeof(why), "not a Direct3D 11 swapchain");
    else if (TestIs(kFail, L"init")) snprintf(why, sizeof(why), "test: start failed");
    else if (InitGame(d11, why, sizeof(why))) {
        m_start = {}; m_start.kind = want; m_start.t0 = NowMs();
        Begin(kStarting, StartThread);
    }
    SafeRelease(d11);
    m_tried = want;
    if (m_work || m_doing != kIdle) return;
    Log("frame generation: not switched on, %s; normal swapchain", why);
    Guard g; g_st.why = plain; g_st.kind = want;
}

void FgSwapChain::Begin(Work w, LPTHREAD_START_ROUTINE f)
{
    m_doing = w; g_starting = w == kStarting || (w == kStopping && FrameGen_Kind() != m_tried); // or another one comes after it
    m_work = CreateThread(nullptr, 0, f, this, 0, nullptr);
    if (!m_work) { f(this); m_work = CreateEventW(nullptr, TRUE, TRUE, nullptr); } // the picture stands still for it
}

DWORD WINAPI FgSwapChain::StartThread(LPVOID p)
{
    FgSwapChain* const s = (FgSwapChain*)p; auto& st = s->m_start; [[maybe_unused]] const double t0 = NowMs();
    struct Aside { ~Aside() { Dlss_StepAside(false); } } aside; // on: see StartNgx and Prepare in dlssg.cpp
    WaitReady();
    if (!GetReady(st.kind, st.why, sizeof(st.why), &st.plain) || !JoinGame(st.why, sizeof(st.why))) return 0;
    st.plain = kFgError; [[maybe_unused]] const double t1 = NowMs();
    if (!OpenOver(s->m_hwnd, s->m_desc.Width, s->m_desc.Height, st.why, sizeof(st.why))) return 0;
    if (st.kind != kFgDlss && FgDlss_Kept()) { Dlss_StepAside(true); FgDlss_Forget(); Dlss_StepAside(false); }
    g_kind = st.kind;
    Overlay_OwnSwapChains(true);                     // XeSS-FG makes its own through the function the overlay hooks
    st.ok = s->Start(st.why, sizeof(st.why), &st.plain);
    Overlay_OwnSwapChains(false);
    if (!st.ok) { g_kind = kFgOff; CloseOver(); return 0; }
    [[maybe_unused]] const double t2 = NowMs();
    for (int i = 0; i < 40 && g_seenAt < st.t0; ++i) Sleep(5); // without an upscaler the sizes are only noted from the start on: a frame or two
    AcquireSRWLockShared(&g_seenLock); auto seen = g_seen; ReleaseSRWLockShared(&g_seenLock);
    if (seen.known) {
        MakeInputs(seen.tw, seen.th, s->m_desc.Width, s->m_desc.Height);
        DlssCalib cal{}; Overlay_GetDlssCalib(&cal);
        FgFrame f{}; f.renderW = seen.rw; f.renderH = seen.rh; f.maxW = seen.tw; f.maxH = seen.th; f.view = seen.cam ? seen.view : nullptr; f.proj = seen.cam ? seen.proj : nullptr;
        f.depthReversed = cal.depthMode == 2 ? 1 : cal.depthMode == 1 ? 0 : -1; f.anySize = Overlay_AutoRes() || seen.tw != seen.rw || seen.th != seen.rh;
        char why[200] = "";
        if (Maker(st.kind) && !FgShow_Prepare(f, why, sizeof(why))) Log("frame generation: %s", why); // the first frame tries again
    }
    LogDev("frame generation: on its thread: getting ready %.0f ms, window and swapchain %.0f ms, textures and generator %.0f ms", t1 - t0, t2 - t1, NowMs() - t2);
    return 0;
}

// After the game's own Present: its picture is on the way, ours goes.
void FgSwapChain::LeaveOver()
{
    m_wasOn = m_on; m_leaving = m_on = false; m_stopT0 = NowMs(); g_seenAt = m_stopT0;
    {
        ImmGuard g;
        g_active = false; g_limitOn = false; g_gpuMs = 0; g_phase = 0; // from here on nobody takes anything for the generator
        const D3D11_QUERY_DESC d{ D3D11_QUERY_EVENT, 0 };
        if (SUCCEEDED(g_dev->CreateQuery(&d, &m_ownDone))) { g_imm4->End(m_ownDone); g_imm4->Flush(); }
    }
    Begin(kStopping, StopThread);
}

DWORD WINAPI FgSwapChain::StopThread(LPVOID p)
{
    FgSwapChain* const s = (FgSwapChain*)p;
    if (Maker(g_kind)) FgShow_WaitIdle(500);         // ours that are still to come belong before the game's
    WaitOwnShown(s->m_ownDone); SafeRelease(s->m_ownDone);
    if (g_win.w) SetWindowPos(g_win.w, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW | SWP_ASYNCWINDOWPOS);
    const double t1 = NowMs();
    s->Stop();
    CloseOver();
    static int logs = 0;
    if (logs++ < 4 * kMaxNotes) Log("frame generation: %s in %.0f ms, the game went on meanwhile (its own picture was there after %.0f ms)", s->m_wasOn ? "switched off" : "let go of", NowMs() - s->m_stopT0, t1 - s->m_stopT0);
    return 0;
}

bool FgSwapChain::Settle(bool leave)
{
    if (m_work) { WaitForSingleObject(m_work, INFINITE); CloseHandle(m_work); m_work = nullptr; }
    const bool there = m_on || (m_doing == kStarting && m_start.ok);
    m_doing = kIdle; g_starting = false;
    if (!leave || !there) return there;
    LeaveOver();
    WaitForSingleObject(m_work, INFINITE); CloseHandle(m_work); m_work = nullptr; m_doing = kIdle; m_start.ok = false;
    return false;
}

bool FgSwapChain::LayerPresent(IDXGISwapChain* game, UINT sync, UINT flags, HRESULT* hr)
{
    IDXGISwapChain1* s1 = nullptr; DXGI_SWAP_CHAIN_DESC1 d{};
    if (FAILED(game->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&s1))) return false;
    s1->GetDesc1(&d);
    ++m_presents;
    FollowOver(game, d);
    if (!m_on || m_leaving) { s1->Release(); return false; }
    char why[160] = ""; FgWhy plain = kFgError; bool shown = false;
    FitOver();
    const bool same = d.Width == m_desc.Width && d.Height == m_desc.Height && d.Format == m_desc.Format;
    m_desc = d;
    if (!same && !ResizeGenerator(d, why, sizeof(why), &plain)) {}
    else if (Hook_FgUnder() && !FormatOk(d.Format, g_kind)) plain = kFgFormat, snprintf(why, sizeof(why), "the picture is not HDR10 any more");
    else if (m_presents % 64 == 0 && SmoothMotionLoaded()) plain = kFgSmoothMotion, snprintf(why, sizeof(why), "NVIDIA Smooth Motion was loaded");
    else if (g_inputFails >= 3) plain = kFgMemory, snprintf(why, sizeof(why), "no shared textures for the frame's inputs");
    else if (TestIs(kFail, L"present") && m_presents >= 100) snprintf(why, sizeof(why), "test: Present failed");
    else { m_game = s1; shown = Generate(sync, flags, hr, why, sizeof(why)); m_game = nullptr; }
    if (shown) RaiseLatency(s1, d.Flags);
    s1->Release();
    if (shown) return true;
    // Something failed: the game's own Present shows this frame and all others, until the player chooses again.
    const HRESULT lost = g_d12 ? g_d12->GetDeviceRemovedReason() : S_OK;
    if (FAILED(lost)) { Log("frame generation: its Direct3D 12 device was lost (0x%08X)", (unsigned)lost); DredReport(); }
    Log("frame generation: stopped, %s; normal swapchain -> 0x%08X", why, 0u);
    const FgKind kind = g_kind;
    m_leaving = true;
    { Guard g; g_st = {}; g_st.why = plain; g_st.kind = kind; }
    return false;
}

HRESULT FgSwapChain::DoPresent(UINT sync, UINT flags)
{
    if (flags & DXGI_PRESENT_TEST) return Shown() ? Shown()->Present(0, DXGI_PRESENT_TEST) : S_OK;
    HRESULT hr = S_OK; char why[160] = ""; FgWhy plain = kFgError;
    ++m_presents;
    FollowChoice();
    if (!m_native && !m_fg) {
        if (!ShowNormal(0)) return NoPicture();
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
#ifdef RELINK_DEV
    FgTrace_Add(0, m_native);
    { static bool was = false; static double due = 0; const bool k = DevKey(VK_F10) && !DevKey(VK_SHIFT); // F10 without a generator: the times only
      if (k && !was && !due) { due = NowMs() + 5000; ++g_dumpSet; Log("frame generation: times %d in 5 seconds", g_dumpSet); }
      was = k;
      if (due && NowMs() >= due) { due = 0; wchar_t p[MAX_PATH]; DumpPath(p, L"times.csv"); FgTrace_Write(p); Log("frame generation: times %d written", g_dumpSet); } }
#endif
    if (SUCCEEDED(hr) && m_pass.thread) ++m_pass.sent; // its own object answers for this frame
    else if (hr != DXGI_ERROR_WAS_STILL_DRAWING) ReleaseSemaphore(m_latencySem, 1, nullptr);
    return hr;
}

// This slot's last frame is done (waited for at the end of Generate): its GPU time.
void FgSwapChain::ReadGpuTime(Final& fin)
{
    if (!fin.ts || !g_tsBuf) return;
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

// The same with a generator that only makes the picture: it is recorded here, fgshow.cpp's thread shows both.
bool FgSwapChain::GenerateOwn(Inputs* in, Final& fin, UINT sync, UINT flags, HRESULT* result, char* why, size_t n)
{
    const bool want = !m_exclusive && m_noInput < 8;
    g_limitOn = !m_exclusive && m_noInput < 120;
    if (want != m_enabled) {
        static int logs = 0;
        if (logs++ < kMaxNotes) Log("frame generation: %s (frame %u)", want ? "on" : m_exclusive ? "paused, exclusive full screen" : "paused, no inputs", g_frame.load());
        m_enabled = want; m_gap = true;
    }
    ReadGpuTime(fin);
    HRESULT hr = g_alloc[g_finalAt][0]->Reset();
    if (SUCCEEDED(hr)) hr = g_cl->Reset(g_alloc[g_finalAt][0], nullptr);
    if (FAILED(hr)) { snprintf(why, n, "Direct3D 12 frame start failed (0x%08X)", (unsigned)hr); return false; }
    const bool make = in && m_enabled;
    bool added = false;
    if (make) {
        DlssCalib cal{}; Overlay_GetDlssCalib(&cal);
        FgFrame f{}; f.final = fin.tex.r12; f.depth = in->depth.r12; f.motion = in->motion.r12;
        f.hudless = in->haveHudless && in->hw == m_desc.Width && in->hh == m_desc.Height ? in->hudless.r12 : nullptr;
        if (f.hudless) ++m_st.hudless;
        f.renderW = in->renderW; f.renderH = in->renderH; f.maxW = in->tw; f.maxH = in->th; f.reset = in->reset || m_gap;
        f.frameMs = m_frameMs > 0 && m_frameMs < 200 ? (float)m_frameMs : 16.7f;
        f.mvX = (cal.flipMvX ? 1.0f : -1.0f) * (float)in->renderW; f.mvY = (cal.flipMvY ? 1.0f : -1.0f) * (float)in->renderH;
        f.jx = cal.flipJitX ? in->jx : -in->jx; f.jy = cal.flipJitY ? -in->jy : in->jy;
        f.view = in->haveCam ? in->view : nullptr; f.proj = in->haveCam ? in->proj : nullptr;
        f.depthReversed = cal.depthMode == 2 ? 1 : cal.depthMode == 1 ? 0 : -1;
        f.anySize = Overlay_AutoRes() || in->tw != in->renderW || in->th != in->renderH;
        // While the tips of a loading screen wait for a key the game shows its last frame again and again: same camera, same jitter,
        // and the motion vectors are still those of the last movement (AMD's generator tore the picture apart with them).
        static const bool look = !TestIs(L"RELINK_TEST_FG_STILL", L"0");
        f.still = look && in->haveCam && m_was.known && (in->jx != 0 || in->jy != 0) && in->jx == m_was.jx && in->jy == m_was.jy && !memcmp(in->view, m_was.view, sizeof(m_was.view));
        m_was.known = in->haveCam; m_was.jx = in->jx; m_was.jy = in->jy; memcpy(m_was.view, in->view, sizeof(m_was.view));
        if (g_tsHeap) g_cl->EndQuery(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_finalAt * 2);
        if (Hook_FgUnder()) {
            const bool hdr = m_desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
            f.hudless = f.hudless && (hdr || g_haveEarly) ? FgUnder_Run(g_cl, g_finalAt, f.hudless, hdr ? f.final : g_early[g_finalAt].r12, f.final, BehindOn(), &f.solid) : nullptr;
            g_haveEarly = false;
        } else if (f.hudless && BehindOn()) if (ID3D12Resource* blurred = FgBehind_Run(g_cl, g_finalAt, f.hudless, f.final).scene) f.hudless = blurred;
        if (!FgShow_Evaluate(g_cl, g_finalAt, f, &added, why, n)) { g_cl->Close(); return false; }
        if (g_tsHeap) { g_cl->EndQuery(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_finalAt * 2 + 1);
            g_cl->ResolveQueryData(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_finalAt * 2, 2, g_tsBuf, g_finalAt * 2 * sizeof(UINT64)); fin.ts = true; }
    }
    m_gap = !make;                                   // the next one would not follow on from this frame
    hr = g_cl->Close();
    if (FAILED(hr)) { snprintf(why, n, "command list (0x%08X)", (unsigned)hr); return false; }
    g_q->Wait(g_in12, g_inVal);
    StallOnce(m_frames);
    ID3D12CommandList* lists[] = { g_cl };
    g_q->ExecuteCommandLists(1, lists);
    g_q->Signal(g_done, ++g_doneVal);
    { Guard g; fin.done = g_doneVal; if (in) in->done = g_doneVal; }
    flags &= DXGI_PRESENT_ALLOW_TEARING;
    if (sync || m_exclusive || !m_fgFlags) flags = 0;
    FgShow_Queue(g_finalAt, fin.tex.r12, g_doneVal, added, sync ? 1 : 0, flags, m_frameMs, g_startMs.load());
    g_phase = 3;
    *result = FgShow_Result();
    if (FAILED(*result)) { snprintf(why, n, "Present -> 0x%08X (device 0x%08X)", (unsigned)*result, (unsigned)g_d12->GetDeviceRemovedReason()); return false; }
    m_addedNow = added;
    AfterPresent(make);
    g_finalAt = (g_finalAt + 1) % kFinals;
    // For the next frame: a free slot, and at most this frame's work waiting on the card (more would only be delay).
    const double t0 = NowMs();
    bool room = WaitDone(g_doneVal - 1, kFgPatience);
    PlanStart(t0, NowMs());
    room = room && FgShow_WaitSlot(g_finalAt, kFgPatience);
    { const double ms = NowMs() - t0; g_msRoom += ms; m_ui.present += ms; }
    if (!room) { snprintf(why, n, "the Direct3D 12 queue is stuck (device 0x%08X)", (unsigned)g_d12->GetDeviceRemovedReason()); return false; }
    g_frame.fetch_add(1);
    return true;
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
        if (FAILED((m_over ? m_game : m_back)->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) { snprintf(why, n, "back buffer lost"); return false; }
        g_imm4->CopyResource(fin.tex.t11, bb);
        bb->Release();
        for (Inputs& i : g_inp) if (i.state == kFull) {  // the newest complete inputs belong to this frame
            if (in) { ++g_nDropped; Inputs* old = in->order < i.order ? in : &i; if (old == in) in = &i; old->state = kFree; }
            else in = &i;
        }
        if (in) { in->state = kUsed; in->done = 0; }
#ifdef RELINK_DEV
        CompareHudLess(m_frames, in && in->haveHudless && in->hw == m_desc.Width && in->hh == m_desc.Height ? in->hudless.t11 : nullptr, fin.tex.t11, m_desc.Width, m_desc.Height);
        DumpStep(in, fin.tex.t11, m_frameMs);
#endif
        g_imm4->Signal(g_in11, ++g_inVal);           // from here on the textures belong to Direct3D 12
        g_imm4->Flush();
    }

    // Direct3D 12
    m_noInput = in ? 0 : m_noInput + 1;
    if (Maker(g_kind)) return GenerateOwn(in, fin, sync, flags, result, why, n);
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
    ReadGpuTime(fin);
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
    if (g_tsHeap) g_cl->EndQuery(g_tsHeap, D3D12_QUERY_TYPE_TIMESTAMP, g_finalAt * 2);
    if (tagged) {
        // The HUD by itself as well: XeSS-FG's own guess took a darkened panel for solid, and the scene behind it stood still.
        const bool whole = in->haveHudless && in->hw == m_desc.Width && in->hh == m_desc.Height; ID3D12Resource* under = nullptr;
        if (Hook_FgUnder()) {
            const bool hdr = m_desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
            if (whole && (hdr || g_haveEarly)) under = FgUnder_Run(g_cl, g_finalAt, in->hudless.r12, hdr ? fin.tex.r12 : g_early[g_finalAt].r12, fin.tex.r12, BehindOn());
            g_haveEarly = false;
        }
        const bool hudless = Hook_FgUnder() ? under != nullptr : whole;
        const FgBehind behind = hudless && !under && BehindOn() ? FgBehind_Run(g_cl, g_finalAt, in->hudless.r12, fin.tex.r12) : FgBehind{};
        auto tag = [&](xefg_swapchain_resource_type_t type, ID3D12Resource* r, UINT w, UINT h) {
            xefg_swapchain_d3d12_resource_data_t rd{}; rd.type = type; rd.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
            rd.resourceSize = { w, h }; rd.pResource = r; rd.incomingState = D3D12_RESOURCE_STATE_COMMON;
            const xefg_swapchain_result_t t = X.tagResource(g_xefg, g_cl, id, &rd); if (t < 0 && bad >= 0) bad = t; };
        tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, in->motion.r12, in->renderW, in->renderH);
        tag(XEFG_SWAPCHAIN_RES_DEPTH, in->depth.r12, in->renderW, in->renderH);
        if (hudless) { tag(XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, under ? under : behind.scene ? behind.scene : in->hudless.r12, in->hw, in->hh); ++m_st.hudless; }
        if (behind.hud) tag(XEFG_SWAPCHAIN_RES_UI, behind.hud, in->hw, in->hh);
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
    hr = g_cl->Close();
    if (FAILED(hr) || bad < 0) { snprintf(why, n, "frame inputs refused (XeSS-FG %d, command list 0x%08X)", (int)bad, (unsigned)hr); return false; }
    g_q->Wait(g_in12, g_inVal);
    ID3D12CommandList* lists[] = { g_cl };
    StallOnce(m_frames);
    g_q->ExecuteCommandLists(1, lists);

    X.setPresentId(g_xefg, id);
    Mark(XELL_RENDERSUBMIT_END); Mark(XELL_PRESENT_START); g_phase = 3;
    flags &= ~DXGI_PRESENT_DO_NOT_WAIT;              // this frame's work is submitted: it cannot be tried again
    if (sync || m_exclusive || !m_fgFlags) flags &= ~DXGI_PRESENT_ALLOW_TEARING;
    double t0 = NowMs();
    *result = m_fg->Present(sync ? 1 : 0, flags);    // XeLL allows no other interval
#ifdef RELINK_DEV
    FgTrace_Add(3, m_fg);
#endif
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
    const bool room = WaitDone(g_final[g_finalAt].done, kFgPatience); // for the next frame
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
    SetLimit(true);
    const double real = m_ui.real / sec;
    // Frames pile up in XeSS-FG's Present: something else is the brake, and the pile adds input delay.
    const int slow = m_enabled && real < g_limit.load() * 0.95 && m_ui.present / m_ui.real > 5 ? m_ui.slow + 1 : 0;
    const int better = (int)(real + 0.5) - 1 < 20 ? 20 : (int)(real + 0.5) - 1;
    static int hints = 0;
    if (slow == 3 && hints++ < 3)
        Log("frame generation: less than its limit of %d and waiting in Present: the graphics card is fully busy, or another limit counts the shown frames "
            "(NVIDIA \"Max Frame Rate\", RTSS). For less delay set [framegen] fps_limit to %d, or raise that limit", g_limit.load(), better);
    // While they pile up, XeSS-FG's measured time holds the wait for the display: the last good one stays. Without one
    // (switched on while the card was already too busy) automatic resolution must not take the game's part for the whole.
    if (!m_enabled) g_gpuMs = 0.0f;
    else if (m_ui.gpuN && (!slow || Maker(g_kind))) g_gpuMs = (float)m_ui.gpuMin;
    else if (g_gpuMs <= 0) g_gpuMs = -1.0f;
    { Guard g; g_st.generating = m_enabled; g_st.exclusive = m_exclusive; g_st.real = (float)real; g_st.shown = (float)(m_ui.shown / sec); g_st.hintFps = slow >= 3 ? better : 0; g_st.lagMs = m_ui.lagN ? (float)(m_ui.lag / m_ui.lagN) : 0.0f; }
    m_ui = {}; m_ui.slow = slow; m_ui.t0 = now;
}

// Counts what was shown and logs it now and then.
void FgSwapChain::AfterPresent(bool tagged)
{
#ifdef RELINK_DEV
    { static const int at = [] { wchar_t v[8]; return DevEnv(L"RELINK_TEST_FG_TIMES", v, 8) ? _wtoi(v) : 0; }(); // frames drawn until the display times are written; -3000: again every 3000
      static int n = 0; if (at && (++n == at || (at < 0 && n % -at == 0))) { if (at < 0) ++g_dumpSet; wchar_t p[MAX_PATH]; DumpPath(p, L"times.csv"); FgTrace_Write(p); } }
#endif
    xefg_swapchain_present_status_t s{};
    if (Maker(g_kind)) {
        FgShowStats d; FgShow_Stats(&d); s.framesPresented = (uint32_t)d.shown;
        m_ui.lag += d.lagMs; m_ui.lagN += d.lagN; m_dl.lagMs += d.lagMs; m_dl.lagN += d.lagN; m_dl.lateMs += d.lateMs; m_dl.lateN += d.lateN;
    } else X.lastStatus(g_xefg, &s);
    LARGE_INTEGER now, qpf; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&qpf);
    if (!m_st.t0.QuadPart) { m_st.t0 = now; return; }
    ++m_frames; ++m_st.real; m_st.shown += s.framesPresented;
    UpdateStatus(now, qpf, s.framesPresented);
    if (tagged) {
        ++m_st.tagged;
        if (Maker(g_kind) ? m_addedNow : s.framesPresented > 1) ++m_st.generated;
        if (s.frameGenResult != XEFG_SWAPCHAIN_RESULT_SUCCESS && s.frameGenResult != m_st.lastResult) {
            static int logs = 0;
            if (logs++ < 2 * kMaxNotes) Log("frame generation: frame %u: result %d, %u frame%s shown", g_frame.load(), (int)s.frameGenResult, s.framesPresented, s.framesPresented == 1 ? "" : "s");
        }
        m_st.lastResult = s.frameGenResult;
    }
    const double sec = (double)(now.QuadPart - m_st.t0.QuadPart) / qpf.QuadPart;
#ifdef RELINK_DEV
    const uint64_t every = m_frames < 2000 ? 300 : 3600;
#else
    static int early = 0;                            // after 300 frames, about a minute, then rarely; the first also when it is switched on again
    const uint64_t every = m_frames < 310 && early < 4 * kMaxNotes ? 300 : m_frames < 5000 ? 3600 : 36000;
    if (every == 300 && m_st.real == 300) ++early;
#endif
    if (m_st.real < every) return;
    Log("frame generation: %.1f fps drawn by the game, %.1f shown; %llu frames: %llu with inputs, %llu with a picture without HUD, %llu got a generated frame; "
        "%.2f ms per frame on the D3D12 queue (its waits included); waited per frame: before its start %.2f, Present %.2f, free slot %.2f ms; inputs dropped %llu, no free slot %llu",
        m_st.real / sec, m_st.shown / sec, (unsigned long long)m_st.real, (unsigned long long)m_st.tagged, (unsigned long long)m_st.hudless,
        (unsigned long long)m_st.generated, m_st.gpuN ? m_st.gpuMs / m_st.gpuN : 0.0, g_msSleep / m_st.real, g_msPresent / m_st.real, g_msRoom / m_st.real, (unsigned long long)g_nDropped, (unsigned long long)g_nNoSlot);
    if (Maker(g_kind) && m_dl.lagN) Log("frame generation: start of a frame to its picture handed to the display %.1f ms, real pictures %.2f ms after their planned time",
        m_dl.lagMs / m_dl.lagN, m_dl.lateN ? m_dl.lateMs / m_dl.lateN : 0.0);
    m_dl = {};
    g_msSleep = g_msPresent = g_msRoom = 0;
    const int last = m_st.lastResult; m_st = {}; m_st.lastResult = last; m_st.t0 = now;
}
} // namespace

// The game makes its swapchain two or three seconds before it shows its first frame, and spends them loading: the time for the
// slow part of a start. Nothing of the game's is needed for it but the graphics card, so another window of this program does no harm.
static void ReadyEarly(IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1& d)
{
    const FgKind kind = FrameGen_Kind() != kFgOff ? FrameGen_Kind() : (FgKind)g_last.load();
    RECT rc{}; GetClientRect(w, &rc);
    if (kind == kFgOff || Hook_WineVersion() || Between() || SmoothMotionLoaded() || d.Format != DXGI_FORMAT_R8G8B8A8_UNORM
        || (d.Width ? d.Width : (UINT)rc.right) < 640 || (d.Height ? d.Height : (UINT)rc.bottom) < 360) return; // tools open a tiny window to find DXGI's functions
    ID3D11Device* d11 = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device), (void**)&d11))) return;
    if (TakeAdapter(d11)) StartReady(kind);
    d11->Release();
}

bool FrameGen_CreateSwapChain(FgCreateFn orig, IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d,
                              const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* o, IDXGISwapChain1** out)
{
    if (!f || !dev || !d || !out || !w) return false; // let DXGI answer that
    if (LayerMode()) {                               // the game gets its own, untouched; ours goes with the last one of the same window
        if (g_over && g_over->Window() == w) { g_over->NewSwapChain(); g_over->Release(); g_over = nullptr; }
        ReadyEarly(dev, w, *d);
        return false;
    }
    const FgKind want = FrameGen_Kind(); bool none = true; for (int i = 1; i < kFgKinds; ++i) none = none && FrameGen_FilesMissing(i);
    if (want == kFgOff && none) return false;        // nothing that could be switched on
    RECT rc{}; GetClientRect(w, &rc);
    if ((d->Width ? d->Width : (UINT)rc.right) < 640 || (d->Height ? d->Height : (UINT)rc.bottom) < 360) return false; // other tools open a tiny window inside the game to find DXGI's functions
    char why[240] = ""; FgWhy plain = kFgError;
    bool tookWindow = false;                         // a swapchain may have been on the window
    ID3D11Device* d11 = nullptr; *out = nullptr;
    if (Hook_WineVersion()) plain = kFgProton, snprintf(why, sizeof(why), "not under Wine / Proton");
    else if (Between()) plain = kFgWrapped, snprintf(why, sizeof(why), "another tool wraps Direct3D 11");
    else if (SmoothMotionLoaded()) plain = kFgSmoothMotion, snprintf(why, sizeof(why), "NVIDIA Smooth Motion is on for this game");
    else if (FgSwapChain::s_alive) snprintf(why, sizeof(why), "only one swapchain at a time");
    else if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device), (void**)&d11))) snprintf(why, sizeof(why), "not a Direct3D 11 swapchain");
    else if (d->Format != DXGI_FORMAT_R8G8B8A8_UNORM || d->SampleDesc.Count != 1 || d->Stereo
             || (d->SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD && d->SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) || (fd && !fd->Windowed) || o)
        plain = (fd && !fd->Windowed) || o ? kFgFullscreen : d->Format != DXGI_FORMAT_R8G8B8A8_UNORM ? kFgFormat : kFgError,
        snprintf(why, sizeof(why), "this kind of swapchain is not handled (fmt %d, swap effect %d, exclusive %d)", (int)d->Format, (int)d->SwapEffect, fd && !fd->Windowed);
    else if (none) plain = kFgFiles, snprintf(why, sizeof(why), "%s is not next to the mod", MissingFile(want));
    else if (InitGame(d11, why, sizeof(why))) {
        FgSwapChain* sc = new FgSwapChain(orig, f, w, *d);
        if (sc->Begin(why, sizeof(why), &plain)) { *out = sc; SafeRelease(d11); return true; }
        *out = sc->TakeNormal(); sc->Release(); FlushReleased();
        tookWindow = true;
    }
    SafeRelease(d11);
    if (!FgSwapChain::s_alive) { Guard g; g_st = {}; g_st.why = plain; g_st.kind = want; } // else the menu shows the one that runs
    Log("frame generation: %s, %s; the game gets its normal swapchain", want ? "not started" : "cannot be switched on", why);
    return tookWindow && (*out || SUCCEEDED(CreateNormal(orig, f, dev, w, d, fd, out)));
}

// The game's own Present, see the window over the game's. Nobody chose a generator and none was used before: nothing happens here.
bool FrameGen_Present(IDXGISwapChain* game, UINT sync, UINT flags, HRESULT* hr)
{
    if (!LayerMode() || (!g_over && !FrameGen_MayRun())) return false;
    static IDXGISwapChain* last = nullptr;           // the game's; only compared
    if (g_over && game != last) {                    // another one: of the same window?
        IDXGISwapChain1* s1 = nullptr; HWND w = nullptr;
        if (SUCCEEDED(game->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&s1))) { s1->GetHwnd(&w); s1->Release(); }
        if (w != g_over->Window()) { g_over->NewSwapChain(); g_over->Release(); g_over = nullptr; }
    }
    last = game;
    if (!g_over) {
        static bool failed = false;
        if (failed || (g_over = FgSwapChain::ForGame(game)) == nullptr) { failed = true; return false; }
        g_look = true;
        Log("frame generation: %s", FrameGen_Kind() == kFgOff ? "off, can be switched on in the menu; the game has its own swapchain" : "chosen; the game shows its own pictures until it is ready");
        if (FrameGen_Kind() == kFgOff && !Hook_WineVersion() && !Between()) { // used before: ready when it is switched on
            ID3D11Device* d = nullptr; char why[160] = "";
            if (SUCCEEDED(game->GetDevice(__uuidof(ID3D11Device), (void**)&d))) { if (InitGame(d, why, sizeof(why))) StartReady((FgKind)g_last.load()); d->Release(); }
        }
    }
    return g_over->LayerPresent(game, sync, flags, hr);
}
bool FrameGen_MayRun() { return FrameGen_Kind() != kFgOff || (g_last != kFgOff && !FrameGen_FilesMissing(g_last)); }
void FrameGen_BeforeEffects(IDXGISwapChain* sc)
{
    g_haveEarly = false;
    ID3D11Texture2D* bb = nullptr; const Shared& to = g_early[g_finalAt];
    if (!FrameGen_Active() || !to.t11 || FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) return;
    D3D11_TEXTURE2D_DESC a{}, b{}; bb->GetDesc(&a); to.t11->GetDesc(&b);
    if (a.Width == b.Width && a.Height == b.Height && a.Format == b.Format) { ImmGuard g; g_imm4->CopyResource(to.t11, bb); g_haveEarly = true; }
    bb->Release();
}
void FrameGen_Presented() { if (g_over) g_over->LayerPresented(); }

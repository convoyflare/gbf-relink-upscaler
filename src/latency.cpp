// relink_hook latency: frame rate limiter, NVIDIA Reflex and AMD Anti-Lag 2.
//
// Everything runs at the end of the game's Present (Latency_OnPresentDone), i.e. at the start of its next frame and
// before that frame reads input - the point Special K also uses when it adds these to games that lack them.
//
//   Reflex      NVAPI from the driver's own nvapi64.dll (System32 only), reached through nvapi_QueryInterface:
//               NvAPI_D3D_SetSleepMode (low-latency mode, boost, optional minimum frame interval = frame limit) when
//               a setting changes, NvAPI_D3D_Sleep once per frame. The driver's answer (NvAPI_D3D_GetSleepStatus) is
//               logged, so a player's log shows whether the driver accepted it.
//   Markers     while Reflex is on, NvAPI_D3D_SetLatencyMarker at the points the mod can see (frame IDs strictly
//               increasing): SIMULATION_START after Sleep; INPUT_SAMPLE at the first DirectInput / XInput read;
//               SIMULATION_END + RENDERSUBMIT_START at the first ExecuteCommandList on the immediate context (the
//               engine's own simulation / render split is not known: an approximation); RENDERSUBMIT_END +
//               PRESENT_START before Present, PRESENT_END after it. They feed the driver's latency report
//               (NvAPI_D3D_GetLatency, logged now and then) and overlays that read it. "Use markers to optimise" stays
//               off in SetSleepMode, since two of the points are approximate.
//   Anti-Lag 2  AMD's DirectX 11 SDK header (ffx_antilag2_dx11.h, MIT): Initialize once on an AMD device, Update every
//               frame; its own driver frame limiter is used for the frame limit while it is on. DeInitialize is not
//               called: the context lives until the process ends (the driver drops it with the device).
//   Limiter     otherwise: a high-resolution waitable timer to ~1 ms before the deadline, then a short spin.
//   Frame generation  uses the limiter, and of Reflex only Sleep, see Latency_FgStart.
//
// Interface IDs and structure layouts below are NVAPI's public ones (nvapi.h / nvapi_interface.h, github.com/NVIDIA/nvapi,
// MIT); a wrong one makes the driver return an error code, which is logged and switches Reflex (or the markers) off.
#define WIN32_LEAN_AND_MEAN
#include "latency.h"
#include "overlay.h"
#include "framegen.h"
#include "steptrace.h"
#include <d3d11.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <atomic>
#include "ffx_antilag2_dx11.h"

// ---------------------------------------------------------------- NVAPI (Reflex)
namespace {
struct NvSleepParamsV1 { uint32_t version; uint8_t lowLatency; uint8_t boost; uint32_t minIntervalUs; uint8_t useMarkers; uint8_t rsvd[31]; };
struct NvSleepStatusV1 { uint32_t version; uint8_t lowLatency; uint8_t fsVrr; uint8_t cplVsyncOn; uint8_t rsvd[126]; };
static_assert(sizeof(NvSleepParamsV1) == 44, "NV_SET_SLEEP_MODE_PARAMS_V1 layout");
static_assert(sizeof(NvSleepStatusV1) == 136, "NV_GET_SLEEP_STATUS_PARAMS_V1 layout");
struct NvMarkerV1 { uint32_t version; uint64_t frameID; uint32_t markerType; uint64_t rsvd0; uint8_t rsvd[56]; };
struct NvFrameReport {
    uint64_t frameID, inputSampleTime, simStartTime, simEndTime, renderSubmitStartTime, renderSubmitEndTime, presentStartTime, presentEndTime,
             driverStartTime, driverEndTime, osRenderQueueStartTime, osRenderQueueEndTime, gpuRenderStartTime, gpuRenderEndTime;
    uint32_t gpuActiveRenderTimeUs, gpuFrameTimeUs; uint64_t cameraConstructedTime; uint32_t crossAdapterCopyTimeUs, aiFrameTimeUs; uint8_t rsvd[104];
};
struct NvLatencyV1 { uint32_t version; NvFrameReport frameReport[64]; uint8_t rsvd[32]; };
static_assert(sizeof(NvMarkerV1) == 88, "NV_LATENCY_MARKER_PARAMS_V1 layout");
static_assert(sizeof(NvFrameReport) == 240 && sizeof(NvLatencyV1) == 15400, "NV_LATENCY_RESULT_PARAMS_V1 layout");
enum : uint32_t { kMkSimStart = 0, kMkSimEnd = 1, kMkSubmitStart = 2, kMkSubmitEnd = 3, kMkPresentStart = 4, kMkPresentEnd = 5, kMkInput = 6 };
constexpr uint32_t NvVer(uint32_t size, uint32_t v) { return size | (v << 16); }
enum : unsigned { kNvInitialize = 0x0150E828, kNvSetSleepMode = 0xAC1CA9E0, kNvSleep = 0x852CD1D2, kNvGetSleepStatus = 0xAEF96CA1,
                  kNvSetLatencyMarker = 0xD9984C05, kNvGetLatency = 0x1A587F9C };
using NvQi = void*(__cdecl*)(unsigned);
using NvInit = int(__cdecl*)();
using NvSetSleep = int(__cdecl*)(IUnknown*, NvSleepParamsV1*);
using NvSleepFn = int(__cdecl*)(IUnknown*);
using NvGetStatus = int(__cdecl*)(IUnknown*, NvSleepStatusV1*);
using NvSetMarker = int(__cdecl*)(IUnknown*, NvMarkerV1*);
using NvGetLatency = int(__cdecl*)(IUnknown*, NvLatencyV1*);

enum { kNotTried, kReady, kFailed };
int g_nvState = kNotTried;
NvSetSleep g_nvSetSleep = nullptr;
NvSleepFn g_nvSleep = nullptr;
NvGetStatus g_nvGetStatus = nullptr;
int g_nvMode = -1, g_nvCap = -1;            // what the driver was last told
int g_nvSleepErrors = 0;
int g_nvCheckIn = 0;                       // frames until the driver's status is read back after a change
NvSetMarker g_nvMarker = nullptr;
NvGetLatency g_nvGetLatency = nullptr;
std::atomic<IUnknown*> g_mkDev{ nullptr };  // non-null while markers are sent (the game's device)
std::atomic<uint64_t> g_mkFrame{ 0 };
std::atomic<int> g_mkPhase{ 0 };            // 0 none, 1 simulation, 2 render submit, 3 present
std::atomic<bool> g_mkInputSent{ false };
std::atomic<int> g_mkErrors{ 0 };
bool g_mkFailed = false;
unsigned long long g_mkFrames = 0;         // frames with markers (for the report schedule)

AMD::AntiLag2DX11::Context g_al2{};
int g_al2State = kNotTried;
bool g_al2On = false;

LARGE_INTEGER g_qpf{};
long long g_lastPresent = 0, g_target = 0;
long long g_began = 0; double g_usual = 0; int g_slowOnes = 0; // while pictures are added: when the last frame began, ticks one takes until its Present is back, slow ones in a row
double g_avgMs = 0;
HANDLE g_timer = nullptr;
bool g_timerHiRes = false;
char g_status[200] = "Frame rate / latency: idle";
int g_lastLimiter = -2;                     // 0 off, 1 CPU, 2 Reflex, 3 Anti-Lag 2 (for logging changes)
}

// The driver's "Max Frame Rate" (NVIDIA Control Panel / NVIDIA app), which Reflex and the mod's limiter cannot see. Read
// from the driver's settings (NVAPI "DRS", documented; nothing is written): this program's profile if the driver has one,
// else the global one. Takes about 150 ms (measured with driver 621.1), so only frame generation asks, once at its start.
int Latency_DriverMaxFps()
{
    { wchar_t ev[8]; if (DevEnv(L"RELINK_TEST_FG_DRIVERMAX", ev, 8)) return _wtoi(ev); } // test: this value instead of the driver's
    struct App { uint32_t version, predefined; wchar_t name[2048], friendly[2048], launcher[2048]; };
    struct Setting { uint32_t version; wchar_t name[2048]; uint32_t id, type, location, isPredefined, predefinedValid; uint8_t predefined[4100]; union { uint32_t u32; uint8_t raw[4100]; } current; };
    static_assert(sizeof(App) == 12296 && sizeof(Setting) == 12320, "NVDRS_APPLICATION_V1 / NVDRS_SETTING_V1 layout");
    constexpr uint32_t kFrlFps = 0x10835002, kDword = 0;
    if (Hook_AdapterVendor() != 0x10DE || Hook_WineVersion()) return 0;
    HMODULE m = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto qi = m ? (NvQi)GetProcAddress(m, "nvapi_QueryInterface") : nullptr;
    if (!qi) return 0;
    auto init = (NvInit)qi(kNvInitialize);
    auto create = (int(__cdecl*)(void**))qi(0x0694D52E);
    auto destroy = (int(__cdecl*)(void*))qi(0xDAD9CFF8);
    auto load = (int(__cdecl*)(void*))qi(0x375DBD6B);
    auto findApp = (int(__cdecl*)(void*, wchar_t*, void**, App*))qi(0xEEE566B2);
    auto global = (int(__cdecl*)(void*, void**))qi(0x617BFF9F);
    auto get = (int(__cdecl*)(void*, void*, uint32_t, Setting*))qi(0x73BF8338);
    void* s = nullptr;
    if (!init || !create || !destroy || !load || !findApp || !global || !get || init() != 0 || create(&s) != 0 || !s) return 0;
    int fps = 0;
    static App app; static Setting set; static wchar_t exe[2048]; // large, and called once
    GetModuleFileNameW(nullptr, exe, 2048);
    for (int i = 0, ok = load(s) == 0; ok && i < 2; ++i) {
        void* profile = nullptr; app.version = NvVer(sizeof(app), 1); set = {}; set.version = NvVer(sizeof(set), 1);
        if ((i ? global(s, &profile) : findApp(s, exe, &profile, &app)) != 0 || !profile || get(s, profile, kFrlFps, &set) != 0 || set.type != kDword) continue;
        fps = set.current.u32 <= 1023 ? (int)set.current.u32 : 0; // 0 = off
        break;
    }
    destroy(s);
    return fps;
}

static bool NvInitOnce(ID3D11Device* dev)
{
    if (g_nvState != kNotTried) return g_nvState == kReady;
    g_nvState = kFailed;
    HMODULE m = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto qi = m ? (NvQi)GetProcAddress(m, "nvapi_QueryInterface") : nullptr;
    if (!qi) { Log("Reflex: nvapi64.dll not available - Reflex off"); return false; }
    auto init = (NvInit)qi(kNvInitialize);
    g_nvSetSleep = (NvSetSleep)qi(kNvSetSleepMode);
    g_nvSleep = (NvSleepFn)qi(kNvSleep);
    g_nvGetStatus = (NvGetStatus)qi(kNvGetSleepStatus);
    g_nvMarker = (NvSetMarker)qi(kNvSetLatencyMarker);
    g_nvGetLatency = (NvGetLatency)qi(kNvGetLatency);
    if (!g_nvMarker) Log("Reflex: the driver's NVAPI lacks SetLatencyMarker - Reflex without latency markers");
    if (!init || !g_nvSetSleep || !g_nvSleep) { Log("Reflex: the driver's NVAPI lacks the Reflex functions - Reflex off"); return false; }
    const int r = init();
    if (r != 0) { Log("Reflex: NvAPI_Initialize failed (%d) - Reflex off", r); return false; }
    (void)dev;
    g_nvState = kReady;
    Log("Reflex: NVAPI ready");
    return true;
}

// Tells the driver the Reflex mode and frame limit; false (and Reflex off for the session) if it refuses.
static bool NvApply(ID3D11Device* dev, int mode, int cap)
{
    NvSleepParamsV1 p{}; p.version = NvVer(sizeof(p), 1);
    p.lowLatency = mode != kReflexOff; p.boost = mode == kReflexBoost;
    p.minIntervalUs = cap > 0 ? (uint32_t)(1000000.0 / cap + 0.5) : 0; // also with Smooth Motion: the driver counts the added frames itself
    const int r = g_nvSetSleep(dev, &p);
    Log("Reflex: SetSleepMode(low-latency %d, boost %d, min interval %u us) -> %d", p.lowLatency, p.boost, p.minIntervalUs, r);
    if (r != 0) {
        // leave the driver in a known state: an earlier, accepted mode or frame interval must not stay active
        NvSleepParamsV1 off{}; off.version = NvVer(sizeof(off), 1);
        const int r0 = g_nvSetSleep(dev, &off);
        g_nvState = kFailed; Log("Reflex: the driver refused Reflex (%d; reset to off -> %d) - Reflex off for this session", r, r0);
        return false;
    }
    g_nvMode = mode; g_nvCap = cap;
    g_nvCheckIn = 30; // the driver applies the mode at the following Sleep calls: read its status back a little later
    return true;
}

static void Al2InitOnce()
{
    if (g_al2State != kNotTried) return;
    g_al2State = kFailed;
    const HRESULT hr = AMD::AntiLag2DX11::Initialize(&g_al2);
    if (hr == S_OK) { g_al2State = kReady; Log("Anti-Lag 2: available (AMD driver)"); }
    else Log("Anti-Lag 2: not available (0x%08X%s)", (unsigned)hr, hr == E_HANDLE ? ", the AMD DirectX 11 driver extension is not loaded" : "");
}

// One latency marker for the current frame; an error switches the markers off for the session (Reflex stays on).
static void Mark(uint32_t type)
{
    IUnknown* dev = g_mkDev.load(std::memory_order_acquire);
    if (!dev) return;
    NvMarkerV1 m{}; m.version = NvVer(sizeof(m), 1); m.frameID = g_mkFrame.load(std::memory_order_relaxed); m.markerType = type;
    const int r = g_nvMarker(dev, &m);
    if (r != 0) {
        if (g_mkErrors++ < 5) Log("Reflex: SetLatencyMarker(type %u, frame %llu) -> %d - latency markers off", type, (unsigned long long)m.frameID, r);
        g_mkDev = nullptr; g_mkFailed = true;
    }
}

void Latency_OnInputRead()
{
    StepTrace_Event("input read");
    if (g_mkDev.load(std::memory_order_relaxed) && g_mkPhase.load() == 1 && !g_mkInputSent.exchange(true)) Mark(kMkInput);
}

void Latency_OnRenderSubmit()
{
    int ph = 1;
    if (g_mkDev.load(std::memory_order_relaxed) && g_mkPhase.compare_exchange_strong(ph, 2)) { Mark(kMkSimEnd); Mark(kMkSubmitStart); }
}

void Latency_OnPresentStart()
{
    if (!g_mkDev.load(std::memory_order_relaxed)) return;
    Latency_OnRenderSubmit(); // no ExecuteCommandList seen this frame: keep the marker order
    int ph = 2;
    if (g_mkPhase.compare_exchange_strong(ph, 3)) { Mark(kMkSubmitEnd); Mark(kMkPresentStart); }
}

// The driver's latency report for the newest finished frame (needs ~90 frames with markers). Times are microseconds
// (checked: gpuFrameTimeUs equals the gpuRenderEndTime step). RivaTuner Statistics Server adds its own entry per frame,
// frame ID = 'RTSS' (0x52545353) << 32 | the game's frame ID, and on this driver only those entries carry the GPU
// times (seen with RTSS 7.3.5): the newest entry with GPU times is reported, with the previous entry of its kind.
static void LogLatencyReport(IUnknown* dev)
{
    if (!g_nvGetLatency) return;
    static NvLatencyV1 rep; memset(&rep, 0, sizeof(rep)); rep.version = NvVer(sizeof(rep), 1);
    const int r = g_nvGetLatency(dev, &rep);
    int fi = 63;
    while (fi > 0 && !rep.frameReport[fi].gpuRenderEndTime) --fi;
    int pi = fi - 1;
    while (pi >= 0 && (rep.frameReport[pi].frameID >> 32) != (rep.frameReport[fi].frameID >> 32)) --pi;
    const NvFrameReport& f = rep.frameReport[fi];
    static const NvFrameReport zero{};
    const NvFrameReport& p = pi >= 0 ? rep.frameReport[pi] : zero;
    if (r != 0 || !f.frameID || !f.gpuRenderEndTime) { Log("Reflex: latency report -> %d%s", r, r == 0 ? " (no complete frames yet)" : ""); return; }
    const bool rtss = (f.frameID >> 32) == 0x52545353;
    auto ms = [](uint64_t a, uint64_t b) { return b > a ? (b - a) / 1000.0 : 0.0; };
#ifdef RELINK_DEV
    for (int i = 58; i < 64; ++i) { const NvFrameReport& q = rep.frameReport[i]; Log("Reflex raw [%d]: id %llu (0x%llX) input %llu sim %llu..%llu submit %llu..%llu present %llu..%llu gpu %llu..%llu frameUs %u", i, (unsigned long long)q.frameID, (unsigned long long)q.frameID, (unsigned long long)q.inputSampleTime, (unsigned long long)q.simStartTime, (unsigned long long)q.simEndTime, (unsigned long long)q.renderSubmitStartTime, (unsigned long long)q.renderSubmitEndTime, (unsigned long long)q.presentStartTime, (unsigned long long)q.presentEndTime, (unsigned long long)q.gpuRenderStartTime, (unsigned long long)q.gpuRenderEndTime, q.gpuFrameTimeUs); }
#endif
    Log("Reflex: driver latency report, frame %llu%s (marker frame now %llu): simulation %.2f ms, render submit %.2f ms, present %.2f ms, "
        "driver %.2f ms, OS queue %.2f ms, GPU %.2f ms (active %.2f); frame start to GPU done %.2f ms, input to GPU done %.2f ms; "
        "GPU frame %.2f ms (report %.2f ms)",
        (unsigned long long)(f.frameID & 0xFFFFFFFFull), rtss ? " (RTSS entry)" : "", (unsigned long long)g_mkFrame.load(), ms(f.simStartTime, f.simEndTime), ms(f.renderSubmitStartTime, f.renderSubmitEndTime),
        ms(f.presentStartTime, f.presentEndTime), ms(f.driverStartTime, f.driverEndTime), ms(f.osRenderQueueStartTime, f.osRenderQueueEndTime),
        ms(f.gpuRenderStartTime, f.gpuRenderEndTime), f.gpuActiveRenderTimeUs / 1000.0, ms(f.simStartTime, f.gpuRenderEndTime),
        f.inputSampleTime ? ms(f.inputSampleTime, f.gpuRenderEndTime) : 0.0, p.gpuRenderEndTime ? ms(p.gpuRenderEndTime, f.gpuRenderEndTime) : 0.0, f.gpuFrameTimeUs / 1000.0);
}

// ---------------------------------------------------------------- frame generation and the driver's Max Frame Rate
// The driver keeps its "Max Frame Rate" by holding back every Present, and with frame generation each picture is one. 118 of 120 pictures a
// second leave 0.3 ms per frame to catch up, so after a slow frame the delay needed more than a hundred frames to go back to normal. For a
// program that calls Reflex's Sleep the driver keeps the limit there instead, once at the start of each of the game's frames, and those are
// far below it. The low-latency mode stays off: framegen.cpp already begins a frame just in time when the card is busy, and
// on top of that the mode changed nothing (tried on the game's device and on this one, with and without markers).
static bool g_fgSleeps = false;
#ifdef RELINK_DEV
static long long g_altN = 0;                     // frames drawn while pictures are added
static bool AltOld() { static const int every = [] { wchar_t v[12]; return DevEnv(L"RELINK_TEST_FG_ALT", v, 12) ? _wtoi(v) : 0; }(); return every > 0 && g_altN / every % 2 == 0; }
bool Latency_TestOld() { static const bool all = [] { wchar_t v[8]; return DevEnv(L"RELINK_TEST_FG_HURRY", v, 8) && v[0] == L'1'; }(); return all || AltOld(); }
#else
static bool AltOld() { return false; }
#endif
void Latency_FgStart(IUnknown* dev, int driverMax)
{
    g_fgSleeps = false;
    if (!dev || driverMax <= 0 || Hook_AdapterVendor() != 0x10DE || !NvInitOnce(nullptr)) return;
    { wchar_t v[8]; if (DevEnv(L"RELINK_TEST_FG_SLEEP", v, 8) && v[0] == L'0') return; }
    NvSleepParamsV1 p{}; p.version = NvVer(sizeof(p), 1);
    const int r = g_nvSetSleep(dev, &p);
    g_fgSleeps = r == 0;
    static int logs = 0; if (logs++ < 3 || r) Log("frame generation: the driver's Max Frame Rate counts the game's own frames, through Reflex's Sleep -> %d", r);
}
void Latency_FgFrameStart(IUnknown* dev)
{
    if (!g_fgSleeps || AltOld()) return;
    const int r = g_nvSleep(dev);
    static int errors = 0; if (r == 0 || ++errors < 5) return;
    g_fgSleeps = false; Log("frame generation: Reflex's Sleep -> %d, the driver's Max Frame Rate counts every picture again", r);
}

// CPU frame limiter: sleep on a high-resolution timer to ~1 ms before the deadline, then spin.
// adds: pictures are added between the game's frames. All of them are shown at a fixed pace, so a frame that begins at once after a stutter,
// as it should otherwise, only waits in line and makes everything after it late (30 ms). It begins a normal frame's time after the
// slow one was handed in. Three in a row at most: more are no stutter, the scene has become heavier.
static void CpuLimit(int cap, int shown, long long now, bool adds)
{
    const long long interval = g_qpf.QuadPart * shown / cap;
    if (!g_target) g_began = 0;
    if (!g_target || now - g_target > interval) g_target = now;      // first frame or fell behind: restart pacing here
    else g_target += interval;
    if (adds && g_began) {
        const double took = (double)(now - g_began), over = took - g_usual;
        if (!g_usual || (over > 0.6 * interval && ++g_slowOnes > 3)) g_usual = took, g_slowOnes = 0;
        else if (over > 0.6 * interval) { if (g_usual < interval) g_target = now + (long long)(interval - g_usual); }
        else g_usual += over * 0.1, g_slowOnes = 0;
    } else g_usual = 0, g_slowOnes = 0;
    if (!g_timer) {
        g_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        g_timerHiRes = g_timer != nullptr;
        if (!g_timer) g_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    const long long margin = g_qpf.QuadPart / (g_timerHiRes ? 1000 : 250); // 1 ms (4 ms with the coarse timer)
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    const long long left = g_target - t.QuadPart;
    if (left > margin && g_timer) {
        LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((left - margin) * 10000000 / g_qpf.QuadPart); // 100 ns units, relative
        if (SetWaitableTimerEx(g_timer, &due, 0, nullptr, nullptr, nullptr, 0)) WaitForSingleObject(g_timer, 1000);
    }
    do { YieldProcessor(); QueryPerformanceCounter(&t); } while (t.QuadPart < g_target);
    g_began = adds ? t.QuadPart : 0;
}

void Latency_OnPresentDone()
{
    if (!g_qpf.QuadPart) QueryPerformanceFrequency(&g_qpf);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (g_lastPresent) {
        const double ms = (now.QuadPart - g_lastPresent) * 1000.0 / g_qpf.QuadPart;
        if (ms > 0 && ms < 1000) g_avgMs = g_avgMs ? g_avgMs * 0.95 + ms * 0.05 : ms;
    }

    const int cap = Overlay_FpsLimit();             // frames shown per second...
    const int shown = Overlay_FramesShown();        // ...of which the game draws every one, or every second one (Smooth Motion)
    const int reflex = Overlay_ReflexMode();
    const bool antiLag = Overlay_AntiLag2();
    ID3D11Device* dev = Hook_RealDevice();
    const unsigned vendor = Hook_AdapterVendor();
    int limiter = cap > 0 ? 1 : 0;

    if (dev && vendor == 0x10DE && (reflex != kReflexOff || g_nvMode > kReflexOff) && NvInitOnce(dev)) { // on, or still to be switched off
        if (g_nvState == kReady && (reflex != g_nvMode || (reflex != kReflexOff ? cap : 0) != g_nvCap))
            NvApply(dev, reflex, reflex != kReflexOff ? cap : 0);
        if (g_nvState == kReady && g_nvMode != kReflexOff) {
            if (g_mkDev.load() && g_mkPhase.load() == 3) Mark(kMkPresentEnd); // the frame that was just presented
            const int r = g_nvSleep(dev);
            if (r != 0 && g_nvSleepErrors++ < 5) Log("Reflex: NvAPI_D3D_Sleep -> %d (the mod's own limiter paces this frame)", r);
            if (g_nvCheckIn > 0 && --g_nvCheckIn == 0 && g_nvGetStatus) {
                NvSleepStatusV1 st{}; st.version = NvVer(sizeof(st), 1);
                const int rs = g_nvGetStatus(dev, &st);
                if (rs == 0) Log("Reflex: driver status: low-latency %s, VRR %s, control-panel vsync %s", st.lowLatency ? "on" : "off",
                                 st.fsVrr ? "on" : "off", st.cplVsyncOn ? "on" : "off");
                else Log("Reflex: driver status query -> %d", rs);
            }
            if (cap > 0 && r == 0) limiter = 2; // on an error the CPU limiter keeps the cap
            // the next frame starts here (after Sleep)
            if (g_nvMarker && !g_mkFailed) {
                if (!g_mkDev.load()) { g_mkDev = dev; Log("Reflex: latency markers on"); }
                g_mkFrame.fetch_add(1); g_mkInputSent = false; g_mkPhase = 1;
                Mark(kMkSimStart);
                if (++g_mkFrames == 300 || g_mkFrames % 36000 == 0) LogLatencyReport(dev);
            }
        } else if (g_mkDev.load()) { g_mkDev = nullptr; g_mkPhase = 0; Log("Reflex: latency markers off (Reflex off)"); }
    }
    if (dev && vendor == 0x1002 && (antiLag || g_al2State == kReady)) {
        Al2InitOnce();
        if (g_al2State == kReady) {
            const HRESULT hr = AMD::AntiLag2DX11::Update(&g_al2, antiLag, antiLag && cap > 0 ? (unsigned)cap : 0);
            const bool on = antiLag && SUCCEEDED(hr);
            if (on != g_al2On) { Log("Anti-Lag 2: %s (Update 0x%08X)", on ? "on" : "off", (unsigned)hr); g_al2On = on; }
            if (on && cap > 0) limiter = 3; // on an error the CPU limiter keeps the cap
        }
    }
#ifdef RELINK_DEV
    if (FrameGen_RealLimit() > 0) {
        ++g_altN; static int was = -1; wchar_t v[12]; const int o = AltOld();
        if (o != was && DevEnv(L"RELINK_TEST_FG_ALT", v, 12)) { was = o; Log("test: from frame %lld on %s", g_altN, o ? "paced as in v23.0" : "paced the new way"); }
    }
#endif
    if (limiter == 1) CpuLimit(cap, shown, now.QuadPart, FrameGen_RealLimit() > 0 && !Latency_TestOld()); // frame time is measured start to start, so it includes this wait
    else g_target = 0;
    g_lastPresent = now.QuadPart;
    // a pacing line in the log (frames 300 and 1200, then every 36000): lets a report show what the player got
    static unsigned long long frames = 0;
    if (++frames == 300 || frames == 1200 || frames % 36000 == 0)
        Log("frame pacing: %.2f ms per frame (%.1f fps), upscaler %.2f ms GPU, limit %d (%s)%s", g_avgMs, g_avgMs > 0 ? 1000.0 / g_avgMs : 0.0,
            Hook_UpscalerGpuMs(), cap, limiter == 1 ? "CPU timer" : limiter == 2 ? "Reflex" : limiter == 3 ? "Anti-Lag 2" : "off",
            shown > 1 ? ", Smooth Motion shows twice as many" : "");

    if (limiter != g_lastLimiter) {
        static const char* const kNames[] = { "off", "CPU timer", "Reflex (driver)", "Anti-Lag 2 (driver)" };
        if (cap > 0) Log("frame limit %d fps via %s%s", cap, kNames[limiter], limiter == 1 && !g_timerHiRes && g_timer ? " (coarse timer)" : "");
        else if (g_lastLimiter > 0) Log("frame limit off");
        g_lastLimiter = limiter;
    }
    const char* rs = vendor != 0x10DE ? nullptr : g_nvState == kFailed ? "Reflex unavailable" : g_nvMode == kReflexBoost ? "Reflex on + boost"
                   : g_nvMode == kReflexOn ? "Reflex on" : "Reflex off";
    const char* as = vendor != 0x1002 ? nullptr : g_al2State == kFailed ? "Anti-Lag 2 unavailable" : g_al2On ? "Anti-Lag 2 on" : "Anti-Lag 2 off";
    char lim[48]; if (cap > 0) snprintf(lim, sizeof(lim), "limit %d fps", cap); else snprintf(lim, sizeof(lim), "no limit");
    snprintf(g_status, sizeof(g_status), "%s%s%s%s%s", lim, rs ? ", " : "", rs ? rs : "", as ? ", " : "", as ? as : "");
}

void Latency_GetStatus(char* buf, size_t n) { strncpy_s(buf, n, g_status, _TRUNCATE); }
// both need the game's real device (none when another tool wraps D3D11 and the upscalers are off)
bool Latency_ReflexAvailable() { return Hook_AdapterVendor() == 0x10DE && Hook_RealDevice() && g_nvState != kFailed; }
bool Latency_AntiLag2Available() { return Hook_AdapterVendor() == 0x1002 && Hook_RealDevice() && g_al2State != kFailed; }
float Latency_FrameMs() { return (float)g_avgMs; }

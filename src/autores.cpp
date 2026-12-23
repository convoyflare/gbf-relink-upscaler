// Automatic resolution: frame timing and the per-frame call into the decision logic (autores_ctl.h).
//
// GPU time of a whole frame: a timestamp after the previous Present (and after the frame limiter's wait) and one at
// the start of this Present. When the GPU is the limit, it is still busy with the previous frame when the first
// timestamp is queued, so the interval is this frame's GPU work. When the CPU is the limit, the GPU waits for
// commands inside the interval and it reads high; the logic then lowers the resolution, sees no gain, and undoes it.
// Read back without stalling, a few frames late. Each timestamp has its own disjoint query, opened and closed around
// it: one disjoint query left open across the frame read back as ~0.04 ms in the fake game, because the upscalers
// call ClearState on the immediate context (hook.cpp notes the same for a query begun before the built-in FSR).
#include "autores.h"
#include "autores_ctl.h"
#include "overlay.h"
#include "dlss.h"
#include "fsr.h"
#include "steptrace.h"
#include "rtkeep.h"
#include "framegen.h"
#include <atomic>
#include <vector>
#include <algorithm>

namespace {
struct Q { ID3D11Query* dj = nullptr; ID3D11Query* dj1 = nullptr; ID3D11Query* t0 = nullptr; ID3D11Query* t1 = nullptr; ID3D11Query* djm = nullptr; ID3D11Query* ta = nullptr; int state = 0; bool mid = false; }; // 0 free, 1 begun, 2 ended; mid: ta was taken
Q g_q[6]; ID3D11Device* g_qDev = nullptr; bool g_qFailed = false; int g_open = -1;
std::atomic<float> g_gpuMs{ 0.0f };
bool g_wholeKnown = true;                      // false: frame generation runs and its share of the GPU time is not known yet
float g_lastGpuSample = 0, g_lastBusySample = 0; // newest single-frame values (fed to the logic): whole frame; up to the end of the upscaler
LARGE_INTEGER g_qpf{}, g_last{};
AutoResCtl g_ctl;
std::atomic<double> g_scale{ 1.0 };
std::atomic<float> g_target{ 0.0f };
// benchmark statistics
std::atomic<bool> g_stats{ false };
std::vector<float> g_frames; double g_gpuSum = 0; int g_gpuN = 0;
CRITICAL_SECTION g_statsLock; bool g_lockInit = false;
char g_status[200] = "";

void FreeQueries()
{
    for (auto& q : g_q) { if (q.dj) q.dj->Release(); if (q.dj1) q.dj1->Release(); if (q.t0) q.t0->Release(); if (q.t1) q.t1->Release();
                          if (q.djm) q.djm->Release(); if (q.ta) q.ta->Release(); q = Q{}; }
    g_open = -1;
}

void Poll(ID3D11DeviceContext* imm)
{
    for (auto& q : g_q) {
        if (q.state != 2) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{}, dj1{}; UINT64 a = 0, b = 0;
        if (imm->GetData(q.dj, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            imm->GetData(q.dj1, &dj1, sizeof(dj1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            imm->GetData(q.t0, &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            imm->GetData(q.t1, &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT djm{}; UINT64 ma = 0;
        const bool mid = q.mid && imm->GetData(q.djm, &djm, sizeof(djm), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && !djm.Disjoint && djm.Frequency == dj.Frequency &&
            imm->GetData(q.ta, &ma, sizeof(ma), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && ma > a;
        q.state = 0; q.mid = false;
        // The upscaler's own timer: an interval on this context would also hold the wait for the D3D12 queue (AMD's
        // runtime; hook.cpp). The built-in FSR does its passes at the capture point, so before `ta`: nothing to add there.
        const bool counted = Overlay_Upscaler() == kUpFSR && Fsr_BuiltinActive();
        const float upMs = counted ? 0 : Hook_UpscalerGpuMs();
#ifdef RELINK_DEV
        if (mid && !dj.Disjoint && !dj1.Disjoint && dj.Frequency) {
            static double s0 = 0, s1 = 0, s2 = 0; static int n = 0; const double f = 1000.0 / dj.Frequency;
            s0 += (double)(ma - a) * f; s1 += upMs; s2 += (double)(INT64)(b - ma) * f - upMs;
            if (++n == 200) { Log("frame GPU time split (200 frames): before the upscaler %.2f, upscaler %.2f, after it %.2f ms", s0 / n, s1 / n, s2 / n); s0 = s1 = s2 = 0; n = 0; }
        }
#endif
        if (dj.Disjoint || dj1.Disjoint || !dj.Frequency || dj1.Frequency != dj.Frequency || b < a) continue;
        const float genMs = FrameGen_GpuMs();            // generation runs on a D3D12 queue, not in this interval; -1: not known yet
        const float ms = (float)((b - a) * 1000.0 / dj.Frequency) + (genMs > 0 ? genMs : 0);
        g_wholeKnown = genMs >= 0;
        if (ms <= 0 || ms > 1000) continue;
        g_lastGpuSample = ms;
        g_lastBusySample = mid && (counted || upMs > 0) ? (float)((ma - a) * 1000.0 / dj.Frequency) + upMs : 0;
        const float o = g_gpuMs.load(std::memory_order_relaxed);
        g_gpuMs.store(o > 0 ? o * 0.9f + ms * 0.1f : ms, std::memory_order_relaxed);
        if (g_stats.load(std::memory_order_relaxed)) { EnterCriticalSection(&g_statsLock); g_gpuSum += ms; ++g_gpuN; LeaveCriticalSection(&g_statsLock); }
    }
}

bool SameDevice(ID3D11DeviceContext* imm)
{
    ID3D11Device* d = nullptr; imm->GetDevice(&d);
    if (d != g_qDev) { FreeQueries(); g_qDev = d; } // the game recreated its device: a new set
    if (d) d->Release();
    return d != nullptr;
}

double RefreshHz()
{
    static double hz = 0; static ULONGLONG at = 0;
    const ULONGLONG now = GetTickCount64();
    if (hz > 0 && now - at < 5000) return hz;
    at = now;
    DEVMODEW dm{}; dm.dmSize = sizeof(dm);
    hz = EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1 ? dm.dmDisplayFrequency : 60;
    return hz;
}
} // namespace

void AutoRes_OnFrameEnd(ID3D11DeviceContext* imm)
{
    if (g_qFailed || g_open < 0 || !SameDevice(imm) || g_open < 0) return;
    Q& q = g_q[g_open];
    imm->Begin(q.dj1); imm->End(q.t1); imm->End(q.dj1); q.state = 2;
    g_open = -1;
}

void AutoRes_OnUpscaler(ID3D11DeviceContext* imm)
{
    if (g_qFailed || g_open < 0) return;
    ID3D11Device* d = nullptr; imm->GetDevice(&d);
    if (d) d->Release();
    if (d != g_qDev) return;                         // queries of another device: Windows would take this one away
    Q& q = g_q[g_open];
    if (!q.mid) { imm->Begin(q.djm); imm->End(q.ta); imm->End(q.djm); q.mid = true; }
}

void AutoRes_OnFrameStart(ID3D11DeviceContext* imm)
{
    if (!g_lockInit) { InitializeCriticalSection(&g_statsLock); g_lockInit = true; }
    if (!g_qpf.QuadPart) QueryPerformanceFrequency(&g_qpf);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    const double frameMs = g_last.QuadPart ? (now.QuadPart - g_last.QuadPart) * 1000.0 / g_qpf.QuadPart : 0;
    g_last = now;
    if (frameMs > 0 && g_stats.load(std::memory_order_relaxed)) {
        EnterCriticalSection(&g_statsLock); if (g_frames.size() < 100000) g_frames.push_back((float)frameMs); LeaveCriticalSection(&g_statsLock);
    }

    // settings first: the GPU timer runs only while automatic resolution or the benchmark needs it
    int targetSet = 0, minPct = 50, maxPct = 100; double start = 1.0;
    const bool on = Overlay_AutoResConfig(&targetSet, &minPct, &maxPct, &start);
    // GPU timer: close nothing here (a frame without an end timestamp is abandoned), open the next interval
    g_lastGpuSample = g_lastBusySample = 0;
    if (!g_qFailed && (on || g_stats.load()) && SameDevice(imm)) {
        Poll(imm);
        if (g_open >= 0) { g_q[g_open].state = 0; g_open = -1; } // Present was not seen (should not happen): drop it
        for (int i = 0; i < 6; ++i) {
            Q& q = g_q[i];
            if (q.state) continue;
            if (!q.dj) {
                ID3D11Device* d = nullptr; imm->GetDevice(&d);
                const D3D11_QUERY_DESC qd{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 }, qt{ D3D11_QUERY_TIMESTAMP, 0 };
                const bool ok = d && SUCCEEDED(d->CreateQuery(&qd, &q.dj)) && SUCCEEDED(d->CreateQuery(&qd, &q.dj1)) && SUCCEEDED(d->CreateQuery(&qt, &q.t0)) && SUCCEEDED(d->CreateQuery(&qt, &q.t1)) &&
                                SUCCEEDED(d->CreateQuery(&qd, &q.djm)) && SUCCEEDED(d->CreateQuery(&qt, &q.ta));
                if (d) d->Release();
                if (!ok) { g_qFailed = true; FreeQueries(); Log("automatic resolution: GPU frame timing unavailable (timestamp queries refused), using frame times only"); break; }
            }
            imm->Begin(q.dj); imm->End(q.t0); imm->End(q.dj); q.state = 1; q.mid = false; g_open = i;
            break;
        }
    }

    RtKeep_Frame(Hook_RealDevice(), on);

    if (!on) {
        if (g_ctl.cur >= 0) { g_ctl.Stop(); Log("automatic resolution: off"); }
        g_target.store(0.0f); g_scale.store(start);
        return;
    }
    double minS = minPct / 100.0, maxS = maxPct / 100.0;
    {   // DLSS accepts only its feature's size range (dlss.cpp AutoQuality): stay inside it
        double a = 0, b = 0;
        if (Overlay_Upscaler() == kUpDLSS && Dlss_AutoRange(&a, &b)) { if (a > minS) minS = a; if (b < maxS) maxS = b; if (maxS < minS) maxS = minS; }
    }
#ifdef RELINK_DEV
    {   // Step test (developer build): a file relink_steps.go in the game folder walks the scale through the steps
        // every 2 s (75, 85, 100, 85, 75, 66.7, 58, 50, 58, 66.7 %, clamped to the allowed range), to time the size
        // changes themselves. Afterwards the controller's own scale is restored.
        extern wchar_t g_dir[];
        static const double seqAll[] = { 0.75, 0.85, 1.0, 0.85, 0.75, 2.0 / 3.0, 0.58, 0.5, 0.58, 2.0 / 3.0 };
        static const double seqTop[] = { 1.0, 0.85, 1.0, 0.75, 1.0, 2.0 / 3.0, 1.0, 0.5, 1.0, 0.85 }; // file content "<keep old render targets 0|1> 1"
        static const double* seq = seqAll;
        static int idx = -1; static double next = 0, lastPoll = 0;
        const double tn = now.QuadPart / (double)g_qpf.QuadPart;
        if (idx < 0 && tn - lastPoll >= 0.5) {
            lastPoll = tn; wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\relink_steps.go", g_dir);
            if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) {
                int keep = 1, top = 0; FILE* f = nullptr;
                if (_wfopen_s(&f, p, L"rb") == 0 && f) { if (fscanf_s(f, "%d %d", &keep, &top) < 1) keep = 1; fclose(f); }
                RtKeep_Disable(!keep); seq = top ? seqTop : seqAll; Log("step test: old render targets %s", keep ? "kept" : "not kept");
                DeleteFileW(p); idx = 0; next = tn; Log("step test: start (%d changes, 2 s apart)", (int)(sizeof(seqAll) / sizeof(seqAll[0]))); }
        }
        if (idx >= 0) {
            if (tn >= next) {
                if (idx >= (int)(sizeof(seqAll) / sizeof(seqAll[0]))) {
                    idx = -1; RtKeep_Disable(false);
                    if (g_ctl.cur >= 0) g_scale.store(g_ctl.Scale()); // back to what the controller thinks is set
                    Log("step test: done (back to %.1f%%)", g_scale.load() * 100);
                }
                else {
                    const double v = (std::min)((std::max)(seq[idx], minS), maxS), was = g_scale.load();
                    g_scale.store(v); ++idx; next = tn + 2.0;
                    Log("step test: %.1f%% -> %.1f%%", was * 100, v * 100);
                }
            }
            snprintf(g_status, sizeof(g_status), "Step test running");
            return;
        }
    }
#endif
    const int cap = Overlay_FpsLimit();
    const int shown = Overlay_FramesShown();                   // Smooth Motion: the target counts the frames shown
    // The game never draws more than 120 frames per second. On a faster display the refresh rate as target could not be
    // reached at any resolution: the size only ever went down (seen in the game at 165 Hz).
    constexpr double kGameMaxFps = 120;
    // Frame generation: more than its limit for the game's own frames cannot be reached at any resolution either.
    const bool genLimit = FrameGen_RealLimit() > 0 && targetSet > cap;
    const double fps = targetSet > 0 && !genLimit ? targetSet : cap > 0 ? cap : (std::min)(RefreshHz(), kGameMaxFps * shown);
    g_target.store((float)fps);
    const double t = now.QuadPart / (double)g_qpf.QuadPart;
    const int before = g_ctl.cur;
    if (g_ctl.Frame(t, 1000.0 * shown / fps, minS, maxS, start, frameMs, g_wholeKnown ? g_lastGpuSample : -1, shown > 1 && g_lastBusySample > 0 ? g_lastBusySample : -1)) {
        g_scale.store(g_ctl.Scale());
        static int logs = 0;
        if (logs++ < 200)
            Log("automatic resolution: %.1f%% -> %.1f%% (%s%s; target %.0f fps, last 0.5 s: %.2f ms per frame, GPU %.2f ms)",
                before >= 0 ? g_ctl.steps[before] * 100 : 0.0, g_ctl.Scale() * 100, g_ctl.why, g_ctl.trying ? ", a try" : "", fps, g_ctl.lastF, g_ctl.lastG);
    }
    snprintf(g_status, sizeof(g_status), "Now %.0f%% of your resolution. Target %.0f fps (%.1f ms); last: %.1f ms per frame, GPU %.1f ms. %s",
             g_ctl.Scale() * 100, fps, 1000.0 * shown / fps, g_ctl.lastF, g_ctl.lastG > 0 ? g_ctl.lastG : 0.0, g_ctl.why);
}

double AutoRes_Scale() { return g_scale.load(); }
float AutoRes_GpuFrameMs() { return g_gpuMs.load(std::memory_order_relaxed); }
float AutoRes_TargetFps() { return g_target.load(); }
void AutoRes_Status(char* buf, size_t n) { snprintf(buf, n, "%s", g_status[0] ? g_status : "Starting..."); }

void AutoRes_StatsBegin()
{
    if (!g_lockInit) { InitializeCriticalSection(&g_statsLock); g_lockInit = true; }
    EnterCriticalSection(&g_statsLock); g_frames.clear(); g_gpuSum = 0; g_gpuN = 0; LeaveCriticalSection(&g_statsLock);
    g_stats.store(true);
}

void AutoRes_StatsEnd(AutoResStats* o)
{
    g_stats.store(false);
    *o = AutoResStats{};
    if (!g_lockInit) return;
    EnterCriticalSection(&g_statsLock);
    std::vector<float> f; f.swap(g_frames);
    o->gpuFrames = g_gpuN; o->avgGpuMs = g_gpuN ? g_gpuSum / g_gpuN : 0;
    LeaveCriticalSection(&g_statsLock);
    if (f.empty()) return;
    double sum = 0; for (float v : f) sum += v;
    o->frames = (int)f.size(); o->avgMs = sum / f.size();
    std::sort(f.begin(), f.end());
    o->p99Ms = f[(size_t)((f.size() - 1) * 0.99)]; o->maxMs = f.back();
}

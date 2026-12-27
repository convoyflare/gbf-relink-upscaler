// relink_hook frame generation with a generator that only makes the picture in between, NVIDIA's (dlssg.cpp) or AMD's (fsrfg.cpp),
// on the Direct3D 12 device of framegen.cpp: one added picture per frame of the game. The rest is here: the textures, the HUD, the
// camera, and showing both pictures at an even pace, which is up to the program (DLSS-FG Programming Guide, chapter 7; AMD brings a
// swapchain for it, which is not used). A thread of its own presents them:
//   added picture   as soon as it is finished, but not much closer than half a frame behind the last real one
//   real picture    half a frame after it
// It has its own queue with high priority, so that its two small copies do not wait behind the game's next frame.
#define WIN32_LEAN_AND_MEAN
#include "fgshow.h"
#include "fgbehind.h"
#include "overlay.h"
#include "latency.h"
#include <atomic>
#include <initializer_list>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <d3dcompiler.h>

namespace {
template <class T> void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }
double Now() { static LARGE_INTEGER f{}; if (!f.QuadPart) QueryPerformanceFrequency(&f); LARGE_INTEGER q; QueryPerformanceCounter(&q); return (double)q.QuadPart * 1000.0 / (double)f.QuadPart; }

const FgMaker* g_maker = nullptr;
ID3D12Device* g_dev = nullptr;
ID3D12CommandQueue* g_q = nullptr;               // framegen.cpp's
ID3D12Fence* g_qFence = nullptr;                 // progress of g_q, framegen.cpp's
ID3D12Fence* g_drain = nullptr; UINT64 g_drainVal = 0; // the same, for FgShow_Drain
constexpr int kMaxSlots = 4;
ID3D12Resource *g_gen[kMaxSlots] = {}, *g_scene = nullptr; // the added pictures; the scene in between, before the HUD is put on it
bool g_split = false;                            // the last frame came without HUD
ID3D12RootSignature* g_hudRoot = nullptr; ID3D12PipelineState* g_hudPso = nullptr; ID3D12DescriptorHeap* g_hudHeap = nullptr; UINT g_hudStep = 0;
int g_slots = 0; UINT g_w = 0, g_h = 0; DXGI_FORMAT g_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
double g_prevVp[4][4]; bool g_havePrev = false;

bool WaitFence(ID3D12Fence* f, UINT64 v, DWORD ms, const bool* quit = nullptr) // quit: stop waiting when this turns true
{
    if (!f || f->GetCompletedValue() >= v) return true;
    struct Event { HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr); ~Event() { if (h) CloseHandle(h); } }; // the threads here end with every switching off
    static thread_local Event ev;
    const double end = Now() + ms;
    if (FAILED(f->SetEventOnCompletion(v, ev.h))) return false;
    while (f->GetCompletedValue() < v) {
        const double left = end - Now();
        if (left <= 0 || (quit && *(const volatile bool*)quit)) return false;
        WaitForSingleObject(ev.h, left > 200 ? 200 : (DWORD)left + 1);
    }
    return true;
}

// ---------------------------------------------------------------- the HUD
// The generator gets the picture without HUD and makes the scene in between; this puts the HUD of the current frame on it. (DLSS-FG
// with the HUD handed to it, "User Interface Recomposition", blends the HUDs of both frames: a marker that moves with the scene came
// out double.)
//   finished picture = hud + (1 - opacity) * picture without HUD     ->     added picture = finished + (1 - opacity) * (in between - without HUD)
// The opacity: see fgbehind.h.
const char* kHudShader = FG_OPACITY_HLSL R"HLSL(
Texture2D<float4> tScene : register(t0); Texture2D<float4> tFinal : register(t1); Texture2D<float4> tBetween : register(t2); RWTexture2D<unorm float4> o : register(u0);
float Solid(float a, float3 h, float3 f) { const float3 d = f - h; return lerp(a, 1, smoothstep(0.008, 0.03, max(d.x, max(d.y, d.z)))); } // the scene is exact here: a little brighter is enough
#ifdef UNDER
Texture2D<float> tSolid : register(t3);
[RootSignature("DescriptorTable(SRV(t0, numDescriptors = 4), UAV(u0))")]
#else
[RootSignature("DescriptorTable(SRV(t0, numDescriptors = 3), UAV(u0))")]
#endif
[numthreads(8, 8, 1)] void CS(uint3 id : SV_DispatchThreadID) {
    const float3 h = tScene[id.xy].rgb, f = tFinal[id.xy].rgb;
    float a = Opacity(h, f);
#ifdef UNDER
    a = max(a > 0 ? Solid(a, h, f) : 0, tSolid[id.xy]);
    // Highlights of an HDR picture are brighter than the HUD: a letter in front of one looks like a dark, see-through panel. Dots of the
    // same colour close by, where the letter is in front of something darker, tell that it is solid.
    if (a > 0 && a < 1) for (int k = 0; k < 24; ++k) {
        static const int2 way[8] = { int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1) };
        const int2 p = (int2)id.xy + way[k % 8] * (2 << (k / 8)); const float3 g = tFinal[p].rgb;
        if (all(abs(g - f) < 0.012)) a = max(a, Solid(Opacity(tScene[p].rgb, g), tScene[p].rgb, g));
    }
#endif
    o[id.xy] = float4(saturate(f + (1 - a) * (tBetween[id.xy].rgb - h)), 1);
}
)HLSL";

bool MakeHud()
{
    if (g_hudPso) return true;
    static bool tried = false; if (tried) return false; tried = true;
    ID3DBlob *cs = nullptr, *err = nullptr;
    const D3D_SHADER_MACRO under[] = { { "UNDER", "1" }, {} };
    HRESULT hr = D3DCompile(kHudShader, strlen(kHudShader), "relink_fghud", Hook_FgUnder() ? under : nullptr, nullptr, "CS", "cs_5_0", 0, 0, &cs, &err);
    if (SUCCEEDED(hr)) hr = g_dev->CreateRootSignature(0, cs->GetBufferPointer(), cs->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)&g_hudRoot);
    D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = kMaxSlots * 5; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (SUCCEEDED(hr)) hr = g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&g_hudHeap);
    if (SUCCEEDED(hr)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature = g_hudRoot; pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        hr = g_dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void**)&g_hudPso);
    }
    g_hudStep = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (FAILED(hr)) { Log("frame generation: no separate HUD (0x%08X)%s%.200s", (unsigned)hr, err ? ": " : "", err ? (const char*)err->GetBufferPointer() : ""); Drop(g_hudPso); Drop(g_hudHeap); Drop(g_hudRoot); }
    Drop(cs); Drop(err);
    return g_hudPso != nullptr;
}

// scene, final and g_scene are readable by shaders here, the slot's added picture is writable.
void DrawHud(ID3D12GraphicsCommandList* cl, int slot, ID3D12Resource* scene, ID3D12Resource* final, ID3D12Resource* solid)
{
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_hudHeap->GetCPUDescriptorHandleForHeapStart(); c.ptr += (SIZE_T)slot * 5 * g_hudStep; // the slot is free: its last frame is done
    D3D12_GPU_DESCRIPTOR_HANDLE t = g_hudHeap->GetGPUDescriptorHandleForHeapStart(); t.ptr += (UINT64)slot * 5 * g_hudStep;
    for (ID3D12Resource* r : { scene, final, g_scene }) { g_dev->CreateShaderResourceView(r, nullptr, c); c.ptr += g_hudStep; }
    if (Hook_FgUnder()) {                        // none: reads as 0
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{}; sd.Format = DXGI_FORMAT_R8_UNORM; sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        g_dev->CreateShaderResourceView(solid, &sd, c); c.ptr += g_hudStep;
    }
    g_dev->CreateUnorderedAccessView(g_gen[slot], nullptr, nullptr, c);
    cl->SetDescriptorHeaps(1, &g_hudHeap); cl->SetComputeRootSignature(g_hudRoot); cl->SetPipelineState(g_hudPso); cl->SetComputeRootDescriptorTable(0, t);
    cl->Dispatch((g_w + 7) / 8, (g_h + 7) / 8, 1);
}

// ---------------------------------------------------------------- camera (row vectors, row by row)
void Mul(const double a[4][4], const double b[4][4], double o[4][4])
{
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) { double v = 0; for (int k = 0; k < 4; ++k) v += a[r][k] * b[k][c]; o[r][c] = v; }
}
bool Invert(const double m[4][4], double o[4][4])
{
    double a[4][8];
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) { a[r][c] = m[r][c]; a[r][c + 4] = r == c; }
    for (int c = 0; c < 4; ++c) {
        int p = c; for (int r = c + 1; r < 4; ++r) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
        if (fabs(a[p][c]) < 1e-14) return false;
        if (p != c) for (int k = 0; k < 8; ++k) { const double t = a[p][k]; a[p][k] = a[c][k]; a[c][k] = t; }
        const double d = a[c][c]; for (int k = 0; k < 8; ++k) a[c][k] /= d;
        for (int r = 0; r < 4; ++r) if (r != c) { const double f = a[r][c]; for (int k = 0; k < 8; ++k) a[r][k] -= f * a[c][k]; }
    }
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) o[r][c] = a[r][c + 4];
    return true;
}
void Put(const double m[4][4], float o[4][4]) { for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) o[r][c] = (float)m[r][c]; }

// ---------------------------------------------------------------- the presenting thread
struct Job { int slot; ID3D12Resource* final; UINT64 ready, id; bool added; UINT sync, flags; double frameMs, startMs; };
constexpr int kJobs = 8, kLists = 6;
constexpr double kSpare = 0.7;                    // ms an added picture is kept ready before its time, against small unevenness
Job g_job[kJobs]; int g_head = 0, g_count = 0; bool g_quit = false;
SRWLOCK g_jl = SRWLOCK_INIT; CONDITION_VARIABLE g_jc = CONDITION_VARIABLE_INIT;
HANDLE g_thread = nullptr;
ID3D12CommandQueue* g_pq = nullptr; ID3D12Fence* g_pf = nullptr; // g_pf: the last job whose pictures were shown
ID3D12Fence* g_lf = nullptr; UINT64 g_lv = 0;    // the copies' own progress
ID3D12CommandAllocator* g_pa[kLists] = {}; UINT64 g_paVal[kLists] = {}; ID3D12GraphicsCommandList* g_pc = nullptr;
IDXGISwapChain3* g_sc = nullptr;
UINT64 g_nextId = 0, g_slotId[kMaxSlots] = {};
std::atomic<HRESULT> g_result{ S_OK };
std::atomic<uint64_t> g_shown{ 0 }, g_added{ 0 };
SRWLOCK g_sl = SRWLOCK_INIT; double g_lag = 0, g_late = 0; int g_lagN = 0, g_lateN = 0;

void WaitUntil(double t)
{
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const double left = t - Now();
    if (left > 0.8 && timer) {
        LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((left - 0.6) * 10000);
        if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) WaitForSingleObject(timer, 200);
    }
    while (Now() < t) YieldProcessor();
}

void Transition(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER x{}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; x.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
    cl->ResourceBarrier(1, &x);
}

#ifdef RELINK_DEV
ID3D12Resource* g_dumpTo = nullptr;
struct Shown { double due, call, back, gpu0, gpu1; UINT64 job; int kind, mode; UINT last, count, presentRefresh, syncRefresh; LONGLONG sync; }; // one Present, and what the display had done by then
Shown g_trace[8000]; std::atomic<uint64_t> g_traceN{ 0 }; double g_traceDue = 0, g_traceCall = 0; UINT64 g_traceJob = 0;
struct Cam { UINT64 job; double queued, startMs, frameMs, ready; float view[16]; bool added, known, old; }; // one frame drawn by the game: when, and from where the camera looked
Cam g_cams[4000]; Cam g_cam{};
ID3D12QueryHeap* g_tq = nullptr; ID3D12Resource* g_tb = nullptr; UINT64 g_tf = 0; int64_t g_tAt[kLists] = {}; // when the graphics card made each copy
void TraceCopyTimes(int at)                      // list `at` is done: the times of its last copy
{
    if (!g_tq) {
        D3D12_QUERY_HEAP_DESC qd{}; qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qd.Count = kLists * 2; D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = kLists * 16; bd.Height = 1; bd.DepthOrArraySize = bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_dev->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void**)&g_tq)) || FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&g_tb))) return;
        g_pq->GetTimestampFrequency(&g_tf);
    }
    UINT64 *t = nullptr, gc = 0, cc = 0; LARGE_INTEGER q; QueryPerformanceFrequency(&q);
    if (g_tAt[at] && g_tf && SUCCEEDED(g_pq->GetClockCalibration(&gc, &cc)) && SUCCEEDED(g_tb->Map(0, nullptr, (void**)&t))) {
        Shown& x = g_trace[(g_tAt[at] - 1) % _countof(g_trace)]; const double c = (double)cc * 1000.0 / (double)q.QuadPart;
        x.gpu0 = c - ((double)gc - (double)t[at * 2]) * 1000.0 / (double)g_tf; x.gpu1 = c - ((double)gc - (double)t[at * 2 + 1]) * 1000.0 / (double)g_tf; g_tb->Unmap(0, nullptr);
    }
}
#endif

// Copies the picture into the next back buffer and shows it. (Copying well before the picture is due, so that only the flip is left
// then, made the pictures less even in the game: 31 % instead of 18 % came more than 1 ms off, seen at the display's refreshes.)
HRESULT Show(ID3D12Resource* pic, int kind, UINT sync, UINT flags)
{
    static int at = 0; at = (at + 1) % kLists;
    if (!WaitFence(g_lf, g_paVal[at], kFgPatience, &g_quit)) return DXGI_ERROR_DEVICE_HUNG;
    ID3D12Resource* back = nullptr;
    HRESULT hr = g_sc->GetBuffer(g_sc->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&back);
    if (SUCCEEDED(hr)) hr = g_pa[at]->Reset();
    if (SUCCEEDED(hr)) hr = g_pc->Reset(g_pa[at], nullptr);
    if (SUCCEEDED(hr)) {
#ifdef RELINK_DEV
        TraceCopyTimes(at); if (g_tq) g_pc->EndQuery(g_tq, D3D12_QUERY_TYPE_TIMESTAMP, at * 2);
#endif
        Transition(g_pc, back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        Transition(g_pc, pic, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g_pc->CopyResource(back, pic);
        Transition(g_pc, pic, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        Transition(g_pc, back, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
#ifdef RELINK_DEV
        if (g_tq) { g_pc->EndQuery(g_tq, D3D12_QUERY_TYPE_TIMESTAMP, at * 2 + 1); g_pc->ResolveQueryData(g_tq, D3D12_QUERY_TYPE_TIMESTAMP, at * 2, 2, g_tb, at * 16); g_tAt[at] = (int64_t)g_traceN.load() + 1; }
#endif
        hr = g_pc->Close();
    }
    Drop(back);
    if (FAILED(hr)) return hr;
    ID3D12CommandList* l[] = { g_pc }; g_pq->ExecuteCommandLists(1, l);
    hr = g_pq->Signal(g_lf, g_paVal[at] = ++g_lv);
    if (FAILED(hr)) return hr;
#ifdef RELINK_DEV
    g_traceCall = Now();
#endif
    hr = g_sc->Present(sync ? 1 : 0, flags);
#ifdef RELINK_DEV
    FgTrace_Add(kind, g_sc);
#else
    (void)kind;
#endif
    if (SUCCEEDED(hr)) ++g_shown;
    return hr;
}

// How far apart the pictures belong: the time a frame takes. An average, in which a single slow frame counts only a little (after one
// of 28 ms at 59 fps the pictures came unevenly for ten frames, and later than needed), and which three in a row move at once.
// A slow frame's own two pictures keep its own time, since the scene moved on for that long, but at most twice the usual: after a stutter
// the rest would only be delay, for the frames after it too.
struct Pace {
    double avg = 0, sum = 0; int n = 0;
    double Of(double f)
    {
        f = f < 4 ? 4 : f > 60 ? 60 : f;
        if (!avg) return avg = f;
        const double d = f - avg, most = avg * 0.4;
        if (fabs(d) <= avg * 0.25) n = 0, sum = 0;
        else { if (n * d < 0) n = 0, sum = 0; n += d > 0 ? 1 : -1; sum += f; }
        if (n == 3 || n == -3) avg = sum / 3, n = 0, sum = 0;
        else avg += (d > most ? most : d < -most ? -most : d) * 0.15;
        return f > avg * 1.5 ? (f < avg * 2 || Latency_TestOld() ? f : avg * 2) : avg;
    }
};

std::atomic<double> g_readyAt{ 0 }; std::atomic<UINT64> g_readyVal{ 0 }; // the last frame the card was done with, and when

DWORD WINAPI Presenter(LPVOID)
{
    Overlay_PassThroughThread();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    double lastReal = 0; Pace pace;
    for (;;) {
        AcquireSRWLockExclusive(&g_jl);
        while (!g_count && !g_quit) SleepConditionVariableSRW(&g_jc, &g_jl, INFINITE, 0);
        if (!g_count) { ReleaseSRWLockExclusive(&g_jl); return 0; }
        const Job j = g_job[g_head]; g_head = (g_head + 1) % kJobs; --g_count;
        ReleaseSRWLockExclusive(&g_jl);
        HRESULT hr = g_result.load();
        if (SUCCEEDED(hr) && !WaitFence(g_qFence, j.ready, kFgPatience, &g_quit)) hr = DXGI_ERROR_DEVICE_HUNG;
        g_readyAt = Now(); g_readyVal = j.ready;
#ifdef RELINK_DEV
        g_traceJob = j.id; { Cam& c = g_cams[j.id % _countof(g_cams)]; if (c.job == j.id) c.ready = Now(); }
#endif
        if (SUCCEEDED(hr)) {
            const double step = pace.Of(j.frameMs);
            double due = 0;
            if (j.added) {
                const double ready = Now(), latest = ready + step / 4; // a frame that came early waits a little, for an even pace
                double t = lastReal + step / 2;
                if (t > ready + kSpare) t -= (t - ready - kSpare) * 0.15; // catch up a little each time: waiting is delay
                if (t > latest) t = latest;
                if (t > ready) WaitUntil(t);
                const double shown = Now();
#ifdef RELINK_DEV
                g_traceDue = t > ready ? t : ready;
#endif
                hr = Show(g_gen[j.slot], 1, j.sync, j.flags);
                if (SUCCEEDED(hr)) { ++g_added; due = shown + step / 2; WaitUntil(due); }
            }
#ifdef RELINK_DEV
            g_traceDue = due;
#endif
            if (SUCCEEDED(hr)) hr = Show(j.final, 2, j.sync, j.flags);
            lastReal = Now();
            if (due > 0) { AcquireSRWLockExclusive(&g_sl); g_late += lastReal - due; ++g_lateN; ReleaseSRWLockExclusive(&g_sl); }
            if (j.startMs > 0) { AcquireSRWLockExclusive(&g_sl); g_lag += lastReal - j.startMs; ++g_lagN; ReleaseSRWLockExclusive(&g_sl); }
        }
        if (FAILED(hr)) { HRESULT ok = S_OK; g_result.compare_exchange_strong(ok, hr); g_pf->Signal(j.id); }
        else if (FAILED(g_pq->Signal(g_pf, j.id))) g_pf->Signal(j.id);
    }
}
} // namespace

#ifdef RELINK_DEV
void FgShow_DumpNext(ID3D12Resource* readback) { g_dumpTo = readback; }

void FgTrace_Add(int kind, IDXGISwapChain* sc)
{
    Shown x{}; x.back = Now(); x.job = g_traceJob; x.due = g_traceDue; x.call = g_traceCall; x.kind = kind; x.mode = -1;
    DXGI_FRAME_STATISTICS st{}; if (SUCCEEDED(sc->GetFrameStatistics(&st))) { x.count = st.PresentCount; x.presentRefresh = st.PresentRefreshCount; x.syncRefresh = st.SyncRefreshCount; x.sync = st.SyncQPCTime.QuadPart; }
    sc->GetLastPresentCount(&x.last);
    IDXGISwapChainMedia* md = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChainMedia), (void**)&md))) { DXGI_FRAME_STATISTICS_MEDIA ms{}; if (SUCCEEDED(md->GetFrameStatisticsMedia(&ms))) x.mode = (int)ms.CompositionMode; md->Release(); }
    g_trace[g_traceN.load() % _countof(g_trace)] = x; ++g_traceN; g_traceDue = g_traceCall = 0;
}

void FgTrace_Write(const wchar_t* path)
{
    FILE* f = nullptr; if (_wfopen_s(&f, path, L"wb") || !f) return;
    LARGE_INTEGER q; QueryPerformanceFrequency(&q);
    fprintf(f, "present_ms,kind,composition,last_present,shown_present,present_refresh,sync_refresh,sync_ms,due_ms,call_ms,copy0_ms,copy1_ms,job\n");
    const uint64_t n = g_traceN.load(), cap = _countof(g_trace);
    for (uint64_t i = n > cap ? n - cap : 0; i < n; ++i) { const Shown& x = g_trace[i % cap];
        fprintf(f, "%.3f,%d,%d,%u,%u,%u,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%llu\n", x.back, x.kind, x.mode, x.last, x.count, x.presentRefresh, x.syncRefresh, (double)x.sync * 1000.0 / (double)q.QuadPart, x.due, x.call, x.gpu0, x.gpu1, (unsigned long long)x.job); }
    fclose(f);
    wchar_t p2[MAX_PATH]; wcscpy_s(p2, path); if (wchar_t* e = wcsrchr(p2, L'_')) wcscpy_s(e, MAX_PATH - (e - p2), L"_frames.csv");
    f = nullptr; if (_wfopen_s(&f, p2, L"wb") || !f) return;
    fprintf(f, "job,queued_ms,start_ms,frame_ms,ready_ms,added,known"); for (int i = 0; i < 16; ++i) fprintf(f, ",v%d", i); fprintf(f, ",old\n");
    for (UINT64 i = g_nextId > _countof(g_cams) ? g_nextId - _countof(g_cams) + 1 : 1; i <= g_nextId; ++i) { const Cam& c = g_cams[i % _countof(g_cams)]; if (c.job != i) continue;
        fprintf(f, "%llu,%.3f,%.3f,%.3f,%.3f,%d,%d", (unsigned long long)c.job, c.queued, c.startMs, c.frameMs, c.ready, c.added, c.known); for (float v : c.view) fprintf(f, ",%.9g", v); fprintf(f, ",%d\n", c.old); }
    fclose(f);
}
#endif

bool FgShow_Drain()
{
    if (!g_q || !g_drain) return true;
    g_q->Signal(g_drain, ++g_drainVal);
    return WaitFence(g_drain, g_drainVal, kFgPatience);
}

void FgShow_Camera(const FgFrame& f, bool reset, FgCamera* c)
{
    *c = {};
    for (int i = 0; i < 4; ++i) c->viewToClip[i][i] = c->clipToView[i][i] = c->clipToPrev[i][i] = c->prevToClip[i][i] = 1;
    c->up[1] = c->right[0] = c->fwd[2] = 1; c->zNear = 0.1f; c->zFar = 10000; c->fovV = 1; c->aspect = (float)g_w / (float)g_h;
    c->reversed = f.depthReversed == 1;
    double V[4][4], P[4][4], iV[4][4], iP[4][4], VP[4][4], iVP[4][4];
    if (f.view && f.proj) for (int r = 0; r < 4; ++r) for (int k = 0; k < 4; ++k) { V[r][k] = f.view[r * 4 + k]; P[r][k] = f.proj[r * 4 + k]; }
    if (!f.view || !f.proj || !Invert(V, iV) || !Invert(P, iP)) { g_havePrev = false; return; }
    c->known = true;
    Mul(V, P, VP); Mul(iP, iV, iVP);
    Put(P, c->viewToClip); Put(iP, c->clipToView);
    double toPrev[4][4], toCur[4][4];
    if (g_havePrev && !reset) { Mul(iVP, g_prevVp, toPrev); if (Invert(toPrev, toCur)) { Put(toPrev, c->clipToPrev); Put(toCur, c->prevToClip); } }
    memcpy(g_prevVp, VP, sizeof(VP)); g_havePrev = true;
    const double s = P[2][3] < 0 ? -1 : 1;           // the view direction along z
    for (int i = 0; i < 3; ++i) { c->right[i] = (float)iV[0][i]; c->up[i] = (float)iV[1][i]; c->fwd[i] = (float)(s * iV[2][i]); c->pos[i] = (float)iV[3][i]; }
    // depth = (A z + B) / (s z)
    const double A = P[2][2], B = P[3][2], z0 = fabs(A) > 1e-12 ? fabs(B / A) : 1e6, z1 = fabs(s - A) > 1e-12 ? fabs(B / (s - A)) : 1e6; // where depth is 0 / 1
    if (f.depthReversed < 0) c->reversed = z1 < z0;
    c->zNear = (float)(z0 < z1 ? z0 : z1); c->zFar = (float)(z0 < z1 ? z1 : z0);
    if (fabs(P[1][1]) > 1e-6 && fabs(P[0][0]) > 1e-6) { c->fovV = (float)(2 * atan(1 / fabs(P[1][1]))); c->aspect = (float)fabs(P[1][1] / P[0][0]); }
    static bool logged = false;
    if (!logged) { logged = true; Log("frame generation: camera near %.3g far %.3g, field of view %.1f degrees, depth %s", c->zNear, c->zFar, c->fovV * 57.29578, c->reversed ? "reversed" : "normal"); }
}

bool FgShow_Ready(ID3D12Device* dev, char* why, size_t n)
{
    g_dev = dev;
    if (!g_pq) {                                     // kept for the session
        D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT; qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        HRESULT hr = dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&g_pq);
        for (ID3D12Fence** x : { &g_pf, &g_lf, &g_drain }) if (SUCCEEDED(hr)) hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)x);
        for (auto& a : g_pa) if (SUCCEEDED(hr)) hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&a);
        if (SUCCEEDED(hr)) hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_pa[0], nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&g_pc);
        if (SUCCEEDED(hr)) hr = g_pc->Close();
        if (FAILED(hr)) { Drop(g_pc); for (auto& a : g_pa) Drop(a); Drop(g_drain); Drop(g_lf); Drop(g_pf); Drop(g_pq);
                          snprintf(why, n, "presenting queue (0x%08X)", (unsigned)hr); return false; }
    }
    MakeHud();                                       // goes on without it
    return true;
}

bool FgShow_Start(const FgMaker* m, ID3D12Device* dev, ID3D12CommandQueue* q, ID3D12Fence* qFence, FgCreateFn create, IDXGIFactory2* f, HWND w, const DXGI_SWAP_CHAIN_DESC1& d,
                  int slots, IDXGISwapChain3** sc, char* why, size_t n)
{
    if (!FgShow_Ready(dev, why, n)) return false;
    g_maker = m; g_q = q; g_qFence = qFence; g_slots = slots < kMaxSlots ? slots : kMaxSlots; g_result = S_OK; g_quit = false; g_head = g_count = 0; g_havePrev = false;
    IDXGISwapChain1* s1 = nullptr;
    HRESULT hr = create(f, g_pq, w, &d, nullptr, nullptr, &s1);
    if (SUCCEEDED(hr)) { hr = s1->QueryInterface(__uuidof(IDXGISwapChain3), (void**)sc); s1->Release(); }
    if (FAILED(hr)) { *sc = nullptr; snprintf(why, n, "Direct3D 12 swapchain (0x%08X)", (unsigned)hr); return false; }
    g_sc = *sc;
    if (!FgShow_Resize(d.Width, d.Height, d.Format)) { snprintf(why, n, "textures for the added pictures"); return false; }
    g_thread = CreateThread(nullptr, 0, Presenter, nullptr, 0, nullptr);
    if (!g_thread) { snprintf(why, n, "presenting thread (error %lu)", GetLastError()); return false; }
    return true;
}

bool FgShow_Resize(UINT w, UINT h, DXGI_FORMAT f)
{
    if (f != g_fmt || f == DXGI_FORMAT_R10G10B10A2_UNORM) {
        g_fmt = f; const HRESULT hr = g_sc->SetColorSpace1(f == DXGI_FORMAT_R10G10B10A2_UNORM ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        Log("frame generation: picture format %d (%s) -> 0x%08X", (int)f, f == DXGI_FORMAT_R10G10B10A2_UNORM ? "HDR10" : "normal", (unsigned)hr);
    }
    for (auto& g : g_gen) Drop(g);                // the generator itself: the next frame has another size, see make
    Drop(g_scene);
    const bool hud = MakeHud();
    g_w = w; g_h = h; g_havePrev = false;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = g_fmt; rd.SampleDesc.Count = 1; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    for (int i = 0; i <= g_slots; ++i) {
        ID3D12Resource** to = i < g_slots ? &g_gen[i] : &g_scene;
        if ((i < g_slots || hud) && FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void**)to))) return false;
    }
    return true;
}

bool FgShow_Prepare(FgFrame f, char* why, size_t n) { f.w = g_w; f.h = g_h; f.fmt = g_fmt; return g_maker->prepare(f, why, n) && FgShow_Drain(); }

bool FgShow_Evaluate(ID3D12GraphicsCommandList* cl, int slot, FgFrame f, bool* added, char* why, size_t n)
{
    *added = false;
    f.w = g_w; f.h = g_h; f.fmt = g_fmt;
#ifdef RELINK_DEV
    g_cam = {}; g_cam.known = f.view != nullptr; if (f.view) memcpy(g_cam.view, f.view, sizeof(g_cam.view));
#endif
    const bool split = f.hudless && g_scene;     // the scene alone, the HUD goes on top afterwards
    bool reset = f.reset || split != g_split;
    g_split = split;
    ID3D12Resource* in[] = { f.final, f.depth, f.motion, f.hudless, f.solid }; ID3D12Resource* out = split ? g_scene : g_gen[slot];
    for (auto r : in) if (r) Transition(cl, r, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cl, out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!g_maker->make(cl, f, split ? f.hudless : f.final, out, &reset, why, n)) return false; // the caller throws the list away
    if (split) {
        Transition(cl, g_scene, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(cl, g_gen[slot], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        DrawHud(cl, slot, f.hudless, f.final, f.solid);
        Transition(cl, g_scene, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
    Transition(cl, g_gen[slot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
#ifdef RELINK_DEV
    if (g_dumpTo) {
        const D3D12_RESOURCE_DESC d = g_gen[slot]->GetDesc(); D3D12_TEXTURE_COPY_LOCATION to{}, from{};
        to.pResource = g_dumpTo; to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; g_dev->GetCopyableFootprints(&d, 0, 1, 0, &to.PlacedFootprint, nullptr, nullptr, nullptr);
        from.pResource = g_gen[slot]; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        Transition(cl, g_gen[slot], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        Transition(cl, g_gen[slot], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        g_dumpTo = nullptr;
    }
#endif
    for (auto r : in) if (r) Transition(cl, r, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    *added = !reset;                             // the first one after a break has nothing before it
    return true;
}

void FgShow_Queue(int slot, ID3D12Resource* final, UINT64 ready, bool added, UINT sync, UINT flags, double frameMs, double startMs)
{
    AcquireSRWLockExclusive(&g_jl);
    g_slotId[slot] = ++g_nextId;                 // never more jobs than slots: the caller waits for a slot before it fills it
    g_job[(g_head + g_count) % kJobs] = { slot, final, ready, g_nextId, added, sync, flags, frameMs, startMs }; ++g_count;
#ifdef RELINK_DEV
    g_cam.job = g_nextId; g_cam.queued = Now(); g_cam.startMs = startMs; g_cam.frameMs = frameMs; g_cam.added = added; g_cam.old = Latency_TestOld(); g_cams[g_nextId % _countof(g_cams)] = g_cam; g_cam = {};
#endif
    ReleaseSRWLockExclusive(&g_jl);
    WakeConditionVariable(&g_jc);
}

bool FgShow_WaitSlot(int slot, DWORD ms) { return WaitFence(g_pf, g_slotId[slot], ms); }
bool FgShow_WaitIdle(DWORD ms)
{
    if (!WaitFence(g_pf, g_nextId, ms)) return false;
    if (g_pq && g_lf) { AcquireSRWLockExclusive(&g_jl); const UINT64 v = ++g_lv; g_pq->Signal(g_lf, v); ReleaseSRWLockExclusive(&g_jl); return WaitFence(g_lf, v, ms); } // no job is left, so the thread touches nothing
    return true;
}
HRESULT FgShow_Result() { return g_result.load(); }
double FgShow_ReadyAt(UINT64 ready) { return g_readyVal.load() == ready ? g_readyAt.load() : 0; }
void FgShow_Stats(FgShowStats* s)
{
    s->shown = g_shown.exchange(0); s->added = g_added.exchange(0);
    AcquireSRWLockExclusive(&g_sl); s->lagMs = g_lag; s->lagN = g_lagN; s->lateMs = g_late; s->lateN = g_lateN; g_lag = g_late = 0; g_lagN = g_lateN = 0; ReleaseSRWLockExclusive(&g_sl);
}

void FgShow_Stop()
{
    if (g_thread) {
        AcquireSRWLockExclusive(&g_jl); g_quit = true; ReleaseSRWLockExclusive(&g_jl); WakeAllConditionVariable(&g_jc);
        if (WaitForSingleObject(g_thread, 8000) != WAIT_OBJECT_0) Log("frame generation: the presenting thread did not end within 8 s");
        CloseHandle(g_thread); g_thread = nullptr;
        FgShow_WaitIdle(3000);
    }
    if (g_maker) g_maker->release(true);
    for (auto& g : g_gen) Drop(g);
    Drop(g_scene);
    g_sc = nullptr;
}

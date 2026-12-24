// Developer build only: see steptrace.h. Written to find where the long frame after a render-size change comes from.
#include "steptrace.h"
#include "gpuprof.h"
#include <intrin.h>
#ifdef RELINK_DEV
#include "overlay.h"
#include "rtkeep.h"
#include <d3d11_4.h>
#include <atomic>
#include <cstdio>

namespace {
std::atomic<long long> g_sum[kStBuckets], g_max[kStBuckets]; std::atomic<int> g_cnt[kStBuckets];
std::atomic<int> g_newN{ 0 }, g_delN{ 0 }; std::atomic<long long> g_newB{ 0 }, g_delB{ 0 };
std::atomic<unsigned> g_newThread{ 0 }, g_delThread{ 0 };
LARGE_INTEGER g_f{}, g_lastFrame{};
struct Rec { float ms, sum[kStBuckets], mx[kStBuckets]; int cnt[kStBuckets]; int newN, delN; float newMB, delMB; unsigned newT, delT; };
constexpr int kLen = 48, kPre = 3;             // frames before the mark that are kept, and the total logged
StepFrame g_lastRec{}; Rec g_rec[kLen]; int g_have = 0; bool g_on = false; char g_what[64] = "";
std::atomic<bool> g_marked{ false }; char g_pend[64] = "";

// Sampler: while the frames after a change are recorded, notes every 0.5 ms where the Present thread and the thread
// that runs ExecuteCommandList are (instruction pointer and raw stack). Nothing is allocated or logged while a thread
// is suspended. The stack is not unwound: every value in it that points into code is printed, so entries can be stale.
constexpr int kSmMax = 6000, kStk = 512;
struct Sample { long long t; int who; uint64_t rip; uint64_t stk[kStk]; int n; };
Sample* g_sm = nullptr; std::atomic<int> g_smN{ 0 }; std::atomic<bool> g_smOn{ false };
std::atomic<DWORD> g_tidPresent{ 0 }, g_tidExec{ 0 };
long long g_recT[64];                          // QPC at each recorded frame's end

struct InBuf { std::atomic<DWORD> tid{ 0 }; std::atomic<long long> t0{ 0 }; } g_inBuf[16];
void TakeSample(HANDLE th, int who)
{
    const int i = g_smN.load(); if (i >= kSmMax) return;
    Sample& o = g_sm[i]; o.n = 0; o.who = who;
    CONTEXT c{}; c.ContextFlags = CONTEXT_CONTROL;
    if (SuspendThread(th) == (DWORD)-1) return;
    const bool ok = GetThreadContext(th, &c) != 0;
    if (ok) { SIZE_T got = 0; o.rip = c.Rip; ReadProcessMemory(GetCurrentProcess(), (void*)c.Rsp, o.stk, sizeof(o.stk), &got); o.n = (int)(got / 8); }
    ResumeThread(th);
    if (!ok) return;
    LARGE_INTEGER t; QueryPerformanceCounter(&t); o.t = t.QuadPart; g_smN = i + 1;
}
DWORD WINAPI SamplerThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HANDLE h[2]{}; DWORD id[2]{};
    for (;;) {
        if (!g_smOn.load()) { Sleep(1); continue; }
        const DWORD want[2] = { g_tidPresent.load(), g_tidExec.load() };
        for (int i = 0; i < 2; ++i) if (want[i] != id[i]) { if (h[i]) CloseHandle(h[i]); id[i] = want[i]; h[i] = id[i] ? OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, id[i]) : nullptr; }
        if (h[0]) TakeSample(h[0], 0);
        if (h[1] && id[1] != id[0]) TakeSample(h[1], 1);
        LARGE_INTEGER n; QueryPerformanceCounter(&n);
        for (auto& e : g_inBuf) {              // threads that have been inside CreateBuffer for more than 1 ms
            const DWORD t = e.tid.load(); if (!t || (n.QuadPart - e.t0.load()) * 1000 < g_f.QuadPart) continue;
            if (HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, t)) { TakeSample(th, (int)t); CloseHandle(th); }
        }
        LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
        do { SwitchToThread(); QueryPerformanceCounter(&b); } while ((b.QuadPart - a.QuadPart) * 2000 < g_f.QuadPart);
    }
}
bool CodeName(uint64_t p, char* out, size_t n)
{
    MEMORY_BASIC_INFORMATION mi{};
    if (p < 0x10000 || !VirtualQuery((void*)p, &mi, sizeof(mi)) || mi.State != MEM_COMMIT || !(mi.Protect & 0xF0)) return false;
    if (mi.Type != MEM_IMAGE) return false;
    char full[MAX_PATH] = "?"; GetModuleFileNameA((HMODULE)mi.AllocationBase, full, MAX_PATH);
    const char* b = strrchr(full, '\\'); b = b ? b + 1 : full;
    snprintf(out, n, "%.24s+0x%llx", b, (unsigned long long)(p - (uint64_t)mi.AllocationBase));
    return true;
}
// The distinct places seen between two frame ends, most frequent first.
void LogSamples(long long t0, long long t1)
{
    struct Agg { char key[700]; int n; }; static Agg ag[64]; int na = 0, total = 0, lost = 0;
    const int cnt = g_smN.load();
    for (int i = 0; i < cnt; ++i) {
        const Sample& q = g_sm[i];
        if (q.t < t0 || q.t > t1) continue;
        ++total;
        char k[700], nm[80]; int len = q.who > 1 ? snprintf(k, sizeof(k), "in a create call t%d | ", q.who) : snprintf(k, sizeof(k), "%s | ", q.who ? "exec" : "present");
        len += snprintf(k + len, sizeof(k) - len, "%s <-", CodeName(q.rip, nm, sizeof(nm)) ? nm : "?");
        int shown = 0;
        for (int j = 0; j < q.n && shown < 12 && len < 620; ++j) if (CodeName(q.stk[j], nm, sizeof(nm))) { len += snprintf(k + len, sizeof(k) - len, " %s", nm); ++shown; }
        int a = 0; while (a < na && strcmp(ag[a].key, k)) ++a;
        if (a == na) { if (na == 64) { ++lost; continue; } strcpy_s(ag[na].key, k); ag[na++].n = 0; }
        ++ag[a].n;
    }
    Log("  ST samples in the longest frame: %d (every ~0.5 ms), %d places%s", total, na, lost ? " (some not listed)" : "");
    for (int r = 0; r < 10; ++r) {
        int b = -1; for (int a = 0; a < na; ++a) if (ag[a].n && (b < 0 || ag[a].n > ag[b].n)) b = a;
        if (b < 0) break;
        Log("  ST   %3dx %s", ag[b].n, ag[b].key); ag[b].n = 0;
    }
}
// Who creates / destroys the render targets: the first few call stacks of each traced change.
std::atomic<int> g_stkLogs{ 0 }, g_texLogs{ 0 };
void LogStack(const char* what)
{
    if (!g_smOn.load() || g_stkLogs++ >= 4) return;
    void* f[24]; const int n = RtlCaptureStackBackTrace(2, 24, f, nullptr); char ln[900]; int len = 0;
    for (int i = 0; i < n && len < 800; ++i) { char nm[80]; if (CodeName((uint64_t)f[i], nm, sizeof(nm))) len += snprintf(ln + len, sizeof(ln) - len, " %s", nm); }
    Log("  ST %s, thread %lu:%s", what, GetCurrentThreadId(), ln);
}

struct SlowBuf { long long t0, t1; DWORD tid; UINT bytes, bind, usage, misc; }; SlowBuf g_slow[64]; std::atomic<int> g_nSlow{ 0 };

// Attached to a texture as private data: released (once) when the texture is really destroyed.
struct Sentinel : IUnknown {
    LONG refs = 1; long long bytes;
    explicit Sentinel(long long b) : bytes(b) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** o) override { if (id == __uuidof(IUnknown)) { *o = this; AddRef(); return S_OK; } *o = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const LONG n = InterlockedDecrement(&refs);
        if (!n) { ++g_delN; g_delB += bytes; g_delThread = GetCurrentThreadId(); LogStack("texture destroyed"); delete this; }
        return n;
    }
};
const GUID kSentinelId = { 0x7a1c55e1, 0x3f0b, 0x4c1e, { 0x9d, 0x22, 0x51, 0x0e, 0x77, 0x6b, 0x90, 0x13 } };

using TexFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
using BufFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
using ViewFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const void*, void**);
TexFn g_oTex; BufFn g_oBuf; ViewFn g_oView[7];

// Marks this thread as "inside a create call" for the sampler while the trace runs.
struct InCall {
    int slot = -1;
    InCall() { if (!g_smOn.load()) return; LARGE_INTEGER a; QueryPerformanceCounter(&a); const DWORD me = GetCurrentThreadId();
               for (int i = 0; i < 16; ++i) { DWORD z = 0; if (g_inBuf[i].tid.compare_exchange_strong(z, me)) { g_inBuf[i].t0 = a.QuadPart; slot = i; break; } } }
    ~InCall() { if (slot >= 0) g_inBuf[slot].tid = 0; }
};
// Every texture the device makes (CreateTexture2D and the game's CreateTexture2D1).
void NoteTexture(const char* call, const D3D11_TEXTURE2D_DESC& td, HRESULT hr, ID3D11Texture2D* t, double ms)
{
    if (g_smOn.load() && td.Width >= 256 && g_texLogs++ < 80)
        Log("  ST %s %ux%u fmt %d mips %u array %u bind 0x%X usage %d misc 0x%X -> 0x%08X in %.2f ms (thread %lu)", call, td.Width, td.Height, (int)td.Format, td.MipLevels, td.ArraySize,
            td.BindFlags, (int)td.Usage, td.MiscFlags, hr, ms, GetCurrentThreadId());
    if (FAILED(hr) || !t) return;
    const long long b = TextureBytes(td);
    if (b < 1000000) return;
    // only textures made for a size (render target / depth / UAV): streamed game textures are left alone
    if (!(td.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS))) return;
    ++g_newN; g_newB += b; g_newThread = GetCurrentThreadId(); LogStack("texture created");
    Sentinel* s = new Sentinel(b); t->SetPrivateDataInterface(kSentinelId, s); s->Release();
}
double MsSince(const LARGE_INTEGER& a) { LARGE_INTEGER b; QueryPerformanceCounter(&b); return g_f.QuadPart ? (b.QuadPart - a.QuadPart) * 1000.0 / g_f.QuadPart : 0; }
HRESULT STDMETHODCALLTYPE H_Tex(ID3D11Device* d, const D3D11_TEXTURE2D_DESC* td, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out)
{
    LARGE_INTEGER a; QueryPerformanceCounter(&a);
    HRESULT hr; { STEP_TIME(kStCreateTex); InCall ic; hr = g_oTex(d, td, init, out); }
    if (td) NoteTexture("CreateTexture2D", *td, hr, out ? *out : nullptr, MsSince(a));
    return hr;
}
using Tex1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC1*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D1**);
Tex1Fn g_oTex1;
HRESULT STDMETHODCALLTYPE H_Tex1(ID3D11Device* d, const D3D11_TEXTURE2D_DESC1* td, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D1** out)
{
    LARGE_INTEGER a; QueryPerformanceCounter(&a);
    HRESULT hr; { STEP_TIME(kStCreateTex); InCall ic; hr = g_oTex1(d, td, init, out); }
    if (td) { D3D11_TEXTURE2D_DESC o{}; memcpy(&o, td, sizeof(o)); NoteTexture("CreateTexture2D1", o, hr, out ? *out : nullptr, MsSince(a)); }
    return hr;
}
HRESULT STDMETHODCALLTYPE H_Buf(ID3D11Device* d, const D3D11_BUFFER_DESC* bd, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out)
{
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    const DWORD me = GetCurrentThreadId(); HRESULT hr; { InCall ic; hr = g_oBuf(d, bd, init, out); }
    QueryPerformanceCounter(&b); StepTrace_Add(kStCreateBuf, b.QuadPart - a.QuadPart);
    GpuProf_Buffer(bd, init != nullptr, b.QuadPart - a.QuadPart, _ReturnAddress());
    if (g_smOn.load() && (b.QuadPart - a.QuadPart) * 500 > g_f.QuadPart) { const int i = g_nSlow++; if (i < 64) g_slow[i] = { a.QuadPart, b.QuadPart, me, bd->ByteWidth, bd->BindFlags, (UINT)bd->Usage, bd->MiscFlags }; }
    return hr;
}
template <int I> HRESULT STDMETHODCALLTYPE H_View(ID3D11Device* d, ID3D11Resource* r, const void* desc, void** out)
{
    STEP_TIME(kStCreateView); InCall ic; return g_oView[I](d, r, desc, out);
}
using ShFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, void**);
ShFn g_oSh[4];                                 // vertex, geometry, pixel, compute
template <int I> HRESULT STDMETHODCALLTYPE H_Shader(ID3D11Device* d, const void* code, SIZE_T n, ID3D11ClassLinkage* l, void** out)
{
    STEP_TIME(kStCreateShader); return g_oSh[I](d, code, n, l, out);
}
void Patch(void** vt, int slot, void* fn, void** orig)
{
    if (*orig || vt[slot] == fn) return; // once per slot: rtkeep.cpp may have hooked it after us (a second time would loop)
    DWORD old; *orig = vt[slot];
    if (VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) { InterlockedExchangePointer(&vt[slot], fn); VirtualProtect(&vt[slot], sizeof(void*), old, &old); }
}
} // namespace

void StepTrace_HookDevice(ID3D11Device* dev)
{
    void** vt = *(void***)dev;
    Patch(vt, 3, (void*)&H_Buf, (void**)&g_oBuf); Patch(vt, 5, (void*)&H_Tex, (void**)&g_oTex);
    Patch(vt, 7, (void*)&H_View<0>, (void**)&g_oView[0]); Patch(vt, 8, (void*)&H_View<1>, (void**)&g_oView[1]);
    Patch(vt, 9, (void*)&H_View<2>, (void**)&g_oView[2]); Patch(vt, 10, (void*)&H_View<3>, (void**)&g_oView[3]);
    Patch(vt, 12, (void*)&H_Shader<0>, (void**)&g_oSh[0]); Patch(vt, 13, (void*)&H_Shader<1>, (void**)&g_oSh[1]);
    Patch(vt, 15, (void*)&H_Shader<2>, (void**)&g_oSh[2]); Patch(vt, 18, (void*)&H_Shader<3>, (void**)&g_oSh[3]);
    ID3D11Device3* d3 = nullptr;               // the newer calls sit further down the same table; only when the device has them
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11Device3), (void**)&d3)) && d3) {
        void** v3 = *(void***)d3;
        Patch(v3, 54, (void*)&H_Tex1, (void**)&g_oTex1); Patch(v3, 57, (void*)&H_View<4>, (void**)&g_oView[4]);
        Patch(v3, 58, (void*)&H_View<5>, (void**)&g_oView[5]); Patch(v3, 59, (void*)&H_View<6>, (void**)&g_oView[6]);
        d3->Release();
    }
    Log("step trace: device create calls hooked (developer build)");
}

void StepTrace_Add(int b, long long t)
{
    if (b == kStExec) g_tidExec = GetCurrentThreadId();
    g_sum[b] += t; ++g_cnt[b];
    long long m = g_max[b].load(std::memory_order_relaxed);
    while (t > m && !g_max[b].compare_exchange_weak(m, t)) {}
}

void StepTrace_Last(StepFrame* f) { *f = g_lastRec; }

void StepTrace_Mark(const char* what) {
    // RELINK_TEST_STEPTRACE=0: no trace of size changes. Writing it down stops the game for 0.1 to 0.2 s about a second after each one.
    static const bool off = [] { wchar_t ev[4]; return DevEnv(L"RELINK_TEST_STEPTRACE", ev, 4) && ev[0] == L'0'; }(); if (off) return;
    strncpy_s(g_pend, what, _TRUNCATE); g_smN = 0; g_stkLogs = 0; g_texLogs = 0; g_nSlow = 0;
    g_smOn = g_sm != nullptr; g_marked = true; }

void StepTrace_Frame()
{
    if (!g_f.QuadPart) QueryPerformanceFrequency(&g_f);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!g_sm) { g_sm = (Sample*)VirtualAlloc(nullptr, sizeof(Sample) * kSmMax, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); if (HANDLE t = CreateThread(nullptr, 0, SamplerThread, nullptr, 0, nullptr)) CloseHandle(t); }
    g_tidPresent = GetCurrentThreadId();
    {   // test switch: a made-up change every 60 presents (the fake game has no engine render size to change)
        static int on = -1, fr = 0; wchar_t ev[4]; if (on < 0) on = DevEnv(L"RELINK_TEST_STEPTRACE", ev, 4) && ev[0] != L'0' ? 1 : 0;
        if (on && ++fr % 60 == 0 && fr <= 180) StepTrace_Mark("test");
    }
    Rec r{};
    r.ms = g_lastFrame.QuadPart ? (float)((now.QuadPart - g_lastFrame.QuadPart) * 1000.0 / g_f.QuadPart) : 0; g_lastFrame = now;
    for (int b = 0; b < kStBuckets; ++b) {
        r.sum[b] = (float)(g_sum[b].exchange(0) * 1000.0 / g_f.QuadPart); r.mx[b] = (float)(g_max[b].exchange(0) * 1000.0 / g_f.QuadPart); r.cnt[b] = g_cnt[b].exchange(0);
    }
    r.newN = g_newN.exchange(0); r.delN = g_delN.exchange(0); r.newMB = g_newB.exchange(0) / 1048576.0f; r.delMB = g_delB.exchange(0) / 1048576.0f;
    r.newT = g_newThread; r.delT = g_delThread;
    g_lastRec.ms = r.ms; memcpy(g_lastRec.sum, r.sum, sizeof(r.sum)); memcpy(g_lastRec.mx, r.mx, sizeof(r.mx)); memcpy(g_lastRec.cnt, r.cnt, sizeof(r.cnt));
    if (!g_on) {
        if (g_have == kPre) { memmove(&g_rec[0], &g_rec[1], sizeof(Rec) * (kPre - 1)); memmove(&g_recT[0], &g_recT[1], sizeof(g_recT[0]) * (kPre - 1)); --g_have; }
        g_recT[g_have] = now.QuadPart; g_rec[g_have++] = r;
        if (g_marked.exchange(false)) { g_on = true; strcpy_s(g_what, g_pend); }
        return;
    }
    g_recT[g_have] = now.QuadPart; g_rec[g_have++] = r;
    if (g_have < kLen) return;
    g_smOn = false;
    float worst = 0; int wi = 0; for (int i = kPre; i < g_have; ++i) if (g_rec[i].ms > worst) { worst = g_rec[i].ms; wi = i; }
    Log("step trace %s: longest frame %.1f ms, %d frames after the change", g_what, worst, wi - kPre + 1);
    char ln[512];
    for (int i = 0; i < g_have; ++i) {
        const Rec& q = g_rec[i];
        // quiet frames are left out; the frames around the longest one are always shown
        if (i >= kPre && q.ms < 11 && !q.newN && !q.delN && abs(i - wi) > 1) continue;
        snprintf(ln, sizeof(ln), "  ST %+3d: %5.1f ms | present %.1f exec %.1f (max %.1f) upscaler %.1f map %.1f (max %.1f) finish %.1f | tex %d in %.1f ms, views %.1f, buf %.1f | RT new %d %.0f MB (t%u) destroyed %d %.0f MB (t%u)",
                 i - kPre + 1, q.ms, q.sum[kStPresent], q.sum[kStExec], q.mx[kStExec], q.sum[kStUpscaler], q.sum[kStMap], q.mx[kStMap], q.sum[kStFinish], q.cnt[kStCreateTex], q.sum[kStCreateTex],
                 q.sum[kStCreateView], q.sum[kStCreateBuf], q.newN, q.newMB, q.newT, q.delN, q.delMB, q.delT);
        Log("%s", ln);
    }
    for (int i = 0, n = g_nSlow.load() < 64 ? g_nSlow.load() : 64; i < n; ++i) {
        const SlowBuf& q = g_slow[i]; int fr = 0; while (fr < g_have && g_recT[fr] < q.t0) ++fr;
        Log("  ST slow CreateBuffer: frame %+d, start %.1f ms into it, %.1f ms, thread %lu, %u bytes, bind 0x%X, usage %u, misc 0x%X", fr - kPre + 1, fr ? (q.t0 - g_recT[fr - 1]) * 1000.0 / g_f.QuadPart : 0.0,
            (q.t1 - q.t0) * 1000.0 / g_f.QuadPart, q.tid, q.bytes, q.bind, q.usage, q.misc);
    }
    if (worst > 14) LogSamples(g_recT[wi - 1], g_recT[wi]);
    g_have = 0; g_on = false;
}

// ---------------------------------------------------------------- the order of things in a frame
namespace {
struct Ev { long long t; DWORD tid; const char* what; };
Ev g_ev[60000]; std::atomic<int> g_nEv{ 0 }; std::atomic<bool> g_evOn{ false }; HANDLE g_latency = nullptr;
DWORD WINAPI H_Wait1(HANDLE h, DWORD ms); DWORD WINAPI H_Wait2(HANDLE h, DWORD ms, BOOL a); DWORD WINAPI H_WaitN(DWORD n, const HANDLE* h, BOOL all, DWORD ms, BOOL a);
IatHook g_wait[] = { { "kernel32.dll", "WaitForSingleObject", (void*)&H_Wait1 }, { "kernel32.dll", "WaitForSingleObjectEx", (void*)&H_Wait2 }, { "kernel32.dll", "WaitForMultipleObjectsEx", (void*)&H_WaitN } };
bool IsLatency(HANDLE h)
{
    static const auto same = (BOOL(WINAPI*)(HANDLE, HANDLE))GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles");
    return g_evOn && g_latency && same && same(h, g_latency);
}
DWORD WINAPI H_Wait1(HANDLE h, DWORD ms) { const bool l = IsLatency(h); if (l) StepTrace_Event("latency wait >"); const DWORD r = ((decltype(&WaitForSingleObject))g_wait[0].orig)(h, ms); if (l) StepTrace_Event(r == WAIT_OBJECT_0 ? "latency wait <" : "latency wait < (timeout)"); return r; }
DWORD WINAPI H_Wait2(HANDLE h, DWORD ms, BOOL a) { const bool l = IsLatency(h); if (l) StepTrace_Event("latency wait >"); const DWORD r = ((decltype(&WaitForSingleObjectEx))g_wait[1].orig)(h, ms, a); if (l) StepTrace_Event(r == WAIT_OBJECT_0 ? "latency wait <" : "latency wait < (timeout)"); return r; }
DWORD WINAPI H_WaitN(DWORD n, const HANDLE* h, BOOL all, DWORD ms, BOOL a) { bool l = false; for (DWORD i = 0; i < n && g_evOn; ++i) l |= IsLatency(h[i]); if (l) StepTrace_Event("latency wait >"); const DWORD r = ((decltype(&WaitForMultipleObjectsEx))g_wait[2].orig)(n, h, all, ms, a); if (l) StepTrace_Event("latency wait <"); return r; }
}
void StepTrace_WaitHooks(IDXGISwapChain* sc)
{
    static const int at = [] { wchar_t v[16]; return DevEnv(L"RELINK_TEST_EVENTS", v, 16) ? _wtoi(v) : 0; }(); static int n = 0;
    if (!at) return;
    if (++n == at) {
        for (IatHook& h : g_wait) PatchExeIat(h);
        IDXGISwapChain2* s2 = nullptr; if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&s2))) { g_latency = s2->GetFrameLatencyWaitableObject(); s2->Release(); }
        DXGI_SWAP_CHAIN_DESC d{}; sc->GetDesc(&d);
        Log("frame events: recording 40 frames; Present on thread %lu, the window's thread %lu, latency object %p", GetCurrentThreadId(), GetWindowThreadProcessId(d.OutputWindow, nullptr), g_latency);
        g_evOn = true;
    }
    if (n == at + 40) {
        g_evOn = false;
        wchar_t p[MAX_PATH]; GetModuleFileNameW(nullptr, p, MAX_PATH); if (wchar_t* s = wcsrchr(p, L'\\')) *s = 0;
        wcscat_s(p, L"\\relink_dumps"); CreateDirectoryW(p, nullptr); wcscat_s(p, L"\\frame_events.csv");
        FILE* f = nullptr; LARGE_INTEGER q; QueryPerformanceFrequency(&q); const int c = g_nEv < (int)_countof(g_ev) ? g_nEv.load() : (int)_countof(g_ev);
        if (_wfopen_s(&f, p, L"w") == 0 && f) { fprintf(f, "ms,thread,what\n"); for (int i = 0; i < c; ++i) fprintf(f, "%.3f,%lu,%s\n", (g_ev[i].t - g_ev[0].t) * 1000.0 / q.QuadPart, g_ev[i].tid, g_ev[i].what); fclose(f); }
        Log("frame events: %d recorded", c);
    }
}
void StepTrace_Event(const char* what)
{
    if (!g_evOn.load(std::memory_order_relaxed)) return;
    static thread_local const char* last = nullptr; static thread_local int same = 0; // the same thing again and again: its first ones
    if (last == what) { if (++same > 2) return; } else { last = what; same = 0; }
    const int i = g_nEv++; if (i >= (int)_countof(g_ev)) return;
    LARGE_INTEGER t; QueryPerformanceCounter(&t); g_ev[i] = { t.QuadPart, GetCurrentThreadId(), what };
}
#endif

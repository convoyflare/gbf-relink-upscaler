// Developer build only: which step of the game's frame costs how much GPU time.
//
// The game builds each frame from a list of named steps ("DropShadowPass", "DofPass-draw", ...). A step object holds a
// 32-bit id (XXH32 of the name, start value 0x133ECF3; 0x24aae0) at [[step+0x20]+8], and the step list runs it through
// slot 2 of its class table (0x620d768 -> 0x7d3560). That one pointer is swapped, so the thread that records a step's
// draws knows which step it is in.
//
// While recording, a timestamp goes in front of the first draw / dispatch of every new segment (= step, render target
// or compute shader changed), and one at the end of every command list. Lists are put in the order they execute, so the
// time from one timestamp to the next is that segment's GPU time; the time between lists is kept apart as "gap" (the
// GPU waiting for commands, work done directly on the immediate context by others, and the menu). Clears and copies
// made before the first draw of a segment count for the segment before it. Read back a few frames late, never waiting.
//
// Start: Shift+F11, or a file relink_prof.go in the game folder (optional content: seconds, default 60). Writes
// relink_prof_steps.csv (sums per segment kind), relink_prof_frames.csv (one line per frame), relink_prof_perframe.csv
// (GPU time per step and frame) and relink_prof_threads.csv (CPU time per thread). tools/prof_report.py turns the ids
// into names, read from the user's own game exe.
//
// Switch-off test: timestamps can't tell work from waiting inside a list, so what a step really costs is measured by
// leaving its draws out (a lower bound: indirect draws, clears and copies are not hooked and still run). relink_prof.go then holds "<seconds> <label>=<id>,<id> <label>=<id> ..." (hex ids): blocks of
// 60 normal frames alternate with 60 frames without one group, going through the groups in turn (column "skip" in
// relink_prof_frames.csv). Only means something while the GPU limits the frame rate. The picture blinks during it.
//
// Comparison of the game's own cheaper lighting (lighting.cpp), same blocks: a group can hold @area, @ambient, @sun1 or
// @sun2 instead of ids, then its 60 frames run with that version instead of leaving something out. "240 light", or
// Ctrl+Shift+4, compares each of them and area + ambient + sun1 together ("all").
#include "gpuprof.h"
#ifdef RELINK_DEV
#include "overlay.h"
#include "lighting.h"
#include "steptrace.h"
#include <tlhelp32.h>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <deque>
#include <map>
#include <unordered_map>
#include <string>
#include <vector>

namespace {
constexpr uint32_t kGap = 1, kUpscaler = 2, kMenu = 3, kUnseen = 4;    // ids of our own segments (0 = a draw outside any step)
constexpr int kCtx = 256;                      // hook.cpp's kMaxCtx
constexpr size_t kMaxPending = 10;

struct Key {
    uint32_t id; uint32_t cs; uint16_t w, h; uint16_t fmt; uint8_t compute, depthOnly;
    bool operator<(const Key& o) const { return memcmp(this, &o, sizeof(*this)) < 0; }
};
static_assert(sizeof(Key) == 16, "no padding: Key is compared as bytes");
struct Seg { Key k; void* cs; ID3D11Query* q; UINT draws; unsigned long long verts; };
struct Cx { std::vector<Seg> v; uint32_t gen = 0; bool target = true, closing = false; }; // closing: between the list's end mark and its FinishCommandList
struct List { ID3D11CommandList* l; std::vector<Seg> v; };
struct FrameRow { double t; float ms, present, exec, execMax, map, finish, tex, view, buf, shader; int nTex, nBuf, nShader, rw, rh; float busy, gap; int segs, noList, skip; };
struct Pending { std::vector<Seg> v; ID3D11Query* dj0; ID3D11Query* dj1; ID3D11Query* end; int row; };
struct Sum { double ms = 0; float maxMs = 0; unsigned long long draws = 0, verts = 0; int frames = 0, segs = 0; int lastRow = -1; float rowMs = 0; };

std::atomic<bool> g_rec{ false };              // hooks record
std::atomic<uint32_t> g_gen{ 1 };              // bumped at start / stop: per-context leftovers are dropped
struct Group { char name[32]; uint32_t ids[16]; int n; uint32_t light; }; // light: LightBits to switch on
Group g_groups[24]; int g_nGroups = 0;        // set by the monitor thread before g_want, unchanged while recording
bool g_anyLight = false;                       // a group switches lighting: the user's own switches rest during the run
std::atomic<int> g_skip{ 0 };                  // 0 = draw everything, else g_groups[g_skip - 1] is left out
std::atomic<int> g_want{ 0 };                  // seconds requested by the monitor thread
std::atomic<bool> g_busy{ false };             // from the request until the files are written: no other request, g_groups stays
Cx g_cx[kCtx];                                 // each used only by the thread that uses the context
CRITICAL_SECTION g_lock; bool g_lockInit = false;
std::vector<List> g_lists;                     // under g_lock
std::vector<ID3D11Query*> g_free, g_freeDj;    // under g_lock
std::vector<ID3D11Query*> g_drop;              // under g_lock: queries of lists that never ran
int g_nQueries = 0;
ID3D11Device* g_dev = nullptr;
// Used by the thread that executes lists and the one that presents; the game never does both at once, so no lock.
std::vector<Seg> g_frame; ID3D11Query* g_frameDj = nullptr;
std::deque<Pending> g_pend;
std::vector<FrameRow> g_rows;
struct StepMs { int row; uint32_t id; float ms; }; std::vector<StepMs> g_stepMs;
struct TimeRow { int row; float at, ms; Key k; UINT draws; unsigned long long verts; }; std::vector<TimeRow> g_timeline; // every 300th frame in full, in execution order
std::map<Key, Sum> g_sums;
std::map<uint32_t, uint32_t> g_csIds;          // short numbers for compute shaders (pointer hash -> number)
UINT g_uavSlots = D3D11_PS_CS_UAV_REGISTER_COUNT;
double g_endAt = 0, g_t0 = 0; bool g_running = false; int g_disjoint = 0, g_backwards = 0, g_noRoom = 0, g_noList = 0, g_noListAtFrame = 0; std::atomic<int> g_noQuery{ 0 };
LARGE_INTEGER g_f{};
wchar_t g_dirW[MAX_PATH] = L"";

thread_local uint32_t t_step = 0;
// CPU time spent recording each step (all threads), keyed by id: open addressing, never cleared during a run
struct Cpu { std::atomic<uint32_t> id{ 0 }; std::atomic<long long> ticks{ 0 }, calls{ 0 }; } g_cpu[512];

double Now() { LARGE_INTEGER n; QueryPerformanceCounter(&n); return (double)n.QuadPart / g_f.QuadPart; }

using StepFn = uint64_t(*)(void*, void*, void*, void*, void*);
StepFn g_oStep = nullptr;
uint64_t H_Step(void* self, void* a, void* b, void* c, void* d)
{
    if (!g_rec.load(std::memory_order_relaxed)) return g_oStep(self, a, b, c, d);
    const uint8_t* node = self ? *(const uint8_t* const*)((const uint8_t*)self + 0x20) : nullptr;
    const uint32_t id = node ? *(const uint32_t*)(node + 8) : 0, before = t_step;
    t_step = id;
    LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
    const uint64_t r = g_oStep(self, a, b, c, d);
    QueryPerformanceCounter(&t1);
    t_step = before;
    if (id) for (uint32_t i = id * 0x9E3779B1u >> 23, n = 0; n < 512; ++n, i = (i + 1) & 511) {
        uint32_t z = 0;
        if (g_cpu[i].id.load() == id || g_cpu[i].id.compare_exchange_strong(z, id) || z == id) { g_cpu[i].ticks += t1.QuadPart - t0.QuadPart; ++g_cpu[i].calls; break; }
    }
    return r;
}

// Buffers created during the run, by kind, step and calling code (relink_prof_buffers.csv).
struct BufKey { void* caller; uint32_t step; UINT bind, usage, misc, stride; int init; bool operator<(const BufKey& o) const { return memcmp(this, &o, sizeof(*this)) < 0; } };
static_assert(sizeof(BufKey) == 32, "no padding: compared as bytes");
struct BufSum { int n = 0, slow = 0; double ms = 0, maxMs = 0; UINT minB = ~0u, maxB = 0; std::map<DWORD, int> threads; };
std::map<BufKey, BufSum> g_bufs;               // under g_lock

ID3D11Query* GetQuery(bool disjoint)
{
    ID3D11Query* q = nullptr;
    EnterCriticalSection(&g_lock);
    auto& f = disjoint ? g_freeDj : g_free;
    if (!f.empty()) { q = f.back(); f.pop_back(); }
    const bool make = !q && g_dev && g_nQueries < 40000;
    if (make) ++g_nQueries;
    LeaveCriticalSection(&g_lock);
    if (make) { const D3D11_QUERY_DESC d{ disjoint ? D3D11_QUERY_TIMESTAMP_DISJOINT : D3D11_QUERY_TIMESTAMP, 0 }; if (FAILED(g_dev->CreateQuery(&d, &q))) q = nullptr; }
    if (!q) ++g_noQuery;
    return q;
}
void FreeSegs(const std::vector<Seg>& v) { EnterCriticalSection(&g_lock); for (const Seg& s : v) if (s.q) g_free.push_back(s.q); LeaveCriticalSection(&g_lock); }

Cx& CxOf(int ci)
{
    Cx& c = g_cx[ci]; const uint32_t gen = g_gen.load(std::memory_order_relaxed);
    if (c.gen != gen) { FreeSegs(c.v); c.v.clear(); c.gen = gen; c.target = true; c.closing = false; }
    return c;
}

void ViewSize(ID3D11View* v, Key& k)
{
    ID3D11Resource* r = nullptr; v->GetResource(&r); if (!r) return;
    D3D11_RESOURCE_DIMENSION d; r->GetType(&d);
    if (d == D3D11_RESOURCE_DIMENSION_TEXTURE2D) { D3D11_TEXTURE2D_DESC t; ((ID3D11Texture2D*)r)->GetDesc(&t); k.w = (uint16_t)t.Width; k.h = (uint16_t)t.Height; k.fmt = (uint16_t)t.Format; }
    else if (d == D3D11_RESOURCE_DIMENSION_TEXTURE3D) { D3D11_TEXTURE3D_DESC t; ((ID3D11Texture3D*)r)->GetDesc(&t); k.w = (uint16_t)t.Width; k.h = (uint16_t)t.Height; k.fmt = (uint16_t)t.Format; }
    r->Release();
}

void Push(ID3D11DeviceContext* ctx, Cx& c, const Key& k, void* cs)
{
    ID3D11Query* q = GetQuery(false);
    if (!q) return;                            // this work then counts for the segment before it (reported)
    ctx->End(q);
    c.v.push_back({ k, cs, q, 0, 0 });
}

// CPU time of every thread of the process, to see what limits the frame rate on the CPU side.
std::map<DWORD, unsigned long long> ThreadTimes()
{
    std::map<DWORD, unsigned long long> m;
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); if (s == INVALID_HANDLE_VALUE) return m;
    THREADENTRY32 e{}; e.dwSize = sizeof(e); const DWORD pid = GetCurrentProcessId();
    if (Thread32First(s, &e)) do {
        if (e.th32OwnerProcessID != pid) continue;
        if (HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, e.th32ThreadID)) {
            FILETIME a, b, k, u;
            if (GetThreadTimes(h, &a, &b, &k, &u)) m[e.th32ThreadID] = (((unsigned long long)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((unsigned long long)u.dwHighDateTime << 32) | u.dwLowDateTime);
            CloseHandle(h);
        }
    } while (Thread32Next(s, &e));
    CloseHandle(s); return m;
}
std::map<DWORD, unsigned long long> g_thr0; std::atomic<DWORD> g_presentTid{ 0 };

// Lighting groups only where they can do something: a comparison with itself would look like a result.
bool LightPossible() { if (Lighting_Ready()) return true; wchar_t ev[4]; if (DevEnv(L"RELINK_TEST_LIGHT", ev, 4)) return true; Log("profile: no lighting comparison, the lighting switches are not available"); return false; }
void AddLightGroups()
{
    static const Group k[] = { { "area", {}, 0, kLightArea }, { "ambient", {}, 0, kLightAmbient }, { "sun1", {}, 0, kLightSun1 }, { "sun2", {}, 0, kLightSun2 }, { "all", {}, 0, kLightArea | kLightAmbient | kLightSun1 } };
    if (LightPossible()) for (const Group& g : k) if (g_nGroups < 24) g_groups[g_nGroups++] = g;
}

FILE* Open(const wchar_t* name) { wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\%s", g_dirW, name); FILE* f = nullptr; return _wfopen_s(&f, p, L"wb") == 0 ? f : nullptr; }

// Turns a frame's timestamps into times. Returns false while the GPU has not finished it.
bool Resolve(ID3D11DeviceContext* imm, Pending& p)
{
    const UINT nf = D3D11_ASYNC_GETDATA_DONOTFLUSH;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d0{}, d1{}; UINT64 end = 0;
    if (imm->GetData(p.dj1, &d1, sizeof(d1), nf) != S_OK || imm->GetData(p.end, &end, sizeof(end), nf) != S_OK || imm->GetData(p.dj0, &d0, sizeof(d0), nf) != S_OK) return false;
    std::vector<UINT64> t(p.v.size() + 1); t.back() = end;
    for (size_t i = 0; i < p.v.size(); ++i) if (imm->GetData(p.v[i].q, &t[i], sizeof(UINT64), nf) != S_OK) return false;
    FrameRow& row = g_rows[p.row];
    if (d0.Disjoint || d1.Disjoint || !d0.Frequency || d0.Frequency != d1.Frequency) { ++g_disjoint; row.busy = -1; return true; }
    std::map<uint32_t, float> step;
    for (size_t i = 0; i < p.v.size(); ++i) {
        const float ms = t[i + 1] > t[i] ? (float)((t[i + 1] - t[i]) * 1000.0 / d0.Frequency) : 0;
        const Seg& s = p.v[i]; g_backwards += t[i + 1] < t[i];
        (s.k.id == kGap ? row.gap : row.busy) += ms;
        step[s.k.id] += ms;
        Key k = s.k;
        if (k.id == kGap || k.id == kUnseen) { // what is on both sides: the step before in the shader column, the one after in width * 65536 + height
            const uint32_t next = i + 1 < p.v.size() ? p.v[i + 1].k.id : 0;
            k.cs = i ? p.v[i - 1].k.id : 0; k.w = (uint16_t)(next >> 16); k.h = (uint16_t)next;
        }
        if (p.row % 300 == 150) g_timeline.push_back({ p.row, (float)((t[i] - t[0]) * 1000.0 / d0.Frequency), ms, k, s.draws, s.verts });
        if (row.skip) continue;                // the sums describe normal frames only
        Sum& a = g_sums[k];
        a.ms += ms; a.draws += s.draws; a.verts += s.verts; ++a.segs;
        if (a.lastRow != p.row) { a.lastRow = p.row; ++a.frames; a.rowMs = 0; }
        a.rowMs += ms; a.maxMs = (std::max)(a.maxMs, a.rowMs);
    }
    for (auto& s : step) g_stepMs.push_back({ p.row, s.first, s.second });
    return true;
}
void Recycle(Pending& p) { FreeSegs(p.v); EnterCriticalSection(&g_lock); g_free.push_back(p.end); g_freeDj.push_back(p.dj0); g_freeDj.push_back(p.dj1); LeaveCriticalSection(&g_lock); }

void WriteFiles(double secs)
{
    int ok = 0;
    if (FILE* f = Open(L"relink_prof_steps.csv")) {
        fputs("id,kind,width,height,format,depth_only,shader,frames,segments,total_ms,max_frame_ms,draws,vertices\n", f);
        for (auto& e : g_sums) fprintf(f, "%08x,%s,%u,%u,%u,%u,%u,%d,%d,%.4f,%.4f,%llu,%llu\n", e.first.id, e.first.compute ? "compute" : "draw", e.first.w, e.first.h, e.first.fmt, e.first.depthOnly,
                                       e.first.cs, e.second.frames, e.second.segs, e.second.ms, e.second.maxMs, e.second.draws, e.second.verts);
        fclose(f); ++ok;
    }
    if (FILE* f = Open(L"relink_prof_frames.csv")) {
        fputs("frame,seconds,frame_ms,gpu_busy_ms,gpu_gap_ms,present_ms,exec_ms,exec_max_ms,map_ms,finish_ms,tex_n,tex_ms,view_ms,buf_n,buf_ms,shader_n,shader_ms,render_w,render_h,segments,lists_without_draws,skip\n", f);
        for (size_t i = 0; i < g_rows.size(); ++i) { const FrameRow& r = g_rows[i];
            fprintf(f, "%zu,%.4f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%.3f,%.3f,%d,%.3f,%d,%.3f,%d,%d,%d,%d,%s\n", i, r.t, r.ms, r.busy, r.gap, r.present, r.exec, r.execMax, r.map, r.finish, r.nTex, r.tex, r.view, r.nBuf, r.buf,
                    r.nShader, r.shader, r.rw, r.rh, r.segs, r.noList, r.skip ? g_groups[r.skip - 1].name : ""); }
        fclose(f); ++ok;
    }
    if (FILE* f = Open(L"relink_prof_perframe.csv")) {
        fputs("frame,id,gpu_ms\n", f);
        for (auto& s : g_stepMs) fprintf(f, "%d,%08x,%.4f\n", s.row, s.id, s.ms);
        fclose(f); ++ok;
    }
    if (FILE* f = Open(L"relink_prof_threads.csv")) {
        fputs("what,id,cpu_ms,calls,share_of_run,name\n", f);
        for (auto& c : g_cpu) if (c.id.load()) fprintf(f, "step,%08x,%.3f,%lld,,\n", c.id.load(), c.ticks.load() * 1000.0 / g_f.QuadPart, c.calls.load());
        for (auto& t : ThreadTimes()) {
            auto it = g_thr0.find(t.first); const double ms = (t.second - (it != g_thr0.end() ? it->second : 0)) / 10000.0;
            if (ms < secs * 1) continue;       // under 0.1 % of the run
            char name[96] = "";
            if (HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, t.first)) {
                PWSTR d = nullptr; if (SUCCEEDED(GetThreadDescription(h, &d)) && d) { snprintf(name, sizeof(name), "%ls", d); LocalFree(d); }
                CloseHandle(h);
            }
            for (char* p = name; *p; ++p) if (*p == ',' || *p == '"') *p = ' ';
            fprintf(f, "thread,%lu%s,%.1f,,%.3f,%s\n", t.first, t.first == g_presentTid.load() ? "(present)" : "", ms, ms / (secs * 1000), name);
        }
        fclose(f); ++ok;
    }
    if (FILE* f = Open(L"relink_prof_timeline.csv")) {
        fputs("frame,start_ms,gpu_ms,id,kind,width,height,format,depth_only,shader,draws,vertices\n", f);
        for (auto& e : g_timeline) fprintf(f, "%d,%.4f,%.4f,%08x,%s,%u,%u,%u,%u,%u,%u,%llu\n", e.row, e.at, e.ms, e.k.id, e.k.compute ? "compute" : "draw", e.k.w, e.k.h, e.k.fmt, e.k.depthOnly, e.k.cs, e.draws, e.verts);
        fclose(f); ++ok;
    }
    if (FILE* f = Open(L"relink_prof_buffers.csv")) {
        fputs("caller,step,bind,usage,misc,stride,init,count,total_ms,max_ms,over_2ms,min_bytes,max_bytes,threads\n", f);
        EnterCriticalSection(&g_lock);
        for (auto& e : g_bufs) {
            HMODULE m = nullptr; wchar_t mn[MAX_PATH] = L"?"; const wchar_t* base = mn;
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)e.first.caller, &m) && GetModuleFileNameW(m, mn, MAX_PATH)) { if (const wchar_t* b = wcsrchr(mn, L'\\')) base = b + 1; }
            fprintf(f, "%ls+0x%zx,%08x,0x%X,%u,0x%X,%u,%d,%d,%.3f,%.3f,%d,%u,%u,%zu\n", base, (size_t)((uint8_t*)e.first.caller - (uint8_t*)m), e.first.step, e.first.bind, e.first.usage, e.first.misc, e.first.stride, e.first.init,
                    e.second.n, e.second.ms, e.second.maxMs, e.second.slow, e.second.minB, e.second.maxB, e.second.threads.size());
        }
        LeaveCriticalSection(&g_lock);
        fclose(f); ++ok;
    }
    double ms = 0, busy = 0; int n = 0; for (auto& r : g_rows) { ms += r.ms; if (r.busy > 0) { busy += r.busy; ++n; } }
    Log("profile: done, %zu frames in %.1f s, average frame %.2f ms, GPU busy %.2f ms (%d frames measured), %d of 6 files written; not measured: clock changes %d, no room %d, no query %d; lists without draws %d, timestamps out of order %d",
        g_rows.size(), secs, g_rows.empty() ? 0.0 : ms / g_rows.size(), n ? busy / n : 0.0, n, ok, g_disjoint, g_noRoom, g_noQuery.load(), g_noList, g_backwards);
}

void Start(ID3D11DeviceContext* imm, int secs)
{
    ID3D11Device* d = nullptr; imm->GetDevice(&d); if (!d) { g_busy = false; return; }
    if (!g_dev) { g_dev = d; d->AddRef(); }    // kept: the queries belong to it
    const bool same = d == g_dev; d->Release();
    if (!same) { Log("profile: the game made a new device, restart the game to record"); g_busy = false; return; }
    g_uavSlots = g_dev->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
    EnterCriticalSection(&g_lock); g_bufs.clear(); LeaveCriticalSection(&g_lock);
    g_rows.clear(); g_stepMs.clear(); g_timeline.clear(); g_sums.clear(); g_csIds.clear(); g_frame.clear(); g_disjoint = g_backwards = g_noRoom = g_noList = g_noListAtFrame = 0; g_noQuery = 0;
    g_rows.reserve((size_t)secs * 250); g_stepMs.reserve((size_t)secs * 250 * 50);
    for (auto& c : g_cpu) { c.ticks = 0; c.calls = 0; }
    g_thr0 = ThreadTimes(); g_presentTid = GetCurrentThreadId();
    g_anyLight = false; for (int i = 0; i < g_nGroups; ++i) g_anyLight |= g_groups[i].light != 0;
    if (g_anyLight) Lighting_Compare(0);
    ++g_gen; g_t0 = Now(); g_endAt = g_t0 + secs; g_running = true; g_rec = true;
    if (g_nGroups) Log("profile: switch-off test / comparison with %d groups", g_nGroups);
    Log("profile: recording GPU time per step for %d s (pass hook %s)", secs, g_oStep ? "in place" : "not in place: steps have no names");
}
} // namespace

bool GpuProf_On() { return g_rec.load(std::memory_order_relaxed); }

void GpuProf_Buffer(const D3D11_BUFFER_DESC* d, bool init, long long ticks, void* caller)
{
    if (!GpuProf_On() || !d) return;
    BufKey k{}; k.caller = caller; k.step = t_step; k.bind = d->BindFlags; k.usage = d->Usage; k.misc = d->MiscFlags; k.stride = d->StructureByteStride; k.init = init;
    const double ms = ticks * 1000.0 / g_f.QuadPart;
    EnterCriticalSection(&g_lock);
    BufSum& b = g_bufs[k]; ++b.n; b.ms += ms; b.maxMs = (std::max)(b.maxMs, ms); b.slow += ms > 2; b.minB = (std::min)(b.minB, d->ByteWidth); b.maxB = (std::max)(b.maxB, d->ByteWidth); ++b.threads[GetCurrentThreadId()];
    LeaveCriticalSection(&g_lock);
}

void GpuProf_InstallPassHook(uint8_t* base)
{
    static bool done = false; if (done) return; done = true;
    void** slot = (void**)(base + 0x620d778);
    if (*slot != base + 0x7d3560) { Log("profile: step table entry is %p, expected %p - steps will have no names", *slot, base + 0x7d3560); return; }
    DWORD old; if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) { Log("profile: VirtualProtect failed"); return; }
    g_oStep = (StepFn)*slot; InterlockedExchangePointer(slot, (void*)&H_Step);
    VirtualProtect(slot, sizeof(void*), old, &old);
    Log("profile: step function 0x7d3560 hooked through 0x620d778 (developer build)");
}

void GpuProf_Tick(const wchar_t* dir, bool ready)
{
    if (!g_lockInit) { InitializeCriticalSection(&g_lock); QueryPerformanceFrequency(&g_f); wcscpy_s(g_dirW, dir); g_lockInit = true; }
    static bool prev = false, testDone = false; static ULONGLONG lastPoll = 0;
    const bool k = DevKey(VK_F11) && DevKey(VK_SHIFT); int secs = 0; bool file = false;
    if (k && !prev) secs = 60;
    prev = k;
    static bool prevLight = false; const bool kl = DevKey('4') && DevKey(VK_CONTROL) && DevKey(VK_SHIFT);
    if (kl && !prevLight && !g_busy.load()) { g_nGroups = 0; AddLightGroups(); if (g_nGroups) { secs = 240; file = true; } }
    prevLight = kl;
    if (!testDone && ready) { testDone = true; wchar_t ev[8]; if (DevEnv(L"RELINK_TEST_PROF", ev, 8)) secs = _wtoi(ev); }
    const ULONGLONG now = GetTickCount64();
    if (now - lastPoll >= 500) {
        lastPoll = now; wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\relink_prof.go", dir);
        if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) {
            FILE* f = nullptr; int s = 0; char line[2048] = "";
            if (_wfopen_s(&f, p, L"rb") == 0 && f) { if (fscanf_s(f, "%d", &s) != 1) s = 0; if (!fgets(line, sizeof(line), f)) line[0] = 0; fclose(f); }
            if (!g_busy.load()) {
                g_nGroups = 0; char* next = nullptr;
                for (char* w = strtok_s(line, " \t\r\n", &next); w && g_nGroups < 24; w = strtok_s(nullptr, " \t\r\n", &next)) {
                    char* eq = strchr(w, '='); if (!eq) { if (!_stricmp(w, "light")) AddLightGroups(); continue; }
                    *eq = 0; Group& g = g_groups[g_nGroups++]; g = Group{}; strncpy_s(g.name, w, _TRUNCATE);
                    if (eq[1] == '@') {        // lighting versions instead of ids
                        char* n2 = nullptr; for (char* c = strtok_s(eq + 1, "@,", &n2); c; c = strtok_s(nullptr, "@,", &n2)) { const uint32_t b = Lighting_Bit(c); if (!b) Log("profile: unknown lighting version \"%.40s\"", c); g.light |= b; }
                        if (!g.light || !LightPossible()) --g_nGroups;
                        continue;
                    }
                    for (char* c = eq + 1; *c && g.n < 16;) { char* e = c; const uint32_t id = strtoul(c, &e, 16); if (e == c) break; g.ids[g.n++] = id; c = *e == ',' ? e + 1 : e; }
                }
            }
            DeleteFileW(p); file = true; secs = s >= 1 && s <= 600 ? s : 60;
        }
    }
    if (secs <= 0) return;
    if (g_busy.load()) { Log("profile: still busy with the last recording, request ignored"); return; }
    if (!file) g_nGroups = 0;                  // the key always records a plain profile
    g_busy = true; g_want = secs;
}

// A new step's first render target change starts its segment even before a draw is seen: some steps (DepthPrePass, the
// opaque model steps) draw through calls that are not hooked, and their time would count for the step before them.
void GpuProf_Target(ID3D11DeviceContext* ctx, int ci)
{
    if (!GpuProf_On() || ci < 0 || ci >= kCtx) return;
    Cx& c = CxOf(ci); c.target = true;
    if (c.closing) return;                     // FinishCommandList(TRUE) puts the state back through this same call: no new step
    if (t_step && t_step != kMenu && (c.v.empty() || c.v.back().k.id != t_step)) { Key k{}; k.id = t_step; k.fmt = 0xffff; Push(ctx, c, k, nullptr); }
}

bool GpuProf_Work(ID3D11DeviceContext* ctx, int ci, bool compute, UINT verts, UINT inst)
{
    if (!GpuProf_On() || ci < 0 || ci >= kCtx) return false;
    Cx& c = CxOf(ci); c.closing = false;
    void* cs = nullptr;
    if (compute) { ID3D11ComputeShader* s = nullptr; ctx->CSGetShader(&s, nullptr, nullptr); cs = s; if (s) s->Release(); }
    const Seg* last = c.v.empty() ? nullptr : &c.v.back();
    if (!last || c.target || last->k.id != t_step || (last->k.compute != 0) != compute || last->cs != cs) {
        Key k{}; k.id = t_step; k.compute = compute;
        if (compute) {
            // The first texture among all outputs: the game often has buffers in the first slots and its picture in slot 3
            // to 6 or 13. Slots above 7 exist from feature level 11_1 on.
            ID3D11UnorderedAccessView* u[D3D11_1_UAV_SLOT_COUNT] = {}; ctx->CSGetUnorderedAccessViews(0, g_uavSlots, u);
            for (auto* v : u) if (v) { if (!k.w) ViewSize(v, k); v->Release(); }
            k.cs = (uint32_t)((uintptr_t)cs >> 4);
        } else {
            ID3D11RenderTargetView* rt[8] = {}; ID3D11DepthStencilView* ds = nullptr; ctx->OMGetRenderTargets(8, rt, &ds);
            for (auto* v : rt) if (v) { if (!k.w) ViewSize(v, k); v->Release(); }
            if (ds) { if (!k.w) { ViewSize(ds, k); k.depthOnly = 1; } ds->Release(); }
        }
        c.target = false;
        Push(ctx, c, k, cs);
    }
    if (!c.v.empty()) { Seg& s = c.v.back(); ++s.draws; s.verts += (unsigned long long)verts * (inst ? inst : 1); }
    if (const int sk = g_skip.load(std::memory_order_relaxed)) if (t_step) { const Group& g = g_groups[sk - 1]; for (int i = 0; i < g.n; ++i) if (g.ids[i] == t_step) return true; }
    return false;
}

void GpuProf_ListEnding(ID3D11DeviceContext* ctx, int ci)
{
    if (!GpuProf_On() || ci < 0 || ci >= kCtx) return;
    Cx& c = CxOf(ci); c.closing = true;
    if (!c.v.empty()) { Key k{}; k.id = kGap; Push(ctx, c, k, nullptr); }
}

void GpuProf_ListDone(int ci, ID3D11CommandList* l)
{
    if (!GpuProf_On() || ci < 0 || ci >= kCtx) return;
    Cx& c = CxOf(ci); c.target = true; c.closing = false;
    if (!l) { FreeSegs(c.v); c.v.clear(); return; }
    EnterCriticalSection(&g_lock);             // also for a list without segments: an old entry at a reused address must not match it
    for (size_t i = 0; i < g_lists.size(); ++i) if (g_lists[i].l == l) { for (auto& s : g_lists[i].v) if (s.q) g_free.push_back(s.q); g_lists.erase(g_lists.begin() + i); break; } // address reused: the old list is gone without having run (a left-out game pass)
    if (c.v.empty()) { LeaveCriticalSection(&g_lock); return; }
    if (g_lists.size() >= 512) { for (auto& s : g_lists.front().v) g_drop.push_back(s.q); g_lists.erase(g_lists.begin()); }
    g_lists.push_back({ l, std::move(c.v) });
    LeaveCriticalSection(&g_lock);
    c.v.clear();
}

static void TakeImm(int immCi) { Cx& c = CxOf(immCi); g_frame.insert(g_frame.end(), c.v.begin(), c.v.end()); c.v.clear(); c.target = true; }

void GpuProf_Exec(ID3D11DeviceContext* imm, int immCi, ID3D11CommandList* l)
{
    if (!GpuProf_On() || !g_frameDj || immCi < 0 || immCi >= kCtx || !l) return; // before the first frame boundary: nothing to add to
    TakeImm(immCi);
    bool found = false;
    EnterCriticalSection(&g_lock);
    for (size_t i = 0; i < g_lists.size(); ++i) if (g_lists[i].l == l) {
        g_frame.insert(g_frame.end(), g_lists[i].v.begin(), g_lists[i].v.end()); g_lists.erase(g_lists.begin() + i); found = true; break;
    }
    LeaveCriticalSection(&g_lock);
    if (!found) {                              // a list without draws (copies, clears, unhooked calls), or recorded before the start: timed on its own
        ++g_noList; Key k{}; k.id = kUnseen; Push(imm, CxOf(immCi), k, nullptr);
    }
}

// After ExecuteCommandList: ends a list that has no end mark of its own, so that waiting for the next one counts as gap.
void GpuProf_ExecDone(ID3D11DeviceContext* imm, int immCi)
{
    if (!GpuProf_On() || !g_frameDj || immCi < 0 || immCi >= kCtx) return;
    Cx& c = CxOf(immCi); if (c.v.empty() || c.v.back().k.id != kUnseen) return;
    Key k{}; k.id = kGap; Push(imm, c, k, nullptr);
}

void GpuProf_Upscaler(ID3D11DeviceContext* imm, int immCi, bool begin)
{
    if (!GpuProf_On() || !g_frameDj || immCi < 0 || immCi >= kCtx) return;
    Key k{}; k.id = begin ? kUpscaler : kGap;
    Cx& c = CxOf(immCi); Push(imm, c, k, nullptr); c.target = true;
    if (begin && !c.v.empty()) c.v.back().draws = 1;
}

// The menu draws after the frame boundary; without an end mark its time would run on to the next frame's first list.
void GpuProf_Menu(ID3D11DeviceContext* imm, int immCi, bool begin)
{
    t_step = begin ? kMenu : 0;
    if (begin || !GpuProf_On() || !g_frameDj || immCi < 0 || immCi >= kCtx) return;
    Cx& c = CxOf(immCi); if (c.v.empty() || c.v.back().k.id == kGap) return;
    Key k{}; k.id = kGap; Push(imm, c, k, nullptr); c.target = true;
}

void GpuProf_Frame(ID3D11DeviceContext* imm, int immCi, int rw, int rh)
{
    if (!g_lockInit || !imm) return;
    while (!g_pend.empty() && Resolve(imm, g_pend.front())) { Recycle(g_pend.front()); g_pend.pop_front(); }
    if (g_running) {
        const double now = Now();
        if (g_frameDj) {                       // close the frame that ends here
            if (immCi >= 0 && immCi < kCtx) TakeImm(immCi);
            FrameRow r{}; StepFrame s{}; StepTrace_Last(&s);
            r.t = now - g_t0; r.ms = s.ms; r.present = s.sum[kStPresent]; r.exec = s.sum[kStExec]; r.execMax = s.mx[kStExec]; r.map = s.sum[kStMap]; r.finish = s.sum[kStFinish];
            r.tex = s.sum[kStCreateTex]; r.nTex = s.cnt[kStCreateTex]; r.view = s.sum[kStCreateView]; r.buf = s.sum[kStCreateBuf]; r.nBuf = s.cnt[kStCreateBuf];
            r.shader = s.sum[kStCreateShader]; r.nShader = s.cnt[kStCreateShader]; r.rw = rw; r.rh = rh; r.skip = g_skip.load(); r.segs = (int)g_frame.size(); r.noList = g_noList - g_noListAtFrame; g_noListAtFrame = g_noList;
            Pending p{}; p.end = GetQuery(false); p.dj1 = GetQuery(true); p.dj0 = g_frameDj; g_frameDj = nullptr;
            if (p.end && p.dj1 && g_pend.size() < kMaxPending) {
                imm->Begin(p.dj1); imm->End(p.end); imm->End(p.dj1);
                p.v = std::move(g_frame); p.row = (int)g_rows.size(); g_rows.push_back(r); g_pend.push_back(std::move(p));
            } else {
                ++g_noRoom; FreeSegs(g_frame); r.busy = -1; g_rows.push_back(r);
                EnterCriticalSection(&g_lock); if (p.end) g_free.push_back(p.end); if (p.dj1) g_freeDj.push_back(p.dj1); g_freeDj.push_back(p.dj0); LeaveCriticalSection(&g_lock);
            }
            g_frame.clear();
            const int block = (int)g_rows.size() / 60;
            const int sk = g_nGroups && (block & 1) && now < g_endAt ? block / 2 % g_nGroups + 1 : 0;
            g_skip = sk;
            if (g_anyLight) Lighting_Compare(sk ? (int)g_groups[sk - 1].light : 0);
        }
        if (now < g_endAt) {
            g_frameDj = GetQuery(true);
            if (g_frameDj) {
                imm->Begin(g_frameDj); imm->End(g_frameDj);
                if (ID3D11Query* q = GetQuery(false)) { imm->End(q); Key k{}; k.id = kGap; g_frame.push_back({ k, nullptr, q, 0, 0 }); }
            }
            return;
        }
        if (g_anyLight) { Lighting_Compare(-1); g_anyLight = false; }
        g_rec = false; g_running = false; g_skip = 0; ++g_gen; g_endAt = now + 2; // give the last frames time to finish
        EnterCriticalSection(&g_lock);
        for (auto& l : g_lists) for (auto& s : l.v) g_drop.push_back(s.q);
        g_lists.clear(); g_free.insert(g_free.end(), g_drop.begin(), g_drop.end()); g_drop.clear();
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (g_t0 > 0 && g_endAt > 0) {             // stopped: write once everything is read back
        if (!g_pend.empty() && Now() < g_endAt) return;
        g_noRoom += (int)g_pend.size(); while (!g_pend.empty()) { g_rows[g_pend.front().row].busy = -1; Recycle(g_pend.front()); g_pend.pop_front(); }
        WriteFiles(g_rows.empty() ? 0 : g_rows.back().t); g_t0 = g_endAt = 0; g_busy = false;
    }
    if (const int s = g_want.load()) if (!g_running && g_t0 == 0) { g_want = 0; Start(imm, s); }
}
#endif

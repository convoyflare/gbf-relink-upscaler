// Test program for the frame generation trial. It loads the mod like the game does (dinput8 import, D3D11 device from
// the import, swap chain through CreateSwapChainForHwnd: 1920x1080, format 28, 3 buffers, flip discard, flags 0x40,
// later resized), draws a small 3D scene with exact motion vectors and the game's depth curve through the passes the
// mod recognises (TAA-shaped draw, then the upscale draw), and a HUD on top of the upscaled picture. It knows nothing
// about how frames are generated: it watches dxgi's own Present, so it sees every picture that really leaves the
// program, whoever presents it (D3D11 or D3D12, any thread). test\fg_check.py runs it and judges the numbers.
//   fg_scene.exe mode=<time|quality|life|selfcap|busy> out=<folder> [w= h= cap= secs= sync= step= full= wait= latency= load= sim=]
// time:    pictures per second, their spacing, GPU time, time from input to picture  -> time.json
// quality: saves presented pictures, the true picture at every half step and the HUD  -> quality.json + *.raw
// life:    resize, minimise, covered / not in front, window size change, then a clean exit -> life.json
//          do=<what>: instead of those, one thing that may break a generator, then frames again (see RunLife)
// threads: 1 = the command lists run on a second thread and Present on the first, one after the other, as in the game
// selfcap: checks the capture on a D3D12 swap chain of its own (colours written are the colours read back)
// latency: frames the swap chain may queue (2; what the game asks for is not known, with 1 it could not hold its 120)
// load: extra work per scene pixel, to make the graphics card the limit
// hitch=<ms> every=<n>: every n-th measured frame takes that much longer on the processor
// busy:    prints how busy other programs keep the graphics card (percent, over one second)
// sim=<blend|perfect|dup|burst>: the program itself adds a picture before each real one (no mod feature needed), to
//          prove that the measurement sees it: a plain blend, the true picture, the last one again, a badly timed one.
// Time runs in half steps: m = 2 * t, a normal frame advances m by 2, so odd m is the true in-between moment.
#include <windows.h>
#include <d3d11_3.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <timeapi.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <list>
#include <map>
#include <string>
#include <vector>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "d3dcompiler.lib")

extern "C" HRESULT WINAPI DirectInput8Create(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);

// ---------------------------------------------------------------- small helpers
static LONGLONG Now() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; }
static double g_qpf = 1;                       // counts per millisecond
static double Ms(LONGLONG d) { return (double)d / g_qpf; }
static ID3D11Device* g_failDev = nullptr;               // the scene's device, for the reason when Windows took it away
static void Fail(const char* what, HRESULT hr) { printf("FAILED: %s 0x%08lX, device removed reason 0x%08lX\n", what, hr, g_failDev ? g_failDev->GetDeviceRemovedReason() : 0); fflush(stdout); ExitProcess(3); }
#define CHECK(x) do { HRESULT h_ = (x); if (FAILED(h_)) Fail(#x, h_); } while (0)
template <class T> static void Drop(T*& p) { if (p) { p->Release(); p = nullptr; } }

static int g_argc; static char** g_argv;
static const char* Arg(const char* key, const char* def)
{
    const size_t n = strlen(key);
    for (int i = 1; i < g_argc; ++i) if (!strncmp(g_argv[i], key, n) && g_argv[i][n] == '=') return g_argv[i] + n + 1;
    return def;
}
static int ArgI(const char* key, int def) { const char* v = Arg(key, nullptr); return v ? atoi(v) : def; }

static volatile LONG g_alive = 0;              // bumped every frame; the watchdog ends a hung run
static const char* volatile g_phase = "start";
static void Where(const void* p) { HMODULE m = nullptr; char n[MAX_PATH] = "?"; GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)p, &m);
    if (m) GetModuleFileNameA(m, n, MAX_PATH); const char* b = strrchr(n, '\\'); printf("%s+0x%llX ", b ? b + 1 : n, (unsigned long long)((const char*)p - (const char*)m)); }
static int Unwind(CONTEXT c, void** out, int max)
{
    int n = 0; while (n < max && c.Rip) { out[n++] = (void*)c.Rip; DWORD64 base = 0, est = 0; void* h = nullptr; auto* f = RtlLookupFunctionEntry(c.Rip, &base, nullptr); if (f) RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &h, &est, nullptr); else { c.Rip = *(DWORD64*)c.Rsp; c.Rsp += 8; } }
    return n;
}
static void Threads() // where every thread of this program is
{
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); THREADENTRY32 e{ sizeof(e) };
    for (BOOL k = Thread32First(s, &e); k; k = Thread32Next(s, &e)) {
        if (e.th32OwnerProcessID != GetCurrentProcessId() || e.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE t = OpenThread(THREAD_ALL_ACCESS, FALSE, e.th32ThreadID); if (!t) continue; void* st[32]; int n = 0; alignas(16) CONTEXT c{}; c.ContextFlags = CONTEXT_FULL;
        SuspendThread(t); if (GetThreadContext(t, &c)) n = Unwind(c, st, 32); ResumeThread(t); CloseHandle(t);
        printf("  thread %lu: ", e.th32ThreadID); for (int i = 0; i < n; ++i) Where(st[i]); printf("\n");
    }
    CloseHandle(s);
}
static LONG CALLBACK OnCrash(EXCEPTION_POINTERS* e) // says where a crash happened, then lets it go on
{
    static volatile LONG once = 0; if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || InterlockedExchange(&once, 1)) return EXCEPTION_CONTINUE_SEARCH;
    printf("CRASH in phase \"%s\", thread %lu, address %p touched: ", g_phase, GetCurrentThreadId(), (void*)e->ExceptionRecord->ExceptionInformation[1]); Where(e->ExceptionRecord->ExceptionAddress); printf("| stack: ");
    void* st[24]; const int n = Unwind(*e->ContextRecord, st, 24); for (int i = 0; i < n; ++i) Where(st[i]);
    printf("\n"); fflush(stdout); return EXCEPTION_CONTINUE_SEARCH;
}

static DWORD WINAPI Watchdog(LPVOID)
{
    LONG last = -1; int still = 0;
    for (;;) {
        Sleep(1000);
        if (g_alive == last) { if (++still >= 20) { printf("HANG: no progress for 20 s in phase \"%s\"\n", g_phase); Threads(); fflush(stdout); TerminateProcess(GetCurrentProcess(), 9); } }
        else { last = g_alive; still = 0; }
    }
}

// ---------------------------------------------------------------- what is presented (dxgi's own Present, whoever calls it)
static const int kIdW = 256, kIdH = 24, kPatchW = 256, kPatchH = 16; // id area: 8 rows of bar code, below it a piece of the scene
static UINT g_idX = 0, g_idY = 0;              // where it is in the picture (set with the output size)
static HWND g_wnd = nullptr;

struct IdData { bool ok; int m; uint8_t patch[kPatchW * kPatchH * 4]; };  // m = moment in the bar code, -1 = not readable
struct Full { UINT w, h; DXGI_FORMAT fmt; std::vector<uint8_t> px; };
struct Ev {                                    // one Present that reached dxgi for the test window
    LONGLONG t0, t1; HRESULT hr; UINT pc, sync, flags; int sc, api; DWORD tid; // pc: swap chain's present count, api: 11 / 12
    IdData id; int full;                       // index into g_full, -1 = none
};
static const LONG kMaxEv = 16000;
static Ev* g_ev = nullptr; static volatile LONG g_nEv = 0;
static std::vector<Full*> g_full;              // pictures captured as a whole
static volatile LONG g_armed = 0;              // > 0: that many presents are still to be saved as a whole

static int DecodeBars(const uint8_t* row, bool bgra) // 32 cells of 8 px: 1010, 24 bits, 4 bit check sum
{
    (void)bgra; uint32_t v = 0;
    for (int i = 0; i < 32; ++i) {
        const uint8_t* c = row + (i * 8 + 4) * 4; const int s = c[0] + c[1] + c[2];
        if (s > 150 && s < 615) return -1;     // neither black nor white: a mix of two bar codes
        v = v << 1 | (s >= 615 ? 1u : 0u);
    }
    const uint32_t n = v >> 4 & 0xFFFFFF; uint32_t sum = 0; for (int i = 0; i < 24; i += 4) sum += n >> i & 15;
    return (v >> 28) == 0xA && (sum & 15) == (v & 15) ? (int)n : -1;
}
static uint32_t EncodeBars(int m) { uint32_t n = (uint32_t)m & 0xFFFFFF, sum = 0; for (int i = 0; i < 24; i += 4) sum += n >> i & 15; return 0xA0000000u | n << 4 | (sum & 15); }
static void TakeId(IdData& d, const uint8_t* p, UINT pitch, DXGI_FORMAT f)
{
    const bool bgra = f == DXGI_FORMAT_B8G8R8A8_UNORM;
    d.m = DecodeBars(p + 4 * (size_t)pitch, bgra);
    for (int y = 0; y < kPatchH; ++y) for (int x = 0; x < kPatchW; ++x) {
        const uint8_t* s = p + (size_t)(8 + y) * pitch + x * 4; uint8_t* o = d.patch + (y * kPatchW + x) * 4;
        o[0] = s[bgra ? 2 : 0]; o[1] = s[1]; o[2] = s[bgra ? 0 : 2]; o[3] = 0;
    }
    d.ok = true;
}

// D3D11 side: a ring of small staging textures (also used for the game's own finished picture)
struct Ring11 {
    static const int N = 32;
    ID3D11Texture2D* t[N] = {}; IdData* to[N] = {}; DXGI_FORMAT f[N] = {}; int at = 0;
    void fetch(ID3D11DeviceContext* c, int i, bool wait)
    {
        if (!to[i]) return;
        D3D11_MAPPED_SUBRESOURCE m; HRESULT h = c->Map(t[i], 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (h == DXGI_ERROR_WAS_STILL_DRAWING) return;
        if (SUCCEEDED(h)) { TakeId(*to[i], (uint8_t*)m.pData, m.RowPitch, f[i]); c->Unmap(t[i], 0); }
        to[i] = nullptr;
    }
    void copy(ID3D11Device* d, ID3D11DeviceContext* c, ID3D11Resource* src, DXGI_FORMAT fm, IdData* dst)
    {
        const int i = at++ % N;
        fetch(c, i, true);
        if (!t[i] || f[i] != fm) {
            Drop(t[i]); f[i] = fm;
            D3D11_TEXTURE2D_DESC td{}; td.Width = kIdW; td.Height = kIdH; td.MipLevels = td.ArraySize = 1; td.Format = fm; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(d->CreateTexture2D(&td, nullptr, &t[i]))) return;
        }
        const D3D11_BOX b{ g_idX, g_idY, 0, g_idX + kIdW, g_idY + kIdH, 1 };
        c->CopySubresourceRegion(t[i], 0, 0, 0, 0, src, 0, &b); to[i] = dst;
        for (int k = 4; k < N; ++k) fetch(c, (i - k + N) % N, false);
    }
    void flush(ID3D11DeviceContext* c) { for (int i = 0; i < N; ++i) fetch(c, i, true); }
    void free() { for (auto& x : t) Drop(x); }
};
static Ring11 g_ringPresent, g_ringGame;
struct Pend11 { ID3D11Texture2D* t; int full; };
static std::vector<Pend11> g_pend11;           // whole pictures still on the GPU

// D3D12 side: the copy is recorded on the queue the swap chain was made with, right before Present
struct Cap12 {
    static const int N = 32;
    ID3D12Device* dev = nullptr; ID3D12CommandQueue* q = nullptr; ID3D12GraphicsCommandList* cl = nullptr; ID3D12Fence* fence = nullptr;
    ID3D12CommandAllocator* al[N] = {}; UINT64 val[N] = {}, next = 1; HANDLE ev = nullptr;
    ID3D12Resource* rb = nullptr; IdData* to[N] = {}; DXGI_FORMAT f[N] = {}; int at = 0; bool bad = false;
    struct P { ID3D12Resource* r; int full; UINT pitch; UINT64 v; }; std::vector<P> pend;
    static ID3D12Resource* Buffer(ID3D12Device* d, UINT64 size)
    {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = size; rd.Height = 1; rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r = nullptr; d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&r);
        return r;
    }
    bool init(ID3D12CommandQueue* queue)
    {
        q = queue; q->AddRef();
        if (FAILED(q->GetDevice(__uuidof(ID3D12Device), (void**)&dev))) return false;
        for (auto& a : al) if (FAILED(dev->CreateCommandAllocator(q->GetDesc().Type, __uuidof(ID3D12CommandAllocator), (void**)&a))) return false;
        if (FAILED(dev->CreateCommandList(0, q->GetDesc().Type, al[0], nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&cl))) return false;
        cl->Close();
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&fence))) return false;
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        rb = Buffer(dev, (UINT64)N * kIdW * 4 * kIdH);
        return rb != nullptr;
    }
    void wait(UINT64 v) { if (fence->GetCompletedValue() < v) { fence->SetEventOnCompletion(v, ev); WaitForSingleObject(ev, 5000); } }
    void fetch(int i, bool block)
    {
        if (!to[i]) return;
        if (block) wait(val[i]); else if (fence->GetCompletedValue() < val[i]) return;
        uint8_t* p = nullptr; const SIZE_T sz = (SIZE_T)kIdW * 4 * kIdH; const D3D12_RANGE r{ sz * i, sz * (i + 1) }, none{};
        if (SUCCEEDED(rb->Map(0, &r, (void**)&p))) { TakeId(*to[i], p + sz * i, kIdW * 4, f[i]); rb->Unmap(0, &none); }
        to[i] = nullptr;
    }
    void copy(ID3D12Resource* src, IdData* dst, int full, UINT x, UINT y) // x, y: where the bar code is; the game may be changing its size at this moment
    {
        const int i = at++ % N;
        fetch(i, true); wait(val[i]);
        const D3D12_RESOURCE_DESC d = src->GetDesc();
        al[i]->Reset(); cl->Reset(al[i], nullptr);
        D3D12_RESOURCE_BARRIER b{}; b.Transition.pResource = src; b.Transition.Subresource = 0;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION s{}, o{}; s.pResource = src; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        o.pResource = rb; o.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        o.PlacedFootprint.Offset = (UINT64)i * kIdW * 4 * kIdH; o.PlacedFootprint.Footprint = { d.Format, (UINT)kIdW, (UINT)kIdH, 1, (UINT)kIdW * 4 };
        const D3D12_BOX box{ x, y, 0, x + kIdW, y + kIdH, 1 };
        cl->CopyTextureRegion(&o, 0, 0, 0, &s, &box);
        P p{};
        if (full >= 0) {
            const UINT pitch = ((UINT)d.Width * 4 + 255) & ~255u;
            p = { Buffer(dev, (UINT64)pitch * d.Height), full, pitch, 0 };
            if (p.r) { o.pResource = p.r; o.PlacedFootprint.Offset = 0; o.PlacedFootprint.Footprint = { d.Format, (UINT)d.Width, d.Height, 1, pitch }; cl->CopyTextureRegion(&o, 0, 0, 0, &s, nullptr); }
        }
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter); cl->ResourceBarrier(1, &b);
        if (FAILED(cl->Close())) { printf("NOTE: capture: copy refused\n"); Drop(p.r); return; } // running it would cost the generator its device
        ID3D12CommandList* l = cl; q->ExecuteCommandLists(1, &l);
        val[i] = next++; q->Signal(fence, val[i]);
        to[i] = dst; f[i] = d.Format;
        if (p.r) { p.v = val[i]; pend.push_back(p); }
        for (int k = 4; k < N; ++k) fetch((i - k + N) % N, false);
    }
    void flushFull()
    {
        for (auto& p : pend) {
            wait(p.v); Full* fu = g_full[p.full]; uint8_t* s = nullptr; const D3D12_RANGE none{};
            fu->px.resize((size_t)fu->w * 4 * fu->h);
            if (SUCCEEDED(p.r->Map(0, nullptr, (void**)&s))) { for (UINT y = 0; y < fu->h; ++y) memcpy(&fu->px[(size_t)y * fu->w * 4], s + (size_t)y * p.pitch, (size_t)fu->w * 4); p.r->Unmap(0, &none); }
            p.r->Release();
        }
        pend.clear();
    }
    void close()
    {
        if (fence) { for (int i = 0; i < N; ++i) fetch(i, true); flushFull(); for (auto v : val) wait(v); }
        for (auto& a : al) Drop(a);
        Drop(cl); Drop(rb); Drop(fence); Drop(q); Drop(dev); if (ev) CloseHandle(ev); ev = nullptr;
    }
};

struct Sc { void* p; int serial; HWND wnd; ID3D12CommandQueue* q; Cap12* c12; }; // live swap chains, noted when dxgi makes them
static std::list<Sc> g_scs; static int g_scSerial = 0; static CRITICAL_SECTION g_lock;
static std::vector<std::string> g_scLog;
static void* g_mainSc = nullptr;               // the one presenting to the test window; the statistics thread owns a reference to it
typedef HRESULT(STDMETHODCALLTYPE* PresentFn)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* Present1Fn)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
typedef ULONG(STDMETHODCALLTYPE* ReleaseFn)(IUnknown*);
typedef HRESULT(STDMETHODCALLTYPE* CreateHwndFn)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
static PresentFn g_oPresent; static Present1Fn g_oPresent1; static ReleaseFn g_oRelease; static CreateHwndFn g_oCreate;
static thread_local int t_in = 0;

static Sc* FindSc(void* p) { for (auto& s : g_scs) if (s.p == p) return &s; return nullptr; }

static Ev* BeforePresent(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    EnterCriticalSection(&g_lock);
    Sc* s = FindSc(sc); const bool ours = s && s->wnd == g_wnd && g_wnd;
    LeaveCriticalSection(&g_lock);
    if (!ours) return nullptr;
    const LONG n = InterlockedIncrement(&g_nEv) - 1;
    if (n == kMaxEv) printf("NOTE: more than %ld presents, the rest is not recorded\n", kMaxEv);
    if (n >= kMaxEv) return nullptr;
    Ev* e = &g_ev[n]; e->full = -1; e->id.m = -1; e->sync = sync; e->flags = flags; e->sc = s->serial; e->tid = GetCurrentThreadId(); e->hr = E_PENDING;
    int full = -1;
    DXGI_SWAP_CHAIN_DESC d{}; sc->GetDesc(&d);
    const UINT idX = g_idX, idY = g_idY;       // once: another thread may be changing the size
    const bool fits = d.BufferDesc.Width >= idX + kIdW && d.BufferDesc.Height >= idY + kIdH;
    if (g_armed > 0 && InterlockedDecrement(&g_armed) >= 0) {
        EnterCriticalSection(&g_lock);
        full = (int)g_full.size(); g_full.push_back(new Full{ d.BufferDesc.Width, d.BufferDesc.Height, d.BufferDesc.Format, {} });
        LeaveCriticalSection(&g_lock);
    }
    e->full = full;
    ID3D11Device* d11 = nullptr;
    if (s->q) {
        e->api = 12;
        if (!s->c12) { s->c12 = new Cap12(); s->c12->bad = !s->c12->init(s->q); if (s->c12->bad) printf("capture: D3D12 copy objects refused\n"); }
        IDXGISwapChain3* s3 = nullptr; ID3D12Resource* bb = nullptr;
        if (fits && !s->c12->bad && SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&s3)) &&
            SUCCEEDED(sc->GetBuffer(s3->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&bb))) s->c12->copy(bb, &e->id, full, idX, idY);
        Drop(bb); Drop(s3);
    } else if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&d11))) {
        e->api = 11;
        ID3D11DeviceContext* c = nullptr; d11->GetImmediateContext(&c); ID3D11Texture2D* bb = nullptr;
        if (fits && SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) {
            g_ringPresent.copy(d11, c, bb, d.BufferDesc.Format, &e->id);
            if (full >= 0) {
                D3D11_TEXTURE2D_DESC td; bb->GetDesc(&td); td.BindFlags = td.MiscFlags = 0; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                ID3D11Texture2D* t = nullptr; if (SUCCEEDED(d11->CreateTexture2D(&td, nullptr, &t))) { c->CopyResource(t, bb); g_pend11.push_back({ t, full }); }
            }
        }
        Drop(bb); Drop(c); Drop(d11);
    }
    e->t0 = Now();
    return e;
}
static void AfterPresent(IDXGISwapChain* sc, Ev* e, HRESULT hr)
{
    if (!e) return;
    e->t1 = Now(); UINT pc = 0; sc->GetLastPresentCount(&pc); e->pc = pc; e->hr = hr;
    IUnknown* old = nullptr;
    EnterCriticalSection(&g_lock); if (g_mainSc != sc && FindSc(sc)) { old = (IUnknown*)g_mainSc; sc->AddRef(); g_mainSc = sc; } LeaveCriticalSection(&g_lock);
    if (old) g_oRelease(old);
}
static HRESULT STDMETHODCALLTYPE W_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    if (t_in || (flags & DXGI_PRESENT_TEST)) return g_oPresent(sc, sync, flags);
    ++t_in; Ev* e = BeforePresent(sc, sync, flags); HRESULT r = g_oPresent(sc, sync, flags); AfterPresent(sc, e, r); --t_in; return r;
}
static HRESULT STDMETHODCALLTYPE W_Present1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp)
{
    if (t_in || (flags & DXGI_PRESENT_TEST)) return g_oPresent1(sc, sync, flags, pp);
    ++t_in; Ev* e = BeforePresent(sc, sync, flags); HRESULT r = g_oPresent1(sc, sync, flags, pp); AfterPresent(sc, e, r); --t_in; return r;
}
// Attached to every swap chain as private data: dxgi drops it when the swap chain really goes away, whoever held the last
// reference and on whichever thread (RTSS keeps the back buffers through D3D11On12 a little longer than the program).
static const GUID kGoneId = { 0x6f1c2a55, 0x3b1e, 0x4d0a, { 0x9c, 0x41, 0x52, 0x07, 0x1f, 0xe2, 0x8b, 0x33 } };
struct Gone final : IUnknown {
    LONG refs = 1; void* p; explicit Gone(void* sc) : p(sc) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** o) override { if (r != __uuidof(IUnknown)) { *o = nullptr; return E_NOINTERFACE; } *o = this; AddRef(); return S_OK; }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const LONG n = InterlockedDecrement(&refs); if (n) return (ULONG)n;
        EnterCriticalSection(&g_lock);
        for (auto s = g_scs.begin(); s != g_scs.end(); ++s) if (s->p == p) {
            if (s->c12) { s->c12->close(); delete s->c12; }
            Drop(s->q); g_scs.erase(s); break;
        }
        LeaveCriticalSection(&g_lock); delete this; return 0;
    }
};
// The statistics thread's reference must not keep a swap chain alive (the window could get no new one): given up as soon
// as at most it and one overlay may still hold the swap chain; the next Present takes it again.
static void DropMain(void* only)
{
    IUnknown* u = nullptr;
    EnterCriticalSection(&g_lock); if (g_mainSc && (!only || g_mainSc == only)) { u = (IUnknown*)g_mainSc; g_mainSc = nullptr; } LeaveCriticalSection(&g_lock);
    if (u) g_oRelease(u);
}
static ULONG STDMETHODCALLTYPE W_Release(IUnknown* u)
{
    const ULONG r = g_oRelease(u); if (r && r <= 2) { DropMain(u); }
    return r;
}
static HRESULT STDMETHODCALLTYPE W_Create(IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* o, IDXGISwapChain1** out)
{
    HRESULT r = g_oCreate(f, dev, w, d, fd, o, out);
    if (SUCCEEDED(r) && out && *out) {
        ID3D12CommandQueue* q = nullptr; dev->QueryInterface(__uuidof(ID3D12CommandQueue), (void**)&q);
        const bool over = g_wnd && w != g_wnd && GetAncestor(w, GA_ROOT) == g_wnd; // a window of the mod's own over the test window counts as the test window
        EnterCriticalSection(&g_lock);
        g_scs.push_back({ *out, ++g_scSerial, over ? g_wnd : w, q, nullptr });
        Gone* gone = new Gone(*out); (*out)->SetPrivateDataInterface(kGoneId, gone); gone->Release();
        char b[160]; snprintf(b, sizeof(b), "#%d %s %ux%u fmt %d buffers %u effect %d flags 0x%X%s", g_scSerial, q ? "D3D12" : "D3D11", d->Width, d->Height, (int)d->Format, d->BufferCount, (int)d->SwapEffect, d->Flags, w == g_wnd ? "" : over ? " (window over it)" : " (other window)");
        g_scLog.push_back(b);
        LeaveCriticalSection(&g_lock);
        printf("swap chain %s\n", b);
    }
    return r;
}
static void Patch(void** at, void* to, void** orig)
{
    if (*at == to) return;
    if (*orig && *orig != *at) printf("NOTE: D3D11 and D3D12 swap chains use different functions, the later one is watched\n");
    *orig = *at; DWORD old; VirtualProtect(at, 8, PAGE_READWRITE, &old); *at = to; VirtualProtect(at, 8, old, &old);
}

// Before the game-style device exists: find dxgi's class vtables through throwaway swap chains made past the mod's
// import hooks and put the watchers there. The mod's private vtable copies are made from these, so they chain to them.
static IDXGIAdapter1* PickAdapter(IDXGIFactory1* f)
{
    char want[64] = ""; GetEnvironmentVariableA("FAKE_ADAPTER", want, sizeof(want));
    IDXGIAdapter1 *a = nullptr, *best = nullptr; SIZE_T mem = 0;
    for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d{}; a->GetDesc1(&d); char name[128]; WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof(name), nullptr, nullptr);
        if ((want[0] ? strstr(name, want) != nullptr : true) && d.DedicatedVideoMemory > mem && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) { Drop(best); best = a; mem = d.DedicatedVideoMemory; } else a->Release();
    }
    return best;
}
static char g_gpu[128] = "?";
static LUID g_luid{};
static void InstallWatchers()
{
    InitializeCriticalSection(&g_lock); g_ev = (Ev*)calloc(kMaxEv, sizeof(Ev));
    HMODULE dx = LoadLibraryA("dxgi.dll"), d3 = LoadLibraryA("d3d11.dll"), d12 = LoadLibraryA("d3d12.dll");
    auto cf = (HRESULT(WINAPI*)(UINT, REFIID, void**))GetProcAddress(dx, "CreateDXGIFactory2");
    auto cd = (decltype(&D3D11CreateDevice))GetProcAddress(d3, "D3D11CreateDevice");
    auto cd12 = d12 ? (decltype(&D3D12CreateDevice))GetProcAddress(d12, "D3D12CreateDevice") : nullptr;
    IDXGIFactory2* f = nullptr; CHECK(cf(0, __uuidof(IDXGIFactory2), (void**)&f));
    IDXGIAdapter1* a = PickAdapter(f); if (!a) { printf("FAILED: no matching GPU\n"); ExitProcess(3); }
    DXGI_ADAPTER_DESC1 ad{}; a->GetDesc1(&ad); g_luid = ad.AdapterLuid; WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, g_gpu, sizeof(g_gpu), nullptr, nullptr);
    HWND w = CreateWindowExW(0, L"STATIC", L"probe", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
    DXGI_SWAP_CHAIN_DESC1 d{}; d.Width = d.Height = 64; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1; d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* c = nullptr; CHECK(cd(a, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &c));
    IDXGISwapChain1* sc = nullptr; CHECK(f->CreateSwapChainForHwnd(dev, w, &d, nullptr, nullptr, &sc));
    void** vt = *(void***)sc; sc->Release(); c->ClearState(); c->Flush(); c->Release(); dev->Release();
    void** vt12 = nullptr;
    ID3D12Device* dv = nullptr;
    if (cd12 && SUCCEEDED(cd12(a, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&dv))) {
        ID3D12CommandQueue* q = nullptr; D3D12_COMMAND_QUEUE_DESC qd{}; dv->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&q);
        HWND w2 = CreateWindowExW(0, L"STATIC", L"probe", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
        if (q && SUCCEEDED(f->CreateSwapChainForHwnd(q, w2, &d, nullptr, nullptr, &sc))) { vt12 = *(void***)sc; sc->Release(); }
        Drop(q); dv->Release(); DestroyWindow(w2);
    }
    for (void** v : { vt, vt12 }) if (v) { Patch(&v[2], (void*)&W_Release, (void**)&g_oRelease); Patch(&v[8], (void*)&W_Present, (void**)&g_oPresent); Patch(&v[22], (void*)&W_Present1, (void**)&g_oPresent1); }
    void** fv = *(void***)f; Patch(&fv[15], (void*)&W_Create, (void**)&g_oCreate);
    DestroyWindow(w); a->Release(); f->Release();
    printf("GPU %s, D3D12 swap chains %s\n", g_gpu, !vt12 ? "not available" : vt12 == vt ? "share dxgi's class with D3D11" : "have their own class");
}

// Which picture is on the screen and since when: DXGI frame statistics, read about every 0.5 ms.
struct Shown { int sc; UINT pc, presentRefresh, syncRefresh; LONGLONG syncQpc; };
static std::vector<Shown> g_shown; static volatile LONG g_statRun = 1; static HRESULT g_statHr = E_PENDING; static LONG g_statDisjoint = 0;
static DWORD WINAPI StatThread(LPVOID)
{
    HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    UINT last = 0; void* lastSc = nullptr;
    while (g_statRun) {
        LARGE_INTEGER d; d.QuadPart = -5000; if (t) { SetWaitableTimer(t, &d, 0, nullptr, nullptr, FALSE); WaitForSingleObject(t, 10); } else Sleep(1);
        // Not under the lock: DXGI calls Gone::Release with a lock of its own held, and that one wants ours.
        EnterCriticalSection(&g_lock); IDXGISwapChain* sc = (IDXGISwapChain*)g_mainSc; if (sc) sc->AddRef(); const Sc* const x = sc ? FindSc(sc) : nullptr; const int serial = x ? x->serial : 0; LeaveCriticalSection(&g_lock);
        if (sc) {
            DXGI_FRAME_STATISTICS s{}; const HRESULT h = sc->GetFrameStatistics(&s);
            if (h == DXGI_ERROR_FRAME_STATISTICS_DISJOINT) ++g_statDisjoint;
            if (SUCCEEDED(h)) { g_statHr = h; if (s.PresentCount && (s.PresentCount != last || sc != lastSc)) { g_shown.push_back({ serial, s.PresentCount, s.PresentRefreshCount, s.SyncRefreshCount, s.SyncQPCTime.QuadPart }); last = s.PresentCount; lastSc = sc; } }
            else if (FAILED(g_statHr)) g_statHr = h;
            g_oRelease(sc);
        }
    }
    if (t) CloseHandle(t);
    return 0;
}

// GPU time of this whole process (every queue, also a generator's own D3D12 queue) and of all other programs, from
// Windows' "GPU Engine" counters. Read every 0.25 s, so programs that come and go in between are counted too; the
// desktop compositor is left out (it works for this window). Other programs' processor use is noted as well.
struct GpuUse { bool ok; double ms3d, msCompute, msCopy, msOther, foreign, cpuBusy, cpuAll; };
static GpuUse g_use{}; static CRITICAL_SECTION g_useLock; static volatile LONG g_useRun = 1, g_useReads = 0; static HANDLE g_useThread = nullptr;
static DWORD WINAPI UseThread(LPVOID)
{
    PDH_HQUERY q = nullptr; PDH_HCOUNTER c = nullptr; wchar_t own[32]; swprintf(own, 32, L"pid_%lu_", GetCurrentProcessId());
    if (PdhOpenQueryW(nullptr, 0, &q) || PdhAddEnglishCounterW(q, L"\\GPU Engine(*)\\Running Time", 0, &c)) { InterlockedExchange(&g_useReads, 1000); return 0; }
    std::vector<std::wstring> dwm; std::map<std::wstring, double> was; std::vector<uint8_t> b; ULONGLONG ownCpu = 0, idle0 = 0, all0 = 0;
    { HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); PROCESSENTRY32W e{ sizeof(e) }; for (BOOL k = Process32FirstW(s, &e); k; k = Process32NextW(s, &e)) if (!_wcsicmp(e.szExeFile, L"dwm.exe")) dwm.push_back(L"pid_" + std::to_wstring(e.th32ProcessID) + L"_"); CloseHandle(s); }
    for (bool first = true; g_useRun; first = false) {
        DWORD size = 0, n = 0; if (PdhCollectQueryData(q)) break;
        PdhGetRawCounterArrayW(c, &size, &n, nullptr); b.resize(size + 4096); size = (DWORD)b.size(); auto* it = (PDH_RAW_COUNTER_ITEM_W*)b.data();
        if (!PdhGetRawCounterArrayW(c, &size, &n, it)) {
            GpuUse d{};
            for (DWORD i = 0; i < n; ++i) {
                const double ms = (double)it[i].RawValue.FirstValue / 1e4; const std::wstring s = it[i].szName; auto old = was.find(s); const double add = old != was.end() ? ms - old->second : first ? 0 : ms; was[s] = ms;
                const bool mine = !s.compare(0, wcslen(own), own); bool desk = false; for (auto& w : dwm) desk |= !s.compare(0, w.size(), w);
                if (mine) d.ok = true;
                if (desk || add <= 0) continue;
                const bool draw = s.find(L"engtype_3D") != s.npos, comp = s.find(L"engtype_Compute") != s.npos;
                if (!mine) { if (draw || comp) d.foreign += add; } else (draw ? d.ms3d : comp ? d.msCompute : s.find(L"engtype_Copy") != s.npos ? d.msCopy : d.msOther) += add;
            }
            auto u64 = [](FILETIME f) { return (ULONGLONG)f.dwHighDateTime << 32 | f.dwLowDateTime; }; FILETIME id, kr, us, x, y, pk, pu; GetSystemTimes(&id, &kr, &us); GetProcessTimes(GetCurrentProcess(), &x, &y, &pk, &pu);
            const ULONGLONG o = u64(pk) + u64(pu), al = u64(kr) + u64(us), idl = u64(id); if (!first) { d.cpuAll = (double)(al - all0); d.cpuBusy = d.cpuAll - (double)(idl - idle0) - (double)(o - ownCpu); } ownCpu = o; all0 = al; idle0 = idl;
            EnterCriticalSection(&g_useLock); g_use.ok |= d.ok; g_use.ms3d += d.ms3d; g_use.msCompute += d.msCompute; g_use.msCopy += d.msCopy; g_use.msOther += d.msOther; g_use.foreign += d.foreign; g_use.cpuBusy += d.cpuBusy; g_use.cpuAll += d.cpuAll; LeaveCriticalSection(&g_useLock);
        }
        InterlockedIncrement(&g_useReads); const LONG want = g_useReads; for (int i = 0; i < 25 && g_useRun && g_useReads == want; ++i) Sleep(10);
    }
    PdhCloseQuery(q); InterlockedExchange(&g_useReads, 1000000); return 0;
}
static GpuUse ReadGpuUse() // waits for a reading that began after the call
{
    if (!g_useThread) { InitializeCriticalSection(&g_useLock); g_useThread = CreateThread(nullptr, 0, UseThread, nullptr, 0, nullptr); }
    const LONG n = g_useReads; while (g_useReads < n + 2) Sleep(1);
    EnterCriticalSection(&g_useLock); const GpuUse u = g_use; LeaveCriticalSection(&g_useLock); return u;
}
static void StopGpuUse() { if (g_useThread) { InterlockedExchange(&g_useRun, 0); WaitForSingleObject(g_useThread, 3000); CloseHandle(g_useThread); g_useThread = nullptr; } }

// ---------------------------------------------------------------- the scene
static const char* kHlsl = R"(
cbuffer Scene : register(b1) {
    float4 cam0, cam1;   // xyz, yaw: now / one frame earlier
    float4 size;         // picture w, h, jitter in pixels (y down): this pixel shows the point at p + jitter
    float4 proj;         // P00, P11, P22, P23
    float4 par;          // samples per axis, extra load, 0, 0
    float4 obj0[4], obj1[4]; // moving things: xyz, radius
};
Texture2D<float4> tCol : register(t0); Texture2D<float4> tHis : register(t1);
Texture2D<float>  tZ0  : register(t2); Texture2D<float>  tZ1  : register(t3);
Texture2D<float2> tMv  : register(t4); Texture2D<float4> tTup : register(t8);
SamplerState smp : register(s0);
float4 VS(uint id : SV_VertexID) : SV_Position { float2 uv = float2((id << 1) & 2, id & 2); return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); }

float3 Rot(float3 v, float yaw) { float s, c; sincos(yaw, s, c); return float3(c * v.x + s * v.z, v.y, -s * v.x + c * v.z); }
float2 Project(float3 p, float4 cam) { float3 v = Rot(p - cam.xyz, -cam.w); return float2(proj.x * v.x / -v.z * 0.5 + 0.5, 0.5 - proj.y * v.y / -v.z * 0.5) * size.xy; }
float Soft(float s, float k) { return saturate(0.5 + s * k); }
struct Hit { float d; float3 c; int o; float3 p; };
Hit Trace(float2 q)
{
    float2 n = q / size.xy * 2 - 1; float3 r = Rot(float3(n.x / proj.x, -n.y / proj.y, -1), cam0.w), e = cam0.xyz; // the ray's length is the view depth
    Hit h; h.d = (-40 - e.z) / min(r.z, -1e-4); h.o = -1; h.p = e + r * h.d;
    float2 w = h.p.xy;                                                        // back wall: large tiles with joints and a few signs
    float tile = Soft(sin(w.x * 1.57) * sin(w.y * 1.57), 3.0), joint = saturate(abs(frac(w.x * 0.5) - 0.5) * 24 - 0.6) * saturate(abs(frac(w.y * 0.5) - 0.5) * 24 - 0.6);
    h.c = lerp(float3(0.30, 0.38, 0.52), float3(0.42, 0.50, 0.62), tile) * lerp(0.55, 1.0, joint) + 0.16 * sin(w.x * 0.31) * sin(w.y * 0.23 + 1);
    if (r.y < 0) { float d = -e.y / r.y; if (d < h.d) {                        // floor
        h.d = d; h.p = e + r * d; float2 g = h.p.xz; float k = 8.0 / (1 + d * d * 0.04);
        float a = Soft(sin(g.x * 3.14159) * sin(g.y * 3.14159), k), b = Soft(sin(g.x * 14) * sin(g.y * 14), 2.0 / (1 + d * d * 0.05));
        h.c = lerp(float3(0.26, 0.30, 0.20), float3(0.62, 0.56, 0.40), a) * lerp(0.8, 1.1, b); } }
    [loop] for (int i = -5; i <= 5; ++i) {                                     // posts: parallax against the wall
        float2 lo = float2(i * 3.0 - 0.17, -12.17), hi = lo + 0.34, a = (lo - e.xz) / r.xz, b = (hi - e.xz) / r.xz, mn = min(a, b), mx = max(a, b);
        float d = max(mn.x, mn.y); if (d > 0 && d < min(mx.x, mx.y) && d < h.d) { h.d = d; h.p = e + r * d;
            h.c = lerp(float3(0.85, 0.52, 0.12), float3(0.16, 0.14, 0.13), Soft(sin(h.p.y * 5 + h.p.x * 6), 5)) * (mn.x > mn.y ? 0.6 : 1.0); } }
    [loop] for (int j = 0; j < 3; ++j) {                                       // moving balls
        float3 oc = e - obj0[j].xyz; float A = dot(r, r), B = dot(oc, r), C = dot(oc, oc) - obj0[j].w * obj0[j].w, D = B * B - A * C;
        if (D > 0) { float d = (-B - sqrt(D)) / A; if (d > 0 && d < h.d) { h.d = d; h.o = j; h.p = e + r * d; float3 nn = (h.p - obj0[j].xyz) / obj0[j].w;
            float3 base = j == 0 ? float3(0.9, 0.25, 0.2) : j == 1 ? float3(0.2, 0.75, 0.35) : float3(0.75, 0.3, 0.85);
            h.c = lerp(base, 0.9, Soft(sin(nn.y * 9 + nn.x * 5), 4) * 0.8) * (0.45 + 0.55 * saturate(dot(nn, float3(0.4, 0.75, 0.53)))); } } }
    { float3 lo = obj0[3].xyz - float3(0.45, 0.9, 0.3), hi = obj0[3].xyz + float3(0.45, 0.9, 0.3), a = (lo - e) / r, b = (hi - e) / r, mn = min(a, b), mx = max(a, b);
      float d = max(mn.x, max(mn.y, mn.z)); if (d > 0 && d < min(mx.x, min(mx.y, mx.z)) && d < h.d) { h.d = d; h.o = 3; h.p = e + r * d; float3 l = h.p - lo; // a walking figure
        h.c = lerp(float3(0.15, 0.25, 0.75), float3(0.95, 0.9, 0.75), Soft(sin(l.x * 21) * sin(l.y * 14), 3)) * (mn.x > mn.z ? 0.6 : 1.0); } }
    return h;
}
struct G { float4 c : SV_Target0; float2 mv : SV_Target1; float z : SV_Depth; };
G PSScene(float4 p : SV_Position)
{
    float2 q = p.xy + size.zw; Hit h = Trace(q); G o; o.c = float4(saturate(h.c), 1);
    float3 was = h.o < 0 ? h.p : h.p - obj0[h.o].xyz + obj1[h.o].xyz;
    o.mv = (q - Project(was, cam1)) / size.xy;                                // UV, previous place = place - mv (the game's convention)
    o.z = (proj.z * -h.d + proj.w) / h.d;                                      // the game's depth curve: near 0.1, far 30000
    float x = 0; [loop] for (int i = 0; i < (int)par.y; ++i) x += sin(x + i + p.x); if (x > 1e9) o.c = 0; // extra GPU load
    return o;
}
float4 PSTruth(float4 p : SV_Position) : SV_Target // the same scene at output size, many samples per pixel
{
    float3 s = 0; const int n = (int)par.x;
    [loop] for (int y = 0; y < n; ++y) [loop] for (int x = 0; x < n; ++x) s += saturate(Trace(p.xy - 0.5 + (float2(x, y) + 0.5) / n).c);
    return float4(s / (n * n), 1);
}
struct O { float4 a : SV_Target0; float4 b : SV_Target1; };
O PSTaa(float4 p : SV_Position) { int3 c = int3(p.xy, 0); O o; o.a = tHis.Load(c) * 0 + tZ0.Load(c) * 0 + tZ1.Load(c) * 0 + float4(tMv.Load(c), 0, 0) * 0; o.b = tCol.Load(c); return o; }
float4 PSTup(float4 p : SV_Position) : SV_Target { return tTup.SampleLevel(smp, p.xy / size.xy, 0); }
// The scene behind the quest text, as the real game shows it (measured): a shrunk copy, half size at the panel's edges, nearly a quarter in the
// middle, a little darker. par: the panel, x y w h.
float3 Four(float2 c) { return tCol.SampleLevel(smp, c / size.xy, 0).rgb; } // at a corner of four pixels: their mean
float4 PSPanel(float4 p : SV_Position) : SV_Target
{
    float2 a = p.xy / 2 - 0.5, b = p.xy / 4 - 0.5, i = floor(a), j = floor(b), f = a - i, g = b - j; float3 h = 0, q = 0;
    [unroll] for (int y = 0; y < 2; ++y) [unroll] for (int x = 0; x < 2; ++x) h += (x ? f.x : 1 - f.x) * (y ? f.y : 1 - f.y) * Four((i + float2(x, y)) * 2 + 1);
    float4 wx = ((1 - g.x) * float4(1, 2, 1, 0) + g.x * float4(0, 1, 2, 1)) / 4, wy = ((1 - g.y) * float4(1, 2, 1, 0) + g.y * float4(0, 1, 2, 1)) / 4;
    [unroll] for (int v = 0; v < 4; ++v) [unroll] for (int u = 0; u < 4; ++u) { float2 o = (j + float2(u, v) - 1) * 4;
        q += wx[u] * wy[v] * (Four(o + float2(1, 1)) + Four(o + float2(3, 1)) + Four(o + float2(1, 3)) + Four(o + float2(3, 3))) / 4; }
    float2 c = (p.xy - par.xy) / par.zw * 2 - 1; return float4(lerp(h, q, 0.9 * (1 - c.x * c.x) * (1 - c.y * c.y)) * 0.92, 1);
}
float4 PSBlend(float4 p : SV_Position) : SV_Target { int3 c = int3(p.xy, 0); return (tCol.Load(c) + tHis.Load(c)) * 0.5; }

// HUD: rectangles and glyphs from an atlas, colours premultiplied
struct Q { float4 r, uv, c; };
StructuredBuffer<Q> quads : register(t0); Texture2D<float> atlas : register(t1);
cbuffer Hud : register(b2) { float4 hudSize; };
struct V { float4 p : SV_Position; float2 uv : UV; nointerpolation float4 c : COL; nointerpolation float solid : SOLID; };
V VSHud(uint v : SV_VertexID, uint i : SV_InstanceID)
{
    Q q = quads[i]; float2 k = float2(v & 1, v >> 1); V o; float2 p = q.r.xy + k * q.r.zw;
    o.p = float4(p / hudSize.xy * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = q.uv.xy + k * q.r.zw; o.c = q.c; o.solid = q.uv.z; return o;
}
float4 PSHud(V i) : SV_Target { return i.c * (i.solid > 0 ? 1 : atlas.Load(int3(i.uv, 0))); }
)";
static ID3DBlob* Compile(const char* entry, const char* target)
{
    ID3DBlob *b = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kHlsl, strlen(kHlsl), "fg_scene", nullptr, nullptr, entry, target, 0, 0, &b, &err))) { printf("FAILED: shader %s: %s\n", entry, err ? (const char*)err->GetBufferPointer() : "?"); ExitProcess(3); }
    Drop(err); return b;
}

static const float kFovP11 = 2.1445f, kNear = 0.1f, kFar = 30000.0f, kPi = 3.14159265f;
struct SceneCb { float cam0[4], cam1[4], size[4], proj[4], par[4], obj0[4][4], obj1[4][4]; };
struct Pose { float cam[4], obj[4][4]; };
static Pose PoseAt(double t) // t in frames; the turn is fastest at t = 240, slowest at t = 200
{
    Pose p{}; const float f = (float)t;
    p.cam[0] = 2.0f * sinf(f * 2 * kPi / 230); p.cam[1] = 2.0f; p.cam[2] = 0; p.cam[3] = 0.60f * sinf(f * 2 * kPi / 160);
    const float o[4][4] = { { 4.5f * sinf(f * 0.021f), 1.3f, -9.0f, 1.1f }, { 1.8f, 2.0f + 1.1f * sinf(f * 0.05f), -6.5f, 0.55f },
                            { -7.0f * sinf(f * 0.017f + 1), 3.5f, -16.0f, 1.4f }, { -3.2f * sinf(f * 0.015f + 2), 0.9f, -7.5f, 0 } };
    memcpy(p.obj, o, sizeof(o)); return p;
}
static void ToPixel(const Pose& p, const float* w, UINT W, UINT H, float* out)
{
    const float d[3] = { w[0] - p.cam[0], w[1] - p.cam[1], w[2] - p.cam[2] }, c = cosf(-p.cam[3]), s = sinf(-p.cam[3]);
    const float x = c * d[0] + s * d[2], y = d[1], z = -s * d[0] + c * d[2];
    out[0] = (kFovP11 * H / W * x / -z * 0.5f + 0.5f) * W; out[1] = (0.5f - kFovP11 * y / -z * 0.5f) * H;
}
static SceneCb MakeCb(double t, double tPrev, UINT w, UINT h, float jx, float jy, int spp, int load)
{
    const Pose a = PoseAt(t), b = PoseAt(tPrev); SceneCb c{};
    memcpy(c.cam0, a.cam, 16); memcpy(c.cam1, b.cam, 16); memcpy(c.obj0, a.obj, 64); memcpy(c.obj1, b.obj, 64);
    c.size[0] = (float)w; c.size[1] = (float)h; c.size[2] = jx; c.size[3] = -jy;
    c.proj[0] = kFovP11 * h / w; c.proj[1] = kFovP11; c.proj[2] = kFar / (kNear - kFar); c.proj[3] = kNear * kFar / (kNear - kFar);
    c.par[0] = (float)spp; c.par[1] = (float)load; return c;
}
static float HaltonF(int i, int b) { float f = 1, r = 0; while (i) { f /= b; r += f * (i % b); i /= b; } return r; }

// ---------------------------------------------------------------- HUD
struct Quad { float r[4], uv[4], c[4]; };
struct Box { int id, x, y, w, h; };
enum { kHudStatic = 1, kHudMoving = 2, kHudCode = 4, kHudAll = 7 };
static const int kAtlas = 1024, kCell[2] = { 32, 64 };
static int g_glyphW[2]; // glyph advance of the small and the large font
static ID3D11ShaderResourceView* MakeAtlas(ID3D11Device* dev)
{
    BITMAPINFO bi{}; bi.bmiHeader = { sizeof(BITMAPINFOHEADER), kAtlas, -kAtlas, 1, 32, BI_RGB }; void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr); HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0); SelectObject(dc, bm);
    SetTextColor(dc, RGB(255, 255, 255)); SetBkMode(dc, TRANSPARENT);
    for (int k = 0; k < 2; ++k) { // rows 0..: small font (15 px), from y 256: large bold font (40 px)
        HFONT f = CreateFontW(k ? -40 : -15, 0, 0, 0, k ? FW_BOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, FIXED_PITCH, L"Consolas");
        HGDIOBJ old = SelectObject(dc, f); TEXTMETRICW tm; GetTextMetricsW(dc, &tm); g_glyphW[k] = tm.tmAveCharWidth;
        for (int c = 32; c < 127; ++c) { const wchar_t s = (wchar_t)c; const int i = c - 32, n = kAtlas / kCell[k]; TextOutW(dc, i % n * kCell[k] + 2, (k ? 256 : 0) + i / n * kCell[k] + 2, &s, 1); }
        SelectObject(dc, old); DeleteObject(f);
    }
    GdiFlush(); std::vector<uint8_t> px((size_t)kAtlas * kAtlas); for (size_t i = 0; i < px.size(); ++i) px[i] = ((uint8_t*)bits)[i * 4 + 1];
    DeleteDC(dc); DeleteObject(bm);
    D3D11_TEXTURE2D_DESC t{}; t.Width = t.Height = kAtlas; t.MipLevels = t.ArraySize = 1; t.Format = DXGI_FORMAT_R8_UNORM; t.SampleDesc.Count = 1; t.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA sd{ px.data(), (UINT)kAtlas, 0 }; ID3D11Texture2D* x = nullptr; ID3D11ShaderResourceView* v = nullptr;
    CHECK(dev->CreateTexture2D(&t, &sd, &x)); CHECK(dev->CreateShaderResourceView(x, nullptr, &v)); x->Release(); return v;
}
static void Rect(std::vector<Quad>& q, float x, float y, float w, float h, float r, float g, float b, float a) { q.push_back({ { x, y, w, h }, { 0, 0, 1, 0 }, { r * a, g * a, b * a, a } }); }
static void Text(std::vector<Quad>& q, int font, int x, int y, const char* s, float r, float g, float b, bool outline)
{
    const int cell = kCell[font], n = kAtlas / cell, gw = g_glyphW[font];
    for (int pass = outline ? 0 : 8; pass < 9; ++pass) {
        static const int off[9][2] = { { -1, -1 }, { 0, -1 }, { 1, -1 }, { -1, 0 }, { 1, 0 }, { -1, 1 }, { 0, 1 }, { 1, 1 }, { 0, 0 } }; const int d = font ? 2 : 1;
        int cx = x; for (const char* p = s; *p; ++p, cx += gw) { const int i = *p - 32; if (i <= 0) continue;
            Quad k{ { (float)(cx - 2 + off[pass][0] * d), (float)(y - 2 + off[pass][1] * d), (float)gw + 4, (float)cell - 8 }, { (float)(i % n * cell), (float)((font ? 256 : 0) + i / n * cell), 0, 0 }, { 0, 0, 0, 1 } };
            if (pass == 8) { k.c[0] = r; k.c[1] = g; k.c[2] = b; } q.push_back(k); }
    }
}
// panel=1: a panel with a blurred scene behind it, like the game's quest text
static bool g_panel = false;
static D3D11_RECT PanelRect(UINT W, UINT H) { const LONG x = (LONG)(W * 0.76f), y = (LONG)(H * 0.23f); return { x, y, x + (LONG)(W * 0.22f), y + (LONG)(H * 0.28f) }; }
// The HUD at moment m: fixed parts (small text on a see-through panel, bars, map frame, crosshair), moving parts
// (damage numbers rising 2 px per half step, a name tag that follows a ball), and the bar code with m.
static void BuildHud(int m, UINT W, UINT H, int parts, std::vector<Quad>& q, std::vector<Box>* boxes)
{
    q.clear();
    if (parts & kHudStatic) {
        const int x = 40, y = (int)H - 260; Rect(q, (float)x - 12, (float)y - 12, 430, 212, 0.02f, 0.03f, 0.06f, 0.55f);
        static const char* kText[10] = { "Party  Lv 100   HP 45,000 / 45,000", "Katalina   Guard +35%   12.4 s", "Rackam     Attack +20%   8.1 s", "Io         Stout Heart   3.7 s",
            "Link gauge 87%   Chain burst ready", "[F] Dodge  [Q] Guard  [E] Link", "Quest: Assault Formation! 04:31", "Objective 3/5: defeat the golem", "iIl1|!  .,:;  0O8B  {}[]()  @#&%", "abcdefghijklmnopqrstuvwxyz 0123456789" };
        for (int i = 0; i < 10; ++i) Text(q, 0, x, y + i * 19, kText[i], i == 6 ? 1.0f : 0.92f, i == 6 ? 0.85f : 0.94f, i == 6 ? 0.3f : 0.96f, false);
        for (int i = 0; i < 4; ++i) { Rect(q, 40, 40 + i * 26.0f, 304, 16, 0, 0, 0, 1); Rect(q, 42, 42 + i * 26.0f, 300.0f - i * 55, 12, i ? 0.25f : 0.9f, i ? 0.85f : 0.3f, 0.3f, 1); }
        const float mx = (float)W - 260, my = 40; Rect(q, mx, my, 220, 2, 1, 1, 1, 1); Rect(q, mx, my + 218, 220, 2, 1, 1, 1, 1); Rect(q, mx, my, 2, 220, 1, 1, 1, 1); Rect(q, mx + 218, my, 2, 220, 1, 1, 1, 1);
        Text(q, 0, (int)W - 250, 270, "Zegagrande Plains", 1, 1, 1, true); Text(q, 1, (int)W - 420, (int)H - 90, "x3 CHAIN", 1, 0.8f, 0.2f, true);
        const float cx = W / 2.0f, cy = H / 2.0f; Rect(q, cx - 14, cy, 10, 1, 1, 1, 1, 1); Rect(q, cx + 5, cy, 10, 1, 1, 1, 1, 1); Rect(q, cx, cy - 14, 1, 10, 1, 1, 1, 1); Rect(q, cx, cy + 5, 1, 10, 1, 1, 1, 1);
    }
    if (parts & kHudStatic && g_panel) { const D3D11_RECT r = PanelRect(W, H); Text(q, 0, r.left + 24, r.top + 24, "Defeat the stone golem", 1, 0.85f, 0.4f, false); Text(q, 1, r.left + 24, r.top + 60, "Quest 3/5", 1, 1, 1, true); }
    if (parts & kHudMoving) {
        for (int i = 0; i < 6; ++i) { // a number lives 80 half steps
            const int age = (m + i * 27) % 80, born = (m + i * 27) / 80; char s[16]; snprintf(s, sizeof(s), "%d", 1000 + (born * 7919 + i * 1543) % 98999);
            const int x = (int)(W * (0.30f + 0.075f * i)) + (i & 1 ? age : -age), y = (int)(H * (0.55f - 0.04f * (i % 3))) - 2 * age;
            if (age >= 78 || age < 2) continue;  // born and gone between frames: not judged
            Text(q, 1, x, y, s, 1, i & 1 ? 0.95f : 0.55f, i & 1 ? 0.85f : 0.15f, true); if (boxes) boxes->push_back({ i, x - 4, y - 4, (int)strlen(s) * g_glyphW[1] + 8, 52 });
        }
        const Pose p = PoseAt(m * 0.5); float w[3] = { p.obj[0][0], p.obj[0][1] + p.obj[0][3] + 0.25f, p.obj[0][2] }, at[2]; ToPixel(p, w, W, H, at);
        const int tx = (int)floorf(at[0]) - 40, ty = (int)floorf(at[1]) - 20; Text(q, 0, tx, ty, "Slime Lv 42", 1, 1, 1, true); if (boxes) boxes->push_back({ 9, tx - 4, ty - 4, 11 * g_glyphW[0] + 8, 28 });
    }
    if (parts & kHudCode) { const uint32_t v = EncodeBars(m); for (int i = 0; i < 32; ++i) { const float c = v >> (31 - i) & 1 ? 1.0f : 0.0f; Rect(q, (float)g_idX + i * 8, (float)g_idY, 8, 8, c, c, c, 1); } }
}

// ---------------------------------------------------------------- the "game"
struct GameFrame { int m; LONGLONG input, present0, present1; IdData id; HRESULT hr; int realFull; };
static std::vector<GameFrame*> g_frames;
struct Game {
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; ID3D11DeviceContext1* rec = nullptr; IDXGISwapChain1* sc = nullptr; HANDLE waitable = nullptr;
    UINT W = 0, H = 0, RW = 0, RH = 0; int renderPct = 50; HANDLE execGo = nullptr, execDone = nullptr; ID3D11CommandList* execList = nullptr; int load = 0, sync = 0, step = 2; UINT flags = ArgI("waitable", 1) ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0; /* 0x40 as in the game; with it Windows refuses exclusive full screen */ LONG waitTimeouts = 0; int seq = 0;
    ID3D11Texture2D *col = nullptr, *his = nullptr, *his2 = nullptr, *z0 = nullptr, *z1 = nullptr, *mot = nullptr, *B = nullptr, *C = nullptr, *Cprev = nullptr, *X = nullptr;
    ID3D11RenderTargetView *rCol = nullptr, *rMot = nullptr, *rHis2 = nullptr, *rB = nullptr, *rC = nullptr, *rX = nullptr; ID3D11DepthStencilView* dsv = nullptr;
    ID3D11ShaderResourceView *sTaa[5] = {}, *sB = nullptr, *sC = nullptr, *sCprev = nullptr;
    ID3D11VertexShader *vs = nullptr, *vsHud = nullptr; ID3D11PixelShader *psScene = nullptr, *psTruth = nullptr, *psTaa = nullptr, *psTup = nullptr, *psBlend = nullptr, *psHud = nullptr, *psPanel = nullptr; ID3D11Texture2D* P = nullptr; ID3D11ShaderResourceView* sP = nullptr; // P: the scene the panel shows
    bool frozen = false; int lastN = 0, lastM = 0; // frozen: the last frame again, with its constants and motion
    ID3D11Buffer *ring = nullptr, *cb = nullptr, *cbHud = nullptr, *qb = nullptr; ID3D11ShaderResourceView *sq = nullptr, *atlas = nullptr; ID3D11BlendState* over = nullptr; ID3D11RasterizerState* scissor = nullptr; ID3D11SamplerState* smp = nullptr;
    std::vector<Quad> quads;

    ID3D11Texture2D* tex(DXGI_FORMAT f, UINT bind, UINT w, UINT h)
    {
        D3D11_TEXTURE2D_DESC t{}; t.Width = w; t.Height = h; t.MipLevels = t.ArraySize = 1; t.Format = f; t.SampleDesc.Count = 1; t.BindFlags = bind;
        ID3D11Texture2D* r = nullptr; CHECK(dev->CreateTexture2D(&t, nullptr, &r)); return r;
    }
    void dropTargets()
    {
        for (auto** p : { &col, &his, &his2, &z0, &z1, &mot, &B, &C, &Cprev, &X }) Drop(*p);
        for (auto** p : { &rCol, &rMot, &rHis2, &rB, &rC, &rX }) Drop(*p);
        Drop(dsv); for (auto& s : sTaa) Drop(s); Drop(sB); Drop(sC); Drop(sCprev); Drop(sP); Drop(P);
    }
    void makeTargets(UINT w, UINT h)
    {
        dropTargets(); W = w; H = h; RW = w * renderPct / 100; RH = h * renderPct / 100; // render size: half (DLSS / XeSS "Performance")
        g_idX = W / 2 - kIdW / 2; g_idY = H - 80;
        const UINT rs = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, ds = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        col = tex(DXGI_FORMAT_R8G8B8A8_UNORM, rs, RW, RH); his = tex(DXGI_FORMAT_R11G11B10_FLOAT, rs, RW, RH); his2 = tex(DXGI_FORMAT_R11G11B10_FLOAT, rs, RW, RH);
        z0 = tex(DXGI_FORMAT_R32G8X24_TYPELESS, ds, RW, RH); z1 = tex(DXGI_FORMAT_R32G8X24_TYPELESS, ds, RW, RH); mot = tex(DXGI_FORMAT_R16G16_FLOAT, rs, RW, RH);
        B = tex(DXGI_FORMAT_R8G8B8A8_UNORM, rs, RW, RH); C = tex(DXGI_FORMAT_R8G8B8A8_TYPELESS, rs, W, H); Cprev = tex(DXGI_FORMAT_R8G8B8A8_TYPELESS, rs, W, H); /* format 27 as in the game */ X = tex(DXGI_FORMAT_R8G8B8A8_UNORM, rs, W, H);
        CHECK(dev->CreateRenderTargetView(col, nullptr, &rCol)); CHECK(dev->CreateRenderTargetView(mot, nullptr, &rMot)); CHECK(dev->CreateRenderTargetView(his2, nullptr, &rHis2));
        CHECK(dev->CreateRenderTargetView(B, nullptr, &rB)); D3D11_RENDER_TARGET_VIEW_DESC cr{}; cr.Format = DXGI_FORMAT_R8G8B8A8_UNORM; cr.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D; CHECK(dev->CreateRenderTargetView(C, &cr, &rC)); CHECK(dev->CreateRenderTargetView(X, nullptr, &rX));
        D3D11_DEPTH_STENCIL_VIEW_DESC dd{}; dd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D; CHECK(dev->CreateDepthStencilView(z0, &dd, &dsv));
        D3D11_SHADER_RESOURCE_VIEW_DESC zv{}; zv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; zv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; zv.Texture2D.MipLevels = 1;
        CHECK(dev->CreateShaderResourceView(col, nullptr, &sTaa[0])); CHECK(dev->CreateShaderResourceView(his, nullptr, &sTaa[1])); CHECK(dev->CreateShaderResourceView(z0, &zv, &sTaa[2]));
        CHECK(dev->CreateShaderResourceView(z1, &zv, &sTaa[3])); CHECK(dev->CreateShaderResourceView(mot, nullptr, &sTaa[4]));
        CHECK(dev->CreateShaderResourceView(B, nullptr, &sB)); D3D11_SHADER_RESOURCE_VIEW_DESC cv{}; cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; cv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; cv.Texture2D.MipLevels = 1; CHECK(dev->CreateShaderResourceView(C, &cv, &sC)); CHECK(dev->CreateShaderResourceView(Cprev, &cv, &sCprev));
    }
    void init()
    {
        ID3DBlob* b;
#define VSH(v, e) b = Compile(e, "vs_5_0"); CHECK(dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &v)); b->Release()
#define PSH(v, e) b = Compile(e, "ps_5_0"); CHECK(dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &v)); b->Release()
        VSH(vs, "VS"); VSH(vsHud, "VSHud"); PSH(psScene, "PSScene"); PSH(psTruth, "PSTruth"); PSH(psTaa, "PSTaa"); PSH(psTup, "PSTup"); PSH(psBlend, "PSBlend"); PSH(psHud, "PSHud"); PSH(psPanel, "PSPanel");
        D3D11_BUFFER_DESC bd{ 65536, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 }; CHECK(dev->CreateBuffer(&bd, nullptr, &ring));
        bd.ByteWidth = sizeof(SceneCb); CHECK(dev->CreateBuffer(&bd, nullptr, &cb)); bd.ByteWidth = 16; CHECK(dev->CreateBuffer(&bd, nullptr, &cbHud));
        bd.ByteWidth = 4096 * sizeof(Quad); bd.BindFlags = D3D11_BIND_SHADER_RESOURCE; bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED; bd.StructureByteStride = sizeof(Quad); CHECK(dev->CreateBuffer(&bd, nullptr, &qb));
        CHECK(dev->CreateShaderResourceView(qb, nullptr, &sq)); atlas = MakeAtlas(dev);
        D3D11_BLEND_DESC bl{}; auto& r = bl.RenderTarget[0]; r.BlendEnable = TRUE; r.SrcBlend = r.SrcBlendAlpha = D3D11_BLEND_ONE; r.DestBlend = r.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; r.BlendOp = r.BlendOpAlpha = D3D11_BLEND_OP_ADD; r.RenderTargetWriteMask = 15;
        CHECK(dev->CreateBlendState(&bl, &over));
        D3D11_RASTERIZER_DESC rs{}; rs.FillMode = D3D11_FILL_SOLID; rs.CullMode = D3D11_CULL_BACK; rs.DepthClipEnable = TRUE; rs.ScissorEnable = TRUE; CHECK(dev->CreateRasterizerState(&rs, &scissor));
        D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = 0; CHECK(dev->CreateSamplerState(&sd, &smp));
        ID3D11DeviceContext* d = nullptr; CHECK(dev->CreateDeferredContext(0, &d)); CHECK(d->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&rec)); d->Release();
    }
    void makeSwapChain()
    {
        IDXGIFactory2* f = nullptr; CHECK(CreateDXGIFactory2(0, __uuidof(IDXGIFactory2), (void**)&f));
        DXGI_SWAP_CHAIN_DESC1 d{}; d.Width = 1920; d.Height = 1080; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1; d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 3; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; d.Flags = flags; CHECK(f->CreateSwapChainForHwnd(dev, g_wnd, &d, nullptr, nullptr, &sc)); f->Release();
        IDXGISwapChain2* s2 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&s2))) { s2->SetMaximumFrameLatency((UINT)ArgI("latency", 2)); waitable = s2->GetFrameLatencyWaitableObject(); s2->Release(); }
        if (!waitable && flags) printf("NOTE: the swap chain gives no waitable object although flags 0x40 were asked for\n");
        makeTargets(1920, 1080);
    }
    void resize(UINT w, UINT h)
    {
        ctx->ClearState(); dropTargets(); ctx->Flush();
        const HRESULT hr = sc->ResizeBuffers(3, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, flags); if (FAILED(hr)) Fail("ResizeBuffers", hr);
        DXGI_SWAP_CHAIN_DESC1 d{}; sc->GetDesc1(&d); if (d.Width != w || d.Height != h) printf("NOTE: after ResizeBuffers(%u, %u) the swap chain says %ux%u\n", w, h, d.Width, d.Height);
        makeTargets(w, h);
    }
    void put(ID3D11DeviceContext* c, ID3D11Buffer* b, const void* p, size_t n) { D3D11_MAPPED_SUBRESOURCE m; CHECK(c->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)); memcpy(m.pData, p, n); c->Unmap(b, 0); }
    UINT writeView(int n, double t, double tPrev, float jx, float jy) // the engine's 768-byte view record in its 64 KB ring
    {
        const UINT slot = n % 64; D3D11_MAPPED_SUBRESOURCE mp; CHECK(ctx->Map(ring, 0, slot ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD, 0, &mp));
        float* v = (float*)((uint8_t*)mp.pData + slot * 1024); memset(v, 0, 768); const Pose a = PoseAt(t), b = PoseAt(tPrev);
        auto cam = [&](const Pose& p, float* view, float* inv) { const float c = cosf(p.cam[3]), s = sinf(p.cam[3]); const float R[3][3] = { { c, 0, s }, { 0, 1, 0 }, { -s, 0, c } }; // columns: x, y, z axis
            for (int i = 0; i < 3; ++i) { for (int j = 0; j < 3; ++j) { if (inv) inv[i * 4 + j] = R[i][j]; if (view) view[i * 4 + j] = R[j][i]; } if (inv) inv[i * 4 + 3] = p.cam[i];
                if (view) view[i * 4 + 3] = -(R[0][i] * p.cam[0] + R[1][i] * p.cam[1] + R[2][i] * p.cam[2]); } if (inv) inv[15] = 1; if (view) view[15] = 1; };
        cam(a, v, v + 48); cam(b, nullptr, v + 112);
        v[16] = kFovP11 * H / W; v[21] = kFovP11; v[26] = kFar / (kNear - kFar); v[27] = kNear * kFar / (kNear - kFar); v[30] = -1;
        v[128] = 2 * jx / RW; v[129] = 2 * jy / RH; v[18] = v[128]; v[22] = v[129]; const int ip = (n - 1) & 63; v[130] = 2 * (HaltonF(ip, 2) - 0.5f) / RW; v[131] = 2 * (HaltonF(ip, 3) - 0.5f) / RH;
        ctx->Unmap(ring, 0); return slot * 64;
    }
    void hud(ID3D11DeviceContext* c, int m, int parts, ID3D11RenderTargetView* to, std::vector<Box>* boxes)
    {
        BuildHud(m, W, H, parts, quads, boxes); if (quads.empty()) return; if (quads.size() > 4096) quads.resize(4096);
        put(c, qb, quads.data(), quads.size() * sizeof(Quad)); const float s[4] = { (float)W, (float)H, 0, 0 }; put(c, cbHud, s, 16);
        const D3D11_VIEWPORT vp{ 0, 0, (float)W, (float)H, 0, 1 }; ID3D11ShaderResourceView *r[2] = { sq, atlas }, *none[2] = {};
        c->OMSetRenderTargets(1, &to, nullptr); c->OMSetBlendState(over, nullptr, ~0u); c->RSSetViewports(1, &vp); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        c->VSSetShader(vsHud, nullptr, 0); c->PSSetShader(psHud, nullptr, 0); c->VSSetShaderResources(0, 2, r); c->PSSetShaderResources(0, 2, r); c->VSSetConstantBuffers(2, 1, &cbHud);
        c->DrawInstanced(4, (UINT)quads.size(), 0, 0); c->VSSetShaderResources(0, 2, none); c->PSSetShaderResources(0, 2, none); c->OMSetBlendState(nullptr, nullptr, ~0u);
    }
    void full(ID3D11DeviceContext* c, ID3D11PixelShader* ps, ID3D11RenderTargetView* to, UINT w, UINT h) // fullscreen pass
    {
        const D3D11_VIEWPORT vp{ 0, 0, (float)w, (float)h, 0, 1 }; c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); c->VSSetShader(vs, nullptr, 0); c->PSSetShader(ps, nullptr, 0);
        if (to) c->OMSetRenderTargets(1, &to, nullptr); c->RSSetViewports(1, &vp); c->Draw(3, 0);
    }
    void truth(ID3D11DeviceContext* c, double t, ID3D11RenderTargetView* to, int spp) { const SceneCb s = MakeCb(t, t, W, H, 0, 0, spp, 0); put(c, cb, &s, sizeof(s)); c->PSSetConstantBuffers(1, 1, &cb); full(c, psTruth, to, W, H); }
    void render(int m) // one game frame into C: scene, TAA, upscale, HUD, on a deferred context like the game
    {
        if (!frozen) { lastN = seq++; lastM = m; }
        const int n = lastN, i = n & 63; m = lastM; const double t = m * 0.5, tp = (m - step) * 0.5; const float jx = HaltonF(i, 2) - 0.5f, jy = HaltonF(i, 3) - 0.5f;
        const UINT first = writeView(n, t, tp, jx, jy), num = 48; rec->ClearState();
        rec->VSSetConstantBuffers1(0, 1, &ring, &first, &num); rec->PSSetConstantBuffers1(0, 1, &ring, &first, &num);
        const SceneCb s = MakeCb(t, tp, RW, RH, jx, jy, 1, load); put(rec, cb, &s, sizeof(s)); rec->PSSetConstantBuffers(1, 1, &cb);
        rec->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
        ID3D11RenderTargetView *g[2] = { rCol, rMot }, *ta[2] = { rHis2, rB }; rec->OMSetRenderTargets(2, g, dsv);
        if (!load) full(rec, psScene, nullptr, RW, RH);
        else { // many draws like a game: one draw of 10 ms would keep the desktop and a generator from the card
            const int n = ArgI("draws", 120); rec->RSSetState(scissor);
            for (int k = 0; k < n; ++k) { const D3D11_RECT r{ 0, (LONG)(RH * k / n), (LONG)RW, (LONG)(RH * (k + 1) / n) }; rec->RSSetScissorRects(1, &r); full(rec, psScene, nullptr, RW, RH); }
            rec->RSSetState(nullptr);
        }
        rec->OMSetRenderTargets(2, ta, nullptr); rec->PSSetShaderResources(0, 5, sTaa); full(rec, psTaa, nullptr, RW, RH);  // TAA: the mod captures its inputs here
        ID3D11ShaderResourceView* none[5] = {}; rec->PSSetShaderResources(0, 5, none);
        const SceneCb s2 = MakeCb(t, tp, W, H, 0, 0, 1, 0); put(rec, cb, &s2, sizeof(s2)); rec->PSSetConstantBuffers(1, 1, &cb); rec->PSSetSamplers(0, 1, &smp);
        rec->OMSetRenderTargets(1, &rC, nullptr); rec->PSSetShaderResources(8, 1, &sB); full(rec, psTup, nullptr, W, H);  // upscale: the mod's upscaler replaces the result
        rec->PSSetShaderResources(8, 1, none);
        if (g_panel) {
            if (!P) { P = tex(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, W, H); CHECK(dev->CreateShaderResourceView(P, nullptr, &sP)); }
            const D3D11_RECT r = PanelRect(W, H); SceneCb s3 = s2; s3.par[0] = (float)r.left; s3.par[1] = (float)r.top; s3.par[2] = (float)(r.right - r.left); s3.par[3] = (float)(r.bottom - r.top);
            rec->OMSetRenderTargets(0, nullptr, nullptr); rec->CopyResource(P, C); put(rec, cb, &s3, sizeof(s3)); rec->OMSetRenderTargets(1, &rC, nullptr); rec->PSSetShaderResources(0, 1, &sP);
            rec->RSSetState(scissor); rec->RSSetScissorRects(1, &r); full(rec, psPanel, nullptr, W, H); rec->RSSetState(nullptr); rec->PSSetShaderResources(0, 1, none);
        }
        hud(rec, m, kHudAll, rC, nullptr); rec->CopyResource(z1, z0);
        ID3D11CommandList* l = nullptr; CHECK(rec->FinishCommandList(FALSE, &l));
        if (execGo) { execList = l; SetEvent(execGo); WaitForSingleObject(execDone, INFINITE); } else ctx->ExecuteCommandList(l, FALSE);
        l->Release();
    }
    static DWORD WINAPI ExecThread(LPVOID p) { Game* g = (Game*)p; for (;;) { WaitForSingleObject(g->execGo, INFINITE); g->ctx->ExecuteCommandList(g->execList, FALSE); SetEvent(g->execDone); } }
    void startExecThread() { execGo = CreateEventW(nullptr, FALSE, FALSE, nullptr); execDone = CreateEventW(nullptr, FALSE, FALSE, nullptr); CloseHandle(CreateThread(nullptr, 0, ExecThread, this, 0, nullptr)); }
    HRESULT present(ID3D11Texture2D* src) { ID3D11Texture2D* bb = nullptr; CHECK(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)); ctx->CopyResource(bb, src); bb->Release(); return sc->Present(sync, 0); }
    void wait() { if (waitable && WaitForSingleObjectEx(waitable, 200, TRUE) == WAIT_TIMEOUT) ++waitTimeouts; }
    void close()
    {
        ctx->ClearState(); dropTargets(); g_ringPresent.flush(ctx); g_ringPresent.free(); g_ringGame.flush(ctx); g_ringGame.free();
        Drop(vs); Drop(vsHud); for (auto** p : { &psScene, &psTruth, &psTaa, &psTup, &psBlend, &psHud, &psPanel }) Drop(*p);
        for (auto** p : { &ring, &cb, &cbHud, &qb }) Drop(*p); Drop(sq); Drop(atlas); Drop(over); Drop(scissor); Drop(smp); Drop(rec);
        if (waitable) CloseHandle(waitable); waitable = nullptr;
        ctx->Flush(); const ULONG r = sc ? sc->Release() : 0; sc = nullptr; printf("swap chain released (%lu references left)\n", r); ctx->Flush();
    }
};

static bool g_quit = false; static int g_msgs = 0;
static LRESULT CALLBACK WndProc(HWND w, UINT m, WPARAM a, LPARAM b)
{
    ++g_msgs; if (m == WM_CLOSE) { g_quit = true; return 0; } // the game leaves its loop, then cleans up
    if (m == WM_ERASEBKGND) return 1; return DefWindowProcW(w, m, a, b);
}
static void Pump() { MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); } }

struct Pacer { // frame rate cap like the game's own: a fixed rhythm, timer plus a short spin
    HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS); double step = 0; LONGLONG next = 0;
    void until(LONGLONG at)
    {
        const LONGLONG left = at - Now(); if (Ms(left) > 0.8) { LARGE_INTEGER d; d.QuadPart = -(LONGLONG)((Ms(left) - 0.6) * 1e4); if (t) { SetWaitableTimer(t, &d, 0, nullptr, nullptr, FALSE); WaitForSingleObject(t, 100); } else Sleep((DWORD)(Ms(left) - 0.6)); }
        while (Now() < at) YieldProcessor();
    }
    void frame() { if (step <= 0) return; const LONGLONG n = Now(); if (!next || n - next > (LONGLONG)(step * 4)) next = n; else until(next); next += (LONGLONG)step; }
};

enum Sim { kNone, kBlend, kPerfect, kDup, kBurst };
static double g_hitch = 0; static int g_hitchEvery = 40;
static Sim g_sim = kNone; static Pacer g_pace; static const int kSimSpp = 3;

// One frame of the game loop: wait, "read the input", draw, present. m is the moment shown.
static GameFrame* Frame(Game& g, int m, bool keepReal)
{
    InterlockedIncrement(&g_alive); Pump(); g.wait(); g_pace.frame();
    GameFrame* f = new GameFrame{}; f->m = m; f->id.m = -1; f->realFull = -1; f->input = Now(); g_frames.push_back(f);
    if (g_sim != kNone) g.ctx->CopyResource(g.Cprev, g.C);
    g.render(m);
    if (static int n = 0; g_hitch > 0 && ++n % g_hitchEvery == 0) { const LONGLONG e = Now() + (LONGLONG)(g_hitch * g_qpf); while (Now() < e) YieldProcessor(); }
    g_ringGame.copy(g.dev, g.ctx, g.C, DXGI_FORMAT_R8G8B8A8_UNORM, &f->id);
    if (keepReal) {
        D3D11_TEXTURE2D_DESC td; g.C->GetDesc(&td); td.BindFlags = 0; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; ID3D11Texture2D* t = nullptr; CHECK(g.dev->CreateTexture2D(&td, nullptr, &t));
        g.ctx->CopyResource(t, g.C); EnterCriticalSection(&g_lock); f->realFull = (int)g_full.size(); g_full.push_back(new Full{ g.W, g.H, DXGI_FORMAT_R8G8B8A8_UNORM, {} }); LeaveCriticalSection(&g_lock); g_pend11.push_back({ t, f->realFull });
    }
    if (g_sim != kNone && g_frames.size() > 1) { // the added picture, then the real one half a frame later
        ID3D11DeviceContext* c = g.ctx; c->ClearState();
        if (g_sim == kBlend || g_sim == kBurst) { ID3D11ShaderResourceView *s[2] = { g.sC, g.sCprev }, *none[2] = {}; c->PSSetShaderResources(0, 2, s); g.full(c, g.psBlend, g.rX, g.W, g.H); c->PSSetShaderResources(0, 2, none); }
        else if (g_sim == kPerfect) { g.truth(c, m * 0.5 - g.step * 0.25, g.rX, kSimSpp); g.hud(c, m, kHudAll, g.rX, nullptr); }
        g.present(g_sim == kDup ? g.Cprev : g.X);
        if (g_sim != kBurst && g_pace.step > 0) g_pace.until(g_pace.next - (LONGLONG)(g_pace.step / 2));
    }
    f->present0 = Now(); f->hr = g.present(g.C); f->present1 = Now();
    if (FAILED(f->hr)) { printf("FAILED: Present 0x%08lX, device removed reason 0x%08lX\n", f->hr, g.dev->GetDeviceRemovedReason()); fflush(stdout); ExitProcess(4); }
    return f;
}

static void ResolveFull(Game& g) // whole pictures: GPU -> memory
{
    g.ctx->Flush(); Sleep(60);                 // a generator's last pictures may still be on their way
    for (auto& p : g_pend11) {
        Full* f = g_full[p.full]; D3D11_MAPPED_SUBRESOURCE m; f->px.resize((size_t)f->w * f->h * 4);
        if (SUCCEEDED(g.ctx->Map(p.t, 0, D3D11_MAP_READ, 0, &m))) { for (UINT y = 0; y < f->h; ++y) memcpy(&f->px[(size_t)y * f->w * 4], (uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)f->w * 4); g.ctx->Unmap(p.t, 0); }
        p.t->Release();
    }
    g_pend11.clear();
}
static std::string g_out;
// Is a file of this name loaded from the program's own folder? NVIDIA's driver brings a nvngx_dlssg.dll of its own, loaded with DLSS.
static bool OwnFile(const char* name)
{
    static HMODULE m[1024]; DWORD need = 0; char exe[MAX_PATH] = "", p[MAX_PATH]; bool own = false;
    GetModuleFileNameA(nullptr, exe, MAX_PATH); const size_t dir = strrchr(exe, '\\') - exe + 1;
    if (!K32EnumProcessModules(GetCurrentProcess(), m, sizeof(m), &need)) return true;
    for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 1024; ++i) {
        if (!GetModuleFileNameA(m[i], p, MAX_PATH)) continue;
        const char* base = strrchr(p, '\\'); if (!base || _stricmp(base + 1, name)) continue;
        if (_strnicmp(p, exe, dir) == 0 && (size_t)(base + 1 - p) == dir) own = true; else printf("%s loaded from %s\n", name, p);
    }
    return own;
}
static void Save(const char* name, const void* p, size_t n) { FILE* f = nullptr; fopen_s(&f, (g_out + "\\" + name).c_str(), "wb"); if (!f) { printf("FAILED: cannot write %s\n", name); ExitProcess(3); } fwrite(p, 1, n, f); fclose(f); }

// ---------------------------------------------------------------- results
// A present is a real picture when its piece of the scene is exactly the one of a frame the game drew shortly before.
static int MatchReal(const Ev& e, size_t& from, double* diff) // diff: mean difference to the closest frame, 0..255
{
    *diff = 255; if (!e.id.ok) return -1;
    while (from + 1 < g_frames.size() && g_frames[from + 1]->present0 && g_frames[from + 1]->present0 < e.t0 - (LONGLONG)(400 * g_qpf)) ++from;
    int best = -1; long bestD = LONG_MAX;
    for (size_t i = from; i < g_frames.size() && g_frames[i]->input && g_frames[i]->input < e.t0; ++i) {
        const IdData& r = g_frames[i]->id; if (!r.ok) continue; long d = 0; for (int k = 0; k < kPatchW * kPatchH * 4; ++k) d += abs((int)e.id.patch[k] - r.patch[k]);
        if (d < bestD) { bestD = d; best = (int)i; }
    }
    if (best >= 0) *diff = bestD / (kPatchW * kPatchH * 3.0);
    return *diff <= 0.25 ? best : -1; // a little rounding on the way is allowed
}
static void WriteCommon(FILE* f, const Game& g, const char* mode)
{
    fprintf(f, "{\"mode\":\"%s\",\"gpu\":\"%s\",\"w\":%u,\"h\":%u,\"sim\":%d,\"step\":%d,\"qpc_per_ms\":%.3f,\n", mode, g_gpu, g.W, g.H, (int)g_sim, g.step, g_qpf);
    MONITORINFOEXW mi{}; mi.cbSize = sizeof(mi); GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONEAREST), &mi); DEVMODEW dm{}; dm.dmSize = sizeof(dm); EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm);
    fprintf(f, "\"screen\":{\"w\":%lu,\"h\":%lu,\"hz\":%lu},\"wait_timeouts\":%ld,\"stats_hr\":%lu,\"stats_disjoint\":%ld,\n", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency, g.waitTimeouts, (unsigned long)g_statHr, g_statDisjoint);
    fprintf(f, "\"modules\":{\"xess_fg\":%d,\"xell\":%d,\"dlssg\":%d,\"fsrfg\":%d,\"d3d12\":%d,\"rtss\":%d,\"nvpresent\":%d},\n\"swapchains\":[", GetModuleHandleA("libxess_fg.dll") != nullptr, GetModuleHandleA("libxell.dll") != nullptr, OwnFile("nvngx_dlssg.dll"), GetModuleHandleA("amd_fidelityfx_framegeneration_dx12.dll") != nullptr, GetModuleHandleA("d3d12.dll") != nullptr, GetModuleHandleA("RTSSHooks64.dll") != nullptr, GetModuleHandleA("NvPresent64.dll") != nullptr);
    for (size_t i = 0; i < g_scLog.size(); ++i) fprintf(f, "%s\"%s\"", i ? "," : "", g_scLog[i].c_str());
    fprintf(f, "],\n\"frames\":["); // m, input ms, present start, present end, readable
    const LONGLONG z = g_frames.empty() ? 0 : g_frames[0]->input;
    for (size_t i = 0; i < g_frames.size(); ++i) { const GameFrame& a = *g_frames[i]; fprintf(f, "%s[%d,%.4f,%.4f,%.4f,%d,%d]", i ? "," : "", a.m, Ms(a.input - z), Ms(a.present0 - z), Ms(a.present1 - z), a.id.ok ? 1 : 0, a.realFull); }
    fprintf(f, "],\n\"presents\":["); // start ms, end ms, swap chain, present count, api, bar code m, index of the matching game frame, full picture, sync, result, thread is the game's, captured, difference to that frame
    size_t from = 0; const DWORD me = GetCurrentThreadId(); const LONG n = g_nEv < kMaxEv ? (LONG)g_nEv : kMaxEv;
    for (LONG i = 0; i < n; ++i) { const Ev& e = g_ev[i]; double diff; const int real = MatchReal(e, from, &diff); fprintf(f, "%s[%.4f,%.4f,%d,%u,%d,%d,%d,%d,%u,%lu,%d,%d,%.4f]", i ? "," : "", Ms(e.t0 - z), Ms(e.t1 - z), e.sc, e.pc, e.api, e.id.ok ? e.id.m : -2, real, e.full, e.sync, (unsigned long)e.hr, e.tid == me ? 1 : 0, e.id.ok ? 1 : 0, diff); }
    fprintf(f, "],\n\"shown\":["); // swap chain, present count, refresh it appeared at, refresh of the time stamp, time stamp ms
    for (size_t i = 0; i < g_shown.size(); ++i) { const Shown& s = g_shown[i]; fprintf(f, "%s[%d,%u,%u,%u,%.4f]", i ? "," : "", s.sc, s.pc, s.presentRefresh, s.syncRefresh, Ms(s.syncQpc - z)); }
    fprintf(f, "]");
}
static FILE* OpenOut(const char* name) { FILE* f = nullptr; fopen_s(&f, (g_out + "\\" + name).c_str(), "w"); if (!f) { printf("FAILED: cannot write %s\n", name); ExitProcess(3); } return f; }
static void StopStats(HANDLE t) { InterlockedExchange(&g_statRun, 0); WaitForSingleObject(t, 2000); CloseHandle(t); DropMain(nullptr); }
static void FlushIds(Game& g)
{
    Sleep(100); g_ringPresent.flush(g.ctx); g_ringGame.flush(g.ctx);
    EnterCriticalSection(&g_lock); for (auto& s : g_scs) if (s.c12 && !s.c12->bad) { for (int i = 0; i < Cap12::N; ++i) s.c12->fetch(i, true); s.c12->flushFull(); } LeaveCriticalSection(&g_lock);
}

static int RunTime(Game& g, UINT w, UINT h, HANDLE stat)
{
    const double secs = atof(Arg("secs", "6")); int m = 0;
    g_phase = "start at 1920x1080"; for (int i = 0; i < 30; ++i, m += g.step) Frame(g, m, false);
    g_phase = "resize"; g.resize(w, h);
    g_phase = "warm-up"; for (LONGLONG e = Now() + (LONGLONG)(1000 * atof(Arg("warm", "2")) * g_qpf); Now() < e; m += g.step) Frame(g, m, false);
    const GpuUse u0 = ReadGpuUse(); const LONGLONG tu0 = Now(); const size_t fu0 = g_frames.size();
    for (int i = 0; i < 30; ++i, m += g.step) Frame(g, m, false);
    g_phase = "measuring"; const size_t f0 = g_frames.size(); g_hitch = atof(Arg("hitch", "0")); g_hitchEvery = ArgI("every", 40);
    for (LONGLONG e = Now() + (LONGLONG)(secs * 1000 * g_qpf); Now() < e; m += g.step) Frame(g, m, false);
    g_hitch = 0; const size_t f1 = g_frames.size(); const LONGLONG tu1 = Now(); const GpuUse u1 = ReadGpuUse();
    for (int i = 0; i < 10; ++i, m += g.step) Frame(g, m, false); // the last measured pictures still have to appear
    FlushIds(g); StopStats(stat);
    FILE* f = OpenOut("time.json"); WriteCommon(f, g, "time");
    const double n = (double)(f1 - fu0);
    fprintf(f, ",\n\"measure\":[%zu,%zu],\"gpu_ok\":%d,\"gpu_ms_per_frame\":%.4f,\"gpu_3d\":%.4f,\"gpu_compute\":%.4f,\"gpu_copy\":%.4f,\"gpu_busy_percent\":%.2f,\"others_busy_percent\":%.2f,\"others_cpu_percent\":%.2f}\n", f0, f1, u0.ok && u1.ok,
            (u1.ms3d + u1.msCompute + u1.msCopy + u1.msOther - u0.ms3d - u0.msCompute - u0.msCopy - u0.msOther) / n, (u1.ms3d - u0.ms3d) / n, (u1.msCompute - u0.msCompute) / n, (u1.msCopy - u0.msCopy) / n,
            100 * (u1.ms3d + u1.msCompute - u0.ms3d - u0.msCompute) / Ms(tu1 - tu0), 100 * (u1.foreign - u0.foreign) / Ms(tu1 - tu0), 100 * (u1.cpuBusy - u0.cpuBusy) / (u1.cpuAll - u0.cpuAll + 1e-9));
    fclose(f); StopGpuUse(); return 0;
}

static int RunQuality(Game& g, UINT w, UINT h, HANDLE stat)
{
    // three looks: slowest turn (sideways walk), fastest turn, in between. Four real frames each = three gaps to fill.
    const bool freeze = ArgI("freeze", 0) != 0;
    const int looks[3] = { 2 * 200, 2 * 240, 2 * 264 }, real = 4, per = 2 / g.step; int m = 0, look = 0; std::vector<int> want;
    g_phase = "start at 1920x1080"; for (int i = 0; i < 30; ++i, m += g.step) Frame(g, m, false);
    g_phase = "resize"; g.resize(w, h);
    g_phase = "moving scene";
    while (look < 3) {
        const int k = m - looks[look];
        const bool in = k >= 0 && k <= 2 * (real - 1);
        if (freeze && k == 0) { Frame(g, m, false); g.frozen = true; for (int i = 0; i < 40; ++i) Frame(g, m, false); } // this frame again and again, like a game that waits for a key; until the upscaler has settled
        if (k == 0) InterlockedExchange(&g_armed, 4 * real * per);
        Frame(g, m, in);
        if (k >= 2 * (real - 1)) { Frame(g, m += g.step, false); InterlockedExchange(&g_armed, 0); g.frozen = false; ResolveFull(g); for (int i = 0; i <= 2 * (real - 1); ++i) want.push_back(looks[look] + i); ++look; }
        m += g.step;
    }
    FlushIds(g); StopStats(stat);
    g_phase = "saving"; char name[64];
    for (size_t i = 0; i < g_full.size(); ++i) { InterlockedIncrement(&g_alive); snprintf(name, sizeof(name), "p%03zu.raw", i); if (!g_full[i]->px.empty()) Save(name, g_full[i]->px.data(), g_full[i]->px.size()); }
    // the true pictures: scene alone, and the HUD alone (premultiplied, with its coverage in alpha)
    ID3D11Texture2D* st = nullptr; { D3D11_TEXTURE2D_DESC td; g.X->GetDesc(&td); td.BindFlags = 0; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; CHECK(g.dev->CreateTexture2D(&td, nullptr, &st)); }
    std::vector<uint8_t> px((size_t)w * h * 4); std::string boxes;
    auto grab = [&](const char* n) { g.ctx->CopyResource(st, g.X); D3D11_MAPPED_SUBRESOURCE mp; CHECK(g.ctx->Map(st, 0, D3D11_MAP_READ, 0, &mp)); for (UINT y = 0; y < h; ++y) memcpy(&px[(size_t)y * w * 4], (uint8_t*)mp.pData + (size_t)y * mp.RowPitch, (size_t)w * 4); g.ctx->Unmap(st, 0); Save(n, px.data(), px.size()); InterlockedIncrement(&g_alive); };
    const float none[4] = {};
    for (int k : want) {
        g.ctx->ClearState(); g.truth(g.ctx, k * 0.5, g.rX, 5); snprintf(name, sizeof(name), "s%05d.raw", k); grab(name);
        std::vector<Box> b; g.ctx->ClearRenderTargetView(g.rX, none); g.hud(g.ctx, k, kHudMoving, g.rX, &b); snprintf(name, sizeof(name), "h%05d.raw", k); grab(name);
        char t[96]; snprintf(t, sizeof(t), "%s\"%d\":[", boxes.empty() ? "" : ",", k); boxes += t;
        for (size_t i = 0; i < b.size(); ++i) { snprintf(t, sizeof(t), "%s[%d,%d,%d,%d,%d]", i ? "," : "", b[i].id, b[i].x, b[i].y, b[i].w, b[i].h); boxes += t; } boxes += "]";
    }
    g.ctx->ClearRenderTargetView(g.rX, none); g.hud(g.ctx, 0, kHudStatic, g.rX, nullptr); grab("hstatic.raw"); st->Release();
    FILE* f = OpenOut("quality.json"); WriteCommon(f, g, "quality"); fprintf(f, ",\n\"id_area\":[%u,%u,%d,%d],", g_idX, g_idY, kIdW, kIdH);
    if (g_panel) { const D3D11_RECT r = PanelRect(w, h); fprintf(f, "\"panel\":[%ld,%ld,%ld,%ld],", r.left, r.top, r.right - r.left, r.bottom - r.top); }
    fprintf(f, "\"looks\":[");
    for (int i = 0; i < 3; ++i) { const Pose a = PoseAt(looks[i] * 0.5), b = PoseAt(looks[i] * 0.5 + 1); const float wall[3] = { 0, 3, -40 }, post[3] = { 0, 2, -12 }; float p[4][2]; ToPixel(a, wall, w, h, p[0]); ToPixel(b, wall, w, h, p[1]); ToPixel(a, post, w, h, p[2]); ToPixel(b, post, w, h, p[3]);
        fprintf(f, "%s{\"m\":%d,\"wall_px\":%.1f,\"post_px\":%.1f}", i ? "," : "", looks[i], hypotf(p[1][0] - p[0][0], p[1][1] - p[0][1]), hypotf(p[3][0] - p[2][0], p[3][1] - p[2][1])); }
    fprintf(f, "],\"full_fmt\":["); for (size_t i = 0; i < g_full.size(); ++i) fprintf(f, "%s%d", i ? "," : "", (int)g_full[i]->fmt);
    fprintf(f, "],\"boxes\":{%s}}\n", boxes.c_str()); fclose(f); return 0;
}

// A late overlay: puts its own functions in front of the swap chain's (after the mod's) and draws with D3D11 before each
// Present. Tools that hook dxgi's own Present are there anyway: this program's watcher, and RTSS if it runs.
static PresentFn g_latePresent; static LONG g_lateCalls = 0;
static HRESULT STDMETHODCALLTYPE Late_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    ID3D11Device* d = nullptr; ID3D11DeviceContext* c = nullptr; ID3D11DeviceContext1* c1 = nullptr; ID3D11Texture2D* bb = nullptr; ID3D11RenderTargetView* v = nullptr;
    CHECK(sc->GetDevice(__uuidof(ID3D11Device), (void**)&d)); d->GetImmediateContext(&c); CHECK(c->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1));
    CHECK(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)); CHECK(d->CreateRenderTargetView(bb, nullptr, &v));
    const float col[4] = { 1, 0, 1, 1 }; const D3D11_RECT r{ 400, 8, 600, 28 }; c1->ClearView(v, col, &r, 1);
    Drop(v); Drop(bb); Drop(c1); Drop(c); Drop(d); ++g_lateCalls; return g_latePresent(sc, sync, flags);
}
// What an overlay does to find dxgi's functions: a device, a hidden window and a swap chain of its own, dropped at once.
static void DummySwapChain(IDXGIAdapter1* a)
{
    ID3D11Device* d = nullptr; ID3D11DeviceContext* c = nullptr; CHECK(D3D11CreateDevice(a, a ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d, nullptr, &c));
    const int dw = ArgI("dummyw", 64), dh = ArgI("dummyh", 64);
    HWND w = CreateWindowExW(0, L"STATIC", L"dummy", WS_OVERLAPPEDWINDOW, 0, 0, dw, dh, nullptr, nullptr, nullptr, nullptr); IDXGIFactory2* f = nullptr; CHECK(CreateDXGIFactory2(0, __uuidof(IDXGIFactory2), (void**)&f));
    DXGI_SWAP_CHAIN_DESC1 sd{}; sd.Width = dw; sd.Height = dh; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc = nullptr; CHECK(f->CreateSwapChainForHwnd(d, w, &sd, nullptr, nullptr, &sc)); printf("dummy swap chain made\n");
    sc->Release(); f->Release(); c->ClearState(); c->Flush(); c->Release(); d->Release(); DestroyWindow(w);
}

static int RunLife(Game& g, UINT w, UINT h, HANDLE stat)
{
    const std::string what = Arg("do", "");
    struct Ph { const char* name; size_t f0, f1; LONG e0, e1; double maxMs; bool hidden; }; std::vector<Ph> ph; int m = 0;
    auto run = [&](const char* name, int n, bool hidden = false) {
        g_phase = name; Ph p{ name, g_frames.size(), 0, g_nEv, 0, 0, hidden };
        for (int i = 0; i < n && !g_quit; ++i, m += g.step) { const LONGLONG t = Now(); Frame(g, m, false); const double d = Ms(Now() - t); if (d > p.maxMs) p.maxMs = d; if (IsIconic(g_wnd)) Sleep(5); }
        p.f1 = g_frames.size(); p.e1 = g_nEv; ph.push_back(p); printf("phase %s: %zu frames, %ld presents, longest frame %.1f ms\n", name, p.f1 - p.f0, p.e1 - p.e0, p.maxMs); fflush(stdout);
    };
    run("start 1920x1080", ArgI("first", 90));
    g.resize(w, h); run("resized", 90);
    if (!what.empty()) {
        g_phase = "breaking"; printf("do: %s\n", what.c_str());
        if (what == "exit") ExitProcess(0);                                     // in the middle of play, nothing released
        else if (what == "exit2") { CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD { Sleep(40); ExitProcess(0); }, nullptr, 0, nullptr)); for (;; m += g.step) Frame(g, m, false); } // from another thread, while this one presents
        if (const int hold = ArgI("hold", 0)) {                                // an overlay that lets go of the swap chain late (milliseconds)
            struct H { std::vector<IUnknown*> u; int ms; }; H* x = new H{ {}, hold }; EnterCriticalSection(&g_lock); for (auto& s : g_scs) if (s.wnd == g_wnd) { x->u.push_back((IUnknown*)s.p); x->u.back()->AddRef(); } LeaveCriticalSection(&g_lock);
            CloseHandle(CreateThread(nullptr, 0, [](LPVOID p) -> DWORD { H* h = (H*)p; Sleep(h->ms); for (IUnknown* u : h->u) u->Release(); return 0; }, x, 0, nullptr));
        }
        if (what == "lost") {                                             // only the generator's Direct3D 12 device goes away
            ID3D12Device5* d5 = nullptr; EnterCriticalSection(&g_lock); for (auto& s : g_scs) if (s.wnd == g_wnd && s.q) s.q->GetDevice(__uuidof(ID3D12Device5), (void**)&d5); LeaveCriticalSection(&g_lock);
            if (d5) { d5->RemoveDevice(); printf("D3D12 device removed: 0x%08lX\n", d5->GetDeviceRemovedReason()); d5->Release(); } else printf("NOTE: no D3D12 device to remove\n");
            for (const LONGLONG t = Now(); Ms(Now() - t) < ArgI("hold", 0) + 500; m += g.step) Frame(g, m, false);
        }
        else if (what == "wait") for (const LONGLONG t = Now(); Ms(Now() - t) < ArgI("hold", 0) + 500; m += g.step) Frame(g, m, false); // only frames, while the overlay above still holds on
        else if (what == "hook") Patch(&(*(void***)g.sc)[8], (void*)&Late_Present, (void**)&g_latePresent); // the table this swap chain uses by now, as overlays do
        else if (what == "monitor") {                                          // to another display
            struct F { HMONITOR now, to; } mf{ MonitorFromWindow(g_wnd, MONITOR_DEFAULTTOPRIMARY), nullptr };
            EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR h, HDC, LPRECT, LPARAM p) -> BOOL { F* f = (F*)p; if (h != f->now) f->to = h; return TRUE; }, (LPARAM)&mf);
            if (mf.to) { MONITORINFO mi{ sizeof(mi) }; GetMonitorInfoW(mf.to, &mi); SetWindowPos(g_wnd, nullptr, mi.rcWork.left + 40, mi.rcWork.top + 40, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE); printf("other display\n"); }
            else printf("one display only\n");
        }
        else if (what == "dummylate") DummySwapChain(nullptr);
        else if (what == "altenter" || what == "fslate") {                     // full screen by Windows / by the game, and frames before any resize
            auto key = [&] { SetForegroundWindow(g_wnd); PostMessageW(g_wnd, WM_SYSKEYDOWN, VK_RETURN, 0x201C0001); };
            auto set = [&](BOOL on) { const HRESULT hr = g.sc->SetFullscreenState(on, nullptr); printf("SetFullscreenState(%d) 0x%08lX\n", (int)on, hr); };
            if (what == "altenter") key(); else set(TRUE);
            for (int i = 0; i < 60; ++i, m += g.step) Frame(g, m, false);
            BOOL fs = FALSE; g.sc->GetFullscreenState(&fs, nullptr); printf("exclusive full screen: %d\n", (int)fs);
            if (what == "altenter") { if (fs) key(); } else set(FALSE);
            for (int i = 0; i < 20; ++i, m += g.step) Frame(g, m, false);
        }
        else if (what == "res") { for (int i = 0; i < 8; ++i) { g.renderPct = i & 1 ? 50 : 67; g.ctx->ClearState(); g.makeTargets(w, h); for (int k = 0; k < 10; ++k, m += g.step) Frame(g, m, false); } } // automatic resolution
        else if (what == "resizes") for (int i = 0, n = ArgI("times", 40); i < n && !g_quit; ++i) { g.resize(i & 1 ? w : 1920, i & 1 ? h : 1080); for (int k = 0; k < 25; ++k, m += g.step) Frame(g, m, false); } // ends with the size it had
        else if (what == "fullscreen") {                                       // takes the whole screen for about 2 seconds
            printf("SetFullscreenState(TRUE) 0x%08lX\n", g.sc->SetFullscreenState(TRUE, nullptr)); g.resize(w, h); run("exclusive full screen", 60, true); printf("SetFullscreenState(FALSE) 0x%08lX\n", g.sc->SetFullscreenState(FALSE, nullptr)); g.resize(w, h); }
        for (const LONGLONG t = Now(); Ms(Now() - t) < ArgI("settle", 0); m += g.step) Frame(g, m, false); // a generator that gets ready while the game goes on
        run("just after", 20, true); run("afterwards", 150);
        if (what == "hook") { printf("late overlay: %ld Presents\n", g_lateCalls); g.resize(1920, 1080); g.resize(w, h); run("resized with it", 90); }
        if (what == "window") { DestroyWindow(g_wnd); Pump(); g_quit = true; }  // before the swap chain is released
    } else {
    g.resize(1280, 720); g.resize(1920, 1080); run("two resizes in a row", 60);
    for (int i = 0; i < 6; ++i) { g.resize(i & 1 ? 1920 : 1600, i & 1 ? 1080 : 900); for (int k = 0; k < 3; ++k, m += g.step) Frame(g, m, false); } run("resized every 3 frames", 60);
    g.resize(w, h); run("resized back", 60);
    ShowWindow(g_wnd, SW_SHOWMINNOACTIVE); run("minimised", 90, true);
    ShowWindow(g_wnd, SW_SHOWNOACTIVATE); run("restored", 90);
    // not in front: another window covers it, and the messages a game gets when it loses the focus (the user's own
    // window in front is left alone)
    RECT r; GetWindowRect(g_wnd, &r); HWND cover = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", L"cover", WS_POPUP, r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr, nullptr, nullptr, nullptr);
    SendMessageW(g_wnd, WM_ACTIVATE, WA_INACTIVE, 0); SendMessageW(g_wnd, WM_ACTIVATEAPP, FALSE, 0); SendMessageW(g_wnd, WM_KILLFOCUS, 0, 0); ShowWindow(cover, SW_SHOWNOACTIVATE); run("covered, focus lost", 90, true);
    DestroyWindow(cover); SendMessageW(g_wnd, WM_ACTIVATEAPP, TRUE, 0); SendMessageW(g_wnd, WM_ACTIVATE, WA_ACTIVE, 0); SendMessageW(g_wnd, WM_SETFOCUS, 0, 0); run("focus back", 90);
    SetWindowPos(g_wnd, nullptr, 0, 0, 800, 500, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE); run("window made smaller", 60);
    { g_phase = "pause"; for (int i = 0; i < 15; ++i) { InterlockedIncrement(&g_alive); Pump(); Sleep(100); } } run("after 1.5 s without frames", 60);
    }
    PostMessageW(g_wnd, WM_CLOSE, 0, 0); g_phase = "closing"; for (int i = 0; i < 30 && !g_quit; ++i, m += g.step) Frame(g, m, false);
    printf("WM_CLOSE %s\n", g_quit ? "received" : "NOT received"); FlushIds(g); StopStats(stat);
    FILE* f = OpenOut("life.json"); WriteCommon(f, g, "life"); fprintf(f, ",\n\"phases\":[");
    for (size_t i = 0; i < ph.size(); ++i) fprintf(f, "%s{\"name\":\"%s\",\"frames\":[%zu,%zu],\"presents\":[%ld,%ld],\"max_ms\":%.2f,\"hidden\":%d}", i ? "," : "", ph[i].name, ph[i].f0, ph[i].f1, ph[i].e0, ph[i].e1, ph[i].maxMs, ph[i].hidden);
    fprintf(f, "],\"closed\":%d}\n", g_quit); fclose(f); return g_quit ? 0 : 5;
}

// The capture on a D3D12 swap chain (what a generator would present with): clear to known colours with a bar code of
// solid rectangles, present, compare what the watcher read. Without it a wrong D3D12 capture would only show up later.
static int RunSelfCap()
{
    IDXGIFactory4* f = nullptr; CHECK(CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), (void**)&f)); IDXGIAdapter1* a = nullptr; CHECK(f->EnumAdapterByLuid(g_luid, __uuidof(IDXGIAdapter1), (void**)&a));
    auto cd = (decltype(&D3D12CreateDevice))GetProcAddress(LoadLibraryA("d3d12.dll"), "D3D12CreateDevice"); ID3D12Device* d = nullptr; CHECK(cd(a, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&d));
    ID3D12CommandQueue* q = nullptr; D3D12_COMMAND_QUEUE_DESC qd{}; CHECK(d->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&q));
    const UINT W = 1920, H = 1080; g_idX = W / 2 - kIdW / 2; g_idY = H - 80;
    DXGI_SWAP_CHAIN_DESC1 sd{}; sd.Width = W; sd.Height = H; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 3; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* s1 = nullptr; CHECK(f->CreateSwapChainForHwnd(q, g_wnd, &sd, nullptr, nullptr, &s1)); IDXGISwapChain3* sc = nullptr; CHECK(s1->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&sc)); s1->Release();
    ID3D12DescriptorHeap* hp = nullptr; D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 }; CHECK(d->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&hp));
    ID3D12CommandAllocator* al = nullptr; CHECK(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&al)); ID3D12GraphicsCommandList* cl = nullptr; CHECK(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&cl)); cl->Close();
    ID3D12Fence* fe = nullptr; CHECK(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&fe)); HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    int bad = 0; const int N = 40; g_armed = 3; const D3D12_CPU_DESCRIPTOR_HANDLE rt = hp->GetCPUDescriptorHandleForHeapStart();
    for (int i = 0; i < N; ++i) {
        ++g_alive; Pump(); ID3D12Resource* bb = nullptr; CHECK(sc->GetBuffer(sc->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&bb)); d->CreateRenderTargetView(bb, nullptr, rt);
        al->Reset(); cl->Reset(al, nullptr); D3D12_RESOURCE_BARRIER b{}; b.Transition = { bb, 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET }; cl->ResourceBarrier(1, &b);
        const float c[4] = { (i * 5) / 255.0f, (255 - i * 3) / 255.0f, 100 / 255.0f, 1 }; cl->ClearRenderTargetView(rt, c, 0, nullptr);
        const uint32_t v = EncodeBars(1000 + i); for (int k = 0; k < 32; ++k) { const float g = v >> (31 - k) & 1 ? 1.0f : 0.0f, cc[4] = { g, g, g, 1 }; const D3D12_RECT r{ (LONG)g_idX + k * 8, (LONG)g_idY, (LONG)g_idX + k * 8 + 8, (LONG)g_idY + 8 }; cl->ClearRenderTargetView(rt, cc, 1, &r); }
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter); cl->ResourceBarrier(1, &b); cl->Close(); ID3D12CommandList* l = cl; q->ExecuteCommandLists(1, &l); bb->Release();
        CHECK(sc->Present(1, 0)); q->Signal(fe, i + 1); if (fe->GetCompletedValue() < (UINT64)i + 1) { fe->SetEventOnCompletion(i + 1, ev); WaitForSingleObject(ev, 2000); }
    }
    EnterCriticalSection(&g_lock); for (auto& s : g_scs) if (s.c12) { for (int i = 0; i < Cap12::N; ++i) s.c12->fetch(i, true); s.c12->flushFull(); } LeaveCriticalSection(&g_lock);
    if (g_nEv != N) { printf("selfcap: %ld presents seen, %d made\n", (long)g_nEv, N); ++bad; }
    for (int i = 0; i < N && i < g_nEv; ++i) { const Ev& e = g_ev[i]; const uint8_t* p = e.id.patch; if (!e.id.ok || e.api != 12 || e.id.m != 1000 + i || p[0] != i * 5 || p[1] != 255 - i * 3 || p[2] != 100) { if (bad++ < 5) printf("selfcap: present %d read back wrong (ok %d, code %d, colour %d %d %d)\n", i, e.id.ok, e.id.m, p[0], p[1], p[2]); } }
    int fullOk = 0; for (int i = 0; i < 3 && i < (int)g_full.size(); ++i) { const auto& x = g_full[i]->px; if (x.size() == (size_t)W * H * 4 && x[0] == i * 5 && x[x.size() - 3] == 255 - i * 3) ++fullOk; } if (fullOk != 3) { printf("selfcap: %d of 3 whole pictures right\n", fullOk); ++bad; }
    CloseHandle(ev); Drop(fe); Drop(cl); Drop(al); Drop(hp); Drop(sc); Drop(q); Drop(d); Drop(a); Drop(f);
    printf("selfcap: %d D3D12 presents read back, %s\n", N, bad ? "WRONG" : "all right"); return bad ? 6 : 0;
}

// NVIDIA's NGX starts ten nvngx_update.exe with every program that uses it; they work one after the other, about 6 s in all. Many tests
// side by side started them faster than that: 1,672 waited at once and held 45 GB. So this program may not start others;
// RELINK_TEST_UPDATER=1 leaves it as it is in a game.
static void NoOtherPrograms()
{
    char e[4] = ""; if (GetEnvironmentVariableA("RELINK_TEST_UPDATER", e, sizeof(e)) && e[0] == '1') return;
    const HANDLE j = CreateJobObjectW(nullptr, nullptr); // open until the program ends
    JOBOBJECT_BASIC_LIMIT_INFORMATION b{}; b.LimitFlags = JOB_OBJECT_LIMIT_ACTIVE_PROCESS; b.ActiveProcessLimit = 1;
    if (!j || !SetInformationJobObject(j, JobObjectBasicLimitInformation, &b, sizeof(b)) || !AssignProcessToJobObject(j, GetCurrentProcess()))
        printf("NOTE: other programs can still be started (%lu)\n", GetLastError());
}

int main(int argc, char** argv)
{
    NoOtherPrograms();
    g_argc = argc; g_argv = argv; volatile auto keep = &DirectInput8Create; (void)keep; // the import that loads the mod
    setvbuf(stdout, nullptr, _IONBF, 0); LARGE_INTEGER qf; QueryPerformanceFrequency(&qf); g_qpf = qf.QuadPart / 1000.0; timeBeginPeriod(1);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const std::string mode = Arg("mode", "time"), sim = Arg("sim", "none"); g_out = Arg("out", ".");
    g_panel = ArgI("panel", 0) != 0;
    g_sim = sim == "blend" ? kBlend : sim == "perfect" ? kPerfect : sim == "dup" ? kDup : sim == "burst" ? kBurst : kNone;
    if (mode == "busy") { // percent of the card and of the processors used by other programs
        const GpuUse a = ReadGpuUse(); const LONGLONG t = Now(); Sleep(1000); const GpuUse b = ReadGpuUse(); StopGpuUse();
        printf("%.0f %.0f\n", 100 * (b.foreign - a.foreign) / Ms(Now() - t), 100 * (b.cpuBusy - a.cpuBusy) / (b.cpuAll - a.cpuAll + 1e-9)); return 0;
    }
    const UINT w = (UINT)ArgI("w", 2560), h = (UINT)ArgI("h", 1440);
    AddVectoredExceptionHandler(1, OnCrash);
    CloseHandle(CreateThread(nullptr, 0, Watchdog, nullptr, 0, nullptr));
    InstallWatchers();
    WNDCLASSEXW wc{ sizeof(wc) }; wc.lpfnWndProc = WndProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"fg_scene"; RegisterClassExW(&wc);
    const bool fullWin = ArgI("full", 0) != 0; // full=1: borderless over the whole main screen like the game (hides the desktop meanwhile)
    RECT r{ 0, 0, 960, 540 }; const DWORD style = fullWin ? WS_POPUP : WS_OVERLAPPEDWINDOW; if (fullWin) r = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) }; else AdjustWindowRect(&r, style, FALSE);
    g_wnd = CreateWindowExW(0, wc.lpszClassName, L"frame generation test", style, fullWin ? 0 : 40, fullWin ? 0 : 40, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(g_wnd, SW_SHOWNOACTIVATE);
    if (ArgI("front", 0)) { // the window the player uses: only that one gets the variable refresh rate. Windows lets a program in the background do that after a key press
        INPUT in[2]{}; in[0].type = in[1].type = INPUT_KEYBOARD; in[0].ki.wVk = in[1].ki.wVk = VK_MENU; in[1].ki.dwFlags = KEYEVENTF_KEYUP; SendInput(2, in, sizeof(INPUT)); SetForegroundWindow(g_wnd);
        printf("in front: %d\n", GetForegroundWindow() == g_wnd);
    }
    int rc = 0;
    if (mode == "selfcap") rc = RunSelfCap();
    else {
        IDXGIFactory1* f = nullptr; CHECK(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f)); IDXGIAdapter1* a = PickAdapter(f); f->Release();
        Game g; g.load = ArgI("load", 0); g.sync = ArgI("sync", 0); g.step = Arg("step", "1")[0] == '0' ? 1 : 2; // step=0.5: twice as many real frames
        CHECK(D3D11CreateDevice(a, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g.dev, nullptr, &g.ctx)); g_failDev = g.dev;
        const int cap = ArgI("cap", 60); g_pace.step = cap > 0 ? g_qpf * 1000 / cap : 0;
        if (!strcmp(Arg("do", ""), "dummy")) DummySwapChain(a);
        g.makeSwapChain(); if (ArgI("threads", 0)) g.startExecThread(); if (!ArgI("wait", 1) && g.waitable) { CloseHandle(g.waitable); g.waitable = nullptr; } g.init(); if (a) a->Release();
        HANDLE stat = CreateThread(nullptr, 0, StatThread, nullptr, 0, nullptr);
        rc = mode == "quality" ? RunQuality(g, w, h, stat) : mode == "life" ? RunLife(g, w, h, stat) : RunTime(g, w, h, stat);
        g_phase = "clean-up"; g.close(); Drop(g.ctx); const ULONG left = g.dev->Release(); printf("device released (%lu references left)\n", left);
        for (auto* x : g_full) delete x;
    }
    DestroyWindow(g_wnd); g_wnd = nullptr; Pump(); g_phase = "exit"; printf("done, code %d\n", rc); return rc;
}

// relink_hook — stage 1 of a DLSS mod for Granblue Fantasy: Relink.
// Delivered as a dinput8.dll proxy. Hooks every D3D11 context (by patching d3d11's per-kind context
// vtable templates), recognises the engine's TAA resolve draw by its bindings, and dumps its
// motion-vector + colour inputs to DDS on F10 (immediate or deferred contexts).
//
// TAA signature (from RenderDoc captures, build 26700131):
//   Draw(4 or 3 verts), 2 RTVs bound, PS SRVs include >=2 depth views
//   (R32_FLOAT_X8X24_TYPELESS) and one R16G16_FLOAT view (motion vectors).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <smmintrin.h>                 // _mm_stream_load_si128
#include <share.h>
#include <atomic>
#include <string>
#include <vector>
#include <wincodec.h>
#include <psapi.h>                     // K32EnumProcessModules (kernel32.dll)
#include "overlay.h"
#include "verify.h"
#include "dlss.h"
#include "hdrmod.h"
#include "fsr.h"
#include "xess.h"
#include "latency.h"
#include "framegen.h"
#include "autores.h"
#include "autores_ctl.h"
#include "gamefind.h"
#include "fsr11.h"
#include "steptrace.h"
#include "gpuprof.h"
#include "gpuname.h"
#include "lighting.h"
#include <d3d11_4.h>
#include <d3dcompiler.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

// ---------------------------------------------------------------- logging
wchar_t g_dir[MAX_PATH];               // game directory (where this DLL lives)
static FILE*   g_log = nullptr;
static CRITICAL_SECTION g_logLock;
static bool g_passive = false;         // another copy of this mod is already active in this process: stay out of the way

// Support log. The release build keeps it short enough to attach to a bug report: each distinct message (format
// string) is written at most kLogRepeat times and the whole log at most kLogMaxLines lines; status every 60 s.
// The previous session's log is kept as relink_hook.prev.log, so the log of a crashed run survives a relaunch.
// Every line is flushed, so the log is complete up to a crash. The developer build logs everything.
#ifdef RELINK_DEV
static constexpr int kLogRepeat = 1 << 30;
static constexpr long kLogMaxLines = 1L << 30;
static constexpr ULONGLONG kStatusMs = 5000;
#else
static constexpr int kLogRepeat = 20;
static constexpr long kLogMaxLines = 3000;
static constexpr ULONGLONG kStatusMs = 60000;
#endif
static struct { const char* fmt; int n; } g_logSeen[1024];
static long g_logLines = 0;

// 1: write, 0: drop, 2: write it and say that further copies are dropped. Under g_logLock.
static int LogAllowed(const char* fmt)
{
    if (g_logLines >= kLogMaxLines) return 0;
    size_t i = ((uintptr_t)fmt >> 3) % 1024;
    for (int probe = 0; probe < 1024; ++probe, i = (i + 1) % 1024) {
        auto& e = g_logSeen[i];
        if (!e.fmt) { e.fmt = fmt; e.n = 1; return 1; }
        if (e.fmt == fmt) {
            if (e.n >= kLogRepeat) return 0;
            return ++e.n == kLogRepeat ? 2 : 1;
        }
    }
    return 1; // table full: no per-message limit, the line cap still applies
}

void Log(const char* fmt, ...)
{
    if (g_passive) return; // the active copy owns relink_hook.log (opening it here would truncate it)
    EnterCriticalSection(&g_logLock);
    if (!g_log) {
        wchar_t p[MAX_PATH], prev[MAX_PATH];
        swprintf_s(p, L"%s\\relink_hook.log", g_dir); swprintf_s(prev, L"%s\\relink_hook.prev.log", g_dir);
        // keep the last session (e.g. one that crashed). Append mode, so a line a passive second copy appends
        // (NotePassive) is not overwritten; if the old log could not be moved away it is truncated instead.
        const bool moved = MoveFileExW(p, prev, MOVEFILE_REPLACE_EXISTING) || GetLastError() == ERROR_FILE_NOT_FOUND;
        g_log = _wfsopen(p, moved ? L"a" : L"w", _SH_DENYNO); // readable while the game runs
    }
    const int allow = g_log ? LogAllowed(fmt) : 0;
    if (g_log && !allow && g_logLines == kLogMaxLines) {
        fputs("[log limit reached - nothing more is written this session]\n", g_log); fflush(g_log); ++g_logLines;
    }
    if (allow) {
        ++g_logLines;
        SYSTEMTIME t; GetLocalTime(&t);
        fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
        if (allow == 2) fputs("   [repeats - further copies of this message are not written]", g_log);
        fputc('\n', g_log); fflush(g_log);
    }
    LeaveCriticalSection(&g_logLock);
}

// ---------------------------------------------------------------- dinput8 proxy
// How this DLL got loaded:
//  - as the game's dinput8.dll (proxy mode, the default install): DirectInput calls are forwarded to the system
//    dinput8.dll, loaded by its full System32 path. No other DLL is ever loaded from the game folder by this code;
//  - under any other name, by another mod's loader (e.g. relink_upscaler.asi under an ASI loader): plugin mode, the
//    exports are unused and DirectInput is reached through the game's import table instead (see overlay.cpp).
// Only one copy is ever active per process (named mutex); a second copy stays passive and only forwards.
static bool g_proxyMode = false;
static wchar_t g_selfName[MAX_PATH] = L"";
static HMODULE g_realDinput = nullptr;

static FARPROC RealProc(const char* name)
{
    if (!g_realDinput) {
        wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
        wcscat_s(sys, L"\\dinput8.dll");
        g_realDinput = LoadLibraryW(sys);
    }
    return g_realDinput ? GetProcAddress(g_realDinput, name) : nullptr;
}

extern "C" {
HRESULT WINAPI Proxy_DirectInput8Create(HINSTANCE h, DWORD v, REFIID r, LPVOID* o, LPUNKNOWN u)
{
    using F = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
    auto f = (F)RealProc("DirectInput8Create");
    const HRESULT hr = f ? f(h, v, r, o, u) : E_FAIL;
    return g_passive ? hr : Overlay_WrapDirectInput(hr, o);
}
HRESULT WINAPI Proxy_DllCanUnloadNow() { using F = HRESULT(WINAPI*)(); auto f = (F)RealProc("DllCanUnloadNow"); return f ? f() : S_FALSE; }
HRESULT WINAPI Proxy_DllGetClassObject(REFCLSID c, REFIID r, LPVOID* o) { using F = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*); auto f = (F)RealProc("DllGetClassObject"); return f ? f(c, r, o) : E_FAIL; }
HRESULT WINAPI Proxy_DllRegisterServer() { using F = HRESULT(WINAPI*)(); auto f = (F)RealProc("DllRegisterServer"); return f ? f() : E_FAIL; }
HRESULT WINAPI Proxy_DllUnregisterServer() { using F = HRESULT(WINAPI*)(); auto f = (F)RealProc("DllUnregisterServer"); return f ? f() : E_FAIL; }
LPCVOID WINAPI Proxy_GetdfDIJoystick() { using F = LPCVOID(WINAPI*)(); auto f = (F)RealProc("GetdfDIJoystick"); return f ? f() : nullptr; }
}

// ---------------------------------------------------------------- DDS writer
static UINT Bpp(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT: return 8;
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_TYPELESS: return 4;
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_TYPELESS: return 2;
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_TYPELESS: return 1;
    default: return 0;
    }
}

static bool WriteDDS(const wchar_t* path, DXGI_FORMAT fmt, UINT w, UINT h, const uint8_t* data, UINT rowPitch)
{
    UINT bpp = Bpp(fmt); if (!bpp) return false;
    FILE* f = nullptr; if (_wfopen_s(&f, path, L"wb") || !f) return false;
    uint32_t hdr[32] = {};
    hdr[0] = 0x20534444;            // "DDS "
    hdr[1] = 124;                   // header size
    hdr[2] = 0x1 | 0x2 | 0x4 | 0x8 | 0x1000; // caps|height|width|pitch|pixelformat
    hdr[3] = h; hdr[4] = w; hdr[5] = w * bpp; hdr[7] = 1;
    hdr[19] = 32; hdr[20] = 0x4;    // ddspf.size, DDPF_FOURCC
    hdr[21] = 0x30315844;           // "DX10"
    hdr[27] = 0x1000;               // DDSCAPS_TEXTURE
    fwrite(hdr, 4, 32, f);
    uint32_t dx10[5] = { (uint32_t)fmt, 3 /*TEXTURE2D*/, 0, 1, 0 };
    fwrite(dx10, 4, 5, f);
    for (UINT y = 0; y < h; ++y) fwrite(data + (size_t)y * rowPitch, 1, (size_t)w * bpp, f);
    fclose(f);
    return true;
}

// Wine (Proton, Steam Deck) exports wine_get_version from its ntdll; Windows does not.
const char* Hook_WineVersion()
{
#ifdef RELINK_DEV
    static const bool test = [] { wchar_t ev[4]; return DevEnv(L"RELINK_TEST_WINE", ev, 4) && ev[0] == L'1'; }();
    if (test) return "test";    // the mod's own choices under Proton, tried on Windows
#endif
    using Fn = const char* (__cdecl*)();
    static Fn f = (Fn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version");
    return f ? f() : nullptr;
}

bool Hook_WriteDDS(const wchar_t* path, DXGI_FORMAT fmt, UINT w, UINT h, const uint8_t* data, UINT rowPitch)
{
    return WriteDDS(path, fmt, w, h, data, rowPitch);
}

static bool DumpSRV(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* srv, const wchar_t* path)
{
    D3D11_SHADER_RESOURCE_VIEW_DESC sd; srv->GetDesc(&sd);
    ID3D11Resource* res = nullptr; srv->GetResource(&res);
    ID3D11Texture2D* tex = nullptr;
    bool ok = false;
    if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex))) {
        D3D11_TEXTURE2D_DESC td; tex->GetDesc(&td);
        D3D11_TEXTURE2D_DESC st = td;
        st.MipLevels = 1; st.ArraySize = 1; st.SampleDesc = { 1, 0 };
        st.Usage = D3D11_USAGE_STAGING; st.BindFlags = 0; st.CPUAccessFlags = D3D11_CPU_ACCESS_READ; st.MiscFlags = 0;
        ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
        ID3D11Texture2D* stg = nullptr;
        HRESULT hr = E_FAIL;
        if (dev && td.SampleDesc.Count == 1 && SUCCEEDED(hr = dev->CreateTexture2D(&st, nullptr, &stg))) {
            ctx->CopySubresourceRegion(stg, 0, 0, 0, 0, tex, 0, nullptr);
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(hr = ctx->Map(stg, 0, D3D11_MAP_READ, 0, &m))) {
                ok = WriteDDS(path, sd.Format, td.Width, td.Height, (const uint8_t*)m.pData, m.RowPitch);
                if (!ok) Log("  WriteDDS failed (fmt %d, %ux%u)", (int)sd.Format, td.Width, td.Height);
                ctx->Unmap(stg, 0);
            } else Log("  Map failed 0x%08X", hr);
            stg->Release();
        } else Log("  staging CreateTexture2D failed 0x%08X (fmt %d %ux%u mips %u arr %u samples %u)",
                   hr, (int)td.Format, td.Width, td.Height, td.MipLevels, td.ArraySize, td.SampleDesc.Count);
        if (dev) dev->Release();
        tex->Release();
    }
    if (res) res->Release();
    return ok;
}

// ---------------------------------------------------------------- context hooks
// Each D3D11 context on this system carries its own inline vtable (ctx+8), copied at creation from a
// per-kind template in d3d11.dll's .rdata (one for immediate, one for deferred contexts). The runtime
// toggles the draw/dispatch/copy/clear slots between fast and slow variants on every flush, but slots
// 33/34 (OMSetRenderTargets*), 58 (ExecuteCommandList) and 114 (FinishCommandList) never toggle.
//
// v5: patch those stable slots in the *templates*, so every context the runtime creates afterwards is
// hooked no matter which API created it (CreateDeferredContext1/2/3, devices made outside the game's
// IAT, ...). Draw/DrawIndexed are then re-armed per context from OMSetRenderTargets on the context's
// own thread, always forwarding to the variant the runtime last wrote.
using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using DrawIdxFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using OMSetRTFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using OMSetRTUAVFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
                                              UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
using ExecCLFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using FinishCLFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, BOOL, ID3D11CommandList**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
using VSSetCB1Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
using DrawIdxInstFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using DrawInstFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
static constexpr int kDrawIdxInstSlot = 20, kDrawInstSlot = 21, kDispatchSlot = 41; // toggled slots, re-armed like Draw

static constexpr int kVtSlots = 145;
static constexpr int kDrawIndexedSlot = 12, kDrawSlot = 13, kOMSetRTSlot = 33, kOMSetRTUAVSlot = 34;
static constexpr int kMapSlot = 14, kUnmapSlot = 15, kVSSetCB1Slot = 119; // 119: ID3D11DeviceContext1::VSSetConstantBuffers1
static constexpr int kPSSetSampSlot = 10, kVSSetSampSlot = 26, kCSSetSampSlot = 70;
static constexpr int kExecCLSlot = 58, kGetTypeSlot = 112, kFinishCLSlot = 114;
static constexpr int kSrvSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; // 128
static constexpr int kToggled[] = { 12, 13, 20, 21, 38, 39, 40, 41, 42, 46, 47, 48, 49, 50, 51, 52, 53, 54, 57, 115, 116, 132, 136, 137 };
enum { kImm = 0, kDef = 1 };

static void* g_orig[2][kVtSlots];          // runtime originals of the stable slots we hook, per context kind
static void** g_tpl[2];                    // d3d11 templates (nullptr if not found)
// Shared class vtable (DXVK, Wine's d3d11 - i.e. Proton / Steam Deck): every context of a kind points at one
// read-only C++ vtable in d3d11.dll instead of carrying its own writable copy, and nothing toggles its slots. The
// draw/dispatch slots are then patched once in that table (originals in g_orig) and never re-armed per context.
static bool g_sharedVt[2];
static constexpr int kSharedDrawSlots[] = { 13 /*Draw*/, 12 /*DrawIndexed*/, 20 /*DrawIndexedInstanced*/, 21 /*DrawInstanced*/, 41 /*Dispatch*/ };

#pragma warning(disable : 4324)             // padded on purpose: threads record at the same time, each with its own context
struct alignas(64) HookedCtx {
    void** vt; int kind;
    ID3D11DeviceContext* ctx;              // the context (entries are keyed by it when the vtable is shared)
    DrawFn draw; DrawIdxFn drawIdx;        // last displaced runtime variant (changes over time)
    DrawIdxInstFn drawIdxInst; DrawInstFn drawInst; DispatchFn dispatch; // same, for the frame map
    void* execCL; void* finishCL;          // same for ExecuteCommandList (imm) / FinishCommandList (def); null = g_orig
    void* map; void* unmap;                // same for Map / Unmap (both kinds)
    bool ownVt;                            // vt is the context's own writable copy (native runtime): Rearm may write it
    uint64_t nOM, nDraw, nDrawIdx, nFin;   // written only by the thread using the context
    uint64_t rOM, rDraw, rDrawIdx, rFin;   // values at last status report (monitor thread)
};
static constexpr int kMaxCtx = 256;
static HookedCtx g_vts[kMaxCtx];
static std::atomic<int> g_nVts{ 0 };
static CRITICAL_SECTION g_hookLock;
// Statistics for the status line, bumped on hot paths from several threads (about 6,500 times per frame in a fight): each thread
// counts in a row of its own, so they do not take the same cache line from each other all the time, and nothing is locked. With more
// threads than rows a count may be lost, which is fine for statistics.
struct alignas(64) StatRow { std::atomic<uint64_t> v[24]; };
static StatRow g_statRow[16];
static std::atomic<unsigned> g_nStatRow{ 0 };
static StatRow& MyStatRow() { static thread_local StatRow* r = nullptr; if (!r) r = &g_statRow[g_nStatRow++ % 16]; return *r; }
struct Stat {
    static inline int count = 0;
    const int id = count++ % 24;
    void operator++() { auto& v = MyStatRow().v[id]; v.store(v.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }
    uint64_t load() const { uint64_t n = 0; for (auto& r : g_statRow) n += r.v[id].load(std::memory_order_relaxed); return n; }
};
static Stat g_nRearm;
static std::atomic<uint64_t> g_nExec{ 0 };

// Entry of a context: keyed by its inline vtable (native runtime: one writable copy per context), or by the
// context pointer when all contexts of a kind share one class vtable (DXVK / Proton).
static thread_local HookedCtx* t_lastCtx = nullptr; // last entry found on this thread (checked against ctx and vtable)
static HookedCtx* FindCtx(ID3D11DeviceContext* c)
{
    void** vt = *(void***)c;
    if (HookedCtx* l = t_lastCtx) if (l->ctx == c && l->vt == vt) return l;
    const bool sh = (g_sharedVt[0] && vt == g_tpl[0]) || (g_sharedVt[1] && vt == g_tpl[1]);
    int n = g_nVts.load();
    for (int i = 0; i < n; ++i) if (sh ? g_vts[i].ctx == c : g_vts[i].vt == vt) { t_lastCtx = &g_vts[i]; return &g_vts[i]; }
    return nullptr;
}

static void STDMETHODCALLTYPE HookDraw(ID3D11DeviceContext*, UINT, UINT);
static void STDMETHODCALLTYPE HookDrawIndexed(ID3D11DeviceContext*, UINT, UINT, INT);
static void STDMETHODCALLTYPE HookDrawIdxInst(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
static void STDMETHODCALLTYPE HookDrawInst(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
static void STDMETHODCALLTYPE HookDispatch(ID3D11DeviceContext*, UINT, UINT, UINT);
// frame map / resolution audit (defined with the hooked methods)
static std::atomic<bool> g_mapRec{ false };
static void MapSetRT(HookedCtx* e);
static void MapEndList(HookedCtx* e, ID3D11CommandList* l);
static void MapExec(ID3D11DeviceContext* imm, ID3D11CommandList* l);
static void MapNote(const char* what);
static void ImgOnCapture(ID3D11DeviceContext* imm, ID3D11Resource* color);
static void ImgOnRun(ID3D11DeviceContext* imm, ID3D11Resource* out);
static void STDMETHODCALLTYPE HookExecCL(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
static HRESULT STDMETHODCALLTYPE HookFinishCL(ID3D11DeviceContext*, BOOL, ID3D11CommandList**);
template <int K> static HRESULT STDMETHODCALLTYPE HookMap(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
template <int K> static void STDMETHODCALLTYPE HookUnmap(ID3D11DeviceContext*, ID3D11Resource*, UINT);
template <int K> static void STDMETHODCALLTYPE HookVSSetCB1(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
template <int K, int S> static void STDMETHODCALLTYPE HookSetSamplers(ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*);

static int KindOf(ID3D11DeviceContext* c)
{
    return c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? kImm : kDef;
}

// Find or add the table entry for a context. Entries are keyed by vtable address; a new context that
// reuses a freed address simply takes over the entry (draw/drawIdx are re-captured by Rearm).
static HookedCtx* Register(ID3D11DeviceContext* c, const char* how)
{
    void** vt = *(void***)c;
    if (HookedCtx* e = FindCtx(c)) return e;
    HookedCtx* e = nullptr;
    EnterCriticalSection(&g_hookLock);
    if (!(e = FindCtx(c))) {
        int n = g_nVts.load();
        if (n < kMaxCtx) {
            e = &g_vts[n];
            memset(e, 0, sizeof(*e));
            e->vt = vt; e->kind = KindOf(c); e->ctx = c;
            {   // The native runtime gives each context a writable inline copy (heap). A C++ class vtable in a DLL image
                // (DXVK, or a wrapper such as ReShade) is read-only: writing it directly is an access violation.
                MEMORY_BASIC_INFORMATION mi{};
                e->ownVt = VirtualQuery(vt, &mi, sizeof(mi)) && mi.Type == MEM_PRIVATE && mi.State == MEM_COMMIT &&
                           (mi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) != 0;
            }
            void* const* src = g_sharedVt[e->kind] ? (void* const*)g_orig[e->kind] : (void* const*)vt;
            e->draw = (DrawFn)src[kDrawSlot]; e->drawIdx = (DrawIdxFn)src[kDrawIndexedSlot];
            e->drawIdxInst = (DrawIdxInstFn)src[kDrawIdxInstSlot]; e->drawInst = (DrawInstFn)src[kDrawInstSlot]; e->dispatch = (DispatchFn)src[kDispatchSlot];
            g_nVts.store(n + 1); // publish after the entry is complete
            Log("%s %s context %p (vtable %p) registered [#%d]", how, e->kind == kImm ? "immediate" : "deferred", c, vt, n);
        } else {
            static bool s_full = false;
            if (!s_full) { s_full = true; Log("context table full (%d); further contexts are not tracked", kMaxCtx); }
        }
    }
    LeaveCriticalSection(&g_hookLock);
    return e;
}

// Set while our DLSS pass runs inside its private device-context state. SwapDeviceContextState makes the runtime
// put state-wrapper variants into the inline vtable (ExecuteCommandList d3d11+0x141580 on this system: lock, then
// re-dispatch through vtable slot 58). Adopting such a wrapper as "the original" would recurse into our hook, so
// nothing is re-armed or adopted while this is set.
static thread_local int t_inDlss = 0;

// Developer build only: RELINK_PERF_OFF=<mask> bypasses hook families to measure what each costs (test\perf).
// 2 Map/Unmap analysis, 4 VS view-window reads, 8 sampler bias, 16 render-target re-arm.
#ifdef RELINK_DEV
static int g_perfOff = 0;
#else
static constexpr int g_perfOff = 0;
#pragma warning(disable : 4127) // the release build folds the switch away
#endif

// Draw hooks: with a shared vtable a context can draw before it ever set render targets (where entries are made);
// register it then. nullptr only when the context table is full: the hook forwards to the original.
static HookedCtx* CtxOf(ID3D11DeviceContext* c)
{
    HookedCtx* e = FindCtx(c);
    return e ? e : Register(c, "discovered at a draw");
}

// Same-thread re-arm: whatever variant the runtime last wrote becomes the one we forward to.
static HMODULE RuntimeModule();
static inline void Rearm(HookedCtx* e)
{
    if (t_inDlss || g_sharedVt[e->kind]) return; // shared read-only vtable: patched once, nothing to re-arm
    if (!e->ownVt) return;                       // never write a vtable the runtime did not give this context (read-only)
    void** vt = e->vt;
    void* d = vt[kDrawSlot];
    if (d != (void*)&HookDraw) { e->draw = (DrawFn)d; vt[kDrawSlot] = (void*)&HookDraw; ++g_nRearm; }
    void* di = vt[kDrawIndexedSlot];
    if (di != (void*)&HookDrawIndexed) { e->drawIdx = (DrawIdxFn)di; vt[kDrawIndexedSlot] = (void*)&HookDrawIndexed; }
    void* dii = vt[kDrawIdxInstSlot];
    if (dii != (void*)&HookDrawIdxInst) { e->drawIdxInst = (DrawIdxInstFn)dii; vt[kDrawIdxInstSlot] = (void*)&HookDrawIdxInst; }
    void* dn = vt[kDrawInstSlot];
    if (dn != (void*)&HookDrawInst) { e->drawInst = (DrawInstFn)dn; vt[kDrawInstSlot] = (void*)&HookDrawInst; }
    void* dp = vt[kDispatchSlot];
    if (dp != (void*)&HookDispatch) { e->dispatch = (DispatchFn)dp; vt[kDispatchSlot] = (void*)&HookDispatch; }
    // Turning on multithread protection (the overlay does, for a device created without it) makes the runtime
    // rewrite some immediate-context slots with locking variants, ExecuteCommandList among them.
    void* hm = e->kind == kImm ? (void*)&HookMap<kImm> : (void*)&HookMap<kDef>;
    void* hu = e->kind == kImm ? (void*)&HookUnmap<kImm> : (void*)&HookUnmap<kDef>;
    if (vt[kMapSlot] != hm) { e->map = vt[kMapSlot]; vt[kMapSlot] = hm; }
    if (vt[kUnmapSlot] != hu) { e->unmap = vt[kUnmapSlot]; vt[kUnmapSlot] = hu; }
    const int cs = e->kind == kImm ? kExecCLSlot : kFinishCLSlot;
    void* hk = e->kind == kImm ? (void*)&HookExecCL : (void*)&HookFinishCL;
    void* cur = vt[cs];
    if (cur != hk) {
        (e->kind == kImm ? e->execCL : e->finishCL) = cur; vt[cs] = hk;
        static std::atomic<int> logs{ 0 };
        if (logs++ < 6) Log("%s context vtable %p: %s slot %d rewritten by the runtime (d3d11+0x%zx; template original d3d11+0x%zx), re-armed",
                            e->kind == kImm ? "immediate" : "deferred", vt, e->kind == kImm ? "ExecuteCommandList" : "FinishCommandList", cs,
                            (size_t)((uint8_t*)cur - (uint8_t*)RuntimeModule()),
                            (size_t)((uint8_t*)g_orig[e->kind][cs] - (uint8_t*)RuntimeModule()));
    }
}
static ExecCLFn OrigExec(ID3D11DeviceContext* c)
{
    HookedCtx* e = FindCtx(c);
    return (ExecCLFn)(e && e->execCL ? e->execCL : g_orig[kImm][kExecCLSlot]);
}
static FinishCLFn OrigFinish(ID3D11DeviceContext* c)
{
    HookedCtx* e = FindCtx(c);
    return (FinishCLFn)(e && e->finishCL ? e->finishCL : g_orig[kDef][kFinishCLSlot]);
}

// ---------------------------------------------------------------- TAA recognition + dumps
static std::atomic<int> g_dumpFrames{ 0 };
static std::atomic<int> g_dumpSet{ 0 };
static std::atomic<bool> g_loggedSig{ false };
static std::atomic<bool> g_loggedFirstCall{ false };
static Stat g_nDraw, g_nDrawIdx, g_nFull, g_nFull2Rtv;
static std::atomic<uint64_t> g_nTaa{ 0 };

static constexpr int kMaxSigs = 24;
static char g_sigs[kMaxSigs][320];
static int  g_nSigs = 0;
static CRITICAL_SECTION g_sigLock;

static const char* FmtName(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R16G16_FLOAT: return "R16G16_FLOAT";
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return "R32_FLOAT_X8X24";
    case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10_FLOAT";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
    default: return nullptr;
    }
}

// Deferred-context dumps: the copy into a staging texture is recorded into the deferred context at the
// TAA draw; FinishCommandList tells us which command list holds it; after ExecuteCommandList runs that
// list on the immediate context, the staging texture is mapped there and written out.
struct PendingDump {
    ID3D11DeviceContext* def; ID3D11CommandList* cl; ID3D11Texture2D* stg;
    DXGI_FORMAT fmt; UINT w, h; int set, frame; wchar_t path[MAX_PATH];
};
static constexpr int kMaxPending = 32;
static PendingDump g_pend[kMaxPending];
static std::atomic<int> g_nPend{ 0 }; // written under g_pendLock; read without it as a cheap "anything pending" check
static CRITICAL_SECTION g_pendLock;

static ID3D11Texture2D* MakeStagingCopy(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* srv, DXGI_FORMAT* fmt, UINT* w, UINT* h)
{
    D3D11_SHADER_RESOURCE_VIEW_DESC sd; srv->GetDesc(&sd); *fmt = sd.Format;
    ID3D11Resource* res = nullptr; srv->GetResource(&res);
    ID3D11Texture2D* tex = nullptr; ID3D11Texture2D* stg = nullptr;
    if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex))) {
        D3D11_TEXTURE2D_DESC td; tex->GetDesc(&td); *w = td.Width; *h = td.Height;
        D3D11_TEXTURE2D_DESC st = td;
        st.MipLevels = 1; st.ArraySize = 1; st.SampleDesc = { 1, 0 };
        st.Usage = D3D11_USAGE_STAGING; st.BindFlags = 0; st.CPUAccessFlags = D3D11_CPU_ACCESS_READ; st.MiscFlags = 0;
        ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
        HRESULT hr = E_FAIL;
        if (dev && td.SampleDesc.Count == 1 && SUCCEEDED(hr = dev->CreateTexture2D(&st, nullptr, &stg)))
            ctx->CopySubresourceRegion(stg, 0, 0, 0, 0, tex, 0, nullptr);
        else Log("  staging CreateTexture2D failed 0x%08X (fmt %d %ux%u samples %u)", hr, (int)td.Format, td.Width, td.Height, td.SampleDesc.Count);
        if (dev) dev->Release();
        tex->Release();
    }
    if (res) res->Release();
    return stg;
}

static std::atomic<bool> g_traceRequest{ false };
static std::atomic<ID3D11DeviceContext*> g_traceCtx{ nullptr };
static std::atomic<int> g_traceLeft{ 0 };
static void TraceDraw(ID3D11DeviceContext* ctx, const char* what, UINT count);

// ---------------------------------------------------------------- "Off" upscaler: TAA draw -> plain copy
// At native resolution (no TUP pass) the TAA output u1 (RGBA8) has the same size and format family as the
// colour input (first RGBA8 SRV, t3). Copying t3 into u1 instead of drawing gives the raw, aliased image.
static std::atomic<ULONGLONG> g_offTick{ 0 };

static bool Rgba8Family(DXGI_FORMAT f) { return (f >= DXGI_FORMAT_R8G8B8A8_TYPELESS && f <= DXGI_FORMAT_R8G8B8A8_SINT) || HdrMod_Is16(f); } // 16-bit: hdrmod.h

static bool ReplaceTaaWithCopy(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView** srv, int nSrv, ID3D11RenderTargetView** rtv)
{
    ID3D11ShaderResourceView* colour = nullptr;
    for (int i = 0; i < nSrv && !colour; ++i) if (srv[i]) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d; srv[i]->GetDesc(&d);
        if (Rgba8Family(d.Format) && d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) colour = srv[i];
    }
    if (!colour || !rtv[1]) return false;
    ID3D11Resource* rs = nullptr; ID3D11Resource* rd = nullptr;
    colour->GetResource(&rs); rtv[1]->GetResource(&rd);
    ID3D11Texture2D* ts = nullptr; ID3D11Texture2D* td = nullptr;
    if (rs) rs->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&ts);
    if (rd) rd->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&td);
    bool ok = false; static std::atomic<int> logs{ 0 };
    if (ts && td && ts != td) {
        D3D11_TEXTURE2D_DESC a, b; ts->GetDesc(&a); td->GetDesc(&b);
        ok = a.Width == b.Width && a.Height == b.Height && a.SampleDesc.Count == b.SampleDesc.Count && Rgba8Family(a.Format) && Rgba8Family(b.Format);
        if (ok) ctx->CopySubresourceRegion(td, 0, 0, 0, 0, ts, 0, nullptr);
        static std::atomic<bool> lastOk{ false };
        if (lastOk.exchange(ok) != ok || logs.load() == 0) {
            if (logs++ < 20) Log("upscaler Off: %s (colour %ux%u fmt %d, TAA output %ux%u fmt %d)", ok ? "TAA draw replaced by a copy" : "sizes differ, drawing TAA until native",
                                 a.Width, a.Height, (int)a.Format, b.Width, b.Height, (int)b.Format);
        }
    }
    if (ts) ts->Release(); if (td) td->Release(); if (rs) rs->Release(); if (rd) rd->Release();
    if (ok) g_offTick = GetTickCount64();
    return ok;
}

// ---------------------------------------------------------------- DLSS split
// DLSS markers. The game records TAA and its upscale pass (TUP) on deferred contexts from several worker threads;
// NGX evaluates on the immediate context. Nothing of the game's is skipped while recording: its TAA and TUP draw, and
//   right after the TAA draw -> the list is cut (FinishCommandList(TRUE)); a CAPTURE marker sits between the halves
//   right after the TUP draw -> cut again; a RUN marker evaluates DLSS and overwrites the TUP target
//   (native size: no TUP; CAPTURE+RUN after the TAA draw, overwriting the TAA output)
// When the game executes the list, the halves run with the markers in between, in GPU order. A frame whose
// markers do not pair up simply shows the game's own TAA result. (skip_game_passes: see "the game's own passes left out")
static volatile int32_t* GameI32(GamePlace p);
static void SeeTaaDraw(ID3D11DeviceContext* ctx); // another build of the game: do the places that were found behave like the real ones?
static std::atomic<int> g_proofUp{ 0 };          // and the pictures an upscaler has put in the place of the game's own upscaling, with a known jitter
static std::atomic<int> g_jitCount[2]{};            // inputs an upscaler was given with a jitter nobody knew / with a known one
static void CountJitter(bool known);
static std::atomic<ULONGLONG> g_ownTrouble{ 0 };    // when an upscaler last left a picture to the game for a reason of its own
static bool EngineOutputSize(UINT* w, UINT* h); // false when not the game (test program)
static bool BuildOff();                          // another build of the game, and the mod has not found its way in it (yet)
static bool BuildSearched();                     // another build, and it has

// jitter: the engine's per-frame TAA function stores its Halton index in [this+0x24] (see InstallTransHook)
static std::atomic<int> g_jitIdx{ -1 };
static std::atomic<bool> g_resetPending{ false };
static std::atomic<uint64_t> g_nTrans{ 0 };
// Engine history reset tied to its frame: the jitter index of the reset frame (-1 = none pending) and the per-frame
// call number. The flag is read on the engine thread, which runs a frame ahead of the TAA draw being recorded.
static std::atomic<int> g_resetIdx{ -1 };
static std::atomic<uint64_t> g_resetN{ 0 };
static std::atomic<uint64_t> g_nResetEngine{ 0 }, g_nResetMatched{ 0 }, g_nResetLate{ 0 }, g_nResetCut{ 0 }, g_nResetMerged{ 0 };
static std::atomic<uint64_t> g_nCamSizeSync{ 0 }, g_nCamSizeFixed{ 0 }, g_nCamOdd{ 0 }; // camera render-size refreshes (see CamSizeSync); odd: did not look like a camera
// Jitter actually applied (view cb, render pixels) relative to the engine's table value: 1 when the engine converts
// with the current render size. Measured on frames whose table index is known (engine resets). Last value, x1000.
static std::atomic<int> g_jitScaleMilli{ 0 };
static std::atomic<int> g_jitMaxMilli{ 0 };          // largest |jitter| component this status period, x1000

static float Halton(int i, int b)
{
    float f = 1, r = 0;
    while (i > 0) { f /= b; r += f * (i % b); i /= b; }
    return r;
}

// Jitter actually used by a frame: the engine's view constant buffer (768 bytes; rows 0 view, 4 proj, ..., 32 =
// (jitterX, jitterY, prevJitterX, prevJitterY) in NDC, the same jitter also in proj[0][2] / proj[1][2]; see
// relink-dlss-findings.md). It is read when the game Unmaps it and travels with the command list it was written in,
// so the capture marker sees the value of the frame the GPU is executing. The Halton index read when the TAA draw
// is recorded can belong to another frame: the engine prepares the next frame on another thread.
struct Jit { bool valid; float x, y;                 // NDC
             bool cam; float pos[3], fwd[3], prevPos[3]; // camera (invView translation / z axis; engine's previous position)
             float view[16], proj[16];             // rows 0-7, only filled in for framegen.cpp
};
static Jit g_pendJit[kMaxCtx];                       // written in this context's current list (recording thread)
static Jit g_execJit{};                              // last view jitter in execution order (immediate context)
static uint64_t g_execJitSeq = 0;
static struct { ID3D11Resource* r; const float* p; } g_cbMap[kMaxCtx]; // view-cb Map in progress, per context
struct ListJit { ID3D11CommandList* l; Jit j; };
static constexpr int kMaxListJit = 64;
static ListJit g_listJit[kMaxListJit];
static std::atomic<int> g_nListJit{ 0 };
static Stat g_nViewCbMaps, g_nViewCbOk, g_nViewCbBad;
static std::atomic<uint64_t> g_nJitCb{ 0 }, g_nJitTable{ 0 }, g_nJitDisagree{ 0 };
static void SetExecJit(const Jit& j) { g_execJit = j; ++g_execJitSeq; }

// The game does not keep the view cb in its own buffer: it is a 768-byte window (48 constants) of one large dynamic
// constant buffer, bound with VSSetConstantBuffers1 offsets (RenderDoc: VS cb0 = resource 93 at offsets like 7866880).
// So: remember where each large constant buffer was last mapped, note a 48-constant bind at VS slot 0, and read the
// window lazily (next bind / draw / end of list), when the game has certainly written it.
struct alignas(64) BigMap { ID3D11Resource* r; uint8_t* base; UINT size; };
static constexpr int kMaxBigMaps = 16;
static BigMap g_bigMap[kMaxBigMaps];                 // latest Map of each large constant buffer (any context)
static BigMap g_ctxBigMap[kMaxCtx];                  // latest large-cb Map per context
struct alignas(64) ViewBind {
    ID3D11Buffer* r; UINT off; bool pending;         // the last bind, not read yet
    const void* read;                                // the window g_pendJit was read from (nullptr: not a window)
    const void* refused; float rx, ry;               // the last window of this list that was looked at and is not it, and its jitter
};
static ViewBind g_vcbBind[kMaxCtx];
static Stat g_nBigCbMaps, g_nVcbBinds, g_nVcbReads, g_nVcbSame;
static std::atomic<uint64_t> g_nVcbNoBase{ 0 }, g_nVcbFault{ 0 };
static void FlushViewBind(HookedCtx* e);
// Developer build: CPU time spent reading view windows, in the status line. Processor ticks, not QueryPerformanceCounter
// (100 ns steps, longer than one read); each entry is written only by the thread using that context.
#ifdef RELINK_DEV
struct ViewCost { uint64_t ticks, n; };
static ViewCost g_viewCost[kMaxCtx];
struct ViewTimer {
    ViewCost& c; uint64_t t;
    explicit ViewTimer(HookedCtx* e) : c(g_viewCost[e - g_vts]), t(__rdtsc()) {}
    ~ViewTimer() { c.ticks += __rdtsc() - t; ++c.n; }
};
#define VIEW_TIME(e) ViewTimer viewTimer_(e)
static void LogViewCost()
{
    static uint64_t ticks0 = 0, n0 = 0, taa0 = 0, tsc0 = 0; static LARGE_INTEGER q0{};
    uint64_t ticks = 0, n = 0; const uint64_t taa = g_nTaa.load(), tsc = __rdtsc();
    LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
    for (auto& c : g_viewCost) { ticks += c.ticks; n += c.n; }
    if (q0.QuadPart && taa > taa0 && n > n0) {
        const double usPerTick = (q.QuadPart - q0.QuadPart) * 1e6 / f.QuadPart / (double)(tsc - tsc0), us = (ticks - ticks0) * usPerTick, fr = (double)(taa - taa0);
        Log("   view cb read time: %.1f us per frame for %.1f reads (%.0f ns each), %.0f frames", us / fr, (n - n0) / fr, us * 1000 / (n - n0), fr);
    }
    ticks0 = ticks; n0 = n; taa0 = taa; tsc0 = tsc; q0 = q;
}
#else
#define VIEW_TIME(e) ((void)0)
#endif

// A marker is something DLSS does on the immediate context at a fixed point of the game's command stream.
// Recording-side order across the game's worker threads is not reliable (TUP can be recorded before its TAA draw,
// on another context, in another list), but execution order on the immediate context is: so markers are placed
// right AFTER the game's own draws (nothing is skipped) and resolved when the lists execute.
enum { kMarkCapture = 1, kMarkRun = 2, kMarkSnap = 4, kMarkFg = 8 }; // Snap: game TAA mode, save the finished pre-HUD image (screenshots). Fg: game TAA mode, inputs for frame generation only
static bool FgWithTaa() { return FrameGen_Active() || FrameGen_Starting(); } // no upscaler: frame generation takes the game's own picture (Off: the raw one)
static std::atomic<bool> g_snapWant{ false };        // a screenshot wants a game-TAA image: place Snap markers after TAA / TUP
static void ImgOnSnap(ID3D11DeviceContext* imm, ID3D11Resource* out);
// taa: the TAA output this draw writes (TAA) or reads (TUP), outW / outH: the output size; own: the cut before the marker
// holds nothing but that one draw, so it can be left out. Only set with skip_game_passes.
struct Marker { int kind; DlssCapture cap; ID3D11Resource* output; ID3D11Resource* taa; UINT outW, outH; bool own; }; // every resource holds one reference of ours
struct Segment { ID3D11CommandList* list; Marker m; Jit jit; }; // jit: view jitter written in this segment; m.kind 0: a cut without a marker
static constexpr int kMaxSeg = 8;
struct CtxMarks { int n; Segment s[kMaxSeg]; Marker next; }; // next: placed right after the draw being recorded
static CtxMarks g_marks[kMaxCtx];
struct ReadyChain { ID3D11CommandList* l2; int n; Segment s[kMaxSeg]; Jit tail; };
static constexpr int kMaxReady = 32;
static ReadyChain g_ready[kMaxReady];
static int g_nReady = 0;
static CRITICAL_SECTION g_splitLock;
static ID3D11Resource* g_knownTaaOut[4];  // TAA outputs seen (refs held); TUP is the draw that reads one of them
static uint64_t g_knownTaaAt[4];          // when last (TAA draws so far)
static std::atomic<uint32_t> g_knownTaaSize[4]; // width << 16 | height, 0 = none
static std::atomic<uint64_t> g_nSplit{ 0 }, g_nTupMarks{ 0 }, g_nCaptures{ 0 }, g_nDlssOk{ 0 }, g_nDlssFail{ 0 }, g_nRunNoCap{ 0 }, g_nCutFail{ 0 }, g_nStale{ 0 };
static ID3D11Multithread* g_immMt = nullptr;

// The selected temporal upscaler (DLSS, FSR or XeSS); all use the same capture/run points.
struct UpBackend { bool (*ready)(); bool (*capture)(ID3D11DeviceContext*, const DlssCapture&, bool); bool (*run)(ID3D11DeviceContext*, ID3D11Resource*, bool); };
static const UpBackend kDlssBackend{ Dlss_Ready, Dlss_Capture, Dlss_Run }, kFsrBackend{ Fsr_Ready, Fsr_Capture, Fsr_Run },
                       kXessBackend{ Xess_Ready, Xess_Capture, Xess_Run };
static const UpBackend* Backend() { int up = BuildOff() ? kUpGameTAA : Overlay_Upscaler(); return up == kUpDLSS ? &kDlssBackend : up == kUpFSR ? &kFsrBackend : up == kUpXeSS ? &kXessBackend : nullptr; }
static bool DlssActive() { const UpBackend* b = Backend(); return b && b->ready(); }
static std::atomic<ID3D11Device*> g_upDev[kUpXeSS + 1]; // the device each upscaler was made on (compared only)

static std::atomic<bool> g_skipFlip{ false };        // developer build, Shift+F10: the other way round than the ini, to compare
static bool SkipOn() { return Overlay_SkipGamePasses() != g_skipFlip.load(std::memory_order_relaxed); }
// TAA draws still to come before the game's history can be shown again (0 = it was never left out, or has recovered).
static std::atomic<int> g_taaCold{ 0 };
static bool TaaCold() { return g_taaCold.load(std::memory_order_relaxed) > 0 && Overlay_Upscaler() != kUpOff; } // Off copies the picture over the TAA output anyway
static std::atomic<bool> g_wantTaaReset{ false };    // ask the engine to drop its TAA history (done in H_TaaTrans)
static ID3D11Resource* ResOf(ID3D11View* v) { ID3D11Resource* r = nullptr; if (v) v->GetResource(&r); return r; } // +1 ref
static UINT TexW(ID3D11Resource* r, UINT* h)
{
    D3D11_TEXTURE2D_DESC d{}; ID3D11Texture2D* t = nullptr;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) { t->GetDesc(&d); t->Release(); }
    *h = d.Height; return d.Width;
}

static void ReleaseMarker(Marker& m)
{
    if (m.cap.color) m.cap.color->Release();
    if (m.cap.depthSrv) m.cap.depthSrv->Release();
    if (m.cap.motion) m.cap.motion->Release();
    if (m.output) m.output->Release();
    if (m.taa) m.taa->Release();
    memset(&m, 0, sizeof(m));
}

// History reset for the frame being captured (execution order, its own view-cb data):
//  - the engine's flag, applied to the frame whose jitter is the reset frame's table entry (late after 4 frames);
//  - a camera cut: the camera jumped or turned between two consecutive captured frames.
static bool HistoryReset(const Jit& j, float jx, float jy, bool recordFlag)
{
    (void)recordFlag; // read a frame early on the engine thread: replaced by the index match below
    static Jit last{};
    static float ema = 0.05f;               // typical per-frame camera travel (world units)
    static uint64_t frame = 0;
    ++frame;
    bool reset = false; const char* why = nullptr; float ang = 0, dist = 0, prevErr = 0;
    static uint64_t lastResetFrame = 0;
    {
        const int m = (int)(1000 * (fabsf(jx) > fabsf(jy) ? fabsf(jx) : fabsf(jy)));
        int cur = g_jitMaxMilli.load(); while (m > cur && !g_jitMaxMilli.compare_exchange_weak(cur, m)) {}
    }
    const int ri = g_resetIdx.load();
    if (ri >= 0) {
        // The applied jitter can be the table value times a scale (the engine converts it with a render size that
        // can be stale after a resolution change), so match the direction and take the ratio as the scale.
        const float tx = Halton(ri, 2) - 0.5f, ty = Halton(ri, 3) - 0.5f;
        const float tl = sqrtf(tx * tx + ty * ty), jl = sqrtf(jx * jx + jy * jy);
        const bool same = tl > 0.02f && jl > 0.005f && fabsf(jx * ty - jy * tx) < 0.04f * tl * jl && jx * tx + jy * ty > 0;
        if (same) {
            g_resetIdx = -1; ++g_nResetMatched; g_jitScaleMilli = (int)lrintf(1000 * jl / tl);
            if (frame - lastResetFrame <= 6) ++g_nResetMerged; // already reset by the camera-cut check
            else { reset = true; why = "engine reset"; }
        } else if (g_nTrans.load() - g_resetN.load() > 4) {
            g_resetIdx = -1; ++g_nResetLate;
            if (frame - lastResetFrame <= 8) ++g_nResetMerged;
            else { reset = true; why = "engine reset (frame not matched, applied late)"; }
        }
    }
    if (j.cam && last.cam) {
        float d = 0, e = 0, dot = 0;
        for (int i = 0; i < 3; ++i) {
            d += (j.pos[i] - last.pos[i]) * (j.pos[i] - last.pos[i]);
            e += (j.prevPos[i] - last.pos[i]) * (j.prevPos[i] - last.pos[i]);
            dot += j.fwd[i] * last.fwd[i];
        }
        dist = sqrtf(d); prevErr = sqrtf(e);
        ang = acosf(dot > 1 ? 1 : dot < -1 ? -1 : dot) * 57.2958f;
        const bool cut = ang > 35.0f || (dist > 3.0f && dist > 15.0f * ema);
        if (cut && !reset) { reset = true; why = "camera cut"; ++g_nResetCut; }
        if (!cut) ema = ema * 0.95f + (dist < 0.05f ? 0.05f : dist) * 0.05f;
        static int logs = 0;
        if ((cut || ang > 10.0f || dist > 1.0f + 6.0f * ema) && logs++ < 300)
            Log("camera: frame %llu turned %.1f deg, moved %.2f (typical %.2f), engine prev-position error %.2f%s",
                frame, ang, dist, ema, prevErr, cut ? " -> CUT" : "");
    }
    if (j.cam) last = j;
    if (reset) lastResetFrame = frame;
    if (reset) {
        static int logs = 0;
        if (logs++ < 300) Log("history reset (%s): frame %llu, jitter (%.3f, %.3f), camera turned %.1f deg, moved %.2f", why, frame, jx, jy, ang, dist);
    }
    return reset;
}

// Upscaler GPU time for the menu: D3D11 timestamps around each run (evaluate + copy back). For the D3D12 backends (AMD
// FSR runtime, XeSS) that interval also holds the wait for their D3D12 queue (measured: up to a whole frame), so their own
// queue timestamps are shown instead (the D3D11-side sharpening and copy-back after XeSS are then not included). The capture copies at the TAA point are not included. Read back without stalling, a few frames late.
// The built-in FSR port reports its own timer instead: it clears the context state before its work when the state need
// not be kept, and a timestamp query begun before that ClearState read back as ~0.01 ms (measured on an RTX 5070 Ti).
namespace { struct GpuQ { ID3D11Query* dj = nullptr; ID3D11Query* t0 = nullptr; ID3D11Query* t1 = nullptr; bool pending = false; };
            GpuQ g_gq[4]; ID3D11Device* g_gqDev = nullptr; bool g_gqFailed = false; std::atomic<float> g_upGpuMs{ 0.0f }; }
// The engine's own per-frame call; the anti-aliasing passes seen where that is not hooked (test program).
unsigned long long Hook_EngineFrames() { const unsigned long long n = g_nTrans.load(std::memory_order_relaxed); return n ? n : g_nSplit.load(std::memory_order_relaxed); }
float Hook_UpscalerGpuMs()
{
    if (Overlay_Upscaler() == kUpFSR && Fsr_BuiltinActive()) { const float ms = Fsr11_GpuMs(nullptr); return ms > 0 ? ms : 0.0f; }
    // D3D12 backends: their own queue's timestamps (the D3D11 timer also counts the wait for that queue)
    if (Overlay_Upscaler() == kUpFSR) { const float ms = Fsr_AmdGpuMs(); if (ms > 0) return ms; }
    if (Overlay_Upscaler() == kUpXeSS) { const float ms = Xess_GpuMs(); if (ms > 0) return ms; }
    return g_upGpuMs.load(std::memory_order_relaxed);
}
static void GpuTimePoll(ID3D11DeviceContext* imm)
{
    for (auto& q : g_gq) {
        if (!q.pending) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{}; UINT64 a = 0, b = 0;
        if (imm->GetData(q.dj, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            imm->GetData(q.t0, &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            imm->GetData(q.t1, &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        q.pending = false;
        if (dj.Disjoint || !dj.Frequency || b < a) continue;
        const float ms = (float)((b - a) * 1000.0 / dj.Frequency), o = g_upGpuMs.load(std::memory_order_relaxed);
        g_upGpuMs.store(o > 0 ? o * 0.9f + ms * 0.1f : ms, std::memory_order_relaxed);
    }
}
static GpuQ* GpuTimeBegin(ID3D11DeviceContext* imm)
{
    if (g_gqFailed) return nullptr;
    {   // the queries belong to one device: a new device (recreated by the game) starts a new set
        ID3D11Device* d = nullptr; imm->GetDevice(&d);
        if (d != g_gqDev) {
            for (auto& q : g_gq) { if (q.dj) q.dj->Release(); if (q.t0) q.t0->Release(); if (q.t1) q.t1->Release(); q = GpuQ{}; }
            g_gqDev = d;
        }
        if (d) d->Release();
    }
    GpuTimePoll(imm);
    for (auto& q : g_gq) {
        if (q.pending) continue;
        if (!q.dj) {
            ID3D11Device* d = nullptr; imm->GetDevice(&d);
            const D3D11_QUERY_DESC qd{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 }, qt{ D3D11_QUERY_TIMESTAMP, 0 };
            const bool ok = d && SUCCEEDED(d->CreateQuery(&qd, &q.dj)) && SUCCEEDED(d->CreateQuery(&qt, &q.t0)) && SUCCEEDED(d->CreateQuery(&qt, &q.t1));
            if (d) d->Release();
            if (!ok) { g_gqFailed = true; Log("upscaler GPU timing unavailable (timestamp queries refused)"); return nullptr; }
        }
        imm->Begin(q.dj); imm->End(q.t0);
        return &q;
    }
    return nullptr; // all four still in flight: skip this one
}
static void GpuTimeEnd(ID3D11DeviceContext* imm, GpuQ* q) { if (q) { imm->End(q->t1); imm->End(q->dj); q->pending = true; } }

// Test switch RELINK_TEST_SKIPFAIL=run | capture | tup: with passes left out, every 50th frame fails there.
#ifdef RELINK_DEV
static bool SkipTestFail(char what)
{
    static wchar_t ev[12]; static const bool on = DevEnv(L"RELINK_TEST_SKIPFAIL", ev, 12); static std::atomic<int> n{ 0 };
    return on && (char)ev[0] == what && g_taaCold.load() > 0 && ++n % 50 == 0;
}
#else
static constexpr bool SkipTestFail(char) { return false; }
#endif

// The capture's jitter and history reset: from the view constants of the frame being executed, if they were seen.
static bool g_jitKnown = false; // or at least from the engine's own index. That one is off for minutes at a time in some sessions, so it is not enough in a build the mod had to search
static void CaptureJitter(DlssCapture& cap)
{
    static uint64_t lastSeq = 0;
    g_jitKnown = (!BuildSearched() && g_jitIdx.load(std::memory_order_relaxed) >= 0) || (g_execJit.valid && g_execJitSeq != lastSeq);
    if (g_execJit.valid && g_execJitSeq != lastSeq) { // a view cb was executed since the last capture
        lastSeq = g_execJitSeq;
        const float jx = g_execJit.x * cap.renderW * 0.5f, jy = g_execJit.y * cap.renderH * 0.5f; // NDC -> render px (y up)
        const bool differ = fabsf(jx - cap.jitterX) > 0.02f || fabsf(jy - cap.jitterY) > 0.02f;
        if (differ) ++g_nJitDisagree;
        static int logs = 0;
        if (logs++ < 24) Log("jitter: view cb (%.3f, %.3f) px, Halton index at record time (%.3f, %.3f)%s",
                             jx, jy, cap.jitterX, cap.jitterY, differ ? "  <- differs" : "");
        cap.jitterX = jx; cap.jitterY = jy;
        ++g_nJitCb;
        cap.reset = HistoryReset(g_execJit, jx, jy, cap.reset);
    } else ++g_nJitTable;
}
static void CaptureForFrameGen(ID3D11DeviceContext* imm, const DlssCapture& cap, bool preserveState)
{
    const bool cam = g_execJit.valid && g_execJit.view[15] != 0; // not read yet in the frame after it was switched on
    FrameGen_Capture(imm, cap, cam ? g_execJit.view : nullptr, cam ? g_execJit.proj : nullptr, preserveState);
}

// Immediate context, in execution order. True: the capture / the upscaler run worked (both, for a marker with both).
static bool DoMarker(ID3D11DeviceContext* imm, const Marker& m, bool preserveState)
{
    static std::atomic<int> seq{ 0 };
    if (seq++ < 40) LogDev("upscaler marker exec: %s%s", (m.kind & kMarkCapture) ? "capture " : "", (m.kind & kMarkRun) ? "run" : "");
    if (m.kind & (kMarkSnap | kMarkFg)) {
        if (m.kind & kMarkFg) {
            ++t_inDlss;
            if (m.cap.depthSrv) { DlssCapture cap = m.cap; CaptureJitter(cap); CaptureForFrameGen(imm, cap, preserveState); }
            if (m.output) FrameGen_HudLess(imm, m.output); // drawn just before: the game's own finished picture
            --t_inDlss;
        }
        if (m.kind & kMarkSnap) { MapNote("SNAPSHOT (game TAA image)"); ImgOnSnap(imm, m.output); }
        return true;
    }
    const UpBackend* be = Backend();
    if (!be) return false; // upscaler switched off since the marker was recorded
    {   // the game draws with another device now (made again after a driver reset, say): nothing of the old one fits
        ID3D11Device* d = nullptr; imm->GetDevice(&d); if (d) d->Release();
        const int up = Overlay_Upscaler(); ID3D11Device* const was = up >= 0 && up <= kUpXeSS ? g_upDev[up].load() : nullptr;
        if (was && was != d) { static int logs = 0; if (logs++ < 3) Log("the game draws with another Direct3D 11 device than the upscaler was made on: the game's own anti-aliasing stays until a restart"); Hook_UpscalerCannot(); return false; }
    }
    bool ok = true;
    HookedCtx* pi = GpuProf_On() ? FindCtx(imm) : nullptr;
    if (pi) GpuProf_Upscaler(imm, (int)(pi - g_vts), true);
    ++t_inDlss;
    DlssCapture cap = m.cap;
    if (m.kind & kMarkCapture) { CaptureJitter(cap); CountJitter(g_jitKnown); }
    MapNote((m.kind & kMarkCapture) && (m.kind & kMarkRun) ? "UPSCALER capture+run (native: output = TAA target)" : (m.kind & kMarkCapture) ? "UPSCALER capture (TAA inputs)" : "UPSCALER run (output = TUP target)");
    if (m.kind & kMarkCapture) {
        DlssCapture up = cap; if (HdrMod_On()) up.color = HdrMod_Fold(imm, cap.color, preserveState);
        if (!up.color) Hook_UpscalerCannot();
        ok = !SkipTestFail('c') && up.color && be->capture(imm, up, preserveState);
        if (ok) { ++g_nCaptures; ImgOnCapture(imm, cap.color); }
    }
    if (m.kind & kMarkCapture) CaptureForFrameGen(imm, cap, preserveState);
    if (m.kind & kMarkRun) {
        static const UpBackend* timedBe = nullptr;
        if (be != timedBe) { timedBe = be; g_upGpuMs.store(0.0f, std::memory_order_relaxed); } // a new upscaler: a new average
        const bool ownTimer = be == &kFsrBackend && Fsr_BuiltinActive();
        AutoRes_OnUpscaler(imm);
        GpuQ* gq = ownTimer ? nullptr : GpuTimeBegin(imm);
        ID3D11Resource* const to = HdrMod_On() ? HdrMod_Target(imm, m.output) : m.output;
        if (!to) Hook_UpscalerCannot();
        const bool ran = !SkipTestFail('r') && to && be->run(imm, to, preserveState) && (to == m.output || HdrMod_Unfold(imm, m.output, preserveState));
        GpuTimeEnd(imm, gq);
        ok = ran;
        if (ran) { ++g_nDlssOk; if (g_jitKnown && !(m.kind & kMarkCapture)) ++g_proofUp; ImgOnRun(imm, m.output); }
        else if (be->ready()) ++g_nRunNoCap; // no capture since the last run: the game's TAA image stays
        else ++g_nDlssFail;
        FrameGen_HudLess(imm, ran ? m.output : nullptr); // no upscaled picture: the target is only filled later (SkipAfterRun)
    }
    --t_inDlss;
    if (pi) GpuProf_Upscaler(imm, (int)(pi - g_vts), false);
    return ok;
}

// ---------------------------------------------------------------- the game's own passes left out ([upscaler] skip_game_passes)
// While an upscaler runs, the results of the game's TAA and TUP draws are overwritten. v10a-d left them out while
// RECORDING, and flickered: at that point nobody knows whether the two draws will pair up or the upscaler will succeed.
// Here every draw is recorded as always, but into a command list of its own (one more cut before it), and
// HookExecCL decides at EXECUTION, in GPU order, whether that list runs:
//   TAA: left out only after kSkipStreak good frames in a row with the same upscaler, sizes and a TAA output whose TUP
//        draw is known to be found, no screenshot / dump pending, and only when this frame's capture has worked;
//   TUP: left out exactly when this frame's TAA was (it would only scale the old picture); the upscaler writes the target
//        right after it.
// If the upscaler then fails, FallbackPicture scales this frame's own colour input into the target. The game's TAA
// history is stale after that: until it has been drawn kTaaWarm times again ("cold"), a frame without the upscaler
// shows that picture too, also right after a switch to the game's TAA, and the engine is asked to reset its history.
static constexpr int kSkipStreak = 60, kTaaWarm = 6;
static struct {
    const UpBackend* be; UINT rw, rh, ow, oh; int streak;    // good frames in a row with this upscaler and these sizes
    ID3D11Resource* paired[4]; int nPaired;                  // TAA outputs whose TUP draw was found in this streak (compared only)
    ID3D11Resource* taa;                                     // last TAA draw: its output (compared only) ...
    ID3D11Resource* color; UINT cw, ch;                      // ... and its colour input (one reference) with the render size
    bool open, left;                                         // its run marker is still to come; its output is stale (left out)
    bool off, asked; int lost, failed;                       // off: gave up for this session, after 3 missed TUPs or 3 failed runs
} g_sk;
static std::atomic<uint64_t> g_nSkipTaa{ 0 }, g_nSkipTup{ 0 }, g_nSkipFallback{ 0 }, g_nSkipLost{ 0 };

static struct { ID3D11Device* dev; ID3D11VertexShader* vs; ID3D11PixelShader* ps; ID3D11SamplerState* smp; } g_fb;
static bool FallbackInit(ID3D11DeviceContext* imm) // before anything is left out: no shader compile in the middle of a failure
{
    ID3D11Device* d = nullptr; imm->GetDevice(&d);
    if (!d) return false;
    const bool same = d == g_fb.dev; d->Release(); // compared only
    if (same) return g_fb.smp != nullptr;
    if (g_fb.vs) g_fb.vs->Release(); if (g_fb.ps) g_fb.ps->Release(); if (g_fb.smp) g_fb.smp->Release();
    g_fb = { d };
    static const char src[] = "Texture2D t:register(t0);SamplerState s:register(s0);"
        "void V(uint i:SV_VertexID,out float2 u:U,out float4 p:SV_Position){u=float2((i<<1)&2,i&2);p=float4(u*float2(2,-2)+float2(-1,1),0,1);}"
        "float4 P(float2 u:U):SV_Target{return float4(t.SampleLevel(s,u,0).rgb,1);}";
    ID3DBlob *v = nullptr, *p = nullptr;
    if (SUCCEEDED(D3DCompile(src, sizeof(src) - 1, nullptr, nullptr, nullptr, "V", "vs_4_0", 0, 0, &v, nullptr)) &&
        SUCCEEDED(D3DCompile(src, sizeof(src) - 1, nullptr, nullptr, nullptr, "P", "ps_4_0", 0, 0, &p, nullptr))) {
        D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (SUCCEEDED(d->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &g_fb.vs)) &&
            SUCCEEDED(d->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &g_fb.ps))) d->CreateSamplerState(&sd, &g_fb.smp);
    }
    if (v) v->Release(); if (p) p->Release();
    return g_fb.smp != nullptr;
}

// The frame's colour input (the scene before TAA), scaled to fill `out`. Leaves the state cleared, like the game's lists do.
static bool FallbackPicture(ID3D11DeviceContext* imm, ID3D11Resource* color, UINT rw, UINT rh, ID3D11Resource* out)
{
    D3D11_TEXTURE2D_DESC a{}, b{}; ID3D11Texture2D *ta = nullptr, *tb = nullptr;
    if (!color || !out || color == out || !rw || !rh || !FallbackInit(imm)) return false;
    if (SUCCEEDED(color->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&ta))) { ta->GetDesc(&a); ta->Release(); }
    if (SUCCEEDED(out->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tb))) { tb->GetDesc(&b); tb->Release(); }
    auto fmt = [](DXGI_FORMAT f) { return f == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM : f == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT : f; };
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{}; sd.Format = fmt(a.Format); sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1;
    D3D11_RENDER_TARGET_VIEW_DESC rd{}; rd.Format = fmt(b.Format); rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ID3D11ShaderResourceView* srv = nullptr; ID3D11RenderTargetView* rtv = nullptr;
    const bool ok = ta && tb && SUCCEEDED(g_fb.dev->CreateShaderResourceView(color, &sd, &srv)) && SUCCEEDED(g_fb.dev->CreateRenderTargetView(out, &rd, &rtv));
    if (ok) {
        ++t_inDlss;
        imm->ClearState();
        // the picture can fill only a part of its texture: the viewport is larger than the target by that ratio
        D3D11_VIEWPORT vp{ 0, 0, (float)b.Width * a.Width / rw, (float)b.Height * a.Height / rh, 0, 1 };
        imm->OMSetRenderTargets(1, &rtv, nullptr); imm->RSSetViewports(1, &vp);
        imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        imm->VSSetShader(g_fb.vs, nullptr, 0); imm->PSSetShader(g_fb.ps, nullptr, 0);
        imm->PSSetShaderResources(0, 1, &srv); imm->PSSetSamplers(0, 1, &g_fb.smp);
        imm->Draw(3, 0);
        imm->ClearState();
        --t_inDlss;
    }
    if (srv) srv->Release(); if (rtv) rtv->Release();
    return ok;
}

static bool CaptureBusy();                       // a screenshot, dump, trace or frame map is running
static void SkipBreak() { g_sk.streak = 0; g_sk.nPaired = 0; }

// A TAA draw is about to execute: remember what a fallback picture for this frame needs.
static void SkipNewFrame(const Marker& m)
{
    if (g_sk.open && g_sk.left) {              // last frame's TAA was left out and its TUP never came: one stale picture
        SkipBreak(); ++g_nSkipLost;
        if (++g_sk.lost == 3) { g_sk.off = true; Log("skip_game_passes: the game's upscale pass was missed 3 times, its own passes are drawn from now on"); }
    }
    if (g_sk.color) g_sk.color->Release();
    g_sk.color = m.cap.color; g_sk.color->AddRef();
    g_sk.taa = m.taa; g_sk.cw = m.cap.renderW; g_sk.ch = m.cap.renderH; g_sk.open = true; g_sk.left = false;
}

static bool MayLeaveOut(const Marker& m)
{
    if (!(m.kind & kMarkCapture)) return g_sk.open && g_sk.left && m.taa == g_sk.taa; // TUP: its input is stale anyway
    const UpBackend* be = Backend();
    if (g_sk.off || !SkipOn() || g_sk.streak < kSkipStreak || !be || be != g_sk.be || !be->ready() || CaptureBusy()) return false;
    if (m.cap.renderW != g_sk.rw || m.cap.renderH != g_sk.rh || ((m.kind & kMarkRun) && (m.outW != g_sk.ow || m.outH != g_sk.oh))) return false;
    for (int i = 0; i < g_sk.nPaired; ++i) if (g_sk.paired[i] == m.taa) return true;
    return false;
}

// The run marker of a frame: count the streak, or repair the picture.
static void SkipAfterRun(ID3D11DeviceContext* imm, const Marker& m, bool ok)
{
    const bool open = g_sk.open; g_sk.open = false;
    if (m.taa != g_sk.taa || (!open && !g_sk.left)) return; // not this frame's TAA output, or one that holds a good picture
    const UpBackend* be = Backend();
    if (!ok) {
        SkipBreak();
        if ((!be || !be->ready()) && !g_sk.asked && g_taaCold.load() > 0) { g_sk.asked = true; g_wantTaaReset = true; }
        if (!g_sk.left && g_taaCold.load() <= 0) return; // the game's TAA picture is good
        const bool drawn = FallbackPicture(imm, g_sk.color, g_sk.cw, g_sk.ch, m.output);
        ++g_nSkipFallback;
        static int logs = 0;
        if (logs++ < 10) Log("skip_game_passes: no upscaled picture for this frame, %s", drawn ? "plain scaling shown instead" : "and plain scaling FAILED");
        return;
    }
    if (m.kind & kMarkCapture) g_sk.left = false; // native size: the upscaler's picture is in the TAA output
    if (!open) return;
    if (be != g_sk.be || g_sk.cw != g_sk.rw || g_sk.ch != g_sk.rh || m.outW != g_sk.ow || m.outH != g_sk.oh) {
        SkipBreak(); g_sk.be = be; g_sk.rw = g_sk.cw; g_sk.rh = g_sk.ch; g_sk.ow = m.outW; g_sk.oh = m.outH;
    }
    if (g_sk.streak < kSkipStreak && ++g_sk.streak == kSkipStreak && !g_sk.off) {
        static int logs = 0;
        if (!FallbackInit(imm)) { g_sk.off = true; Log("skip_game_passes: fallback shader failed, the game's own passes are drawn"); }
        else if (logs++ < 20) Log("skip_game_passes: leaving out the game's own passes (%ux%u -> %ux%u)", g_sk.rw, g_sk.rh, g_sk.ow, g_sk.oh);
    }
    for (int i = 0; i < g_sk.nPaired; ++i) if (g_sk.paired[i] == m.taa) return;
    g_sk.paired[g_sk.nPaired < 4 ? g_sk.nPaired++ : 3] = m.taa;
}

// ---- recording side (game worker threads)
static void SetNext(HookedCtx* e, const Marker& m)
{
    CtxMarks& cm = g_marks[e - g_vts];
    if (cm.next.kind) ReleaseMarker(cm.next);
    cm.next = m;
}

// TAA draw (still drawn): capture its inputs right after it. Native render size: DLSS also runs there, into the
// TAA output (no TUP follows).
static void PrepareTaaMarker(ID3D11DeviceContext* ctx, HookedCtx* e, ID3D11ShaderResourceView** srv, int nSrv, ID3D11RenderTargetView** rtv)
{
    if (BuildOff() && !TaaCold()) return; // unknown game build: no markers. Cold: it stood down just now, and the game's TAA has to get going again
    ID3D11ShaderResourceView *col = nullptr, *dep = nullptr, *mot = nullptr;
    for (int i = 0; i < nSrv; ++i) if (srv[i]) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d; srv[i]->GetDesc(&d);
        if (d.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) continue;
        if (!col && Rgba8Family(d.Format)) col = srv[i];
        else if (!dep && d.Format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) dep = srv[i];
        else if (!mot && d.Format == DXGI_FORMAT_R16G16_FLOAT) mot = srv[i];
    }
    if (!col || !dep || !mot || !rtv[1]) {
        static int logs = 0;
        if (logs++ < 5) Log("DLSS: TAA bindings incomplete (colour %p depth %p motion %p out %p) - frame left to the game's TAA", col, dep, mot, rtv[1]);
        return;
    }
    Marker m{};
    m.kind = kMarkCapture;
    m.cap.color = ResOf(col); m.cap.motion = ResOf(mot); m.cap.depthSrv = dep; dep->AddRef();
    UINT ch = 0, cw = TexW(m.cap.color, &ch);
    D3D11_VIEWPORT vp[1] = {}; UINT nvp = 1; ctx->RSGetViewports(&nvp, vp);
    m.cap.renderW = nvp && vp[0].Width > 0 ? (UINT)vp[0].Width : cw;
    m.cap.renderH = nvp && vp[0].Height > 0 ? (UINT)vp[0].Height : ch;
    {   // largest render size = the engine's output size (automatic resolution sizes the upscaler inputs to it)
        UINT ow = 0, oh = 0;
        if (EngineOutputSize(&ow, &oh)) { m.cap.maxW = ow; m.cap.maxH = oh; }
        else { wchar_t ev[16]; if (DevEnv(L"RELINK_TEST_MAXIN", ev, 16) && swscanf_s(ev, L"%ux%u", &m.cap.maxW, &m.cap.maxH) != 2) { m.cap.maxW = cw * 2; m.cap.maxH = ch * 2; } } // test program: <width>x<height>, or 1: output = 2 x input
    }
    DlssCalib cal{}; Overlay_GetDlssCalib(&cal);
    int idx = g_jitIdx.load();
    if (idx >= 0) { idx = (idx - 1 + cal.jitterFrameOffset) & 63; // the engine is one frame ahead by now
        m.cap.jitterX = Halton(idx, 2) - 0.5f; m.cap.jitterY = Halton(idx, 3) - 0.5f; }
    m.cap.reset = g_resetPending.exchange(false);
    static std::atomic<int> seqLogs{ 0 };
    if (seqLogs++ < 8) LogDev("DLSS seq: TAA draw on thread %lu, jitter index %d (per-frame calls so far %llu)", GetCurrentThreadId(), g_jitIdx.load(), g_nTrans.load());

    ID3D11Resource* out = ResOf(rtv[1]);
    UINT th = 0, tw = TexW(out, &th), ew = 0, eh = 0;
    { wchar_t ev[4]; if (BuildOff() || (DevEnv(L"RELINK_TEST_NATIVE", ev, 4) && ev[0] == L'1')) { ew = tw; eh = th; } // it has stood down: the plain pictures go in here. Test program: as at 100 % scale
      else if (!EngineOutputSize(&ew, &eh)) ew = 0; }
    if (ew == tw && eh == th) { m.kind |= kMarkRun; m.output = out; out->AddRef(); }
    if (SkipOn() || TaaCold()) { m.taa = out; out->AddRef(); m.outW = tw; m.outH = th; }
    EnterCriticalSection(&g_splitLock);
    {
        const uint64_t now = g_nTaa.load(); int at = -1;
        for (int i = 0; i < 4; ++i) if (g_knownTaaOut[i] == out) at = i;
        if (at < 0) { // a new one: into an empty place, else into the one not seen the longest
            at = 0; for (int i = 0; i < 4; ++i) if (!g_knownTaaOut[i]) { at = i; break; } else if (g_knownTaaAt[i] < g_knownTaaAt[at]) at = i;
            if (g_knownTaaOut[at]) g_knownTaaOut[at]->Release();
            g_knownTaaOut[at] = out; out->AddRef(); g_knownTaaSize[at] = (tw & 0xFFFF) << 16 | (th & 0xFFFF);
        }
        g_knownTaaAt[at] = now;
        for (int i = 0; i < 4; ++i) if (g_knownTaaOut[i] && now - g_knownTaaAt[i] > 120) { g_knownTaaOut[i]->Release(); g_knownTaaOut[i] = nullptr; g_knownTaaSize[i] = 0; } // of another render size: up to 33 MB each
    }
    LeaveCriticalSection(&g_splitLock);
    out->Release();
    if (!DlssActive() && !TaaCold()) { // a screenshot with the game's TAA: native size -> the TAA output is the finished image
        m.kind = ((m.kind & kMarkRun) && g_snapWant ? kMarkSnap : 0) | (FgWithTaa() ? kMarkFg : 0);
        if (!m.kind) { ReleaseMarker(m); return; }
        if (m.taa) { m.taa->Release(); m.taa = nullptr; } // nothing of the game's is left out here
    }
    SetNext(e, m);
    ++g_nSplit;
}

// Fullscreen draw: TUP if it reads a known TAA output and writes a larger target. DLSS runs right after it and
// overwrites that target (the game's TUP result stays if no capture is available).
static void PrepareTupMarker(ID3D11DeviceContext* ctx, HookedCtx* e)
{
    if (BuildOff() && !TaaCold()) return; // as above
    ID3D11RenderTargetView* rtv = nullptr; ctx->OMGetRenderTargets(1, &rtv, nullptr);
    ID3D11Resource* rt = ResOf(rtv); if (rtv) rtv->Release();
    if (!rt) return;
    UINT rh = 0, rw = TexW(rt, &rh);
    bool larger = false; // than a TAA output: only a few of about 30 fullscreen draws a frame are, the others need no look at their 128 inputs
    for (auto& k : g_knownTaaSize) { const uint32_t s = k.load(std::memory_order_relaxed), w = s >> 16, h = s & 0xFFFF; larger |= s && rw >= w && rh >= h && (rw > w || rh > h); }
    if (!larger) { rt->Release(); return; }
    ID3D11Resource* taa = nullptr;
    {
        ID3D11ShaderResourceView* srv[kSrvSlots] = {};
        ctx->PSGetShaderResources(0, kSrvSlots, srv);
        EnterCriticalSection(&g_splitLock);
        for (auto v : srv) if (v) {
            ID3D11Resource* r = ResOf(v);
            for (auto k : g_knownTaaOut) if (k && k == r && !taa) taa = k;
            if (r) r->Release();
        }
        if (taa) taa->AddRef();
        LeaveCriticalSection(&g_splitLock);
        for (auto v : srv) if (v) v->Release();
    }
    if (!taa) { rt->Release(); return; }
    UINT th = 0, tw = TexW(taa, &th);
    if (!(rw >= tw && rh >= th && (rw > tw || rh > th))) { rt->Release(); taa->Release(); return; }
    if (SkipTestFail('t')) { rt->Release(); taa->Release(); return; }
    Marker m{}; m.kind = DlssActive() || TaaCold() ? kMarkRun : (g_snapWant ? kMarkSnap : 0) | (FgWithTaa() ? kMarkFg : 0); m.output = rt;
    if (!m.kind) { rt->Release(); taa->Release(); return; }
    if ((m.kind & kMarkRun) && (SkipOn() || TaaCold())) { m.taa = taa; m.outW = rw; m.outH = rh; } else taa->Release();
    SetNext(e, m);
    ++g_nTupMarks;
    static std::atomic<int> logs{ 0 };
    if (logs++ < 3) Log("DLSS: TUP draw found (TAA output %ux%u -> target %ux%u); DLSS runs right after it", tw, th, rw, rh);
}

// Cuts the deferred list here; m (kind 0: none) runs after the part recorded so far.
static bool CutList(ID3D11DeviceContext* ctx, HookedCtx* e, const Marker& m)
{
    CtxMarks& cm = g_marks[e - g_vts];
    ID3D11CommandList* l = nullptr;
    if (cm.n < kMaxSeg) GpuProf_ListEnding(ctx, (int)(e - g_vts));
    HRESULT hr = cm.n < kMaxSeg ? OrigFinish(ctx)(ctx, TRUE, &l) : E_OUTOFMEMORY;
    if (FAILED(hr) || !l) {
        uint64_t n = ++g_nCutFail;
        if (n <= 5) Log("DLSS: could not cut the command list (0x%08X, %d cuts in this list)", hr, cm.n);
        return false;
    }
    const int ci = (int)(e - g_vts);
    cm.s[cm.n].list = l; cm.s[cm.n].m = m; cm.s[cm.n].jit = g_pendJit[ci]; g_pendJit[ci].valid = false; g_vcbBind[ci].refused = nullptr; ++cm.n;
    MapEndList(e, l); GpuProf_ListDone(ci, l);
    return true;
}

// Before a TAA / TUP draw that may be left out: it gets a command list of its own.
static void CutBefore(ID3D11DeviceContext* ctx, HookedCtx* e, UINT verts)
{
    CtxMarks& cm = g_marks[e - g_vts];
    if (!cm.next.taa || KindOf(ctx) == kImm || cm.n + 2 > kMaxSeg || !CutList(ctx, e, Marker{})) return;
    cm.next.own = true;
    if (GpuProf_On()) GpuProf_Work(ctx, (int)(e - g_vts), false, verts, 1); // the draw's own list needs its own start mark
}

// After the game's draw: cut the deferred list here so the marker runs between the two halves.
static void PlaceMarker(ID3D11DeviceContext* ctx, HookedCtx* e)
{
    CtxMarks& cm = g_marks[e - g_vts];
    if (!cm.next.kind) return;
    Marker m = cm.next; memset(&cm.next, 0, sizeof(cm.next));
    if (KindOf(ctx) == kImm) { // test program: the immediate context runs it in place
        if (g_immMt) g_immMt->Enter();
        DoMarker(ctx, m, true); // mid-recording on the immediate context: keep its state
        if (g_immMt) g_immMt->Leave();
        ReleaseMarker(m);
        return;
    }
    if (!CutList(ctx, e, m)) { ReleaseMarker(m); return; }
    static std::atomic<int> seq{ 0 };
    if (seq++ < 40) LogDev("DLSS marker placed: %s%s on context #%d (cut %d)", (m.kind & kMarkCapture) ? "capture " : "", (m.kind & kMarkRun) ? "run" : "", (int)(e - g_vts), cm.n);
}

// Game's FinishCommandList: the cuts made in this list are queued with it for ExecuteCommandList.
static void EndMarks(ID3D11DeviceContext* ctx, HRESULT hr, ID3D11CommandList* l2)
{
    HookedCtx* e = FindCtx(ctx);
    if (!e) return;
    CtxMarks& cm = g_marks[e - g_vts];
    FlushViewBind(e);
    if (cm.next.kind) ReleaseMarker(cm.next); // never placed (no draw after it in this list)
    const Jit tail = g_pendJit[e - g_vts]; g_pendJit[e - g_vts].valid = false; g_vcbBind[e - g_vts].refused = nullptr;
    if (!cm.n) {
        if (tail.valid && SUCCEEDED(hr) && l2) { // a list without markers that wrote the view cb
            EnterCriticalSection(&g_splitLock);
            int n = g_nListJit.load(), i = 0;
            while (i < n && g_listJit[i].l != l2) ++i;
            if (i == n) {
                if (n == kMaxListJit) { memmove(&g_listJit[0], &g_listJit[1], sizeof(ListJit) * (kMaxListJit - 1)); i = --n; }
                g_nListJit.store(n + 1);
            }
            g_listJit[i] = { l2, tail };
            LeaveCriticalSection(&g_splitLock);
        }
        return;
    }
    ReadyChain rc{}; rc.l2 = l2; rc.n = cm.n; rc.tail = tail; memcpy(rc.s, cm.s, sizeof(Segment) * cm.n);
    cm.n = 0;
    if (FAILED(hr) || !l2) { for (int i = 0; i < rc.n; ++i) { rc.s[i].list->Release(); ReleaseMarker(rc.s[i].m); } return; }
    EnterCriticalSection(&g_splitLock);
    for (int i = 0; i < g_nReady; ++i) if (g_ready[i].l2 == l2) { // same address: that list was never seen executing
        ReadyChain& o = g_ready[i];
        for (int k = 0; k < o.n; ++k) { o.s[k].list->Release(); ReleaseMarker(o.s[k].m); }
        memmove(&g_ready[i], &g_ready[i + 1], sizeof(ReadyChain) * (g_nReady - i - 1)); --g_nReady;
        uint64_t n = ++g_nStale;
        if (n <= 5) Log("DLSS: stale marked list dropped (its ExecuteCommandList bypassed the hook)");
        break;
    }
    if (g_nReady == kMaxReady) { // never executed: drop the oldest
        ReadyChain& o = g_ready[0];
        for (int i = 0; i < o.n; ++i) { o.s[i].list->Release(); ReleaseMarker(o.s[i].m); }
        memmove(&g_ready[0], &g_ready[1], sizeof(ReadyChain) * (kMaxReady - 1)); --g_nReady;
        static int logs = 0; if (logs++ < 3) Log("DLSS: marked list queue full, dropping the oldest");
    }
    g_ready[g_nReady++] = rc;
    LeaveCriticalSection(&g_splitLock);
}

static bool TakeReady(ID3D11CommandList* l2, ReadyChain* out)
{
    bool found = false;
    EnterCriticalSection(&g_splitLock);
    for (int i = 0; i < g_nReady; ++i) if (g_ready[i].l2 == l2) {
        *out = g_ready[i]; memmove(&g_ready[i], &g_ready[i + 1], sizeof(ReadyChain) * (g_nReady - i - 1)); --g_nReady; found = true; break;
    }
    LeaveCriticalSection(&g_splitLock);
    return found;
}

// The game's D3D11 device (the real one under ReShade), one reference held. The game makes three when it starts and draws with
// the last, so until its command lists run the newest one counts. From then on it is the device they run on: one made
// later (a helper window, a test for a card) must not get the frame timer and Reflex. Other tools' own devices reach the
// same hooks, so only those the game made count.
static std::atomic<ID3D11Device*> g_realDev{ nullptr };
static std::atomic<ID3D11DeviceContext*> g_drawCtx{ nullptr };          // compared only, like the next line
static std::atomic<ID3D11Device*> g_madeDev[8]; static std::atomic<unsigned> g_nMadeDev{ 0 }; // the last eight, made through the game's import
static void UseDeviceOf(ID3D11DeviceContext* imm)
{
    ID3D11Device* d = nullptr; imm->GetDevice(&d);
    if (!d) return;
    bool game = false;
    for (auto& m : g_madeDev) game |= m == d;
    if (!game) { d->Release(); return; }
    if (d != g_realDev) g_realDev = d; else d->Release(); // the old one keeps its reference, another thread may be using it just now
    g_drawCtx = imm;
}

// Render thread (immediate context): lazy NGX init, free the feature when DLSS is deselected.
static void DlssHousekeeping(ID3D11DeviceContext* imm)
{
    if (imm != g_drawCtx) UseDeviceOf(imm);
    if (!g_immMt) imm->QueryInterface(__uuidof(ID3D11Multithread), (void**)&g_immMt);
    static int last = -1; static bool triedDlss = false, triedFsr = false, triedXess = false, freeDlss = false;
    int up = Overlay_Upscaler();
    bool* tried = up == kUpDLSS ? &triedDlss : up == kUpFSR ? &triedFsr : up == kUpXeSS ? &triedXess : nullptr;
    if (tried && !*tried && !(up == kUpDLSS && Dlss_Aside())) { // while DLSS-FG starts, NGX is busy for seconds: the game's TAA shows the picture meanwhile
        *tried = true;
        ID3D11Device* d = nullptr; imm->GetDevice(&d);
        // While DLSS-FG adds pictures, on the Present thread. Only then: the game's loading threads would wait too
        const bool lock = up == kUpDLSS && g_immMt && FrameGen_RealLimit() > 0;
        if (lock) g_immMt->Enter();
        if (d) { g_upDev[up] = d; if (up == kUpDLSS) Dlss_EnsureInit(d); else if (up == kUpFSR) Fsr_EnsureInit(d); else Xess_EnsureInit(d); d->Release(); }
        if (lock) g_immMt->Leave();
    }
    if (up != last) {
        SkipBreak();
        if (last == kUpDLSS) freeDlss = true;
        if (last == kUpFSR) Fsr_ReleaseFeature();
        if (last == kUpXeSS) Xess_ReleaseFeature();
        if (!tried) HdrMod_Release();                // off or the game's TAA
    }
    last = up;
    if (freeDlss && !Dlss_Aside()) {
        freeDlss = false;
        if (up != kUpDLSS) { if (g_immMt) g_immMt->Enter(); Dlss_ReleaseFeature(); if (g_immMt) g_immMt->Leave(); } // else chosen again meanwhile
    }
    static int idle = 0; // no upscaler for a few seconds: give the last colour input and the TAA outputs back
    if (DlssActive() || FgWithTaa() || g_snapWant) idle = 0;
    else if (++idle >= 2000) {
        idle = 0;
        if (g_sk.color) { g_sk.color->Release(); g_sk.color = nullptr; g_sk.taa = nullptr; g_sk.open = g_sk.left = false; }
        EnterCriticalSection(&g_splitLock);
        for (int i = 0; i < 4; ++i) if (g_knownTaaOut[i]) { g_knownTaaOut[i]->Release(); g_knownTaaOut[i] = nullptr; g_knownTaaSize[i] = 0; }
        LeaveCriticalSection(&g_splitLock);
    }
}

// returns true when the TAA draw must be skipped
static bool OnTAA(ID3D11DeviceContext* ctx, HookedCtx* e, ID3D11ShaderResourceView** srv, int nSrv, ID3D11RenderTargetView** rtv, const char* motionSrc)
{
    ++g_nTaa;
    SeeTaaDraw(ctx);
    bool skip = false;
    if (Overlay_Upscaler() == kUpOff) {
        skip = ReplaceTaaWithCopy(ctx, srv, nSrv, rtv);
        if (FgWithTaa()) PrepareTaaMarker(ctx, e, srv, nSrv, rtv);
    } else if (DlssActive() || TaaCold() || (g_snapWant && Overlay_Upscaler() == kUpGameTAA) || FgWithTaa()) PrepareTaaMarker(ctx, e, srv, nSrv, rtv); // drawn normally; DLSS captures right after
    (void)e; int kind = KindOf(ctx); // entries can be stale after address reuse; ask the runtime
    if (!g_loggedSig.exchange(true)) {
        Log("TAA draw recognised on %s context %p; motion vectors %s", kind == kImm ? "immediate" : "deferred", ctx, motionSrc);
        for (int i = 0; i < nSrv; ++i) if (srv[i]) {
            D3D11_SHADER_RESOURCE_VIEW_DESC d; srv[i]->GetDesc(&d);
            ID3D11Resource* r; srv[i]->GetResource(&r); ID3D11Texture2D* t = nullptr; D3D11_TEXTURE2D_DESC td{};
            if (SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) { t->GetDesc(&td); t->Release(); }
            r->Release();
            const char* n = FmtName(d.Format);
            Log("  SRV t%d: fmt %s(%d) %ux%u", i, n ? n : "?", (int)d.Format, td.Width, td.Height);
        }
        for (int i = 0; i < 8; ++i) if (rtv[i]) {
            D3D11_RENDER_TARGET_VIEW_DESC d; rtv[i]->GetDesc(&d);
            const char* n = FmtName(d.Format);
            Log("  RTV u%d: fmt %s(%d)", i, n ? n : "?", (int)d.Format);
        }
        Log("Press F10 in-game to dump 3 consecutive frames to relink_dumps\\");
        wchar_t ev[8];
        if (DevEnv(L"RELINK_HOOK_AUTODUMP", ev, 8) && ev[0] == L'1') { ++g_dumpSet; g_dumpFrames = 3; }
    }

    // Render-scale experiment: log whenever the TAA's texture sizes or viewport change. A scaled engine path
    // may shrink the textures, or keep them full size and render into a smaller viewport.
    {
        char sz[256] = ""; int len = 0;
        auto dims = [](ID3D11View* v, UINT* w, UINT* h) {
            ID3D11Resource* r = nullptr; v->GetResource(&r); ID3D11Texture2D* t = nullptr; *w = *h = 0;
            if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) { D3D11_TEXTURE2D_DESC td; t->GetDesc(&td); *w = td.Width; *h = td.Height; t->Release(); }
            if (r) r->Release();
        };
        for (int i = 0; i < nSrv && len < 200; ++i) if (srv[i]) { UINT w, h; dims(srv[i], &w, &h); len += sprintf_s(sz + len, sizeof(sz) - len, "t%d:%ux%u ", i, w, h); }
        for (int i = 0; i < 2 && len < 220; ++i) if (rtv[i]) { UINT w, h; dims(rtv[i], &w, &h); len += sprintf_s(sz + len, sizeof(sz) - len, "u%d:%ux%u ", i, w, h); }
        D3D11_VIEWPORT vp[1] = {}; UINT nvp = 1; ctx->RSGetViewports(&nvp, vp);
        if (nvp) sprintf_s(sz + len, sizeof(sz) - len, "viewport %.0fx%.0f@%.0f,%.0f", vp[0].Width, vp[0].Height, vp[0].TopLeftX, vp[0].TopLeftY);
        static char last[256];
        EnterCriticalSection(&g_sigLock);
        bool changed = strcmp(last, sz) != 0;
        if (changed) strcpy_s(last, sz);
        LeaveCriticalSection(&g_sigLock);
        if (changed) Log("TAA sizes: %s", sz);
    }

    if (g_traceRequest.exchange(false)) {
        Log("trace start on %s context %p (TAA draw = +1)", kind == kImm ? "immediate" : "deferred", ctx);
        g_traceCtx = ctx; g_traceLeft = 16;
        TraceDraw(ctx, "TAA-Draw", 4);
    }

    int left = g_dumpFrames.load();
    if (left <= 0 || !g_dumpFrames.compare_exchange_strong(left, left - 1)) return skip;
    int frame = 3 - left, set = g_dumpSet.load();
    wchar_t dir[MAX_PATH]; swprintf_s(dir, L"%s\\relink_dumps", g_dir); CreateDirectoryW(dir, nullptr);
    bool haveColor = false;
    for (int i = 0; i < nSrv; ++i) if (srv[i]) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d; srv[i]->GetDesc(&d);
        const wchar_t* tag = nullptr;
        if (d.Format == DXGI_FORMAT_R16G16_FLOAT) tag = L"motion";
        else if (!haveColor && (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) { tag = L"color"; haveColor = true; }
        if (!tag) continue;
        wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\set%02d_f%d_%s_t%d.dds", dir, set, frame, tag, i);
        if (kind == kImm) {
            bool ok = DumpSRV(ctx, srv[i], p);
            Log("dump set %d frame %d %ls t%d -> %s", set, frame, tag, i, ok ? "ok" : "FAILED");
            continue;
        }
        PendingDump pd{}; pd.def = ctx; pd.set = set; pd.frame = frame; wcscpy_s(pd.path, p);
        pd.stg = MakeStagingCopy(ctx, srv[i], &pd.fmt, &pd.w, &pd.h);
        if (!pd.stg) { Log("dump set %d frame %d %ls t%d -> FAILED (no staging copy)", set, frame, tag, i); continue; }
        EnterCriticalSection(&g_pendLock);
        if (g_nPend < kMaxPending) g_pend[g_nPend++] = pd; else { pd.stg->Release(); Log("pending dump queue full"); }
        LeaveCriticalSection(&g_pendLock);
        Log("dump set %d frame %d %ls t%d -> copy recorded on deferred context, waiting for ExecuteCommandList", set, frame, tag, i);
    }
    return skip;
}

static bool InspectDraw(ID3D11DeviceContext* ctx, HookedCtx* e)
{
    bool skip = false;
    ID3D11RenderTargetView* rtv[8] = {}; ID3D11DepthStencilView* dsv = nullptr;
    ctx->OMGetRenderTargets(8, rtv, &dsv);
    int nRtv = 0; for (auto r : rtv) if (r) ++nRtv;
    if (nRtv == 2) {
        ++g_nFull2Rtv;
        ID3D11ShaderResourceView* srv[kSrvSlots] = {};
        ctx->PSGetShaderResources(0, kSrvSlots, srv);
        int nDepth = 0, nHist = 0, nMotion = 0, n16 = 0;
        char sig[320]; int len = 0; sig[0] = 0;
        for (int i = 0; i < 8; ++i) if (rtv[i]) {
            D3D11_RENDER_TARGET_VIEW_DESC d; rtv[i]->GetDesc(&d);
            len += sprintf_s(sig + len, sizeof(sig) - len, "%s%d", len ? "," : "rt:", (int)d.Format);
        }
        len += sprintf_s(sig + len, sizeof(sig) - len, " |");
        for (int i = 0; i < kSrvSlots; ++i) {
            if (srv[i]) {
                D3D11_SHADER_RESOURCE_VIEW_DESC d; srv[i]->GetDesc(&d);
                if (d.Format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) ++nDepth;
                else if (d.Format == DXGI_FORMAT_R11G11B10_FLOAT) ++nHist;
                else if (HdrMod_Is16(d.Format)) ++n16;
                else if (d.Format == DXGI_FORMAT_R16G16_FLOAT && d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) ++nMotion;
                if (len < 280) len += sprintf_s(sig + len, sizeof(sig) - len, " t%d:%d/%d", i, (int)d.Format, (int)d.ViewDimension);
            }
        }
        bool taaShape = nDepth >= 2 && (nHist >= 1 || n16 >= 2); // with an HDR mod colour and history are both 16-bit at full size
        if (taaShape && nMotion == 1) skip = OnTAA(ctx, e, srv, kSrvSlots, rtv, "bound");
        else {
            EnterCriticalSection(&g_sigLock);
            if (g_nSigs < kMaxSigs) {
                bool seen = false;
                for (int i = 0; i < g_nSigs && !seen; ++i) seen = strcmp(g_sigs[i], sig) == 0;
                if (!seen) {
                    strcpy_s(g_sigs[g_nSigs++], sig);
                    Log("near-miss fullscreen 2-RTV draw (depth=%d hist=%d rg16f=%d): %s", nDepth, nHist, nMotion, sig);
                }
            }
            LeaveCriticalSection(&g_sigLock);
        }
        for (auto s2 : srv) if (s2) s2->Release();
    }
    for (auto r : rtv) if (r) r->Release();
    if (dsv) dsv->Release();
    return skip;
}

// ---------------------------------------------------------------- F11 trace: draws following the TAA draw
// Stage 2 needs the engine's upscale pass (TUPDrawPass) that follows TAA when render < output size.

static void TraceDraw(ID3D11DeviceContext* ctx, const char* what, UINT count)
{
    if (g_traceCtx.load() != ctx || g_traceLeft.load() <= 0) return;
    int n = 17 - g_traceLeft--;
    auto dims = [](ID3D11View* v, UINT* w, UINT* h, DXGI_FORMAT* f) {
        ID3D11Resource* r = nullptr; v->GetResource(&r); ID3D11Texture2D* t = nullptr; *w = *h = 0; *f = DXGI_FORMAT_UNKNOWN;
        if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) { D3D11_TEXTURE2D_DESC td; t->GetDesc(&td); *w = td.Width; *h = td.Height; *f = td.Format; t->Release(); }
        if (r) r->Release();
    };
    char s[600]; int len = sprintf_s(s, "trace +%d %s(%u):", n, what, count);
    ID3D11RenderTargetView* rtv[8] = {}; ID3D11DepthStencilView* dsv = nullptr;
    ctx->OMGetRenderTargets(8, rtv, &dsv);
    for (int i = 0; i < 8; ++i) if (rtv[i]) {
        D3D11_RENDER_TARGET_VIEW_DESC d; rtv[i]->GetDesc(&d); UINT w, h; DXGI_FORMAT f; dims(rtv[i], &w, &h, &f);
        ID3D11Resource* r = nullptr; rtv[i]->GetResource(&r);
        len += sprintf_s(s + len, sizeof(s) - len, " u%d:%d %ux%u res%p", i, (int)d.Format, w, h, r);
        if (r) r->Release(); rtv[i]->Release();
    }
    if (dsv) { len += sprintf_s(s + len, sizeof(s) - len, " dsv"); dsv->Release(); }
    ID3D11ShaderResourceView* srv[kSrvSlots] = {};
    ctx->PSGetShaderResources(0, kSrvSlots, srv);
    for (int i = 0; i < kSrvSlots; ++i) if (srv[i]) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d; srv[i]->GetDesc(&d); UINT w, h; DXGI_FORMAT f; dims(srv[i], &w, &h, &f);
        ID3D11Resource* r = nullptr; srv[i]->GetResource(&r);
        if (len < 520) len += sprintf_s(s + len, sizeof(s) - len, " t%d:%d %ux%u res%p", i, (int)d.Format, w, h, r);
        if (r) r->Release(); srv[i]->Release();
    }
    D3D11_VIEWPORT vp[1] = {}; UINT nvp = 1; ctx->RSGetViewports(&nvp, vp);
    if (nvp && len < 580) sprintf_s(s + len, sizeof(s) - len, " vp %.0fx%.0f", vp[0].Width, vp[0].Height);
    Log("%s", s);
    if (g_traceLeft.load() <= 0) Log("trace done");
}

// ---------------------------------------------------------------- frame map + resolution audit (F9)
// Frame map: every pass of one frame in GPU execution order. A pass = the draws between two render-target changes,
// or consecutive dispatches of one compute shader into the same UAV. Passes are recorded per context while armed,
// handed to the command list at FinishCommandList (and at our own cuts), and written out when that list executes
// on the immediate context between two Presents (lists recorded before arming show as "not recorded").
// Audit (F9): DLSS forced to DLAA, Performance, Ultra Performance in turn; for each, after the image settles, the
// frame map plus the upscaler's input colour (render resolution) and output (pre-HUD) go to relink_ab\.
enum { kPassGfx = 1, kPassCs = 2 };
struct PassRec { std::string head; uint32_t draws, verts, inst, disp; int kind; void* cs; void* uav0; };
struct CtxPasses { std::vector<PassRec> v; bool newPass; uint32_t gen; };
struct ListPasses { ID3D11CommandList* l; std::vector<PassRec> v; };
static CtxPasses g_ctxPass[kMaxCtx];
static std::vector<ListPasses> g_listPass;
static CRITICAL_SECTION g_mapLock;
static std::atomic<uint32_t> g_mapGen{ 1 };
static std::atomic<bool> g_mapLog{ false };
static std::atomic<int> g_mapState{ 0 };         // 0 idle, 1 requested (starts at the next Present), 2 running
static std::string g_mapOut;
static int g_mapPresents = 0;
static char g_mapTag[32];
static uint64_t g_mapNPass = 0, g_mapNList = 0, g_mapNUnrec = 0;

static int DescView(char* s, int cap, const char* tag, ID3D11View* v)
{
    ID3D11Resource* r = ResOf(v);
    if (!r) return 0;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN; r->GetType(&dim);
    int n = 0;
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d; static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
        n = sprintf_s(s, cap, " %s:%d %ux%u", tag, (int)d.Format, d.Width, d.Height);
        if (n > 0 && d.ArraySize > 1) n += sprintf_s(s + n, cap - n, "a%u", d.ArraySize);
        if (n > 0 && d.MipLevels > 1) n += sprintf_s(s + n, cap - n, "m%u", d.MipLevels);
        if (n > 0 && d.SampleDesc.Count > 1) n += sprintf_s(s + n, cap - n, "x%u", d.SampleDesc.Count);
    } else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d; static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
        n = sprintf_s(s, cap, " %s:buf%u", tag, d.ByteWidth);
    } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
        D3D11_TEXTURE3D_DESC d; static_cast<ID3D11Texture3D*>(r)->GetDesc(&d);
        n = sprintf_s(s, cap, " %s:%d %ux%ux%u", tag, (int)d.Format, d.Width, d.Height, d.Depth);
    } else n = sprintf_s(s, cap, " %s:dim%d", tag, (int)dim);
    if (n > 0) n += sprintf_s(s + n, cap - n, "@%p", r);
    r->Release();
    return n > 0 ? n : 0;
}

static std::string GfxHead(ID3D11DeviceContext* ctx)
{
    char s[2048]; int n = 0; const int cap = (int)sizeof(s) - 64;
    ID3D11RenderTargetView* rtv[8] = {}; ID3D11DepthStencilView* dsv = nullptr;
    ctx->OMGetRenderTargets(8, rtv, &dsv);
    for (int i = 0; i < 8; ++i) if (rtv[i]) { char t[8]; sprintf_s(t, "rt%d", i); n += DescView(s + n, cap - n, t, rtv[i]); rtv[i]->Release(); }
    if (dsv) { n += DescView(s + n, cap - n, "ds", dsv); dsv->Release(); }
    D3D11_VIEWPORT vp[1] = {}; UINT nvp = 1; ctx->RSGetViewports(&nvp, vp);
    if (nvp) n += sprintf_s(s + n, cap - n, " | vp %.0fx%.0f@%.0f,%.0f", vp[0].Width, vp[0].Height, vp[0].TopLeftX, vp[0].TopLeftY);
    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr;
    ctx->VSGetShader(&vs, nullptr, nullptr); ctx->PSGetShader(&ps, nullptr, nullptr);
    n += sprintf_s(s + n, cap - n, " | vs %p ps %p |", vs, ps);
    if (vs) vs->Release(); if (ps) ps->Release();
    ID3D11ShaderResourceView* srv[32] = {};
    ctx->PSGetShaderResources(0, 32, srv);
    for (int i = 0; i < 32; ++i) if (srv[i]) {
        char t[8]; sprintf_s(t, "t%d", i);
        if (n < cap - 80) n += DescView(s + n, cap - n, t, srv[i]);
        srv[i]->Release();
    }
    return std::string(s, n);
}

static std::string CsHead(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z, void** cs, void** uav0)
{
    char s[2048]; int n = 0; const int cap = (int)sizeof(s) - 64;
    ID3D11ComputeShader* c = nullptr; ctx->CSGetShader(&c, nullptr, nullptr);
    *cs = c; n += sprintf_s(s + n, cap - n, " cs %p groups %ux%ux%u |", c, x, y, z);
    if (c) c->Release();
    ID3D11UnorderedAccessView* u[8] = {}; ctx->CSGetUnorderedAccessViews(0, 8, u);
    *uav0 = nullptr;
    for (int i = 0; i < 8; ++i) if (u[i]) {
        char t[8]; sprintf_s(t, "u%d", i);
        if (!*uav0) { ID3D11Resource* r = ResOf(u[i]); *uav0 = r; if (r) r->Release(); }
        n += DescView(s + n, cap - n, t, u[i]); u[i]->Release();
    }
    ID3D11ShaderResourceView* srv[32] = {}; ctx->CSGetShaderResources(0, 32, srv);
    for (int i = 0; i < 32; ++i) if (srv[i]) {
        char t[8]; sprintf_s(t, "t%d", i);
        if (n < cap - 80) n += DescView(s + n, cap - n, t, srv[i]);
        srv[i]->Release();
    }
    return std::string(s, n);
}

static CtxPasses& CtxPassOf(HookedCtx* e) // under g_mapLock
{
    CtxPasses& c = g_ctxPass[e - g_vts];
    const uint32_t gen = g_mapGen.load();
    if (c.gen != gen) { c.v.clear(); c.gen = gen; c.newPass = true; }
    return c;
}

static void MapSetRT(HookedCtx* e)
{
    if (!g_mapRec.load(std::memory_order_relaxed) || t_inDlss) return;
    EnterCriticalSection(&g_mapLock);
    CtxPassOf(e).newPass = true;
    LeaveCriticalSection(&g_mapLock);
}

static void MapDraw(ID3D11DeviceContext* ctx, HookedCtx* e, UINT verts, UINT inst)
{
    if (!e) return;
    EnterCriticalSection(&g_mapLock);
    CtxPasses& c = CtxPassOf(e);
    const bool fresh = c.newPass || c.v.empty() || c.v.back().kind != kPassGfx;
    if (!fresh) { PassRec& p = c.v.back(); ++p.draws; p.verts += verts * inst; p.inst += inst > 1 ? inst : 0; }
    LeaveCriticalSection(&g_mapLock);
    if (!fresh) return;
    std::string h = GfxHead(ctx);
    EnterCriticalSection(&g_mapLock);
    CtxPasses& c2 = CtxPassOf(e);
    if (c2.v.size() < 30000) c2.v.push_back({ std::move(h), 1, verts * inst, inst > 1 ? inst : 0, 0, kPassGfx, nullptr, nullptr });
    c2.newPass = false;
    LeaveCriticalSection(&g_mapLock);
}

static void MapDispatch(ID3D11DeviceContext* ctx, HookedCtx* e, UINT x, UINT y, UINT z)
{
    if (!e) return;
    void* cs = nullptr; void* uav0 = nullptr;
    std::string h = CsHead(ctx, x, y, z, &cs, &uav0);
    EnterCriticalSection(&g_mapLock);
    CtxPasses& c = CtxPassOf(e);
    if (!c.v.empty() && c.v.back().kind == kPassCs && c.v.back().cs == cs && c.v.back().uav0 == uav0) ++c.v.back().disp;
    else if (c.v.size() < 30000) c.v.push_back({ std::move(h), 0, 0, 0, 1, kPassCs, cs, uav0 });
    c.newPass = true; // a following draw starts a new graphics pass
    LeaveCriticalSection(&g_mapLock);
}

static void MapEndList(HookedCtx* e, ID3D11CommandList* l)
{
    if (!g_mapRec.load(std::memory_order_relaxed) || !l) return;
    EnterCriticalSection(&g_mapLock);
    CtxPasses& c = CtxPassOf(e);
    if (!c.v.empty()) {
        if (g_listPass.size() >= 1024) g_listPass.erase(g_listPass.begin());
        g_listPass.push_back({ l, std::move(c.v) });
        c.v.clear();
    }
    c.newPass = true;
    LeaveCriticalSection(&g_mapLock);
}

static void AppendPasses(const std::vector<PassRec>& v) // under g_mapLock
{
    char b[96];
    for (const PassRec& p : v) {
        if (p.kind == kPassGfx) sprintf_s(b, "  G draws %u verts %u inst %u |", p.draws, p.verts, p.inst);
        else sprintf_s(b, "  C dispatches %u |", p.disp);
        g_mapOut += b; g_mapOut += p.head; g_mapOut += '\n';
        ++g_mapNPass;
    }
}

static void FlushImmPasses(ID3D11DeviceContext* imm) // under g_mapLock
{
    HookedCtx* ie = imm ? FindCtx(imm) : nullptr;
    if (!ie) return;
    CtxPasses& c = CtxPassOf(ie);
    if (c.v.empty()) return;
    if (g_mapLog.load()) { g_mapOut += "immediate context:\n"; AppendPasses(c.v); }
    c.v.clear(); c.newPass = true;
}

static ID3D11DeviceContext* g_mapImm = nullptr;
static void ProfExecDone(ID3D11DeviceContext* imm)
{
    if (GpuProf_On()) if (HookedCtx* ie = FindCtx(imm)) { GpuProf_ExecDone(imm, (int)(ie - g_vts)); Rearm(ie); }
}
static void MapExec(ID3D11DeviceContext* imm, ID3D11CommandList* l)
{
    if (GpuProf_On()) if (HookedCtx* ie = FindCtx(imm)) { GpuProf_Exec(imm, (int)(ie - g_vts), l); Rearm(ie); }
    if (!g_mapRec.load(std::memory_order_relaxed) || !l) return;
    g_mapImm = imm;
    EnterCriticalSection(&g_mapLock);
    FlushImmPasses(imm);
    bool found = false;
    for (size_t i = 0; i < g_listPass.size(); ++i) if (g_listPass[i].l == l) {
        if (g_mapLog.load()) {
            char b[96]; sprintf_s(b, "list %p (%zu passes):\n", l, g_listPass[i].v.size());
            g_mapOut += b; AppendPasses(g_listPass[i].v); ++g_mapNList;
        }
        g_listPass.erase(g_listPass.begin() + i); found = true; break;
    }
    if (!found && g_mapLog.load()) { char b[96]; sprintf_s(b, "list %p: not recorded (or no draws)\n", l); g_mapOut += b; ++g_mapNUnrec; }
    LeaveCriticalSection(&g_mapLock);
}

static void MapNote(const char* what)
{
    if (!g_mapLog.load(std::memory_order_relaxed)) return;
    EnterCriticalSection(&g_mapLock);
    FlushImmPasses(g_mapImm);
    g_mapOut += "  >> "; g_mapOut += what; g_mapOut += '\n';
    LeaveCriticalSection(&g_mapLock);
}

static void AbPath(wchar_t* p, size_t cap, const char* tag, const wchar_t* what, const wchar_t* ext)
{
    wchar_t dir[MAX_PATH]; swprintf_s(dir, L"%s\\relink_ab", g_dir); CreateDirectoryW(dir, nullptr);
    swprintf_s(p, cap, L"%s\\%S_%s.%s", dir, tag, what, ext);
}

static void MapRequest(const char* tag)
{
    if (g_mapState.load() != 0) return;
    strcpy_s(g_mapTag, tag);
    g_mapState = 1;
}

// Called by the overlay at each Present (before the game's Present runs).
#ifdef RELINK_DEV
void Hook_ProfMenu(bool begin)
{
    ID3D11DeviceContext* c = nullptr; ID3D11Device* d = GpuProf_On() ? Hook_RealDevice() : nullptr;
    if (d) d->GetImmediateContext(&c);
    HookedCtx* ie = c ? FindCtx(c) : nullptr;
    GpuProf_Menu(c, ie ? (int)(ie - g_vts) : -1, begin);
    if (c) c->Release();
}
void Hook_ProfFrame(ID3D11DeviceContext* imm)
{
    HookedCtx* ie = FindCtx(imm); UINT w = 0, hh = 0;
    const bool game = EngineOutputSize(&w, &hh); // false in the test program
    GpuProf_Frame(imm, ie ? (int)(ie - g_vts) : -1, game ? *GameI32(GP_renderW) : 0, game ? *GameI32(GP_renderH) : 0);
}
#endif
void Hook_OnPresent()
{
    const int st = g_mapState.load();
    if (st == 1) {
        EnterCriticalSection(&g_mapLock);
        ++g_mapGen; g_listPass.clear(); g_mapOut.clear(); g_mapNPass = g_mapNList = g_mapNUnrec = 0;
        LeaveCriticalSection(&g_mapLock);
        g_mapPresents = 0; g_mapRec = true; g_mapState = 2;
        return;
    }
    if (st != 2) return;
    if (++g_mapPresents == 2) {
        char h[512]; UINT ow = 0, oh = 0;
        const bool game = EngineOutputSize(&ow, &oh); // false in the test program
        const int rw = game ? *GameI32(GP_renderW) : 0, rh = game ? *GameI32(GP_renderH) : 0; // engine render size
        sprintf_s(h, "relink_hook frame map '%s': engine render %dx%d, output %ux%u, upscaler %d, DLSS mode %d, render scale %.1f%%\n"
                     "format: G = graphics pass (draws between render-target changes), C = compute pass; rtN/ds/uN/tN = fmt WxH[aN arrays][mN mips]@resource\n",
                  g_mapTag, rw, rh, ow, oh, Overlay_Upscaler(), Overlay_DlssMode(), Overlay_RenderScale() * 100);
        EnterCriticalSection(&g_mapLock); g_mapOut = h; LeaveCriticalSection(&g_mapLock);
        g_mapLog = true;
    } else if (g_mapPresents >= 3) {
        EnterCriticalSection(&g_mapLock);
        FlushImmPasses(g_mapImm);
        g_mapOut += "PRESENT\n";
        g_mapLog = false; g_mapRec = false;
        std::string out; out.swap(g_mapOut);
        g_listPass.clear(); ++g_mapGen;
        const uint64_t np = g_mapNPass, nl = g_mapNList, nu = g_mapNUnrec;
        LeaveCriticalSection(&g_mapLock);
        wchar_t p[MAX_PATH]; AbPath(p, MAX_PATH, g_mapTag, L"framemap", L"txt");
        FILE* f = nullptr; bool ok = _wfopen_s(&f, p, L"wb") == 0 && f;
        if (ok) { fwrite(out.data(), 1, out.size(), f); fclose(f); }
        Log("frame map '%s': %llu passes in %llu lists (%llu lists not recorded) -> %ls %s", g_mapTag, np, nl, nu, wcsrchr(p, L'\\') + 1, ok ? "written" : "WRITE FAILED");
        g_mapState = 0;
    }
}

// Audit images: the upscaler's colour input (render resolution) at the next capture, then its output (output
// resolution, before the HUD) at the run that follows. Written as DDS (RGBA8 typeless saved as UNORM).
static std::atomic<int> g_imgState{ 0 };          // 0 idle, 1 want input, 2 want output
static char g_imgTag[64];
static bool DumpRes(ID3D11DeviceContext* ctx, ID3D11Resource* res, const wchar_t* path, UINT* ow, UINT* oh)
{
    ID3D11Texture2D* tex = nullptr; bool ok = false;
    if (!res || FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex))) return false;
    D3D11_TEXTURE2D_DESC td; tex->GetDesc(&td); *ow = td.Width; *oh = td.Height;
    D3D11_TEXTURE2D_DESC st = td;
    st.MipLevels = 1; st.ArraySize = 1; st.SampleDesc = { 1, 0 };
    st.Usage = D3D11_USAGE_STAGING; st.BindFlags = 0; st.CPUAccessFlags = D3D11_CPU_ACCESS_READ; st.MiscFlags = 0;
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
    ID3D11Texture2D* stg = nullptr;
    if (dev && td.SampleDesc.Count == 1 && SUCCEEDED(dev->CreateTexture2D(&st, nullptr, &stg))) {
        ctx->CopySubresourceRegion(stg, 0, 0, 0, 0, tex, 0, nullptr);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &m))) {
            DXGI_FORMAT f = td.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM : td.Format;
            ok = WriteDDS(path, f, td.Width, td.Height, (const uint8_t*)m.pData, m.RowPitch);
            ctx->Unmap(stg, 0);
        }
        stg->Release();
    }
    if (dev) dev->Release();
    tex->Release();
    return ok;
}
static bool g_imgShots = false;                     // comparison screenshots: relink_shots\, no input images / ring dumps
static void ImgRequest(const char* tag) { strcpy_s(g_imgTag, tag); g_imgState = 1; }
static void ImgPath(wchar_t* p, size_t cap, const char* what)
{
    if (!g_imgShots) { AbPath(p, cap, g_imgTag, (std::wstring(what, what + strlen(what))).c_str(), L"dds"); return; }
    wchar_t dir[MAX_PATH]; swprintf_s(dir, L"%s\\relink_shots", g_dir); CreateDirectoryW(dir, nullptr);
    swprintf_s(p, cap, L"%s\\%S.dds", dir, g_imgTag);
}
// Camera of each audit capture (view cb of the captured frame): the A/B images only compare if the view held still.
static const int kAbCamMax = 64; static Jit g_abCam[kAbCamMax]; static int g_nAbCam = 0;
static void ImgOnCapture(ID3D11DeviceContext* imm, ID3D11Resource* color)
{
    if (g_imgState.load(std::memory_order_relaxed) != 1) return;
    if (g_nAbCam < kAbCamMax) g_abCam[g_nAbCam++] = g_execJit;
    if (g_imgShots) { g_imgState = 2; return; } // screenshots: only the finished image
    if (g_execJit.cam) Log("audit image '%s': camera at (%.2f, %.2f, %.2f) looking (%.3f, %.3f, %.3f)", g_imgTag,
                           g_execJit.pos[0], g_execJit.pos[1], g_execJit.pos[2], g_execJit.fwd[0], g_execJit.fwd[1], g_execJit.fwd[2]);
    wchar_t p[MAX_PATH]; AbPath(p, MAX_PATH, g_imgTag, L"input", L"dds");
    UINT w = 0, h = 0; bool ok = DumpRes(imm, color, p, &w, &h);
    Log("audit image '%s': upscaler input %ux%u -> %s", g_imgTag, w, h, ok ? "written" : "FAILED");
    g_imgState = ok ? 2 : 0;
}
static void ImgOnRun(ID3D11DeviceContext* imm, ID3D11Resource* out)
{
    if (g_imgState.load(std::memory_order_relaxed) != 2) return;
    wchar_t p[MAX_PATH]; ImgPath(p, MAX_PATH, "output");
    UINT w = 0, h = 0; bool ok = DumpRes(imm, out, p, &w, &h);
    Log("%s '%s': upscaler output %ux%u -> %s", g_imgShots ? "screenshot" : "audit image", g_imgTag, w, h, ok ? "written" : "FAILED");
    g_imgState = 0;
}
static void ImgOnSnap(ID3D11DeviceContext* imm, ID3D11Resource* out)
{
    if (g_imgState.load(std::memory_order_relaxed) != 1) return;
    if (g_nAbCam < kAbCamMax) g_abCam[g_nAbCam++] = g_execJit;
    wchar_t p[MAX_PATH]; ImgPath(p, MAX_PATH, "output");
    UINT w = 0, h = 0; bool ok = DumpRes(imm, out, p, &w, &h);
    Log("screenshot '%s': game TAA image %ux%u -> %s", g_imgTag, w, h, ok ? "written" : "FAILED");
    g_imgState = 0;
}

static bool CaptureBusy() { return g_imgShots || g_snapWant || g_imgState.load(std::memory_order_relaxed) || g_mapState.load(std::memory_order_relaxed) || g_dumpFrames.load(std::memory_order_relaxed) > 0 || g_traceLeft.load(std::memory_order_relaxed) > 0; }

// ---------------------------------------------------------------- hooked methods
static void STDMETHODCALLTYPE HookDraw(ID3D11DeviceContext* ctx, UINT verts, UINT start)
{
    void** vt = *(void***)ctx;
    HookedCtx* e = CtxOf(ctx); // native runtime: always present (HookDraw is only written by Rearm/HookContext)
    if (!e) { ((DrawFn)g_orig[KindOf(ctx)][kDrawSlot])(ctx, verts, start); return; }
    if (t_inDlss) { e->draw(ctx, verts, start); return; } // our own pass
    ++g_nDraw; ++e->nDraw;
    FlushViewBind(e);
    TraceDraw(ctx, "Draw", verts);
    if (g_mapRec.load(std::memory_order_relaxed)) MapDraw(ctx, e, verts, 1);
    if (GpuProf_On()) { const bool leaveOut = GpuProf_Work(ctx, (int)(e - g_vts), false, verts, 1); Rearm(e); if (leaveOut) return; } // developer build: a timestamp call can change the runtime's draw slots
    if (!g_loggedFirstCall.load(std::memory_order_relaxed) && !g_loggedFirstCall.exchange(true)) // no locked op per draw
        Log("first hooked Draw: ctx %p vtable %p %s", ctx, vt, e->kind == kImm ? "immediate" : "deferred");
    const bool full = verts == 3 || verts == 4;
    if (full && (DlssActive() || TaaCold() || (g_snapWant && Overlay_Upscaler() == kUpGameTAA) || FgWithTaa())) PrepareTupMarker(ctx, e);
    bool skip = false;
    if (full) { ++g_nFull; skip = InspectDraw(ctx, e); CutBefore(ctx, e, verts); }
    // InspectDraw/dumping may itself flip the runtime's variant; always forward to the current one.
    if (vt[kDrawSlot] != (void*)&HookDraw) e->draw = (DrawFn)vt[kDrawSlot];
    if (!skip) e->draw(ctx, verts, start);
    PlaceMarker(ctx, e);
    Rearm(e);
}

static void STDMETHODCALLTYPE HookDrawIndexed(ID3D11DeviceContext* ctx, UINT n, UINT si, INT bv)
{
    HookedCtx* e = CtxOf(ctx);
    if (!e) { ((DrawIdxFn)g_orig[KindOf(ctx)][kDrawIndexedSlot])(ctx, n, si, bv); return; }
    if (t_inDlss) { e->drawIdx(ctx, n, si, bv); return; }
    ++g_nDrawIdx; ++e->nDrawIdx;
    FlushViewBind(e);
    TraceDraw(ctx, "DrawIndexed", n);
    if (g_mapRec.load(std::memory_order_relaxed)) MapDraw(ctx, e, n, 1);
    if (GpuProf_On()) { const bool leaveOut = GpuProf_Work(ctx, (int)(e - g_vts), false, n, 1); Rearm(e); if (leaveOut) return; } // developer build: a timestamp call can change the runtime's draw slots
    e->drawIdx(ctx, n, si, bv);
    Rearm(e);
}

static void STDMETHODCALLTYPE HookDrawIdxInst(ID3D11DeviceContext* ctx, UINT n, UINT inst, UINT si, INT bv, UINT sinst)
{
    HookedCtx* e = CtxOf(ctx);
    if (!e) { ((DrawIdxInstFn)g_orig[KindOf(ctx)][kDrawIdxInstSlot])(ctx, n, inst, si, bv, sinst); return; }
    if (t_inDlss) { e->drawIdxInst(ctx, n, inst, si, bv, sinst); return; }
    if (g_mapRec.load(std::memory_order_relaxed)) MapDraw(ctx, e, n, inst);
    if (GpuProf_On()) { const bool leaveOut = GpuProf_Work(ctx, (int)(e - g_vts), false, n, inst); Rearm(e); if (leaveOut) return; } // developer build: a timestamp call can change the runtime's draw slots
    e->drawIdxInst(ctx, n, inst, si, bv, sinst);
    Rearm(e);
}

static void STDMETHODCALLTYPE HookDrawInst(ID3D11DeviceContext* ctx, UINT n, UINT inst, UINT sv, UINT sinst)
{
    HookedCtx* e = CtxOf(ctx);
    if (!e) { ((DrawInstFn)g_orig[KindOf(ctx)][kDrawInstSlot])(ctx, n, inst, sv, sinst); return; }
    if (t_inDlss) { e->drawInst(ctx, n, inst, sv, sinst); return; }
    if (g_mapRec.load(std::memory_order_relaxed)) MapDraw(ctx, e, n, inst);
    if (GpuProf_On()) { const bool leaveOut = GpuProf_Work(ctx, (int)(e - g_vts), false, n, inst); Rearm(e); if (leaveOut) return; } // developer build: a timestamp call can change the runtime's draw slots
    e->drawInst(ctx, n, inst, sv, sinst);
    Rearm(e);
}

static void STDMETHODCALLTYPE HookDispatch(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z)
{
    HookedCtx* e = CtxOf(ctx);
    if (!e) { ((DispatchFn)g_orig[KindOf(ctx)][kDispatchSlot])(ctx, x, y, z); return; }
    if (t_inDlss) { e->dispatch(ctx, x, y, z); return; }
    if (g_mapRec.load(std::memory_order_relaxed)) MapDispatch(ctx, e, x, y, z);
    if (GpuProf_On()) { const bool leaveOut = GpuProf_Work(ctx, (int)(e - g_vts), true, 0, 0); Rearm(e); if (leaveOut) return; } // developer build: a timestamp call can change the runtime's draw slots
    e->dispatch(ctx, x, y, z);
    Rearm(e);
}

template <int K>
static void STDMETHODCALLTYPE HookOMSetRT(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv)
{
    ((OMSetRTFn)g_orig[K][kOMSetRTSlot])(ctx, n, rtv, dsv);
    if (g_perfOff & 16) return;
    if (HookedCtx* e = Register(ctx, "discovered")) { ++e->nOM; MapSetRT(e); GpuProf_Target(ctx, (int)(e - g_vts)); Rearm(e); }
}

template <int K>
static void STDMETHODCALLTYPE HookOMSetRTUAV(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtv, ID3D11DepthStencilView* dsv,
                                             UINT uavStart, UINT nUav, ID3D11UnorderedAccessView* const* uav, const UINT* counts)
{
    ((OMSetRTUAVFn)g_orig[K][kOMSetRTUAVSlot])(ctx, n, rtv, dsv, uavStart, nUav, uav, counts);
    if (HookedCtx* e = Register(ctx, "discovered")) { ++e->nOM; MapSetRT(e); GpuProf_Target(ctx, (int)(e - g_vts)); Rearm(e); }
}

static HRESULT STDMETHODCALLTYPE HookFinishCL(ID3D11DeviceContext* ctx, BOOL restore, ID3D11CommandList** out)
{
    HookedCtx* pe = GpuProf_On() ? FindCtx(ctx) : nullptr;
    if (pe) GpuProf_ListEnding(ctx, (int)(pe - g_vts));
    HRESULT hr; { STEP_TIME(kStFinish); hr = OrigFinish(ctx)(ctx, restore, out); }
    if (pe) GpuProf_ListDone((int)(pe - g_vts), SUCCEEDED(hr) && out ? *out : nullptr);
    EndMarks(ctx, hr, SUCCEEDED(hr) && out ? *out : nullptr);
    if (SUCCEEDED(hr) && out && *out) if (HookedCtx* me = FindCtx(ctx)) MapEndList(me, *out);
    if (HookedCtx* e = FindCtx(ctx)) ++e->nFin;
    if (SUCCEEDED(hr) && out && *out) {
        EnterCriticalSection(&g_pendLock);
        for (int i = 0; i < g_nPend; ++i) if (g_pend[i].def == ctx && !g_pend[i].cl) g_pend[i].cl = *out;
        LeaveCriticalSection(&g_pendLock);
    }
    return hr;
}

static void FinishPendingDumps(ID3D11DeviceContext* ctx, ID3D11CommandList* cl);

// One part of a cut list and the marker behind it.
static void RunSegment(ID3D11DeviceContext* ctx, ExecCLFn exec, const Segment& s, BOOL restore)
{
    const Marker& m = s.m;
    auto draw = [&] { MapExec(ctx, s.list); exec(ctx, s.list, restore); ProfExecDone(ctx); };
    const bool taa = m.taa && (m.kind & kMarkCapture) && !restore; // the game never asks for its state back; if it does, all is drawn
    if (taa) SkipNewFrame(m);
    bool left = m.own && !restore && MayLeaveOut(m);
    if (!left) draw();
    if (s.jit.valid) SetExecJit(s.jit);
    if (!m.kind) return;
    STEP_TIME(kStUpscaler);
    const bool ok = DoMarker(ctx, m, restore != FALSE); // restore FALSE: the state is cleared after each list anyway
    if (left && !ok && DlssActive() && Backend() == g_sk.be && ++g_sk.failed == 3) { // it works most of the time only: a plain picture now and then would flicker
        g_sk.off = true; Log("skip_game_passes: the upscaler failed on 3 frames without the game's own passes, they are drawn from now on");
    }
    if (!m.taa || restore) { SkipBreak(); return; }
    if (taa) {
        if (left && !ok) { draw(); left = false; } // drawn after all, for the game's history
        g_sk.left = left;
        if (left) { g_taaCold = kTaaWarm; g_sk.asked = false; ++g_nSkipTaa; }
        else if (g_taaCold.load() > 0) --g_taaCold;
        if (!ok) SkipBreak();
    } else if (left) ++g_nSkipTup;
    if (m.kind & kMarkRun) SkipAfterRun(ctx, m, ok);
}

static void STDMETHODCALLTYPE HookExecCL(ID3D11DeviceContext* ctx, ID3D11CommandList* cl, BOOL restore)
{
    static thread_local int depth = 0;
    if (depth > 0 || t_inDlss) { // re-dispatched by a runtime wrapper: go straight to the implementation
        static std::atomic<int> logs{ 0 };
        if (logs++ < 3) Log("ExecuteCommandList re-entered (depth %d, in DLSS %d): forwarding to the template original", depth, t_inDlss);
        ((ExecCLFn)g_orig[kImm][kExecCLSlot])(ctx, cl, restore);
        return;
    }
    struct Depth { Depth() { ++depth; } ~Depth() { --depth; } } guard;
    StepTrace_Event("execute list");
    STEP_TIME(kStExec);
    if (HookedCtx* ie = FindCtx(ctx)) FlushViewBind(ie);
    DlssHousekeeping(ctx);
    Latency_OnRenderSubmit(); FrameGen_OnRenderSubmit();
    const ExecCLFn exec = OrigExec(ctx);
    static std::atomic<int> restoreLogs{ 0 };
    if (restoreLogs++ < 1) Log("game ExecuteCommandList restore flag: %d", (int)restore);
    ReadyChain rc;
    if (cl && TakeReady(cl, &rc)) { // the halves of the game's list with our markers in between
        if (g_immMt) g_immMt->Enter();
        for (int i = 0; i < rc.n; ++i) {
            RunSegment(ctx, exec, rc.s[i], restore);
            rc.s[i].list->Release(); ReleaseMarker(rc.s[i].m);
        }
        MapExec(ctx, cl);
        exec(ctx, cl, restore); ProfExecDone(ctx);
        if (rc.tail.valid) SetExecJit(rc.tail);
        if (g_immMt) g_immMt->Leave();
    } else {
        MapExec(ctx, cl);
        exec(ctx, cl, restore); ProfExecDone(ctx);
        if (cl && g_nListJit.load()) {
            EnterCriticalSection(&g_splitLock);
            int n = g_nListJit.load();
            for (int i = 0; i < n; ++i) if (g_listJit[i].l == cl) {
                SetExecJit(g_listJit[i].j);
                memmove(&g_listJit[i], &g_listJit[i + 1], sizeof(ListJit) * (n - i - 1)); g_nListJit.store(n - 1);
                break;
            }
            LeaveCriticalSection(&g_splitLock);
        }
    }
    if (HookedCtx* e = FindCtx(ctx)) Rearm(e); // keep this hook in place for the game's next list
    if (g_nExec++ == 0) Log("first ExecuteCommandList on thread %lu", GetCurrentThreadId());
    if (g_nPend.load(std::memory_order_relaxed)) FinishPendingDumps(ctx, cl); // F10 dumps only
}

// Dumps recorded on a deferred context are read back once their list has executed. Kept out of HookExecCL so the
// ~19 KB of pending entries is not on the stack of every ExecuteCommandList.
static __declspec(noinline) void FinishPendingDumps(ID3D11DeviceContext* ctx, ID3D11CommandList* cl)
{
    PendingDump ready[kMaxPending]; int nReady = 0;
    EnterCriticalSection(&g_pendLock);
    for (int i = 0; i < g_nPend;) {
        if (g_pend[i].cl == cl) { ready[nReady++] = g_pend[i]; g_pend[i] = g_pend[--g_nPend]; }
        else ++i;
    }
    LeaveCriticalSection(&g_pendLock);
    for (int i = 0; i < nReady; ++i) {
        PendingDump& p = ready[i];
        D3D11_MAPPED_SUBRESOURCE m; bool ok = false;
        HRESULT hr = ctx->Map(p.stg, 0, D3D11_MAP_READ, 0, &m);
        if (SUCCEEDED(hr)) { ok = WriteDDS(p.path, p.fmt, p.w, p.h, (const uint8_t*)m.pData, m.RowPitch); ctx->Unmap(p.stg, 0); }
        Log("dump set %d frame %d (deferred) %ls -> %s (Map 0x%08X)", p.set, p.frame, wcsrchr(p.path, L'\\') + 1, ok ? "ok" : "FAILED", hr);
        p.stg->Release();
    }
}

static bool Near(float a, float b) { return fabsf(fabsf(a) - fabsf(b)) <= 1e-7f + 1e-3f * fabsf(b); }

// The cache lines (16 floats each) of a view window that are used: projection, inverse view, previous inverse view, jitter.
static constexpr int kViewLines[] = { 1, 3, 7, 8, 0 };  // 0: the view matrix, read only for frame generation
static int ViewLines() { return FrameGen_Wanted() ? 5 : 4; }

// Copies those lines (to their places in f, the rest of f stays unset) out of memory the game has mapped for writing.
// NVIDIA's driver hands out ordinary memory there, AMD's write-combined memory: uncached, so each ordinary load is a
// trip to memory (about 0.17 us for 16 bytes; memcpy of a window 5.7 us, 420 windows a frame 2.4 ms). A streaming load
// fetches a whole line, and the four lines together take about as long as one ordinary load (test\bench_camread.cpp).
// The fence: a streaming load may otherwise be answered from a line fetched before the game's latest write.
// Mapped data and constant windows are at least 16-byte aligned (D3D11 rule), and SSE4.1 is always there: the game itself is built for AVX.
static bool CopyViewLines(float* f, const void* window)
{
    __try {
        _mm_mfence();
        f[15] = 0;                                   // stays so when the view matrix is not read: its last number is never 0
        for (int k = 0, n = ViewLines(); k < n; ++k) for (int l = kViewLines[k], i = l * 4; i < l * 4 + 4; ++i)
            _mm_storeu_si128((__m128i*)f + i, _mm_stream_load_si128((__m128i*)window + i));
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Only the jitter of a window, in one ordinary load.
static bool CopyViewJitter(float xy[2], const void* window)
{
    __try { const __int64 v = *(const volatile __int64*)((const float*)window + 128); memcpy(xy, &v, sizeof(v)); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool JitterLike(float x, float y) { return x == x && y == y && fabsf(x) < 0.01f && fabsf(y) < 0.01f && (x != 0 || y != 0); }

// Unmap of a 768-byte constant buffer: accept it as the view cb when row 32 holds a plausible non-zero jitter that also
// appears in the projection matrix (proj[0][2], proj[1][2]). f: a copy, only kViewLines are filled in.
// window: where it was copied from (nullptr: a buffer of its own, not a window that is bound again and again).
static bool ReadViewJitter(HookedCtx* e, const float* f, const void* window) // false: it is not the camera's view
{
    ++g_nViewCbMaps;
    const float x = f[128], y = f[129];
    const bool plausible = JitterLike(x, y);
    const bool ok = plausible && Near(f[18], x) && Near(f[22], y);
    static std::atomic<int> logs{ 0 };
    if (plausible && logs.load(std::memory_order_relaxed) < 12 && logs++ < 12) { // no locked op per read
        char hits[200] = ""; size_t at = 0;
        for (int k = 0, n = f[15] != 0 ? 5 : 4; k < n; ++k) for (int l = kViewLines[k], i = l * 16; i < l * 16 + 16 && at < sizeof(hits) - 8; ++i) if (i != 128 && Near(f[i], x)) at += snprintf(hits + at, sizeof(hits) - at, " %d", i);
        Log("view cb candidate on %s context: row32 (%.3g, %.3g, %.3g, %.3g) proj[0][2] %.3g proj[1][2] %.3g -> %s (floats matching |x|:%s)",
            e->kind == kImm ? "immediate" : "deferred", x, y, f[130], f[131], f[18], f[22], ok ? "accepted" : "rejected", hits);
    }
    if (!ok) { if (plausible) ++g_nViewCbBad; return false; }
    ++g_nViewCbOk;
    Jit j{ true, x, y };
    // invView (rows 12-15): translation in column 3, view z axis in column 2; prevInvView (rows 28-31) translation
    const float pos[3] = { f[51], f[55], f[59] }, fwd[3] = { f[50], f[54], f[58] }, pp[3] = { f[115], f[119], f[123] };
    const float fl = fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2];
    j.cam = fl > 0.9f && fl < 1.1f && pos[0] == pos[0] && pos[1] == pos[1] && pos[2] == pos[2];
    for (int i = 0; i < 3; ++i) { j.pos[i] = pos[i]; j.fwd[i] = fwd[i]; j.prevPos[i] = pp[i]; }
    if (f[15] != 0) { memcpy(j.view, f, sizeof(j.view)); memcpy(j.proj, f + 16, sizeof(j.proj)); }
#ifdef RELINK_DEV
    static std::atomic<int> viewLogs{ 0 };
    if (j.cam && f[15] != 0 && viewLogs.load(std::memory_order_relaxed) < 3 && viewLogs++ < 3) { // view times inverse view must be the identity
        float worst = 0;
        for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) {
            float v = r == c ? -1.0f : 0.0f; for (int k = 0; k < 4; ++k) v += f[r * 4 + k] * f[48 + k * 4 + c];
            if (!(fabsf(v) <= worst)) worst = fabsf(v); }
        Log("view cb: view matrix against its inverse, largest error %.3g -> %s", worst, worst < 0.05f ? "ok" : "NOT THE INVERSE");
    }
#endif
    if (e->kind == kImm) SetExecJit(j); // immediate context: already in execution order
    else { g_pendJit[e - g_vts] = j; g_vcbBind[e - g_vts].read = window; }
    return true;
}

// What a mapped resource is, cached per context (4 slots by address): Map is called hundreds of times per frame on
// the same few buffers, and GetType + GetDesc are two calls into the runtime each time. A freed buffer whose address
// is reused before its slot is overwritten can be misread briefly; the worst case is a missed view-cb Map (the jitter
// then comes from the engine's table for that frame).
enum { kMapOther = 0, kMapViewCb = 1, kMapBigCb = 2 };
struct MapClass { ID3D11Resource* r; UINT size; int kind; };
static struct alignas(64) { MapClass c[4]; } g_mapClass[kMaxCtx];
static int ClassifyMapped(HookedCtx* e, ID3D11Resource* r, UINT* size)
{
    MapClass& c = g_mapClass[e - g_vts].c[((uintptr_t)r >> 6) & 3];
    if (c.r != r) {
        c = MapClass{ r, 0, kMapOther };
        D3D11_RESOURCE_DIMENSION d = D3D11_RESOURCE_DIMENSION_UNKNOWN; r->GetType(&d);
        if (d == D3D11_RESOURCE_DIMENSION_BUFFER) {
            D3D11_BUFFER_DESC bd{}; static_cast<ID3D11Buffer*>(r)->GetDesc(&bd);
            if (bd.BindFlags & D3D11_BIND_CONSTANT_BUFFER) {
                c.size = bd.ByteWidth;
                c.kind = bd.ByteWidth == 768 ? kMapViewCb : bd.ByteWidth >= 4096 ? kMapBigCb : kMapOther;
            }
        }
    }
    *size = c.size;
    return c.kind;
}

static void NoteBigMap(HookedCtx* e, ID3D11Resource* r, D3D11_MAP type, void* p, UINT size)
{
    ++g_nBigCbMaps;
    const BigMap m{ r, (uint8_t*)p, size };
    g_ctxBigMap[e - g_vts] = m;
    int i = 0;
    while (i < kMaxBigMaps && g_bigMap[i].r && g_bigMap[i].r != r) ++i;
    if (i == kMaxBigMaps) return;
    BigMap& b = g_bigMap[i];
    const bool fresh = !b.r;
    if (b.base != m.base || b.size != m.size || fresh) b = m; // nearly always the same place; other threads read it. Races only ever leave a recent Map of that buffer here
    if (fresh) Log("large constant buffer #%d: %p, %u bytes, first Map type %d on %s context (data %p)",
                   i, r, size, (int)type, e->kind == kImm ? "immediate" : "deferred", p);
}

#ifdef RELINK_DEV
// RELINK_TEST_VIEWCHECK=1: read every skipped window after all and compare the result with what the skip kept.
static bool g_viewCheck = false;
static std::atomic<uint64_t> g_nViewCheck{ 0 }, g_nViewCheckBad{ 0 };
static void CheckSameView(HookedCtx* e, const void* window)
{
    const Jit was = g_pendJit[e - g_vts];
    float f[192];
    if (!CopyViewLines(f, window)) return;
    ReadViewJitter(e, f, window);
    const Jit& now = g_pendJit[e - g_vts];
    ++g_nViewCheck;
    if (memcmp(&was.x, &now.x, 2 * sizeof(float)) != 0 || was.cam != now.cam || memcmp(was.pos, now.pos, sizeof(was.pos)) != 0 ||
        memcmp(was.fwd, now.fwd, sizeof(was.fwd)) != 0 || memcmp(was.prevPos, now.prevPos, sizeof(was.prevPos)) != 0 ||
        memcmp(was.view, now.view, sizeof(was.view)) != 0 || memcmp(was.proj, now.proj, sizeof(was.proj)) != 0)
        if (++g_nViewCheckBad <= 10) Log("view check: a skipped window had changed (row32 %.6g, %.6g; camera %.3f %.3f %.3f, was %.3f %.3f %.3f)",
                                         now.x, now.y, now.pos[0], now.pos[1], now.pos[2], was.pos[0], was.pos[1], was.pos[2]);
}
#endif

// Read the 768-byte view window noted by the last VS slot-0 bind of this context.
static void FlushViewBind(HookedCtx* e)
{
    ViewBind& vb = g_vcbBind[e - g_vts];
    if (!vb.pending) return;
    vb.pending = false;
    VIEW_TIME(e);
    BigMap m = g_ctxBigMap[e - g_vts];
    if (m.r != vb.r) {
        m = BigMap{};
        for (int i = 0; i < kMaxBigMaps; ++i) if (g_bigMap[i].r == vb.r) { m = g_bigMap[i]; break; }
    }
    static std::atomic<int> logs{ 0 };
    if (!m.base || (uint64_t)vb.off + 768 > m.size) {
        if (++g_nVcbNoBase <= 4) Log("view cb bind: buffer %p offset %u: no Map of it seen (or out of range)", vb.r, vb.off);
        return;
    }
    const uint8_t* window = m.base + vb.off;
    float xy[2], f[192];
    if (!CopyViewJitter(xy, window)) {
        if (++g_nVcbFault <= 4) Log("view cb bind: buffer %p offset %u: reading %p faulted", vb.r, vb.off, window);
        return;
    }
    if (!JitterLike(xy[0], xy[1])) { ++g_nVcbReads; return; } // per-object data that happens to be 48 constants long
    // The game binds the same view for draw after draw. While that window is the one this list's jitter came from and
    // still holds it, there is nothing new to read. (g_pendJit is only filled on deferred contexts, and it is emptied
    // when the list is cut or ends, so every part of a list still reads its own.)
    const Jit& have = g_pendJit[e - g_vts];
    if (window == vb.read && have.valid && have.x == xy[0] && have.y == xy[1]) {
#ifdef RELINK_DEV
        if (g_viewCheck) CheckSameView(e, window);
#endif
        ++g_nVcbReads; ++g_nVcbSame; return;
    }
    // Right behind it the game keeps the same view without the jitter in its projection, and binds it about as often.
    if (window == vb.refused && vb.rx == xy[0] && vb.ry == xy[1]) {
#ifdef RELINK_DEV
        if (g_viewCheck) { ++g_nViewCheck; if (CopyViewLines(f, window) && Near(f[18], f[128]) && Near(f[22], f[129]) && ++g_nViewCheckBad <= 10) Log("view check: a refused window is a good one now"); }
#endif
        ++g_nVcbReads; ++g_nVcbSame; return;
    }
    if (!CopyViewLines(f, window)) {
        if (++g_nVcbFault <= 4) Log("view cb bind: buffer %p offset %u: reading %p faulted", vb.r, vb.off, window);
        return;
    }
    ++g_nVcbReads;
    if (logs.load(std::memory_order_relaxed) < 6 && logs++ < 6) Log("view cb read on %s context: offset %u, proj (%.4g %.4g | %.4g %.4g | w %.3g %.3g), row32 (%.3g, %.3g, %.3g, %.3g)",
                        e->kind == kImm ? "immediate" : "deferred", vb.off, f[16], f[18], f[21], f[22], f[30], f[31], f[128], f[129], f[130], f[131]);
    if (!ReadViewJitter(e, f, window) && e->kind == kDef) { vb.refused = window; vb.rx = xy[0]; vb.ry = xy[1]; }
}

template <int K>
static void STDMETHODCALLTYPE HookVSSetCB1(ID3D11DeviceContext* ctx, UINT start, UINT n, ID3D11Buffer* const* b, const UINT* first, const UINT* num)
{
    ((VSSetCB1Fn)g_orig[K][kVSSetCB1Slot])(ctx, start, n, b, first, num);
    if ((g_perfOff & 4) || t_inDlss || start != 0 || !n || !b) return;
    HookedCtx* e = FindCtx(ctx);
    if (!e) return;
    FlushViewBind(e); // the previous window is complete once the game moves on to the next one
    if (!first || !num || num[0] != 48 || !b[0]) return;
    ++g_nVcbBinds;
    ViewBind& vb = g_vcbBind[e - g_vts]; vb.r = b[0]; vb.off = first[0] * 16; vb.pending = true;
}

template <int K>
static HRESULT STDMETHODCALLTYPE HookMap(ID3D11DeviceContext* ctx, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* out)
{
    static thread_local int depth = 0; // a runtime wrapper re-dispatching through the vtable lands here again
    if (g_perfOff & 2) return ((MapFn)g_orig[K][kMapSlot])(ctx, r, sub, type, flags, out);
    HookedCtx* e = FindCtx(ctx);
    MapFn f = (MapFn)(depth == 0 && e && e->map ? e->map : g_orig[K][kMapSlot]);
    HRESULT hr; { STEP_TIME(kStMap); ++depth; hr = f(ctx, r, sub, type, flags, out); --depth; }
    if (FAILED(hr) && depth == 0 && hr != DXGI_ERROR_WAS_STILL_DRAWING) { static std::atomic<int> logs{ 0 }; if (logs++ < 5) Log("Map type %d of %p on %s context failed (0x%08X)", (int)type, r, K == kImm ? "immediate" : "deferred", (unsigned)hr); }
    if (depth == 0 && e && !t_inDlss && SUCCEEDED(hr) && out && out->pData && r) {
        if (type == D3D11_MAP_WRITE_DISCARD || type == D3D11_MAP_WRITE_NO_OVERWRITE) {
            UINT size = 0;
            const int kind = ClassifyMapped(e, r, &size);
            if (kind == kMapViewCb && type == D3D11_MAP_WRITE_DISCARD) g_cbMap[e - g_vts] = { r, (const float*)out->pData };
            else if (kind == kMapBigCb) NoteBigMap(e, r, type, out->pData, size);
        }
    }
    return hr;
}

template <int K>
static void STDMETHODCALLTYPE HookUnmap(ID3D11DeviceContext* ctx, ID3D11Resource* r, UINT sub)
{
    static thread_local int depth = 0;
    if (g_perfOff & 2) { ((UnmapFn)g_orig[K][kUnmapSlot])(ctx, r, sub); return; }
    HookedCtx* e = FindCtx(ctx);
    if (depth == 0 && e) {
        auto& m = g_cbMap[e - g_vts];
        if (m.r && m.r == r) {
            VIEW_TIME(e);
            float v[192];
            if (CopyViewLines(v, m.p)) ReadViewJitter(e, v, nullptr);
            m.r = nullptr; m.p = nullptr;
        }
    }
    UnmapFn f = (UnmapFn)(depth == 0 && e && e->unmap ? e->unmap : g_orig[K][kUnmapSlot]);
    ++depth; f(ctx, r, sub); --depth;
}

// ---------------------------------------------------------------- texture mip bias
// The game picks texture mip levels for its render resolution; below output resolution the upscaler needs sharper
// levels (NVIDIA / AMD: LOD bias = log2(render / output)), otherwise textures look like render-resolution textures.
// Samplers are immutable, so material samplers are swapped for a copy with the bias added when the game binds them.
// Material samplers = anisotropic, or linear minification with a wrapping/mirroring address mode; comparison
// (shadow), min/max-reduction, single-mip (MaxLOD 0) and clamped linear samplers (post-processing, UI) stay as they are.
// The same copies carry the optional 16x anisotropic filtering ([upscaler] anisotropic_16x): material samplers that are
// already anisotropic (the game uses 2x..8x) get 16x, trilinear ones (linear min/mag/mip) become 16x anisotropic.
// A copy is keyed by its variant: bias in 1/256 steps * 2 + (1 if 16x filtering).
struct SampEnt {
    std::atomic<ID3D11SamplerState*> key;
    D3D11_SAMPLER_DESC desc;
    bool bias;                                       // eligible for the bias
    std::atomic<ID3D11SamplerState*> clone;          // biased copy (one reference of ours)
    std::atomic<int> cloneQ;                         // variant of the copy (bias in 1/256 steps * 2 + 16x filtering)
};
static constexpr int kSampSlots = 8192;              // power of two
static constexpr int kNoQ = -1000000;                // "no biased copy yet"
static SampEnt g_samp[kSampSlots];
static std::atomic<int> g_nSamp{ 0 };
static CRITICAL_SECTION g_sampLock;
static thread_local bool t_ownSampler = false;
static std::atomic<int> g_mipBiasQ{ 0 };             // current bias, 1/256 steps (0 = off); set by the monitor thread
static std::atomic<int> g_af16{ 0 };                 // 1: 16x anisotropic filtering on material samplers; set by the monitor thread
static ID3D11SamplerState* g_oldClones[512];         // copies of an earlier bias (a command list may still reference them)
static int g_nOldClones = 0;
static Stat g_nSampBiasedBinds;
static std::atomic<uint64_t> g_nSampClones{ 0 }, g_nSampEligible{ 0 }, g_nSampFull{ 0 };

static inline uint32_t SampHash(const void* p) { return (uint32_t)(((uintptr_t)p >> 4) * 0x9E3779B97F4A7C15ull >> 40) & (kSampSlots - 1); }
static SampEnt* SampFind(ID3D11SamplerState* s)
{
    for (uint32_t i = SampHash(s), n = 0; n < kSampSlots; ++n, i = (i + 1) & (kSampSlots - 1)) {
        ID3D11SamplerState* k = g_samp[i].key.load(std::memory_order_acquire);
        if (k == s) return &g_samp[i];
        if (!k) return nullptr;
    }
    return nullptr;
}

static bool WantsBias(const D3D11_SAMPLER_DESC& d)
{
    if (D3D11_DECODE_IS_COMPARISON_FILTER(d.Filter)) return false;
    if (D3D11_DECODE_FILTER_REDUCTION(d.Filter) != D3D11_FILTER_REDUCTION_TYPE_STANDARD) return false;
    if (d.MaxLOD <= 0.0f) return false;
    if (D3D11_DECODE_IS_ANISOTROPIC_FILTER(d.Filter)) return true;
    auto wraps = [](D3D11_TEXTURE_ADDRESS_MODE m) { return m == D3D11_TEXTURE_ADDRESS_WRAP || m == D3D11_TEXTURE_ADDRESS_MIRROR || m == D3D11_TEXTURE_ADDRESS_MIRROR_ONCE; };
    return D3D11_DECODE_MIN_FILTER(d.Filter) == D3D11_FILTER_TYPE_LINEAR && (wraps(d.AddressU) || wraps(d.AddressV));
}

// Record a sampler (new, or an address the runtime reused for another description). ours: a biased copy.
static SampEnt* SampAdd(ID3D11SamplerState* s, const D3D11_SAMPLER_DESC* known, bool ours)
{
    D3D11_SAMPLER_DESC d{};
    if (known) d = *known; else s->GetDesc(&d);
    const bool want = !ours && WantsBias(d);
    EnterCriticalSection(&g_sampLock);
    SampEnt* e = SampFind(s);
    if (e && !ours && (known || memcmp(&e->desc, &d, sizeof(d)) != 0)) { // created again / address reused: forget the old copy
        e->desc = d; e->bias = want; e->cloneQ = kNoQ;
        if (ID3D11SamplerState* old = e->clone.exchange(nullptr)) { if (g_nOldClones < 512) g_oldClones[g_nOldClones++] = old; }
    }
    if (!e) {
        if (g_nSamp.load() >= kSampSlots * 3 / 4) { LeaveCriticalSection(&g_sampLock); ++g_nSampFull; return nullptr; }
        uint32_t i = SampHash(s);
        while (g_samp[i].key.load()) i = (i + 1) & (kSampSlots - 1);
        e = &g_samp[i];
        e->desc = d; e->bias = want; e->clone = nullptr; e->cloneQ = kNoQ;
        e->key.store(s, std::memory_order_release);
        ++g_nSamp;
        if (want) ++g_nSampEligible;
        static int logs = 0;
        if (!ours && logs++ < 48)
            Log("sampler %p: filter 0x%X address %d/%d/%d aniso %u bias %.2f lod %.1f..%.1f -> %s", s, (unsigned)d.Filter, d.AddressU, d.AddressV,
                d.AddressW, d.MaxAnisotropy, d.MipLODBias, d.MinLOD, d.MaxLOD, want ? "mip bias" : "unchanged");
    }
    LeaveCriticalSection(&g_sampLock);
    return e;
}

static ID3D11SamplerState* SampBiased(ID3D11SamplerState* s, int q) // q: variant (see above)
{
    SampEnt* e = SampFind(s);
    if (!e) e = SampAdd(s, nullptr, false);
    if (!e || !e->bias) return s;
    if (e->cloneQ.load(std::memory_order_acquire) == q) { ID3D11SamplerState* c = e->clone.load(std::memory_order_acquire); if (c) return c; }
    ID3D11SamplerState* out = s;
    EnterCriticalSection(&g_sampLock);
    if (e->cloneQ.load() == q && e->clone.load()) out = e->clone.load();
    else {
        // The copy is made on the device that owns the sampler: the game creates and releases probe devices
        // (one per adapter) before its real one, so no device pointer is kept here.
        ID3D11Device* dev = nullptr;
        s->GetDevice(&dev);
        D3D11_SAMPLER_DESC d = e->desc;
        const int af = q & 1, bq = (q - af) / 2;
        float b = d.MipLODBias + bq / 256.0f;
        d.MipLODBias = b < -16.0f ? -16.0f : b > 15.99f ? 15.99f : b;
        if (af) {
            if (D3D11_DECODE_IS_ANISOTROPIC_FILTER(d.Filter)) d.MaxAnisotropy = 16;
            else if (d.Filter == D3D11_FILTER_MIN_MAG_MIP_LINEAR) { d.Filter = D3D11_FILTER_ANISOTROPIC; d.MaxAnisotropy = 16; }
        }
        ID3D11SamplerState* c = nullptr;
        t_ownSampler = true;
        HRESULT hr = dev ? dev->CreateSamplerState(&d, &c) : E_POINTER;
        if (dev) dev->Release();
        t_ownSampler = false;
        if (SUCCEEDED(hr) && c) {
            SampAdd(c, &d, true);
            if (ID3D11SamplerState* old = e->clone.load()) { if (g_nOldClones < 512) g_oldClones[g_nOldClones++] = old; } // kept alive
            e->clone.store(c, std::memory_order_release);
            e->cloneQ.store(q, std::memory_order_release);
            ++g_nSampClones;
            out = c;
        } else {
            e->bias = false; // never retry a description the runtime refuses
            Log("sampler %p: biased copy failed 0x%08X; left unchanged", s, hr);
        }
    }
    LeaveCriticalSection(&g_sampLock);
    return out;
}

using SetSampFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*);
template <int K, int S>
static void STDMETHODCALLTYPE HookSetSamplers(ID3D11DeviceContext* ctx, UINT start, UINT n, ID3D11SamplerState* const* s)
{
    const SetSampFn f = (SetSampFn)g_orig[K][S];
    const int q = g_mipBiasQ.load(std::memory_order_relaxed) * 2 + g_af16.load(std::memory_order_relaxed);
    if (!q || (g_perfOff & 8) || t_inDlss || !s || !n || n > D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT) { f(ctx, start, n, s); return; }
    ID3D11SamplerState* t[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
    bool any = false;
    for (UINT i = 0; i < n; ++i) { t[i] = s[i] ? SampBiased(s[i], q) : nullptr; any |= t[i] != s[i]; }
    if (any) ++g_nSampBiasedBinds;
    f(ctx, start, n, t);
}

// Device::CreateSamplerState: keeps the table right when the runtime reuses a freed sampler's address.
using CreateSampFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_SAMPLER_DESC*, ID3D11SamplerState**);
static constexpr int kCreateSampSlot = 23;
static CreateSampFn g_origCreateSamp = nullptr;
static HRESULT STDMETHODCALLTYPE HookCreateSampler(ID3D11Device* dev, const D3D11_SAMPLER_DESC* d, ID3D11SamplerState** out)
{
    HRESULT hr = g_origCreateSamp(dev, d, out);
    if (SUCCEEDED(hr) && out && *out && d && !t_ownSampler) SampAdd(*out, d, false);
    return hr;
}

static void* HookFor(int kind, int slot)
{
    switch (slot) {
    case kOMSetRTSlot:    return kind == kImm ? (void*)&HookOMSetRT<kImm> : (void*)&HookOMSetRT<kDef>;
    case kOMSetRTUAVSlot: return kind == kImm ? (void*)&HookOMSetRTUAV<kImm> : (void*)&HookOMSetRTUAV<kDef>;
    case kExecCLSlot:     return kind == kImm ? (void*)&HookExecCL : nullptr;
    case kFinishCLSlot:   return kind == kDef ? (void*)&HookFinishCL : nullptr;
    case kMapSlot:        return kind == kImm ? (void*)&HookMap<kImm> : (void*)&HookMap<kDef>;
    case kUnmapSlot:      return kind == kImm ? (void*)&HookUnmap<kImm> : (void*)&HookUnmap<kDef>;
    case kVSSetCB1Slot:   return kind == kImm ? (void*)&HookVSSetCB1<kImm> : (void*)&HookVSSetCB1<kDef>;
    case kPSSetSampSlot:  return kind == kImm ? (void*)&HookSetSamplers<kImm, kPSSetSampSlot> : (void*)&HookSetSamplers<kDef, kPSSetSampSlot>;
    case kVSSetSampSlot:  return kind == kImm ? (void*)&HookSetSamplers<kImm, kVSSetSampSlot> : (void*)&HookSetSamplers<kDef, kVSSetSampSlot>;
    case kCSSetSampSlot:  return kind == kImm ? (void*)&HookSetSamplers<kImm, kCSSetSampSlot> : (void*)&HookSetSamplers<kDef, kCSSetSampSlot>;
    default: return nullptr;
    }
}
static constexpr int kStableHookSlots[] = { kOMSetRTSlot, kOMSetRTUAVSlot, kExecCLSlot, kFinishCLSlot, kMapSlot, kUnmapSlot, kVSSetCB1Slot,
                                              kPSSetSampSlot, kVSSetSampSlot, kCSSetSampSlot };

static bool PatchSlot(void** vt, int slot, void* fn)
{
    // read-write is enough to swap a pointer; execute is kept only if the page already had it (never added)
    MEMORY_BASIC_INFORMATION mi{};
    if (!VirtualQuery(&vt[slot], &mi, sizeof(mi))) return false;
    const DWORD rw = (mi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
    DWORD old;
    if (!VirtualProtect(&vt[slot], sizeof(void*), rw, &old)) return false;
    InterlockedExchangePointer(&vt[slot], fn);
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
    return true;
}

// Hook one existing context directly (contexts created before the templates were patched, or if the
// template search failed). Runs on the thread that just created the context, before the game uses it.
static void HookContext(ID3D11DeviceContext* c, const char* what)
{
    if (!c) return;
    int k = KindOf(c);
    void** vt = *(void***)c;
    EnterCriticalSection(&g_hookLock);
    bool ok = true, changed = false;
    for (int s : kStableHookSlots) {
        void* h = HookFor(k, s);
        if (!h || vt[s] == h) continue;
        if (!g_orig[k][s]) g_orig[k][s] = vt[s];
        else if (g_orig[k][s] != vt[s]) Log("  WARNING: %s slot %d differs from recorded original (%p vs %p)", what, s, vt[s], g_orig[k][s]);
        ok &= PatchSlot(vt, s, h); changed = true;
    }
    LeaveCriticalSection(&g_hookLock);
    if (HookedCtx* e = Register(c, what)) { e->kind = k; Rearm(e); }
    if (changed) Log("%s context %p: per-context hooks %s", what, c, ok ? "installed" : "FAILED");
}

// Locate the runtime's vtable template for a live context: a table in d3d11's non-executable image
// sections whose non-toggling slots all equal the live context's.
static HMODULE g_d3dRuntime = nullptr; // module implementing the hooked contexts (ReShade as d3d11.dll: the system one)
static HMODULE RuntimeModule()
{
    return g_d3dRuntime ? g_d3dRuntime : GetModuleHandleW(L"d3d11.dll");
}
static void** FindTemplate(void** live)
{
    HMODULE d3d = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)live[kOMSetRTSlot], &d3d) || !d3d)
        d3d = GetModuleHandleW(L"d3d11.dll");
    if (!d3d) return nullptr;
    if (!g_d3dRuntime) {
        g_d3dRuntime = d3d;
        wchar_t p[MAX_PATH] = L"?"; GetModuleFileNameW(d3d, p, MAX_PATH);
        Log("  D3D11 runtime implementing the contexts: %ls", p);
    }
    auto base = (uint8_t*)d3d;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    // Besides the toggling slots, the runtime rewrites a few slots per context at creation
    // (111 Flush and 144 on this system), so allow a handful of mismatches and require a unique best.
    bool toggled[kVtSlots] = {}; for (int s : kToggled) toggled[s] = true;
    constexpr int kMaxMismatch = 4;
    void** best = nullptr; int bestMis = kMaxMismatch + 1, nBest = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_READ)) continue;
        auto p = base + sec[i].VirtualAddress;
        size_t n = sec[i].Misc.VirtualSize;
        for (size_t off = 0; off + kVtSlots * 8 <= n; off += 8) {
            void** t = (void**)(p + off);
            if (t[0] != live[0] || t[kOMSetRTSlot] != live[kOMSetRTSlot] || t[kGetTypeSlot] != live[kGetTypeSlot]) continue;
            int mis = 0;
            for (int s = 0; s < kVtSlots && mis <= kMaxMismatch; ++s) if (!toggled[s]) mis += t[s] != live[s];
            if (mis < bestMis) { bestMis = mis; best = t; nBest = 1; }
            else if (mis == bestMis) ++nBest;
        }
    }
    if (!best || nBest != 1) { Log("  template search: %d candidates at %d mismatches (need a unique one)", nBest, bestMis); return nullptr; }
    Log("  template candidate with %d mismatching stable slot(s)", bestMis);
    return best;
}

static void PatchTemplate(int k, void** live, void** liveAddr, const char* name)
{
    void** t = FindTemplate(live);
    if (!t) { Log("  %s template NOT found; falling back to per-context hooks only", name); return; }
    bool ok = true;
    const bool shared = t == liveAddr; // the context uses the table itself (no per-context copy)
    EnterCriticalSection(&g_hookLock);
    for (int s : kStableHookSlots) {
        void* h = HookFor(k, s);
        if (!h) continue;
        if (!g_orig[k][s]) g_orig[k][s] = t[s];
        ok &= PatchSlot(t, s, h);
    }
    if (shared) {
        static void* const drawHooks[] = { (void*)&HookDraw, (void*)&HookDrawIndexed, (void*)&HookDrawIdxInst, (void*)&HookDrawInst, (void*)&HookDispatch };
        for (int i = 0; i < 5; ++i) {
            const int s = kSharedDrawSlots[i];
            if (t[s] == drawHooks[i]) continue;
            g_orig[k][s] = t[s];
            ok &= PatchSlot(t, s, drawHooks[i]);
        }
        g_sharedVt[k] = true;
    }
    g_tpl[k] = t;
    LeaveCriticalSection(&g_hookLock);
    Log("  %s template at d3d11+0x%zx: hooks %s%s", name, (size_t)((uint8_t*)t - (uint8_t*)RuntimeModule()), ok ? "installed" : "FAILED",
        shared ? " (shared class vtable, e.g. DXVK / Proton: draw and dispatch hooked in the table, no per-context re-arm)" : "");
}

// ---------------------------------------------------------------- device: CreateDeferredContext{,1,2,3}
// Diagnostics only (the templates already cover these): log which creation path the game uses, and
// hook contexts directly if the template search failed.
using CreateDefFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, UINT, void**);
static constexpr int kCreateDefSlots[4] = { 27, 44, 51, 62 }; // Device, Device1, Device2, Device3
static CreateDefFn g_origCreateDef[4];
static std::atomic<uint64_t> g_nCreateDef[4];

template <int I>
static HRESULT STDMETHODCALLTYPE HookCreateDeferred(ID3D11Device* dev, UINT flags, void** out)
{
    HRESULT hr = g_origCreateDef[I](dev, flags, out);
    static const char* kNames[4] = { "CreateDeferredContext", "CreateDeferredContext1", "CreateDeferredContext2", "CreateDeferredContext3" };
    if (g_nCreateDef[I]++ < 16) Log("game %s -> 0x%08X ctx %p", kNames[I], hr, out ? *out : nullptr);
    if (SUCCEEDED(hr) && out && *out) HookContext((ID3D11DeviceContext*)*out, kNames[I]);
    return hr;
}

static void HookDeviceVtable(ID3D11Device* dev)
{
    void* hooks[4] = { (void*)&HookCreateDeferred<0>, (void*)&HookCreateDeferred<1>, (void*)&HookCreateDeferred<2>, (void*)&HookCreateDeferred<3> };
    void** dvt = *(void***)dev;
    EnterCriticalSection(&g_hookLock);
    if (dvt[kCreateSampSlot] != (void*)&HookCreateSampler) {
        g_origCreateSamp = (CreateSampFn)dvt[kCreateSampSlot];
        bool ok = PatchSlot(dvt, kCreateSampSlot, (void*)&HookCreateSampler);
        Log("  device vtable %p slot %d (CreateSamplerState) hook %s", dvt, kCreateSampSlot, ok ? "installed" : "FAILED");
    }
    for (int i = 0; i < 4; ++i) {
        int s = kCreateDefSlots[i];
        if (dvt[s] == hooks[i]) continue;
        g_origCreateDef[i] = (CreateDefFn)dvt[s];
        bool ok = PatchSlot(dvt, s, hooks[i]);
        Log("  device vtable %p slot %d (CreateDeferredContext%s) hook %s", dvt, s, i ? (i == 1 ? "1" : i == 2 ? "2" : "3") : "", ok ? "installed" : "FAILED");
    }
    HdrMod_HookDevice(dev, &PatchSlot);
    LeaveCriticalSection(&g_hookLock);
}

// ---------------------------------------------------------------- D3D11CreateDevice (game IAT)
using CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
                                         ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
static CreateDeviceFn g_realCreateDevice = nullptr;
static wchar_t g_adapterName[128];
static volatile UINT g_adapterVendor = 0; // PCI vendor of the game's device (0x10DE NVIDIA, 0x1002 AMD, 0x8086 Intel; 0 = not yet known)
unsigned Hook_AdapterVendor() { return g_adapterVendor; }
static volatile bool g_olderRtx = false;  // RTX 20 / 30, from the adapter name
bool Hook_OlderRtx() { return g_olderRtx; }
ID3D11Device* Hook_RealDevice() { return g_realDev; }
static std::atomic<bool> g_deviceHooked{ false };
static bool g_templatesDone = false;

// ---------------------------------------------------------------- another layer wrapping D3D11 (ReShade, ...)
// ReShade (installed as dxgi.dll or d3d11.dll) and similar tools hand the game their own device and context objects,
// which forward to the real ones. Their contexts share one read-only C++ vtable in the wrapper's DLL, and the real
// contexts underneath are never visible to us, so the context hooks (and with them DLSS / FSR) cannot work there.
// Seen with ReShade 6.7.3 before this check: an access violation in Rearm at the game's first draw setup (dxgi.dll)
// and a silent exit right after the first swapchain resize (d3d11.dll). With a wrapper the mod now stays out of the
// D3D11 objects completely: no context, device or template hooks, no render-scale change, the game keeps its own
// anti-aliasing. The menu (swapchain hooks, patched with VirtualProtect) keeps working.
static volatile bool g_wrapped = false;
static wchar_t g_wrapperName[96];
static wchar_t g_underName[96];   // ReShade: the game's D3D11 goes through it, DLSS / FSR run on the real objects underneath
bool Hook_D3DWrapped() { return g_wrapped; }
bool Hook_D3DBetween() { return g_wrapped || g_underName[0]; }

static int CountLoadedD3D11()
{
    HMODULE mods[1024]; DWORD need = 0; int n = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) return -1;
    const DWORD cnt = need / sizeof(HMODULE) < 1024 ? need / sizeof(HMODULE) : 1024;
    for (DWORD i = 0; i < cnt; ++i) {
        wchar_t b[MAX_PATH];
        if (K32GetModuleBaseNameW(GetCurrentProcess(), mods[i], b, MAX_PATH) && _wcsicmp(b, L"d3d11.dll") == 0) ++n;
    }
    return n;
}

// True when the context does not come straight from a D3D11 runtime. Accepted as runtimes: Windows' d3d11.dll (the
// context's vtable is a per-context heap copy) and a single d3d11.dll that implements D3D11 itself (DXVK on Windows,
// Wine / Proton's d3d11: class vtable inside that d3d11.dll, no other d3d11.dll loaded). Anything else - a vtable in a
// DLL not named d3d11.dll, a d3d11.dll that loaded another d3d11.dll underneath, or any DLL exporting ReShade's API -
// is a wrapper. `who` gets the wrapper's file name.
static bool IsWrappedContext(ID3D11DeviceContext* c, wchar_t* who, size_t whoN)
{
    void** vt = *(void***)c;
    wchar_t ev[8];
    if (DevEnv(L"RELINK_TEST_WRAPPED", ev, 8) && ev[0] == L'1') { wcscpy_s(who, whoN, L"test switch RELINK_TEST_WRAPPED"); return true; }
    HMODULE owner = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)vt, &owner) || !owner)
        return false; // not inside a DLL image: the runtime's per-context copy
    wchar_t path[MAX_PATH] = L"?";
    GetModuleFileNameW(owner, path, MAX_PATH);
    const wchar_t* base = wcsrchr(path, L'\\'); base = base ? base + 1 : path;
    const bool reshade = GetProcAddress(owner, "ReShadeRegisterAddon") || GetProcAddress(owner, "ReShadeVersion");
    const int nD3d11 = CountLoadedD3D11();
    if (!reshade && _wcsicmp(base, L"d3d11.dll") == 0 && nD3d11 == 1) return false; // DXVK / Wine: the runtime itself
    swprintf_s(who, whoN, L"%s%s", base, reshade ? L" (ReShade)" : L"");
    Log("  context vtable %p is inside %ls (%d d3d11.dll module(s) loaded)", vt, path, nD3d11);
    return true;
}

// ---------------------------------------------------------------- ReShade: find the real objects under its proxies
// ReShade's public add-on API (ReShadeRegisterAddon / ReShadeRegisterEventForAddon, BSD-3, declared here by hand) gives
// the native object behind each of its proxies through api_object::get_native(), its first virtual method.
// init_device (0) and init_command_queue (4) are lifecycle events: allowed in ReShade's standard ("limited add-on")
// build, and on the list it keeps delivering while network activity has switched add-ons off. Both fire inside the
// game's D3D11CreateDevice call, on its thread, before the game gets the pointers: with the real device and immediate
// context, the usual runtime-level hooks run underneath ReShade. init_swapchain (6) and destroy_swapchain (7), on the same
// list, name the real swapchain for frame generation (see overlay.h). Nothing else is registered.
struct RsApiObject {
    virtual uint64_t get_native() const = 0;
    virtual void get_private_data(const uint8_t guid[16], uint64_t* data) const = 0;
    virtual void set_private_data(const uint8_t guid[16], uint64_t data) = 0;
};
struct RsDeviceObject : RsApiObject { virtual RsApiObject* get_device() = 0; }; // a swapchain is one
static constexpr uint32_t kRsInitDevice = 0, kRsInitCommandQueue = 4, kRsApiVersion = 1;
static HMODULE g_rsModule = nullptr;
static bool g_rsTried = false, g_rsRegistered = false;
static thread_local bool t_rsWant = false;
static thread_local ID3D11Device* t_rsDev = nullptr;
static thread_local ID3D11DeviceContext* t_rsImm = nullptr;
static void RsOnInitDevice(RsApiObject* d) { if (t_rsWant && d && !t_rsDev) t_rsDev = (ID3D11Device*)(uintptr_t)d->get_native(); }
static void RsOnInitQueue(RsApiObject* q) { if (t_rsWant && q && !t_rsImm) t_rsImm = (ID3D11DeviceContext*)(uintptr_t)q->get_native(); }

static constexpr uint32_t kRsInitSwapChain = 6, kRsDestroySwapChain = 7;
bool Hook_FgUnder()
{
    static const bool off = [] { wchar_t ev[4]; return DevEnv(L"RELINK_TEST_FG_UNDER", ev, 4) && ev[0] == L'0'; }();
    return g_rsRegistered && !g_wrapped && !off && !Hook_WineVersion();
}
void Hook_RsWatch(bool on) { t_rsWant = on; if (on) { t_rsDev = nullptr; t_rsImm = nullptr; } }
void* Hook_RsSeen() { return t_rsDev; }
// Other programs in the game make swapchains too, also for other graphics interfaces: only those of the game's device count.
static IDXGISwapChain* RsGameSc(RsDeviceObject* s)
{
    RsApiObject* const d = s && g_realDev.load() ? s->get_device() : nullptr;
    return d && d->get_native() == (uint64_t)(uintptr_t)g_realDev.load() ? (IDXGISwapChain*)(uintptr_t)s->get_native() : nullptr;
}
static void RsOnInitSwapChain(RsDeviceObject* s, bool) { if (Hook_FgUnder()) if (IDXGISwapChain* sc = RsGameSc(s)) Overlay_UnderSwapChain(sc, false); }
static void RsOnDestroySwapChain(RsDeviceObject* s, bool) { if (IDXGISwapChain* sc = RsGameSc(s)) Overlay_UnderSwapChain(sc, true); }

static HMODULE FindReShadeModule()
{
    HMODULE mods[1024]; DWORD need = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) return nullptr;
    const DWORD cnt = need / sizeof(HMODULE) < 1024 ? need / sizeof(HMODULE) : 1024;
    for (DWORD i = 0; i < cnt; ++i)
        if (GetProcAddress(mods[i], "ReShadeRegisterAddon") && GetProcAddress(mods[i], "ReShadeRegisterEventForAddon")) return mods[i];
    return nullptr;
}

// ReShade lists the add-on under these names (exports NAME / DESCRIPTION) instead of the file name. Exported with
// /EXPORT, not in dinput8.def, where NAME and DESCRIPTION are keywords.
extern "C" const char* const g_rsAddonName = "Relink Upscaler (relink_hook)";
extern "C" const char* const g_rsAddonDesc = "DLSS / FSR upscaling for Granblue Fantasy: Relink. Uses only ReShade's device "
                                             "and swapchain creation events, to run underneath ReShade.";
#pragma comment(linker, "/EXPORT:NAME=g_rsAddonName,DATA")
#pragma comment(linker, "/EXPORT:DESCRIPTION=g_rsAddonDesc,DATA")

// ReShade config values (global ReShade.ini; ReShadeGetConfigValue returns a list as '\0'-separated elements).
static bool RsGetConfig(const char* section, const char* key, char* out, size_t outN)
{
    using GetFn = bool(*)(void*, void*, const char*, const char*, char*, size_t*);
    auto get = (GetFn)GetProcAddress(g_rsModule, "ReShadeGetConfigValue");
    out[0] = 0;
    if (!get) return false;
    size_t n = outN;
    if (!get(nullptr, nullptr, section, key, out, &n) || !n) { out[0] = 0; return false; }
    return true;
}

// Settings that make ReShade work with an upscaled game, applied once when ReShade is found (before the game's device
// exists, so before ReShade's Generic Depth add-on reads its settings):
//  - [DEPTH] UseAspectRatioHeuristics: Generic Depth's default (1, "similar aspect ratio") accepts only depth buffers
//    whose width / height is 0.5 .. 1.85 times the screen's. At DLSS Performance (50%) the game's depth buffer is half
//    the screen size, the live buffer is rejected and depth effects (MXAO, DOF, ...) use a stale one: shapes stay fixed
//    on screen. 2 ("multiples of resolution", meant for DLSS / resolution scaling) also accepts whole-number fractions.
//    Changed only from the default 1 (or unset); 0 (off) or 2 set by the player are kept.
//  - [INPUT] KeyOverlay: ReShade's menu key (default Home). ReShade sees keys before the game and can block them, so
//    one key for both menus does not work reliably: the mod's menu uses another key this session (see the overlay).
static void RsTuneConfig()
{
    using SetFn = void(*)(void*, void*, const char*, const char*, const char*);
    auto set = (SetFn)GetProcAddress(g_rsModule, "ReShadeSetConfigValue");
    char v[64];
    const bool have = RsGetConfig("DEPTH", "UseAspectRatioHeuristics", v, sizeof(v));
    if (!have || strcmp(v, "1") == 0) {
        if (set) {
            set(nullptr, nullptr, "DEPTH", "UseAspectRatioHeuristics", "2");
            Log("ReShade.ini: [DEPTH] UseAspectRatioHeuristics %s -> 2 (\"multiples of resolution\"), so ReShade's depth "
                "effects find the game's depth buffer at DLSS / FSR render sizes", have ? "1" : "(default 1)");
        }
    } else Log("ReShade.ini: [DEPTH] UseAspectRatioHeuristics=%s kept", v);

    int key[4] = { VK_HOME, 0, 0, 0 }; // ReShade's default overlay key: Home, no modifiers
    if (RsGetConfig("INPUT", "KeyOverlay", v, sizeof(v))) {
        const char* s = v;
        for (int i = 0; i < 4 && *s; ++i) { key[i] = atoi(s); s += strlen(s) + 1; }
    }
    if (key[1] || key[2] || key[3]) Log("ReShade menu key: vk 0x%02X with Ctrl/Shift/Alt", key[0]);
    else {
        Log("ReShade menu key: vk 0x%02X", key[0]);
        Overlay_AvoidMenuKey(key[0]);
    }
}

static void RsRegister()
{
    if (g_rsTried) return;
    g_rsTried = true;
    wchar_t ev[8];
    if (DevEnv(L"RELINK_TEST_NO_RSADDON", ev, 8) && ev[0] == L'1') { Log("ReShade add-on hookup off (test switch)"); return; }
    g_rsModule = FindReShadeModule();
    if (!g_rsModule) return;
    using RegAddonFn = bool(*)(void*, uint32_t);
    using RegEventFn = void(*)(void*, uint32_t, void*);
    auto regAddon = (RegAddonFn)GetProcAddress(g_rsModule, "ReShadeRegisterAddon");
    auto regEvent = (RegEventFn)GetProcAddress(g_rsModule, "ReShadeRegisterEventForAddon");
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&RsRegister, &self);
    wchar_t p[MAX_PATH] = L"?"; GetModuleFileNameW(g_rsModule, p, MAX_PATH);
    if (!self || !regAddon(self, kRsApiVersion)) { Log("ReShade found (%ls) but registering as its add-on failed (see ReShade.log)", p); return; }
    regEvent(self, kRsInitDevice, (void*)&RsOnInitDevice);
    regEvent(self, kRsInitCommandQueue, (void*)&RsOnInitQueue);
    g_rsRegistered = true;
    regEvent(self, kRsInitSwapChain, (void*)&RsOnInitSwapChain);
    regEvent(self, kRsDestroySwapChain, (void*)&RsOnDestroySwapChain);
    Log("ReShade found (%ls): registered as add-on (API %u, device, queue and swapchain creation events only)", p, kRsApiVersion);
    RsTuneConfig();
}

static HRESULT WINAPI HookCreateDevice(IDXGIAdapter* ad, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags, const D3D_FEATURE_LEVEL* fls,
                                       UINT nfl, UINT sdk, ID3D11Device** ppDev, D3D_FEATURE_LEVEL* pfl, ID3D11DeviceContext** ppCtx)
{
    RsRegister();
    t_rsDev = nullptr; t_rsImm = nullptr; t_rsWant = g_rsRegistered;
    HRESULT hr = g_realCreateDevice(ad, dt, sw, flags, fls, nfl, sdk, ppDev, pfl, ppCtx);
    t_rsWant = false;
    ID3D11Device* const rsDev = t_rsDev;
    ID3D11DeviceContext* const rsImm = t_rsImm;
    Log("game D3D11CreateDevice(flags 0x%X) -> 0x%08X dev %p", flags, hr, ppDev ? *ppDev : nullptr);
    if (FAILED(hr) || !ppDev || !*ppDev) return hr;
    ID3D11Device* dev = *ppDev;

    IDXGIDevice* xd = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd))) {
        IDXGIAdapter* a = nullptr;
        if (SUCCEEDED(xd->GetAdapter(&a))) {
            DXGI_ADAPTER_DESC d; a->GetDesc(&d);
            LARGE_INTEGER umd{}; const bool hasUmd = SUCCEEDED(a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd));
            Log("  adapter: %ls (vendor 0x%04X, %llu MB VRAM, driver %u.%u.%u.%u)", d.Description, d.VendorId,
                (unsigned long long)(d.DedicatedVideoMemory >> 20), hasUmd ? (unsigned)HIWORD(umd.HighPart) : 0u, hasUmd ? (unsigned)LOWORD(umd.HighPart) : 0u,
                hasUmd ? (unsigned)HIWORD(umd.LowPart) : 0u, hasUmd ? (unsigned)LOWORD(umd.LowPart) : 0u);
            {   // which d3d11.dll the game got: Windows' own, or a replacement in the game folder (ReShade, DXVK, ...)
                wchar_t p[MAX_PATH] = L"?"; GetModuleFileNameW(GetModuleHandleW(L"d3d11.dll"), p, MAX_PATH);
                Log("  d3d11.dll: %ls", p);
            }
            {   wchar_t fake[128]; // test switch RELINK_TEST_ADAPTER=<name>: another card's name (the vendor stays the real one)
                if (DevEnv(L"RELINK_TEST_ADAPTER", fake, 128)) { wcsncpy_s(d.Description, fake, _TRUNCATE); Log("  adapter name for a test: %ls", fake); } }
            if (!g_drawCtx.load()) { // later ones (a helper window, a test for a card) are not what the game draws with
                g_olderRtx = GpuIsOlderRtx(d.Description);
                wcsncpy_s(g_adapterName, d.Description, _TRUNCATE); g_adapterVendor = d.VendorId;
            }
            a->Release();
        }
        xd->Release();
    }

    ID3D11DeviceContext* imm = nullptr;
    dev->GetImmediateContext(&imm);
    {
        wchar_t who[96] = L"";
        if (!g_wrapped && imm && IsWrappedContext(imm, who, 96) && rsDev) {
            // ReShade: continue with the real device and immediate context underneath its proxies
            ID3D11DeviceContext* realImm = rsImm;
            if (realImm) realImm->AddRef(); else rsDev->GetImmediateContext(&realImm);
            wchar_t who2[96] = L"";
            if (realImm && !IsWrappedContext(realImm, who2, 96)) {
                Log("D3D11 is wrapped by %ls: using the real device %p and immediate context %p underneath (game sees %p / %p); "
                    "DLSS / FSR stay available", who, rsDev, realImm, dev, imm);
                wcscpy_s(g_underName, who);
                imm->Release();
                imm = realImm;
                dev = rsDev;
                who[0] = 0;
            } else {
                Log("ReShade add-on hookup: the native objects are not a D3D11 runtime's (%ls); not used", who2);
                if (realImm) realImm->Release();
            }
        }
        if (g_wrapped || who[0]) {
            if (!g_wrapped) {
                wcscpy_s(g_wrapperName, who);
                g_wrapped = true;
                Log("D3D11 is wrapped by %ls: the game draws through another tool's device and contexts, which this mod cannot "
                    "hook safely. DLSS / FSR are switched off for this session and the game keeps its own anti-aliasing; the "
                    "menu still works. To use DLSS / FSR, remove that tool from the game folder.", g_wrapperName);
            }
            if (imm) imm->Release();
            Overlay_OnDevice(dev); // menu only: the swapchain hooks
            return hr;
        }
    }
    if (!g_templatesDone && imm) {
        g_templatesDone = true;
        // Snapshot the untouched immediate vtable and a throwaway deferred one, then patch both templates.
        void* immCopy[kVtSlots]; memcpy(immCopy, *(void***)imm, sizeof(immCopy));
        PatchTemplate(kImm, immCopy, *(void***)imm, "immediate");
        void** dvt = *(void***)dev;
        ID3D11DeviceContext* tmp = nullptr;
        HRESULT hd = ((CreateDefFn)dvt[kCreateDefSlots[0]])(dev, 0, (void**)&tmp);
        if (SUCCEEDED(hd) && tmp) {
            void* defCopy[kVtSlots]; memcpy(defCopy, *(void***)tmp, sizeof(defCopy));
            if (defCopy[kOMSetRTSlot] == HookFor(kDef, kOMSetRTSlot)) Log("  deferred template already hooked");
            else PatchTemplate(kDef, defCopy, *(void***)tmp, "deferred");
            tmp->Release();
        } else Log("  probe CreateDeferredContext failed 0x%08X", hd);
    }
    HookContext(imm, "immediate");
    if (imm) imm->Release();
    HookDeviceVtable(dev);
    StepTrace_HookDevice(dev); // developer build only
    g_madeDev[g_nMadeDev++ % 8] = dev;
    if (ID3D11Device* was = g_realDev; was != dev && !g_drawCtx.load()) { dev->AddRef(); g_realDev = dev; if (was) was->Release(); } // kept alive for Reflex / Anti-Lag 2
    Overlay_OnDevice(*ppDev); // the game's device (ReShade's proxy when present): menu hooks as without the add-on path
    g_deviceHooked = true;
    return hr;
}

// Point the game exe's import of d3d11!D3D11CreateDevice at our hook.
static void EnsureIatHook()
{
    HMODULE d3d = GetModuleHandleW(L"d3d11.dll");
    if (!d3d) return;
    void* real = (void*)GetProcAddress(d3d, "D3D11CreateDevice");
    if (!real) return;
    if (!g_realCreateDevice) g_realCreateDevice = (CreateDeviceFn)real;

    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    auto dos = (IMAGE_DOS_HEADER*)base;
    auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;
    static bool s_logged = false;
    for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp((const char*)(base + imp->Name), "d3d11.dll") != 0) continue;
        for (auto th = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk); th->u1.Function; ++th) {
            void** slot = (void**)&th->u1.Function;
            if (*slot == (void*)&HookCreateDevice) return;    // already armed
            if (*slot != real) continue;
            DWORD old;
            if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
                InterlockedExchangePointer(slot, (void*)&HookCreateDevice);
                VirtualProtect(slot, sizeof(void*), old, &old);
                Log("IAT hook on D3D11CreateDevice %s", s_logged ? "re-armed" : "armed");
                s_logged = true;
            }
            return;
        }
    }
}

// ---------------------------------------------------------------- the places in the game's exe
// The engine keeps separate internal (render) and output sizes in its display-config table (6 entries, one active),
// mirrored per frame into globals; a third pair is the per-frame render size. The PC resolution option writes the same
// value into internal and output; when they differ, TemporalAntiAliasingComponent adds TUPDrawPass (0x21ae0f5: flag =
// render != output). With a render scale below 100 % the mod writes a smaller internal size.
// Where all that is: gamefind.h. In the build the mod knows, the places are fixed. In any other exe they are searched
// (gamefind.cpp, on a thread of its own), and nothing is written before they have proven themselves (ProveFound).
enum { kBuildRejected = -2, kBuildNotGame = -1, kBuildUnknown = 0, kBuildKnown = 1, kBuildFound = 2 };
static std::atomic<int> g_buildState{ kBuildUnknown };
static uint32_t g_at[kGamePlaces];              // set before g_buildState gets above 0 and before g_found
static std::atomic<unsigned> g_parts{ 0 };      // kFoundSizes, ...: what g_at holds
static std::atomic<bool> g_found{ false };      // the search is done, the proof is not
static std::atomic<int> g_proofGood{ 0 }, g_proofBad{ 0 };
static std::atomic<uint32_t> g_asked{ 0 };      // after that, until the game has followed once: the size the mod asks for (width << 16 | height)
static std::atomic<int> g_proofWaits{ 0 };       // TAA draws at that size with an upscaler ready
// A game starts with some pictures without camera data (up to 142 in the logs of the real one, more on a PC that loads slowly).
// Once the first data have come they do not count any more.
static void CountJitter(bool known)
{
    if (known && !g_jitCount[1]) { g_proofWaits = 0; g_jitCount[0] = 0; } // in this order, see ProveFound
    ++g_jitCount[known];
}
static bool g_follows = false;                  // it has, and the upscaler has its place
static std::atomic<bool> g_searching{ false };  // it is not the exe the mod knows
static std::atomic<bool> g_unsure{ false };     // no proof for two minutes, neither for nor against
constexpr DWORD kKnownStamp = 0x6af45430, kKnownSize = 0x832a000; // Steam build 26700131

static uint8_t* GameBase()
{
#ifdef RELINK_DEV
    static uint8_t* test = nullptr; if (test) return test; // test\fake_engine.h: "wait", later the address of a made-up exe
    { wchar_t ev[24]; if (GetEnvironmentVariableW(L"RELINK_TEST_IMAGE", ev, 24)) { test = ev[0] == L'w' ? nullptr : (uint8_t*)_wcstoui64(ev, nullptr, 16); return test; } }
#endif
    static uint8_t* const base = (uint8_t*)GetModuleHandleW(nullptr);
    return base;
}
static volatile int32_t* GameI32(GamePlace p) { return (volatile int32_t*)(GameBase() + g_at[p]); }
static bool EngineOutputSize(UINT* w, UINT* h)
{
    if (g_buildState <= 0) return false;
    *w = (UINT)*GameI32(GP_outputW); *h = (UINT)*GameI32(GP_outputH);
    return *w > 0 && *h > 0;
}
bool Hook_OutputSize(UINT* w, UINT* h)
{
    if (EngineOutputSize(w, h)) return true;
    wchar_t ev[16]; return DevEnv(L"RELINK_TEST_OUTPUT", ev, 16) && swscanf_s(ev, L"%ux%u", w, h) == 2; // test program: <width>x<height>
}

// Starts in a row with this exe and this version of the mod that did not go well: within three minutes after the mod had begun to use
// places it had searched (or to change the size there) the game ended without being closed, or the mod had to take back what it did.
// After two of them there is one start without it and then one more try. If that is no good either, the mod leaves the game alone
// until there is a new version or the player resets the settings.
static int g_start = 0;                         // this start's number in that row
static std::atomic<ULONGLONG> g_startAt{ 0 };   // when the mod began, 0: this start counts as a good one
static int g_offFor = 0;                        // 1: this is the one start without it, 2: off after the last try, 3: this start was a bad one, a later one tries again
static int AdaptTries(int set) // -1: only read; 0: forget them; otherwise 0 when it cannot be written
{
    wchar_t path[MAX_PATH]; if (swprintf_s(path, L"%s\\relink_hook.update", g_dir) < 0) return 0;
    const DWORD exe = ((IMAGE_NT_HEADERS*)(GameBase() + ((IMAGE_DOS_HEADER*)GameBase())->e_lfanew))->FileHeader.TimeDateStamp;
    if (set < 0) {
        char v[32] = ""; unsigned x = 0; int n = 0; FILE* f = _wfsopen(path, L"rb", _SH_DENYNO); if (!f) return 0;
        const bool ok = fscanf_s(f, "%x %d %31[^\r\n]", &x, &n, v, (unsigned)sizeof(v)) == 3 && !strcmp(v, RELINK_VERSION) && x == exe;
        fclose(f); return ok && n > 0 ? n : 0;
    }
    if (!set && (DeleteFileW(path) || GetLastError() == ERROR_FILE_NOT_FOUND)) return 0;
    FILE* f = _wfsopen(path, L"wb", _SH_DENYWR); if (!f) return 0;
    const bool ok = fprintf(f, "%x %d %s\r\n", exe, set, RELINK_VERSION) > 0;
    return fclose(f) == 0 && ok ? set : 0;
}

static void Reject(const char* why, int offFor = 0)
{
    if (!offFor && g_start) offFor = g_start < 4 ? 3 : 2;
    g_offFor = offFor; g_buildState = kBuildRejected; g_found = false;
    // no markers and no captures from here on, so no upscaler runs: the game renders with its own anti-aliasing
    Log("another build of the game, %s: upscaling disabled, the game's own anti-aliasing stays. %s", why,
        offFor == 1 || (offFor == 3 && g_start == 1) ? "The next start tries again." : offFor == 3 ? "The next start leaves the game alone, the one after that tries again." : offFor ? "A new version of the mod or \"Reset settings\" on the Help tab lets it try again." : "A mod update is needed.");
}

static unsigned SearchOnce(uint32_t (&at)[kGamePlaces], char* note, size_t noteSize)
{
    __try {
        uint8_t* base = GameBase(); const auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
        return GameFind(base, nt->OptionalHeader.SizeOfImage, (uint64_t)base, at, note, noteSize);
    } __except (EXCEPTION_EXECUTE_HANDLER) { if (noteSize) strcpy_s(note, noteSize, "the exe could not be read"); return 0; }
}

static DWORD WINAPI SearchThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    constexpr unsigned all = kFoundSizes | kFoundCamera | kFoundTaa;
    static uint32_t at[kGamePlaces], last[kGamePlaces]; static char note[900]; unsigned got = 0, before = 0; bool same = false;
    { const auto nt = (IMAGE_NT_HEADERS*)(GameBase() + ((IMAGE_DOS_HEADER*)GameBase())->e_lfanew);
      Log("another build of the game: exe %08lx, size %lx (the mod was made for %08lx, size %lx)", nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage, kKnownStamp, kKnownSize); }
    for (int i = 0; i < 1200 && !g_deviceHooked.load() && !g_wrapped; ++i) Sleep(100); // the game's start-up protection opens the code; when the game starts to draw it is done with that
    for (int i = 0; i < 10 && !same; ++i) { // until two searches in a row say the same
        if (i) Sleep(got == all ? 500 : 2000);
        before = got; memcpy(last, at, sizeof(last));
        LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
        got = SearchOnce(at, note, sizeof(note));
        QueryPerformanceCounter(&b);
        Log("another build of the game: searched its code in %.0f ms, found%s%s%s%s%s%s", 1000.0 * (b.QuadPart - a.QuadPart) / f.QuadPart, got & kFoundSizes ? " picture sizes," : "",
            got & kFoundCamera ? " camera," : "", got & kFoundTaa ? " anti-aliasing," : "", got ? "" : " nothing,", note[0] ? " missing: " : " nothing is missing", note);
        same = got && got == before && !memcmp(at, last, sizeof(at));
    }
    if (!same) { Reject("and its places were not found"); return 0; }
    memcpy(g_at, at, sizeof(g_at)); g_parts = got;
    for (int p = 0; p < kGamePlaces; p += 4) {
        char line[240]; int w = 0;
        for (int k = p; k < p + 4 && k < kGamePlaces; ++k) { const int n = snprintf(line + w, sizeof(line) - w, "  %s %#x", GamePlaceName(k), g_at[k]); if (n > 0 && n < (int)sizeof(line) - w) w += n; }
        Log("   %s", line);
    }
    const int tries = AdaptTries(-1); // 1, 2: bad starts in a row; 3: after them one without the mod; 4: the try after that was a bad one too
    if (tries == 2) { AdaptTries(3); Reject("and the last two starts with the places found did not go well", 1); return 0; }
    if (tries > 3) { Reject("and none of three starts with the places found went well", 2); return 0; }
    g_found = true;
    return 0;
}

static bool CheckBuild()
{
    if (const int s = g_buildState) return s > 0;
    { wchar_t ev[4]; if (DevEnv(L"RELINK_TEST_BUILD_MISMATCH", ev, 4) && ev[0] == L'1') { Reject("as a test (RELINK_TEST_BUILD_MISMATCH)"); return false; } }
    if (g_searching) return false;
    uint8_t* base = GameBase(); if (!base) return false;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->OptionalHeader.SizeOfImage < 0x4000000) { g_buildState = kBuildNotGame; Log("not the game executable: no render scale"); return false; } // the game's is twice as large
    static const uint8_t xchgInternal[] = { 0x87, 0x0D, 0xAB, 0x19, 0x5A, 0x06 }; // 0x6ceabf: xchg [0x6c70470], ecx
    static const uint8_t readInternal[] = { 0x8B, 0x0D, 0x0A, 0x9E, 0x5B, 0x06 }; // 0x6b6660: mov ecx, [0x6c70470]
    wchar_t ev[4]; const bool pretend = DevEnv(L"RELINK_TEST_SEARCH", ev, 4) && ev[0] == L'1'; // the known build is treated like another one
    static int tries = 0; // the code may still be encrypted by the DRM stub right after start
    if (!pretend && nt->FileHeader.TimeDateStamp == kKnownStamp && nt->OptionalHeader.SizeOfImage >= 0x7200000 && ++tries < 1000) {
        if (memcmp(base + 0x6ceabf, xchgInternal, 6) != 0 || memcmp(base + 0x6b6660, readInternal, 6) != 0) return false;
        memcpy(g_at, kKnownPlaces, sizeof(g_at)); g_parts = kFoundSizes | kFoundCamera | kFoundTaa;
        g_buildState = kBuildKnown; Log("game build signature OK (26700131 layout)");
        return true;
    }
    g_searching = true;
    if (HANDLE t = CreateThread(nullptr, 0, SearchThread, nullptr, 0, nullptr)) CloseHandle(t); else Reject("and no thread to search it");
    return false;
}
static bool BuildOff() { return g_buildState == kBuildRejected || (g_searching && g_buildState == kBuildUnknown); }
static bool BuildSearched() { return g_buildState == kBuildFound; }

static volatile int32_t* ActiveEntry() // of the settings table
{
    const uint32_t idx = (uint32_t)*GameI32(GP_index);
    return idx < 6 ? (volatile int32_t*)(GameBase() + g_at[GP_table] + idx * g_at[GP_entrySize]) : nullptr;
}
// The same, but nullptr when it does not look like one (only checked in a build the mod had to search).
static volatile int32_t* DisplayEntry()
{
    volatile int32_t* e = ActiveEntry(); if (!e || g_buildState == kBuildKnown) return e;
    const int iw = e[g_at[GP_entryInternalW] / 4], ih = e[g_at[GP_entryInternalH] / 4], ow = e[g_at[GP_entryOutputW] / 4], oh = e[g_at[GP_entryOutputH] / 4];
    if (ow < 320 || oh < 200 || ow > 16384 || oh > 16384 || iw < 64 || ih < 64 || iw > ow || ih > oh) return nullptr;
    return *GameI32(GP_outputW) == ow && *GameI32(GP_outputH) == oh ? e : nullptr;
}
static bool NoOutput() // minimised: the table itself says that there is nothing to draw for
{
    volatile int32_t* e = ActiveEntry(); return e && !e[g_at[GP_entryOutputW] / 4] && !e[g_at[GP_entryOutputH] / 4];
}

// Another build: the size the scene is drawn at is known without any place in the exe, from the TAA draw's viewport. Recording thread.
static void SeeTaaDraw(ID3D11DeviceContext* ctx)
{
    const bool found = g_found.load(std::memory_order_acquire); const uint32_t asked = g_asked.load(std::memory_order_relaxed);
    if (!found && !asked) return;
    D3D11_VIEWPORT vp[1] = {}; UINT n = 1; ctx->RSGetViewports(&n, vp);
    if (!n || vp[0].Width <= 0) return;
    const int w = (int)vp[0].Width, h = (int)vp[0].Height;
    const bool said = *GameI32(GP_renderW) == w && *GameI32(GP_renderH) == h;
    if (found) { ++(said ? g_proofGood : g_proofBad); return; }
    const bool there = asked == ((uint32_t)w << 16 | (uint32_t)h);
    const bool copied = *GameI32(GP_internalW) == w && *GameI32(GP_internalH) == h; // by the game: here the mod only writes to the table
    if (said && there && copied) { ++g_proofGood; if (DlssActive()) ++g_proofWaits; return; }
    // Still at full size: the game does not listen. At the size asked for, but not said so: a wrong place. Any other size counts less:
    // the game has special cases of its own (1280x720, 1024x1024).
    g_proofBad += there || (w == *GameI32(GP_outputW) && h == *GameI32(GP_outputH)) ? 5 : 1;
}

// What the mod has put into the settings table in a build it had to search, to be able to take it back. Monitor thread.
struct Put { volatile int32_t *at, *most; int32_t was, now; }; // most: the output size next to it; was: the last value the game itself had there
static Put g_puts[12]; static int g_nPuts = 0;          // 6 entries of the table with two values each
static void PutSize(volatile int32_t& at, volatile int32_t& most, int32_t v)
{
    if (g_buildState == kBuildFound) {
        int i = 0; while (i < g_nPuts && g_puts[i].at != &at) ++i;
        if (i == g_nPuts) { if (i == 12) return; g_puts[g_nPuts++] = { &at, &most, at, v }; }
        else { if (at != g_puts[i].now) g_puts[i].was = at; g_puts[i].now = v; }
    }
    at = v;
}
static void TakeBack() // the player can have picked a smaller resolution meanwhile; an output size of 0 is none
{
    for (int i = 0; i < g_nPuts; ++i) { const Put& p = g_puts[i]; const int32_t most = *p.most; if (*p.at == p.now) *p.at = most >= 200 && most < p.was ? most : p.was; }
    g_nPuts = 0;
}

// The game does not close its window when the player leaves by its menu: it ends its own process, with code 0. A crash has another code.
static BOOL WINAPI H_TerminateProcess(HANDLE process, UINT code);
static IatHook g_ending = { "kernel32.dll", "TerminateProcess", (void*)&H_TerminateProcess };
static BOOL WINAPI H_TerminateProcess(HANDLE process, UINT code)
{
    if (!code && process == GetCurrentProcess()) Hook_Closing(0);
    return ((BOOL(WINAPI*)(HANDLE, UINT))g_ending.orig)(process, code);
}

// Monitor thread. Before the mod writes anything in a build it had to search: the settings table, its copies and the TAA draws have to
// agree. At full size all these sizes are the same, so there is a second proof: the game has to draw at another size once it is asked for one,
// and the upscaler has to find its place there (its own upscale pass). Otherwise everything is put back and the mod stands down.
static void ProveFound()
{
    static ULONGLONG from = 0, drawn = 0; static const ULONGLONG test = [] { wchar_t ev[8]; return DevEnv(L"RELINK_TEST_ADAPTMS", ev, 8) ? _wtoi(ev) : 0; }(), well = test ? test : 180000, unsure = test ? 12 * test : 120000;
    const ULONGLONG trouble = g_ownTrouble, now = GetTickCount64(), began = g_startAt;
    if (g_buildState == kBuildFound && began && now - began > well && !g_asked) { g_startAt = 0; g_start = 1; AdaptTries(0); Log("the game has been running with the places found for %llu seconds: all is well", (now - began) / 1000); }
    const bool ready = DlssActive() && now - trouble > 2000; static bool noPlace = false; // the game follows, but no upscaler has shown its place: none is wanted, or the chosen one cannot run here
    if (noPlace && ready) noPlace = g_follows = false; // now one is there: the second proof once more
    const int good = g_proofGood, bad = g_proofBad, some = g_jitCount[1], none = g_jitCount[0]; // pictures with a known jitter, and without. Read in this order: CountJitter forgets the old ones first
    if (g_buildState == kBuildFound && g_asked) {
        const bool up = g_proofUp >= 30;
        static int lost = 0; lost = DisplayEntry() || NoOutput() ? 0 : lost + 1; // for a second: what the mod wrote has changed something else
        const char* no = lost >= 34 ? "and its settings table does not behave like the real one" : bad >= 3000 ? "and the game does not draw at the size it is asked for" : ready && !up && g_proofWaits >= 600 + (some ? 0 : none) ? "and the upscaler does not find its place in it" : nullptr; // pictures without a jitter while nobody has known one: see below
        if (good >= 30 && (up || (!ready && good >= 600))) { noPlace = !up; g_follows = true; g_asked = 0; Log("the game draws at the size it is asked for%s", up ? ", and the upscaler has its place" : ""); }
        else if (no) { g_asked = 0; Reject(no); TakeBack(); AdaptTries(g_start); }
    }
    // At full size too: the game shifts its pictures by a part of a pixel, and an upscaler that is not told by how much makes them soft.
    if (g_buildState == kBuildFound && none >= (some ? 600 : 1800) && none / 10 > some) { g_asked = 0; Reject("and the jitter of its pictures was not found"); TakeBack(); AdaptTries(g_start); }
    if (!g_found || g_buildState) return;
    if (!from) from = now;
    if (!drawn && good + bad) drawn = now;
    static int calm = 0;
    volatile int32_t* e = DisplayEntry();
    const bool agree = e && *GameI32(GP_internalW) == e[g_at[GP_entryInternalW] / 4] && *GameI32(GP_internalH) == e[g_at[GP_entryInternalH] / 4];
    calm = agree ? calm + 1 : 0;
    if (good >= 30 && good >= 10 * bad && calm >= 10) {
        g_start = AdaptTries(-1) + 1;
        if (!AdaptTries(g_start)) { g_start = 1; Reject("and relink_hook.update cannot be written, which counts the starts that do not go well"); return; }
        g_startAt = now; g_found = false; g_proofGood = 0; g_proofBad = 0; g_buildState = kBuildFound; PatchExeIat(g_ending);
        Log("the places found behave like the real ones (%d TAA draws at the size they say, %d not): the mod has adapted itself to this build", good, bad);
    } else if (bad >= 600 && good < 10 * bad) Reject("and the places found do not behave like the real ones");
    else if (!g_unsure && !g_wrapped && now - (drawn ? drawn : from) > (drawn ? unsure : 5 * unsure)) { // the first start after an update can prepare its shaders for minutes. The menu shows the red line, but it goes on trying
        g_unsure = true;
        Log("another build of the game: no proof yet that the places found are right (%d TAA draws at the size they say, %d not; the settings table %s). Upscaling stays off until there is one.",
            good, bad, !e ? "does not look like one" : agree ? "fits" : "does not fit its copies");
    }
}

static void RenderScaleTick()
{
    if (!CheckBuild()) return;
    static bool touched = false; static double last = -1; static int logs = 0;
    const double scale = g_wrapped ? 1.0 : Overlay_RenderScale(); // wrapped D3D11: no upscaler, so native resolution
    const bool native = scale >= 0.999;
    if (scale != last) { Log("render scale setting -> %.1f%%", scale * 100); last = scale; logs = 0; }
    if (native && !touched) return; // never modified: leave the engine alone
    volatile int32_t* e = DisplayEntry();
    if (!e) return;
    volatile int32_t &entryW = e[g_at[GP_entryInternalW] / 4], &entryH = e[g_at[GP_entryInternalH] / 4], &intW = *GameI32(GP_internalW), &intH = *GameI32(GP_internalH);
    const int outW = e[g_at[GP_entryOutputW] / 4], outH = e[g_at[GP_entryOutputH] / 4];
    if (outW <= 0 || outH <= 0) return;
    const bool up = Overlay_Upscaler() == kUpXeSS;
    const int w = RenderPx(outW, scale, up), h = RenderPx(outH, scale, up);
    if (g_buildState == kBuildFound && !g_follows) { // see ProveFound
        if (!g_asked) {
            g_proofGood = 0; g_proofBad = 0; g_proofWaits = 0; g_proofUp = 0;
            if (!native && !g_startAt) { g_startAt = GetTickCount64(); AdaptTries(g_start); } // started at full size, the first other size comes now
        }
        g_asked = native ? 0 : (uint32_t)w << 16 | (uint32_t)h;
    }
    if (!native) touched = true;
    else if (entryW == w && entryH == h && intW == w && intH == h) { touched = false; return; }
    if (entryW != w || entryH != h) {
        if (logs++ < 20) Log("render scale: config entry %u internal %dx%d -> %dx%d (output %dx%d)", (unsigned)*GameI32(GP_index), entryW, entryH, w, h, outW, outH);
#ifdef RELINK_DEV
        { char sz[64]; snprintf(sz, sizeof(sz), "%dx%d -> %dx%d", entryW, entryH, w, h); StepTrace_Mark(sz); }
#endif
        PutSize(entryW, e[g_at[GP_entryOutputW] / 4], w); PutSize(entryH, e[g_at[GP_entryOutputH] / 4], h);
    }
    // The game copies the active entry into these globals on every pass of its main loop. The mod does not wait for that, except in a
    // build it had to search: that the copies follow on their own is part of the proof there (SeeTaaDraw).
    if (g_buildState == kBuildKnown && *GameI32(GP_outputW) == outW && *GameI32(GP_outputH) == outH && (intW != w || intH != h)) {
        if (logs++ < 20) Log("render scale: internal globals %dx%d -> %dx%d", intW, intH, w, h);
        intW = w; intH = h;
    }
}

// ---------------------------------------------------------------- jitter: engine per-frame TAA function
// 0x21addf0 (only called through the pointer at .rdata 0x620e1a0) picks i = [0x71385d0] & 63, stores it in
// [this+0x24] and writes table[i] to the camera; [0x6ef8818] is 1 for the one frame after a history reset.
// Camera render size. The projection builder 0x75e410 converts the pixel jitter to NDC with the camera's own
// render size (0x75ef0e: jitter * tanHalf*aspect / (int[cam+0x998] * 0.5); height +0x99c). The engine copies
// that size from the render-size globals only when a camera is claimed (0x69f390) or on a scene-mode change
// (0x2251e0, cameras with [cam+0x9dc] == 0), so after an in-game resolution/quality change the jitter keeps the
// old scale. This refreshes the active camera (0x21ade16: [0x5575460 + [0x711a380]*8] + 0x60) the same way
// 0x2251e0 does: size from 0x6c70468/6c (0x400 when [[0x712bef0]+0x65] & 1), aspect at +0x9d0, dirty +0x9de.
// (Addresses in this comment: build 26700131. The code uses g_at.)
static void CamSizeSync()
{
    if (!(g_parts & kFoundCamera)) return;
    auto base = GameBase();
    const uint32_t mode = *(volatile uint32_t*)(base + g_at[GP_camMode]);
    if (mode > 0xb) return;
    uint8_t* holder = *(uint8_t* volatile*)(base + g_at[GP_camHolders] + mode * 8);
    if (!holder) return;
    uint8_t* cam = *(uint8_t* volatile*)(holder + g_at[GP_holderCam]);
    if (!cam || cam[g_at[GP_camOwnSize]]) return; // the engine leaves cameras with their own size alone too
    const uint8_t* flags = *(uint8_t* volatile*)(base + g_at[GP_flags]);
    const bool fixed1024 = flags && (flags[g_at[GP_flags1024]] & 1);
    if (fixed1024 && g_buildState != kBuildKnown) return; // the game does that itself; were it the wrong bit, the picture would be spoilt
    int w = fixed1024 ? 0x400 : *GameI32(GP_renderW), h = fixed1024 ? 0x400 : *GameI32(GP_renderH);
    volatile int32_t &cw = *(volatile int32_t*)(cam + g_at[GP_camW]), &ch = *(volatile int32_t*)(cam + g_at[GP_camH]);
    static int putW = 0, putH = 0; // the size the mod has given a camera
    if (g_buildState <= 0) { // it has stood down: only that one goes, for the size that is in the table again
        volatile int32_t* e = cw == putW && ch == putH ? DisplayEntry() : nullptr; if (!e) return;
        w = e[g_at[GP_entryInternalW] / 4]; h = e[g_at[GP_entryInternalH] / 4];
    }
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return;
    volatile float& aspect = *(volatile float*)(cam + g_at[GP_camAspect]);
    const bool camera = cw >= 16 && ch >= 16 && cw <= 16384 && ch <= 16384 && fabsf(aspect * (float)ch - (float)cw) < 0.02f * (float)cw; // looks like one
    if (!camera || cam[g_at[GP_camDirty]] > 1) { ++g_nCamOdd; if (g_buildState != kBuildKnown) return; }
    ++g_nCamSizeSync;
    if (cw == w && ch == h) return;
    static int logs = 0;
    if (logs++ < 40) Log("camera render size %dx%d -> %dx%d (jitter scale fix)", cw, ch, w, h);
    cw = putW = w; ch = putH = h;
    aspect = (float)w / (float)h;
    cam[g_at[GP_camDirty]] = 1;
    ++g_nCamSizeFixed;
}

using TransFn = uint64_t(*)(void*, void*, void*, void*); // it has two arguments; another build could give it more
static TransFn g_origTrans = nullptr;
static uint64_t H_TaaTrans(void* self, void* arg, void* arg3, void* arg4)
{
    const bool withdrawn = g_buildState <= 0; // then only the camera gets its size back
    if (!withdrawn || g_nCamSizeFixed) __try { CamSizeSync(); } __except (EXCEPTION_EXECUTE_HANDLER) {
        static int n = 0; if (n++ < 5) Log("camera size sync: fault");
        if (g_buildState != kBuildKnown) g_parts &= ~(unsigned)kFoundCamera; // a wrong place after all: without that part from now on
    }
    // what the engine's own reset request 0x69ffe0 does; the call below turns it into the one-frame flag 0x6ef8818
    if (withdrawn) return g_origTrans(self, arg, arg3, arg4);
    // Another build: the function counts the request down and puts what is left into the flag. So after every call both are the same, 0 or 1;
    // before that has been seen often enough, with a reset of the game's own among them, the mod does not write to the one, and it
    // believes the other only when both are 1.
    const bool known = g_buildState == kBuildKnown;
    static int fits = 0, odd = 0; static bool seen = false; const bool proven = known || (seen && fits >= 10 * odd);
    if (proven && g_wantTaaReset.exchange(false) && (known || (uint32_t)*GameI32(GP_resetRequest) <= 2)) { *GameI32(GP_resetRequest) = 2; static int logs = 0; if (logs++ < 10) Log("skip_game_passes: the game's TAA takes over, its history is reset"); }
    uint64_t r = g_origTrans(self, arg, arg3, arg4);
    int idx = *((uint8_t*)self + g_at[GP_taaIndex]) & 63;
    g_jitIdx = idx;
    bool reset = *GameI32(GP_resetFlag) != 0;
    if (!known) {
        const int left = *GameI32(GP_resetRequest), now = *GameI32(GP_resetFlag);
        if (left == now && (uint32_t)left <= 1) ++fits; else if (left != 2 || now != 2) ++odd; // both 2: as at the start, the game's anti-aliasing is off
        static int run = 0; run = reset ? run + 1 : 0;
        reset = left == 1 && now == 1 && fits >= 30 && fits >= 10 * odd && run <= 8; // it is only set for one frame
        seen |= reset;
    }
    uint64_t n = ++g_nTrans;
    if (reset) { g_resetPending = true; g_resetN = n; g_resetIdx = idx; ++g_nResetEngine; }
    if (n <= 8 || (reset && n < 100000)) LogDev("DLSS seq: per-frame TAA function #%llu on thread %lu, jitter index %d%s", n, GetCurrentThreadId(), idx, reset ? ", history reset" : "");
    return r;
}

static void InstallTransHook()
{
    static bool done = false;
    if (done || g_buildState <= 0) return;
    done = true;
    if (!(g_parts & kFoundTaa)) { Log("jitter hook: the per-frame TAA function was not found in this build - the jitter comes from the camera data only"); return; }
    auto base = GameBase();
    void** slot = (void**)(base + g_at[GP_taaSlot]);
    if (*slot != base + g_at[GP_taaFn]) { Log("jitter hook: pointer at %#x is %p, expected %p - DLSS jitter disabled", g_at[GP_taaSlot], *slot, base + g_at[GP_taaFn]); return; }
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) { Log("jitter hook: VirtualProtect failed"); return; }
    g_origTrans = (TransFn)*slot;
    InterlockedExchangePointer(slot, (void*)&H_TaaTrans);
    VirtualProtect(slot, sizeof(void*), old, &old);
    Log("jitter hook: per-frame TAA function %#x hooked through %#x", g_at[GP_taaFn], g_at[GP_taaSlot]);
}

// Monitor thread: everything that works with the places. In a build the mod had to search, a fault means that one of them was wrong after all.
static void PlacesTick()
{
    __try { RenderScaleTick(); InstallTransHook(); ProveFound(); }
    __except (g_buildState == kBuildKnown ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_EXECUTE_HANDLER) {
        const bool began = g_buildState == kBuildFound;
        g_asked = 0; Reject("and the places found could not be read");
        if (began) { __try { TakeBack(); } __except (EXCEPTION_EXECUTE_HANDLER) { g_nPuts = 0; } AdaptTries(g_start); }
    }
}

void Hook_ForgetTries() { if (g_buildState == kBuildRejected) { AdaptTries(0); if (g_offFor == 2) g_offFor = 1; } }
unsigned Hook_KnownBuild() { return kKnownStamp; }
void Hook_UpscalerCannot() { g_ownTrouble = GetTickCount64(); }
bool Hook_CameraFollows() { return g_buildState != kBuildFound || ((g_parts & kFoundCamera) && (g_parts & kFoundTaa)); } // CamSizeSync runs in the TAA function
void Hook_Closing([[maybe_unused]] unsigned message) // the player closes the game: no bad start. 0: the game ends itself
{
    LogDev("the game is being closed (window message %#x)", message);
    if (g_buildState == kBuildFound && g_startAt.exchange(0)) AdaptTries(0);
}

void Hook_GetStatus(HookStatus* s)
{
    s->buildOk = g_buildState > 0;
    s->buildRejected = g_buildState == kBuildRejected || (g_buildState == kBuildUnknown && g_unsure); s->buildFound = g_buildState == kBuildFound;
    s->buildOff = g_buildState == kBuildRejected ? g_offFor : 0; s->buildChecking = g_buildState == kBuildUnknown && g_searching && !g_unsure && !g_wrapped;
    s->exeStamp = s->exeSize = 0;
    if (g_buildState != kBuildKnown && g_buildState != kBuildNotGame) if (const uint8_t* b = GameBase()) { const auto nt = (const IMAGE_NT_HEADERS*)(b + ((const IMAGE_DOS_HEADER*)b)->e_lfanew); s->exeStamp = nt->FileHeader.TimeDateStamp; s->exeSize = nt->OptionalHeader.SizeOfImage; }
    s->wrapped = g_wrapped;
    wcscpy_s(s->wrapper, g_wrapperName);
    wcscpy_s(s->under, g_underName);
    if (s->buildOk) {
        s->renderW = *GameI32(GP_renderW); s->renderH = *GameI32(GP_renderH);
        s->outputW = *GameI32(GP_outputW); s->outputH = *GameI32(GP_outputH);
    }
    s->taaDraws = g_nTaa.load();
    s->offActive = GetTickCount64() - g_offTick.load() < 500;
    wcscpy_s(s->adapter, g_adapterName);
}

// ---------------------------------------------------------------- comparison screenshots ([menu] screenshot_key)
// Same view, no HUD, at the output resolution: the game's TAA at native resolution, the game's own upscaling at the
// render scale of the menu's quality level, then DLSS and FSR at that level. Written to relink_shots\ as PNG.

// DDS written by WriteDDS (DX10 header) -> 24-bit PNG through WIC. Returns false for formats it does not convert.
static bool DdsToPng(const wchar_t* dds, const wchar_t* png)
{
    HANDLE f = CreateFileW(dds, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{}; GetFileSizeEx(f, &sz);
    std::vector<uint8_t> b((size_t)sz.QuadPart);
    DWORD rd = 0; const bool okr = ReadFile(f, b.data(), (DWORD)b.size(), &rd, nullptr) && rd == b.size();
    CloseHandle(f);
    if (!okr || b.size() < 148 || memcmp(b.data(), "DDS ", 4) != 0) return false;
    uint32_t h, w; memcpy(&h, &b[12], 4); memcpy(&w, &b[16], 4);
    const bool dx10 = memcmp(&b[84], "DX10", 4) == 0;
    uint32_t fmt = 0; if (dx10) memcpy(&fmt, &b[128], 4);
    const size_t off = dx10 ? 148 : 128;
    if (!dx10 || w == 0 || h == 0 || w > 16384 || h > 16384 || b.size() < off + (uint64_t)w * h * 4) return false; // w*h*4 <= 2^30: no overflow
    const uint8_t* px = &b[off];
    std::vector<uint8_t> bgr((size_t)w * h * 3);
    for (size_t i = 0, n = (size_t)w * h; i < n; ++i) {
        const uint8_t* q = px + i * 4; uint8_t* o = &bgr[i * 3];
        switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            o[0] = q[2]; o[1] = q[1]; o[2] = q[0]; break;
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            o[0] = q[0]; o[1] = q[1]; o[2] = q[2]; break;
        case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS: {
            uint32_t v; memcpy(&v, q, 4);
            o[2] = (uint8_t)(((v >> 0) & 1023) >> 2); o[1] = (uint8_t)(((v >> 10) & 1023) >> 2); o[0] = (uint8_t)(((v >> 20) & 1023) >> 2); break; }
        default: return false;
        }
    }
    static bool com = false;
    if (!com) { HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED); com = SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE; }
    IWICImagingFactory* fac = nullptr; IWICStream* st = nullptr; IWICBitmapEncoder* enc = nullptr; IWICBitmapFrameEncode* fr = nullptr;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac)))
           && SUCCEEDED(fac->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(png, GENERIC_WRITE))
           && SUCCEEDED(fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache))
           && SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(w, h));
    if (ok) {
        WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
        ok = SUCCEEDED(fr->SetPixelFormat(&pf)) && IsEqualGUID(pf, GUID_WICPixelFormat24bppBGR)
          && SUCCEEDED(fr->WritePixels(h, w * 3, (UINT)bgr.size(), bgr.data())) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
    }
    if (fr) fr->Release(); if (enc) enc->Release(); if (st) st->Release(); if (fac) fac->Release();
    return ok;
}

static std::atomic<bool> g_seqBusy{ false };         // screenshots or F9 running (one at a time)

// Camera of the captures in g_abCam: true when they all match (moved < 0.05, turned < 0.5 deg).
static bool ViewsMatch(int n, float* dmax, float* amax)
{
    *dmax = 0; *amax = 0;
    if (g_nAbCam < n || n < 1) return false;
    bool cams = g_abCam[0].cam;
    for (int a = 1; a < n; ++a) {
        cams &= g_abCam[a].cam;
        float dd = 0, dot = 0;
        for (int c = 0; c < 3; ++c) { const float x = g_abCam[a].pos[c] - g_abCam[0].pos[c]; dd += x * x; dot += g_abCam[a].fwd[c] * g_abCam[0].fwd[c]; }
        const float ang = acosf(dot > 1 ? 1 : dot < -1 ? -1 : dot) * 57.2958f;
        if (sqrtf(dd) > *dmax) *dmax = sqrtf(dd);
        if (ang > *amax) *amax = ang;
    }
    return cams && *dmax < 0.05f && *amax < 0.5f;
}

// relink_shots\index.txt (also with Shift) or all__index.txt (with Ctrl): one line per image with what was really
// running when it was taken (engine sizes, the upscaler's own status line: model / preset, FSR version...), so
// captions and comparison pages can be written from facts instead of from the file names
static wchar_t g_shotIdx[MAX_PATH];
static void ShotIndex(const char* fmt, ...)
{
    if (!g_shotIdx[0]) return;
    FILE* f = _wfsopen(g_shotIdx, L"a", _SH_DENYNO);
    if (!f) return;
    va_list a; va_start(a, fmt); vfprintf(f, fmt, a); va_end(a);
    fputc('\n', f); fclose(f);
}

static bool GameInFront() { DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid); return pid == GetCurrentProcessId(); }

static void ShotsTick()
{
    // sharp / mip / af: temporary DLSS sharpening %, mip bias on/off, 16x filtering on/off (-1 = the menu setting)
    // preset: temporary DLSS preset (ini index 0..6, -1 = the menu setting)
    struct Step { int up; int level; int taaPct; char tag[64]; int sharp = -1, mip = -1, af = -1, preset = -1; char info[320] = ""; };
    static Step steps[64]; static int nSteps = 0, step = -1, done = 0; static ULONGLONG t = 0; static bool prev = false;
    auto apply = [](const Step& n) { Overlay_ForceExtras(n.sharp, n.mip, n.af); Overlay_ForceDlssPreset(n.preset); Overlay_ForceUpscaler(n.up, n.level, n.taaPct); };
    static const char* const kLvl[] = { "native", "quality", "balanced", "performance", "ultra_performance" };
    const ULONGLONG now = GetTickCount64();
    const char* key = "(test)"; const int vk = Overlay_ShotKey(&key);
    bool k = vk && (GetAsyncKeyState(vk) & 0x8000) != 0 && GameInFront();
    static bool autoEvery = false;
    { // test program: RELINK_HOOK_AUTOSHOTS=1 starts the sequence once, after 40 TAA draws, =2 the one with Ctrl; RELINK_TEST_SHOTKEY=<virtual key> presses that key then
        static bool autoDone = false; wchar_t ev[8];
        if (!autoDone && g_nTaa.load() >= 40) {
            autoDone = true;
            if (DevEnv(L"RELINK_HOOK_AUTOSHOTS", ev, 8) && (ev[0] == L'1' || ev[0] == L'2')) k = true, prev = false, autoEvery = ev[0] == L'2';
            if (DevEnv(L"RELINK_TEST_SHOTKEY", ev, 8)) { k = vk && _wtoi(ev) == vk; prev = false; Log("test: key %d pressed, the screenshot key is %d", _wtoi(ev), vk); }
        }
    }
    if (k && !prev && step < 0) {
        if (g_seqBusy.exchange(true)) Log("%s: another capture sequence is running", key);
        else {
            // with Shift: the full set, every image with the same fixed extras (sharpening off, mip bias on, the game's
            // filtering) plus one image per extra, so each pair differs in one thing only
            const bool full = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            // with Ctrl: everything, for the comparison viewer: every level of the game's own upscaling, DLSS with each
            // model preset, FSR and XeSS; extras fixed as with Shift. Tags: all__<upscaler>__<level>__<render %>__<variant>
            const bool every = autoEvery || (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0; autoEvery = false;
            const int L = Overlay_MenuQualityLevel();
            const int pct = (int)(Overlay_LevelScale(kUpDLSS, L) * 100.0 + 0.5);
            nSteps = 0;
            if (every) {
                static const char* const kLv[] = { "native", "quality", "balanced", "performance", "ultra_performance" };
                static const int kPre[6] = { 6, 5, 1, 2, 4, 3 };   // CNN E, F, Transformer K, J, Transformer 2 M, L
                static const char* const kPreName[6] = { "cnn_e", "cnn_f", "transformer_k", "transformer_j", "transformer2_m", "transformer2_l" };
                auto add = [&](int up, int lvl, int taa, int preset, const char* upName, int pct, const char* var) {
                    Step& n = steps[nSteps++]; n = { up, lvl, taa, "" }; n.sharp = 0; n.mip = 1; n.af = 0; n.preset = preset;
                    sprintf_s(n.tag, "all__%s__%s__%d__%s", upName, kLv[lvl], pct, var); };
                for (int l = 0; l < 5; ++l) {
                    const int lp = (int)(Overlay_LevelScale(kUpDLSS, l) * 100.0 + 0.5);
                    add(kUpGameTAA, l, lp, -1, "game", lp, "-"); // level only names the file: the game's TAA uses lp
                }
                for (int l = 0; l < 5; ++l) {
                    const int lp = (int)(Overlay_LevelScale(kUpDLSS, l) * 100.0 + 0.5);
                    for (int p = 0; p < 6; ++p) add(kUpDLSS, l, 100, kPre[p], "dlss", lp, kPreName[p]);
                }
                for (int l = 0; l < 5; ++l) add(kUpFSR, l, 100, -1, "fsr", (int)(Overlay_LevelScale(kUpFSR, l) * 100.0 + 0.5), "-");
                for (int l = 0; l < 5; ++l) add(kUpXeSS, l, 100, -1, "xess", (int)(Overlay_LevelScale(kUpXeSS, l) * 100.0 + 0.5), "-");
            } else {
            steps[nSteps] = { kUpGameTAA, 0, 100, "" }; strcpy_s(steps[nSteps++].tag, "1_game_taa_native");
            if (pct < 100) { steps[nSteps] = { kUpGameTAA, 0, pct, "" }; sprintf_s(steps[nSteps++].tag, "2_game_upscaling_%d_percent", pct); }
            steps[nSteps] = { kUpDLSS, L, 100, "" }; sprintf_s(steps[nSteps++].tag, "3_dlss_%s", L == kDlssDLAA ? "dlaa" : kLvl[L]);
            steps[nSteps] = { kUpFSR, L, 100, "" }; sprintf_s(steps[nSteps++].tag, "4_fsr_%s", L == kDlssDLAA ? "native_aa" : kLvl[L]);
            { const int xp = (int)(Overlay_LevelScale(kUpXeSS, L) * 100.0 + 0.5); // XeSS names its levels differently: tagged by render scale
              steps[nSteps] = { kUpXeSS, L, 100, "" };
              if (xp >= 100) strcpy_s(steps[nSteps++].tag, "5_xess_native_aa"); else sprintf_s(steps[nSteps++].tag, "5_xess_%d_percent", xp); }
            if (full) {
                for (int i = 0; i < nSteps; ++i) { steps[i].sharp = 0; steps[i].mip = 1; steps[i].af = 0; }
                const char* lv = L == kDlssDLAA ? "dlaa" : kLvl[L];
                steps[nSteps] = { kUpDLSS, L, 100, "" }; steps[nSteps].sharp = 50; steps[nSteps].mip = 1; steps[nSteps].af = 0; sprintf_s(steps[nSteps++].tag, "6_dlss_%s_sharpening_50", lv);
                steps[nSteps] = { kUpDLSS, L, 100, "" }; steps[nSteps].sharp = 100; steps[nSteps].mip = 1; steps[nSteps].af = 0; sprintf_s(steps[nSteps++].tag, "7_dlss_%s_sharpening_100", lv);
                steps[nSteps] = { kUpDLSS, L, 100, "" }; steps[nSteps].sharp = 0; steps[nSteps].mip = 0; steps[nSteps].af = 0; sprintf_s(steps[nSteps++].tag, "8_dlss_%s_mip_bias_off", lv);
                steps[nSteps] = { kUpDLSS, L, 100, "" }; steps[nSteps].sharp = 0; steps[nSteps].mip = 1; steps[nSteps].af = 1; sprintf_s(steps[nSteps++].tag, "9_dlss_%s_anisotropic_16x", lv);
            }
            }
            g_imgShots = true; g_nAbCam = 0; done = 0; step = 0; t = now;
            { wchar_t dir[MAX_PATH]; swprintf_s(dir, L"%s\\relink_shots", g_dir); CreateDirectoryW(dir, nullptr);
              swprintf_s(g_shotIdx, L"%s\\%s", dir, every ? L"all__index.txt" : L"index.txt");
              if (FILE* f = _wfsopen(g_shotIdx, L"w", _SH_DENYNO)) fclose(f); // a new list for each run
              SYSTEMTIME st; GetLocalTime(&st); HookStatus hs{}; Hook_GetStatus(&hs);
              ShotIndex("relink_hook %s, %s, %04d-%02d-%02d %02d:%02d:%02d\nGPU: %ls\n"
                        "One line per image: file | what the game engine rendered | the upscaler's own status when the image was taken.\n",
                        RELINK_VERSION, every ? "every upscaler, level and DLSS preset" : full ? "every upscaler, sharpening, textures" : "every upscaler",
                        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, hs.adapter[0] ? hs.adapter : L"(not known yet)"); }
            apply(steps[0]);
            if (every) Log("Ctrl+%s -> every upscaler, level and DLSS preset (%d images, ~%d min): keep the camera still; "
                           "the game's Photo Mode (Esc, then Tab) also freezes characters and effects", key, nSteps, (nSteps * 4 + 59) / 60);
            else Log(full ? "Shift+%s -> full comparison set (%d images, %s level, ~%d s): keep the camera still" : "%s -> comparison screenshots (%d images, %s level, ~%d s): keep the camera still", key, nSteps, kLvl[L], nSteps * 4 + 2);
        }
    }
    prev = k;
    if (step < 0) return;
    const int i = step / 2;
    const Step& s = steps[i];
    if (step % 2 == 0) {
        if (now - t > 3500) { // settled: history accumulated, targets reallocated
            if (s.up != kUpGameTAA && !DlssActive()) { Log("screenshot '%s': %s is not running on this system - skipped", s.tag, s.up == kUpDLSS ? "DLSS" : s.up == kUpFSR ? "FSR" : "XeSS");
                                                       ShotIndex("%s | skipped: %s is not running on this system", s.tag, s.up == kUpDLSS ? "DLSS" : s.up == kUpFSR ? "FSR" : "XeSS"); step += 2; t = now; }
            else {
                ImgRequest(s.tag);
                if (s.up == kUpGameTAA) g_snapWant = true;
                { HookStatus hs{}; Hook_GetStatus(&hs); char st[240] = "the game's own TAA";
                  if (s.up == kUpDLSS) Dlss_GetStatus(st, sizeof(st)); else if (s.up == kUpFSR) Fsr_GetStatus(st, sizeof(st));
                  else if (s.up == kUpXeSS) Xess_GetStatus(st, sizeof(st));
                  snprintf(steps[i].info, sizeof(steps[i].info), "engine renders %d x %d -> %d x %d | %s", hs.renderW, hs.renderH, hs.outputW, hs.outputH, st); }
                ++step; t = now;
            }
            if (step / 2 < nSteps && step % 2 == 0) apply(steps[step / 2]);
        }
    } else if (g_imgState.load() == 0 || now - t > 4000) {
        g_snapWant = false;
        if (g_imgState.load() != 0) { Log("screenshot '%s': no image within 4 s (state %d) - skipped", s.tag, g_imgState.load()); ShotIndex("%s | skipped: no image within 4 s", s.tag); g_imgState = 0; }
        else {
            wchar_t dds[MAX_PATH], png[MAX_PATH];
            swprintf_s(dds, L"%s\\relink_shots\\%S.dds", g_dir, s.tag); swprintf_s(png, L"%s\\relink_shots\\%S.png", g_dir, s.tag);
            if (DdsToPng(dds, png)) { DeleteFileW(dds); ++done; Log("screenshot '%s': saved as PNG", s.tag); ShotIndex("%s.png | %s", s.tag, s.info); }
            else { ++done; Log("screenshot '%s': kept as DDS (PNG conversion not available for this format)", s.tag); ShotIndex("%s.dds | %s", s.tag, s.info); }
        }
        ++step; t = now;
        if (step / 2 < nSteps) apply(steps[step / 2]);
    }
    if (step / 2 >= nSteps) {
        Overlay_ForceUpscaler(-1, 0, 100); Overlay_ForceExtras(-1, -1, -1); Overlay_ForceDlssPreset(-1); g_imgShots = false; step = -1;
        float dm, am; const bool same = ViewsMatch(g_nAbCam, &dm, &am);
        bool known = g_nAbCam >= 2;
        for (int c = 0; c < g_nAbCam; ++c) known &= g_abCam[c].cam;
        Log("comparison screenshots done: %d images in relink_shots\\ (upscaler back to the menu setting); %s (moved %.3f, turned %.2f deg)", done,
            !known ? "camera position not known - not checked" : same ? "the views match - images comparable" : "CAMERA MOVED between images - take them again with the camera still", dm, am);
        ShotIndex("\n%d images. Camera: %s (moved %.3f, turned %.2f deg).", done,
                  !known ? "position not known, not checked" : same ? "the views match" : "MOVED between images", dm, am);
        if (const int drv = Dlss_DriverOverridePreset())
            ShotIndex("NVIDIA app DLSS override: the driver forced preset %c, so every DLSS image shows that preset, whatever its file name says.", drv >= 1 && drv <= 26 ? 'A' + drv - 1 : '?');
        else ShotIndex("NVIDIA app DLSS override: none reported by the driver.");
        g_shotIdx[0] = 0;
        g_seqBusy = false;
    }
}

// ---------------------------------------------------------------- frame-time benchmark (Shift+F9, developer build)
// Cycles the game's TAA at native, DLSS Quality, DLSS Performance, FSR Quality, XeSS Quality and the menu's own
// setting (e.g. automatic resolution), 10 s each, three rounds, so a fight that changes over time is spread evenly
// over the modes. The first 2 s of each stretch (the switch itself; a third of it when shorter) are not counted. Frame times are present to
// present; GPU frame time is the whole-frame timer in autores.cpp. Log lines "benchmark:", summary in relink_bench.txt.
// Test switch: RELINK_TEST_BENCH=<seconds per stretch> starts it at the 30th TAA draw (fake game). A file relink_bench.go
// in the game folder starts it too (optional content: seconds per stretch), for automated runs that can't send Shift+F9.
static void BenchTick()
{
    struct Seg { const char* name; int up, level; };
    static const Seg segs[] = { { "game TAA 100%", kUpGameTAA, 0 }, { "DLSS Quality", kUpDLSS, kDlssQuality }, { "DLSS Performance", kUpDLSS, kDlssPerformance },
                                { "FSR Quality", kUpFSR, kDlssQuality }, { "XeSS Quality", kUpXeSS, kDlssQuality }, { "menu setting", -1, 0 } };
    constexpr int kSegs = sizeof(segs) / sizeof(segs[0]), kRounds = 3;
    struct Acc { double ms = 0, p99 = 0, maxMs = 0, gpu = 0, up = 0; int frames = 0, n = 0, rw = 0, rh = 0; };
    static Acc acc[kSegs];
    static int step = -1; static ULONGLONG t = 0, segMs = 10000; static bool prev = false, counting = false;
    const ULONGLONG now = GetTickCount64();
    const bool k = DevKey(VK_F9) && DevKey(VK_SHIFT);
    bool start = k && !prev;
    prev = k;
    {   static bool autoDone = false; wchar_t ev[8];
        if (!autoDone && g_nTaa.load() >= 30) { autoDone = true; if (DevEnv(L"RELINK_TEST_BENCH", ev, 8) && _wtoi(ev) > 0) { segMs = (ULONGLONG)_wtoi(ev) * 1000; start = true; } } }
#ifdef RELINK_DEV
    {   // or a file relink_bench.go in the game folder (deleted when seen): for automated runs where Shift+F9 can't be sent
        static ULONGLONG lastPoll = 0;
        if (step < 0 && now - lastPoll >= 500) {
            lastPoll = now; wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\relink_bench.go", g_dir);
            if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) {
                FILE* f = nullptr; int sec = 0; // optional content: seconds per stretch
                if (_wfopen_s(&f, p, L"rb") == 0 && f) { if (fscanf_s(f, "%d", &sec) != 1) sec = 0; fclose(f); }
                if (sec >= 3 && sec <= 60) segMs = (ULONGLONG)sec * 1000;
                DeleteFileW(p); start = true; Log("benchmark: started by relink_bench.go");
            }
        } }
#endif
    if (start && step < 0) {
        if (g_seqBusy.exchange(true)) { Log("benchmark: another capture sequence is running"); return; }
        for (auto& a : acc) a = Acc{};
        step = 0; t = now; counting = false;
        Overlay_ForceUpscaler(segs[0].up, segs[0].level, 100);
        Log("benchmark: start, %d modes x %d rounds, %llu s each (%llu s in all)", kSegs, kRounds, segMs / 1000, kSegs * kRounds * segMs / 1000);
        return;
    }
    if (step < 0) return;
    const int seg = step % kSegs, round = step / kSegs;
    if (!counting && now - t >= (segMs / 3 < 2000 ? segMs / 3 : 2000)) { AutoRes_StatsBegin(); counting = true; }
    if (now - t < segMs) return;
    AutoResStats st{}; AutoRes_StatsEnd(&st); counting = false;
    // game TAA runs no upscaler: its reading would be the previous mode's, left over
    const float upMs = Overlay_Upscaler() == kUpGameTAA ? 0.0f : Hook_UpscalerGpuMs();
    const int rw = g_buildState > 0 ? *GameI32(GP_renderW) : 0, rh = g_buildState > 0 ? *GameI32(GP_renderH) : 0;
    Log("benchmark: round %d, %s: %d frames, %.2f ms (%.1f fps), 1%% low %.1f fps (%.2f ms), longest %.1f ms, GPU frame %.2f ms (%d frames), upscaler %.2f ms, render %dx%d",
        round + 1, segs[seg].name, st.frames, st.avgMs, st.avgMs > 0 ? 1000.0 / st.avgMs : 0.0, st.p99Ms > 0 ? 1000.0 / st.p99Ms : 0.0, st.p99Ms, st.maxMs, st.avgGpuMs, st.gpuFrames, upMs, rw, rh);
    if (st.frames > 0) {
        Acc& a = acc[seg];
        a.ms += st.avgMs * st.frames; a.frames += st.frames; a.p99 += st.p99Ms; a.maxMs = st.maxMs > a.maxMs ? st.maxMs : a.maxMs;
        a.gpu += st.avgGpuMs; a.up += upMs; ++a.n; a.rw = rw; a.rh = rh;
    }
    ++step; t = now;
    if (step < kSegs * kRounds) { const Seg& n = segs[step % kSegs]; Overlay_ForceUpscaler(n.up, n.level, 100); return; }
    Overlay_ForceUpscaler(-1, 0, 100); step = -1; g_seqBusy = false;
    char out[4096]; int len = snprintf(out, sizeof(out), "relink_hook %s frame-time benchmark, %d rounds of %llu s per mode (first 2 s of each not counted)\n"
                                                         "mode | frames | average ms (fps) | 1%% low fps | longest ms | GPU frame ms | upscaler ms | last render size\n",
                                       RELINK_VERSION, kRounds, segMs / 1000);
    for (int i = 0; i < kSegs; ++i) {
        const Acc& a = acc[i];
        const double avg = a.frames ? a.ms / a.frames : 0, p99 = a.n ? a.p99 / a.n : 0;
        const int w = snprintf(out + len, sizeof(out) - len, "%s | %d | %.2f (%.1f) | %.1f | %.1f | %.2f | %.2f | %dx%d\n", segs[i].name, a.frames, avg, avg > 0 ? 1000 / avg : 0.0,
                               p99 > 0 ? 1000 / p99 : 0.0, a.maxMs, a.n ? a.gpu / a.n : 0.0, a.n ? a.up / a.n : 0.0, a.rw, a.rh);
        if (w > 0 && len + w < (int)sizeof(out)) len += w;
        Log("benchmark summary: %s: %.2f ms (%.1f fps), 1%% low %.1f fps, GPU frame %.2f ms", segs[i].name, avg, avg > 0 ? 1000 / avg : 0.0, p99 > 0 ? 1000 / p99 : 0.0, a.n ? a.gpu / a.n : 0.0);
    }
    wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\relink_bench.txt", g_dir);
    FILE* f = nullptr;
    if (_wfopen_s(&f, p, L"wb") == 0 && f) { fwrite(out, 1, len, f); fclose(f); Log("benchmark: done, written to relink_bench.txt (back to the menu setting)"); }
    else Log("benchmark: done (relink_bench.txt could not be written)");
}

// ---------------------------------------------------------------- resolution audit sequence (F9)
static void AuditTick()
{
    static const int modes[3] = { kDlssDLAA, kDlssPerformance, kDlssUltraPerf };
    static const char* names[3] = { "dlaa", "performance", "ultraperf" };
    static int step = -1; static ULONGLONG t = 0; static bool prev = false;
    const ULONGLONG now = GetTickCount64();
    const bool k = DevKey(VK_F9) && !DevKey(VK_SHIFT); // Shift+F9: the benchmark
    if (k && !prev && step < 0) {
        if (Overlay_Upscaler() != kUpDLSS || !DlssActive()) Log("F9: the resolution audit needs DLSS selected and running");
        else if (g_seqBusy.exchange(true)) Log("F9: another capture sequence is running");
        else { g_nAbCam = 0; step = 0; t = now; Overlay_ForceDlssMode(modes[0]); Log("F9 -> resolution audit: DLAA, Performance, Ultra Performance (~15 s, keep the camera still)"); }
    }
    prev = k;
    { // test program: RELINK_HOOK_AUTOMAP=1 maps one frame (current mode) at the 30th TAA draw
        static bool done = false;
        if (!done && g_nTaa.load() >= 30) {
            wchar_t ev[8];
            { done = true; if (DevEnv(L"RELINK_HOOK_AUTOMAP", ev, 8) && ev[0] == L'1') { MapRequest("auto"); ImgRequest("auto"); Log("frame map + audit images requested (RELINK_HOOK_AUTOMAP)"); } }
        }
    }
    if (step < 0) return;
    const int i = step / 2;
    if (step % 2 == 0) {
        if (now - t > 3500) { MapRequest(names[i]); ImgRequest(names[i]); Log("resolution audit: capturing '%s'", names[i]); ++step; t = now; }
    } else if ((g_mapState.load() == 0 && g_imgState.load() == 0) || now - t > 5000) {
        if (now - t > 5000) Log("resolution audit '%s': timed out (frame map state %d, image state %d)", names[i], g_mapState.load(), g_imgState.load());
        g_imgState = 0;
        if (i + 1 < 3) { Overlay_ForceDlssMode(modes[i + 1]); ++step; t = now; }
        else {
            Overlay_ForceDlssMode(-1); step = -1; g_seqBusy = false;
            Log("resolution audit done: files in relink_ab\\ (DLSS mode back to the menu setting)");
            float dmax = 0, amax = 0; bool cams = g_nAbCam == 3;
            for (int a = 1; a < g_nAbCam && cams; ++a) {
                cams &= g_abCam[a].cam && g_abCam[0].cam;
                float dd = 0, dot = 0;
                for (int c = 0; c < 3; ++c) { const float x = g_abCam[a].pos[c] - g_abCam[0].pos[c]; dd += x * x; dot += g_abCam[a].fwd[c] * g_abCam[0].fwd[c]; }
                const float ang = acosf(dot > 1 ? 1 : dot < -1 ? -1 : dot) * 57.2958f;
                if (sqrtf(dd) > dmax) dmax = sqrtf(dd);
                if (ang > amax) amax = ang;
            }
            if (!cams) Log("resolution audit: camera not known for every capture - cannot tell whether the views match");
            else if (dmax < 0.05f && amax < 0.5f) Log("resolution audit: the three views match (camera moved %.3f, turned %.2f deg) - images comparable", dmax, amax);
            else Log("resolution audit: CAMERA MOVED between captures (%.2f units, %.1f deg) - images not comparable; press F9 again with the camera still", dmax, amax);
        }
    }
}

// ---------------------------------------------------------------- monitor thread: F10 + status
static DWORD WINAPI MonitorThread(LPVOID)
{
    bool prev = false; ULONGLONG lastReport = GetTickCount64();
    Verify_StartAsync(); // signature checks of the DLSS / FSR DLLs, while the game loads
    for (;;) {
        if (!g_deviceHooked.load()) EnsureIatHook(); // re-arm if the DRM stub rewrote the IAT
        Overlay_TickIatHooks();
        PlacesTick();
        bool key = DevKey(VK_F10) && !DevKey(VK_SHIFT);
#ifdef RELINK_DEV
        { static bool was = false; const bool k = DevKey(VK_F10) && DevKey(VK_SHIFT); // Shift+F10: skip_game_passes on / off without a restart
          if (k && !was) { g_skipFlip = !g_skipFlip; Log("Shift+F10 -> skip_game_passes %s", SkipOn() ? "on" : "off"); }
          was = k; }
#endif
        if (key && !prev) {
            if (g_dumpFrames.load() == 0) { ++g_dumpSet; g_dumpFrames = 3; }
            Log("F10 pressed -> dump set %d requested (TAA draws seen so far: %llu)", g_dumpSet.load(), g_nTaa.load());
        }
        prev = key;
        AuditTick();
        BenchTick();
#ifdef RELINK_DEV
        if (g_buildState == kBuildKnown) { GpuProf_InstallPassHook(GameBase()); Lighting_Install(GameBase()); } // fixed addresses
        Lighting_Tick(g_dir);
        GpuProf_Tick(g_dir, g_nTaa.load() >= 30);
#endif
        ShotsTick();
        static bool prev11 = false;
        bool k11 = DevKey(VK_F11) && !DevKey(VK_SHIFT); // Shift+F11: the profile
        if (k11 && !prev11) { g_traceRequest = true; Log("F11 pressed -> tracing the TAA draw and the 15 draws after it"); }
        prev11 = k11;
        {
            const float b = BuildOff() || g_buildState == kBuildUnknown ? 0.0f : Overlay_MipBias(); // no upscaler then, and native resolution
            const int q = (int)lrintf(b * 256.0f);
            static int lastQ = 0;
            if (q != lastQ) { lastQ = q; Log("texture mip bias: %.2f%s", b, q ? "" : " (off)"); }
            g_mipBiasQ.store(q, std::memory_order_relaxed);
            const int af = Overlay_Anisotropic16() ? 1 : 0;
            static int lastAf = 0;
            if (af != lastAf) { lastAf = af; Log("16x anisotropic filtering %s", af ? "on (material samplers)" : "off"); }
            g_af16.store(af, std::memory_order_relaxed);
        }
        ULONGLONG now = GetTickCount64();
        if (now - lastReport >= kStatusMs) {
            lastReport = now;
            Log("status: Draw %llu, DrawIndexed %llu, fullscreen %llu, fullscreen+2RTV %llu, TAA matches %llu, re-arms %llu, ExecuteCommandList %llu, contexts %d",
                g_nDraw.load(), g_nDrawIdx.load(), g_nFull.load(), g_nFull2Rtv.load(), g_nTaa.load(), g_nRearm.load(), g_nExec.load(), g_nVts.load());
            if (g_buildState > 0)
                Log("   engine sizes: render %dx%d, internal %dx%d, output %dx%d (upscaler %d, scale %.1f%%)",
                    *GameI32(GP_renderW), *GameI32(GP_renderH), *GameI32(GP_internalW), *GameI32(GP_internalH),
                    *GameI32(GP_outputW), *GameI32(GP_outputH), Overlay_Upscaler(), Overlay_RenderScale() * 100);
            if (g_nSplit.load()) Log("   upscaler: TAA marks %llu, TUP marks %llu, captures %llu, evaluated %llu, run without capture %llu, failed %llu, cut failures %llu, stale lists %llu; engine frames %llu",
                                     g_nSplit.load(), g_nTupMarks.load(), g_nCaptures.load(), g_nDlssOk.load(), g_nRunNoCap.load(), g_nDlssFail.load(), g_nCutFail.load(), g_nStale.load(), g_nTrans.load());
            if (SkipOn() || g_nSkipTaa.load()) Log("   skip_game_passes: TAA left out %llu, TUP left out %llu, fallback pictures %llu, TUP missed %llu%s",
                                                   g_nSkipTaa.load(), g_nSkipTup.load(), g_nSkipFallback.load(), g_nSkipLost.load(), g_sk.off ? " (given up)" : "");
            if (g_nSplit.load()) Log("   jitter: from view cb %llu, from Halton index %llu, Halton index differed %llu; view cb reads %llu (accepted %llu, rejected %llu)",
                                     g_nJitCb.load(), g_nJitTable.load(), g_nJitDisagree.load(), g_nViewCbMaps.load(), g_nViewCbOk.load(), g_nViewCbBad.load());
            Log("   camera render size: checked %llu frames, corrected %llu times, no camera %llu times", g_nCamSizeSync.load(), g_nCamSizeFixed.load(), g_nCamOdd.load());
            Log("   history resets: engine flags %llu (matched to their frame %llu, late %llu, same cut as a camera cut %llu), camera cuts %llu",
                g_nResetEngine.load(), g_nResetMatched.load(), g_nResetLate.load(), g_nResetMerged.load(), g_nResetCut.load());
            Log("   jitter range this period: max |offset| %.3f px (0.5 expected); applied/table scale at the last engine reset %.3f",
                g_jitMaxMilli.exchange(0) / 1000.0, g_jitScaleMilli.load() / 1000.0);
            Log("   view cb source: large cb Maps %llu, 48-constant VS binds %llu, window reads %llu (same view again %llu), no Map seen %llu, faults %llu",
                g_nBigCbMaps.load(), g_nVcbBinds.load(), g_nVcbReads.load(), g_nVcbSame.load(), g_nVcbNoBase.load(), g_nVcbFault.load());
#ifdef RELINK_DEV
            LogViewCost();
            if (g_viewCheck) Log("   view check: %llu skipped windows read again, %llu differed", g_nViewCheck.load(), g_nViewCheckBad.load());
#endif
            Log("   mip bias %.2f%s: samplers seen %d (material %llu), biased copies %llu, binds changed %llu%s",
                g_mipBiasQ.load() / 256.0, g_af16.load() ? ", 16x anisotropic" : "", g_nSamp.load(), g_nSampEligible.load(), g_nSampClones.load(), g_nSampBiasedBinds.load(),
                g_nSampFull.load() ? " (sampler table full)" : "");
            { unsigned long long fr = 0; const float ms = Fsr11_GpuMs(&fr);
              if (fr) Log("   FSR built-in: GPU %.2f ms per frame (average of 60 frames), %llu frames measured", ms, fr); }
            int shown = 0, n = g_nVts.load();
            for (int i = 0; i < n; ++i) {
                HookedCtx& e = g_vts[i];
                uint64_t om = e.nOM, d = e.nDraw, di = e.nDrawIdx, f = e.nFin;
                if (om == e.rOM && d == e.rDraw && di == e.rDrawIdx && f == e.rFin) continue;
                if (shown++ < 16)
                    Log("   #%d %s vt %p: +OMSetRT %llu, +Draw %llu, +DrawIndexed %llu, +FinishCommandList %llu", i, e.kind == kImm ? "imm" : "def",
                        e.vt, om - e.rOM, d - e.rDraw, di - e.rDrawIdx, f - e.rFin);
                e.rOM = om; e.rDraw = d; e.rDrawIdx = di; e.rFin = f;
            }
            if (shown > 16) Log("   ... %d more active contexts", shown - 16);
        }
        Sleep(30);
    }
}

// ---------------------------------------------------------------- support header + crash note (relink_hook.log)
#ifdef RELINK_DEV
static const char kBuildKind[] = "developer build";
#else
static const char kBuildKind[] = "release";
#endif
static uintptr_t g_selfBase = 0, g_selfEnd = 0;

// Notes an exception raised inside the mod's own code (address as dinput8+offset, which maps to the source with the
// build's .pdb). Read-only: never handles anything. A few are expected and handled (guarded memory reads), so at most 5.
static LONG CALLBACK ModExceptionNote(EXCEPTION_POINTERS* ep)
{
    const auto* r = ep->ExceptionRecord;
    const uintptr_t at = (uintptr_t)r->ExceptionAddress;
    const DWORD c = r->ExceptionCode;
    const bool serious = c == EXCEPTION_ACCESS_VIOLATION || c == EXCEPTION_ILLEGAL_INSTRUCTION || c == EXCEPTION_INT_DIVIDE_BY_ZERO ||
                         c == EXCEPTION_STACK_OVERFLOW || c == EXCEPTION_PRIV_INSTRUCTION || c == EXCEPTION_IN_PAGE_ERROR;
    static volatile LONG n = 0;
    if (serious && at >= g_selfBase && at < g_selfEnd && InterlockedIncrement(&n) <= 5)
        Log("exception 0x%08lX in the mod at %ls+0x%llx (thread %lu; if the game then closed, please report this log)",
            c, g_selfName, (unsigned long long)(at - g_selfBase), GetCurrentThreadId());
    return EXCEPTION_CONTINUE_SEARCH;
}

static void SupportHeader(HMODULE self)
{
    {
        auto nt = (IMAGE_NT_HEADERS*)((uint8_t*)self + ((IMAGE_DOS_HEADER*)self)->e_lfanew);
        g_selfBase = (uintptr_t)self; g_selfEnd = g_selfBase + nt->OptionalHeader.SizeOfImage;
        AddVectoredExceptionHandler(0, &ModExceptionNote);
    }
    {   // the real Windows version (GetVersionEx lies to unmanifested programs)
        using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
        OSVERSIONINFOW v{}; v.dwOSVersionInfoSize = sizeof(v);
        const HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        auto f = nt ? (RtlGetVersionFn)GetProcAddress(nt, "RtlGetVersion") : nullptr;
        if (f && f(&v) == 0) Log("Windows %lu.%lu build %lu", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    }
    if (const char* wv = Hook_WineVersion()) Log("running under Wine %s (Proton / Linux / Steam Deck)", wv);
    {   // other DLL / ASI files in the game folder (other mods, ReShade, DXVK, ...) - names only
        static const wchar_t* const kKnown[] = { L"steam_api64.dll", L"PartyWin.dll", L"PlayFabCore.Win32.dll", L"PlayFabMultiplayerWin.dll",
            L"PlayFabServices.Win32.dll", L"libHttpClient.Win32.dll", L"amd_ags_x64.dll", L"bink2w64.dll",
            L"nvngx_dlss.dll", L"amd_fidelityfx_loader_dx12.dll", L"amd_fidelityfx_upscaler_dx12.dll", L"libxess.dll", L"libxess_fg.dll", L"libxell.dll",
            L"nvngx_dlssg.dll", L"amd_fidelityfx_framegeneration_dx12.dll" };
        char list[1024] = ""; int count = 0;
        for (const wchar_t* pat : { L"\\*.dll", L"\\*.asi" }) {
            wchar_t q[MAX_PATH]; swprintf_s(q, L"%s%s", g_dir, pat);
            WIN32_FIND_DATAW fd; HANDLE fh = FindFirstFileW(q, &fd);
            if (fh == INVALID_HANDLE_VALUE) continue;
            do {
                bool known = _wcsicmp(fd.cFileName, g_selfName) == 0;
                for (const wchar_t* k : kKnown) known |= _wcsicmp(fd.cFileName, k) == 0;
                if (known) continue;
                char one[MAX_PATH]; _snprintf_s(one, _TRUNCATE, "%s%ls", count++ ? ", " : "", fd.cFileName);
                strncat_s(list, one, _TRUNCATE);
            } while (FindNextFileW(fh, &fd));
            FindClose(fh);
        }
        Log("other DLL/ASI files in the game folder: %s", count ? list : "none");
    }
}

// A passive second copy does not own the log; it appends one line to the active copy's log (both append) so a
// bug report shows the duplicate install.
static void NotePassive()
{
    wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\relink_hook.log", g_dir);
    HANDLE f = CreateFileW(p, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    char line[320];
    const int n = _snprintf_s(line, _TRUNCATE, "[%ls is a second copy of this mod; another copy is already active, so this one does nothing - keep only one of them]\n", g_selfName);
    if (n > 0) { DWORD w; WriteFile(f, line, (DWORD)n, &w, nullptr); }
    CloseHandle(f);
}

#ifdef RELINK_DEV
// relink_test.txt next to the DLL: test switches, one NAME=value per line, as if set in the environment. The real game is
// started by Steam, so a switch set in a console does not reach it.
static void TestSwitches()
{
    wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\relink_test.txt", g_dir);
    FILE* f = nullptr; if (_wfopen_s(&f, p, L"r") || !f) return;
    static char ln[6200];
    while (fgets(ln, sizeof(ln), f)) {
        ln[strcspn(ln, "\r\n")] = 0; char* const eq = strchr(ln, '=');
        if (strncmp(ln, "RELINK_", 7) || !eq) continue;
        *eq = 0; SetEnvironmentVariableA(ln, eq + 1); Log("test switch from relink_test.txt: %s=%s", ln, eq + 1);
    }
    fclose(f);
}
#endif

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        GetModuleFileNameW(h, g_dir, MAX_PATH);
        { const wchar_t* fn = wcsrchr(g_dir, L'\\'); wcscpy_s(g_selfName, fn ? fn + 1 : g_dir); }
        if (wchar_t* s = wcsrchr(g_dir, L'\\')) *s = 0;
        g_proxyMode = _wcsicmp(g_selfName, L"dinput8.dll") == 0;
        {   // one active copy per process; the mutex handle is kept for the life of the process
            wchar_t mx[64]; swprintf_s(mx, L"Local\\relink_hook_active_%lu", GetCurrentProcessId());
            HANDLE m = CreateMutexW(nullptr, FALSE, mx);
            if (m && GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(m); g_passive = true; NotePassive(); return TRUE; }
        }
        InitializeCriticalSection(&g_logLock);
        InitializeCriticalSection(&g_hookLock);
        InitializeCriticalSection(&g_sampLock);
        InitializeCriticalSection(&g_sigLock);
        InitializeCriticalSection(&g_pendLock);
        InitializeCriticalSection(&g_splitLock);
        InitializeCriticalSection(&g_mapLock);
        static const char kFeatures[] = "DLSS / FSR upscaling";
        Log("relink_hook " RELINK_VERSION " %s (%s) loaded as %ls (%s)", kBuildKind, kFeatures, g_selfName,
            g_proxyMode ? "dinput8 proxy" : "plugin of another mod loader");
        SupportHeader(h);
#ifdef RELINK_DEV
        TestSwitches();
#endif
        Overlay_Init(); // logs the menu key
        Overlay_SetPluginMode(!g_proxyMode);
        { wchar_t ev[8]; if (DevEnv(L"RELINK_HOOK_AUTOTRACE", ev, 8) && ev[0] == L'1') g_traceRequest = true; }
#ifdef RELINK_DEV
        { wchar_t ev[8]; if (DevEnv(L"RELINK_PERF_OFF", ev, 8)) g_perfOff = _wtoi(ev); }
        { wchar_t ev[4]; if (DevEnv(L"RELINK_TEST_VIEWCHECK", ev, 4) && ev[0] == L'1') g_viewCheck = true; }
#endif
        EnsureIatHook();
        Overlay_TickIatHooks();
        if (HANDLE t = CreateThread(nullptr, 0, MonitorThread, nullptr, 0, nullptr)) CloseHandle(t);
    } else if (reason == DLL_PROCESS_DETACH && !g_passive && g_log) {
        // For the test program: Relink's own logs never have this line, not even after a normal exit (ten sessions), so
        // without it nothing is wrong. Never wait on the lock here: at process exit another thread may have been stopped
        // while holding it.
        if (TryEnterCriticalSection(&g_logLock)) { fputs("[game exited normally]\n", g_log); fflush(g_log); LeaveCriticalSection(&g_logLock); }
    }
    return TRUE;
}

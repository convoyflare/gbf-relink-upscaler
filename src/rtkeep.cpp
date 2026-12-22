// See rtkeep.h.
#include "rtkeep.h"
#include "overlay.h"
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <atomic>

namespace {
constexpr int kMaxKeep = 512, kKeepFrames = 20;
constexpr long long kMinBytes = 1000000;       // smaller textures are cheap to free
struct Keep { ID3D11Texture2D* t; long long bytes; int dropped; }; // dropped: frames since only our reference is left
Keep g_keep[kMaxKeep]; int g_n = 0; SRWLOCK g_lock = SRWLOCK_INIT;
std::atomic<bool> g_on{ false }, g_disabled{ false };
std::atomic<void*> g_dev{ nullptr }, g_dev3{ nullptr }; // the game's device (compared only; other devices share the vtable)
IDXGIAdapter3* g_adapter = nullptr;
bool g_installed = false;

using TexFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
using Tex1Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC1*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D1**);
TexFn g_oTex = nullptr; Tex1Fn g_oTex1 = nullptr;
constexpr int kCreateTex2D = 5, kCreateTex2D1 = 54; // ID3D11Device, ID3D11Device3

void Note(ID3D11Device* d, ID3D11Texture2D* t)
{
    if (!g_on.load(std::memory_order_relaxed) || (d != g_dev.load() && d != g_dev3.load())) return;
    D3D11_TEXTURE2D_DESC td; t->GetDesc(&td);
    if (td.Usage != D3D11_USAGE_DEFAULT || !(td.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS))) return;
    if (td.MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE)) return;
    const long long b = TextureBytes(td);
    if (b < kMinBytes) return;
    AcquireSRWLockExclusive(&g_lock);
    bool known = false; // one create call can reach both hooks (a layer that forwards one to the other): one reference only
    for (int i = 0; i < g_n && !known; ++i) known = g_keep[i].t == t;
    if (!known && g_n < kMaxKeep) { t->AddRef(); g_keep[g_n++] = { t, b, 0 }; }
    ReleaseSRWLockExclusive(&g_lock);
}

HRESULT STDMETHODCALLTYPE H_Tex(ID3D11Device* d, const D3D11_TEXTURE2D_DESC* td, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out)
{
    const HRESULT hr = g_oTex(d, td, init, out);
    if (SUCCEEDED(hr) && out && *out) Note(d, *out);
    return hr;
}
HRESULT STDMETHODCALLTYPE H_Tex1(ID3D11Device* d, const D3D11_TEXTURE2D_DESC1* td, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D1** out)
{
    const HRESULT hr = g_oTex1(d, td, init, out);
    if (SUCCEEDED(hr) && out && *out) Note(d, *out);
    return hr;
}

bool Patch(void** vt, int slot, void* fn, void** orig)
{
    DWORD old;
    if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
    *orig = vt[slot]; InterlockedExchangePointer(&vt[slot], fn);
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
    return true;
}

// Lets go of the textures that `pick` selects. The references are dropped outside the lock: a texture's destruction
// runs driver code.
template <class F> int LetGo(F pick, long long* bytes)
{
    ID3D11Texture2D* out[kMaxKeep]; int n = 0;
    AcquireSRWLockExclusive(&g_lock);
    for (int i = 0; i < g_n;) {
        if (pick(g_keep[i])) { out[n++] = g_keep[i].t; if (bytes) *bytes += g_keep[i].bytes; g_keep[i] = g_keep[--g_n]; }
        else ++i;
    }
    ReleaseSRWLockExclusive(&g_lock);
    for (int i = 0; i < n; ++i) out[i]->Release();
    return n;
}

// Room for the old set next to the new one: under 85 % of what Windows lets this process use. Unknown = no.
bool MemoryFree()
{
    DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
    return g_adapter && SUCCEEDED(g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi)) && mi.Budget &&
           mi.CurrentUsage < mi.Budget / 100 * 85;
}

void SetDevice(ID3D11Device* dev)
{
    LetGo([](Keep&) { return true; }, nullptr);
    if (g_adapter) { g_adapter->Release(); g_adapter = nullptr; }
    ID3D11Device3* d3 = nullptr; dev->QueryInterface(__uuidof(ID3D11Device3), (void**)&d3);
    IDXGIDevice* xd = nullptr; IDXGIAdapter* a = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd)) && SUCCEEDED(xd->GetAdapter(&a)))
        a->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&g_adapter);
    if (a) a->Release();
    if (xd) xd->Release();
    if (!g_installed) {
        g_installed = true;
        const bool ok = Patch(*(void***)dev, kCreateTex2D, (void*)&H_Tex, (void**)&g_oTex);
        const bool ok1 = d3 && Patch(*(void***)d3, kCreateTex2D1, (void*)&H_Tex1, (void**)&g_oTex1);
        Log("automatic resolution: old render targets are kept for %d frames after a size change (CreateTexture2D %s, CreateTexture2D1 %s, video memory info %s)",
            kKeepFrames, ok ? "ok" : "not hooked", ok1 ? "ok" : "not hooked", g_adapter ? "ok" : "missing: not kept");
    }
    g_dev = dev; g_dev3 = d3;
    if (d3) d3->Release();                     // compared only, never used through this pointer
}
} // namespace

void RtKeep_Disable(bool off) { g_disabled = off; }

void RtKeep_Frame(ID3D11Device* dev, bool on)
{
    on = on && dev && !g_disabled.load();
    if (!on) {
        if (g_on.exchange(false)) LetGo([](Keep&) { return true; }, nullptr);
        return;
    }
    if (dev != g_dev.load()) SetDevice(dev);
    g_on = true;
    int fresh = 0; long long freshBytes = 0;
    AcquireSRWLockExclusive(&g_lock);
    for (int i = 0; i < g_n; ++i) {
        Keep& k = g_keep[i];
        k.t->AddRef();
        if (k.t->Release() == 1) { if (++k.dropped == 1) { ++fresh; freshBytes += k.bytes; } } // only ours is left
        else k.dropped = 0;
    }
    ReleaseSRWLockExclusive(&g_lock);
    const int frames = fresh && !MemoryFree() ? 1 : kKeepFrames; // short of memory: let go of everything dropped so far
    long long gone = 0;
    const int n = LetGo([frames](Keep& k) { return k.dropped >= frames; }, &gone);
    if (fresh) LogDev("automatic resolution: game dropped %d render targets (%.0f MB), %s", fresh, freshBytes / 1048576.0, frames == 1 ? "video memory is short: let go at once" : "kept for now");
    if (n) LogDev("automatic resolution: let go of %d old render targets (%.0f MB)", n, gone / 1048576.0);
}

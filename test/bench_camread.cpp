// What reading the game's 768-byte camera window costs (see "view constant buffer" in src\hook.cpp). The game keeps
// it in one 32 MB dynamic constant buffer that it maps for writing (NO_OVERWRITE, immediate context), so the mod reads
// write-combined memory: no cache, every load goes to memory or over PCI Express. This program times the ways to
// read a window in plain memory, write-combined memory and such a buffer of every D3D11 adapter. No hook, no game.
//   cl /nologo /std:c++17 /O2 /MT /EHsc test\bench_camread.cpp /link d3d11.lib dxgi.lib   (see test\run_camread.cmd)
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <emmintrin.h>
#include <smmintrin.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <vector>

static volatile float g_sink;
static float g_copy[192];

static void Full(const uint8_t* p) { memcpy(g_copy, p, 768); g_sink = g_copy[128]; }              // the whole window (old way)
static void Jit8(const uint8_t* p) { float j[2]; memcpy(j, p + 512, 8); g_sink = j[0]; }          // the two jitter floats
static void Row16(const uint8_t* p) { _mm_storeu_ps(g_copy + 128, _mm_loadu_ps((const float*)(p + 512))); g_sink = g_copy[128]; }
static void Old(const uint8_t* p) { Jit8(p); Full(p); }                                           // what the mod did per bind before CopyViewLines
static void Lines(const uint8_t* p, bool fence)                                                  // the 4 cache lines in use, streaming loads
{
    if (fence) _mm_mfence();
    for (int l : { 1, 3, 7, 8 }) for (int i = 0; i < 4; ++i)
        _mm_storeu_si128((__m128i*)g_copy + l * 4 + i, _mm_stream_load_si128((__m128i*)(p + l * 64 + i * 16)));
    g_sink = g_copy[128];
}
static void Lines4(const uint8_t* p) { Lines(p, false); }
static void Lines4F(const uint8_t* p) { Lines(p, true); }
static void All12(const uint8_t* p)                                                              // whole window, streaming loads
{
    for (int i = 0; i < 48; ++i) _mm_storeu_si128((__m128i*)g_copy + i, _mm_stream_load_si128((__m128i*)(p + i * 16)));
    g_sink = g_copy[128];
}

using ReadFn = void(*)(const uint8_t*);
static const struct { const char* name; ReadFn f; } kWays[] = {
    { "8 bytes + memcpy 768 (old)", Old }, { "memcpy 768", Full }, { "8 bytes", Jit8 }, { "row 32, 16 bytes", Row16 },
    { "4 lines, streaming", Lines4 }, { "4 lines, fence + streaming", Lines4F }, { "768 bytes, streaming", All12 } };

// Nanoseconds per read, median of 41 rounds. same: one window again and again (what the game's draws do); otherwise
// a new window each time.
static void Measure(const char* what, uint8_t* base, size_t size)
{
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    for (size_t o = 0; o + 1024 <= size; o += 256) memset(base + o, 1, 256);
    _mm_sfence();
    printf("%s (%p)\n", what, base);
    for (auto& w : kWays) {
        double med[2];
        for (int same = 0; same < 2; ++same) {
            std::vector<double> v;
            size_t off = 0;
            for (int r = 0; r < 41; ++r) {
                const int n = 64;
                LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
                for (int i = 0; i < n; ++i) { w.f(base + off); if (!same) { off += 768 * 37; if (off + 768 > size) off = (off * 7) % 65536 / 256 * 256; } }
                QueryPerformanceCounter(&b);
                v.push_back((b.QuadPart - a.QuadPart) * 1e9 / fq.QuadPart / n);
            }
            std::sort(v.begin(), v.end()); med[same] = v[v.size() / 2];
        }
        printf("  %-28s %8.0f ns new window  %8.0f ns same window   420 a frame: %.3f ms\n", w.name, med[0], med[1], med[1] * 420 / 1e6);
    }
}

int main()
{
    const size_t kSize = 32 << 20;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    if (auto* p = (uint8_t*)VirtualAlloc(nullptr, kSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) { Measure("plain memory", p, kSize); VirtualFree(p, 0, MEM_RELEASE); }
    if (auto* p = (uint8_t*)VirtualAlloc(nullptr, kSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE | PAGE_WRITECOMBINE)) { Measure("write-combined memory", p, kSize); VirtualFree(p, 0, MEM_RELEASE); }
    IDXGIFactory1* fac = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&fac))) return 1;
    IDXGIAdapter1* ad = nullptr;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d{}; ad->GetDesc1(&d);
        ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; ID3D11Buffer* buf = nullptr;
        const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
        HRESULT hr = D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
        const D3D11_BUFFER_DESC bd{ (UINT)kSize, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
        if (SUCCEEDED(hr)) hr = dev->CreateBuffer(&bd, nullptr, &buf);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(hr)) hr = ctx->Map(buf, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m); // as the game does
        char name[200]; snprintf(name, sizeof(name), "32 MB dynamic constant buffer on %ls", d.Description);
        if (SUCCEEDED(hr)) {
            MEMORY_BASIC_INFORMATION mi{}; VirtualQuery(m.pData, &mi, sizeof(mi));
            Measure(name, (uint8_t*)m.pData, kSize);
            printf("  page protection 0x%lX%s\n", mi.Protect, (mi.Protect & PAGE_WRITECOMBINE) ? " (write-combined)" : (mi.Protect & PAGE_NOCACHE) ? " (uncached)" : "");
            ctx->Unmap(buf, 0);
        } else printf("%s: failed 0x%08lX\n", name, hr);
        if (buf) buf->Release(); if (ctx) ctx->Release(); if (dev) dev->Release();
        ad->Release();
    }
    fac->Release();
    return 0;
}

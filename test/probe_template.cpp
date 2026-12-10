// Finds the d3d11 image table that best matches a live context's inline vtable and lists the slots that
// differ, to tune relink_hook's template search. Also checks whether a new context copies a patched template.
#include <windows.h>
#include <d3d11.h>
#include <cstdio>
#include <cstdint>
#pragma comment(lib, "d3d11.lib")

static constexpr int N = 145;

static void** Best(void** live, const char* tag, bool quiet = false)
{
    auto base = (uint8_t*)GetModuleHandleA("d3d11.dll");
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    void** best = nullptr; int bestN = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_READ)) continue;
        auto p = base + sec[i].VirtualAddress; size_t n = sec[i].Misc.VirtualSize;
        for (size_t off = 0; off + N * 8 <= n; off += 8) {
            void** t = (void**)(p + off);
            if (t[33] != live[33] && t[111] != live[111]) continue;
            int m = 0; for (int s = 0; s < N; ++s) m += t[s] == live[s];
            if (m > bestN) { bestN = m; best = t; }
        }
    }
    if (quiet) return best;
    printf("%s: best table d3d11+0x%zx, %d/%d slots equal; differing:", tag, best ? (size_t)((uint8_t*)best - base) : 0, bestN, N);
    if (best) for (int s = 0; s < N; ++s) if (best[s] != live[s]) printf(" %d", s);
    printf("\n");
    return best;
}

static void STDMETHODCALLTYPE Marker() {}

int main()
{
    ID3D11Device* dev; ID3D11DeviceContext* ctx; D3D_FEATURE_LEVEL fl;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx))) return 1;
    void** vt = *(void***)ctx;
    printf("imm ctx %p vt %p (ctx+%td)\n", ctx, vt, (uint8_t*)vt - (uint8_t*)ctx);
    void** ti = Best(vt, "immediate");
    ID3D11DeviceContext* def; dev->CreateDeferredContext(0, &def);
    void** dvt = *(void***)def;
    printf("def ctx %p vt %p (ctx+%td)\n", def, dvt, (uint8_t*)dvt - (uint8_t*)def);
    void** td = Best(dvt, "deferred");

    // Does a new context copy the template? Patch slot 33 of the deferred template and create another.
    if (td) {
        DWORD old; VirtualProtect(&td[33], 8, PAGE_READWRITE, &old);
        void* save = td[33]; td[33] = (void*)&Marker;
        ID3D11DeviceContext* def2; dev->CreateDeferredContext(0, &def2);
        printf("new deferred ctx after patching template: slot33 %s\n", (*(void***)def2)[33] == (void*)&Marker ? "INHERITED the patch" : "not inherited");
        td[33] = save; VirtualProtect(&td[33], 8, old, &old);
        def2->Release();
    }
    if (ti) {
        DWORD old; VirtualProtect(&ti[33], 8, PAGE_READWRITE, &old);
        void* save = ti[33]; ti[33] = (void*)&Marker;
        ID3D11Device* dev2; ID3D11DeviceContext* ctx2;
        D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev2, &fl, &ctx2);
        printf("new immediate ctx after patching template: slot33 %s\n", (*(void***)ctx2)[33] == (void*)&Marker ? "INHERITED the patch" : "not inherited");
        ti[33] = save; VirtualProtect(&ti[33], 8, old, &old);
    }
    return 0;
}

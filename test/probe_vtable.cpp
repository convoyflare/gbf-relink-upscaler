// Where does the D3D11 runtime copy a context's inline vtable from?
// Snapshots the inline table at several points and searches d3d11.dll's image for each.
#include <windows.h>
#include <d3d11.h>
#include <psapi.h>
#include <cstdio>
#include <vector>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "psapi.lib")

static constexpr int N = 145; // ID3D11DeviceContext4 has ~145 slots

static void Find(const char* tag, void** t, HMODULE d3d)
{
    MODULEINFO mi; GetModuleInformation(GetCurrentProcess(), d3d, &mi, sizeof(mi));
    auto base = (uint8_t*)mi.lpBaseOfDll; size_t size = mi.SizeOfImage;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    printf("%-16s Draw=%p DrawIndexed=%p Flush=%p", tag, t[13], t[12], t[111]);
    int hits = 0;
    for (size_t off = 0; off + 16 * 8 <= size; off += 8) {
        void** p = (void**)(base + off);
        // match on the first 16 slots after IUnknown + the Draw slots
        if (p[3] != t[3] || p[12] != t[12] || p[13] != t[13]) continue;
        bool all = true; for (int i = 0; i < 16; ++i) all &= p[i] == t[i];
        if (!all) continue;
        const char* sn = "?";
        for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s)
            if (off >= sec[s].VirtualAddress && off < sec[s].VirtualAddress + sec[s].Misc.VirtualSize) sn = (const char*)sec[s].Name;
        int same = 0; for (int i = 0; i < N; ++i) same += p[i] == t[i];
        printf("\n    template at d3d11+0x%zx (%.8s), %d/%d slots identical", off, sn, same, N);
        ++hits;
    }
    if (!hits) printf("  -> no template found in image");
    printf("\n");
}

int main()
{
    ID3D11Device* dev; ID3D11DeviceContext* ctx; D3D_FEATURE_LEVEL fl;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx))) return 1;
    HMODULE d3d = GetModuleHandleA("d3d11.dll");
    void** vt = *(void***)ctx;
    printf("ctx %p inline vtable %p (ctx+%td)\n", ctx, vt, (uint8_t*)vt - (uint8_t*)ctx);
    std::vector<void*> a(vt, vt + N);
    Find("at creation", vt, d3d);
    ctx->Draw(4, 0);           Find("after Draw", vt, d3d);
    ctx->Flush();              Find("after Flush", vt, d3d);
    ctx->Draw(4, 0);           Find("after 2nd Draw", vt, d3d);
    ctx->ClearState();         Find("after ClearState", vt, d3d);
    ctx->Flush();              Find("after 2nd Flush", vt, d3d);
    int diff = 0; for (int i = 0; i < N; ++i) diff += a[i] != vt[i];
    printf("slots differing between creation and now: %d\n", diff);
    ctx->Draw(4, 0); std::vector<void*> fast(vt, vt + N);
    ctx->Flush();    std::vector<void*> slow(vt, vt + N);
    printf("toggled slots:"); for (int i = 0; i < N; ++i) if (fast[i] != slow[i]) printf(" %d", i);
    printf("\nOMSetRenderTargets[33] %s, PSSetShaderResources[8] %s, Flush[111] %s\n",
        fast[33] == slow[33] ? "stable" : "TOGGLES", fast[8] == slow[8] ? "stable" : "TOGGLES", fast[111] == slow[111] ? "stable" : "TOGGLES");

    ID3D11DeviceContext* def; dev->CreateDeferredContext(0, &def);
    void** dvt = *(void***)def;
    printf("deferred ctx %p inline vtable %p (ctx+%td)\n", def, dvt, (uint8_t*)dvt - (uint8_t*)def);
    Find("deferred", dvt, d3d);
    return 0;
}

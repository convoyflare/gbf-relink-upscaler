// Which adapter names count as RTX 20 / 30 (src/gpuname.h). Built and run by test\run_dlssmodel.cmd.
#include "gpuname.h"
#include <cstdio>

int main()
{
    static const struct { const wchar_t* name; bool older; } k[] = {
        // GeForce RTX 20 (Turing)
        { L"NVIDIA GeForce RTX 2050", true }, { L"NVIDIA GeForce RTX 2060", true }, { L"NVIDIA GeForce RTX 2060 SUPER", true },
        { L"NVIDIA GeForce RTX 2060 with Max-Q Design", true }, { L"NVIDIA GeForce RTX 2070 Super with Max-Q Design", true },
        { L"NVIDIA GeForce RTX 2080 Ti", true }, { L"GeForce RTX 2080", true },
        // GeForce RTX 30 (Ampere)
        { L"NVIDIA GeForce RTX 3050", true }, { L"NVIDIA GeForce RTX 3050 6GB Laptop GPU", true }, { L"NVIDIA GeForce RTX 3050 Ti Laptop GPU", true },
        { L"NVIDIA GeForce RTX 3060 Laptop GPU", true }, { L"NVIDIA GeForce RTX 3060 Ti", true }, { L"NVIDIA GeForce RTX 3080 Ti Laptop GPU", true },
        { L"NVIDIA GeForce RTX 3090 Ti", true }, { L"nvidia geforce rtx 3070", true },
        // professional cards that are clearly Turing / Ampere
        { L"NVIDIA TITAN RTX", true }, { L"Quadro RTX 4000", true }, { L"NVIDIA Quadro RTX 5000 with Max-Q Design", true }, { L"Quadro RTX 8000", true },
        { L"NVIDIA RTX A500 Laptop GPU", true }, { L"NVIDIA RTX A2000 12GB", true }, { L"NVIDIA RTX A6000", true },
        // RTX 40 / 50
        { L"NVIDIA GeForce RTX 4050 Laptop GPU", false }, { L"NVIDIA GeForce RTX 4070 Ti SUPER", false }, { L"NVIDIA GeForce RTX 4090", false },
        { L"NVIDIA GeForce RTX 5070 Ti", false }, { L"NVIDIA GeForce RTX 5090 Laptop GPU", false }, { L"NVIDIA GeForce RTX 6090", false },
        // professional cards with a newer chip behind a low number
        { L"NVIDIA RTX 2000 Ada Generation", false }, { L"NVIDIA RTX 3000 Ada Generation Laptop GPU", false }, { L"NVIDIA RTX 6000 Ada Generation", false },
        { L"NVIDIA RTX PRO 2000 Blackwell", false }, { L"NVIDIA RTX PRO 3000 Blackwell Generation Laptop GPU", false },
        // no RTX, other makers, unknown
        { L"NVIDIA GeForce GTX 1650", false }, { L"NVIDIA GeForce GTX 1660 Ti", false }, { L"NVIDIA GeForce GTX 1080 Ti", false },
        { L"Quadro T2000", false }, { L"Quadro P2000", false }, { L"NVIDIA T1200 Laptop GPU", false }, { L"NVIDIA TITAN V", false },
        { L"AMD Radeon RX 6800 XT", false }, { L"AMD Radeon(TM) Graphics", false }, { L"Intel(R) Arc(TM) A770 Graphics", false },
        { L"Microsoft Basic Render Driver", false }, { L"NVIDIA Graphics Device", false }, { L"NVIDIA GeForce RTX", false }, { L"NVIDIA GeForce RTX ", false },
        { L"NVIDIA GeForce RTX 30", false }, { L"NVIDIA GeForce RTX 30700", false }, { L"NVIDIA RTX A", false }, { L"?", false }, { L"", false }, { nullptr, false } };
    int bad = 0;
    for (auto& c : k) if (GpuIsOlderRtx(c.name) != c.older) { ++bad; printf("  FAIL: '%ls' should be %s\n", c.name ? c.name : L"(null)", c.older ? "RTX 20 / 30" : "other"); }
    wchar_t lng[300]; for (auto& ch : lng) ch = L'x'; lng[299] = 0; // longer than any DXGI name: cut, no overrun
    if (GpuIsOlderRtx(lng)) { ++bad; printf("  FAIL: long name\n"); }
    if (bad) printf("GPU NAME TEST: %d FAILED\n", bad); else printf("GPU NAME TEST: ALL PASSED (%d names)\n", (int)(sizeof(k) / sizeof(k[0])));
    return bad ? 1 : 0;
}

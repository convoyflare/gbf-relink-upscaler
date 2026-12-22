// NVIDIA card generation from the DXGI adapter name (pure, no Windows types: also built by test\gpuname_test.cpp).
#pragma once
#include <cwchar>
#include <cwctype>

// True for RTX cards that are clearly Turing or Ampere: GeForce RTX 20xx / 30xx (also Ti, SUPER, Max-Q, Laptop GPU),
// TITAN RTX, Quadro RTX <number> (all Turing) and RTX A<number> (all Ampere). Everything else is false: GTX, newer cards,
// "RTX 2000 / 3000 Ada Generation" (Ada in spite of the number: no "GeForce" or "Quadro" in the name), unknown names.
inline bool GpuIsOlderRtx(const wchar_t* name)
{
    wchar_t s[128]; size_t n = 0;
    for (; name && name[n] && n < 127; ++n) s[n] = (wchar_t)towlower(name[n]);
    s[n] = 0;
    if (wcsstr(s, L"titan rtx")) return true;
    const wchar_t* p = wcsstr(s, L"rtx ");
    if (!p) return false;
    p += 4;
    const bool a = *p == L'a'; if (a) ++p;
    int digits = 0; while (p[digits] >= L'0' && p[digits] <= L'9') ++digits;
    if (a) return digits == 3 || digits == 4;                       // RTX A500, RTX A2000
    if (digits != 4) return false;
    if (wcsstr(s, L"quadro rtx ")) return true;                     // Quadro RTX 3000 .. 8000
    return wcsstr(s, L"geforce rtx ") && (p[0] == L'2' || p[0] == L'3') && p[1] == L'0';
}

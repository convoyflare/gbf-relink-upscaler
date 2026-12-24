// How busy the graphics card really is: see cardload.h.
//
// Windows counts for every engine of a card how long it has run. The difference between two answers is the time it worked.
// Measured (RTX 5070 Ti, the real game): 94..105 % with the card as the brake, 4..8 % (30..37 % with frame generation) with
// one processor thread left to the game, while the timestamps inside the frame read 45 of 48 ms in both cases.
// Asked on a thread of its own: one question took 0.2 to 0.5 ms and up to 2.5 ms, too much for the game's own thread.
// Every 3D engine counts (AMD's cards have a second one for work with high priority).
// No answer (Linux: the call is missing or its counter stands still) ends the thread; the logic then works without it.
#include "cardload.h"
#include "overlay.h"
#include <dxgi.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <atomic>
#include <cwchar>
#include <cstdio>
#include <cstdlib>

namespace {
std::atomic<float> g_share{ 0.0f };
std::atomic<unsigned> g_answers{ 0 };
std::atomic<bool> g_on{ false };
LUID g_luid{};

template <class F> F Gdi(const char* name) { const HMODULE m = GetModuleHandleW(L"gdi32.dll"); return m ? (F)(void*)GetProcAddress(m, name) : nullptr; }

DWORD WINAPI Asker(LPVOID)
{
    const auto ask = Gdi<decltype(&D3DKMTQueryStatistics)>("D3DKMTQueryStatistics");
    const auto open = Gdi<decltype(&D3DKMTOpenAdapterFromLuid)>("D3DKMTOpenAdapterFromLuid");
    const auto info = Gdi<decltype(&D3DKMTQueryAdapterInfo)>("D3DKMTQueryAdapterInfo");
    const auto close = Gdi<decltype(&D3DKMTCloseAdapter)>("D3DKMTCloseAdapter");
    const char* const none = "automatic resolution: Windows does not say how busy the graphics card is, using the times measured in the game only";
    D3DKMT_QUERYSTATISTICS a{}; a.Type = D3DKMT_QUERYSTATISTICS_ADAPTER; a.AdapterLuid = g_luid;
    if (!ask || ask(&a) != 0 || !a.QueryResult.AdapterInformation.NodeCount) { Log("%s", none); return 0; }
    UINT node[4]{}; int nodes = 0;                   // the 3D engines
    D3DKMT_OPENADAPTERFROMLUID o{}; o.AdapterLuid = g_luid;
    if (open && info && close && open(&o) == 0) {
        for (UINT i = 0; i < a.QueryResult.AdapterInformation.NodeCount && nodes < 4; ++i) {
            D3DKMT_NODEMETADATA m{}; m.NodeOrdinalAndAdapterIndex = i;
            D3DKMT_QUERYADAPTERINFO q{}; q.hAdapter = o.hAdapter; q.Type = KMTQAITYPE_NODEMETADATA; q.pPrivateDriverData = &m; q.PrivateDriverDataSize = sizeof(m);
            if (info(&q) != 0) break;
            m.NodeData.FriendlyName[DXGK_MAX_METADATA_NAME_LENGTH - 1] = 0;
            if (m.NodeData.EngineType == DXGK_ENGINE_TYPE_3D || wcsstr(m.NodeData.FriendlyName, L"3D")) node[nodes++] = i;
        }
        D3DKMT_CLOSEADAPTER c{}; c.hAdapter = o.hAdapter; close(&c);
    }
    if (!nodes) nodes = 1;                           // engine 0: 3D on every card seen so far
    float factor = 1;
#ifdef RELINK_DEV
    // RELINK_TEST_CARDLOAD=<number>: the answers times this number (a system on which Windows is wrong); 0 = no answers
    { char e[16] = ""; if (GetEnvironmentVariableA("RELINK_TEST_CARDLOAD", e, sizeof(e))) factor = (float)atof(e); }
    if (factor <= 0) { Log("%s", none); return 0; }
#endif
    LARGE_INTEGER hz, at{}; QueryPerformanceFrequency(&hz); LONGLONG was = 0; int still = 0; bool said = false;
    for (;;) {
        Sleep(g_on.load(std::memory_order_relaxed) ? 250 : 1000);
        if (!g_on.load(std::memory_order_relaxed)) { at.QuadPart = 0; continue; }
        LONGLONG ran = 0;
        for (int i = 0; i < nodes; ++i) {
            D3DKMT_QUERYSTATISTICS s{}; s.Type = D3DKMT_QUERYSTATISTICS_NODE; s.AdapterLuid = g_luid; s.QueryNode.NodeId = node[i];
            if (ask(&s) != 0) { Log("%s", none); return 0; }
            const auto& n = s.QueryResult.NodeInformation;
            ran += n.GlobalInformation.RunningTime.QuadPart + n.SystemInformation.RunningTime.QuadPart; // in 100 ns; seen below zero: only the difference counts
        }
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        if (at.QuadPart) {
            const double x = (double)(ran - was) / ((now.QuadPart - at.QuadPart) * 1e7 / hz.QuadPart);
            if (ran == was) { if (!said && ++still >= 8) { Log("%s", none); return 0; } } // never counted; later it may stand still (game minimized)
            else if (x > 0 && x < 1.5 * nodes) {     // single answers far beyond (785 %) were seen: skipped
                g_share.store((x < 1 ? (float)x : 1.0f) * factor, std::memory_order_relaxed); g_answers.fetch_add(1, std::memory_order_release);
                if (!said) { said = true; Log("automatic resolution: Windows says how busy the graphics card is (%d 3D engine%s, now %.0f%%)", nodes, nodes > 1 ? "s" : "", x * 100); }
            }
        }
        was = ran; at = now;
    }
}
} // namespace

void CardLoad_Run(ID3D11Device* dev, bool on)
{
    g_on.store(on, std::memory_order_relaxed);
    static bool started = false;
    if (started || !on || !dev) return;
    started = true;
    IDXGIDevice* d = nullptr; IDXGIAdapter* a = nullptr; DXGI_ADAPTER_DESC desc{};
    const bool ok = SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d))) && SUCCEEDED(d->GetAdapter(&a)) && SUCCEEDED(a->GetDesc(&desc));
    if (a) a->Release();
    if (d) d->Release();
    if (!ok) return;
    g_luid = desc.AdapterLuid;
    if (HANDLE t = CreateThread(nullptr, 0, Asker, nullptr, 0, nullptr)) CloseHandle(t);
}

bool CardLoad_Next(float* share)
{
    static unsigned seen = 0;
    const unsigned n = g_answers.load(std::memory_order_acquire);
    if (n == seen) return false;
    seen = n; *share = g_share.load(std::memory_order_relaxed);
    return true;
}

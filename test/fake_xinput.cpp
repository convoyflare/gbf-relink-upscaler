// A pretend xinput9_1_0.dll for test\run_pad.py: controllers that press what FAKE_PAD says, counted in the stand-in game's frames.
// FAKE_PAD=<frame>:<place 0..3>:<what is held from then on>[,...]. Held: names with + between them (a b x y lb rb lt rt ls rs view
// menu up down left right, lx=<-100..100> ly= rx= ry=), "-" = connected, nothing held, "gone" = not connected.
#include <windows.h>
#include <xinput.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#pragma comment(linker, "/export:XInputGetState=FakeGetState")
#pragma comment(linker, "/export:XInputSetState=FakeSetState")
#pragma comment(linker, "/export:XInputGetCapabilities=FakeGetCapabilities")

struct Step { int frame, place; bool there; XINPUT_GAMEPAD g; };
static std::vector<Step> g_steps;
static std::atomic<int> g_frame{ 0 }, g_calls{ 0 };

static void Read()
{
    char e[8000]; if (!GetEnvironmentVariableA("FAKE_PAD", e, sizeof(e))) return;
    static const struct { const char* n; WORD b; } names[] = { { "a", 0x1000 }, { "b", 0x2000 }, { "x", 0x4000 }, { "y", 0x8000 }, { "lb", 0x100 }, { "rb", 0x200 },
        { "ls", 0x40 }, { "rs", 0x80 }, { "view", 0x20 }, { "menu", 0x10 }, { "up", 1 }, { "down", 2 }, { "left", 4 }, { "right", 8 } };
    char* c1 = nullptr;
    for (char* t = strtok_s(e, ",", &c1); t; t = strtok_s(nullptr, ",", &c1)) {
        Step s{}; char held[200] = "";
        if (sscanf_s(t, "%d:%d:%199s", &s.frame, &s.place, held, (unsigned)sizeof(held)) != 3) { fprintf(stderr, "FAKE_PAD: '%s'?\n", t); exit(3); }
        s.there = strcmp(held, "gone") != 0;
        char* c2 = nullptr;
        for (char* n = strtok_s(held, "+", &c2); n; n = strtok_s(nullptr, "+", &c2)) {
            const auto axis = [&](const char* a, SHORT& v) { if (strncmp(n, a, 3)) return false; v = (SHORT)(atoi(n + 3) * 327); return true; };
            bool ok = !strcmp(n, "-") || !strcmp(n, "gone") || axis("lx=", s.g.sThumbLX) || axis("ly=", s.g.sThumbLY) || axis("rx=", s.g.sThumbRX) || axis("ry=", s.g.sThumbRY);
            if (!strcmp(n, "lt")) { s.g.bLeftTrigger = 255; ok = true; }
            if (!strcmp(n, "rt")) { s.g.bRightTrigger = 255; ok = true; }
            for (auto& k : names) if (!strcmp(n, k.n)) { s.g.wButtons |= k.b; ok = true; }
            if (!ok) { fprintf(stderr, "FAKE_PAD: '%s'?\n", n); exit(3); }
        }
        g_steps.push_back(s);
    }
}

extern "C" DWORD WINAPI FakeGetState(DWORD i, XINPUT_STATE* s)
{
    ++g_calls;
    const Step* now = nullptr; DWORD n = 0; const int f = g_frame;
    for (auto& x : g_steps) if (x.place == (int)i && x.frame <= f) { now = &x; ++n; }
    if (!now || !now->there) return ERROR_DEVICE_NOT_CONNECTED;
    s->dwPacketNumber = 1000 + n; s->Gamepad = now->g; // a new number with every change only, as the real one
    return ERROR_SUCCESS;
}
extern "C" DWORD WINAPI FakeSetState(DWORD, XINPUT_VIBRATION*) { return ERROR_SUCCESS; }
extern "C" DWORD WINAPI FakeGetCapabilities(DWORD i, DWORD, XINPUT_CAPABILITIES* c) { XINPUT_STATE s; if (c) *c = {}; --g_calls; return FakeGetState(i, &s); }
extern "C" __declspec(dllexport) void FakePadFrame(int f) { g_frame = f; }
extern "C" __declspec(dllexport) int FakePadCalls() { return g_calls; }
BOOL WINAPI DllMain(HINSTANCE, DWORD why, LPVOID) { if (why == DLL_PROCESS_ATTACH) Read(); return TRUE; }

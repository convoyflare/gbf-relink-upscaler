// Tests src/lighting.cpp without the game: a stand-in for the game's memory (same addresses, made-up content) and the
// calls the game makes per frame. With the path of the user's own game exe as argument the parts the switches rely on
// (0x24693c0 and the code around 0x24c3fe1) are the real ones, copied into the stand-in at run time.
#define RELINK_DEV
#include "../src/lighting.cpp"
#include <cstdarg>
#include <string>
#include <thread>
#include <vector>

wchar_t g_dir[MAX_PATH] = L".";
static std::string g_logText; static int g_fails = 0; static bool g_quiet = false;
void Log(const char* fmt, ...) { if (g_quiet) return; char b[1024]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof(b), fmt, a); va_end(a); g_logText += b; g_logText += '\n'; printf("    log: %s\n", b); }
static void Check(bool ok, const char* what) { if (!ok) ++g_fails; printf("%s %s\n", ok ? "ok  " : "FAIL", what); }

static uint8_t* g_img;
template <class T> static T& At(uintptr_t rva) { return *(T*)(g_img + rva); }

struct Node { Node* first; Node* second; uint32_t key; uint32_t pad; void* value; }; // +0, +8, +0x10, +0x18
static uint8_t g_mgr[0x100]; static uint8_t* g_lastCs; // a shader of the local ambient light
static void* g_csRes[4] = { nullptr, nullptr, (void*)1, nullptr };
static std::vector<Node*> g_nodes;
static void MakeMaps(uint32_t leaveOut)       // one bucket per map would hide a wrong mask: 8 buckets
{
    memset(g_mgr, 0, sizeof(g_mgr));
    for (Kind kind : { kVs, kPs, kCs }) {
        Node* end = new Node{}; end->value = (void*)0xDEAD; // following the end marker must never happen
        Node** b = new Node*[16]; for (int i = 0; i < 16; ++i) b[i] = end;
        std::vector<uint32_t> ids; for (const Shader& s : kNeeds) if (s.kind == kind && s.id != leaveOut) ids.push_back(s.id);
        for (uint32_t i = 0; i < 40; ++i) ids.push_back(0x1000 + i * 7);
        for (uint32_t id : ids) {
            Node* n = new Node{}; n->key = id; const uint32_t k = (id & 7) * 2;
            uint8_t* sh = new uint8_t[0x80](); sh[0x58] = 1; *(void**)(sh + 0x68) = g_csRes; n->value = sh; if (id == 0x00f614d7) g_lastCs = sh; // loaded
            if (b[k + 1] == end) { b[k] = b[k + 1] = n; n->second = end; } else { n->second = b[k + 1]; b[k + 1] = n; } // walked from the last node to the first through +8
        }
        *(void**)(g_mgr + kind) = end; *(void**)(g_mgr + kind + 0x10) = b; *(uint32_t*)(g_mgr + kind + 0x28) = 7;
    }
    At<void*>(kRvaShaders) = g_mgr;
}

static int g_frameCalls = 0;
static void* FakeFrame(void*, void*, void*, void*) { ++g_frameCalls; return (void*)0x55; }
static void* FakePrepare(void* self, void*, void*, void*) // what 0x24693c0 does
{
    uint8_t* p = *(uint8_t**)((uint8_t*)self + 8);
    if (p[0x32] == 1) p[0x31] = 1; else if (p[0x32] == 2) p[0x31] = 0;
    else if (p[0x32] == 0) p[0x31] = At<int>(kRvaTable + At<uint32_t>(kRvaIndex) * 0x4c + 0x44) == 2;
    return nullptr;
}
static bool FakeLoaded(uint8_t* const* sh) { return ((*sh)[0x58] & 1) != 0; } // what 0x33575e0 does once a shader is loaded
static void Jump(uintptr_t rva, void* to) { uint8_t c[12] = { 0x48, 0xB8 }; memcpy(c + 2, &to, 8); c[10] = 0xFF; c[11] = 0xE0; memcpy(g_img + rva, c, 12); }

static uint8_t g_param[0x40]; static uint8_t g_flagBytes[0x100]; static void* g_self[3];
static void Frame() { ((PassFn)At<void*>(kSlotFrame))(g_self, nullptr, nullptr, nullptr); ((PassFn)At<void*>(kSlotPrepare))(g_self, nullptr, nullptr, nullptr); }
using ReadFn = uint32_t (*)(uint64_t, const void*);
static ReadFn g_read;                          // runs the instruction at 0x24c3fe1 with the registers it gets there
static uint32_t SunLevel() { const uint32_t i = At<uint32_t>(kRvaIndex); return g_read(i * 0x4cull + 4, g_img + kRvaTable); }
static int& Level() { return At<int>(kRvaTable + At<uint32_t>(kRvaIndex) * 0x4c + 0x44); }

int wmain(int argc, wchar_t** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);       // a crash must not swallow the lines before it
    g_img = (uint8_t*)VirtualAlloc(nullptr, 0x8330000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_img) return 2;
    bool real = false;
    if (argc > 1) {                            // the user's own exe: sections to their addresses, no relocation needed for the code used here
        HANDLE f = CreateFileW(argv[1], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr); DWORD n = 0;
        std::vector<uint8_t> h(4096);
        if (f != INVALID_HANDLE_VALUE && ReadFile(f, h.data(), 4096, &n, nullptr) && n == 4096) {
            auto nt = (IMAGE_NT_HEADERS*)(h.data() + ((IMAGE_DOS_HEADER*)h.data())->e_lfanew); auto s = IMAGE_FIRST_SECTION(nt);
            for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) if (s[i].VirtualAddress + s[i].SizeOfRawData <= 0x8330000) { SetFilePointer(f, s[i].PointerToRawData, nullptr, FILE_BEGIN); ReadFile(f, g_img + s[i].VirtualAddress, s[i].SizeOfRawData, &n, nullptr); }
            real = memcmp(g_img + kFnPrepare, kPrepareCode, sizeof(kPrepareCode)) == 0;
        }
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        Check(real, "the exe is the known build");
        if (real) {
            const uint64_t ib = 0x140000000;
            Check(At<uint64_t>(kSlotFrame) == ib + kFnFrame && At<uint64_t>(kSlotPrepare) == ib + kFnPrepare, "class table slots point to the expected functions");
            Check(memcmp(g_img + kRvaSun, kSunCode, 8) == 0, "code at the sun filter is as expected");
        }
    }
    if (!real) { memcpy(g_img + kFnPrepare, kPrepareCode, sizeof(kPrepareCode)); memcpy(g_img + kFnLoaded, kLoadedCode, sizeof(kLoadedCode)); } // called through FakePrepare / FakeLoaded below
    // push rbp; mov rbp, rsp; mov rax, rcx; mov rcx, rdx; sub rax, 4; <0x24c3fe1>; mov rcx, [rbp + 0]; pop rbp; ret
    static const uint8_t thunk[] = { 0x55, 0x48, 0x89, 0xE5, 0x48, 0x89, 0xC8, 0x48, 0x89, 0xD1, 0x48, 0x83, 0xE8, 0x04, 0x8B, 0x44, 0x08, 0x44, 0x48, 0x8B, 0x8D, 0, 0, 0, 0, 0x5D, 0xC3 };
    memcpy(g_img + 0x24c3fe1 - 14, thunk, sizeof(thunk)); g_read = (ReadFn)(g_img + 0x24c3fe1 - 14);
    At<void*>(kSlotFrame) = g_img + kFnFrame; At<void*>(kSlotPrepare) = g_img + kFnPrepare;
    Jump(kFnFrame, (void*)&FakeFrame);
    At<void*>(kRvaFlags) = g_flagBytes; At<uint32_t>(kRvaIndex) = 5; Level() = 0;
    g_self[1] = g_param; g_param[0x32] = 0;
    MakeMaps(0x00f614d7);                      // the local ambient light lacks a shader
    DWORD old; VirtualProtect(g_img + 0x1000, 0x4a66000, PAGE_EXECUTE_READ, &old);

    if (!real) {                               // other code there: hands off
        VirtualProtect(g_img + kRvaSun, 8, PAGE_EXECUTE_READWRITE, &old); g_img[kRvaSun + 2] ^= 1;
        const std::vector<uint8_t> before(g_img + kSlotPrepare, g_img + kSlotPrepare + 0x40);
        Lighting_Install(g_img); SetUser(kLightArea);
        Check(!Lighting_Ready() && memcmp(before.data(), g_img + kSlotPrepare, 0x40) == 0 && !g_user, "other game version: nothing touched, switches refused");
        g_img[kRvaSun + 2] ^= 1; VirtualProtect(g_img + kRvaSun, 8, old, &old);
        VirtualProtect(g_img + kFnLoaded, 16, PAGE_EXECUTE_READWRITE, &old); Jump(kFnLoaded, (void*)&FakeLoaded); VirtualProtect(g_img + kFnLoaded, 16, old, &old);
        // Lighting_Install runs once per process: finish what it would have done
        g_base = g_img; g_oFrame = (PassFn)(g_img + kFnFrame); g_oPrepare = (PassFn)&FakePrepare; Swap(kSlotPrepare, (void*)&H_Prepare); Swap(kSlotFrame, (void*)&H_Frame); g_ready = true;
    } else Lighting_Install(g_img);
    Check(Lighting_Ready(), "hooks in place");

    Frame(); Check(g_param[0x31] == 0 && !(g_flagBytes[0x21] & 1) && SunLevel() == 0 && g_frameCalls == 1, "all off: the game's own values");
    const std::vector<uint8_t> code(g_img + kRvaSun - 64, g_img + kRvaSun + 64);

    SetUser(kLightArea); Frame(); Check(g_param[0x31] == 1, "area lights: half size");
    g_param[0x32] = 2; Frame(); Check(g_param[0x31] == 0, "area lights: a scene that asks for full size keeps it");
    g_param[0x32] = 0; Frame(); Check(g_param[0x31] == 1, "area lights: half size again");
    SetUser(0); Frame(); Check(g_param[0x31] == 0, "area lights: back to full size");
    Level() = 2; Frame(); Check(g_param[0x31] == 1, "area lights: lowest shadow quality keeps the game's half size"); Level() = 0; Frame();

    g_flagBytes[0x21] = 0x04; SetUser(kLightAmbient); Frame();
    Check(g_flagBytes[0x21] == 0x04 && g_logText.find("00f614d7") != std::string::npos, "local ambient light: missing shader, stays off");
    MakeMaps(0); for (int i = 0; i < 70; ++i) Frame();
    Check(g_flagBytes[0x21] == 0x05, "local ambient light: on once the shader is there, other bits kept");
    SetUser(0); Frame(); Check(g_flagBytes[0x21] == 0x04, "local ambient light: back");
    // known, but its file is not loaded: the game would wait for it without a limit
    static bool ready = false; struct Res { void** vt; }; static void* vt[3] = { nullptr, nullptr, (void*)+[](void*) -> bool { return ready; } }; Res res{ vt };
    g_lastCs[0x58] = 0; *(void**)(g_lastCs + 0x38) = &res; SetUser(kLightAmbient); Frame();
    Check(g_flagBytes[0x21] == 0x04 && g_logText.find("has not loaded shader 00f614d7") != std::string::npos, "local ambient light: shader not loaded yet, stays off");
    ready = true; if (!real) g_lastCs[0x58] = 1; for (int i = 0; i < 70; ++i) Frame();
    Check(g_flagBytes[0x21] == 0x05, "local ambient light: on once the shader is loaded");
    *(void**)(g_lastCs + 0x68) = nullptr; Frame(); Check(g_flagBytes[0x21] == 0x04, "local ambient light: off again when a shader is gone");
    *(void**)(g_lastCs + 0x68) = g_csRes; for (int i = 0; i < 10; ++i) Frame();
    Check(g_flagBytes[0x21] == 0x05, "local ambient light: and back soon when it is there again"); SetUser(0); Frame();
    g_flagBytes[0x21] = 0x05; SetUser(kLightAmbient); Frame(); SetUser(0); Frame(); Check(g_flagBytes[0x21] == 0x05, "local ambient light: set by the game itself, stays set");
    g_flagBytes[0x21] = 0;

    SetUser(kLightSun1); Frame(); Check(SunLevel() == 1 && Level() == 0, "sun filter: level 1, the game's table untouched");
    SetUser(kLightSun1 | kLightSun2); Frame(); Check(SunLevel() == 2, "sun filter: level 2");
    Level() = 2; Frame(); Check(SunLevel() == 2 && g_sunNow == 0, "sun filter: the game is as light already, own code back");
    SetUser(kLightSun1); Level() = 2; Frame(); Check(SunLevel() == 2, "sun filter: never heavier than the game's own level");
    Level() = 0; Frame(); Check(SunLevel() == 1, "sun filter: level 1 again");
    SetUser(0); Frame(); Check(SunLevel() == 0 && memcmp(code.data(), g_img + kRvaSun - 64, 128) == 0, "sun filter: code is the game's again, byte for byte");
    MEMORY_BASIC_INFORMATION mi{}; VirtualQuery(g_img + kRvaSun, &mi, sizeof(mi)); Check(mi.Protect == PAGE_EXECUTE_READ, "sun filter: page protection restored");

    SetUser(kLightSun2); Lighting_Compare(0); Frame(); Check(SunLevel() == 0, "comparison, normal block: the user's switch rests");
    Lighting_Compare(kLightArea | kLightAmbient | kLightSun1); Frame(); Check(SunLevel() == 1 && g_param[0x31] == 1 && (g_flagBytes[0x21] & 1), "comparison, changed block: all three");
    Lighting_Compare(-1); Frame(); Check(SunLevel() == 2 && g_param[0x31] == 0 && !(g_flagBytes[0x21] & 1), "comparison over: the user's switch is back");
    Check(g_changed[0] == 1 && g_changed[1] == 1 && g_changed[2] == 1 && g_changed[3] == 0, "comparison: changes counted");
    At<uint32_t>(kRvaIndex) = 7; ((PassFn)At<void*>(kSlotFrame))(g_self, nullptr, nullptr, nullptr); /* the game itself stops at such an index */ Check(g_sunNow == 0, "strange table index: sun filter left alone"); At<uint32_t>(kRvaIndex) = 5;
    void* fl = At<void*>(kRvaFlags); At<void*>(kRvaFlags) = nullptr; g_self[1] = nullptr; SetUser(kLightAmbient);
    ((PassFn)At<void*>(kSlotFrame))(g_self, nullptr, nullptr, nullptr); At<void*>(kRvaFlags) = fl; g_self[1] = g_param; Check(true, "no flags yet: no crash");

    // threads that run the instruction while it is being switched
    std::atomic<bool> stop{ false }; std::atomic<int> bad{ 0 }; std::atomic<long long> runs{ 0 }; std::vector<std::thread> th; int seen[3] = {};
    for (int t = 0; t < 4; ++t) th.emplace_back([&] { long long n = 0; while (!stop) { if (SunLevel() > 2) ++bad; ++n; } runs += n; });
    for (int i = 0; i < 30000; ++i) { g_user = i % 3 == 0 ? 0u : i % 3 == 1 ? (uint32_t)kLightSun1 : (uint32_t)kLightSun2; Frame(); ++seen[SunLevel() % 3]; }
    stop = true; for (auto& t : th) t.join();
    printf("    30000 switches, 4 threads ran the instruction %lld times\n", runs.load());
    Check(bad == 0 && runs > 0 && seen[0] == 10000 && seen[1] == 10000 && seen[2] == 10000, "switching while other threads run that code");
    if (g_fails) printf("%d FAILED\n", g_fails); else printf("ALL OK\n");
    return g_fails != 0;
}

// Developer build only: a trial of cheaper lighting. The game contains lighter versions of three lighting steps; this
// switches them on while it runs, so that their gain and their look can be judged. Nothing here is a feature yet.
// All addresses: game build 26700131, read in its code.
//
// How a frame is set up (0x1c61c0): every pass object gets slot 5 of its class table called (it fetches its current
// parameter object), then slot 2 (it prepares), and later its slot 12 builds the steps, which other threads record.
// The area light pass's own slots 5 and 2 are swapped, so a change always lands between two frames: slot 5 is called
// each frame for every pass, switched on in the scene or not, which makes it the place to apply and to take back.
//
// Area lights at half size: byte +0x31 of AmbientAreaLightParameter. FIVE places read it and must agree (0x2469a43 size
//   and restore pass, 0x246c91f tiles, 0x246b59f shader, 0x246aa7c restore pass, 0x24cfe90 depth range of the tiles), so
//   changing only what 0x2469a43 reads would leave the picture without area light. The byte is computed anew each frame
//   by slot 2 (0x24693c0) from the mode at +0x32: 0 = half size only at the lowest shadow quality, 1 = always half,
//   2 = always full. It goes into the scene's parameter object, and the frame setup then copies that one (0x2469210)
//   into the object the five read. Mode 0 is answered with "half" here; 1 and 2 are the scene's own choice and stay.
//   Taking it back is the game's own next computation.
// Local ambient light at half size: bit 0 of byte +0x21 of the flags at [0x712bef0]. LocalIBLPass (0x24b1259), IBLPass
//   (0x24a90e9) and the sampler choice of some materials (0x479b5ec and five like it) read it. No code was found that sets it.
// Lighter sun shadow filter: the filter step reads the shadow quality at 0x24c3fe1 (mov eax, [table + 0x44]) and picks
//   the shader by it. That field has eight other readers (half-size area lights among them), so the field stays and only
//   this one instruction is replaced by "mov ax, 1 or 2", as long as the game's own level is not as light already. Same
//   length, one instruction for one, written with one aligned 8-byte exchange: a thread in there sees the old or the new
//   one. (The upper half of eax is 0 there: it holds the table offset, at most 5 * 0x4c.)
//   This is not all of what the game does at its low shadow quality: 0x21bd9f0 derives the flags +0x2c (simple filter),
//   +0x2d and +0x2e from the level and the scene, and those stay as they are for the player's own level.
//
// A shader id the game does not know is not checked by its lookup (0x20f7d80, 0x20f7e50): it would follow a bad pointer.
// And for a known one that is not loaded yet it waits without a limit (0x2326070). So every shader a switch can need is
// looked up first, each frame, and asked with the game's own test (0x33575e0) whether it is loaded; the switch does
// nothing while one is missing or still loading.
//
// Ctrl+Shift+1 area lights, +2 local ambient light, +3 sun filter (game -> lighter -> lightest -> game), or a file
// relink_light.go in the game folder with the wanted words: "area ambient sun1", "sun2", "off". Comparison of all of them:
// Ctrl+Shift+4 or "240 light" in relink_prof.go, see gpuprof.cpp.
#include "lighting.h"
#ifdef RELINK_DEV
#include "overlay.h"
#include <atomic>
#include <cstdio>
#include <cstring>

namespace {
constexpr uintptr_t kRvaFlags = 0x712bef0, kRvaTable = 0x6c705f0, kRvaIndex = 0x712f5e0, kRvaShaders = 0x7d5a468;
constexpr uintptr_t kSlotFrame = 0x62105c0, kFnFrame = 0x843550, kSlotPrepare = 0x62105a8, kFnPrepare = 0x24693c0, kRvaSun = 0x24c3fe0, kFnLoaded = 0x33575e0;
constexpr uint8_t kPrepareCode[12] = { 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x41, 0x08, 0x0F, 0xB6, 0x48, 0x32 };
constexpr uint8_t kSunCode[8] = { 0x04, 0x8B, 0x44, 0x08, 0x44, 0x48, 0x8B, 0x8D }; // bytes 1 to 4: mov eax, [rax + rcx + 0x44]
constexpr uint8_t kLoadedCode[12] = { 0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x31, 0xF6, 0x46, 0x58, 0x01 };

// Which map of the shader manager [0x7d5a468] holds a shader, and its id (XXH32 of its path, start value 0x133ECF3).
enum Kind : uint8_t { kVs = 0x08, kPs = 0x48, kCs = 0x88 };
struct Shader { uint32_t bit; Kind kind; uint32_t id; };
constexpr Shader kNeeds[] = {
    { kLightArea, kCs, 0x1200ac46 }, { kLightArea, kCs, 0xb41b6786 }, { kLightArea, kCs, 0x22c67b62 }, { kLightArea, kCs, 0xdba2fd04 }, // ambientarealightcs_sh*_reduction
    { kLightArea, kVs, 0x2de4c34c }, { kLightArea, kPs, 0x81d2fa97 },                                       // ps_restoreshrinkambientarealight
    { kLightAmbient, kCs, 0xe6ae55bf }, { kLightAmbient, kCs, 0xd8c72c86 }, { kLightAmbient, kCs, 0x00f614d7 }, // localiblcs / pretileinfocs / localiblcs_interpolate _downscale
    { kLightSun1, kPs, 0xbaaeca2e }, { kLightSun1, kPs, 0x3d3f886d }, { kLightSun1, kPs, 0x9c054d36 },       // filtershadowbuffer _quality1, _high_quality1, small
    { kLightSun2, kPs, 0xbf82a591 }, { kLightSun2, kPs, 0x88498264 }, { kLightSun2, kPs, 0x25b163fe }, { kLightSun2, kPs, 0xec17ed7f },
};
constexpr uint32_t kBits[4] = { kLightArea, kLightAmbient, kLightSun1, kLightSun2 };
constexpr const char* kBitNames[4] = { "area", "ambient", "sun1", "sun2" };

uint8_t* g_base = nullptr;
std::atomic<bool> g_ready{ false };
std::atomic<uint32_t> g_user{ 0 };             // the switches
std::atomic<int> g_compare{ -1 };              // a comparison is running: these bits instead
// During a comparison: how often each bit was asked for and how often it changed something (index as kBits), and why
// area lights stayed as they were
std::atomic<int> g_asked[4], g_changed[4], g_areaSceneHalf{ 0 }, g_areaSceneFull{ 0 };

using PassFn = void* (*)(void*, void*, void*, void*);
PassFn g_oFrame = nullptr, g_oPrepare = nullptr;
// Used only by the thread that sets up the frame
bool g_areaOn = false, g_count = false, g_told[4] = {}, g_sunBroken = false; int g_recheck[4] = {}, g_sunNow = 0; uint8_t* g_ambientSet = nullptr;

// The walk the game's own lookup does (0x20f7d80), with a limit. nullptr: not known.
const uint8_t* FindShader(const uint8_t* mgr, Kind kind, uint32_t id)
{
    const uint8_t* m = mgr + kind;             // list end +0, buckets +0x10 (first and last node), mask +0x28
    const uint8_t* const end = *(const uint8_t* const*)m; const uint8_t* const* buckets = *(const uint8_t* const* const*)(m + 0x10);
    if (!end || !buckets) return nullptr;
    const size_t b = (size_t)(*(const uint32_t*)(m + 0x28) & id) * 2;
    const uint8_t* n = buckets[b + 1];
    for (int i = 0; n && n != end && i < 100000; ++i, n = *(const uint8_t* const*)(n + 8)) {
        if (*(const uint32_t*)(n + 0x10) == id) return *(const uint8_t* const*)(n + 0x18);
        if (n == buckets[b]) return nullptr;
    }
    return nullptr;
}

bool Loaded(const uint8_t* sh, Kind kind)
{
    if (!((bool (*)(const uint8_t* const*))(g_base + kFnLoaded))(&sh)) return false;
    if (kind != kCs) return true;
    const uint8_t* res = *(const uint8_t* const*)(sh + 0x68); // 0x20f7d80 binds [[shader + 0x68] + 0x10] without a check
    return res && *(const void* const*)(res + 0x10);
}

bool Usable(int i)
{
    if (g_recheck[i] > 0) { --g_recheck[i]; return false; }
    const uint8_t* mgr = *(const uint8_t* const*)(g_base + kRvaShaders);
    for (const Shader& s : kNeeds) if (s.bit == kBits[i]) {
        const uint8_t* sh = mgr ? FindShader(mgr, s.kind, s.id) : nullptr;
        if (sh && Loaded(sh, s.kind)) continue;
        if (!g_told[i]) Log("lighting: %s stays off for now, the game %s shader %08x", kBitNames[i], sh ? "has not loaded" : "does not know", s.id);
        g_told[i] = true; g_recheck[i] = 5; return false; // soon again: a comparison block has only 60 frames
    }
    if (g_told[i]) Log("lighting: %s: all its shaders are there now", kBitNames[i]);
    g_told[i] = false; return true;
}

void SetSun(int level)                         // 0: the game's own code
{
    if (level == g_sunNow || g_sunBroken) return;
    auto code = [](int lv) { uint8_t b[8]; memcpy(b, kSunCode, 8); if (lv) { b[1] = 0x66; b[2] = 0xB8; b[3] = (uint8_t)lv; b[4] = 0; } long long v; memcpy(&v, b, 8); return v; }; // 66 B8: mov ax, imm16
    volatile LONG64* at = (volatile LONG64*)(g_base + kRvaSun);
    const long long from = code(g_sunNow), to = code(level); DWORD old, tmp;
    if (!VirtualProtect((void*)at, 8, PAGE_EXECUTE_READWRITE, &old)) { // tried again next frame: taking a change back must not be given up
        static bool told = false; if (!told) Log("lighting: sun filter: the code can't be changed (error %lu)", GetLastError()); told = true; return;
    }
    const bool ok = InterlockedCompareExchange64(at, to, from) == from;
    VirtualProtect((void*)at, 8, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), (void*)at, 8);
    if (ok) g_sunNow = level;
    else { g_sunBroken = true; Log("lighting: sun filter: somebody else changed that code, left alone"); }
}

int GameLevel() { const uint32_t i = *(volatile uint32_t*)(g_base + kRvaIndex); return i < 6 ? *(volatile int*)(g_base + kRvaTable + i * 0x4c + 0x44) : -1; }

void Apply()
{
    const int cmp = g_compare.load(); uint32_t want = cmp >= 0 ? (uint32_t)cmp : g_user.load();
    g_count = cmp >= 0;
    for (int i = 0; i < 4; ++i) if (want & kBits[i]) { g_asked[i] += g_count; if (!Usable(i)) want &= ~kBits[i]; }
    g_areaOn = (want & kLightArea) != 0;

    uint8_t* flags = *(uint8_t* volatile*)(g_base + kRvaFlags);
    if (g_ambientSet && (g_ambientSet != flags || !(want & kLightAmbient))) {
        if (g_ambientSet == flags) InterlockedAnd8((volatile char*)flags + 0x21, ~1); // else the old flags are gone
        g_ambientSet = nullptr;
    }
    if (flags && (want & kLightAmbient)) {
        if (!(InterlockedOr8((volatile char*)flags + 0x21, 1) & 1)) g_ambientSet = flags; // already set by the game: not ours to clear
        if (g_ambientSet) g_changed[1] += g_count;
    }

    const int level = want & kLightSun2 ? 2 : want & kLightSun1 ? 1 : 0, game = GameLevel();
    const bool lighter = game >= 0 && level > game; // never a heavier filter than the player chose
    SetSun(lighter ? level : 0);
    // flag +0x2c: the scene uses the simple filter, which has only one version
    if (level && g_sunNow == level && flags && !(flags[0x2c] & 1)) g_changed[level + 1] += g_count;
}
void ApplySafe() { __try { Apply(); } __except (EXCEPTION_EXECUTE_HANDLER) { static int n = 0; if (n++ < 5) Log("lighting: fault"); } }

void* H_Frame(void* self, void* a, void* b, void* c) { ApplySafe(); return g_oFrame(self, a, b, c); }

void* H_Prepare(void* self, void* a, void* b, void* c)
{
    if (g_areaOn) if (uint8_t* p = *(uint8_t**)((uint8_t*)self + 8)) {
        if (p[0x32] == 0) {                    // instead of the game's answer
            if (GameLevel() != 2) g_changed[0] += g_count;
            p[0x31] = 1; return nullptr;
        }
        (p[0x32] == 1 ? g_areaSceneHalf : g_areaSceneFull) += g_count;
    }
    return g_oPrepare(self, a, b, c);
}

bool Swap(uintptr_t rva, void* fn)
{
    void** slot = (void**)(g_base + rva); DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(slot, fn);
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

void SetUser(uint32_t bits)
{
    if (!g_ready.load()) { Log("lighting: not available (game version not recognised)"); return; }
    if (bits & kLightSun2) bits &= ~(uint32_t)kLightSun1;
    g_user = bits;
    Log("lighting: area lights %s, local ambient light %s, sun shadow filter %s%s", bits & kLightArea ? "HALF SIZE" : "game", bits & kLightAmbient ? "HALF SIZE" : "game",
        bits & kLightSun2 ? "LIGHTEST" : bits & kLightSun1 ? "LIGHTER" : "game", g_compare.load() >= 0 ? " (after the comparison that is running)" : "");
}
} // namespace

bool Lighting_Ready() { return g_ready.load(); }

uint32_t Lighting_Bit(const char* name)
{
    if (!_stricmp(name, "sun")) return kLightSun1;
    for (int i = 0; i < 4; ++i) if (!_stricmp(name, kBitNames[i])) return kBits[i];
    return 0;
}

void Lighting_Install(uint8_t* base)
{
    static bool done = false; if (done) return; done = true;
    if (*(void**)(base + kSlotFrame) != base + kFnFrame || *(void**)(base + kSlotPrepare) != base + kFnPrepare
        || memcmp(base + kFnPrepare, kPrepareCode, sizeof(kPrepareCode)) != 0 || memcmp(base + kRvaSun, kSunCode, sizeof(kSunCode)) != 0
        || memcmp(base + kFnLoaded, kLoadedCode, sizeof(kLoadedCode)) != 0) {
        Log("lighting: the game's code is not as expected, nothing changed"); return;
    }
    g_base = base; g_oFrame = (PassFn)(base + kFnFrame); g_oPrepare = (PassFn)(base + kFnPrepare);
    if (!Swap(kSlotPrepare, (void*)&H_Prepare)) { Log("lighting: hook failed"); return; } // alone it only passes the call on
    if (!Swap(kSlotFrame, (void*)&H_Frame)) { Log("lighting: hook failed"); return; }
    g_ready = true; Log("lighting: switches ready (Ctrl+Shift+1 area lights, 2 local ambient light, 3 sun shadow filter, 4 comparison)");
}

void Lighting_Compare(int bits)
{
    const int before = g_compare.exchange(bits);
    if (before < 0 && bits >= 0) { for (int i = 0; i < 4; ++i) g_asked[i] = g_changed[i] = 0; g_areaSceneHalf = g_areaSceneFull = 0; }
    if (before >= 0 && bits < 0) {
        Log("lighting: comparison done; frames with a real change: area %d of %d (the scene itself asked for half size in %d, for full size in %d), ambient %d of %d, sun1 %d of %d, sun2 %d of %d; game's own shadow quality level %d",
            g_changed[0].load(), g_asked[0].load(), g_areaSceneHalf.load(), g_areaSceneFull.load(), g_changed[1].load(), g_asked[1].load(), g_changed[2].load(), g_asked[2].load(), g_changed[3].load(), g_asked[3].load(),
            g_base ? GameLevel() : -1);
    }
}

void Lighting_Tick(const wchar_t* dir)
{
    static bool prev[3] = {}; static ULONGLONG lastPoll = 0;
    const bool mod = DevKey(VK_CONTROL) && DevKey(VK_SHIFT);
    for (int i = 0; i < 3; ++i) {
        const bool k = mod && DevKey('1' + i);
        if (k && !prev[i]) {
            const uint32_t u = g_user.load();
            SetUser(i < 2 ? u ^ kBits[i] : u & kLightSun2 ? u & ~(uint32_t)kLightSun2 : u & kLightSun1 ? (u & ~(uint32_t)kLightSun1) | kLightSun2 : u | kLightSun1);
        }
        prev[i] = k;
    }
    const ULONGLONG now = GetTickCount64(); if (now - lastPoll < 500) return;
    lastPoll = now; wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\relink_light.go", dir);
    if (GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) return;
    FILE* f = nullptr; char line[256] = "";
    if (_wfopen_s(&f, p, L"rb") != 0 || !f) return; // still being written
    if (!fgets(line, sizeof(line), f)) line[0] = 0;
    fclose(f); DeleteFileW(p);
    uint32_t bits = 0; bool good = false; char* next = nullptr;
    for (char* w = strtok_s(line, " ,\t\r\n\xEF\xBB\xBF", &next); w; w = strtok_s(nullptr, " ,\t\r\n", &next)) {
        if (!_stricmp(w, "off")) { good = true; continue; }
        if (const uint32_t b = Lighting_Bit(w)) { bits |= b; good = true; } else Log("lighting: relink_light.go: unknown word \"%.40s\"", w);
    }
    if (good) SetUser(bits);
}
#endif

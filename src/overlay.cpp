// relink_hook overlay: settings menu (Insert by default; [menu] menu_key) drawn with Dear ImGui into the game's swapchain.
//
// Swapchain discovery: the game imports dxgi!CreateDXGIFactory2 (no D3D11CreateDeviceAndSwapChain), so we
// IAT-hook it and also reach the factory class from the real device (fallback if the DRM stub restores the IAT
// late). Factory slots 10 (CreateSwapChain) / 15 (CreateSwapChainForHwnd) are patched class-wide. The game's
// swapchain itself gets a private copy of its vtable with Present (8) and Present1 (22) replaced; the shared
// swapchain vtable is never touched (see HookSwapChain: other layers' swapchains must not run into our hooks).
//
// Input while the menu is open (the game imports all of these): DirectInput keyboard/mouse reads, user32
// GetAsyncKeyState/GetKeyState, XInputGetState report "nothing pressed"; SetCursorPos/ClipCursor from the game are
// held back and GetCursorPos returns the frozen position so mouse-look does not spin; window input messages are
// swallowed. Releases (key-up, button-up) still reach the game so nothing stays stuck down.
#define WIN32_LEAN_AND_MEAN
#include "overlay.h"
#include "hdrmod.h"
#include "pad.h"
#include <dxgi1_4.h>
#include <d3d11_4.h>
#include <xinput.h>
#include <cstdio>
#include <io.h>
#include <cstdint>
#include <cmath>
#include "imgui.h"
#include "imgui_internal.h" // FindWindowByName
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
#include "dlss.h"
#include "fsr.h"
#include "xess.h"
#include "latency.h"
#include "lang.h"
#include "autores.h"
#include "steptrace.h"
#include "framegen.h"
#include <atomic>
#include <algorithm>
#include <intrin.h>
#include <string>
#include <share.h>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

// ================================================================ settings
struct Settings {
    int upscaler = kUpGameTAA;
    int dlssMode = kDlssQuality;
    int customPct = 67;
    int preset = 0;
    int dlssSharpPct = 0;           // sharpening (RCAS) after DLSS: 0 = off .. 100
    int movingSharpPct = -1;        // [upscaler] moving_sharpening: strength on moving parts (DLSS, FSR, XeSS); -1 = same as still
    int fpsLimit = 0;               // [latency] fps_limit: 0 = off, else 20..500
    int reflex = 0;                 // [latency] reflex: ReflexMode (NVIDIA)
    int antiLag2 = 0;               // [latency] antilag2: 1 = on (AMD)
    int frameGen = 0;               // [framegen] mode, FgKind (framegen.h)
    int frameGenFps = 0;            // [framegen] fps_limit: 0 = automatic, else 20..500
    int frameGenLast = 0;           // [framegen] last: the one used last (FgKind); it gets ready while the game loads
    int taaPct = 100;
    DlssCalib cal{};
    int fsrMode = kDlssQuality;
    int fsrCustomPct = 67;
    int fsrSharpPct = 0;
    int fsrGhost = 0;                     // Reduce ghosting: 0 off .. 3 high (FSR shading-change scale 1, 2, 4, 8)
    char fsrVersion[48] = "auto";
    int fsrSrgb = 1;
    int fsrBackend = 0;                 // kFsrBackend*
    int xessMode = kDlssQuality;        // DlssMode index; XeSS names (kXessModeKeys) and FSR's render scales
    int xessCustomPct = 67;
    int xessSharpPct = 0;               // the mod's RCAS sharpening after XeSS
    int af16 = 0;                       // [upscaler] anisotropic_16x
    int skipPasses = 0;                 // [upscaler] skip_game_passes: 1 = leave out the game's TAA / TUP draws while an upscaler runs (ini only)
    int autoRes = 0;                    // [upscaler] auto_resolution: 1 = render scale picked to hold a frame rate (DLSS, FSR, XeSS)
    int autoTarget = 0;                 // [upscaler] auto_target_fps: 0 = the frame rate limit if set, else the display's refresh rate, at most 120 (the game's own limit)
    int autoMinPct = 50, autoMaxPct = 100; // [upscaler] auto_min_percent / auto_max_percent (33..100)
    float camNear = 0.1f, camFar = 30000.0f, fovDeg = 50.0f; // the game's own in normal play
    int mipBias = 1;                // sharper texture mips when rendering below output resolution
    float mipBiasOffset = 0.0f;     // added to log2(render scale)
    char menuKey[64] = "insert";    // [menu] menu_key, canonical form ("insert", "home", "insert,home", ...)
    PadKeys pad;                    // [menu] controller
    int shotKey = -1;               // [menu] screenshot_key: kMenuKeyDefs index, -1 = off
    int menuTextPct = 100;          // [menu] text_size: 75..200 % of the normal menu size
    int menuTheme = 0;              // [menu] theme: kThemeKeys index
    char language[12] = "en";       // [menu] language: "en" or a code from the menu's Language list
    int frameGraph = 0;             // [menu] frame_graph: 1 = frame-time graph on screen while playing
    int frameGraphCorner = 1;       // [menu] frame_graph_corner: kCornerKeys index
};
static Settings g_set;          // edited by the menu
static Settings g_applied;      // what the hooks use (copied from g_set when no slider is being dragged)
static volatile bool g_menuOpen = false;
static bool g_dirty = false;
static ULONGLONG g_dirtyTick = 0;

static const char* const kUpKeys[] = { "dlss", "taa", "off", "fsr", "auto", "xess" }; // index = Upscaler value
static const char* const kModeKeys[] = { "dlaa", "quality", "balanced", "performance", "ultra_performance", "custom" };
static const double kModeScale[] = { 1.0, 2.0 / 3.0, 0.58, 0.5, 1.0 / 3.0, 0 };
static const double kFsrScale[] = { 1.0, 1 / 1.5, 1 / 1.7, 0.5, 1 / 3.0, 0 };       // FSR quality modes (per-dimension ratio)
static const char* const kFsrBackendKeys[] = { "auto", "amd_runtime", "builtin" };
static const char* const kFsrModeKeys[] = { "native_aa", "quality", "balanced", "performance", "ultra_performance", "custom" };
// XeSS uses FSR's render scales (100, 66.7, 58.8, 50, 33.3 %) under Intel's XeSS 2 names for those scales
static const char* const kXessModeKeys[] = { "native_aa", "ultra_quality", "quality", "balanced", "ultra_performance", "custom" };
static const char* const kThemeKeys[] = { "dark", "light", "classic", "high_contrast" };
static const char* const kCornerKeys[] = { "top_left", "top_right", "bottom_left", "bottom_right" };
static const char* const kPresetKeys[] = { "default", "K", "J", "L", "M", "F", "E" };
static const int kPresetValues[] = { 0, 11, 10, 12, 13, 6, 5 }; // NVSDK_NGX_DLSS_Hint_Render_Preset_* (SDK 310.9.16)
static void IniPath(wchar_t* p) { swprintf_s(p, MAX_PATH, L"%s\\relink_hook.ini", g_dir); }

// ================================================================ menu key ([menu] menu_key)
// Keys that open / close the menu. Up to kMaxMenuKeys of them (menu_key=insert,home). The menu key is hidden from the
// game's keyboard input (user32 key state, DirectInput keyboard, window key messages), so a key the game also uses does
// nothing in the game while it is the menu key. Default: Insert (unchanged from v20).
struct MenuKeyDef { const char* name; const char* label; int vk; uint8_t dik; };
static const MenuKeyDef kMenuKeyDefs[] = {
    { "insert", "Insert", VK_INSERT, 0xD2 }, { "home", "Home", VK_HOME, 0xC7 }, { "end", "End", VK_END, 0xCF },
    { "delete", "Delete", VK_DELETE, 0xD3 }, { "pageup", "Page Up", VK_PRIOR, 0xC9 }, { "pagedown", "Page Down", VK_NEXT, 0xD1 },
    { "pause", "Pause", VK_PAUSE, 0xC5 }, { "scrolllock", "Scroll Lock", VK_SCROLL, 0x46 },
    { "f1", "F1", VK_F1, 0x3B }, { "f2", "F2", VK_F2, 0x3C }, { "f3", "F3", VK_F3, 0x3D }, { "f4", "F4", VK_F4, 0x3E },
    { "f5", "F5", VK_F5, 0x3F }, { "f6", "F6", VK_F6, 0x40 }, { "f7", "F7", VK_F7, 0x41 }, { "f8", "F8", VK_F8, 0x42 },
    { "f9", "F9", VK_F9, 0x43 }, { "f10", "F10", VK_F10, 0x44 }, { "f11", "F11", VK_F11, 0x57 }, { "f12", "F12", VK_F12, 0x58 },
};
static const MenuKeyDef* FindKey(const char* name)
{
    for (const MenuKeyDef& d : kMenuKeyDefs) if (_stricmp(name, d.name) == 0) return &d;
    return _stricmp(name, "ins") == 0 ? &kMenuKeyDefs[0] : _stricmp(name, "del") == 0 ? &kMenuKeyDefs[3] : nullptr;
}
static constexpr int kMaxMenuKeys = 3;
static const MenuKeyDef* g_menuKeys[kMaxMenuKeys] = { &kMenuKeyDefs[0] };
static volatile int g_nMenuKeys = 1;
static char g_menuKeyLabel[96] = "Insert";

// Makes keys[0..n) the menu keys and rebuilds the label ("Insert or Home"); the canonical ini form goes to `canon`.
static void UseMenuKeys(const MenuKeyDef* const* keys, int n, char* canon, size_t canonN)
{
    char lab[96] = "", can[64] = "";
    for (int i = 0; i < n; ++i) {
        strcat_s(lab, i == 0 ? "" : (i == n - 1 ? " or " : ", ")); strcat_s(lab, keys[i]->label);
        if (i) strcat_s(can, ","); strcat_s(can, keys[i]->name);
    }
    if (n < g_nMenuKeys) g_nMenuKeys = n; // shrink before the slots change (the menu key is polled on the render thread)
    for (int i = 0; i < kMaxMenuKeys; ++i) g_menuKeys[i] = i < n ? keys[i] : nullptr;
    g_nMenuKeys = n;
    strcpy_s(g_menuKeyLabel, lab);
    if (canon) strcpy_s(canon, canonN, can);
}

// Parses "insert", "home", "insert,home" (separators: comma, |, +, space; case ignored). Unknown names are skipped and
// logged; with no valid name the default (Insert) is used. Writes the canonical form to `canon` (for the ini).
static void SetMenuKeys(const char* spec, char* canon, size_t canonN)
{
    const MenuKeyDef* keys[kMaxMenuKeys] = {}; int n = 0;
    char buf[128]; strncpy_s(buf, spec ? spec : "", _TRUNCATE);
    char* ctx = nullptr;
    for (char* tok = strtok_s(buf, ",|+ \t", &ctx); tok; tok = strtok_s(nullptr, ",|+ \t", &ctx)) {
        const MenuKeyDef* k = FindKey(tok);
        if (!k) { Log("relink_hook.ini: [menu] menu_key: unknown key name '%s' ignored", tok); continue; }
        bool dup = false; for (int i = 0; i < n; ++i) dup |= keys[i] == k;
        if (dup) continue;
        if (n == kMaxMenuKeys) { Log("relink_hook.ini: [menu] menu_key: at most %d keys, '%s' ignored", kMaxMenuKeys, tok); continue; }
        keys[n++] = k;
    }
    if (!n) { keys[n++] = &kMenuKeyDefs[0]; if (spec && spec[0]) Log("relink_hook.ini: [menu] menu_key has no usable key name, using Insert"); }
    UseMenuKeys(keys, n, canon, canonN);
}
const char* Overlay_MenuKeyName() { return g_menuKeyLabel; }
// The menu key(s) as shown in the menu. The log keeps g_menuKeyLabel; key names stay as printed on the keyboard.
static std::string MenuKeyText()
{
    if (!Lang_On()) return g_menuKeyLabel;
    std::string s; const int n = g_nMenuKeys;
    for (int i = 0; i < n; ++i) if (g_menuKeys[i]) { if (!s.empty()) s += i == n - 1 ? T(" or ") : ", "; s += g_menuKeys[i]->label; }
    return s;
}

// ReShade's menu key (no Ctrl / Shift / Alt; default Home). ReShade reads keys before the game and blocks them while its
// menu is open, so a key shared by both menus does not work reliably. For this session only, the mod's menu drops that
// key (or, when it is the only one, uses Insert, or End when ReShade uses Insert). relink_hook.ini is not changed.
static const MenuKeyDef* volatile g_menuKeyClash = nullptr; // ReShade's menu key, when it was one of ours
void Overlay_AvoidMenuKey(int vk)
{
    const MenuKeyDef* keys[kMaxMenuKeys] = {}; int n = 0; const MenuKeyDef* clash = nullptr;
    for (int i = 0; i < g_nMenuKeys; ++i) {
        if (!g_menuKeys[i]) continue;
        if (g_menuKeys[i]->vk == vk) clash = g_menuKeys[i]; else keys[n++] = g_menuKeys[i];
    }
    if (!clash) return;
    if (!n) keys[n++] = vk == VK_INSERT ? &kMenuKeyDefs[2] : &kMenuKeyDefs[0];
    UseMenuKeys(keys, n, nullptr, 0);
    g_menuKeyClash = clash;
    Log("menu key: %s is also ReShade's menu key; this session the menu opens with %s ([menu] menu_key unchanged)", clash->label, g_menuKeyLabel);
}
static std::string MenuKeyNote() // "" when there is none. Made when it is drawn (the clash is found on another thread).
{
    const MenuKeyDef* c = g_menuKeyClash; if (!c) return "";
    char b[600]; snprintf(b, sizeof(b), TF("%s is ReShade's menu key: this menu opens with %s while ReShade is installed."), c->label, MenuKeyText().c_str());
    return b;
}
static bool IsMenuVk(int vk)
{
    for (int i = 0; i < g_nMenuKeys; ++i) if (g_menuKeys[i] && g_menuKeys[i]->vk == vk) return true;
    return false;
}
static bool IsMenuDik(DWORD dik)
{
    for (int i = 0; i < g_nMenuKeys; ++i) if (g_menuKeys[i] && g_menuKeys[i]->dik == dik) return true;
    return false;
}
// The key for comparison screenshots: none while the menu opens with the same one.
int Overlay_ShotKey(const char** label)
{
    const int i = g_applied.shotKey;
    if (i < 0 || IsMenuVk(kMenuKeyDefs[i].vk)) return 0;
    *label = kMenuKeyDefs[i].label; return kMenuKeyDefs[i].vk;
}
static bool MenuKeyDown() // our own GetAsyncKeyState import (not the hooked game import)
{
    bool down = false;
    for (int i = 0; i < g_nMenuKeys; ++i) if (g_menuKeys[i]) down |= (GetAsyncKeyState(g_menuKeys[i]->vk) & 0x8000) != 0;
    return down;
}
// Esc that closed the menu is still down then: the game gets to see that key only when it has been let go of.
static std::atomic<ULONGLONG> g_escHidden{ 0 };      // until when; 0: not hidden
static bool EscHidden(bool down, ULONGLONG now)
{
    const ULONGLONG until = g_escHidden.load(std::memory_order_relaxed);
    if (!until) return false;
    if (down) { g_escHidden = now + 60; return true; }
    if (now < until) return true;
    g_escHidden = 0; return false;
}
static bool EscHidden() { return g_escHidden.load(std::memory_order_relaxed) && EscHidden((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0, GetTickCount64()); }
static constexpr DWORD kDikEsc = 0x01;
#ifdef RELINK_DEV
static bool g_testEsc = false;                       // RELINK_TEST_PRESS=<at>:esc
#endif
// DirectInput keyboard filters (also used by the developer build's self-test).
// GetDeviceState: 256-byte DIK array. While the menu is open everything reads "up"; otherwise only the menu key(s).
static void FilterKbState(uint8_t* data, DWORD cb, bool menuOpen)
{
    if (menuOpen) { memset(data, 0, cb); return; }
    for (int i = 0; i < g_nMenuKeys; ++i) if (g_menuKeys[i] && g_menuKeys[i]->dik < cb) data[g_menuKeys[i]->dik] = 0;
    if (kDikEsc < cb && data[kDikEsc] && EscHidden()) data[kDikEsc] = 0;
}
// GetDeviceData (buffered): DIDEVICEOBJECTDATA records of cbObj bytes, dwOfs = DIK code, dwData bit 7 = pressed.
// Menu key events are always dropped; while the menu is open presses are dropped and other releases kept.
static DWORD FilterKbData(uint8_t* p, DWORD n, DWORD cbObj, bool menuOpen)
{
    DWORD kept = 0;
    for (DWORD i = 0; i < n; ++i) {
        const DWORD ofs = *(DWORD*)(p + i * cbObj), val = *(DWORD*)(p + i * cbObj + 4);
        const bool keep = !IsMenuDik(ofs) && (!menuOpen || (val & 0x80) == 0) && !(ofs == kDikEsc && EscHidden());
        if (keep) { if (kept != i) memmove(p + kept * cbObj, p + i * cbObj, cbObj); ++kept; }
    }
    return kept;
}

static int KeyIndex(const char* v, const char* const* keys, int n, int def)
{
    for (int i = 0; i < n; ++i) if (_stricmp(v, keys[i]) == 0) return i;
    return def;
}

static int Clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static std::string PadPair(bool ini = false) // "LB + Menu", in the settings file "lb+menu"
{
    const PadKeys& k = g_set.pad; if (!k.On()) return "off";
    const PadButton &a = kPadButtons[k.hold], &b = kPadButtons[k.press];
    return ini ? std::string(a.key) + "+" + b.key : std::string(a.label) + " + " + b.label;
}

// A mod manager keeps the file in a folder of its own, the one here is a link to it: it must stay one.
static bool Linked(const wchar_t* p)
{
    const HANDLE h = CreateFileW(p, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION i{}; const bool link = GetFileInformationByHandle(h, &i) && (i.nNumberOfLinks > 1 || (i.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT));
    CloseHandle(h);
    return link;
}

static bool g_saveFailed = false; static ULONGLONG g_saveAgain = 0;
static void SaveSettings()
{
    if (g_saveFailed && GetTickCount64() < g_saveAgain) return;
    wchar_t p[MAX_PATH], made[MAX_PATH + 8]; IniPath(p); swprintf_s(made, L"%s.new", p);
    auto failed = [] {                               // write-protected, or another program holds it: not again in every frame
        const DWORD e = GetLastError(); static int logs = 0;
        g_saveFailed = true; g_saveAgain = GetTickCount64() + 5000;
        if (logs++ < 3) Log("could not write relink_hook.ini (error %lu), trying again every 5 seconds", e);
    };
    if (const DWORD a = GetFileAttributesW(p); a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY)) { SetLastError(ERROR_ACCESS_DENIED); return failed(); }
    // Written to a new file, which then takes the old one's place: after a power cut in between there is one of the two, not an empty one.
    FILE* f = nullptr;
    const bool fresh = _wfopen_s(&f, made, L"w") == 0 && f;
    if (!fresh && (_wfopen_s(&f, p, L"w") != 0 || !f)) return failed();
    fprintf(f,
        "; relink_hook settings. Change them in game in the menu (key: [menu] menu_key below); they are saved here.\n"
        "[menu]\n"
        "; key that opens and closes the menu: insert | home | end | delete | pageup | pagedown | pause | scrolllock | f1 .. f12\n"
        "; Several keys: menu_key=insert,home. The menu key is hidden from the game. Takes effect at the next start.\n"
        "menu_key=%s\n"
        "; controller buttons that open and close the menu: keep the first pressed and hold the second for half a second. off, or two of\n"
        ";   lb rb lt rt l3 r3 view menu a b x y up down left right   (PlayStation: LB is L1, LT is L2, View is Share or Create, Menu is Options)\n"
        ";   With menu as the second one it does not get in the way of Relink's own buttons.\n"
        "controller=%s\n"
        "; key that saves the same view with each upscaler, to compare them: off | one of the key names above\n"
        "screenshot_key=%s\n"
        "; menu text size in percent (75..200) and colours: dark | light | classic | high_contrast\n"
        "text_size=%d\n"
        "theme=%s\n"
        "; language of this menu: en, or a code from its Language list (translations may be machine made)\n"
        "language=%s\n"
        "; frame_graph: 1 = frame-time graph on screen while playing, 0 = only in the menu\n"
        "; frame_graph_corner: top_left | top_right | bottom_left | bottom_right\n"
        "frame_graph=%d\n"
        "frame_graph_corner=%s\n"
        "[upscaler]\n"
        "; mode: auto | dlss | fsr | xess | taa | off   (auto = DLSS on NVIDIA RTX, otherwise FSR, otherwise the game's TAA)\n"
        "; xess needs libxess.dll (part of the download) next to the mod; without it, xess works like auto\n"
        "mode=%s\n"
        "; dlss_quality: dlaa | quality | balanced | performance | ultra_performance | custom\n"
        "dlss_quality=%s\n"
        "; render scale in percent for dlss_quality=custom (33..100)\n"
        "dlss_custom_percent=%d\n"
        "; dlss_preset: default (automatic: K on RTX 20 / 30, otherwise NVIDIA's choice) | K | J (Transformer) | M | L (Transformer 2) | E | F (CNN, older)\n"
        "dlss_preset=%s\n"
        "; dlss_sharpening: 0 (off) .. 100   (AMD's RCAS sharpening applied after DLSS)\n"
        "dlss_sharpening=%d\n"
        "; moving_sharpening: sharpening on moving parts of the picture, for DLSS, FSR and XeSS: -1 = same as above, else 0 .. 100\n"
        "moving_sharpening=%d\n"
        "; internal render scale for the game's own TAA in percent (100 = native; lower uses the game's upscaler)\n"
        "taa_scale_percent=%d\n"
        "; texture detail below native resolution: 1 = texture LOD bias log2(render scale) (recommended), 0 = off\n"
        "mip_bias=%d\n"
        "; added to that bias: negative = sharper textures (more shimmer), positive = softer\n"
        "mip_bias_offset=%.2f\n"
        "; anisotropic_16x: 1 = 16x anisotropic filtering on the game's textures (the game uses 2x..8x), 0 = the game's own\n"
        "anisotropic_16x=%d\n"
        "; skip_game_passes: 1 = do not draw the game's own anti-aliasing and upscaling while DLSS, FSR or XeSS replaces them\n"
        ";                   (EXPERIMENTAL, saves a little GPU time), 0 = off. Takes effect at the next start.\n"
        "skip_game_passes=%d\n"
        "; auto_resolution: 1 = the render scale of DLSS, FSR or XeSS changes by itself to hold a frame rate (experimental), 0 = off\n"
        "auto_resolution=%d\n"
        "; auto_target_fps: 0 = the frame rate limit if one is set, otherwise the display's refresh rate, at most 120 (the game's own limit); else 20..500\n"
        "auto_target_fps=%d\n"
        "; lowest and highest render scale automatic resolution may use, in percent (33..100)\n"
        "auto_min_percent=%d\n"
        "auto_max_percent=%d\n",
        g_set.menuKey, PadPair(true).c_str(), g_set.shotKey < 0 ? "off" : kMenuKeyDefs[g_set.shotKey].name, g_set.menuTextPct, kThemeKeys[Clamp(g_set.menuTheme, 0, 3)], g_set.language, g_set.frameGraph ? 1 : 0, kCornerKeys[Clamp(g_set.frameGraphCorner, 0, 3)], kUpKeys[g_set.upscaler], kModeKeys[g_set.dlssMode], g_set.customPct, kPresetKeys[g_set.preset], g_set.dlssSharpPct, g_set.movingSharpPct, g_set.taaPct,
        g_set.mipBias, g_set.mipBiasOffset, g_set.af16, g_set.skipPasses, g_set.autoRes, g_set.autoTarget, g_set.autoMinPct, g_set.autoMaxPct);
    fprintf(f,
        "[fsr]\n"
        "; quality: native_aa | quality | balanced | performance | ultra_performance | custom\n"
        "quality=%s\n"
        "; render scale in percent for quality=custom (33..100)\n"
        "custom_percent=%d\n"
        "; version: auto (newest the AMD runtime offers for this GPU) or a name listed in the menu\n"
        "version=%s\n"
        "; backend: auto | amd_runtime | builtin   (auto = built-in under Proton / Steam Deck, otherwise the AMD runtime,\n"
        ";          falling back to built-in). builtin = FSR 3.1.4 run directly in DirectX 11 (experimental)\n"
        "backend=%s\n"
        "; sharpening 0 (off) .. 100\n"
        "sharpening=%d\n"
        "; reduce ghosting 0 (off, AMD's default) .. 3 (high): FSR 3.1 shading-change scale 1, 2, 4, 8\n"
        "reduce_ghosting=%d\n"
        "; 1: the colour input is gamma-encoded (default), 0: linear\n"
        "srgb_input=%d\n"
        "; the game's camera, used by FSR to find newly uncovered parts of the picture (measured in normal play: 0.1, 30000, 50)\n"
        "camera_near=%.3f\ncamera_far=%.1f\ncamera_fov_deg=%.1f\n",
        kFsrModeKeys[g_set.fsrMode], g_set.fsrCustomPct, g_set.fsrVersion, kFsrBackendKeys[g_set.fsrBackend], g_set.fsrSharpPct, g_set.fsrGhost, g_set.fsrSrgb,
        g_set.camNear, g_set.camFar, g_set.fovDeg);
    fprintf(f,
        "[xess]\n"
        "; quality: native_aa | ultra_quality (66.7%%) | quality (58.8%%) | balanced (50%%) | ultra_performance (33.3%%) | custom\n"
        "quality=%s\n"
        "; render scale in percent for quality=custom (33..100)\n"
        "custom_percent=%d\n"
        "; sharpening 0 (off) .. 100   (AMD's RCAS sharpening applied after XeSS)\n"
        "sharpening=%d\n",
        kXessModeKeys[g_set.xessMode], g_set.xessCustomPct, g_set.xessSharpPct);
    static const char* const kReflexKeys[] = { "off", "on", "boost" };
    fprintf(f,
        "[latency]\n"
        "; fps_limit: 0 = off, else 20..500. Uses Reflex's or Anti-Lag 2's driver limiter when those are on\n"
        "fps_limit=%d\n"
        "; reflex: off | on | boost   (NVIDIA Reflex low-latency mode; NVIDIA GPUs)\n"
        "reflex=%s\n"
        "; antilag2: 0 | 1   (AMD Anti-Lag 2; AMD Radeon RX 5000 and newer with a current driver)\n"
        "antilag2=%d\n",
        g_set.fpsLimit, kReflexKeys[Clamp(g_set.reflex, 0, 2)], g_set.antiLag2);
    fprintf(f,
        "[framegen]\n"
        "; mode: off | xefg | dlssg | fsrfg   (EXPERIMENTAL: Intel XeSS / NVIDIA DLSS / AMD FSR frame generation, one added picture for each one the game draws)\n"
        "; xefg needs libxess_fg.dll and libxell.dll next to the mod.\n"
        "; dlssg needs nvngx_dlssg.dll next to the mod and a GeForce RTX 40 or newer.\n"
        "; fsrfg needs amd_fidelityfx_framegeneration_dx12.dll next to the mod.\n"
        "; The menu can switch it on and off while the game runs.\n"
        "mode=%s\n"
        "; fps_limit: limit for the frames the game itself draws while it runs: 0 = automatic (just under half the display's\n"
        ";            refresh rate, or half of NVIDIA's Max Frame Rate if that is lower), else 20 or more; above the automatic\n"
        ";            value it has no effect\n"
        "fps_limit=%d\n"
        "; last: the one used last. It gets ready while the game loads (about 150 MB of memory), so that switching it on does not stop\n"
        ";       the picture for two seconds. off = nothing gets ready\n"
        "last=%s\n",
        FrameGen_Key(g_set.frameGen), g_set.frameGenFps, FrameGen_Key(g_set.frameGenLast));
    const DlssCalib& c = g_set.cal;
    fprintf(f,
        "[dlss_calibration]\n"
        "; used by DLSS and FSR. Only change these if the image looks wrong (shaky edges, smearing on motion); 0 = default\n"
        "flip_jitter_x=%d\nflip_jitter_y=%d\nflip_motion_x=%d\nflip_motion_y=%d\nno_jitter=%d\n"
        "; depth: 0 auto-detect, 1 standard, 2 reversed\n"
        "depth=%d\n"
        "; added to the engine's jitter index: -1, 0 or 1\n"
        "jitter_frame_offset=%d\n",
        c.flipJitX, c.flipJitY, c.flipMvX, c.flipMvY, c.noJitter, c.depthMode, c.jitterFrameOffset);
    bool ok = !ferror(f) && fflush(f) == 0; if (ok && fresh && !g_saveFailed) _commit(_fileno(f)); // takes the disk some milliseconds: not at every new try
    ok = fclose(f) == 0 && ok;
    if (fresh) {                                     // the copy: for a file somebody links to or holds open
        ok = ok && ((!Linked(p) && MoveFileExW(made, p, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) || CopyFileW(made, p, FALSE));
        const DWORD e = GetLastError(); DeleteFileW(made); SetLastError(e);
    }
    if (!ok) return failed();
    g_dirty = g_saveFailed = false;
    Log("settings saved: mode=%s dlss_quality=%s custom=%d%% preset=%s sharpening=%d taa_scale=%d%%",
        kUpKeys[g_set.upscaler], kModeKeys[g_set.dlssMode], g_set.customPct, kPresetKeys[g_set.preset], g_set.dlssSharpPct, g_set.taaPct);
}

// The ini file, by its wide name. (With the functions for the system's code page, a game folder with letters outside of it was not
// found: every start began with the default settings and wrote them over the player's.)
static DWORD IniStr(const char* section, const char* key, const char* def, char* out, DWORD n, const wchar_t* path)
{
    wchar_t s[64], k[64], d[128], v[256];
    swprintf_s(s, L"%hs", section); swprintf_s(k, L"%hs", key); swprintf_s(d, L"%hs", def);
    GetPrivateProfileStringW(s, k, d, v, _countof(v), path);
    if (!WideCharToMultiByte(CP_ACP, 0, v, -1, out, (int)n, nullptr, nullptr)) out[n - 1] = 0; // longer than there is room for
    return (DWORD)strlen(out);
}
static int IniInt(const char* section, const char* key, int def, const wchar_t* path)
{
    wchar_t s[64], k[64]; swprintf_s(s, L"%hs", section); swprintf_s(k, L"%hs", key);
    return (int)GetPrivateProfileIntW(s, k, def, path);
}

void Overlay_Init()
{
    wchar_t path[MAX_PATH]; IniPath(path);
    char v[64];
    // read here, before the first-run defaults below can be written: an ini with only [framegen] keeps it
    auto fgKind = [&](const char* key) { IniStr("framegen", key, "off", v, sizeof(v), path); return FrameGen_FromKey(v); };
    g_set.frameGen = fgKind("mode"); g_set.frameGenLast = fgKind("last"); FrameGen_UsedLast(g_set.frameGenLast);
    { const int fl = IniInt("framegen", "fps_limit", 0, path); g_set.frameGenFps = fl <= 0 ? 0 : Clamp(fl, 20, 500); }
    FrameGen_Choose(g_set.frameGen, g_set.frameGenFps);
    {   // menu key first: also read when the rest of the file is missing (a user who only wrote [menu])
        char mk[128] = "";
        const bool haveKey = IniStr("menu", "menu_key", "", mk, sizeof(mk), path) > 0;
        SetMenuKeys(haveKey ? mk : "insert", g_set.menuKey, sizeof(g_set.menuKey));
        Log("menu key: %s%s", g_menuKeyLabel, haveKey ? "" : " (default)");
        const bool havePad = IniStr("menu", "controller", "", v, sizeof(v), path) > 0;
        g_set.pad = {};
        if (havePad && !PadParse(v, g_set.pad)) Log("relink_hook.ini: [menu] controller: '%s' is not two different buttons, using %s", v, PadPair().c_str());
        Log("controller: %s%s", PadPair().c_str(), havePad ? "" : " (default)");
        // Off until one is chosen, other mods use such keys too. Up to v22.0 it was always F8: who has used it keeps it.
        const bool haveShot = IniStr("menu", "screenshot_key", "", v, sizeof(v), path) > 0;
        if (!haveShot) { wchar_t shots[MAX_PATH]; swprintf_s(shots, L"%s\\relink_shots", g_dir); strcpy_s(v, GetFileAttributesW(shots) != INVALID_FILE_ATTRIBUTES ? "f8" : "off"); }
        const MenuKeyDef* const shot = FindKey(v); g_set.shotKey = shot ? (int)(shot - kMenuKeyDefs) : -1;
        if (!shot && _stricmp(v, "off") != 0) Log("relink_hook.ini: [menu] screenshot_key: unknown key name '%s', no key is used", v);
        Log("screenshot key: %s%s%s", shot ? shot->label : "off", haveShot ? "" : shot ? " (used before)" : " (default)", shot && IsMenuVk(shot->vk) ? ", not used: it opens the menu" : "");
        g_set.menuTextPct = Clamp(IniInt("menu", "text_size", 100, path), 75, 200);
        IniStr("menu", "theme", "dark", v, sizeof(v), path);
        g_set.menuTheme = KeyIndex(v, kThemeKeys, 4, 0);
        IniStr("menu", "language", "en", v, sizeof(v), path);
        for (char& c : v) if (c == '_') c = '-'; // pt_BR = pt-BR
        if (LangCodeOk(v)) strcpy_s(g_set.language, v); // at most 11 characters
        g_set.frameGraph = IniInt("menu", "frame_graph", 0, path) != 0;
        IniStr("menu", "frame_graph_corner", "top_right", v, sizeof(v), path);
        g_set.frameGraphCorner = KeyIndex(v, kCornerKeys, 4, 1);
        if ((!haveKey || !haveShot || !havePad) && IniStr("upscaler", "mode", "", v, sizeof(v), path)) g_dirty = true; // an older ini: add them
#ifdef RELINK_DEV
        wchar_t ev[8];
        if (DevEnv(L"RELINK_TEST_KEYFILTER", ev, 8) && ev[0] == L'1') {
            // self-test of the menu-key filters with the configured key(s) plus a non-menu key (A, DIK 0x1E)
            bool ok = IsMenuVk(g_menuKeys[0]->vk) && !IsMenuVk('A');
            uint8_t st[256]; memset(st, 0x80, sizeof(st));
            FilterKbState(st, 256, false);
            for (int i = 0; i < g_nMenuKeys; ++i) ok &= st[g_menuKeys[i]->dik] == 0;
            ok &= st[0x1E] == 0x80;
            struct Rec { DWORD ofs, data, ts, seq; UINT_PTR app; } recs[4] = {
                { g_menuKeys[0]->dik, 0x80 }, { 0x1E, 0x80 }, { g_menuKeys[0]->dik, 0x00 }, { 0x1E, 0x00 } };
            DWORD k = FilterKbData((uint8_t*)recs, 4, sizeof(Rec), false);
            ok &= k == 2 && recs[0].ofs == 0x1E && recs[0].data == 0x80 && recs[1].ofs == 0x1E && recs[1].data == 0;
            struct Rec r2[2] = { { 0x1E, 0x80 }, { 0x1E, 0x00 } };
            k = FilterKbData((uint8_t*)r2, 2, sizeof(Rec), true);
            ok &= k == 1 && r2[0].data == 0;
            // Esc that closed the menu: hidden while it is down and for a moment after that, then its next press is the game's
            g_escHidden = 1060; ok &= EscHidden(true, 1500) && EscHidden(false, 1530) && !EscHidden(false, 1600) && !EscHidden(true, 9000);
            Log("key filter self-test (%s): %s", g_menuKeyLabel, ok ? "OK" : "FAILED");
        }
#endif
    }
    if (IniStr("upscaler", "mode", "", v, sizeof(v), path)) {
        g_set.upscaler = KeyIndex(v, kUpKeys, 6, kUpAuto);
        IniStr("upscaler", "dlss_quality", "quality", v, sizeof(v), path);
        g_set.dlssMode = KeyIndex(v, kModeKeys, kDlssModeCount, kDlssQuality);
        g_set.customPct = Clamp(IniInt("upscaler", "dlss_custom_percent", 67, path), 33, 100);
        IniStr("upscaler", "dlss_preset", "default", v, sizeof(v), path);
        g_set.preset = KeyIndex(v, kPresetKeys, 7, 0);
        g_set.dlssSharpPct = Clamp(IniInt("upscaler", "dlss_sharpening", 0, path), 0, 100);
        g_set.movingSharpPct = Clamp(IniInt("upscaler", "moving_sharpening", -1, path), -1, 100);
        g_set.taaPct = Clamp(IniInt("upscaler", "taa_scale_percent", 100, path), 33, 100);
        g_set.mipBias = IniInt("upscaler", "mip_bias", 1, path) != 0;
        g_set.af16 = IniInt("upscaler", "anisotropic_16x", 0, path) != 0;
        g_set.skipPasses = IniInt("upscaler", "skip_game_passes", 0, path) != 0;
        g_set.autoRes = IniInt("upscaler", "auto_resolution", 0, path) != 0;
        { const int t = IniInt("upscaler", "auto_target_fps", 0, path); g_set.autoTarget = t <= 0 ? 0 : Clamp(t, 20, 500); }
        g_set.autoMinPct = Clamp(IniInt("upscaler", "auto_min_percent", 50, path), 33, 100);
        g_set.autoMaxPct = Clamp(IniInt("upscaler", "auto_max_percent", 100, path), g_set.autoMinPct, 100);
        IniStr("xess", "quality", "ultra_quality", v, sizeof(v), path);
        g_set.xessMode = KeyIndex(v, kXessModeKeys, kDlssModeCount, kDlssQuality);
        g_set.xessCustomPct = Clamp(IniInt("xess", "custom_percent", 67, path), 33, 100);
        g_set.xessSharpPct = Clamp(IniInt("xess", "sharpening", 0, path), 0, 100);
        { char b[32]; IniStr("upscaler", "mip_bias_offset", "0", b, sizeof(b), path);
          float x = (float)atof(b); g_set.mipBiasOffset = x < -1.0f ? -1.0f : x > 1.0f ? 1.0f : x; }
        DlssCalib& c = g_set.cal;
        c.flipJitX = IniInt("dlss_calibration", "flip_jitter_x", 0, path) != 0;
        c.flipJitY = IniInt("dlss_calibration", "flip_jitter_y", 0, path) != 0;
        c.flipMvX = IniInt("dlss_calibration", "flip_motion_x", 0, path) != 0;
        c.flipMvY = IniInt("dlss_calibration", "flip_motion_y", 0, path) != 0;
        c.noJitter = IniInt("dlss_calibration", "no_jitter", 0, path) != 0;
        c.depthMode = Clamp(IniInt("dlss_calibration", "depth", 0, path), 0, 2);
        c.jitterFrameOffset = Clamp(IniInt("dlss_calibration", "jitter_frame_offset", 0, path), -1, 1);
        IniStr("fsr", "quality", "quality", v, sizeof(v), path);
        g_set.fsrMode = KeyIndex(v, kFsrModeKeys, kDlssModeCount, kDlssQuality);
        g_set.fsrCustomPct = Clamp(IniInt("fsr", "custom_percent", 67, path), 33, 100);
        IniStr("fsr", "version", "auto", g_set.fsrVersion, sizeof(g_set.fsrVersion), path);
        g_set.fsrSharpPct = Clamp(IniInt("fsr", "sharpening", 0, path), 0, 100);
        g_set.fsrGhost = Clamp(IniInt("fsr", "reduce_ghosting", 0, path), 0, 3);
        g_set.fsrSrgb = IniInt("fsr", "srgb_input", 1, path) != 0;
        IniStr("fsr", "backend", "auto", v, sizeof(v), path);
        g_set.fsrBackend = KeyIndex(v, kFsrBackendKeys, 3, kFsrBackendAuto);
        auto rf = [&](const char* k, float def, float lo, float hi) {
            char b[32]; IniStr("fsr", k, "", b, sizeof(b), path);
            float x = b[0] ? (float)atof(b) : def; return x < lo ? lo : x > hi ? hi : x; };
        g_set.camNear = rf("camera_near", 0.1f, 0.001f, 100.0f);
        g_set.camFar = rf("camera_far", 30000.0f, 1.0f, 1e7f);
        g_set.fovDeg = rf("camera_fov_deg", 50.0f, 10.0f, 150.0f);
        if (g_set.camFar == 3000.0f && g_set.fovDeg == 55.0f) { g_set.camFar = 30000.0f; g_set.fovDeg = 50.0f; } // the guesses every ini got up to v20.4
        { const int fl = IniInt("latency", "fps_limit", 0, path); g_set.fpsLimit = fl <= 0 ? 0 : Clamp(fl, 20, 500); }
        { static const char* const kReflexKeys[] = { "off", "on", "boost" };
          IniStr("latency", "reflex", "off", v, sizeof(v), path); g_set.reflex = KeyIndex(v, kReflexKeys, 3, 0); }
        g_set.antiLag2 = IniInt("latency", "antilag2", 0, path) != 0;
        g_applied = g_set;
        Log("relink_hook.ini: mode=%s dlss_quality=%s custom=%d%% preset=%s sharpening=%d taa_scale=%d%%",
            kUpKeys[g_set.upscaler], kModeKeys[g_set.dlssMode], g_set.customPct, kPresetKeys[g_set.preset], g_set.dlssSharpPct, g_set.taaPct);
        return;
    }
    // First run of this version: carry over the v7/v8 experiment setting ([render] scale_percent) if present.
    g_set.taaPct = Clamp(IniInt("render", "scale_percent", 100, path), 33, 100);
    g_set.upscaler = kUpAuto; // works out of the box: DLSS Quality on NVIDIA RTX, otherwise FSR Quality
    g_applied = g_set;
    Log("relink_hook.ini: no [upscaler] section, writing defaults (automatic: DLSS on NVIDIA RTX, otherwise FSR; Quality)");
    SaveSettings();
}

// Automatic: DLSS unless it failed (or the GPU is known not to be NVIDIA), then FSR unless it failed, then the game's
// TAA at native resolution. Each backend is tried once when picked, so a failure moves on to the next one.
static int AutoPick()
{
    const unsigned v = Hook_AdapterVendor();
    if (!Dlss_Failed() && (v == 0 || v == 0x10DE)) return kUpDLSS;
    if (!Fsr_Failed()) return kUpFSR;
    return kUpGameTAA;
}
// XeSS chosen, but libxess.dll is not there or this is Proton: works like Automatic. Only the running
// copy of the settings changes, the ini keeps mode=xess for when the file is added.
static bool ActsAuto(int upscaler) { return upscaler == kUpAuto || (upscaler == kUpXeSS && Xess_Offer() != kXessOffered); }
static void ResolveAuto(Settings& s)
{
    if (!ActsAuto(s.upscaler)) return;
    if (s.upscaler == kUpXeSS) {
        static std::atomic<bool> told{ false };
        if (!told.exchange(true)) Log("XeSS is the saved choice but %s: working like Automatic", Xess_Offer() == kXessNoProton ? "not available under Proton" : "libxess.dll is missing");
    }
    s.upscaler = AutoPick();
    if (s.upscaler == kUpGameTAA) s.taaPct = 100; // nothing to upscale with: render at native resolution
    static std::atomic<int> last{ -1 };
    if (last.exchange(s.upscaler) != s.upscaler)
        Log("upscaler automatic: %s", s.upscaler == kUpDLSS ? "using DLSS" : s.upscaler == kUpFSR ? "using FSR (DLSS not available)"
                                      : "using the game's TAA at native resolution (neither DLSS nor FSR available)");
}

static Settings Effective();
int Overlay_Upscaler() { return Effective().upscaler; }
bool Overlay_MenuOpen() { return g_menuOpen; }
static volatile int g_forcePreset = -1;             // screenshots with Ctrl: temporary preset (kPresetKeys index, -1 = the menu setting)
void Overlay_ForceDlssPreset(int idx) { g_forcePreset = idx; }
int Overlay_DlssPresetValue() { const int f = g_forcePreset; return kPresetValues[Clamp(f >= 0 ? f : g_applied.preset, 0, 6)]; }
// Resolution audit (F9): a temporary DLSS mode on top of the menu settings, never written to the ini.
static volatile int g_forceMode = -1;
void Overlay_ForceDlssMode(int mode) { g_forceMode = mode; }
static volatile int g_forceUp = -1, g_forceLevel = kDlssQuality, g_forceTaa = 100;
static volatile int g_forceSharp = -1, g_forceMip = -1, g_forceAf = -1;
void Overlay_ForceExtras(int dlssSharpPct, int mipBias, int af16) { g_forceSharp = dlssSharpPct; g_forceMip = mipBias; g_forceAf = af16; }
void Overlay_ForceUpscaler(int upscaler, int level, int taaPct)
{
    g_forceLevel = Clamp(level, 0, kDlssModeCount - 2); g_forceTaa = Clamp(taaPct, 33, 100);
    MemoryBarrier();
    g_forceUp = upscaler;
}
int Overlay_MenuQualityLevel()
{
    Settings s = g_applied; ResolveAuto(s);
    const int m = s.upscaler == kUpDLSS ? s.dlssMode : s.upscaler == kUpFSR ? s.fsrMode : s.upscaler == kUpXeSS ? s.xessMode : kDlssQuality;
    return m == kDlssCustom ? kDlssQuality : Clamp(m, 0, kDlssModeCount - 2);
}
double Overlay_LevelScale(int upscaler, int level)
{
    const int l = Clamp(level, 0, kDlssModeCount - 2);
    return upscaler == kUpFSR || upscaler == kUpXeSS ? kFsrScale[l] : kModeScale[l];
}
static Settings Effective()
{
    Settings s = g_applied;
    ResolveAuto(s);
    const int f = g_forceMode;
    const int up = g_forceUp;
    if (up >= 0) {
        MemoryBarrier();
        s.upscaler = up;
        if (up == kUpDLSS) s.dlssMode = g_forceLevel;
        else if (up == kUpFSR) s.fsrMode = g_forceLevel;
        else if (up == kUpXeSS) s.xessMode = g_forceLevel;
        else if (up == kUpGameTAA) s.taaPct = g_forceTaa;
    }
    if (f >= 0 && f < kDlssModeCount && s.upscaler == kUpDLSS) s.dlssMode = f;
    if (g_forceSharp >= 0) s.dlssSharpPct = s.fsrSharpPct = s.xessSharpPct = g_forceSharp;
    if (g_forceMip >= 0) s.mipBias = g_forceMip;
    if (g_forceAf >= 0) s.af16 = g_forceAf;
    return s;
}
int Overlay_DlssMode() { return Effective().dlssMode; }
int Overlay_DlssSharpenPct() { return Clamp(Effective().dlssSharpPct, 0, 100); }
int Overlay_MovingSharpenPct() { return g_forceSharp >= 0 ? -1 : Clamp(g_applied.movingSharpPct, -1, 100); } // fixed-sharpness screenshots: same
// Frame generation has its own limit (while it adds pictures), and no Reflex or Anti-Lag 2 beside it: they hang on the game's
// Direct3D 11 device, which presents nothing then, so Reflex does not hold a limit there (30 -> 49 ms delay in the game). On the generator's
// device its low-latency mode changes nothing either; only its Sleep is of use, see Latency_FgStart in latency.cpp.
int Overlay_FpsLimit() { const int gen = FrameGen_RealLimit(); return gen > 0 ? gen : g_applied.fpsLimit; }
int Overlay_ReflexMode() { return FrameGen_Active() ? 0 : Clamp(g_applied.reflex, 0, 2); }
bool Overlay_AntiLag2() { return !FrameGen_Active() && g_applied.antiLag2 != 0; }
bool Overlay_SkipGamePasses() { return g_applied.skipPasses != 0; }
void Overlay_GetDlssCalib(DlssCalib* c) { *c = g_applied.cal; }
int Overlay_FsrBackend() { return g_applied.fsrBackend; }
void Overlay_GetFsrSettings(FsrSettings* o)
{
    const Settings s = Effective();
    o->mode = s.fsrMode; o->sharpenPct = s.fsrSharpPct; o->srgb = s.fsrSrgb != 0;
    strncpy_s(o->version, s.fsrVersion, _TRUNCATE);
    o->backend = s.fsrBackend;
    static const float kScs[4] = { 1.0f, 2.0f, 4.0f, 8.0f };
    o->shadingChangeScale = kScs[Clamp(s.fsrGhost, 0, 3)];
    o->camNear = s.camNear; o->camFar = s.camFar; o->fovDeg = s.fovDeg;
}

void Overlay_GetXessSettings(XessSettings* o)
{
    const Settings s = Effective();
    o->mode = s.xessMode; o->sharpenPct = s.xessSharpPct;
}
bool Overlay_Anisotropic16() { return Effective().af16 != 0; }

static double RenderScaleOf(const Settings& s);
static bool AutoResOn(const Settings& s);
float Overlay_MipBias()
{
    const Settings s = Effective();
    if (!s.mipBias || s.upscaler == kUpOff) return 0.0f;
    const double sc = AutoResOn(s) ? AutoRes_Scale() : RenderScaleOf(s);
    if (sc >= 0.999) return 0.0f; // native resolution (DLAA / Native AA / TAA 100%): nothing to compensate
    float b = (float)(log2(sc) + s.mipBiasOffset);
    return b < -3.0f ? -3.0f : b > 0.0f ? 0.0f : b;
}

// Automatic resolution applies to DLSS, FSR and XeSS, never while screenshots or F9 force a setting, never when another
// tool wraps D3D11 (no upscaler then).
static bool AutoResOn(const Settings& s)
{
    return s.autoRes && (s.upscaler == kUpDLSS || s.upscaler == kUpFSR || s.upscaler == kUpXeSS) && g_forceUp < 0 && g_forceMode < 0 && !Hook_D3DWrapped();
}
bool Overlay_AutoRes() { return AutoResOn(Effective()); }
bool Overlay_AutoResConfig(int* targetFps, int* minPct, int* maxPct, double* startScale)
{
    const Settings s = Effective();
    *targetFps = s.autoTarget; *minPct = s.autoMinPct; *maxPct = s.autoMaxPct; *startScale = RenderScaleOf(s);
    return AutoResOn(s);
}
double Overlay_RenderScale() { const Settings s = Effective(); return AutoResOn(s) ? AutoRes_Scale() : RenderScaleOf(s); }
static double RenderScaleOf(const Settings& s)
{
    switch (s.upscaler) {
    case kUpDLSS: return s.dlssMode == kDlssCustom ? s.customPct / 100.0 : kModeScale[Clamp(s.dlssMode, 0, kDlssModeCount - 2)];
    case kUpFSR: return s.fsrMode == kDlssCustom ? s.fsrCustomPct / 100.0 : kFsrScale[Clamp(s.fsrMode, 0, kDlssModeCount - 2)];
    case kUpXeSS: return s.xessMode == kDlssCustom ? (s.xessCustomPct > 33 ? s.xessCustomPct / 100.0 : 1 / 3.0) : /* XeSS takes a third and more */ kFsrScale[Clamp(s.xessMode, 0, kDlssModeCount - 2)];
    case kUpGameTAA: return s.taaPct / 100.0;
    default: return 1.0; // Off: native resolution, no upscaler
    }
}

// ================================================================ vtable patch registry
// Class-wide vtable patches (COM vtables live in the DLL's read-only data). Originals are kept per (vtable, slot)
// so several classes (ANSI/Unicode DirectInput, different swapchain classes) can be hooked side by side.
struct VtPatch { void** vt; int slot; void* orig; };
static VtPatch g_vtp[64];
static int g_nVtp = 0;
static CRITICAL_SECTION g_vtpLock;
static bool g_vtpInit = false;

static void* Orig(void* obj, int slot)
{
    void** vt = *(void***)obj;
    for (int i = 0; i < g_nVtp; ++i) if (g_vtp[i].vt == vt && g_vtp[i].slot == slot) return g_vtp[i].orig;
    return nullptr;
}

static bool PatchVt(void* obj, int slot, void* hook, const char* what)
{
    void** vt = *(void***)obj;
    if (vt[slot] == hook) return true;
    EnterCriticalSection(&g_vtpLock);
    bool ok = false;
    if (vt[slot] != hook && g_nVtp < 64) {
        DWORD old;
        if (VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) {
            g_vtp[g_nVtp++] = { vt, slot, vt[slot] };
            InterlockedExchangePointer(&vt[slot], hook);
            VirtualProtect(&vt[slot], sizeof(void*), old, &old);
            Log("overlay: hooked %s (vtable %p slot %d)", what, vt, slot);
            ok = true;
        }
    } else ok = vt[slot] == hook;
    LeaveCriticalSection(&g_vtpLock);
    return ok;
}

// ================================================================ game IAT hooks (exe imports only)

static bool PatchIat(IatHook& h)
{
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    HMODULE m = GetModuleHandleA(h.dll);
    void* real = m ? (void*)GetProcAddress(m, h.func) : nullptr;
    for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp((const char*)(base + imp->Name), h.dll) != 0) continue;
        auto names = imp->OriginalFirstThunk ? (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk) : nullptr;
        auto th = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (int i = 0; th[i].u1.Function; ++i) {
            void** slot = (void**)&th[i].u1.Function;
            bool match;
            if (names && !IMAGE_SNAP_BY_ORDINAL(names[i].u1.Ordinal))
                match = strcmp((const char*)((IMAGE_IMPORT_BY_NAME*)(base + names[i].u1.AddressOfData))->Name, h.func) == 0;
            else match = real && *slot == real;
            if (!match) continue;
            if (*slot == h.hook) return true;
            if (h.logged && *slot != real) return true; // somebody hooked it after us and calls ours: hooking again would have the two call each other for ever
            HMODULE owner = nullptr; // unresolved slots (DRM stub not done yet) do not point into a loaded module
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)*slot, &owner) ||
                owner == (HMODULE)base) return false;
            h.orig = *slot; // current target (the real function, or whoever hooked it before us)
            DWORD old;
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
            InterlockedExchangePointer(slot, h.hook);
            VirtualProtect(slot, sizeof(void*), old, &old);
            Log("IAT hook %s!%s %s", h.dll, h.func, h.logged ? "re-armed" : "armed");
            h.logged = true;
            return true;
        }
    }
    return false;
}
bool PatchExeIat(IatHook& h) { return PatchIat(h); }

// --- input hooks
static POINT g_frozenCursor{};
static POINT g_lastGameCursor{};
static ULONGLONG g_lastGameCursorTick = 0;
static RECT g_gameClip{};
static bool g_gameClipSet = false;

static SHORT WINAPI H_GetAsyncKeyState(int vk);
static SHORT WINAPI H_GetKeyState(int vk);
static BOOL WINAPI H_SetCursorPos(int x, int y);
static BOOL WINAPI H_GetCursorPos(LPPOINT p);
static BOOL WINAPI H_ClipCursor(const RECT* r);
static DWORD WINAPI H_XInputGetState(DWORD i, XINPUT_STATE* s);
static void PadRead(DWORD i, XINPUT_STATE* s, bool game);
static HRESULT WINAPI H_CreateDXGIFactory2(UINT flags, REFIID riid, void** out);
static HRESULT WINAPI H_DirectInput8Create(HINSTANCE h, DWORD v, REFIID r, LPVOID* o, LPUNKNOWN u);

enum { kIatFactory, kIatAsyncKey, kIatKey, kIatSetCursor, kIatGetCursor, kIatClip, kIatXInput, kIatDinput, kIatCount };
static IatHook g_iat[kIatCount] = {
    { "dxgi.dll", "CreateDXGIFactory2", (void*)&H_CreateDXGIFactory2 },
    { "user32.dll", "GetAsyncKeyState", (void*)&H_GetAsyncKeyState },
    { "user32.dll", "GetKeyState", (void*)&H_GetKeyState },
    { "user32.dll", "SetCursorPos", (void*)&H_SetCursorPos },
    { "user32.dll", "GetCursorPos", (void*)&H_GetCursorPos },
    { "user32.dll", "ClipCursor", (void*)&H_ClipCursor },
    { "xinput9_1_0.dll", "XInputGetState", (void*)&H_XInputGetState },
    { "dinput8.dll", "DirectInput8Create", nullptr }, // plugin mode only (as the dinput8 proxy the export itself wraps it)
};
void Overlay_SetPluginMode(bool plugin) { g_iat[kIatDinput].hook = plugin ? (void*)&H_DirectInput8Create : nullptr; }

static SHORT WINAPI H_GetAsyncKeyState(int vk)
{
    if (g_menuOpen || IsMenuVk(vk) || (vk == VK_ESCAPE && EscHidden())) return 0;
    return ((SHORT(WINAPI*)(int))g_iat[kIatAsyncKey].orig)(vk);
}
static SHORT WINAPI H_GetKeyState(int vk)
{
    if (g_menuOpen || IsMenuVk(vk) || (vk == VK_ESCAPE && EscHidden())) return 0;
    return ((SHORT(WINAPI*)(int))g_iat[kIatKey].orig)(vk);
}
static BOOL WINAPI H_SetCursorPos(int x, int y)
{
    g_lastGameCursor = { x, y }; g_lastGameCursorTick = GetTickCount64();
    if (g_menuOpen) return TRUE;
    return ((BOOL(WINAPI*)(int, int))g_iat[kIatSetCursor].orig)(x, y);
}
static BOOL WINAPI H_GetCursorPos(LPPOINT p)
{
    if (g_menuOpen && p) { *p = g_frozenCursor; return TRUE; }
    return ((BOOL(WINAPI*)(LPPOINT))g_iat[kIatGetCursor].orig)(p);
}
static BOOL WINAPI H_ClipCursor(const RECT* r)
{
    g_gameClipSet = r != nullptr; if (r) g_gameClip = *r;
    if (g_menuOpen) return TRUE;
    return ((BOOL(WINAPI*)(const RECT*))g_iat[kIatClip].orig)(r);
}
static DWORD WINAPI H_XInputGetState(DWORD i, XINPUT_STATE* s)
{
    static std::atomic<bool> said{ false };          // for problem reports: "my controller does not open the menu"
    if (!said.load(std::memory_order_relaxed) && !said.exchange(true)) Log("controllers: the game asks for them (XInputGetState)");
    DWORD r = ((DWORD(WINAPI*)(DWORD, XINPUT_STATE*))g_iat[kIatXInput].orig)(i, s);
    if (r == ERROR_SUCCESS) Latency_OnInputRead();
    PadRead(i, r == ERROR_SUCCESS ? s : nullptr, true);
    return r;
}

// --- controllers (pad.h)
static SRWLOCK g_padLock = SRWLOCK_INIT;              // the game reads on a thread of its own
static struct { Pad pad; ULONGLONG gameRead; } g_pads[XUSER_MAX_COUNT];
static std::atomic<uint32_t> g_padSeen{ 0 };          // a bit for each connected one the game has read
static std::atomic<bool> g_padPressed{ false };       // the two buttons were held long enough
static std::atomic<ULONGLONG> g_padQuiet{ 0 };        // the menu has just closed: until then still nothing for the game

// Every state that is read. s: null = not connected. game: it gets what Filter leaves of it, else the read is our own.
static void PadRead(DWORD i, XINPUT_STATE* s, bool game)
{
    if (i >= XUSER_MAX_COUNT) return;
    const uint32_t bit = 1u << i; static int logs = 0;
    if (!s) {
        if (!(g_padSeen.load(std::memory_order_relaxed) & bit)) return; // an empty place, asked in every frame perhaps
        AcquireSRWLockExclusive(&g_padLock); g_pads[i].pad = {}; ReleaseSRWLockExclusive(&g_padLock);
        if ((g_padSeen.fetch_and(~bit) & bit) && logs++ < 20) Log("controller %lu: gone", i + 1);
        return;
    }
    const ULONGLONG t = GetTickCount64();
    AcquireSRWLockExclusive(&g_padLock);
    Pad& p = g_pads[i].pad; const PadKeys k = g_set.pad;
    if (p.OnRead(s->Gamepad, k, t)) g_padPressed = true;
    if (game) { g_pads[i].gameRead = t; p.Filter(*s, k, t, g_menuOpen || t < g_padQuiet); }
    ReleaseSRWLockExclusive(&g_padLock);
    if (!(g_padSeen.fetch_or(bit) & bit) && logs++ < 20) Log("controller %lu: the game reads it, %s opens the menu", i + 1, k.On() ? PadPair().c_str() : "nothing on it");
}

// Once per frame: true when the two buttons were held long enough. One that the game does not read at the moment is read here.
static bool PadTick()
{
    const uint32_t seen = g_padSeen.load(std::memory_order_relaxed);
    if (!seen) return false;
    const ULONGLONG t = GetTickCount64();
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        if (!(seen >> i & 1)) continue;
        AcquireSRWLockShared(&g_padLock); const ULONGLONG last = g_pads[i].gameRead; ReleaseSRWLockShared(&g_padLock);
        if (t - last < 250) continue;
        XINPUT_STATE s{};
        const DWORD r = ((DWORD(WINAPI*)(DWORD, XINPUT_STATE*))g_iat[kIatXInput].orig)(i, &s);
        PadRead(i, r == ERROR_SUCCESS ? &s : nullptr, false);
    }
    if (!g_padPressed.exchange(false)) return false;
    static ULONGLONG last = 0; const bool twin = t - last < kPadHoldMs - 100; last = t; // one controller can be in two places (Steam Input): once is enough
    return !twin;
}

// The controllers' buttons for the menu. ImGui's own reading (switched off in build.cmd) knows only the first controller, and
// finds it only if it is there at the start.
static bool g_padInUse = false;       // the menu was opened or last moved with a controller, not with the mouse
static ImVec2 g_padMouse;             // where the mouse was then
static uint32_t g_padHeld = 0;        // down since before the menu opened: not for the menu either until let go of
static bool g_padWaiting = false;     // both buttons are down and may be about to close the menu: the second one is not for its settings
static void PadFeed(ImGuiIO& io)
{
    XINPUT_GAMEPAD g{};
    const uint32_t seen = g_padSeen.load(std::memory_order_relaxed);
    g_padWaiting = false;
    if (seen) {
        AcquireSRWLockShared(&g_padLock);
        for (int i = 0; i < XUSER_MAX_COUNT; ++i) if (seen >> i & 1) {
            XINPUT_GAMEPAD one = g_pads[i].pad.now;
            if (g_pads[i].pad.since) { PadHide(one, g_set.pad.Press()); g_padWaiting = true; }
            PadMerge(g, one);
        }
        ReleaseSRWLockShared(&g_padLock);
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    } else io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    static WORD stick = 0;
    stick = PadStick(g, stick);
    g_padHeld &= PadDown(g) | stick;
    const uint32_t down = (PadDown(g) | stick) & ~g_padHeld;
    static const struct { WORD button; ImGuiKey key; } keys[] = {
        { XINPUT_GAMEPAD_A, ImGuiKey_GamepadFaceDown }, { XINPUT_GAMEPAD_B, ImGuiKey_GamepadFaceRight },
        { XINPUT_GAMEPAD_DPAD_UP, ImGuiKey_GamepadDpadUp }, { XINPUT_GAMEPAD_DPAD_DOWN, ImGuiKey_GamepadDpadDown },
        { XINPUT_GAMEPAD_DPAD_LEFT, ImGuiKey_GamepadDpadLeft }, { XINPUT_GAMEPAD_DPAD_RIGHT, ImGuiKey_GamepadDpadRight },
        { XINPUT_GAMEPAD_LEFT_SHOULDER, ImGuiKey_GamepadL1 }, { XINPUT_GAMEPAD_RIGHT_SHOULDER, ImGuiKey_GamepadR1 } };
    for (auto& k : keys) io.AddKeyEvent(k.key, (down & k.button) != 0);
    // the right stick scrolls (ImGui takes the left one for that, which moves the selection here)
    const auto scroll = [&](ImGuiKey key, int v) { const float f = (float)(v - XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE) / (32767 - XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE); io.AddKeyAnalogEvent(key, f > 0.1f, f < 0 ? 0 : f > 1 ? 1 : f); };
    scroll(ImGuiKey_GamepadLStickUp, g.sThumbRY); scroll(ImGuiKey_GamepadLStickDown, -g.sThumbRY);
    scroll(ImGuiKey_GamepadLStickLeft, -g.sThumbRX); scroll(ImGuiKey_GamepadLStickRight, g.sThumbRX);
    if (down || abs((int)g.sThumbRY) > XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE) { g_padInUse = true; g_padMouse = io.MousePos; }
}

// Sliders. With a controller, left and right change the selected one directly (ImGui's own way: A first, then left and right).
static bool g_padSliding = false;     // in this frame: applies when they are let go of, as with the mouse
static int PadStep()                  // for the item just drawn: by how many steps to change it now
{
    const bool l = ImGui::IsKeyDown(ImGuiKey_GamepadDpadLeft), r = ImGui::IsKeyDown(ImGuiKey_GamepadDpadRight);
    if (!g_padInUse || l == r || !ImGui::IsItemFocused() || ImGui::IsItemActive()) return 0;
    g_padSliding = true;
    ImGui::NavMoveRequestCancel();                   // nothing else gets selected
    const ImGuiKey k = l ? ImGuiKey_GamepadDpadLeft : ImGuiKey_GamepadDpadRight;
    if (!ImGui::IsKeyPressed(k)) return 0;
    const int n = ImGui::GetKeyData(k)->DownDuration > 1.2f ? 5 : 1;
    return l ? -n : n;
}
static bool Slider(const char* label, int* v, int lo, int hi, const char* fmt = "%d", int from = 0) // from: 0 means off or automatic, the values begin there
{
    bool changed = ImGui::SliderInt(label, v, lo, hi, fmt);
    if (const int step = PadStep()) {
        int n = *v + step; n = n < lo ? lo : n > hi ? hi : n;
        if (n > 0 && n < from) n = step < 0 ? 0 : from;
        changed |= n != *v; *v = n;
    }
    return changed;
}
static bool Slider(const char* label, float* v, float lo, float hi, const char* fmt)
{
    bool changed = ImGui::SliderFloat(label, v, lo, hi, fmt);
    if (const int step = PadStep()) { *v = roundf(*v * 20 + step) / 20; *v = *v < lo ? lo : *v > hi ? hi : *v; changed = true; }
    return changed;
}

void Overlay_TickIatHooks()
{
    static ULONGLONG start = GetTickCount64(), last = 0;
    ULONGLONG now = GetTickCount64();
    if (now - start > 120000 && now - last < 2000) return; // fast at startup (DRM stub), then every 2 s
    last = now;
    if (!g_vtpInit) { InitializeCriticalSection(&g_vtpLock); g_vtpInit = true; }
    for (auto& h : g_iat) if (h.hook) PatchIat(h);
}

// --- DirectInput (keyboard/mouse device reads)
static const GUID kGUID_SysKeyboard = { 0x6F1D2B61, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
static const GUID kGUID_SysMouse = { 0x6F1D2B60, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
enum { kDevOther, kDevKeyboard, kDevMouse };
static struct { void* dev; int type; } g_diDevs[32];
static int g_nDiDevs = 0;

static int DiType(void* dev)
{
    for (int i = 0; i < g_nDiDevs; ++i) if (g_diDevs[i].dev == dev) return g_diDevs[i].type;
    return kDevOther;
}

static HRESULT STDMETHODCALLTYPE H_DIGetDeviceState(void* self, DWORD cb, void* data)
{
    HRESULT r = ((HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, void*))Orig(self, 9))(self, cb, data);
    if (FAILED(r) || !data) return r;
    Latency_OnInputRead();
    const int type = DiType(self);
    if (type == kDevKeyboard) FilterKbState((uint8_t*)data, cb, g_menuOpen); // menu key(s) always hidden
    else if (g_menuOpen && type != kDevOther) memset(data, 0, cb);
    return r;
}

// Buffered reads: while the menu is open drop presses and movement, keep releases. Menu key events are always dropped.
static HRESULT STDMETHODCALLTYPE H_DIGetDeviceData(void* self, DWORD cbObj, void* rgdod, DWORD* inOut, DWORD flags)
{
    HRESULT r = ((HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, void*, DWORD*, DWORD))Orig(self, 10))(self, cbObj, rgdod, inOut, flags);
    int type = DiType(self);
    if (SUCCEEDED(r)) Latency_OnInputRead();
    if (FAILED(r) || !rgdod || !inOut || type == kDevOther || cbObj < 8) return r;
    if (type == kDevKeyboard) { *inOut = FilterKbData((uint8_t*)rgdod, *inOut, cbObj, g_menuOpen); return r; }
    if (!g_menuOpen) return r;
    auto p = (uint8_t*)rgdod; DWORD kept = 0;
    for (DWORD i = 0; i < *inOut; ++i) {
        DWORD ofs = *(DWORD*)(p + i * cbObj), val = *(DWORD*)(p + i * cbObj + 4);
        bool release = (val & 0x80) == 0 && (type == kDevKeyboard || ofs >= 12); // mouse: offsets 12+ are buttons
        if (release) { if (kept != i) memmove(p + kept * cbObj, p + i * cbObj, cbObj); ++kept; }
    }
    *inOut = kept;
    return r;
}

static HRESULT STDMETHODCALLTYPE H_DICreateDevice(void* self, REFGUID g, void** dev, void* outer)
{
    HRESULT r = ((HRESULT(STDMETHODCALLTYPE*)(void*, REFGUID, void**, void*))Orig(self, 3))(self, g, dev, outer);
    if (SUCCEEDED(r) && dev && *dev) {
        int type = IsEqualGUID(g, kGUID_SysKeyboard) ? kDevKeyboard : IsEqualGUID(g, kGUID_SysMouse) ? kDevMouse : kDevOther;
        if (g_nDiDevs < 32) g_diDevs[g_nDiDevs++] = { *dev, type };
        Log("overlay: DirectInput device %p created (%s)", *dev, type == kDevKeyboard ? "keyboard" : type == kDevMouse ? "mouse" : "other");
        PatchVt(*dev, 9, (void*)&H_DIGetDeviceState, "IDirectInputDevice8::GetDeviceState");
        PatchVt(*dev, 10, (void*)&H_DIGetDeviceData, "IDirectInputDevice8::GetDeviceData");
    }
    return r;
}

HRESULT Overlay_WrapDirectInput(HRESULT hr, LPVOID* out)
{
    if (!g_vtpInit) { InitializeCriticalSection(&g_vtpLock); g_vtpInit = true; }
    if (SUCCEEDED(hr) && out && *out) PatchVt(*out, 3, (void*)&H_DICreateDevice, "IDirectInput8::CreateDevice");
    return hr;
}
static HRESULT WINAPI H_DirectInput8Create(HINSTANCE h, DWORD v, REFIID r, LPVOID* o, LPUNKNOWN u)
{
    using F = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
    return Overlay_WrapDirectInput(((F)g_iat[kIatDinput].orig)(h, v, r, o, u), o);
}

// ================================================================ swapchain hooks + ImGui
static IDXGISwapChain* g_sc = nullptr;     // the swapchain we draw on (first one presented)
static ID3D11Device* g_dev = nullptr;
static ID3D11DeviceContext* g_ctx = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static HWND g_hwnd = nullptr;
double Overlay_RefreshHz() { return FrameGen_RefreshHz(g_hwnd); }
static WNDPROC g_origWndProc = nullptr;
static bool g_unicodeWnd = true;
static bool g_imgui = false, g_imguiFailed = false;
static float g_scale = 0.0f;
static ID3D11Multithread* g_mt = nullptr;

static float g_baseScale = 0.0f;  // from the backbuffer height (1 at 1080p, 2 at 4K)
static int g_themeApplied = -1;
static bool g_haveSegoe = false;             // the English font is Segoe UI (otherwise ImGui's own, e.g. under Proton)
// High contrast: black background, white text, yellow for what is selected or under the mouse.
static void StyleHighContrast(ImGuiStyle& st)
{
    ImGui::StyleColorsDark(&st);
    ImVec4* c = st.Colors;
    const ImVec4 black(0, 0, 0, 1), white(1, 1, 1, 1), yellow(1, 0.85f, 0, 1), dimYellow(0.55f, 0.45f, 0, 1), grey(0.75f, 0.75f, 0.75f, 1);
    c[ImGuiCol_Text] = white; c[ImGuiCol_TextDisabled] = grey;
    c[ImGuiCol_WindowBg] = c[ImGuiCol_PopupBg] = c[ImGuiCol_ChildBg] = black;
    c[ImGuiCol_Border] = white; c[ImGuiCol_Separator] = grey;
    c[ImGuiCol_FrameBg] = ImVec4(0.12f, 0.12f, 0.12f, 1); c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_FrameBgActive] = ImVec4(0.3f, 0.25f, 0, 1);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_TitleBgCollapsed] = ImVec4(0.1f, 0.1f, 0.1f, 1);
    c[ImGuiCol_Button] = ImVec4(0.15f, 0.15f, 0.15f, 1); c[ImGuiCol_ButtonHovered] = dimYellow; c[ImGuiCol_ButtonActive] = yellow;
    c[ImGuiCol_Header] = ImVec4(0.2f, 0.2f, 0.2f, 1); c[ImGuiCol_HeaderHovered] = dimYellow; c[ImGuiCol_HeaderActive] = yellow;
    c[ImGuiCol_CheckMark] = yellow; c[ImGuiCol_SliderGrab] = c[ImGuiCol_SliderGrabActive] = dimYellow; // the white number stays readable on them
    c[ImGuiCol_Tab] = black; c[ImGuiCol_TabHovered] = dimYellow; c[ImGuiCol_TabSelected] = ImVec4(0.3f, 0.25f, 0, 1); c[ImGuiCol_TabSelectedOverline] = yellow;
    st.WindowBorderSize = 2;
}
// Rebuilt from scratch on every change (ScaleAllSizes is multiplicative). base: the backbuffer scale; the menu's
// text size setting multiplies it.
static void ApplyStyle(float base)
{
    const int theme = Clamp(g_applied.menuTheme, 0, 3);
    const float s = base * Clamp(g_applied.menuTextPct, 75, 200) / 100.0f;
    ImGuiStyle st;
    if (theme == 1) ImGui::StyleColorsLight(&st);
    else if (theme == 2) ImGui::StyleColorsClassic(&st);
    else if (theme == 3) StyleHighContrast(st);
    else ImGui::StyleColorsDark(&st);
    st.WindowRounding = 6; st.FrameRounding = 4; st.GrabRounding = 4;
    st.FrameBorderSize = 1;                       // an unticked box or an empty slider is easy to see
    if (theme == 0) { st.Colors[ImGuiCol_TextDisabled] = ImVec4(0.70f, 0.70f, 0.72f, 1); st.Colors[ImGuiCol_Border] = ImVec4(0.50f, 0.55f, 0.65f, 0.65f); st.Colors[ImGuiCol_Tab] = ImVec4(0.13f, 0.17f, 0.24f, 1); st.Colors[ImGuiCol_TabSelectedOverline] = ImVec4(0.45f, 0.75f, 1.0f, 1); }
    if (theme == 1) { st.Colors[ImGuiCol_Border] = ImVec4(0.35f, 0.35f, 0.40f, 0.80f); st.Colors[ImGuiCol_TextDisabled] = ImVec4(0.36f, 0.36f, 0.38f, 1); }
    st.TabBarOverlineSize = 3;
    st.ScaleAllSizes(s);
    st.FontScaleDpi = s;
    ImGui::GetStyle() = st;
    g_baseScale = base; g_scale = s; g_themeApplied = theme;
}
static UINT g_bbW = 0, g_bbH = 0;
static ULONGLONG g_toastEnd = 0;
static int g_snapshotAt = 0, g_presents = 0;

static void ReleaseRtv() { if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; } }

static bool IsInputMsg(UINT m)
{
    return (m >= WM_KEYFIRST && m <= WM_KEYLAST) || (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) || m == WM_INPUT;
}
static bool IsReleaseMsg(UINT m)
{
    return m == WM_KEYUP || m == WM_SYSKEYUP || m == WM_LBUTTONUP || m == WM_RBUTTONUP || m == WM_MBUTTONUP || m == WM_XBUTTONUP;
}

// Window procedures this hook replaced, oldest first. Something else can subclass the window on top of us and chain
// back to us (DXVK does, so does Steam's overlay); re-subclassing then makes us the outermost again, and a plain
// "call the previous one" would loop us -> them -> us. A re-entrant call on the same thread is passed one step
// further down instead, so every procedure in the chain runs exactly once.
static WNDPROC g_prevProcs[8];
static int g_nPrevProcs = 0;
static thread_local int t_wndDepth = 0;
static LRESULT CallPrevProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    const int i = g_nPrevProcs - 1 - t_wndDepth;
    WNDPROC next = i >= 0 ? g_prevProcs[i] : nullptr;
    if (!next) return g_unicodeWnd ? DefWindowProcW(h, m, w, l) : DefWindowProcA(h, m, w, l);
    // The bottom of the chain (the game's own procedure) runs at depth 0: messages it sends to its window
    // synchronously start a fresh pass through every layer.
    const int saved = t_wndDepth;
    t_wndDepth = i == 0 ? 0 : saved + 1;
    LRESULT r = g_unicodeWnd ? CallWindowProcW(next, h, m, w, l) : CallWindowProcA(next, h, m, w, l);
    t_wndDepth = saved;
    return r;
}

// ImGui collects key presses and mouse moves in a list, which the drawing thread empties. Not a slim lock: letting go of the mouse sends
// this window another message from within.
static struct InputLock { CRITICAL_SECTION cs; InputLock() { InitializeCriticalSection(&cs); } } g_inputLock;
struct InputHold { InputHold() { EnterCriticalSection(&g_inputLock.cs); } ~InputHold() { LeaveCriticalSection(&g_inputLock.cs); } };

static LRESULT CALLBACK H_WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    StepTrace_Event("window message");
    if (t_wndDepth > 0) return CallPrevProc(h, m, w, l); // re-entered through another hook layered on ours
    if (m == WM_CLOSE || m == WM_DESTROY || (m == WM_ENDSESSION && w)) Hook_Closing(m);
    if ((m == WM_KEYDOWN || m == WM_KEYUP || m == WM_SYSKEYDOWN || m == WM_SYSKEYUP) && (IsMenuVk((int)w) || (w == VK_ESCAPE && !g_menuOpen && EscHidden())))
        return 0; // the menu key never reaches the game (or ImGui: Esc / the menu key itself close the menu)
    if (g_menuOpen && g_imgui) {
        LPARAM l2 = l;
        bool clientCoords = (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) && m != WM_MOUSEWHEEL && m != WM_MOUSEHWHEEL;
        if (clientCoords) { // window client size may differ from the backbuffer the menu is laid out in
            RECT rc; GetClientRect(h, &rc);
            if (rc.right > 0 && rc.bottom > 0 && ((UINT)rc.right != g_bbW || (UINT)rc.bottom != g_bbH)) {
                int x = (short)LOWORD(l), y = (short)HIWORD(l);
                x = x * (int)g_bbW / rc.right; y = y * (int)g_bbH / rc.bottom;
                l2 = MAKELPARAM(x, y);
            }
        }
        { InputHold hold; ImGui_ImplWin32_WndProcHandler(h, m, w, l2); }
        if (IsInputMsg(m) && !IsReleaseMsg(m)) {
            if (m == WM_INPUT) return g_unicodeWnd ? DefWindowProcW(h, m, w, l) : DefWindowProcA(h, m, w, l);
            return 0;
        }
    }
    return CallPrevProc(h, m, w, l);
}

static void EnsureWndProc()
{
    if (!g_hwnd) return;
    g_unicodeWnd = IsWindowUnicode(g_hwnd) != FALSE;
    LONG_PTR cur = g_unicodeWnd ? GetWindowLongPtrW(g_hwnd, GWLP_WNDPROC) : GetWindowLongPtrA(g_hwnd, GWLP_WNDPROC);
    if (cur == (LONG_PTR)&H_WndProc) return;
    g_origWndProc = (WNDPROC)cur;
    bool known = false;
    for (int i = 0; i < g_nPrevProcs; ++i) known |= g_prevProcs[i] == g_origWndProc;
    if (known) return; // a procedure we already chain to took over again: stay where we are, no loop
    if (g_nPrevProcs == 8) { static bool once = false; if (!once) { once = true; Log("overlay: window procedure chain too long, not subclassing again"); } return; }
    g_prevProcs[g_nPrevProcs++] = g_origWndProc;
    if (g_unicodeWnd) SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, (LONG_PTR)&H_WndProc);
    else SetWindowLongPtrA(g_hwnd, GWLP_WNDPROC, (LONG_PTR)&H_WndProc);
    Log("overlay: window %p subclassed (%s), previous wndproc %p", g_hwnd, g_unicodeWnd ? "unicode" : "ansi", g_origWndProc);
}

static int g_resetStep = 0;            // "Reset settings" on the Help tab: 1 = it asks, 2 = done; 0 again when the tab or the menu is left
static void SetMenuOpen(bool open, bool byPad = false)
{
    if (open == g_menuOpen) return;
    g_resetStep = 0;
    ImGuiIO& io = ImGui::GetIO();
    if (open) {
        POINT p; GetCursorPos(&p); // our own import: the real cursor
        bool gameWarps = GetTickCount64() - g_lastGameCursorTick < 500;
        g_frozenCursor = gameWarps ? g_lastGameCursor : p;
        g_padHeld = ~0u; g_padInUse = byPad;
        g_menuOpen = true;
        ClipCursor(nullptr);
        ScreenToClient(g_hwnd, &p);
        RECT rc; GetClientRect(g_hwnd, &rc);
        if (rc.right > 0 && rc.bottom > 0) { InputHold hold; g_padMouse = ImVec2((float)p.x * g_bbW / rc.right, (float)p.y * g_bbH / rc.bottom); io.AddMousePosEvent(g_padMouse.x, g_padMouse.y); }
        Log("overlay: menu opened");
    } else {
        g_padQuiet = GetTickCount64() + 100;         // what closed the menu is not for the game
        g_menuOpen = false;
        { InputHold hold; io.AddFocusEvent(false); } // drop any keys/buttons ImGui still considers held
        if (GetTickCount64() - g_lastGameCursorTick < 2000) SetCursorPos(g_frozenCursor.x, g_frozenCursor.y);
        if (g_gameClipSet) ClipCursor(&g_gameClip);
        if (g_dirty) SaveSettings();
        Log("overlay: menu closed");
    }
}

static bool InitImGui(IDXGISwapChain* sc)
{
    DXGI_SWAP_CHAIN_DESC d{};
    if (FAILED(sc->GetDesc(&d)) || !d.OutputWindow) return false;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&g_dev))) { Log("overlay: swapchain has no D3D11 device"); return false; }
    g_dev->GetImmediateContext(&g_ctx);
    g_sc = sc; g_hwnd = d.OutputWindow;
    g_bbW = d.BufferDesc.Width; g_bbH = d.BufferDesc.Height;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ApplyStyle(g_bbH > 1080 ? g_bbH / 1080.0f : 1.0f);
    // The game presents on a different thread than the one executing its command lists (log: present thread vs
    // first ExecuteCommandList thread). Turn on the runtime's immediate-context lock so our draw sequence can be
    // made atomic with Enter/Leave. [whether the game's own threads ever overlap here is unverified]
    if (SUCCEEDED(g_ctx->QueryInterface(__uuidof(ID3D11Multithread), (void**)&g_mt))) {
        BOOL was = g_mt->SetMultithreadProtected(TRUE);
        Log("overlay: D3D11 multithread protection %s", was ? "was already on" : "turned on");
    }
    char font[MAX_PATH] = "";
    const UINT wl = GetWindowsDirectoryA(font, MAX_PATH);
    const bool haveFont = wl > 0 && wl < MAX_PATH - 32 && strcat_s(font, "\\Fonts\\segoeui.ttf") == 0;
    if (haveFont && GetFileAttributesA(font) != INVALID_FILE_ATTRIBUTES) g_haveSegoe = io.Fonts->AddFontFromFileTTF(font, 18.0f) != nullptr;
    else io.Fonts->AddFontDefault();
    if (!ImGui_ImplWin32_Init(g_hwnd) || !ImGui_ImplDX11_Init(g_dev, g_ctx)) { Log("overlay: ImGui backend init failed"); return false; }
    EnsureWndProc();
    g_imgui = true;
    Log("overlay: ImGui %s ready on swapchain %p, window %p, backbuffer %ux%u fmt %d, ui scale %.2f, present thread %lu",
        IMGUI_VERSION, sc, g_hwnd, g_bbW, g_bbH, (int)d.BufferDesc.Format, g_scale, GetCurrentThreadId());
    wchar_t ev[16];
    if (DevEnv(L"RELINK_HOOK_MENU", ev, 16) && ev[0] == L'1') SetMenuOpen(true);
    if (DevEnv(L"RELINK_HOOK_SNAPSHOT", ev, 16)) g_snapshotAt = _wtoi(ev);
    return true;
}

static DXGI_FORMAT ViewFormat(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}

static bool EnsureRtv()
{
    if (g_rtv) return true;
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(g_sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) return false;
    D3D11_TEXTURE2D_DESC td; bb->GetDesc(&td);
    D3D11_RENDER_TARGET_VIEW_DESC rd{}; rd.Format = ViewFormat(td.Format); rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    HRESULT hr = g_dev->CreateRenderTargetView(bb, &rd, &g_rtv);
    g_bbW = td.Width; g_bbH = td.Height;
    bb->Release();
    if (FAILED(hr)) { Log("overlay: backbuffer RTV failed 0x%08X (fmt %d)", hr, (int)td.Format); return false; }
    float s = g_bbH > 1080 ? g_bbH / 1080.0f : 1.0f; // the game resizes 1080p -> 4K right after creating the swapchain
    if (s != g_baseScale) { ApplyStyle(s); Log("overlay: backbuffer %ux%u, ui scale %.2f (menu text size %d%%)", g_bbW, g_bbH, s, g_applied.menuTextPct); }
    return true;
}

static void Snapshot()
{
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(g_sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) return;
    D3D11_TEXTURE2D_DESC td; bb->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; td.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (SUCCEEDED(g_dev->CreateTexture2D(&td, nullptr, &st))) {
        g_ctx->CopyResource(st, bb);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\overlay_snapshot.dds", g_dir);
            bool ok = Hook_WriteDDS(p, ViewFormat(td.Format), td.Width, td.Height, (const uint8_t*)m.pData, m.RowPitch);
            g_ctx->Unmap(st, 0);
            Log("overlay: backbuffer snapshot -> %s", ok ? "overlay_snapshot.dds" : "FAILED");
        }
        st->Release();
    }
    bb->Release();
}

// "(?)" after the previous item: hovering it (or the item itself) shows a short plain-language explanation.
// ================================================================ problem report
// relink_hook_report.txt in the game folder: a short header (version, GPU, current upscaler status), relink_hook.ini,
// this session's relink_hook.log and the previous session's relink_hook.prev.log. The Windows user folder, user name
// and computer name are replaced (case-insensitive) so the file can be attached to a public comment.
static wchar_t g_reportPath[MAX_PATH];

static void ReplaceAllNoCase(std::string& s, const std::string& what, const char* with)
{
    if (what.size() < 3) return; // a one- or two-letter name would hit ordinary words
    std::string lo = s; for (char& c : lo) c = (char)tolower((unsigned char)c);
    std::string w = what; for (char& c : w) c = (char)tolower((unsigned char)c);
    std::string out; out.reserve(s.size()); size_t i = 0;
    for (size_t at; (at = lo.find(w, i)) != std::string::npos; i = at + w.size()) out.append(s, i, at - i).append(with);
    out.append(s, i, std::string::npos); s.swap(out);
}

static bool AppendFile(std::string& out, const wchar_t* name, const char* title)
{
    wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\%s", g_dir, name);
    char head[160]; snprintf(head, sizeof(head), "\n==================== %s ====================\n", title); out += head;
    FILE* f = _wfsopen(p, L"rb", _SH_DENYNO); // the log is open for writing by this process
    if (!f) { out += "(not found)\n"; return false; }
    char buf[8192]; size_t n;                 // small: this is the game's own thread and its stack
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f); return true;
}

static std::string SystemName() // "Windows 11 build 26200", "Steam Deck, Wine / Proton 10.0"
{
    char b[200], deck[8];
    if (const char* wine = Hook_WineVersion()) { snprintf(b, sizeof(b), "%s, Wine / Proton %s", GetEnvironmentVariableA("SteamDeck", deck, sizeof(deck)) && deck[0] == '1' ? "Steam Deck" : "Linux", wine); return b; }
    using Version = LONG(WINAPI*)(OSVERSIONINFOW*); OSVERSIONINFOW v{ sizeof(v) };
    const HMODULE nt = GetModuleHandleW(L"ntdll.dll"); const auto get = nt ? (Version)GetProcAddress(nt, "RtlGetVersion") : nullptr;
    if (!get || get(&v) != 0) return "Windows";
    snprintf(b, sizeof(b), "Windows %lu build %lu", v.dwBuildNumber >= 22000 ? 11ul : v.dwMajorVersion, v.dwBuildNumber);
    return b;
}

static bool SaveReport(char* shown, size_t shownSize)
{
    std::string r = "relink_hook problem report\n";
    char line[600]; SYSTEMTIME t; GetLocalTime(&t);
    snprintf(line, sizeof(line), "relink_hook %s, saved %04d-%02d-%02d %02d:%02d\n", RELINK_VERSION, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute); r += line;
    snprintf(line, sizeof(line), "menu language: %s\n", Lang_On() ? Lang_Current()->code.c_str() : "en"); r += line;
    r += "system: " + SystemName() + "\n";
    HookStatus hs{}; Hook_GetStatus(&hs);
    snprintf(line, sizeof(line), "GPU: %ls\nengine: render %d x %d, output %d x %d%s%s\n", hs.adapter[0] ? hs.adapter : L"(not known yet)",
             hs.renderW, hs.renderH, hs.outputW, hs.outputH, hs.buildOff == 1 ? ", another game build: off after bad starts, the next one tries again" : hs.buildOff == 3 ? ", another game build: this start did not go well, a later one tries again" : hs.buildOff ? ", another game build: off after three bad starts" : hs.buildRejected ? ", game build NOT recognised" : hs.buildFound ? ", another game build: the mod adapted itself" : hs.buildChecking ? ", another game build: still checking" : "",
             hs.wrapped ? ", another tool wraps DirectX 11" : ""); r += line;
    if (hs.exeStamp) { snprintf(line, sizeof(line), "game build: exe %08x, size %x (the mod was made for %08x)\n", hs.exeStamp, hs.exeSize, Hook_KnownBuild()); r += line; }
    snprintf(line, sizeof(line), "frame rate: %.0f FPS, upscaler GPU time %.2f ms\n", ImGui::GetIO().Framerate, Hook_UpscalerGpuMs()); r += line;
    char st[240];
    Dlss_GetStatus(st, sizeof(st)); r += "DLSS: "; r += st; r += "\n";
    Fsr_GetStatus(st, sizeof(st));  r += "FSR: ";  r += st; r += "\n";
    Xess_GetStatus(st, sizeof(st)); r += "XeSS: "; r += st; r += "\n";
    AppendFile(r, L"relink_hook.ini", "relink_hook.ini");
    AppendFile(r, L"relink_hook.log", "relink_hook.log (this session)");
    AppendFile(r, L"relink_hook.prev.log", "relink_hook.prev.log (previous session)");

    char v[MAX_PATH];
    if (GetEnvironmentVariableA("USERPROFILE", v, sizeof(v))) { ReplaceAllNoCase(r, v, "<user folder>");
        std::string fwd = v; for (char& c : fwd) if (c == '\\') c = '/'; ReplaceAllNoCase(r, fwd, "<user folder>"); }
    if (GetEnvironmentVariableA("USERNAME", v, sizeof(v))) ReplaceAllNoCase(r, v, "<user>");
    if (GetEnvironmentVariableA("COMPUTERNAME", v, sizeof(v))) ReplaceAllNoCase(r, v, "<computer>");

    swprintf_s(g_reportPath, L"%s\\relink_hook_report.txt", g_dir);
    FILE* f = _wfsopen(g_reportPath, L"wb", _SH_DENYWR);
    const bool ok = f && fwrite(r.data(), 1, r.size(), f) == r.size();
    if (f) fclose(f);
    if (!ok) { Log("report: could not write %ls", g_reportPath); return false; }
    Log("report: saved %ls (%zu bytes)", g_reportPath, r.size());
    snprintf(shown, shownSize, "%ls", g_reportPath);
    if (GetEnvironmentVariableA("USERPROFILE", v, sizeof(v))) { std::string s = shown; ReplaceAllNoCase(s, v, "<user folder>"); snprintf(shown, shownSize, "%s", s.c_str()); }
    return true;
}

static void ShowInExplorer()
{
    wchar_t cmd[MAX_PATH + 40]; swprintf_s(cmd, L"explorer.exe /select,\"%s\"", g_reportPath);
    STARTUPINFOW si{ sizeof(si) }; PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
    else Log("report: could not start Explorer (error %lu)", GetLastError());
}

static void Help(const char* text);
static void Tip(const char* text, bool show);

// ================================================================ menu language
// One ImFont per script. Merged fonts give a character to the first source that has it, so Japanese and Chinese in one
// font would show the wrong shapes for one of them. The English font (Fonts[0]) is never touched. Font files are
// mapped, not read (up to 21 MB each); ImGui 1.92+ loads single characters when they are first drawn, no glyph ranges.
struct LangFontDef { const char* id; struct { const wchar_t* file; int no; } f[3]; };
static const LangFontDef kLangFonts[] = { // Windows' files first, then the names Proton uses
    { "latin", { { L"segoeui.ttf", 0 }, { L"arial.ttf", 0 }, { L"micross.ttf", 0 } } },
    { "ja",    { { L"YuGothM.ttc", 1 }, { L"meiryo.ttc", 2 }, { L"msgothic.ttc", 1 } } }, // Meiryo is an optional Windows feature
    { "zh-CN", { { L"msyh.ttc", 1 }, { L"msyh.ttf", 0 }, { L"simsun.ttc", 0 } } },
    { "zh-TW", { { L"msjh.ttc", 1 }, { L"msyh.ttc", 1 }, { L"msyh.ttf", 0 } } },
    { "ko",    { { L"malgun.ttf", 0 }, { L"gulim.ttc", 0 }, { nullptr, 0 } } },
};
static ImFont* g_langFont[5] = {}; static bool g_langFontTried[5] = {};
static char g_langApplied[12] = "en";
static bool g_wantAllFonts = false, g_allFonts = false;
static bool g_langReload = false;            // the picker chose the active language again: read its file again

static ImFont* AddMappedFont(const LangFontDef& d, ImFont* into)
{
    wchar_t win[MAX_PATH]; const UINT wl = GetWindowsDirectoryW(win, MAX_PATH);
    if (!wl || wl > MAX_PATH - 40) return nullptr;
    for (const auto& c : d.f) {
        if (!c.file) continue;
        wchar_t p[MAX_PATH]; swprintf_s(p, L"%s\\Fonts\\%s", win, c.file);
        HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) continue;
        LARGE_INTEGER sz{}; GetFileSizeEx(f, &sz);
        HANDLE m = sz.QuadPart > 1000 && sz.QuadPart < 0x7FFFFFFF ? CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
        void* data = m ? MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : nullptr; // stays mapped: ImGui reads it for the whole session
        if (m) CloseHandle(m);
        CloseHandle(f);
        if (!data) continue;
        ImFontConfig cfg; cfg.FontDataOwnedByAtlas = false; cfg.FontNo = (ImU32)c.no; cfg.MergeMode = into != nullptr; cfg.DstFont = into;
        ImFont* r = ImGui::GetIO().Fonts->AddFontFromMemoryTTF(data, (int)sz.QuadPart, 18.0f, &cfg);
        if (r) { Log("menu language: font %ls (%d) for %s", c.file, c.no, d.id); return r; }
        UnmapViewOfFile(data);
    }
    return nullptr;
}
// The font for a language's X-Font. False: none on this PC. *out = nullptr means the English font. Between frames only.
static int LangFontIndex(const std::string& id) { for (int i = 0; i < 5; ++i) if (id == kLangFonts[i].id) return i; return 0; }
static bool LangFont(const std::string& id, ImFont** out)
{
    const int k = LangFontIndex(id);
    *out = nullptr;
    if (k == 0 && g_haveSegoe) return true;
    if (!g_langFontTried[k]) {
        g_langFontTried[k] = true;
        bool nofont = false;
        { wchar_t ev[4]; nofont = DevEnv(L"RELINK_TEST_NOFONT", ev, 4) && ev[0] == L'1'; }
        if (!nofont) {
            ImFont* base = AddMappedFont(kLangFonts[0], nullptr); // Latin letters and digits look as in the English menu
            ImFont* full = k == 0 ? base : AddMappedFont(kLangFonts[k], base);
            g_langFont[k] = full;
        }
    }
    *out = g_langFont[k];
    return *out != nullptr;
}
static bool FontHas(unsigned c, void* u) { return ((ImFont*)u)->IsGlyphInFont((ImWchar)c); }

// Called before ImGui::NewFrame when the setting differs from what is active. Never runs for an English user.
static void ApplyLanguage()
{
    strcpy_s(g_langApplied, g_set.language);
    char code[16]; strcpy_s(code, g_set.language);
    ImFont* f = nullptr;
    if (!Lang_Load(code)) { Log("menu language: '%s' not found, using English", code); Lang_Load("en"); }
    else if (const LangInfo* i = Lang_Current()) {
        int total = 0, miss = -1;
        if (LangFont(i->font, &f)) miss = Lang_CountMissing(FontHas, f ? f : ImGui::GetIO().Fonts->Fonts[0], &total);
        if (miss < 0 || miss * 50 > total) { // no font, or over 2 % of the characters missing
            Log("menu language: no usable font for %s (%d of %d characters missing), using English", i->code.c_str(), miss, total);
            Lang_Load("en"); f = nullptr;
        } else Log("menu language: %s (%d texts, %d machine translated, %d of %d characters missing in the font)", i->code.c_str(), i->total, i->machine, miss, total);
    }
    if (!Lang_On()) Log("menu language: English");
    ImGui::GetIO().FontDefault = f;
    if (g_baseScale > 0) ApplyStyle(g_baseScale); // also takes the base size from the new font
}
static void LanguageBeforeFrame()
{
    if (g_langReload || strcmp(g_langApplied, g_set.language) != 0) { g_langReload = false; ApplyLanguage(); }
    ImFont* f;
    if (g_wantAllFonts && !g_allFonts) { g_allFonts = true; for (const LangInfo& i : Lang_List()) LangFont(i.font, &f); }
}

// Text colours with a meaning; darker on the light theme, where the normal ones are hard to read.
static ImVec4 Good() { return g_themeApplied == 1 ? ImVec4(0.0f, 0.42f, 0.12f, 1) : ImVec4(0.5f, 0.9f, 0.5f, 1); }
static ImVec4 Bad() { return g_themeApplied == 1 ? ImVec4(0.72f, 0.05f, 0.05f, 1) : ImVec4(1, 0.4f, 0.4f, 1); }
static ImVec4 Warn() { return g_themeApplied == 1 ? ImVec4(0.62f, 0.30f, 0.0f, 1) : ImVec4(1.0f, 0.65f, 0.2f, 1); }
// Text helpers: a translation is never used as a format here.
static void Dim(const char* en) { ImGui::TextDisabled("%s", T(en)); }
static void Red(const char* en) { ImGui::TextColored(Bad(), "%s", T(en)); }
// Combo with translated items; in other languages at least as wide as its longest item.
static bool ComboT(const char* label, int* v, const char* const* items, int n, float w, const char* ctx = nullptr)
{
    const char* tr[8]; IM_ASSERT(n <= 8); if (n > 8) n = 8;
    for (int i = 0; i < n; ++i) tr[i] = ctx ? Tc(ctx, items[i]) : T(items[i]);
    if (Lang_On()) for (int i = 0; i < n; ++i) {
        const float x = ImGui::CalcTextSize(tr[i]).x + ImGui::GetFrameHeight() + 2 * ImGui::GetStyle().FramePadding.x;
        if (x > w) w = x;
    }
    ImGui::SetNextItemWidth(w);
    return ImGui::Combo(TL(label), v, tr, n);
}

// First row of the Menu / Language tab. The word "Language" and the English names are always there, so the way back is readable from
// every language. The machine-translation tag follows the "fuzzy" flags of the file.
static bool DrawLanguage(float s)
{
    const auto& list = Lang_List();
    if (list.empty()) return false;
    bool changed = false;
    const LangInfo* cur = Lang_Current();
    char label[160]; const char* word = T("Language");
    snprintf(label, sizeof(label), strcmp(word, "Language") ? "Language / %s###Language" : "Language", word);
    ImGui::SetNextItemWidth(220 * s);
    if (ImGui::BeginCombo(label, cur ? cur->name.c_str() : "English", ImGuiComboFlags_HeightLarge)) {
        g_wantAllFonts = true;
        if (ImGui::Selectable("English", !cur) && _stricmp(g_set.language, "en") != 0) { strcpy_s(g_set.language, "en"); changed = true; }
        if (!cur) ImGui::SetItemDefaultFocus();
        for (const LangInfo& i : list) {
            const int k = LangFontIndex(i.font);
            const bool ok = !g_allFonts || (k == 0 && g_haveSegoe) || g_langFont[k];
            ImGui::PushID(i.code.c_str());
            ImGui::BeginDisabled(!ok);
            if (ImGui::Selectable(i.english.c_str(), cur && cur->code == i.code, 0, ImVec2(520 * s, 0))) { strcpy_s(g_set.language, i.code.c_str()); g_langReload = changed = true; }
            if (cur && cur->code == i.code) ImGui::SetItemDefaultFocus();
            ImGui::EndDisabled();
            if (g_allFonts && ok) { ImGui::SameLine(200 * s); ImGui::PushFont(g_langFont[k] ? g_langFont[k] : ImGui::GetIO().Fonts->Fonts[0], 0.0f); ImGui::TextUnformatted(i.name.c_str()); ImGui::PopFont(); }
            if (!ok) { ImGui::SameLine(200 * s); Dim("no font for this language found"); }
            else if (i.machine) { ImGui::SameLine(360 * s); Dim("machine translated"); }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    Help("The language of this menu. Translations marked \"machine translated\" were not all checked by a person and can be wrong: "
         "the English text is the reference. A text without a translation is shown in English.");
    if (!cur && _stricmp(g_set.language, "en") != 0 && strcmp(g_set.language, g_langApplied) == 0) // chosen, but not usable: English is shown
        ImGui::TextColored(Warn(), "Language '%s' could not be used: no font for it on this PC, or no usable language file (see relink_hook.log).", g_set.language);
    if (cur && cur->machine) ImGui::TextDisabled(TF("%d of %d texts are machine translated and not checked by a person. English is the reference."), cur->machine, cur->total);
    return changed;
}

// Shared by DLSS, FSR and XeSS.
static bool DrawMovingSharp(float s)
{
    ImGui::SetNextItemWidth(320 * s);
    const char* fmt = g_set.movingSharpPct < 0 ? TF("same as Sharpening") : g_set.movingSharpPct == 0 ? TF("off") : "%d%%";
    const bool changed = Slider(TL("Sharpening while moving"), &g_set.movingSharpPct, -1, 100, fmt);
    Help("Sharpening for the parts of the picture that move, for example while you turn the camera. The Sharpening slider then "
         "only counts for parts that stand still.\n\n"
         "Lower it if sharpening makes fine detail flicker while you move. Raise it if the picture looks too soft in motion.\n\n"
         "All the way to the left = same as Sharpening. Applies to DLSS, FSR and XeSS.");
    return changed;
}

// Automatic resolution controls, shown under DLSS, FSR and XeSS. Returns true when a setting changed.
static bool DrawAutoRes(float s)
{
    bool changed = false, on = g_set.autoRes != 0;
    if (ImGui::Checkbox(TL("Automatic resolution"), &on)) { g_set.autoRes = on ? 1 : 0; changed = true; }
    Help("Changes the render resolution by itself to keep a steady frame rate: lower in busy fights, higher when "
         "your graphics card has room to spare. The picture stays at your screen resolution; only the upscaler's input changes. "
         "The quality level above is only the starting point while this is on.\n\n"
         "The game rebuilds its render buffers at every change, which can show as a short hitch, so it changes in a few "
         "steps and at most every few seconds.\n\n"
         "Experimental: tested on one NVIDIA RTX 5070 Ti only.");
    if (!on) return changed;
    ImGui::Indent();
    ImGui::SetNextItemWidth(320 * s);
    changed |= Slider(TL("Target frame rate"), &g_set.autoTarget, 0, 240, g_set.autoTarget ? TF("%d fps") : TF("automatic"), 20);
    Help("The frame rate to hold. Automatic (0): your frame rate limit if you set one, otherwise your display's refresh rate, but at most 120, because the game never runs faster than that.\n\n"
         "If the game's own frame rate setting is lower than this, set this to the same value.");
    ImGui::SetNextItemWidth(320 * s);
    changed |= Slider(TL("Lowest render scale"), &g_set.autoMinPct, 33, 100, "%d%%");
    Help("It never goes below this share of your screen resolution (per side). 50% = DLSS / FSR Performance and XeSS Balanced.\n\n"
         "With DLSS the lowest is 50%: DLSS cannot switch to smaller sizes without being restarted.");
    ImGui::SetNextItemWidth(320 * s);
    changed |= Slider(TL("Highest render scale"), &g_set.autoMaxPct, 33, 100, "%d%%");
    Help("It never goes above this. 100% = DLAA / Native AA, 67% = DLSS / FSR Quality and XeSS Ultra Quality.");
    if (g_set.autoMaxPct < g_set.autoMinPct) g_set.autoMaxPct = g_set.autoMinPct;
    HookStatus hs; Hook_GetStatus(&hs);
    if (hs.buildOk && !hs.wrapped) { // otherwise no size is set, and the line at the top says why
        char st[200]; AutoRes_Status(st, sizeof(st));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 520 * s);
        ImGui::TextDisabled("%s", TStatus(st).c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::Unindent();
    return changed;
}

static bool g_helpToo = false;        // the setting has two parts, and this is meant for the first one
static void Help(const char* text)
{
    const bool itemHover = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip) || g_helpToo; g_helpToo = false;
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    Tip(text, itemHover || ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip));
}
static void Tip(const char* text, bool show)
{
    if (show) {
        ImGui::BeginTooltip();
        // about 32 characters per em, but never wider than the screen (large text on a small screen)
        const float wrap = ImGui::GetFontSize() * 32.0f, room = ImGui::GetIO().DisplaySize.x * 0.9f;
        ImGui::PushTextWrapPos(wrap < room ? wrap : room);
        ImGui::TextUnformatted(T(text));
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}
// Label for features that could not be tested on the developer's PC.
static void Experimental() { ImGui::TextColored(Warn(), "%s", T("EXPERIMENTAL - not tested")); }

// Columns of the calibration switches: fixed in English, one after the other in other languages (longer words).
static void Col(float x) { if (Lang_On()) ImGui::SameLine(0, 24 * g_scale); else ImGui::SameLine(x); }

static bool DrawCalibration(float s)
{
    bool ch = false;
    if (ImGui::CollapsingHeader(TL("Calibration (only if the image looks wrong)"))) {
        DlssCalib& c = g_set.cal;
        Dim("Shaky or crawling edges on a still image: try the jitter switches.\n"
                            "Smearing or ghost trails when the camera moves: try the motion switches.");
        ch |= ImGui::Checkbox(TL("Flip jitter X"), &c.flipJitX); Col(200 * s);
        ch |= ImGui::Checkbox(TL("Flip jitter Y"), &c.flipJitY); Col(400 * s);
        ch |= ImGui::Checkbox(TL("No jitter (test)"), &c.noJitter);
        ch |= ImGui::Checkbox(TL("Flip motion X"), &c.flipMvX); Col(200 * s);
        ch |= ImGui::Checkbox(TL("Flip motion Y"), &c.flipMvY);
        static const char* const depthModes[] = { N_("Auto-detect"), N_("Standard"), N_("Reversed") };
        ch |= ComboT("Depth", &c.depthMode, depthModes, 3, 200 * s);
        ImGui::SetNextItemWidth(200 * s);
        ch |= Slider(TL("Jitter frame offset"), &c.jitterFrameOffset, -1, 1);
        if (ImGui::Button(TL("Reset calibration"))) { c = DlssCalib{}; ch = true; }
    }
    return ch;
}

// ---------------------------------------------------------------- frames added by NVIDIA Smooth Motion
// Measured in the game (docs/DEVELOPMENT.md): NvPresent64.dll presents two frames per game frame on the swapchain the
// menu draws on, 0.3 ms apart, then nothing until the next game frame; the driver spaces them out on the screen. Taken
// as two frames they make the graph a zigzag, and a wait between them (frame rate limit) breaks their spacing. So while
// that layer runs, a present after which the game has started no new frame belongs to the one before it: the first of
// such a group is the game's frame, and the limiter and automatic resolution go on after the last. Without the layer
// every present is one frame, as before.
static bool g_fgLayer = false;               // NvPresent64.dll made a swapchain (or the test switch)
static std::atomic<int> g_fgShown{ 1 };      // frames shown per game frame: 1 or 2
static bool g_fgFirst = true, g_fgLast = true; // of the present being handled (outermost, on g_sc)
static LARGE_INTEGER g_fgDone{};                // when the mod was done with the previous one
int Overlay_FramesShown() { return g_fgShown.load(std::memory_order_relaxed); }

static void FgOnPresent()
{
    g_fgFirst = g_fgLast = true;
    if (!g_fgLayer) return;
    static unsigned long long last = 0; static uint64_t added = 0; static int seen = 0;
    const unsigned long long e = Hook_EngineFrames();
    const bool isNew = e != last; last = e;
    added = (added << 1) | (isNew ? 0 : 1);
    if (seen < 64) { ++seen; return; }
    int n = 0; for (uint64_t b = added; b; b &= b - 1) ++n;  // of the last 64 presents
    // about half = one added frame per game frame; (almost) none or all (the game draws no 3D frames, e.g. loading) = 1
    const int was = g_fgShown.load(), k = n >= 26 && n <= 38 ? 2 : n <= 10 || n >= 54 ? 1 : was;
    if (k != was) {
        g_fgShown = k;
        static int logs = 0;
        if (logs++ < 20) Log("overlay: NVIDIA Smooth Motion: %d frame%s shown per game frame", k, k > 1 ? "s" : "");
    }
    // Which one of the pair this is: they simply alternate. The engine counter only gives the starting guess: it runs on
    // another thread and may tick between the two. The added frame follows the real one at once (measured in the game:
    // about 0.3 ms), so the turn whose presents come sooner after the previous one is the added one.
    static int turn = 0, addedTurn = 1; static float gap[2] = {};
    LARGE_INTEGER now, f; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&f);
    const float ms = g_fgDone.QuadPart ? (float)((now.QuadPart - g_fgDone.QuadPart) * 1000.0 / f.QuadPart) : 0; // without the mod's own waiting
    turn ^= 1;
    if (k != 2) { gap[0] = gap[1] = 0; return; }
    if (k != was) {
        addedTurn = isNew ? turn ^ 1 : turn;
        wchar_t ev[4]; if (DevEnv(L"RELINK_TEST_FGFLIP", ev, 4)) addedTurn ^= 1; // test: start with the wrong one
    }
    gap[turn] = gap[turn] > 0 ? gap[turn] * 0.8f + (ms < 50 ? ms : 50) * 0.2f : ms < 50 ? ms : 50;
    if (gap[0] > 0 && gap[1] > 0 && gap[addedTurn] > 2 * gap[addedTurn ^ 1]) {
        addedTurn ^= 1;
        static int logs = 0;
        if (logs++ < 20) Log("overlay: NVIDIA Smooth Motion: order of the two frames corrected (%.2f ms before the added one, %.2f ms before the real one)", gap[addedTurn], gap[addedTurn ^ 1]);
    }
    g_fgLast = turn == addedTurn; g_fgFirst = !g_fgLast;
}

// ---------------------------------------------------------------- frame-time graph
// Time from one Present of the swapchain the overlay draws on to the next, measured on the CPU (frame limiter included).
// The screen may show frames with slightly different timing. Added frames are not counted: Lossless Scaling's are
// presented by another process, NVIDIA Smooth Motion's are left out (above). Recorded every frame; drawn in the menu and, with [menu] frame_graph=1, in a screen corner while playing.
static const int kFt = 4096;                 // over 8 s at 500 fps; the graph and its numbers use the last 5 s
static const float kFtWindow = 5000.0f;
static const float kFtBreak = 2000.0f;       // no frame for this long: start again (one pause must not distort the next 5 s)
static float g_ft[kFt]; static int g_ftHead = 0, g_ftCount = 0;
static LARGE_INTEGER g_ftLast{}, g_ftFreq{};

static void RecordFrameTime()
{
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!g_ftFreq.QuadPart) QueryPerformanceFrequency(&g_ftFreq);
    if (g_ftLast.QuadPart) {
        const float ms = (float)((now.QuadPart - g_ftLast.QuadPart) * 1000.0 / g_ftFreq.QuadPart);
        if (ms > kFtBreak) {
            g_ftCount = 0;
            static int logged = 0;
            if (logged++ < 3) Log("overlay: frame-time graph: no frame for %.1f s, graph starts again", ms / 1000);
        } else { g_ft[g_ftHead] = ms; g_ftHead = (g_ftHead + 1) % kFt; if (g_ftCount < kFt) ++g_ftCount; }
    }
    g_ftLast = now;
}

struct FtStats { int n; float avg, low1, longest, ymax; int hitches; };
static FtStats g_ftStats{};                  // the frame rate on top of the menu and below the graph
// The frames of the last `windowMs` (plus the one that crosses it), oldest first, into out[]; returns how many.
static int FrameWindow(float* out, float windowMs)
{
    int n = 0; float sum = 0;
    while (n < g_ftCount && sum < windowMs) { sum += g_ft[(g_ftHead - 1 - n + kFt) % kFt]; ++n; }
    for (int i = 0; i < n; ++i) out[i] = g_ft[(g_ftHead - n + i + kFt) % kFt];
    return n;
}
static FtStats FrameStats(const float* f, int n)
{
    FtStats st{ n, 0, 0, 0, 0, 0 };
    if (!n) return st;
    static float tmp[kFt]; double sum = 0;
    for (int i = 0; i < n; ++i) { tmp[i] = f[i]; sum += f[i]; if (f[i] > st.longest) st.longest = f[i]; }
    st.avg = (float)(sum / n);
    const int k = (int)((n - 1) * 0.99);       // as the benchmark (autores.cpp): 1% low = 1000 / the 99th-percentile frame time
    std::nth_element(tmp, tmp + k, tmp + n);
    st.low1 = tmp[k] > 0 ? 1000.0f / tmp[k] : 0;
    for (int i = 0; i < n; ++i) if (f[i] > 2 * st.avg) ++st.hitches;
    const float cap = st.avg * 6 > 50 ? st.avg * 6 : 50; // scale: up to the longest frame, at least 2x the average,
    float y = st.longest * 1.15f;                         // at most 6x the average or 50 ms (a longer frame is cut off)
    if (y < st.avg * 2) y = st.avg * 2;
    st.ymax = y > cap ? cap : y;
    return st;
}

// The graph: the last 5 s, newest frame at the right edge; frames over 2x the average in red; the frame rate that
// automatic resolution aims for (else this mod's frame rate limit) as a yellow band with its own label.
static FtStats DrawFrameGraph(float w, float h, bool numbers)
{
    static float f[kFt]; static ImVec2 pts[kFt];
    const int n = FrameWindow(f, kFtWindow);
    const FtStats st = FrameStats(f, n);
    g_ftStats = st;
    const float t = g_scale > 1 ? g_scale : 1.0f;            // line widths follow the menu's size (4K, text size)
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos(), p1(p0.x + w, p0.y + h);
    ImGui::Dummy(ImVec2(w, h));
    dl->AddRectFilled(p0, p1, ImGui::GetColorU32(ImGuiCol_FrameBg));
    dl->PushClipRect(p0, p1, true);
    const ImU32 dim = ImGui::GetColorU32(ImGuiCol_Text, 0.65f);
    if (n < 2 || st.ymax <= 0) dl->AddText(ImVec2(p0.x + 4 * t, p0.y + 2 * t), dim, T("measuring..."));
    else {
        const float sx = w / kFtWindow, sy = h / st.ymax;
        auto Y = [&](float ms) { return p1.y - (ms > st.ymax ? st.ymax : ms) * sy; };
        const float autoT = AutoRes_TargetFps();              // 0 while automatic resolution is off
        const float target = autoT > 0 ? autoT : (float)Overlay_FpsLimit();
        const ImU32 yel = g_themeApplied == 1 ? IM_COL32(170, 105, 0, 255) : IM_COL32(240, 200, 60, 255); // darker on the light theme
        const float drawn = target / Overlay_FramesShown();  // Smooth Motion: the target is for the frames shown
        if (target > 0 && 1000.0f / drawn < st.ymax) {
            const float ty = Y(1000.0f / drawn);
            dl->AddLine(ImVec2(p0.x, ty), ImVec2(p1.x, ty), (yel & ~IM_COL32_A_MASK) | (110u << IM_COL32_A_SHIFT), 4 * t); // under the frame line, wide enough to show beside it
            char tl[160]; snprintf(tl, sizeof(tl), autoT > 0 ? TF("target %.0f fps") : TF("limit %.0f fps"), target);
            const ImVec2 ts = ImGui::CalcTextSize(tl);
            const float ly = ty - ts.y - 3 * t >= p0.y ? ty - ts.y - 3 * t : ty + 3 * t;
            dl->AddText(ImVec2(p1.x - ts.x - 4 * t, ly), yel, tl);
        }
        float total = 0; for (int i = 0; i < n; ++i) total += f[i];
        float x = p1.x - total * sx;
        const ImU32 line = ImGui::GetColorU32(ImGuiCol_Text, 0.9f), red = IM_COL32(255, 80, 70, 255); // text colour: shows on every theme
        for (int i = 0; i < n; ++i) {
            x += f[i] * sx; pts[i] = ImVec2(x, Y(f[i]));
            if (f[i] > 2 * st.avg) dl->AddLine(ImVec2(x, p1.y), pts[i], red, 2 * t);
        }
        dl->AddPolyline(pts, n, line, ImDrawFlags_None, 1.5f * t);
        char lbl[64]; snprintf(lbl, sizeof(lbl), TF("%.0f ms"), st.ymax);
        dl->AddText(ImVec2(p0.x + 3 * t, p0.y + 1 * t), dim, lbl);
    }
    dl->PopClipRect();
    if (numbers && Overlay_FramesShown() > 1)
        ImGui::Text(TF("Smooth Motion is on: the game draws %.0f fps, about %.0f are shown. Below: the game's own frames."), st.avg > 0 ? 1000 / st.avg : 0,
                    st.avg > 0 ? 1000 / st.avg * Overlay_FramesShown() : 0);
    if (numbers)
        ImGui::Text(TF("%.0f fps average   1%% low %.0f fps   longest %.1f ms   hitches %d"), st.avg > 0 ? 1000 / st.avg : 0, st.low1, st.longest, st.hitches);
    return st;
}

// ================================================================ the menu
// What is running, the frame rate and any warning stay on top; everything else is on four tabs. The Picture tab shows the
// few settings most people need, the rest of the picture settings are under "Advanced picture options".
struct UpChoice { int value; const char* name; const char* help; };
static const UpChoice kUpChoices[] = {
    { kUpAuto, N_("Automatic (recommended)"),
      N_("Picks the best choice for your PC: NVIDIA DLSS on NVIDIA RTX graphics cards, otherwise AMD FSR. "
         "Pick this if you are not sure.") },
    { kUpDLSS, N_("NVIDIA DLSS"),
      N_("NVIDIA's AI upscaler. The game draws fewer pixels and DLSS rebuilds a sharp, stable picture, "
         "so you get more frames per second with little or no loss in quality. Needs an NVIDIA RTX graphics card.") },
    { kUpFSR, N_("AMD FSR"),
      N_("AMD's upscaler. Works on almost any graphics card (AMD, NVIDIA or Intel). "
         "On recent AMD Radeon cards AMD's driver can switch to FSR 4, which looks better.") },
    { kUpXeSS, N_("Intel XeSS"),
      N_("Intel's AI upscaler. Works on most graphics cards from the last few years (Intel, NVIDIA or AMD). "
         "Another alternative to FSR: try both and keep the one you like.\n\n"
         "Tested on an NVIDIA card only. On AMD and Intel cards it is experimental and not tested. "
         "Not available on Steam Deck / Linux.") },
    { kUpGameTAA, N_("Game TAA (built in)"),
      N_("The game's own anti-aliasing, exactly as in the original game. "
         "Use it to compare, or if the other options give you problems.") },
    { kUpOff, N_("Off (no anti-aliasing)"),
      N_("No anti-aliasing at all: the sharpest but most jagged and flickering picture. Mainly useful for comparisons.") },
};

// One list instead of six rows; pointing at an entry explains it.
static bool DrawUpscalerChoice(float s, int shown, unsigned vendor)
{
    bool changed = false;
    const UpChoice* cur = &kUpChoices[0];
    float w = 320 * s;
    const XessOffer offer = Xess_Offer();
    char xess[200]; // the list's name for XeSS, with the reason when it cannot be picked
    if (offer == kXessOffered) strncpy_s(xess, T("Intel XeSS"), _TRUNCATE);
    else snprintf(xess, sizeof(xess), "%s (%s)", T("Intel XeSS"), offer == kXessNotInstalled ? T("file missing") : T("not available"));
    for (const UpChoice& c : kUpChoices) {
        if (c.value == g_set.upscaler) cur = &c;
        const float x = ImGui::CalcTextSize(c.value == kUpXeSS ? xess : T(c.name)).x + ImGui::GetFrameHeight() + 2 * ImGui::GetStyle().FramePadding.x;
        if (x > w) w = x;
    }
    const char* const howTo = N_("libxess.dll is missing. To use XeSS, copy it from the mod's download next to the other files and restart the game.");
    const char* preview = cur->value == kUpXeSS ? xess : T(cur->name);
    if (cur->value == kUpAuto && shown == kUpDLSS) preview = T("Automatic: using NVIDIA DLSS");
    if (cur->value == kUpAuto && shown == kUpFSR) preview = T("Automatic: using AMD FSR");
    ImGui::SetNextItemWidth(w);
    if (ImGui::BeginCombo(TL("Upscaler"), preview, ImGuiComboFlags_HeightLarge)) {
        for (const UpChoice& c : kUpChoices) {
            const bool sel = c.value == g_set.upscaler, off = c.value == kUpXeSS && offer != kXessOffered;
            if (off) { char id[220]; snprintf(id, sizeof(id), "%s###Intel XeSS", xess); ImGui::Selectable(id, sel, ImGuiSelectableFlags_Disabled); }
            else if (ImGui::Selectable(TL(c.name), sel) && !sel) { g_set.upscaler = c.value; changed = true; }
            if (sel) ImGui::SetItemDefaultFocus();
            Tip(c.help, ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip));
            if (off && offer == kXessNotInstalled) { ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w); Dim(howTo); ImGui::PopTextWrapPos(); } // always visible: a controller cannot point at a greyed entry
            else if (!off && c.value == kUpXeSS && vendor && vendor != 0x10DE) { ImGui::SameLine(); Experimental(); }
        }
        ImGui::EndCombo();
    }
    Help(cur->help);
    if (cur->value == kUpXeSS && offer != kXessOffered) { // saved, but it cannot run: no failure, Automatic does the work
        if (offer == kXessNotInstalled) Dim(howTo);
        Dim("XeSS cannot run here now, so the mod works like Automatic. Your choice stays saved.");
    }
    return changed;
}

// Top of the menu, on every tab: the running upscaler's own status line, the frame rate, and what is wrong with the
// upscaling, if anything. Notes about the menu key and the language are on the Menu / Language tab.
static void DrawNow(const HookStatus& hs, int shown, unsigned vendor)
{
    if (hs.buildOff == 1) Red("The game was updated, and the last two starts with the mod did not go well: DLSS / FSR stay off this time. The next start of the game tries again.");
    else if (hs.buildOff == 3) Red("The game was updated, and the mod could not adapt itself to it this time: DLSS / FSR stay off. One of the next starts of the game tries again.");
    else if (hs.buildOff) Red("The game was updated, and three starts with the mod did not go well: DLSS / FSR stay off. A new version of the mod or \"Reset settings\" on the Help tab lets it try again.");
    else if (hs.buildRejected) Red("Game build not recognised (game updated?): DLSS / FSR disabled, the game's own anti-aliasing stays. Needs a mod update.");
    else if (hs.buildChecking) Dim("The game was updated: the mod is still checking whether it works with this version.");
    if (hs.wrapped) {
        ImGui::TextColored(Bad(), TF("%ls wraps the game's DirectX 11: DLSS / FSR are off, the game's own anti-aliasing stays."), hs.wrapper);
        Dim("To use DLSS / FSR, remove it from the game folder (ReShade: dxgi.dll / d3d11.dll and ReShade.ini).");
    }
    char st[220] = ""; bool bad = false;
    if (shown == kUpDLSS) { Dlss_GetStatus(st, 200); bad = Dlss_Failed(); }
    else if (shown == kUpFSR) { Fsr_GetStatus(st, sizeof(st)); bad = Fsr_Failed(); }
    else if (shown == kUpXeSS) { Xess_GetStatus(st, sizeof(st)); bad = Xess_Failed() || strstr(st, "not supported"); } // a refused render scale is no failed state
#ifdef RELINK_DEV
    { static int was = -1; const int now = hs.buildRejected || hs.wrapped ? 2 : bad; // for test/run_lang.ps1
      if (now != was) { Log("menu status: %s", now == 2 ? "off" : now ? "failure" : "fine"); was = now; } }
#endif
    if (hs.buildRejected || hs.wrapped) {} // no upscaler runs, and the red line above says why
    else if (st[0]) {
        ImGui::TextColored(bad ? Bad() : Good(), "%s", TStatus(st).c_str());
        if (bad) {
            ImGui::TextUnformatted(T("The game's own anti-aliasing is used instead."));
            if (!ActsAuto(g_set.upscaler)) ImGui::TextUnformatted(T("What to do: on the Picture tab, set Upscaler to Automatic (recommended)."));
        }
        if (shown == kUpDLSS && vendor && vendor != 0x10DE) Red("No NVIDIA GPU detected: DLSS will not be available.");
    }
    else if (ActsAuto(g_set.upscaler)) ImGui::TextColored(Good(), "%s", T("Automatic: DLSS and FSR are not available here - game TAA at native resolution"));
    else ImGui::TextColored(Good(), "%s", T(shown == kUpGameTAA ? "Game TAA (built in)" : "Off (no anti-aliasing)"));
    {   static float f[kFt]; g_ftStats = FrameStats(f, FrameWindow(f, kFtWindow)); }
    ImGui::Text(TF("%.0f fps  (%.2f ms per frame, last 5 seconds)"), g_ftStats.avg > 0 ? 1000 / g_ftStats.avg : 0.0f, g_ftStats.avg);
    const float up = Hook_UpscalerGpuMs();
    if (up > 0 && (Overlay_Upscaler() == kUpDLSS || Overlay_Upscaler() == kUpFSR || Overlay_Upscaler() == kUpXeSS)) { ImGui::SameLine(); ImGui::TextDisabled(TF("  upscaler: %.2f ms GPU"), up); }
    if (Overlay_FramesShown() > 1) ImGui::Text(TF("Smooth Motion: about %.0f fps shown"), g_ftStats.avg > 0 ? 1000 / g_ftStats.avg * Overlay_FramesShown() : 0);
}

static bool DrawAdvancedPicture(float s, int shown, unsigned vendor)
{
    bool changed = false;
    if (shown == kUpDLSS) {
        // DLSS model families (DLSS SDK 310.9.16, nvsdk_ngx_defs.h): CNN = presets E/F, Transformer = K/J,
        // Transformer 2 = M/L. g_set.preset indexes kPresetKeys { default, K, J, L, M, F, E } (ini unchanged).
        static const int kModelOf[7] = { 0, 2, 2, 3, 3, 1, 1 };
        static const int kVariant[4][2] = { { 0, 0 }, { 6, 5 }, { 1, 2 }, { 4, 3 } }; // [model][0] = recommended preset
        const bool autoK = Dlss_AutoPreset() != 0; // Automatic is preset K here, not NVIDIA's choice
        const char* const models[] = { autoK ? N_("Automatic") : N_("Automatic (NVIDIA's choice)"), N_("CNN (older)"), N_("Transformer (DLSS 4)"), N_("Transformer 2 (DLSS 4.5)") };
        static const char* const variants[4][2] = { { "", "" }, { "E", N_("F (NVIDIA plans to remove it)") },
            { N_("K (NVIDIA recommends it)"), "J" }, { "M", "L" } };
        int model = kModelOf[Clamp(g_set.preset, 0, 6)];
        if (ComboT("Model", &model, models, 4, 320 * s)) { g_set.preset = kVariant[model][0]; changed = true; }
        // Model facts from NVIDIA's DLSS Programming Guide (SDK, revision 310.6.0, section on presets); costs measured
        // on the test PC (docs/DEVELOPMENT.md). Image quality between the models was not judged: no claims about it here.
        Help("Which of NVIDIA's DLSS AI models rebuilds the picture.\n\n"
             "Automatic: on RTX 20 and RTX 30 cards, Transformer (preset K) at every quality level, because it costs less "
             "graphics card time than Transformer 2 (EXPERIMENTAL: not tested on these cards). With automatic resolution, "
             "also preset K. Otherwise NVIDIA's default for each quality level: NVIDIA's DLSS guide names Transformer (preset K) for "
             "DLAA, Quality and Balanced, and Transformer 2 for Performance (preset M) and Ultra Performance (preset L). "
             "NVIDIA can change its defaults in later updates.\n"
             "CNN: NVIDIA's older model. The lightest on the graphics card.\n"
             "Transformer: NVIDIA's DLSS 4 model.\n"
             "Transformer 2: NVIDIA's newest model (DLSS 4.5). Costs the most graphics card time.\n\n"
             "Measured on one RTX 5070 Ti, Quality 1440p -> 4K: CNN about 0.8 ms per frame, Transformer about 1.5 ms, "
             "Transformer 2 about 3 ms (preset M) to 4 ms (preset L). Slower cards need longer.\n\n"
             "To see how they look on your screen, choose a screenshot key on the Menu / Language tab and press it together with Ctrl in the game: "
             "that saves a picture with every model.\n\n"
             "If you set a DLSS override in the NVIDIA app, the driver uses that instead of this choice.");
        if (!model && autoK && !Dlss_DriverOverridePreset()) { // an override in the NVIDIA app wins: the Picture tab says so
            Dim("Automatic uses Transformer (preset K) here.");
            if (Hook_OlderRtx()) { ImGui::SameLine(); Experimental(); }
        }
        if (model) {
            int v = g_set.preset == kVariant[model][1] ? 1 : 0;
            if (ComboT("Preset", &v, variants[model], 2, 320 * s)) { g_set.preset = kVariant[model][v]; changed = true; }
            Help("A variant of the model above. Keep the first one unless you want to compare.\n\n"
                 "NVIDIA's DLSS guide: J is similar to K, with slightly less ghosting but more flicker; NVIDIA recommends K. "
                 "M and L are NVIDIA's defaults for Performance and Ultra Performance; L costs more. "
                 "NVIDIA plans to remove preset F.");
        }
        changed |= DrawMovingSharp(s);
    } else if (shown == kUpFSR) {
        static const char* const backends[] = { N_("Automatic"), N_("AMD runtime (DirectX 12)"), N_("Built-in (DirectX 11, experimental)") };
        changed |= ComboT("Backend", &g_set.fsrBackend, backends, 3, 320 * s);
        Help("Leave this on Automatic.\n\n"
             "AMD runtime: AMD's official FSR, including FSR 4 on Radeon cards that support it.\n"
             "Built-in: a copy of FSR 3.1.4 inside the mod, for Steam Deck / Linux, where AMD's runtime cannot run. "
             "Tested on Windows only: on Steam Deck / Linux it is experimental and not tested.");
        const char* names[17]; names[0] = T("Auto (newest for this GPU)");
        int n = 1 + Fsr_GetVersions(names + 1, 16), cur = 0;
        if (n > 1) { // versions exist only for the AMD runtime
            for (int i = 1; i < n; ++i) if (!_stricmp(names[i], g_set.fsrVersion)) cur = i;
            ImGui::SetNextItemWidth(320 * s);
            if (ImGui::Combo(TL("Version"), &cur, names, n)) {
                strncpy_s(g_set.fsrVersion, cur ? names[cur] : "auto", _TRUNCATE); changed = true;
            }
            Help("Which FSR version AMD's runtime uses. Auto picks the newest one your graphics card supports.");
        }
        if (Fsr_BuiltinActive()) { Experimental(); Dim("Built-in: FSR 3.1.4 inside DirectX 11, for Proton / Steam Deck."); }
        else if (n > 1 && vendor != 0x1002) { Experimental(); Dim("FSR 4 is used automatically on AMD GPUs whose driver offers it."); } // AMD: on the Picture tab
        changed |= DrawMovingSharp(s);
        {   static const char* const ghost[] = { N_("Off (AMD's default)"), N_("Low"), N_("Medium"), N_("High") };
            changed |= ComboT("Reduce ghosting", &g_set.fsrGhost, ghost, 4, 320 * s);
            Help("Makes FSR 3.1 react more strongly where it sees colours change between frames, so it keeps less of "
                 "older frames there (AMD's \"shading change scale\": Low 2x, Medium 4x, High 8x).\n\n"
                 "Try it if you see trails behind moving things.\n\n"
                 "Measured in a test scene, not in the game: High clearly shortened the trail behind a large bright "
                 "block on a still background, helped less when the background moved too, and did not help behind a "
                 "thin, slow, digit-sized shape (it left a little more trail). No extra shimmer was measured. "
                 "In one fight no clear difference was visible. Damage numbers and name tags are drawn after upscaling, so "
                 "this setting does not change them. Made for FSR 3.1; whether FSR 4 uses it is not tested.");
        }
        bool srgb = g_set.fsrSrgb != 0;
        if (ImGui::Checkbox(TL("Colour input is gamma-encoded (default on)"), &srgb)) { g_set.fsrSrgb = srgb; changed = true; }
        Help("Technical setting: leave it on. Only turn it off if colours look wrong with FSR.");
    } else if (shown == kUpXeSS) changed |= DrawMovingSharp(s);
    if (g_set.upscaler != kUpOff) {
        bool mb = g_set.mipBias != 0;
        if (ImGui::Checkbox(TL("Keep native texture detail at lower render scales (mip bias)"), &mb)) { g_set.mipBias = mb; changed = true; }
        Help("When the game draws fewer pixels than your screen has, it would also use blurrier versions of its textures. "
             "This keeps textures as detailed as at full resolution. Recommended: on. It has no effect at 100% / DLAA / Native AA.");
        if (mb) {
            ImGui::SetNextItemWidth(320 * s);
            changed |= Slider(TL("Extra bias"), &g_set.mipBiasOffset, -1.0f, 1.0f, "%+.2f");
            Help("Fine-tunes the option above. Negative: even sharper textures, but fine patterns may shimmer. Positive: softer. 0 is recommended.");
            const float cur = Overlay_MipBias();
            ImGui::TextDisabled(cur != 0.0f ? TF("Texture LOD bias now: %.2f") : TF("Texture LOD bias now: none (native render resolution)"), cur);
        }
    }
    if (shown == kUpDLSS || shown == kUpFSR || shown == kUpXeSS) changed |= DrawCalibration(s);
    return changed;
}

static bool DrawPictureTab(float s, const HookStatus& hs, int shown, unsigned vendor)
{
    static const char* const kModeHelp =
        N_("How many pixels the game draws before upscaling, as a share of your screen resolution. "
        "Lower = more frames per second but a softer picture.\n\n"
        "DLAA / Native AA draw at full resolution and only smooth jagged edges: the best picture, no speed gain. "
        "Quality is a good balance. At 4K, Performance still looks good.");
    static const char* const kScaleHelp =
        N_("Your own render resolution, in percent of your screen resolution per side (100% = native).");
    static const char* const kSharpHelp =
        N_("Makes the picture crisper. Too much looks grainy or puts bright outlines on edges. 0 = off; 20 to 50% is a good start.");
    bool changed = DrawUpscalerChoice(s, shown, vendor);
    if (shown == kUpDLSS) {
        static const char* const modes[] = { N_("DLAA (100%)"), N_("Quality (66.7%)"), N_("Balanced (58%)"), N_("Performance (50%)"), N_("Ultra Performance (33.3%)"), N_("Custom") };
        ImGui::BeginDisabled(g_set.autoRes != 0);
        changed |= ComboT("Quality level", &g_set.dlssMode, modes, kDlssModeCount, 320 * s);
        Help(kModeHelp);
        if (g_set.dlssMode == kDlssCustom) { ImGui::SetNextItemWidth(320 * s); changed |= Slider(TL("Render scale"), &g_set.customPct, 33, 100, "%d%%"); Help(kScaleHelp); }
        ImGui::EndDisabled();
        if (g_set.autoRes) Dim("Automatic resolution is choosing this now.");
        changed |= DrawAutoRes(s);
        ImGui::SetNextItemWidth(320 * s);
        changed |= Slider(TL("Sharpening##dlss"), &g_set.dlssSharpPct, 0, 100, g_set.dlssSharpPct ? "%d%%" : TF("off"));
        Help(kSharpHelp);
        if (const int drv = Dlss_DriverOverridePreset()) {
            const char* fam = drv == 5 || drv == 6 ? "CNN" : drv == 10 || drv == 11 ? "Transformer" : drv == 12 || drv == 13 ? "Transformer 2" : T("unknown model");
            ImGui::TextColored(Warn(), TF("The NVIDIA app overrides the DLSS model: it forces %s, preset %c."), fam, drv >= 1 && drv <= 26 ? 'A' + drv - 1 : '?');
            Help("A DLSS override is set in the NVIDIA app (\"DLSS Override - Model presets\"), so the driver uses its own "
                 "model instead of the one chosen under Advanced picture options.\n\n"
                 "To choose the model here, open the NVIDIA app, go to Graphics, and set that override back to its default, "
                 "in the global settings or for this game. Then restart the game.");
        }
    } else if (shown == kUpFSR) {
        const char* ver[16];
        if (vendor == 0x1002 && Fsr_GetVersions(ver, 16) > 0) { Experimental(); Dim("FSR 4 is used automatically on AMD GPUs whose driver offers it."); }
        static const char* const modes[] = { N_("Native AA (100%)"), N_("Quality (66.7%)"), N_("Balanced (58.8%)"), N_("Performance (50%)"), N_("Ultra Performance (33.3%)"), N_("Custom") };
        ImGui::BeginDisabled(g_set.autoRes != 0);
        changed |= ComboT("Quality level", &g_set.fsrMode, modes, kDlssModeCount, 320 * s);
        Help(kModeHelp);
        if (g_set.fsrMode == kDlssCustom) { ImGui::SetNextItemWidth(320 * s); changed |= Slider(TL("Render scale"), &g_set.fsrCustomPct, 33, 100, "%d%%"); Help(kScaleHelp); }
        ImGui::EndDisabled();
        if (g_set.autoRes) Dim("Automatic resolution is choosing this now.");
        changed |= DrawAutoRes(s);
        ImGui::SetNextItemWidth(320 * s);
        changed |= Slider(TL("Sharpening"), &g_set.fsrSharpPct, 0, 100, g_set.fsrSharpPct ? "%d%%" : TF("off"));
        Help(kSharpHelp);
    } else if (shown == kUpXeSS) {
        static const char* const modes[] = { N_("Native AA (100%)"), N_("Ultra Quality (66.7%)"), N_("Quality (58.8%)"), N_("Balanced (50%)"), N_("Ultra Performance (33.3%)"), N_("Custom") };
        if (vendor && vendor != 0x10DE) { Dim("XeSS on this graphics card:"); Experimental(); }
        ImGui::BeginDisabled(g_set.autoRes != 0);
        changed |= ComboT("Quality level", &g_set.xessMode, modes, kDlssModeCount, 320 * s);
        Help("How many pixels the game draws before upscaling, as a share of your screen resolution. "
             "Lower = more frames per second but a softer picture.\n\n"
             "Intel names its modes differently from NVIDIA and AMD: XeSS Ultra Quality draws as many pixels as DLSS / FSR Quality, "
             "and XeSS Balanced as many as DLSS / FSR Performance.");
        if (g_set.xessMode == kDlssCustom) { ImGui::SetNextItemWidth(320 * s); changed |= Slider(TL("Render scale"), &g_set.xessCustomPct, 33, 100, "%d%%"); Help(kScaleHelp); }
        ImGui::EndDisabled();
        if (g_set.autoRes) Dim("Automatic resolution is choosing this now.");
        changed |= DrawAutoRes(s);
        ImGui::SetNextItemWidth(320 * s);
        changed |= Slider(TL("Sharpening##xess"), &g_set.xessSharpPct, 0, 100, g_set.xessSharpPct ? "%d%%" : TF("off"));
        Help(kSharpHelp);
    } else if (g_set.upscaler == kUpGameTAA) {
        ImGui::SetNextItemWidth(320 * s);
        changed |= Slider(TL("Render scale"), &g_set.taaPct, 33, 100, "%d%%");
        Help("100% = native resolution. Lower draws fewer pixels and uses the game's own (simpler) upscaler: faster, but blurrier than DLSS / FSR / XeSS.");
    } else if (g_set.upscaler == kUpOff) {
        Dim("Native resolution, the TAA pass is replaced by a plain copy (aliased image).");
        if (hs.taaDraws && !hs.offActive) Dim("(waiting for the render resolution to return to native)");
    }
    {
        bool af = g_set.af16 != 0;
        if (ImGui::Checkbox(TL("Sharper floors and walls (16x anisotropic filtering)"), &af)) { g_set.af16 = af; changed = true; }
        Help("Keeps textures sharp on surfaces seen at a shallow angle, such as floors, roads and walls in the distance. "
             "The game uses 2x to 8x; this raises it to 16x. Very small performance cost.");
    }
    if (g_set.upscaler != kUpOff) {
        ImGui::Spacing();
#ifdef RELINK_DEV
        { static int adv = -1; wchar_t ev[4]; if (adv < 0) adv = DevEnv(L"RELINK_TEST_ADVANCED", ev, 4) && ev[0] == L'1'; if (adv) ImGui::SetNextItemOpen(true, ImGuiCond_Once); }
#endif
        if (ImGui::CollapsingHeader(TL("Advanced picture options"))) {
            ImGui::Indent(12 * s);
            changed |= DrawAdvancedPicture(s, shown, vendor);
            ImGui::Unindent(12 * s);
        }
    }
    return changed;
}

// Why frame generation does not run although it is switched on (framegen.h).
static const char* const kFgWhyTexts[kFgWhyCount] = { "",
    N_("Off: libxess_fg.dll or libxell.dll was missing when the game started."),
    N_("Off: libxess_fg.dll or libxell.dll is damaged or not Intel's original file. Copy both from the download again."),
    N_("Off: Windows is missing the Microsoft Visual C++ 2015-2022 Redistributable (x64). Install it from Microsoft, then restart the game."),
    N_("Off: libxess_fg.dll and libxell.dll are not a version this mod works with. Copy both from the mod's own download."),
    N_("Off: it does not work on Linux and Steam Deck (Proton)."),
    N_("Off: another tool in the game folder (for example ReShade) sits between the game and DirectX."),
    N_("Off: NVIDIA Smooth Motion is on for this game. Use only one of the two."),
    N_("Off: the game is in exclusive full screen. Choose borderless or windowed in the game's options, then restart the game."),
    N_("Off: the game's picture is not in the normal 8-bit format (HDR?)."),
    N_("Off: this graphics card or its driver cannot run it."),
    N_("Off: it did not get the video memory it needs. Lower settings may help. To try again, choose Off and then switch it on."),
    N_("Off: it stopped after an error (see relink_hook.log). The game goes on without it. To try again, choose Off and then switch it on.") };

static const char* FgWhyText(FgWhy why, FgKind kind)
{
    if (kind == kFgDlss) switch (why) {
    case kFgFiles: return N_("Off: nvngx_dlssg.dll was missing when the game started.");
    case kFgSignature: return N_("Off: nvngx_dlssg.dll is damaged or not NVIDIA's original file.");
    case kFgCard: return N_("Off: DLSS frame generation needs a GeForce RTX 40 or newer and a current driver.");
    default: break;
    }
    if (kind == kFgFsr) switch (why) {
    case kFgFiles: return N_("Off: amd_fidelityfx_framegeneration_dx12.dll was missing when the game started.");
    case kFgSignature: case kFgVersion: return N_("Off: amd_fidelityfx_framegeneration_dx12.dll is damaged or not AMD's original file.");
    default: break;
    }
    return kFgWhyTexts[why];
}

static bool DrawFrameGen(float s)
{
    bool changed = false;
    const bool proton = Hook_WineVersion() != nullptr;
    bool gone[kFgKinds] = {}, none = true; for (int i = 1; i < kFgKinds; ++i) { gone[i] = FrameGen_FilesMissing(i); none = none && gone[i]; }
    FgStatus st; FrameGen_GetStatus(&st);
    ImGui::BeginDisabled(proton || none); // the saved choice stays as it is
    static const char* const kinds[kFgKinds] = { N_("Off"), "Intel XeSS", "NVIDIA DLSS", "AMD FSR" };
    ImGui::SetNextItemWidth(320 * s);
    if (ImGui::BeginCombo(TL("Frame generation (experimental)"), T(kinds[Clamp(g_set.frameGen, 0, kFgKinds - 1)]))) {
        for (int i = 0; i < kFgKinds; ++i) {
            const bool now = g_set.frameGen == i;
            if (ImGui::Selectable(T(kinds[i]), now, gone[i] ? ImGuiSelectableFlags_Disabled : 0)) { g_set.frameGen = i; changed = true; }
            if (now) ImGui::SetItemDefaultFocus();     // with a controller the list opens on the current choice
        }
        ImGui::EndCombo();
    }
    const bool on = g_set.frameGen != 0;
    ImGui::EndDisabled();
    Help("Shows one added picture between every two pictures the game draws, made by Intel XeSS, NVIDIA DLSS or AMD FSR. "
         "Meant for PCs that cannot reach 120 frames per second.\n\n"
         "Motion looks smoother, but the controls do not react faster: the delay between pressing a button and seeing it goes up by "
         "about 10 to 20 ms (measured in a test program on one RTX 5070 Ti). The HUD and damage numbers still move at the game's real rate.\n\n"
         "You can switch it on and off while you play. The first time it takes a few seconds to start; the game goes on meanwhile.\n\n"
         "It works with every choice in the Picture tab. The game must be in borderless or windowed mode, and NVIDIA Smooth Motion must be off. "
         "A screen with 120 Hz or more is best: the game itself then draws at most half as many pictures as the screen shows.\n\n"
         "Tested only on one RTX 5070 Ti at 4K. AMD and Intel graphics cards are not tested.");
    if (proton) { Dim(kFgWhyTexts[kFgProton]); return changed; }
    if (none) { Dim("Its files are missing. Copy all DLL files from the mod's download next to the other files, then restart the game."); return changed; }
    if (on) {
        ImGui::SetNextItemWidth(320 * s);
        ImGui::BeginDisabled(!st.most); // known as soon as it has started
        const int most = st.most ? st.most : g_set.frameGenFps > 20 ? g_set.frameGenFps + 1 : 21; int v = g_set.frameGenFps && g_set.frameGenFps < most ? g_set.frameGenFps : most;
        if (Slider(TL("Limit for the game's own frames"), &v, 20, most, v < most ? TF("%d fps") : st.most ? TF("automatic (%d fps)") : TF("automatic"))) { g_set.frameGenFps = v < most ? (v < 20 ? 20 : v) : 0; changed = true; }
        ImGui::EndDisabled();
        Help("How many frames per second the game itself may draw while frame generation runs. About twice as many are shown.\n\n"
             "Automatic is the highest value that helps: just under half of your screen's refresh rate, or of NVIDIA's \"Max Frame Rate\" setting if that is lower. "
             "If another program limits the frame rate (for example RivaTuner), set this to just under half of that limit; otherwise the delay goes up.");
    }
    if (st.active && st.generating) {
        ImGui::TextColored(Good(), TF("Running: the game draws %.0f fps, %.0f fps are shown."), st.real, st.shown);
        if (st.hintFps) ImGui::TextColored(Warn(), TF("The game does not reach its limit: the graphics card is fully busy, or another program limits the frame rate. For less delay, set the limit above to %d fps."), st.hintFps);
    } else if (st.active && st.exclusive) Dim("Paused: the game is in exclusive full screen. Choose borderless or windowed in the game's options.");
    else if (st.active) { HookStatus hs; Hook_GetStatus(&hs); if (!hs.buildRejected) Dim("Waiting: it pauses while the game loads and in some menus."); } // rejected: it gets no pictures, and the red line at the top says why
    else if (on && st.starting) Dim("Starting: the first time this takes a few seconds.");
    else if (on && st.why > kFgNone && st.why < kFgWhyCount) Red(FgWhyText(st.why, st.kind));
    return changed;
}

static bool DrawPerformanceTab(float s, unsigned vendor)
{
    bool changed = false;
    FgStatus now; FrameGen_GetStatus(&now);
    const bool gen = FrameGen_Active() || now.starting; // from the choice on: nothing in the menu jumps when it comes on a moment later
    if (gen) Dim("While frame generation runs, its own limit counts, and Reflex and Anti-Lag 2 are off.");
    ImGui::BeginDisabled(gen);
    ImGui::SetNextItemWidth(320 * s);
    changed |= Slider(TL("Frame rate limit"), &g_set.fpsLimit, 0, 500, g_set.fpsLimit ? TF("%d fps") : TF("off"), 20);
    Help("Caps the frame rate. A cap a few frames below your monitor's refresh rate (for example 117 on a 120 Hz monitor) "
         "gives smoother motion and less input delay. Off = no cap.\n\n"
         "With NVIDIA Smooth Motion the limit counts the frames that are shown, including the added ones.");
    if (vendor == 0x10DE) {
        static const char* const modes[] = { N_("Off"), N_("On"), N_("On + Boost") };
        changed |= ComboT("NVIDIA Reflex", &g_set.reflex, modes, 3, 320 * s, "Reflex");
        Help("Shortens the delay between pressing a button and seeing it happen on screen. On is recommended. "
             "On + Boost also keeps the graphics card's clock speed up: slightly lower delay, more power use.");
        if (!Latency_ReflexAvailable()) Red("Reflex is not available with this driver (see relink_hook.log).");
    } else if (vendor == 0x1002) {
        bool al = g_set.antiLag2 != 0;
        if (ImGui::Checkbox(TL("AMD Anti-Lag 2"), &al)) { g_set.antiLag2 = al; changed = true; }
        Help("AMD's version of NVIDIA Reflex: shortens the delay between pressing a button and seeing it on screen. "
             "Needs a Radeon RX 5000 or newer with a current driver.\n\nExperimental: not tested on such a card yet.");
        ImGui::SameLine(); Experimental();
        if (!Latency_AntiLag2Available()) Red("Anti-Lag 2 is not available with this GPU or driver (see relink_hook.log).");
    }
    ImGui::EndDisabled();
    char st[200]; Latency_GetStatus(st, sizeof(st));
    ImGui::TextDisabled(TF("Now: %s"), TStatus(st).c_str());
    ImGui::Spacing();
    changed |= DrawFrameGen(s);
    ImGui::Spacing();
    ImGui::TextUnformatted(T("Frame times, last 5 seconds")); Help(
        "How long each frame took, newest on the right. Higher = slower. A flat line means the game sends out its frames at an even pace. "
        "The number in the top-left corner is the top of the graph; the graph rescales itself.\n\n"
        "Red: frames that took more than twice as long as the average (a hitch, often seen as a stutter). "
        "Single hitches can happen when a scene loads or changes. Hitches: how many in the last 5 seconds.\n\n"
        "1% low: 99 of every 100 frames came at least this fast. Longest: the slowest single frame. "
        "ms = thousandths of a second.\n\n"
        "Yellow line: shown only with this mod's frame rate limit or automatic resolution; it marks that frame rate.\n\n"
        "Frames added by Lossless Scaling are not counted (it shows them from its own program), so other fps counters "
        "may show a higher number. With NVIDIA Smooth Motion the graph shows the frames the game itself draws; the text "
        "below it says how many are shown.\n\n"
        "A pause of more than 2 seconds without a new frame starts the graph again.");
    DrawFrameGraph(560 * s, 90 * s, true);
    bool fg = g_set.frameGraph != 0;
    if (ImGui::Checkbox(TL("Show the graph while playing"), &fg)) { g_set.frameGraph = fg; changed = true; }
    Help("Keeps a small copy of this graph in a corner of the screen while the menu is closed, to spot stutter while you play. "
         "It is drawn every frame while it is shown, and it can show up in screenshots and video recordings.");
    if (g_set.frameGraph) {
        static const char* const corners[] = { N_("Top left"), N_("Top right"), N_("Bottom left"), N_("Bottom right") };
        ImGui::SameLine(); changed |= ComboT("##corner", &g_set.frameGraphCorner, corners, 4, 160 * s);
    }
    return changed;
}

// The two buttons that open the menu: a list for each, the first one with "Off".
static const char* PadName(int i)
{
    static const char* const dpad[] = { N_("D-pad up"), N_("D-pad down"), N_("D-pad left"), N_("D-pad right") }; // the others are called what is printed on them
    static_assert(kPadButtonCount == 16, "the direction pad comes last");
    return i < 0 ? T("Off") : i < 12 ? kPadButtons[i].label : T(dpad[i - 12]);
}
static bool DrawPadKeys(float s)
{
    bool changed = false;
    const bool two = g_set.pad.On();
    const float gap = ImGui::GetStyle().ItemInnerSpacing.x, plus = ImGui::CalcTextSize("+").x + 2 * gap;
    float w = (320 * s - plus) / 2;                                    // together as wide as the other lists
    for (int i = -1; i < kPadButtonCount; ++i) { const float x = ImGui::CalcTextSize(PadName(i)).x + ImGui::GetFrameHeight() + 2 * ImGui::GetStyle().FramePadding.x; if (x > w) w = x; }
    const auto list = [&](bool first, const char* label) {
        const int now = first ? g_set.pad.hold : g_set.pad.press;
        ImGui::SetNextItemWidth(two ? w : 2 * w + plus);
        if (!ImGui::BeginCombo(label, PadName(now), ImGuiComboFlags_HeightLarge)) return;
        for (int i = first ? -1 : 0; i < kPadButtonCount; ++i) {
            if (ImGui::Selectable(PadName(i), i == now) && i != now) { AcquireSRWLockExclusive(&g_padLock); g_set.pad.Set(first, i); ReleaseSRWLockExclusive(&g_padLock); changed = true; }
            if (i == now) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    };
    char label[160]; snprintf(label, sizeof(label), "%s###padkeys", two ? "" : T("Open with a controller")); // keeps its place in the menu when it changes to or from Off
    list(true, label);
    if (two) {
        g_helpToo = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
        ImGui::SameLine(0, gap); ImGui::TextUnformatted("+");
        ImGui::SameLine(0, gap); list(false, TL("Open with a controller"));
    }
    return changed;
}

static bool DrawMenuTab(float s)
{
    bool changed = DrawLanguage(s);
    ImGui::SetNextItemWidth(320 * s);
    changed |= Slider(TL("Text size"), &g_set.menuTextPct, 75, 200, "%d%%");
    Help("Makes the menu's text (and the whole menu) bigger or smaller. 100% is the normal size. Applies when you let go of the slider.");
    static const char* const themes[] = { N_("Dark"), N_("Light"), N_("Classic"), N_("High contrast") };
    changed |= ComboT("Colours", &g_set.menuTheme, themes, 4, 320 * s);
    Help("The menu's colours. High contrast uses white text on black with yellow highlights, for easier reading.");
    changed |= DrawPadKeys(s);
    Help("Keep the first button pressed and hold the second one for half a second: this menu opens, and closes the same way. A shorter press does what it always does in the game.\n\n"
         "View is the small button with two squares, Menu the one with three lines. On a PlayStation controller, LB is L1, RB is R1, LT is L2, RT is R2, View is Share or Create, and Menu is Options.\n\n"
         "In this menu, the direction pad or the left stick selects a setting. A opens or switches it, left and right move a slider, B goes back, LB and RB show the other tabs, and the right stick scrolls.");
    if (g_set.pad.Clash()) ImGui::TextColored(Warn(), "%s", T("Relink uses these buttons itself while you play, so this menu may open when you don't want it to. With Menu as the second button, that does not happen."));
    ImGui::SetNextItemWidth(320 * s);
    if (ImGui::BeginCombo(TL("Screenshot key"), g_set.shotKey < 0 ? T("Off") : kMenuKeyDefs[g_set.shotKey].label, ImGuiComboFlags_HeightLarge)) {
        for (int i = -1; i < (int)_countof(kMenuKeyDefs); ++i) {
            if (i >= 0 && IsMenuVk(kMenuKeyDefs[i].vk)) continue; // opens this menu
            if (ImGui::Selectable(i < 0 ? T("Off") : kMenuKeyDefs[i].label, i == g_set.shotKey)) { g_set.shotKey = i; changed = true; }
            if (i == g_set.shotKey) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    Help("Press this key in the game to save the same view once with each upscaler, as pictures in the folder relink_shots. That way you can compare them on your "
         "own screen. Keep the camera still until it is done (about 20 seconds).\n\n"
         "Together with Shift: also DLSS with sharpening, without the added texture detail and with 16x filtering. Together with Ctrl: every upscaler, "
         "quality level and DLSS model (45 pictures, about 3 minutes).\n\n"
         "Off by default, because other mods may use the same key.");
    ImGui::Spacing();
    ImGui::TextDisabled(TF("Menu key: %s. To use another key, change menu_key in relink_hook.ini (see INSTALL.md)."), MenuKeyText().c_str());
    { const std::string note = MenuKeyNote(); if (!note.empty()) ImGui::TextColored(Warn(), "%s", note.c_str()); }
    return changed;
}


// The Picture and Frame rate tabs as they are right after installing. What the menu itself needs stays: somebody without an Insert key
// could not open it any more.
static void ResetSettings()
{
    Settings d; d.upscaler = kUpAuto;
    AcquireSRWLockExclusive(&g_padLock);             // the thread that reads the controllers looks at pad
    strcpy_s(d.menuKey, g_set.menuKey); d.pad = g_set.pad; d.shotKey = g_set.shotKey;
    d.menuTextPct = g_set.menuTextPct; d.menuTheme = g_set.menuTheme; strcpy_s(d.language, g_set.language);
    g_set = d;
    ReleaseSRWLockExclusive(&g_padLock);
    Hook_ForgetTries();
    Log("menu: the picture and frame rate settings were reset");
}
static bool DrawReset() // true: they were reset
{
    static bool back = false;
    if (ImGui::Button(TL("Reset settings"))) g_resetStep = 1;
    if (back) { back = false; ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow()); ImGui::SetNavCursorVisible(true); } // keyboard or controller: the button that was pressed is gone
    if (g_resetStep != 1)                            // it would cover the question
        Help("For when the game got slow or the picture looks wrong and you don't remember what you changed.\n\n"
             "Everything on the Picture and Frame rate tabs goes back to how it was right after installing. The Menu / Language tab stays as it is.");
    if (g_resetStep == 2) ImGui::TextColored(Good(), "%s", T("Done."));
    if (g_resetStep != 1) return false;
    ImGui::TextUnformatted(T("Put everything on the Picture and Frame rate tabs back to how it was right after installing?"));
    const ImVec2 size(ImGui::GetFontSize() * 5, 0);
    const bool yes = ImGui::Button(TL("Yes"), size); ImGui::SameLine();
    const bool no = ImGui::Button(TL("No"), size);
    if (yes) ResetSettings();
    if (yes || no) { g_resetStep = yes ? 2 : 0; back = ImGui::GetCurrentContext()->NavCursorVisible; }
    return yes;
}

static bool DrawHelpTab(const HookStatus& hs)
{
    ImGui::TextUnformatted(T("Text too small or hard to read? Change Text size and Colours on the Menu / Language tab."));
    ImGui::Spacing();
    const bool reset = DrawReset();
    ImGui::Spacing();
    Dim("Problem? Press \"Save a problem report\" and attach relink_hook_report.txt to your report.");
    if (hs.adapter[0] && (Hook_AdapterVendor() != 0x10DE || Hook_WineVersion()))
        { ImGui::PushStyleColor(ImGuiCol_Text, Good()); ImGui::TextWrapped("%s", T("Hardly tested on AMD, Intel, Steam Deck and Linux so far. A report from you helps, even when everything works.")); ImGui::PopStyleColor(); }
    {   static char saved[MAX_PATH * 2] = ""; static bool failed = false;
        if (ImGui::Button(TL("Save a problem report"))) { failed = !SaveReport(saved, sizeof(saved)); }
        Help("Writes relink_hook_report.txt into the game folder: the mod's log of this and the previous session, "
             "your mod settings and your graphics card. Attach that file when you report a problem.\n\n"
             "Your Windows user name and computer name are removed from it.\n\n"
             "If the game crashed, start it again and save the report then: it includes the session that crashed.");
        if (failed) Red("Could not write the report (see relink_hook.log).");
        else if (saved[0]) {
            ImGui::TextColored(Good(), TF("Saved: %s"), saved);
            if (!Hook_WineVersion()) { ImGui::SameLine(); if (ImGui::SmallButton(TL("Show in folder"))) ShowInExplorer(); }
        }
    }
    ImGui::SeparatorText(T("Status"));
    if (hs.buildOk) ImGui::Text(TF("Render %d x %d  ->  output %d x %d"), hs.renderW, hs.renderH, hs.outputW, hs.outputH);
    else if (!hs.buildRejected && !hs.wrapped) Dim("Engine sizes not available yet.");
    if (hs.buildFound) ImGui::TextWrapped("%s", T("The game was updated, and the mod has adjusted itself. If something looks wrong, look for a new version of the mod."));
    if (hs.adapter[0]) ImGui::Text(TF("GPU: %ls"), hs.adapter);
    if (!hs.wrapped && hs.under[0]) ImGui::TextColored(Good(), TF("%ls detected: DLSS / FSR run underneath it."), hs.under);
    ImGui::SeparatorText(T("About"));
    ImGui::TextDisabled(TF("relink_hook %s: unofficial mod, not made or endorsed by Cygames, NVIDIA, AMD or Intel."), RELINK_VERSION);
    Dim("Uses NVIDIA DLSS (NVIDIA Corporation), AMD FidelityFX Super Resolution (Advanced Micro Devices) and Intel XeSS (Intel Corporation).");
    Dim("Menu: Dear ImGui (Omar Cornut). Licences: THIRD_PARTY_NOTICES.txt in the mod's download.");
    return reset;
}

static bool g_padBusy = false;        // last frame: a list was open, a number was being typed or a slider being moved
constexpr int kTabs = 4;
static void DrawMenu(const HookStatus& hs)
{
    const float s = g_scale;
    g_padSliding = false;
    // The menu always stays whole on the screen, on any display and at any text size: never larger than the screen
    // (what does not fit scrolls, both ways), and moved back inside it every frame (dragged off, resolution changed).
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImVec2 at(40 * s, 40 * s);
#ifdef RELINK_DEV
    { wchar_t ev[4]; if (DevEnv(L"RELINK_TEST_OFFSCREEN", ev, 4) && ev[0] == L'1') at = ImVec2(disp.x * 0.8f, disp.y * 0.8f); } // must be moved back
#endif
    ImGui::SetNextWindowPos(at, ImGuiCond_Appearing);
    const float edge = 8 * g_baseScale;
    auto Inside = [&](ImVec2 p, ImVec2 sz) { // nearest place where the whole window is on the screen
        const float maxX = disp.x - sz.x - edge, maxY = disp.y - sz.y - edge;
        if (p.x > maxX) p.x = maxX;
        if (p.y > maxY) p.y = maxY;
        if (p.x < edge) p.x = edge;
        if (p.y < edge) p.y = edge;
        return p;
    };
    // Dragged past an edge: hold it there before Begin draws the frame (moving it afterwards tears frame and contents apart).
    if (const ImGuiWindow* w = ImGui::FindWindowByName("Relink Upscaler")) {
        const ImVec2 q = Inside(w->Pos, w->Size);
        if (w->WasActive && (q.x != w->Pos.x || q.y != w->Pos.y)) ImGui::SetNextWindowPos(q);
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(disp.x - 2 * edge > 1 ? disp.x - 2 * edge : 1, disp.y - 2 * edge > 1 ? disp.y - 2 * edge : 1));
    ImGui::SetNextWindowBgAlpha(g_themeApplied == 3 ? 1.0f : 0.92f); // high contrast: nothing of the game shows through
    ImGui::GetIO().ConfigNavCursorVisibleAlways = g_padInUse; // with a controller: always shows which setting is selected
    if (g_padInUse) {
        const ImGuiIO& io = ImGui::GetIO();
        if (fabsf(io.MousePos.x - g_padMouse.x) + fabsf(io.MousePos.y - g_padMouse.y) > 12 || io.MouseWheel || ImGui::IsAnyMouseDown()) g_padInUse = false;
        else ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    }
    bool open = true;
    ImGui::Begin("Relink Upscaler", &open, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                                     ImGuiWindowFlags_HorizontalScrollbar);
    {   // first frame, or the menu has grown
        const ImVec2 p = ImGui::GetWindowPos(), sz = ImGui::GetWindowSize(), q = Inside(p, sz);
        if (q.x != p.x || q.y != p.y) {
            ImGui::SetWindowPos(q);
            static int n = 0;
            if (n++ < 5) Log("overlay: menu %.0fx%.0f at (%.0f, %.0f) moved back inside the %.0fx%.0f screen to (%.0f, %.0f)",
                             sz.x, sz.y, p.x, p.y, disp.x, disp.y, q.x, q.y);
        }
    }
    const unsigned vendor = Hook_AdapterVendor();
    const int shown = ActsAuto(g_set.upscaler) ? AutoPick() : g_set.upscaler; // Automatic shows the settings of what it picked
    // The same width on every tab; longer texts wrap instead of widening the menu.
    const float width = 600 * s;
    ImGui::Dummy(ImVec2(width, 0));
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8 * s, 7 * s));
    DrawNow(hs, shown, vendor);
    ImGui::Spacing();
    bool changed = false;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14 * s, 6 * s)); // larger tabs: easier to hit
    const bool appearing = ImGui::IsWindowAppearing();                                     // the menu was just opened
    const bool tabs = ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_DrawSelectedOverline);
    ImGui::PopStyleVar();
    if (tabs) {
        int want = -1;
        static int shownTab = 0, turn = 0;             // LB / RB: the other tabs, when let go of (LB + Menu closes the menu)
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) turn = -1; else if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) turn = 1;
        if (g_padBusy || g_padWaiting) turn = 0;
        if (turn && !ImGui::IsKeyDown(turn < 0 ? ImGuiKey_GamepadL1 : ImGuiKey_GamepadR1)) { want = (shownTab + turn + kTabs) % kTabs; turn = 0; }
#ifdef RELINK_DEV
        { static int t = -2; wchar_t ev[4]; if (t == -2) t = DevEnv(L"RELINK_TEST_TAB", ev, 4) ? _wtoi(ev) : -1; if (t >= 0) want = t; t = -1; } // 0..3, once
#endif
        // The Menu tab always has the English word "Language" in its name: the way back from every language.
        char menuTab[96]; snprintf(menuTab, sizeof(menuTab), "%s / Language###Menu", T("Menu"));
        auto Tab = [&](int i, const char* label) {
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14 * s, 6 * s));
            const bool on = ImGui::BeginTabItem(label, nullptr, want == i ? ImGuiTabItemFlags_SetSelected : 0);
            ImGui::PopStyleVar();
            if (on && (shownTab != i || appearing)) { shownTab = i; g_resetStep = 0; if (g_padInUse) ImGui::NavInitWindow(ImGui::GetCurrentWindow(), true); } // its first setting gets selected
            if (on) ImGui::Spacing();
            return on;
        };
        if (Tab(0, TL("Picture"))) { changed |= DrawPictureTab(s, hs, shown, vendor); ImGui::EndTabItem(); }
        if (Tab(1, TL("Frame rate"))) { changed |= DrawPerformanceTab(s, vendor); ImGui::EndTabItem(); }
        if (Tab(2, menuTab)) { changed |= DrawMenuTab(s); ImGui::EndTabItem(); }
        if (Tab(3, TL("Help"))) { changed |= DrawHelpTab(hs); ImGui::EndTabItem(); }
        ImGui::EndTabBar();
    }
    ImGui::Separator();
    if (g_saveFailed) ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "%s", T("relink_hook.ini cannot be saved: your changes only last until you close the game."));
    if (g_padInUse) Dim("B closes this menu, LB and RB show the other tabs. Your changes are saved by themselves.");
    else ImGui::TextDisabled(TF("%s or Esc closes this menu. Your changes are saved by themselves."), MenuKeyText().c_str());
    ImGui::PopStyleVar();
    ImGui::PopTextWrapPos();
    const bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    ImGui::End();

    if (changed) {
        g_set.customPct = Clamp(g_set.customPct, 33, 100); g_set.taaPct = Clamp(g_set.taaPct, 33, 100);
        g_set.fsrCustomPct = Clamp(g_set.fsrCustomPct, 33, 100); g_set.fsrSharpPct = Clamp(g_set.fsrSharpPct, 0, 100); g_set.fsrGhost = Clamp(g_set.fsrGhost, 0, 3);
        g_set.dlssSharpPct = Clamp(g_set.dlssSharpPct, 0, 100);
        g_set.menuTextPct = Clamp(g_set.menuTextPct, 75, 200); g_set.menuTheme = Clamp(g_set.menuTheme, 0, 3);
        g_set.xessCustomPct = Clamp(g_set.xessCustomPct, 33, 100); g_set.xessSharpPct = Clamp(g_set.xessSharpPct, 0, 100);
        g_set.fpsLimit = g_set.fpsLimit <= 0 ? 0 : Clamp(g_set.fpsLimit, 20, 500); g_set.reflex = Clamp(g_set.reflex, 0, 2);
        g_set.frameGenFps = g_set.frameGenFps <= 0 ? 0 : Clamp(g_set.frameGenFps, 20, 500);
        g_set.fsrBackend = Clamp(g_set.fsrBackend, 0, 2);
        g_set.autoTarget = g_set.autoTarget <= 0 ? 0 : Clamp(g_set.autoTarget, 20, 500);
        g_set.autoMinPct = Clamp(g_set.autoMinPct, 33, 100); g_set.autoMaxPct = Clamp(g_set.autoMaxPct, g_set.autoMinPct, 100);
        g_dirty = true; g_dirtyTick = GetTickCount64();
    }
    static bool busy = false; // last frame: a list was open, or a number was being typed
    const bool wasBusy = busy;
    bool esc = ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !wasBusy;
#ifdef RELINK_DEV
    esc |= g_testEsc; g_testEsc = false;
#endif
    if (esc) g_escHidden = GetTickCount64() + 60;    // before the game sees keys again
    if (!open || esc || (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) && !g_padBusy)) SetMenuOpen(false);
    busy = g_menuOpen && (popup || ImGui::GetIO().WantTextInput);
    g_padBusy = busy || (g_menuOpen && ImGui::IsAnyItemActive()); // B: lets go of a slider first
}

static void RenderOverlay(IDXGISwapChain* sc)
{
    if (g_imguiFailed) return;
    if (!g_imgui) {
        if (g_sc) return;
        if (!InitImGui(sc)) { g_imguiFailed = true; return; }
    }
    if (sc != g_sc) return;
    ++g_presents;
    if (g_fgFirst) RecordFrameTime();
    EnsureWndProc();
    if (g_escHidden.load(std::memory_order_relaxed) && !EscHidden()) { // in every frame: a game that only asks while the key is down would never get it back
#ifdef RELINK_DEV
        Log("test: Esc is the game's again at present %d", g_presents);
#endif
    }

    // The menu key ([menu] menu_key, default Insert) toggles the menu (polled: works whatever the game does with its
    // window messages)
    static bool prevIns = false;
    HWND fg = GetForegroundWindow();
    bool focused = fg == g_hwnd || GetAncestor(g_hwnd, GA_ROOT) == fg;
    bool ins = focused && MenuKeyDown();
#ifdef RELINK_DEV
    {   // Steps at a Present number, or with an s behind it that many seconds after the first Present: RELINK_TEST_PRESS=<at>[,<at>...]:
        // the menu key reads as pressed (no window focus needed); RELINK_TEST_FGSEQ=<at>:off|xefg|dlssg|fsrfg|<number>[,...]: chooses
        // frame generation, or its limit, as the menu does; <at>:@taa|@off|@dlss|@fsr|@xess the upscaler
        struct Step { int at; bool sec, done; wchar_t what[8]; };
        struct Steps {
            Step s[400]{}; int n = 0; const ULONGLONG t0 = GetTickCount64();
            explicit Steps(const wchar_t* name)
            {
                static wchar_t ev[6000]; if (!DevEnv(name, ev, 6000)) return;
                for (wchar_t *ctx = nullptr, *t = wcstok_s(ev, L",", &ctx); t && n < 400; t = wcstok_s(nullptr, L",", &ctx)) {
                    wchar_t* c = nullptr; Step& p = s[n++]; p.at = (int)wcstol(t, &c, 10);
                    if (*c == L's') { p.sec = true; ++c; }
                    if (*c == L':') wcsncpy_s(p.what, c + 1, _TRUNCATE);
                }
            }
            const Step* Due() { for (int i = 0; i < n; ++i) if (Step& p = s[i]; !p.done && (p.sec ? GetTickCount64() - t0 >= p.at * 1000ull : p.at == g_presents)) { p.done = true; return &p; } return nullptr; }
        };
        static Steps presses(L"RELINK_TEST_PRESS"), fgSeq(L"RELINK_TEST_FGSEQ");
        while (const Step* p = fgSeq.Due()) {
            const wchar_t c = p->what[0];
            if (c == L'@') g_set.upscaler = p->what[1] == L't' ? kUpGameTAA : p->what[1] == L'o' ? kUpOff : p->what[1] == L'd' ? kUpDLSS : p->what[1] == L'f' ? kUpFSR : kUpXeSS;
            else if (c >= L'0' && c <= L'9') g_set.frameGenFps = _wtoi(p->what); else g_set.frameGen = c == L'x' ? kFgXe : c == L'd' ? kFgDlss : c == L'f' ? kFgFsr : kFgOff;
            Log("test: frame generation %ls picked at present %d", p->what, g_presents); g_dirty = true; g_dirtyTick = 0;
        }
        // RELINK_TEST_SOAK=<presents>: every so many presents the next of 14 settings (upscaler, quality level, model, sharpening, FSR
        // version), round and round; test\soak.py watches memory, handles and threads meanwhile
        static int soak = -1; if (soak < 0) { wchar_t ev[8]; soak = DevEnv(L"RELINK_TEST_SOAK", ev, 8) ? _wtoi(ev) : 0; }
        if (soak && g_presents && g_presents % soak == 0) {
            struct Pick { int up, mode, preset, sharp, backend; };
            static const Pick picks[] = {
                { kUpDLSS, kDlssQuality, 0, 0, 0 }, { kUpDLSS, kDlssPerformance, 1, 50, 0 }, { kUpDLSS, kDlssDLAA, 6, 0, 0 }, { kUpDLSS, kDlssUltraPerf, 4, 30, 0 }, { kUpGameTAA, 0, 0, 0, 0 },
                { kUpFSR, kDlssQuality, 0, 0, kFsrBackendBuiltin }, { kUpFSR, kDlssPerformance, 0, 50, kFsrBackendBuiltin }, { kUpFSR, kDlssDLAA, 0, 0, kFsrBackendAmd }, { kUpFSR, kDlssPerformance, 0, 40, kFsrBackendAmd },
                { kUpOff, 0, 0, 0, 0 }, { kUpXeSS, kDlssQuality, 0, 0, 0 }, { kUpXeSS, kDlssPerformance, 0, 50, 0 }, { kUpDLSS, kDlssBalanced, 2, 0, 0 }, { kUpFSR, kDlssBalanced, 0, 0, kFsrBackendAuto } };
            const int k = g_presents / soak - 1; const Pick& p = picks[k % _countof(picks)];
            g_set.upscaler = p.up; g_set.dlssMode = g_set.fsrMode = g_set.xessMode = p.mode; g_set.preset = p.preset;
            g_set.dlssSharpPct = g_set.fsrSharpPct = g_set.xessSharpPct = p.sharp; g_set.fsrBackend = p.backend;
            Log("test: round %d, setting %d of %d at present %d", k / (int)_countof(picks) + 1, k % (int)_countof(picks) + 1, (int)_countof(picks), g_presents);
        }
        while (const Step* p = presses.Due()) {      // <at>:esc: Esc instead of the menu key
            const bool esc = !wcscmp(p->what, L"esc"); (esc ? g_testEsc : ins) = true;
            Log("test: %s pressed at present %d", esc ? "Esc" : "menu key", g_presents);
        }
        // RELINK_TEST_LANGSEQ=<present>:<code>[,...]: picks a language in the menu's list at those Present numbers;
        // RELINK_TEST_REPORT=<present>: saves a problem report then
        static wchar_t seq[256] = L""; static int reportAt = -1;
        if (reportAt < 0) { wchar_t ev[16]; reportAt = DevEnv(L"RELINK_TEST_REPORT", ev, 16) ? _wtoi(ev) : 0; if (!DevEnv(L"RELINK_TEST_LANGSEQ", seq, 256)) seq[0] = 0; }
        for (const wchar_t* p = seq; *p;) {
            const int at = _wtoi(p); const wchar_t* c = wcschr(p, L':'); if (!c) break;
            const size_t len = wcscspn(++c, L",");
            if (at == g_presents && len < 12) { char code[12]; for (size_t k = 0; k <= len; ++k) code[k] = k < len ? (char)c[k] : 0; Log("test: language '%s' picked at present %d", code, g_presents); strcpy_s(g_set.language, code); g_langReload = g_dirty = true; g_dirtyTick = 0; }
            p = c + len; if (*p) ++p;
        }
        if (reportAt && reportAt == g_presents) { static char shown[MAX_PATH * 2]; Log("test: problem report %s", SaveReport(shown, sizeof(shown)) ? "saved" : "NOT saved"); }
    }
#endif
    if (ins && !prevIns) SetMenuOpen(!g_menuOpen);
    prevIns = ins;
#ifdef RELINK_DEV
    { static int any = -1; wchar_t ev[4]; if (any < 0) any = DevEnv(L"RELINK_TEST_PAD", ev, 4) && ev[0] == L'1'; focused |= any != 0; } // the test's window need not be in front
#endif
    if (PadTick() && focused) SetMenuOpen(!g_menuOpen, true);

    HookStatus hs{}; Hook_GetStatus(&hs);
    if (!g_toastEnd && (hs.taaDraws || (hs.wrapped && g_presents > 30))) g_toastEnd = GetTickCount64() + 12000;
    bool toast = g_toastEnd && GetTickCount64() < g_toastEnd;

    const bool sliding = ImGui::IsAnyItemActive() || g_padSliding;
    if (!g_menuOpen || !sliding) g_applied = g_set; // sliders apply on release (avoids reallocating targets while dragging)
    FrameGen_Choose(g_applied.frameGen, g_applied.frameGenFps);
    if (const int on = FrameGen_Running(); on && on == g_set.frameGen && on != g_set.frameGenLast) { g_set.frameGenLast = on; g_dirty = true; g_dirtyTick = GetTickCount64(); } // it works here, so it gets ready with the game from now on
    if (g_dirty && !g_menuOpen) SaveSettings();
    else if (g_dirty && GetTickCount64() - g_dirtyTick > 1500 && !sliding) SaveSettings();

    const bool graph = g_applied.frameGraph != 0 && !g_menuOpen;
    if (!g_menuOpen && !toast && !graph && !g_snapshotAt) return; // nothing to draw: no ImGui work at all
    LARGE_INTEGER t0; QueryPerformanceCounter(&t0); // the overlay's own CPU time starts here (for the frame-graph cost line)
    if (!EnsureRtv()) return;

    if (g_baseScale > 0 && (g_themeApplied != Clamp(g_applied.menuTheme, 0, 3)
                            || g_scale != g_baseScale * Clamp(g_applied.menuTextPct, 75, 200) / 100.0f)) ApplyStyle(g_baseScale); // menu appearance changed
    ImGuiIO& io = ImGui::GetIO();
    io.MouseDrawCursor = g_menuOpen; // before the platform backend's NewFrame, which applies it
    // Menu closed (start-up note, frame graph): ImGui must not set the Windows cursor, or an arrow could appear over the game
    if (g_menuOpen) io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange; else io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    LanguageBeforeFrame();
    ImGui_ImplDX11_NewFrame();
    {
        InputHold hold;                              // no longer than this: later parts may send the window messages
        ImGui_ImplWin32_NewFrame();
        if (g_menuOpen) PadFeed(io);
        io.DisplaySize = ImVec2((float)g_bbW, (float)g_bbH); // lay out in backbuffer pixels
        ImGui::NewFrame();
    }
    float toastBottom = 0;
    if (g_menuOpen) DrawMenu(hs);
    else if (toast) {
        ImGui::SetNextWindowPos(ImVec2(24 * g_scale, 24 * g_scale));
        ImGui::SetNextWindowBgAlpha(0.6f);
        ImGui::Begin("##toast", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                                         ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
        ImGui::PushTextWrapPos(io.DisplaySize.x - 72 * g_scale); // wraps instead of running off a small screen
        ImGui::Text(TF("relink_hook loaded  -  press %s for upscaler settings"), MenuKeyText().c_str());
        if (g_padSeen && g_set.pad.On()) ImGui::Text(TF("With a controller: keep %s pressed and hold %s for half a second"), PadName(g_set.pad.hold), PadName(g_set.pad.press));
        if (hs.wrapped) ImGui::TextColored(ImVec4(1, 0.6f, 0.4f, 1), TF("%ls is active: DLSS / FSR are off (see the menu)"), hs.wrapper);
        else if (hs.under[0]) ImGui::TextColored(ImVec4(0.5f, 1, 0.5f, 1), TF("%ls detected: DLSS / FSR run underneath it"), hs.under);
        { const std::string note = MenuKeyNote(); if (!note.empty()) ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "%s", note.c_str()); }
        ImGui::PopTextWrapPos();
        toastBottom = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y;
        ImGui::End();
    }
    if (graph) {
        const int c = Clamp(g_applied.frameGraphCorner, 0, 3);
        const float m = 24 * g_scale;
        const ImVec2 pos(c & 1 ? io.DisplaySize.x - m : m, c & 2 ? io.DisplaySize.y - m : (toastBottom > 0 ? toastBottom + 8 * g_scale : m)); // top: below the start-up note while it shows
        ImGui::SetNextWindowPos(pos, ImGuiCond_Always, ImVec2(c & 1 ? 1.0f : 0.0f, c & 2 ? 1.0f : 0.0f));
        ImGui::SetNextWindowBgAlpha(0.55f);
        ImGui::Begin("##framegraph", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                                              ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
        static bool logged = false;
        if (!logged) { logged = true; Log("overlay: frame-time graph shown while playing (%s)", kCornerKeys[c]); }
        const FtStats st = DrawFrameGraph(300 * g_scale, 60 * g_scale, false);
        ImGui::Text(TF("%.0f fps   1%% low %.0f fps   longest %.0f ms"), st.avg > 0 ? 1000 / st.avg : 0, st.low1, st.longest);
        if (Overlay_FramesShown() > 1) ImGui::Text(TF("Smooth Motion: about %.0f fps shown"), st.avg > 0 ? 1000 / st.avg * Overlay_FramesShown() : 0);
        ImGui::End();
    }
    ImGui::Render();

    if (g_mt) g_mt->Enter();
    ID3D11RenderTargetView* oldRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {}; ID3D11DepthStencilView* oldDsv = nullptr;
    g_ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, &oldDsv);
    g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    g_ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, oldDsv);
    for (auto r : oldRtv) if (r) r->Release();
    if (oldDsv) oldDsv->Release();
    ReleaseRtv(); // hold no backbuffer reference between frames, so the game's ResizeBuffers never needs us

    LARGE_INTEGER t1; QueryPerformanceCounter(&t1);
    if (g_snapshotAt && g_presents >= g_snapshotAt) { Snapshot(); g_snapshotAt = 0; }
    if (g_mt) g_mt->Leave();
    if (graph) {
        // What the corner graph costs the thread that calls Present: from just before the backbuffer view is made to just
        // after it is released (ImGui frame, drawing, state save / restore, taking the context lock; its Leave() comes after t1). Frames that also draw the
        // start-up note are counted apart, so the graph-only figure is the graph alone. Up to 3 reports of 500 frames each.
        static double sum[2] = {}, mx[2] = {}; static int frames[2] = {}, reports[2] = {};
        const int k = toast ? 1 : 0;
        const double ms = (t1.QuadPart - t0.QuadPart) * 1000.0 / g_ftFreq.QuadPart;
        sum[k] += ms; if (ms > mx[k]) mx[k] = ms;
        if (++frames[k] == 500 && reports[k] < 3) {
            ++reports[k];
            Log("overlay: frame-time graph shown: overlay CPU time %.3f ms per frame on average, longest %.3f ms (%d frames, %s)",
                sum[k] / frames[k], mx[k], frames[k], k ? "graph and start-up note" : "graph only");
            sum[k] = mx[k] = 0; frames[k] = 0;
        }
    }
}

// ---------------------------------------------------------------- swapchain hooks
// The game's swapchain gets a private copy of its vtable with Present / Present1 replaced; the vtable that every
// swapchain of the class shares stays untouched. Other layers create and hook swapchains of their own (NVIDIA
// Smooth Motion makes a second swapchain inside the game's CreateSwapChainForHwnd, the Steam overlay hooks them):
// with the old class-wide patch their calls ran into our hooks, and our "original" led back into theirs, an endless
// ResizeBuffers loop that overflowed the stack a few seconds after launch (v20.1 with Smooth Motion on).
// There is no ResizeBuffers hook any more: the overlay holds the backbuffer's view only while it draws.
static const int kScSlots = 48;    // IDXGISwapChain4 has 41 methods
static const int kMaxNest = 4;     // re-entry depth on one thread at which a hook stops a call cycle
struct ScVt { void* orig[kScSlots]; void* vt[kScSlots]; };
static ScVt* g_scv[16];            // private vtables made so far (never freed: a stale object may still point at one)
static std::atomic<int> g_nScv{0};   // written under g_vtpLock
static thread_local int t_present = 0;
void Overlay_PassThroughThread() { t_present = 1; } // as if inside another Present: straight to the original
static thread_local int t_scCreate = 0;
void Overlay_OwnSwapChains(bool on) { t_scCreate += on ? 1 : -1; } // as if inside another creation: "another layer's own"

static void* ScOrig(void* obj, int slot)
{
    void** vt = *(void***)obj;
    int n = g_nScv.load();
    for (int i = n - 1; i >= 0; --i) if (g_scv[i]->vt == vt) return g_scv[i]->orig[slot];
    // A layer that came after us swapped the object's vtable again (and called us from its copy): our newest copy's
    // originals are the right ones.
    return n ? g_scv[n - 1]->orig[slot] : nullptr;
}

static HRESULT CycleStop(const char* what)
{
    static volatile LONG logged = 0;
    if (!InterlockedExchange(&logged, 1))
        Log("overlay: hook cycle in %s (another layer keeps calling back into this mod), call dropped to avoid a crash", what);
    return S_OK;
}

// Automatic resolution's frame timing, on the game's immediate context (end: before Present, start: after it).
static void AutoResFrame(bool end)
{
    ID3D11Device* d = Hook_RealDevice();
    if (!d || Hook_D3DWrapped()) return;
    ID3D11DeviceContext* c = nullptr; d->GetImmediateContext(&c);
    if (!c) return;
    if (end) AutoRes_OnFrameEnd(c); else AutoRes_OnFrameStart(c);
#ifdef RELINK_DEV
    if (end) Hook_ProfFrame(c);
#endif
    c->Release();
}

// Frame generation underneath ReShade, see overlay.h: the real swapchain under ReShade's gets a private vtable too. ReShade calls it
// when its effects are done.
struct UnderVt { void** from; void* orig[kScSlots]; void* vt[kScSlots]; };
static UnderVt* g_under[8]; static std::atomic<int> g_nUnder{ 0 };
static thread_local int t_under = 0;
static bool UnderOurs(void* obj) { for (int i = g_nUnder - 1; i >= 0; --i) if (g_under[i]->vt == *(void***)obj) return true; return false; }
// Not one of ours: a layer swapped the vtable after us, the newest copy is right. Called again from within: such a layer sits between two
// copies of ours, so one copy further back each time. Past the oldest: what that one had, a few times.
static void* UnderOrig(void* obj, int slot)
{
    void** vt = *(void***)obj; const int n = g_nUnder; int at = n - 1;
    for (int i = n - 1; i >= 0; --i) if (g_under[i]->vt == vt) { at = i; break; }
    if (at < 0 || t_under >= kMaxNest) return nullptr;
    at -= t_under; return g_under[at > 0 ? at : 0]->orig[slot];
}
// The real swapchains of the game's device, as ReShade told us. No references: ReShade says when it lets go of one, also before it
// resizes it. The one that counts has the window of the game's own swapchain.
struct UnderSc { IDXGISwapChain* real; HWND w; int space; bool here, hooked; };
static UnderSc g_reals[4] = {}; static UnderSc* g_game = nullptr;
static UnderSc* UnderFind(IDXGISwapChain* real) { for (UnderSc& s : g_reals) if (s.real == real) return &s; return nullptr; }
bool Overlay_UnderHdr10() { return g_game && g_game->space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020; }
static bool UnderOn() { return g_game && g_game->hooked; }
bool Overlay_UnderReady() { return UnderOn(); }
template <class F> static HRESULT UnderShow(IDXGISwapChain* sc, UINT sync, UINT flags, F orig)
{
    const bool first = t_under == 0; HRESULT r = S_OK;
    ++t_under;
    if (!first || (flags & DXGI_PRESENT_TEST) || !g_game || g_game->real != sc) r = orig();
    else if (!FrameGen_Present(sc, sync, flags, &r)) { r = orig(); FrameGen_Presented(); }
    --t_under; return r;
}
static HRESULT STDMETHODCALLTYPE U_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    const auto o = (HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT))UnderOrig(sc, 8);
    return o ? UnderShow(sc, sync, flags, [&] { return o(sc, sync, flags); }) : CycleStop("Present");
}
static HRESULT STDMETHODCALLTYPE U_Present1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp)
{
    const auto o = (HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*))UnderOrig(sc, 22);
    return o ? UnderShow(sc, sync, flags, [&] { return o(sc, sync, flags, pp); }) : CycleStop("Present1");
}
static HRESULT STDMETHODCALLTYPE U_SetColorSpace1(IDXGISwapChain3* sc, DXGI_COLOR_SPACE_TYPE c)
{
    const auto o = (HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE))UnderOrig(sc, 38);
    ++t_under; const HRESULT r = o ? o(sc, c) : E_FAIL; --t_under; static int logs = 0;
    if (UnderSc* s = SUCCEEDED(r) ? UnderFind(sc) : nullptr) s->space = (int)c;
    if (logs++ < 10) Log("frame generation: the real swapchain's colour space is set to %d -> 0x%08X", (int)c, (unsigned)r);
    return r;
}
static void UnderHook(UnderSc& s)
{
    IDXGISwapChain* const real = s.real; if (s.hooked) return;
    DXGI_SWAP_CHAIN_DESC sd{}; real->GetDesc(&sd);
    void** vt = *(void***)real;
    for (int i = 0; i < g_nUnder; ++i) if (g_under[i]->from == vt) { InterlockedExchangePointer((void**)real, g_under[i]->vt); s.hooked = true; Log("frame generation: hooked the real swapchain %p under ReShade's again", real); return; }
    if (g_nUnder >= 8) return;
    MEMORY_BASIC_INFORMATION mbi; if (!VirtualQuery(vt, &mbi, sizeof mbi)) return;
    UnderVt* u = new UnderVt{}; u->from = vt;
    const size_t have = ((uint8_t*)mbi.BaseAddress + mbi.RegionSize - (uint8_t*)vt) / sizeof(void*), n = have < kScSlots ? have : kScSlots;
    if (n <= 38) { delete u; return; }
    for (size_t i = 0; i < n; ++i) u->orig[i] = u->vt[i] = vt[i];
    u->vt[8] = (void*)&U_Present; u->vt[22] = (void*)&U_Present1; u->vt[38] = (void*)&U_SetColorSpace1;
    g_under[g_nUnder] = u; ++g_nUnder;
    InterlockedExchangePointer((void**)real, u->vt); s.hooked = true;
    Log("frame generation: hooked the real swapchain %p under ReShade's, %ux%u fmt %d", real, sd.BufferDesc.Width, sd.BufferDesc.Height, (int)sd.BufferDesc.Format);
}
// ReShade made a swapchain on the game's device (or resized it, gone comes first then), or lets go of it.
void Overlay_UnderSwapChain(IDXGISwapChain* real, bool gone)
{
    UnderSc* s = UnderFind(real);
    if (gone) { if (s) s->here = false; if (s == g_game) g_game = nullptr; return; }
    DXGI_SWAP_CHAIN_DESC sd{}; const bool ours = UnderOurs(real);
    if (FAILED(real->GetDesc(&sd)) || ((sd.BufferDesc.Width < 640 || sd.BufferDesc.Height < 360) && !ours)) return; // a tool's tiny window
    if (!s) for (UnderSc& x : g_reals) if (!x.here) { s = &x; break; }
    if (!s) return;
    if (!ours || s->real != real) s->space = -1;     // a new one: normal colours until somebody sets others
    s->real = real; s->w = sd.OutputWindow; s->hooked = ours; s->here = true; g_game = nullptr;
    static int logs = 0; if (ours && logs++ < 10) Log("frame generation: the real swapchain is %ux%u fmt %d now", sd.BufferDesc.Width, sd.BufferDesc.Height, (int)sd.BufferDesc.Format);
    if (HdrMod_On()) UnderHook(*s);                  // else once frame generation needs it
}
// Just before the game's Present goes on to ReShade. The real swapchain is hooked here with the first frame that needs it, so that
// this same frame already takes the way underneath.
static void UnderEarly(IDXGISwapChain* sc, UINT flags)
{
    if (t_present != 1 || (flags & DXGI_PRESENT_TEST) || (g_sc && sc != g_sc) || !Hook_FgUnder()) return;
    if (!g_game) {
        DXGI_SWAP_CHAIN_DESC sd{}; if (FAILED(sc->GetDesc(&sd))) return;
        for (UnderSc& s : g_reals) if (s.here && s.w == sd.OutputWindow) g_game = &s;
    }
    if (g_game && FrameGen_MayRun()) UnderHook(*g_game);
    if (UnderOn()) FrameGen_BeforeEffects(sc);
}

// Frame generation shows the frame itself while it runs; the game's own Present is left out then.
static bool FgShows(IDXGISwapChain* sc, UINT sync, UINT flags, HRESULT* r)
{
    return t_present == 1 && !UnderOn() && !(flags & DXGI_PRESENT_TEST) && (!g_sc || sc == g_sc) && FrameGen_Present(sc, sync, flags, r);
}

static HRESULT STDMETHODCALLTYPE H_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    auto orig = (HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT))ScOrig(sc, 8);
    if (!orig || t_present >= kMaxNest) return CycleStop("Present");
    if (t_present == 0 && !(flags & DXGI_PRESENT_TEST)) {
        const bool ours = !g_sc || sc == g_sc;
        if (ours) { StepTrace_WaitHooks(sc); StepTrace_Event("Present >"); }
        if (ours) FgOnPresent();
        if (ours && g_fgFirst) { StepTrace_Frame(); AutoResFrame(true); }
        Hook_OnPresent(); Hook_ProfMenu(true); RenderOverlay(sc); Hook_ProfMenu(false);
        if (ours && g_fgFirst) Latency_OnPresentStart();
    } // nested: pass through only
    HRESULT r; { STEP_TIME(kStPresent); ++t_present; UnderEarly(sc, flags); if (!FgShows(sc, sync, flags, &r)) { r = orig(sc, sync, flags); if (t_present == 1 && !UnderOn() && (!g_sc || sc == g_sc)) FrameGen_Presented(); } --t_present; }
    // start of the game's next frame: only for the swapchain the menu draws on (another layer's own swapchain, or an
    // old one still presenting, must not be paced too) and only when the Present went through (a retried one is not a new frame)
    if (t_present == 0 && !(flags & DXGI_PRESENT_TEST) && SUCCEEDED(r) && (!g_sc || sc == g_sc) && g_fgLast) { StepTrace_Event("shown, mod waits >"); Latency_OnPresentDone(); FrameGen_OnFrameStart(); AutoResFrame(false); StepTrace_Event("Present <"); }
    if (t_present == 0 && g_fgLayer && !(flags & DXGI_PRESENT_TEST) && (!g_sc || sc == g_sc)) QueryPerformanceCounter(&g_fgDone);
    return r;
}
static HRESULT STDMETHODCALLTYPE H_Present1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* pp)
{
    auto orig = (HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*))ScOrig(sc, 22);
    if (!orig || t_present >= kMaxNest) return CycleStop("Present1");
    if (t_present == 0 && !(flags & DXGI_PRESENT_TEST)) {
        const bool ours = !g_sc || sc == g_sc;
        if (ours) { StepTrace_WaitHooks(sc); StepTrace_Event("Present >"); }
        if (ours) FgOnPresent();
        if (ours && g_fgFirst) { StepTrace_Frame(); AutoResFrame(true); }
        Hook_OnPresent(); Hook_ProfMenu(true); RenderOverlay(sc); Hook_ProfMenu(false);
        if (ours && g_fgFirst) Latency_OnPresentStart();
    }
    HRESULT r; { STEP_TIME(kStPresent); ++t_present; UnderEarly(sc, flags); if (!FgShows(sc, sync, flags, &r)) { r = orig(sc, sync, flags, pp); if (t_present == 1 && !UnderOn() && (!g_sc || sc == g_sc)) FrameGen_Presented(); } --t_present; }
    if (t_present == 0 && !(flags & DXGI_PRESENT_TEST) && SUCCEEDED(r) && (!g_sc || sc == g_sc) && g_fgLast) { StepTrace_Event("shown, mod waits >"); Latency_OnPresentDone(); FrameGen_OnFrameStart(); AutoResFrame(false); StepTrace_Event("Present <"); }
    if (t_present == 0 && g_fgLayer && !(flags & DXGI_PRESENT_TEST) && (!g_sc || sc == g_sc)) QueryPerformanceCounter(&g_fgDone);
    return r;
}

// "dxgi.dll+0x84C0" (module base name only), plus a note if the code there starts with a jump (hooked by someone).
static void DescribeCode(const void* p, char* out, size_t n)
{
    HMODULE m = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)p, &m) && m) {
        char full[MAX_PATH] = "?"; GetModuleFileNameA(m, full, MAX_PATH);
        const char* b = strrchr(full, '\\');
        snprintf(out, n, "%s+0x%llX", b ? b + 1 : full, (unsigned long long)((const uint8_t*)p - (const uint8_t*)m));
    } else snprintf(out, n, "%p (no module)", p);
    MEMORY_BASIC_INFORMATION mbi;
    if (p && VirtualQuery(p, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
        const uint8_t* c = (const uint8_t*)p;
        if (c[0] == 0xE9 || c[0] == 0xEB || (c[0] == 0xFF && c[1] == 0x25) || (c[0] == 0x48 && c[1] == 0xB8 && c[10] == 0xFF))
            strncat_s(out, n, " (starts with a jump)", _TRUNCATE);
    }
}

// Gives one interface pointer of the swapchain its own vtable copy. False if it could not.
static bool CloneScVt(void* obj, bool present1)
{
    void** vt = *(void***)obj;
    for (int i = 0; i < g_nScv.load(); ++i) if (g_scv[i]->vt == vt) return true; // already ours
    if (g_nScv.load() >= (int)(sizeof g_scv / sizeof g_scv[0])) { Log("overlay: too many swapchains, not hooking another"); return false; }
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(vt, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    size_t avail = (size_t)((uint8_t*)mbi.BaseAddress + mbi.RegionSize - (uint8_t*)vt) / sizeof(void*);
    int n = avail < (size_t)kScSlots ? (int)avail : kScSlots;
    if (n <= 22) { Log("overlay: swapchain vtable too short (%d slots readable)", n); return false; }
    ScVt* s = new ScVt{};
    for (int i = 0; i < n; ++i) s->orig[i] = s->vt[i] = vt[i];
    if (s->orig[8] == (void*)&H_Present || s->orig[22] == (void*)&H_Present1) { delete s; return true; } // already chained to us
    s->vt[8] = (void*)&H_Present;
    if (present1) s->vt[22] = (void*)&H_Present1;
    g_scv[g_nScv.load()] = s;
    g_nScv.fetch_add(1);
    InterlockedExchangePointer((void**)obj, s->vt);
    char a[160], b[160], c[160];
    DescribeCode(vt, a, sizeof a); DescribeCode(s->orig[8], b, sizeof b); DescribeCode(s->orig[22], c, sizeof c);
    Log("overlay: swapchain interface %p now uses its own vtable copy (class vtable %s; Present -> %s; Present1 -> %s)", obj, a, b, c);
    return true;
}

static void HookSwapChain(IUnknown* sc, const char* how, const void* caller)
{
    char who[160]; DescribeCode(caller, who, sizeof who);
    Log("overlay: swapchain %p created via %s, called from %s", sc, how, who);
    if (!_strnicmp(who, "NvPresent64.dll", 15)) g_fgLayer = true;
    { wchar_t ev[4]; if (DevEnv(L"RELINK_TEST_FRAMEGEN", ev, 4) && ev[0] == L'1') g_fgLayer = true; } // fake game, FAKE_FRAMEGEN=1
    IDXGISwapChain1* s1 = nullptr;
    sc->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&s1);
    EnterCriticalSection(&g_vtpLock);
    bool ok = CloneScVt(sc, s1 == (void*)sc);
    if (s1 && s1 != (void*)sc) ok = CloneScVt(s1, true) && ok; // separate interface pointer with its own vtable
    LeaveCriticalSection(&g_vtpLock);
    if (s1) s1->Release();
    if (!ok) Log("overlay: could not hook swapchain %p (no menu on it)", sc);
}

static void OnSwapChainCreated(IUnknown* sc, const char* how, const void* caller, int depth)
{
    if (depth == 0) { HookSwapChain(sc, how, caller); return; }
    char who[160]; DescribeCode(caller, who, sizeof who);
    Log("overlay: swapchain %p created via %s by %s inside another swapchain creation (another layer's own), left alone", sc, how, who);
}

static HRESULT STDMETHODCALLTYPE H_CreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out)
{
    const void* caller = _ReturnAddress();
    auto orig = (HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**))Orig(f, 10);
    if (!orig || t_scCreate >= kMaxNest) { CycleStop("CreateSwapChain"); return DXGI_ERROR_INVALID_CALL; }
    ++t_scCreate; HRESULT r = orig(f, dev, d, out); int depth = --t_scCreate;
    if (SUCCEEDED(r) && out && *out) OnSwapChainCreated(*out, "CreateSwapChain", caller, depth);
    return r;
}
static HRESULT STDMETHODCALLTYPE H_CreateSwapChainForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d,
                                                          const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fd, IDXGIOutput* o, IDXGISwapChain1** out)
{
    const void* caller = _ReturnAddress();
    auto orig = (HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
                                             IDXGIOutput*, IDXGISwapChain1**))Orig(f, 15);
    if (!orig || t_scCreate >= kMaxNest) { CycleStop("CreateSwapChainForHwnd"); return DXGI_ERROR_INVALID_CALL; }
    ++t_scCreate;
    if (t_scCreate == 1 && FrameGen_CreateSwapChain(orig, f, dev, w, d, fd, o, out)) {
        --t_scCreate;
        OnSwapChainCreated(*out, "CreateSwapChainForHwnd (frame generation)", caller, 0);
        return S_OK;
    }
    HRESULT r = orig(f, dev, w, d, fd, o, out); int depth = --t_scCreate;
    if (d) Log("overlay: CreateSwapChainForHwnd %ux%u fmt %d buffers %u swap effect %d flags 0x%X -> 0x%08X",
               d->Width, d->Height, (int)d->Format, d->BufferCount, (int)d->SwapEffect, d->Flags, r);
    if (SUCCEEDED(r) && out && *out) OnSwapChainCreated(*out, "CreateSwapChainForHwnd", caller, depth);
    return r;
}

static void HookFactory(IUnknown* any, const char* how)
{
    if (!g_vtpInit) { InitializeCriticalSection(&g_vtpLock); g_vtpInit = true; }
    IDXGIFactory* f1 = nullptr;
    if (SUCCEEDED(any->QueryInterface(__uuidof(IDXGIFactory), (void**)&f1))) { PatchVt(f1, 10, (void*)&H_CreateSwapChain, "IDXGIFactory::CreateSwapChain"); f1->Release(); }
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(any->QueryInterface(__uuidof(IDXGIFactory2), (void**)&f2))) {
        PatchVt(f2, 15, (void*)&H_CreateSwapChainForHwnd, "IDXGIFactory2::CreateSwapChainForHwnd");
        PatchVt(f2, 10, (void*)&H_CreateSwapChain, "IDXGIFactory::CreateSwapChain (via Factory2)");
        f2->Release();
    }
    static bool logged = false;
    if (!logged) { logged = true; Log("overlay: DXGI factory class hooked (found via %s)", how); }
}

static HRESULT WINAPI H_CreateDXGIFactory2(UINT flags, REFIID riid, void** out)
{
    HRESULT r = ((HRESULT(WINAPI*)(UINT, REFIID, void**))g_iat[kIatFactory].orig)(flags, riid, out);
    if (SUCCEEDED(r) && out && *out) HookFactory((IUnknown*)*out, "CreateDXGIFactory2");
    return r;
}

void Overlay_OnDevice(ID3D11Device* dev)
{
    IDXGIDevice* xd = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd))) return;
    IDXGIAdapter* a = nullptr;
    if (SUCCEEDED(xd->GetAdapter(&a))) {
        IDXGIFactory* f = nullptr;
        if (SUCCEEDED(a->GetParent(__uuidof(IDXGIFactory), (void**)&f))) { HookFactory(f, "the D3D11 device"); f->Release(); }
        a->Release();
    }
    xd->Release();
}

// Opening and using the menu with a controller ([menu] controller): hold one button, then a second one for half a second. Logic only, no
// Windows calls: driven by overlay.cpp and by test\pad_test.cpp.
//
// The mod asks no controller itself as long as the game does: it looks at what the game reads (XInputGetState, whose pointer it
// already redirects for the menu), and the game gets a copy without the presses that are meant for the menu. Nobody without a
// controller pays anything.
//
// It must never get in the way of playing. Relink's own buttons, from its tutorials and options (Xbox names): RB held with A, B, X or Y
// skills, with the direction pad summons; both sticks pressed Skybound Art; View held the shortcut wheel; the right stick held the map;
// LB guard and LT lock on, or the other way round; RT dodge, or skills in place of RB, which also checks things in town. Menu opens the
// main menu and has no use together with another button or held. So: LB + Menu by default, the first button has to be down
// before the second one, and a short press of the second one still reaches the game.
#pragma once
#include <windows.h>
#include <xinput.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>

// The buttons that are down, the two triggers as bits 16 and 17 (down as Microsoft counts it).
constexpr uint32_t kPadLT = 1u << 16, kPadRT = 1u << 17;
inline uint32_t PadDown(const XINPUT_GAMEPAD& g)
{
    return g.wButtons | (g.bLeftTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD ? kPadLT : 0) | (g.bRightTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD ? kPadRT : 0);
}
inline void PadHide(XINPUT_GAMEPAD& g, uint32_t bits)
{
    g.wButtons &= (WORD)~bits;
    if (bits & kPadLT) g.bLeftTrigger = 0;
    if (bits & kPadRT) g.bRightTrigger = 0;
}

struct PadButton { const char *key, *label; uint32_t bit; }; // key: in relink_hook.ini, label: in the menu
static const PadButton kPadButtons[] = {
    { "lb", "LB", XINPUT_GAMEPAD_LEFT_SHOULDER }, { "rb", "RB", XINPUT_GAMEPAD_RIGHT_SHOULDER }, { "lt", "LT", kPadLT }, { "rt", "RT", kPadRT },
    { "l3", "L3", XINPUT_GAMEPAD_LEFT_THUMB }, { "r3", "R3", XINPUT_GAMEPAD_RIGHT_THUMB }, { "view", "View", XINPUT_GAMEPAD_BACK }, { "menu", "Menu", XINPUT_GAMEPAD_START },
    { "a", "A", XINPUT_GAMEPAD_A }, { "b", "B", XINPUT_GAMEPAD_B }, { "x", "X", XINPUT_GAMEPAD_X }, { "y", "Y", XINPUT_GAMEPAD_Y },
    { "up", "D-pad up", XINPUT_GAMEPAD_DPAD_UP }, { "down", "D-pad down", XINPUT_GAMEPAD_DPAD_DOWN },
    { "left", "D-pad left", XINPUT_GAMEPAD_DPAD_LEFT }, { "right", "D-pad right", XINPUT_GAMEPAD_DPAD_RIGHT } };
constexpr int kPadButtonCount = (int)(sizeof(kPadButtons) / sizeof(kPadButtons[0])), kPadViewButton = 6, kPadMenuButton = 7;

// The two buttons, as places in kPadButtons. hold < 0: off.
struct PadKeys {
    int hold = 0, press = kPadMenuButton;
    bool On() const { return hold >= 0; }
    uint32_t Hold() const { return On() ? kPadButtons[hold].bit : 0; }
    uint32_t Press() const { return On() ? kPadButtons[press].bit : 0; }
    // Relink uses nothing together with Menu. Everything else may come up while playing.
    bool Clash() const { return On() && press != kPadMenuButton; }
    void Set(bool first, int button) // a choice in the menu; the other one's button: they change places
    {
        int &to = first ? hold : press, &other = first ? press : hold;
        if (button == other) other = to >= 0 ? to : button == kPadMenuButton ? 0 : kPadMenuButton;
        to = button;
    }
};
// "lb+menu", " LB + Menu ", "off". false: not two different buttons, k stays as it was.
inline bool PadParse(const char* v, PadKeys& k)
{
    char name[2][8] = {}; int n = 0, at = 0;
    for (; *v; ++v) {
        if (*v == ' ' || *v == '\t') continue;
        if (*v == '+') { if (++n > 1) return false; at = 0; continue; }
        if (at >= 7) return false;
        name[n][at++] = *v;
    }
    if (!n && !_stricmp(name[0], "off")) { k.hold = -1; return true; }
    int b[2] = { -1, -1 };
    for (int i = 0; i < 2; ++i) for (int j = 0; j < kPadButtonCount; ++j) if (!_stricmp(name[i], kPadButtons[j].key)) b[i] = j;
    if (b[0] < 0 || b[1] < 0 || b[0] == b[1]) return false;
    k.hold = b[0]; k.press = b[1]; return true;
}

// One controller. OnRead() gets every state that is read; Filter() then makes it what the game may see. t: milliseconds, never 0.
constexpr uint64_t kPadHoldMs = 500, kPadTapMs = 100;
struct Pad {
    XINPUT_GAMEPAD now{};      // as read
    uint32_t down = 0;         // its buttons
    uint32_t hidden = 0;       // pressed for the menu: hidden from the game until let go of
    uint64_t since = 0;        // both are down, the second one since then: too short so far, the game does not know of it yet
    uint64_t tapEnd = 0;       // it was a short press: the game gets it after all, until then
    int tapReads = 0;          // and for so many reads at least
    uint32_t lastHide = 0, lastTap = 0;
    DWORD shift = 0;           // added to the packet number, which the game may use to skip a state it already has

    bool OnRead(const XINPUT_GAMEPAD& g, const PadKeys& k, uint64_t t) // true: both have been held long enough just now
    {
        const uint32_t before = down, hold = k.Hold(), press = k.Press();
        now = g; down = PadDown(g); hidden &= down;
        if (!since) { if ((down & ~before & press) && (down & hold)) since = t; return false; }
        if (!(down & press)) { since = 0; tapEnd = t + kPadTapMs; tapReads = 2; } // let go of early
        else if (!(down & hold)) since = 0;                                       // the first one let go of: the game's from now on
        else if (t - since >= kPadHoldMs) { since = 0; hidden |= press; return true; }
        return false;
    }
    void Filter(XINPUT_STATE& s, const PadKeys& k, uint64_t t, bool menu) // menu: it is open, or was a moment ago
    {
        if (menu) { hidden = down; tapEnd = 0; }        // what is still down when the menu closes was meant for it
        const uint32_t press = k.Press(), hide = menu ? ~0u : hidden | (since ? press : 0);
        uint32_t tap = 0;
        if (tapEnd) { if (t < tapEnd || (tapReads > 0 && t < tapEnd + 400)) { tap = press; --tapReads; } else tapEnd = 0; } // no old one after a pause
        if (hide != lastHide || tap != lastTap) { lastHide = hide; lastTap = tap; ++shift; }
        s.dwPacketNumber += shift;
        if (menu) { s.Gamepad = {}; return; }
        PadHide(s.Gamepad, hide);
        s.Gamepad.wButtons |= (WORD)tap;
        if (tap & kPadLT) s.Gamepad.bLeftTrigger = 255;
        if (tap & kPadRT) s.Gamepad.bRightTrigger = 255;
    }
};

// Several controllers move the menu as one: every button of any, the stick that is pushed further.
inline void PadMerge(XINPUT_GAMEPAD& to, const XINPUT_GAMEPAD& g)
{
    const auto far1 = [](SHORT& a, SHORT b) { if (abs((int)b) > abs((int)a)) a = b; };
    to.wButtons |= g.wButtons;
    if (g.bLeftTrigger > to.bLeftTrigger) to.bLeftTrigger = g.bLeftTrigger;
    if (g.bRightTrigger > to.bRightTrigger) to.bRightTrigger = g.bRightTrigger;
    far1(to.sThumbLX, g.sThumbLX); far1(to.sThumbLY, g.sThumbLY); far1(to.sThumbRX, g.sThumbRX); far1(to.sThumbRY, g.sThumbRY);
}

// The left stick as a direction pad: the further axis, from half way on, and until it is back at a third (no flicker in between).
inline WORD PadStick(const XINPUT_GAMEPAD& g, WORD before)
{
    const int x = g.sThumbLX, y = g.sThumbLY, ax = abs(x), ay = abs(y), need = before ? 32767 / 3 : 32767 / 2;
    if (ax < need && ay < need) return 0;
    const bool wasX = (before & (XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT)) != 0;
    const bool useX = !before ? ax > ay : wasX ? ax * 3 > ay * 2 : ax * 2 > ay * 3; // stays on its axis near the diagonal
    return useX ? (x < 0 ? XINPUT_GAMEPAD_DPAD_LEFT : XINPUT_GAMEPAD_DPAD_RIGHT) : (y < 0 ? XINPUT_GAMEPAD_DPAD_DOWN : XINPUT_GAMEPAD_DPAD_UP);
}

// The controller rules of src/pad.h, no game, window or controller needed.
// Build: cl /nologo /std:c++17 /EHsc /I..\src pad_test.cpp    Run: pad_test.exe  (exit 1 if a check fails)
#include "pad.h"
#include <cstdio>
#include <initializer_list>

static int g_fails = 0;
static void Check(bool ok, const char* what) { printf("  %s: %s\n", ok ? "PASS" : "FAIL", what); g_fails += !ok; }
constexpr WORD A = 0x1000, B = 0x2000, X = 0x4000, LB = 0x100, RB = 0x200, VIEW = 0x20, MENU = 0x10, L3 = 0x40, R3 = 0x80, UP = 1, DOWN = 2, LEFT = 4, RIGHT = 8;

static PadKeys Keys(const char* s) { PadKeys k; if (!PadParse(s, k)) { printf("  FAIL: '%s' not understood\n", s); ++g_fails; } return k; }

struct Game { // reads one controller as the game does, through the mod, every 10 ms. The menu opens and closes with the next picture, after the read.
    Pad p; PadKeys k; uint64_t t = 1000; bool menu = false, turn = false; int toggles = 0; DWORD packet = 100, lastPacket = 0; XINPUT_GAMEPAD last{}, raw{}; bool numbersOk = true, first = true;
    explicit Game(const char* keys) : k(Keys(keys)) {}
    XINPUT_GAMEPAD Read(WORD buttons, BYTE lt = 0, BYTE rt = 0, SHORT lx = 0, int ms = 10)
    {
        t += ms;
        if (turn) { menu = !menu; turn = false; }
        XINPUT_STATE s{}; s.Gamepad.wButtons = buttons; s.Gamepad.bLeftTrigger = lt; s.Gamepad.bRightTrigger = rt; s.Gamepad.sThumbLX = lx;
        if (memcmp(&raw, &s.Gamepad, sizeof(raw))) { raw = s.Gamepad; ++packet; }
        s.dwPacketNumber = packet;
        if (p.OnRead(s.Gamepad, k, t)) { turn = true; ++toggles; }
        p.Filter(s, k, t, menu);
        if (!first && memcmp(&last, &s.Gamepad, sizeof(last)) && s.dwPacketNumber == lastPacket) numbersOk = false;
        first = false; last = s.Gamepad; lastPacket = s.dwPacketNumber;
        return s.Gamepad;
    }
    // The same state for so many milliseconds: the buttons the game sees all the time, 0xFFFF if they change.
    WORD For(int ms, WORD buttons) { const WORD w = Read(buttons).wButtons; bool same = true; for (int i = 10; i < ms; i += 10) same &= Read(buttons).wButtons == w; return same ? w : (WORD)0xFFFF; }
    // How long the game sees one of these buttons while nothing is held (at most a second), in milliseconds.
    int Ghost(WORD buttons) { int ms = 0; for (int i = 0; i < 100; ++i) if (Read(0).wButtons & buttons) ms += 10; return ms; }
};

int main()
{
    printf("1. Opening and closing with LB + Menu\n");
    {   Game g("lb+menu"); PadKeys d; Check(d.hold == g.k.hold && d.press == g.k.press, "they are the default");
        Check(g.For(200, LB) == LB, "LB alone is the game's");
        Check(g.For(500, LB | MENU) == LB && !g.turn && !g.menu, "Menu added: not yet the menu, and the game does not see it");
        g.Read(LB | MENU); Check(g.turn && g.last.wButtons == LB, "after half a second it opens, the game has seen nothing of it");
        Check(g.For(3000, LB | MENU) == 0 && g.menu && g.toggles == 1, "then the game sees nothing at all, and holding both on does no more");
        g.Read(LB); g.Read(0);
        Check(g.Read(A | B, 255, 255, 30000).wButtons == 0 && g.last.bLeftTrigger == 0 && g.last.bRightTrigger == 0 && g.last.sThumbLX == 0, "nothing reaches the game while the menu is open");
        g.Read(0); g.For(100, LB); Check(g.For(500, LB | MENU) == 0 && g.menu, "the same buttons close it");
        Check(g.For(300, LB | MENU) == 0 && !g.menu, "the game sees neither, also when it is closed");
        Check(g.For(100, LB) == 0, "LB stays hidden until let go of");
        Check(g.Ghost(0xFFFF) == 0 && g.For(100, MENU) == MENU && !g.turn, "Menu alone is the game's again");
        g.Read(0); Check(g.Read(LB).wButtons == LB, "and so is LB"); Check(g.toggles == 2 && g.numbersOk, "every change has a new packet number");
    }
    printf("2. A short press is the game's\n");
    {   Game g("lb+menu"); g.For(100, LB); Check(g.For(150, LB | MENU) == LB, "Menu tapped while LB is held");
        int seen = 0, after = 0; for (int i = 0; i < 40; ++i) { const WORD w = g.Read(LB).wButtons; if (w == (LB | MENU)) (i < 12 ? seen : after) += 10; else if (w != LB) after += 1000; }
        Check(seen >= 90 && seen <= 110 && !after && !g.toggles, "the game gets it after that, for a tenth of a second"); Check(g.numbersOk, "with a new packet number");
        g.For(100, LB | MENU); int slow = 0; for (int i = 0; i < 6; ++i) if (g.Read(LB, 0, 0, 0, 150).wButtons & MENU) ++slow; Check(slow == 2, "a slow game, 150 ms for a picture: it still gets it, for two of them");
        g.For(100, LB | MENU); Check(g.For(150, MENU) == MENU && !g.toggles, "LB let go of first: Menu is the game's as long as it is held"); Check(g.For(900, LB | MENU) == (LB | MENU) && !g.toggles, "also with LB pressed again");
        g.For(100, 0); g.For(50, LB); g.For(100, LB | MENU); g.Read(LB | A); Check(g.last.wButtons == (LB | A | MENU), "what else is pressed goes on as always");
        g.For(200, 0); g.menu = true; g.For(50, LB); g.For(100, LB | MENU); g.Read(LB); g.menu = false; Check(g.Read(LB).wButtons == 0 && g.Ghost(0xFFFF) == 0, "tapped in the menu: nothing comes after it is closed");
        g.For(50, LB); g.For(100, LB | MENU); g.t += 5000; Check(g.p.OnRead({}, g.k, g.t) == false && g.Read(0, 0, 0, 0, 3000).wButtons == 0, "nor after the game has not read for a while"); Check(g.numbersOk, "every change has a new packet number");
    }
    printf("3. Only the first button first\n");
    {   Game g("lb+menu"); Check(g.For(300, MENU) == MENU && g.For(2000, MENU | LB) == (MENU | LB) && !g.toggles, "Menu first, LB later: the game's, both of them, and no menu");
        g.For(50, 0); Check(g.For(510, LB | MENU) == LB && g.toggles == 1, "both at once: the menu"); }
    printf("4. What closed the menu stays hidden until let go of\n");
    {   Game g("lb+menu"); g.menu = true; g.Read(B, 200); g.menu = false;
        Check(g.Read(B | A, 200).wButtons == A && g.last.bLeftTrigger == 0, "B and LT are held on: hidden; A is new: the game's");
        Check(g.Read(A, 0).wButtons == A, "both let go of");
        Check(g.Read(B | A, 200).wButtons == (A | B) && g.last.bLeftTrigger == 200, "pressed again: the game's");
        Check(g.numbersOk, "every change has a new packet number");
    }
    printf("5. Relink's own combinations, held for three seconds\n");
    {   Game g("lb+menu"); bool ok = true; const WORD own[] = { RB | A, RB | B, RB | X, RB | 0x8000, RB | UP, RB | DOWN, RB | LEFT, RB | RIGHT, L3 | R3, VIEW, R3, LB | VIEW, LB | RB, LB | A, LB | X, LB | B, MENU, LB };
        for (WORD w : own) { ok &= g.For(3000, w) == w; g.For(50, 0); } Check(ok && !g.toggles, "all of them reach the game at once and as they are"); }
    printf("6. Other buttons\n");
    {   bool ok = true, only = true, clash = true; const char* const all[] = { "rb+menu", "lt+menu", "l3+r3", "view+a", "x+rt", "down+up" }; const WORD h[] = { RB, 0, L3, VIEW, X, DOWN }, pr[] = { MENU, MENU, R3, A, 0, UP };
        for (int i = 0; i < 6; ++i) { Game g(all[i]); const BYTE lt = i == 1 ? 255 : 0, rt = i == 4 ? 255 : 0; for (int n = 0; n < 5; ++n) g.Read(h[i], lt); for (int n = 0; n < 52; ++n) g.Read((WORD)(h[i] | pr[i]), lt, rt);
            ok &= g.toggles == 1 && g.menu; clash &= g.k.Clash() == (i > 1); Game d("lb+menu"); for (int n = 0; n < 5; ++n) d.Read(h[i], lt); for (int n = 0; n < 60; ++n) d.Read((WORD)(h[i] | pr[i]), lt, rt); only &= !d.toggles && d.last.wButtons == (h[i] | pr[i]) && d.last.bRightTrigger == rt; }
        Check(ok, "each pair opens the menu, triggers too"); Check(only, "and only its own"); Check(clash, "Menu as the second one: no warning, else there is one");
        Game g("lb+rt"); g.For(50, LB); for (int i = 0; i < 10; ++i) g.Read(LB, 0, 255); const bool hid = g.last.bRightTrigger == 0; g.Read(LB); Check(hid && g.last.bRightTrigger == 255, "a trigger tapped as the second one: the game gets it after that");
        Game off("off"); bool every = true; for (int b = 0; b < 0x10000; ++b) every &= off.Read((WORD)b).wButtons == b; Check(every && !off.toggles && off.For(2000, LB | MENU) == (LB | MENU), "off: all of the game's buttons, always"); }
    printf("7. The names in the settings file, and the lists in the menu\n");
    {   bool ok = true; for (int i = 0; i < kPadButtonCount; ++i) for (int j = 0; j < kPadButtonCount; ++j) { char b[32]; snprintf(b, sizeof(b), "%s+%s", kPadButtons[i].key, kPadButtons[j].key); PadKeys k; k.hold = 3; k.press = 5; const bool r = PadParse(b, k); ok &= i == j ? !r && k.hold == 3 && k.press == 5 : r && k.hold == i && k.press == j; }
        Check(ok, "every pair of two different ones");
        PadKeys k = Keys(" RB +\tMenu "); Check(k.hold == 1 && k.press == kPadMenuButton, "capitals and blanks do no harm"); Check(!Keys("OFF").On(), "off");
        bool no = true; for (const char* s : { "", " ", "lb", "lb+", "+menu", "lb+menu+a", "mango", "lb+mango", "lbmenu", "off+menu", "verylongname+menu", "lb menu", "+", "++" }) { PadKeys z; z.hold = 2; z.press = 9; no &= !PadParse(s, z) && z.hold == 2 && z.press == 9; } Check(no, "anything else is refused");
        PadKeys m; m.Set(true, 1); Check(m.hold == 1 && m.press == kPadMenuButton, "another first one"); m.Set(false, 6); Check(m.hold == 1 && m.press == 6 && m.Clash(), "another second one");
        m.Set(true, 6); Check(m.hold == 6 && m.press == 1, "the other one's button: they change places"); m.Set(false, 6); Check(m.hold == 1 && m.press == 6, "and back");
        m.Set(true, -1); Check(!m.On() && !m.Hold() && !m.Press() && !m.Clash() && m.press == 6, "off"); m.Set(true, 6); Check(m.hold == 6 && m.press == kPadMenuButton, "on again with the second one's button"); m.Set(true, -1); m.Set(true, kPadMenuButton); Check(m.hold == kPadMenuButton && m.press == 0, "and with Menu");
        bool two = true; for (int i = -1; i < kPadButtonCount; ++i) for (int j = 0; j < kPadButtonCount; ++j) for (int n = -1; n < kPadButtonCount; ++n) for (int f = 0; f < 2; ++f) { if (i == j || (!f && n < 0) || (!f && i < 0)) continue; PadKeys q; q.hold = i; q.press = j; q.Set(f != 0, n); two &= q.hold != q.press && (f ? q.hold : q.press) == n && q.press >= 0; } Check(two, "never the same button twice"); }
    printf("8. The left stick as a direction pad\n");
    {   XINPUT_GAMEPAD g{}; const auto at = [&](int x, int y, WORD before) { g.sThumbLX = (SHORT)(x * 327); g.sThumbLY = (SHORT)(y * 327); return PadStick(g, before); };
        Check(at(0, 0, 0) == 0 && at(45, 45, 0) == 0, "a little is nothing");
        Check(at(60, 0, 0) == RIGHT && at(-60, 0, 0) == LEFT && at(0, 60, 0) == UP && at(0, -60, 0) == DOWN, "half way: that direction");
        Check(at(40, 0, RIGHT) == RIGHT && at(30, 0, RIGHT) == 0, "stays until it is back at a third");
        Check(at(70, 60, 0) == RIGHT && at(60, 70, 0) == UP, "the further axis counts");
        Check(at(60, 70, RIGHT) == RIGHT && at(70, 60, UP) == UP && at(40, 90, RIGHT) == UP, "near the diagonal it keeps its axis");
        Check(at(-100, 0, RIGHT) == LEFT, "straight to the other side");
        g.sThumbLX = -32768; g.sThumbLY = 0; Check(PadStick(g, 0) == LEFT, "all the way left");
    }
    printf("9. Several controllers\n");
    {   XINPUT_GAMEPAD to{}, a{}, b{}; a.wButtons = A; a.sThumbLX = -32768; a.bLeftTrigger = 9; b.wButtons = UP; b.sThumbLX = 20000; b.sThumbRY = 5; b.bLeftTrigger = 200;
        PadMerge(to, a); PadMerge(to, b); Check(to.wButtons == (A | UP) && to.sThumbLX == -32768 && to.sThumbRY == 5 && to.bLeftTrigger == 200, "every button, the stick that is pushed further"); }
    printf(g_fails ? "PAD TEST: %d FAILED\n" : "PAD TEST: ALL PASSED\n", g_fails);
    return g_fails != 0;
}

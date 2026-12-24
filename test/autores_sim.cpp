// Drives the automatic-resolution logic (src/autores_ctl.h) with made-up frame times, no game or GPU needed.
// Build: cl /nologo /std:c++17 /EHsc /I..\src autores_sim.cpp    Run: autores_sim.exe  (exit 1 if a check fails)
// Model: GPU work = fixed + per-pixel part * scale^2; the CPU needs cpuMs per frame; a frame cap (vsync, the game's
// own limit) holds the frame time at capMs or more. The GPU timer reads the GPU work, or the whole frame when the
// CPU is the limit (the GPU waits for commands inside the measured interval).
#include "autores_ctl.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>

struct World { double fixedMs, pixelMs, cpuMs, capMs; };

static int g_fail = 0;
static void Check(bool ok, const char* what) { printf("  %s: %s\n", ok ? "PASS" : "FAIL", what); if (!ok) ++g_fail; }

// Runs `seconds` of frames; world(t) gives the scene at time t. Returns the controller; prints every change.
static AutoResCtl Run(const char* name, double seconds, double targetFps, double minS, double maxS, double start,
                     std::function<World(double)> world, int* changes, double* finalScale, double tailFrom = -1, double* tailMin = nullptr, double* tailMax = nullptr)
{
    printf("%s\n", name);
    AutoResCtl c; double t = 0; int n = 0; bool started = false;
    double lo = 9, hi = 0;
    while (t < seconds) {
        const World w = world(t);
        const double s = c.Scale();
        const double gpu = w.fixedMs + w.pixelMs * s * s;
        double frame = gpu > w.cpuMs ? gpu : w.cpuMs;
        if (frame < w.capMs) frame = w.capMs;
        const double gpuRead = w.cpuMs > gpu ? w.cpuMs * 0.95 : gpu;   // CPU-limited: gaps inside the measured interval
        const int before = c.cur;
        if (c.Frame(t, 1000.0 / targetFps, minS, maxS, start, frame, gpuRead)) {
            if (started) ++n;
            started = true;
            printf("  t=%6.1f s  %5.1f%% -> %5.1f%%  (%s)  frame %.2f ms, GPU %.2f ms\n", t, before >= 0 ? c.steps[before] * 100 : 0.0, c.Scale() * 100, c.why, c.lastF, c.lastG);
        }
        if (tailFrom >= 0 && t >= tailFrom) { lo = c.Scale() < lo ? c.Scale() : lo; hi = c.Scale() > hi ? c.Scale() : hi; }
        t += frame / 1000.0;
    }
    *changes = n; *finalScale = c.Scale();
    if (tailMin) *tailMin = lo;
    if (tailMax) *tailMax = hi;
    return c;
}

int main()
{
    int ch; double fin, lo, hi;
    // 1. GPU-limited, 120 fps target, no cap: 2 + 10 s^2 ms. 75 % gives 7.6 ms (fits 8.33); 85 % gives 9.2 ms (does not).
    Run("1. GPU-limited, steady scene, target 120 fps, starts at 100 %", 60, 120, 0.33, 1.0, 1.0,
        [](double) { return World{ 2, 10, 3, 0 }; }, &ch, &fin, 30, &lo, &hi);
    Check(fin > 0.74 && fin < 0.76, "settles at 75 % (the highest step that holds 120 fps)");
    Check(lo == hi, "no changes in the last 30 s (no swinging)");
    Check(ch <= 3, "reaches it in at most 3 changes");

    // 2. A heavy fight from 20 s to 50 s (GPU work doubles), then calm again; vsync cap 120 fps.
    Run("2. Heavy fight 20..50 s, target 120 fps, vsync cap", 100, 120, 0.33, 1.0, 1.0,
        [](double t) { const bool fight = t >= 20 && t < 50; return World{ fight ? 3.0 : 2.0, fight ? 18.0 : 10.0, 3, 1000.0 / 120 }; }, &ch, &fin, 85, &lo, &hi);
    Check(fin > 0.74 && fin < 0.76, "back at 75 % after the fight");
    Check(lo == hi, "steady again at the end");
    {   // during the fight it must have gone below 75 %
        AutoResCtl c2; double t = 0, minDuring = 9;
        while (t < 50) { const bool fight = t >= 20; const double s = c2.Scale(); const double gpu = (fight ? 3.0 : 2.0) + (fight ? 18.0 : 10.0) * s * s;
            double f = gpu > 3 ? gpu : 3; if (f < 8.333) f = 8.333; c2.Frame(t, 8.333, 0.33, 1.0, 1.0, f, gpu); if (t > 40 && c2.Scale() < minDuring) minDuring = c2.Scale(); t += f / 1000; }
        printf("  lowest scale late in the fight: %.0f %%\n", minDuring * 100);
        Check(minDuring < 0.6, "goes below 60 % during the fight (3 + 18 s^2 needs <= 58 % for 8.3 ms)");
    }

    // 3. CPU-limited at 12 ms (83 fps), target 120: lowering the resolution does not help.
    Run("3. CPU-limited (12 ms per frame), target 120 fps", 200, 120, 0.33, 1.0, 1.0,
        [](double) { return World{ 1, 4, 12, 0 }; }, &ch, &fin);
    Check(fin > 0.99, "ends at 100 % (every step down undone)");
    Check(ch <= 8, "few changes in 200 s (pauses of 30, 60, 120 s after each failed try)");

    // 4. The game's own cap at 60 fps, target 120 (user left it on automatic): same as CPU-limited.
    Run("4. Game capped at 60 fps, target 120 fps, GPU 7 ms at 100 %", 200, 120, 0.33, 1.0, 1.0,
        [](double) { return World{ 2, 5, 3, 1000.0 / 60 }; }, &ch, &fin);
    Check(fin > 0.99, "ends at 100 %");
    Check(ch <= 8, "few changes in 200 s");

    // 5. Limits: lowest 50 %, impossible target (needs 33 %).
    Run("5. Lowest 50 %, scene needs less than 50 % for 120 fps", 60, 120, 0.5, 1.0, 1.0,
        [](double) { return World{ 4, 30, 3, 0 }; }, &ch, &fin);
    Check(fin > 0.49 && fin < 0.51, "stops at the lowest allowed 50 %");

    // 6. Highest 67 %, lots of headroom: never above 67 %.
    Run("6. Highest 67 %, light scene", 40, 60, 0.33, 0.67, 0.5,
        [](double) { return World{ 1, 4, 3, 1000.0 / 60 }; }, &ch, &fin);
    Check(fin > 0.66 && fin < 0.67, "goes up to the highest allowed 67 % and stops");

    // 7. Minimum gap: never two changes within 3 s.
    {
        AutoResCtl c; double t = 0, last = -100, minGap = 1e9; int n = 0;
        while (t < 120) { const double s = c.Scale(); const bool spike = fmod(t, 7) < 3.5; const double gpu = 2 + (spike ? 20 : 6) * s * s;
            double f = gpu > 3 ? gpu : 3; if (f < 8.333) f = 8.333;
            if (c.Frame(t, 8.333, 0.33, 1.0, 1.0, f, gpu)) { if (n++ > 0 && t - last < minGap) minGap = t - last; last = t; } t += f / 1000; }
        printf("7. Load changing every 3.5 s: %d changes in 120 s, shortest gap %.1f s\n", n, minGap);
        Check(minGap >= 3.0, "at least 3 s between changes");
    }
    // 8. The last step up, to full size, waits 10 s (the others 3 s).
    {
        AutoResCtl c; double t = 0, at85 = -1, at100 = -1;
        while (t < 60) { const double s = c.Scale(), gpu = 1 + 4 * s * s, f = 1000.0 / 60;
            if (c.Frame(t, 1000.0 / 60, 0.5, 1.0, 0.5, f, gpu)) { if (c.Scale() > 0.84 && c.Scale() < 0.86) at85 = t; if (c.Scale() > 0.99) at100 = t; } t += f / 1000; }
        printf("8. Light scene from 50 %%: 85 %% at %.1f s, 100 %% at %.1f s\n", at85, at100);
        Check(at85 > 0 && at100 - at85 >= 10 && at100 - at85 < 15, "full size only after 10 s of headroom");
    }
    // 9. NVIDIA Smooth Motion: the GPU time read is always the whole frame (it holds the wait for the screen); the logic
    // also gets the work up to the end of the upscaler. Light scene, a heavy fight 40..80 s, light again.
    {
        AutoResCtl c; double t = 0, at100 = -1, minFight = 9, late = 0; int n = 0;
        while (t < 160) { const double s = c.Scale(); const bool fight = t >= 40 && t < 80;
            const double busy = 1 + (fight ? 22 : 7) * s * s, gpu = busy + 1.5; double f = 1000.0 / 60; if (gpu > f) f = gpu;
            if (c.Frame(t, 1000.0 / 60, 0.5, 1.0, 0.5, f, f, busy)) { ++n; if (c.Scale() > 0.99 && at100 < 0) at100 = t; }
            if (fight && c.Scale() < minFight) minFight = c.Scale();
            if (t > 70 && t < 80 && f > 1000.0 / 60 * 1.05) late += f / 1000;
            t += f / 1000; }
        printf("9. Smooth Motion: 100 %% first at %.1f s, lowest in the fight %.0f %%, ends at %.0f %%, %d changes\n", at100, minFight * 100, c.Scale() * 100, n);
        Check(at100 > 0 && at100 < 40, "raises the resolution although the GPU time read looks full");
        Check(minFight < 0.8 && late < 0.5, "lowers it in the fight and then holds the target");
        Check(c.Scale() > 0.99, "back at 100 % afterwards");
    }
    // 10. DLSS accepts 50 .. 100 % of the screen (its ranges, driver 621.01): both ends must be usable, not only 58 .. 85 %
    // (found in the game: a margin around the range had cut them off), and nothing outside the range.
    {
        struct { unsigned w, h, minW, minH, maxW, maxH; double lo, hi; } r[] = {
            { 3840, 2160, 1920, 1080, 3840, 2160, 0.5, 1.0 }, { 3440, 1440, 1720, 720, 3440, 1440, 0.5, 1.0 }, { 1920, 1080, 960, 540, 1920, 1080, 0.5, 1.0 },
            { 3840, 2160, 1280, 720, 1280, 720, 1.0 / 3.0, 1.0 / 3.0 },   // Ultra Performance: its own size only
            { 1366, 768, 683, 384, 1366, 768, 0.58, 1.0 },                // odd half (683, the engine takes 682): 50 % would be refused
            { 3840, 2160, 1921, 1081, 3839, 2159, 0.58, 0.85 } };         // really narrower at both ends
        bool ok = true;
        for (auto& x : r) { double lo = 0, hi = 0; ok = ok && AutoResRange(x.w, x.h, x.minW, x.minH, x.maxW, x.maxH, &lo, &hi) && lo == x.lo && hi == x.hi; }
        double lo, hi; ok = ok && !AutoResRange(3840, 2160, 5000, 5000, 6000, 6000, &lo, &hi);
        AutoResCtl c; double t = 0, top = 0; AutoResRange(3840, 2160, 1920, 1080, 3840, 2160, &lo, &hi);
        while (t < 60) { const double gpu = 1 + 4 * c.Scale() * c.Scale(); c.Frame(t, 1000.0 / 60, (float)lo, (float)hi, 0.5, 1000.0 / 60, gpu); if (!top) top = c.Scale(); t += 1.0 / 60; }
        printf("10. DLSS size range: starts at %.0f %%, ends at %.0f %%\n", top * 100, c.Scale() * 100);
        Check(ok, "the steps DLSS accepts, at five screen and range combinations");
        Check(top == 0.5 && c.Scale() == 1.0, "uses the whole range");
    }
    // 11. XeSS takes even sizes that are rounded up (its smallest input is its optimal size, 2259 x 1271 for Quality at 4K), DLSS and
    // FSR to the nearest: the ranges are Intel's own answers (libxess 2.0.2) for 4K.
    {
        bool even = true, up = true, old = true;
        const int screens[][2] = { { 7680, 4320 }, { 5120, 1440 }, { 3840, 2160 }, { 3440, 1440 }, { 2560, 1440 }, { 2560, 1080 }, { 1920, 1080 }, { 1366, 768 }, { 1280, 800 } };
        for (auto& scr : screens) for (int full : scr) for (double s : AutoResCtl().steps) {
            const int a = RenderPx(full, s, true), b = RenderPx(full, s, false);
            even = even && (a == full || a % 2 == 0) && (b == full || b % 2 == 0) && a <= full && b <= full;
            up = up && a >= full * s - 1e-3 && a < full * s + 2;
            old = old && b == (s >= 0.999 ? full : ((int)(full * s + 0.5) & ~1));
        }
        struct { unsigned minW, minH; double lo, loDown; } x[] = { { 1280, 720, 1.0 / 3.0, 1.0 / 3.0 }, { 1670, 940, 0.5, 0.5 }, { 1920, 1080, 0.5, 0.5 }, { 2259, 1271, 2.0 / 3.0, 2.0 / 3.0 },
            { 2560, 1440, 2.0 / 3.0, 2.0 / 3.0 }, { 2954, 1662, 0.85, 0.85 }, { 3840, 2160, 1.0, 1.0 }, { 1613, 907, 0.42, 0.5 } }; // the last one: only reached when rounded up
        bool ok = true;
        for (auto& r : x) { double lo = 0, hi = 0, lo2 = 0, hi2 = 0;
            ok = ok && AutoResRange(3840, 2160, r.minW, r.minH, 3840, 2160, &lo, &hi, true) && fabs(lo - r.lo) < 1e-3 && hi == 1.0;
            ok = ok && AutoResRange(3840, 2160, r.minW, r.minH, 3840, 2160, &lo2, &hi2) && fabs(lo2 - r.loDown) < 1e-3; }
        printf("11. Sizes: 85 %% of 1080 is %d for XeSS and %d for the others\n", RenderPx(1080, 0.85, true), RenderPx(1080, 0.85, false));
        Check(even && up, "XeSS: even sizes, never below the step, never above the screen");
        Check(old, "DLSS, FSR: the same sizes as before");
        Check(ok, "the steps each XeSS setting accepts");
    }
    // 12.-15. Frame generation: the game is held at 59 fps, the generator's work is part of the fixed share, and below the
    // limit the GPU time reads a third too long (lower clock, gaps), as in the game: 15.5 ms at 67 % where about 12 were needed.
    struct Fg { double fixedMs, pixelMs; };
    struct FgRun { double at100 = -1, late = 0, secs = 0, lowest = 9, last = 0; int changes = 0; };
    auto runFg = [](const char* name, double seconds, double start, double countFrom, double countTo, std::function<Fg(double)> world, bool unknownWhenLate) {
        printf("%s\n", name);
        AutoResCtl c; FgRun r; double t = 0; const double cap = 1000.0 / 59;
        while (t < seconds) {
            const Fg w = world(t); const double s = c.Scale(), gpu = w.fixedMs + w.pixelMs * s * s, f = gpu > cap ? gpu : cap;
            double read = gpu > cap ? gpu : gpu * 1.33 < f * 0.96 ? gpu * 1.33 : f * 0.96;
            if (unknownWhenLate && gpu > cap) read = -1;
            const int before = c.cur;
            if (c.Frame(t, cap, 0.5, 1.0, start, f, read)) { if (before >= 0) ++r.changes;
                printf("  t=%6.1f s  %5.1f%% -> %5.1f%%  (%s%s)  frame %.2f ms, GPU %.2f ms\n", t, before >= 0 ? c.steps[before] * 100 : 0.0, c.Scale() * 100, c.why, c.trying ? ", a try" : "", c.lastF, c.lastG); }
            if (c.Scale() > 0.99) { if (r.at100 < 0) r.at100 = t; } else r.at100 = -1;
            if (t >= countFrom && t < countTo) { r.secs += f / 1000; if (f > cap * 1.04) r.late += f / 1000; if (c.Scale() < r.lowest) r.lowest = c.Scale(); }
            t += f / 1000;
        }
        r.last = c.Scale(); return r; };
    {
        const FgRun r = runFg("12. Frame generation, calm place that fits at 100 %, starts at 50 %", 120, 0.5, 0, 120, [](double) { return Fg{ 4, 12 }; }, false);
        Check(r.at100 > 0 && r.at100 < 60, "climbs to 100 % within a minute although the GPU time reads too long, and stays");
        Check(r.late == 0, "always on the target");
    }
    {
        const FgRun r = runFg("13. Frame generation, 85 % fits and 100 % does not", 600, 0.5, 60, 600, [](double) { return Fg{ 5, 14 }; }, false);
        Check(r.last > 0.84 && r.last < 0.86 && r.lowest > 0.84, "settles at 85 %");
        printf("  %d changes in 600 s, %.1f s of the last 540 below the target\n", r.changes, r.late);
        Check(r.late < 540 * 0.02 && r.changes <= 20, "tries for more stay rare and short (less than 2 % of the time)");
    }
    {
        const FgRun r = runFg("14. Frame generation, heavy fight 60..180 s, calm before and after", 330, 1.0, 75, 180, [](double t) { return t >= 60 && t < 180 ? Fg{ 6, 18 } : Fg{ 4, 12 }; }, false);
        printf("  lowest %.0f %%, %.1f s of 105 below the target from 15 s into the fight, 100 %% again at %.0f s\n", r.lowest * 100, r.late, r.at100);
        Check(r.lowest < 0.76 && r.late < 105 * 0.05, "goes lower in the fight and holds the target there");
        Check(r.at100 > 180 && r.at100 < 180 + 45, "back at 100 % afterwards");
    }
    {
        const FgRun r = runFg("15. Frame generation switched on while the card is already too busy: its share is not known yet", 40, 2.0 / 3.0, 5, 40, [](double) { return Fg{ 7, 28 }; }, true);
        Check(r.last > 0.57 && r.last < 0.59 && r.late < 2, "goes lower without a GPU time (67 % needs 19.4 ms, 58 % fits)");
    }
    // 16. Limits from the menu (whole percents) with no step, or exactly one, between them: one size, never back and forth.
    {
        struct { double lo, hi, want; } r[] = { { 0.67, 0.67, 2.0 / 3.0 }, { 0.60, 0.65, 0.58 }, { 0.90, 0.95, 0.85 }, { 0.33, 0.33, 1.0 / 3.0 }, { 1.0, 1.0, 1.0 } };
        bool ok = true;
        for (auto& x : r) {
            AutoResCtl c; double t = 0; int n = 0;
            while (t < 30) { if (c.Frame(t, 1000.0 / 60, x.lo, x.hi, 0.5, 20, 19)) ++n; t += 0.02; }
            if (n != 1 || c.Scale() != x.want) { ok = false; printf("  %.0f..%.0f %%: %d changes, %.1f %%\n", x.lo * 100, x.hi * 100, n, c.Scale() * 100); }
        }
        int bad = 0;
        for (int a = 33; a <= 100; ++a) for (int b = a; b <= 100; ++b) {
            AutoResCtl c; int n = 0; for (int i = 0; i < 20; ++i) n += c.Frame(i * 0.01, 1000.0 / 60, a / 100.0, b / 100.0, 0.5, 16, 10); if (n != 1) ++bad; }
        AutoResCtl c; double t = 0; while (t < 60) { c.Frame(t, 1000.0 / 60, 0.67, 1.0, 1.0, 5 + 25 * c.Scale(), 5 + 25 * c.Scale()); t += 0.02; }
        printf("16. Limits without a step between them: %d of all whole-percent pairs keep changing; 67..100 %% under load ends at %.1f %%\n", bad, c.Scale() * 100);
        Check(ok && bad == 0, "one size when the limits leave no room");
        Check(c.Scale() == 2.0 / 3.0, "a lowest scale of 67 % includes Quality (66.7 %)");
    }
    // 17. The pause after a step down that brought nothing must not hold when the situation is a new one. Another program slows
    // the game down 20..40 s (no resolution helps), then it is on its target, then a real heavy fight comes from 45 s on.
    {
        AutoResCtl c; double t = 0, firstDown = -1, late = 0; int n = 0; bool started = false;
        while (t < 100) { const double s = c.Scale(); const bool other = t >= 20 && t < 40, fight = t >= 45;
            const double gpu = fight ? 5 + 40 * s * s : 3 + 8 * s * s; double f = gpu > 1000.0 / 59 ? gpu : 1000.0 / 59; if (other) f = 30;
            if (c.Frame(t, 1000.0 / 59, 0.5, 1.0, 1.0, f, other ? 24 : gpu)) { if (started) { ++n; if (t >= 45 && firstDown < 0 && c.Scale() < 1) firstDown = t; } started = true; printf("  t=%6.1f s  %5.1f%%  (%s)\n", t, c.Scale() * 100, c.why); }
            if (t > 65 && f > 1000.0 / 59 * 1.05) late += f / 1000;
            t += f / 1000; }
        printf("17. Slowed down by another program, then a heavy fight: first step down %.1f s into it, %.1f s late after 20 s, %d changes\n", firstDown - 45, late, n);
        Check(firstDown > 0 && firstDown - 45 < 4, "reacts to the fight within 4 s, in spite of the pause");
        Check(late < 35 * 0.05, "and holds the target from then on (one short try for more is allowed)");
    }
    // 18. The same with a target that cannot be reached at first (the game's own limit of 60, target 120), then a fight.
    {
        AutoResCtl c; double t = 0, firstDown = -1, minF = 1e9; int calm = 0; bool started = false;
        while (t < 700) { const double s = c.Scale(); const bool fight = t >= 640; const double gpu = fight ? 5 + 40 * s * s : 3 + 8 * s * s, f = gpu > 1000.0 / 60 ? gpu : 1000.0 / 60;
            if (c.Frame(t, 1000.0 / 120, 0.5, 1.0, 1.0, f, gpu)) { if (started) { if (!fight) ++calm; else if (firstDown < 0 && c.Scale() < 1) firstDown = t; } started = true; }
            if (t > 660 && f < minF) minF = f;
            t += f / 1000; }
        printf("18. Target out of reach, then a heavy fight: %d changes in 640 s before it, first step down %.1f s into it, best frame %.1f ms\n", calm, firstDown - 640, minF);
        Check(calm <= 6, "two tries, then one every ten minutes, while another limit holds the frame rate");
        Check(firstDown > 0 && firstDown - 640 < 4 && minF < 17, "reacts to the fight within 4 s, down to the 60 fps the game allows");
    }
    // 19. Limited by the processor in short stretches (20 s of every 60 s at 12 ms, target 8.3): tries stay rare.
    {
        AutoResCtl c; double t = 0; int n = 0; bool started = false;
        while (t < 600) { const double gpu = 1 + 4 * c.Scale() * c.Scale(); const bool busy = fmod(t, 60) >= 40; const double f = busy ? 12 : 1000.0 / 120;
            if (c.Frame(t, 1000.0 / 120, 0.5, 1.0, 1.0, f, busy ? 11.4 : gpu)) { if (started) ++n; started = true; } t += f / 1000; }
        printf("19. Processor too slow for 20 s of every minute: %d changes in 600 s, ends at %.0f %%\n", n, c.Scale() * 100);
        Check(n <= 20 && c.Scale() > 0.99, "at most one try a minute, always undone");
    }
    // 20. The target changes (frame generation switched on or off) while a pause runs: the new target is worked on at once.
    {
        double late[2] = {}, at200[2] = {}; const double fpsA[2] = { 120, 59 }, fpsB[2] = { 59, 120 }; // first target, second target
        for (int k = 0; k < 2; ++k) {
            AutoResCtl c; double t = 0;
            while (t < 260) {
                const double s = c.Scale(), limit = 1000.0 / (t < 200 ? fpsA[k] : fpsB[k]), gpu = t < 200 ? (k ? 16 : 9) + s : (k ? 2 + 9 * s * s : 6 + 14 * s * s), cpu = t < 200 ? (k ? 18.5 + fmod(t, 3) / 3 : 10 + fmod(t, 3) / 3) : 5;
                const double f = gpu > cpu ? (gpu > limit ? gpu : limit) : cpu > limit ? cpu : limit;
                c.Frame(t, limit, 0.5, 1.0, 1.0, f, gpu);
                if (t < 200) at200[k] = c.Scale(); else if (f > limit * 1.05) late[k] += f / 1000;
                t += f / 1000; }
        }
        printf("20. Another target during a pause (at %.0f %% and %.0f %% then): too slow for %.1f s of 60 (120 -> 59 fps) and %.1f s (59 -> 120 fps)\n", at200[0] * 100, at200[1] * 100, late[0], late[1]);
        Check(late[0] < 6 && late[1] < 6, "a pause from before does not hold it up");
    }
    // 21. A fight that is too much for the graphics card, then calm again, but the processor never reaches the target (11 to 12 ms,
    // target 8.3): the resolution must come back, it was not the reason. The same with the game's own limit of 60.
    for (int k = 0; k < 2; ++k) {
        AutoResCtl c; double t = 0, back = -1, lowest = 1; int after = 0;
        while (t < 400) {
            const double s = c.Scale(), cpu = k ? 1000.0 / 60 : 11 + fmod(t, 2.7) / 2.7; const bool fight = t >= 60 && t < 120;
            const double gpu = fight ? 6 + (k ? 30 : 18) * s * s : 1.5 + 3.5 * s * s, f = gpu > cpu ? gpu : cpu;
            const double was = s; c.Frame(t, 1000.0 / 120, 0.5, 1.0, 1.0, f, gpu);
            if (fight && c.Scale() < lowest) lowest = c.Scale();
            if (t >= 120 && c.Scale() != was) ++after;
            if (t >= 120 && back < 0 && c.Scale() > 0.99) back = t - 120;
            t += f / 1000; }
        printf("21. %s below the target all the time, fight 60..120 s: lowest %.0f %%, 100 %% again %.0f s after it, %d changes from then on\n", k ? "Another limit (60 fps)" : "Processor", lowest * 100, back, after);
        Check(lowest < 0.76 && back > 0 && back < 60 && c.Scale() > 0.99, "comes back to 100 % although the frame rate stays below the target");
    }

    // 22. A full-screen menu (no upscaler runs: frame time 0 is passed in) in a scene that needs 58 %. The card has next to nothing
    // to do there, but that says nothing about the scene: the size must still be right when the menu closes.
    {
        printf("22. A full-screen menu for 40 s in a scene that needs 58 %%\n");
        AutoResCtl c; double t = 0, before = 0, after = 0; int n = 0, late = 0, frames = 0;
        while (t < 120) {
            const bool menu = t >= 60 && t < 100; const double s = c.Scale(), g = 2 + 17 * s * s, f = menu ? 1000.0 / 120 : g > 1000.0 / 120 ? g : 1000.0 / 120; // 58 %: 7.7 ms, 67 %: 9.6 ms
            if (menu && before == 0) before = s;
            const bool changed = c.Frame(t, 1000.0 / 120, 0.33, 1.0, 1.0, menu ? 0 : f, menu ? -1 : g);
            if (menu && changed) ++n;
            if (t >= 100 && after == 0) after = c.Scale();
            if (t >= 101 && t < 106) { ++frames; if (f > 1000.0 / 120 * 1.05) ++late; } // (at 108 s comes one of the rare tries for more)
            t += f / 1000;
        }
        printf("  %.0f %% before the menu, %.0f %% after it, %d changes in it, %d of %d frames too slow in the 5 s after it\n", before * 100, after * 100, n, late, frames);
        Check(before == after && n == 0 && late == 0, "the size does not change while a full-screen menu is open");
    }

    // 23. DLSS holds the processor up, so lower steps do not help and pauses grow. Another upscaler is picked in the menu then: it is
    // tried again at once (Fresh), as after a new target.
    {
        printf("23. Another upscaler while a long pause runs\n");
        double firstDown = -1;
        AutoResCtl c; double t = 0;
        while (t < 330) {
            const bool other = t >= 300; const double s = c.Scale(), g = 3 + 17 * s * s, cpu = other ? 4 : 20, f = g > cpu ? g : cpu;
            if (other && t - f / 1000 < 300) c.Fresh();
            const double was = c.Scale();
            if (c.Frame(t, 1000.0 / 60, 0.33, 1.0, 1.0, f, g > cpu ? g : cpu * 0.95) && other && c.Scale() < was && firstDown < 0) firstDown = t;
            t += f / 1000;
        }
        printf("  first step down %.1f s after the change\n", firstDown - 300);
        Check(firstDown > 0 && firstDown - 300 < 4, "a pause from before does not hold the new upscaler up");
    }

    // 24.-28. As in the real game: frames 12 % uneven, one 30 ms longer about every 1.5 s, and a stall of 130 ms one second after every
    // size change. 40 random runs each; what counts is the time the scene needs more than the target allows. Before 2026-12-23 (one
    // step every 3 s, one half-second as the check, long frames counted) the worst runs were 8.0, 28.0, 13.3, 35.7 and 35.6 s.
    {
        struct Scene { const char* name; double secs, start, from, to; std::function<Fg(double)> world; double most; };
        auto rise = [](double t, double at, double by, double secs) { const double k = (t - at) / secs; return k <= 0 ? 0.0 : k >= 1 ? by : by * k; };
        const Scene scenes[] = {
            { "24. Sudden heavy fight (33 ms at full size, needs 58 %)", 120, 1.0, 60, 90, [](double t) { return t >= 60 && t < 90 ? Fg{ 5, 28 } : Fg{ 3, 5 }; }, 3 },
            { "25. A fight that needs one step (85 to 75 %)", 120, 0.85, 60, 90, [](double t) { return t >= 60 && t < 90 ? Fg{ 4, 20 } : Fg{ 5, 11 }; }, 5 },
            { "26. The load rises over 6 s to 33 ms and stays", 120, 1.0, 60, 110, [&](double t) { return Fg{ 3, 6 + rise(t, 60, 24, 6) }; }, 11 },
            { "27. The load rises over 20 s to 40 ms and stays", 140, 1.0, 60, 120, [&](double t) { return Fg{ 3, 6 + rise(t, 60, 31, 20) }; }, 12 },
            { "28. Ten bursts of 6 s in 160 s (30 ms at full size)", 200, 1.0, 40, 200, [](double t) { return t >= 40 && fmod(t, 16) < 6 ? Fg{ 4, 26 } : Fg{ 3, 6 }; }, 9 },
        };
        for (const Scene& x : scenes) {
            double worst = 0, sum = 0, changes = 0;
            for (int run = 0; run < 40; ++run) {
                unsigned r = 77 + run * 1000; auto rnd = [&r] { r = r * 1664525u + 1013904223u; return (r >> 8) / 16777216.0; };
                AutoResCtl c; double t = 0, late = 0, nextLong = 1.5, stallAt = 1e9; bool begun = false; const double cap = 1000.0 / 59;
                while (t < x.secs) {
                    const Fg w = x.world(t); const double s = c.Scale(), need = w.fixedMs + w.pixelMs * s * s; double gpu = need * (1 + 0.12 * (2 * rnd() - 1)), f = gpu > cap ? gpu : cap;
                    if (t > nextLong) { f += 30; gpu += 25; nextLong = t + 1.5 * (0.5 + rnd()); }
                    if (t > stallAt) { f += 130; stallAt = 1e9; }
                    if (c.Frame(t, cap, 0.41, 1.0, x.start, f, gpu)) { if (begun) { ++changes; stallAt = t + 1; } begun = true; }
                    if (t >= x.from && t < x.to && need > cap * 1.05) late += f / 1000;
                    t += f / 1000;
                }
                sum += late; if (late > worst) worst = late;
            }
            printf("%s: %.1f s below the target, worst run %.1f s, %.1f changes\n", x.name, sum / 40, worst, changes / 40);
            Check(worst < x.most, "back on the target soon in every run");
        }
    }
    // 29. First the processor is the brake (lowering is useless, a pause of up to 10 minutes), then a heavy fight in which the card is: the pause
    // must not outlive it. Before 2026-12-23 it stayed too slow for minutes.
    {
        AutoResCtl c; double t = 0, down = -1; const double cap = 1000.0 / 59;
        while (t < 180) {
            const bool fight = t >= 90; const double s = c.Scale(), gpu = fight ? 3.6 + 22.6 * s * s : 1.1 + 23.9 * s * s, f = (std::max)((std::max)(cap, gpu), fight ? 7.4 : 26.5); const int before = c.cur;
            if (c.Frame(t, cap, 0.33, 1.0, 0.85, f, gpu) && fight && down < 0 && c.cur > before) down = t - 90;
            t += f / 1000;
        }
        printf("29. Processor too slow for 90 s, then a fight the card is too slow for: first step down %.1f s into it, ends at %.0f %%\n", down, c.Scale() * 100);
        Check(down > 0 && down < 8, "goes down within 8 s");
        Check(3.6 + 22.6 * c.Scale() * c.Scale() < cap, "holds the target at the end");
    }
    // 30. Random scenes: stretches of 20 to 150 s with another processor time, card time, noise, long frames, stalls after a change, a GPU time that
    // reads too much. Never outside the limits, never two changes at once, and hardly ever late when a lower size would help.
    {
        long outside = 0, tooSoon = 0, need = 0, late = 0, many = 0; double worst = 0;
        for (int run = 0; run < 600; ++run) {
            unsigned r = 12345u + (unsigned)run * 7919u; auto U = [&r] { r = r * 1664525u + 1013904223u; return (r >> 8) / 16777216.0; }; auto R = [&U](double a, double b) { return a + (b - a) * U(); };
            for (int i = 0; i < 5; ++i) U();
            const double fps = U() < 0.6 ? 59 : U() < 0.5 ? 120 : 60, cap = 1000.0 / fps, noise = U() < 0.3 ? 0 : R(0.02, 0.15), longEvery = U() < 0.4 ? 0 : R(1, 8), stall = U() < 0.5 ? 0 : R(30, 200), reads = U() < 0.5 ? 1 : R(1, 1.35);
            const double minS = U() < 0.5 ? 0.5 : U() < 0.5 ? 0.41 : 0.33, maxS = U() < 0.7 ? 1.0 : U() < 0.5 ? 0.85 : 0.67, start = R(minS, maxS);
            AutoResCtl c, lim; lim.minScale = minS; lim.maxScale = maxS; const int hi = lim.Highest(); int lo = lim.Lowest(); if (lo < hi) lo = hi;
            double t = 0, nextLong = longEvery, stallAt = 1e9, last = -100; bool begun = false;
            for (int n = 3 + (int)(U() * 4); n > 0; --n) {
                const double secs = U() < 0.5 ? R(20, 60) : R(60, 150), cpu = U() < 0.75 ? R(3, cap * 0.8) : R(cap * 0.8, cap * 2), fixed = R(1, cap * 0.3), pixel = R(cap * 0.1, cap * 2.2), t0 = t;
                auto F = [&](int i) { const double z = c.steps[i]; return (std::max)((std::max)(cap, cpu), fixed + pixel * z * z); };
                const int from = c.cur; int changes = 0; double first = -1;
                while (t < t0 + secs) {
                    const double z = c.Scale(), g = (fixed + pixel * z * z) * (1 + noise * (2 * U() - 1)); double f = (std::max)((std::max)(cap, cpu * (1 + noise * (U() - 0.5))), g), read = g < f * 0.97 ? (std::min)(g * reads, f * 0.99) : g;
                    if (longEvery > 0 && t > nextLong) { f += 25; if (U() < 0.5) read += 20; nextLong = t + longEvery * (0.5 + U()); }
                    if (t > stallAt) { f += stall; stallAt = 1e9; }
                    const int before = c.cur;
                    if (c.Frame(t, cap, minS, maxS, start, f, read)) { if (begun) { ++changes; if (t - last < 0.9) ++tooSoon; if (c.cur > before && first < 0) first = t - t0; if (stall > 0) stallAt = t + 1; } begun = true; last = t; }
                    if (c.cur < hi || c.cur > lo) ++outside;
                    t += f / 1000;
                }
                if (from >= 0 && F(from) > (std::max)(cap, F(lo)) * 1.08) { ++need; const double w = first < 0 ? secs : first; if (w > 15) ++late; if (w > worst) worst = w; }
                if (changes > 6 + secs / 10) ++many;
            }
        }
        printf("30. Random scenes: had to go down %ld times, later than 15 s %ld times (longest %.0f s), outside the limits %ld, two changes at once %ld, swinging %ld\n", need, late, worst, outside, tooSoon, many);
        Check(outside == 0 && tooSoon == 0 && many == 0, "stays inside the limits, never swings");
        Check(late * 100 <= need * 2, "late in at most 2 % of the cases");
    }
    // 31., 32. The processor is much too slow (45 to 52 ms, changing), the card works 3 ms of it, but the time measured inside the frame reads as if
    // the card filled it (seen in the game with one processor thread: down to 42 % for nothing). Windows says how busy the card is: the size
    // stays up. 32: the same scenes as in 24. on a system where Windows is wrong (says a third): noticed, and it still goes down.
    {
        double low = 0, all = 0; int n = 0; unsigned r = 5; auto U = [&r] { r = r * 1664525u + 1013904223u; return (r >> 8) / 16777216.0; };
        AutoResCtl c; double t = 0, cpu = 48, next = 0; bool begun = false;
        while (t < 300) {
            if (t > next) { cpu = 45 + 7 * U(); next = t + 1 + 5 * U(); }
            const double s = c.Scale(), gpu = 1 + 2 * s * s, f = t < 5 ? 1000.0 / 59 : cpu;
            if (c.Frame(t, 1000.0 / 59, 0.41, 1.0, 1.0, f, f * 0.98, -1, gpu / f)) { if (begun) ++n; begun = true; }
            all += f / 1000; if (s < 0.84) low += f / 1000; t += f / 1000;
        }
        printf("31. Processor much too slow, card idle: %d changes in 300 s, below 85 %% for %.0f s\n", n, low);
        Check(low < 1 && n <= 12, "stays at full size but for the rare tries");
        AutoResCtl d; t = 0; double down = -1; n = 0; begun = false; const double cap = 1000.0 / 59;
        while (t < 200) {
            const bool fight = t >= 60; const double s = d.Scale(), gpu = fight ? 5 + 28 * s * s : 3 + 5 * s * s, f = gpu > cap ? gpu : cap;
            if (d.Frame(t, cap, 0.41, 1.0, 1.0, f, gpu, -1, 0.33 * gpu / f)) { if (begun) ++n; begun = true; }
            if (fight && down < 0 && 5 + 28 * d.Scale() * d.Scale() < cap) down = t - 60;
            t += f / 1000;
        }
        printf("32. Windows says a third of the truth, sudden heavy fight: on the target after %.1f s, %d changes\n", down, n);
        Check(down > 0 && down < 25, "goes down all the same");
    }
    printf(g_fail ? "AUTORES SIM: %d FAILED\n" : "AUTORES SIM: ALL PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}

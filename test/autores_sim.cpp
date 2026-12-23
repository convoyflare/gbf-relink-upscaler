// Drives the automatic-resolution logic (src/autores_ctl.h) with made-up frame times, no game or GPU needed.
// Build: cl /nologo /std:c++17 /EHsc /I..\src autores_sim.cpp    Run: autores_sim.exe  (exit 1 if a check fails)
// Model: GPU work = fixed + per-pixel part * scale^2; the CPU needs cpuMs per frame; a frame cap (vsync, the game's
// own limit) holds the frame time at capMs or more. The GPU timer reads the GPU work, or the whole frame when the
// CPU is the limit (the GPU waits for commands inside the measured interval).
#include "autores_ctl.h"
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
    printf(g_fail ? "AUTORES SIM: %d FAILED\n" : "AUTORES SIM: ALL PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}

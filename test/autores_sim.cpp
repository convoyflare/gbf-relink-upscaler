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
    printf(g_fail ? "AUTORES SIM: %d FAILED\n" : "AUTORES SIM: ALL PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}

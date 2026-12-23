// Automatic resolution: the decision logic only (no Windows or D3D calls), so test\autores_sim.cpp can drive it with
// made-up frame times. autores.cpp feeds it the frame interval and the GPU time of each frame.
//
// The game reallocates all of its render targets when the render size changes (the upscaler's input textures change
// size with every quality level: relink_hook.log of the Ctrl+F8 capture), and the frame of a change takes longer.
// So the size moves between a few fixed steps, at most once every few seconds, and only on a clear, lasting signal:
//   down: the frame rate stays below the target and the GPU is busy for most of the frame (1.5 s);
//         if the next frames are not faster, the step is undone and further steps down pause (CPU-limited, or the
//         game's own frame cap): 30 s, doubling up to 10 minutes;
//   up:   the predicted GPU time of the next step still fits in 95 % of the target (3 s; 10 s for full size). Prediction: the GPU time
//         grows by 75 % of the pixel ratio (part of a frame, e.g. the upscaler's output work, does not grow with the
//         render size; the full ratio kept the size one step too low in test\autores_sim.cpp);
//         with NVIDIA Smooth Motion the frame's GPU time also holds the wait for the screen, so it always looks full
//         (measured in the game): then only the work up to the end of the upscaler counts, against 85 % of the target;
//         a step up followed by a step down within 10 s pauses steps up: 30 s, doubling up to 10 minutes, back to
//         30 s once a step up has held for a minute (no swinging back and forth).
#pragma once
#include <cstdio>

struct AutoResCtl {
    static constexpr int kSteps = 8;
    const double steps[kSteps] = { 1.0, 0.85, 0.75, 2.0 / 3.0, 0.58, 0.5, 0.42, 1.0 / 3.0 };
    static constexpr double kWin = 0.5, kHold = 1.5, kMinGap = 3.0;

    int cur = -1;                         // index into steps; -1 = not started
    double targetMs = 1000.0 / 60.0, minScale = 0.5, maxScale = 1.0;
    // half-second window
    double winStart = -1, sumF = 0, sumG = 0, sumB = 0; int nF = 0, nG = 0, nB = 0;
    int slowWins = 0, fastWins = 0;
    double lastChange = -1e9, holdUntil = -1, noDownUntil = -1, noUpUntil = -1, lastUp = -1e9, downPause = 30, upPause = 30;
    double upG = 0, failedG = 0; int upFrom = -1, failedFrom = -1, lightWins = 0; // the GPU time and the step before the last step up, and before the last one that did not hold
    bool checking = false; double checkBeforeMs = 0; int checkFrom = -1;
    // On the target, but by the GPU time read the next higher step would not fit. Below a frame limit the card clocks down
    // and waits for commands in between, so that time reads up to a third too long (seen in the game: 15.5 ms read, about
    // 12 needed). So the step is tried: too slow right after it means back again, then a pause until the next try (30, 60,
    // 120 s), which ends early when the scene has become clearly lighter.
    static constexpr double kTryHold = 1.0, kReadsTooMuch = 1.35;
    bool trying = false; int calmWins = 0;
    double lastF = 0, lastG = -1;         // last window's averages (for the status line)
    char why[128] = "starting";

    double Scale() const { return cur >= 0 ? steps[cur] : 1.0; }
    int Lowest() const { int i = 0; while (i + 1 < kSteps && steps[i + 1] >= minScale - 0.005) ++i; return i; } // largest index allowed; the menu has whole percents: 67 % = 2/3
    int Highest() const { int i = kSteps - 1; while (i > 0 && steps[i - 1] <= maxScale + 1e-3) --i; return i; } // smallest index allowed
    int Nearest(double s) const { int b = 0; for (int i = 1; i < kSteps; ++i) if ((steps[i] - s) * (steps[i] - s) < (steps[b] - s) * (steps[b] - s)) b = i; return b; }

    void ResetWindow(double now) { winStart = now; sumF = sumG = sumB = 0; nF = nG = nB = 0; }
    void Stop() { cur = -1; checking = trying = false; slowWins = fastWins = calmWins = lightWins = 0; snprintf(why, sizeof(why), "off"); }
    void Change(int to, double now, const char* reason)
    {
        if (to == cur) return;
        if (to < cur) lastUp = now;
        cur = to; lastChange = now; holdUntil = now + kHold; slowWins = fastWins = calmWins = lightWins = 0; trying = false;
        ResetWindow(now);
        snprintf(why, sizeof(why), "%s", reason);
    }
    void Up(double now, double g)
    {
        if (now < noUpUntil) { noUpUntil = -1; upPause = 30; } // a lighter scene: the failed step says nothing about it
        upG = g; upFrom = cur; Change(cur - 1, now, "headroom: higher resolution");
    }
    void UpFailed(double now)
    {
        noUpUntil = now + upPause; upPause = upPause * 2 > 120 ? 120 : upPause * 2;
        failedG = upG; failedFrom = upFrom; lastUp = -1e9;
    }

    // Called once per frame. Returns true when the scale changed. busyMs: GPU work up to the end of the upscaler, given
    // only when gpuMs also holds waiting (Smooth Motion); -1 = not needed.
    bool Frame(double now, double target, double minS, double maxS, double startScale, double frameMs, double gpuMs, double busyMs = -1)
    {
        targetMs = target; minScale = minS < maxS ? minS : maxS; maxScale = maxS;
        const int hi = Highest(); int lo = Lowest();
        if (lo < hi) lo = hi;   // no step between the two limits (e.g. 60 and 65 %): the next one below the highest, and stay there
        if (cur < 0) {
            int s = Nearest(startScale);
            cur = s > lo ? lo : s < hi ? hi : s; lastChange = now; holdUntil = now + kHold; ResetWindow(now);
            snprintf(why, sizeof(why), "started at your quality level");
            return true;
        }
        if (cur > lo) { Change(lo, now, "lowest allowed render scale changed"); return true; }
        if (cur < hi) { Change(hi, now, "highest allowed render scale changed"); return true; }
        if (now < holdUntil) { ResetWindow(now); return false; }            // the change itself and its long frames
        if (frameMs > 0 && frameMs < 250) { sumF += frameMs; ++nF; }        // loading screens and pauses are not counted
        if (gpuMs > 0 && gpuMs < 250) { sumG += gpuMs; ++nG; }
        if (busyMs > 0 && busyMs < 250) { sumB += busyMs; ++nB; }
        if (now - winStart < kWin) return false;
        if (nF < 3) { ResetWindow(now); return false; }
        const double f = sumF / nF, g = nG ? sumG / nG : -1, b = nB ? sumB / nB : -1;
        lastF = f; lastG = g;
        ResetWindow(now);

        if (checking) {
            checking = false;
            if (f > checkBeforeMs * 0.97 && f > targetMs * 1.03) {
                noDownUntil = now + downPause;
                char r[128]; snprintf(r, sizeof(r), "a lower resolution did not raise the frame rate: not lowering for %.0f s", downPause);
                downPause = downPause * 2 > 600 ? 600 : downPause * 2;
                Change(checkFrom, now, r);
                return true;
            }
            downPause = 30;
        }
        if (trying) {
            trying = false;
            if (f > targetMs * 1.04) {
                UpFailed(now);
                Change(cur + 1, now, "below the target frame rate: lower resolution");
                return true;
            }
        }
        const bool slow = f > targetMs * 1.05 && (g < 0 || g > targetMs * 0.80);
        bool fast = false, calm = false;
        if (cur > hi) {
            const double ratio = steps[cur - 1] / steps[cur], grow = 1 + 0.75 * (ratio * ratio - 1); // next step up
            fast = b > 0 ? b * grow < targetMs * 0.85 && f <= targetMs * 1.05 : g > 0 ? g * grow < targetMs * 0.95 && f <= targetMs * 1.05 : f * grow < targetMs * 0.88;
            calm = b <= 0 && g > 0 && g < f * 0.97 && f <= targetMs * 1.03 && g * grow < targetMs * 0.95 * kReadsTooMuch;
        }
        if (lastUp > -1e8 && now - lastUp > 60) upPause = 30;   // the last step up held
        slowWins = slow ? slowWins + 1 : 0;
        fastWins = fast ? fastWins + 1 : 0;
        calmWins = calm ? calmWins + 1 : 0;
        lightWins = cur == failedFrom && g > 0 && g < failedG * 0.92 ? lightWins + 1 : 0;
        if (slowWins >= 3 && cur < lo && now >= noDownUntil && now - lastChange >= kMinGap) {
            if (now - lastUp < 10) UpFailed(now);
            checking = true; checkBeforeMs = f; checkFrom = cur;
            Change(cur + 1, now, "below the target frame rate: lower resolution");
            return true;
        }
        // full size is by far the largest set of render targets (the longest frames when it comes and goes): 10 s
        const int need = steps[cur > 0 ? cur - 1 : 0] > 0.99 ? 20 : 6;
        const bool may = cur > hi && now - lastChange >= kMinGap;
        if (may && fastWins >= need && (now >= noUpUntil || lightWins >= need)) { Up(now, g); return true; }
        if (may && calmWins >= 20 && (now >= noUpUntil || lightWins >= 20)) { Up(now, g); trying = true; holdUntil = now + kTryHold; return true; }
        return false;
    }
};

// The steps whose render size an upscaler accepts (DLSS: a range of sizes per feature). Compares the sizes the engine
// really gets (rounded as in hook.cpp RenderScaleTick), so a step exactly at the end of the range counts as inside.
// False: no step fits.
inline bool AutoResRange(unsigned outW, unsigned outH, unsigned minW, unsigned minH, unsigned maxW, unsigned maxH, double* lo, double* hi)
{
    auto size = [](unsigned full, double s) { return s >= 0.999 ? full : (unsigned)(int)(full * s + 0.5) & ~1u; };
    const AutoResCtl c; bool any = false;
    for (double s : c.steps) { // from large to small
        const unsigned w = size(outW, s), h = size(outH, s);
        if (w < minW || w > maxW || h < minH || h > maxH) continue;
        if (!any) *hi = s;
        *lo = s; any = true;
    }
    return any;
}

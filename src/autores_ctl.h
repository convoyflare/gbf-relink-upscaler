// Automatic resolution: the decision logic only (no Windows or D3D calls), so test\autores_sim.cpp can drive it with
// made-up frame times. autores.cpp feeds it the frame interval and the GPU time of each frame.
//
// The game reallocates all of its render targets when the render size changes (the upscaler's input textures change
// size with every quality level: relink_hook.log of the capture with every level), and the frame of a change takes longer.
// So the size moves between a few fixed steps, at most once every few seconds, and only on a clear, lasting signal:
//   All of it by the frame times without the longest tenth: no resolution helps against single long frames, and in the game
//   they made it take back steps that had helped.
//   down: the frame rate stays below the target and the GPU is busy for most of the frame (1.5 s). As far at once as the
//         GPU time asks for, up to four steps: a sudden heavy fight at full size that needs 58 % took 8 to 11 s step by step;
//         if the frames are not faster in 1.5 s after it, the step is undone and further steps down pause (CPU-limited, or the
//         game's own frame cap): 30 s, doubling up to 10 minutes. Slower than before it is something else: the scene got heavier
//         meanwhile, that says nothing. The pause ends early when it says nothing about the new
//         situation: the frames take a quarter longer than when the step brought nothing, or the target was held for
//         30 s in between (seen in the game: another program slowed it down, and later nothing reacted for minutes), or the
//         old size turns out clearly slower than the lower one just was (once), or the GPU fills the frame now and did
//         not then, or does so with clearly more work (then the processor was the brake, now the GPU is: this stayed too slow
//         for minutes in random scenes), or for 5 s with another frame time than the one that nothing changed.
//         Exactly the same frame time at the next try: another limit holds it (the game's own, the driver's), 10 minutes.
//         A new target (menu, frame generation switched on or off) ends every pause.
//         The GPU time measured inside the frame cannot tell a slow processor from a slow GPU, it holds the waiting for the
//         processor (seen in the game with one processor thread: 49 of 49 ms, and the size went down to 42 % for nothing, because
//         such frames change by themselves and look like a gain). So Windows is asked how busy the GPU was. Idle for more than
//         15 % of the time: the processor is the brake. One step is still tried after 10 s, and only stays if it brings most of
//         what a slow GPU would gain. If that happens twice in a row, Windows is wrong about this system and is not asked any more;
//   up:   the predicted GPU time of the next step still fits in 95 % of the target (3 s; 10 s for full size). Prediction: the GPU time
//         grows by 75 % of the pixel ratio (part of a frame, e.g. the upscaler's output work, does not grow with the
//         render size; the full ratio kept the size one step too low in test\autores_sim.cpp).
//         Below the target frame rate it goes up too when the GPU would need less than 75 % of the target: then something
//         else holds the frame rate (the processor, another limit), and a low resolution only costs sharpness; with the answer from
//         Windows: as long as the GPU would still be idle for a quarter of the time.
//         Not with Smooth Motion, whose GPU time cannot tell;
//         with NVIDIA Smooth Motion the frame's GPU time also holds the wait for the screen, so it always looks full
//         (measured in the game): then only the work up to the end of the upscaler counts, against 85 % of the target;
//         a step up followed by a step down within 10 s pauses that step up: 30 s, doubling up to 2 minutes, back to
//         30 s once a step up has held for a minute (no swinging back and forth). From further down it still goes up to
//         where it came from: that size had held.
#pragma once
#include <cmath>
#include <cstdio>

struct AutoResCtl {
    static constexpr int kSteps = 8;
    const double steps[kSteps] = { 1.0, 0.85, 0.75, 2.0 / 3.0, 0.58, 0.5, 0.42, 1.0 / 3.0 };
    static constexpr double kWin = 0.5, kHold = 1.5, kMinGap = 3.0;

    int cur = -1;                         // index into steps; -1 = not started
    double targetMs = 1000.0 / 60.0, minScale = 0.5, maxScale = 1.0;
    // half-second window
    struct Win {
        float v[256]{}; int n = 0;
        void Add(double x) { if (n < 256) v[n++] = (float)x; }
        void Clear() { n = 0; }
        // the average without the longest tenth (at least one)
        double Mean()
        {
            if (!n) return -1;
            const int keep = n > 1 ? n - (n + 9) / 10 : 1;
            for (int i = n - 1; i >= keep; --i) { int m = 0; for (int k = 1; k <= i; ++k) if (v[k] > v[m]) m = k; const float t = v[i]; v[i] = v[m]; v[m] = t; }
            double s = 0; for (int i = 0; i < keep; ++i) s += v[i];
            return s / keep;
        }
    } wF, wG, wB;                         // frame times, GPU times, GPU work up to the end of the upscaler
    double winStart = -1, sumShare = 0; int nShare = 0;
    bool checkIdle = false; int proof = 0; // the last step down was tried although the GPU had time to spare; how often in a row that helped after all
    int slowWins = 0, fastWins = 0;
    double lastChange = -1e9, holdUntil = -1, noDownUntil = -1, noUpUntil = -1, lastUp = -1e9, downPause = 30, upPause = 30;
    double upG = 0, failedG = 0; int upFrom = -1, failedFrom = -1, lightWins = 0; // the GPU time and the step before the last step up, and before the last one that did not hold
    bool checking = false; double checkBeforeMs = 0, checkBest = 0; int checkFrom = -1, checkWins = 0;
    double undoneAt = -1e9; bool again = false;   // the last step down that was taken back, and that it was tried again at once
    double checkBeforeG = 0, stuckG = 0, stuckShare = 1; int otherWins = 0; // the GPU time before the step down, and before the last one that was taken back; its share of the frame then
    double stuckMs = 0; int worseWins = 0, heldWins = 0; // the frame time a step down did not change; half-seconds clearly slower than that; on the target
    // On the target, but by the GPU time read the next higher step would not fit. Below a frame limit the card clocks down
    // and waits for commands in between, so that time reads up to a third too long (seen in the game: 15.5 ms read, about
    // 12 needed). So the step is tried: too slow right after it means back again, then a pause until the next try (30, 60,
    // 120 s), which ends early when the scene has become clearly lighter.
    static constexpr double kTryHold = 1.0, kReadsTooMuch = 1.35;
    bool trying = false; int calmWins = 0;
    double lastF = 0, lastG = -1, lastBusy = -1, lastW = -1; // last window's averages (for the log and the status line)
    char why[128] = "starting";

    double Scale() const { return cur >= 0 ? steps[cur] : 1.0; }
    int Lowest() const { int i = 0; while (i + 1 < kSteps && steps[i + 1] >= minScale - 0.005) ++i; return i; } // largest index allowed; the menu has whole percents: 67 % = 2/3
    int Highest() const { int i = kSteps - 1; while (i > 0 && steps[i - 1] <= maxScale + 1e-3) --i; return i; } // smallest index allowed
    int Nearest(double s) const { int b = 0; for (int i = 1; i < kSteps; ++i) if ((steps[i] - s) * (steps[i] - s) < (steps[b] - s) * (steps[b] - s)) b = i; return b; }

    void ResetWindow(double now) { winStart = now; wF.Clear(); wG.Clear(); wB.Clear(); sumShare = 0; nShare = 0; }
    void Fresh() // another target or upscaler: what was tried before says nothing about it
    {
        noDownUntil = noUpUntil = -1; downPause = upPause = 30; stuckMs = stuckG = 0; failedFrom = -1; checking = trying = again = false; undoneAt = -1e9;
        slowWins = fastWins = calmWins = lightWins = worseWins = otherWins = heldWins = 0;
    }
    void Stop() { Fresh(); cur = -1; snprintf(why, sizeof(why), "off"); }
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
        if (now < noUpUntil && cur == failedFrom) { noUpUntil = -1; upPause = 30; } // a lighter scene: the failed step says nothing about it
        upG = g; upFrom = cur; Change(cur - 1, now, "headroom: higher resolution");
    }
    void UpFailed(double now)
    {
        noUpUntil = now + upPause; upPause = upPause * 2 > 120 ? 120 : upPause * 2;
        failedG = upG; failedFrom = upFrom; lastUp = -1e9;
    }

    // The step to go down to: the next one, or further when that one would not do. The GPU time falls by 85 % of the pixel ratio
    // here (what makes a scene heavy is mostly work per pixel): rather one step too few than one too many. busyMs as in Frame.
    int Lower(double frameMs, double gpuMs, double busyMs, int lo) const
    {
        const double work = busyMs > 0 ? busyMs : gpuMs > 0 && gpuMs < frameMs ? gpuMs : gpuMs > 0 ? frameMs : 0, room = busyMs > 0 ? targetMs * 0.85 : targetMs;
        int to = cur + 1;
        while (work > 0 && to < lo && to < cur + 4) {
            const double r = steps[to] / steps[cur];
            if (work * (1 + 0.85 * (r * r - 1)) <= room) break;
            ++to;
        }
        return to;
    }

    // Called once per frame (frameMs 0: no upscaler ran in it, it does not count). Returns true when the scale changed. busyMs: GPU work up to the end of the upscaler, given
    // only when gpuMs also holds waiting (Smooth Motion); -1 = not needed. share: how busy the GPU was since the last value, all programs together (0..1; -1 = not known).
    bool Frame(double now, double target, double minS, double maxS, double startScale, double frameMs, double gpuMs, double busyMs = -1, double share = -1)
    {
        if (target < targetMs * 0.98 || target > targetMs * 1.02) Fresh();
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
        if (frameMs > 0 && frameMs < 250) wF.Add(frameMs);                  // loading screens and pauses are not counted
        if (gpuMs > 0 && gpuMs < 250) wG.Add(gpuMs);
        if (busyMs > 0 && busyMs < 250) wB.Add(busyMs);
        if (share >= 0) { sumShare += share < 1 ? share : 1; ++nShare; }
        if (now - winStart < kWin) return false;
        if (wF.n < 3) { ResetWindow(now); return false; }
        const double f = wF.Mean(), g = wG.Mean(), b = wB.Mean(), busy = nShare && proof < 2 ? sumShare / nShare : -1;
        const bool idle = busy >= 0 && busy < 0.85;                         // the GPU had time to spare
        const double w = busy >= 0 && (g < 0 || busy * f < g) ? busy * f : g; // its work per frame: the time measured inside the frame holds waiting too
        lastF = f; lastG = g;
        ResetWindow(now);
        lastBusy = busy; lastW = w;

        if (checking) {
            if (f < checkBest) checkBest = f;
            const double k = steps[cur] / steps[checkFrom], hoped = checkBeforeMs * (1 + 0.85 * (k * k - 1)); // with the GPU as the brake
            const bool helped = f <= targetMs * 1.03 || f <= (checkIdle ? checkBeforeMs - 0.6 * (checkBeforeMs - (hoped > targetMs ? hoped : targetMs)) : checkBeforeMs * 0.97);
            if (!helped && ++checkWins < 3) return false;                   // three half-seconds before it counts as useless
            checking = false;
            if (checkIdle) proof = helped ? proof + 1 : 0;
            if (!helped && (checkIdle || checkBest <= checkBeforeMs * 1.05)) {
                if (f > stuckMs * 0.99 && f < stuckMs * 1.01) downPause = 600;
                noDownUntil = now + downPause; stuckMs = f; stuckG = checkBeforeG; stuckShare = checkBeforeG / checkBeforeMs; worseWins = heldWins = otherWins = 0; undoneAt = now;
                char r[128]; snprintf(r, sizeof(r), "a lower resolution did not raise the frame rate: not lowering for %.0f s", downPause);
                downPause = downPause * 2 > 600 ? 600 : downPause * 2;
                Change(checkFrom, now, r); lastUp = -1e9;               // taking it back is no step up
                return true;
            }
            downPause = 30; noDownUntil = -1; if (helped) again = false;    // it helped (or the scene got heavier): the next one may follow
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
            fast = b > 0 ? b * grow < targetMs * 0.85 && f <= targetMs * 1.05 : w > 0 ? w * grow < targetMs * 0.95 && f <= targetMs * 1.05 : f * grow < targetMs * 0.88;
            fast = fast || (b <= 0 && w > 0 && w * grow < targetMs * 0.75) || (f > targetMs * 1.05 && idle && !proof && busy * grow < 0.75);
            calm = b <= 0 && w > 0 && w < f * 0.97 && f <= targetMs * 1.03 && w * grow < targetMs * 0.95 * kReadsTooMuch;
        }
        if (lastUp > -1e8 && now - lastUp > 60) upPause = 30;   // the last step up held
        slowWins = slow ? slowWins + 1 : 0;
        const bool back = !again && now - undoneAt < 6;                     // the old size again, right after the lower one
        const bool full = b <= 0 && stuckG > 0 && g > f * 0.93 && !idle;    // the GPU fills the frame
        const bool gpuNow = full && (g > stuckG * 1.15 || stuckShare < 0.85);
        otherWins = slow && ((full && (f > stuckMs * 1.06 || f < stuckMs * 0.94)) || f > stuckMs * 1.25) ? otherWins + 1 : 0;
        worseWins = slow && !idle && (gpuNow || f > stuckMs * (back ? 1.08 : 1.25)) ? worseWins + 1 : 0;
        heldWins = f <= targetMs * 1.03 ? heldWins + 1 : 0;
        if (heldWins >= 60) { noDownUntil = -1; downPause = 30; }
        fastWins = fast ? fastWins + 1 : 0;
        calmWins = calm ? calmWins + 1 : 0;
        lightWins = cur == failedFrom && w > 0 && w < failedG * 0.92 ? lightWins + 1 : 0;
        if (slowWins >= (idle && !proof ? 20 : 3) && cur < lo && (now >= noDownUntil || worseWins >= 3 || otherWins >= 10) && now - lastChange >= kMinGap) {
            if (now - lastUp < 10) UpFailed(now);
            if (now < noDownUntil && back) again = true;
            checking = true; checkBeforeMs = f; checkBeforeG = g; checkFrom = cur; checkWins = 0; checkBest = 1e9; checkIdle = idle;
            Change(idle ? cur + 1 : Lower(f, w, b, lo), now, "below the target frame rate: lower resolution");
            return true;
        }
        // full size is by far the largest set of render targets (the longest frames when it comes and goes): 10 s
        const int need = steps[cur > 0 ? cur - 1 : 0] > 0.99 ? 20 : 6;
        const bool may = cur > hi && now - lastChange >= kMinGap;
        const bool free = now >= noUpUntil || cur > failedFrom;             // further down than where a step up did not hold: up to there it may go
        if (may && fastWins >= need && (free || lightWins >= need)) { Up(now, w); return true; }
        if (may && calmWins >= 20 && (free || lightWins >= 20)) { Up(now, w); trying = true; holdUntil = now + kTryHold; return true; }
        return false;
    }
};

// One side of the picture at a render scale, as the engine gets it (hook.cpp RenderScaleTick). Even sizes. XeSS rounds up:
// Intel's minimum input for each XeSS setting equals its optimal size (2259 x 1271 for Quality at 4K, 1707 x 960 for Ultra
// Quality at 1440p), so rounding down left the size 1 pixel short and XeSS fell back to a lower setting. DLSS, FSR and the
// game's TAA keep their sizes (round to nearest, then down to even).
inline int RenderPx(int full, double s, bool up)
{
    if (s >= 0.999) return full;
    const double v = full * s; const int e = up ? ((int)ceil(v - 1e-6) + 1) & ~1 : (int)(v + 0.5) & ~1;
    return e < full ? e : full;
}

// The steps whose render size an upscaler accepts (DLSS: a range of sizes per feature, XeSS: per quality setting; `up` as in
// RenderPx). Compares the sizes the engine really gets, so a step exactly at the end of the range counts as inside.
// False: no step fits.
inline bool AutoResRange(unsigned outW, unsigned outH, unsigned minW, unsigned minH, unsigned maxW, unsigned maxH, double* lo, double* hi, bool up = false)
{
    const AutoResCtl c; bool any = false;
    for (double s : c.steps) { // from large to small
        const unsigned w = (unsigned)RenderPx((int)outW, s, up), h = (unsigned)RenderPx((int)outH, s, up);
        if (w < minW || w > maxW || h < minH || h > maxH) continue;
        if (!any) *hi = s;
        *lo = s; any = true;
    }
    return any;
}

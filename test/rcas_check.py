# DLSS sharpening check for run_latency: compares the fake game's upscaled frames with sharpening off (dir_off) and on
# (dir_on, at pct) against a NumPy reference of the mod's RCAS filter applied to the "off" frames.
# Passes when every frame matches the reference within 1/255 (DLSS is deterministic for identical input), the image is
# sharper (mean absolute luma Laplacian up by more than 5%), alpha is unchanged and the image is not black.
# Usage: python -I rcas_check.py <dir_off> <dir_on> <pct>      (frames: 640x640 RGBA8 .raw files from JIT_OUT)
#        python -I rcas_check.py <dir_off> <dir_on> <still pct> <moving pct> <speed>   "Sharpening while moving": the whole
#        picture moves at <speed> pixels per frame (1080 lines); strength as in src/motionsharp.cpp. A 6th argument
#        <column>: only the crop's columns from there on move, the ones before it stand still
#        --stray <n>: up to n pixels per frame may differ. For built-in FSR (100 of 409600): identical runs without any
#        sharpening already differ a little in a few pixels (measured; cause not known), and sharpening enlarges that.
import os, sys
from concurrent.futures import ThreadPoolExecutor
import numpy as np

def load(p):
    return np.fromfile(p, np.uint8).reshape(640, 640, 4).astype(np.float64) / 255.0

def strength(pct):
    return 0.0 if pct <= 0 else 2.0 ** -(2.0 - 2.0 * pct / 100.0)

def rcas(img, s):
    e = img[..., :3]
    P = np.pad(e, ((1, 1), (1, 1), (0, 0)), mode='edge')
    b, h, d, f = P[:-2, 1:-1], P[2:, 1:-1], P[1:-1, :-2], P[1:-1, 2:]
    mn = np.minimum(np.minimum(b, d), np.minimum(f, h))
    mx = np.maximum(np.maximum(b, d), np.maximum(f, h))
    hit_min = np.minimum(mn, e) / np.maximum(4 * mx, 1e-5)
    hit_max = (1 - np.maximum(mx, e)) / np.minimum(4 * mn - 4, -1e-5)
    l3 = np.maximum(-hit_min, hit_max)
    lobe = np.maximum(-0.1875, np.minimum(l3.max(axis=2), 0.0))[..., None] * s
    return np.clip((lobe * (b + d + f + h) + e) / (4 * lobe + 1), 0, 1)

def sharpness(x):
    y = x[..., :3] @ [0.299, 0.587, 0.114]
    return np.abs(4 * y[1:-1, 1:-1] - y[:-2, 1:-1] - y[2:, 1:-1] - y[1:-1, :-2] - y[1:-1, 2:]).mean()

def main():
    allowed = 0
    if '--stray' in sys.argv:
        k = sys.argv.index('--stray'); allowed = int(sys.argv[k + 1]); del sys.argv[k:k + 2]
    d_off, d_on, pct = sys.argv[1], sys.argv[2], float(sys.argv[3])
    s_want, what = strength(pct), 'sharpening %d%%' % pct
    if len(sys.argv) > 5:
        t = min(max((float(sys.argv[5]) - 0.5) / 5.5, 0.0), 1.0)
        s_want += (strength(float(sys.argv[4])) - s_want) * t
        if len(sys.argv) > 6:
            s_want = np.where(np.arange(640) >= int(sys.argv[6]), s_want, strength(pct))[None, :, None]
        what = 'sharpening %d%% still / %s%% moving at %s px (strength %.3f .. %.3f)' % (pct, sys.argv[4], sys.argv[5], np.min(s_want), np.max(s_want))
    names = sorted(n for n in os.listdir(d_off) if n.endswith('.raw'))
    if not names or sorted(n for n in os.listdir(d_on) if n.endswith('.raw')) != names:
        print('  FAIL: frame sets missing or different'); return 1
    worst, stray, ratios, ok = 0.0, 0, [], True
    def frame(n):
        a, s = load(os.path.join(d_off, n)), load(os.path.join(d_on, n))
        # the crop's outer ring has neighbours outside the crop: compare the interior only
        diff = np.abs(rcas(a, s_want)[1:-1, 1:-1] - s[1:-1, 1:-1, :3]).max(axis=2) * 255
        return (n, diff.max(), int((diff > 1.0).sum()), sharpness(s) / max(sharpness(a), 1e-9),
                np.array_equal(a[..., 3], s[..., 3]), s[..., :3].mean() < 0.02)
    with ThreadPoolExecutor(4) as pool: # NumPy releases the interpreter lock
        for n, w, c, ratio, alpha, black in pool.map(frame, names):
            worst = max(worst, w); stray = max(stray, c); ratios.append(ratio)
            if not alpha: print('  FAIL: alpha changed in', n); ok = False
            if black: print('  FAIL: sharpened image is black in', n); ok = False
    r = float(np.mean(ratios))
    print('  %s: %d frames, max |gpu - reference| %.2f/255, sharpness x%.2f' % (what, len(names), worst, r))
    if stray: print('  pixels off by more than 1/255: at most %d in a frame' % stray)
    if stray > allowed: print('  FAIL: differs from the reference filter'); ok = False
    if np.min(s_want) > 0 and r < 1.05: print('  FAIL: not sharper than with sharpening off'); ok = False
    return 0 if ok else 1

if __name__ == '__main__':
    sys.exit(main())

# Upscaler image check for run_latency: compares the fake game's upscaled frames (fake_game "jit" mode, 960x540 ->
# 1920x1080, centre crop 640x640 saved by JIT_OUT) with the exact supersampled image of its test pattern (PSPattern in
# test\fake_game.cpp, evaluated without jitter, 8x8 samples per output pixel).
# Prints the PSNR of the last frame and the best whole-image shift found within +-1 output pixel in 1/4 steps: a correct
# jitter / motion convention gives a high PSNR at zero shift; a wrong jitter sign blurs the image and lowers the PSNR.
# Usage: python -I jit_psnr.py <frames_dir> [min_psnr_db] [any-shift]
#        exit 1 if PSNR (at zero shift, or at the best shift with any-shift) < min_psnr_db, or the best shift is not 0
#        (any-shift: the shift is only reported)
import os, sys
from concurrent.futures import ThreadPoolExecutor
import numpy as np

RW, RH, OW, OH, CROP = 960, 540, 1920, 1080, 640

def pattern(qx, qy):
    rr = np.hypot(qx - 480, qy - 270)
    ln = np.mod(qx + qy, 23.0) < 2.0
    ring = np.mod(rr, 31.0) < 1.5
    c = np.where(ln, 230 / 255, np.where(ring, 180 / 255, (40 + qx * 60 / 960) / 255))
    return np.stack([np.where(ln, 60 / 255, c), np.where(ring, 1.0, c), c], axis=-1)

def reference(dx=0.0, dy=0.0, n=8):
    x0, y0 = (OW - CROP) // 2, (OH - CROP) // 2
    X, Y = np.meshgrid(np.arange(CROP, dtype=np.float64) + x0 + dx, np.arange(CROP, dtype=np.float64) + y0 + dy)
    acc = np.zeros((CROP, CROP, 3))
    for i in range(n):
        for j in range(n):
            acc += pattern((X + (i + 0.5) / n) * RW / OW, (Y + (j + 0.5) / n) * RH / OH)
    return acc / (n * n)

def psnr(a, b):
    m = ((a - b) ** 2).mean()
    return 99.0 if m <= 0 else 10 * np.log10(1.0 / m)

def main():
    d = sys.argv[1]
    lim = float(sys.argv[2]) if len(sys.argv) > 2 else 0.0
    names = sorted(n for n in os.listdir(d) if n.endswith('.raw'))
    if not names:
        print('  FAIL: no frames in', d); return 1
    img = np.fromfile(os.path.join(d, names[-1]), np.uint8).reshape(CROP, CROP, 4)[..., :3].astype(np.float64) / 255
    if img.max() - img.min() < 0.1:
        print('  FAIL: flat image'); return 1
    best = None
    shifts = [(dx, dy) for dy in np.arange(-1, 1.01, 0.25) for dx in np.arange(-1, 1.01, 0.25)]
    with ThreadPoolExecutor(4) as pool: # NumPy releases the interpreter lock; the results do not depend on the order
        for (dx, dy), p in zip(shifts, pool.map(lambda s: psnr(img[8:-8, 8:-8], reference(s[0], s[1], 4)[8:-8, 8:-8]), shifts)):
            if best is None or p > best[0]: best = (p, dx, dy)
    p0 = psnr(img[8:-8, 8:-8], reference()[8:-8, 8:-8])
    print('  %s: PSNR %.2f dB at zero shift; best %.2f dB at shift (%+.2f, %+.2f) px' % (names[-1], p0, best[0], best[1], best[2]))
    anyShift = len(sys.argv) > 3 and sys.argv[3] == 'any-shift'
    ok = best[0] >= lim if anyShift else p0 >= lim and abs(best[1]) < 0.01 and abs(best[2]) < 0.01
    if not ok: print('  FAIL: below %.1f dB or not aligned' % lim)
    return 0 if ok else 1

if __name__ == '__main__':
    sys.exit(main())

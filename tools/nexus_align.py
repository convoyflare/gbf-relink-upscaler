"""nexus_align.py - local registration of F8 captures (the camera drifts slightly between the shots of one F8 run).

find_shift(ref, img, box): where the content of ref's box (x, y, w, h) sits in img, by phase correlation on
grayscale, refined twice. Returns (dx, dy, peak): img box = (x + dx, y + dy, w, h). peak (0..1) is the match
quality; below ~0.08 the region changed (animation) rather than moved.
"""
import numpy as np
from PIL import Image


def gray(im):
    return np.asarray(im.convert('L'), np.float32)


def _phase(a, b):
    win = np.outer(np.hanning(a.shape[0]), np.hanning(a.shape[1])).astype(np.float32)
    A = np.fft.fft2((a - a.mean()) * win); B = np.fft.fft2((b - b.mean()) * win)
    R = A * np.conj(B); R /= np.abs(R) + 1e-6
    r = np.fft.ifft2(R).real
    py, px = np.unravel_index(np.argmax(r), r.shape)
    if py > a.shape[0] // 2: py -= a.shape[0]
    if px > a.shape[1] // 2: px -= a.shape[1]
    return -px, -py, float(r.max())


def find_shift(ref_g, img_g, box, max_shift=400):
    x, y, w, h = box
    H, W = img_g.shape
    a = ref_g[y:y + h, x:x + w]
    dx = dy = 0; peak = 0.0
    for _ in range(3):
        bx = min(max(x + dx, 0), W - w); by = min(max(y + dy, 0), H - h)
        b = img_g[by:by + h, bx:bx + w]
        sx, sy, peak = _phase(a, b)
        dx, dy = bx - x + sx, by - y + sy
        if abs(dx) > max_shift or abs(dy) > max_shift: return 0, 0, 0.0
        if sx == 0 and sy == 0: break
    return dx, dy, peak


if __name__ == '__main__':
    import sys
    ref = gray(Image.open(sys.argv[1]))
    others = [(p, gray(Image.open(p))) for p in sys.argv[2:]]
    H, W = ref.shape
    for gy in range(4):
        for gx in range(6):
            box = (gx * W // 6 + 64, gy * H // 4 + 64, 512, 384)
            row = ['(%4d,%4d)' % box[:2]]
            for p, g in others:
                dx, dy, pk = find_shift(ref, g, box)
                row.append('%+5d %+5d %.2f' % (dx, dy, pk))
            print('  '.join(row))

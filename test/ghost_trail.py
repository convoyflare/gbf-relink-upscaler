# Ghosting measurement for run_ghost.ps1. The fake game (jit mode, 960x540 -> 1920x1080) draws a white object that
# moves right by <speed> render px per frame and has NO motion vectors of its own (FAKE_GHOST=<speed>; a 48x48 solid
# square, or with FAKE_GHOST_SHAPE=glyph a 16x24 outline with 3 px strokes, about one digit). Optionally the background
# scrolls with correct motion vectors (FAKE_PAN=<px per frame>; the object then carries the background's motion).
# Each case runs twice, with the object ("obj") and without it ("ref"), same settings and frames; runs without the
# object are bit-identical, so any obj/ref difference is caused by the object.
# JIT_OUT saves the last 24 frames as a full-width strip, output rows 432..599 (render rows 216..299.5).
#
# Columns of the object's rows, per captured frame, are sorted by AGE = frames since the object's trailing edge left
# them. Only columns the trailing edge really swept after the camera cut at frame 120 are used, and a 4 render px band
# ahead of the leading edge is left out (edge blur, not trail). Reported (mean absolute RGB difference, 0..255):
#   far      - obj vs ref in rows above the object: a whole-picture change caused by the object being there at all
#   age a-b  - obj vs ref in the object's rows, columns aged a..b frames (the trail), with (n) column-frames per bucket
#   inside   - solid square only: 255 - its inside (8 output px in from each edge), i.e. how white it stays
#   unstable - ref run, rows above the object: change from one frame to the next after undoing the pan (temporal
#              instability / shimmer of the background; on a still background FSR sees no shading change at all)
# Usage: python -I ghost_trail.py <speed> <frames> <shape solid|glyph> <pan> <name>=<obj_dir>,<ref_dir> [...]
import os, sys
import numpy as np

OW, ROW0, ROWS = 1920, 432, 168           # strip: output rows 432..599
LOOP, X_END, OBJ_Y = 1000.0, 880.0, 246   # fake_game.cpp: loop length, object x on the last frame, object top row
CUT = 120                                  # camera cut (history reset) in the fake game
AGES = ((1, 2), (3, 5), (6, 10), (11, 20), (21, 40), (41, 80), (81, 160))

def load(d):
    out = {}
    for n in sorted(os.listdir(d)):
        if n.startswith('jt_') and n.endswith('.raw'):
            a = np.fromfile(os.path.join(d, n), np.uint8)
            if a.size != ROWS * OW * 4:
                raise SystemExit(f'  FAIL: {n} in {d} is not a full-width strip (old fake_game.exe?)')
            out[int(n[3:6])] = a.reshape(ROWS, OW, 4)[..., :3].astype(np.float64)
    return out

def measure(speed, frames, shape, pan, objd, refd):
    w, h = (16, 24) if shape == 'glyph' else (48, 48)
    obj, ref = load(objd), load(refd)
    common = sorted(set(obj) & set(ref))
    if len(common) < 8:
        raise SystemExit(f'  FAIL: only {len(common)} matching frames in {objd} / {refd}')
    y0, y1 = 2 * OBJ_Y - ROW0 + 2, 2 * (OBJ_Y + h) - ROW0 - 2    # object rows in the strip, 2 output px inset
    xc = (np.arange(OW) + 0.5) / 2.0                             # render x of each output column
    sums, cnt = np.zeros(len(AGES)), np.zeros(len(AGES))
    lo, hi = np.full(len(AGES), np.inf), np.full(len(AGES), -np.inf)
    far, inside = [], []
    for f in common:
        x = X_END - ((speed * (frames - 1 - f)) % LOOP)            # render x of the object's left edge this frame
        d = np.abs(obj[f] - ref[f])
        far.append(d[:2 * OBJ_Y - ROW0 - 12].mean())
        col = d[y0:y1].mean(axis=(0, 2))
        lead = xc - (x + w)                                        # render px ahead of the leading edge
        swept = (xc < X_END) & (xc >= X_END - LOOP)                # columns the trailing edge passes on a full lap
        age = np.mod(x - xc, LOOP) / speed                         # frames since the left edge passed the column
        ok = swept & (np.mod(x - xc, LOOP) >= 1) & ~((lead >= 0) & (lead < 4)) & ~((xc >= x) & (xc < x + w))
        ok &= age <= (f - CUT - 5)                                 # swept after the history reset
        for i, (a, b) in enumerate(AGES):
            m = ok & (age >= a) & (age < b + 1)
            if m.any():
                sums[i] += col[m].sum(); cnt[i] += m.sum()
                lo[i] = min(lo[i], age[m].min()); hi[i] = max(hi[i], age[m].max())
        if shape == 'solid':
            c0, c1 = int(2 * x + 8), int(2 * (x + w) - 8)
            if c0 >= 0 and c1 <= OW:
                inside.append((255 - obj[f][y0 + 6:y1 - 6, c0:c1]).mean())
    sh = int(round(2 * pan))                                       # output px the background moves per frame
    rows = slice(0, 2 * OBJ_Y - ROW0 - 12)
    un = []
    for a, b in zip(common, common[1:]):
        if b != a + 1: continue
        A, B = ref[a][rows], ref[b][rows]
        un.append(np.abs(B[:, sh + 8:OW - 8] - A[:, 8:OW - 8 - sh]).mean())
    return dict(far=float(np.mean(far)), ages=[(s / c if c else float('nan'), int(c), l, u) for s, c, l, u in zip(sums, cnt, lo, hi)],
                inside=float(np.mean(inside)) if inside else float('nan'), unstable=float(np.mean(un)), frames=len(common))

def main():
    if len(sys.argv) < 6:
        print('usage: ghost_trail.py <speed> <frames> <solid|glyph> <pan> name=obj,ref ...'); return 2
    speed, frames, shape, pan = float(sys.argv[1]), int(sys.argv[2]), sys.argv[3], float(sys.argv[4])
    hdr = ''.join(f'{f"{a}-{b}":>8}' for a, b in AGES)
    print(f'  {"case":<18}{"far":>6} | trail by age (frames):{hdr} | {"inside":>6}{"unstable":>9}')
    rs = []
    for arg in sys.argv[5:]:
        name, dirs = arg.split('=', 1)
        objd, refd = dirs.split(',', 1)
        r = measure(speed, frames, shape, pan, objd, refd); rs.append(r)
        ages = ''.join('     n/a' if c < 50 else f'{v:>8.2f}' for v, c, _, _ in r['ages'])
        ins = '   n/a' if r['inside'] != r['inside'] else f'{r["inside"]:>6.2f}'
        print(f'  {name:<18}{r["far"]:>6.2f} | {"":>22}{ages} | {ins}{r["unstable"]:>9.2f}')
    if rs:  # coverage: same geometry for every case
        cov = ''.join('     n/a' if c < 50 else f'{f"{l:.0f}-{u:.0f}":>8}' for _, c, l, u in rs[0]['ages'])
        ns = ''.join(f'{c:>8}' for _, c, _, _ in rs[0]['ages'])
        print(f'  {"(ages measured)":<24} | {"":>22}{cov} |')
        print(f'  {"(column-frames)":<24} | {"":>22}{ns} |  buckets under 50 shown as n/a')
    return 0

if __name__ == '__main__':
    sys.exit(main())

# Compares two picture sequences of run_skip (640x640 RGBA crops, jt_<frame>.raw).
#   info      prints the largest difference; same: that must also be small (upscalers are not bit-exact between runs)
#   fallback  A = upscaled all the time, B = one frame made by the fallback: that frame must fit A's frame of the same
#             number better than any other one (an old picture would fit an older one), the frames before it must equal A
import os, sys
import numpy as np

kind, a, b = sys.argv[1:4]
def load(d):
    r = {}
    for f in sorted(os.listdir(d)):
        if f.endswith('.raw'): r[int(f[3:6])] = np.fromfile(os.path.join(d, f), np.uint8).reshape(640, 640, 4)[..., :3].astype(np.float32)
    return r
A, B = load(a), load(b)
if not A or A.keys() != B.keys(): print('  pictures missing'); sys.exit(1)
rms = {f: float(np.sqrt(np.mean((A[f] - B[f]) ** 2))) for f in A}
step = min(float(np.sqrt(np.mean((A[f] - A[f - 1]) ** 2))) for f in A if f - 1 in A)
if kind != 'fallback':
    worst = max(rms.values())
    print(f'  {len(A)} pictures, largest rms difference {worst:.3f} of 255, largest pixel difference {max(np.abs(A[f] - B[f]).max() for f in A):.0f} (one frame to the next: rms {step:.1f})')
    sys.exit(0 if kind == 'info' or worst < 0.5 else 1)
bad = [f for f in sorted(rms) if rms[f] > 0.5]
if not bad: print('  no fallback picture among the saved frames'); sys.exit(1)
f = bad[0]
fit = {g: float(np.sqrt(np.mean((A[g] - B[f]) ** 2))) for g in A}
best = min(fit, key=fit.get)
print(f'  frame {f} differs (rms {rms[f]:.1f}); it fits frame {best} best (next best {sorted(fit.values())[1]:.1f}); frames before it: rms {max([rms[g] for g in rms if g < f] or [0]):.3f}')
sys.exit(0 if best == f else 1)

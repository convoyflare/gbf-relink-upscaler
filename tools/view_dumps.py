"""Visualise relink_hook dumps: colour on top, motion vectors below, one image per frame.

usage: python view_dumps.py <relink_dumps dir> [out dir]
Motion colouring: olive = no motion, red/green = +x/+y, blue = magnitude.
"""
import sys, os, glob, re, struct
import numpy as np
from PIL import Image

DXGI = {10: ('f2', 4), 34: ('f2', 2), 26: ('r11g11b10', 1), 27: ('u1', 4), 28: ('u1', 4), 29: ('u1', 4),
        24: ('r10g10b10a2', 1), 41: ('f4', 1), 87: ('u1', 4)}


def load_dds(path):
    b = open(path, 'rb').read()
    h, w = struct.unpack_from('<II', b, 12)
    fmt = struct.unpack_from('<I', b, 128)[0]
    kind, ch = DXGI[fmt]
    raw = b[148:]
    if kind == 'r11g11b10':
        v = np.frombuffer(raw, np.uint32).reshape(h, w)
        def f(bits, mbits):
            e = (bits >> mbits) & 0x1f; m = bits & ((1 << mbits) - 1)
            return np.where(e == 0, m / (1 << mbits) * 2.0 ** -14, (1 + m / (1 << mbits)) * 2.0 ** (e.astype(np.int32) - 15))
        return fmt, np.stack([f(v & 0x7ff, 6), f((v >> 11) & 0x7ff, 6), f((v >> 22) & 0x3ff, 5)], -1).astype(np.float32)
    if kind == 'r10g10b10a2':
        v = np.frombuffer(raw, np.uint32).reshape(h, w)
        return fmt, np.stack([(v & 1023), (v >> 10) & 1023, (v >> 20) & 1023], -1) / 1023.0
    a = np.frombuffer(raw, np.dtype(kind)).reshape(h, w, ch).astype(np.float32)
    return fmt, a / 255.0 if kind == 'u1' else a


def to_rgb8(c):
    c = c[..., :3]
    if c.max() > 1.5:  # HDR -> simple Reinhard
        c = c / (1 + c)
    return (np.clip(c, 0, 1) * 255).astype(np.uint8)


def main():
    src = sys.argv[1]; out = sys.argv[2] if len(sys.argv) > 2 else src
    groups = {}
    for p in glob.glob(os.path.join(src, 'set*_f*_*.dds')):
        m = re.match(r'(set\d+_f\d+)_(motion|color)_t\d+\.dds', os.path.basename(p))
        if m: groups.setdefault(m.group(1), {})[m.group(2)] = p
    for key in sorted(groups):
        g = groups[key]
        if 'motion' not in g: continue
        _, mv = load_dds(g['motion'])
        mag = np.hypot(mv[..., 0], mv[..., 1])
        h, w = mag.shape
        print(f"{key}: motion x p1/p50/p99 = {np.percentile(mv[...,0],[1,50,99])}, "
              f"y = {np.percentile(mv[...,1],[1,50,99])}, moving px = {(mag > 1e-6).mean():.1%}, "
              f"max |v| = {mag.max():.5f} (~{mag.max()*w:.1f} px)")
        s = np.percentile(mag, 99.5) or 1.0
        viz = np.stack([0.5 + 0.5 * np.clip(mv[..., 0] / s, -1, 1), 0.5 + 0.5 * np.clip(mv[..., 1] / s, -1, 1),
                        np.clip(mag / s, 0, 1)], -1)
        tiles = [Image.fromarray((viz * 255).astype(np.uint8))]
        if 'color' in g:
            _, c = load_dds(g['color'])
            tiles.insert(0, Image.fromarray(to_rgb8(c)))
        tw, th = 1280, 720
        sheet = Image.new('RGB', (tw, th * len(tiles)))
        for i, t in enumerate(tiles): sheet.paste(t.resize((tw, th)), (0, th * i))
        dst = os.path.join(out, key + '_viz.jpg'); sheet.save(dst, quality=88); print('  ->', dst)


if __name__ == '__main__':
    main()

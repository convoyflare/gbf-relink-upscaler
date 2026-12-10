"""nexus_media.py - mod page images (NexusMods) from one set of F8 captures (4K PNGs, same frame, pixel-aligned:
check with nexus_align.py).

  python nexus_media.py <capture folder> <out folder>

Writes:
  00_banner_1920x480.jpg      page header: real capture, game's upscaling | DLSS cut, plain wordmark
  01_mod_off_vs_dlss.jpg      full frame: game default (native TAA) | DLSS Quality
  02-05_*.jpg                 detail panels: same regions from 3 captures side by side, 200 % nearest-neighbour
                              (every pixel shown is an output pixel; no sharpening, no resampling filter)
  06_dlss_quality_4k.jpg      the DLSS Quality capture itself, full 3840x2160, no overlay

Design rules: one typeface (Bahnschrift), flat dark plates, no gradients except one shade behind the banner text,
no glow, no rounded pills, captions state only what was measured (resolutions, zoom).
"""
import os, sys
from PIL import Image, ImageDraw, ImageFont

FONT = 'C:/Windows/Fonts/bahnschrift.ttf'
W, H = 1920, 1080
INK = (236, 238, 242)
DIM = (150, 156, 168)
PLATE = (14, 16, 20)
ACCENT = (232, 176, 64)   # one warm accent: thin rules only


def font(size, weight='SemiBold'):
    f = ImageFont.truetype(FONT, size)
    try: f.set_variation_by_name(weight)
    except Exception: pass
    return f


def plate_text(dr, xy, text, size=30, anchor='la', sub=None):
    """Label on a flat plate; optional smaller second line."""
    f = font(size); fs = font(int(size * 0.62), 'Regular')
    x, y = xy
    l, t, r, b = dr.textbbox((x, y), text, font=f, anchor=anchor)
    if sub:
        sl, st, sr, sb = dr.textbbox((l, b + 8), sub, font=fs)
        r = max(r, sr); b = sb
    dr.rectangle((l - 14, t - 10, r + 14, b + 12), fill=PLATE + (215,))
    dr.rectangle((l - 14, t - 10, l - 11, b + 12), fill=ACCENT + (255,))
    dr.text((x, y), text, font=f, fill=INK, anchor=anchor)
    if sub: dr.text((l, dr.textbbox((x, y), text, font=f, anchor=anchor)[3] + 8), sub, font=fs, fill=DIM)


def footer(img, text, h=46):
    dr = ImageDraw.Draw(img)
    dr.rectangle((0, img.height - h, img.width, img.height), fill=PLATE)
    dr.text((24, img.height - h // 2), text, font=font(21, 'Regular'), fill=DIM, anchor='lm')


def load(folder, name):
    return Image.open(os.path.join(folder, name + '.png')).convert('RGB')


def save(img, out, name, q=93):
    p = os.path.join(out, name)
    img.save(p, quality=q, subsampling=0, optimize=True)
    print('wrote', p, img.size, os.path.getsize(p) // 1024, 'KB')


def split_full(a, la, sa, b, lb, sb, note):
    A = a.resize((W, H), Image.LANCZOS); B = b.resize((W, H), Image.LANCZOS)
    img = A.copy(); img.paste(B.crop((W // 2, 0, W, H)), (W // 2, 0))
    ov = Image.new('RGBA', (W, H), (0, 0, 0, 0)); dr = ImageDraw.Draw(ov)
    dr.rectangle((W // 2 - 1, 0, W // 2, H), fill=(255, 255, 255, 235))
    plate_text(dr, (40, 34), la, sub=sa)
    plate_text(dr, (W // 2 + 40, 34), lb, sub=sb)
    img = Image.alpha_composite(img.convert('RGBA'), ov).convert('RGB')
    footer(img, note)
    return img


def detail(cols, regions, title, note, zoom=2):
    """cols: [(image, label, sublabel)], regions: [(x, y)] top-left in source pixels."""
    head, foot, gap = 64, 46, 6
    n, m = len(cols), len(regions)
    tw = (W - gap * (n + 1)) // n
    th = (H - head - foot - gap * (m + 1)) // m
    cw, ch = tw // zoom, th // zoom
    img = Image.new('RGB', (W, H), (8, 9, 12))
    dr = ImageDraw.Draw(img)
    dr.text((24, head // 2 + 2), title, font=font(30), fill=INK, anchor='lm')
    for r, (x, y) in enumerate(regions):
        for c, (src, _, _) in enumerate(cols):
            tile = src.crop((x, y, x + cw, y + ch)).resize((cw * zoom, ch * zoom), Image.NEAREST)
            img.paste(tile, (gap + c * (tw + gap), head + gap + r * (th + gap)))
    ov = Image.new('RGBA', img.size, (0, 0, 0, 0)); od = ImageDraw.Draw(ov)
    for c, (_, lab, sub) in enumerate(cols):
        plate_text(od, (gap + c * (tw + gap) + 24, head + gap + 20), lab, size=27, sub=sub)
    img = Image.alpha_composite(img.convert('RGBA'), ov).convert('RGB')
    footer(img, note)
    return img


TITLE = 'RELINK UPSCALER'   # mod name on the banner


def banner(left, right, size=(1920, 480), panel=640, origin=(1960, 1300)):
    """Flat text panel + a 1:1 crop of a real capture (no scaling: the difference stays visible), the game's own
    upscaling on the left half of the crop and DLSS on the right, one hard cut."""
    iw = size[0] - panel
    x0, y0 = origin
    L = left.crop((x0, y0, x0 + iw, y0 + size[1])); R = right.crop((x0, y0, x0 + iw, y0 + size[1]))
    img = Image.new('RGB', size, PLATE)
    img.paste(L, (panel, 0)); img.paste(R.crop((iw // 2, 0, iw, size[1])), (panel + iw // 2, 0))
    ov = Image.new('RGBA', size, (0, 0, 0, 0)); dr = ImageDraw.Draw(ov)
    cx = panel + iw // 2
    dr.rectangle((cx - 1, 0, cx, size[1]), fill=(255, 255, 255, 235))
    dr.rectangle((panel - 3, 0, panel - 1, size[1]), fill=ACCENT + (255,))
    dr.text((64, 158), TITLE, font=font(64, 'Bold'), fill=INK)
    dr.text((66, 246), 'NVIDIA DLSS  ·  AMD FSR', font=font(30, 'SemiBold'), fill=INK)
    dr.text((66, 290), 'for Granblue Fantasy: Relink', font=font(26, 'Regular'), fill=DIM)
    for x, text, anc in ((cx - 18, "GAME'S UPSCALING", 'rs'), (cx + 18, 'DLSS QUALITY', 'ls')):
        l, t, r, b = dr.textbbox((x, size[1] - 24), text, font=font(20), anchor=anc)
        dr.rectangle((l - 10, t - 7, r + 10, b + 8), fill=PLATE + (215,))
        dr.text((x, size[1] - 24), text, font=font(20), fill=INK, anchor=anc)
    return Image.alpha_composite(img.convert('RGBA'), ov).convert('RGB')


def main(src, out):
    os.makedirs(out, exist_ok=True)
    nat = load(src, '1_game_taa_native'); g67 = load(src, '2_game_upscaling_67_percent'); g33 = load(src, '2_game_upscaling_33_percent')
    dq = load(src, '3_dlss_quality'); dup = load(src, '3_dlss_ultra_performance')
    fq = load(src, '4_fsr_quality'); fup = load(src, '4_fsr_ultra_performance')
    R1 = [(1790, 880), (2200, 1395)]          # face / hair, carved gate ornaments
    R2 = [(470, 230), (700, 1830)]            # wrought-iron roof lattice, woven basket
    out4k = '4K output (3840 x 2160), same view, camera still'
    save(banner(g67, dq), out, '00_banner_1920x480.jpg')
    save(split_full(nat, 'MOD OFF', "Game default: native 4K, game's TAA", dq, 'DLSS QUALITY',
                    'Renders 2560 x 1440 (44 % of the pixels), DLSS rebuilds 4K',
                    out4k + '.  Downscaled to 1920 x 1080 for this page: see the detail images for full resolution.'), out, '01_mod_off_vs_dlss_quality.jpg')
    q = 'Renders 2560 x 1440'
    save(detail([(g67, "GAME'S UPSCALING", q), (fq, 'AMD FSR QUALITY', q), (dq, 'NVIDIA DLSS QUALITY', q)], R1,
                'Same render resolution, three upscalers', out4k + '.  Crops at 200 %, nearest neighbour: every pixel is a real output pixel.'),
         out, '02_same_resolution_face_ornaments.jpg')
    save(detail([(g67, "GAME'S UPSCALING", q), (fq, 'AMD FSR QUALITY', q), (dq, 'NVIDIA DLSS QUALITY', q)], R2,
                'Same render resolution, three upscalers', out4k + '.  Crops at 200 %, nearest neighbour: every pixel is a real output pixel.'),
         out, '03_same_resolution_lattice_basket.jpg')
    save(detail([(nat, 'MOD OFF: NATIVE 4K', "Game's TAA, renders 3840 x 2160"), (fq, 'AMD FSR QUALITY', q), (dq, 'NVIDIA DLSS QUALITY', q)], R1 + R2[:0],
                'Against the game at full native resolution', out4k + '.  Crops at 200 %, nearest neighbour.'),
         out, '04_vs_native_4k.jpg')
    u = 'Renders 1280 x 720'
    save(detail([(g33, "GAME'S UPSCALING 33 %", u), (fup, 'AMD FSR ULTRA PERF.', u), (dup, 'NVIDIA DLSS ULTRA PERF.', u)], R1,
                'Ultra Performance: 720p to 4K', out4k + '.  Crops at 200 %, nearest neighbour.'),
         out, '05_ultra_performance_720p_to_4k.jpg')
    save(dq, out, '06_dlss_quality_4k_full.jpg', q=92)


if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])

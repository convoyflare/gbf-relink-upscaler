"""Animated comparison (GIF + animated WebP) from the mod's 45 comparison screenshots (Ctrl + its screenshot key).

    python tools/compare_anim.py <relink_shots folder> <output file without extension> [options]

  --set presets    every DLSS model and preset at one level (--level, default quality)      [default]
  --set upscalers  game TAA, game upscaling, DLSS (--preset), FSR, XeSS at one level
  --set levels     one DLSS preset (--preset, default transformer_k) at every level
  --crop X Y W H   area of the 4K image to show (default: the whole image)
  --width N        output width in pixels (default 1280)
  --seconds S      time per image (default 1.5)

Each frame carries a small label (bottom left) naming the mode, so the cycle reads without a legend.
"""
import argparse
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, str(Path(__file__).parent))
import compare_viewer  # noqa: E402
from compare_viewer import PAT, PRESETS, describe  # noqa: E402

FONT = Path(r"C:\Windows\Fonts\seguisb.ttf")


def load(shots):
    out = {}
    for p in shots.glob("all__*.png"):
        m = PAT.match(p.stem)
        if m:
            up, level, pct, var = m.group(1), m.group(2), int(m.group(3)), m.group(4)
            out[(up, level, var)] = (p, describe(up, level, pct, var), pct)
    return out


def pick(found, a):
    if a.set == "presets":
        keys = [("dlss", a.level, v) for v in PRESETS]
    elif a.set == "levels":
        keys = [("dlss", lv, a.preset) for lv in ("native", "quality", "balanced", "performance", "ultra_performance")]
    else:
        keys = [("game", "native", "-"), ("game", a.level, "-"), ("dlss", a.level, a.preset), ("fsr", a.level, "-"), ("xess", a.level, "-")]
        keys = list(dict.fromkeys(keys))  # native level: game TAA once
    keys = [k for k in keys if k in found]
    if len(keys) < 2:
        sys.exit("fewer than two matching images: was the set taken with Ctrl + the screenshot key?")
    return [found[k] for k in keys]


def label(im, text, scale):
    d = ImageDraw.Draw(im)
    f = ImageFont.truetype(str(FONT), max(14, int(22 * scale)))
    pad = int(10 * scale)
    x0, y0, x1, y1 = d.textbbox((0, 0), text, font=f)
    w, h = x1 - x0 + 2 * pad, y1 - y0 + 2 * pad
    x, y = int(16 * scale), im.height - h - int(16 * scale)
    d.rounded_rectangle((x, y, x + w, y + h), radius=int(8 * scale), fill=(0, 0, 0, 190))
    d.text((x + pad - x0, y + pad - y0), text, font=f, fill=(240, 240, 240))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("shots", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--fsr", default="FSR", help='name for the FSR images, e.g. "FSR 3.1.4 (built-in)"')
    ap.add_argument("--set", choices=["presets", "upscalers", "levels"], default="presets")
    ap.add_argument("--level", default="quality")
    ap.add_argument("--preset", default="transformer_k")
    ap.add_argument("--crop", type=int, nargs=4, metavar=("X", "Y", "W", "H"))
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--seconds", type=float, default=1.5)
    a = ap.parse_args()
    compare_viewer.FSR_LABEL = compare_viewer.fsr_label(compare_viewer.read_index(a.shots)) or a.fsr

    frames = []
    for path, text, _ in pick(load(a.shots), a):
        im = Image.open(path).convert("RGB")
        if a.crop:
            x, y, w, h = a.crop
            im = im.crop((x, y, x + w, y + h))
        im = im.resize((a.width, round(im.height * a.width / im.width)), Image.LANCZOS)
        im = im.convert("RGBA")
        label(im, text, a.width / 1280)
        frames.append(im.convert("RGB"))
        print("frame:", text)

    ms = int(a.seconds * 1000)
    a.out.parent.mkdir(parents=True, exist_ok=True)
    webp = a.out.with_suffix(".webp")
    frames[0].save(webp, save_all=True, append_images=frames[1:], duration=ms, loop=0, quality=90, method=4)
    gif = a.out.with_suffix(".gif")
    pal = [f.quantize(colors=256, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.FLOYDSTEINBERG) for f in frames]
    pal[0].save(gif, save_all=True, append_images=pal[1:], duration=ms, loop=0, optimize=True)
    for p in (webp, gif):
        print(f"{p} ({p.stat().st_size // 1024} KB)")


if __name__ == "__main__":
    main()

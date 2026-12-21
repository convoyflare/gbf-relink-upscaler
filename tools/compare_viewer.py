"""Build the interactive comparison page from a Ctrl+F8 capture set.

    python tools/compare_viewer.py <relink_shots folder> <output folder> [--quality 90] [--title "..."]

Reads the images the mod's Ctrl+F8 key writes (all__<upscaler>__<level>__<render %>__<variant>.png), converts them
to WebP and writes a self-contained page (index.html + img/) that runs from any static host or straight from disk:
pick any two images, drag the divider between them, step or auto-play through every mode and preset, zoom to the pixel.
"""
import argparse
import html
import json
import re
import sys
from pathlib import Path

from PIL import Image

LEVELS = ["native", "quality", "balanced", "performance", "ultra_performance"]
LEVEL_NAME = {"native": "DLAA", "quality": "Quality", "balanced": "Balanced", "performance": "Performance",
              "ultra_performance": "Ultra Performance"}
FSR_NAME = dict(LEVEL_NAME, native="Native AA")
XESS_NAME = {"native": "Native AA", "quality": "Ultra Quality", "balanced": "Quality", "performance": "Balanced",
             "ultra_performance": "Ultra Performance"}  # Intel's names for the same render scales as FSR
PRESETS = ["transformer_k", "transformer_j", "transformer2_m", "transformer2_l", "cnn_e", "cnn_f"]
PRESET_NAME = {"cnn_e": "CNN E", "cnn_f": "CNN F", "transformer_k": "Transformer K", "transformer_j": "Transformer J",
               "transformer2_m": "Transformer 2 M", "transformer2_l": "Transformer 2 L"}
GROUP = {"game": "Game's own TAA", "dlss": "NVIDIA DLSS", "fsr": "FSR", "xess": "Intel XeSS"}
# name used for the FSR images: the log of the capture says which FSR ran ("FSR: backend built-in" or the AMD runtime)
FSR_LABEL = "FSR"
PAT = re.compile(r"^all__(game|dlss|fsr|xess)__([a-z_]+)__(\d+)__([a-z0-9_\-]+)$")


def describe(up, level, pct, var):
    if up == "game":
        return "Game TAA, native" if pct >= 100 else f"Game upscaling {pct}%"
    if up == "dlss":
        return f"DLSS {LEVEL_NAME[level]} · {PRESET_NAME.get(var, var)}"
    if up == "fsr":
        return f"{FSR_LABEL} {FSR_NAME[level]}"
    return f"XeSS {XESS_NAME[level]}"


def sort_key(e):
    up_order = ["game", "dlss", "fsr", "xess"].index(e["up"])
    lvl = -e["pct"] if e["up"] == "game" else LEVELS.index(e["level"])
    pre = PRESETS.index(e["var"]) if e["var"] in PRESETS else 0
    return (up_order, lvl, pre)


def read_index(shots):
    """all__index.txt, written by the mod's Ctrl+F8 since v20.4: per image the engine's render size and the upscaler's
    own status (DLSS model / preset, FSR version, XeSS setting). Returns {stem: (render [w, h], status)}."""
    p = shots / "all__index.txt"
    out = {}
    if not p.exists():
        return out
    for ln in p.read_text(encoding="utf-8", errors="replace").splitlines():
        parts = [x.strip() for x in ln.split(" | ")]
        m = re.match(r"engine renders (\d+) x (\d+) ->", parts[1]) if len(parts) == 3 else None
        if m and parts[0].startswith("all__"):
            out[parts[0].rsplit(".", 1)[0]] = ([int(m.group(1)), int(m.group(2))], parts[2])
    return out


def check_index(entries, index):
    """Stop if an image's file name says another DLSS preset than the one the mod reported as running."""
    bad = []
    for e in entries:
        st = index.get(e["stem"], (None, ""))[1]
        if e["up"] == "dlss":
            want = "preset " + e["var"][-1].upper()
            if want not in st:
                bad.append(f'{e["stem"]}: the mod reported "{st}"')
    if bad:
        sys.exit("DLSS preset does not match the file name:\n  " + "\n  ".join(bad))


def fsr_label(index):
    """'AMD FSR 3.1.6' (AMD's runtime) or 'FSR 3.1.4 (built-in)', from the mod's own status lines."""
    for stem, (_, st) in index.items():
        if "__fsr__" in stem:
            m = re.search(r"FSR active: .*\((\d+\.\d+\.\d+)", st)
            if m:
                return "AMD FSR " + m.group(1)
            if "built-in" in st:
                return "FSR 3.1.4 (built-in)"
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("shots", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--quality", type=int, default=90, help="WebP quality (default 90)")
    ap.add_argument("--title", default="Relink Upscaler: comparison")
    ap.add_argument("--sizes", type=Path, help="text file: <image name> <WxH> per line, the render size read from the capture's relink_hook.log; without it no render size is shown")
    ap.add_argument("--fsr", default="FSR", help='name for the FSR images, e.g. "FSR 3.1.4 (built-in)"')
    a = ap.parse_args()
    index = read_index(a.shots)
    global FSR_LABEL
    FSR_LABEL = fsr_label(index) or a.fsr

    entries = []
    for p in sorted(a.shots.glob("all__*.png")):
        m = PAT.match(p.stem)
        if not m:
            print("skipped (name not recognised):", p.name)
            continue
        up, level, pct, var = m.group(1), m.group(2), int(m.group(3)), m.group(4)
        if level not in LEVELS:
            print("skipped (level not recognised):", p.name)
            continue
        entries.append({"src": p, "stem": p.stem, "up": up, "level": level, "pct": pct, "var": var, "label": describe(up, level, pct, var)})
    if not entries:
        sys.exit("no all__*.png images found: capture them in the game with Ctrl+F8")
    entries.sort(key=sort_key)

    img_dir = a.out / "img"
    img_dir.mkdir(parents=True, exist_ok=True)
    size = None
    for e in entries:
        dst = img_dir / (e["src"].stem + ".webp")
        im = Image.open(e["src"]).convert("RGB")
        size = size or im.size
        if im.size != size:
            print(f"warning: {e['src'].name} is {im.size}, the others {size}")
        if not dst.exists() or dst.stat().st_mtime < e["src"].stat().st_mtime:
            im.save(dst, "WEBP", quality=a.quality, method=4)
        e["file"] = "img/" + dst.name
        print(f"{e['label']:40s} -> {dst.name} ({dst.stat().st_size // 1024} KB)")

    sizes = {}
    if a.sizes:
        for ln in a.sizes.read_text(encoding="utf-8").splitlines():
            if ln.strip() and not ln.startswith("#"):
                n, wh = ln.split()
                sizes[n] = [int(v) for v in wh.split("x")]

    if index:
        check_index(entries, index)
        print(f"all__index.txt: {len(index)} images, DLSS presets match the file names, FSR = {FSR_LABEL}")
        sizes.update({k: v[0] for k, v in index.items()})

    def render(e):  # measured only: never computed from the percentage (the engine rounds its own way)
        return sizes.get(e["stem"], None)
    data = [{"file": e["file"], "label": e["label"], "group": GROUP[e["up"]], "r": render(e)} for e in entries]
    page = PAGE.replace("__TITLE__", html.escape(a.title)).replace("__DATA__", json.dumps(data)) \
               .replace("__W__", str(size[0])).replace("__H__", str(size[1]))
    (a.out / "index.html").write_text(page, encoding="utf-8")
    print(f"{len(entries)} images -> {a.out / 'index.html'}")


PAGE = r"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>__TITLE__</title>
<style>
  :root { color-scheme: dark; --bg:#101216; --panel:#1a1d23; --line:#2c313a; --text:#e6e8eb; --dim:#9aa1ab; --accent:#e2b354; }
  * { box-sizing: border-box; }
  html, body { height:100%; }
  body { margin:0; display:flex; flex-direction:column; background:var(--bg); color:var(--text); font:15px/1.4 system-ui, "Segoe UI", sans-serif; }
  header { display:flex; flex-wrap:wrap; gap:10px 18px; align-items:center; padding:10px 14px; background:var(--panel); border-bottom:1px solid var(--line); }
  h1 { font-size:16px; margin:0 8px 0 0; font-weight:600; }
  .side { display:flex; align-items:center; gap:6px; }
  .side b { color:var(--dim); font-weight:500; }
  select, button { background:#252932; color:var(--text); border:1px solid var(--line); border-radius:6px; padding:6px 9px; font:inherit; }
  button { cursor:pointer; min-width:34px; }
  button:hover, select:hover { border-color:#4a5160; }
  button.on { background:var(--accent); color:#111; border-color:var(--accent); }
  .help { color:var(--dim); font-size:13px; margin-left:auto; }
  #stage { position:relative; overflow:hidden; flex:1; min-height:0; cursor:grab; user-select:none; touch-action:none; }
  #stage.drag { cursor:grabbing; }
  .layer { position:absolute; inset:0; }
  .layer img { position:absolute; left:0; top:0; transform-origin:0 0; image-rendering:auto; max-width:none; }
  .pix .layer img { image-rendering:pixelated; }
  #right { clip-path: inset(0 0 0 var(--split)); }
  #divider { position:absolute; top:0; bottom:0; left:var(--split); width:0; border-left:2px solid var(--accent); cursor:ew-resize; }
  #divider::after { content:"⇔"; position:absolute; top:50%; left:-17px; width:32px; height:32px; margin-top:-16px; border-radius:50%;
    background:var(--accent); color:#111; text-align:center; line-height:32px; font-size:18px; box-shadow:0 0 12px #0008; }
  #divider .grab { position:absolute; top:0; bottom:0; left:-14px; width:28px; }
  .tag { position:absolute; top:12px; padding:5px 10px; border-radius:6px; background:#000b; font-weight:600; pointer-events:none; }
  .tag small { display:block; font-weight:400; color:var(--dim); }
  #tagL { left:12px; } #tagR { right:12px; text-align:right; }
  #zoom { position:absolute; bottom:12px; right:12px; padding:4px 9px; border-radius:6px; background:#000b; color:var(--dim); font-size:13px; pointer-events:none; }
</style>
</head>
<body>
<header>
  <h1>__TITLE__</h1>
  <div class="side"><b>Left</b><select id="selL"></select><button id="prevL" title="Previous (Shift+Left)">◀</button><button id="nextL" title="Next (Shift+Right)">▶</button></div>
  <div class="side"><b>Right</b><select id="selR"></select><button id="prevR" title="Previous (Left arrow)">◀</button><button id="nextR" title="Next (Right arrow)">▶</button>
    <button id="play" title="Step through every image (Space)">▶ Play</button></div>
  <button id="fit" title="Whole image (0)">Fit</button><button id="one" title="Pixel for pixel (1)">1:1</button>
  <span class="help">Drag the ⇔ handle to compare · wheel to zoom · drag to pan</span>
</header>
<div id="stage" style="--split:50%">
  <div class="layer" id="left"><img id="imgL" alt=""></div>
  <div class="layer" id="right"><img id="imgR" alt=""></div>
  <div id="divider"><div class="grab"></div></div>
  <div class="tag" id="tagL"></div><div class="tag" id="tagR"></div>
  <div id="zoom"></div>
</div>
<script>
const DATA = __DATA__, W = __W__, H = __H__;
const $ = id => document.getElementById(id);
const stage = $("stage"), imgs = [$("imgL"), $("imgR")], sels = [$("selL"), $("selR")], tags = [$("tagL"), $("tagR")];
let view = { s: 1, x: 0, y: 0 }, split = 0.5, idx = [0, 0], timer = null;

for (const sel of sels) {
  let og = null;
  DATA.forEach((d, i) => {
    if (!og || og.label !== d.group) { og = document.createElement("optgroup"); og.label = d.group; sel.appendChild(og); }
    og.appendChild(new Option(d.label, i));
  });
}
const cache = {};
function preload(i) { i = (i + DATA.length) % DATA.length; if (!cache[i]) { cache[i] = new Image(); cache[i].src = DATA[i].file; } }
function show(side, i) {
  i = (i + DATA.length) % DATA.length; idx[side] = i; sels[side].value = i;
  imgs[side].src = DATA[i].file;
  const d = DATA[i];
  tags[side].innerHTML = d.label + (d.r ? "<small>renders " + d.r[0] + " x " + d.r[1] + (d.r[0] < W ? " → " + W + " x " + H : "") + "</small>" : "");
  preload(i + 1); preload(i - 1);
  const q = new URLSearchParams({ l: idx[0], r: idx[1] }); history.replaceState(null, "", "#" + q);
}
function apply() {
  for (const im of imgs) { im.style.width = W + "px"; im.style.transform = `translate(${view.x}px,${view.y}px) scale(${view.s})`; }
  stage.style.setProperty("--split", split * 100 + "%");
  stage.classList.toggle("pix", view.s >= 2);
  $("zoom").textContent = Math.round(view.s * 100) + "%";
}
function fit() {
  const r = stage.getBoundingClientRect(), s = Math.min(r.width / W, r.height / H);
  view = { s, x: (r.width - W * s) / 2, y: (r.height - H * s) / 2 }; apply();
}
function zoomAt(f, cx, cy) {
  const s = Math.min(16, Math.max(0.05, view.s * f)); f = s / view.s;
  view = { s, x: cx - (cx - view.x) * f, y: cy - (cy - view.y) * f }; apply();
}
function one() { const r = stage.getBoundingClientRect(); zoomAt(1 / view.s, r.width / 2, r.height / 2); }

stage.addEventListener("wheel", e => { e.preventDefault(); const r = stage.getBoundingClientRect(); zoomAt(e.deltaY < 0 ? 1.25 : 0.8, e.clientX - r.left, e.clientY - r.top); }, { passive: false });
let drag = null;
stage.addEventListener("pointerdown", e => {
  const r = stage.getBoundingClientRect(), onDiv = Math.abs(e.clientX - r.left - split * r.width) < 16;
  drag = { div: onDiv, x: e.clientX, y: e.clientY, vx: view.x, vy: view.y };
  stage.setPointerCapture(e.pointerId); if (!onDiv) stage.classList.add("drag");
});
stage.addEventListener("pointermove", e => {
  if (!drag) return;
  const r = stage.getBoundingClientRect();
  if (drag.div) split = Math.min(1, Math.max(0, (e.clientX - r.left) / r.width));
  else { view.x = drag.vx + e.clientX - drag.x; view.y = drag.vy + e.clientY - drag.y; }
  apply();
});
stage.addEventListener("pointerup", () => { drag = null; stage.classList.remove("drag"); });
stage.addEventListener("dblclick", fit);

sels.forEach((s, k) => s.addEventListener("change", () => show(k, +s.value)));
$("prevL").onclick = () => show(0, idx[0] - 1); $("nextL").onclick = () => show(0, idx[0] + 1);
$("prevR").onclick = () => show(1, idx[1] - 1); $("nextR").onclick = () => show(1, idx[1] + 1);
$("fit").onclick = fit; $("one").onclick = one;
function play(on) {
  clearInterval(timer); timer = on ? setInterval(() => show(1, idx[1] + 1), 1500) : null;
  $("play").classList.toggle("on", !!on); $("play").textContent = on ? "❚❚ Pause" : "▶ Play";
}
$("play").onclick = () => play(!timer);
addEventListener("keydown", e => {
  if (e.target.tagName === "SELECT") return;
  const side = e.shiftKey ? 0 : 1;
  if (e.key === "ArrowRight") show(side, idx[side] + 1);
  else if (e.key === "ArrowLeft") show(side, idx[side] - 1);
  else if (e.key === " ") { e.preventDefault(); play(!timer); }
  else if (e.key === "0") fit(); else if (e.key === "1") one(); else return;
});
addEventListener("resize", fit);

const q = new URLSearchParams(location.hash.slice(1));
const first = DATA.findIndex(d => d.label.startsWith("DLSS Quality"));
show(0, +(q.get("l") ?? 0)); show(1, +(q.get("r") ?? (first >= 0 ? first : 1)));
fit();
</script>
</body>
</html>
"""

if __name__ == "__main__":
    main()

"""Build the interactive comparison page from the mod's 45 comparison screenshots (Ctrl + its screenshot key).

    python tools/compare_viewer.py <relink_shots folder> <output folder> [--quality 90] [--title "..."]

Reads the images the mod writes then (all__<upscaler>__<level>__<render %>__<variant>.png), converts them
to WebP and writes a self-contained page (index.html + img/) that runs from any static host or straight from disk:
pick any two images (blue = left, orange = right) or a quick comparison, drag the divider between them, step or auto-play through every mode and preset, zoom to the pixel.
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
# NVIDIA's own wording (DLSS 4.5 announcement and FAQ): K / J = the DLSS 4 transformer, M / L = DLSS 4.5's 2nd gen transformer
MODEL_NOTE = {"cnn": "NVIDIA's older DLSS model", "transformer": "DLSS 4 model", "transformer2": "DLSS 4.5 model"}
# one-click pairs on the page (left, right); a pair whose images are missing from the set is left out
QUICK = [
    ("Game vs DLSS", "all__game__native__100__-", "all__dlss__quality__67__transformer_k"),
    ("Game upscaling vs DLSS", "all__game__performance__50__-", "all__dlss__performance__50__transformer2_m"),
    ("DLSS vs FSR", "all__dlss__quality__67__transformer_k", "all__fsr__quality__67__-"),
    ("DLSS vs XeSS", "all__dlss__quality__67__transformer_k", "all__xess__quality__67__-"),
    ("CNN vs Transformer", "all__dlss__ultra_performance__33__cnn_e", "all__dlss__ultra_performance__33__transformer_k"),
    ("Transformer vs Transformer 2", "all__dlss__ultra_performance__33__transformer_k", "all__dlss__ultra_performance__33__transformer2_l"),
]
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
    """all__index.txt, written by the mod since v20.4: per image the engine's render size and the upscaler's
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


def xess_note(e, index):
    """Intel's own setting, as the mod reported it: before v20.5 the menu's XeSS Quality could run Intel's Balanced."""
    if e["up"] != "xess":
        return ""
    m = re.search(r"XeSS [\d.]+, ([A-Za-z ]+)\)", index.get(e["stem"], (None, ""))[1])
    return f"Intel's setting: {m.group(1)}" if m else ""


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
        sys.exit("no all__*.png images found: take them in the game with Ctrl + the screenshot key")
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
    data = [{"file": e["file"], "label": e["label"], "group": GROUP[e["up"]], "r": render(e),
             "note": MODEL_NOTE.get(e["var"].rsplit("_", 1)[0], "") if e["up"] == "dlss" else xess_note(e, index)} for e in entries]
    pos = {e["stem"]: k for k, e in enumerate(entries)}
    quick = [{"name": n, "l": pos[l], "r": pos[r]} for n, l, r in QUICK if l in pos and r in pos]
    page = PAGE.replace("__TITLE__", html.escape(a.title)).replace("__DATA__", json.dumps(data)) \
               .replace("__QUICK__", json.dumps(quick)).replace("__W__", str(size[0])).replace("__H__", str(size[1]))
    (a.out / "index.html").write_text(page, encoding="utf-8")
    print(f"{len(entries)} images -> {a.out / 'index.html'}")


PAGE = r"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>__TITLE__</title>
<style>
  :root { color-scheme: dark; --bg:#101216; --panel:#1a1d23; --line:#2c313a; --text:#e6e8eb; --dim:#9aa1ab;
          --L:#4da3ff; --R:#ff8a3d; --Lbg:#4da3ff22; --Rbg:#ff8a3d22; }
  * { box-sizing: border-box; }
  html, body { height:100%; }
  body { margin:0; display:flex; flex-direction:column; background:var(--bg); color:var(--text); font:15px/1.4 system-ui, "Segoe UI", sans-serif; }
  header { display:flex; flex-wrap:wrap; gap:8px 12px; align-items:center; padding:8px 12px; background:var(--panel); border-bottom:1px solid var(--line); }
  h1 { font-size:16px; margin:0 6px 0 0; font-weight:600; }
  select, button { background:#252932; color:var(--text); border:1px solid var(--line); border-radius:6px; padding:6px 9px; font:inherit; }
  button { cursor:pointer; min-width:34px; }
  button:hover, select:hover { border-color:#4a5160; }
  button.on { background:var(--text); color:#111; }
  .side { display:flex; align-items:center; gap:6px; padding:4px 6px 4px 4px; border-radius:8px; border:2px solid; transition:box-shadow .2s, background .2s; }
  .side.L { border-color:var(--L); background:var(--Lbg); } .side.R { border-color:var(--R); background:var(--Rbg); }
  .side select { max-width:46vw; }
  .badge { font-weight:700; font-size:13px; padding:4px 8px; border-radius:5px; color:#111; white-space:nowrap; }
  .L .badge, .badge.L { background:var(--L); } .R .badge, .badge.R { background:var(--R); }
  .side.hot.L { box-shadow:0 0 0 3px var(--L); } .side.hot.R { box-shadow:0 0 0 3px var(--R); }
  .tools { display:flex; gap:6px; margin-left:auto; }
  #quick { display:flex; flex-wrap:wrap; gap:6px; align-items:center; padding:6px 12px; background:#15181d; border-bottom:1px solid var(--line); font-size:14px; }
  #quick > span { color:var(--dim); margin-right:4px; }
  #quick button { padding:4px 10px; border-radius:14px; font-size:13px; }
  #quick button.on { background:var(--text); color:#111; border-color:var(--text); }
  #stage { position:relative; overflow:hidden; flex:1; min-height:0; cursor:grab; user-select:none; touch-action:none; }
  #stage.drag { cursor:grabbing; }
  .layer { position:absolute; inset:0; }
  .layer img { position:absolute; left:0; top:0; transform-origin:0 0; image-rendering:auto; max-width:none; }
  .pix .layer img { image-rendering:pixelated; }
  #right { clip-path: inset(0 0 0 var(--split)); }
  .bar { position:absolute; top:0; height:5px; pointer-events:none; }
  #barL { left:0; width:var(--split); background:var(--L); } #barR { left:var(--split); right:0; background:var(--R); }
  #divider { position:absolute; top:0; bottom:0; left:var(--split); width:0; border-left:2px solid #fff; cursor:ew-resize; }
  #divider .knob { position:absolute; top:50%; left:-25px; width:48px; height:34px; margin-top:-17px; border-radius:17px; overflow:hidden;
    display:flex; box-shadow:0 0 0 2px #fff, 0 0 14px #000a; cursor:ew-resize; }
  #divider .knob span { flex:1; display:flex; align-items:center; justify-content:center; color:#111; font-size:14px; font-weight:700; }
  #divider .knob span:first-child { background:var(--L); } #divider .knob span:last-child { background:var(--R); }
  #divider .grab { position:absolute; top:0; bottom:0; left:-16px; width:32px; }
  .tag { position:absolute; top:14px; max-width:44%; padding:6px 11px 7px; border-radius:8px; background:#000c; font-weight:600; pointer-events:none;
    border:2px solid; transition:opacity .2s, transform .2s; }
  .tag .who { display:inline-block; font-size:12px; font-weight:700; padding:1px 7px; border-radius:4px; color:#111; margin-bottom:3px; }
  .tag small { display:block; font-weight:400; color:#c9ced6; }
  #tagL { left:12px; border-color:var(--L); } #tagL .who { background:var(--L); }
  #tagR { right:12px; text-align:right; border-color:var(--R); } #tagR .who { background:var(--R); }
  .tag.dim { opacity:.45; } .tag.hot { transform:scale(1.04); }
  .flash { animation: flash .7s ease-out; }
  @keyframes flash { 0% { box-shadow:0 0 0 0 #fff; } 100% { box-shadow:0 0 0 14px #fff0; } }
  #zoom { position:absolute; bottom:12px; right:12px; padding:4px 9px; border-radius:6px; background:#000b; color:var(--dim); font-size:13px; pointer-events:none; }
  #hint { position:absolute; left:50%; bottom:14px; transform:translateX(-50%); max-width:min(640px, 92%); padding:8px 14px; border-radius:8px;
    background:#000d; color:var(--text); font-size:14px; text-align:center; pointer-events:none; transition:opacity .6s; }
  #hint.gone { opacity:0; }
  #helpbox { position:fixed; inset:0; background:#000a; display:none; align-items:center; justify-content:center; z-index:9; }
  #helpbox.open { display:flex; }
  #helpbox > div { background:var(--panel); border:1px solid var(--line); border-radius:10px; padding:18px 22px; max-width:640px; max-height:86vh; overflow:auto; }
  #helpbox h2 { font-size:17px; margin:0 0 8px; } #helpbox h3 { font-size:15px; margin:14px 0 4px; }
  #helpbox ul { margin:4px 0; padding-left:20px; } #helpbox li { margin:3px 0; }
  #helpbox a { color:var(--L); }
  kbd { background:#2b2f37; border:1px solid #444a55; border-radius:4px; padding:0 5px; font-size:13px; }
</style>
</head>
<body>
<header>
  <h1>__TITLE__</h1>
  <div class="side L" id="sideL"><span class="badge">◀ LEFT</span><select id="selL" aria-label="Left image"></select><button id="prevL" title="Previous (Shift+Left arrow)">◀</button><button id="nextL" title="Next (Shift+Right arrow)">▶</button></div>
  <div class="side R" id="sideR"><span class="badge">RIGHT ▶</span><select id="selR" aria-label="Right image"></select><button id="prevR" title="Previous (Left arrow)">◀</button><button id="nextR" title="Next (Right arrow)">▶</button>
    <button id="play" title="Step the right side through every image (Space)">▶ Play</button></div>
  <div class="tools"><button id="fit" title="Whole image (0)">Fit</button><button id="one" title="Pixel for pixel (1)">1:1</button><button id="help" title="How to use, and what the names mean">? Help</button></div>
</header>
<nav id="quick"><span>Quick comparisons:</span></nav>
<div id="stage" style="--split:50%">
  <div class="layer" id="left"><img id="imgL" alt=""></div>
  <div class="layer" id="right"><img id="imgR" alt=""></div>
  <div class="bar" id="barL"></div><div class="bar" id="barR"></div>
  <div id="divider"><div class="grab"></div><div class="knob"><span>◀</span><span>▶</span></div></div>
  <div class="tag" id="tagL"></div><div class="tag" id="tagR"></div>
  <div id="zoom"></div>
  <div id="hint">The <b style="color:var(--L)">blue</b> side and the <b style="color:var(--R)">orange</b> side show two settings from the same moment. Drag the handle to slide between them · scroll to zoom · drag to move</div>
</div>
<div id="helpbox" role="dialog" aria-label="Help"><div>
  <h2>How to use</h2>
  <ul>
    <li>The <b style="color:var(--L)">blue (left)</b> and <b style="color:var(--R)">orange (right)</b> sides are two different settings, captured at exactly the same moment in the game. Pick each one in the boxes at the top, or click a <b>quick comparison</b>.</li>
    <li>Drag the round handle to slide the divider. Scroll (or pinch with two fingers) to zoom, up to the single pixel; drag the picture to move it; double-click or double-tap, or <kbd>0</kbd>, to see it whole; <kbd>1</kbd> for pixel for pixel.</li>
    <li><kbd>←</kbd> <kbd>→</kbd> step the right side, <kbd>Shift</kbd>+<kbd>←</kbd> <kbd>→</kbd> the left side, <kbd>Space</kbd> plays the right side through every image.</li>
  </ul>
  <h3>What the names mean</h3>
  <ul>
    <li><b>Game TAA, native</b>: the game's own anti-aliasing at the full screen size, no upscaling. <b>Game upscaling</b>: the game's own upscaler.</li>
    <li><b>renders W x H → 3840 x 2160</b>: the game draws a smaller picture (W x H) and the upscaler builds the full 4K picture from it. Fewer pixels drawn means more frames per second.</li>
    <li><b>DLSS models</b>: <b>CNN</b> is NVIDIA's older model, <b>Transformer</b> is the DLSS 4 model (presets K and J), <b>Transformer 2</b> the DLSS 4.5 model (presets M and L). The letters are NVIDIA's preset names.</li>
    <li><b>FSR</b> and <b>XeSS</b>: AMD's and Intel's upscalers; the label names the version that ran. Intel names its levels differently: compare the "renders" sizes to see which levels match.</li>
  </ul>
  <p>Every label is what the mod recorded while that image was taken. <a href="https://github.com/convoyflare/gbf-relink-upscaler-compare#readme">About these images</a> · <a href="https://www.nexusmods.com/granbluefantasyrelink/mods/909">The mod</a></p>
  <p><button id="closehelp">Close</button></p>
</div></div>
<script>
const DATA = __DATA__, QUICK = __QUICK__, W = __W__, H = __H__;
const $ = id => document.getElementById(id);
const stage = $("stage"), imgs = [$("imgL"), $("imgR")], sels = [$("selL"), $("selR")], tags = [$("tagL"), $("tagR")], sides = [$("sideL"), $("sideR")];
let view = { s: 1, x: 0, y: 0 }, split = 0.5, idx = [0, 0], timer = null;

for (const sel of sels) {
  let og = null;
  DATA.forEach((d, i) => {
    if (!og || og.label !== d.group) { og = document.createElement("optgroup"); og.label = d.group; sel.appendChild(og); }
    og.appendChild(new Option(d.label, i));
  });
}
const qbtns = QUICK.map(q => {
  const b = document.createElement("button"); b.textContent = q.name; b.title = DATA[q.l].label + "  vs  " + DATA[q.r].label;
  b.onclick = () => { play(false); show(0, q.l); show(1, q.r); };
  $("quick").appendChild(b); return b;
});
const cache = {};
function preload(i) { i = (i + DATA.length) % DATA.length; if (!cache[i]) { cache[i] = new Image(); cache[i].src = DATA[i].file; } }
function flash(el) { el.classList.remove("flash"); void el.offsetWidth; el.classList.add("flash"); }
function show(side, i) {
  i = (i + DATA.length) % DATA.length;
  const changed = idx[side] !== i || !imgs[side].src;
  idx[side] = i; sels[side].value = i;
  imgs[side].src = DATA[i].file;
  const d = DATA[i];
  tags[side].innerHTML = '<span class="who">' + (side ? "RIGHT ▶" : "◀ LEFT") + "</span><br>" + d.label +
    (d.note ? "<small>" + d.note + "</small>" : "") +
    (d.r ? "<small>renders " + d.r[0] + " x " + d.r[1] + (d.r[0] < W ? " → " + W + " x " + H : " (full size)") + "</small>" : "");
  if (changed) { flash(tags[side]); flash(sides[side]); }
  preload(i + 1); preload(i - 1);
  QUICK.forEach((q, k) => qbtns[k].classList.toggle("on", q.l === idx[0] && q.r === idx[1]));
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
function hot(side) {  // highlight the side under the pointer: its label, its box at the top
  [0, 1].forEach(k => { tags[k].classList.toggle("hot", k === side); tags[k].classList.toggle("dim", side !== null && k !== side); sides[k].classList.toggle("hot", k === side); });
}
const touch = matchMedia("(pointer: coarse)").matches;
if (touch) $("hint").innerHTML = 'The <b style="color:var(--L)">blue</b> side and the <b style="color:var(--R)">orange</b> side show two settings from the same moment. Drag the handle to slide between them · pinch to zoom · drag to move · double-tap to see it whole';
let hintTimer = setTimeout(() => $("hint").classList.add("gone"), 9000);
function hideHint() { clearTimeout(hintTimer); $("hint").classList.add("gone"); }

stage.addEventListener("wheel", e => { e.preventDefault(); hideHint(); const r = stage.getBoundingClientRect(); zoomAt(e.deltaY < 0 ? 1.25 : 0.8, e.clientX - r.left, e.clientY - r.top); }, { passive: false });
let drag = null, pinch = null;
const pts = new Map();  // active pointers (fingers): two fingers zoom and move the picture
function pinchState() {
  const [a, b] = [...pts.values()], r = stage.getBoundingClientRect();
  return { d: Math.hypot(a.x - b.x, a.y - b.y) || 1, mx: (a.x + b.x) / 2 - r.left, my: (a.y + b.y) / 2 - r.top };
}
stage.addEventListener("pointerdown", e => {
  hideHint();
  pts.set(e.pointerId, { x: e.clientX, y: e.clientY });
  try { stage.setPointerCapture(e.pointerId); } catch (_) {}
  if (pts.size === 2) { drag = null; pinch = { ...pinchState(), v: { ...view } }; return; }
  if (pts.size > 2) return;
  const r = stage.getBoundingClientRect(), grab = e.pointerType === "touch" ? 36 : 26;
  const onDiv = Math.abs(e.clientX - r.left - split * r.width) < grab;
  drag = { div: onDiv, x: e.clientX, y: e.clientY, vx: view.x, vy: view.y };
  if (!onDiv) stage.classList.add("drag");
});
stage.addEventListener("pointermove", e => {
  const r = stage.getBoundingClientRect();
  if (pts.has(e.pointerId)) pts.set(e.pointerId, { x: e.clientX, y: e.clientY });
  if (pinch && pts.size === 2) {
    const now = pinchState(), v = pinch.v, s = Math.min(16, Math.max(0.05, v.s * now.d / pinch.d)), f = s / v.s;
    view = { s, x: now.mx - (pinch.mx - v.x) * f, y: now.my - (pinch.my - v.y) * f }; apply(); return;
  }
  if (!drag) { if (e.pointerType === "mouse") hot(e.clientX - r.left < split * r.width ? 0 : 1); return; }
  if (drag.div) split = Math.min(1, Math.max(0, (e.clientX - r.left) / r.width));
  else { view.x = drag.vx + e.clientX - drag.x; view.y = drag.vy + e.clientY - drag.y; }
  apply();
});
function lift(e) {
  pts.delete(e.pointerId);
  if (pts.size < 2) pinch = null;
  if (pts.size === 0) { drag = null; stage.classList.remove("drag"); }
  else drag = null;  // a finger still down after a pinch: wait for a fresh touch, so the picture does not jump
}
stage.addEventListener("pointerup", lift); stage.addEventListener("pointercancel", lift);
stage.addEventListener("pointerleave", e => { if (!drag && e.pointerType === "mouse") hot(null); });
stage.addEventListener("dblclick", fit);

sels.forEach((s, k) => s.addEventListener("change", () => show(k, +s.value)));
$("prevL").onclick = () => show(0, idx[0] - 1); $("nextL").onclick = () => show(0, idx[0] + 1);
$("prevR").onclick = () => show(1, idx[1] - 1); $("nextR").onclick = () => show(1, idx[1] + 1);
$("fit").onclick = fit; $("one").onclick = one;
$("help").onclick = () => $("helpbox").classList.add("open");
$("closehelp").onclick = () => $("helpbox").classList.remove("open");
$("helpbox").onclick = e => { if (e.target === $("helpbox")) $("helpbox").classList.remove("open"); };
function play(on) {
  clearInterval(timer); timer = on ? setInterval(() => show(1, idx[1] + 1), 1500) : null;
  $("play").classList.toggle("on", !!on); $("play").textContent = on ? "❚❚ Pause" : "▶ Play";
}
$("play").onclick = () => play(!timer);
addEventListener("keydown", e => {
  if (e.key === "Escape") { $("helpbox").classList.remove("open"); return; }
  if (e.target.tagName === "SELECT") return;
  const side = e.shiftKey ? 0 : 1;
  if (e.key === "ArrowRight") show(side, idx[side] + 1);
  else if (e.key === "ArrowLeft") show(side, idx[side] - 1);
  else if (e.key === " ") { e.preventDefault(); play(!timer); }
  else if (e.key === "0") fit(); else if (e.key === "1") one(); else return;
});
addEventListener("resize", fit);

const q = new URLSearchParams(location.hash.slice(1));
const start = QUICK.length ? QUICK[0] : { l: 0, r: Math.min(1, DATA.length - 1) };
show(0, +(q.get("l") ?? start.l)); show(1, +(q.get("r") ?? start.r));
fit();
</script>
</body>
</html>
"""

if __name__ == "__main__":
    main()

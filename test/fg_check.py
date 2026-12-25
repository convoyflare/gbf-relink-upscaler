"""Judges frame generation (see test\\run_fg.cmd, which builds fg_scene.exe and starts this).
usage: fg_check.py <project folder> [self | on] [time] [heavy] [heavyon] [reflex] [hitch] [cpuon] [cpuoff] [quality] [panel] [freeze] [life] [break] [switch] [cost] [release]
self (default): generation stays off. Every measurement runs, and the judge is tested on itself: pictures made by a
     plain blend, a repeated picture, badly placed HUD text must be refused, a perfect one accepted.
on:  the mod's generation (ini switch in RELINK_FG_INI) against off.
Exit code 0: passed, 1: failed, 3: nothing failed but timing could not be judged because other programs were busy, 2: generation was asked for but no added picture was ever seen."""
import json, os, re, shutil, struct, subprocess, sys, time, zlib
import numpy as np

ROOT = sys.argv[1]
ARGS = sys.argv[2:]
RUN, SDK = os.environ.get('RELINK_FG_RUN') or os.path.join(ROOT, 'testrun_fg'), os.path.join(ROOT, '..', 'sdk')
ONLY = os.environ.get('RELINK_FG_ONLY') or ''   # break and switch parts: only the cases whose name matches
FG_INI = os.environ.get('RELINK_FG_INI') or 'framegen:mode=xefg'
KEEP = os.environ.get('RELINK_FG_KEEP') == '1'
KIND = re.search(r'mode=(\w+)', FG_INI).group(1); OTHER = {'xefg': 'dlssg', 'dlssg': 'fsrfg', 'fsrfg': 'xefg'}[KIND]   # the generator to judge, and another one
FILES = {'xefg': 'libxell.dll', 'dlssg': 'nvngx_dlssg.dll', 'fsrfg': 'amd_fidelityfx_framegeneration_dx12.dll'}   # a file each of them needs
CREATE_NO_WINDOW = 0x08000000
LAYER = 'RELINK_TEST_FG_LAYER=0' not in (os.environ.get('RELINK_FG_ENV') or '')   # pictures in a window over the game's; else the stand-in swapchain
fails, unsure, notes = [], [], []
sys.stdout.reconfigure(line_buffering=True)

# Limits. Picture scores: 0 = as good as the game's own upscaled frames, 1 = as bad as a plain blend of the two.
SCENE_OK, WORST_OK = 0.35, 0.60        # whole scene / worst 1 % of its 16x16 blocks
MOVING_OK = 0.35                       # damage numbers and name tag, same scale
STATIC_OK = 2.0                        # fixed HUD text: extra error in levels of 255 (blocks: 95 % point)
PANEL_OK = 0.35                        # the blurred scene behind the quest text, same scale as the scene
FREEZE_OK = 1.0                        # pictures added while the game repeats its last frame: difference to that frame, levels of 255
READY = (f'framegen:last={KIND}',)       # used before: it gets ready while the program starts
FG_NO_LIMIT = ('framegen:fps_limit=500',)  # the heavy scene: the card is the limit, not the mod
CAP = 59                                # not 60: the rhythm then drifts against the screen's, so the delay is an average over all phases
HEAVY = 20000                           # extra scene work that keeps an RTX 5070 Ti fully busy at 4K. Twice its frame rate must stay below every limit
                                        # (screen, NVIDIA "Max Frame Rate" 120): held by one, the card clocks down and its time reads too long
QUIET_GPU, QUIET_CPU = 10, 40            # % of the card / the processors used by other programs up to which timing counts
GPU_OK, HITCH_OK, LAG_FRAMES, HEAVY_LAG = 5.0, 5.0, 1.25, 1.1  # ms per game frame at 4K, % of overlong gaps, game frames of added delay (the last one: with the card fully busy; 1.2 before frames stopped waiting in line)
# GPU_OK: NVIDIA's guide gives 2.84 ms for one added picture at 4K on an RTX 5080; measured on the RTX 5070 Ti with the card
# fully busy, all copies included: 3.7 to 4.3 ms with NVIDIA's generator, 4.1 to 4.8 ms with Intel's (2026-12-22 and 23, depending on
# how fast the card runs without it). More means something got slower.
# HEAVY_LAG: 0.65 to 0.95 frames, 1.3 to 1.45 when frames wait in line for the card.
AFTER_SLOW = 7.0                        # ms: the frames after a 12 ms late one catch up by 15 % each, 6.4 ms on average over ten; measured 4.7 to 5.1
AFTER_STUTTER = 6.0                     # ms: after one of 40 ms, 1 to 2 measured; 12 when the next frames hurry and the driver's Max Frame Rate holds back every picture


def verdict(ok, text):
    print(f'  {"PASS" if ok else "FAIL"}: {text}')
    if not ok: fails.append(text)
    return ok


# ---------------------------------------------------------------- running a case
def place(src, d):
    """Puts a DLL into the folder of a run. With RELINK_FG_RUN (several runs, each in its own folder) the makers' DLLs, 330 MB, are hard links to one copy beside the folders."""
    name = os.path.basename(src); to = os.path.join(d, name)
    if os.path.exists(to): os.remove(to)                                     # never write into a file that other folders share
    if not os.environ.get('RELINK_FG_RUN') or name == 'dinput8.dll': shutil.copy2(src, to); return
    one = os.path.join(os.path.dirname(os.path.abspath(RUN)), 'dlls', name); now = os.stat(src)
    if not os.path.exists(one) or (os.stat(one).st_size, int(os.stat(one).st_mtime)) != (now.st_size, int(now.st_mtime)):
        os.makedirs(os.path.dirname(one), exist_ok=True); tmp = f'{one}.{os.getpid()}'; shutil.copy2(src, tmp)   # several runs may start at once
        try: os.replace(tmp, one)
        except OSError: os.replace(tmp, to); return                          # an older version is still in use: this run gets a copy of its own
    os.link(one, to)


def prepare(build):
    built = os.path.join(ROOT, 'testrun_fg', 'fg_scene.exe')
    own = os.path.join(RUN, 'fg_scene.exe')                                  # RELINK_FG_RUN: a folder of its own, with the newest test program
    if not os.path.exists(own) or not os.path.samefile(built, own) and os.path.getmtime(own) != os.path.getmtime(built): os.makedirs(RUN, exist_ok=True); shutil.copy2(built, own)
    d = RUN if build == 'dev' else os.path.join(RUN, build)                      # rel; rel_none: without any frame generation file, rel_one: without one that the chosen generator needs
    os.makedirs(d, exist_ok=True)
    src = os.path.join(ROOT, 'bin', 'dev' if build == 'dev' else '')
    for f in os.listdir(src):
        if f.lower().endswith('.dll'): place(os.path.join(src, f), d)
    for f in ('libxess_fg.dll', 'libxell.dll'):
        p = os.path.join(SDK, 'XeSS', 'bin', f)
        if os.path.exists(p) and not os.path.exists(os.path.join(d, f)): place(p, d)
    for f in {'rel_none': ('libxess_fg.dll', *FILES.values()), 'rel_one': (FILES[KIND],)}.get(build, ()): os.remove(os.path.join(d, f))
    if build != 'dev': shutil.copy(os.path.join(RUN, 'fg_scene.exe'), d)
    return d


def ini(on, more=()):
    s = {'upscaler': ['mode=' + (os.environ.get('RELINK_FG_UPSCALER') or 'dlss'), 'dlss_quality=performance'], 'xess': ['quality=performance'],
         'fsr': ['quality=performance'], 'latency': ['fps_limit=0', 'reflex=off']}
    for part in (FG_INI.split(';') if on else []) + list(more):
        sec, kv = part.split(':', 1); s[sec] = [x for x in s.get(sec, []) if x.split('=')[0] != kv.split('=')[0]] + [kv]   # a later value replaces an earlier one
    return ''.join(f'[{k}]\r\n' + ''.join(x + '\r\n' for x in v) for k, v in s.items())


def run(name, on=False, build='dev', env_add=None, no_results=False, more=(), **args):
    """Starts fg_scene.exe once; returns its results, or None after noting why it failed."""
    d = prepare(build); out = os.path.join(RUN, 'out_' + name)
    shutil.rmtree(out, ignore_errors=True); os.makedirs(out)
    open(os.path.join(d, 'relink_hook.ini'), 'w', newline='').write(ini(on, more))
    log = os.path.join(d, 'relink_hook.log')
    if os.path.exists(log): os.remove(log)
    if os.environ.get('RELINK_FG_FULL') == '1': args.setdefault('full', 1)
    env = {k: v for k, v in os.environ.items() if not k.startswith(('RELINK_TEST_', 'RELINK_HOOK_', 'FAKE_')) or k == 'FAKE_ADAPTER'}; env.update(env_add or {}); env.update(x.split('=', 1) for x in (os.environ.get('RELINK_FG_ENV') or '').split(';') if x)  # RELINK_FG_ENV: a developer switch for every case, NAME=value;...
    cmd = [os.path.join(d, 'fg_scene.exe')] + [f'{k}={v}' for k, v in args.items()] + ['out=' + out]
    p = subprocess.Popen(cmd, cwd=d, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=CREATE_NO_WINDOW | 0x80)  # high priority: less disturbed by other programs
    try: text = p.communicate(timeout=240)[0].decode('utf-8', 'replace')
    except subprocess.TimeoutExpired: p.kill(); text = p.communicate()[0].decode('utf-8', 'replace') + '\nTIMEOUT'
    open(os.path.join(out, 'program.txt'), 'w').write(text)
    lg = open(log, encoding='utf-8', errors='replace').read() if os.path.exists(log) else ''
    open(os.path.join(out, 'relink_hook.log'), 'w', encoding='utf-8').write(lg)
    why = []
    if p.returncode: why.append(f'exit code {p.returncode & 0xFFFFFFFF:#x}: ' + ' | '.join(text.strip().splitlines()[-2:]))
    if 'exception 0x' in lg: why.append('exception in relink_hook.log')
    if '[game exited normally]' not in lg: why.append('no clean end in relink_hook.log')
    f = os.path.join(out, args['mode'] + '.json')
    j = json.load(open(f)) if os.path.exists(f) and not p.returncode else {}
    if args['mode'] != 'selfcap' and not no_results and not j: why.append('no results')
    if why: print(f'  FAIL: {name}: ' + '; '.join(why)); fails.append(name); return None
    j['dir'], j['log'], j['text'], j['name'] = out, lg, text, name
    return j


# ---------------------------------------------------------------- presents, spacing, delay
def pictures(j):
    """Every present in order: (start ms, swap chain, count, api, moment, kind). moment: 2 per game frame; kind: real / added / repeat"""
    fr, pr = j['frames'], j['presents']; real = [p[6] for p in pr]; seen, out = -1, []
    best = {}
    for p in pr: best[p[6]] = min(best.get(p[6], 255), p[12])
    real = [r if r >= 0 and p[12] <= best[r] + 0.004 else -1 for r, p in zip(real, pr)]  # in a slow scene an added picture can come close to a real one
    nxt = [None] * (len(pr) + 1)                                             # next real frame that is new, seen from each present
    for i in range(len(pr) - 1, -1, -1): nxt[i] = i if real[i] >= 0 and (i == 0 or real[i] > max(real[:i][-8:] + [-1])) else nxt[i + 1]
    i = 0
    while i < len(pr):
        p = pr[i]
        if real[i] > seen: seen = real[i]; out.append((p[0], p[2], p[3], p[4], fr[seen][0], 'real')); i += 1; continue
        k = nxt[i] if nxt[i] is not None else len(pr); n = k - i               # pictures between two real ones share the gap evenly
        for q in range(n):
            a = pr[i + q]; m0 = fr[seen][0] if seen >= 0 else 0; m1 = fr[real[k]][0] if k < len(pr) else m0 + j['step']
            kind = 'repeat' if real[i + q] >= 0 else 'added'
            out.append((a[0], a[2], a[3], a[4], m0 if kind == 'repeat' else m0 + (m1 - m0) * (q + 1) / (n + 1), kind))
        i = k
    return out


def timing(j):
    f0, f1 = j['measure']; fr = j['frames']; ta, tb = fr[f0][1], fr[f1 - 1][1]; secs = (tb - ta) / 1000
    pics = pictures(j); inp = {f[0]: f[1] for f in fr}
    hz = j['screen']['hz']; at = {}
    for sc, pc, pr, sr, t in j['shown']: at.setdefault((sc, pc), t - ((sr - pr) & 0xFFFFFFFF) * 1000 / hz if ((sr - pr) & 0xFFFFFFFF) < 1000 else t)
    win = [p for p in pics if ta <= p[0] < tb]
    shown = sorted((at[p[1], p[2]], p[4], p[5]) for p in pics if (p[1], p[2]) in at and ta <= at[p[1], p[2]] < tb)
    if len(shown) < 20: return None
    t = np.array([s[0] for s in shown]); m = np.array([s[1] for s in shown], float); gap = np.diff(t)
    per = (tb - ta) / (f1 - 1 - f0)                                         # ms per game frame
    step = np.diff(m) / j['step'] * per                                      # how far the scene moved between two pictures, as time
    lag = [at[p[1], p[2]] - inp[p[4]] for p in win if p[5] == 'real' and (p[1], p[2]) in at]
    return dict(game_fps=1000 / per, presents=len(win) / secs, shown=len(shown) / secs, added=sum(p[5] == 'added' for p in win) / secs, repeats=sum(p[5] == 'repeat' for p in win) / secs,
                shown_added=sum(s[2] == 'added' for s in shown) / secs, dropped=100 * sum((p[1], p[2]) not in at for p in win) / len(win), median=float(np.median(gap)), p99=float(np.percentile(gap, 99)),
                hitch=100 * float(np.mean(gap > 1.6 * np.mean(gap))), judder=float(np.sqrt(np.mean((gap - step) ** 2))), lag=float(np.mean(lag)) if lag else float('nan'), lag95=float(np.percentile(lag, 95)) if lag else float('nan'),
                gpu=j['gpu_ms_per_frame'] if j['gpu_ok'] else float('nan'), busy=j['gpu_busy_percent'], others=j['others_busy_percent'], cpu=j['others_cpu_percent'], apis={p[3] for p in win}, per=per)


def show_timing(label, t):
    print(f'  {label:<34} game {t["game_fps"]:6.1f}/s | shown {t["shown"]:6.1f}/s ({t["shown_added"]:.1f} added) of {t["presents"]:.1f} presented, never shown {t["dropped"]:.1f} % | gap median {t["median"]:.2f} ms, 99 % {t["p99"]:.2f},'
          f' overlong {t["hitch"]:.1f} % | motion unevenness {t["judder"]:.2f} ms | input to picture {t["lag"]:.1f} ms on average (95 %: {t["lag95"]:.1f}) | GPU {t["gpu"]:.2f} ms per game frame, {t["busy"]:.0f} % busy, other programs {t["others"]:.0f} % (processor {t["cpu"]:.0f} %) | D3D{"/".join(map(str, sorted(t["apis"])))}')


wait_left = float(os.environ.get('RELINK_FG_WAIT') or 240)                    # seconds spent waiting for a free PC, all cases together


def quiet():
    """Waits until other programs leave the PC alone: shown pictures go through the desktop, which stalls with it."""
    global wait_left
    while wait_left > 0:
        t = time.time(); v = subprocess.run([os.path.join(prepare('dev'), 'fg_scene.exe'), 'mode=busy'], cwd=RUN, stdin=subprocess.DEVNULL, capture_output=True, text=True, creationflags=CREATE_NO_WINDOW).stdout.split()
        if len(v) < 2 or float(v[-2]) < QUIET_GPU and float(v[-1]) < QUIET_CPU: return
        wait_left -= time.time() - t


def calm(*ts): return all(t['others'] < QUIET_GPU and t['cpu'] < QUIET_CPU for t in ts)


def fair_timing(ons):
    """Off, a reference (the test program adds evenly timed pictures itself: the best this screen shows right now), then the
    case to judge. Complaints only count when the PC was free during the runs; up to 3 tries.
    Returns the results, the complaints, and whether they can be relied on."""
    for k in range(3):
        res = []
        for c in (('time_off', f'off, game at {CAP}', dict(cap=CAP)), ('time_reference', 'reference: evenly added pictures', dict(cap=CAP, sim='perfect')), ons): quiet(); res.append(time_case(*c[:-1], **c[-1]))
        (jo, off), (_, ref), (j, on) = res
        if not off or not on or not ref: return jo, off, ref, j, on, ['no result'], True
        w, free = judge_time(off, on, ref), calm(off, on, ref)
        if not w or free and k or k == 2 or on['added'] < 5: break
        print('  repeated, because: ' + '; '.join(w) + ('' if free else ' (other programs were busy)'))
    return jo, off, ref, j, on, w, free


def timing_verdict(w, free, text):
    if w and not free: unsure.append(text); print(f'  UNCERTAIN: {text}: {"; ".join(w)}, but other programs were busy; run it again on an idle PC'); return
    verdict(not w, text + (': ' + '; '.join(w) if w else ''))


def size(default): return dict(zip('wh', (os.environ.get('RELINK_FG_SIZE') or default).split('x')))


def at_limit(t):
    """The lowest limit for shown pictures that the mod wrote to its log (screen, NVIDIA Max Frame Rate), or None"""
    m = re.search(r'display (\d+) Hz(?:, NVIDIA Max Frame Rate (\d+))?', t.get('log') or ''); return min(int(x) for x in m.groups() if x) if m else None


def time_case(name, label, on=False, build='dev', more=(), **a):
    j = run(name, on, build, mode='time', more=more, **{'warm': 6, **size('3840x2160'), **a})   # warm: over the game's window it comes a few seconds after the start
    if not j: return None, None
    t = timing(j)
    if not t: verdict(False, f'{name}: too few pictures seen on the screen (frame statistics {j["stats_hr"]:#x})'); return j, None
    t['log'] = j['log']; show_timing(label, t)
    if not calm(t): notes.append(f'{name}: other programs were busy (graphics card {t["others"]:.0f} %, processor {t["cpu"]:.0f} %), its timing is less certain')
    return j, t


def after_hitch(j):
    """Single slow frames in an even stream: how far the pictures of the ten frames after one are off their even spacing, and how much later than the others they come (ms)."""
    fr, (f0, f1) = j['frames'], j['measure']; per = float(np.median(np.diff([f[1] for f in fr[f0:f1]])))
    pics = pictures(j); real = {p[4]: p[0] for p in pics if p[5] == 'real'}; add = {}
    for a, b in zip(pics, pics[1:]):
        if a[5] == 'added' and b[5] == 'real': add[b[4]] = a[0]
    slow = [i for i in range(f0, f1) if fr[i][2] - fr[i][1] > np.median([f[2] - f[1] for f in fr[f0:f1]]) + 6]; near, far = [], []
    for i in range(f0, f1):
        m = fr[i][0]; d = min((i - s for s in slow if s <= i), default=99)
        if m in real and m in add and d: (near if d <= 10 else far).append((abs(real[m] - add[m] - per / 2), real[m] - fr[i][1]))
    if len(slow) < 3 or len(near) < 20 or len(far) < 20: return None
    n, f = np.array(near).mean(0), np.array(far).mean(0); return dict(n=len(slow), off=n[0], off_else=f[0], late=n[1] - f[1])


# ---------------------------------------------------------------- picture quality
def grow(mask, r):
    for ax in (0, 1):
        out = mask.copy()
        for k in range(1, r + 1):
            a = [slice(None)] * 2; b = [slice(None)] * 2; a[ax], b[ax] = slice(k, None), slice(None, -k)
            out[tuple(a)] |= mask[tuple(b)]; out[tuple(b)] |= mask[tuple(a)]
        mask = out
    return mask


def blocks(e, mask, part, n=16):
    """Mean error of every n x n block at least <part> of which counts."""
    h, w = e.shape[0] // n * n, e.shape[1] // n * n
    s = lambda x: x[:h, :w].reshape(h // n, n, w // n, n).sum((1, 3))
    c = s(mask.astype(np.float32)); v = s(e * mask); ok = c >= part * n * n
    return v[ok] / c[ok]


class Pictures:
    def __init__(s, j): s.j, s.W, s.H = j, j['w'], j['h']
    def raw(s, name): return np.fromfile(os.path.join(s.j['dir'], name + '.raw'), np.uint8).reshape(s.H, s.W, 4)
    def full(s, i):
        a, f = s.raw(f'p{i:03d}'), s.j['full_fmt'][i]
        if f == 24: v = a.view(np.uint32)[..., 0]; return np.stack([(v >> k & 1023) for k in (0, 10, 20)], 2).astype(np.float32) * (255 / 1023)
        return (a[..., 2::-1] if f == 87 else a[..., :3]).astype(np.float32)
    def scene(s, m): return s.raw(f's{m:05d}')[..., :3].astype(np.float32)
    def hud(s, m): return s.raw(f'h{m:05d}' if m is not None else 'hstatic').astype(np.float32)


def over(scene, *huds):
    for h in huds: scene = scene * (1 - h[..., 3:] / 255) + h[..., :3]
    return scene


def panel(t, rect):
    """The scene t the way the game shows it behind its quest text, see PSPanel in fg_scene.cpp."""
    x0, y0, w, h = rect; X0, Y0 = (x0 // 4 - 3) * 4, (y0 // 4 - 3) * 4; c = t[Y0:((y0 + h) // 4 + 4) * 4, X0:((x0 + w) // 4 + 4) * 4]
    shrink = lambda a: a.reshape(a.shape[0] // 2, 2, a.shape[1] // 2, 2, 3).mean((1, 3)); half = shrink(c); q = np.pad(shrink(half), ((1, 1), (1, 1), (0, 0)), mode='edge')
    q = (q[:-2] + 2 * q[1:-1] + q[2:]) / 4; q = (q[:, :-2] + 2 * q[:, 1:-1] + q[:, 2:]) / 4
    x, y = np.arange(w) + x0 + 0.5, np.arange(h) + y0 + 0.5
    def large(a, n):
        u, v = (x - X0) / n - 0.5, (y - Y0) / n - 0.5; i, j = u.astype(int), v.astype(int); f, g = (u - i)[None, :, None], (v - j)[:, None, None]
        r = a[:, i] * (1 - f) + a[:, i + 1] * f; return r[j] * (1 - g) + r[j + 1] * g
    k = 0.9 * (1 - ((x - x0) / w * 2 - 1) ** 2)[None, :, None] * (1 - ((y - y0) / h * 2 - 1) ** 2)[:, None, None]
    return (large(half, 2) * (1 - k) + large(q, 4) * k) * 0.92


class Gap:
    """One gap between two real frames: everything known about it, and the judge for a picture that should fill it."""
    def __init__(s, P, m0, r0, r1, ignore):
        s.P, s.m0, s.r0, s.r1 = P, m0, r0, r1
        s.t = [P.scene(m0 + k) for k in range(3)]; s.h = [P.hud(m0 + k) for k in range(3)]; s.st = P.hud(None)
        x, y, w, h = P.j['id_area']; code = np.zeros((P.H, P.W), bool); code[y - 4:y + 12, x - 4:x + w + 4] = True
        mov = grow((s.h[0][..., 3] > 0) | (s.h[1][..., 3] > 0) | (s.h[2][..., 3] > 0), 3)
        stat = grow(s.st[..., 3] > 0, 3); text = s.st[..., 3] > 235   # solid HUD pixels: nothing of the scene shows through
        s.rect = P.j.get('panel'); pan = np.zeros((P.H, P.W), bool)
        if s.rect: x, y, w, h = s.rect; s.at = (slice(y, y + h), slice(x, x + w)); pan[y - 3:y + h + 3, x - 3:x + w + 3] = True; s.see = (s.st[s.at][..., 3] < 20) & ~(mov | ignore)[s.at]
        s.free = ~(mov | stat | code | ignore | pan); s.text = text & ~(mov | code | ignore); s.ignore = ignore | code
        s.base = [s.scene_err(r0, s.t[0]), s.scene_err(r1, s.t[2])]; s.base = np.mean(s.base, 0)
        s.blend = (r0 + r1) / 2; s.bad = s.scene_err(s.blend, s.t[1])
        s.sbase = s.static_err(r1, s.t[2])
        if s.rect: s.pbase = (s.panel_err(r0, s.t[0]) + s.panel_err(r1, s.t[2])) / 2; s.pbad = s.panel_err(s.blend, s.t[1])
        b = [{q[0]: q[1:] for q in P.j['boxes'][str(m0 + k)]} for k in range(3)]
        s.items = {i: s.region([q[i] for q in b]) for i in b[0] if i in b[1] and i in b[2]}
        s.mbase = {i: s.moving_err(r1, s.t[2], i)[0] for i in s.items}; s.mbad = {i: s.moving_err(s.blend, s.t[1], i)[0] for i in s.items}
    def region(s, bs):
        x0, y0 = max(0, min(b[0] for b in bs) - 6), max(0, min(b[1] for b in bs) - 6); x1, y1 = max(b[0] + b[2] for b in bs) + 6, max(b[1] + b[3] for b in bs) + 6
        return (slice(y0, min(y1, s.P.H)), slice(x0, min(x1, s.P.W)))
    def scene_err(s, a, t): e = np.abs(a - t).mean(2); b = blocks(e, s.free, 0.5); return np.array([e[s.free].mean(), np.percentile(b, 99)])
    def panel_err(s, a, t): return float(np.abs(a[s.at] - panel(t, s.rect)).mean(2)[s.see].mean())
    def static_err(s, a, t): e = np.abs(a - over(t, s.st)).mean(2); return float(np.percentile(blocks(e, s.text, 0.05), 95))
    def moving_err(s, a, t, i): # the numbers may be where they were in either frame or in between, but in one place only
        r = s.items[i]; ok = ~s.ignore[r]
        e = [float(np.abs(a[r] - over(t[r], s.h[k][r], s.st[r])).mean(2)[ok].mean()) if ok.any() else 0.0 for k in range(3)]
        return min(e), int(np.argmin(e))
    def judge(s, g):
        e = s.scene_err(g, s.t[1]); sc = (e - s.base) / np.maximum(s.bad - s.base, 0.05)
        near = int(np.argmin([s.scene_err(g, t)[0] for t in s.t]))
        mv = [(s.moving_err(g, s.t[1], i)[0] - s.mbase[i]) / max(s.mbad[i] - s.mbase[i], 0.5) for i in s.items]
        pan = (s.panel_err(g, s.t[1]) - s.pbase) / max(s.pbad - s.pbase, 0.05) if s.rect else 0.0
        return dict(scene=sc[0], worst=sc[1], err=e[0], near=near, static=s.static_err(g, s.t[1]) - s.sbase, moving=float(np.mean(mv)) if mv else 0.0, panel=pan)


def ruling(rs):
    """Averages over all gaps; the list of complaints is empty for an acceptable generator."""
    a = {k: float(np.mean([r[k] for r in rs])) for k in ('scene', 'worst', 'err', 'static', 'moving', 'panel')}; w = []
    if a['scene'] > SCENE_OK: w.append('scene')
    if a['worst'] > WORST_OK: w.append('worst places')
    if a['static'] > STATIC_OK: w.append('fixed HUD text')
    if a['moving'] > MOVING_OK: w.append('moving numbers')
    if a['panel'] > PANEL_OK: w.append('blurred panel')
    if sum(r['near'] != 1 for r in rs) * 3 > len(rs): w.append('wrong moment')
    return a, w


def show_quality(label, rs):
    a, w = ruling(rs)
    print(f'  {label:<34} scene {a["scene"]:5.2f}, worst places {a["worst"]:5.2f} (0 = like a real frame, 1 = plain blend; error {a["err"]:.2f}/255) | fixed HUD text +{max(a["static"], 0):.2f}/255 | moving numbers {a["moving"]:5.2f}{" | blurred panel " + format(a["panel"], "5.2f") if a["panel"] else ""}'
          f' | {"refused: " + ", ".join(w) if w else "accepted"} ({len(rs)} pictures)')
    return w


def gaps(j):
    """Yields (gap, the pictures presented inside it) for every pair of neighbouring real frames that was saved."""
    P = Pictures(j); fr, pr = j['frames'], j['presents']; per = 2 // j['step']
    first = {}                                                               # game frame -> present that showed it first
    for i, p in enumerate(pr):
        if p[6] >= 0 and p[7] >= 0: first.setdefault(p[6], i)
    for look in j['looks']:
        idx = {f[0]: i for i, f in enumerate(fr) if f[5] >= 0 and look['m'] <= f[0] <= look['m'] + 6}; ignore = np.zeros((P.H, P.W), bool)
        for m, i in idx.items():                                             # what the mod's own menu notice covers
            if i in first: ignore |= np.abs(P.full(pr[first[i]][7]) - P.full(fr[i][5])).max(2) > 3
        share = 100 * float(ignore.mean()); ignore = grow(ignore, 3)
        if share > 4: verdict(False, f'{j["name"]}: real frames are changed on their way to the screen ({share:.1f} % of the picture)')
        for m0 in range(look['m'], look['m'] + 6, 2):
            a, b = idx.get(m0), idx.get(m0 + 2)
            if a is None or b is None: continue
            inside = []
            if per == 2: inside = [P.full(fr[idx[m0 + 1]][5])] if m0 + 1 in idx else []
            elif a in first and b in first: inside = [P.full(pr[i][7]) for i in range(first[a] + 1, first[b]) if pr[i][7] >= 0]
            yield Gap(P, m0, P.full(fr[a][5]), P.full(fr[b][5]), ignore), inside


def png(path, a):
    a = np.clip(a, 0, 255).astype(np.uint8); h, w = a.shape[:2]; raw = np.hstack([np.zeros((h, 1), np.uint8), a.reshape(h, -1)]).tobytes()
    ch = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + ch(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) + ch(b'IDAT', zlib.compress(raw, 3)) + ch(b'IEND', b''))


def quality_case(name, label, on=False, extra=None, env_add=None, **a):
    j = run(name, on, mode='quality', env_add=env_add, **{**size('2560x1440'), **a})
    if not j: return None, None
    rs, made, worst = [], {}, (-1, None)
    for g, inside in gaps(j):
        if len(inside) > 1: notes.append(f'{name}: {len(inside)} pictures in one gap, only the middle one is judged')
        if inside:
            x = inside[len(inside) // 2]; r = g.judge(x); rs.append(r)
            if r['worst'] > worst[0]: worst = (r['worst'], (x, over(g.t[1], g.h[1], g.st)))
        if extra:
            for n, f in extra.items(): made.setdefault(n, []).append(g.judge(f(g)))
    if worst[1]:
        x, t = worst[1]; png(os.path.join(j['dir'], 'worst_shown.png'), x); png(os.path.join(j['dir'], 'worst_true.png'), t); png(os.path.join(j['dir'], 'worst_difference_x4.png'), np.abs(x - t) * 4)
    if not KEEP:
        for f in os.listdir(j['dir']):
            if f.endswith('.raw'): os.remove(os.path.join(j['dir'], f))
    if rs: w = show_quality(label, rs) + ([f'only {len(rs)} of 9 gaps filled'] if len(rs) < 6 else [])
    else: w = None; print(f'  {label:<34} no added pictures')
    return w, made


def freeze_case(name, label, env_add=None):
    """Loading tips: until a key is pressed the game shows its last frame again and again, with the motion vectors of the last movement."""
    j = run(name, True, mode='quality', freeze=1, env_add=env_add, **size('2560x1440'))
    if not j: return
    P = Pictures(j); fr, pr = j['frames'], j['presents']; d = []
    for look in j['looks']:
        t0, t1 = next(f[2] for f in fr if f[0] == look['m']), next(f[1] for f in fr if f[0] == look['m'] + 8); seen = [P.full(p[7]) for p in pr if p[7] >= 0 and t0 <= p[0] < t1]
        d += [float(np.abs(a - b).mean()) for a, b in zip(seen, seen[1:])]          # one to the next: real and added ones take turns
    if not KEEP:
        for f in os.listdir(j['dir']):
            if f.endswith('.raw'): os.remove(os.path.join(j['dir'], f))
    verdict(len(d) >= 5 and max(d) <= FREEZE_OK, f'{label}: {len(d) + 3} pictures while the game stands still, at most {max(d) if d else 0:.2f} of 255 between two in a row (allowed {FREEZE_OK})')


def shift(a, dx, dy): return np.roll(a, (dy, dx), (0, 1))


MADE = {  # pictures made here from the real frames and the truth, to test the judge: name -> (maker, complaints expected)
    'made: perfect scene, HUD of frame 2': (lambda g: over(g.t[1], g.h[2], g.st), []),
    'made: perfect scene, HUD of frame 1': (lambda g: over(g.t[1], g.h[0], g.st), []),
    'made: perfect, slight noise': (lambda g: np.round(over(g.t[1], g.h[1], g.st) + np.random.default_rng(1).normal(0, 1, g.r0.shape)), []),
    'made: plain blend of two frames': (lambda g: g.blend, ['scene', 'worst places', 'moving numbers']),
    'made: first frame again': (lambda g: g.r0, ['scene', 'wrong moment']),
    'made: second frame again': (lambda g: g.r1, ['scene', 'wrong moment']),
    'made: only the numbers blended': (lambda g: over(g.t[1], g.h[0] / 2, g.h[2] / 2, g.st), ['moving numbers']),
    'made: HUD text displaced by 2 px': (lambda g: over(g.t[1], g.h[1], shift(g.st, 2, 0)), ['fixed HUD text']),
    'made: HUD text half displaced': (lambda g: over(g.t[1], g.h[1], g.st / 2, shift(g.st, 3, 1) / 2), ['fixed HUD text']),
    'made: posts and balls blended': (lambda g: np.where(np.abs(g.t[0] - g.t[2]).max(2, keepdims=True) > 90, g.blend, over(g.t[1], g.h[1], g.st)), ['worst places']),
}


# ---------------------------------------------------------------- resize, minimise, focus, exit
def life_case(name, on=False, sim=None, build='dev'):   # first: over the game's window a generator comes seconds after the start
    j = run(name, on, build, mode='life', first=400 if LAYER and on else 90, **size('2560x1440'), **({'sim': sim} if sim else {}))
    if not j: return
    pics = pictures(j); fr = j['frames']; bad = []; line = []
    for p in j['phases']:
        a, b = p['frames']; e0, e1 = p['presents']; sub = pics[e0:e1]; real = {q[4] for q in sub if q[5] == 'real'}; add = sum(q[5] == 'added' for q in sub)
        want = {f[0] for f in fr[a:b]}; got = 100 * len(real & want) / max(1, len(want)); unread = sum(not x[11] for x in j['presents'][e0 + 2 * LAYER:e1])   # LAYER: the last pictures of the old size may still come after the game's resize
        line.append(f'{p["name"]}: {got:.0f} % real frames, {add} added, longest {p["max_ms"]:.0f} ms')
        if p['hidden']: continue                                             # nothing to see: only no hang, no crash
        if got < 90: bad.append(f'{p["name"]}: only {got:.0f} % of the real frames reached the screen')
        if p['max_ms'] > 1500 and p['name'] != 'start 1920x1080': bad.append(f'{p["name"]}: one frame took {p["max_ms"]:.0f} ms')
        if unread: bad.append(f'{p["name"]}: {unread} pictures could not be read')
        if (on or sim) and p is not j['phases'][0] and add < 0.7 * (b - a - 25): bad.append(f'{p["name"]}: generation did not come back ({add} added in {b - a} frames)')
    for l in line: print('    ' + l)
    if j['wait_timeouts'] > 2: bad.append(f'the waitable object did not signal {j["wait_timeouts"]} times')
    if 'swap chain released (0 references left)' not in j['text']: bad.append('the swap chain was not freed at the end')
    for n in [l for l in j['text'].splitlines() if l.startswith('NOTE')]: notes.append(f'{name}: {n[6:]}')
    verdict(not bad, f'{name}: resize, minimise, covered, exit' + (': ' + '; '.join(bad) if bad else ''))


# ---------------------------------------------------------------- attempts to break it
FELL_BACK = r'frame generation: stopped, .*normal swapchain -> 0x00000000'
BREAK = [  # name, what fg_scene does or which step fails, what must follow: 'added' = generation goes on, 'plain' = every real frame in a normal swap chain
    ('threads', dict(do='none', threads=1), {}, 'added', None), ('late_overlay', dict(do='hook'), {}, 'added', None), ('dummy_later', dict(do='dummylate'), {}, 'added', None),
    ('dummy_later_auto', dict(do='dummylate', more=('upscaler:auto_resolution=1',)), {}, 'added', None), ('dummy_later_big', dict(do='dummylate', dummyw=1280, dummyh=720), {}, 'added', 'only one swapchain at a time'),
    ('dummy_first', dict(do='dummy'), {}, 'added', None), ('dummy_first_big', dict(do='dummy', dummyw=1280, dummyh=720), {}, 'either', None), ('render_size', dict(do='res'), {}, 'added', None), ('window_gone', dict(do='window'), {}, 'added', None),
    ('many_sizes', dict(do='resizes', times=int(os.environ.get('RELINK_FG_TIMES') or 16)), {}, 'added', None),
    ('other_display', dict(do='monitor'), {'RELINK_TEST_FG_HZ2': '100'}, 'added', None),
    ('menu_open', dict(do='none'), {'RELINK_TEST_PRESS': '150'}, 'added', 'overlay: menu opened'), ('device_lost', dict(do='lost'), {}, 'plain', FELL_BACK),
    ('device_lost_threads', dict(do='lost', threads=1), {}, 'plain', FELL_BACK), ('device_lost_held', dict(do='lost', hold=300), {}, 'plain', FELL_BACK),
    ('device_lost_held_long', dict(do='lost', hold=3000), {}, 'plain', 'the normal swapchain is there now'), ('alt_enter', dict(do='altenter'), {}, 'added', None),
    ('full_screen_no_resize', dict(do='fslate'), {}, 'added', None), ('card_busy', dict(do='none'), {'RELINK_TEST_FG_STALL': '5000'}, 'added', 'the card gives no answer for 5000 ms')] + \
    [('fail_' + s, dict(do='none'), {'RELINK_TEST_FG_FAIL': s}, 'plain', r'frame generation: not started, .*normal swapchain' if s in ('init', 'context', 'swapchain') else FELL_BACK) for s in ('init', 'context', 'swapchain', 'resize', 'present')] + \
    [('smooth_motion', dict(do='none'), {'RELINK_TEST_FRAMEGEN': '1'}, 'plain', 'Smooth Motion is on')]


if LAYER:                                # nothing is dropped and made again there, so other programs' hold on a swapchain changes nothing
    swap = {'dummy_later_big': ('added', None), 'device_lost_held_long': ('plain', FELL_BACK), 'fail_init': ('plain', r'not switched on, .*normal swapchain'), 'fail_context': ('plain', r'not switched on, .*normal swapchain'), 'fail_swapchain': ('plain', r'not switched on, .*normal swapchain')}
    BREAK = [(n, a, e, *swap.get(n, (w, t))) for n, a, e, w, t in BREAK]


def hold_ms(j):                          # the longest time between two pictures handed over, from the first change on
    t = [p[0] for p in j['presents'][j['phases'][1]['presents'][1] - 8:]]
    return max((b - a for a, b in zip(t, t[1:])), default=0)


def break_part(on, build='dev'):
    print('Attempts to break it' + (', release build' if build != 'dev' else ''))
    real = [('full_screen', dict(do='fullscreen', waitable=0, settle=2500), {}, 'added', r'(?s)paused, exclusive full screen.*switched on in \d' if LAYER else None)]   # not without the waitable object (fslate): Windows then wants a resize before the next Present
    for name, a, env, want, text in BREAK + (real if os.environ.get('RELINK_FG_EXCLUSIVE') == '1' else []):   # it takes the whole screen for two seconds; RELINK_FG_SIZE=3840x2160 keeps the display's own mode
        if not on and (env or name.startswith('device')): continue
        if build != 'dev' and env and name != 'other_display': continue           # no test switches there
        life_or_break(name, on, a, env, want if on else 'plain', text, build)
    for name, what in (('exit', 'exit'), ('exit_other_thread', 'exit2')):
        if ONLY and not re.search(ONLY, name): continue
        for k in range(3 if build == 'dev' else 1):
            t = time.time(); j = run(f'break_{name}{k}', on, build, mode='life', no_results=True, **{**size('2560x1440'), 'do': what, 'first': 400 if LAYER and on else 90}); t = time.time() - t
            if j is not None and not verdict(t < 25, f'{name}, try {k + 1}: the program ended by itself ({t:.0f} s in all)'): break


def life_or_break(name, on, a, env, want, text, build='dev'):
    """Something happens (or is picked in the menu) in the middle; the 150 frames after it are judged."""
    if ONLY and not re.search(ONLY, name): return
    opts = a; j = run(name if name.startswith('switch') else 'break_' + name, on, build, mode='life', env_add=env, **{**size('2560x1440'), 'first': 400 if LAYER and on else 90, **a})
    if not j: return
    pics = pictures(j); fr = j['frames']; p = next(x for x in j['phases'] if x['name'] == 'afterwards'); a, b = p['frames']; sub = pics[p['presents'][0]:p['presents'][1]]
    got = 100 * len({q[4] for q in sub if q[5] == 'real'} & {f[0] for f in fr[a:b]}) / (b - a); add = sum(q[5] == 'added' for q in sub); bad = []
    kind = want if want != 'either' else ('added' if add else 'plain')
    if got < 95: bad.append(f'only {got:.0f} % of the real frames reached the screen')
    if kind == 'added' and add < 0.9 * (b - a): bad.append(f'only {add} pictures added in {b - a} frames')
    if kind == 'plain' and (add or {q[3] for q in sub} != {11}): bad.append(f'not a normal swap chain ({add} added, D3D{"/".join(str(q) for q in sorted({q[3] for q in sub}))})')
    if text and not re.search(text, j['log']): bad.append(f'the log does not say /{text}/')
    if name == 'other_display' and on and build == 'dev' and 'other display' in j['text'] and len(re.findall(r'at most \d+ frames per second drawn', j['log'])) != 2: bad.append('the limit did not follow the window to the other display')
    if p['max_ms'] > 500: bad.append(f'one frame took {p["max_ms"]:.0f} ms')
    own = 0
    if name == 'switch_dlss_first':      # DLSS itself starts there and the game waits for it (3 s in the developer build, which logs a lot then); nothing may come on top
        at = [re.search(r'(\d+):(\d+):([\d.]+)\] ' + x, j['log']) for x in ('DLSS: nvngx_dlss.dll signed', 'DLSS: NGX initialised')]; at = [float(m[1]) * 3600 + float(m[2]) * 60 + float(m[3]) for m in at if m]; own = 1000 * (at[1] - at[0]) if len(at) == 2 else 0
    if LAYER and name.startswith('switch') and hold_ms(j) > 450 + own: bad.append(f'the picture stood still for {hold_ms(j):.0f} ms')
    if 'waitable' in opts and 'SetFullscreenState(TRUE) 0x00000000' not in j['text']: bad.append('Windows did not give it the screen')
    if 'waitable' in opts and LAYER and on and (n := len(re.findall('paused, exclusive', j['log']))) != 1: bad.append(f'paused {n} times')
    if j['wait_timeouts'] > 2: bad.append(f'the waitable object did not signal {j["wait_timeouts"]} times')
    if 'swap chain released (0 references left)' not in j['text']: bad.append('the swap chain was not freed at the end')
    verdict(not bad, f'{name}: {got:.0f} % real frames, {add} added in {b - a} frames, longest just after {max(x["max_ms"] for x in j["phases"][2:]):.0f} ms, longest without a new picture {hold_ms(j):.0f} ms' + (': ' + '; '.join(bad) if bad else ''))


# ---------------------------------------------------------------- switched in the menu while the program runs
def seq(*steps): return {'RELINK_TEST_FGSEQ': ','.join(f'{at}:{what}' for at, what in steps)}


SWITCH = [  # name, on at the start, what fg_scene does, picks (present number: choice), what must follow, what the log must say. Frames: 90 at 1920x1080, resize, 90, <do>, 20, then 150 that are judged
    ('switch_on', False, dict(do='none'), seq((185, KIND)), 'added', r'switched on in \d'), ('switch_on_threads', False, dict(do='none', threads=1), seq((185, KIND)), 'added', r'switched on in \d'),
    ('switch_ready', False, dict(do='none', more=READY), seq((185, KIND)), 'added', r'(?s)is ready to be switched on.*switched on in \d'), ('switch_ready_threads', False, dict(do='none', threads=1, more=READY), seq((185, KIND)), 'added', r'(?s)is ready to be switched on.*switched on in \d'),
    ('switch_off', True, dict(do='none'), seq((185, 'off')), 'plain', r'switched off in \d'), ('switch_off_threads', True, dict(do='none', threads=1), seq((185, 'off')), 'plain', r'switched off in \d'),
    ('switch_off_on', True, dict(do='none'), seq((100, 'off'), (185, KIND)), 'added', r'switched off in \d[^$]*switched on in \d'), ('switch_on_off', False, dict(do='none'), seq((40, KIND), (185, 'off')), 'plain', r'switched on in \d[^$]*switched off in \d'),
    ('switch_other', True, dict(do='none'), seq((185, OTHER)), 'added', r'switched on in \d'), ('switch_many', False, dict(do='none', threads=1), seq(*((41 + 12 * i, 'off' if i % 2 else KIND) for i in range(13))), 'added', r'(?s)(switched on in \d.*){7}'),
    ('switch_never', False, dict(do='none', threads=1), {}, 'plain', 'can be switched on in the menu'),
    ('switch_late_overlay', False, dict(do='hook'), seq((185, KIND)), 'added', r'switched on in \d'), ('switch_new_window', False, dict(do='dummylate'), seq((185, KIND)), 'added', r'switched on in \d'),
    ('switch_on_held', False, dict(do='wait', hold=300), seq((182, KIND)), 'added', r'switched on in \d'), ('switch_off_held', True, dict(do='wait', hold=300), seq((182, 'off')), 'plain', r'switched off in \d'),
    ('switch_on_held_long', False, dict(do='wait', hold=4000), seq((182, KIND)), 'plain', 'not switched on, another program holds the normal swapchain'),
    ('switch_off_held_long', True, dict(do='wait', hold=3000), seq((182, 'off')), 'plain', 'the normal swapchain is there now'),
    ('switch_lost', False, dict(do='lost'), seq((40, KIND)), 'plain', FELL_BACK), ('switch_lost_again', True, dict(do='lost'), seq((195, 'off'), (200, KIND)), 'plain', '(?s)stopped, .*not switched on, '),
    ('switch_resized', False, dict(do='none', more=READY), seq((88, KIND)), 'added', r'switched on in \d'), ('switch_resized_first', False, dict(do='none'), seq((88, KIND)), 'added', r'switched on in \d'),   # another size while it starts
    ('switch_resized_slow', False, dict(do='none'), seq((30, KIND)), 'added', r'switched on in \d'),    # the same, a second into a first start
    ('switch_window_gone', False, dict(do='window'), seq((100, KIND)), 'added', r'switched on in \d'), ('switch_render_size', False, dict(do='res'), seq((185, KIND)), 'added', r'switched on in \d')]


if LAYER:
    swap = {'switch_never': ('plain', None), 'switch_many': ('added', r'(?s)(on its thread: getting ready.*){3}switched on in \d'), 'switch_on_held_long': ('added', r'switched on in \d'), 'switch_off_held_long': ('plain', r'switched off in \d')}
    SWITCH = [(n, on, a if (on and n != 'switch_other') or n == 'switch_never' or 'more' in a else {**a, 'settle': 5000}, s, *swap.get(n, (w, t))) for n, on, a, s, w, t in SWITCH]
    # The game goes on while a generator starts (NVIDIA's: up to 3 s), so everything comes FIRST frames later, and all but these are used as by somebody who had it on before.
    FIRST = 400; later = lambda s: {k: ','.join(f'{int(x.split(":")[0]) + FIRST - 90}:{x.split(":")[1]}' for x in v.split(',')) if k == 'RELINK_TEST_FGSEQ' else v for k, v in s.items()}
    SWITCH = [(n, on, {**a, 'first': FIRST, **({} if on or n in ('switch_on', 'switch_on_threads', 'switch_never', 'switch_other', 'switch_resized_first', 'switch_resized_slow') or 'more' in a else {'more': READY})}, later(s), w, t) for n, on, a, s, w, t in SWITCH]


if LAYER:   # NGX is busy for two to four seconds the first time NVIDIA's generator starts: a change of the upscaler must not wait for that. Without an upscaler the generator is made before it is needed, too.
    TAA = 'upscaler:mode=taa'; made = {'xefg': '', 'dlssg': r'DLSS-FG made for 2560x1440.*', 'fsrfg': r'FSR-FG .*made for 2560x1440.*'}[KIND]
    SWITCH += [(n, False, {'do': 'none', 'first': FIRST, 'settle': 9000 if 'first' in n else 5000, 'more': m}, later(s), 'added', w) for n, m, s, w in (
        ('switch_dlss_away', (), seq((185, KIND), (200, '@taa')), r'switched on in \d'), ('switch_dlss_away_back', (), seq((185, KIND), (200, '@taa'), (215, '@dlss')), r'switched on in \d'),
        ('switch_dlss_first', (TAA,), seq((185, KIND), (275, '@dlss')), r'switched on in \d'), ('switch_no_upscaler', READY + (TAA,), seq((185, KIND)), '(?s)' + made + r'switched on in \d(?!.*made for)'))]


def switch_life():
    """Resize, minimise, covered and so on, with a change in the middle of nearly each of them."""
    steps = [(120, KIND), (210, 'off'), (285, KIND), (420, 'off'), (510, KIND), (600, 'off'), (690, KIND), (770, 'off')]
    want = {'start 1920x1080': 0, 'resized': 1, 'two resizes in a row': 0, 'resized every 3 frames': 1, 'resized back': 1, 'minimised': 0, 'restored': 1, 'covered, focus lost': 0, 'focus back': 1, 'window made smaller': 0, 'after 1.5 s without frames': 0}
    j = run('switch_life', env_add=later(seq(*steps)) if LAYER else seq(*steps), mode='life', more=READY, first=FIRST if LAYER else 90, **size('2560x1440'))
    if not j: return
    pics = pictures(j); fr = j['frames']; bad = []
    for p in j['phases']:
        a, b = p['frames']; e0, e1 = p['presents']; sub = pics[e0:e1]; got = 100 * len({q[4] for q in sub if q[5] == 'real'} & {f[0] for f in fr[a:b]}) / max(1, b - a)
        n = 10 if want[p['name']] else 20    # on: its last frames only, since it starts half a second after the last resize at the earliest
        last = {f[0] for f in fr[b - n - 1:b - 1]}; end = [q for q in sub if min(last) <= q[4] <= max(last) + 1]; add = sum(q[5] == 'added' for q in end)
        print(f'    {p["name"]}: {got:.0f} % real frames, {add} added in its last {n} frames, longest {p["max_ms"]:.0f} ms')
        if p['max_ms'] > 1500 and p is not j['phases'][0]: bad.append(f'{p["name"]}: one frame took {p["max_ms"]:.0f} ms')  # first phase: DLSS starts there
        if p['hidden']: continue
        if got < 90: bad.append(f'{p["name"]}: only {got:.0f} % of the real frames reached the screen')
        if (add < 8) if want[p['name']] else add: bad.append(f'{p["name"]}: {add} pictures added at its end, it should be {"on" if want[p["name"]] else "off"}')
    if len(re.findall(r'switched on in \d', j['log'])) != 4 or len(re.findall(r'switched off in \d', j['log'])) != 4: bad.append('not switched on and off four times each')
    if j['wait_timeouts'] > 2: bad.append(f'the waitable object did not signal {j["wait_timeouts"]} times')
    if 'swap chain released (0 references left)' not in j['text']: bad.append('the swap chain was not freed at the end')
    verdict(not bad, 'switch_life: changed while resizing, minimised, covered' + (': ' + '; '.join(bad) if bad else ''))


SPARE_MS, SPARE_LAG = 0.35, 1.5         # ready but off: GPU ms per game frame at 4K and ms of delay it may cost against a mod without the files


def switch_time():
    """Off but ready to be switched on must be as good as no frame generation at all, before and after it was used; switched on later as good as from the start."""
    print('What being ready costs, and what is left after switching')
    none = dict(env_add={'RELINK_TEST_FG_NOFILES': '1'})
    for k in range(2):
        r = {}
        for name, label, on, a in (('none', 'no frame generation files', False, none), ('ready', 'off, ready to be switched on', False, dict(more=READY)), ('again', 'switched on and off again', False, dict(more=READY, warm=5, env_add=seq((40, KIND), (100, 'off')))),
                                   ('start', 'on from the start', True, {}), ('later', 'switched on while running', False, dict(more=READY, warm=5, env_add=seq((60, KIND))))):
            quiet(); r[name] = time_case('switch_time_' + name, label, on, cap=CAP, **a)
        for name, label, a in (('none120', 'no files, game at 120', none), ('ready120', 'ready, game at 120', dict(more=READY))): quiet(); r[name] = time_case('switch_time_' + name, label, cap=120, **a)
        for name, label, a in (('noneheavy', 'no files, heavy scene, no limit', none), ('readyheavy', 'ready, heavy scene, no limit', dict(more=READY))): quiet(); r[name] = time_case('switch_time_' + name, label, cap=0, load=HEAVY, **a)
        if any(t is None for _, t in r.values()): return verdict(False, 'switching: a measurement is missing')
        t = {n: v[1] for n, v in r.items()}; w = []
        for x, base, what in (('ready', 'none', f'ready, {CAP} fps'), ('again', 'none', 'off again'), ('ready120', 'none120', 'ready, 120 fps')):
            d = t[x]['lag'] - t[base]['lag']
            if d > SPARE_LAG: w.append(f'{what}: {d:+.1f} ms of delay')
            if t[x]['game_fps'] < 0.98 * t[base]['game_fps']: w.append(f'{what}: {t[x]["game_fps"]:.1f} instead of {t[base]["game_fps"]:.1f} fps')
            if t[x]['hitch'] > t[base]['hitch'] + 3: w.append(f'{what}: {t[x]["hitch"]:.0f} % of the gaps are overlong')
        g = t['readyheavy']['gpu'] - t['noneheavy']['gpu']
        if g > SPARE_MS: w.append(f'{g:.2f} ms of GPU time per frame')
        if t['later']['shown'] < 0.97 * t['start']['shown']: w.append(f'switched on later: {t["later"]["shown"]:.0f} pictures per second shown instead of {t["start"]["shown"]:.0f}')
        if t['later']['lag'] > t['start']['lag'] + 2: w.append(f'switched on later: {t["later"]["lag"] - t["start"]["lag"]:+.1f} ms of delay')
        if not w: break
        if not k: print('  repeated, because: ' + '; '.join(w))
    for n in ('ready', 'again', 'ready120'): untouched_presents(r[n][0], n)
    timing_verdict(w, calm(*t.values()), f'ready but off: {g:+.2f} ms GPU time per frame with the card fully busy, {t["ready"]["lag"] - t["none"]["lag"]:+.1f} ms of delay at {CAP} fps, {t["ready120"]["lag"] - t["none120"]["lag"]:+.1f} ms at 120; '
                   f'off again {t["again"]["lag"] - t["none"]["lag"]:+.1f} ms; switched on later {t["later"]["shown"]:.0f} pictures per second against {t["start"]["shown"]:.0f}, {t["later"]["lag"] - t["start"]["lag"]:+.1f} ms')


def untouched_presents(j, what):
    f0, f1 = j['measure']; t0, t1 = j['frames'][f0][1], j['frames'][f1 - 1][1]; p = [x for x in j['presents'] if t0 <= x[0] < t1]; n = f1 - 1 - f0
    verdict(all(x[4] == 11 and x[10] for x in p) and abs(len(p) - n) <= 1, f'{what}: every picture is the game\'s own, Direct3D 11, from its own thread ({len(p)} presents, {n} frames)')


def switch_part():
    print(f'Switched on and off while the program runs ({KIND})')
    for c in SWITCH: life_or_break(*c)
    if not ONLY or re.search(ONLY, 'switch_life'): switch_life()
    for name, what, s in (('switch_exit', 'exit', seq((170, KIND))), ('switch_exit_off', 'exit2', seq((60, KIND), (170, 'off'))), ('switch_exit_never', 'exit2', {})):
        if ONLY and not re.search(ONLY, name): continue
        t = time.time(); j = run(name, mode='life', env_add=s, no_results=True, **{**size('2560x1440'), 'do': what}); t = time.time() - t
        if j is not None: verdict(t < 25, f'{name}: the program ended by itself ({t:.0f} s in all)')


# ---------------------------------------------------------------- the two programmes
def untouched(j, what, files=('xess_fg', 'xell', 'dlssg', 'fsrfg')):
    """Without generation the presents must be the game's own: D3D11, its thread, its one swap chain, one per frame."""
    p = j['presents']; added = sum(x[5] != 'real' for x in pictures(j)[5:]); ok = all(x[4] == 11 and x[10] for x in p) and len(j['swapchains']) == 1 and len(p) == len(j['frames']) and not added and not any(j['modules'][k] for k in files)
    return verdict(ok, f'{what}: one D3D11 picture per game frame, nothing added, no frame generation file loaded' + ('' if ok else f' ({len(p)} presents, {len(j["frames"])} frames, {added} not real, {j["swapchains"]}, {j["modules"]})'))


def self_test(parts):
    if 'time' in parts or 'life' in parts:
        print('Capture check (D3D12 swap chain)'); j = run('selfcap', mode='selfcap')
        if j: verdict('all right' in j['text'], 'pictures presented through D3D12 are read back exactly')
    if 'time' in parts:
        print('Pictures per second, generation off (the "sim" lines: added pictures made by the test program)')
        j, off, ref, _, good, wg, free = fair_timing(('time_sim_even', 'sim: evenly timed', dict(cap=CAP, sim='perfect')))
        if j: untouched(j, 'off')
        quiet(); _, burst = time_case('time_sim_burst', 'sim: both at once', cap=CAP, sim='burst')
        quiet(); _, c120 = time_case('time_off120', "off, game at 120 (its own limit)", cap=120); quiet(); _, heavy = time_case('time_off_heavy', 'off, heavy scene, no limit', cap=0, load=HEAVY)
        if off and good and burst:
            timing_verdict([] if abs(off['shown'] - CAP) < 3 and off['added'] == 0 else [f'{off["shown"]:.1f} shown, {off["added"]:.1f} added'], calm(off), f'off: about {CAP} pictures per second shown')
            verdict(abs(good['presents'] - 2 * CAP) < 4 and abs(good['added'] - CAP) < 3, f'evenly added pictures are counted: {good["added"]:.1f} of {good["presents"]:.1f} presents per second')
            timing_verdict(wg, free, 'evenly timed added pictures pass the timing rules')
            w = judge_time(off, burst, ref); verdict(bool(w), 'badly timed ones do not: ' + '; '.join(w))
            d = good['lag'] - off['lag']; timing_verdict([] if 4 < d < 17 else ['out of range'], free, f'the delay of holding a frame back ({500 / CAP:.1f} ms here, plus waiting for the screen) is measured: {d:+.1f} ms')
            verdict(good['gpu'] > off['gpu'] > 0, f'extra GPU work is measured: {off["gpu"]:.2f} -> {good["gpu"]:.2f} ms per game frame')
    if 'quality' in parts:
        print('Picture quality, generation off')
        w, made = quality_case('quality_off', 'off', extra={n: f for n, (f, _) in MADE.items()})
        if made is not None:
            verdict(w is None, 'off: no added pictures found')
            for n, rs in made.items():
                got = show_quality(n, rs); want = MADE[n][1]
                verdict(not got if not want else all(x in got for x in want), f'{n[6:]}: ' + ('accepted' if not want else 'refused for ' + ', '.join(want)))
        w, _ = quality_case('quality_double', 'real frames at half steps', step='0.5'); verdict(w == [], 'really rendered in-between frames are accepted')
        for sim, bad in (('perfect', False), ('blend', True), ('dup', True)):
            w, _ = quality_case('quality_sim_' + sim, 'presented: ' + sim, sim=sim); verdict(w is not None and bool(w) == bad, f'captured from the screen output, {sim}: ' + ('refused' if bad else 'accepted'))
    if 'life' in parts: print('Resize, minimise, focus, exit, generation off'); life_case('life_off'); life_case('life_reference', sim='perfect')
    if 'break' in parts: break_part(False)
    if 'release' in parts: release(False)


def judge_time(off, on, ref):
    w = []
    if on['shown'] < min(1.8 * off['shown'], 0.93 * ref['shown']): w.append(f'only {on["shown"]:.0f} pictures per second shown instead of about {2 * off["shown"]:.0f}')
    if on['hitch'] > max(HITCH_OK, ref['hitch'] + 3): w.append(f'{on["hitch"]:.0f} % of the gaps are overlong')
    if on['judder'] > max(off['judder'], ref['judder']) + 1: w.append(f'motion less even than without ({on["judder"]:.1f} against {off["judder"]:.1f} ms)')
    if on['game_fps'] < 0.95 * off['game_fps']: w.append(f'the game itself is slower ({on["game_fps"]:.0f} against {off["game_fps"]:.0f} frames per second)')
    if on['lag'] - off['lag'] > LAG_FRAMES * off['per']: w.append(f'{on["lag"] - off["lag"]:.0f} ms more delay')
    return w


def release(on):
    print('Release build' + (', generation on' if on else ', generation off'))
    if on:
        j, r = time_case('release_on', 'release build, on', True, 'rel', cap=CAP, secs=3)
        if j: verdict(r['added'] > 0.9 * CAP, f'release build: {r["added"]:.0f} pictures per second added to {r["game_fps"]:.0f}')
        life_case('release_life', True, build='rel'); break_part(True, 'rel')
        for b, what in (('rel_none', 'no frame generation file'), ('rel_one', 'one of its files missing')):
            j, _ = time_case('release_' + b, 'release build, on, ' + what, True, b, cap=CAP, secs=3)
            others = KIND == 'xefg' or KIND == 'fsrfg' and b == 'rel_one'     # NVIDIA's file is still there then, and DLSS itself loads it when it starts
            if j: untouched(j, 'release build, on, ' + what, ('xess_fg', 'xell', 'fsrfg') if others else ('xess_fg', 'xell', 'dlssg', 'fsrfg'))
    j, _ = time_case('release', 'release build, off', False, 'rel', cap=CAP, secs=3)
    if j: untouched(j, 'release build, off', ('xess_fg', 'xell', 'fsrfg'))   # DLSS itself loads the other one when it starts


def trial(parts):
    seen = False
    print(f'Frame generation switched on with [{FG_INI}]')
    if 'time' in parts:
        print('Pictures per second')
        _, off, _, jo, on, w, free = fair_timing(('time_on', f'on, game at {CAP}', True, dict(cap=CAP)))
        # as in the real game: it caps itself at 120 and only the mod's own limit slows it down. For the comparison, not judged.
        quiet(); _, o120 = time_case('time_off120', 'off, game at 120 (its own limit)', cap=120); quiet(); _, n120 = time_case('time_on120', 'on, game at 120, slowed by the mod', True, cap=120)
        if o120 and n120: print(f'  for comparison: input to picture {o120["lag"]:.1f} ms at plain {o120["game_fps"]:.0f} fps, {n120["lag"]:.1f} ms with generation ({n120["game_fps"]:.0f} drawn, {n120["shown"]:.0f} shown)')
        if jo: print('  swap chains with generation on: ' + '; '.join(jo['swapchains']))
        if off and on:
            seen |= on['added'] > 5; timing_verdict(w, free or on['added'] <= 5, f'timing: {off["shown"]:.0f} -> {on["shown"]:.0f} pictures per second, {on["lag"] - off["lag"]:+.1f} ms from input to picture')
    if 'time' in parts or 'heavy' in parts:  # what a generated picture costs
        quiet(); _, foff = time_case('time_off_heavy', 'off, heavy scene, no limit', cap=0, load=HEAVY); quiet(); _, fon = time_case('time_on_heavy', 'on, heavy scene, no limit', True, cap=0, load=HEAVY, more=FG_NO_LIMIT)
        quiet(); _, foff2 = time_case('time_off_heavy2', 'off, heavy scene once more', cap=0, load=HEAVY)  # a cool card is faster: off before and after, so warming up does not count as a cost
        if foff and fon and foff2:
            seen |= fon['added'] > 5
            before = (foff['gpu'] + foff2['gpu']) / 2
            d = fon['gpu'] - before; text = f'GPU time per game frame, card fully busy: {before:.2f} -> {fon["gpu"]:.2f} ms ({d:+.2f}, allowed {GPU_OK:+.1f}); game frames {foff["game_fps"]:.0f} -> {fon["game_fps"]:.0f} per second'
            limit = min(x for x in (at_limit(fon), 1e9) if x)
            if 2 * fon['game_fps'] > 0.97 * limit: unsure.append(text); print(f'  UNCERTAIN: {text}: a limit of {limit:.0f} shown pictures holds it back, so the card clocks down and its time reads too long')
            else: timing_verdict([] if d <= GPU_OK else ['too much'], calm(foff, fon, foff2), text)
            lag = fon['lag'] - (foff['lag'] + foff2['lag']) / 2   # frames that wait in line for the busy card are the largest part of the delay
            timing_verdict([] if lag <= HEAVY_LAG * fon['per'] else ['frames wait in line'], calm(foff, fon, foff2), f'delay with the card fully busy: {lag:+.1f} ms from input to picture (allowed {HEAVY_LAG * fon["per"]:+.1f})')
    if 'quick' in parts:                     # one minute, for tuning: no verdict, only the numbers
        seen = True; time_case('time_off', f'off, game at {CAP}', cap=CAP); time_case('time_on', f'on, game at {CAP}', True, cap=CAP); time_case('time_on120', 'on, game at 120, slowed by the mod', True, cap=120)
        time_case('time_on_heavy', 'on, heavy scene, no limit', True, cap=0, load=HEAVY, more=FG_NO_LIMIT)
    if 'heavyon' in parts: seen = True; time_case('time_on_heavy', 'on, heavy scene, no limit', True, cap=0, load=HEAVY, more=FG_NO_LIMIT)   # for tuning: only this one, no verdict
    if 'reflex' in parts:                    # NVIDIA Reflex, no added pictures. The card is fully busy, so without Reflex frames wait in line for it
        print('NVIDIA Reflex, card fully busy'); seen = True; r = {}
        for v in ('off', 'on', 'boost', 'off again'): quiet(); r[v] = time_case('reflex_' + v.replace(' ', '_'), f'Reflex {v}, heavy scene, no limit', cap=0, load=HEAVY, more=(f'latency:reflex={v.split()[0]}',))[1]
        if all(r.values()):
            off = (r['off']['lag'] + r['off again']['lag']) / 2; ran = [v for v in ('on', 'boost') if 'driver status: low-latency on' in r[v]['log']]
            timing_verdict([] if ran == ['on', 'boost'] else ['the driver did not confirm it'], True, 'input to picture: ' + ', '.join(f'{v} {r[v]["lag"]:.1f} ms ({r[v]["lag"] - off:+.1f})' for v in ('on', 'boost')) + f', off {off:.1f} ms')
    if 'hitch' in parts:                     # NVIDIA's and AMD's: the mod itself spaces the pictures. (Intel's does it on its own.)
        print('Single slow frames'); quiet(); j, on = time_case('time_on_hitch', 'on, every 40th frame 12 ms slower', True, cap=120, hitch=12, every=40, secs=12); h = after_hitch(j) if j and on else None; seen |= bool(on and on['added'] > 5)
        w = ['no result'] if not h else [f'{x}' for x, bad in ((f'{h["late"]:.1f} ms later than other frames', h['late'] > AFTER_SLOW), (f'{h["off"]:.1f} ms off their even spacing', h['off'] > h['off_else'] + 1.5)) if bad and KIND != 'xefg']
        timing_verdict(w, calm(on) if on else True, 'single slow frames' + (f' ({h["n"]}): the ten frames after one come {h["late"]:+.1f} ms later than others, {h["off"]:.2f} ms off their even spacing (others {h["off_else"]:.2f})' if h else ''))
        quiet(); j, on = time_case('time_on_stutter', 'on, a stutter of 40 ms every 60 frames', True, cap=0, load=9000, hitch=40, every=60); h = after_hitch(j) if j and on else None
        w = ['no result'] if not h else [f'{h["late"]:.1f} ms later than other frames'] * int(h['late'] > AFTER_STUTTER)
        if on and re.search(r'NVIDIA Max Frame Rate \d', on['log']) and "through Reflex's Sleep -> 0" not in on['log']: w.append("the driver still holds back every picture for its Max Frame Rate")
        timing_verdict(w, calm(on) if on else True, 'stutters' + (f' ({h["n"]}): the ten frames after one come {h["late"]:+.1f} ms later than others' if h else ''))
    if 'cpuon' in parts: seen = True; time_case('time_on_cpu', 'on, processor-heavy scene, no limit', True, cap=0, load=1, draws=int(os.environ.get('RELINK_FG_DRAWS') or 40000), more=FG_NO_LIMIT)   # to compare, no verdict
    if 'cpuoff' in parts: seen = True; time_case('time_off_cpu', 'off, processor-heavy scene, no limit', cap=0, load=1, draws=int(os.environ.get('RELINK_FG_DRAWS') or 40000))
    if 'quality' in parts:
        print('Picture quality'); w, _ = quality_case('quality_on', 'on', True); seen |= w is not None
        verdict(w == [], 'added pictures: ' + ('none seen' if w is None else 'refused: ' + ', '.join(w) if w else 'accepted') + r' (worst one: testrun_fg\out_quality_on\worst_*.png)')
    if 'panel' in parts:
        print('A panel with a blurred scene behind it'); w, _ = quality_case('panel_on', 'on', True, panel=1); seen |= w is not None
        verdict(w == [], 'added pictures: ' + ('none seen' if w is None else 'refused: ' + ', '.join(w) if w else 'accepted'))
    if 'freeze' in parts: print('The game repeats its last frame'); freeze_case('freeze_on', 'added pictures')
    if 'life' in parts: print('Resize, minimise, focus, exit'); life_case('life_on', True)
    if 'break' in parts: break_part(True)
    if 'switch' in parts: seen = True; switch_part()
    if 'cost' in parts: seen = True; switch_time()
    if 'release' in parts: release(True)
    return seen or not {'time', 'quality'} & set(parts)


known = ('time', 'heavy', 'heavyon', 'reflex', 'hitch', 'cpuon', 'cpuoff', 'quick', 'quality', 'panel', 'freeze', 'life', 'break', 'switch', 'cost', 'release'); mode = 'on' if 'on' in ARGS else 'self'
if [a for a in ARGS if a not in known + ('on', 'self')]: raise SystemExit(__doc__)
parts = [a for a in ARGS if a in known] or list(known)
seen = trial(parts) if mode == 'on' else (self_test(parts), True)[1]
for n in dict.fromkeys(notes): print('note: ' + n)
if not seen: print('FRAME GENERATION: DID NOT RUN (no added picture was ever presented; is the ini switch right? see RELINK_FG_INI)'); sys.exit(2)
print(f'FRAME GENERATION {"TESTS" if mode == "on" else "TEST, SELF CHECK"}: ' + (f'{len(fails)} FAILED' if fails else f'{len(unsure)} UNCERTAIN, the rest passed' if unsure else 'ALL PASSED')); sys.exit(1 if fails else 3 if unsure else 0)

"""Endurance test: does the mod leak memory, handles or threads when settings change again and again?

  test\\run_soak.cmd                         builds test\\fake_game.exe and runs all cases (needs a developer build in bin\\dev)
  python test/soak.py fg_dlssg settings     only these
  python test/soak.py --seconds 120         how long each case runs (default 60)
  python test/soak.py --pid 1234            only watches a program that runs already, for --seconds

Cases (each in the fake game, in a folder of its own, at most --max at once):
  fg_xefg, fg_dlssg, fg_fsrfg   that kind of frame generation is switched on and off about once a second
  fg_change                     the same, but every start is another generator than the last one; _na, _ni, _ai: only two of them in turn
  settings                      14 settings round and round: upscaler, quality level, model, sharpening, FSR version
  sizes_xefg, _dlssg, _fsrfg    the picture gets another size every 40 frames, with that kind of frame generation on
  dyn_dlss, dyn_fsr, dyn_xess   the game's own resolution changes every 120 frames, without automatic resolution: everything is made anew
  auto_dlss, auto_fsr, auto_xess, auto_fg   the same with automatic resolution: nothing is made anew (fg: FSR with DLSS Frame Generation)
What counts is the growth from the second third to the last third of the run, so that what is allocated once does not matter.
"""
import ctypes as C, ctypes.wintypes as W, json, os, re, shutil, statistics, subprocess, sys, time
from pathlib import Path
import psutil

ROOT = Path(__file__).resolve().parent.parent
RUN = ROOT / 'testrun_soak'
# "settings" goes round all upscalers: the driver's and NVIDIA's own memory goes up and down by 200 MB there (28 rounds watched: no growth)
# Intel's library alone, started and ended 160 times without the mod: up by about 100 MB over the first 80 to 100 starts, then level
UNSTEADY = {'settings': {'private MB': 100.0}} | {x: {'private MB': 30.0} for x in ('fg_xefg', 'fg_change', 'fg_change_ni', 'fg_change_ai')}
LIMITS = {'private MB': 12.0, 'graphics MB': 20.0, 'shared graphics MB': 20.0, 'handles': 25, 'threads': 2, 'GDI objects': 3, 'user objects': 3}


class GpuMemory:
    """Windows' own counters: \\GPU Process Memory(pid_*)\\Dedicated Usage and Shared Usage"""
    class Value(C.Structure):
        _fields_ = [('status', W.DWORD), ('pad', W.DWORD), ('large', C.c_longlong)]


    def __init__(self, pid):
        self.pdh = C.WinDLL('pdh'); self.q = W.HANDLE(); self.c = []
        self.pdh.PdhOpenQueryW(None, 0, C.byref(self.q))
        for what in ('Dedicated Usage', 'Shared Usage'):
            h = W.HANDLE(); self.pdh.PdhAddEnglishCounterW(self.q, rf'\GPU Process Memory(pid_{pid}_*)\{what}', 0, C.byref(h)); self.c.append(h)

    def read(self):
        out = []
        self.pdh.PdhCollectQueryData(self.q)
        for h in self.c:
            size, n = W.DWORD(0), W.DWORD(0)
            self.pdh.PdhGetFormattedCounterArrayW(h, 0x400, C.byref(size), C.byref(n), None)
            if not size.value:
                out.append(0.0); continue
            buf = C.create_string_buffer(size.value)
            if self.pdh.PdhGetFormattedCounterArrayW(h, 0x400, C.byref(size), C.byref(n), buf):
                out.append(0.0); continue
            items = C.cast(buf, C.POINTER(Item))
            out.append(sum(items[i].value.large for i in range(n.value)) / 2**20)
        return out


class Item(C.Structure):
    _fields_ = [('name', W.LPWSTR), ('value', GpuMemory.Value)]


def sample(p, gpu):
    h = C.windll.kernel32.OpenProcess(0x400, False, p.pid)
    gdi, user = C.windll.user32.GetGuiResources(h, 0), C.windll.user32.GetGuiResources(h, 1)
    C.windll.kernel32.CloseHandle(h)
    d, s = gpu.read()
    return {'private MB': p.memory_info().private / 2**20, 'graphics MB': d, 'shared graphics MB': s,
            'handles': p.num_handles(), 'threads': p.num_threads(), 'GDI objects': gdi, 'user objects': user}


def verdict(name, rows, log='', extra=''):
    n = len(rows)
    if n < 12:
        return False, f'FAIL  {name}: only {n} samples'
    parts, ok = [], True
    for k, most in (LIMITS | UNSTEADY.get(name.split(' ')[0], {})).items():
        a = statistics.median(r[k] for r in rows[n // 3: 2 * n // 3]); b = statistics.median(r[k] for r in rows[2 * n // 3:])
        # the lowest value of each part counts too: what goes up and down with the settings is no leak
        la = min(r[k] for r in rows[n // 3: 2 * n // 3]); lb = min(r[k] for r in rows[2 * n // 3:])
        grew = min(b - a, lb - la)
        parts.append(f'{k} {rows[0][k]:.0f} / {a:.0f} / {b:.0f}' + (f' (+{grew:.1f})' if grew > most / 4 else ''))
        if grew > most:
            ok = False; parts[-1] += ' <- GROWS'
    return ok, f'{"PASS" if ok else "FAIL"}  {name}{extra}: start / middle / end: ' + ', '.join(parts)


CASES = {}
for g in ('xefg', 'dlssg', 'fsrfg'):
    CASES['fg_' + g] = dict(up='dlss', fg='off', env=lambda s, g=g: {'RELINK_TEST_FGSEQ': ','.join(f'{i}s:{g if i % 2 else "off"}' for i in range(5, min(s, 380)))}, count=r'switched on in')
for n, r in {'': ('dlssg', 'xefg', 'fsrfg'), '_na': ('dlssg', 'fsrfg'), '_ni': ('dlssg', 'xefg'), '_ai': ('fsrfg', 'xefg')}.items(): # the last one is let go of, another one is made
    CASES['fg_change' + n] = dict(up='dlss', fg='off', env=lambda s, r=r: {'RELINK_TEST_FGSEQ': ','.join(f'{i}s:{r[i // 2 % len(r)] if i % 2 else "off"}' for i in range(5, min(s, 380)))}, count=r'switched on in')
CASES['settings'] = dict(up='dlss', fg='off', env=lambda s: {'RELINK_TEST_SOAK': '45', 'FAKE_PRESENT_SYNC': '1'}, count=r'test: round')
for g in ('xefg', 'dlssg', 'fsrfg'):
    CASES['sizes_' + g] = dict(up='dlss', fg=g, env=lambda s: {'FAKE_RESIZE_EVERY': '40'}, count=r'')
CASES['dyn_dlss'] = dict(up='dlss', fg='off', env=lambda s: {'FAKE_DYN': '1'}, count=r'')
CASES['dyn_fsr'] = dict(up='fsr', fg='off', env=lambda s: {'FAKE_DYN': '1'}, count=r'')
CASES['dyn_xess'] = dict(up='xess', fg='off', env=lambda s: {'FAKE_DYN': '1'}, count=r'')
for n, u, g in (('dlss', 'dlss', 'off'), ('fsr', 'fsr', 'off'), ('xess', 'xess', 'off'), ('fg', 'fsr', 'dlssg')):
    CASES['auto_' + n] = dict(up=u, fg=g, env=lambda s: {'FAKE_DYN': '1', 'RELINK_TEST_MAXIN': '1'}, count=r'', more='auto_resolution=1\nauto_target_fps=60\nauto_min_percent=33\n')


def start(name, seconds):
    c, d = CASES[name], RUN / name
    d.mkdir(parents=True, exist_ok=True)
    for f in (ROOT / 'bin' / 'dev').glob('*.dll'):
        t = d / f.name
        if t.exists():
            t.unlink()
        if f.name == 'dinput8.dll':
            shutil.copy2(f, t)
        else:
            os.link(f, t)
    shutil.copy2(ROOT / 'test' / 'fake_game.exe', d)
    (d / 'relink_hook.ini').write_text(f'[menu]\nframe_graph=1\n[upscaler]\nmode={c["up"]}\ndlss_quality=performance\n{c.get("more", "")}[fsr]\nquality=performance\n[xess]\nquality=performance\n[framegen]\nmode={c["fg"]}\n', 'ascii')
    for f in ('relink_hook.log',):
        (d / f).unlink(missing_ok=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith(('FAKE_', 'RELINK_'))}
    env |= {'FAKE_ADAPTER': 'NVIDIA', 'FAKE_GAMESC': '1', 'FAKE_HUD': '1', 'FAKE_PAN': '2', 'FAKE_PRESENT_SYNC': '1', 'RELINK_TEST_FRAMES': '1000000', **c['env'](seconds)}
    env['TEST_HIDDEN'] = '0' if name.startswith('fg_') or c['fg'] != 'off' else '1'  # frame generation needs a window that is really shown
    return subprocess.Popen([str(d / 'fake_game.exe'), 'jit'], cwd=d, env=env, stdout=open(d / 'stdout.txt', 'w'), stderr=subprocess.STDOUT)


def main():
    a = sys.argv[1:]
    opt = lambda k, v: int(a.pop(a.index(k) + 1)) if k in a else v
    seconds, most, pid = opt('--seconds', 60), opt('--max', 5), opt('--pid', 0)
    names = [x for x in a if not x.startswith('--')] or list(CASES)
    if pid:
        names, CASES['pid'] = ['pid'], None
    todo, live, bad = list(names), {}, 0
    while todo or live:
        while todo and len(live) < most:
            n = todo.pop(0)
            pr = None if pid else start(n, seconds)
            p = psutil.Process(pid or pr.pid)
            live[n] = dict(pr=pr, p=p, gpu=GpuMemory(p.pid), t=time.time(), rows=[])
        time.sleep(0.5)
        for n, x in list(live.items()):
            gone = x['pr'].poll() is not None if x['pr'] else not x['p'].is_running()
            if not gone:
                try:
                    x['rows'].append(sample(x['p'], x['gpu']))
                except psutil.Error:
                    gone = True
            if gone or time.time() - x['t'] > seconds:
                code = x['pr'].poll() if x['pr'] else None
                if x['pr'] and not gone:
                    x['pr'].kill(); x['pr'].wait()  # our own fake game
                log = '' if pid else (RUN / n / 'relink_hook.log').read_text('utf-8', 'replace') if (RUN / n / 'relink_hook.log').exists() else ''
                k = '' if pid else CASES[n]['count']
                extra = f' ({len(re.findall(k, log))} changes)' if k else ''
                ok, line = verdict(n, x['rows'][6:], log, extra)
                if gone:
                    ok, line = False, line + f' <- ENDED BY ITSELF (exit code {code})'
                hits = re.findall(r'^.*(?:exception 0x|device was lost|device removed|out of memory|0x8007000E).*$', log, re.M | re.I)
                if hits:
                    ok = False; line += '\n      ' + '\n      '.join(h[:200] for h in hits[:4])
                print(line, flush=True); bad += not ok
                (RUN / f'{n}.json').parent.mkdir(exist_ok=True); (RUN / f'{n}.json').write_text(json.dumps(x['rows']))
                del live[n]
    print('SOAK: ' + ('ALL PASSED' if not bad else f'{bad} FAILED'))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())

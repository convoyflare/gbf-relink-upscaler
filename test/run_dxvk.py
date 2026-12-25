r"""The mod under DXVK (Direct3D 11 on Vulkan, as Proton / Steam Deck use it), on Windows; no game needed. DXVK keeps one method table for all
contexts of a kind, so the hooks work differently there; NVIDIA DLSS and everything that shares pictures with Direct3D 12 is not available,
and the mod has to go on without it. Usage: run_dxvk.py <project folder> <folder with DXVK's d3d11.dll and dxgi.dll> [only-regex] [build folder]"""
import os, pathlib, re, shutil, stat, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
sys.path.insert(0, str(pathlib.Path(__file__).parent)); import gone
root, dxvk = pathlib.Path(sys.argv[1]).resolve(), pathlib.Path(sys.argv[2]).resolve(); only = sys.argv[3] if len(sys.argv) > 3 else ''
bins = pathlib.Path(sys.argv[4]).resolve() if len(sys.argv) > 4 else root / 'bin'; out = root / 'testrun_dxvk_now'
exe = next(p for p in (root / 'testrun_lang' / 'fake_game.exe', root / 'test' / 'fake_game.exe', root / 'testrun' / 'fake_game.exe') if p.exists())
INI = '[menu]\r\nmenu_key=home\r\nframe_graph=1\r\n[upscaler]\r\nmode={up}\r\ndlss_quality=performance\r\n{auto}[fsr]\r\nquality=performance\r\nbackend={back}\r\n[xess]\r\nquality=performance\r\n[framegen]\r\nmode={fg}\r\n'
cases = []


def case(name, mode, up='fsr', back='builtin', fg='off', build='dev', frames=400, auto='', env=None, want=(), never=(), frames_up=None):
    cases.append(dict(name=name, mode=mode, up=up, back=back, fg=fg, build=build, frames=frames, auto=auto, env=env or {}, want=want, never=never, frames_up=frames_up))


def run(c):
    d = out / c['name']; bad = []
    for f in d.rglob('*') if d.exists() else (): os.chmod(f, stat.S_IWRITE)
    gone.fresh(d)
    for f in (bins / ('dev' if c['build'] == 'dev' else '')).glob('*.dll'):
        if f.name == 'dinput8.dll': shutil.copy2(f, d)
        else:
            try: os.link(f, d / f.name)
            except OSError: shutil.copy2(f, d)
    for f in ('d3d11.dll', 'dxgi.dll'): shutil.copy2(dxvk / f, d)
    shutil.copy2(exe, d / 'fake_game.exe'); (d / 'relink_hook.ini').write_bytes(INI.format(**c).encode())
    env = {k: v for k, v in os.environ.items() if not k.startswith(('FAKE_', 'RELINK_', 'DXVK_'))} | dict(FAKE_ADAPTER='NVIDIA', FAKE_PRESENT_SYNC='1', RELINK_TEST_FRAMES=str(c['frames']), DXVK_LOG_LEVEL='warn', DXVK_LOG_PATH=str(d), TEST_HIDDEN='1' if c['fg'] == 'off' else '0') | c['env'] # frame generation needs a window that is really shown
    p = subprocess.Popen([str(d / 'fake_game.exe'), c['mode']], cwd=d, env=env, stdout=open(d / 'stdout.txt', 'w'), stderr=subprocess.STDOUT, creationflags=0x08000000)
    r = gone.wait(p, 90, d / 'relink_hook.log')
    if r != 0: bad.append('did not end within 90 s' if r is None else f'exit code {r:#x}')
    log = (d / 'relink_hook.log').read_text('utf-8', 'replace') if (d / 'relink_hook.log').exists() else ''; text = log + (d / 'stdout.txt').read_text('utf-8', 'replace')
    bad += [f'missing /{w}/' for w in ('shared class vtable, e.g. DXVK', *c['want']) if not re.search(w, text)] + [f'unexpected /{w}/' for w in ('exception 0x', 'hook cycle', *c['never']) if re.search(w, text)]
    if '[game exited normally]' not in log: bad.append('no clean end')
    n = max(map(int, re.findall(r'evaluated (\d+), run without capture' if c['build'] == 'dev' else r'evaluate #(\d+) ', log)), default=0) # normal version: only logged at the camera cut in frame 121
    if c['frames_up'] and n < c['frames_up']: bad.append(f'only {n} frames upscaled, at least {c["frames_up"]} expected')
    line = f'{"FAIL" if bad else "PASS"}  {c["name"]}' + (f'  ({n} frames upscaled)' if n else '')
    print('\n'.join([line] + ['        ' + b for b in bad]), flush=True); return not bad


up = 'FSR \\(built-in\\)'
case('first_draws', 'imm')
case('threads', 'perfmt')
case('dlss_falls_back', 'jit', up='dlss', want=('DLSS: not available',))
case('fsr_auto', 'jit', back='auto', want=(up,), frames_up=300)
case('fsr_builtin', 'jit', want=(up,), frames_up=300)
case('fsr_builtin_release', 'jit', build='rel', want=(up,), frames_up=110)
case('fsr_auto_resolution', 'dyn', auto='auto_resolution=1\r\nauto_target_fps=120\r\n', want=(up,))
case('xess_falls_back', 'jit', up='xess')
case('resize', 'win', env={'FAKE_RESIZE_EVERY': '60'}, want=('ResizeBuffers',))
for fg in ('dlssg', 'fsrfg', 'xefg'): case(f'framegen_{fg}', 'jit', fg=fg, frames=900, want=(up, 'frame generation: '), frames_up=300)
case('framegen_release', 'jit', fg='fsrfg', build='rel', frames=900, want=(up, 'frame generation: '), frames_up=110)
todo = [c for c in cases if re.search(only, c['name'])]
with ThreadPoolExecutor(2) as ex: ok = list(ex.map(run, todo))
print('DXVK TESTS: ' + ('ALL PASSED' if all(ok) else f'{ok.count(False)} FAILED')); sys.exit(not all(ok))

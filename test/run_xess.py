r"""XeSS (no game needed): every quality level, and a render size it does not support: said once, not in every frame, and asked again
when XeSS is chosen again. Automatic resolution: one context for all sizes. DLSS, FSR and XeSS: what lies beside the picture in larger input
textures does not matter. Usage: run_xess.py <project folder>"""
import os, pathlib, shutil, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
root = pathlib.Path(sys.argv[1]).resolve(); out = root / 'testrun_xess'
exe = next(p for p in (root / 'testrun_lang' / 'fake_game.exe', root / 'testrun' / 'fake_game.exe', root / 'test' / 'fake_game.exe') if p.exists())
NO = 'outside every XeSS quality range'


def run(name, size, frames=400, seq='', said=0, made=1, key='quality'):
    d = out / name; shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True); bad = []
    for f in (root / 'bin' / 'dev').glob('*.dll'): shutil.copy2(f, d) if f.name == 'dinput8.dll' else os.link(f, d / f.name)
    shutil.copy2(exe, d / 'fake_game.exe'); (d / 'relink_hook.ini').write_text('[upscaler]\nmode=xess\n[xess]\nquality=' + key + '\n', 'ascii')
    env = {k: v for k, v in os.environ.items() if not k.startswith(('FAKE_', 'RELINK_'))} | dict(FAKE_ADAPTER='NVIDIA', FAKE_RENDER=size, FAKE_PRESENT_SYNC='1', RELINK_TEST_FRAMES=str(frames), RELINK_TEST_FGSEQ=seq,
                                                                                                      RELINK_TEST_NATIVE='1' if key == 'native_aa' else '')
    try: r = subprocess.run([str(d / 'fake_game.exe'), 'jit'], cwd=d, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=90, creationflags=0x08000000).returncode
    except subprocess.TimeoutExpired: r = -1
    log = (d / 'relink_hook.log').read_text('utf-8', 'replace') if (d / 'relink_hook.log').exists() else ''
    if r: bad.append(f'exit code {r & 0xFFFFFFFF:#x}')
    if log.count(NO) != said: bad.append(f'refused {log.count(NO)} times instead of {said}')
    if log.count('XeSS: context created') != made: bad.append(f'{log.count("XeSS: context created")} contexts instead of {made}')
    if '[game exited normally]' not in log: bad.append('no clean end')
    print(f'{"FAIL" if bad else "PASS"}  {name} ({size})' + (': ' + '; '.join(bad) if bad else ''), flush=True)
    return bool(bad)


def go(name, ini, env, frames=400):
    """One run in its own folder -> (what is wrong, its log, its folder)."""
    d = out / name; shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True); bad = []
    for f in (root / 'bin' / 'dev').glob('*.dll'): shutil.copy2(f, d) if f.name == 'dinput8.dll' else os.link(f, d / f.name)
    shutil.copy2(exe, d / 'fake_game.exe'); (d / 'relink_hook.ini').write_text(ini, 'ascii')
    e = {k: v for k, v in os.environ.items() if not k.startswith(('FAKE_', 'RELINK_', 'JIT_'))} | dict(FAKE_ADAPTER='NVIDIA', FAKE_PRESENT_SYNC='1', RELINK_TEST_FRAMES=str(frames)) | env
    if 'JIT_OUT' in e: e['JIT_OUT'] = str(d)
    try: r = subprocess.run([str(d / 'fake_game.exe'), 'jit'], cwd=d, env=e, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=90, creationflags=0x08000000).returncode
    except subprocess.TimeoutExpired: r = -1
    log = (d / 'relink_hook.log').read_text('utf-8', 'replace') if (d / 'relink_hook.log').exists() else ''
    if r: bad.append(f'exit code {r & 0xFFFFFFFF:#x}')
    if '[game exited normally]' not in log: bad.append('no clean end')
    return bad, log, d


AUTO = 'auto_resolution=1\nauto_target_fps=60\nauto_min_percent={}\n'


def auto(name, low, setting, sizes, skipped, frames=600):
    """Automatic resolution while the size changes every 120 frames (50, 40, 33 % of the output): one context, inputs made once."""
    bad, log, _ = go(name, '[upscaler]\nmode=xess\n' + AUTO.format(low) + '[xess]\nquality=balanced\n', dict(FAKE_DYN='1', RELINK_TEST_MAXIN='1'), frames)
    want = ['XeSS: shared input textures 1920x1080 (motion 1920x1080 fmt 34, colour fmt 28), largest size for automatic resolution', f'XeSS: automatic resolution uses the quality setting {setting} (accepts {sizes})', 'automatic resolution: 0.0% -> ']
    bad += [f'missing: {w}' for w in want if w not in log]
    for what, n in (('XeSS: context created', 1), ('XeSS: shared input textures', 1), ("outside what automatic resolution's setting accepts", skipped), ('frame skipped', 0)):
        if log.count(what) != n: bad.append(f'"{what}" {log.count(what)} times instead of {n}')
    bad += [l[15:120] for l in log.splitlines() if 'failed' in l and 'failed 0' not in l]
    print(f'{"FAIL" if bad else "PASS"}  {name}' + (': ' + '; '.join(bad) if bad else ''), flush=True)
    return bool(bad)


SIZES = {'xess': ('640x360', '1114x626', '1632x918'), 'dlss': ('960x540', '1114x626', '1632x918'), 'fsr': ('640x360', '1114x626', '1632x918'), 'fsr built in': ('1114x626',)}
LEAKS = [('xess', z) for z in SIZES['xess']] + [('fsr', '1114x626')]   # src\margin.h: here the upscaler does read what is beside the picture
NOISE = {'fsr built in': 1000}   # it is not repeatable to the last pixel: up to 121 of the 2 million differed between equal runs. The others are.


def beside(up, size):
    """The picture lies in the corner of larger input textures: what is beside it must not change the upscaled picture (1920x1080)."""
    import numpy as np
    ini = f'[upscaler]\nmode={up.split()[0]}\n' + AUTO.format(33) + f'[fsr]\nbackend={"builtin" if up == "fsr built in" else "amd_runtime"}\n'; pics, bad = {}, []
    kinds = {'clean': '0', 'rubbish': '1'} | ({'left there': '2'} if (up, size) in LEAKS else {})
    for k, v in kinds.items():
        b, log, d = go(f'beside_{up}_{size}_{v}'.replace(' ', '_'), ini, dict(FAKE_RENDER=size, FAKE_OUT='1920x1080', FAKE_STRIP='2', JIT_OUT='1', RELINK_TEST_MAXIN='1920x1080', RELINK_TEST_BESIDE=v, FAKE_PAN='1.5', RELINK_TEST_FIXEDDT='1'), 200)
        bad += b; raw = sorted(d.glob('jt_*.raw')); lines = log.count('test: rubbish beside the ' + size)
        if ('internal textures for 1920x1080 ->' if up == 'fsr built in' else 'largest size for automatic resolution') not in log: bad.append('inputs not at the largest size')
        if f'evaluate #3 {size} -> 1920x1080' not in log: bad.append('not upscaled')
        if (lines > 0) != (v != '0'): bad.append(f'{k}: rubbish {lines} times')
        if raw: pics[k] = np.fromfile(raw[-1], np.uint8).reshape(1080, 1920, 4)[..., :3].astype(int)
    def differ(k):
        diff = np.abs(pics['clean'] - pics[k]).max(axis=2); ys, xs = np.nonzero(diff)
        return len(ys) > (NOISE.get(up, 0) if k == 'rubbish' else 0) and f'{len(ys)} pixels differ, by up to {diff.max()}, from {1919 - xs.max()} to {1919 - xs.min()} from the right edge, {1079 - ys.max()} to {1079 - ys.min()} from the bottom'
    note = ''
    if len(pics) < len(kinds): bad.append('no pictures')
    else:
        if pics['clean'].max() - pics['clean'].min() < 50: bad.append('nothing in the picture')
        if differ('rubbish'): bad.append(differ('rubbish'))
        if 'left there' in pics:
            note = f"; without what the mod does about it: {differ('left there') or 'no difference'}"
            if not differ('left there'): bad.append('the test does not see it either')
    print(f'{"FAIL" if bad else "PASS"}  what is beside the picture, {up} ({size}){note}' + (': ' + '; '.join(bad) if bad else ''), flush=True)
    return bool(bad)


CASES = [('ultra_performance', '640x360'), ('performance', '960x540'), ('balanced', '1130x636'), ('quality', '1280x720'), ('native', '1920x1080', 400, '', 0, 1, 'native_aa'),
         ('too_small', '300x168', 700, '300:@taa,400:@xess', 2, 0)]
MORE = [lambda: auto('auto_from_33', 33, 'Ultra Performance', '640x360 to 1920x1080', 0),
        lambda: auto('auto_from_50', 50, 'Balanced', '960x540 to 1920x1080', 10)] + [lambda u=u, z=z: beside(u, z) for u, sizes in SIZES.items() for z in sizes]
with ThreadPoolExecutor(3) as pool: fails = sum(pool.map(lambda c: c(), [lambda c=c: run(*c) for c in CASES] + MORE))     # three at a time, each in its own folder
print('XESS TESTS: ' + (f'{fails} FAILED' if fails else 'ALL PASSED')); sys.exit(1 if fails else 0)

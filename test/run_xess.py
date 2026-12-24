r"""XeSS (no game needed): every quality level, and a render size it does not support: said once, not in every frame, and asked again
when XeSS is chosen again. Usage: run_xess.py <project folder>"""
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


CASES = [('ultra_performance', '640x360'), ('performance', '960x540'), ('balanced', '1130x636'), ('quality', '1280x720'), ('native', '1920x1080', 400, '', 0, 1, 'native_aa'),
         ('too_small', '300x168', 700, '300:@taa,400:@xess', 2, 0)]
with ThreadPoolExecutor(3) as pool: fails = sum(pool.map(lambda c: run(*c), CASES))     # three at a time, each in its own folder
print('XESS TESTS: ' + (f'{fails} FAILED' if fails else 'ALL PASSED')); sys.exit(1 if fails else 0)

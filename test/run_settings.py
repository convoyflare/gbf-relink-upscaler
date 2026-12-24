r"""The settings file (no game needed): saved in one go, kept as a link, write-protected, in a folder with unusual letters. Usage: run_settings.py <project folder>"""
import os, shutil, stat, subprocess, sys, threading, pathlib
from concurrent.futures import ThreadPoolExecutor
root = pathlib.Path(sys.argv[1]).resolve(); out = root / 'testrun_settings'; cases = []
exe = next(p for p in (root / 'testrun_lang' / 'fake_game.exe', root / 'testrun' / 'fake_game.exe', root / 'test' / 'fake_game.exe') if p.exists())
INI = '[menu]\r\nmenu_key=home\r\n[upscaler]\r\nmode=fsr\r\ndlss_quality=custom\r\ndlss_custom_percent=55\r\n[fsr]\r\nbackend=builtin\r\n[latency]\r\nfps_limit=50\r\n[framegen]\r\nfps_limit=30\r\n'


def case(*a, **k): cases.append((a, k))


def run(name, build='dev', before=None, during=None, frames=400, change='100:40', want=(), never=(), ini_has=('mode=fsr', 'dlss_custom_percent=55', 'fps_limit=40', 'menu_key=home'), ini_lacks=()):
    d = out / name; bad = []
    for f in d.glob('*') if d.exists() else (): os.chmod(f, stat.S_IWRITE)
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    for f in (root / 'bin' / ('dev' if build == 'dev' else '')).glob('*.dll'): shutil.copy2(f, d) if f.name == 'dinput8.dll' else os.link(f, d / f.name)
    shutil.copy2(exe, d / 'fake_game.exe'); ini = d / 'relink_hook.ini'; ini.write_bytes(INI.encode())
    if before: before(ini)
    env = {k: v for k, v in os.environ.items() if not k.startswith(('FAKE_', 'RELINK_'))} | dict(FAKE_ADAPTER='NVIDIA', FAKE_PRESENT_SYNC='1', RELINK_TEST_FRAMES=str(frames), RELINK_TEST_FGSEQ=change)
    p = subprocess.Popen([str(d / 'fake_game.exe'), 'win'], cwd=d, env=env, stdout=open(d / 'stdout.txt', 'w'), stderr=subprocess.STDOUT, creationflags=0x08000000)
    if during: during(ini)
    try: p.wait(90)
    except subprocess.TimeoutExpired: p.kill(); bad.append('did not end')
    if p.returncode: bad.append(f'exit code {p.returncode & 0xFFFFFFFF:#x}')
    log = (d / 'relink_hook.log').read_text('utf-8', 'replace') if (d / 'relink_hook.log').exists() else ''; text = ini.read_text('utf-8', 'replace')
    bad += [f'the log lacks "{w}"' for w in want if w not in log] + [f'the log has "{w}"' for w in never if w in log] + [f'the settings lack "{w}"' for w in ini_has if w not in text] + [f'the settings have "{w}"' for w in ini_lacks if w in text]
    if '[game exited normally]' not in log: bad.append('no clean end')
    if (d / 'relink_hook.ini.new').exists(): bad.append('relink_hook.ini.new is left over')
    if log.count('could not write') > 3: bad.append(f'the failure is logged {log.count("could not write")} times')
    if name == 'link' and (os.stat(ini).st_nlink != 2 or (out / 'link_source.ini').read_bytes() != ini.read_bytes()): bad.append('no link any more')
    for f in d.glob('*.ini'): os.chmod(f, stat.S_IWRITE)
    print(f'{"FAIL" if bad else "PASS"}  {name}' + (': ' + '; '.join(bad) if bad else ''), flush=True)
    return bool(bad)


def link(ini): t = out / 'link_source.ini'; t.unlink(missing_ok=True); ini.replace(t); os.link(t, ini)
def lock(ini): os.chmod(ini, stat.S_IREAD)
def unlock_later(ini): threading.Timer(4, lambda: os.chmod(ini, stat.S_IWRITE)).start()
def hold(ini): globals()['held'] = open(ini, 'rb')     # shared for reading and writing, not for deleting: it cannot be replaced


case('plain', want=('settings saved', 'menu key: Home'), never=('could not write',))
case('link', before=link, want=('settings saved',), never=('could not write',))
case('held_open', before=hold, want=('settings saved',), never=('could not write',))
case('locked', before=lock, want=('could not write relink_hook.ini', 'menu key: Home'), never=('settings saved',), ini_has=('mode=fsr', 'fps_limit=30'), ini_lacks=('fps_limit=40',))
case('locked_for_a_while', before=lock, during=unlock_later, frames=900, want=('could not write relink_hook.ini', 'settings saved'))
for n, name in enumerate(('Игра', 'ゲーム 遊び', 'Größe é ñ ł', '游戏 게임', 'emoji \U0001F600')): case('letters ' + name, want=('settings saved', 'menu key: Home'), never=('could not write',))
with ThreadPoolExecutor(4) as pool: fails = sum(pool.map(lambda c: run(*c[0], **c[1]), cases))     # four at a time, each in its own folder
if 'held' in globals(): held.close()
print('SETTINGS TESTS: ' + (f'{fails} FAILED' if fails else 'ALL PASSED')); sys.exit(1 if fails else 0)

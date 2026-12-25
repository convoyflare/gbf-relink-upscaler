"""Runs find_test.exe, several cases at the same time. Usage: run_find.py <find_test.exe> [<image.npy> <truth.json> ...] (see run_find.cmd)"""
import concurrent.futures as cf, os, pathlib, re, subprocess, sys, winreg

def game():
    if os.environ.get('RELINK_EXE'): return pathlib.Path(os.environ['RELINK_EXE'])
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r'Software\Valve\Steam') as k: steam = pathlib.Path(winreg.QueryValueEx(k, 'SteamPath')[0])
    except OSError: return None # no Steam here
    roots = [steam] + [pathlib.Path(p.replace('\\\\', '\\')) for p in re.findall(r'"path"\s+"([^"]+)"', (steam / 'steamapps/libraryfolders.vdf').read_text('utf-8', 'replace'))]
    for r in roots:
        exe = r / 'steamapps/common/Granblue Fantasy Relink/granblue_fantasy_relink.exe'
        if exe.exists(): return exe

def run(name, *a):
    r = subprocess.run([str(x) for x in a], capture_output=True, text=True); out = r.stdout.strip()
    less = re.match('(move|changed|files|layout)', name) and not re.search(r'\b0 refused', out) # small updates: refusing is right, but here it would mean that the finder has got worse
    return name, r.returncode == 0 and not less, out + ('\nsomething was refused' if less else '')

test, rest = pathlib.Path(sys.argv[1]).resolve(), sys.argv[2:]; jobs = []
if rest: jobs = [(pathlib.Path(rest[i]).name, test, rest[i], rest[i + 1]) for i in range(0, len(rest), 2)]
else:
    exe = game()
    if exe: jobs = [('game', test, exe), ('damage', test, exe, 'damage', 60)]
    else: print('the game is not installed here: only the other programs are tried')
    jobs.append(('lies', test, 'lies'))
    for n in ('notepad.exe', 'explorer.exe', 'System32/mmc.exe', 'System32/shell32.dll', 'System32/ntdll.dll', 'System32/d3d11.dll'):
        p = pathlib.Path(os.environ['SystemRoot']) / n
        if p.exists(): jobs.append((p.name, test, p, 'none'))
bad = 0
with cf.ThreadPoolExecutor(4) as pool:
    for name, ok, out in pool.map(lambda j: run(*j), jobs): print(f"{'PASS' if ok else 'FAIL'}  {name}: " + out.replace('\n', '\n      ')); bad += not ok
print('FINDER TESTS: ' + ('ALL PASSED' if not bad else f'{bad} FAILED')); sys.exit(1 if bad else 0)

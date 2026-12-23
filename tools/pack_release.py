"""Builds the release packages from bin/ (run build.cmd first). Needs Python 3 and 7-Zip; writes nothing outside --out.

  python tools\\pack_release.py [--out release] [--sdk ..\\sdk] [--7z <path of 7z.exe>]

Packages, <v> = RELINK_VERSION in src/overlay.h:
  RelinkUpscaler_<v>.7z / .zip                   the mod; the same files in both
  RelinkUpscaler_<v>_FrameGeneration.7z / .zip   optional add-on: Intel's, NVIDIA's and AMD's frame generation DLLs, not in the main package
  SHA256SUMS.txt                                 check with: sha256sum -c SHA256SUMS.txt
The .zip files are for systems that cannot open .7z.

It stops, and leaves no packages, when bin/dinput8.dll is not a release build of these sources (developer build, other
version, older than a source file, or a user folder's path inside it), when another vendor's DLL is not byte for byte
the SDK's own or not named in the texts, or when a file read back from a finished package differs from the original. The packages hold the files
listed here and nothing else, so .pdb, .lib and .exp files cannot get in; each package is checked for them anyway.
"""
import argparse, hashlib, os, re, shutil, subprocess, sys, tempfile, zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FFX = 'FidelityFX/Kits/FidelityFX/signedbin'
VENDOR = {'nvngx_dlss.dll': 'DLSS/lib/Windows_x86_64/rel', 'amd_fidelityfx_loader_dx12.dll': FFX, # name in bin/ -> folder in the SDK
          'amd_fidelityfx_upscaler_dx12.dll': FFX, 'libxess.dll': 'XeSS/bin'}
TEXTS = ['INSTALL.md', 'LICENSE.txt', 'THIRD_PARTY_NOTICES.txt']
XESS_TEXTS = {'libxess_LICENSE.txt': 'XeSS/LICENSE.txt', 'libxess_third_party_programs.txt': 'XeSS/third-party-programs.txt'}
FG_VENDOR = {'libxess_fg.dll': 'XeSS/bin', 'libxell.dll': 'XeSS/bin', 'nvngx_dlssg.dll': 'DLSS/lib/Windows_x86_64/rel',
             'amd_fidelityfx_framegeneration_dx12.dll': FFX}
FG_TEXTS = {'libxess_fg_LICENSE.txt': 'XeSS/LICENSE.txt', 'libxess_fg_third_party_programs.txt': 'XeSS/third-party-programs.txt', # own names: both packages go into one folder
            'nvngx_dlssg_LICENSE.txt': 'DLSS/LICENSE.txt', 'amd_fidelityfx_framegeneration_LICENSE.txt': 'FidelityFX/docs/license.md'}
NEVER = ('.pdb', '.lib', '.exp', '.obj', '.ilk', '.log', '.ini', '.cmd', '.bat', '.ps1', '.exe')


class Refused(Exception):
    pass


def sha(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def need(path):
    if not path.is_file():
        raise Refused(f'{path.name} not found ({path.parent.name}/): run build.cmd first, or check --sdk')
    return path


def version():
    m = re.search(r'#define RELINK_VERSION "([^"]+)"', (ROOT / 'src/overlay.h').read_text(encoding='utf-8'))
    if not m or not re.fullmatch(r'v[0-9A-Za-z.\-]+', m.group(1)):
        raise Refused('RELINK_VERSION not found in src/overlay.h')
    return m.group(1)


def check_build(dll, ver):
    """The mod's own DLL must be the release build of the sources next to this script."""
    b = dll.read_bytes()
    wide = lambda s: s.encode('utf-16-le')
    if b'developer build' in b or b'RELINK_TEST_' in b or wide('RELINK_TEST_') in b:
        raise Refused('bin/dinput8.dll is a developer build')
    if f'relink_hook {ver} '.encode() not in b:
        raise Refused(f'bin/dinput8.dll is not version {ver}: run build.cmd')
    low = b.lower()
    for s in ('\\users\\', '/users/', str(ROOT).lower(), ROOT.as_posix().lower()): # would hold the Windows user name
        if s.encode() in low or wide(s) in low:
            raise Refused('bin/dinput8.dll holds the path of a folder on this PC: not built by build.cmd?')
    newest = max((p for p in (ROOT / 'src').rglob('*') if p.is_file()), key=lambda p: p.stat().st_mtime)
    if newest.stat().st_mtime > dll.stat().st_mtime:
        raise Refused(f'bin/dinput8.dll is older than src/{newest.relative_to(ROOT / "src").as_posix()}: run build.cmd')


def find_7z(given):
    for p in (given, shutil.which('7z'), *(Path(os.environ[v]) / '7-Zip/7z.exe' for v in ('ProgramFiles', 'ProgramW6432') if v in os.environ)):
        if p and Path(p).is_file():
            return str(p)
    raise Refused('7z.exe not found: install 7-Zip or give --7z')


def make_zip(out, files):
    with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for name, src in files.items():
            z.write(src, name)


def make_7z(out, files, exe, work):
    stage = work / out.stem
    stage.mkdir()
    for name, src in files.items():
        shutil.copy2(src, stage / name)
    # BCJ instead of 7-Zip's default BCJ2 and a 64 MB dictionary: same size within 0.1 %, opened by more programs, less memory
    r = subprocess.run([exe, 'a', '-t7z', '-mx=9', '-md=64m', '-mf=BCJ', '-bd', '-y', str(out.resolve()), *files], cwd=stage, capture_output=True, text=True, errors='replace')
    if r.returncode:
        raise Refused(f'7-Zip failed on {out.name}: {(r.stderr or r.stdout).strip()[-400:]}')


def verify(out, files, exe, work):
    """Unpacks the finished package and compares every file with the original."""
    back = work / (out.name + '.back')
    if out.suffix == '.zip':
        with zipfile.ZipFile(out) as z:
            z.extractall(back)
    elif subprocess.run([exe, 'x', '-bd', '-y', f'-o{back}', str(out.resolve())], capture_output=True).returncode:
        raise Refused(f'{out.name} cannot be unpacked')
    got = {p.relative_to(back).as_posix(): p for p in back.rglob('*') if p.is_file()}
    if set(got) != set(files):
        raise Refused(f'{out.name}: wrong file list: {sorted(set(got) ^ set(files))}')
    for name, p in got.items():
        if name.lower().endswith(NEVER):
            raise Refused(f'{out.name}: {name} must not be shipped')
        if sha(p) != sha(files[name]):
            raise Refused(f'{out.name}: {name} differs from the original')
    shutil.rmtree(back)


def run(a):
    ver, bin_, sdk = version(), ROOT / 'bin', a.sdk.resolve()
    base = f'RelinkUpscaler_{ver}'
    a.out.mkdir(parents=True, exist_ok=True)
    sums = a.out / 'SHA256SUMS.txt'
    outs, fg_outs = ([a.out / (base + add + ext) for ext in ('.7z', '.zip')] for add in ('', '_FrameGeneration'))
    for p in (sums, *outs, *fg_outs):                                     # before the checks: a refused run must not leave packages of an
        p.unlink(missing_ok=True)                               # earlier run that look current (and 7-Zip would add to an old one)
    exe = find_7z(a.sevenzip)
    check_build(need(bin_ / 'dinput8.dll'), ver)
    for name, folder in (VENDOR | FG_VENDOR).items():
        if sha(need(bin_ / name)) != sha(need(sdk / folder / name)):
            raise Refused(f'bin/{name} differs from the SDK copy')
    for text, names in (('THIRD_PARTY_NOTICES.txt', [*VENDOR, *FG_VENDOR, *FG_TEXTS]), ('dist/FRAME_GENERATION.txt', [*FG_VENDOR, *FG_TEXTS])):
        missing = [n for n in names if n not in need(ROOT / text).read_text(encoding='utf-8')]
        if missing:
            raise Refused(f'{text} does not name {", ".join(missing)}')
    main = {n: need(bin_ / n) for n in ('dinput8.dll', *VENDOR)} | {n: need(ROOT / n) for n in TEXTS}
    main |= {n: need(sdk / src) for n, src in XESS_TEXTS.items()}
    addon = {n: need(bin_ / n) for n in FG_VENDOR} | {n: need(sdk / src) for n, src in FG_TEXTS.items()}
    addon['FRAME_GENERATION.txt'] = need(ROOT / 'dist/FRAME_GENERATION.txt')
    if set(main) & set(addon):
        raise Refused(f'in both packages: {sorted(set(main) & set(addon))}')
    if 'libxess_fg.dll'.encode('utf-16-le') not in (bin_ / 'dinput8.dll').read_bytes():
        print('WARNING: this dinput8.dll has no frame generation: do not publish the add-on with it')
    todo = [(out, main) for out in outs] + [(out, addon) for out in fg_outs]
    try:
        with tempfile.TemporaryDirectory(prefix='pack_', dir=a.out) as t:
            for out, files in todo:
                if out.suffix == '.zip':
                    make_zip(out, files)
                else:
                    make_7z(out, files, exe, Path(t))
                verify(out, files, exe, Path(t))
                print(f'{out.name}: {out.stat().st_size:,} bytes, {len(files)} files, read back and compared')
        sums.write_text(''.join(f'{sha(p)} *{p.name}\n' for p, _ in todo), encoding='ascii', newline='\n')
    except BaseException:
        for p, _ in todo:
            p.unlink(missing_ok=True)
        raise
    for title, files in ((base, main), (base + '_FrameGeneration', addon)):
        print(f'{title}: contents')
        for name, p in files.items():
            print(f'  {p.stat().st_size:>11,}  {name}')


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description='Builds the release packages from bin/.')
    ap.add_argument('--out', type=Path, default=ROOT / 'release', help='output folder (default: release, ignored by git)')
    ap.add_argument('--sdk', type=Path, default=ROOT.parent / 'sdk', help='SDK folder (default: ../sdk)')
    ap.add_argument('--7z', dest='sevenzip', help='path of 7z.exe')
    try:
        run(ap.parse_args())
    except Refused as e:
        sys.exit(f'REFUSED: {e}')
    print('PACK OK')

"""How a program ended, as soon as that is known. Windows keeps an ended process until each of its threads has had the processor once more, and NVIDIA's
driver has about 50 of the lowest priority: on a PC that is busy with something else this has taken more than a minute, which looks like a hang."""
import ctypes, shutil, subprocess, time
from ctypes import wintypes
_code = ctypes.WinDLL('kernel32').GetExitCodeProcess; _code.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]


def wait(p, timeout, log=None, whole=False):
    """p: a subprocess.Popen -> its exit code, or None: it hangs and is stopped, after so many seconds, or while its DLLs say goodbye.
    The code is known a little before that goodbye: log is the mod's log, its last line comes then. Up to 20 seconds for it, and for a program without a log.
    With a log it does not wait any longer than that: a crash after that line is not seen.
    whole: until nothing of the process is left (its files are free then)."""
    said = lambda: log and log.exists() and b'[game exited normally]' in log.read_bytes()[-100:]
    end = time.monotonic() + timeout; code = wintypes.DWORD(259)
    while code.value == 259 and time.monotonic() < end:
        if not _code(int(p._handle), ctypes.byref(code)): raise ctypes.WinError()
        if code.value == 259: time.sleep(0.05)
    if code.value == 259: p.kill(); return None
    end = time.monotonic() + (timeout if whole else 20)
    while p.poll() is None and time.monotonic() < end:
        if not whole and said(): break
        time.sleep(0.05)
    if p.poll() is None and log and not said(): p.kill(); return None
    if not _code(int(p._handle), ctypes.byref(code)): raise ctypes.WinError() # once more: it can still crash while it says goodbye
    return code.value


def fresh(d, timeout=120):
    """d is an empty folder afterwards. What is left of a program from the round before can still hold its files."""
    end = time.monotonic() + timeout
    while True:
        shutil.rmtree(d, ignore_errors=True)
        try: return d.mkdir(parents=True)
        except OSError:
            if time.monotonic() > end: raise
            time.sleep(0.5)


def run(args, timeout, log=None, whole=False, **how): # no pipes: a pipe stays open until nothing is left either
    return wait(subprocess.Popen(args, creationflags=0x08000000, **how), timeout, log, whole)

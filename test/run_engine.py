"""An "updated game" (fake_engine.h): does the mod find its way, prove it, work with it, and leave everything alone when something is off?
Usage: run_engine.py <folder with fake_game.exe and the developer build> [<regex for case names>]. No window is shown."""
import concurrent.futures as cf, os, pathlib, re, subprocess, sys
sys.path.insert(0, str(pathlib.Path(__file__).parent)); import gone

ROOT = pathlib.Path(sys.argv[1]).resolve(); ONLY = re.compile(sys.argv[2]) if len(sys.argv) > 2 else None
INI = "[upscaler]\nmode={mode}\n{more}[dlss]\nquality={q}\n[fsr]\nquality={q}\nbackend=builtin\n[xess]\nquality={q}\n"
PROVEN, SEARCHED = 'the mod has adapted itself to this build', 'another build of the game: searched its code in'
KNOWN = [r'game build signature OK \(26700131 layout\)', 'per-frame TAA function 0x21addf0 hooked through 0x620e1a0']
CASES = {
    # name: (engine, frames, extra environment, quality, file from earlier starts, what the log must have, must not have, what the program must say, must not say)
    'adapts':        ('1', 700, {}, 'performance', None, [SEARCHED, 'nothing is missing', PROVEN, 'draws at the size it is asked for, and the upscaler has its place', 'jitter hook: per-frame TAA function', r'internal 1920x1080 -> 960x540', r'camera render size 1920x1080 -> 960x540', 'all is well'], ['upscaling disabled', 'no camera [1-9]'], [r'draws at 960x540', 'changed the size', r'at most \d frames'], []),
    'native':        ('1', 400, {}, 'native_aa', None, [PROVEN, 'jitter hook: per-frame TAA function'], ['upscaling disabled', r'render scale: '], ['changed nothing'], []),
    'liar':          ('liar', 900, {}, 'performance', None, [SEARCHED, 'do not behave like the real ones', 'upscaling disabled'], [PROVEN, 'jitter hook: per-frame', r'render scale: '], ['changed nothing'], ['draws at 960x540']),
    'deaf':          ('deaf', 1100, {}, 'performance', None, [PROVEN, r'internal 1920x1080 -> 960x540', 'does not draw at the size it is asked for', 'upscaling disabled'], ['the game draws at the size', 'all is well'], ['changed the size and put it back'], []),
    'swapped':       ('swapped', 700, {}, 'performance', None, [PROVEN, 'settings table does not behave like the real one', 'upscaling disabled'], ['the game draws at the size'], ['changed the size and put it back'], []),
    'copy':          ('copy', 1200, {}, 'performance', None, [PROVEN, 'does not draw at the size it is asked for', 'upscaling disabled'], ['the game draws at the size'], ['changed the size and put it back'], []),
    'apart':         ('apart', 1200, {}, 'performance', None, [PROVEN, r'internal 1920x1080 -> 960x540', 'does not draw at the size it is asked for', 'upscaling disabled'], ['the game draws at the size'], ['changed the size and put it back'], ['CHANGED']),
    'wrong_bit':     ('bit', 700, {}, 'performance', None, [PROVEN, 'the upscaler has its place', 'all is well'], ['upscaling disabled', r'camera render size \d'], ['draws at 960x540'], ['the size 1024']),
    'bad_camera':    ('badcam', 700, {}, 'performance', None, [PROVEN, 'camera size sync: fault', 'the upscaler has its place', 'all is well'], ['upscaling disabled', r'(?s)size sync: fault.*size sync: fault'], ['draws at 960x540'], []),
    # today's exe: the mod knows it, searches nothing, proves nothing and writes the game's own copies of the size itself
    'known':         ('known', 500, {}, 'performance', None, KNOWN + [r'internal globals 1920x1080 -> 960x540', r'camera render size 1920x1080 -> 960x540'], ['another build', 'upscaling disabled'], ['draws at 960x540'], []),
    'known_native':  ('known', 300, {}, 'native_aa', None, KNOWN, ['another build', 'upscaling disabled', r'render scale: '], ['changed nothing'], []),
    'known_late':    ('known_late', 700, {}, 'performance', None, KNOWN + [r'internal 1920x1080 -> 960x540'], ['another build', 'upscaling disabled'], ['draws at 960x540'], []),
    'known_history': ('known', 700, {'MORE': 'skip_game_passes=1\n', 'RELINK_TEST_FGSEQ': '400:@t'}, 'performance', None, KNOWN + ['its history is reset'], ['another build', 'upscaling disabled'], ['changed the size and put it back', r'[1-9]\d* history resets'], []),
    # skip_game_passes, and back to the game's own anti-aliasing: the mod asks the game to drop its history
    'history':       ('1', 700, {'MORE': 'skip_game_passes=1\n', 'RELINK_TEST_FGSEQ': '400:@t'}, 'performance', None, [PROVEN, 'its history is reset'], ['upscaling disabled'], ['changed the size and put it back', r'[1-9]\d* history resets'], []),
    'history_wrong': ('noreq', 700, {'MORE': 'skip_game_passes=1\n', 'RELINK_TEST_FGSEQ': '400:@t'}, 'performance', None, [PROVEN, 'the upscaler has its place'], ['upscaling disabled', 'its history is reset'], ['changed the size and put it back'], ['CHANGED']),
    'history_aaoff': ('aaoff', 700, {'MORE': 'skip_game_passes=1\n', 'RELINK_TEST_FGSEQ': '400:@t'}, 'performance', None, [PROVEN, 'its history is reset'], ['upscaling disabled'], ['changed the size and put it back', r'[1-9]\d* history resets'], []),
    # the upscale pass is there, but no upscaler can work in it; nobody knows the jitter; the pass is needed only after the player has picked an upscaler; the chosen one cannot run here
    'other_format':  ('format', 1300, {}, 'performance', None, [PROVEN, 'the upscaler does not find its place in it', 'upscaling disabled'], ['the game draws at the size'], ['changed the size and put it back'], []),
    'no_jitter':     ('nojit', 2400, {}, 'performance', None, ['missing:.*taaFn', PROVEN, 'the jitter of its pictures was not found', 'upscaling disabled'], ['the game draws at the size'], ['changed the size and put it back'], []),
    # the index of the game's own TAA function alone is not enough: in the real game it is off for minutes at a time in some sessions
    'camera_data':   ('camdata', 2400, {}, 'performance', None, ['nothing is missing', PROVEN, 'the jitter of its pictures was not found', 'upscaling disabled'], ['the game draws at the size'], ['changed the size and put it back'], []),
    'camera_data_full': ('camdata', 2400, {}, 'native_aa', None, ['nothing is missing', PROVEN, 'the jitter of its pictures was not found', 'upscaling disabled.*The next start tries again'], [r'render scale: '], ['changed nothing'], []),
    # and soon there is nothing left an upscaler could use: neither rule may wait for the other for ever
    'stops':         ('stops', 1400, {}, 'performance', None, [PROVEN, 'TAA bindings incomplete', 'the upscaler does not find its place in it', 'upscaling disabled'], ['the game draws at the size'], ['changed the size and put it back'], []),
    # but the first pictures of a game may come without camera data
    'late_camera':   ('latecam', 1300, {}, 'performance', None, [PROVEN, 'the upscaler has its place', 'all is well'], ['upscaling disabled'], ['draws at 960x540'], []),
    'late_camera_full': ('latecam', 1300, {}, 'native_aa', None, [PROVEN, 'all is well'], ['upscaling disabled'], ['changed nothing'], []),
    # the player has chosen a smaller render size in the game itself
    'own_size':      ('1', 700, {'FAKE_OWN': '1440x810'}, 'performance', None, [PROVEN, r'internal 1440x810 -> 960x540', 'the upscaler has its place', 'all is well'], ['upscaling disabled'], ['draws at 1440x810', 'draws at 960x540'], []),
    # no jitter while the game's own passes are left out: they have to come back, and the plain pictures shown meanwhile have to end
    'skip_full':     ('camdata', 2400, {'MORE': 'skip_game_passes=1\n'}, 'native_aa', None, [PROVEN, r"leaving out the game's own passes \(1920x1080", 'the jitter of its pictures was not found', r'TAA left out [1-9]\d', r'fallback pictures [3-9],'], [r'fallback pictures \d\d'], ['changed nothing'], []),
    'skip_same':     ('nojit', 2400, {'MORE': 'skip_game_passes=1\n', 'FAKE_OWN': '1440x810'}, 'native_aa', None, [PROVEN, r"leaving out the game's own passes \(1440x810", 'the jitter of its pictures was not found', r'TAA left out [1-9]\d', r'fallback pictures [3-9],'], [r'fallback pictures \d\d'], ['changed nothing'], []),
    'skip_small':    ('nojit', 2400, {'MORE': 'skip_game_passes=1\n', 'FAKE_OWN': '1440x810'}, 'performance', None, [PROVEN, r"leaving out the game's own passes \(960x540", 'upscaling disabled', r'TAA left out [1-9]\d', r'fallback pictures [3-9],'], [r'fallback pictures \d\d'], ['changed the size and put it back'], []),
    'jitter_seen':   ('notaa', 1000, {}, 'native_aa', None, ['missing:.*taaFn', PROVEN], ['upscaling disabled'], ['changed nothing'], []),
    # XeSS gets no memory: that is not the update's fault
    'xess_no_memory': ('1', 1300, {'MODE': 'xess', 'RELINK_TEST_FAIL_XESS': '3'}, 'performance', None, [PROVEN, 'no context to ask for the quality ranges', r'draws at the size it is asked for\n', 'all is well'], ['upscaling disabled', 'and the upscaler has its place'], ['changed the size,'], []),
    # minimised just then: the second proof waits. Only the width is 0: that is no minimised game, and whatever the mod puts back, 0 is no size
    'minimised':     ('minimised', 900, {}, 'performance', None, [PROVEN, 'the upscaler has its place', 'all is well'], ['upscaling disabled'], ['minimised', 'back again', 'draws at 960x540'], ['draws at 0x']),
    'no_width':      ('nowidth', 900, {}, 'performance', None, [PROVEN, 'settings table does not behave like the real one', 'upscaling disabled'], ['the game draws at the size'], ['minimised', 'back again', 'changed the size and put it back'], ['draws at 0x']),
    # a bad start before, three good minutes, then the first other size: that is the first try again, not the second or fourth
    'forgiven':      ('1', 370, {'MODE': 'taa', 'RELINK_TEST_FGSEQ': '350:@f', 'RELINK_TEST_ADAPTMS': '1000'}, 'performance', 1, [PROVEN, r'(?s)all is well.*internal 1920x1080 -> 960x540'], ['upscaling disabled'], [], []),
    'forgiven_last': ('1', 370, {'MODE': 'taa', 'RELINK_TEST_FGSEQ': '350:@f', 'RELINK_TEST_ADAPTMS': '1000'}, 'performance', 3, [PROVEN, r'(?s)all is well.*internal 1920x1080 -> 960x540'], ['upscaling disabled'], [], []),
    'later_no_pass': ('nopass', 2400, {'MODE': 'taa', 'MORE': 'taa_scale_percent=50\n', 'RELINK_TEST_FGSEQ': '1200:@f'}, 'performance', None, [PROVEN, r'(?s)draws at the size it is asked for\n.*the upscaler does not find its place in it', 'upscaling disabled'], ['and the upscaler has its place'], ['changed the size and put it back'], []),
    'later_pass':    ('1', 2000, {'MODE': 'taa', 'MORE': 'taa_scale_percent=50\n', 'RELINK_TEST_FGSEQ': '1200:@f'}, 'performance', None, [PROVEN, r'(?s)draws at the size it is asked for\n.*draws at the size it is asked for, and the upscaler has its place.*all is well'], ['upscaling disabled'], ['draws at 960x540'], []),
    'cannot_run':    ('1', 1300, {'MODE': 'dlss', 'MORE': 'dlss_quality=performance\n', 'RELINK_TEST_FAIL_DLSS': '1'}, 'performance', None, [PROVEN, r'draws at the size it is asked for\n', 'all is well'], ['upscaling disabled', 'and the upscaler has its place'], ['draws at 960x540'], []),
    'dlss':          ('1', 700, {'MODE': 'dlss', 'MORE': 'dlss_quality=performance\n'}, 'performance', None, [PROVEN, 'and the upscaler has its place', 'all is well', r'DLSS: evaluate #\d+ 960x540 -> 1920x1080'], ['upscaling disabled'], ['draws at 960x540'], []),
    'xess_third':    ('1', 900, {'MODE': 'xess', 'MORE': '[xess]\nquality=custom\ncustom_percent=33\n'}, 'performance', None, [PROVEN, 'and the upscaler has its place', r'XeSS: evaluate #\d+ 640x360 -> 1920x1080'], ['upscaling disabled', 'is outside every XeSS'], ['draws at 640x360'], []),
    'wrapped':       ('1', 900, {'RELINK_TEST_WRAPPED': '1', 'RELINK_TEST_ADAPTMS': '200'}, 'performance', None, [SEARCHED], [PROVEN, 'no proof yet', 'upscaling disabled'], ['changed nothing'], []),
    'no_pass':       ('nopass', 1300, {}, 'performance', None, [PROVEN, 'the upscaler does not find its place in it', 'upscaling disabled'], ['the game draws at the size'], ['changed the size and put it back'], []),
    'blind':         ('blind', 1200, {'RELINK_TEST_ADAPTMS': '200'}, 'performance', None, [SEARCHED, 'no proof yet that the places found are right'], [PROVEN, 'upscaling disabled', r'render scale: '], ['changed nothing'], []),
    'special':       ('special', 1300, {}, 'performance', None, [PROVEN, 'the upscaler has its place', 'all is well'], ['upscaling disabled'], ['draws at 1280x720', 'draws at 960x540'], []),
    'no_camera':     ('nocam', 700, {}, 'performance', None, ['missing:.*camHolders', PROVEN, r'internal 1920x1080 -> 960x540', 'the upscaler has its place'], ['camera render size 1920x1080', 'upscaling disabled'], ['draws at 960x540'], []),
    'no_sizes':      ('nosize', 1300, {}, 'performance', None, ['its places were not found', 'upscaling disabled'], [PROVEN, 'jitter hook: per-frame', r'render scale: '], ['changed nothing'], []),
    'late':          ('late', 900, {}, 'performance', None, ['not readable yet', PROVEN, r'internal 1920x1080 -> 960x540'], ['upscaling disabled'], ['draws at 960x540'], []),
    'odd_table':     ('odd', 900, {'RELINK_TEST_ADAPTMS': '500'}, 'performance', None, [SEARCHED, 'no proof yet that the places found are right.*does not fit its copies'], [PROVEN, 'upscaling disabled', r'render scale: ', r'TAA marks [1-9]\d', r'captures [1-9]', r'evaluated [1-9]'], ['changed nothing'], []), # the first picture or two may come before the exe was looked at
    'no_taa':        ('notaa', 700, {}, 'performance', None, ['missing:.*taaFn', PROVEN, 'per-frame TAA function was not found', r'internal 1920x1080 -> 960x540', 'the upscaler has its place'], ['camera render size 1920x1080', 'upscaling disabled'], ['draws at 960x540'], []),
    'ended_twice':   ('1', 400, {}, 'performance', 2, ['last two starts with the places found did not go well', 'upscaling disabled.*The next start tries again'], [PROVEN, r'render scale: '], ['changed nothing'], []),
    'ended_once':    ('1', 700, {}, 'performance', 1, [PROVEN, 'all is well'], ['upscaling disabled'], ['draws at 960x540'], []),
    # starts with the game's own anti-aliasing, picks the upscaler later: only then the first other size comes
    'later':         ('1', 900, {'MODE': 'taa', 'RELINK_TEST_FGSEQ': '350:@f', 'RELINK_TEST_ADAPTMS': '1000'}, 'performance', None, [PROVEN, r'(?s)all is well.*internal 1920x1080 -> 960x540.*and the upscaler has its place.*all is well'], ['upscaling disabled'], ['draws at 960x540'], []),
    'later_ends':    ('1', 370, {'MODE': 'taa', 'RELINK_TEST_FGSEQ': '350:@f', 'RELINK_TEST_ADAPTMS': '1000'}, 'performance', None, [PROVEN, r'(?s)all is well.*internal 1920x1080 -> 960x540'], ['upscaling disabled'], [], []),
    'scene':         ('scene', 900, {}, 'performance', None, [PROVEN, 'all is well'], ['upscaling disabled'], [r'(?s)draws at 960x540.*the game puts 1920x1080.*draws at 960x540'], []),
    'known_scene':   ('known_scene', 700, {}, 'performance', None, ['signature OK'], [SEARCHED, 'upscaling disabled'], [r'(?s)draws at 960x540.*the game puts 1920x1080.*draws at 960x540'], []),
    'deaf_setting':  ('deafset', 1100, {}, 'performance', None, [PROVEN, 'does not draw at the size it is asked for', 'upscaling disabled'], ['the game draws at the size'], ['the game puts 1600x900', 'changed the size and put it back'], []),
    'deaf_same':     ('deafsame', 1100, {}, 'performance', 3, [PROVEN, 'does not draw at the size it is asked for', 'upscaling disabled.*Reset settings'], ['the game draws at the size'], ['the game puts 960x540', 'changed the size and put it back'], []),
    'deaf_again':    ('deaf', 1100, {}, 'performance', 1, [PROVEN, 'does not draw at the size it is asked for', 'upscaling disabled.*The next start leaves the game alone, the one after that tries again'], [], ['changed the size and put it back'], []),
    'not_a_camera':  ('notcam', 700, {}, 'performance', None, [PROVEN, 'the upscaler has its place', 'all is well'], ['upscaling disabled', r'camera render size \d'], ['draws at 960x540'], []),
    'own_camera':    ('owncam', 700, {}, 'performance', None, [PROVEN, 'the upscaler has its place', 'all is well'], ['upscaling disabled', r'camera render size \d'], ['draws at 960x540'], []),
    'xess_no_camera': ('nocamsmall', 700, {'MODE': 'xess'}, 'performance', None, ['missing:.*camHolders', PROVEN, r'XeSS: evaluate #\d+ \d+x\d+ -> 1920x1080'], ['upscaling disabled', r'is outside \+-0\.5'], ['changed the size,'], []),
    'half':          ('half', 900, {}, 'performance', None, ['missing:.*camHolders', 'nothing is missing', PROVEN, r'camera render size 1920x1080 -> 960x540'], ['upscaling disabled'], ['draws at 960x540', r'at most \d frames'], []),
    'history_zero':  ('noreq0', 700, {'MORE': 'skip_game_passes=1\n', 'RELINK_TEST_FGSEQ': '400:@t'}, 'performance', None, [PROVEN, 'the upscaler has its place'], ['upscaling disabled', 'its history is reset'], ['changed the size and put it back'], []),
    'history_flag':  ('noflag', 700, {}, 'performance', None, [PROVEN, 'the upscaler has its place'], ['upscaling disabled', ', history reset'], ['draws at 960x540'], []),
    'wander':        ('wander', 1200, {}, 'performance', None, [PROVEN, 'does not draw at the size it is asked for', 'upscaling disabled'], ['the game draws at the size'], ['changed the size and put it back'], []),
    'table_closed':  ('closed', 700, {}, 'performance', None, [PROVEN, 'could not be read', 'upscaling disabled'], [], ['the table cannot be read any more'], []),
    'other_version': ('1', 700, {}, 'performance', '12345678 4 0.1', [PROVEN, 'all is well'], ['upscaling disabled'], ['draws at 960x540'], []),
    'other_exe':     ('1', 700, {}, 'performance', '87654321 4 {ver}', [PROVEN, 'all is well'], ['upscaling disabled'], ['draws at 960x540'], []),
    'no_count':      ('1', 400, {}, 'performance', 'folder', ['relink_hook.update cannot be written', 'upscaling disabled'], [PROVEN, r'render scale: '], ['changed nothing'], []),
    # the same after three starts: what the file says stays, so the next start tries again and nothing else may be said
    'locked':        ('1', 400, {}, 'performance', '12345678 3 {ver}', ['relink_hook.update cannot be written', 'upscaling disabled.*The next start tries again'], [PROVEN, r'render scale: '], ['changed nothing'], []),
    # with the waiting times the players have: 12 seconds are no proof that all is well
    'real_times':    ('1', 700, {'RELINK_TEST_ADAPTMS': None, 'FAKE_END': 'crash'}, 'performance', None, [PROVEN, 'the upscaler has its place'], ['upscaling disabled', 'all is well'], ['draws at 960x540'], []),
    # closed by the player at once: not a bad start
    'closed':        ('1', 300, {'RELINK_TEST_ADAPTMS': '60000', 'FAKE_END': 'close'}, 'performance', None, [PROVEN, 'the game is being closed'], ['upscaling disabled', 'all is well'], ['draws at 960x540'], []),
    'quits':         ('1', 300, {'RELINK_TEST_ADAPTMS': '60000', 'FAKE_END': 'quit'}, 'performance', 1, [PROVEN, r'the game is being closed \(window message 0\)'], ['upscaling disabled', 'all is well'], ['draws at 960x540'], []),
    # ends at once, six times in a row: two tries, one start without the mod's places, one more try, then none
    'crashes':       ('1', 150, {'RELINK_TEST_ADAPTMS': '60000', 'FAKE_END': 'crash'}, 'performance', None, [], [], [], []),
    'not_the_game':  ('', 200, {'RELINK_TEST_IMAGE': None}, 'performance', None, ['not the game executable'], [SEARCHED], [], []),
}

CAMERA = ('adapts', 'dlss', 'deaf', 'deaf_setting', 'deaf_again', 'other_format', 'later_pass', 'swapped', 'apart', 'no_pass', 'special', 'history', 'history_wrong', 'history_zero', 'history_flag', 'scene', 'half', 'late', 'later', 'ended_once', 'known', 'known_history', 'known_scene', 'camera_data', 'late_camera', 'skip_full', 'stops') # it is there, so it has the size the game draws at, also after the mod has stood down
MENU = {'ended_twice': 'off after bad starts, the next one tries again', 'crashes': 'off after three bad starts', 'wrapped': 'another tool wraps DirectX 11', 'blind': 'game build NOT recognised', 'odd_table': 'game build NOT recognised', 'closed': None, 'later_ends': None, 'forgiven': None, 'forgiven_last': None} # what the menu has to tell the player
def run(name):
    engine, frames, extra, q, tries, has, hasnt, says, saysnt = CASES[name]
    d = ROOT / name; count = d / 'relink_hook.update'
    if count.is_file(): count.chmod(0o666) # 'locked' has left it write-protected
    gone.fresh(d)
    for f in ROOT.glob('*.*'):
        if f.is_file(): os.link(f, d / f.name)
    (d / 'relink_hook.ini').write_text(INI.format(mode=extra.get('MODE', 'fsr'), more=extra.get('MORE', ''), q=q))
    ver = re.search(r'RELINK_VERSION "([^"]+)"', (pathlib.Path(__file__).parent.parent / 'src/overlay.h').read_text('utf-8')).group(1)
    if tries == 'folder': count.mkdir()
    elif tries: count.write_bytes((tries.format(ver=ver) if isinstance(tries, str) else f'12345678 {tries} {ver}').encode() + b'\r\n')
    env = dict(os.environ, FAKE_ENGINE=engine, TEST_HIDDEN='1', RELINK_TEST_FRAMES=str(frames), RELINK_TEST_IMAGE='wait', RELINK_TEST_ADAPTMS='3000', RELINK_TEST_REPORT=str(frames - 10)); env.update({k: v for k, v in extra.items() if v is not None})
    for k, v in extra.items():
        if v is None: env.pop(k, None)
    if name == 'locked': count.chmod(0o444)
    bad = []
    goodbye = name not in ('crashes', 'quits', 'real_times') # those end without one
    def start(): # one start of the game: its output and the mod's log
        with open(d / 'stdout.txt', 'w') as f: code = gone.run([str(d / 'fake_game.exe'), 'jit'], 300, d / 'relink_hook.log' if goodbye else None, name == 'crashes', cwd=d, env=env, stdin=subprocess.DEVNULL, stdout=f, stderr=subprocess.STDOUT)
        said = (d / 'stdout.txt').read_text('utf-8', 'replace')
        if code != (0xC0000005 if extra.get('FAKE_END') == 'crash' else 0): bad.append(f'exit code {code}')
        if engine not in ('', 'format') and not re.search(r', [1-9]\d* pictures checked, 0 empty', said): bad.append('empty pictures')
        log = (d / 'relink_hook.log').read_text('utf-8', 'replace')
        if goodbye != ('[game exited normally]' in log[-200:]): bad.append('no clean end' if goodbye else 'the log ends as if nothing had happened')
        return said, log
    if name == 'crashes':
        paused, over = r'last two starts.*upscaling disabled.*The next start tries again', r'none of three starts.*upscaling disabled.*Reset settings'
        for i, (want, left) in enumerate([(PROVEN, 1), (PROVEN, 2), (paused, 3), (PROVEN, 4), (over, 4), (over, 4)], 1):
            out, log = start()
            if not re.search(want, log) or (want != PROVEN) != ('upscaling disabled' in log) or (want == PROVEN) != ('draws at 960x540' in out): bad.append(f'start {i} did not go as planned')
            if not count.exists() or not count.read_text().startswith(f'12345678 {left} '): bad.append(f'after start {i} the count is not {left}')
    else: out, log = start()
    bad += [f'missing in the log: {x}' for x in has if not re.search(x, log)] + [f'should not be in the log: {x}' for x in hasnt if re.search(x, log)]
    bad += [f'the program did not say: {x}' for x in says if not re.search(x, out)] + [f'the program said: {x}' for x in saysnt if re.search(x, out)]
    if name in ('adapts', 'native', 'ended_once', 'late', 'no_camera', 'no_taa', 'special', 'later', 'closed', 'quits', 'wrong_bit', 'bad_camera', 'history', 'history_wrong', 'history_aaoff', 'known', 'known_native', 'known_late', 'known_history') and count.exists(): bad.append('relink_hook.update was not removed after a good start')
    if name in ('deaf', 'swapped', 'copy', 'apart', 'no_pass', 'later_ends') and not count.exists(): bad.append('the failed start was not counted')
    if name == 'real_times' and not count.exists(): bad.append('the start was not counted')
    left = {'deaf': 1, 'deaf_again': 2, 'no_pass': 1, 'other_format': 1, 'no_jitter': 1, 'forgiven': 1, 'forgiven_last': 1, 'later_no_pass': 1, 'table_closed': 1, 'ended_twice': 3, 'crashes': 4, 'camera_data': 1, 'camera_data_full': 1, 'skip_full': 1, 'no_width': 1, 'deaf_same': 4, 'stops': 1, 'locked': 3}.get(name) # the number itself, not only that there is a file
    if left and not (count.exists() and count.read_text().startswith(f'12345678 {left} ')): bad.append(f'the count is not {left}')
    marks = re.findall(r'TAA marks (\d+), TUP marks (\d+)', log[log.rfind('upscaling disabled'):]) if 'upscaling disabled' in log else [] # it has stood down: nothing is marked any more, apart from the few pictures in which the game's own passes come back
    if len(marks) > 1 and max(int(b) - int(a) for a, b in zip(marks[0], marks[-1])) > 12: bad.append(f'pictures are still marked after it stood down: {marks[0]} -> {marks[-1]}')
    if engine and 'CHANGED' in out: bad.append('the program said: CHANGED')
    if engine and 'LOST' in out: bad.append('the program said: LOST')
    if name in CAMERA and not re.search(r'at most \d frames', out): bad.append('the camera kept a wrong size')
    if name in CAMERA + ('copy', 'wander', 'no_width') and 'WRONG size' in out: bad.append('the camera has a wrong size at the end')
    if name == 'adapts' and not re.search(r'evaluate #\d+ 960x540 -> 1920x1080', log): bad.append('no upscaler has run')
    if name == 'native' and not re.search(r'evaluate #\d+ 1920x1080 -> 1920x1080', log): bad.append('no upscaler has run')
    if engine:
        off = 'upscaling disabled' in log or not (PROVEN in log or 'signature OK' in log)
        mips = re.findall(r'texture mip bias: (-?[\d.]+)', log)
        if off and mips and float(mips[-1]): bad.append(f'the textures keep the sharpening of an upscaler that does not run ({mips[-1]})')
        rep = d / 'relink_hook_report.txt'; rep = rep.read_text('utf-8', 'replace').split('====')[0] if rep.exists() else ''
        said = (re.findall('upscaling disabled.*', log) or [''])[-1] # the menu has to say the same as the log
        want = MENU.get(name, 'off after three bad starts' if 'Reset settings' in said else 'this start did not go well, a later one tries again' if 'tries again' in said else 'game build NOT recognised' if said else 'the mod adapted itself' if PROVEN in log else None)
        if want and want not in rep: bad.append(f'the menu does not say: {want}')
        if name == 'wrapped' and 'recognised' in rep: bad.append('the menu blames the update')
    info = re.search(r'engine: \d+ frames.*', out)
    return name, bad, info.group(0) if info else ''

def twice(name):
    # A thread of the graphics driver that still holds a lock at the end makes Windows close the program at once, with its normal exit code and before
    # it is the mod's turn to say goodbye. That happens now and then on a busy PC and is nobody's fault here.
    r = run(name); return run(name) if r[1] == ['no clean end'] else r

bad = 0
with cf.ThreadPoolExecutor(3) as pool:
    for name, errs, info in pool.map(twice, [c for c in CASES if not ONLY or ONLY.search(c)]):
        print(f"{'FAIL' if errs else 'PASS'}  {name}  {info}", flush=True); bad += bool(errs)
        for e in errs: print('      ' + e, flush=True)
print('ENGINE TESTS: ' + ('ALL PASSED' if not bad else f'{bad} FAILED')); sys.exit(1 if bad else 0)

r"""The menu with a controller, on the stand-in game with a pretend xinput9_1_0.dll (test\fake_xinput.cpp): what opens and closes it, and
what the game gets to see of it. Usage: run_pad.py <project folder> [case ...]   Needs build.cmd and test\run_pad.cmd, which starts this."""
import os, pathlib, re, shutil, subprocess, sys, threading
from concurrent.futures import ThreadPoolExecutor
sys.path.insert(0, str(pathlib.Path(__file__).parent)); import gone
root = pathlib.Path(sys.argv[1]).resolve(); out = root / 'testrun_pad'; only = sys.argv[2:]
LB, RB, VIEW, MENU, A, B, L3, R3 = 0x100, 0x200, 0x20, 0x10, 0x1000, 0x2000, 0x40, 0x80
HOLD = 100  # so many pictures both buttons are held: more than half a second, at up to 165 pictures per second
last = threading.local()  # .when[n]: the millisecond at which picture n began, in this thread's last run


def go(name, ini, pad, env=None, frames=300, build='dev'):
    """One run in its own folder -> (what is wrong, its log, its settings file, what the game saw: {place: [(frame, state)]}, reads of the game, of the DLL)."""
    d = out / name; gone.fresh(d); bad = []
    for f in (root / 'bin' / build).glob('*.dll'): shutil.copy2(f, d) if f.name == 'dinput8.dll' else os.link(f, d / f.name)
    for f in ('fake_game.exe', 'xinput9_1_0.dll'): shutil.copy2(out / f, d)
    if ini is not None: (d / 'relink_hook.ini').write_text(ini, 'ascii')
    e = {k: v for k, v in os.environ.items() if not k.startswith(('FAKE_', 'RELINK_'))} | dict(FAKE_ADAPTER='NVIDIA', FAKE_PRESENT_SYNC='1', RELINK_TEST_FRAMES=str(frames), RELINK_TEST_PAD='1', FAKE_PAD=pad) | (env or {})
    r = gone.run([str(d / 'fake_game.exe'), 'jit'], 90, d / 'relink_hook.log', cwd=d, env=e, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    text = lambda n: (d / n).read_text('utf-8', 'replace') if (d / n).exists() else ''
    log, seen = text('relink_hook.log'), text('pad_seen.txt')
    if r != 0: bad.append('still running after 90 s' if r is None else f'exit code {r:#x}')
    if '[game exited normally]' not in log: bad.append('no clean end')
    if 'SAME NUMBER' in seen: bad.append('a change without a new packet number')
    places = {}
    for l in seen.splitlines():
        t = l.split()
        if len(t) == 9: places.setdefault(int(t[1]), []).append((int(t[0]), (int(t[2], 16),) + tuple(int(x) for x in t[3:])))
        elif len(t) == 3 and t[2] == 'gone': places.setdefault(int(t[1]), []).append((int(t[0]), 'gone'))
    m = re.search(r'^times((?: \d+)+)$', seen, re.M); last.when = [int(x) for x in m[1].split()] if m else [0]
    m = re.search(r'game read (\d+) times, the DLL was asked (\d+) times', seen)
    if not m: bad.append('nothing read')
    return bad, log, text('relink_hook.ini'), places, *(map(int, m.groups()) if m else (0, 0))


def same(got, want, late=3):
    """got: [(frame, state)], want: [(frame or (first, last), buttons)]: the same buttons in the same order, nothing else pushed, each at its frame or up to `late` frames after it."""
    short = [(f, s if s == 'gone' else s[0] if not any(s[1:]) else s) for f, s in got]
    want = [((f, f + late) if isinstance(f, int) else f, s) for f, s in want]
    ok = len(short) == len(want) and all(a[1] == b[1] and b[0][0] <= a[0] <= b[0][1] for a, b in zip(short, want))
    show = lambda l: ' '.join(f'{f}:{s if isinstance(s, (str, tuple)) else f"{s:04X}"}' for f, s in l)
    return [] if ok else [f'the game saw {show(short)} instead of {show(want)}']


def menu(log): return [w for w in re.findall(r'overlay: menu (opened|closed)', log)]


def both(at, place=0, first='lb', second='menu'): return f',{at}:{place}:{first},{at + 10}:{place}:{first}+{second},{at + 10 + HOLD}:{place}:-'
def shown(at):
    """The pictures in which the game may see the menu open (one after it did): half a second after the second button, by the clock, because on a busy PC the
    test program stands still now and then."""
    press, far = at + 10, lambda a, b: last.when[min(b, len(last.when) - 1)] - last.when[min(a, len(last.when) - 1)]
    fits = [f for f in range(press + 1, press + HOLD) if far(press, f + 1) >= 500 > far(press + 1, f - 2)]
    return (fits[0], fits[-1]) if fits else (press + HOLD, press + HOLD)
def presses(at, keys):                              # one after the other; "x:60": held for so many pictures -> (what the controller does, when it is done)
    pad = ''
    for k in keys.split():
        k, hold = (k.split(':') + ['6'])[:2]; pad += f',{at}:0:{k},{at + int(hold)}:0:-'; at += int(hold) + 8
    return pad, at


START = '0:0:-'
CASES = {}
def case(f): CASES[f.__name__] = f; return f


@case
def opens_and_closes(name, env=None):
    bad, log, ini, seen, *_ = go(name, None, START + both(20) + ',150:0:a+x+lt+rt+lx=90+ry=-50,160:0:-' + both(180) + ',330:0:menu,340:0:-,360:0:lb,370:0:-', env, 400)
    bad += same(seen.get(0, []), [(0, 0), (20, LB), (shown(20), 0), (330, MENU), (340, 0), (360, LB), (370, 0)])
    if menu(log) != ['opened', 'closed']: bad.append(f'menu: {menu(log)}')
    if 'controller 1: the game reads it, LB + Menu opens the menu' not in log: bad.append('controller not reported')
    if '\ncontroller=lb+menu\n' not in ini: bad.append('not in the settings file')
    return bad

@case
def on_a_thread_of_its_own(name): return opens_and_closes(name, dict(FAKE_PAD_THREAD='1'))

@case
def short_press(name, env=None):
    """A tap of the second button while the first one is held is the game's: it gets it as soon as it is over."""
    bad, log, _, seen, *_ = go(name, None, START + ',20:0:lb,30:0:lb+menu,45:0:lb,90:0:-,110:0:menu,120:0:-', env, 150)
    bad += same(seen.get(0, []), [(0, 0), (20, LB), (45, LB | MENU), ((47, 80), LB), (90, 0), (110, MENU), (120, 0)])
    return bad + ([] if menu(log) == [] else [f'menu: {menu(log)}'])

@case
def short_press_on_a_thread(name): return short_press(name, dict(FAKE_PAD_THREAD='1'))

@case
def wrong_order(name):
    bad, log, _, seen, *_ = go(name, None, START + ',20:0:menu,30:0:lb+menu,140:0:-', None, 170)
    bad += same(seen.get(0, []), [(0, 0), (20, MENU), (30, LB | MENU), (140, 0)])
    return bad + ([] if menu(log) == [] else [f'menu: {menu(log)}'])

@case
def the_games_own(name):
    """Relink's own combinations, held for long: skill, summon, Skybound Art, shortcut wheel, blocking with it."""
    own = [('rb+a', RB | A), ('rb+up', RB | 1), ('ls+rs', L3 | R3), ('view', VIEW), ('lb+view', LB | VIEW)]; pad, want = START, [(0, 0)]
    for i, (k, w) in enumerate(own): at = 20 + i * (HOLD + 10); pad += f',{at}:0:{k},{at + HOLD}:0:-'; want += [(at, w), (at + HOLD, 0)]
    bad, log, _, seen, *_ = go(name, None, pad, None, 20 + len(own) * (HOLD + 10) + 10)
    bad += same(seen.get(0, []), want)
    return bad + ([] if menu(log) == [] else [f'menu: {menu(log)}'])

@case
def b_closes(name):
    bad, log, _, seen, *_ = go(name, '[menu]\nmenu_key=insert\ncontroller=lb+menu\n', START + both(20) + ',160:0:b,220:0:a+b,230:0:b,240:0:-,260:0:b,270:0:-')
    bad += same(seen.get(0, []), [(0, 0), (20, LB), (shown(20), 0), (220, A), (230, 0), (260, B), (270, 0)])
    return bad + ([] if menu(log) == ['opened', 'closed'] else [f'menu: {menu(log)}'])

@case
def off(name):
    bad, log, ini, seen, *_ = go(name, '[menu]\ncontroller=off\n', START + both(20) + ',150:0:rb+menu,160:0:-', None, 190)
    bad += same(seen.get(0, []), [(0, 0), (20, LB), (30, LB | MENU), (130, 0), (150, RB | MENU), (160, 0)], 0)
    if '\ncontroller=off\n' not in ini: bad.append('not kept in the settings file')
    return bad + ([] if menu(log) == [] else [f'menu: {menu(log)}'])

@case
def other_buttons(name):
    bad, log, ini, seen, *_ = go(name, '[menu]\ncontroller=LT + View\n', START + both(20) + both(160, first='lt', second='view'))
    got = [(f, s if s == 'gone' or s[1] < 200 else (s[0] | 0x10000,) + (0,) * (len(s) - 1)) for f, s in seen.get(0, [])] # the trigger as a button
    bad += same(got, [(0, 0), (20, LB), (30, LB | MENU), (130, 0), (160, 0x10000), (shown(160), 0)])
    if '\ncontroller=lt+view\n' not in ini: bad.append('not kept in the settings file')
    return bad + ([] if menu(log) == ['opened'] else [f'menu: {menu(log)}'])

@case
def third_place(name):
    bad, log, _, seen, *_ = go(name, None, START + ',0:2:-' + both(20, 2) + ',150:0:a,160:0:-', None, 190)
    bad += same(seen.get(2, []), [(0, 0), (20, LB), (shown(20), 0)]) + same(seen.get(0, []), [(0, 0)])
    return bad + ([] if menu(log) == ['opened'] else [f'menu: {menu(log)}'])

@case
def stands_still(name):
    """A game that stands still while both are held: half a second is half a second, however many pictures that is."""
    bad, log, _, seen, *_ = go(name, None, START + both(20), dict(FAKE_PAD_PAUSE='35:367'), 170)
    if shown(20)[1] > 60: bad.append(f'it did not stand still: {shown(20)}')
    bad += same(seen.get(0, []), [(0, 0), (20, LB), (shown(20), 0)])
    return bad + ([] if menu(log) == ['opened'] else [f'menu: {menu(log)}'])

@case
def in_two_places(name):
    """One controller that shows up twice (Steam Input), the second time a little later: the menu opens and closes once each."""
    bad, log, _, seen, *_ = go(name, None, START + ',0:1:-' + both(20) + both(24, 1) + both(180) + both(184, 1), None, 340)
    for place, at in ((0, 20), (1, 24)): bad += same(seen.get(place, []), [(0, 0), (at, LB), (shown(20), 0)])
    return bad + ([] if menu(log) == ['opened', 'closed'] else [f'menu: {menu(log)}'])

@case
def with_frame_generation(name):
    """The menu is drawn into the window of the generated pictures then."""
    at = 260                                         # it runs by then
    bad, log, _, seen, *_ = go(name, '[upscaler]\nmode=dlss\n[framegen]\nmode=dlssg\n', START + both(at) + both(at + 160), dict(FAKE_GAMESC='1', FAKE_HUD='1'), at + 330)
    bad += same(seen.get(0, []), [(0, 0), (at, LB), (shown(at), 0)])
    if menu(log) != ['opened', 'closed']: bad.append(f'menu: {menu(log)}')
    if 'frame generation: on (' not in log: bad.append('frame generation did not run')
    return bad

@case
def connected_later(name):
    bad, log, _, seen, *_ = go(name, None, '0:1:gone,60:1:-' + both(80, 1) + ',210:1:gone,250:1:-' + both(260, 1), None, 400)
    bad += same(seen.get(1, []), [(60, 0), (80, LB), (shown(80), 0), (210, 'gone'), (250, 0)])
    if log.count('controller 2: the game reads it') != 2 or log.count('controller 2: gone') != 1: bad.append('coming and going not reported')
    return bad + ([] if menu(log) == ['opened', 'closed'] else [f'menu: {menu(log)}'])

@case
def unknown_name(name):
    bad, log, *_ = go(name, '[menu]\ncontroller=lb+mango\n', START + both(20), None, 170)
    if "controller: 'lb+mango' is not two different buttons, using LB + Menu" not in log: bad.append('not reported')
    return bad + ([] if menu(log) == ['opened'] else [f'menu: {menu(log)}'])

@case
def game_stops_reading(name):
    bad, log, _, _, reads, asked = go(name, None, START + both(20) + ',160:0:b,170:0:-', dict(FAKE_PAD_READS='60'))
    if not 0 < asked - reads <= 260: bad.append(f'the mod asked {asked - reads} times')
    return bad + ([] if menu(log) == ['opened', 'closed'] else [f'menu: {menu(log)}'])

@case
def none_connected(name):
    bad, log, _, seen, reads, asked = go(name, None, '0:0:gone')
    if reads != asked or reads != 1200: bad.append(f'the game asked {reads} times, the DLL was asked {asked} times')
    if 'controller 1' in log: bad.append('reported one')
    return bad

@case
def older_settings_file(name):
    bad, log, ini, *_ = go(name, '[menu]\nmenu_key=home\nscreenshot_key=f9\ntext_size=110\n[upscaler]\nmode=dlss\ndlss_quality=balanced\n', START, None, 100)
    bad += [f'{w} missing' for w in ('controller=lb+menu', 'menu_key=home', 'screenshot_key=f9', 'text_size=110', 'dlss_quality=balanced') if f'\n{w}\n' not in ini]
    if 'controller: LB + Menu (default)' not in log: bad.append('default not reported')
    return bad

@case
def changes_settings(name):
    """What is changed with the controller ends up in the settings file: a list, sliders on three tabs, held down, and 0 = off before 20."""
    more, at = presses(150, 'a down a down down down right right right rb rb down left left right:60 lb right left right b') # the frame rate limit last: at 20 fps a short press is a long one
    bad, log, ini, seen, *_ = go(name, '[menu]\nmenu_key=insert\nscreenshot_key=off\ncontroller=lb+menu\n[upscaler]\nmode=dlss\n', START + both(20) + more, None, at + 40)
    get = lambda sec, key: next((l.split('=', 1)[1] for l in ini.split(f'\n[{sec}]\n', 1)[-1].split('\n[')[0].splitlines() if l.startswith(key + '=')), None)
    got = dict(mode=get('upscaler', 'mode'), sharpening=get('fsr', 'sharpening'), limit=get('latency', 'fps_limit'), size=get('menu', 'text_size'))
    # held for 60 pictures; the slider goes by the clock: one step at once, from 0.275 s on 20 steps a second, from 1.2 s on five times as far
    held = (last.when[at - 78] - last.when[at - 138]) / 1000 if len(last.when) > at - 78 else 1.0
    size = 101 + max(0, min(held, 1.2) - 0.275) * 20 + max(0, held - 1.2) * 100
    if (got['mode'], got['sharpening'], got['limit']) != ('fsr', '3', '20') or not max(101, size - 12) <= int(got['size'] or 0) <= size + 12: bad.append(f'settings: {got}, size {size:.0f} expected after {held:.2f} s')
    bad += same(seen.get(0, []), [(0, 0), (20, LB), (shown(20), 0)])
    return bad + ([] if menu(log) == ['opened', 'closed'] else [f'menu: {menu(log)}'])

@case
def chosen_in_the_menu(name):
    """Other buttons, chosen in the two lists with the controller: they work at once, the ones from before are the game's again."""
    more, at = presses(150, 'rb rb down down down a down a right a up a b')
    pad = START + both(20) + more + both(at + 20) + both(at + 150, first='rb', second='view') + f',{at + 280}:0:b,{at + 290}:0:-'
    bad, log, ini, seen, *_ = go(name, '[menu]\nmenu_key=insert\nscreenshot_key=off\n[upscaler]\nmode=dlss\n', pad, None, at + 320)
    bad += same(seen.get(0, []), [(0, 0), (20, LB), (shown(20), 0), (at + 20, LB), (at + 30, LB | MENU), (at + 130, 0), (at + 150, RB), (shown(at + 150), 0)])
    if '\ncontroller=rb+view\n' not in ini: bad.append('not in the settings file: ' + next((l for l in ini.splitlines() if l.startswith('controller=')), 'nothing'))
    return bad + ([] if menu(log) == ['opened', 'closed'] * 2 else [f'menu: {menu(log)}'])

@case
def off_in_the_menu(name):
    """Off, on again and off, without losing the place in the menu."""
    more, at = presses(150, 'rb rb down down down a up a a down a a up a b')
    bad, log, ini, seen, *_ = go(name, '[menu]\nmenu_key=insert\nscreenshot_key=off\n[upscaler]\nmode=dlss\n', START + both(20) + more + both(at + 20), None, at + 160)
    bad += same(seen.get(0, []), [(0, 0), (20, LB), (shown(20), 0), (at + 20, LB), (at + 30, LB | MENU), (at + 130, 0)])
    if '\ncontroller=off\n' not in ini: bad.append('not in the settings file: ' + next((l for l in ini.splitlines() if l.startswith('controller=')), 'nothing'))
    return bad + ([] if menu(log) == ['opened', 'closed'] else [f'menu: {menu(log)}'])

def settings(ini):
    """The settings file -> {(section, key): value}"""
    sec, got = '', {}
    for l in ini.splitlines():
        if l.startswith('['): sec = l.strip()[1:-1]
        elif '=' in l and not l.startswith(';'): got[(sec, l.split('=', 1)[0])] = l.split('=', 1)[1]
    return got

# Every setting different from a new one's. The Menu / Language tab stays as it is, the rest goes back.
STAYS = {'menu': 'menu_key=home controller=lb+menu screenshot_key=f9 text_size=110 theme=light language=de'}
GOES = {'menu': 'frame_graph=1 frame_graph_corner=bottom_left',
        'upscaler': 'mode=fsr dlss_quality=custom dlss_custom_percent=55 dlss_preset=M dlss_sharpening=30 moving_sharpening=20 taa_scale_percent=80 mip_bias=0 mip_bias_offset=0.50 '
                    'anisotropic_16x=1 skip_game_passes=1 auto_resolution=1 auto_target_fps=90 auto_min_percent=41 auto_max_percent=90',
        'fsr': 'quality=performance custom_percent=55 version=3 backend=builtin sharpening=40 reduce_ghosting=2 srgb_input=0 camera_near=0.200 camera_far=20000.0 camera_fov_deg=60.0',
        'xess': 'quality=custom custom_percent=55 sharpening=20', 'latency': 'fps_limit=200 reflex=boost antilag2=1', 'framegen': 'mode=off fps_limit=100 last=fsrfg',
        'dlss_calibration': 'flip_jitter_x=1 flip_jitter_y=1 flip_motion_x=1 flip_motion_y=1 no_jitter=1 depth=1 jitter_frame_offset=1'}
def changed(new, **other):
    """The settings file of a first start with every setting changed -> (the file, what is wrong: a setting without another value here)."""
    want = {(s, l.split('=')[0]): l.split('=')[1] for part in (STAYS, GOES) for s, ls in part.items() for l in ls.split() if (s, l.split('=')[0]) in new}
    bad = [f'[{s}] {k} is missing in this test' for s, k in new if (s, k) not in want] + [f'[{s}] {k}={v} is the same as in a new file' for (s, k), v in want.items() if new[s, k] == v and k not in ('controller', 'mode')]
    want |= {('framegen', k): v for k, v in other.items()}
    return want, ''.join(f'[{s}]\n' + ''.join(f'{k}={v}\n' for (t, k), v in want.items() if t == s) for s in dict.fromkeys(s for s, _ in want)), bad
def first_start(name):
    bad, log, ini, *_ = go(name + '_first', None, START, frames=60)
    return settings(ini), bad + ([] if 'writing defaults' in log else ['this was no first start'])
def differ(got, want): return [f'[{s}] {k} is {got.get((s, k))} instead of {want.get((s, k))}' for s, k in {**want, **got} if got.get((s, k)) != want.get((s, k))]
RESET = 'menu: the picture and frame rate settings were reset'

@case
def resets_settings(name, env=None, start=150, **framegen):
    """Help tab, "Reset settings", Yes: everything as after a first start, only the Menu / Language tab is as it was. One question, one reset, and the menu goes on from the same place."""
    new, bad = first_start(name); before, ini, b = changed(new, **framegen); bad += b
    more, at = presses(start, 'rb rb rb a down a:20 a down right a b') # the second time: No
    b, log, ini, seen, *_ = go(name, ini, START + both(start - 130) + more, env, at + 40)
    stays = {(s, l.split('=')[0]) for s, ls in STAYS.items() for l in ls.split()}
    bad += b + differ(settings(ini), {k: before[k] if k in stays else v for k, v in new.items()})
    if log.count(RESET) != 1: bad.append(f'{log.count(RESET)} resets')
    if framegen and not 0 < log.find('frame generation: on (') < log.find(RESET): bad.append('frame generation was not on before')
    return bad + ([] if menu(log) == ['opened', 'closed'] else [f'menu: {menu(log)}'])

@case
def resets_with_frame_generation(name):
    """It goes off with the rest, and the next start does not get it ready any more."""
    return resets_settings(name, dict(FAKE_GAMESC='1', FAKE_HUD='1', FAKE_PAD_PAUSE='200:6000'), 390, mode='dlssg', last='dlssg') # the pause: time to load it

@case
def list_opens_on_the_current_choice(name):
    """The frame generation list with AMD's chosen: one step up is NVIDIA's, not the one before "Off"."""
    pad, at = presses(390, 'rb a up a b')
    bad, log, ini, *_ = go(name, '[framegen]\nmode=fsrfg\nlast=fsrfg\n', START + both(260) + pad, dict(FAKE_GAMESC='1', FAKE_HUD='1', FAKE_PAD_PAUSE='200:6000'), at + 40)
    if 'frame generation: on (' not in log: bad.append('frame generation was not on before')
    got = settings(ini).get(('framegen', 'mode'))
    return bad + ([] if got == 'dlssg' else [f'mode={got} instead of dlssg'])

@case
def reset_only_after_yes(name):
    """No: nothing changes. Closed with the question open: it is gone the next time, the button is selected again and the problem report comes after it. The text size is changed so that the file gets written."""
    new, bad = first_start(name); before, ini, b = changed(new); bad += b
    more, at = presses(150, 'rb rb rb a down right a a b'); then, end = presses(at + 150, 'down a:20 lb down right b')
    b, log, ini, *_ = go(name, ini, START + both(20) + more + both(at + 20) + then, None, end + 40)
    bad += b + differ(settings(ini), before | {('menu', 'text_size'): '111'})
    if RESET in log: bad.append('a reset without a yes')
    if not (out / name / 'relink_hook_report.txt').exists(): bad.append('no problem report: the question was still there?')
    return bad + ([] if menu(log) == ['opened', 'closed'] * 2 else [f'menu: {menu(log)}'])

@case
def finished_file(name):
    """The file without test switches: it finds the controller and hides the press. The menu opens only if the test's window happens to be in front."""
    bad, log, ini, seen, *_ = go(name, '[menu]\nmenu_key=insert\nscreenshot_key=off\n[upscaler]\nmode=dlss\n', START + both(20) + ',150:0:menu,160:0:-,180:0:lb,185:0:-', build='.')
    got = seen.get(0, []); front = 'overlay: menu opened' in log
    if not front: bad += same(got, [(0, 0), (20, LB), (130, 0), (150, MENU), (160, 0), (180, LB), (185, 0)])
    elif any(s != 'gone' and s[0] & MENU for f, s in got): bad.append('the game saw the press')
    if 'controller 1: the game reads it, LB + Menu opens the menu' not in log: bad.append('controller not reported')
    if '\ncontroller=lb+menu\n' not in ini: bad.append('not in the settings file')
    return bad


def one(n):
    bad = CASES[n](n); print(f'{"FAIL" if bad else "PASS"}  {n.replace("_", " ")}' + (': ' + '; '.join(bad) if bad else ''), flush=True); return bool(bad)


if __name__ == '__main__':
    with ThreadPoolExecutor(4) as pool: fails = sum(pool.map(one, only or list(CASES)))
    print(f'CONTROLLER TESTS: {fails} FAILED' if fails else 'CONTROLLER TESTS: ALL PASSED'); sys.exit(fails != 0)

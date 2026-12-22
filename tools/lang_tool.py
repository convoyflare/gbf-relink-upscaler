"""Menu translations (src/lang/*.po). Needs Python 3 only.

  python tools/lang_tool.py            writes src/lang/template.pot from the sources
  python tools/lang_tool.py --check    checks the template and every .po file (exit 1 on a problem)
  python tools/lang_tool.py --build xx texts.json name english font
                                       makes src/lang/xx.po from {"English text": "translation"}; every text gets the
                                       flag "fuzzy" = made by a machine, not checked by a person

A text a person has checked: remove its "#, fuzzy" line (the menu counts and shows the unchecked ones).
"""
import json, re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LANG = ROOT / 'src' / 'lang'
LIT = r'"(?:[^"\\\n]|\\.)*"'
LITS = rf'{LIT}(?:\s*{LIT})*'
# call -> (is a printf format, position of the text)
CALLS = {'T': 0, 'TF': 1, 'TL': 0, 'N_': 0, 'Dim': 0, 'Red': 0, 'Help': 0, 'ComboT': 0}


def unq(s):
    out = ''.join(p[1:-1] for p in re.findall(LIT, s))
    return re.sub(r'\\(.)', lambda m: {'n': '\n', 't': '\t'}.get(m.group(1), m.group(1)), out)


def q(s):
    e = lambda x: '"' + x.replace('\\', '\\\\').replace('"', '\\"').replace('\t', '\\t').replace('\n', '\\n') + '"'
    if '\n' not in s:
        return e(s)
    return '""\n' + '\n'.join(e(p) for p in re.split(r'(?<=\n)(?!\n|$)', s))


def strip_comments(t):
    return re.sub(rf'({LIT})|//[^\n]*', lambda m: m.group(1) or '', t)


def template():
    """[(context, text, is_format, where)] in source order."""
    rows, seen = [], {}
    src = strip_comments((ROOT / 'src/overlay.cpp').read_text(encoding='utf-8'))
    ctx_arrays = {}  # array name -> context (ComboT(..., "Reflex"))
    for m in re.finditer(rf'ComboT\({LIT}, [^,]+, (\w+), \w+, [^,]+, ({LIT})\)', src):
        ctx_arrays[m.start()] = (m.group(1), unq(m.group(2)))
    ctx_spans = []
    for at, (name, ctx) in ctx_arrays.items():
        b = src.rfind(f'{name}[]', 0, at)
        ctx_spans.append((b, src.find(';', b), ctx))
    for m in re.finditer(rf'\b({"|".join(CALLS)})\(\s*({LITS})', src):
        kind, text = m.group(1), unq(m.group(2))
        if kind in ('TL', 'ComboT'):
            text = text.split('##')[0]
        if not text:
            continue
        ctx = next((c for a, b, c in ctx_spans if a <= m.start() < b), '')
        fmt = kind == 'TF'
        key = (ctx, text)
        if key in seen:
            rows[seen[key]][2] |= fmt
            continue
        seen[key] = len(rows)
        rows.append([ctx, text, fmt, 'menu'])
    core = strip_comments((ROOT / 'src/lang_core.h').read_text(encoding='utf-8'))
    block = core[core.index('kLangStatus[] = {'):]
    for s in re.findall(LIT, block[:block.index("\n};")]):
        if ('', unq(s)) not in seen:
            seen[('', unq(s))] = len(rows)
            rows.append(['', unq(s), False, 'status line; keep every {n}, any order'])
    return rows


def write_po(path, header, rows, tr=None):
    out = ['msgid ""', 'msgstr ""'] + [f'"{h}\\n"' for h in header]
    for ctx, text, fmt, where in rows:
        t = '' if tr is None else tr.get(ctx + '\x04' + text if ctx else text, '')
        if tr is not None and not t:
            continue
        out += ['', f'#. {where}']
        flags = (['c-format'] if fmt else []) + (['fuzzy'] if t else [])
        if flags:
            out.append('#, ' + ', '.join(flags))
        if ctx:
            out.append('msgctxt ' + q(ctx))
        out += ['msgid ' + q(text), 'msgstr ' + q(t)]
    path.write_bytes(('\n'.join(out) + '\n').encode('utf-8'))


def read_po(path):
    rows, cur, field = [], None, None
    for ln in path.read_text(encoding='utf-8').splitlines() + ['']:
        ln = ln.strip()
        if ln.startswith('#') or not ln:
            if cur and 'msgstr' in cur:
                rows.append(cur); cur = None
            if ln.startswith('#,'):
                cur = cur or {}; cur['flags'] = ln
            continue
        m = re.match(r'(msgctxt|msgid|msgstr)\s+(".*")$', ln)
        cur = cur if cur is not None else {}
        if m:
            field = m.group(1); cur[field] = unq(m.group(2))
        elif ln.startswith('"'):
            cur[field] += unq(ln)
    return rows


SPEC = re.compile(r'%(?:%|([-+0# 0-9.]*l?[a-zA-Z]))')
specs = lambda s: [m.group(1) for m in SPEC.finditer(s) if m.group(1)]
slots = lambda s: sorted(set(re.findall(r'\{\d\}', s)))
# Technical failures that reach the menu in English on purpose (searchable, and the same as in the log).
ENGLISH = re.compile(r'compile failed|no ID3D11Device|DeviceContext4 not available|CreateDeviceContextState|allocation failed|CreateFeature|evaluate failed|'
    r'capability query failed|adapter|d3d12\.dll not available|queue|allocator creation|command list creation|fence|missing exports|context creation|'
    r'output texture|exposure texture|dispatch failed|unknown resource|too many bindings|internal textures|shaders? .*could not|buffer could not|'
    r'sampler could not|small textures|input textures could not be created$|initialisation for|execute failed|switched off for a test|Step test|built-in, experimental|%s$')


def check():
    bad = []
    rows = template()
    tpl = {(c, t): f for c, t, f, _ in rows}
    status = [t for c, t, f, w in rows if w.startswith('status')]
    wild = lambda s, r: '^' + '.+'.join(re.escape(p) for p in re.split(r, s)) + '$'
    pats = [(re.compile(wild(t, r'\{\d\}')), t) for t in status]
    # every status literal of the upscalers has a template or is English on purpose
    for f in ('dlss', 'fsr', 'fsr11', 'xess', 'latency', 'autores'):
        src = strip_comments((ROOT / f'src/{f}.cpp').read_text(encoding='utf-8'))
        for m in re.finditer(rf'(?:Fail\((?:[^"\n]*\? )?|snprintf\(g_status, sizeof\(g_status\), |g_status\[\d+\] = )({LITS})', src):
            s = unq(m.group(1))
            if not s or re.fullmatch(r'(%s)+', s):
                continue
            filled = re.sub(r'%l?[^ %]*?[sduXxcf]', '7', s).replace('%%', '%')
            if not any(p.match(filled) for p, _ in pats) and not ENGLISH.search(s):
                bad.append(f'src/{f}.cpp: status line without a template: {s}')
        # parts passed in as arguments: ", sharpened"
        for m in re.finditer(r'snprintf\(g_status, sizeof\(g_status\),(.*?)\);', src, re.S):
            for s in [unq(x)[2:] for x in re.findall(LIT, m.group(1)) if re.match(r'", [a-z]', x) and '%' not in x]:
                if s not in status:
                    bad.append(f'src/{f}.cpp: part of a status line without a template: {s}')
    for po in sorted(LANG.glob('*.po')):
        got, n, long_ = set(), 0, []
        for r in read_po(po):
            c, i, t = r.get('msgctxt', ''), r.get('msgid', ''), r.get('msgstr', '')
            if not i:
                continue
            n += 1; got.add((c, i))
            err = lambda w: bad.append(f'{po.name}: {w}: {i[:70]!r} -> {t[:70]!r}')
            if (c, i) not in tpl:
                err('not in the sources any more'); continue
            if tpl[(c, i)] and specs(i) != specs(t):
                err('printf conversions differ')
            if tpl[(c, i)] and '%' in re.sub(r'%%|%[-+0# 0-9.]*l?[a-zA-Z]', '', t):
                err('stray %')
            if slots(i) != slots(t):
                err('{n} differ')
            if '##' in t or t.endswith('#') or i.count('\n\n') != t.count('\n\n'):
                err('# or paragraphs')
            if (i.startswith(' '), i.endswith(' ')) != (t.startswith(' '), t.endswith(' ')):
                err('blank at the start or end')
            if tpl[(c, i)] and re.fullmatch(r'%d fps|off|automatic|same as Sharpening', i) and len(re.sub('%d', '500', t).encode()) >= 64:
                err('too long for a slider')
            if tpl[(c, i)] and i in ('target %.0f fps', 'limit %.0f fps') and len(t.encode()) > 140:
                err('too long for the graph label')
        miss = [k for k in tpl if k not in got]
        print(f'{po.name}: {n} texts, {len(miss)} without a translation')
        for c, t in miss:
            print(f'   missing: {t[:100]!r}')
    pot = LANG / 'template.pot'
    if not pot.exists() or {(r.get('msgctxt', ''), r.get('msgid', '')) for r in read_po(pot) if r.get('msgid')} != set(tpl):
        bad.append('template.pot is not up to date: run tools/lang_tool.py')
    for b in bad:
        print('PROBLEM', b)
    print('LANG CHECK:', f'{len(bad)} PROBLEMS' if bad else 'OK')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    a = sys.argv[1:]
    if a[:1] == ['--check']:
        sys.exit(check())
    if a[:1] == ['--build']:
        code, src, name, english, font = a[1:6]
        tr = json.loads(Path(src).read_text(encoding='utf-8'))
        write_po(LANG / f'{code}.po', ['Content-Type: text/plain; charset=UTF-8', f'Language: {code}', f'X-Native-Name: {name}', f'X-English-Name: {english}', f'X-Font: {font}'], template(), tr)
        sys.exit(0)
    LANG.mkdir(exist_ok=True)
    rows = template()
    write_po(LANG / 'template.pot', ['Content-Type: text/plain; charset=UTF-8', 'Language: ', 'X-Native-Name: ', 'X-English-Name: ', 'X-Font: latin | ja | zh-CN | zh-TW | ko'], rows)
    print(f'template.pot: {len(rows)} texts, {sum(len(r[1]) for r in rows)} characters')

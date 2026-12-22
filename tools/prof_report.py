"""prof_report.py - reads the developer build's profile (relink_prof_*.csv) and prints what costs GPU time.

  python tools\\prof_report.py <folder with the csv files> <path of the game's exe> [--top N]

The step names are not in the csv files or in this script: they are read from the user's own game exe. A step's id is
the XXH32 of its name with the start value 0x133ECF3 (game function 0x24aae0). Only ShadowPass0 to 3 are written here:
the game builds those from a name and a number.

A recording with the switch-off test (see src/gpuprof.cpp) prints the frame time saved without each group instead: every
block of frames without a group is compared with the normal blocks before and after it, without the first 10 frames.
The comparison of the game's cheaper lighting versions uses the same blocks. For both it also prints the GPU time saved
(this one says something at a capped frame rate too, but the GPU then often runs at a lower clock) and the steps that
changed most.
"""
import argparse, collections, csv, os, re, sys

P1, P2, P3, P4, P5 = 0x9E3779B1, 0x85EBCA77, 0xC2B2AE3D, 0x27D4EB2F, 0x165667B1
SEED, M = 0x133ECF3, 0xFFFFFFFF


def rol(x, r):
    return ((x << r) | (x >> (32 - r))) & M


def xxh32(b, seed=SEED):
    n, i = len(b), 0
    if n >= 16:
        v = [(seed + P1 + P2) & M, (seed + P2) & M, seed, (seed - P1) & M]
        while i + 16 <= n:
            for k in range(4):
                v[k] = rol((v[k] + int.from_bytes(b[i:i + 4], 'little') * P2) & M, 13) * P1 & M
                i += 4
        h = (rol(v[0], 1) + rol(v[1], 7) + rol(v[2], 12) + rol(v[3], 18)) & M
    else:
        h = (seed + P5) & M
    h = (h + n) & M
    while i + 4 <= n:
        h = rol((h + int.from_bytes(b[i:i + 4], 'little') * P3) & M, 17) * P4 & M
        i += 4
    while i < n:
        h = rol((h + b[i] * P5) & M, 11) * P1 & M
        i += 1
    h = (h ^ (h >> 15)) * P2 & M
    h = (h ^ (h >> 13)) * P3 & M
    return h ^ (h >> 16)


def names(exe, ids):
    out = {0: '(outside any step)', 1: '(between lists)', 2: '(upscaler)', 3: "(this mod's menu)", 4: '(list without draws)'}
    for n in range(4):                              # built at run time from a name and a number, so not in the exe as text
        out[xxh32(b'ShadowPass%d' % n)] = 'ShadowPass%d' % n
    blob = open(exe, 'rb').read()
    for m in re.finditer(rb'[\x20-\x7e]{3,90}(?=\0)', blob):
        s = m.group()
        # a printable byte can sit in front of the real start; "LocalIBLPass" also holds the name "IBLPass"
        for cut in range(len(s) - 2 if b'Pass' in s else min(4, len(s) - 2)):
            h = xxh32(s[cut:])
            if h in ids and (h not in out or cut == 0):
                out[h] = s[cut:].decode()
    return out


def read(d, n):
    with open(os.path.join(d, n), newline='') as f:
        return list(csv.DictReader(f))


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(len(v) * p))] if v else 0.0


def saved_per_block(blocks):
    mean = [(s, sum(v[10:]) / len(v[10:])) if len(v) >= 40 else (s, None) for s, v in blocks]
    saved = collections.defaultdict(list)
    for i in range(1, len(mean) - 1):
        (a, x), (s, y), (b, z) = mean[i - 1:i + 2]
        if s and not a and not b and None not in (x, y, z):
            saved[s].append((x + z) / 2 - y)
    return saved


def spread(v):
    m = sum(v) / len(v)
    return m, (sum((x - m) ** 2 for x in v) / (len(v) - 1) / len(v)) ** .5 if len(v) > 1 else float('nan')


def switch_off(frames, per, name):
    blocks, busy, member = [], [], {}
    for f in frames:
        if not blocks or blocks[-1][0] != f['skip']:
            blocks.append((f['skip'], [])); busy.append((f['skip'], []))
        blocks[-1][1].append(float(f['frame_ms'])); busy[-1][1].append(float(f['gpu_busy_ms']))
        if len(blocks[-1][1]) > 10:                 # f belongs to block len(blocks) - 1, past its first 10 frames
            member[f['frame']] = len(blocks) - 1
    # a frame that was not measured has no GPU time: fill in the average of its block
    fill = lambda v: [x if x > 0 else sum(y for y in v if y > 0) / max(1, sum(y > 0 for y in v)) for x in v]
    gpu = saved_per_block([(s, fill(v) if any(x > 0 for x in v) else []) for s, v in busy])
    saved = saved_per_block(blocks)
    print("Frame time saved without a group / with a lighter version (only means something while the GPU limits the frame rate):")
    for s, v in sorted(saved.items(), key=lambda e: -sum(e[1]) / len(e[1])):
        m, se = spread(v)
        print(f"  {s[:30]:30} {m:6.2f} ms, standard error {se:.2f}, {len(v)} blocks" + ('' if abs(m) > 2.5 * se else '   not clearly different from zero'))
    if not saved:
        print("  too short: every group needs a full block of 60 frames between two normal ones")

    # per step: average GPU ms per frame in a group's blocks and in the normal blocks next to them
    steps, size = collections.defaultdict(lambda: collections.defaultdict(float)), collections.Counter(member.values())
    for p in per:
        if p['frame'] in member and p['id'] != '00000001':
            steps[member[p['frame']]][p['id']] += float(p['gpu_ms'])
    print("\nGPU time saved, and the steps that changed most:")
    for s, v in sorted(gpu.items(), key=lambda e: -sum(e[1]) / len(e[1])):
        m, se = spread(v)
        print(f"  {s[:30]:30} {m:6.2f} ms, standard error {se:.2f}, {len(v)} blocks" + ('' if abs(m) > 2.5 * se else '   not clearly different from zero'))
        change = collections.defaultdict(list)
        full = [i for i in range(1, len(blocks) - 1) if blocks[i][0] == s and all(len(blocks[j][1]) >= 40 for j in (i - 1, i, i + 1))]
        for i in full:
            for k in set(steps[i - 1]) | set(steps[i]) | set(steps[i + 1]):
                change[k].append(((steps[i - 1][k] / size[i - 1], steps[i + 1][k] / size[i + 1]), steps[i][k] / size[i]))
        rows = [(sum(sum(b) / 2 for b, _ in c) / len(full), sum(x for _, x in c) / len(full), k) for k, c in change.items()]
        for b, x, k in sorted(rows, key=lambda r: -abs(r[0] - r[1]))[:4]:
            if abs(b - x) >= 0.01:
                print(f"      {name(int(k, 16))[:42]:42} {b:6.3f} -> {x:6.3f} ms")
    print()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dir'); ap.add_argument('exe'); ap.add_argument('--top', type=int, default=30)
    a = ap.parse_args()
    steps, frames = read(a.dir, 'relink_prof_steps.csv'), read(a.dir, 'relink_prof_frames.csv')
    per, thr = read(a.dir, 'relink_prof_perframe.csv'), read(a.dir, 'relink_prof_threads.csv')
    ids = {int(s['id'], 16) for s in steps} | {int(t['id'], 16) for t in thr if t['what'] == 'step'}
    nm = names(a.exe, ids)
    name = lambda i: nm.get(i, f'step {i:08x}')
    if any(f.get('skip') for f in frames):
        switch_off(frames, per, name)
        print('The rest describes the normal frames only.\n')
        frames = [f for f in frames if not f['skip']]
        keep = {f['frame'] for f in frames}
        per = [p for p in per if p['frame'] in keep]
    ok = [f for f in frames if float(f['gpu_busy_ms']) > 0]
    if not ok:
        sys.exit('no measured frames')
    fms, busy = [float(f['frame_ms']) for f in ok], [float(f['gpu_busy_ms']) for f in ok]
    n = len(ok)
    print(f"{len(frames)} frames, {n} measured; render size {ok[-1]['render_w']}x{ok[-1]['render_h']}")
    print(f"frame time: average {sum(fms) / n:.2f} ms, 99th percentile {pct(fms, .99):.2f}, longest {max(fms):.1f}")
    print(f"GPU busy:   average {sum(busy) / n:.2f} ms, 99th percentile {pct(busy, .99):.2f}, longest {max(busy):.1f}\n")

    total = sum(busy)
    by = collections.defaultdict(lambda: [0.0, []])
    for p in per:
        i = int(p['id'], 16)
        if i != 1:
            by[i][0] += float(p['gpu_ms']); by[i][1].append(float(p['gpu_ms']))
    print(f"{'GPU time per step':42} {'ms/frame':>8} {'share':>6} {'99th %':>7} {'longest':>8} {'frames':>7}")
    order = sorted(by.items(), key=lambda e: -e[1][0])
    for i, (ms, v) in order[:a.top]:
        print(f"{name(i)[:42]:42} {ms / n:8.3f} {ms / total:6.1%} {pct(v, .99):7.2f} {max(v):8.2f} {len(v) / n:7.0%}")
    rest = sum(e[1][0] for e in order[a.top:])
    if rest:
        print(f"{'(' + str(len(order) - a.top) + ' more)':42} {rest / n:8.3f} {rest / total:6.1%}")

    # which steps grow in the heaviest tenth of the frames
    cut = pct(busy, .90)
    heavy = {int(f['frame']) for f in ok if float(f['gpu_busy_ms']) >= cut}
    light = {int(f['frame']) for f in ok if float(f['gpu_busy_ms']) <= pct(busy, .50)}
    h, l = collections.Counter(), collections.Counter()
    for p in per:
        fr, i = int(p['frame']), int(p['id'], 16)
        if i != 1:
            if fr in heavy: h[i] += float(p['gpu_ms'])
            if fr in light: l[i] += float(p['gpu_ms'])
    grow = sorted(((h[i] / len(heavy) - l[i] / len(light), i) for i in h), reverse=True)[:10]
    print(f"\nHeaviest tenth of the frames (GPU {cut:.2f} ms and more) compared with the lighter half:")
    for d, i in grow:
        if d > 0.02:
            print(f"  {name(i)[:42]:42} {l[i] / len(light):6.2f} -> {h[i] / len(heavy):6.2f} ms")

    print('\nParts of the biggest steps (target size, format number, d = depth only):')
    for i, (ms, v) in order[:10]:
        parts = sorted((s for s in steps if int(s['id'], 16) == i), key=lambda s: -float(s['total_ms']))[:5]
        print(f"  {name(i)}")
        for s in parts:
            print(f"      {s['kind']:7} {s['width']:>5}x{s['height']:<5} fmt {s['format']:>3}{'d' if s['depth_only'] == '1' else ' '} {float(s['total_ms']) / n:7.3f} ms/frame, "
                  f"{int(s['draws']) / n:7.1f} calls, {int(s['vertices']) / n:10.0f} vertices per frame")

    med = pct(fms, .5)
    slow = sorted((f for f in frames if float(f['frame_ms']) > max(1.6 * med, med + 4)), key=lambda f: -float(f['frame_ms']))
    print(f"\nLong frames (over {max(1.6 * med, med + 4):.1f} ms): {len(slow)}")
    for f in slow[:15]:
        print(f"  at {float(f['seconds']):6.2f} s: {float(f['frame_ms']):6.1f} ms | GPU {float(f['gpu_busy_ms']):6.2f} | present {f['present_ms']} exec {f['exec_ms']} map {f['map_ms']} finish {f['finish_ms']} | "
              f"textures {f['tex_n']} ({f['tex_ms']} ms) buffers {f['buf_n']} ({f['buf_ms']} ms) shaders {f['shader_n']} ({f['shader_ms']} ms)")

    print('\nCPU: busiest threads (share of the run one thread was working)')
    for t in sorted((t for t in thr if t['what'] == 'thread'), key=lambda t: -float(t['cpu_ms']))[:12]:
        print(f"  {t['id']:18} {float(t['share_of_run']):6.1%}  {t['name']}")
    print('CPU: steps that take longest to record (all threads together)')
    for t in sorted((t for t in thr if t['what'] == 'step'), key=lambda t: -float(t['cpu_ms']))[:12]:
        print(f"  {name(int(t['id'], 16))[:42]:42} {float(t['cpu_ms']) / len(frames):7.3f} ms/frame")


if __name__ == '__main__':
    main()

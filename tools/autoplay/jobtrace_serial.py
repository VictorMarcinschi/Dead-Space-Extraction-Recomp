# jobtrace_serial.py <trace.bin> [list hex]: which job code (kind 8 / 9 after each claim) fills the time when only one job of
# the list runs (the serial part of the chain), and its time per frame overall
import collections
import sys
import numpy as np

rec = np.dtype([('ns', '<u8'), ('kind', '<u4'), ('line', '<u4'), ('a', '<u4'), ('b', '<u4')])
ev = np.fromfile(sys.argv[1], dtype=rec)
ev = ev[ev['ns'] > 0]
ev = ev[np.argsort(ev['ns'], kind='stable')]
L = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0x10327A00
nf = max(1, int((ev['kind'] == 4).sum()) - 1)

open_, want_code, jobs = {}, {}, []  # jobs: (start, end, code key)
code_of = {}  # slot -> (pc, fn) from kind 8, waiting for its kind 9
for e in ev:
    k, line, a, b, t = int(e['kind']), int(e['line']), int(e['a']), int(e['b']), int(e['ns'])
    if k == 1 and line == L:
        open_[a] = [b, t, None]
        want_code[a] = True
    elif k == 8 and line in open_ and want_code.get(line):
        code_of[line] = (a, b)
    elif k == 9 and line in code_of:
        pc, fn = code_of.pop(line)
        if line in open_ and want_code.pop(line, False):
            open_[line][2] = f"LS {pc:05X} [{a:08X}] fn {fn:05X}{' reloc' if b else ''}"
    elif k == 2 and line == L:
        o = open_.pop(a, None)
        if o and o[0] == b:
            jobs.append((o[1], t, o[2] or "(no code seen)"))
jobs.sort()
# sweep: time intervals with exactly one job running are charged to that job's code
pts = []
for i, (s, e, key) in enumerate(jobs):
    pts += [(s, 1, i), (e, -1, i)]
pts.sort()
running, last = set(), pts[0][0]
alone, total = collections.Counter(), collections.Counter()
count = collections.Counter()
for s, e, key in jobs:
    total[key] += e - s
    count[key] += 1
for t, d, i in pts:
    if len(running) == 1:
        alone[jobs[next(iter(running))][2]] += t - last
    last = t
    if d > 0: running.add(i)
    else: running.discard(i)
a_sum = sum(alone.values())
print(f"{len(jobs)} jobs; time with exactly one job running: {a_sum / 1e6 / nf:.2f} ms/frame")
print("job code by time running alone (ms/frame), then its jobs/frame and total wall ms/frame:")
for key, v in alone.most_common(20):
    print(f"  {v / 1e6 / nf:6.2f} alone  {count[key] / nf:6.1f} jobs  {total[key] / 1e6 / nf:6.2f} total   {key}")
print("by total wall time:")
for key, v in total.most_common(12):
    print(f"  {v / 1e6 / nf:6.2f} total  {count[key] / nf:6.1f} jobs  median {np.median([e - s for s, e, k in jobs if k == key]) / 1e3:7.1f} us   {key}")

# jobtrace_report.py <trace.bin>: Heavenly Sword job-list trace (RFOM_HS_JOBTRACE, spu_channels.cpp): per frame and per list
import sys
import numpy as np

rec = np.dtype([('ns', '<u8'), ('kind', '<u4'), ('line', '<u4'), ('a', '<u4'), ('b', '<u4')])
ev = np.fromfile(sys.argv[1], dtype=rec)
ev = ev[ev['ns'] > 0]
ev = ev[np.argsort(ev['ns'], kind='stable')]
t0 = ev['ns'][0]
t = (ev['ns'] - t0) / 1e6  # ms
print(f"{len(ev)} events over {t[-1]:.0f} ms; kinds:", {k: int((ev['kind'] == k).sum()) for k in (1, 2, 3, 4)})

# jobs: claim (kind 1, a = SPU slot, b = job index) .. done (kind 2, same line / slot / index)
open_ = {}
jobs = []  # (line, slot, idx, start, end)
for i in range(len(ev)):
    k, line, a, b = int(ev['kind'][i]), int(ev['line'][i]), int(ev['a'][i]), int(ev['b'][i])
    if k == 1:
        open_[(line, a)] = (b, t[i])
    elif k == 2:
        o = open_.pop((line, a), None)
        if o and o[0] == b:
            jobs.append((line, a, b, o[1], t[i]))
jobs = np.array(jobs, dtype=[('line', 'u4'), ('slot', 'u4'), ('idx', 'u4'), ('s', 'f8'), ('e', 'f8')])
d = jobs['e'] - jobs['s']
print(f"{len(jobs)} jobs; duration ms: median {np.median(d):.3f} p90 {np.percentile(d, 90):.3f} p99 {np.percentile(d, 99):.3f} max {d.max():.2f}")

flips = t[ev['kind'] == 4]
fd = np.diff(flips)
print(f"{len(flips)} flips, frame ms median {np.median(fd):.1f} p90 {np.percentile(fd, 90):.1f}")

# per frame: jobs, SPU-busy time in jobs, wall span of job activity, concurrency
rows = []
for f in range(len(flips) - 1):
    a, b = flips[f], flips[f + 1]
    m = (jobs['s'] >= a) & (jobs['s'] < b)
    if not m.any():
        continue
    jj = jobs[m]
    busy = (np.minimum(jj['e'], b) - jj['s']).sum()
    # union of busy intervals = time at least one SPU is in a job
    iv = sorted(zip(jj['s'], np.minimum(jj['e'], b)))
    union, cs, ce = 0.0, iv[0][0], iv[0][1]
    for s, e in iv[1:]:
        if s > ce:
            union += ce - cs; cs, ce = s, e
        else:
            ce = max(ce, e)
    union += ce - cs
    kicks = int(((ev['kind'] == 3) & (t >= a) & (t < b)).sum())
    rows.append((b - a, m.sum(), busy, union, kicks, len(set(jj['line']))))
rows = np.array(rows)
print("per frame (median / p90): frame ms %.1f / %.1f, jobs %.0f / %.0f, job SPU-ms %.1f / %.1f, any-SPU-busy ms %.1f / %.1f, kicks %.0f / %.0f, lists %.0f / %.0f" % tuple(
    v for c in range(6) for v in (np.median(rows[:, c]), np.percentile(rows[:, c], 90))))
print("concurrency while busy (job SPU-ms / any-busy ms): median %.2f" % np.median(rows[:, 2] / np.maximum(rows[:, 3], 1e-9)))

# lists: per header line, jobs per frame, mean duration, typical span claim-first .. done-last per frame
print("\nlists by SPU time:")
lines, inv = np.unique(jobs['line'], return_inverse=True)
nf = max(1, len(rows))
stats = []
for li, line in enumerate(lines):
    jj = jobs[inv == li]
    dd = jj['e'] - jj['s']
    spans = []
    for f in range(len(flips) - 1):
        m = (jj['s'] >= flips[f]) & (jj['s'] < flips[f + 1])
        if m.any():
            spans.append(jj['e'][m].max() - jj['s'][m].min())
    par = dd.sum() / max(1e-9, sum(spans))
    stats.append((dd.sum() / nf, line, len(jj) / nf, np.median(dd), np.median(spans) if spans else 0, par))
for st in sorted(stats, reverse=True)[:15]:
    print("  list %08X: %6.2f SPU-ms/frame, %5.1f jobs/frame, job median %.3f ms, span/frame median %.2f ms, SPUs in parallel %.2f" % (st[1], st[0], st[2], st[3], st[4], st[5]))

# gaps between a job's done and the next claim on the same list (any slot), within frames
gaps = []
for li, line in enumerate(lines):
    jj = np.sort(jobs[inv == li], order='s')
    ends = np.maximum.accumulate(jj['e'])
    g = jj['s'][1:] - ends[:-1]
    gaps.extend(g[(g > 0) & (g < 5)])
gaps = np.array(gaps)
if len(gaps):
    print(f"\nidle gaps inside lists (next claim after all earlier jobs done, < 5 ms): {len(gaps)/nf:.0f} per frame, median {np.median(gaps)*1000:.0f} us, p90 {np.percentile(gaps, 90)*1000:.0f} us, sum {gaps.sum()/nf:.2f} ms/frame")

# barriers (kind 5): the job manager's fetches of a wait entry's halfword; closed = some halfword nonzero
w = ev[ev['kind'] == 5]
if len(w):
    wt = (w['ns'] - t0) / 1e6
    print(f"\nbarrier fetches: {len(w)} ({len(w)/nf:.0f} per frame), closed {100*(w['a']!=0).mean():.0f} %")
    eas, winv = np.unique(w['line'], return_inverse=True)
    out = []
    for i, ea in enumerate(eas):
        m = winv == i
        closed = w['a'][m] != 0
        tt = wt[m]
        # closed stretches: from a closed fetch to the next open fetch of the same EA
        dur, start = [], None
        for c, x in zip(closed, tt):
            if c and start is None: start = x
            elif not c and start is not None: dur.append(x - start); start = None
        out.append((sum(dur) / nf, ea, m.sum() / nf, 100 * closed.mean(), np.median(dur) if dur else 0, len(dur) / nf))
    for o in sorted(out, reverse=True)[:12]:
        print("  EA %08X: closed %5.2f ms/frame (stretches %.1f/frame, median %.2f ms), %5.1f fetches/frame, %3.0f %% closed" % (o[1], o[0], o[5], o[4], o[2], o[3]))

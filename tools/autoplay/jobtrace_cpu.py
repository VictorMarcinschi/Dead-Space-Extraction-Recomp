# jobtrace_cpu.py <trace.bin>: per job, wall time (claim -> done) against the worker's CPU time (RFOM_HS_JOBTRACE kinds 6 / 7)
import sys
import numpy as np

rec = np.dtype([('ns', '<u8'), ('kind', '<u4'), ('line', '<u4'), ('a', '<u4'), ('b', '<u4')])
ev = np.fromfile(sys.argv[1], dtype=rec)
ev = ev[ev['ns'] > 0]
ev = ev[np.argsort(ev['ns'], kind='stable')]
k = ev['kind']
# TSC rate from kind 7 (TSC) against ns
t7 = ev[k == 7]
tsc = t7['a'].astype(np.uint64) | (t7['b'].astype(np.uint64) << np.uint64(32))
rate = np.polyfit(t7['ns'].astype(np.float64), tsc.astype(np.float64), 1)[0]  # TSC ticks per ns
print(f"TSC {rate:.3f} GHz; {len(ev)} events")
# per slot: claim (1) / done (2) each followed by a kind 6 on the same slot
last_cyc = {}
pending = {}  # slot -> (kind, line, idx, ns) waiting for its kind 6
open_ = {}    # (line, slot) -> (idx, ns, cyc)
jobs = []
for e in ev:
    kk = int(e['kind'])
    if kk in (1, 2):
        pending.setdefault(int(e['a']), []).append((kk, int(e['line']), int(e['b']), int(e['ns'])))
    elif kk == 6:
        slot = int(e['line'])
        cyc = int(e['a']) | (int(e['b']) << 32)
        for (pk, line, idx, ns) in pending.pop(slot, []):
            if pk == 1:
                open_[(line, slot)] = (idx, ns, cyc)
            else:
                o = open_.pop((line, slot), None)
                if o and o[0] == idx:
                    jobs.append((line, slot, idx, o[1], ns, (cyc - o[2]) / rate))
jobs = np.array(jobs, dtype=[('line', 'u4'), ('slot', 'u4'), ('idx', 'u4'), ('s', 'f8'), ('e', 'f8'), ('cpu', 'f8')])
wall = (jobs['e'] - jobs['s'])
cpu = jobs['cpu']
print(f"{len(jobs)} jobs with CPU time")
flips = ev['ns'][k == 4].astype(np.float64)
nf = max(1, len(flips) - 1)
for line in np.unique(jobs['line']):
    m = jobs['line'] == line
    w, c = wall[m], cpu[m]
    print(f"list {line:08X}: {m.sum() / nf:6.1f} jobs/frame; wall {w.sum() / 1e6 / nf:6.2f} ms/frame, CPU {c.sum() / 1e6 / nf:6.2f} ms/frame "
          f"({100 * c.sum() / max(1, w.sum()):.0f} % of wall); per job wall median {np.median(w) / 1e3:.1f} us, CPU median {np.median(c) / 1e3:.1f} us")
    lost = w - c
    big = lost > 200e3
    print(f"   jobs that lost > 0.2 ms to not running: {100 * big.mean():.1f} %, their lost time {lost[big].sum() / 1e6 / nf:.2f} ms/frame; "
          f"lost p50 {np.median(lost) / 1e3:.1f} us p90 {np.percentile(lost, 90) / 1e3:.1f} us p99 {np.percentile(lost, 99) / 1e3:.0f} us")

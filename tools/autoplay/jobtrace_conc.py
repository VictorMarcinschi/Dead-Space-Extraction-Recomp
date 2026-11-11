# jobtrace_conc.py <trace.bin> [list hex]: how many jobs of the list run at once, as a share of the time any runs
import sys
import numpy as np
rec = np.dtype([('ns', '<u8'), ('kind', '<u4'), ('line', '<u4'), ('a', '<u4'), ('b', '<u4')])
ev = np.fromfile(sys.argv[1], dtype=rec); ev = ev[ev['ns'] > 0]; ev = ev[np.argsort(ev['ns'], kind='stable')]
L = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0x10327A00
open_, pts = {}, []
for e in ev:
    k, line, a, b, t = int(e['kind']), int(e['line']), int(e['a']), int(e['b']), int(e['ns'])
    if line != L or k not in (1, 2): continue
    if k == 1: open_[a] = (b, t)
    else:
        o = open_.pop(a, None)
        if o and o[0] == b: pts += [(o[1], 1), (t, -1)]
pts.sort()
dur = np.zeros(8); cur = 0; last = pts[0][0]
for t, d in pts:
    dur[min(cur, 7)] += t - last; cur += d; last = t
busy = dur[1:].sum()
print("jobs running at once (share of the time at least one runs): " + ", ".join(f"{n}: {100 * dur[n] / busy:.1f} %" for n in range(1, 7)))
print(f"time with none running: {100 * dur[0] / (busy + dur[0]):.1f} % of the trace")

# ab_summary.py <pacing.csv> [lo hi] [--skip n]
# Compares the two halves of an RFOM_AB run (runtime.hpp: the listed switches alternate between off and on inside one
# run; the pacing log's `ab` column is 0 / 1, 2 for a frame the phase changed in). Frames are grouped into segments of
# one phase (the first --skip frames of a segment are dropped, default 3: work started under the other setting);
# each "on" segment is compared with the mean of its two "off" neighbours, so drift of the machine's load or of the
# scene cancels to first order. Columns: frame ms, FIFO held in the game's jump loops (waiting for the main thread),
# FIFO work (frame - loop). lo / hi restrict the frames by draw count (default: all).
# Run with D:\tools\autoplay-venv\Scripts\python.exe. Killzone 2, 2026-11-10.
import argparse, csv, statistics, sys

ap = argparse.ArgumentParser()
ap.add_argument('csv')
ap.add_argument('lo', nargs='?', type=int, default=0)
ap.add_argument('hi', nargs='?', type=int, default=1 << 30)
ap.add_argument('--skip', type=int, default=3)
a = ap.parse_args()
path, lo, hi, skip = a.csv, a.lo, a.hi, a.skip
rows = list(csv.reader(open(path)))
head = rows[0]
ms_i, draws_i, loop_i, ab_i = 1, head.index('draws'), head.index('loop_ms'), head.index('ab')
gs_i = head.index('gpu_sync')
segs = []  # [phase, [(ms, loop, work, gpu_sync)]]
for r in rows[1:]:
    if len(r) <= ab_i: continue
    ab = int(r[ab_i])
    if ab == 2:
        segs.append([None, []])
        continue
    if not segs or segs[-1][0] not in (None, ab): segs.append([ab, []])
    segs[-1][0] = ab
    if lo <= int(r[draws_i]) <= hi:
        segs[-1][1].append((float(r[ms_i]), float(r[loop_i]), float(r[ms_i]) - float(r[loop_i]), float(r[gs_i])))
segs = [(p, f[skip:]) for p, f in segs if p is not None and len(f) > skip + 4]
if len(segs) < 3: sys.exit(f'{len(segs)} usable segments: not an RFOM_AB run, or too short')
med = lambda fr, k: statistics.median(x[k] for x in fr)
names = ['frame ms', 'held in jump loops', 'FIFO work', 'gpu sync']
for phase in (0, 1):
    fr = [x for p, f in segs if p == phase for x in f]
    print(f"{'on ' if phase else 'off'}: {len(fr):5d} frames in {sum(1 for p, f in segs if p == phase):3d} segments: " +
          ', '.join(f"{names[k]} {med(fr, k):.2f}" for k in range(4)) + f"  ({1000 / med(fr, 0):.1f} fps)")
# paired: each on-segment against its off neighbours
d = [[] for _ in range(4)]
for i in range(1, len(segs) - 1):
    if segs[i][0] != 1 or segs[i - 1][0] != 0 or segs[i + 1][0] != 0: continue
    for k in range(4):
        d[k].append(med(segs[i][1], k) - (med(segs[i - 1][1], k) + med(segs[i + 1][1], k)) / 2)
if d[0]:
    n = len(d[0])
    print(f"paired, on minus the mean of the off segments before and after ({n} pairs): " + ', '.join(
        f"{names[k]} {statistics.median(d[k]):+.2f} ms (better in {sum(1 for x in d[k] if x < 0)}/{n})" for k in range(3)))

# frame_trace.py <trace.txt> [--frame N] [--width 160] [--frames A:B]
# Frame timelines from an RFOM_SYNC_TRACE text file ("<ns> <thread tag> <kind> <name> <a> <b> <cycles>", sync_trace.cpp):
# where each frame's time goes on the main thread (its waits by syscall and caller), on the RSX FIFO thread (held in the
# game's jump loops, the write-back before a user command) and on the SPURS workers (which workload, idle in the kernel).
# Prints medians per frame over the window, the main thread's waits by caller, CPU time against wall time per thread
# (how much of a frame the scheduler took: a busy PC), and one frame as a text timeline.
# Run with D:\tools\autoplay-venv\Scripts\python.exe. Killzone 2, 2026-11-10 (60 fps: what the main thread waits on).
import sys
from collections import defaultdict

path = sys.argv[1]
opt = {'--frame': None, '--width': 160, '--frames': None}
for i, a in enumerate(sys.argv):
    if a in opt: opt[a] = sys.argv[i + 1]
width = int(opt['--width'])

names = {}
cycles_per_ms = 0.0
ev = defaultdict(list)  # tag -> [(ns, kind, name, a, b, cycles)]
for line in open(path, encoding='utf-8', errors='replace'):
    if line.startswith('# cycles_per_ms'):
        cycles_per_ms = float(line.split()[2])
        continue
    if line.startswith('#'):
        p = line.split(None, 3)
        names[int(p[2], 16)] = p[3].strip()
        continue
    p = line.split()
    if len(p) < 6: continue
    ev[int(p[1], 16)].append((int(p[0]), p[2], p[3], int(p[4], 16), int(p[5], 16), int(p[6]) if len(p) > 6 else 0))
for t in ev: ev[t].sort(key=lambda e: e[0])

def tag_of(name):
    return [t for t, n in names.items() if n == name]
MAIN = 0x01000000
FIFO = 0x0F000001
workers = sorted(t for t, n in names.items() if n.startswith('spurs worker') and 'one-SPU' not in n and t in ev)
flips = [e[0] for e in ev[FIFO] if e[1] == 'F']
if len(flips) < 3: sys.exit('fewer than 3 flips in the trace')

def intervals(tag, begin, end, key=lambda e: (e[2], e[4])):
    """[(t0, t1, label)] of begin..end event pairs on one thread (nesting: innermost closes first)."""
    out, stack = [], []
    for e in ev[tag]:
        if e[1] == begin: stack.append(e)
        elif e[1] == end and stack:
            b = stack.pop()
            out.append((b[0], e[0], key(b)))
    return out

sysc = intervals(MAIN, 'S', 's')                       # (name, lr)
imps = intervals(MAIN, 'I', 'i')
loops = intervals(FIFO, 'J', 'j', key=lambda e: e[3])
fidle = intervals(FIFO, 'B', 'b', key=lambda e: e[3])   # GET == PUT
draws = [e[0] for e in ev[FIFO] if e[1] == 'D']
wbs = intervals(FIFO, 'W', 'u', key=lambda e: e[3])
acq = intervals(FIFO, 'A', 'a', key=lambda e: e[3])
wk = {w: intervals(w, 'K', 'k', key=lambda e: e[3]) for w in workers}
idle = {w: intervals(w, 'Z', 'z', key=lambda e: 0) for w in workers}
tasks = {w: intervals(w, 'T', 't', key=lambda e: e[3]) for w in workers}

def clip_sum(iv, a, b, pred=lambda l: True):
    return sum(min(e, b) - max(s, a) for s, e, l in iv if e > a and s < b and pred(l)) / 1e6

BLOCKING = ('sys_timer_usleep', 'sys_cond_wait', 'sys_event_queue_receive', 'sys_mutex_lock', 'sys_lwmutex_lock', 'sys_lwcond_wait',
            'sys_semaphore_wait', 'sys_ppu_thread_join', 'sys_ppu_thread_yield', 'sys_event_flag_wait', 'sys_rwlock_rlock', 'sys_rwlock_wlock',
            '_sys_lwmutex_lock', '_sys_lwcond_wait')
def med(v, q=0.5):
    v = sorted(v)
    return v[int((len(v) - 1) * q)] if v else 0.0

fr = list(zip(flips[:-1], flips[1:]))
if opt['--frames']:
    a, b = opt['--frames'].split(':')
    fr = fr[int(a):int(b)]
rows = []
by_site = defaultdict(lambda: [0, 0.0])
for a, b in fr:
    blocked = clip_sum(sysc, a, b, lambda l: l[0] in BLOCKING)
    label = clip_sum(sysc, a, b, lambda l: l[0] == 'sys_timer_usleep' and l[1] in (0x00048238, 0x000471A8))
    loop = clip_sum(loops, a, b)
    wb = clip_sum(wbs, a, b)
    busy = [clip_sum(wk[w], a, b) for w in workers]
    rows.append(((b - a) / 1e6, blocked, label, loop + clip_sum(fidle, a, b), wb, sum(busy), clip_sum(acq, a, b)))
    for s, e, l in sysc:
        if e > a and s < b and l[0] in BLOCKING:
            k = by_site[l]
            k[0] += 1
            k[1] += (min(e, b) - max(s, a)) / 1e6
n = len(rows)
col = lambda i, q=0.5: med([r[i] for r in rows], q)
print(f"{n} frames; per frame, median (p90):")
print(f"  frame                         {col(0):6.2f} ms ({col(0, 0.9):.2f})")
print(f"  main thread blocked           {col(1):6.2f} ms ({col(1, 0.9):.2f})   of it waiting for the RSX label {col(2):.2f} ms")
print(f"  FIFO held (jump loops, idle)  {col(3):6.2f} ms ({col(3, 0.9):.2f})   FIFO working {col(0) - col(3):.2f} ms; write-back before user commands {col(4):.2f} ms; label acquire {col(6):.2f} ms")
print(f"  SPURS workers in workloads    {col(5):6.2f} ms ({col(5, 0.9):.2f}) summed over {len(workers)} workers")
print("\nmain thread waits by syscall and caller, per frame:")
for l, (cnt, ms) in sorted(by_site.items(), key=lambda kv: -kv[1][1])[:16]:
    print(f"  {l[0]:26s} lr {l[1]:08X}: {cnt / n:7.1f} calls, {ms / n:6.2f} ms ({1000 * ms / max(cnt, 1):.0f} us each)")

# CPU time against wall time: between two events of a thread that carry its cycle count, the thread either ran or was
# off the CPU (preempted, or yielding in a spin). Blocking syscalls are left out for the main thread.
if cycles_per_ms:
    def cpu_wall(tag, a, b, skip=None):
        """(wall ms, cpu ms) of a thread inside [a, b] between consecutive cycle-stamped events, without the intervals `skip` says to leave out"""
        wall = cpu = 0.0
        prev = None
        for e in ev[tag]:
            if not e[5]: continue
            if prev and prev[0] >= a and e[0] <= b and not (skip and skip(prev, e)):
                wall += (e[0] - prev[0]) / 1e6
                cpu += (e[5] - prev[5]) / cycles_per_ms
            prev = e
        return wall, cpu
    blocked = lambda p0, p1: p0[1] == 'S' and p0[2] in BLOCKING
    a0, b0 = fr[0][0], fr[-1][1]
    print()
    print("CPU against wall time per frame (wall the thread was not blocked in a wait; CPU it got; the rest it was off the CPU):")
    w, c = cpu_wall(MAIN, a0, b0, blocked)
    print(f"  main thread, outside blocking syscalls: {w / n:6.2f} ms wall, {c / n:6.2f} ms CPU -> {(w - c) / n:5.2f} ms off the CPU")
    w, c = cpu_wall(MAIN, a0, b0, lambda p0, p1: not blocked(p0, p1))
    print(f"  main thread, in sleeps and waits:       {w / n:6.2f} ms wall, {c / n:6.2f} ms CPU (yield loops of short sleeps)")
    w, c = cpu_wall(FIFO, a0, b0, lambda p0, p1: p0[1] in ('J', 'B', 'W'))
    print(f"  FIFO thread, working:                   {w / n:6.2f} ms wall, {c / n:6.2f} ms CPU -> {(w - c) / n:5.2f} ms off the CPU (or in GPU waits)")
    w, c = cpu_wall(FIFO, a0, b0, lambda p0, p1: p0[1] not in ('J', 'B'))
    print(f"  FIFO thread, held (spinning):           {w / n:6.2f} ms wall, {c / n:6.2f} ms CPU")
    tw = tc = 0.0
    per = defaultdict(lambda: [0.0, 0.0])
    for wkr in workers:
        prev = None
        for e in ev[wkr]:
            if e[1] == 'K': prev = e
            elif e[1] == 'k' and prev and prev[0] >= a0 and e[0] <= b0:
                per[prev[3]][0] += (e[0] - prev[0]) / 1e6
                per[prev[3]][1] += (e[5] - prev[5]) / cycles_per_ms
                prev = None
    for wid, (w, c) in sorted(per.items(), key=lambda kv: -kv[1][0]):
        print(f"  SPURS workload {wid:2d}:                      {w / n:6.2f} ms wall, {c / n:6.2f} ms CPU -> {(w - c) / n:5.2f} ms waiting inside or off the CPU")

# workloads by worker time, dispatch counts and lengths
wl = defaultdict(lambda: [0, 0.0])
for w in workers:
    for s, e, l in wk[w]:
        if e > fr[0][0] and s < fr[-1][1]:
            wl[l][0] += 1
            wl[l][1] += (e - s) / 1e6
print("\nworkloads (dispatches and worker ms per frame, median dispatch):")
for l, (cnt, ms) in sorted(wl.items(), key=lambda kv: -kv[1][1]):
    d = sorted((e - s) / 1e3 for w in workers for s, e, ll in wk[w] if ll == l and e > fr[0][0] and s < fr[-1][1])
    print(f"  wid {l:2d}: {cnt / n:6.1f} dispatches, {ms / n:6.2f} ms, median {med(d):.0f} us, p90 {med(d, 0.9):.0f} us")
# idle workers while the main thread is blocked on SPU work (not the label wait)
tot_idle = sum(clip_sum(idle[w], fr[0][0], fr[-1][1]) for w in workers)
print(f"\nworkers idle in the kernel: {tot_idle / n:.2f} ms per frame summed ({100 * tot_idle / max(1e-9, len(workers) * sum(r[0] for r in rows)):.0f} % of worker time)")

# wake latency: a ready-count store / task creation on any PPU thread -> the next dispatch start on a worker that was idle
kicks = sorted(e[0] for t in ev for e in ev[t] if e[1] == 'r' or (e[1] == 'I' and e[2] in ('cellSpursCreateTask', 'cellSpursCreateTaskWithAttribute', 'cellSpursSendSignal')))
starts = sorted(s for w in workers for s, e, l in wk[w])
lat, j = [], 0
for k in kicks:
    while j < len(starts) and starts[j] < k: j += 1
    if j < len(starts) and starts[j] - k < 5e6: lat.append((starts[j] - k) / 1e3)
if lat: print(f"PPU kick (ready count store / task create / signal) -> next dispatch on any worker: median {med(lat):.0f} us, p90 {med(lat, 0.9):.0f} us, p99 {med(lat, 0.99):.0f} us ({len(kicks) / n:.1f} kicks per frame)")

# one frame as a timeline
fi = int(opt['--frame']) if opt['--frame'] is not None else min(range(n), key=lambda i: abs(rows[i][0] - col(0)))
a, b = fr[fi]
print(f"\nframe {fi}: {rows[fi][0]:.2f} ms, one column = {(b - a) / width / 1e3:.0f} us")
def lane(marks):
    """marks: [(t0, t1, char)] later entries win; a column takes the char covering most of it."""
    cover = [defaultdict(float) for _ in range(width)]
    step = (b - a) / width
    for s, e, ch in marks:
        if e <= a or s >= b: continue
        c0, c1 = int((max(s, a) - a) / step), min(width - 1, int((min(e, b) - a - 1) / step))
        for c in range(c0, c1 + 1):
            cover[c][ch] += min(e, a + (c + 1) * step) - max(s, a + c * step)
    return ''.join(max(c.items(), key=lambda kv: kv[1])[0] if c and max(c.values()) > step * 0.3 else '.' for c in cover)
def sys_char(l):
    if l[0] == 'sys_timer_usleep': return 'L' if l[1] in (0x00048238, 0x000471A8) else 'p'
    if l[0] == 'sys_cond_wait': return 'C'
    if l[0] == 'sys_event_queue_receive': return 'E'
    return 'm' if l[0] in BLOCKING else None
print("  main  " + lane([(s, e, sys_char(l)) for s, e, l in sysc if sys_char(l)]) + "   L label wait, C cond wait, p usleep poll, E event queue, m mutex / other")
step = (b - a) / width
dr = [0] * width
for t in draws:
    if a <= t < b: dr[min(width - 1, int((t - a) / step))] += 1
print("  draws " + ''.join('.' if not n else str(min(9, 1 + n * 9 // (max(dr) + 1))) for n in dr) + f"   draws per column, 9 = {max(dr)}")
print("  fifo  " + lane([(s, e, 'J') for s, e, l in loops] + [(s, e, 'i') for s, e, l in fidle] + [(s, e, 'W') for s, e, l in wbs] + [(s, e, 'A') for s, e, l in acq]) + "   J held in a jump loop, i idle (GET = PUT), W write-back, A label acquire")
for w in workers:
    print(f"  spu{w & 0xFF}  " + lane([(s, e, format(l, 'X')) for s, e, l in wk[w]] + [(s, e, '-') for s, e, l in idle[w]]) + "   <hex wid> in a workload, - idle in the kernel")
for t in sorted(ev):
    if t in (MAIN, FIFO) or t in workers: continue
    iv = [(s, e, sys_char(l) or 'x') for s, e, l in intervals(t, 'S', 's')]
    run = [e for e in ev[t] if a <= e[0] < b]
    if len(run) < 4: continue
    # a PPU thread: '#' where it runs (between syscalls), wait letters where it blocks
    first, last = run[0][0], run[-1][0]
    print(f"  {names.get(t, format(t, 'X'))[:22]:22s}\n        " + lane([(first, last, '#')] + iv))
ucmd = [e[0] for e in ev[FIFO] if e[1] == 'u' and a <= e[0] < b]
rel = [(e[0], e[3], e[4]) for e in ev[FIFO] if e[1] == 'R' and a <= e[0] < b]
# the frame's hand-offs in order
marks = [(s, f"FIFO held in a jump loop at {l:X} for {(e - s) / 1e6:.2f} ms") for s, e, l in loops if a <= s < b and e - s > 200e3]
marks += [(s, f"FIFO idle (GET = PUT) for {(e - s) / 1e6:.2f} ms") for s, e, l in fidle if a <= s < b and e - s > 200e3]
marks += [(s, f"FIFO: write-back before user command {l:X}, {(e - s) / 1e6:.2f} ms") for s, e, l in wbs if a <= s < b]
marks += [(s, f"main: {l[0]} from {l[1]:08X}, {(e - s) / 1e6:.2f} ms") for s, e, l in sysc if a <= s < b and l[0] in BLOCKING and e - s > 300e3]
runs, cur = [], None  # runs of short sleeps from one caller (a poll loop)
for s, e, l in sorted(sysc):
    if not (a <= s < b) or l[0] != 'sys_timer_usleep' or e - s > 300e3: continue
    if cur and cur[2] == l[1] and s - cur[1] < 300e3: cur[1] = e; cur[3] += 1
    else:
        cur = [s, e, l[1], 1]
        runs.append(cur)
marks += [(s, f"main: {n} short sleeps from {lr:08X} over {(e - s) / 1e6:.2f} ms") for s, e, lr, n in runs if e - s > 300e3]
marks += [(e[0], f"main: {e[2]}") for e in ev[MAIN] if a <= e[0] < b and e[1] == 'I' and e[2] in ('_cellGcmSetFlipCommand', 'cellGcmSetFlipCommand', 'cellGcmSetFlip')]
if draws:
    inf = [t for t in draws if a <= t < b]
    if inf: marks += [(inf[0], f"FIFO: first of {len(inf)} draws"), (inf[-1], "FIFO: last draw")]
print("  hand-offs (ms after the flip):")
for t, s in sorted(marks): print(f"    {(t - a) / 1e6:7.2f}  {s}")
print("  user commands at ms: " + ' '.join(f"{(t - a) / 1e6:.2f}" for t in ucmd))
print("  label writes by the RSX (ms: offset=value): " + ' '.join(f"{(t - a) / 1e6:.2f}:{o:X}={v:X}" for t, o, v in rel[:40]))

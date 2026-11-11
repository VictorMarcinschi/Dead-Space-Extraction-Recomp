# Per run: the renderer's CPU cost per draw (us: "CPU in draw calls" / draws a frame, logged every 600 frames, median
# over the windows after frame 2400), the GPU ms a frame and the index cache line. A run-to-run instrument that the
# fight's own swings do not move (2026-11-06: the DWM core made every run 20-25 % slower; per-draw CPU showed it).
#   D:\tools\autoplay-venv\Scripts\python.exe tools\autoplay\drawcost.py <run tag>...   (gamedata/autoplay/<tag>)
import re, sys, statistics

for run in sys.argv[1:]:
    cpu = []
    gpu = []
    draws = None
    frames = 0
    cache = None
    for line in open(f"gamedata/autoplay/{run}/game.err.log", errors="replace"):
        m = re.search(r"rsx: flip (\d+) .*?([\d.]+) draws/frame", line)
        if m:
            frames = int(m.group(1))
            draws = float(m.group(2))
            continue
        m = re.search(r"renderer: GPU ([\d.]+) ms/frame.*CPU in draw calls ([\d.]+) ms/frame", line)
        if m and draws and draws > 1000 and frames > 2400:
            gpu.append(float(m.group(1)))
            cpu.append(float(m.group(2)) * 1000 / draws)
        m = re.search(r"index cache (\d+) hits / (\d+) misses / (\d+) stale / (\d+) evicted(?: / (\d+) mismatches)?, (\d+) MB", line)
        if m:
            cache = m.groups()
    if not cpu:
        print(f"{run:16s} no renderer windows after frame 2400")
        continue
    print(f"{run:16s} draw CPU us/draw median {statistics.median(cpu):.2f} (n={len(cpu)}), GPU ms median {statistics.median(gpu):.2f}"
          + (f", index cache hits/misses/stale/evicted/mismatches/MB {cache}" if cache else ""))

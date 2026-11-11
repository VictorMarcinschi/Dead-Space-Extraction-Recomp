# fps60_report.py <run>...: 60 fps pacing (after the first 40 s): fps median, per-second p5, frames > 17.5 / 34 ms, SPU interpreted share
import csv, sys, re, statistics, pathlib
for run in sys.argv[1:]:
    p = pathlib.Path(run)
    ms = [float(r["ms"]) for r in csv.DictReader(open(p / "pacing.csv"))]
    t, secs, cur, acc = 0.0, [], 0, 0.0
    kept = []
    for m in ms:
        t += m
        if t < 40000: continue
        kept.append(m); acc += m; cur += 1
        if acc >= 1000: secs.append(cur * 1000 / acc); acc, cur = 0.0, 0
    secs.sort()
    p5 = secs[int(len(secs) * 0.05)] if secs else 0
    interp = [float(x) for x in re.findall(r"spu stats spurs\d: ([\d.]+)%", (p / "game.err.log").read_text(errors="ignore"))]
    print(f"{p.name:22s} {len(secs):3d} s  median {statistics.median(secs):5.1f}  p5 {p5:5.1f}  >17.5ms {100*sum(m>17.5 for m in kept)/len(kept):4.1f}%  >34ms {100*sum(m>34 for m in kept)/len(kept):4.1f}%  interp {statistics.mean(interp[len(interp)//3:]) if interp else 0:.2f}%")

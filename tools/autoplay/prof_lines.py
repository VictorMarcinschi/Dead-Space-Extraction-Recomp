# prof_lines.py <game.err.log>...: SPURS workers' profiled source lines in generated_spu mapped to the SPU instruction above
# each (the "// LS: word  mnemonic" comment), summed per mnemonic, plus the runtime's own lines and the hottest SPU blocks
# (a build with -DRFOM_SPU_LINE_INFO=ON, runs with RFOM_PROFILE_TOP=150)
import collections
from pathlib import Path
import re
import sys

GEN = Path(__file__).resolve().parents[2] / "generated_spu"
files = {}


def src(name):
    if name not in files:
        try:
            files[name] = open(f"{GEN}/{name}", errors="ignore").read().split("\n")
        except OSError:
            files[name] = []
    return files[name]


by_op, by_line, runtime, kinds = collections.Counter(), collections.Counter(), collections.Counter(), collections.Counter()
workers = 0
for path in sys.argv[1:]:
    cur = None
    for line in open(path, errors="ignore"):
        m = re.match(r"\[prof\]\s+([\d.]+)% cpu  (.+?)\s+\(", line)
        if m:
            cur = m.group(2).startswith("spurs worker")
            workers += cur
            continue
        if not cur:
            continue
        m = re.match(r"\[prof\]      line\s+([\d.]+)%  (\S+):(\d+)", line)
        if not m:
            continue
        pct, f, n = float(m.group(1)), m.group(2), int(m.group(3))
        if not f.startswith("spu_funcs_"):
            runtime[f"{f}:{n}"] += pct
            kinds["runtime"] += pct
            continue
        kinds["generated"] += pct
        lines = src(f)
        op, code, k = "?", lines[n - 1].strip() if n - 1 < len(lines) else "?", n - 1
        while k > 0 and k > n - 40:
            mm = re.match(r"\s*// ([0-9A-F]{5}): [0-9A-F]{8}  (\S+)", lines[k])
            if mm:
                op = mm.group(2)
                break
            if lines[k].startswith("L_"):
                op = "(block entry)"
                break
            k -= 1
        by_op[op] += pct
        by_line[f"{f}:{n} {op}: {code[:90]}"] += pct
w = max(1, workers)
print(f"{workers} worker windows; listed lines: generated {kinds['generated'] / w:.1f} %, runtime {kinds['runtime'] / w:.1f} % of a worker")
print("\ngenerated code by SPU instruction (% of a worker):")
for op, v in by_op.most_common(30):
    print(f"  {v / w:5.2f}  {op}")
print("\nhottest generated lines:")
for s, v in by_line.most_common(25):
    print(f"  {v / w:5.2f}  {s}")
print("\nhottest runtime lines:")
for s, v in runtime.most_common(25):
    print(f"  {v / w:5.2f}  {s}")

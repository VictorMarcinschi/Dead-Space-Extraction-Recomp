"""Gameplay frame pacing of finished runs (digest.pacing on <run>/pacing.csv): frames, per-frame p95 ms, and the
per-second p5 fps (95 % of the clean one-second gameplay windows reach it; the 30 fps target is >= 29).

  python tools\\autoplay\\fps_report.py <run folder or tag>...
"""
import sys
from pathlib import Path

import digest
from game import ROOT


def main() -> int:
    for a in sys.argv[1:]:
        d = Path(a) if Path(a).is_dir() else ROOT / "gamedata" / "autoplay" / a
        p = digest.pacing(d, [], set(), [])
        if not p:
            print(f"{d.name}: no gameplay pacing")
            continue
        print(f"{d.name}: {p['frames']} frames, p95 {p['p95_ms']:.1f} ms, over 34.5 ms {100 * p['over']:.0f} %, "
              f"per-second p5 {p['sec_p5']} fps over {p['seconds']} s")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

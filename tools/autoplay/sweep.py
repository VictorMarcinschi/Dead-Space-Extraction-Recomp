"""A sweep: one bot run at every checkpoint of the chosen levels (levels.json, levels.py), one after
the other, each --minutes long with god mode (except NO_GOD's checkpoints). Waits while another game is running, and while the
file gamedata/autoplay/sweeps/HOLD exists (a session building rfom.exe creates it, waits for the
current run to end, builds, deletes it: every run starts build/rfom.exe anew, so the next one
uses the new build). Progress in gamedata/autoplay/sweeps/<name>.jsonl (checkpoints already in it
are skipped: a sweep restarted with the same --name resumes); run tags sw_<level>_<index>. A run that
hit the igPm SPU stop (the bot's igpm_stop.json) is retried once as <tag>_r1, then the sweep moves on.

  python tools\\autoplay\\sweep.py --minutes 5 [--levels haven_town_center,stlouis_rescue] [--name s1] [--ls-dump]
  python tools\\autoplay\\sweep.py --survey --minutes 8 --levels stlouis_rescue --checkpoints COALTOWER --prefix sv --name s1_survey
  python tools\\autoplay\\sweep.py --minutes 5 --levels mine_town_approach --policy nitrogen:<model.pt> --prefix cv --name coverage_mine_town_approach
"""
import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

from game import ROOT, Game

HERE = Path(__file__).resolve().parent
# Checkpoints that run without --god: the train's forest fire (the game's checkpoint 7, reached from TRENCH too). Under
# the damage hold the fire kills the hero by a scripted fallback, whose restart sometimes runs a script before its
# component data exists (2 crashes in 11 restarts; 0 in 7 without the holds; INVESTIGATIONS item 10, 2026-11-01).
NO_GOD = {("mine_traversal_train", "TRENCH"), ("mine_traversal_train", "FOREST")}


import game_profile

# Heavenly Sword shares the machine with the Resistance 3 project's runner, which only honours its own HOLD:
# each run takes that file (content "heavenly-sword"), waits 15 s for a launch already past its check, waits
# for any other game to exit, and gives the file back when the run ends (tools/hs_run.py does the same).
R3_HOLD = Path(r"D:\projects\Resistance 3\gamedata\autoplay\sweeps\HOLD")
HOLD_NAME = "heavenly-sword"


def take_shared_hold() -> None:
    while True:
        if not R3_HOLD.exists():
            R3_HOLD.write_text(HOLD_NAME, encoding="ascii")
            time.sleep(15)
            break
        if R3_HOLD.read_text(encoding="ascii", errors="replace").strip() == HOLD_NAME:
            break
        time.sleep(15)
    while Game.running_elsewhere():
        time.sleep(15)


def release_shared_hold() -> None:
    if R3_HOLD.exists() and R3_HOLD.read_text(encoding="ascii", errors="replace").strip() == HOLD_NAME:
        R3_HOLD.unlink()


def run(a, level: str, checkpoint: str, tag: str, log: Path) -> bool:
    """One bot run, logged; True when it hit the igPm SPU stop."""
    if game_profile.HS:
        take_shared_hold()
    while (log.parent / "HOLD").exists() or Game.running_elsewhere():
        time.sleep(15)
    t0 = time.time()
    with open(log.parent / f"{tag}.out", "wb") as out:  # (the bot's own output: a traceback if it fails)
        r = subprocess.run([sys.executable, str(HERE / "autoplay.py"), "--minutes", str(a.minutes)]
                           + ([] if (level, checkpoint) in NO_GOD else ["--god"]) + ["--captures", "2",
                            "--level", level, "--checkpoint", checkpoint, "--tag", tag]
                           + (["--survey"] if a.survey else []) + (["--ls-dump"] if a.ls_dump else [])
                           + (["--policy", a.policy] if a.policy else []),
                           cwd=ROOT, stdout=out, stderr=subprocess.STDOUT, creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS)
    if game_profile.HS:
        release_shared_hold()
        time.sleep(60)  # (R3's runner checks every 15 s and re-checks 10 s after writing its HOLD: give it a window)
    igpm = (ROOT / "gamedata" / "autoplay" / tag / "igpm_stop.json").exists()
    with open(log, "a", encoding="utf-8") as f:
        f.write(json.dumps({"level": level, "checkpoint": checkpoint, "tag": tag, "exit": r.returncode,
                            "seconds": round(time.time() - t0), "igpm_stop": igpm}) + "\n")
    print(f"{tag} {checkpoint}: exit {r.returncode}, {time.time() - t0:.0f} s" + (", igpm_stop" if igpm else ""), flush=True)
    return igpm


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--minutes", type=float, default=5)
    p.add_argument("--levels", default="", help="comma-separated level names (default: all)")
    p.add_argument("--name", default=time.strftime("sweep_%Y%m%d_%H%M"))
    p.add_argument("--survey", action="store_true", help="SPU survey in every run (gamedata/spu_survey_<run>)")
    p.add_argument("--ls-dump", action="store_true", help="RFOM_SPU_LS_DUMP in every run (<run>/lsdump)")
    p.add_argument("--checkpoints", default="", help="comma-separated checkpoint names (default: all of each level)")
    p.add_argument("--policy", default="", help="autoplay.py --policy for every run (coverage runs: \"nitrogen:<model>\", prefix cv)")
    p.add_argument("--prefix", default="sw", help="run tags <prefix>_<level>_<index> (survey runs: another prefix, so they keep their own run folders)")
    a = p.parse_args()
    lj = ROOT / "gamedata" / "autoplay" / "levels.json"
    if lj.exists():
        levels = json.loads(lj.read_text(encoding="utf-8"))
    elif game_profile.HS:  # (Heavenly Sword: the level list, checkpoint 0 each until more are known)
        levels = [{"level": l, "checkpoints": [{"name": "0"}]} for l in game_profile.HS_LEVELS]
    else:
        raise SystemExit("no levels.json (run tools\\autoplay\\levels.py)")
    if a.levels:
        want = a.levels.split(",")
        levels = [l for l in levels if l["level"] in want]
    log = ROOT / "gamedata" / "autoplay" / "sweeps" / f"{a.name}.jsonl"
    log.parent.mkdir(parents=True, exist_ok=True)
    rows = [json.loads(line) for line in open(log, encoding="utf-8") if line.strip()] if log.exists() else []
    done = {r["tag"].removesuffix("_r1") for r in rows if r.get("exit") == 0 and not r.get("igpm_stop")}
    stops = {}  # (igPm stops per checkpoint: at most one retry)
    for r in rows:
        if r.get("igpm_stop"):
            stops[r["tag"].removesuffix("_r1")] = stops.get(r["tag"].removesuffix("_r1"), 0) + 1
    for l in levels:
        for i, c in enumerate(l["checkpoints"]):
            if a.checkpoints and c["name"] not in [x.strip() for x in a.checkpoints.split(",")]:
                continue
            tag = f"{a.prefix}_{l['level'].replace('/', '_')}_{i:02d}"  # (Heavenly Sword's names: "ch1/fort")
            while tag not in done and stops.get(tag, 0) < 2:
                if not run(a, l["level"], c["name"], tag + ("_r1" if stops.get(tag) else ""), log):
                    break
                stops[tag] = stops.get(tag, 0) + 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

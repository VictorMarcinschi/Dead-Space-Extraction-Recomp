"""Automatic NitroGen fine-tunes from the owner's play (owner, 2026-11-01): while the owner has control of a bot run
(take control), autoplay.py saves a live-view snapshot every 2 s with the pad state into gamedata/recordings/ctl_<run>
(the run's raw pad record goes along as pad.txt). At the end of each run it calls maybe_start(): once 1000 snapshots
or more have come in since the last training, a fine-tune starts as a process of its own (finetune_nitrogen.py
--active over every recording, record.py sessions included). It takes the sweep's HOLD ("autoplay"; another
session's HOLD is waited out) and waits until no game runs, so no sweep run shares the GPU; afterwards
gamedata/models/nitrogen_latest.txt names the new model, which `--policy nitrogen:latest` drives with.

  python tools\\autoplay\\autotrain.py --status
  python tools\\autoplay\\autotrain.py --train         (a fine-tune now, whatever the count)

State: gamedata/models/autotrain.json; log: gamedata/models/autotrain_<date>.log. Game-derived, never committed.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

from game import ROOT, Game

REC = ROOT / "gamedata" / "recordings"
MODELS = ROOT / "gamedata" / "models"
STATE = MODELS / "autotrain.json"
LOCK = MODELS / "autotrain.lock"
LATEST = MODELS / "nitrogen_latest.txt"
HOLD = ROOT / "gamedata" / "autoplay" / "sweeps" / "HOLD"
THRESHOLD = 1000


def snapshots() -> int:
    """Owner-control snapshots so far (every ctl_* recording's index lines)."""
    n = 0
    for idx in REC.glob("ctl_*/index.jsonl"):
        with open(idx, encoding="utf-8") as f:
            n += sum(1 for line in f if line.strip())
    return n


def state() -> dict:
    try:
        return json.loads(STATE.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {"snapshots_at_last_training": 0, "models": []}


def running() -> bool:
    """A fine-tune started by this module still runs (its lock names the process)."""
    try:
        pid = int(LOCK.read_text(encoding="ascii").strip())
    except (OSError, ValueError):
        return False
    r = subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/NH"], capture_output=True, text=True)
    return str(pid) in r.stdout


def maybe_start(log=print) -> bool:
    """At the end of a bot run: a fine-tune in its own process when THRESHOLD new snapshots have come in."""
    total, st = snapshots(), state()
    new = total - st.get("snapshots_at_last_training", 0)
    if new < THRESHOLD or running():
        return False
    MODELS.mkdir(parents=True, exist_ok=True)
    # (the HOLD is taken here, before the bot exits: taken in the training process, it came after the sweep's check for
    # the next run, and sw_penn_prison_arena_17 played beside the fine-tune, 2026-11-01)
    own = not HOLD.exists()
    if own:
        HOLD.write_text("autoplay", encoding="ascii")
    out = open(MODELS / time.strftime("autotrain_%Y%m%d_%H%M.log"), "ab")
    flags = subprocess.BELOW_NORMAL_PRIORITY_CLASS | subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.DETACHED_PROCESS
    p = subprocess.Popen([sys.executable, str(Path(__file__).resolve()), "--train"] + (["--own-hold"] if own else []), cwd=ROOT,
                         stdout=out, stderr=subprocess.STDOUT, creationflags=flags)
    log(f"fine-tune started (process {p.pid}): {new} owner snapshots since the last one")
    return True


def train(own_hold: bool = False, now: bool = False) -> int:
    LOCK.write_text(str(os.getpid()), encoding="ascii")
    took_hold = False
    try:
        while not now:  # (another session's HOLD: a build, a gate or the owner playing; wait it out)
            if own_hold and HOLD.exists() and HOLD.read_text(encoding="ascii", errors="replace").strip() == "autoplay":
                took_hold = True  # (maybe_start took it for this training)
                break
            if not HOLD.exists():
                HOLD.write_text("autoplay", encoding="ascii")
                took_hold = True
                break
            if HOLD.read_text(encoding="ascii", errors="replace").strip() == "autoplay":
                break  # (the sweep is already held by this session's own work: train inside it)
            time.sleep(30)
        print(time.strftime("%H:%M:%S"), "HOLD", "ignored (--now)" if now else "taken" if took_hold else "already the bot's", flush=True)
        while Game.running_elsewhere():  # (the sweep run playing now ends first)
            time.sleep(10)
        total = snapshots()
        print(time.strftime("%H:%M:%S"), f"fine-tune on {total} owner snapshots plus the recorded sessions", flush=True)
        r = subprocess.run([sys.executable, "-u", str(Path(__file__).with_name("finetune_nitrogen.py")), "--epochs", "2", "--active"],
                           cwd=ROOT, capture_output=True, text=True, creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS)
        out = r.stdout + r.stderr
        print(out[-4000:], flush=True)
        m = re.search(r"saved (.+\.pt) \(epoch", out)
        if r.returncode != 0 or not m:
            print("fine-tune failed: the previous model stays", flush=True)
            return 1
        model = m.group(1).strip()
        LATEST.write_text(model, encoding="utf-8")
        st = state()
        st["snapshots_at_last_training"] = total
        st.setdefault("models", []).append({"model": model, "snapshots": total, "at": time.strftime("%Y-%m-%d %H:%M")})
        STATE.write_text(json.dumps(st, indent=1), encoding="utf-8")
        print(time.strftime("%H:%M:%S"), f"new bot model: {model}", flush=True)
        return 0
    finally:
        if took_hold and HOLD.exists() and HOLD.read_text(encoding="ascii", errors="replace").strip() == "autoplay":
            HOLD.unlink()
        LOCK.unlink(missing_ok=True)


def latest() -> Path | None:
    """The bot model to drive with: the last automatic fine-tune, else the newest active-frames one."""
    try:
        p = Path(LATEST.read_text(encoding="utf-8").strip())
        if p.exists():
            return p
    except OSError:
        pass
    found = sorted(MODELS.glob("nitrogen_ft_active_*.pt"), key=lambda q: q.stat().st_mtime)
    return found[-1] if found else None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--train", action="store_true")
    ap.add_argument("--status", action="store_true")
    ap.add_argument("--own-hold", action="store_true", help="(from maybe_start: the HOLD \"autoplay\" was taken for this training)")
    ap.add_argument("--now", action="store_true", help="train without waiting for another session's HOLD (owner: fine-tuning may run "
                    "beside a build or cleanup; still waits until no game runs)")
    a = ap.parse_args()
    if a.train:
        return train(a.own_hold, a.now)
    st = state()
    print(json.dumps({"snapshots": snapshots(), "since_last": snapshots() - st.get("snapshots_at_last_training", 0),
                      "threshold": THRESHOLD, "running": running(), "latest": str(latest()), "models": st.get("models", [])}, indent=1))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

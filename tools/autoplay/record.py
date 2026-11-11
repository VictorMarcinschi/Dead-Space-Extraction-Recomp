"""Records the owner's play for training a small policy network (behaviour cloning): the game in a
window with sound, the owner playing as usual; every live-view frame (320 x 180, 8 a second, as the
runtime's RFOM_FEED writes it) is kept as a JPEG together with the pad state the game sees at that
moment (RFOM_PAD_RECORD: port 0 after the keyboard / controller layout, i.e. the bot's own action
space). Game data derived from the disc: everything stays in gamedata\\recordings (git-ignored).

  python tools\\autoplay\\record.py [--level haven_traversal_boat --checkpoint MOTEL] [--user userdata] [--minutes 60]

Output gamedata\\recordings\\<session>\\: frames\\000001.jpg ..., index.jsonl (one line a frame: n, wall time,
pad state decoded, "hud": the gameplay-HUD score of hud.py, >= 0.4 = gameplay; cinematics, movies,
menus and loading screens score ~0, so training skips them), pad.txt (the runtime's raw pad record),
game logs, summary.json. Stops when the game is closed (or after --minutes). Another rfom.exe running (a sweep run): not started.
"""
import argparse
import io
import json
import os
import time
from collections import Counter
from pathlib import Path

from PIL import Image

import hud
from padrec import decode
from autoplay import checkpoint_index
from game import ROOT, Game

OUT = ROOT / "gamedata" / "recordings"


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--level", default="", help="start at this level (folder name, levels.json)")
    p.add_argument("--checkpoint", default="", help="and this checkpoint")
    p.add_argument("--user", default=str(ROOT / "userdata"), help="user folder (default: the owner's own)")
    p.add_argument("--minutes", type=float, default=90)
    p.add_argument("--fps", type=int, default=8)
    p.add_argument("--width", type=int, default=320)
    p.add_argument("--tag", default=time.strftime("rec_%Y%m%d_%H%M"))
    p.add_argument("--headless", action="store_true", help="for testing the recorder (no window, muted)")
    p.add_argument("--ignore-hold", action="store_true", help="start even while sweeps/HOLD exists (the holder starts it)")
    a = p.parse_args()
    d = OUT / a.tag
    (d / "frames").mkdir(parents=True, exist_ok=True)
    feed, pad = d / "feed.bmp", d / "pad.txt"
    env = {"RFOM_FEED": str(feed), "RFOM_FEED_FPS": str(a.fps), "RFOM_FEED_WIDTH": str(a.width), "RFOM_PAD_RECORD": str(pad)}
    if a.level:
        env["RFOM_START_LEVEL"] = a.level
        if a.checkpoint:
            env["RFOM_START_CHECKPOINT"] = str(checkpoint_index(a.level, a.checkpoint))
    hold = ROOT / "gamedata" / "autoplay" / "sweeps" / "HOLD"
    if a.ignore_hold:  # (the session holding the sweep starts the recording itself)
        hold = Path("nonexistent")
    if hold.exists() or Game.running_elsewhere():  # (a build or test window holds the exe, or a sweep run plays)
        print("waiting: a build / test window holds the game (sweeps/HOLD) or another rfom.exe runs", flush=True)
        while hold.exists() or Game.running_elsewhere():
            time.sleep(5)
    game = Game(d, Path(a.user), visible=not a.headless, mute=a.headless, env=env)
    game.start()
    print(f"recording into {d} (close the game to stop)", flush=True)
    end = time.time() + a.minutes * 60
    n, last_mt, pad_pos, partial, state = 0, 0, 0, b"", None
    buttons, frames_with_input, hud_frames = Counter(), 0, 0
    with open(d / "index.jsonl", "w", encoding="utf-8") as idx:
        # (the game relaunches itself once at boot (exitspawn): follow any rfom.exe, not only the first process)
        while time.time() < end and (game.alive() or Game.running_elsewhere()):
            try:  # the newest pad state (the file is flushed a line at a time)
                with open(pad, "rb") as f:
                    f.seek(pad_pos)
                    chunk = f.read()
                pad_pos += len(chunk)
                lines = (partial + chunk).split(b"\n")
                partial = lines.pop()
                for ln in lines:
                    s = decode(ln.decode("ascii", "replace"))
                    if s:
                        state = s
            except OSError:
                pass
            try:
                mt = feed.stat().st_mtime_ns
            except OSError:
                mt = last_mt
            if mt != last_mt:
                last_mt = mt
                try:
                    with Image.open(io.BytesIO(feed.read_bytes())) as im:  # (read at once: an open file blocks the game's rename)
                        img = im.convert("RGB")
                except (OSError, ValueError):  # (being rewritten: the next poll gets it)
                    last_mt = 0
                    time.sleep(0.01)
                    continue
                n += 1
                img.save(d / "frames" / f"{n:06d}.jpg", quality=90)
                h = round(hud.score(img), 3)  # (the gameplay HUD's compass: cinematics, movies, menus, loading have none)
                hud_frames += h >= hud.THRESHOLD
                idx.write(json.dumps({"n": n, "t": round(time.time(), 3), "hud": h, "pad": state}) + "\n")
                if state and (state["buttons"] or abs(state["lx"] - 128) > 20 or abs(state["ly"] - 128) > 20
                              or abs(state["rx"] - 128) > 20 or abs(state["ry"] - 128) > 20):
                    frames_with_input += 1
                    buttons.update(state["buttons"])
                if n % 400 == 0:
                    idx.flush()
                    print(f"{n} frames ({n / a.fps / 60:.1f} min)", flush=True)
            time.sleep(0.01)
    if time.time() >= end:
        game.stop()
    summary = {"tag": a.tag, "frames": n, "minutes": round(n / a.fps / 60, 1), "frames_with_input": frames_with_input,
               "frames_with_hud": int(hud_frames),
               "buttons": dict(buttons.most_common()), "level": a.level, "checkpoint": a.checkpoint, "user": a.user}
    (d / "summary.json").write_text(json.dumps(summary, indent=1), encoding="utf-8")
    feed.unlink(missing_ok=True)
    print(json.dumps(summary), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

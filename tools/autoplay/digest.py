"""A short digest of one autoplay run (for forwarding after each sweep checkpoint): level, frame
rate, runtime alarms, new SPU code, and the reports it filed with their files.

  python tools\\autoplay\\digest.py <run tag>
"""
import json
import sys
import time
from collections import Counter
from pathlib import Path

from loadhitch import LoadTracker

ROOT = Path(__file__).resolve().parents[2]
RUNS = ROOT / "gamedata" / "autoplay"


TARGET_FPS = 29  # (owner, 2026-10-31: p95 >= 29 fps per second, 95 % of 1-s gameplay windows deliver >= 29 frames)
TARGET_MS = 34.5  # (the per-frame line: frames longer than a 29 fps frame, jitter and long frames apart)


FADE_MS = 3000  # (after a loading screen's last frame: the checkpoint's fade-in, ~1-2 s on MTM05 / MTM09)
# Gameplay frames draw at least this many (main session, 2026-11-01: 300 left out ab_m8_new's narrow corridor at ~295
# draws for 7 min; loading screens and menus draw < 75, the dimmest gameplay 200-300 on ab_m8_new / rr_14).
GAMEPLAY_DRAWS = 200


def pacing(d: Path, caps: list, load_flips: set, stats_cues: list) -> dict | None:
    """Per-frame pacing of the gameplay frames: from <run>/pacing.csv (RFOM_PACING_LOG: flip, ms, ..., shot,
    ..., draws) leaving out non-gameplay frames (< GAMEPLAY_DRAWS draws), the frames RSX captures recorded (and the next
    two), load / restart hitches and the bot's own screenshot flips; else from the stats events' p95_ms /
    frames / over_34_5 (runtime with those fields), leaving out capture and load windows. None without either."""
    f = d / "pacing.csv"
    if f.exists():
        ms, skipped = [], 0
        clock, sec, sec_n, sec_ok, per_sec = 0.0, 0, 0, True, []  # (1-s windows of the run's clock: flips counted)
        fade_until, low_n = -1.0, 0  # (fade-in end on the run clock; frames in a row under the gameplay line)
        for line in open(f, encoding="utf-8", errors="replace"):
            v = line.strip().split(",")
            if len(v) < 8 or not v[0].isdigit():
                continue
            flip, t, shot, draws = int(v[0]), float(v[1]), v[5] == "1", int(v[7])
            clock += t
            if int(clock // 1000) != sec:  # (a second closed: keep it when every flip in it was clean gameplay)
                if sec_ok and sec_n:
                    per_sec.append(sec_n)
                sec, sec_n, sec_ok = int(clock // 1000), 0, True
            sec_n += 1
            if draws < GAMEPLAY_DRAWS:
                sec_ok = False
                low_n += 1
                if low_n >= 30:  # (a loading screen, a second or more: not a dim moment in play, rr_mine_town_approach_17)
                    fade_until = clock + FADE_MS
                continue
            low_n = 0
            if clock <= fade_until:  # (the first full frames after a load are the black fade-in, not gameplay: the
                skipped += 1         # level's first frame uploads its textures, 290-553 k methods; item 6, main session)
                sec_ok = False
                continue
            if shot or flip in load_flips or any(c - 1 <= flip <= c + 2 for c in caps):
                skipped += 1
                sec_ok = False
                continue
            ms.append(t)
        if len(ms) < 30:
            return None
        ms.sort()
        p95 = ms[min(len(ms) - 1, int(0.95 * len(ms)))]
        return {"source": "pacing.csv", "frames": len(ms), "p95_ms": p95, "over": sum(1 for x in ms if x > TARGET_MS) / len(ms),
                "jitter": sum(1 for x in ms if TARGET_MS < x <= 40) / len(ms), "long": sum(1 for x in ms if x > 40) / len(ms),
                "skipped": skipped,
                "sec_p5": sorted(per_sec)[int(0.05 * len(per_sec))] if len(per_sec) >= 20 else None, "seconds": len(per_sec)}
    wins = [c for c in stats_cues if c.get("frames") and c.get("p95_ms") is not None]
    if wins:
        n = sum(c["frames"] for c in wins)
        return {"source": "stats events", "frames": n, "p95_ms": max(c["p95_ms"] for c in wins) if n < 600 else
                sorted(c["p95_ms"] for c in wins)[int(0.95 * len(wins))], "over": sum(c.get("over_34_5", 0) for c in wins) / max(n, 1),
                "skipped": 0}
    return None


def digest(tag: str) -> str:
    d = RUNS / tag
    cues = []
    if (d / "cues.jsonl").exists():
        for line in open(d / "cues.jsonl", encoding="utf-8"):
            try:
                cues.append(json.loads(line))
            except ValueError:
                pass
    starts = [i for i, c in enumerate(cues) if c.get("kind") == "run" and c.get("state") == "starting"]
    if starts:  # (a rerun keeps the tag and appends to cues.jsonl: only the latest run counts)
        cues = cues[starts[-1]:]
    args, build = {}, "?"
    if (d / "run.json").exists():
        info = json.loads((d / "run.json").read_text(encoding="utf-8"))
        args, build = info.get("args", {}), info.get("build", "?")
    # RSX captures stall the game for seconds (one frame: 6.2 s, 480 MB on the boat level): stats windows
    # and hitches around a captured frame are capture time, not the game's (main session, boat_05)
    caps, recording, stalls, cap_stalls = [], False, 0, 0
    loads = LoadTracker()  # (hitches during a level load: left out like capture time, main session)
    if (d / "game.err.log").exists():
        for line in open(d / "game.err.log", encoding="utf-8", errors="replace"):
            loads.feed(line)
            if "rsx capture: recording frame " in line:
                recording = True
                try:
                    caps.append(int(line.split("recording frame ")[1].split()[0]))
                except (IndexError, ValueError):
                    pass
            elif "rsx capture: frame " in line and " done" in line:
                recording = False
            elif "flip watchdog: no flip" in line:  # (inside a recording: the capture's stall, its lsdump stall* files too)
                cap_stalls += recording
                stalls += not recording
    stats, prev, cap_windows, load_windows = [], 0, 0, 0
    for c in cues:
        if c.get("kind") != "stats":
            continue
        flip = c.get("flip", 0)
        if any(prev - 1 <= f <= flip + 1 for f in caps):
            cap_windows += 1
        elif any(prev < f <= flip + 1 for f in loads.flips):  # (a level load or checkpoint restart in the window)
            load_windows += 1
        elif c.get("draws", 0) > GAMEPLAY_DRAWS:
            stats.append(c)
        prev = flip
    fps = sorted(c["fps"] for c in stats)
    p90 = sorted(c["p90_ms"] for c in stats if "p90_ms" in c)

    def in_capture(c: dict) -> bool:
        f = (c.get("event") or {}).get("flip")
        return f is not None and any(cf - 2 <= f <= cf + 3 for cf in caps)
    def in_load(c: dict) -> bool:
        f = (c.get("event") or {}).get("flip")
        return c.get("what") == "hitch" and f is not None and loads.load_hitch(f, c.get("event")) and not in_capture(c)
    alarms = Counter(c.get("what") for c in cues if c.get("kind") == "alarm" and not in_capture(c) and not in_load(c))
    cap_hitches = sum(1 for c in cues if c.get("kind") == "alarm" and in_capture(c))
    load_hitches = sum(1 for c in cues if c.get("kind") == "alarm" and in_load(c))
    spu = max((c.get("total", 0) for c in cues if c.get("kind") == "spu_new"), default=0)
    if (d / "spu_new.json").exists():  # (the full list the bot writes at the end; the cues lag behind)
        spu = len(json.loads((d / "spu_new.json").read_text(encoding="utf-8")))
    steer = sum(1 for c in cues if c.get("kind") == "steer")
    interp = json.loads((d / "spu_interp.json").read_text(encoding="utf-8")) if (d / "spu_interp.json").exists() else {}
    worst = max(interp.items(), key=lambda kv: kv[1].get("interp_pct", 0), default=None)
    reached = any(c.get("kind") == "log" and c.get("msg") == "in the level" for c in cues)
    level_start = next((c.get("msg") for c in cues if c.get("kind") == "log" and "start level" in str(c.get("msg", ""))), "")
    reports = [json.loads(l) for l in open(RUNS / "reports" / "index.jsonl", encoding="utf-8")] if (RUNS / "reports" / "index.jsonl").exists() else []
    started = info.get("started", 0) if (d / "run.json").exists() else 0

    def filed_at(r: dict) -> float:  # (the file name starts with the filing time; a rerun keeps the tag)
        try:
            return time.mktime(time.strptime(r["file"][:15], "%Y%m%d-%H%M%S"))
        except (KeyError, ValueError):
            return 0.0
    mine = [r for r in reports if r.get("run") == tag and filed_at(r) >= started - 1]
    lines = [f"Autoplay sweep checkpoint {args.get('level', '?')} / {args.get('checkpoint', '?')} (run {tag}, rfom.exe built {build}):"]
    if not reached:
        lines.append("- did NOT reach gameplay (see the run's bot.log / game.err.log)")
    pc = pacing(d, caps, loads.flips, stats)
    controlled = [c for c in cues if c.get("kind") == "control" and c.get("taken")]
    if controlled:  # (the owner took control: the game's window was shown and the owner played)
        lines.append(f"- OWNER TOOK CONTROL {len(controlled)} time(s): those stretches are the owner's play in a visible window, not the bot's run")
    coverage = str(args.get("policy", "")).startswith("nitrogen")  # (NitroGen drives: ng_test4 per-second p95 19, median 27)
    if coverage:
        lines.append("- COVERAGE RUN (NitroGen drives; its GPU load lowers the frame rate): frame rates are not performance numbers")
    if pc and pc.get("sec_p5") is not None and coverage:
        lines.append(f"- per-second fps p95 {pc['sec_p5']} over {pc['seconds']} s (not judged: coverage run)")
    elif pc and pc.get("sec_p5") is not None:  # (the owner's target, per second: 95 % of 1-s gameplay windows >= 29 frames)
        ok = pc["sec_p5"] >= TARGET_FPS
        lines.append(f"- {'meets the target' if ok else 'BELOW TARGET'}: per-second fps p95 {pc['sec_p5']} "
                     f"(95 % of {pc['seconds']} clean gameplay seconds deliver at least {pc['sec_p5']} frames; target {TARGET_FPS})")
    if pc:
        lines.append(f"- per frame: p95 {pc['p95_ms']:.1f} ms; {100 * pc['over']:.1f} % of frames over {TARGET_MS} ms"
                     + (f" ({100 * pc['jitter']:.1f} % jitter at 34.5-40 ms, {100 * pc['long']:.1f} % long over 40 ms)" if "jitter" in pc else "")
                     + f" ({pc['frames']} frames from {pc['source']}"
                     + (f", {pc['skipped']} capture / load / screenshot frames left out" if pc["skipped"] else "") + ")")
    elif stats:  # (runs before RFOM_PACING_LOG: only 5-s windows, which average dips away: indicative, no verdict)
        low = [c for c in stats if c.get("fps", 30) < TARGET_FPS]
        lines.append(f"- per-second fps: no per-frame data (run before RFOM_PACING_LOG); {len(low)} of {len(stats)} 5-s gameplay "
                     f"windows average under {TARGET_FPS} fps" + (" (likely below target)" if len(low) > 0.05 * len(stats) else ""))
    if fps:
        lines.append(f"- gameplay fps median {fps[len(fps) // 2]:.1f}, min {fps[0]:.1f} over {len(fps)} intervals"
                     + (f"; frame-time p90 median {p90[len(p90) // 2]:.1f} ms (worst window {p90[-1]:.1f})" if p90 else "")
                     + (" (SPU survey on: frame rate and hitches survey-affected)" if args.get("survey") else ""))
    if caps:
        lines.append(f"- RSX captures: {len(caps)} frames; left out as capture time: {cap_windows} stats windows, {cap_hitches} alarms, "
                     f"{cap_stalls} flip-watchdog stalls")
    if load_hitches:
        lines.append(f"- level loads and checkpoint restarts: {load_hitches} hitch alarm(s), {load_windows} stats windows left out (loadhitch.py)")
    if stalls:
        lines.append(f"- flip watchdog: {stalls} stall(s) outside captures (game.err.log 'no flip for'; LS dumps in lsdump/stall*)")
    lines.append(f"- runtime alarms: {dict(alarms) or 'none'}; SPU addresses without compiled code: {spu}; bot steered {steer} times")
    if worst:
        pct = worst[1].get("interp_pct", 0)
        lines.append(f"- SPU interpreted share: highest {pct:.2f} % ({worst[0]}, ~10 s window)"
                     + (" -> NEEDS AN SPU SURVEY at this checkpoint" if pct >= 2.0 and not args.get("survey") else ""))
    def pct(xs, q):
        return sorted(xs)[min(len(xs) - 1, int(q * len(xs)))] if xs else 0.0
    quick = [c for c in cues if c.get("kind") == "quick"]
    sup = [c for c in cues if c.get("kind") == "look" and str(c.get("why", "")).startswith("supervise")]
    if quick:
        qs = [c.get("_seconds") or 0.0 for c in quick]
        span = quick[-1]["t"] - quick[0]["t"]
        ss = [c.get("_seconds") or 0.0 for c in sup]
        size = next((c.get("_size") for c in sup if c.get("_size")), None)
        fails = sum(1 for c in cues if c.get("kind") == "look_failed")
        lines.append(f"- vision model: quick looks {len(quick)} in {span:.0f} s (one per {span / max(len(quick) - 1, 1):.2f} s), "
                     f"latency median {pct(qs, .5):.2f} / p90 {pct(qs, .9):.2f} / max {max(qs):.2f} s; supervision {len(sup)} looks"
                     + (f" at {size[0]}x{size[1]}" if size else "") + f", latency median {pct(ss, .5):.2f} / p90 {pct(ss, .9):.2f} / "
                     f"max {max(ss, default=0):.2f} s; failed looks {fails}")
        sup_failed = sum(1 for c in cues if c.get("kind") == "look_failed" and c.get("why") == "supervise")
        cut = sum(1 for c in sup if c.get("_truncated"))
        if sup_failed > len(sup) or cut > len(sup) // 4:  # (sw_stlouisambush_01_00 ran blind: 37 looks HTTP 400; _07: every reply cut)
            lines.append(f"- SUPERVISION IMPAIRED: {sup_failed} of {sup_failed + len(sup)} supervision looks failed, "
                         f"{cut} of {len(sup)} replies cut off (fault verdicts {'missing' if sup_failed > len(sup) else 'kept'})")
    if (d / "shaders_new.json").exists():
        sh = json.loads((d / "shaders_new.json").read_text(encoding="utf-8"))
        n = sum(sh["new_this_run"].values())
        lines.append(f"- shaders met first: {n} ({', '.join(f'{v} {k}' for k, v in sh['new_this_run'].items() if v) or 'none'}), "
                     f"{sh['new_this_run_not_in_owner']} not in the owner's precompile inventory; compiled during play: "
                     f"{sh['compiled_in_play']} pipeline states. Bot inventory not yet in the owner's: "
                     f"{', '.join(f'{v} {k}' for k, v in sh['bot_not_in_owner'].items())} "
                     f"(`python tools/autoplay/inventory.py merge {sh['bot_inventory']} {sh['owner_inventory']}` while no game uses userdata)")
    if mine:
        lines.append(f"- {len(mine)} report(s) in gamedata\\autoplay\\reports:")
        lines += [f"  - [{r['kind']}] {r['title']} -> {r['file']}" + (f" ({r['status']})" if str(r.get("status", "new")) != "new" else "")
                  for r in mine]
    else:
        lines.append("- no reports")
    for c in cues:
        if c.get("kind") == "capture_cryo":  # (the Cryogun's frozen enemies render in rainbow ramps: keep that capture)
            lines.append(f"- CRYOGUN CAPTURE requested at shot {c.get('shot')}: keep its pair in gamedata\\captures\\auto\\{tag}")
        elif c.get("kind") == "capture_cryo6":
            lines.append(f"- CRYOGUN 6-FRAME CAPTURE + screenshot (capture=6:shot) at shot {c.get('shot')} ({c.get('found')}): "
                         f"gamedata\\captures\\auto\\{tag}")
        elif c.get("kind") == "profile":
            lines.append(f"- PROFILER WINDOW (30 s) triggered at flip {c.get('flip')}, {c.get('fps')} fps: report in game.err.log ([prof])")
    dups = [c for c in cues if c.get("kind") == "colour_dup"]  # (a real fault must not hide behind an earlier false positive)
    if dups:
        lines.append(f"- measured colour faults counted, not filed (the level already has a report of that kind): {len(dups)}")
        lines += [f"  - {c.get('found')} -> {d / 'shots' / c.get('shot', '')}"
                  + (f" (full size: {c['full_shot']})" if c.get("full_shot") else "") for c in dups]
    if level_start:
        lines.append(f"- {level_start}")
    return "\n".join(lines)


if __name__ == "__main__":
    print(digest(sys.argv[1]))

"""Automated test runs of the recompiled game: a bot plays from the save's Continue point, the
runtime reports events (RFOM_EVENTS), a local vision model judges screenshots, and findings go
to the bug-report queue gamedata\\autoplay\\reports for Claude to look into.

  python tools\\autoplay\\autoplay.py --minutes 20              headless, muted (unattended)
  python tools\\autoplay\\autoplay.py --minutes 15 --visible    in a window, to watch (add --sound)
  options: --fps 60, --scale 3 (4K), --no-llm, --survey (SPU survey; slows the game over time),
           --fresh-saves (copy the owner's saves again), --captures N (RSX captures on events), --tag

Run output: gamedata\\autoplay\\<run>\\ (bot.log, events.jsonl, game logs, shots, summary.md);
captures: gamedata\\captures\\auto\\<run>\\; the user folder userdata_autoplay\\ (a copy of the
owner's saves). Only the game and model server started here are ever stopped.
"""
import argparse
import io
import json
import math
import queue
import re
import shutil
import threading
import time
from collections import Counter, deque
from pathlib import Path

import numpy as np
from PIL import Image, ImageStat

import autotrain
import colourcheck
import hud
import inventory
from explorer import ACTIONS, Explorer, darkened_cells, similarity, structure, thumb
import game
import game_profile
from game import ROOT, Game, prepare_user
from observer import SLOT_TOKENS, Observer
from padrec import Follower
from reports import Reports

COLOUR_WORDS = re.compile(r"colou?r|magenta|pink|purple|green|yellow|rainbow|noise", re.I)  # (quick-look colour flags)
DARK_SHAPE_WORDS = re.compile(r"\b(black|dark)\b.{0,40}\b(shape|polygon|silhouette|area|patch|object|leaf|leaves|triangle)|silhouette", re.I)
OTHER_FAULT_WORDS = re.compile(r"stretch|spike|streak|float|missing|untextured|black|flash|garbl|silhouette", re.I)
KERNEL_PCS = {"00000", "00290", "002A0", "002B0"}  # SPURS kernel traps: interpreted by design
SPU_INTERP_ALARM = 2.0  # % of an SPU's instructions in a ~10 s window run by the interpreter (compiled: <= 0.3 %)
SPU_MIN_MINSTR = 100  # (windows with fewer M instructions: an idle SPU, a share of noise)

CRYO_TEMPLATE = ROOT / "gamedata" / "autoplay" / "cryo_icon_template.npy"
REC = ROOT / "gamedata" / "recordings"  # (record.py sessions and the snapshots of the owner's play: control_snapshots)
# The runtime's RFOM_HERO_FIELDS for the game-state feed ("name=base+off:Nt,..."; base hero / obj / moby / abs, t f or x):
# the fields identified so far in the hero object and its moby. pos: the moby matrix's translation (x, y up, z), its
# rotation at +0x340; facing: the hero object's orientation (rebuilt there by FUN_0017BCE8), its first row the
# horizontal axis the hero walks along (sv_penn_prison_arena_10's dumps 11-22, 2026-11-01)
HERO_FIELDS = "pos=moby+370:3f,facing=obj+370:12f"
GOAL_STALL_S, GOAL_PAUSE_S = 60, 45  # (no new best distance to the objective for 60 s of steering: 45 s of exploring)
HERO_STATE_MAX_AGE = 1.5  # (s: an older status file, or a changed hero object, is no state)
CONTROL_FPS = 10  # (training snapshots of the owner's play a second, owner 2026-11-01)
VIDEO_FPS = 30  # (the cockpit's "video" switch without a rate: the live view as video while someone watches, owner 2026-11-04)


def checkpoint_index(level: str, checkpoint: str) -> int:
    """The checkpoint's index in its level's define_checkpoint order (levels.json, levels.py)."""
    checkpoint = checkpoint.strip()  # (a CR from a Windows command substitution in a shell chain: 21q-23q)
    if not checkpoint:
        return 0
    p = ROOT / "gamedata" / "autoplay" / "levels.json"
    for l in json.loads(p.read_text(encoding="utf-8")) if p.exists() else []:
        if l["level"] == level:
            names = [c["name"] for c in l["checkpoints"]]
            if checkpoint in names:
                return names.index(checkpoint)
    raise SystemExit(f"unknown checkpoint {checkpoint} of {level} (run tools\\autoplay\\levels.py)")


class Run:
    def __init__(self, a):
        self.a = a
        self.tag = a.tag or time.strftime("ap_%Y%m%d_%H%M")
        self.dir = ROOT / "gamedata" / "autoplay" / self.tag
        self.dir.mkdir(parents=True, exist_ok=True)
        self.shots = self.dir / "shots"
        self.shots.mkdir(parents=True, exist_ok=True)
        self.reached = False  # (gameplay reached: dark captures and fault votes only from then on)
        self.capture_dir = ROOT / "gamedata" / "captures" / "auto" / self.tag
        self.log_f = open(self.dir / "bot.log", "a", encoding="utf-8")
        self.cue_f = open(self.dir / "cues.jsonl", "a", encoding="utf-8")  # the cockpit's timeline
        self.cue_lock = threading.Lock()
        self.quick_q: queue.Queue = queue.Queue()
        self.quick_hist: deque = deque(maxlen=3)
        self.quick_n = 0  # (quick looks so far: names the saved frames)
        self.quick_flag_t = 0.0
        self.quick_t = 0.0
        self.dark_cap_t = 0.0
        self.bright_cap_t = 0.0  # (the last near-white frame capture)
        self.bright_streak = 0
        self.flat_dark_pending = None  # (the first look's shot while waiting for the confirming look)
        self.dark_shape_pending = None
        self.drop_cells = 0  # (lighting drop: scene cells darkened against their recent median)
        self.drop_streak = 0  # (consecutive quick looks with a lighting drop)
        self.lit_thumb = None  # (the last quick look without a brightness drop)
        self.quick_luma: deque = deque(maxlen=10)  # (brightness, thumbnail) of the last quick-look frames
        self.watch_stop = threading.Event()
        self.spu_cued = 0
        self.sup_failed = 0  # (supervision looks failed in a row: the blind alarm)
        self.cryo_done = False  # (one capture a run with the Cryogun equipped: cryo_capture)
        self.glow_done = False  # (one 4-frame capture a run of a glowing enemy in a dark scene: glow_capture)
        self.burn_done = False  # (one 4-frame capture a run of a burning enemy: burn_capture, investigations item 18)
        self.boss_done = False  # (one 4-frame capture a run of a large orange-yellow area in the core room: boss_capture)
        self.control, self.control_t = False, 0.0  # (the owner has control: take_control)
        self.video = 0.0  # (the cockpit's video rate: the live view at that many frames a second; 0 = the run's own)
        self.goal_dist: int | None = None  # (the objective marker's distance at its last sighting, metres)
        self.goal_tries = 0  # (marker steerings since the last progress: two before a drastic turn may override it)
        # (the objective's best distance and when it was reached; no new best for GOAL_STALL_S of steering pauses the
        # objective steering GOAL_PAUSE_S, so exploration / NitroGen can find a way round what blocks the straight line)
        self.goal_best, self.goal_best_t, self.goal_pause_until = None, 0.0, 0.0
        self.hero_obj_seen, self.sup_pos = None, None  # (game-state feed: the hero object, its position at the last supervision)
        self.ctl_dir, self.ctl_n, self.ctl_t = REC / f"ctl_{self.tag}", 0, 0.0  # (snapshots of the owner's play: control_snapshot)
        self.pad_follow = Follower(self.dir / "pad.txt")
        self.cryo6_done = False  # (one 6-frame capture a run with the Cryogun and a colour fault: colour_check)
        self.low_captured = False  # (--capture-below: one capture a run)
        self.profiled = 0  # (--profile-below: profiler windows taken this run, --profile-count at most)
        self.prof_t, self.loading_t = 0.0, 0.0  # (the last profiler window; the last stats window of a loading screen)
        self.prev_stats_flip = 0
        self.slot_tokens = SLOT_TOKENS
        self.spu_cue_t = 0.0
        self.in_gameplay = None
        env = {}
        if a.fps:
            env["RFOM_FPS"] = str(a.fps)
        if a.god and not game_profile.HS:  # (Heavenly Sword: the game's own invulnerability key, game_profile.level_env)
            env["RFOM_GOD"] = env["RFOM_INFINITE_AMMO"] = "1"
        if a.scale:
            env["RFOM_RES_SCALE"] = str(a.scale)
        # (a thread snapshot of every guest thread for a frame that has not flipped for 500 ms, so hitch reports
        # show where the game was; the hitch line / event threshold stays at 150 ms: counts comparable, c802264)
        env["RFOM_HITCH_DUMP"], env["RFOM_HITCH_LOG_MS"] = "500", "150"
        env["RFOM_PACING_LOG"] = str(self.dir / "pacing.csv")  # (per-flip ms for the p95 target, owner 2026-10-31)
        if a.profile_below:  # (one 30 s profiler window when the frame rate drops under it: mta_complex, main session)
            env["RFOM_PROFILE"], env["RFOM_PROFILE_TRIGGER"] = "key:30", str(self.dir / "prof_trigger")
        for kv in a.env:
            k, _, v = kv.partition("=")
            env[k] = v
        env["RFOM_FIFO_DUMP"] = str(self.dir / "fifo_dump.bin")  # (written only when the FIFO is stuck)
        env["RFOM_LEVEL_LOG"] = "1"  # (every level start in game.err.log)
        env["RFOM_PAD_RECORD"] = str(self.dir / "pad.txt")  # (the pad states the game reads: training data while the owner plays)
        # (game-state feed, owner 2026-11-01: the hero object and its moby in live\status.txt; RFOM_HERO_FIELDS names the
        # fields found in them, read by game.state())
        if game_profile.HS:  # (Heavenly Sword: no game-state feed yet; the level through the game's developer keys)
            env.update(game_profile.level_env(a.level, a.checkpoint, a.god))
        else:
            env["RFOM_HERO_STATE"] = "1"
            env.setdefault("RFOM_HERO_FIELDS", HERO_FIELDS)
        if a.level and not game_profile.HS:  # (game_patches.cpp start_level_hook: the first level the game starts becomes this one)
            env["RFOM_START_LEVEL"] = a.level
            env["RFOM_START_CHECKPOINT"] = str(checkpoint_index(a.level, a.checkpoint))
        if a.feed_fps > 0:
            env["RFOM_FEED"] = str(self.dir / "feed.bmp")
            env["RFOM_FEED_FPS"] = str(a.feed_fps)
            env["RFOM_FEED_WIDTH"] = "480"  # (the quick looks get the live frame at 480 x 270: faster than 640, owner)
        if a.survey:
            env["RFOM_SPU_SURVEY"] = str(ROOT / "gamedata" / f"spu_survey_{self.tag}")
        if a.ls_dump:  # (LS + registers of an SPU that faults or stops; the folder must exist)
            (self.dir / "lsdump").mkdir(parents=True, exist_ok=True)
            env["RFOM_SPU_LS_DUMP"] = str(self.dir / "lsdump")
        self.igpm = None  # (the igPm SPU stop seen in game.err.log: igpm_check)
        self.igpm_off = 0
        self.igpm_t = 0.0
        self.game_t0 = time.time()
        self.user = ROOT / "userdata_autoplay"
        self.game = Game(self.dir, self.user, visible=a.visible, mute=not a.sound, capture_dir=self.capture_dir,
                         event_captures=a.captures, env=env, capture_at=a.capture_at)
        self.game.feed_now = a.feed_fps  # (the rate the game starts with)
        self.observer = None if a.no_llm else Observer(self.dir / "llama.log")
        self.reports = Reports(self.tag, level=a.level)
        self.explorer = Explorer()
        self.policy = None
        self.policy_rest = False
        if a.policy.split(":")[0] == "nitrogen":  # (NVIDIA's NitroGen: policy_nitrogen.py, "nitrogen[:<ng.pt>|latest]")
            from policy_nitrogen import CKPT, NitroGenRunner
            model = a.policy.partition(":")[2]
            if model == "latest":  # (the last automatic fine-tune on the owner's play, autotrain.py)
                model = str(autotrain.latest() or CKPT)
            self.policy = NitroGenRunner(Path(model or CKPT))
            self.log(f"NitroGen drives: {Path(model or CKPT).name}")
        elif a.policy:  # (the trained policy: imports torch only when asked for)
            from policy import PolicyRunner
            self.policy = PolicyRunner(Path(a.policy))
        self.recent: list[dict] = []
        self.spu_new: dict[str, dict] = {}
        self.spu_interp: dict[str, dict] = {}  # (per SPU: the highest interpreted share of a ~10 s window)
        self.pso_new = 0
        self.stats: list[dict] = []
        self.states = Counter()
        self.counts = Counter()
        self.last_stats_t = time.time()
        self.shot_n = 0
        self.low_fps_since = None
        self.last_fps_report = 0.0
        self.last_progress = time.time()  # the last meaningful event (help watchdog)
        self.done: list[str] = []         # recent actions
        self.sup_prev, self.sup_t, self.sup_mark = None, 0.0, 0  # the last supervised frame, its time, actions since
        self.menu_hist: list[dict] = []   # recent menu steps: thumb, screen, press, changed
        self.last_plan: list[str] = []
        self.same_scene, self.drastic_n = 0, 0  # supervisions in a row showing the same scene; drastic moves so far
        # cockpit commands (commands.jsonl): manual mode, the operator's instruction, a menu goal
        self.cmd_path, self.cmd_off = self.dir / "commands.jsonl", 0
        self.manual, self.instruction, self.stop_req = False, a.instruct, False  # (--instruct: from the start)
        self.menu_goal, self.goal_until, self.goal_left_game = "", 0.0, False
        self.restart_to = None  # (level, checkpoint): end this run and start another there

    def log(self, msg: str) -> None:
        line = f"{time.strftime('%H:%M:%S')} {msg}"
        print(line, flush=True)
        self.log_f.write(line + "\n")
        self.log_f.flush()
        self.cue("log", msg=msg)

    def cue(self, kind: str, **fields) -> None:
        """One entry of the cockpit's timeline (cues.jsonl): actions, model looks, alarms, reports."""
        fields.update(t=round(time.time(), 3), kind=kind)
        with self.cue_lock:  # (the watcher thread writes too)
            self.cue_f.write(json.dumps(fields) + "\n")
            self.cue_f.flush()

    # --- the watcher: quick looks at the live frames --------------------------------------------
    def watcher(self) -> None:
        """Background thread: about every --quick-every seconds of gameplay the newest live-view frame
        (feed.bmp, 480 x 270, written by the runtime) goes to the model's quick question; the
        verdicts are handled by the main loop (process_quick)."""
        feed, last = self.dir / "feed.bmp", 0
        while not self.watch_stop.is_set():
            t0 = time.time()
            try:
                mt = feed.stat().st_mtime_ns
                if mt != last:  # (every state: the quick looks also tell gameplay from menus)
                    last = mt
                    if self.game.capture_busy():
                        # (checked when the frame is taken: a frame recorded by a capture, judged after the
                        # model's 0.7-2 s answer, was past the window already; sw_haven_traversal_boat_04)
                        self.watch_stop.wait(0.2)
                        continue
                    with Image.open(io.BytesIO(feed.read_bytes())) as im:  # (read at once: an open file blocks the game's rename)
                        img = im.convert("RGB")
                    v = self.observer.quick(img)
                    if v:
                        self.quick_q.put((img, v))
            except (OSError, ValueError):
                pass
            self.watch_stop.wait(max(0.05, self.a.quick_every - (time.time() - t0)))

    def hero_pos(self) -> tuple | None:
        """The hero's position from the game-state feed, or None (no feed, an old file, the hero object changed)."""
        st = self.game.state()
        pos = st.get("pos")
        if not isinstance(pos, list) or len(pos) != 3 or st.get("age", 99) > HERO_STATE_MAX_AGE:
            return None
        if st.get("hero_obj") != self.hero_obj_seen:
            self.hero_obj_seen, self.sup_pos = st.get("hero_obj"), None
            return None
        return tuple(pos)

    @staticmethod
    def objective_bearing(st: dict) -> tuple[float, float] | None:
        """The on-screen objective (the lowest slot) from the game-state feed: (degrees from the hero's facing, + = to the
        right; horizontal metres), or None. Forward is the facing's third row (obj + 0x370 + 0x20): the marker look saw
        the marker ahead at -1.9 degrees from it and right at +145 (sv_penn_prison_arena_18, 2026-11-01)."""
        obj, f, p = st.get("objective_list") or [], st.get("facing"), st.get("pos")
        if not obj or not isinstance(f, list) or len(f) < 12 or not isinstance(p, list) or st.get("age", 99) > HERO_STATE_MAX_AGE:
            return None
        o = min(obj, key=lambda o: o[0] if isinstance(o[0], float) else 9)
        if len(o) < 5 or not all(isinstance(x, float) for x in o[2:5]):
            return None
        dx, dz = o[2] - p[0], o[4] - p[2]
        a, b = math.atan2(f[10], f[8]), math.atan2(dz, dx)
        return math.degrees((b - a + math.pi) % (2 * math.pi) - math.pi), math.hypot(dx, dz)

    def actor_toward(self, look_x: float) -> float | None:
        """The screen x (0 left .. 1 right) of the game-state feed's actor nearest the direction a quick look saw an
        enemy at (look_x), from its exact bearing; None without state or without an actor within ~25 degrees of it.
        The look decides that an enemy is there (the actors include friendly characters); the state aims."""
        st = self.game.state()
        actors, f, p = st.get("actor_list") or [], st.get("facing"), st.get("pos")
        if not actors or not isinstance(f, list) or len(f) < 12 or not isinstance(p, list) or st.get("age", 99) > HERO_STATE_MAX_AGE:
            return None
        fwd = math.atan2(f[10], f[8])
        best = None
        for a in actors:
            if len(a) < 5 or not all(isinstance(v, float) for v in a[2:5]):
                continue
            ang = math.degrees((math.atan2(a[4] - p[2], a[2] - p[0]) - fwd + math.pi) % (2 * math.pi) - math.pi)
            x = 0.5 + ang / 70  # (the view spans about +-35 degrees: the marker look's "ahead" up to ~33)
            if abs(x - look_x) < 0.36 and (best is None or abs(x - look_x) < abs(best - look_x)):
                best = x
        return None if best is None else max(0.02, min(0.98, best))

    def hero_moved(self) -> float | None:
        """Metres the hero moved since the last call (each supervision look), None when either end has no state."""
        now = self.hero_pos()
        prev, self.sup_pos = self.sup_pos, now
        return None if now is None or prev is None else math.dist(now, prev)

    @staticmethod
    def scene_luma(path: Path) -> float:
        """Mean brightness of a screenshot above the HUD (the bottom ~22 %)."""
        try:
            with Image.open(path) as im:
                return ImageStat.Stat(im.convert("L").crop((0, 0, im.width, int(im.height * 0.78)))).mean[0]
        except OSError:
            return 255.0

    @staticmethod
    def luma(img: Image.Image) -> float:
        return ImageStat.Stat(img.convert("L")).mean[0]

    @staticmethod
    def lighting_fault(desc: str) -> bool:
        """Missing lighting / textures: confirmed at severity 2 (the model rates them low)."""
        return bool(re.search(r"light|textur|black|silhouette|untextured|flat colou?r|dark", desc, re.I))

    def lighting_dropout(self, img: Image.Image) -> str:
        """Measured, not judged: the frame is less than half as bright as the last few seconds'
        median while the view stays about the same (the thumbnail's structure correlates with the
        previous look's once brightness is taken out; a mean-difference test let walking into a dark
        shed pass as the same view): lighting lost."""
        if hud.score(img) < hud.THRESHOLD:  # (only gameplay frames, before and after: a bright loading-screen picture
            return ""                        # made the night after it a "drop", sw_mine_town_approach_08; lost
        l, t = self.luma(img), thumb(img)    # lighting keeps the HUD)
        recent = sorted(x for x, _ in self.quick_luma)
        self.quick_luma.append((l, t))
        if len(recent) < 5:
            return ""
        med, low = recent[len(recent) // 2], recent[len(recent) // 4]
        lit = self.lit_thumb if self.lit_thumb is not None else self.quick_luma[-2][1]
        same_view = structure(t, lit) > 0.6  # (against the last look before the drop: not a dark room entered since)
        # (also under the darker quarter of the recent looks: explosion and muzzle flashes lift the median, and the
        # ordinary frame after them measured as a "drop", cv_mine_town_approach_23 / _25)
        if not (med > 30 and l < med * 0.5 and l < low * 0.6):
            self.lit_thumb = t
        elif same_view:
            self.drop_cells = darkened_cells(t, [x for _, x in list(self.quick_luma)[:-1]])
            return (f"the frame's brightness fell from {med:.0f} to {l:.0f} with the view unchanged "
                    f"({self.drop_cells} of 12 scene cells below 60 % of their recent median)")
        return ""

    def check_colour(self, full: Path, v: dict) -> None:
        """A colour fault the quick looks agree on (a bright yellow tank: the measurement leaves yellow to the
        model): the full-size colour question decides; filed as model-only, at most 2 a run."""
        desc = v.get("anomaly_desc", "")
        if not re.search(r"yellow", desc, re.I):
            # (magenta / green / noise are measured, and the measurement is the reliable judge: at 320 px the
            # quick looks report magenta that is not there every ~25 s, sw_haven_town_ridge_07)
            found = colourcheck.verdict(colourcheck.measure(Image.open(full)))
            self.log(f"colour flag {'measured: ' + found if found else 'not measured in the full-size shot'}: {desc}")
            if found and self.counts["colour"] < 4 and self.reports.would_file("colour", found.split(" over ")[0]):
                self.counts["colour"] += 1
                self.file_report("colour", found.split(" over ")[0], f"colour fault: {found}",
                                 f"Quick looks (2 of 3) saw '{desc}' and the full-size screenshot measures {found}.",
                                 screenshot=full, capture_dir=self.capture_dir, events=self.recent[-20:])
            return
        c = self.observer.colour(full)
        if c:
            self.cue("look", shot=full.name, why="colour question at full size", state="colour fault" if c["fault"] else "no colour fault",
                     anomaly=c["fault"], severity=3 if c["fault"] else 0, anomaly_desc=str(c.get("region", "")),
                     _seconds=c.get("_seconds"), _size=c.get("_size"), _raw=c.get("_raw"))
        if not c or not c["fault"] or c["confidence"] < 0.8 or self.counts["colour_model"] >= 2:
            self.log(f"colour flag not filed ({'no fault' if c and not c['fault'] else 'unsure / cap'}): {v.get('anomaly_desc')}")
            return
        self.counts["colour_model"] += 1
        if self.a.captures:
            self.game.capture()
        self.file_report("colour_model", str(self.counts["colour_model"]), f"colour fault (vision model): {c.get('region', '')}",
                         f"Quick looks (2 of 3) saw '{v.get('anomaly_desc', '')}'; the full-size colour question (HUD cropped) "
                         f"answered: region '{c.get('region', '')}', flat and unshaded, fault ({c['confidence']:.2f}). Model-only, "
                         "not measured: this model sometimes calls yellow signs or sunlit leaves faults, so check the screenshot.",
                         screenshot=full, capture_dir=self.capture_dir, events=self.recent[-20:])

    def follow_passage(self) -> None:
        """A doorway / corridor / passage the quick looks see on the same side in 2 of the last 3 looks:
        the explorer turns towards it and goes through (explorer.door)."""
        if self.manual or not self.gameplay_now():
            return
        recent = list(self.quick_hist)[-3:]
        last = recent[-1] if recent else {}
        if last.get("enemy", "none") != "none":
            # (the game-state feed's actors refine the look: the one nearest the direction the look saw, its exact angle)
            x, src = last.get("enemy_x"), "look"
            a = self.actor_toward(x if x is not None else {"left": 0.25, "ahead": 0.5, "right": 0.75}.get(last["enemy"], 0.5))
            if a is not None:
                x, src = a, "state"
                self.counts["aim_state"] += 1
            if self.explorer.engage(x, last["enemy"], time.time()):
                # (enemies first, on the latest look alone: they move)
                self.cue("enemy", side=last["enemy"], x=x, source=src, mode=self.explorer.mode)
                self.log(f"enemy {last['enemy']} (x {x if x is None else round(x, 2)}, {src}): aiming and firing")
                return
        lights = [q.get("light", "none") for q in recent]
        light = max(("left", "ahead", "right"), key=lights.count)
        if lights.count(light) >= 2 and light != "ahead" and self.explorer.light(light, time.time()):
            # (a lit area to one side goes before an obstacle in front: turning to it also leads around the obstacle;
            # lt_test2 at mta_town_2: the quick looks saw an obstacle in 68 of the 83 moments they agreed on a lit area)
            self.cue("light", side=light, mode=self.explorer.mode, over="obstacle")
            self.log(f"lit area {light}: heading there ({self.explorer.mode})")
            return
        clear = [q.get("clear_side", "none") for q in recent]  # (an obstacle in front first: nothing can be followed through it)
        side = max(("left", "right"), key=clear.count)
        if clear.count(side) >= 2 and self.explorer.avoid(side, time.time()):
            self.cue("obstacle", clear_side=side, mode=self.explorer.mode)
            self.log(f"obstacle ahead: going around it on the {side}")
            return
        npcs = [q.get("companion", "none") for q in recent]  # (companions first: they lead on through the level)
        side = max(("left", "ahead", "right"), key=npcs.count)
        if npcs.count(side) >= 2 and self.explorer.companion(side, time.time()):
            self.cue("companion", side=side, mode=self.explorer.mode)
            self.log(f"companion {side}: following ({self.explorer.mode})")
            return
        if sum(1 for q in recent if q.get("in_light")) >= 2:  # (owner: lit area to lit area; arrived: on to the next)
            how = self.explorer.reached_light(time.time())
            if how:
                self.cue("light_reached", how=how, spots=len(self.explorer.lit_spots), mode=self.explorer.mode)
                self.log(f"in a lit area ({how}): turning away to find the next one")
                return
        lights = [q.get("light", "none") for q in recent]
        side = max(("left", "ahead", "right"), key=lights.count)
        if lights.count(side) >= 2 and self.explorer.light(side, time.time()):
            self.cue("light", side=side, mode=self.explorer.mode)
            self.log(f"lit area {side}: heading there ({self.explorer.mode})")
            return
        sides = [q.get("passage", "none") for q in recent]
        side = max(("left", "ahead", "right"), key=sides.count)
        if sides.count(side) >= 2 and self.explorer.door(side, time.time()):
            self.cue("passage", side=side, mode=self.explorer.mode)
            self.log(f"passage {side}: following it ({self.explorer.mode})")

    def colour_check(self, img: Image.Image) -> None:
        """Measured colour faults (colourcheck.py: bright flat magenta / green, colour noise) in gameplay
        frames: always filed, whatever the model says (owner), one report per kind, at most 4 a run."""
        if not self.gameplay_now() or self.counts["colour"] >= 4:
            return
        found = colourcheck.verdict(colourcheck.measure(img))
        if not found:
            return
        kind = found.split(" over ")[0]
        if not self.reports.would_file("colour", kind):
            return
        self.counts["colour"] += 1
        self.shot_n += 1
        small = self.shots / f"{self.shot_n:05d}_colour.png"
        img.save(small)
        full = self.shot("colour")
        full_found = colourcheck.verdict(colourcheck.measure(Image.open(full))) if full else ""
        cryo6 = False
        if full and self.a.captures and not self.cryo6_done and self.cryo_equipped(full):
            # (frozen enemies in the G-buffer normals' colours, live only: 6 consecutive frames plus the
            # last one's screenshot, for live against replay of the same flip, main session)
            self.cryo6_done = cryo6 = True
            self.game.capture(6, shot=True)
            self.cue("capture_cryo6", shot=full.name, found=found)
            self.log(f"Cryogun + colour fault: 6-frame RSX capture with a screenshot requested ({found})")
        if self.reports.filed_in_level("colour", kind):  # (one report a level and kind, main session: the Widowmaker's
            self.reports.seen.add(("colour", kind))      # acid in every fight; counted with its shots in the digest)
            self.cue("colour_dup", found=found, full=full_found, shot=small.name, full_shot=full.name if full else "")
            self.log(f"colour fault counted, not filed (level already has one): {found}")
            return
        c = self.observer.classify(full) if full and self.observer else None
        self.cue("alarm", what="colour", found=found, full=full_found, shot=small.name)
        if self.a.captures and not cryo6:
            self.game.capture()
        self.file_report("colour", kind, f"colour fault: {found}",
                         f"Measured in the live frame ({found}); in the full-size screenshot: {full_found or 'not measured there'}. "
                         "Bright flat magenta / green or colour noise is not in the game's palette (renderer fault: a debug "
                         "colour, a decal or surface written wrong)."
                         + (f" The vision model classified the full-size shot as {c['choice']} {c['fault'] or '(normal)'} "
                            f"({c['confidence']:.2f}): {c.get('why', '')}" if c else ""),
                         screenshot=full or small, capture_dir=self.capture_dir, events=self.recent[-20:])
        self.log(f"colour fault: {found}")

    def process_quick(self) -> None:
        """The watcher's verdicts: a menu / pause / death seen twice in a row gets a menu step; a
        rendering fault counts when 2 of the last 3 quick looks report one (and the frame is not
        merely dark), and is then confirmed on a full-size screenshot before it is filed."""
        while not self.quick_q.empty():
            img, v = self.quick_q.get_nowait()
            # (the frame as the model saw it, for the cockpit's quick-look section: a ring of 120 files)
            self.quick_n += 1
            qf = f"q_{self.quick_n % 120:03d}.jpg"
            try:
                (self.dir / "quick").mkdir(exist_ok=True)
                small = img.convert("RGB")
                small.thumbnail((320, 180))
                small.save(self.dir / "quick" / qf, quality=80)
            except OSError:
                qf = ""
            self.cue("quick", state=v["state"], anomaly=v["anomaly"], severity=v["severity"], anomaly_desc=v.get("anomaly_desc", ""),
                     _seconds=v.get("_seconds"), img=qf, n=self.quick_n, passage=v.get("passage"), companion=v.get("companion"),
                     blocked=v.get("blocked"), clear_side=v.get("clear_side"), enemy=v.get("enemy"), enemy_x=v.get("enemy_x"),
                     _raw=v.get("_raw"))
            if self.game.capture_busy():
                # (a frame being recorded, or just after: its live output is not the game's picture, KRAKEN;
                # no verdict, vote or capture from it; main session)
                continue
            if v["state"] == "dead" and self.reached and self.a.god and hud.score(img) >= hud.THRESHOLD:
                # (god mode and the gameplay HUD intact: not a death screen. A dark dead end with a red hit marker was
                # "dead" 149 times in a row and the bot waited in its menu loop for 4 minutes: cv_mine_town_approach_02)
                v = dict(v, state="black" if self.luma(img) < 12 else "gameplay", model_state="dead")
            if v["state"] == "menu" and self.reached and not self.menu_goal and hud.score(img) >= hud.THRESHOLD:
                # (the gameplay HUD intact: a tutorial hint over play ("Tap R1 to quickly fire a weak shot..."), not a menu;
                # cv_penn_prison_arena_03 took it for a "gameplay tutorial" menu 50 times and played 17 ticks in 6 min)
                v = dict(v, state="gameplay", model_state="menu")
            prev = self.quick_hist[-1] if self.quick_hist else None
            self.quick_hist.append(v)
            self.quick_t = time.time()
            if not self.reached:  # (boot: title, menus, black loading screens)
                continue
            if self.draws() > 100 or v["state"] in ("gameplay", "black"):
                self.dark_capture(img, v)
                self.bright_capture(img, v)
                self.flat_dark_capture(img, v)
                self.boss_capture(img)
                self.dark_shape_quick(img, v)
            if v["state"] in ("menu", "pause", "dead") and prev and prev["state"] == v["state"] and not self.manual:
                self.menu_step(f"quick looks saw {v['state']} twice")
                self.quick_hist.clear()
                continue
            self.colour_check(img)
            self.follow_passage()
            drop = self.lighting_dropout(img)
            self.drop_streak = self.drop_streak + 1 if drop else 0
            # (two looks in a row, ~1.5 s: flashes ending and drifting smoke rarely hold that long)
            if drop and self.drop_streak >= 2 and self.counts["lighting_drop"] < 3 and time.time() - self.quick_flag_t > 20:
                # (measured, then the neutral multiple choice on the full-size shot: smoke rolling over the
                # view or walking into a dark room passes the measurement; at most 3 a run)
                self.quick_flag_t = time.time()
                self.shot_n += 1
                small = self.shots / f"{self.shot_n:05d}_drop.png"
                img.save(small)
                full = self.shot("drop")
                c = self.observer.classify(full) if full and self.observer else None
                if c:
                    self.cue("look", shot=full.name, why="lighting drop: classify at full size", state="classified " + c["choice"],
                             anomaly=bool(c["fault"]), severity=3 if c["fault"] else 0, anomaly_desc=c["fault"], notes=c.get("why", ""))
                    # (the model calls dim but intact scenes normal, real losses included: an even drop
                    # over the scene is filed on the measurement alone)
                    if (not c["fault"] or c["confidence"] < 0.6) and self.drop_cells < 10:
                        self.log(f"lighting drop not filed (classified {c['choice']}, {c['confidence']:.2f}): {drop}")
                        continue
                self.counts["lighting_drop"] += 1
                if self.a.captures:
                    self.game.capture()
                self.file_report("lighting_drop", str(self.counts["lighting_drop"]), f"lighting dropout: {drop}",
                                 "The live view's brightness fell by more than half with the view unchanged (measured; "
                                 "a fade to black in a cutscene or a death screen can look the same)."
                                 + (f" The vision model classified the full-size shot as {c['fault']} ({c['confidence']:.2f}): "
                                    f"{c.get('why', '')}" if c else " (no vision model: not classified)"),
                                 screenshot=full or small, capture_dir=self.capture_dir, events=self.recent[-20:])
            if not (v["anomaly"] and v["severity"] >= 2):
                continue
            votes = sum(1 for q in self.quick_hist if q["anomaly"] and q["severity"] >= 2)
            if votes >= 2 and time.time() - self.quick_flag_t > 20:
                self.quick_flag_t = time.time()
                self.quick_hist.clear()
                self.shot_n += 1
                small = self.shots / f"{self.shot_n:05d}_quick.png"
                img.save(small)
                self.cue("quick_flag", shot=small.name, anomaly_desc=v.get("anomaly_desc", ""), votes=votes)
                full = self.shot("confirm")
                # (colour-only flags to the colour path; one that also names another fault, "rainbow noise,
                # stretched geometry" in sw_haven_town_defense_00, gets the full-size check for that)
                if full and self.observer and COLOUR_WORDS.search(v.get("anomaly_desc", "")) and not OTHER_FAULT_WORDS.search(v.get("anomaly_desc", "")):
                    self.check_colour(full, v)
                elif full and self.observer:
                    self.check_visual(full, dict(v, anomaly=True, severity=max(2, v["severity"])), "quick looks, 2 of 3")

    def shot(self, label: str = "") -> Path | None:
        if self.a.idle and self.manual:  # (--idle: nothing sent to the game in the level, not even a screenshot)
            return None
        self.shot_n += 1
        p = self.game.screenshot(self.shots / f"{self.shot_n:05d}{'_' + label if label else ''}.png")
        if p:
            self.cue("shot", file=p.name, label=label)
        return p

    def igpm_check(self) -> None:
        """The intermittent igPm SPU stop of the merge4 build at MOTEL (BOOT log 2026-10-31): a workload
        stopping on a bad DMA (beyond local store, or over 16 KB), or an SPU halting at LS 0C608. Filed as kind igpm_stop (not
        a game finding; the hang it causes is not filed), with igpm_stop.json for the main session."""
        if self.igpm or time.time() - self.igpm_t < 5:
            return
        self.igpm_t = time.time()
        try:
            with open(self.game.run_dir / "game.err.log", "rb") as f:
                f.seek(self.igpm_off)
                new = f.read()
        except OSError:
            return
        cut = new.rfind(b"\n") + 1
        self.igpm_off += cut
        for line in new[:cut].decode("utf-8", "replace").splitlines():
            if ("stopped unexpectedly" in line and ("DMA beyond local" in line or "exceeds 16 KB" in line)) or "halted at LS 0C608" in line:
                dump = self.dir / "lsdump"
                self.igpm = {"run": self.tag, "level": self.a.level, "checkpoint": self.a.checkpoint,
                             "minute": round((time.time() - self.game_t0) / 60, 1), "line": line.strip()[:300],
                             "lsdump": str(dump) if dump.is_dir() else "",
                             "lsdump_files": sorted(f.name for f in dump.iterdir()) if dump.is_dir() else []}
                (self.dir / "igpm_stop.json").write_text(json.dumps(self.igpm, indent=1), encoding="utf-8")
                self.file_report("igpm_stop", "igpm_stop", "igPm SPU stop (known merge4 issue, not a game finding)",
                                 f"{line.strip()}\n\nLS dump folder: {self.igpm['lsdump'] or 'none'}", log_tail=self.game.log_tail(60))
                self.log(f"igpm_stop at minute {self.igpm['minute']}: {line.strip()[:160]}")
                return

    # (known differences, parked: (level, report kinds, title pattern, why) not filed; a KNOWN_NORMAL line alone did not
    # hold the model back, sv_new_york_terraformer_10 filed two after it. Item 22's terraformer darkness: the game's look
    # (the owner closed it 2026-11-02 after the PS3 footage, black level corrected, matched ours at GENERATOR_ROOM))
    PARKED = [("new_york_terraformer", ("visual", "dark_shape", "lighting_drop", "flat_dark"),
               re.compile(r"^(visual: missing lighting|dark shape|lighting dropout|flat dark)", re.I),
               # (title prefixes only: a colour-fault title that mentions a dark area must still be filed,
               # sv_new_york_terraformer_22)
               "the game's look, investigations item 22 (owner, closed 2026-11-02)"),
              # (the Chimera's yellow hexagon shield: 12 of 24 colour_model reports so far named a yellow shield, block,
              # cube, dome, sphere or bolt, all the shield; this report kind skips the model's KNOWN_NORMAL; the supervision
              # look filed the same shields as "visual" in cv_new_york_terraformer_26)
              (None, ("colour_model", "visual"),
               re.compile(r"\byellow (glowing )?(shield|block|cube|dome|sphere|wall|wedge|lightning bolt)", re.I),
               "the Chimera's yellow shield, KNOWN_NORMAL")]

    def file_report(self, kind: str, key: str, title: str, details: str, **kw) -> Path | None:
        for level, kinds, pattern, why in self.PARKED:
            if (level is None or self.a.level == level) and kind in kinds and pattern.search(title):
                self.log(f"{kind} not filed (parked, {why}): {title[:120]}")
                self.cue("parked", report_kind=kind, title=title[:160], why=why)
                return None
        p = self.reports.file(kind, key, title, details, **kw)
        if p:
            self.cue("report", file=p.name, report_kind=kind, title=title)
        return p

    # --- events --------------------------------------------------------------------------------
    def pump(self) -> float:
        """Reads new events; files reports for the alarming ones; returns the novelty they add."""
        gain = 0.0
        self.igpm_check()
        for e in self.game.events():
            self.recent.append(e)
            self.recent = self.recent[-200:]
            k = e.get("kind")
            if k == "stats":
                self.stats.append(e)
                self.last_stats_t = time.time()
                self.cue("stats", **{x: e.get(x) for x in ("flip", "fps", "draws", "median_ms", "p90_ms", "max_ms")})
                gp = e.get("draws", 0) > 300
                # (a stats window holding a captured frame is capture time: no trigger on it, sw_mine_town_approach_14q)
                cap_window = any(self.prev_stats_flip - 1 <= f <= e.get("flip", 0) + 1 for f in self.game.cap_frames)
                self.prev_stats_flip = e.get("flip", 0)
                # (not a load either, as the profiler below: fire_forest_plain's capture went to the fade-in after a
                # checkpoint restart, 8.7 fps, instead of the slow fire it was meant for)
                if (gp and self.a.capture_below and not self.low_captured and e.get("fps", 30) < self.a.capture_below
                        and not self.game.capture_busy() and not cap_window and time.time() - self.loading_t > 12
                        and not self.game.loading(e.get("flip", -9))
                        and not self.load_in_window(e.get("flip", 0))):  # (a frame of the slow phase, mta_complex_mid: main session)
                    self.low_captured = True
                    self.game.capture()
                    self.cue("capture_low_fps", flip=e.get("flip"), fps=e.get("fps"))
                    self.log(f"frame rate {e.get('fps')} under {self.a.capture_below}: RSX capture requested")
                if not gp:
                    self.loading_t = time.time()
                # (not the fade-in or the windows right after a load: the checkpoint's first frame is a 0.4-1 s upload
                # on a black screen and took the run's window; nor a capture window; again after the 30 s window ends)
                if (gp and self.a.profile_below and self.profiled < self.a.profile_count and e.get("fps", 30) < self.a.profile_below
                        and not self.game.capture_busy() and not cap_window and time.time() - self.loading_t > 12
                        and time.time() - self.prof_t > 40 and not self.game.loading(e.get("flip", -9))
                        and not self.load_in_window(e.get("flip", 0))):
                    self.profiled += 1
                    self.prof_t = time.time()
                    (self.dir / "prof_trigger").write_text("go")
                    self.cue("profile", flip=e.get("flip"), fps=e.get("fps"))
                    self.log(f"frame rate {e.get('fps')} under {self.a.profile_below}: 30 s profiler window (report in game.err.log)")
                if gp != self.in_gameplay:
                    self.in_gameplay = gp
                    if gp:
                        self.menu_hist.clear()  # (menus left behind)
                    self.cue("state", state="gameplay" if gp else "loading / menu / movie")
                    self.last_progress = time.time()
                self.check_fps(e, cap_window)
            elif k == "spu_miss":
                key = f"{e.get('spu')}:{e.get('pc')}:{e.get('code', e.get('word'))}"  # (code: hash of the block's first 16 bytes)
                if e.get("pc") not in KERNEL_PCS and key not in self.spu_new:
                    self.spu_new[key] = e
                    gain += 1.0
                    if time.time() - self.spu_cue_t > 2:  # (one cue per 2 s: there can be thousands)
                        self.cue("spu_new", total=len(self.spu_new), added=len(self.spu_new) - self.spu_cued, spu=e.get("spu"), pc=e.get("pc"))
                        self.spu_cued, self.spu_cue_t = len(self.spu_new), time.time()
            elif k == "spu_stats" and e.get("minstr", 0) >= SPU_MIN_MINSTR:
                spu, pct = e.get("spu", "?"), float(e.get("interp_pct", 0))
                if pct > self.spu_interp.get(spu, {}).get("interp_pct", -1):
                    self.spu_interp[spu] = e
                if pct >= SPU_INTERP_ALARM:  # (job code missing from the recompiled set where it costs: survey this spot)
                    self.counts["spu_interp"] += 1
                    self.cue("alarm", what="spu_interp", spu=spu, pct=pct, event=e)
                    if self.reports.would_file("spu_interp", spu):
                        self.file_report("spu_interp", spu, f"{spu} ran {pct:.1f} % of its SPU code interpreted: needs an SPU survey here",
                                         self.describe(e) + f"\n\nSPU addresses without compiled code so far in this run: {len(self.spu_new)} "
                                         "(`spu_new.json` at the end). A survey run at this checkpoint (sweep / autoplay `--survey`) "
                                         "collects the code for tools/spurecomp/images_BCES00078.txt.",
                                         screenshot=self.shot("spu"), events=self.recent, log_tail=self.game.log_tail(25))
            elif k == "pso_new" and e.get("ms", 0) >= 1.0:  # (compiled during play, not loaded from the library)
                self.pso_new += 1
                gain += 0.3
                self.cue("pso_new", key=e.get("key"), ms=e.get("ms"), total=self.pso_new)
            elif k in ("bad_draw", "render_skip", "fatal"):
                self.counts[k] += 1
                if self.counts[k] <= 3 or self.counts[k] % 50 == 0:
                    self.cue("alarm", what=k, count=self.counts[k], event=e)
                    self.last_progress = time.time()
                key = e.get("reason") or e.get("what") or ""  # (bad_draw: one report a run, counted)
                if not self.reports.would_file(k, str(key)):
                    continue
                if k == "render_skip" and self.reports.filed_in_level(k, str(key)):  # (one report a level and reason)
                    self.reports.seen.add((k, str(key)))
                    continue
                shot = self.shot(k) if k != "fatal" else None
                self.file_report(k, str(key), f"{k}: {key}", self.describe(e), screenshot=shot, capture_dir=self.capture_dir,
                                  events=self.recent, log_tail=self.game.log_tail())
                self.log(f"event {k}: {key}")
            elif k == "hitch":
                self.cue("alarm", what="hitch", ms=e.get("ms"), event=e)
                # (frames RSX captures record take 1-7 s each: not the game's hitches; by flip, since a
                # capture's frames can end more than 15 s after the request, sw_stlouis_rescue_08)
                if (e.get("ms", 0) >= 1000 and not self.game.captured(e.get("flip", -9))
                        and time.time() - self.game.capture_t > 15):
                    time.sleep(0.5)  # (a restart's HUD reload follows its hitch line in the log: loadhitch.py)
                    if self.game.loading(e.get("flip", -9), e):  # (level loads and checkpoint restarts, main session)
                        continue
                    self.file_report("hitch", str(int(e["ms"] // 1000)), f"hitch of {e['ms']:.0f} ms", self.describe(e),
                                     events=self.recent, log_tail=self.game.log_tail(60))  # (the hitch watchdog's thread snapshot)
            elif k == "capture":
                self.cue("capture", n=e.get("n"))
        return gain

    def load_in_window(self, flip: int) -> bool:
        """A level load or checkpoint restart among the hitches of the stats window ending at `flip` (a restart's
        7-8.5 M-method rebuild took both profiler windows of prof_mine_traversal_train_bridge)."""
        with self.game.cap_lock:
            self.game._capture_busy()
            return any(flip - 160 <= f <= flip for f in self.game.loads.flips)

    @staticmethod
    def describe(e: dict) -> str:
        return "Event:\n```json\n" + json.dumps(e, indent=1) + "\n```"

    def check_fps(self, e: dict, cap_window: bool = False) -> None:
        target = self.a.fps or 30
        gameplay = e.get("draws", 0) > 300
        if cap_window:  # (a window holding a captured frame: ~2 s of recording, not the game's frame rate; it neither
            return      # counts nor resets: cv_mine_town_approach_14's captures kept a "10 of 30" streak going)
        if gameplay and e.get("fps", 0) < target * 0.75:
            self.low_fps_since = self.low_fps_since or time.time()
            if time.time() - self.low_fps_since > 14 and time.time() - self.last_fps_report > 300:
                self.last_fps_report = time.time()
                shot = self.shot("lowfps")
                if self.a.captures:
                    self.game.capture()
                self.file_report("low_fps", f"{int(time.time() // 300)}", f"frame rate {e['fps']:.0f} of {target} for 15 s",
                                  self.describe(e), screenshot=shot, capture_dir=self.capture_dir, events=self.recent[-30:])
        else:
            self.low_fps_since = None

    def gameplay_now(self) -> bool:
        """In play: more than 300 draws a frame, or the last two quick looks said gameplay (a dark
        crawl space drew 156 and the bot took it for a menu: htc_start, 2026-10-30)."""
        if self.draws() > 300:
            return True
        # (once in the level a black frame is gameplay too: a dark corner or crawl, never a menu; the
        # quick looks called htc_outskirt_basement's wall close-up "black" and the bot pressed menu
        # buttons for 4 minutes instead of turning away)
        ok = ("gameplay", "black") if self.reached else ("gameplay",)
        recent = list(self.quick_hist)[-2:]
        return len(recent) == 2 and all(q["state"] in ok for q in recent) and time.time() - self.quick_t < 4

    def dark_capture(self, img, v: dict) -> None:
        """A black / near-black gameplay frame gets an RSX capture pair (the main session replays it:
        missing lights or a dark room); at most 2 a run, 60 s apart."""
        if not self.a.captures or self.counts["dark_capture"] >= 2 or time.time() - self.dark_cap_t < 60:
            return
        if not (v["state"] == "black" or (v["state"] == "gameplay" and self.luma(img) < 12)):
            return
        # (a scene drawn black still has gameplay's draw count; cv_penn_prison_arena_17-22 spent their first capture on
        # the ~50-draw black stretch after the checkpoint load, two 1-3 s capture frames each)
        if self.draws() <= 300 or time.time() - self.loading_t < 15 or self.game.loads.loading_now():
            return
        self.dark_cap_t = time.time()
        self.counts["dark_capture"] += 1
        self.game.capture()
        self.cue("capture_dark", state=v["state"], luma=round(self.luma(img), 1), n=self.counts["dark_capture"])
        self.log(f"dark gameplay frame (state {v['state']}, brightness {self.luma(img):.0f}): RSX capture requested")

    def bright_capture(self, img, v: dict) -> None:
        """The dark capture's bright twin (main session, 2026-10-30, after the blown-out wall of
        sw_haven_town_defense_01 00056): a gameplay frame whose scene (above the HUD) is near-white
        (brightness > 230) over most of it gets an RSX capture and a report for the main session to
        judge (sunlight on a close wall, or an over-bright effect); at most 2 a run, 60 s apart. Threshold
        35 % of the scene (00056 had 38 %; 25 of 4,896 sweep shots reach it) for two looks in a row
        (explosion flashes are shorter). At most 1 a run (~2 s hitch and ~400 MB each), and not with
        something right in front (the quick look's "blocked"): the main session traced the sunlit walls
        and weeds (26a80c7, OWNER_TESTS H) and wants a bright frame without a close surface now."""
        g = img.convert("L")
        scene = g.crop((0, 0, g.width, g.height * 3 // 4))
        hist = scene.histogram()
        frac = sum(hist[231:]) / max(1, scene.width * scene.height)
        self.bright_streak = self.bright_streak + 1 if frac >= 0.35 else 0
        if self.bright_streak < 2 or not self.a.bright_captures or not self.a.captures or self.counts["bright_capture"] >= 1 or time.time() - self.bright_cap_t < 60                 or v.get("blocked") or not self.gameplay_now():
            return
        self.bright_cap_t = time.time()
        self.counts["bright_capture"] += 1
        self.game.capture()
        self.shot_n += 1
        small = self.shots / f"{self.shot_n:05d}_bright.png"
        img.save(small)
        full = self.shot("bright")
        self.cue("capture_bright", frac=round(frac, 2), n=self.counts["bright_capture"])
        self.log(f"near-white gameplay frame ({100 * frac:.0f} % of the scene above 230): RSX capture requested")
        self.file_report("bright_frame", str(self.counts["bright_capture"]), f"near-white frame: {100 * frac:.0f} % of the scene above brightness 230",
                         "Most of the scene above the HUD is near-white in gameplay: sunlight on something close, or an over-bright "
                         "effect (the heat-haze sprites before the vertex-colour clamp looked like that). Judge from the capture "
                         "pair (replay both together).", screenshot=full or small, capture_dir=self.capture_dir, events=self.recent[-20:])

    def flat_dark_capture(self, img, v: dict) -> None:
        """A dark, dead-flat region (>= 3 % of the frame, colourcheck.flat_dark) in a bright gameplay frame,
        two looks in a row: an RSX capture and a report (the black leaf shapes of sw_haven_town_defense_04;
        a surface with no light and no ambient would look like that). At most 1 a run."""
        frac, sd = colourcheck.flat_dark(img)
        # (the quick look must say gameplay: the journal / intel pages' black surround measured 35.6 %, deviation
        # 1.50 in 36 runs, with gameplay's draw count behind the page; cv_new_york_approach_05 filed one)
        hit = frac >= 0.03 and self.gameplay_now() and v.get("state") == "gameplay"
        if self.flat_dark_pending:  # (captured on the look before: this one confirms or not)
            small, self.flat_dark_pending = self.flat_dark_pending, None
            if not hit:
                self.log("flat dark region not seen again on the next look: not filed (the capture is kept)")
                return
        else:
            if not hit or not self.a.captures or self.counts["flat_dark"] >= 1:
                return
            # (the capture on the first look that qualifies: a second look first came ~2 s too late, the bot had
            # turned away; main session)
            self.counts["flat_dark"] += 1
            self.game.capture()
            self.shot_n += 1
            self.flat_dark_pending = self.shots / f"{self.shot_n:05d}_flatdark.png"
            img.save(self.flat_dark_pending)
            self.cue("capture_flat_dark", frac=round(frac, 3), sd=round(sd, 2))
            self.log(f"flat dark region ({100 * frac:.1f} % of the frame, deviation {sd:.2f}) in a bright frame: RSX capture requested")
            return
        full = self.shot("flatdark")
        self.file_report("flat_dark", "1", f"flat dark region: {100 * frac:.1f} % of the frame, deviation {sd:.2f}",
                         "A connected region darker than 20 with almost no variation (a surface without light or ambient, like the "
                         "black leaf shapes of sw_haven_town_defense_04) in a frame that is otherwise bright. Judge from the "
                         "capture pair. The screenshot is the look that triggered it (the capture was requested then); "
                         f"the confirming look's full-size shot: {full.name if full else '-'}.",
                         screenshot=small or full, capture_dir=self.capture_dir, events=self.recent[-20:])

    def draws(self) -> float:
        return self.stats[-1].get("draws", 0) if self.stats else 0

    # --- main loop -----------------------------------------------------------------------------
    def boot(self) -> bool:
        """Title screen -> Continue (the save's checkpoint). With --level the runtime swaps that
        level in when the game starts its level (RFOM_START_LEVEL), so the same path serves.
        Heavenly Sword: straight_to_game starts the level itself; only the autosave notice waits for Cross."""
        if game_profile.HS:
            end, last_x = time.time() + 300, 0.0
            while time.time() < end and self.game.alive() and not self.stop_req:
                self.pump()
                self.process_quick()
                self.commands()
                if self.gameplay_now():
                    self.log("in the level")
                    self.reached = True
                    self.reached_t = time.time()
                    return True
                if time.time() - last_x > 5 and not self.manual:  # (the notice; later presses are harmless attacks)
                    last_x = time.time()
                    self.game.send("0:cross")
                time.sleep(1)
            return False
        end = time.time() + 240
        while time.time() < end and self.game.alive():
            self.pump()
            if self.stats and self.stats[-1].get("flip", 0) >= 900:
                break
            time.sleep(1)
        self.game.send("0:start")
        self.log("title: start")
        end, last_step = time.time() + 360, time.time()
        while time.time() < end and self.game.alive() and not self.stop_req:
            self.pump()
            self.process_quick()
            self.commands()
            if self.gameplay_now():
                self.log("in the level")
                self.reached = True
                self.reached_t = time.time()
                return True
            if self.manual:
                time.sleep(0.5)
                continue
            if time.time() - last_step > 6:
                last_step = time.time()
                self.menu_step("boot")
            time.sleep(1)
        return False

    def commands(self) -> None:
        """Commands from the cockpit's control panel (commands.jsonl, one JSON object a line)."""
        if not self.cmd_path.exists():
            return
        with open(self.cmd_path, "rb") as f:
            f.seek(self.cmd_off)
            data = f.read()
        end = data.rfind(b"\n") + 1
        self.cmd_off += end
        for line in data[:end].splitlines():
            try:
                c = json.loads(line)
            except ValueError:
                continue
            cmd, arg = c.get("cmd", ""), str(c.get("arg", "")).strip()
            self.cue("command", cmd=cmd, arg=arg)
            self.log(f"command from the cockpit: {cmd} {arg}".rstrip())
            if cmd == "act" and arg in ACTIONS:
                items, dur = self.explorer.items(arg)
                self.cue("action", action=arg, reason="operator", items=items, novelty=0, stuck=False, gain=0)
                self.game.send(items)
                self.done = (self.done + [arg])[-12:]
                time.sleep(dur)
            elif cmd == "manual":
                self.manual = arg != "off"
                self.cue("mode", manual=self.manual)
            elif cmd == "control":  # (owner: take control = the game's window shown, the bot paused; yield = back)
                self.take_control(arg != "off")
            elif cmd == "video":  # ("off", "on" = VIDEO_FPS, or frames a second)
                try:
                    fps = 0.0 if arg in ("off", "") else VIDEO_FPS if arg == "on" else min(60.0, max(1.0, float(arg)))
                except ValueError:
                    fps = 0.0
                self.set_video(fps)
            elif cmd == "instruct":
                self.instruction = arg
                self.sup_t = 0.0  # (the model sees it at once)
            elif cmd == "clear_instruct":
                self.instruction = ""
            elif cmd == "ask":
                self.sup_t = 0.0
            elif cmd == "capture":
                self.game.capture()
            elif cmd == "menu_press" and arg in ("cross", "circle", "start", "up", "down", "left", "right", "triangle", "square", "select"):
                self.game.send(f"0:{arg}")
            elif cmd == "load_level":
                target = arg or "a different chapter than the current one"
                self.menu_goal = (f"load and start the single-player campaign level / chapter '{target}': if in gameplay press start "
                                  f"for the pause menu, choose Quit and answer YES to 'are you sure you want to quit?' (move the highlight to YES first), then on the main menu Campaign, then Load Level (or Chapter "
                                  f"Select), pick '{target}' and start it; once its loading screen shows, press none")
                self.goal_until, self.goal_left_game = time.time() + 420, False
                self.game.send("0:start")
            elif cmd == "stop":
                self.stop_req = True
            elif cmd == "restart_level":
                level, _, checkpoint = arg.partition("|")
                self.restart_to = (level.strip(), checkpoint.strip())
                self.stop_req = True

    def goal_step(self) -> None:
        """A menu goal (load a level) in progress: the model steps through the menus until the game
        has left gameplay and come back to it, or the goal times out."""
        if self.draws() < 300:
            self.goal_left_game = True
        elif self.goal_left_game or time.time() > self.goal_until:
            self.log("menu goal " + ("reached: back in gameplay" if self.goal_left_game else "given up (timeout)"))
            self.cue("command", cmd="goal_done", arg="reached" if self.goal_left_game else "timeout")
            self.menu_goal = ""
            return
        self.menu_step("menu goal")
        time.sleep(3)

    def menu_step(self, why: str) -> None:
        """One step through a menu / notice towards gameplay: the vision model reads the screen and
        picks the button (without it: cross, as the old fixed sequence did)."""
        path = self.shot("menu")
        if not path:
            return
        if not self.observer:
            self.game.send("0:cross")
            self.cue("menu", press="cross", why="no vision model: cross")
            return
        t = thumb(path)
        if self.menu_hist:  # (did the previous press change the screen?)
            self.menu_hist[-1]["changed"] = similarity(self.menu_hist[-1]["thumb"], t) < 0.985
        v = self.observer.menu(path, self.menu_goal, "", [], self.instruction)
        if not v:
            self.cue("look_failed", shot=path.name, why="menu", error=self.observer.last_error if self.observer else "")
            return
        hl = str(v.get("highlighted", "")).strip().lower()
        history, banned = self.menu_memory(t, hl)
        if banned and v["press"] in banned:  # (asked again, told what did not work on this screen / highlight)
            v = self.observer.menu(path, self.menu_goal, history, banned, self.instruction) or v
        press = v["press"]
        target = str(v.get("target", "")).strip().lower()
        if press == "cross" and target and hl and target != hl and target not in hl and hl not in target:
            # (the model wants another option than the highlighted one: move the highlight first;
            # up, or down when up already left this screen and highlight unchanged)
            press = "down" if any(h["press"] == "up" and h.get("hl") == hl and h["changed"] is False for h in self.menu_hist) else "up"
            v = dict(v, press=press, why=f"(bot) wants '{v.get('target')}' but '{v.get('highlighted')}' is highlighted: {press}")
        if banned and (press == "none" or press in banned) and v.get("screen", "").lower() not in ("loading", "loading screen", "movie", "cutscene"):
            # (the model insisted on what failed here, or gave up: the next untried way through)
            press = next((p for p in ("down", "up", "right", "left", "circle", "cross") if p not in banned), "circle")
            v = dict(v, press=press, why=f"(bot) {', '.join(banned)} did not work here; trying {press}")
        if re.search(r"intel|journal", v.get("screen", ""), re.I) and not self.menu_goal:
            # (an intel / journal page after a pickup closes with circle ("Back") only, but ignores it for a while: keep
            # pressing circle. sv_penn_prison_arena_17 banned circle after two tries and cycled the d-pad and cross for 45 s;
            # fire13_cafeteria3 got out after 23 s of circles)
            press = "circle"
            v = dict(v, press=press, why="(bot) intel page: circle (Back) until it closes")
        self.cue("menu", **dict(v, shot=path.name, reason=why, banned=banned))
        self.menu_hist = (self.menu_hist + [{"thumb": t, "hl": hl, "screen": v.get("screen", ""), "press": press, "changed": None}])[-10:]
        if press != "none":
            self.game.send(f"0:{press}")
            self.log(f"menu ({v.get('screen', '')}): {press} — {v.get('why', '')}")

    def menu_memory(self, t, hl: str = "") -> tuple[str, list[str]]:
        """What earlier presses on a screen that looks like this one, with the same item highlighted,
        did, and the presses to ban: one that left it unchanged twice, or that came back to it three
        times."""
        same = [h for h in self.menu_hist if similarity(h["thumb"], t) > 0.97 and h.get("hl", "") == hl]
        lines, tried = [], {}
        for h in same:
            if h["press"] == "none":
                continue
            effect = "the screen did not change" if h["changed"] is False else "the game later came back to this screen"
            lines.append(f"- you pressed {h['press']}: {effect}")
            tried.setdefault(h["press"], []).append(h["changed"])
        banned = [p for p, ch in tried.items() if ch.count(False) >= 2 or len(ch) >= 3]
        return "\n".join(lines[-6:]), banned

    def look(self, path: Path | None, why: str) -> dict | None:
        if not self.observer or not path:
            return None
        v = self.observer.look(path)
        if not v:
            self.cue("look_failed", shot=path.name, why=why, error=self.observer.last_error if self.observer else "")
            return None
        self.cue("look", shot=path.name, why=why, **v)
        self.states[v["state"]] += 1
        return self.check_visual(path, v, why)

    def dark_shape_capture(self, path: Path, v: dict, why: str) -> None:
        """The model describes a black / dark flat shape, polygon or silhouette: an RSX capture and a report
        whatever the multiple choice says, at most 1 a run (main session: the black leaf shapes of
        sw_haven_town_defense_04 00034 / _05 00015, which supervision described and the multiple choice
        called normal; a measured test cannot tell them from the game's flat shadows)."""
        desc = v.get("anomaly_desc", "")
        if not DARK_SHAPE_WORDS.search(desc) or not self.a.captures:
            return
        if self.counts["dark_shape"] >= 1:  # (captured already: file once on this confirming description)
            if self.reports.would_file("dark_shape", "1") and self.dark_shape_pending is not None:
                self.dark_shape_pending = None
            else:
                return
        else:
            self.counts["dark_shape"] += 1
            self.game.capture()
            self.cue("capture_dark_shape", shot=path.name, anomaly_desc=desc)
            self.log(f"dark shape described ({why}): RSX capture requested: {desc}")
        self.file_report("dark_shape", "1", f"dark shape: {desc[:80]}",
                         f"The vision model ({why}) described: {desc}. Captured whatever the full-size check says: black flat "
                         "shapes in lit scenes (leaves without light / ambient?) are under investigation.",
                         screenshot=path, capture_dir=self.capture_dir, events=self.recent[-20:])

    def dark_shape_quick(self, img, v: dict) -> None:
        """A quick look describing a dark shape requests the capture at once (the first look; the 2-of-3 vote
        and the full-size shot come ~2 s later, after the bot has turned away); the confirming description
        (a second quick look's vote or supervision) files the report via dark_shape_capture."""
        if not (v.get("anomaly") and DARK_SHAPE_WORDS.search(v.get("anomaly_desc", ""))) or not self.a.captures                 or self.counts["dark_shape"] >= 1 or not self.gameplay_now():
            return
        self.counts["dark_shape"] += 1
        self.game.capture()
        self.shot_n += 1
        self.dark_shape_pending = self.shots / f"{self.shot_n:05d}_darkshape.png"
        img.save(self.dark_shape_pending)
        self.cue("capture_dark_shape", shot=self.dark_shape_pending.name, anomaly_desc=v.get("anomaly_desc", ""))
        self.log(f"dark shape in a quick look: RSX capture requested: {v.get('anomaly_desc', '')}")

    def cryo_capture(self, path: Path) -> None:
        """One RSX capture a run while the Cryogun is equipped (its snowflake in the HUD's ammo box): the frozen
        enemies rendered in rainbow ramps at sw_mine_town_approach_13, and the main session wants the weapon itself
        captured too. Template: gamedata/autoplay/cryo_icon_template.npy (from that run's shot; game data, not
        committed). On 5 runs: 1.0 with the Cryogun, at most 0.74 without."""
        if self.cryo_done or not self.a.captures:
            return
        if self.cryo_equipped(path):
            self.cryo_done = True
            self.game.capture()
            self.cue("capture_cryo", shot=path.name)
            self.log(f"Cryogun equipped ({path.name}): RSX capture requested")

    GLOW_WORDS = re.compile(r"\b(glow\w*|luminous|bright(ly)?[- ]lit|bright (yellow|white|pink)|emissive|radiat\w*)\b", re.I)
    ENEMY_WORDS = re.compile(r"\b(chimera\w*|enem(y|ies)|creatures?|monsters?|hybrids?|soldiers?|leapers?|grims?|figures?)\b", re.I)

    def glow_capture(self, path: Path, v: dict) -> None:
        """One "capture=4:shot" a run when the vision model describes a bright / glowing enemy in a dark scene (main
        session, 2026-11-01: Chimera lit bright yellow-white / pink against the night at cv_mine_town_approach_04,
        shots 00014 / 00019; lead: the ambient cube's "sun visible" alpha). The model's text of the look (scene,
        notes, anomaly) must name both, and the frame above the HUD must be dark (mean brightness < 60)."""
        if self.glow_done or not self.a.captures or not self.a.glow_captures:  # (off by default: the glow is the drone
            return                                                                 # shield's, game design; owner 2026-11-01)
        text = " ".join(str(v.get(k) or "") for k in ("scene", "notes", "anomaly_desc", "problem", "enemy_desc"))
        if not (self.GLOW_WORDS.search(text) and self.ENEMY_WORDS.search(text)):
            return
        try:
            with Image.open(path) as im:
                g = im.convert("L")
                dark = ImageStat.Stat(g.crop((0, 0, g.width, g.height * 3 // 4))).mean[0] < 60
        except OSError:
            return
        if not dark:
            return
        self.glow_done = True
        self.game.capture(4, shot=True)
        self.cue("capture_glow", shot=path.name, text=text[:200])
        self.log(f"glowing enemy in a dark scene ({path.name}): RSX capture of 4 frames requested")

    BURN_WORDS = re.compile(r"\b(burning|on fire|in flames|aflame|ablaze|set alight|engulfed|smou?ldering|"
                            r"orange[- ]glow\w*|glow\w* orange|charred)\b", re.I)
    NEGATION = re.compile(r"\b(no|not|never|without|none|nor|yet to)\b", re.I)

    def boss_capture(self, img) -> None:
        """One "capture=4:shot" a run, right at the quick look, when a saturated orange-yellow area covers over 20 % of
        the frame above the HUD at a new_york_terraformer CORE_ROOM checkpoint (main session / owner, 2026-11-02:
        sv_new_york_terraformer_20 00059, a blocky fireball that is likely the boss's overheating armour at point-blank
        range, measured 0.35; fire, explosions and shielded Chimera elsewhere 0.08 or less; the visual report's own
        capture came ~6 s late)."""
        if self.boss_done or not self.a.captures or self.a.level != "new_york_terraformer"                 or "CORE_ROOM" not in (self.a.checkpoint or ""):
            return
        a = np.asarray(img.convert("RGB").resize((160, 90)), dtype=np.int16)[: 90 * 3 // 4]
        r, g, b = a[..., 0], a[..., 1], a[..., 2]
        frac = float(((r > 200) & (g > 60) & (g < 235) & (b < 110) & (r - b > 120)).mean())
        if frac < 0.2:
            return
        self.boss_done = True
        self.game.capture(4, shot=True)
        # (the look that fired, kept: the capture's own screenshot shows the striped live output of the recording;
        # cv_new_york_terraformer_22)
        self.shot_n += 1
        img.save(self.shots / f"{self.shot_n:05d}_boss.png")
        self.cue("capture_boss", frac=round(frac, 3), shot=f"{self.shot_n:05d}_boss.png")
        self.log(f"large orange-yellow area ({100 * frac:.0f} % of the frame) in the core room: RSX capture of 4 frames requested")

    def burn_capture(self, path: Path, v: dict) -> None:
        """One "capture=4:shot" a run when the vision model's look names a burning (or orange-glowing) enemy
        (investigations item 18, main session 2026-11-02: enemies set on fire by a molotov glow but show no flames;
        the owner's recording during sv_new_york_approach_04). On whenever the run takes captures."""
        if self.burn_done or not self.a.captures:
            return
        # (one sentence must name both, without a negation: sv_new_york_approach_15's notes had "a bright orange glow on
        # the horizon" and "has not yet encountered an objective or enemy", and the capture went to an empty frame)
        text = " ".join(str(v.get(k) or "") for k in ("scene", "notes", "anomaly_desc", "problem", "enemy_desc")
                        if str(v.get(k) or "").strip().lower() not in ("none", "n/a", "null"))
        if not any(self.BURN_WORDS.search(s) and self.ENEMY_WORDS.search(s) and not self.NEGATION.search(s)
                   for s in re.split(r"(?<=[.!?;])\s+", text)):
            return
        self.burn_done = True
        self.game.capture(4, shot=True)
        self.cue("capture_burn", shot=path.name, text=text[:200])
        self.log(f"burning enemy ({path.name}): RSX capture of 4 frames requested (item 18)")

    @staticmethod
    def cryo_equipped(path: Path) -> bool:
        """The HUD's ammo box shows the Cryogun's snowflake (a 1280 x 720 shot; template from
        sw_mine_town_approach_13: 1.0 with the Cryogun, at most 0.74 without on 5 runs)."""
        if not CRYO_TEMPLATE.exists():
            return False
        try:
            im = Image.open(path).convert("L")
        except OSError:
            return False
        if im.size != (1280, 720):
            return False
        c = np.asarray(im.crop((1208, 677, 1230, 701)), dtype=np.float32)
        c = (c - c.mean()) / (c.std() + 1e-3)
        return float((c * np.load(CRYO_TEMPLATE)).mean()) > 0.9

    @staticmethod
    def fade(path: Path) -> bool:
        """A fade between cinematic shots, at a load or after a death: nearly the whole frame dark and no gameplay
        HUD (sw_mine_town_approach_00: dark blue, the cinematic's title two shots before; _27: a loading tip on black).
        Lost lighting in play keeps the HUD."""
        try:
            img = Image.open(path)
        except OSError:
            return False
        g = np.asarray(img.convert("L").resize((320, 180)), dtype=np.float32)
        # (dark over 95 % of the frame, not a low std: a loading tip's text box over black, sw_mine_town_approach_27)
        return g.mean() < 12 and float((g < 16).mean()) >= 0.95 and hud.score(img) < hud.THRESHOLD

    SELF_CLEARED = re.compile(r"\b(not an? (colou?r |rendering |visual |graphical )?(fault|error|glitch|artifact|bug)|"
                              r"known (in-game |game )?effect|(is|are|looks?) (normal|expected|intended)|"
                              r"the game's (own|normal|intended) (look|effect|lighting|style))\b", re.I)

    def check_visual(self, path: Path, v: dict, why: str) -> dict:
        """A flagged rendering fault: confirmed on the full-size picture, then filed."""
        if self.game.capture_busy():  # (the shot may show a frame being recorded: striped, not the game's picture)
            return v
        if v["anomaly"] and v["severity"] >= 2 and self.fade(path):
            self.log(f"visual flag not filed (a fade: near-uniform dark frame without the HUD): {v.get('anomaly_desc')}")
            return v
        if v["anomaly"] and v["severity"] >= 2:
            self.dark_shape_capture(path, v, why)
            # (the neutral multiple choice decides: leading questions confirm anything)
            c = self.observer.classify(path)
            if c:
                self.cue("look", shot=path.name, why="classify at full size", state="classified " + c["choice"],
                         anomaly=bool(c["fault"]), severity=3 if c["fault"] else 0, anomaly_desc=c["fault"], notes=c.get("why", ""),
                         _seconds=c.get("_seconds"), _size=c.get("_size"), _raw=c.get("_raw"))
            if not c or not c["fault"] or c["confidence"] < 0.7 or self.counts["visual"] >= 8:
                self.log(f"visual flag not filed (classified {c['choice'] if c else '-'}): {v.get('anomaly_desc')}")
                return v
            # (the classifier picked a fault but its own reason says otherwise: cv_new_york_approach_24 filed "glowing
            # yellow Chimera shields ..., which is a known in-game effect in Resistance 3, not a color fault")
            if self.SELF_CLEARED.search(c.get("why", "")):
                self.log(f"visual flag not filed (the classifier's reason calls it normal): {c.get('why', '')[:160]}")
                return v
            self.counts["visual"] += 1
            v = dict(v, anomaly=True, severity=3, anomaly_desc=f"{c['fault']}: {c.get('why', '')}", classified=c)
            key = c["fault"]  # (one report per fault type and run)
            if self.file_report("visual", key, f"visual: {v.get('anomaly_desc', '')}",
                                 f"The observer flagged this screenshot ({why}). Scene: {v.get('scene', '')}.",
                                 screenshot=path, capture_dir=self.capture_dir, verdict=v, events=self.recent[-20:]):
                self.log(f"visual report: {v.get('anomaly_desc')}")
                if self.a.captures:
                    self.game.capture()
        return v

    def live_after(self) -> None:
        """--live-after "MARKER|START-END/STEP|ITEM": once the game log shows MARKER (e.g. a movie's file name), the
        live ITEM at START, START+STEP, ... END seconds after it; ITEM "shot" is a screenshot named after its time
        (shots/after_<s>.png), anything else goes as it is (capture=2:shot). For a frame a run showed at a known time
        in a movie or a scripted scene (INVESTIGATIONS item 7, the train intro's colour blotches)."""
        marker, span, item = self.a.live_after.split("|", 2)
        a, _, step = span.partition("/")
        start, _, stop = a.partition("-")
        start, stop, step = float(start), float(stop or start), float(step or 1)
        log, pos, t0 = self.dir / "game.err.log", 0, None
        while t0 is None and self.game.alive():
            try:
                with open(log, "rb") as f:
                    f.seek(pos)
                    data = f.read()
                cut = data.rfind(b"\n") + 1
                pos += cut
                if marker.encode() in data[:cut]:
                    t0 = time.time()
            except OSError:
                pass
            time.sleep(0.05)
        if t0 is None:
            return
        self.cue("live_after", marker=marker, start=start, stop=stop, step=step, item=item)
        self.log(f"live_after: {marker} seen; {item} from {start} to {stop} s every {step} s")
        n = 0
        while start + n * step <= stop + 1e-6 and self.game.alive():
            at = start + n * step
            n += 1
            time.sleep(max(0.0, t0 + at - time.time()))
            if item == "shot":
                self.game.send(f"shot={self.shots / f'after_{at:07.2f}.png'}")
            else:
                self.game.send(item)
            self.cue("live_after_item", at=round(at, 2), item=item, late_ms=round((time.time() - t0 - at) * 1000))

    def take_control(self, take: bool, why: str = "operator") -> None:
        """The owner plays: the headless game's window is shown (runtime live command "window=show": created on the
        first show, the keyboard and mouse work while it has focus, a controller always) and the bot pauses as in
        manual mode, its checks still running; yielding hides the window and the bot drives again. The run does not
        end while the owner has control (and goes on at least 60 s after)."""
        if take == self.control:
            return
        self.control = take
        self.manual = take
        if take:
            self.control_t = time.time()
        else:
            self.counts["control_s"] += round(time.time() - self.control_t)
        # (the live view at CONTROL_FPS while the owner plays: training snapshots, owner; the run's own rate after)
        self.game.window(take, self.feed_rate())
        if take and self.a.feed_fps > 0:
            threading.Thread(target=self.control_snapshots, name="snapshots", daemon=True).start()
        self.cue("control", taken=take, why=why)
        self.cue("mode", manual=self.manual)
        self.log(f"control {'taken by the owner: window shown, bot paused' if take else 'yielded: window hidden, bot drives'} ({why})")

    def feed_rate(self) -> float:
        """The live view's rate now: the cockpit's video rate when set, CONTROL_FPS while the owner has control, else
        the run's --feed-fps."""
        return self.video or (CONTROL_FPS if self.control else self.a.feed_fps)

    def set_video(self, fps: float) -> None:
        """The cockpit's video rate: the live view at fps frames a second (runtime "feed=") instead of the run's rate
        (0: back to it). Each frame is read back from the GPU and scaled on the CPU: a rate above the run's own is
        refused in --measure runs (frame-rate measurements) unless --allow-video."""
        if fps and self.a.feed_fps <= 0:
            self.log("video: this run has no live view (--feed-fps 0)")
            return
        if fps > self.a.feed_fps and self.a.measure and not self.a.allow_video:
            self.log(f"video refused: --measure run (the live view's readback at {fps:g} a second would change the frame times measured)")
            self.cue("video", on=False, fps=self.feed_rate(), refused="measure")
            return
        self.video = fps
        self.game.feed(self.feed_rate())
        self.game.send("")
        self.cue("video", on=bool(fps), fps=self.feed_rate())
        self.log(f"video {'on' if fps else 'off'}: live view at {self.feed_rate():g} frames a second")

    def control_snapshots(self) -> None:
        """While the owner has control (a thread of its own): every new live-view frame, CONTROL_FPS a second (the
        runtime's "feed=" during control), at 320 x 180 with the pad state the game read, as a recording
        (gamedata/recordings/ctl_<run>: frames, index.jsonl as record.py writes; the run's pad.txt goes along at the
        end) for fine-tuning the bot model (autotrain.py, owner)."""
        feed, last, last_t = self.dir / "feed.bmp", 0, 0.0
        (self.ctl_dir / "frames").mkdir(parents=True, exist_ok=True)
        with open(self.ctl_dir / "index.jsonl", "a", encoding="utf-8") as f:
            while self.control and self.game.alive():
                self.pad_follow.poll()
                try:
                    mt = feed.stat().st_mtime_ns
                except OSError:
                    mt = last
                if mt == last or time.time() - last_t < 0.9 / CONTROL_FPS:  # (video on: still CONTROL_FPS snapshots)
                    time.sleep(0.01)
                    continue
                try:
                    with Image.open(io.BytesIO(feed.read_bytes())) as im:  # (read at once: an open file blocks the game's rename)
                        img = im.convert("RGB").resize((320, 180), Image.BILINEAR)
                except (OSError, ValueError):  # (being replaced: the next poll gets it)
                    time.sleep(0.01)
                    continue
                last, last_t = mt, time.time()
                self.ctl_n += 1
                img.save(self.ctl_dir / "frames" / f"{self.ctl_n:06d}.jpg", quality=90)
                f.write(json.dumps({"n": self.ctl_n, "t": round(time.time(), 3), "hud": round(hud.score(img), 3),
                                    "pad": self.pad_follow.state}) + "\n")
                if self.ctl_n % 100 == 0:
                    f.flush()

    def play(self) -> None:
        end = time.time() + self.a.minutes * 60
        action, n = None, 0
        restart_done = not self.a.restart_at
        if self.a.idle:  # (no input once in the level: whether something happens without the bot, item 6's clock question)
            self.manual = True
            self.log("idle: no presses, screenshots or captures from the bot in the level")
        while (time.time() < end or self.control) and self.game.alive() and not self.stop_req:
            if self.control:
                end = max(end, time.time() + 60)
                if self.game.window_closed:  # (the owner closed the window: the runtime hid it; the bot takes over)
                    self.game.window_closed = False
                    self.take_control(False, "window closed")
            gain = self.pump()
            self.process_quick()
            self.commands()
            if self.manual:  # (the operator drives from the cockpit, menu goals wait; supervision still looks)
                time.sleep(0.5)
                if self.observer and time.time() - self.sup_t >= self.a.supervise and self.draws() > 300:
                    p = self.shot()
                    if p:
                        self.supervise(p, "manual mode", steer=False)
                continue
            if not restart_done and time.time() - getattr(self, "reached_t", time.time()) >= self.a.restart_at:
                # (--restart-at: the checkpoint restarted from the pause menu, not by a death: INVESTIGATIONS item 8)
                restart_done = True
                self.menu_goal = ("restart the current checkpoint: in gameplay press start for the pause menu, choose "
                                  "'Restart Checkpoint' (or Restart / Retry), answer YES if asked (move the highlight to YES "
                                  "first); once the loading screen shows, press none")
                self.goal_until, self.goal_left_game = time.time() + 120, False
                self.game.send("0:start")
                self.cue("command", cmd="restart_checkpoint", arg=str(self.a.restart_at))
                self.log(f"restart test: pause menu -> Restart Checkpoint ({self.a.restart_at:g} s in the level)")
            if self.menu_goal:
                self.goal_step()
                action = None
                continue
            if time.time() - self.last_stats_t > 30:
                # (first the events the bot did not read while it was busy: sv_penn_prison_arena_17's intel page kept it in
                # menu steps for 45 s, its stats events stayed unread and a running game was taken for hung and stopped)
                self.pump()
            if time.time() - self.last_stats_t > 30:
                self.igpm_t = 0
                self.igpm_check()
                if self.igpm:  # (the hang is the igPm stop's: already filed as igpm_stop)
                    self.log("hang: no frames for 30 s (igpm_stop)")
                    break
                tail = self.game.log_tail(400)
                fatal = next((l for l in tail.splitlines() if l.startswith("[fatal]")), "")
                if fatal:  # (the game hit a fatal error and stopped flipping without exiting: a crash with its stack,
                    #       not a hang; sw_mine_town_approach_15, guest read of 0x44)
                    i = tail.find(fatal)
                    self.file_report("crash", fatal[8:60], f"game crash: {fatal[8:]}", "The game stopped flipping after a fatal "
                                     "error; the crash report with registers and the host / guest stack is below.",
                                     events=self.recent, log_tail=tail[i:i + 6000])
                    self.log(f"crash: {fatal}")
                    break
                self.file_report("hang", "stats", "no frames for 30 s", "The game stopped flipping (no stats events).",
                                  events=self.recent, log_tail=self.game.log_tail(60))
                self.log("hang: no frames for 30 s")
                if self.a.captures:
                    self.game.capture()
                break
            if action:
                self.explorer.credit(action, gain)
            if not self.gameplay_now():  # loading screen, movie, menu: wait, and every ~16 s see whether a button helps
                time.sleep(2)
                n += 1
                if n % 8 == 0:
                    self.menu_step("not in gameplay")
                action = None
                continue
            path = self.shot()
            seen = self.explorer.see(path, action) if path else {"novelty": 0, "stuck": False}
            n += 1
            if gain > 0 or seen["novelty"] >= 0.3:
                self.last_progress = time.time()
            idle = time.time() - self.last_progress
            if path and self.observer and idle > self.a.help_after:
                self.ask_help(path, idle)
                action = None
                continue
            if path and self.observer and (time.time() - self.sup_t >= self.a.supervise or seen["stuck"]):
                if self.supervise(path, "bot stuck" if seen["stuck"] else "periodic"):
                    action = None
                    continue
            if self.explorer.phase(time.time()):
                self.cue("explore", mode=self.explorer.mode, seconds=round(self.explorer.mode_until - time.time()))
                self.log(f"exploration: {self.explorer.mode} for {self.explorer.mode_until - time.time():.0f} s")
            # (the objective or a companion the explorer is following goes before the policy's burst; its obstacle
            # detours, lit areas and passages do not: in sv_new_york_approach_14's cluttered rooms they kept the queue
            # busy and NitroGen drove 56 ticks in 8 min, against 400-1,100 elsewhere. Such a queue is dropped when the
            # policy drives, so no stale detour runs after it)
            following = self.explorer.queue and self.explorer.queue_kind in ("goal", "companion")
            if self.policy and not self.policy_rest and not following and self.policy_burst():
                if self.explorer.queue_kind in ("obstacle", "light", "light_next", "passage"):
                    self.explorer.queue, self.explorer.queue_kind = [], ""
                action = None
                continue
            self.policy_rest = False
            action = self.explorer.choose(seen["stuck"])
            items, dur = self.explorer.items(action)
            self.cue("action", action=action, reason=self.explorer.reason, items=items, novelty=round(seen["novelty"], 2),
                     stuck=seen["stuck"], gain=round(gain, 2))
            self.game.send(items)
            self.done = (self.done + [action])[-12:]
            time.sleep(dur)

    def policy_burst(self, seconds: float = 2.0) -> bool:
        """The trained policy drives for up to `seconds`, one decision per new live-view frame (8 a second):
        sticks and buttons held until the next. Two unsure ticks in a row (movement confidence below
        policy.CONF_MOVE) hand back to the explorer; True when it drove at all."""
        feed, last, ticks, unsure, conf_sum, presses, still, ms = self.dir / "feed.bmp", 0, 0, 0, 0.0, 0, 0, []
        end = time.time() + seconds
        while time.time() < end and self.game.alive():
            self.process_quick()
            try:
                mt = feed.stat().st_mtime_ns
            except OSError:
                break
            if mt == last or self.game.capture_busy():
                time.sleep(0.02)
                continue
            last = mt
            try:
                with Image.open(io.BytesIO(feed.read_bytes())) as im:  # (read at once: an open file blocks the game's rename)
                    img = im.convert("RGB")
            except (OSError, ValueError):
                continue
            d = self.policy.decide(img)
            if d is None:
                continue
            if not d["confident"]:
                unsure += 1
                if unsure >= 2:
                    break
                continue
            unsure = 0
            items = self.policy.items(d)
            if items:
                self.game.send(items)
            ticks += 1
            still += d["sticks"]["lx"] == 128 and d["sticks"]["ly"] == 128
            conf_sum += d["move_conf"]
            if "ms" in d:  # (NitroGen: GPU time per prediction)
                ms.append(d["ms"])
            presses += len(d["buttons"])
        if ticks:
            self.counts["policy_ticks"] += ticks
            # (mostly standing still: the model is often sure about "no movement"; the explorer moves on once)
            self.policy_rest = still > 0.7 * ticks
            self.cue("policy", ticks=ticks, conf=round(conf_sum / ticks, 2), buttons=presses, still=still, handed_back=unsure >= 2,
                     **({"ms_median": float(np.median(ms)), "ms_max": max(ms)} if ms else {}))
            self.done = (self.done + ["policy"])[-12:]
        else:
            self.counts["policy_unsure"] += 1
        return ticks > 0

    def supervise(self, path: Path, why: str, steer: bool = True) -> bool:
        """The vision model compares the frame of the last supervision with this one, given the bot's
        actions in between: rendering faults (filed as before) and whether the bot plays well. If
        it does not, the model's corrective plan runs now (True)."""
        if self.game.capture_busy():  # (a recorded frame's live output is striped: not judged)
            return False
        prev, prev_t = self.sup_prev, self.sup_t
        self.sup_prev, self.sup_t = path, time.time()
        if not prev:
            return False
        done = self.done[self.sup_mark:] if self.sup_mark <= len(self.done) else self.done
        self.sup_mark = len(self.done)
        p = self.explorer.pitch
        state = ("the bot thinks it is stuck" if self.explorer.still >= 3 else "exploring") + \
            f"; estimated aim: {'level' if not p else ('up' if p > 0 else 'down')} ({p:+d} look steps)"
        sim = similarity(thumb(prev), thumb(path))
        v = self.observer.supervise(prev, path, time.time() - prev_t, done, state, list(ACTIONS), self.instruction)
        if not v:
            err = self.observer.last_error if self.observer else ""
            self.cue("look_failed", shot=path.name, why="supervise", error=err)
            self.sup_failed += 1
            if self.sup_failed == 4:  # (a run must never pass blind again: sw_stlouisambush_01_00, 37 looks HTTP 400)
                self.cue("alarm", what="blind", count=self.sup_failed, error=err)
                self.file_report("blind", "supervise", "vision model: 4 supervision looks failed in a row",
                                 f"The run is not seeing its frames: no fault verdicts, no steering.\n\nLast error: {err}",
                                 log_tail=self.game.log_tail(20))
            return False
        self.sup_failed = 0
        used = sum((v.get("_tokens") or {}).get(k, 0) for k in ("prompt_tokens", "completion_tokens"))
        if used >= self.slot_tokens and not self.reports.seen & {("blind", "capped")}:  # (replies cut at the context end)
            self.cue("alarm", what="blind", count=0, error=f"supervision used {used} tokens, the whole slot")
            self.file_report("blind", "capped", f"vision model: supervision replies cut at the context end ({used} tokens)",
                             "The prompt fills the model's context slot: replies lose their later fields (steering) or "
                             "the request fails. Shorten KNOWN_NORMAL or raise -c in observer.py.")
        self.cue("look", **dict(v, shot=path.name, prev=prev.name, why=f"supervise ({why})",
                                hint=("steer: " + ", ".join(v["plan"])) if not v["bot_ok"] and v["plan"] else "bot ok"))
        self.states[v["state"]] += 1
        self.check_visual(path, v, f"supervision, {why}")
        self.cryo_capture(path)
        self.glow_capture(path, v)
        self.burn_capture(path, v)
        if v["state"] in ("pause", "menu", "dead") and steer:
            # (not while the owner or the operator drives: sw_penn_prison_arena_24's owner paused the game and the bot
            # pressed cross to close the pause menu, 3 times)
            self.menu_step(f"supervisor saw {v['state']} during play")
            return True
        if not steer:
            return False
        # The same scene for two supervisions in a row (or the model calls the bot stuck twice):
        # a drastic change of direction, stronger each time it happens again.
        st = self.game.state()
        ob = self.objective_bearing(st)
        if ob is not None:
            # (the game-state feed knows the objective: its bearing and distance from the hero, no marker look needed)
            ang, d = ob
            side = "ahead" if abs(ang) < 12 else "right" if ang > 0 else "left"
            g = {"goal": side, "goal_x": 0.5 + max(-0.47, min(0.47, ang / 120)), "distance": f"{d:.0f}m", "source": "state",
                 "ang": ang, "dist": d}
            self.counts["goal_state"] += 1
        else:
            g = self.observer.goal(path)  # (its own question, ~0.6 s: the supervision look never saw the small marker)
        if g["goal"] != "none":
            self.counts["goal_seen"] += 1
        if st.get("pos") and st.get("age", 99) <= HERO_STATE_MAX_AGE:
            # (the game-state feed per supervision: position, facing rows, objectives, and the marker look's side when the
            # state had no objective; the calibration data for the bearing's convention, row 2 forward)
            f = st.get("facing") if isinstance(st.get("facing"), list) and len(st.get("facing")) >= 12 else []
            self.cue("state", pos=st["pos"], row0=f[0:3], row2=f[8:11], objectives=st.get("objective_list", []),
                     goal=g["goal"], goal_x=g["goal_x"], distance=g["distance"], source=g.get("source", "look"), shot=path.name)
        dist = int(re.match(r"\d+", g["distance"]).group()) if re.match(r"\d+", g["distance"]) else None
        closer = dist is not None and self.goal_dist is not None and dist < self.goal_dist
        if dist is not None:
            self.goal_dist = dist
        dark = self.scene_luma(prev) < 4 and self.scene_luma(path) < 4
        moved = self.hero_moved()  # (the game-state feed: metres since the last supervision look, None without it)
        # (two near-black frames always look "the same", also while the bot walks: goal_test1 in the dark pit got a drastic
        # turn every 20 s that undid the turn to the objective marker; a marker getting closer is progress too)
        same = (sim > 0.93 and not dark and not closer) or (not v["bot_ok"] and "stuck" in v.get("problem", "").lower() and not closer)
        if moved is not None:  # (the hero's position decides over the pictures: dark frames, a static view while walking)
            same = moved < 0.5 and not closer
            self.cue("hero_moved", metres=round(moved, 2), same=same)
        self.same_scene = self.same_scene + 1 if same else 0
        if closer or not same:
            self.goal_tries = 0
        # (a visible marker gets two tries before a drastic turn may override it: goal_test2 saw it 10 times, always in
        # the looks that also called the scene stuck, and the drastic turns won every time)
        drastic_now = self.same_scene >= 2 and not (g["goal"] != "none" and self.goal_tries < 2)
        if drastic_now:
            plan = self.explorer.drastic(self.drastic_n)
            self.drastic_n += 1
            self.same_scene = 0
            why = f"hero moved {moved:.1f} m" if moved is not None else f"similarity {sim:.2f}"
            v = dict(v, plan=plan, bot_ok=False, problem=f"same place for 2 looks ({why}): drastic turn #{self.drastic_n}")
        elif not same and self.drastic_n:
            self.drastic_n = max(0, self.drastic_n - 1)
        v = dict(v, goal=g["goal"], goal_x=g["goal_x"])
        if dist is not None and g["goal"] != "none":
            if (self.goal_best is None or dist < self.goal_best - 1 or dist > self.goal_best + 15
                    or time.time() - self.goal_best_t > 4 * GOAL_STALL_S):  # (+15 m: another objective)
                self.goal_best, self.goal_best_t = dist, time.time()  # (a new best, or an old one gone stale: a new objective)
            elif time.time() - self.goal_best_t > GOAL_STALL_S and time.time() >= self.goal_pause_until:
                # (cv_penn_prison_arena_10: 12 <-> 16 m for 5 minutes, the objective beyond a wall; each 16 -> 12 counted as
                # progress and kept the steering on)
                self.goal_pause_until = time.time() + GOAL_PAUSE_S
                self.goal_best_t = self.goal_pause_until
                self.cue("goal_blocked", best=self.goal_best, distance=dist)
                self.log(f"objective not nearer than {self.goal_best} m for {GOAL_STALL_S} s: exploring {GOAL_PAUSE_S} s instead")
        if v["goal"] != "none" and not drastic_now and time.time() >= self.goal_pause_until:
            # (the objective marker on screen goes first: owner, 2026-11-01; the model's own plan waits. After two tries
            # without progress a drastic turn for a stuck scene wins: the marker may be behind a wall the bot walks into)
            if self.explorer.goal(v["goal"], v.get("goal_x"), time.time(), g.get("ang"), g.get("dist")):
                self.counts["goal"] += 1
                self.goal_tries += 1
                self.cue("goal", side=v["goal"], x=v.get("goal_x"), distance=g["distance"], shot=path.name, mode=self.explorer.mode)
                self.log(f"objective marker {v['goal']} (x {v.get('goal_x')}{', ' + g['distance'] if g['distance'] else ''}): heading there")
                self.last_plan = []
                self.last_progress = time.time()
                return True
        if (not drastic_now and moved is not None and moved >= 1.5
                and re.search(r"stuck|not moving", v.get("problem", ""), re.I)):
            # (the model calls the bot stuck while the game says the hero walked 1.5 m or more since the last look: the
            # darkness fooled it, no corrective plan. cv_penn_prison_arena_06 in the dark showers: "stuck in darkness" at
            # nearly every look, and the plans left NitroGen 13 policy ticks in 6 min)
            self.cue("steer_skipped", problem=v.get("problem", ""), moved=round(moved, 1))
            v = dict(v, bot_ok=True)
        if v["bot_ok"] or not v["plan"]:
            self.last_plan = []
            return False
        if v["plan"] == self.last_plan and sim > 0.9:  # (the same advice did not change the scene last time)
            v = dict(v, plan=self.explorer.drastic(self.drastic_n + 1), problem=v.get("problem", "") + "; the same plan did not help: drastic instead")
            self.drastic_n += 1
        self.last_plan = list(v["plan"])
        self.cue("steer", shot=path.name, problem=v.get("problem", ""), plan=v["plan"], notes=v.get("notes", ""))
        self.log(f"steer: {v.get('problem', '')} -> {v['plan']}")
        self.last_progress = time.time()
        self.run_plan(v["plan"], "steer")
        self.sup_mark = len(self.done)
        return True

    def ask_help(self, path: Path, idle: float) -> None:
        """No meaningful event for a while: the vision model gets the screen and the bot's recent
        actions and answers with a short plan of bot actions, which the bot then plays."""
        state = "stuck in place" if self.explorer.still else "moving but seeing nothing new"
        self.log(f"no progress for {idle:.0f} s: asking the vision model for help")
        v = self.observer.help(path, idle, self.done, state, list(ACTIONS), self.instruction)
        self.last_progress = time.time()
        if not v:
            self.cue("look_failed", shot=path.name, why="help", error=self.observer.last_error if self.observer else "")
            plan = ["turn_around", "forward", "forward"]
        else:
            plan = v["plan"] or ["turn_around", "forward"]
            self.cue("help", shot=path.name, idle=round(idle), **v)
            self.log(f"help: {v.get('situation', '')} -> {plan} ({v.get('why', '')})")
        self.run_plan(plan, "help")

    def run_plan(self, plan: list[str], reason: str) -> None:
        """Plays a plan step by step; the operator's commands are read between steps, and a pause
        (or stop, or a menu goal) ends the plan at once."""
        for a in plan:
            self.commands()
            if self.manual or self.stop_req or self.menu_goal:
                self.cue("command", cmd="plan_interrupted", arg=reason)
                return
            items, dur = self.explorer.items(a)
            self.cue("action", action=a, reason=reason, items=items, novelty=0, stuck=False, gain=0)
            self.game.send(items)
            self.done = (self.done + [a])[-12:]
            time.sleep(dur)
            self.pump()

    def summary(self, code) -> None:
        # (a window holding a captured frame is capture time, as in digest.py: cv_penn_prison_arena_12's min 7.3 was
        # its two 2.3 s capture frames)
        fps, prev, cap_windows = [], 0, 0
        for s in self.stats:
            flip = s.get("flip", 0)
            if any(prev - 1 <= f <= flip + 1 for f in self.game.cap_frames):
                cap_windows += 1
            elif s.get("draws", 0) > 300:
                fps.append(s.get("fps", 0))
            prev = flip
        lines = [f"# Autoplay run {self.tag}", "",
                 f"- game exit: {code if code is not None else 'stopped by the bot'}",
                 f"- gameplay intervals: {len(fps)}; fps median {sorted(fps)[len(fps) // 2] if fps else 0:.1f}, "
                 f"min {min(fps) if fps else 0:.1f}" + (f" ({cap_windows} capture windows left out)" if cap_windows else ""),
                 f"- new SPU code (interpreted LS addresses): {len(self.spu_new)}",
                 f"- pipeline states built during play: {self.pso_new}",
                 f"- runtime alarms: {dict(self.counts)}",
                 f"- screens seen by the observer: {dict(self.states)}",
                 f"- reports filed: {len(self.reports.filed)}", ""]
        lines += [f"  - `{p.name}`" for p in self.reports.filed]
        if self.spu_new:
            (self.dir / "spu_new.json").write_text(json.dumps(list(self.spu_new.values()), indent=0), encoding="utf-8")
            per_spu = Counter(e.get("spu") for e in self.spu_new.values())
            lines += ["", "## SPU addresses without compiled code", "", f"Per SPU: {dict(per_spu)}; all in `spu_new.json`."]
        lines += self.shader_summary()
        if self.spu_interp:
            (self.dir / "spu_interp.json").write_text(json.dumps(self.spu_interp, indent=0), encoding="utf-8")
            lines += ["", "## Interpreted SPU share (highest ~10 s window per SPU)", ""]
            lines += [f"- {spu}: {e.get('interp_pct', 0):.2f} % of {e.get('minstr')} M" for spu, e in sorted(self.spu_interp.items())]
        lines += ["", "## Actions", "", "```json", json.dumps(self.explorer.summary(), indent=1), "```"]
        (self.dir / "summary.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
        self.log(f"summary: {self.dir / 'summary.md'}")

    def shader_summary(self) -> list[str]:
        """Shaders and pipeline states this run met first (recorded in the bot's pipeline inventory)
        and those the owner's inventory (userdata, what the startup precompile builds) lacks:
        shaders_new.json, forwarded for the precompile list (inventory.py merge)."""
        mine = self.user / "shadercache" / "pipelines.bin"
        owner = ROOT / "userdata" / "shadercache" / "pipelines.bin"
        try:
            _, recs = inventory.read(mine, getattr(self, "inv_start", 0) or 12)
            new = inventory.summary(recs)
            lacking = inventory.missing(mine, owner)
            keys = {r[1] for r in lacking}
        except (OSError, SystemExit) as e:
            return ["", f"Shader inventory not read: {e}"]
        info = {"new_this_run": new, "keys_new_this_run": [f"{chr(k)}:{key:016x}" for k, key, _, _ in recs],
                "new_this_run_not_in_owner": sum(1 for r in recs if r[1] in keys),
                "bot_not_in_owner": inventory.summary(lacking), "compiled_in_play": self.pso_new,
                "draws_skipped_compiling": self.counts.get("render_skip", 0),
                "bot_inventory": str(mine), "owner_inventory": str(owner)}
        (self.dir / "shaders_new.json").write_text(json.dumps(info, indent=1), encoding="utf-8")
        return ["", "## Shaders", "",
                f"- met first in this run (bot inventory): {new}; {info['new_this_run_not_in_owner']} of them not in the owner's",
                f"- the bot's inventory has, the owner's precompile inventory lacks: {info['bot_not_in_owner']}",
                f"- pipeline states compiled during play: {self.pso_new}; renderer skip alarms: {info['draws_skipped_compiling']}"]

    def start_cockpit(self) -> None:
        """The cockpit page (cockpit.py) on 127.0.0.1:8765, unless one is already listening; it
        keeps running after the run so the session can be looked at (close it when done)."""
        import socket
        import subprocess
        import sys
        import webbrowser
        with socket.socket() as s:
            busy = s.connect_ex(("127.0.0.1", 8765)) == 0
        if not busy:
            subprocess.Popen([sys.executable, str(Path(__file__).with_name("cockpit.py"))],
                             creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS | subprocess.CREATE_NEW_PROCESS_GROUP)
            time.sleep(1.5)
        url = f"http://127.0.0.1:8765/?run={self.tag}"
        self.log(f"cockpit: {url}")
        webbrowser.open(url)

    def main(self) -> int:
        exe = game.EXE
        build = time.strftime("%Y-%m-%d %H:%M", time.localtime(exe.stat().st_mtime)) if exe.exists() else "?"
        if exe.name != "rfom.exe":
            build += f" ({exe.name})"
        (self.dir / "run.json").write_text(json.dumps({"tag": self.tag, "started": time.time(), "visible": self.a.visible, "build": build,
                                                       "minutes": self.a.minutes, "llm": not self.a.no_llm,
                                                       "args": vars(self.a)}, default=str), encoding="utf-8")
        self.cue("run", state="starting", tag=self.tag, visible=self.a.visible)
        if self.a.cockpit:
            self.start_cockpit()
        # (every run starts from the owner's saves (264 KB): sw_penn_prison_arena_24's owner play saved its progress into
        # userdata_autoplay, and with that save the campaign menu had no Continue: the next runs never left the menu)
        prepare_user(self.user, not self.a.keep_saves, self.a.level, self.a.checkpoint)
        inv = self.user / "shadercache" / "pipelines.bin"
        self.inv_start = inv.stat().st_size if inv.exists() else 0  # (what this run adds starts here)
        if self.a.level:
            self.log(f"starting at level {self.a.level}" + (f", checkpoint {self.a.checkpoint}" if self.a.checkpoint else ""))
        if self.observer:
            self.log("starting the vision model")
            if not self.observer.start():
                self.log("vision model did not start: running without it")
                self.observer = None
        self.slot_tokens = self.observer.slot_tokens() if self.observer else SLOT_TOKENS
        if self.observer and self.slot_tokens < SLOT_TOKENS:  # (an older server with a smaller context was reused)
            self.log(f"vision model server has {self.slot_tokens} tokens a slot, observer.py asks for {SLOT_TOKENS}: restart it")
        self.log(f"starting the game ({'visible' if self.a.visible else 'headless'}), run {self.tag}")
        self.game.start()
        self.game_t0 = time.time()
        if self.observer and self.a.quick_every > 0:
            threading.Thread(target=self.watcher, name="watcher", daemon=True).start()
        if self.a.live_after:
            threading.Thread(target=self.live_after, name="live_after", daemon=True).start()
        code = None
        try:
            if self.boot():
                self.play()
            else:
                self.file_report("boot", "continue", "did not reach gameplay", "Continue did not reach a level in 5 minutes.",
                                  screenshot=self.shot("boot"), events=self.recent, log_tail=self.game.log_tail(60))
            code = self.game.exit_code()
            if code is not None and code != 0:
                self.pump()
                self.file_report("crash", str(code), f"game exited with code {code}", "The game process ended during the run.",
                                  events=self.recent, log_tail=self.game.log_tail(80))
        finally:
            self.watch_stop.set()
            self.game.stop()
            if self.observer:
                self.observer.stop()
        self.summary(code)
        self.cue("run", state="ended", exit=code)
        if self.ctl_n:  # (the owner played: the run's pad record goes with the snapshots; maybe a fine-tune now)
            try:
                shutil.copy2(self.dir / "pad.txt", self.ctl_dir / "pad.txt")
            except OSError as e:
                self.log(f"owner snapshots: pad record not copied ({e})")
            self.log(f"owner snapshots: {self.ctl_n} in {self.ctl_dir.name}")
            autotrain.maybe_start(self.log)
        if self.restart_to is not None:
            self.restart(*self.restart_to)
        return 0

    def restart(self, level: str, checkpoint: str) -> None:
        """A new bot run at a level (the cockpit's level list), with this run's options; started
        after this one has stopped its game and model server, as a process of its own."""
        import subprocess
        import sys
        args = [sys.executable, str(Path(__file__).resolve())]
        skip = {"tag", "level", "checkpoint", "cockpit", "fresh_saves"}
        for k, v in vars(self.a).items():
            if k in skip or v in (False, None, "", []) or (k == "env" and not v):
                continue
            flag = "--" + k.replace("_", "-")
            if v is True:
                args.append(flag)
            elif isinstance(v, list):
                for x in v:
                    args += [flag, str(x)]
            else:
                args += [flag, str(v)]
        if level:
            args += ["--level", level] + (["--checkpoint", checkpoint] if checkpoint else [])
        self.log("restarting at " + (f"{level} {checkpoint}".strip() or "the save's checkpoint") + ": " + " ".join(args[2:]))
        subprocess.Popen(args, cwd=ROOT, creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS | subprocess.CREATE_NEW_PROCESS_GROUP
                         | subprocess.DETACHED_PROCESS, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--minutes", type=float, default=20)
    p.add_argument("--visible", action="store_true", help="a window you can watch (default: headless)")
    p.add_argument("--sound", action="store_true", help="sound on (default: muted)")
    p.add_argument("--fps", type=int, default=0, help="RFOM_FPS (e.g. 60)")
    p.add_argument("--scale", type=int, default=0, help="RFOM_RES_SCALE (3 = 4K)")
    p.add_argument("--no-llm", action="store_true", help="without the vision model")
    p.add_argument("--restart-at", type=float, default=0, help="seconds into the level: restart the checkpoint from the "
                   "pause menu (a restart without a death)")
    p.add_argument("--idle", action="store_true", help="in the level send nothing (manual mode; with --no-llm no screenshots "
                   "either): what the game does on its own")
    p.add_argument("--survey", action="store_true", help="RFOM_SPU_SURVEY into gamedata\\spu_survey_<run>")
    p.add_argument("--profile-below", type=float, default=0, help="a 30 s RFOM_PROFILE window when a 5-s gameplay window's fps "
                   "drops under this (0 = off; not in the 12 s after a load, nor on a capture)")
    p.add_argument("--profile-count", type=int, default=1, help="profiler windows a run at most (--profile-below)")
    p.add_argument("--capture-below", type=float, default=0, help="one RSX capture when gameplay fps drops under this (0 = off)")
    p.add_argument("--ls-dump", action="store_true", help="RFOM_SPU_LS_DUMP into <run>/lsdump (SPU faults and stops)")
    p.add_argument("--fresh-saves", action="store_true", help="(the default now; kept for old command lines)")
    p.add_argument("--keep-saves", action="store_true", help="keep userdata_autoplay's saves from the last run instead of copying "
                   "the owner's in again")
    p.add_argument("--captures", type=int, default=4, help="RSX captures on events (0 = none)")
    p.add_argument("--tag", default="")
    p.add_argument("--level", default="", help="start at this level (RFOM_START_LEVEL; names: tools/autoplay/levels.py)")
    p.add_argument("--checkpoint", default="", help="with --level: start at this checkpoint (RFOM_START_CHECKPOINT)")
    p.add_argument("--bright-captures", action="store_true", help="capture near-white frames (off until the owner's check H is answered)")
    p.add_argument("--measure", action="store_true", help="frame-rate runs: the cockpit's video rate above the run's own is refused (its readback changes the frame times)")
    p.add_argument("--allow-video", action="store_true", help="--measure without measuring: the cockpit's video switch works")
    p.add_argument("--glow-captures", action="store_true", help="capture=4:shot once a run of a glowing enemy in a dark scene "
                   "(off: the owner found the glow to be the drone shield's, game design)")
    p.add_argument("--live-after", default="", help="\"MARKER|START-END/STEP|ITEM\": once the game log shows MARKER, the live "
                   "ITEM at those seconds after it (\"shot\": a screenshot named after its time; else as given, e.g. capture=2:shot)")
    p.add_argument("--capture-at", default="", help="flips to capture, comma-separated (the launcher's --rsx-capture-at): a "
                   "frame a run showed a fault or hitch at, captured on a repeat run")
    p.add_argument("--policy", default="", help="a trained policy (gamedata/models/policy_*.pt): drives at 8 Hz when confident; "
                   "\"nitrogen[:<ng.pt>]\": NVIDIA's NitroGen drives (policy_nitrogen.py)")
    p.add_argument("--instruct", default="", help="an operator instruction for the model from the start (as the cockpit's instruct)")
    p.add_argument("--supervise", type=float, default=5, help="seconds between supervision looks (two frames at the game's native 1280x720) in gameplay")
    p.add_argument("--quick-every", type=float, default=1.0, help="seconds between quick looks at the live frames (0 = off)")
    p.add_argument("--help-after", type=float, default=25, help="seconds without a meaningful event before the bot asks the model for help")
    p.add_argument("--feed-fps", type=float, default=8, help="live view frames per second for the cockpit (0 = off)")
    p.add_argument("--cockpit", action="store_true", help="start the cockpit page (cockpit.py) and open it")
    p.add_argument("--env", action="append", default=[], help="KEY=VALUE for the game (A/B switches), repeatable")
    p.add_argument("--god", action="store_true", help="RFOM_GOD=1 and RFOM_INFINITE_AMMO=1 (the game's own cheat switches)")
    return Run(p.parse_args()).main()


if __name__ == "__main__":
    raise SystemExit(main())

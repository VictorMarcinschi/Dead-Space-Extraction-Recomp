"""The automated player: macro-actions on the PS3 pad (RFOM_PAD_LIVE syntax), picked by a small
bandit that favours what recently led to something new (SPU code the recompiled set lacks, new
pipeline states, new-looking places), plus stuck handling from screenshot similarity and the
observer's hint. It does not learn to play well; it tries to reach and exercise as much as it can.
"""
import math
import random
import time

import numpy as np
from PIL import Image

# name -> RFOM_PAD_LIVE items (times in seconds from when the game reads them), duration
ACTIONS = {
    "forward":      ("0-2.5:lup", 2.6),
    "forward_look": ("0-2.5:lup,0.4-1.0:rx={rx}", 2.6),
    "sprint":       ("0:l3,0-3:lup", 3.1),
    "strafe_left":  ("0-1.5:lleft", 1.6),
    "strafe_right": ("0-1.5:lright", 1.6),
    "back":         ("0-1.2:ldown", 1.3),
    "turn_left":    ("0-0.6:rleft", 0.7),
    "turn_right":   ("0-0.6:rright", 0.7),
    "turn_around":  ("0-1.1:rright", 1.2),
    "look_up":      ("0-0.3:ry=40", 0.4),
    "look_down":    ("0-0.3:ry=215", 0.4),
    "look_level":   ("", 0.4),  # (built from the pitch estimate: back to looking straight ahead)
    "turn_left_big":  ("0-1.0:rleft", 1.1),
    "turn_right_big": ("0-1.0:rright", 1.1),
    "fire":         ("0-1.8:r1", 1.9),
    "aim_fire":     ("0-2.2:l1,0.4-2.2:r1", 2.3),
    "move_fire":    ("0-2.2:lup,0.2-2.2:r1,0.6-1.2:rx={rx}", 2.3),
    "grenade":      ("0-0.3:l2,1.2-1.5:r2", 1.6),
    "melee":        ("0:r3", 0.6),
    "jump":         ("0:cross,0-1.2:lup", 1.3),
    "crouch":       ("0:circle", 0.6),
    "use_reload":   ("0:square", 0.6),
    "switch_weapon": ("0:triangle", 0.8),
    "nudge_left":   ("0-0.15:rleft", 0.25),   # (aiming at an enemy: short turns, the quick looks close the loop)
    "nudge_right":  ("0-0.15:rright", 0.25),
}
# Heavenly Sword (game_profile): the same action names with melee meanings (combos, stances, grab, block)
from game_profile import HS as _HS, HS_ACTIONS as _HS_ACTIONS
if _HS:
    ACTIONS.update(_HS_ACTIONS)

MOVES ={"forward", "forward_look", "sprint", "strafe_left", "strafe_right", "back", "move_fire", "jump"}

# Drastic changes of direction when the same scene stays in view too long (escalating).
DRASTIC = [
    ["turn_around", "sprint", "sprint"],
    ["turn_left_big", "sprint", "jump", "forward"],
    ["turn_right_big", "sprint", "jump", "forward"],
    ["back", "back", "turn_around", "sprint", "strafe_left", "sprint"],
    ["jump", "turn_left_big", "turn_left_big", "sprint", "sprint"],
]

# Following a doorway / passage the quick looks see (turn towards it, then go through).
FOLLOW = {"left": ["look_level", "turn_left", "forward", "forward"], "right": ["look_level", "turn_right", "forward", "forward"],
          "ahead": ["look_level", "forward", "sprint"]}
# Heading for the next lit area (owner, 2026-11-01: in traversal go from lit area to lit area, never back to the one just
# reached): turn towards it and walk on; on arrival a big turn away to find the next one.
LIGHT = {"left": ["look_level", "turn_left", "forward", "forward"], "right": ["look_level", "turn_right", "forward", "forward"],
         "ahead": ["look_level", "forward", "forward"]}
GOAL_HOLD = 10.0  # (s after an objective-marker sighting in which lit areas, passages and companions do not steer)
# Going around an obstacle right in front (to the clearer side), keeping the heading.
AVOID = {"left": ["look_level", "strafe_left", "strafe_left", "forward"], "right": ["look_level", "strafe_right", "strafe_right", "forward"]}
# Following a companion (they lead through the level): turn towards them, then keep up.
COMPANION = {"left": ["look_level", "turn_left", "forward", "sprint"], "right": ["look_level", "turn_right", "forward", "sprint"],
             "ahead": ["look_level", "sprint", "forward"]}
# Actions of the high-chaos phases (anything goes) and the calm ones' bias (keep going, look around a little).
CHAOS = ["jump", "strafe_left", "strafe_right", "turn_left_big", "turn_right_big", "turn_around", "sprint", "back",
         "fire", "aim_fire", "move_fire", "grenade", "melee", "crouch", "look_up", "look_down", "forward_look"]
CALM_BIAS = {"forward": 0.5, "forward_look": 0.45, "sprint": 0.35, "move_fire": 0.1}

HINT_ACTION = {"forward": "forward", "left": "turn_left", "right": "turn_right", "back": "turn_around",
               "turn_around": "turn_around", "look_up": "look_up", "look_down": "look_down", "jump": "jump"}


def thumb(image) -> np.ndarray:
    """A 64x36 grey thumbnail for similarity tests (a path or a PIL image)."""
    img = image if isinstance(image, Image.Image) else Image.open(image)
    return np.asarray(img.convert("L").resize((64, 36), Image.BILINEAR), dtype=np.float32)


def similarity(a: np.ndarray, b: np.ndarray) -> float:
    """1.0 for identical pictures, lower the more they differ (mean absolute difference)."""
    return 1.0 - float(np.mean(np.abs(a - b))) / 255.0


def darkened_cells(t: np.ndarray, refs: list[np.ndarray], ratio: float = 0.6) -> int:
    """How many of the 12 cells (4 x 3) above the HUD are below `ratio` of their median brightness
    over the reference thumbnails: lost lighting dims all of them, smoke or shade only some (the
    median, not the last frame: the end of an explosion flash dims every cell against the flash)."""
    rows = t.shape[0] * 3 // 4
    ref = np.median(np.stack([r[:rows] for r in refs]), axis=0)
    n = 0
    for y in range(0, rows - rows % 3, rows // 3):
        for x in range(0, t.shape[1], t.shape[1] // 4):
            cur, base = t[y:y + rows // 3, x:x + t.shape[1] // 4].mean(), ref[y:y + rows // 3, x:x + t.shape[1] // 4].mean()
            n += cur < ratio * max(base, 1.0)
    return int(n)


def structure(a: np.ndarray, b: np.ndarray) -> float:
    """Correlation of two thumbnails with brightness and contrast taken out: near 1.0 for the same
    view lit differently, low for another view; 0 when either is flat (black, fade). Only the rows
    above the HUD (the lowest quarter keeps its brightness when the scene's lighting goes)."""
    a, b = a[: a.shape[0] * 3 // 4], b[: b.shape[0] * 3 // 4]
    a, b = a - a.mean(), b - b.mean()
    den = float(np.sqrt((a * a).sum() * (b * b).sum()))
    return float((a * b).sum()) / den if den > 1e-3 * a.size else 0.0


class Explorer:
    def __init__(self, seed: int | None = None):
        self.rng = random.Random(seed)
        self.n = {a: 0 for a in ACTIONS}
        self.reward = {a: 0.0 for a in ACTIONS}
        for a in ("look_level", "turn_left_big", "turn_right_big", "nudge_left", "nudge_right"):  # (not the bandit's to pick)
            self.n[a] = 10 ** 6
        self.total = 0
        self.places: list[np.ndarray] = []   # thumbnails of places seen (novelty of the view)
        self.last_thumb = None
        self.still = 0                        # moves in a row that changed nothing
        self.pending_hint = None
        self.reason = ""
        self.pitch = 0        # estimated look pitch in look steps (+ up, - down)
        self.last_look = ""   # the last look direction (the bandit alternates them)
        # Exploration alternates between calm phases (move on through the level, follow passages) and
        # high-chaos ones (random jumps, strafes, big turns, shooting, grenades: reach odd states).
        self.mode = "chaos"
        self.mode_until = 0.0
        self.queue: list[str] = []  # (a passage being followed)
        self.door_t = 0.0
        self.npc_t = 0.0
        self.avoid_t = 0.0
        self.avoid_side, self.avoid_repeat = "", 0
        self.enemy_t = 0.0
        self.weapon_t = time.time()  # (weapons change about every 40 s of play: each one's effects get exercised)
        self.queue_kind = ""
        self.light_t = 0.0          # (last lit area set as the goal)
        self.goal_t = 0.0           # (last objective-marker sighting: lit areas, passages and companions wait GOAL_HOLD s)
        self.goal_side = ""         # (its side then)
        self.light_reached_t = 0.0  # (last arrival in a lit area)
        self.lit_spots: list[np.ndarray] = []  # (thumbnails of the lit areas reached: not their goal again)

    def novelty(self, t: np.ndarray) -> float:
        """0..1: how unlike every place seen so far this view is; remembers it if new."""
        best = max((similarity(t, p) for p in self.places), default=0.0)
        if best < 0.90:
            self.places.append(t)
            if len(self.places) > 4000:
                self.places = self.places[-4000:]
        return max(0.0, min(1.0, (0.97 - best) / 0.12))

    def credit(self, action: str, value: float) -> None:
        self.reward[action] += value

    def see(self, path, last_action: str | None) -> dict:
        """After an action: the new screenshot's novelty and whether the move did anything."""
        t = thumb(path)
        out = {"novelty": self.novelty(t), "stuck": False}
        if self.last_thumb is not None and last_action in MOVES:
            moved = similarity(t, self.last_thumb) < 0.985
            self.still = 0 if moved else self.still + 1
            out["stuck"] = self.still >= 3
        self.last_thumb = t
        if last_action:
            self.credit(last_action, out["novelty"])
        return out

    def hint(self, h: str | None) -> None:
        if h in HINT_ACTION:
            self.pending_hint = HINT_ACTION[h]

    def phase(self, now: float) -> bool:
        """Switches calm <-> chaos when the phase is over (calm 40-70 s, chaos 20-35 s); True on a switch."""
        if now < self.mode_until:
            return False
        self.mode = "calm" if self.mode == "chaos" else "chaos"
        self.mode_until = now + (self.rng.uniform(40, 70) if self.mode == "calm" else self.rng.uniform(20, 35))
        return True

    def door(self, side: str, now: float) -> bool:
        """A passage the quick looks agree on: follow it (always when calm, every other time in chaos;
        not again within 8 s or while one is being followed)."""
        if side not in FOLLOW or self.queue or now - self.door_t < 8 or now - self.goal_t < GOAL_HOLD:
            return False
        if self.mode == "chaos" and self.rng.random() < 0.5:
            return False
        self.queue, self.door_t = list(FOLLOW[side]), now
        self.queue_kind = "passage"
        return True

    def engage(self, x: float | None, side: str, now: float) -> bool:
        """A living enemy in the quick look: turn the aim towards it (by its horizontal position: far off ->
        a full turn, near -> a short one) and fire aimed; again after 1 s, before anything else queued (the
        next quick look corrects the aim). Owner: actively target living enemies."""
        if now - self.enemy_t < 1.0 or (x is None and side not in ("left", "ahead", "right")):
            return False
        if x is None:
            x = {"left": 0.25, "ahead": 0.5, "right": 0.75}[side]
        if x < 0.2:
            seq = ["turn_left", "aim_fire"]
        elif x < 0.42:
            seq = ["nudge_left", "aim_fire"]
        elif x > 0.8:
            seq = ["turn_right", "aim_fire"]
        elif x > 0.58:
            seq = ["nudge_right", "aim_fire"]
        else:
            seq = ["aim_fire"]
        self.queue, self.enemy_t, self.queue_kind = seq, now, "enemy"
        return True

    def goal(self, side: str, x: float | None, now: float, ang: float | None = None, dist: float | None = None) -> bool:
        """The game's objective marker (owner, 2026-11-01: follow it first whenever it is shown), seen by a supervision
        look at full size: turn towards it by its horizontal position and walk on; replaces anything queued but an
        enemy being fought. Lit areas, passages and companions wait GOAL_HOLD s after each sighting. With the game-state
        feed's bearing (ang, degrees, + right) and distance (m) the turn follows the angle and the walk the distance:
        mapped to the marker's screen position, every bearing past ~56 degrees was one big turn and three steps, and
        the bot circled the objective 8-10 m away (sv_penn_prison_arena_19)."""
        if side not in ("left", "ahead", "right") or self.queue_kind == "enemy":
            return False
        if ang is not None:
            a, r = abs(ang), ang > 0
            turn = (["turn_around"] if a > 125 else [("turn_right_big" if r else "turn_left_big")] if a > 70 else
                    [("turn_right" if r else "turn_left")] if a > 35 else [("nudge_right" if r else "nudge_left")] * 2 if a > 12
                    else [])
            walk = ["forward"] * (3 if dist is None or dist > 25 else 2 if dist > 10 else 1)
            self.queue = ["look_level"] + turn + walk
            self.queue_kind, self.goal_t, self.door_t, self.goal_side = "goal", now, now, side
            return True
        if x is None:
            x = {"left": 0.1, "ahead": 0.5, "right": 0.9}[side]
        # (the marker off screen on the other side than at the last turn, within 15 s: that turn went past the objective;
        # two short nudges instead, so the heading settles: goal_test3 swung right, right, left at x 0.90 / 0.09)
        flipped = side in ("left", "right") and self.goal_side in ("left", "right") and side != self.goal_side and now - self.goal_t < 15
        if flipped:
            turn = ["nudge_left", "nudge_left"] if x < 0.5 else ["nudge_right", "nudge_right"]
        elif x < 0.2:
            turn = ["turn_left_big"] if side == "left" and x < 0.08 else ["turn_left"]
        elif x < 0.4:
            turn = ["nudge_left", "nudge_left"]
        elif x > 0.8:
            turn = ["turn_right_big"] if side == "right" and x > 0.92 else ["turn_right"]
        elif x > 0.6:
            turn = ["nudge_right", "nudge_right"]
        else:
            turn = []
        self.queue = ["look_level"] + turn + ["forward", "forward", "forward"]
        self.queue_kind, self.goal_t, self.door_t, self.goal_side = "goal", now, now, side
        return True

    def avoid(self, clear: str, now: float) -> bool:
        """An obstacle right in front that the quick looks agree on: go around it to the clearer side
        (before anything queued: nothing can be followed through it; again after 3 s)."""
        if clear not in AVOID or now - self.avoid_t < 3 or self.queue_kind in ("obstacle", "enemy"):
            return False
        # (the model leans to "left": 144 of 149 in sv_haven_town_ridge_06. Blocked again soon after going
        # around on one side: try the other one)
        if now - self.avoid_t < 15 and clear == self.avoid_side:
            self.avoid_repeat += 1
            if self.avoid_repeat >= 2:
                clear = "right" if clear == "left" else "left"
                self.avoid_repeat = 0
        else:
            self.avoid_repeat = 0
        self.queue, self.avoid_t, self.queue_kind, self.avoid_side = list(AVOID[clear]), now, "obstacle", clear
        return True

    def light(self, side: str, now: float) -> bool:
        """A lit area further on that the quick looks agree on: head for it (always when calm, every other time
        in chaos; again after 5 s; not in the 8 s after arriving in one, while the view still shows the area just
        reached). It replaces a passage being followed (the lit area is the traversal goal; owner) but not an obstacle
        detour, an enemy, a companion or a lit area already being headed for (lt_test1: with "nothing queued" required,
        obstacle detours kept the queue busy and 48 agreeing looks never became a goal)."""
        # (a lit area to one side also replaces an obstacle detour: turning to it leads around the obstacle; lt_test3:
        # detours were queued nearly all the time at mta_town_2 and no lit area ever became the goal)
        busy = self.queue_kind in (("enemy", "companion", "light", "light_next") if side != "ahead"
                                   else ("obstacle", "enemy", "companion", "light", "light_next"))
        if side not in LIGHT or busy or now - self.light_t < 5 or now - self.light_reached_t < 8 or now - self.goal_t < GOAL_HOLD:
            return False
        if self.mode == "chaos" and self.rng.random() < 0.5:
            return False
        self.queue, self.light_t, self.door_t = list(LIGHT[side]), now, now
        self.queue_kind = "light"
        return True

    def reached_light(self, now: float) -> str:
        """The player stands in a lit area (2 of the last 3 quick looks): remember it and turn away to look for
        the next one. A spot that looks like a lit area reached before (same view) gets a bigger move on, so the
        bot does not settle between two lights. "" when not counted (arrived less than 15 s ago)."""
        if now - self.light_reached_t < 15 or self.queue_kind in ("obstacle", "enemy", "goal") or now - self.goal_t < GOAL_HOLD:
            return ""
        self.light_reached_t = now
        t = self.last_thumb
        again = t is not None and any(similarity(t, p) > 0.93 for p in self.lit_spots)
        if t is not None and not again:
            self.lit_spots.append(t)
        turn = self.rng.choice(["turn_left_big", "turn_right_big"])
        self.queue = [turn, "look_level", "sprint"] if again else [turn, "look_level"]
        self.queue_kind = "light_next"
        return "again" if again else "new"

    def companion(self, side: str, now: float) -> bool:
        """A companion the quick looks agree on: keep up with them, before passages (they lead on through
        the level). Always when calm, every third time in chaos; again after 4 s; replaces a passage."""
        if side not in COMPANION or now - self.npc_t < 4 or self.queue_kind in ("obstacle", "enemy") or now - self.goal_t < GOAL_HOLD:
            return False
        if self.mode == "chaos" and self.rng.random() < 0.67:
            return False
        self.queue, self.npc_t, self.door_t = list(COMPANION[side]), now, now
        self.queue_kind = "companion"
        return True

    def choose(self, stuck: bool) -> str:
        """The next action; self.reason says why (stuck / obstacle / companion / passage / hint / chaos / ucb)."""
        if stuck:
            self.still = 0
            self.queue.clear()
            self.queue_kind = ""
            self.reason = "stuck"
            return self.rng.choice(["turn_around", "jump", "strafe_left", "strafe_right", "back"])
        if self.queue:
            self.reason = self.queue_kind or "passage"
            a = self.queue.pop(0)
            if not self.queue:
                self.queue_kind = ""
            return a
        if time.time() - self.weapon_t > 40:
            self.weapon_t = time.time()
            self.reason = "weapon"
            return "switch_weapon"
        if self.pending_hint and self.rng.random() < 0.6:
            a, self.pending_hint = self.pending_hint, None
            self.reason = "hint"
            return a
        if self.mode == "chaos" and self.rng.random() < 0.7:
            self.reason = "chaos"
            a = self.rng.choice(CHAOS)
            return self.balanced_look() if a in ("look_up", "look_down") else a
        self.reason = "ucb " + self.mode
        # UCB1 over the actions; calm phases lean on moving on through the level, chaos explores more
        self.total += 1
        c = 1.2 if self.mode == "chaos" else 0.4
        best, best_score = None, -1e9
        for a in ACTIONS:
            n = self.n[a]
            mean = self.reward[a] / n if n else 1.0
            score = mean + c * math.sqrt(math.log(self.total + 1) / (n + 1)) + self.rng.random() * 0.15
            if self.mode == "calm":
                score += CALM_BIAS.get(a, 0.0)
            if score > best_score:
                best, best_score = a, score
        if best in ("look_up", "look_down"):  # (alternate, and drift back towards level)
            best = self.balanced_look()
        elif best == "look_level" or best.endswith("_big"):
            best = "forward"
        return best

    def level_out(self, action: str) -> str:
        """Keeps the aim near level: a look further in a direction already looked at twice becomes
        look_level."""
        if (action == "look_down" and self.pitch <= -2) or (action == "look_up" and self.pitch >= 2):
            return "look_level"
        return action

    def items(self, action: str) -> tuple[str, float]:
        action = self.level_out(action)
        self.n[action] = self.n.get(action, 0) + 1
        if action == "look_level":
            steps, up = abs(self.pitch), self.pitch < 0
            self.pitch = 0
            if not steps:
                return "", 0.2
            return f"0-{0.3 * steps:.1f}:ry={40 if up else 215}", 0.3 * steps + 0.1
        if action in ("look_up", "look_down"):
            self.pitch += 1 if action == "look_up" else -1
            self.last_look = action
        items, dur = ACTIONS[action]
        return items.format(rx=self.rng.choice([40, 90, 166, 216])), dur

    def balanced_look(self) -> str:
        """The look direction the bandit gets: towards level, else the opposite of the last one."""
        if self.pitch < 0:
            return "look_up"
        if self.pitch > 0:
            return "look_down"
        return "look_up" if self.last_look == "look_down" else "look_down"

    def drastic(self, level: int) -> list[str]:
        """A big change of direction (level 0, 1, 2, ...: stronger each time), aim levelled first."""
        return ["look_level"] + DRASTIC[min(level, len(DRASTIC) - 1) if level < 2 else self.rng.randrange(1, len(DRASTIC))]

    def summary(self) -> dict:
        return {a: {"n": self.n[a] % 10 ** 6, "reward": round(self.reward[a], 2)} for a in ACTIONS if self.n[a] % 10 ** 6}

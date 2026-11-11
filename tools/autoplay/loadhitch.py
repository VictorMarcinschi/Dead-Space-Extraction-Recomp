"""Hitches during a level load are the game loading, not a stall (main session, 2026-10-31: the boat-crash
level change, stlouisambush_01 START's 1,033 ms). A hitch is a load hitch when a load marker (a level's psarc
opened, a Bink movie opened, a level start) came since the last gameplay window, and the window holding the
hitch is not gameplay either: its periodic flip line (every ~5 s) shows fewer than 300 draws a frame
(loading screens and movies draw ~1-100, gameplay 500-8,000), or the hitch frame itself drew nothing (the
FIFO ran under 1,000 methods: a level change starting mid-window, sw_haven_traversal_boat_10 / 11, 296
methods; capture and streaming hitches run 100,000+). Psarc opens during play are streaming
(sw_haven_traversal_boat_12: ~80 opens of stlouisambush_01's pack at 3,400 draws a frame): hitches there stay.
A checkpoint restart after the hero died (god mode does not stop falls or scripted kills) is a load too: the
game reloads its HUD movie right after the hitch line (sw_stlouisambush_01_09: 1,693 / 2,089 ms, 12 M FIFO
methods, the quick looks saw "dead").
"""
import re

GAMEPLAY_DRAWS = 300
_MARKERS = ("/packed/levels/", ".bik\", 0x0) ->", "level start FUN_001BD660")
_HITCH = re.compile(r"rsx: hitch: flip (\d+) came \d+ ms after the previous one; FIFO ran (\d+) methods")
EMPTY_FRAME = 1000
RESTART_METHODS = 3_000_000
RESTART_SETTLE = 90  # (flips after a restart whose hitches are still the reload: ~3 s)
_RESPAWN = "HUD_Global.swf"  # (cellFsStat of the HUD movie, 1-3 lines after the restart's hitch line)
_FLIP = re.compile(r"rsx: flip \d+ \(buffer \d+\), [\d.]+ flips/s, ([\d.]+) draws/frame")


class LoadTracker:
    def __init__(self):
        self.marker = False  # (a load marker since the last gameplay window)
        self.last_draws = 0.0  # (draws a frame of the last periodic flip line)
        self.pending: list[int] = []  # (hitches of the window still open)
        self.flips: set[int] = set()  # (hitch flips that fell in a load)
        self.line = 0
        self.last_hitch = (-99, 0)  # (line, flip) of the latest hitch line
        self.restart_flip = -10**9  # (the flip of the latest checkpoint restart: the next ones settle the reload)

    def feed(self, line: str) -> None:
        self.line += 1
        if _RESPAWN in line:
            if self.line - self.last_hitch[0] <= 4:
                self.flips.add(self.last_hitch[1])
                self.restart_flip = self.last_hitch[1]
            return
        if any(m in line for m in _MARKERS):
            self.marker = True
            return
        m = _FLIP.search(line)
        if m:
            was_loading = self.last_draws < GAMEPLAY_DRAWS
            self.last_draws = float(m.group(1))
            # (also the window in which a load ends: its hitches are the level's first frames, the checkpoint's
            # black fade-in with first-time texture uploads, 290-553 k methods; main session, item 6, 2026-11-01)
            if self.marker and (self.last_draws < GAMEPLAY_DRAWS or was_loading):
                self.flips.update(self.pending)
            if self.last_draws >= GAMEPLAY_DRAWS:
                self.marker = False
            self.pending = []
            return
        m = _HITCH.search(line)
        if m:
            self.last_hitch = (self.line, int(m.group(1)))
            if int(m.group(2)) >= RESTART_METHODS:
                self.restart_flip = int(m.group(1))
            if 0 < int(m.group(1)) - self.restart_flip <= RESTART_SETTLE:  # (the frames right after a restart's rebuild:
                self.flips.add(int(m.group(1)))                            # 7419 / 7420 after 7417, sw_..._train_09v)
                return
            if self.marker and int(m.group(2)) < EMPTY_FRAME:
                self.flips.add(int(m.group(1)))
            else:
                self.pending.append(int(m.group(1)))

    def load_hitch(self, flip: int, event: dict | None = None) -> bool:
        """Decided: the hitch drew nothing after a marker, or its window closed as a load (the digest). With the
        hitch event's own FIFO count (runtime from the line-invalidation build on; the log has only the first
        40 hitch lines a run): a frame of millions of methods is a level build (checkpoint restarts ran ~12 M,
        capture and streaming frames 0.1-0.5 M), one of almost none after a marker a load screen."""
        if flip in self.flips:
            return True
        m = (event or {}).get("methods")
        return m is not None and (m >= RESTART_METHODS or (self.marker and m < EMPTY_FRAME))

    def loading_now(self) -> bool:
        """For a hitch that just happened (the bot): its window is still open, so judge by the last one."""
        return self.marker and self.last_draws < GAMEPLAY_DRAWS

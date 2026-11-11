"""The recompiled game as a test subject: start it (headless or in a window), drive its pad
through RFOM_PAD_LIVE, take screenshots, follow its RFOM_EVENTS stream, stop it.

Test-run safety (CLAUDE.md): BelowNormal priority, a hard time limit, muted unless a visible run
asks for sound, a separate user folder, and only the process started here is ever stopped.
"""
import json
import os
import shutil
import subprocess
import threading
import time
from pathlib import Path

from loadhitch import LoadTracker

ROOT = Path(__file__).resolve().parents[2]
EXE = Path(os.environ.get("RFOM_AUTOPLAY_EXE") or ROOT / "build" / "rfom.exe")  # (another build for an A/B: RFOM_AUTOPLAY_EXE)
ELF = ROOT / "gamedata" / "BCES00078" / "PS3_GAME" / "USRDIR" / "EBOOT.elf"
GAME = ROOT / "gamedata" / "BCES00078"


def prepare_user(user: Path, fresh_saves: bool, level: str = "", checkpoint: str = "") -> None:
    """A separate user folder: the owner's saves (dev_hdd0) copied in, the disc cache and shader
    cache reused from the owner's folder on the first run (large, read-mostly). (A level /
    checkpoint to start at is the runtime's RFOM_START_LEVEL / RFOM_START_CHECKPOINT hook; the
    developer options file /app_home/parameters.txt of earlier versions is removed.)"""
    src = ROOT / "userdata"
    user.mkdir(parents=True, exist_ok=True)
    params = user / "app_home" / "parameters.txt"
    params.unlink(missing_ok=True)
    if fresh_saves or not (user / "dev_hdd0").exists():
        # (the previous run's game can still hold files open while it exits: a silent rmtree failure left the
        # folder and copytree stopped the next run, fz_ch2_walkways_02. Retry for up to 30 s.)
        for _ in range(60):
            shutil.rmtree(user / "dev_hdd0", ignore_errors=True)
            if not (user / "dev_hdd0").exists():
                break
            time.sleep(0.5)
        shutil.copytree(src / "dev_hdd0", user / "dev_hdd0")
    for name in ("dev_hdd1", "shadercache"):
        if not (user / name).exists() and (src / name).exists():
            shutil.copytree(src / name, user / name)
    for name in ("keybindings.txt",):
        if (src / name).exists() and not (user / name).exists():
            shutil.copy2(src / name, user / name)


class Game:
    def __init__(self, run_dir: Path, user: Path, visible: bool = False, mute: bool = True,
                 capture_dir: Path | None = None, event_captures: int = 0, env: dict | None = None, capture_at: str = ""):
        self.run_dir = run_dir
        self.user = user
        self.visible = visible
        self.mute = mute
        self.capture_dir = capture_dir
        self.event_captures = event_captures
        self.extra_env = env or {}
        self.capture_at = capture_at  # (flips to capture from the start: the launcher's --rsx-capture-at)
        self.capture_t = 0.0  # (when the last RSX capture was asked for: recording a frame takes seconds)
        self.cap_off, self.cap_pending, self.cap_done_t = 0, 0, 0.0  # (capture_busy: the game log's capture lines)
        self.cap_lock = threading.Lock()  # (the quick-look watcher thread asks too)
        self.cap_frames: list[int] = []  # (the flips captures recorded)
        self.loads = LoadTracker()  # (hitches during a level load: loadhitch.py)
        self.window_closed = False  # (live control: the owner closed the shown window, the runtime hid it)
        self.window_cmd = ""  # (live control: "window=show" / "window=hide" goes with every send until the game logs it)
        self.feed_cmd = ""  # (the live view's rate, "feed=<fps>": likewise until the game logs the new rate)
        self.feed_now = 0.0  # (the rate the game last confirmed, RFOM_FEED_FPS at start)
        self.live = run_dir / "live" / "cmd.txt"
        self.events_path = run_dir / "events.jsonl"
        self.proc: subprocess.Popen | None = None
        self._events_pos = 0
        self._partial = b""
        self.started = 0.0

    def start(self) -> None:
        # RFOM_BOT_PARALLEL=1 (only when the owner said so): another project's rfom.exe may run beside this one;
        # a second copy of this project's own exe still refuses.
        parallel = os.environ.get("RFOM_BOT_PARALLEL") == "1"
        if self.own_exe_running() if parallel else self.running_elsewhere():
            raise RuntimeError("another rfom.exe is running; not starting a second one")
        self.live.parent.mkdir(parents=True, exist_ok=True)
        self.live.write_text("", encoding="ascii")
        self.events_path.unlink(missing_ok=True)
        env = dict(os.environ)
        env.update({
            "RFOM_PAD_LIVE": str(self.live),
            "RFOM_EVENTS": str(self.events_path),
        })
        if self.mute:
            env["RFOM_MUTE"] = "1"
        else:
            env.pop("RFOM_MUTE", None)
        if self.event_captures and self.capture_dir:
            env["RFOM_EVENT_CAPTURES"] = str(self.event_captures)
        env.update(self.extra_env)
        args = [str(EXE), "--elf", str(ELF), "--game", str(GAME), "--user", str(self.user)]
        if not self.visible:
            args.append("--headless")
        if self.capture_dir:
            self.capture_dir.mkdir(parents=True, exist_ok=True)
            args += ["--rsx-capture", str(self.capture_dir)]
            if self.capture_at:
                args += ["--rsx-capture-at", self.capture_at]
        out = open(self.run_dir / "game.log", "wb")
        err = open(self.run_dir / "game.err.log", "wb")
        self.proc = subprocess.Popen(args, cwd=ROOT, env=env, stdout=out, stderr=err,
                                     creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS)
        self.started = time.time()

    @staticmethod
    def running_elsewhere() -> bool:
        r = subprocess.run(["tasklist", "/FI", "IMAGENAME eq rfom.exe", "/NH"], capture_output=True, text=True)
        return "rfom.exe" in r.stdout

    @staticmethod
    def own_exe_running() -> bool:
        r = subprocess.run(["powershell", "-NoProfile", "-Command",
                            "Get-CimInstance Win32_Process -Filter \"Name='rfom.exe'\" | ForEach-Object { $_.ExecutablePath }"],
                           capture_output=True, text=True)
        return any(line.strip() and Path(line.strip()).resolve() == Path(EXE).resolve() for line in r.stdout.splitlines())

    def alive(self) -> bool:
        return self.proc is not None and self.proc.poll() is None

    def exit_code(self):
        return None if self.proc is None else self.proc.poll()

    def stop(self) -> None:
        """Stops the game started here (and only that one)."""
        if self.alive():
            self.proc.kill()
            self.proc.wait(timeout=30)

    # --- pad ---------------------------------------------------------------------------------
    def send(self, items: str) -> None:
        """RFOM_PAD_LIVE items ("0-1.5:r1,0.2:cross", "shot=<path>", "capture"); times count from
        the moment the game reads the file, presses add to the ones still pending."""
        tmp = self.live.with_suffix(".tmp")
        with self.cap_lock:
            self._capture_busy()  # (reads the game log: the window command may be done)
            window = ",".join(x for x in (self.window_cmd, self.feed_cmd) if x)
        if window:  # (each send replaces the file: a lone "window=hide" was replaced by the next presses before the
            items = window + ("," + items if items else "")  # game read it, cv_mine_town_approach_10)
        tmp.write_text(items + "\n", encoding="ascii")
        for attempt in range(20):  # (the game may have the file open while reading it: access denied, sw_stlouisambush_01_00)
            try:
                os.replace(tmp, self.live)
                return
            except PermissionError:
                if attempt == 19:
                    raise
                time.sleep(0.025)

    def window(self, show: bool, feed_fps: float = 0) -> None:
        """Live control: the game's window shown / hidden (runtime "window=show" / "window=hide"), with the live view's
        rate ("feed=<fps>") when given; the items go with every send until the game logs the window change (both are
        read from the same file)."""
        self.window_cmd = "window=show" if show else "window=hide"
        self.feed(feed_fps)
        self.send("")

    def feed(self, fps: float) -> None:
        """The live view's rate during the run (runtime "feed=<fps>", 0.5-60; RFOM_FEED_FPS at start): sent with every
        send until the game logs it (it logs only a change)."""
        with self.cap_lock:
            self.feed_cmd = f"feed={fps:g}" if fps > 0 and fps != self.feed_now else ""

    def screenshot(self, path: Path, timeout: float = 10.0) -> Path | None:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.unlink(missing_ok=True)
        self.send(f"shot={path}")
        end = time.time() + timeout
        while time.time() < end and self.alive():
            if path.exists() and path.stat().st_size > 0:
                time.sleep(0.2)  # (the writer may still be finishing)
                return path
            time.sleep(0.1)
        return None

    def capture(self, frames: int = 0, shot: bool = False) -> None:
        """An RSX capture of the next frames (as F12; frames > 0: that many, "capture=<n>", and shot: also a
        full-size PNG of the flip the last frame ends with, next to its .rfc). The game reads the command file
        once a frame and the next send replaces it, so wait until the game has logged the request (or ~1 s)."""
        log = self.run_dir / "game.err.log"
        before = log.stat().st_size if log.exists() else 0
        self.capture_t = time.time()
        self.send(f"capture={frames}" + (":shot" if shot else "") if frames > 0 else "capture")
        end = time.time() + 1.0
        while time.time() < end:
            time.sleep(0.05)
            try:
                with open(log, "rb") as f:
                    f.seek(before)
                    if b"rsx capture: next" in f.read():
                        return
            except OSError:
                pass

    def state(self) -> dict:
        """The game-state feed: live\\status.txt as the runtime rewrites it every 250 ms ("key v1 v2 ..." lines: flip,
        hero, hero_obj, moby and the RFOM_HERO_FIELDS fields), floats where they parse, else the words; {} without it."""
        p = self.live.parent / "status.txt"
        try:
            text = p.read_text(encoding="ascii", errors="replace")
            age = time.time() - p.stat().st_mtime
        except OSError:
            return {}
        # ("age": seconds since the runtime wrote it; the hero object the aim hook stored stays the last one after a death or
        # reload until the hook runs again, so callers take a changed hero_obj or an old file as no state: main session)
        out: dict = {"age": round(age, 2)}
        for line in text.splitlines():
            parts = line.split()
            if len(parts) < 2:
                continue
            vals = []
            for p in parts[1:]:
                try:
                    vals.append(float(p) if parts[0] not in ("hero", "hero_obj", "moby") else int(p, 16))
                except ValueError:
                    vals.append(p)
            if parts[0] in ("objective", "actor"):  # ("objective <slot> <v|m> x y z <name>", "actor <index> <type> x y z":
                out.setdefault(parts[0] + "_list", []).append(vals)  # one line each, a list)
                continue
            out[parts[0]] = vals[0] if len(vals) == 1 else vals
        return out

    def capture_busy(self) -> bool:
        """An RSX capture is being recorded, or ended less than 0.6 s (~18 flips) ago: the live output of
        recorded frames is not what the game draws (striped on the boat level, KRAKEN; the capture data
        replays clean), so no verdict may come from such a frame. Follows the game log's capture lines
        (the bot's requests, F12 and the runtime's alarm captures alike)."""
        with self.cap_lock:
            return self._capture_busy()

    def _capture_busy(self) -> bool:
        log = self.run_dir / "game.err.log"
        try:
            with open(log, "rb") as f:
                f.seek(self.cap_off)
                new = f.read()
        except OSError:
            new = b""
        cut = new.rfind(b"\n") + 1
        self.cap_off += cut
        for line in new[:cut].split(b"\n"):
            self.loads.feed(line.decode("utf-8", "replace"))
            if b"window closed by the user: hidden (live control)" in line:
                self.window_closed = True
            if self.feed_cmd and b"frames a second (live)" in line and b"feed: " in line:
                try:
                    self.feed_now = float(line.split(b"feed: ")[1].split()[0])
                except (IndexError, ValueError):
                    pass
                if f"feed={self.feed_now:g}" == self.feed_cmd:
                    self.feed_cmd = ""
            if (self.window_cmd.startswith("window=show") and b"window shown (live control)" in line) or (
                    self.window_cmd.startswith("window=hide") and b"window hidden (live control)" in line):
                self.window_cmd = ""
            if b"rsx capture: next " in line:
                try:
                    self.cap_pending += int(line.split(b"rsx capture: next ")[1].split()[0])
                except (IndexError, ValueError):
                    self.cap_pending += 1
            elif b"rsx capture: recording frame " in line:
                try:
                    self.cap_frames.append(int(line.split(b"recording frame ")[1].split()[0]))
                except (IndexError, ValueError):
                    pass
            elif b"rsx capture: frame " in line and b" done" in line:
                self.cap_pending = max(0, self.cap_pending - 1)
                self.cap_done_t = time.time()
        return (self.cap_pending > 0 or time.time() - self.cap_done_t < 0.6
                or (time.time() - self.capture_t < 1.5 and self.cap_done_t < self.capture_t))

    def loading(self, flip: int, event: dict | None = None) -> bool:
        """The hitch at this flip is a level load or restart (loadhitch.py): decided, or its window looks like one."""
        with self.cap_lock:
            self._capture_busy()
            return self.loads.load_hitch(flip, event) or self.loads.loading_now()

    def captured(self, flip: int) -> bool:
        """The flip belongs to a captured frame (its own or the next one: recording takes seconds)."""
        with self.cap_lock:
            self._capture_busy()
            return any(f - 1 <= flip <= f + 1 for f in self.cap_frames)

    # --- events ------------------------------------------------------------------------------
    def events(self) -> list[dict]:
        """The events written since the last call."""
        if not self.events_path.exists():
            return []
        with open(self.events_path, "rb") as f:
            f.seek(self._events_pos)
            data = f.read()
            self._events_pos = f.tell()
        data = self._partial + data
        lines = data.split(b"\n")
        self._partial = lines.pop()
        out = []
        for line in lines:
            try:
                out.append(json.loads(line))
            except ValueError:
                pass
        return out

    def log_tail(self, n: int = 40) -> str:
        p = self.run_dir / "game.err.log"
        if not p.exists():
            return ""
        with open(p, "rb") as f:
            f.seek(0, 2)
            f.seek(max(0, f.tell() - 64 * 1024))
            lines = f.read().decode("utf-8", "replace").splitlines()
        return "\n".join(lines[-n:])

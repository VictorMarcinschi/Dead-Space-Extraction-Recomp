"""Autoplay cockpit: a local web page that follows an autoplay run while it plays (headless or in a
window) or afterwards: the game's latest frames, the bot's actions and why, every look of the
vision model (its picture, notes, verdict and raw reply), runtime alarms as cues, and the bug
reports filed for Claude. It only reads the run's folder (gamedata\\autoplay\\<run>\\cues.jsonl,
shots, reports, logs), so it can be opened or closed at any time without touching the run.

  python tools\\autoplay\\cockpit.py                 newest run (follows new runs as they start)
  python tools\\autoplay\\cockpit.py --run ap_xyz    one run
  then open http://127.0.0.1:8765/ (listens on this machine only)
  python tools\\autoplay\\cockpit.py --host 0.0.0.0   also from other computers on the network: they need
      the printed link with its access key (kept in gamedata\\autoplay\\cockpit_key.txt; --new-key makes a
      new one); Windows Firewall asks once whether Python may listen (allow private networks only)
"""
import argparse
import hmac
import io
import json
import re
import secrets
import socket
import time
import webbrowser
from http.cookies import SimpleCookie
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

import video

ROOT = Path(__file__).resolve().parents[2]
RUNS = ROOT / "gamedata" / "autoplay"
QUEUE = RUNS / "reports"
SAFE = re.compile(r"^[A-Za-z0-9_.\-]+$")
PAGE = Path(__file__).with_name("cockpit.html")
KEY_FILE = RUNS / "cockpit_key.txt"


def run_dirs() -> list[dict]:
    out = []
    if not RUNS.exists():
        return out
    for d in RUNS.iterdir():
        cues = d / "cues.jsonl"
        if not d.is_dir() or not cues.exists():
            continue
        info = {"tag": d.name, "mtime": cues.stat().st_mtime}
        try:
            info.update(json.loads((d / "run.json").read_text(encoding="utf-8")))
        except (OSError, ValueError):
            pass
        info.pop("args", None)
        info["live"] = time.time() - info["mtime"] < 20 and not ended(cues)
        out.append(info)
    return sorted(out, key=lambda r: r["mtime"], reverse=True)


def ended(cues: Path) -> bool:
    with open(cues, "rb") as f:
        f.seek(0, 2)
        f.seek(max(0, f.tell() - 4096))
        tail = f.read().decode("utf-8", "replace")
    return '"state": "ended"' in tail


def read_lines(path: Path, offset: int, limit: int = 4 << 20) -> tuple[list, int]:
    """Complete JSON lines from `offset` on (the writer may be mid-line), and the new offset."""
    if not path.exists():
        return [], 0
    size = path.stat().st_size
    if offset > size:
        offset = 0
    with open(path, "rb") as f:
        f.seek(offset)
        data = f.read(limit)
    end = data.rfind(b"\n") + 1
    out = []
    for line in data[:end].splitlines():
        try:
            out.append(json.loads(line))
        except ValueError:
            pass
    return out, offset + end


def tail(path: Path, n: int) -> str:
    if not path.exists():
        return ""
    with open(path, "rb") as f:
        f.seek(0, 2)
        f.seek(max(0, f.tell() - 96 * 1024))
        lines = f.read().decode("utf-8", "replace").splitlines()
    return "\n".join(lines[-n:])


_feed_cache: dict[Path, tuple[int, bytes]] = {}


def feed_jpeg(d: Path) -> bytes:
    """The run's latest live-view frame as a JPEG (re-encoded only when the BMP changed). The page
    fetches these one after the other: a dropped connection or a server restart cannot freeze it."""
    from PIL import Image
    feed = d / "feed.bmp"
    mt = feed.stat().st_mtime_ns
    cached = _feed_cache.get(d)
    if cached and cached[0] == mt:
        return cached[1]
    for _ in range(3):  # (caught mid-rename: try again)
        try:
            with Image.open(io.BytesIO(feed.read_bytes())) as im:  # (read at once: an open file blocks the game's rename)
                buf = io.BytesIO()
                im.convert("RGB").save(buf, "JPEG", quality=78)
            _feed_cache[d] = (mt, buf.getvalue())
            return buf.getvalue()
        except (OSError, ValueError):
            time.sleep(0.03)
    if cached:
        return cached[1]
    raise OSError("no feed frame")


def stream_feed(handler, d: Path) -> None:
    """The run's live view (RFOM_FEED's BMP, rewritten several times a second by the game) as an
    MJPEG stream: each new frame becomes one JPEG part (the page's live view; up to the game's 30 a
    second with the video switch on). Ends when the client goes away or the feed has not changed for 60 s."""
    from PIL import Image
    handler.send_response(200)
    handler.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
    handler.send_header("Cache-Control", "no-store")
    handler.end_headers()
    feed, last, idle_since = d / "feed.bmp", 0, time.time()
    try:
        while time.time() - idle_since < 60:
            try:
                mt = feed.stat().st_mtime_ns
            except OSError:
                mt = last
            if mt != last:
                try:
                    with Image.open(io.BytesIO(feed.read_bytes())) as im:  # (read at once: an open file blocks the game's rename)
                        buf = io.BytesIO()
                        im.convert("RGB").save(buf, "JPEG", quality=78)
                except (OSError, ValueError):  # (caught mid-rename)
                    time.sleep(0.03)
                    continue
                last, idle_since = mt, time.time()
                data = buf.getvalue()
                handler.wfile.write(b"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: " + str(len(data)).encode() + b"\r\n\r\n" + data + b"\r\n")
                handler.wfile.flush()
            time.sleep(0.008)
    except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
        pass


COMMANDS = {"act", "manual", "control", "video", "instruct", "clear_instruct", "ask", "capture", "menu_press", "load_level", "stop", "restart_level"}


def game_running() -> bool:
    import subprocess
    r = subprocess.run(["tasklist", "/FI", "IMAGENAME eq rfom.exe", "/NH"], capture_output=True, text=True)
    return "rfom.exe" in r.stdout


def start_run(body: dict) -> str:
    """A new bot run (no game may be running): at a level / checkpoint from levels.json, with the
    options the page sends (minutes, god, visible, sound)."""
    import subprocess
    import sys
    levels = json.loads((RUNS / "levels.json").read_text(encoding="utf-8")) if (RUNS / "levels.json").exists() else []
    level, checkpoint = str(body.get("level", "")), str(body.get("checkpoint", ""))
    known = {l["level"]: {c["name"] for c in l["checkpoints"]} for l in levels}
    if level and (level not in known or (checkpoint and checkpoint not in known[level])):
        raise ValueError("unknown level / checkpoint")
    args = [sys.executable, str(Path(__file__).with_name("autoplay.py")), "--minutes", str(float(body.get("minutes", 30)))]
    for flag in ("god", "visible", "sound"):
        if body.get(flag):
            args.append("--" + flag)
    if level:
        args += ["--level", level] + (["--checkpoint", checkpoint] if checkpoint else [])
    subprocess.Popen(args, cwd=ROOT, creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS | subprocess.CREATE_NEW_PROCESS_GROUP
                     | subprocess.DETACHED_PROCESS, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return " ".join(args[2:])


class Handler(BaseHTTPRequestHandler):
    key = ""  # (the access key for other computers; empty: this machine only)
    default_run = ""

    def do_POST(self):
        """The control panel: one command for a live run, appended to its commands.jsonl (the bot
        reads it within a second)."""
        u = urlparse(self.path)
        d = self.run_dir(parse_qs(u.query))
        if not self.allowed():
            return self.send(403, b"cockpit: open it with its access link (?key=...)", "text/plain")
        try:
            body = json.loads(self.rfile.read(min(int(self.headers.get("Content-Length", "0")), 4096)) or b"{}")
        except ValueError:
            body = {}
        if u.path == "/api/start":
            if game_running():
                return self.send(409, b"a game is running: restart the live run instead", "text/plain")
            try:
                return self.json({"ok": True, "args": start_run(body)})
            except (ValueError, OSError) as e:
                return self.send(400, str(e).encode(), "text/plain")
        if u.path != "/api/command" or not d or body.get("cmd") not in COMMANDS:
            return self.send(400, b"bad command", "text/plain")
        line = json.dumps({"t": time.time(), "cmd": body["cmd"], "arg": str(body.get("arg", ""))[:300]})
        with open(d / "commands.jsonl", "a", encoding="utf-8") as f:
            f.write(line + "\n")
        self.json({"ok": True})

    def log_message(self, *args):  # (quiet)
        pass

    def allowed(self) -> bool:
        """This machine always; other computers (--host) with the access key, from the link's ?key= or
        the cookie the page then keeps (the control panel can start runs and send pad presses)."""
        if not self.key or self.client_address[0] in ("127.0.0.1", "::1"):
            return True
        got = parse_qs(urlparse(self.path).query).get("key", [""])[0]
        if not got:
            c = SimpleCookie(self.headers.get("Cookie", ""))
            got = c["cockpit_key"].value if "cockpit_key" in c else ""
        return hmac.compare_digest(got.encode(), self.key.encode())

    def send(self, code: int, body: bytes, ctype: str, cookie: str = "") -> None:
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        if cookie:
            self.send_header("Set-Cookie", cookie)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def json(self, obj) -> None:
        self.send(200, json.dumps(obj).encode(), "application/json")

    def run_dir(self, q) -> Path | None:
        tag = q.get("run", [""])[0]
        return RUNS / tag if tag and SAFE.match(tag) and (RUNS / tag).is_dir() else None

    def do_GET(self):
        u = urlparse(self.path)
        q = parse_qs(u.query)
        if not self.allowed():
            return self.send(403, b"cockpit: open it with its access link (?key=...)", "text/plain")
        try:
            if u.path == "/":
                cookie = f"cockpit_key={self.key}; Path=/; HttpOnly; SameSite=Strict; Max-Age=31536000" if self.key and q.get("key") else ""
                return self.send(200, PAGE.read_bytes(), "text/html; charset=utf-8", cookie)
            if u.path == "/api/levels":
                p = RUNS / "levels.json"
                return self.json({"levels": json.loads(p.read_text(encoding="utf-8")) if p.exists() else [],
                                  "game_running": game_running()})
            if u.path == "/api/runs":
                return self.json({"runs": run_dirs(), "default": self.default_run})
            d = self.run_dir(q)
            if u.path == "/api/feed" and d:
                cues, off = read_lines(d / "cues.jsonl", int(q.get("off", ["0"])[0]))
                return self.json({"cues": cues, "off": off, "live": time.time() - (d / "cues.jsonl").stat().st_mtime < 20,
                                  "feed": (d / "feed.bmp").exists() and time.time() - (d / "feed.bmp").stat().st_mtime < 10})
            if u.path == "/video.mp4" and d and video.available():
                return video.stream(self, d)
            if u.path == "/api/video" and d:
                return self.json({"available": video.available(), **(video.hub(d).info() if video.available() else {})})
            if u.path == "/feed.mjpg" and d:
                return stream_feed(self, d)
            if u.path == "/feed.jpg" and d:
                return self.send(200, feed_jpeg(d), "image/jpeg")
            if u.path == "/api/log" and d:
                return self.json({"game": tail(d / "game.err.log", 60), "bot": tail(d / "bot.log", 40),
                                  "summary": (d / "summary.md").read_text(encoding="utf-8") if (d / "summary.md").exists() else ""})
            if u.path == "/api/reports":
                items, _ = read_lines(QUEUE / "index.jsonl", 0)
                tag = d.name if d else ""
                return self.json({"reports": [r for r in items if not tag or r.get("run") == tag][-200:]})
            if u.path == "/api/report":
                f = q.get("file", [""])[0]
                p = QUEUE / f
                if SAFE.match(f) and p.exists():
                    return self.send(200, p.read_bytes(), "text/plain; charset=utf-8")
            if u.path == "/quick" and d:  # (the quick-look frames, 320 x 180, as the model saw them)
                f = q.get("f", [""])[0]
                p = d / "quick" / f
                if SAFE.match(f) and p.suffix == ".jpg" and p.exists():
                    return self.send(200, p.read_bytes(), "image/jpeg")
            if u.path == "/shot" and d:
                f = q.get("f", [""])[0]
                p = d / "shots" / f
                if SAFE.match(f) and p.suffix == ".png" and p.exists():
                    return self.send(200, p.read_bytes(), "image/png")
            self.send(404, b"not found", "text/plain")
        except (OSError, ValueError) as e:
            self.send(500, str(e).encode(), "text/plain")


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--run", default="", help="a run tag (default: the newest, following new runs)")
    p.add_argument("--port", type=int, default=8765)
    p.add_argument("--open", action="store_true", help="open the page in the default browser")
    p.add_argument("--host", default="127.0.0.1", help="address to listen on: 0.0.0.0 for other computers on the network (they need the access key)")
    p.add_argument("--new-key", action="store_true", help="replace the access key (old links stop working)")
    a = p.parse_args()
    Handler.default_run = a.run
    Handler.key = ""
    if a.host not in ("127.0.0.1", "localhost", "::1"):
        if a.new_key or not KEY_FILE.exists():
            KEY_FILE.parent.mkdir(parents=True, exist_ok=True)
            KEY_FILE.write_text(secrets.token_urlsafe(18), encoding="utf-8")
        Handler.key = KEY_FILE.read_text(encoding="utf-8").strip()
    ThreadingHTTPServer.daemon_threads = True
    srv = ThreadingHTTPServer((a.host, a.port), Handler)
    url = f"http://127.0.0.1:{a.port}/" + (f"?run={a.run}" if a.run else "")
    print(f"cockpit: {url}", flush=True)
    if Handler.key:
        try:  # (this machine's network address: a UDP "connect" sends nothing)
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sk:
                sk.connect(("192.0.2.1", 9))
                lan = sk.getsockname()[0]
        except OSError:
            lan = socket.gethostbyname(socket.gethostname())
        print(f"cockpit from other computers: http://{lan}:{a.port}/?key={Handler.key}" + (f"&run={a.run}" if a.run else ""), flush=True)
    if a.open:
        webbrowser.open(url)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

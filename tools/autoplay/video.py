"""The cockpit's live view as H.264 video: each new frame of a run's feed.bmp (RFOM_FEED, rewritten by the game at
the live view's rate) goes into ffmpeg (bin\\ffmpeg.exe: NVENC on an NVIDIA GPU, its own encoder block beside the
3D engine; libx264 otherwise), whose fragmented MP4 (one fragment a frame, a keyframe every second) the page plays
through Media Source Extensions. One encoder per run, started by the first viewer and stopped 20 s after the last
one left or once the feed has been still for 60 s; every viewer gets the stream's init segment, the fragments since
the last keyframe (a picture at once) and then each fragment as it is made.

ffmpeg.exe is not in git (165 MB, GPL): get_ffmpeg.ps1 fetches the same build."""
import io
import queue
import struct
import subprocess
import threading
import time
from pathlib import Path

FFMPEG = Path(__file__).with_name("bin") / "ffmpeg.exe"
IDLE_VIEWERS_S, IDLE_FEED_S = 20, 60


def encoder_args(w: int, h: int, encoder: str) -> list[str]:
    rate = str(max(1_500_000, w * h * 12))  # (480 x 270: 1.6 Mbit/s; 960 x 540: 6.2)
    if encoder == "h264_nvenc":
        enc = ["-c:v", "h264_nvenc", "-preset", "p1", "-tune", "ull", "-zerolatency", "1", "-rc", "cbr", "-b:v", rate,
               "-forced-idr", "1"]  # (without it NVENC ignores the forced keyframes)
    else:
        enc = ["-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency", "-b:v", rate, "-threads", "2"]
    # (timestamps: the moment each frame arrived, the feed's rate varies; -bf 0: no frame waits for a later one)
    return [str(FFMPEG), "-hide_banner", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{w}x{h}",
            "-use_wallclock_as_timestamps", "1", "-i", "-", "-an", *enc, "-bf", "0", "-g", "600",
            "-force_key_frames", "expr:gte(t,n_forced*1)", "-pix_fmt", "yuv420p", "-fps_mode", "passthrough",
            "-f", "mp4", "-movflags", "empty_moov+default_base_moof+frag_every_frame", "-flush_packets", "1", "pipe:1"]


def nvenc_ok() -> bool:
    """Whether this machine's ffmpeg can open NVENC (an NVIDIA GPU and driver): a two-frame test."""
    try:
        r = subprocess.run([str(FFMPEG), "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i", "color=size=256x144:rate=30",
                            "-frames:v", "2", "-c:v", "h264_nvenc", "-f", "null", "-"], capture_output=True, timeout=20,
                           creationflags=subprocess.CREATE_NO_WINDOW)
        return r.returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


class Hub:
    """One run's encoder and its viewers."""

    def __init__(self, run_dir: Path, encoder: str):
        self.feed = run_dir / "feed.bmp"
        self.encoder = encoder
        self.lock = threading.Lock()
        self.viewers: set[queue.Queue] = set()
        self.init, self.gop = b"", []  # (ftyp + moov; the fragments since the last keyframe)
        self.codec, self.size = "", (0, 0)
        self.ready = threading.Event()
        self.thread: threading.Thread | None = None
        self.left_t = time.time()
        self.frames, self.bytes, self.t0 = 0, 0, time.time()

    def info(self) -> dict:
        dt = max(1e-3, time.time() - self.t0)
        return {"encoder": self.encoder, "codec": self.codec, "width": self.size[0], "height": self.size[1],
                "viewers": len(self.viewers), "fps": round(self.frames / dt, 1), "kbit_s": round(self.bytes * 8 / dt / 1000)}

    def join(self) -> queue.Queue:
        q: queue.Queue = queue.Queue(maxsize=900)
        with self.lock:
            self.viewers.add(q)
            if not self.thread or not self.thread.is_alive():
                self.ready.clear()
                self.thread = threading.Thread(target=self.run, name="video", daemon=True)
                self.thread.start()
        return q

    def leave(self, q: queue.Queue) -> None:
        with self.lock:
            self.viewers.discard(q)
            if not self.viewers:
                self.left_t = time.time()

    def start_for(self, q: queue.Queue) -> bytes | None:
        """A new viewer's first bytes (init segment + the current second), once the encoder has made them; what its
        queue got before is in them (broadcasts hold the same lock)."""
        if not self.ready.wait(10):
            return None
        with self.lock:
            while not q.empty():
                q.get_nowait()
            return self.init + b"".join(self.gop)

    def broadcast(self, frag: bytes, key: bool) -> None:
        with self.lock:
            self.gop = [frag] if key else self.gop + [frag]
            for q in list(self.viewers):
                try:
                    q.put_nowait(frag)
                except queue.Full:  # (a viewer that stopped reading: dropped, its page reconnects)
                    self.viewers.discard(q)
            self.frames += 1
            self.bytes += len(frag)

    def watching(self, q: queue.Queue) -> bool:
        with self.lock:
            return q in self.viewers

    def end_viewers(self) -> None:
        with self.lock:
            self.viewers.clear()  # (each viewer's loop sees it within a second)

    def frame(self, last_mt: int):
        """The feed's frame if it changed since last_mt: (mtime, width, height, rgb bytes), else None."""
        from PIL import Image
        try:
            mt = self.feed.stat().st_mtime_ns
            if mt == last_mt:
                return None
            with Image.open(io.BytesIO(self.feed.read_bytes())) as im:  # (read at once: an open file blocks the game's rename)
                rgb = im.convert("RGB")
                return mt, rgb.width, rgb.height, rgb.tobytes()
        except (OSError, ValueError):
            return None

    def run(self) -> None:
        """The first frame that comes (a feed still for IDLE_FEED_S: nothing to show), then encoders until nobody
        watches or the feed stops (a new frame size starts a new one)."""
        f, end = None, time.time() + IDLE_FEED_S
        while not f and time.time() < end:
            try:
                fresh = time.time() - self.feed.stat().st_mtime < 10
            except OSError:
                fresh = False
            f = self.frame(0) if fresh else None
            if not f:
                time.sleep(0.05)
        while f:
            f = self.encode(f)
        self.end_viewers()
        self.ready.clear()

    def encode(self, f):
        """One ffmpeg for frames of f's size: returns the first frame of another size, or None when it ended."""
        last_mt, w, h, first = f
        proc = subprocess.Popen(encoder_args(w, h, self.encoder), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW | subprocess.BELOW_NORMAL_PRIORITY_CLASS)
        with self.lock:
            self.init, self.gop, self.codec, self.size = b"", [], "", (w, h)
            self.frames, self.bytes, self.t0 = 0, 0, time.time()
        reader = threading.Thread(target=self.read, args=(proc,), name="video-out", daemon=True)
        reader.start()
        still_since, nxt = time.time(), None
        try:
            proc.stdin.write(first)
            proc.stdin.flush()
            while True:
                with self.lock:
                    if not self.viewers and time.time() - self.left_t > IDLE_VIEWERS_S:
                        break
                f = self.frame(last_mt)
                if not f:
                    if time.time() - still_since > IDLE_FEED_S or proc.poll() is not None:
                        break
                    time.sleep(0.004)
                    continue
                if (f[1], f[2]) != (w, h):  # (a new size: a new stream, the pages reconnect)
                    nxt = f
                    break
                last_mt, still_since = f[0], time.time()
                proc.stdin.write(f[3])
                proc.stdin.flush()
        except (OSError, ValueError):
            pass
        finally:
            try:
                proc.stdin.close()
            except OSError:
                pass
            try:
                proc.wait(5)
            except subprocess.TimeoutExpired:
                proc.kill()
            reader.join(5)
            self.end_viewers()
            self.ready.clear()
        return nxt

    def read(self, proc: subprocess.Popen) -> None:
        """ffmpeg's MP4 by top-level boxes: ftyp + moov make the init segment, each moof + mdat one fragment (a
        keyframe when its trun carries first-sample flags, as ffmpeg writes only for sync samples)."""
        out, init, pending = proc.stdout, b"", b""
        while True:
            head = out.read(8)
            if len(head) < 8:
                return
            size, typ = struct.unpack(">I4s", head)
            body = out.read(size - 8)
            if len(body) < size - 8:
                return
            box = head + body
            if typ in (b"ftyp", b"moov"):
                init += box
                if typ == b"moov":
                    i = box.find(b"avcC")
                    codec = "avc1." + box[i + 5:i + 8].hex().upper() if i > 0 else "avc1.42E01E"
                    with self.lock:
                        self.init, self.codec = init, codec
                    self.ready.set()
            elif typ == b"moof":
                pending = box
            elif typ == b"mdat" and pending:
                j = pending.find(b"trun")
                key = j > 0 and bool(int.from_bytes(pending[j + 5:j + 8], "big") & 4)
                self.broadcast(pending + box, key)
                pending = b""


_hubs: dict[Path, Hub] = {}
_hubs_lock = threading.Lock()
_encoder = ""


def hub(run_dir: Path) -> Hub:
    global _encoder
    with _hubs_lock:
        if not _encoder:
            _encoder = "h264_nvenc" if nvenc_ok() else "libx264"
        h = _hubs.get(run_dir)
        if not h:
            h = _hubs[run_dir] = Hub(run_dir, _encoder)
        return h


def available() -> bool:
    return FFMPEG.exists()


def stream(handler, run_dir: Path) -> None:
    """GET /video.mp4: the run's live video as one long fragmented MP4 (the codec string in X-Codec, for the page's
    MediaSource)."""
    h = hub(run_dir)
    q = h.join()
    try:
        start = h.start_for(q)
        if start is None:
            handler.send_response(503)
            handler.send_header("Content-Length", "0")
            handler.end_headers()
            return
        handler.send_response(200)
        handler.send_header("Content-Type", "video/mp4")
        handler.send_header("X-Codec", h.codec)
        handler.send_header("X-Encoder", h.encoder)
        handler.send_header("Cache-Control", "no-store")
        handler.end_headers()
        handler.wfile.write(start)
        handler.wfile.flush()
        while True:
            try:
                frag = q.get(timeout=1)
            except queue.Empty:
                if not h.watching(q):  # (the stream ended or this viewer fell too far behind: the page reconnects)
                    return
                continue
            handler.wfile.write(frag)
            handler.wfile.flush()
    except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError, OSError):
        pass
    finally:
        h.leave(q)

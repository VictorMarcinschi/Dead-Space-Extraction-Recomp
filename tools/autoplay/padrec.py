"""The runtime's raw pad record (RFOM_PAD_RECORD: '<poll> <seconds> d1 d2 rx ry lx ly l2 r2', hex after the seconds, a
line each time the state the game reads changes), decoded; and a follower that keeps the newest state of a file being
written. Used by record.py (the owner's recording sessions) and autoplay.py (snapshots while the owner has control).
"""
from pathlib import Path

# CELL_PAD digital1 / digital2 bits
D1 = {0x01: "select", 0x02: "l3", 0x04: "r3", 0x08: "start", 0x10: "up", 0x20: "right", 0x40: "down", 0x80: "left"}
D2 = {0x01: "l2", 0x02: "r2", 0x04: "l1", 0x08: "r1", 0x10: "triangle", 0x20: "circle", 0x40: "cross", 0x80: "square"}


def decode(line: str) -> dict | None:
    """'<poll> <seconds> d1 d2 rx ry lx ly l2 r2' (hex after the seconds) -> a state dict."""
    f = line.split()
    if len(f) != 10:
        return None
    try:
        poll, t = int(f[0]), float(f[1])
        d1, d2, rx, ry, lx, ly, l2, r2 = (int(x, 16) for x in f[2:])
    except ValueError:
        return None
    buttons = [n for b, n in D1.items() if d1 & b] + [n for b, n in D2.items() if d2 & b]
    return {"poll": poll, "t_game": t, "buttons": buttons, "lx": lx, "ly": ly, "rx": rx, "ry": ry, "l2": l2, "r2": r2}


class Follower:
    """The newest decoded state of a pad record being written (read incrementally)."""

    def __init__(self, path: Path):
        self.path, self.pos, self.partial, self.state = path, 0, b"", None

    def poll(self) -> dict | None:
        try:
            with open(self.path, "rb") as f:
                f.seek(self.pos)
                chunk = f.read()
        except OSError:
            return self.state
        self.pos += len(chunk)
        lines = (self.partial + chunk).split(b"\n")
        self.partial = lines.pop()
        for ln in lines:
            s = decode(ln.decode("ascii", "replace"))
            if s:
                self.state = s
        return self.state

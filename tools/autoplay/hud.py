"""Is the gameplay HUD on screen? Resistance 3 draws its compass at the bottom left in gameplay only:
cinematics, Bink movies, menus and loading screens have none. The test correlates the edges of that
corner of a 320 x 180 frame with a template of the compass's edges (edges, not brightness: the
compass over a sunlit wall is still found). The template is the median of many gameplay frames, built
from the bot's quick-look frames on this machine (game data: kept in gamedata, never committed).

On 4,300 quick-look frames the vision model had labelled: score >= 0.4 for 96.5 % of gameplay frames
(the misses: fences or foliage right behind the compass); the non-gameplay frames above it were mostly
mislabelled gameplay (chapter titles over play). Cinematics, movies and loading screens score ~0.

  python tools\\autoplay\\hud.py --build      (re)build the template from gamedata\\autoplay\\*\\quick
  python tools\\autoplay\\hud.py <jpg>...      scores
"""
import json
import sys
from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
RUNS = ROOT / "gamedata" / "autoplay"
TEMPLATE = RUNS / "hud_edge_template.npy"
THRESHOLD = 0.4
_t = None


def edges(img: Image.Image) -> np.ndarray:
    """Gradient magnitude of the HUD corner at 320 x 180 (game_profile.HUD_BOX: R3's compass, Heavenly Sword's emblem)."""
    from game_profile import HUD_BOX
    x0, y0, x1, y1 = HUD_BOX
    g = np.asarray(img.convert("L").resize((320, 180)), dtype=np.float32)[y0:y1, x0:x1]
    gx, gy = np.zeros_like(g), np.zeros_like(g)
    gx[:, 1:-1] = g[:, 2:] - g[:, :-2]
    gy[1:-1, :] = g[2:, :] - g[:-2, :]
    return np.hypot(gx, gy)


def build() -> int:
    """The median edge image of the quick-look frames the vision model called gameplay."""
    frames = []
    for cues in RUNS.glob("*/cues.jsonl"):
        q = cues.parent / "quick"
        if not q.is_dir():
            continue
        latest = {}
        for line in open(cues, encoding="utf-8"):
            if '"kind": "quick"' in line:
                c = json.loads(line)
                if c.get("img") and c.get("state") == "gameplay":
                    latest[c["img"]] = c
        frames += [q / f for f in latest if (q / f).exists()]
    if len(frames) < 200:
        raise SystemExit(f"hud: only {len(frames)} gameplay quick-look frames; run the bot first")
    t = np.median(np.stack([edges(Image.open(f)) for f in frames[::3]]), axis=0)
    TEMPLATE.parent.mkdir(parents=True, exist_ok=True)
    np.save(TEMPLATE, t)
    return len(frames[::3])


def score(img: Image.Image) -> float:
    """Correlation of the compass corner's edges with the template (~0.9 with the HUD, ~0 without)."""
    global _t
    if _t is None:
        if not TEMPLATE.exists():
            try:
                build()
            except SystemExit:
                # (a new game: no template until the sweeps have collected 200 gameplay quick looks; until then
                # every frame counts as HUD on screen — the draw count gates gameplay — then hud.py --build)
                return THRESHOLD
        t = np.load(TEMPLATE)
        t = t - t.mean()
        _t = t / np.linalg.norm(t)
    e = edges(img)
    e = e - e.mean()
    n = np.linalg.norm(e)
    return float((e * _t).sum() / n) if n > 1e-3 else 0.0


if __name__ == "__main__":
    if sys.argv[1:] == ["--build"]:
        print(f"template from {build()} frames -> {TEMPLATE}")
    else:
        for a in sys.argv[1:]:
            s = score(Image.open(a))
            print(f"{a}: {s:.2f} {'HUD' if s >= THRESHOLD else 'no HUD'}")

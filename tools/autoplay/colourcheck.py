"""Measured colour faults in a live frame (owner, 2026-10-30: these must always be flagged): surfaces in an
overly bright, clean, flat magenta or green, and colour noise (neighbouring pixels of unrelated
bright hues, three of them at least: rainbow speckles, stripes, blocks). Resistance 3's own palette is muted grey / brown / dusty
yellow and its fire is orange, so either is a renderer fault (the write-back's rainbow decals, a missing
texture drawn in a debug colour). The lowest quarter (HUD, the weapon's yellow strip) is left out.

  python tools\\autoplay\\colourcheck.py <png>...    fractions per frame, for calibration
"""
import sys
from pathlib import Path

import numpy as np
from PIL import Image

# hue bands in PIL's 0-255 hue scale (degrees * 255 / 360)
# (no yellow: the game's dominant colour, sunlit leaves, signs, the HUD; owner. A yellow object that is
# never yellow, a bright yellow tank, is the vision model's to flag: observer.COLOUR_RULE)
BANDS = {"magenta": (198, 241), "green": (53, 113)}
# Thresholds (fractions of the scene's pixels at 480 x 202). On 4,207 normal gameplay frames of the
# sweeps the highest were magenta 0, green 0.010 %, yellow 0.136 %, noise 0. Three-hue noise rule (2026-10-31):
# 700 sweep shots, flagged only the 6 taken while an RSX capture striped the output (0.10-0.23 %).
LIMITS = {"magenta": 0.0003, "green": 0.0005, "noise": 0.0003}  # (0.03 % = 29 pixels, about 5 x 6)


def _box3(a: np.ndarray) -> np.ndarray:
    """3 x 3 mean (edges left as they are)."""
    out = a.copy()
    s = sum(a[1 + dy:a.shape[0] - 1 + dy, 1 + dx:a.shape[1] - 1 + dx] for dy in (-1, 0, 1) for dx in (-1, 0, 1))
    out[1:-1, 1:-1] = s / 9.0
    return out


def _boxn(a: np.ndarray, r: int) -> np.ndarray:
    """(2r+1) x (2r+1) mean, clipped at the edges (summed-area table)."""
    p = np.pad(a, ((r + 1, r), (r + 1, r)), mode="edge").cumsum(0).cumsum(1)
    k = 2 * r + 1
    return (p[k:, k:] - p[:-k, k:] - p[k:, :-k] + p[:-k, :-k]) / (k * k)


def measure(img: Image.Image) -> dict:
    """Fractions of the scene area (upper three quarters) per finding."""
    img = img.convert("RGB")
    if img.width > 480:
        img = img.resize((480, round(img.height * 480 / img.width)), Image.BILINEAR)
    hsv = np.asarray(img.convert("HSV"), dtype=np.float32)
    hsv = hsv[: hsv.shape[0] * 3 // 4]
    h, s, v = hsv[..., 0], hsv[..., 1], hsv[..., 2]
    n = h.size
    out = {}
    # clean: vivid, bright, and flat (3 x 3 standard deviation of brightness and hue small)
    vstd = np.sqrt(np.maximum(_box3(v * v) - _box3(v) ** 2, 0))
    hstd = np.sqrt(np.maximum(_box3(h * h) - _box3(h) ** 2, 0))
    vivid = (s >= 0.6 * 255) & (v >= 0.6 * 255) & (vstd < 10) & (hstd < 6)
    # (a pink hotspot inside a red beam or glow is additive light, not a debug colour: magenta with a quarter of
    # its 17 x 17 neighbourhood bright saturated red is left out, sw_stlouisambush_01_01's laser core)
    red = ((h <= 12) | (h >= 243)) & (s >= 0.6 * 255) & (v >= 0.5 * 255)  # (red to crimson; magenta ends at 241)
    near_red = _boxn(red.astype(np.float32), 8) >= 0.25
    for name, (lo, hi) in BANDS.items():
        band = vivid & (h >= lo) & (h <= hi)
        if name == "magenta":
            band &= ~near_red
        out[name] = float(np.count_nonzero(band)) / n
    # noise: coloured pixels whose 3 x 3 neighbourhood holds coloured pixels of three hues at least 120 degrees
    # apart (sectors 0 / 2 / 4 or 1 / 3 / 5): rainbow speckles, stripes, blocks. Two hues side by side are
    # effects (red burst on blue Chimera arcs, sw_haven_traversal_boat_07; a red prompt on a teal creature,
    # repro_base_4; orange sparks, ab_merge4_base: 0.03-0.05 % under the old two-hue rule, 0 now). The
    # striped capture output of boat_01 / boat_04 scores 0.21 %. The 480 px feed is box-filtered, which
    # mutes single-pixel noise, so the bar is low.
    col = (s >= 0.4 * 255) & (v >= 0.3 * 255)
    sector = np.where(col, (h * 6 // 256).astype(np.int32), -1)
    rows, cols = h.shape
    present = np.zeros((6, rows - 2, cols - 2), bool)
    for dy in range(3):
        for dx in range(3):
            sl = sector[dy:dy + rows - 2, dx:dx + cols - 2]
            for k in range(6):
                present[k] |= sl == k
    rainbow = ((present[0] & present[2] & present[4]) | (present[1] & present[3] & present[5])) & col[1:-1, 1:-1]
    out["noise"] = float(np.count_nonzero(rainbow)) / n
    return out


def flat_dark(img: Image.Image, dark: int = 20, std_max: float = 1.6, bright: float = 0.15) -> tuple[float, float]:
    """The largest connected region above the HUD that is dark (luma < dark) and dead flat (standard
    deviation <= std_max) in a frame that is at least `bright` above 150: (fraction of the frame, its
    deviation). A leaf in shade keeps its veins; the black leaf shapes of sw_haven_town_defense_04
    (00016-00034, luma 12-16, deviation 1.35, 7 % of the frame) did not: a surface without light or
    ambient (main session). On 5,143 sweep shots 9 reach 3 %, the black leaves among them."""
    g = np.asarray(img.convert("L").resize((160, 90), Image.BILINEAR), dtype=np.float32)[: 90 * 3 // 4]
    if (g > 150).mean() < bright:
        return 0.0, 0.0
    m = g < dark
    seen = np.zeros_like(m)
    best = (0.0, 0.0)
    h, w = m.shape
    for y0, x0 in zip(*np.nonzero(m)):
        if seen[y0, x0]:
            continue
        stack, pix = [(y0, x0)], []
        seen[y0, x0] = True
        while stack:
            y, x = stack.pop()
            pix.append(g[y, x])
            for dy, dx in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                yy, xx = y + dy, x + dx
                if 0 <= yy < h and 0 <= xx < w and m[yy, xx] and not seen[yy, xx]:
                    seen[yy, xx] = True
                    stack.append((yy, xx))
        frac, sd = len(pix) / (160 * 90), float(np.std(pix))
        if sd <= std_max and frac > best[0]:
            best = (frac, sd)
    return best


def verdict(m: dict) -> str:
    """'' or the fault in words."""
    hits = [k for k in BANDS if m[k] >= LIMITS[k]]
    if hits:
        k = max(hits, key=lambda k: m[k] / LIMITS[k])
        return f"bright flat {k} over {100 * m[k]:.2f} % of the scene"
    if m["noise"] >= LIMITS["noise"]:
        return f"colour noise over {100 * m['noise']:.2f} % of the scene"
    return ""


if __name__ == "__main__":
    for a in sys.argv[1:]:
        m = measure(Image.open(a))
        print(f"{Path(a).name}: " + " ".join(f"{k} {100 * x:.2f}%" for k, x in m.items()) + (f"  -> {verdict(m)}" if verdict(m) else ""))

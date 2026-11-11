"""Behaviour cloning: a small network learns the owner's pad input from the recorded frames (record.py).

Input: the last 3 frames of a recording (320 x 180 JPEGs, here scaled to 160 x 90, RGB, stacked: 9
channels). Output: each stick axis (lx, ly, rx, ry) as 7 bins (classification: the softmax gives a
confidence for the vision-model fallback) and the buttons as independent probabilities. Only gameplay
frames (hud.py score >= 0.4 for the frame and its neighbours) are used. Validation: the last 15 % of
each recording in time (neighbouring frames are near copies: a random split would flatter), against
baselines (the most common bin per axis; never pressing a button).

  python tools\\autoplay\\train.py [--epochs 20] [--recordings rec_a,rec_b]

The model (game-derived) goes to gamedata\\models\\policy_<date>.pt with its metrics; never committed.
"""
import argparse
import json
import time
from pathlib import Path

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
REC = ROOT / "gamedata" / "recordings"
MODELS = ROOT / "gamedata" / "models"
W, H, STACK = 160, 90, 3
AXES = ["lx", "ly", "rx", "ry"]
BINS = np.array([-1.0, -0.6, -0.25, 0.0, 0.25, 0.6, 1.0])  # (stick value -> nearest bin)
BUTTONS = ["r1", "l1", "square", "r2", "cross", "l2", "triangle", "r3", "circle", "l3"]
HUD = 0.4


def stick(v: int) -> float:
    return max(-1.0, min(1.0, (v - 128) / 127.0))


def load(names: list[str]) -> tuple[np.ndarray, list, np.ndarray, np.ndarray]:
    """Frames (N, H, W, 3 uint8), the usable sample indices per recording (train / validation split),
    stick bins (N, 4) and buttons (N, len(BUTTONS))."""
    frames, axes, buttons, train, val = [], [], [], [], []
    for name in names:
        rows = [json.loads(l) for l in open(REC / name / "index.jsonl", encoding="utf-8") if l.strip()]
        base = len(frames)
        hud = np.array([r.get("hud", 0) for r in rows])
        ok = np.array([r.get("pad") is not None for r in rows])
        game = np.array([hud[max(0, i - 2):i + 3].mean() >= HUD for i in range(len(rows))]) & ok  # (smoothed: single misses bridged)
        for r in rows:
            frames.append(np.asarray(Image.open(REC / name / "frames" / f"{r['n']:06d}.jpg").convert("RGB").resize((W, H), Image.BILINEAR)))
            p = r.get("pad") or {"lx": 128, "ly": 128, "rx": 128, "ry": 128, "buttons": []}
            axes.append([int(np.abs(BINS - stick(p[a])).argmin()) for a in AXES])
            buttons.append([1.0 if b in p["buttons"] else 0.0 for b in BUTTONS])
        usable = [base + i for i in range(STACK - 1, len(rows)) if game[i] and game[i - STACK + 1]]
        cut = int(len(usable) * 0.85)
        train += usable[:cut]
        val += usable[cut + 8:]  # (a gap: the first validation frames are not the last training ones' neighbours)
        print(f"{name}: {len(rows)} frames, {len(usable)} gameplay samples")
    return np.stack(frames), (train, val), np.array(axes), np.array(buttons, dtype=np.float32)


class Policy(nn.Module):
    def __init__(self):
        super().__init__()
        c = 3 * STACK
        self.conv = nn.Sequential(
            nn.Conv2d(c, 32, 5, 2, 2), nn.BatchNorm2d(32), nn.ReLU(),
            nn.Conv2d(32, 64, 3, 2, 1), nn.BatchNorm2d(64), nn.ReLU(),
            nn.Conv2d(64, 96, 3, 2, 1), nn.BatchNorm2d(96), nn.ReLU(),
            nn.Conv2d(96, 128, 3, 2, 1), nn.BatchNorm2d(128), nn.ReLU(),
            nn.AdaptiveAvgPool2d((3, 5)))  # (keeps where things are: aiming needs left / right)
        self.fc = nn.Sequential(nn.Flatten(), nn.Linear(128 * 15, 256), nn.ReLU(), nn.Dropout(0.3))
        self.axes = nn.Linear(256, len(AXES) * len(BINS))
        self.buttons = nn.Linear(256, len(BUTTONS))

    def forward(self, x):
        h = self.fc(self.conv(x))
        return self.axes(h).view(-1, len(AXES), len(BINS)), self.buttons(h)


def batch(frames, idx, device, augment=False):
    x = np.stack([np.concatenate([frames[i - k] for k in range(STACK)], axis=2) for i in idx])  # (B, H, W, 9)
    x = torch.from_numpy(x).to(device).permute(0, 3, 1, 2).float() / 255.0
    if augment:  # (brightness / contrast jitter: the game's lighting varies a lot)
        x = (x - 0.5) * (1 + 0.2 * (torch.rand(len(idx), 1, 1, 1, device=device) - 0.5)) + 0.5 \
            + 0.1 * (torch.rand(len(idx), 1, 1, 1, device=device) - 0.5)
    return x


def evaluate(model, frames, idx, axes, buttons, device):
    model.eval()
    hits, conf, probs = np.zeros(len(AXES)), [], []
    with torch.no_grad():
        for s in range(0, len(idx), 256):
            b = idx[s:s + 256]
            la, lb = model(batch(frames, b, device))
            pa = la.softmax(-1).cpu().numpy()
            hits += (pa.argmax(-1) == axes[b]).sum(0)
            conf.append(pa.max(-1).mean(-1))
            probs.append(torch.sigmoid(lb).cpu().numpy())
    probs = np.concatenate(probs)
    acc = hits / len(idx)
    f1 = {}
    for j, name in enumerate(BUTTONS):
        y = buttons[idx, j] > 0.5
        p = probs[:, j] > 0.5
        tp, fp, fn = (y & p).sum(), (~y & p).sum(), (y & ~p).sum()
        f1[name] = round(float(2 * tp / max(1, 2 * tp + fp + fn)), 3) if y.sum() >= 5 else None
    return acc, float(np.concatenate(conf).mean()), f1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--recordings", default="", help="comma-separated session names (default: all in gamedata/recordings)")
    ap.add_argument("--epochs", type=int, default=20)
    ap.add_argument("--batch", type=int, default=128)
    a = ap.parse_args()
    names = a.recordings.split(",") if a.recordings else sorted(p.name for p in REC.iterdir() if (p / "index.jsonl").exists())
    frames, (train, val), axes, buttons = load(names)
    device = "cuda" if torch.cuda.is_available() else "cpu"
    print(f"{len(train)} training / {len(val)} validation samples on {device}")
    # baselines on the validation part: the most common training bin per axis; never pressing
    common = [np.bincount(axes[train, k], minlength=len(BINS)).argmax() for k in range(len(AXES))]
    base_acc = [(axes[val, k] == common[k]).mean() for k in range(len(AXES))]
    print("baseline axis accuracy (most common bin):", dict(zip(AXES, np.round(base_acc, 3))))
    model = Policy().to(device)
    opt = torch.optim.AdamW(model.parameters(), lr=1e-3, weight_decay=1e-4)
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, a.epochs)
    pos = torch.tensor(np.clip((1 - buttons[train].mean(0)) / np.maximum(buttons[train].mean(0), 1e-3), 1, 30),
                       dtype=torch.float32, device=device)  # (rare buttons weigh more)
    rng = np.random.default_rng(0)
    t0, best = time.time(), None
    for ep in range(a.epochs):
        model.train()
        order = rng.permutation(train)
        for s in range(0, len(order), a.batch):
            b = order[s:s + a.batch]
            la, lb = model(batch(frames, b, device, augment=True))
            loss = F.cross_entropy(la.reshape(-1, len(BINS)), torch.from_numpy(axes[b]).to(device).reshape(-1)) \
                + F.binary_cross_entropy_with_logits(lb, torch.from_numpy(buttons[b]).to(device), pos_weight=pos)
            opt.zero_grad()
            loss.backward()
            opt.step()
        sched.step()
        acc, conf, f1 = evaluate(model, frames, val, axes, buttons, device)
        print(f"epoch {ep + 1}: loss {loss.item():.3f}, axis accuracy {dict(zip(AXES, np.round(acc, 3)))}, mean confidence {conf:.2f}", flush=True)
        if best is None or acc.mean() > best[0]:
            best = (acc.mean(), {k: v.detach().cpu().clone() for k, v in model.state_dict().items()}, acc, conf, f1, ep + 1)
    MODELS.mkdir(parents=True, exist_ok=True)
    out = MODELS / f"policy_{time.strftime('%Y%m%d_%H%M')}.pt"
    metrics = {"recordings": names, "train": len(train), "val": len(val), "epoch": best[5],
               "axis_accuracy": dict(zip(AXES, np.round(best[2], 3).tolist())), "baseline": dict(zip(AXES, np.round(base_acc, 3).tolist())),
               "mean_confidence": round(best[3], 3), "button_f1": best[4], "bins": BINS.tolist(), "buttons": BUTTONS,
               "size": [W, H, STACK], "minutes": round((time.time() - t0) / 60, 1)}
    torch.save({"state": best[1], "metrics": metrics}, out)
    (out.with_suffix(".json")).write_text(json.dumps(metrics, indent=1), encoding="utf-8")
    print(json.dumps(metrics, indent=1))
    print(f"model: {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

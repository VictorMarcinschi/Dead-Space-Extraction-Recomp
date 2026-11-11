"""The trained policy (train.py) driving the pad at 8 decisions a second from the live-view frames: sticks
as the bins the network picks, buttons above probability 0.5. Its softmax confidence decides whether it
drives at all: movement below CONF_MOVE for two ticks in a row hands control back to the bot (explorer +
vision model); looking below CONF_LOOK keeps the right stick centred.
"""
from collections import deque
from pathlib import Path

import numpy as np
import torch
from PIL import Image

import train as T

CONF_MOVE = 0.6   # (on the held-out frames: movement direction right 86-88 % when the model is this sure)
CONF_LOOK = 0.5


class PolicyRunner:
    def __init__(self, path: Path):
        ck = torch.load(path, map_location="cpu", weights_only=False)
        self.device = "cuda" if torch.cuda.is_available() else "cpu"
        self.model = T.Policy().to(self.device)
        self.model.load_state_dict(ck["state"])
        self.model.eval()
        self.metrics = ck.get("metrics", {})
        self.hist: deque = deque(maxlen=T.STACK)

    def reset(self) -> None:
        self.hist.clear()

    def decide(self, img: Image.Image) -> dict | None:
        """One decision from the newest frame (None until 3 frames are in): stick values 0..255 as the
        runtime takes them, buttons, and the per-axis confidence."""
        self.hist.append(np.asarray(img.convert("RGB").resize((T.W, T.H), Image.BILINEAR)))
        if len(self.hist) < T.STACK:
            return None
        x = np.concatenate([self.hist[-1 - k] for k in range(T.STACK)], axis=2)[None]  # (current frame first, as in training)
        x = torch.from_numpy(x).to(self.device).permute(0, 3, 1, 2).float() / 255.0
        with torch.no_grad():
            la, lb = self.model(x)
        p = la.softmax(-1)[0].cpu().numpy()
        conf = p.max(-1)
        vals = T.BINS[p.argmax(-1)]
        sticks = {a: int(round(min(255, max(0, 128 + 127 * v)))) for a, v in zip(T.AXES, vals)}
        for k, a in enumerate(T.AXES):
            if a in ("rx", "ry") and conf[k] < CONF_LOOK:
                sticks[a] = 128
        probs = torch.sigmoid(lb)[0].cpu().numpy()
        buttons = [b for b, q in zip(T.BUTTONS, probs) if q > 0.5]
        move_conf = float(min(conf[0], conf[1]))
        return {"sticks": sticks, "buttons": buttons, "conf": dict(zip(T.AXES, np.round(conf, 2).tolist())),
                "move_conf": move_conf, "confident": move_conf >= CONF_MOVE}

    @staticmethod
    def items(d: dict, seconds: float = 0.15) -> str:
        """RFOM_PAD_LIVE items holding the decision for `seconds`."""
        span = f"0-{seconds:.2f}"
        parts = [f"{span}:{a}={v}" for a, v in d["sticks"].items() if v != 128]
        parts += [f"{span}:{b}" for b in d["buttons"]]
        return ",".join(parts)

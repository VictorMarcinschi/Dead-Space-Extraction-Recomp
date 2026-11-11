"""NVIDIA's NitroGen (open gaming foundation model, github.com/MineDojo/NitroGen, weights huggingface.co/nvidia/NitroGen,
NVIDIA non-commercial licence) as the bot's policy: the newest live-view frame squashed to 256x256 in, a chunk of 18
gamepad states (1/60 s each: two sticks, 21 buttons in Xbox terms) out. The bot plays the first part of each chunk
until the next frame arrives (receding horizon, 8 decisions a second) instead of NitroGen's own play script, which
pauses the game through a DLL speed hack and drives a virtual Xbox pad (ViGEm); here the states go into
RFOM_PAD_LIVE like the trained policy's (policy.py, same interface).

Nothing is downloaded at run time: the SigLIP2 vision tower is built from the checkpoint's own weights with the
google/siglip2-large-patch16-256 shape (NitroGen's code would fetch that model from the Hub first and then
overwrite it), and the image processor is that model's fixed 256x256 resize with mean / std 0.5.

  python tools/autoplay/autoplay.py --policy nitrogen ...            (D:/tools/models/nitrogen/ng.pt)
  python tools/autoplay/autoplay.py --policy nitrogen:<path/ng.pt> ...
The code is a clone of the repository (RFOM_NITROGEN_REPO, default D:/tools/NitroGen), not installed: only its
model-side modules are imported (torch, transformers, diffusers, einops, pydantic, polars, pyyaml in the venv).
"""
import os
import sys
from pathlib import Path

import numpy as np
import torch
from PIL import Image

REPO = Path(os.environ.get("RFOM_NITROGEN_REPO") or "D:/tools/NitroGen")
CKPT = Path("D:/tools/models/nitrogen/ng.pt")
STEP = 1 / 60  # (one action per 1/60 s: NitroGen's play script steps the game at 60 fps per action)
STEPS = int(os.environ.get("RFOM_NITROGEN_STEPS") or 4)  # (flow-matching steps; the checkpoint says 16: 128 -> 39 ms on an idle
               # RTX 5080, and 4-step chunks differ from 16-step ones less than two 16-step samples of the same frame do)
DEAD = 8       # (stick values within this of centre are centre: the model's idle sticks wander by a few counts)

# NitroGen's Xbox-style buttons -> R3's PS3 layout (fire R1, aim L1, grenade R2, alt fire L2, jump cross, crouch
# circle, reload / use square, weapon triangle, sprint L3, melee R3). START / BACK / GUIDE are never pressed (menus);
# RIGHT_UP / _BOTTOM / _LEFT / _RIGHT are tokens of NitroGen's token set the play script never maps either.
BUTTON_MAP = {
    "RIGHT_TRIGGER": "r1", "LEFT_TRIGGER": "l1", "RIGHT_SHOULDER": "r2", "LEFT_SHOULDER": "l2",
    "SOUTH": "cross", "EAST": "circle", "WEST": "square", "NORTH": "triangle",
    "LEFT_THUMB": "l3", "RIGHT_THUMB": "r3",
    "DPAD_UP": "up", "DPAD_DOWN": "down", "DPAD_LEFT": "left", "DPAD_RIGHT": "right",
}


def _vision_tower(state: dict):
    """SigLIP2-large-patch16-256 (fixed resolution) vision model with the shape the checkpoint holds, no Hub access."""
    from transformers import SiglipVisionConfig, SiglipVisionModel
    w = state["vision_encoder.embeddings.patch_embedding.weight"]
    layers = 1 + max(int(k.split(".")[3]) for k in state if k.startswith("vision_encoder.encoder.layers."))
    hidden, patch = w.shape[0], w.shape[2]
    cfg = SiglipVisionConfig(hidden_size=hidden, intermediate_size=state["vision_encoder.encoder.layers.0.mlp.fc1.weight"].shape[0],
                             num_hidden_layers=layers, num_attention_heads=hidden // 64, patch_size=patch,
                             image_size=patch * int(round(state["vision_encoder.embeddings.position_embedding.weight"].shape[0] ** 0.5)),
                             hidden_act="gelu_pytorch_tanh", layer_norm_eps=1e-6)
    m = SiglipVisionModel(cfg)
    if not hasattr(m, "vision_model"):  # (transformers 5 flattened it: the model holds embeddings / encoder / head itself)
        object.__setattr__(m, "vision_model", m)
    return m


class NitroGenRunner:
    def __init__(self, path: Path = CKPT):
        if str(REPO) not in sys.path:
            sys.path.insert(0, str(REPO))
        import transformers
        from nitrogen.cfg import CkptConfig
        from nitrogen.flow_matching_transformer import nitrogen as ngm
        from nitrogen.mm_tokenizers import NitrogenTokenizer
        from nitrogen.shared import BUTTON_ACTION_TOKENS
        ck = torch.load(path, map_location="cpu", weights_only=False)
        cfg = CkptConfig.model_validate(ck["ckpt_config"])
        state = ck["model"]
        real = transformers.SiglipVisionModel.from_pretrained
        ngm.SiglipVisionModel.from_pretrained = staticmethod(lambda name, *a, **k: _vision_tower(state))
        try:
            cfg.tokenizer_cfg.training = False
            self.tokenizer = NitrogenTokenizer(cfg.tokenizer_cfg)
            self.model = ngm.NitroGen(config=cfg.model_cfg, game_mapping=None)
        finally:
            ngm.SiglipVisionModel.from_pretrained = real
        self.model.load_state_dict(state)
        del ck, state
        self.model.eval()
        self.model.num_inference_timesteps = STEPS
        self.tokenizer.eval()
        self.device = "cuda"
        self.model.to(self.device)
        self.tokens = list(BUTTON_ACTION_TOKENS)
        self.ctx = cfg.modality_cfg.frame_per_sample
        self.metrics = {"model": "nitrogen", "checkpoint": str(path), "horizon": cfg.model_cfg.action_horizon, "steps": STEPS}
        self.last_ms = 0.0
        self.chunk(Image.new("RGB", (256, 256)))  # (CUDA warm-up: the first prediction takes ~12 s)

    def reset(self) -> None:
        pass

    @torch.inference_mode()
    def chunk(self, img: Image.Image) -> dict:
        """One prediction: j_left / j_right (n, 2) in [-1, 1] (y down positive, as the play script hands them to
        vgamepad after its Windows inversion) and buttons (n, 21) 0 / 1."""
        x = np.asarray(img.convert("RGB").resize((256, 256), Image.BILINEAR), dtype=np.float32) / 255.0
        frames = ((torch.from_numpy(x).permute(2, 0, 1) - 0.5) / 0.5)[None].repeat(self.ctx, 1, 1, 1).to(self.device)
        dropped = torch.zeros((self.ctx,), dtype=torch.bool, device=self.device)
        dropped[:-1] = True
        data = self.tokenizer.encode({"frames": frames, "dropped_frames": dropped, "game": None})
        for k, v in data.items():
            if isinstance(v, torch.Tensor):
                data[k] = v.unsqueeze(0).to(self.device)
            elif isinstance(v, np.ndarray):
                data[k] = torch.tensor(v, device=self.device).unsqueeze(0)
            else:
                data[k] = [v]
        t0 = torch.cuda.Event(enable_timing=True), torch.cuda.Event(enable_timing=True)
        t0[0].record()
        with torch.autocast(device_type="cuda", dtype=torch.bfloat16):
            out = self.tokenizer.decode(self.model.get_action(data, old_layout=False))
        t0[1].record()
        torch.cuda.synchronize()
        self.last_ms = t0[0].elapsed_time(t0[1])
        return {k: out[k].squeeze(0).float().cpu().numpy() for k in ("j_left", "j_right", "buttons")}

    def decide(self, img: Image.Image) -> dict:
        """The policy.PolicyRunner interface: the first state as sticks / buttons (for the bot's still / press counts),
        the whole chunk for items(). NitroGen has no confidence: it always drives."""
        c = self.chunk(img)
        states = []
        for jl, jr, b in zip(c["j_left"], c["j_right"], c["buttons"]):
            sticks = {a: int(round(min(255, max(0, 128 + 127 * float(v))))) for a, v in
                      zip(("lx", "ly", "rx", "ry"), (jl[0], jl[1], jr[0], jr[1]))}
            sticks = {a: 128 if abs(v - 128) <= DEAD else v for a, v in sticks.items()}
            buttons = sorted({BUTTON_MAP[t] for t, on in zip(self.tokens, b) if on > 0.5 and t in BUTTON_MAP})
            states.append((sticks, buttons))
        return {"sticks": states[0][0], "buttons": states[0][1], "states": states, "conf": {}, "move_conf": 1.0,
                "confident": True, "ms": round(self.last_ms, 1)}

    @staticmethod
    def items(d: dict, seconds: float = 0.15) -> str:
        """RFOM_PAD_LIVE items for `seconds` of the chunk (runs of equal states merged into one span each), starting
        where the game is by the time they arrive: the prediction's own time into the chunk (the frame is that old)."""
        skip = min(len(d["states"]) - 1, int(round(d.get("ms", 0) / 1000 / STEP)))
        states = d["states"][skip:]
        parts, n = [], max(1, min(len(states), int(round(seconds / STEP))))
        for name in ("lx", "ly", "rx", "ry"):
            vals = [s[0][name] for s in states[:n]]
            i = 0
            while i < n:
                j = i
                while j + 1 < n and abs(vals[j + 1] - vals[i]) <= 4:
                    j += 1
                if vals[i] != 128:
                    parts.append(f"{i * STEP:.3f}-{(j + 1) * STEP:.3f}:{name}={vals[i]}")
                i = j + 1
        for b in sorted({b for s in states[:n] for b in s[1]}):
            on = [b in s[1] for s in states[:n]]
            i = 0
            while i < n:
                if not on[i]:
                    i += 1
                    continue
                j = i
                while j + 1 < n and on[j + 1]:
                    j += 1
                parts.append(f"{i * STEP:.3f}-{(j + 1) * STEP:.3f}:{b}")
                i = j + 1
        return ",".join(parts)

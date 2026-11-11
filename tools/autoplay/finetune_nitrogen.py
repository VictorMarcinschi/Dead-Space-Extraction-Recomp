"""Fine-tunes NVIDIA's NitroGen (policy_nitrogen.py) on the owner's recorded play (record.py): each gameplay frame
of a recording (320 x 180 live view, 8 a second) with the 18 pad states that follow it at 1/60 s steps, read from
the recording's raw pad record (pad.txt, the game's polls at 30 Hz, held between polls), starting NitroGen's
action shift (3 steps) after the frame, in NitroGen's action layout (21 Xbox-named buttons mapped back from the
PS3 pad as policy_nitrogen.BUTTON_MAP, then left and right stick in [-1, 1], y down positive). Same objective as
NitroGen's pre-training (flow matching: MSE of the predicted velocity); the SigLIP2 vision tower stays frozen,
everything after it (projector, VL mixing, DiT, action encoder / decoder) is trained.

Validation as train.py: the last 15 % of each recording in time. Reported for the checkpoint before training and
after each epoch: the flow loss on fixed noise, and from sampled 4-step chunks the first state's stick direction
(left stick: moving or not and which way; right stick: turning or not and which way) and button F1 against the
owner's.

  python tools\\autoplay\\finetune_nitrogen.py [--epochs 3] [--recordings rec_a,rec_b] [--batch 16] [--lr 1e-5]

Output (game-derived, never committed): gamedata\\models\\nitrogen_ft_<date>.pt (same layout as ng.pt, so
`autoplay.py --policy nitrogen:<that file>` drives with it) and its metrics as .json next to it.
GPU-heavy: only while no sweep run plays (own HOLD).
"""
import argparse
import json
import time
from pathlib import Path

import numpy as np
import torch
from PIL import Image

import policy_nitrogen as PN

ROOT = Path(__file__).resolve().parents[2]
REC = ROOT / "gamedata" / "recordings"
MODELS = ROOT / "gamedata" / "models"
HORIZON, SHIFT = 18, 3
D1 = {0x02: "l3", 0x04: "r3", 0x10: "up", 0x20: "right", 0x40: "down", 0x80: "left"}
D2 = {0x01: "l2", 0x02: "r2", 0x04: "l1", 0x08: "r1", 0x10: "triangle", 0x20: "circle", 0x40: "cross", 0x80: "square"}
PS3_TO_TOKEN = {v: k for k, v in PN.BUTTON_MAP.items()}


def pad_record(path: Path):
    """pad.txt rows (game seconds, d1, d2, rx, ry, lx, ly) sorted by time."""
    rows = []
    for line in open(path, encoding="ascii"):
        p = line.split()
        if len(p) >= 8:
            rows.append((float(p[1]), *(int(x, 16) for x in p[2:8])))
    rows.sort(key=lambda r: r[0])
    return np.array(rows, dtype=np.float64)


def chunk_at(pad: np.ndarray, t0: float, tokens: list[str]):
    """The 18 states from t0 + SHIFT / 60 on: buttons (18, 21), j_left (18, 2), j_right (18, 2)."""
    ts = t0 + (SHIFT + np.arange(HORIZON)) * PN.STEP
    idx = np.clip(np.searchsorted(pad[:, 0], ts, side="right") - 1, 0, len(pad) - 1)
    b = np.zeros((HORIZON, len(tokens)), np.float32)
    jl, jr = np.zeros((HORIZON, 2), np.float32), np.zeros((HORIZON, 2), np.float32)
    col = {t: i for i, t in enumerate(tokens)}
    for k, r in enumerate(pad[idx]):
        d1, d2 = int(r[1]), int(r[2])
        for bits, names in ((d1, D1), (d2, D2)):
            for bit, name in names.items():
                if bits & bit and name in PS3_TO_TOKEN:
                    b[k, col[PS3_TO_TOKEN[name]]] = 1
        rx, ry, lx, ly = (np.clip((r[3 + i] - 128) / 127.0, -1, 1) for i in range(4))
        jl[k], jr[k] = (lx, ly), (rx, ry)
    return b, jl, jr


def load(names: list[str], tokens: list[str]):
    """Frames (N, 256, 256, 3 uint8) and targets, split per recording: the last 15 % in time is validation."""
    frames, B, JL, JR, train, val = [], [], [], [], [], []
    for name in names:
        rows = [json.loads(l) for l in open(REC / name / "index.jsonl", encoding="utf-8") if l.strip()]
        pad = pad_record(REC / name / "pad.txt")
        hudok = [r.get("hud", 0) >= 0.4 for r in rows]
        keep = [i for i in range(1, len(rows) - 1) if hudok[i - 1] and hudok[i] and hudok[i + 1]
                and rows[i]["pad"]["t_game"] + (SHIFT + HORIZON) * PN.STEP <= pad[-1, 0]]
        cut = keep[int(len(keep) * 0.85)] if keep else 0
        for i in keep:
            r = rows[i]
            with Image.open(REC / name / "frames" / f"{r['n']:06d}.jpg") as im:
                frames.append(np.asarray(im.convert("RGB").resize((256, 256), Image.BILINEAR)))
            b, jl, jr = chunk_at(pad, r["pad"]["t_game"], tokens)
            B.append(b); JL.append(jl); JR.append(jr)
            (val if i >= cut else train).append(len(frames) - 1)
        print(f"{name}: {len(keep)} gameplay frames of {len(rows)}", flush=True)
    return np.stack(frames), np.stack(B), np.stack(JL), np.stack(JR), np.array(train), np.array(val)


def make_batch(runner, frames, B, JL, JR, idx, device):
    """NitroGen's tokenizer per sample (training mode: with actions), stacked."""
    runner.tokenizer.train()
    out = []
    for i in idx:
        x = torch.from_numpy(frames[i]).permute(2, 0, 1).float().div(255.0).sub(0.5).div(0.5)[None]
        d = runner.tokenizer.encode({"frames": x, "dropped_frames": torch.zeros(1, dtype=torch.bool), "game": None,
                                     "buttons": B[i][None], "j_left": JL[i][None], "j_right": JR[i][None]})
        out.append(d)
    batch = {}
    for k in ("images", "dropped_images", "actions", "actions_mask", "has_real_action", "vl_token_ids", "sa_token_ids",
              "vl_attn_mask", "embodiment_id"):
        vals = [o[k] for o in out]
        vals = [v if isinstance(v, torch.Tensor) else torch.as_tensor(np.asarray(v)) for v in vals]
        batch[k] = torch.stack(vals).to(device)
    batch["actions"] = batch["actions"].float()
    batch["actions_mask"] = batch["actions_mask"].float()
    batch["has_real_action"] = batch["has_real_action"].float()
    runner.tokenizer.eval()
    return batch


def direction(x: float, y: float, dead: float = 0.25) -> int:
    """0 = centred, else one of 8 directions."""
    if x * x + y * y < dead * dead:
        return 0
    return 1 + int(((np.arctan2(y, x) + np.pi) / (2 * np.pi) * 8 + 0.5)) % 8


def evaluate(runner, frames, B, JL, JR, val, device, n_sample=400):
    model = runner.model
    model.eval()
    g = torch.Generator(device="cpu").manual_seed(1)
    losses = []
    with torch.no_grad(), torch.autocast(device_type="cuda", dtype=torch.bfloat16):
        for s in range(0, len(val), 32):
            batch = make_batch(runner, frames, B, JL, JR, val[s:s + 32], device)
            torch.manual_seed(1234 + s)
            losses.append(float(model(batch)["loss"]))
    pick = val[np.linspace(0, len(val) - 1, min(n_sample, len(val))).astype(int)]
    move = look = 0
    tp, fp, fn = {}, {}, {}
    for i in pick:
        c = runner.chunk(Image.fromarray(frames[i]))
        move += direction(*c["j_left"][0]) == direction(*JL[i][0])
        look += direction(*c["j_right"][0]) == direction(*JR[i][0])
        for j, t in enumerate(runner.tokens):
            p, y = c["buttons"][0][j] > 0.5, B[i][0][j] > 0.5
            tp[t] = tp.get(t, 0) + (p and y); fp[t] = fp.get(t, 0) + (p and not y); fn[t] = fn.get(t, 0) + (y and not p)
    f1 = {PN.BUTTON_MAP[t]: round(2 * tp[t] / (2 * tp[t] + fp[t] + fn[t]), 3) for t in runner.tokens
          if t in PN.BUTTON_MAP and tp[t] + fn[t] > 0}
    base_move = np.mean([direction(*JL[i][0]) == 0 for i in pick])
    base_look = np.mean([direction(*JR[i][0]) == 0 for i in pick])
    return {"val_loss": round(float(np.mean(losses)), 4), "move_dir_acc": round(move / len(pick), 3),
            "look_dir_acc": round(look / len(pick), 3), "button_f1": f1,
            "baseline_centred": {"move": round(float(base_move), 3), "look": round(float(base_look), 3)}}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--recordings", default="")
    ap.add_argument("--epochs", type=int, default=3)
    ap.add_argument("--batch", type=int, default=16)
    ap.add_argument("--lr", type=float, default=1e-5)
    ap.add_argument("--ckpt", default=str(PN.CKPT))
    ap.add_argument("--max-steps", type=int, default=0, help="stop after this many steps (smoke test)")
    ap.add_argument("--active", action="store_true", help="train only on chunks where the owner moves (left stick off "
                    "centre for half the chunk) or fires / aims: a bot copying all of the play also copies its standing")
    a = ap.parse_args()
    names = a.recordings.split(",") if a.recordings else sorted(p.name for p in REC.iterdir() if (p / "pad.txt").exists())
    t0 = time.time()
    runner = PN.NitroGenRunner(Path(a.ckpt))
    device = runner.device
    frames, B, JL, JR, train, val = load(names, runner.tokens)
    if a.active:
        fight = [runner.tokens.index(t) for t in ("RIGHT_TRIGGER", "LEFT_TRIGGER")]
        moving = (np.linalg.norm(JL, axis=2) > 0.25).mean(1) >= 0.5
        active = moving | B[:, :, fight].any((1, 2))
        print(f"active chunks: {int(active[train].sum())} of {len(train)} training samples", flush=True)
        train = train[active[train]]
    print(f"{len(train)} train / {len(val)} validation samples, loaded in {time.time() - t0:.0f} s", flush=True)
    metrics = {"recordings": names, "active_only": a.active, "train": int(len(train)), "val": int(len(val)), "base": evaluate(runner, frames, B, JL, JR, val, device)}
    print("before:", json.dumps(metrics["base"]), flush=True)
    model = runner.model
    model.vision_encoder.requires_grad_(False)
    params = [p for p in model.parameters() if p.requires_grad]
    print(f"trainable {sum(p.numel() for p in params) / 1e6:.0f} M parameters", flush=True)
    opt = torch.optim.AdamW(params, lr=a.lr, weight_decay=0.01)
    rng = np.random.default_rng(0)
    out = MODELS / time.strftime("nitrogen_ft" + ("_active" if a.active else "") + "_%Y%m%d_%H%M")
    best, step = None, 0
    for epoch in range(1, a.epochs + 1):
        model.train()
        model.vision_encoder.eval()
        order = rng.permutation(train)
        run, t1 = [], time.time()
        for s in range(0, len(order) - a.batch + 1, a.batch):
            batch = make_batch(runner, frames, B, JL, JR, order[s:s + a.batch], device)
            with torch.autocast(device_type="cuda", dtype=torch.bfloat16):
                loss = model(batch)["loss"]
            opt.zero_grad(set_to_none=True)
            loss.backward()
            torch.nn.utils.clip_grad_norm_(params, 1.0)
            opt.step()
            run.append(float(loss.detach()))
            step += 1
            if step % 50 == 0 or step == 5:
                print(f"epoch {epoch} step {step}: loss {np.mean(run[-50:]):.4f} ({(time.time() - t1) / len(run):.2f} s/step,"
                      f" {torch.cuda.max_memory_allocated() / 2**30:.1f} GB)", flush=True)
            if a.max_steps and step >= a.max_steps:
                break
        m = evaluate(runner, frames, B, JL, JR, val, device)
        m["train_loss"] = round(float(np.mean(run)), 4)
        metrics[f"epoch_{epoch}"] = m
        print(f"epoch {epoch}:", json.dumps(m), flush=True)
        if best is None or m["val_loss"] < best:
            best = m["val_loss"]
            ck = torch.load(a.ckpt, map_location="cpu", weights_only=False)
            ck["model"] = {k: v.detach().cpu() for k, v in model.state_dict().items()}
            torch.save(ck, out.with_suffix(".pt"))
            metrics["saved_epoch"] = epoch
            del ck
        if a.max_steps and step >= a.max_steps:
            break
    metrics["minutes"] = round((time.time() - t0) / 60, 1)
    out.with_suffix(".json").write_text(json.dumps(metrics, indent=1), encoding="utf-8")
    print(f"saved {out.with_suffix('.pt')} (epoch {metrics.get('saved_epoch')})", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

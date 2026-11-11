"""The runtime's pipeline inventory (<user>/shadercache/pipelines.bin, rsx_d3d12.cpp `inventory`):
every vertex program, fragment program variant and pipeline state the game drew with, which the
startup precompile (RFOM_PRECOMPILE) rebuilds so they are not compiled during play. The bot's runs
record into their own user folder; this lists what a run met first and what the owner's inventory
does not have yet, and merges those records into it (the main session does that, while no game
uses the target folder: the game appends to the file).

  python tools\\autoplay\\inventory.py diff <src.bin> <dst.bin>     records of src that dst lacks
  python tools\\autoplay\\inventory.py prune <file.bin> <offset>  drop fragment variants recorded from that byte
      on, with their pipeline states (dated .bak kept)
  python tools\\autoplay\\inventory.py merge <src.bin> <dst.bin>    append them to dst (a dated dst.*.bak kept, newest 10)

File: "RFOMINV1", u32 layout check, then records: u8 kind ('V' vertex program, 'P' fragment program
variant, 'S' pipeline state), u64 key, u32 length, body. Game data (program microcode): user folders
only, never committed.
"""
import json
import shutil
import struct
import sys
import time
from pathlib import Path

MAGIC = b"RFOMINV1"
KINDS = {ord("V"): "vertex programs", ord("P"): "fragment program variants", ord("S"): "pipeline states"}


def read(path: Path, start: int = 0) -> tuple[bytes, list[tuple[int, int, int, int]]]:
    """(header, [(kind, key, offset, size)]) of the records at or after byte `start`."""
    d = path.read_bytes() if path.exists() else b""
    if len(d) < 12 or d[:8] != MAGIC:
        return b"", []
    recs, at = [], 12
    while at + 13 <= len(d):
        kind, key, n = struct.unpack_from("<BQI", d, at)
        if at + 13 + n > len(d):
            break  # (a record still being written)
        if at >= start:
            recs.append((kind, key, at, 13 + n))
        at += 13 + n
    return d[:12], recs


def summary(recs) -> dict:
    out = {name: 0 for name in KINDS.values()}
    for kind, *_ in recs:
        if kind in KINDS:
            out[KINDS[kind]] += 1
    return out


def missing(src: Path, dst: Path) -> list[tuple[int, int, int, int]]:
    """Records of src whose keys dst does not have (an empty or other-layout dst: all of them)."""
    hs, rs = read(src)
    hd, rd = read(dst)
    if hd and hd != hs:
        raise SystemExit(f"{dst} has another layout (struct sizes): rebuild it with the runtime, not by merging")
    have = {key for _, key, _, _ in rd}
    return [r for r in rs if r[1] not in have]


def merge(src: Path, dst: Path) -> dict:
    todo = missing(src, dst)
    if not todo:
        return summary(todo)
    data = src.read_bytes()
    if dst.exists():  # (a dated copy of the previous file per merge; the newest 10 kept)
        shutil.copy2(dst, dst.with_name(f"{dst.name}.{time.strftime('%Y%m%d-%H%M%S')}.bak"))
        for old in sorted(dst.parent.glob(f"{dst.name}.*.bak"))[:-10]:
            old.unlink()
    else:
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data[:12])
    with open(dst, "ab") as f:
        for _, _, at, n in todo:
            f.write(data[at:at + n])
    return summary(todo)


def prune_from(path: Path, start: int) -> dict:
    """Drops the fragment program variants recorded at or after byte `start`, and the pipeline states that
    use them (their body starts with vs_key, ps_key): the junk of a renderer fault, e.g. the 29,001 garbage
    'programs' of the boat level's IO-window bug (2026-10-31). Valid ones are recorded again when met.
    A dated backup of the file is kept first."""
    data = path.read_bytes()
    _, recs = read(path)
    drop_p = {key for kind, key, at, _ in recs if kind == ord("P") and at >= start}
    keep, dropped = [], []
    for kind, key, at, n in recs:
        ps_key = struct.unpack_from("<Q", data, at + 13 + 8)[0] if kind == ord("S") and n >= 13 + 16 else None
        if at >= start and (kind == ord("P") or ps_key in drop_p):
            dropped.append((kind, key, at, n))
        else:
            keep.append((at, n))
    shutil.copy2(path, path.with_name(f"{path.name}.{time.strftime('%Y%m%d-%H%M%S')}.bak"))
    with open(path, "wb") as f:
        f.write(data[:12])
        for at, n in keep:
            f.write(data[at:at + n])
    return summary(dropped)


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "prune":
        print("dropped:", json.dumps(prune_from(Path(sys.argv[2]), int(sys.argv[3]))))
        raise SystemExit(0)
    if len(sys.argv) != 4 or sys.argv[1] not in ("diff", "merge"):
        raise SystemExit(__doc__)
    src, dst = Path(sys.argv[2]), Path(sys.argv[3])
    if sys.argv[1] == "diff":
        print(json.dumps(summary(missing(src, dst))))
    else:
        print("appended:", json.dumps(merge(src, dst)))

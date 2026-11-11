"""The campaign's levels and checkpoints, read from the user's own game files: each level's
levelconfig.lua (inside packed/levels/<level>/level_cached.psarc, extracted with
tools/psarc/PsarcExtract.java) defines its checkpoints with define_checkpoint("<name>", "<zone>")
and checkpoint_set_chapter(n). The result goes to gamedata/autoplay/levels.json (derived from the
disc: git-ignored), which the cockpit offers as a level list. A run starts at a level / checkpoint
through the game's developer options -level <name> -checkpoint <name> in /app_home/parameters.txt.

  python tools\\autoplay\\levels.py
"""
import json
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LEVELS = ROOT / "gamedata" / "BCES00078" / "PS3_GAME" / "USRDIR" / "packed" / "levels"
OUT = ROOT / "gamedata" / "autoplay"
JAVA = Path(r"D:\tools\jdk-21.0.12.1+1\bin\java.exe")
EXTRACT = ROOT / "tools" / "psarc" / "PsarcExtract.java"


def scan() -> list[dict]:
    work = OUT / "levelscan"
    levels = []
    for d in sorted(LEVELS.iterdir()):
        if not d.is_dir() or d.name == "lobby" or d.name.startswith("mp_"):
            continue
        pack = d / "level_cached.psarc"
        dest = work / d.name
        cfg = next(dest.rglob("levelconfig.lua"), None) if dest.exists() else None
        if cfg is None:
            subprocess.run([str(JAVA), str(EXTRACT), str(pack), str(dest), "levelconfig.lua"], check=True,
                           stdout=subprocess.DEVNULL, creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS)
            cfg = next(dest.rglob("levelconfig.lua"), None)
        checkpoints, chapter = [], None
        if cfg:
            for line in cfg.read_text(encoding="utf-8", errors="replace").splitlines():
                code = line.split("--", 1)[0]
                m = re.search(r'define_checkpoint\(\s*"([^"]+)"\s*,\s*"([^"]*)"', code)
                if m:
                    checkpoints.append({"name": m[1], "zone": m[2], "chapter": chapter})
                    continue
                m = re.search(r"checkpoint_set_chapter\(\s*(\d+)", code)
                if m:
                    chapter = int(m[1])
                    if checkpoints:
                        checkpoints[-1]["chapter"] = chapter
                m = re.search(r'checkpoint_set_loadout\(\s*core_loc\("([^"]+)"', code)
                if m and checkpoints:
                    checkpoints[-1]["loadout"] = m[1]
        chapters = [c["chapter"] for c in checkpoints if c.get("chapter")]
        levels.append({"level": d.name, "chapter": min(chapters) if chapters else None, "checkpoints": checkpoints})
    # campaign order: by the first chapter a level sets; a level that sets none goes right after the
    # first level of its area (haven_town_ridge after haven_town_center)
    def key(l):
        if l["chapter"] is not None:
            return (l["chapter"], l["level"])
        area = l["level"].split("_")[0]
        known = [o["chapter"] for o in levels if o["chapter"] is not None and o["level"].split("_")[0] == area]
        return ((min(known) if known else 99) + 0.5, l["level"])
    return sorted(levels, key=key)


def main() -> int:
    levels = scan()
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / "levels.json").write_text(json.dumps(levels, indent=1), encoding="utf-8")
    for l in levels:
        print(f"{l['level']:24} chapter {l['chapter']}: {', '.join(c['name'] for c in l['checkpoints'])}")
    print(f"{len(levels)} levels -> {OUT / 'levels.json'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

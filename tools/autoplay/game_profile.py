"""Which game the bot drives, and what differs per game. The bot, cockpit, vision model and reports are shared
with the Resistance 3 project (this repository started as R3's); the game-specific parts live here:

- NAME: "hs" when the user's Heavenly Sword disc is extracted (gamedata/BCES00078), else "r3".
- how a level is started (R3: the runtime's start_level_hook, RFOM_START_LEVEL; Heavenly Sword: the game's own
  developer keys in content_ps3/game.config, served by the runtime through RFOM_GAME_CONFIG), god mode,
  the game-state feed (R3 only), the boot path (R3: title -> Continue through the menus; Heavenly Sword:
  straight_to_game, only the autosave notice to confirm),
- the HUD corner the gameplay detector looks at, the action map (R3 is a shooter, Heavenly Sword a melee
  game), the vision model's "known normal" notes, the level list for sweeps.
"""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
NAME = "hs" if (ROOT / "gamedata" / "BCES00078").is_dir() else "r3"
HS = NAME == "hs"

# Heavenly Sword's levels (content_neutral/levels/<chapter>/<name>_*.wad; the game's startlevel key takes
# "<chapter>/<name>", levels/%s.lua), in campaign order. Checkpoints: the startcheckpoint key, 0 = the start.
HS_LEVELS = ["ch0/initialbattle", "ch1/fort", "ch2/walkways", "ch3/temple", "ch4/escape", "ch5/battlefield",
             "ch6/kingbattle", "purgatory/purgatory"]


def level_env(level: str, checkpoint: str, god: bool) -> dict:
    """Runtime environment that starts `level` (Heavenly Sword); {} for R3 (autoplay.py sets its hook)."""
    if not HS:
        return {}
    cfg = ["straight_to_game=true", "skip_level_select=true", "disable_boot_splash_screens=true", "skip_movies=true"]
    env = {}
    if level:  # (the keys skip the menus; the level itself is swapped in by the runtime's level request hook)
        cfg.append(f"startlevel={level}")
        env["RFOM_HS_LEVEL"] = level + (f":{int(checkpoint)}" if checkpoint.strip() else "")
        if checkpoint.strip():
            cfg.append(f"startcheckpoint={int(checkpoint)}")
    if god:
        cfg.append("invulnerability=true")
    env["RFOM_GAME_CONFIG"] = ";".join(cfg)
    return env


# The HUD corner (x0, y0, x1, y1 at 320 x 180): R3's compass bottom left; Heavenly Sword's round life /
# style emblem top left (about x 95-250, y 50-205 at 1280 x 720).
HUD_BOX = (24, 12, 62, 52) if HS else (0, 144, 36, 180)

# Heavenly Sword pad layout (Nariko): square = speed attack, triangle = power attack, cross = jump / dodge,
# circle = grab / kick, R1 / L1 held = power / range stance, L2 = counter-block; the left stick moves, the right
# stick turns the camera. The shooter actions of the R3 map keep their names (the explorer's bandit and the
# cockpit buttons use them) and get melee meanings here.
HS_ACTIONS = {
    "fire":          ("0:square,0.35:square,0.7:square,1.05:square", 1.4),          # speed combo
    "aim_fire":      ("0:triangle,0.5:triangle,1.0:triangle", 1.5),                 # power combo
    "move_fire":     ("0-2.2:lup,0.2:square,0.6:square,1.0:triangle,0.6-1.2:rx={rx}", 2.3),
    "grenade":       ("0-1.6:r1,0.3:square,0.8:triangle", 1.7),                     # power stance attacks
    "melee":         ("0:circle", 0.6),                                             # grab / kick
    "jump":          ("0:cross,0-1.2:lup", 1.3),
    "crouch":        ("0-0.8:l2", 0.9),                                             # block / counter
    "use_reload":    ("0:circle", 0.6),
    "switch_weapon": ("0-1.6:l1,0.3:square,0.8:square", 1.7),                       # range stance attacks
}

HS_KNOWN_NORMAL = [
    "Heavenly Sword's first chapters are graded strongly red / orange (a burning sky, dust, torch light): the game's look, not a colour fault (hs_level_fort_b)",
    "the round emblem at the top left (life and style meter) and the chapter title text are the HUD",
    "tutorial captions ('PRESS (square) OR (triangle) TO ATTACK') over gameplay are the game's prompts",
]

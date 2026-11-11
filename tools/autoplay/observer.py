"""The local vision model that watches the bot's screenshots: what screen the game is on, whether
the picture looks broken, and a hint where to go. llama.cpp's llama-server with Qwen3-VL-8B
(D:\\tools\\llm), OpenAI-style chat API on 127.0.0.1 only. Its verdicts are leads for the
bug-report queue, not facts: a small model sees broken pictures where there are none.
"""
import base64
import io
import json
import re
import subprocess
import time
import urllib.error
import urllib.request
from pathlib import Path

from PIL import Image

LLM = Path(r"D:\tools\llm")
SERVER = LLM / "llama.cpp-b11701" / "llama-server.exe"
MODEL = LLM / "models" / "Qwen3VL-8B-Instruct-Q4_K_M.gguf"
MMPROJ = LLM / "models" / "mmproj-Qwen3VL-8B-Instruct-Q8_0.gguf"
PORT = 8089
# (Heavenly Sword's bot runs on the same machine as R3's: its own llama-server port, so neither bot reuses the
# other's server and loses it when that bot's run ends and kills it)
from game_profile import HS as _HS_PORT
if _HS_PORT:
    PORT = 8099
CONTEXT, SLOTS = 16384, 2  # (llama-server -c / -np: quick looks and supervision side by side)
SLOT_TOKENS = CONTEXT // SLOTS
NATURAL = (1280, 720)  # supervision frames go unscaled up to this size: the game's own 1280 x 720 (two such
# frames are ~2,400 prompt tokens; a slot has 8,192 of -c 16384 / -np 2, so larger renders are scaled to it.
# At 4,096 a slot the growing KNOWN_NORMAL list filled it: every supervision look used exactly 4,096 tokens
# (replies cut off at the context end) and from sw_stlouisambush_01_00 on the prompt alone overflowed: HTTP 400)

DARK_RULE = "The game is dark and gritty, but this PC port's renderer can lose lighting or textures, and those ARE faults, never the game's style: surfaces pure black or flat and untextured while light sources, sky, the HUD or the weapon around them are lit; objects reduced to black silhouettes inside a lit area; walls or floors in one flat colour with no texture detail; a scene clearly darker than a moment before with no in-game cause. Report them as anomalies (say 'missing lighting' or 'missing textures'). Ordinary darkness keeps visible texture detail and soft shading."  # (shared by every prompt: the model called missing lighting / textures 'the game's dark style')
COLOUR_RULE = ("Always flag colour faults: surfaces or patches in an overly bright, clean, flat magenta or green (no "
               "texture, no shading, brighter than anything around them); colour noise patterns (speckles, stripes or blocks "
               "of unrelated bright colours, rainbow noise) on walls, ground, characters, decals or the sky; and any object in "
               "a bright flat colour it never has, yellow included (a bright yellow tank, vehicle, soldier or wall). Yellow "
               "itself is the game's dominant colour (sunlight, dust, leaves, signs, the HUD) and is fine where it belongs; "
               "fire and explosions are orange and soft. Say 'colour fault' and what you see, severity at least 2.")  # (owner 2026-10-30: these must be flagged)
# False positives found in the runs (by this session or the main session), told to every fault question
# so they are not reported again (owner, 2026-10-30: add one for each false positive found). Newest last;
# the run that showed it in brackets. No % signs (the prompts are %-formatted).
KNOWN_NORMAL = [
    "rust, brown, red, orange and purple-grey surfaces are not magenta; only report magenta for an unmistakable bright pink-purple patch (sw_haven_town_ridge_07: train cars, rocks)",
    "the HUD is never a fault: the compass ring bottom left, the ammo and grenade bars bottom right, the crosshair, on-screen prompts (sw_haven_town_ridge_07)",
    "the first-person weapon's glowing yellow-green strip and its lights are normal (sw_haven_town_ridge_07)",
    "yellow road signs (a yellow STOP sign), sunlit yellow leaves, yellow lamps and the yellow sky glow are normal yellows (sw_haven_town_center_04 / 07)",
    "a view filled by smoke, fog or dust close to the camera looks flat and featureless and is normal (sw_haven_town_ridge_01 FARM)",
    "dark rooms, deep shade, black smoke clouds and the end of an explosion flash are not lost lighting (sw_haven_town_ridge_00 / 01, sw_haven_town_center_05)",
    "walking very close to a wall or fence fills the view with one surface: it still has texture detail and is not missing textures (sw_haven_town_ridge_06)",
    "tree bark, dry grass and sunlit hillsides are not magenta or colour noise (sw_haven_town_ridge_00, prompt test)",
    "no first-person weapon and no HUD while crouch-crawling under debris or during a scripted unarmed walk (a 'Press circle to crouch' prompt or a chapter title on screen) is normal (sw_haven_town_center_02 htc_start, sw_haven_town_center_06 htc_outskirt_basement)",
    "the first-person weapon is lit by its surroundings: in a dark room it is dark too, with only its glowing strip bright; that is not missing lighting (sw_haven_town_center_07 htc_outskirt)",
    "the level-intro cinematics (a glittering Chimeran tower, burning planets, star fields, stylised particle art, no HUD) are the game's art, not stretched geometry or colour noise (sw_haven_town_defense_00)",
    "the Chimeran tower's cyan / teal beam of light and the glowing sky around it are normal (sw_haven_town_defense_00)",
    "fire, explosions and burning debris right in front of the camera, with heat distortion rippling the view, are normal, not stretched geometry (sw_haven_town_defense_01)",
    "sunlit corrugated metal sheets and walls with peeling paint or stains are textured, not flat untextured surfaces (sw_haven_town_defense_01)",
    "dry grass, weeds and branches right in front of the camera fill the view with thin bright stalks: those are plants, not streaks or stretched geometry (sw_haven_town_defense_02)",
    "during fast turns the motion blur smears edges into several stepped, semi-transparent copies; leaves right at the camera are large, soft and translucent (sw_haven_town_defense_03)",
    "a different view in the second frame (the bot turned or moved, e.g. from a fence to dark rippled water below) is not a fault; looking down at dark water is normal (sw_haven_town_defense_04)",
    "the hazy sky near the sun is near-white, with power lines or wires as dark streaks across it; during a fast turn it smears (cap_htd_vines2)",
    "coloured light from fires or lamps (a red or orange glow) on vehicles and walls keeps the surface's texture, rust and dents: normal, not a flat colour (sw_haven_town_defense_07)",
    "a red flare or red light burst with rays and lens-flare dots tints part of the scene red while the textures stay visible: normal, not a colour fault (sw_haven_traversal_boat_02)",
    "a big creature's body at point-blank range filling much of the view while the camera looks up: dark skin with a wet teal sheen and sharp outlines against the sky is normal, not stretched geometry (sw_haven_traversal_boat_05: a Grim)",
    "a straight flat cut through an object right in front of the camera, with its texture and lighting intact up to the cut, is the camera clipping into it: normal. Stretched geometry is different: thin spikes or fans reaching to a screen edge with the texture smeared along them (sw_haven_traversal_boat_05)",
    "the underside of a metal frame, beam or roof seen against the bright sky is a flat dark shape: normal (sw_haven_traversal_boat_05)",
    "unlit metal hardware seen from below against bright fog or sky (a street lamp's housing on its curved arm) is a flat black silhouette: normal when the hero's arm next to it is as dark. A lamp glass or bulb meant to glow that renders black is a fault, and so are black leaves or foliage near the camera in a lit scene (sw_haven_traversal_boat_10)",
    "a huge enemy right beside the hero shows only a limb: a clawed hand reaching over the view or an arm cut by the screen edge, its body off-screen. It is not floating or unsupported (sw_stlouis_rescue_15: the hulk)",
    "on-screen prompt or hint text that names an object (\"Hold to retrieve acetylene tank\") is the game's HUD text, not a fault; judge the object itself, not the words (sw_mine_town_approach_26)",
    "glowing yellow-green acid or goo splashes (the Widowmaker's acid) on walls and floors, with a lumpy outline, dark holes and lighter and darker green inside: normal, not a flat green fault (sw_stlouisambush_01_11)",
    "while the hero takes heavy fire the game blurs the view radially and darkens it toward the edges (the damage effect); the HUD and the health bar stay intact: normal, not lost lighting (sw_stlouisambush_01_09)",
    "a wall lit only by the hero's own weapon burst or a muzzle flash at point-blank range goes black once the burst ends, also while the hero moves along it; the weapon's LEDs and the hand stay visible: normal (prof_stlouisambush_01_02)",
    "a near-black view in a dark interior while the weapon is lowered (only the forearm shows: the hero is pressed against a wall), with the HUD, crosshair and weapon light intact, is the hero facing an unlit wall at point-blank range: normal (sw_stlouisambush_01_03)",
    "looking down an unlit stretch of a sewer or tunnel the frame is nearly all black while the hero's hand and weapon stay shaded and lit: normal darkness, not missing lighting. A wall lit in one look that goes flat black from the same spot in the next is a fault (sw_stlouis_rescue_14)",
    "the Chimera deployable shield is a saturated, translucent bright yellow wall with a hexagon cell pattern and a blue-white ripple where shots hit: the game's own effect, not a colour fault; seen from the side or out of focus it is a glowing yellow block or cube with dark mottling (sv_new_york_approach_06); at point-blank range it fills most of the view bright yellow with white glints and faint hexagon lines, and a corner of it clipping into the view is a flat yellow wedge or 'lightning bolt' at the screen edge (sv_new_york_approach_24); a black, untextured or flickering shield would be one (sw_stlouis_rescue_10)",
    "Chimera technology glows violet or purple (lights, panels, energy): a soft glow with gradients, not a flat magenta surface (ab_merge5_new)",
    "Chimera drones fire bright blue-violet electric arcs and beams down to the ground, often with red explosions next to them: normal effects, not light streaks or colour noise (sw_haven_traversal_boat_07)",
    "a near-black wooden interior right after a flare or fire goes out, with the HUD intact and the weapon drawn but unlit, showing only ember or LED highlights (faint wood grain, a distant lens flare, or just a flat dark grey-brown haze with film grain), is the game's dark room: normal (ab_mtm01_occl0b, cv_mine_town_approach_19, MTM01's flare shed)",
    "a cinematic fading in or out through white or pale yellow, with no HUD: a soft, blurred close-up of a face, figure or gun washed out almost to white is the game's transition, not overexposure or a colour fault (sw_penn_prison_arena_25; cv_mine_town_approach_00)",
    "the first-person weapon and arms can stay dark even where a lamp lights the wall or floor right next to them (a lamp only lights the weapon when the player stands inside its light): normal, not missing lighting (cv_mine_town_approach_12)",
    "at night, facing an unlit cliff, rock or wall, the view is near-black with only faint detail while the HUD and crosshair stay intact: an unlit surface, normal (cv_mine_town_approach_03, replayed)",
    "a Chimera under a drone shield glows: a bright white / yellow-hot / pink glow and outline around an enemy, even in a dark scene, is the game's shield effect, not a lighting or colour fault (owner, cv_mine_town_approach_04)",
    "a near-black frame with the HUD intact while the hero faces an unlit wall at point-blank range, weapon raised or lowered, also smeared by a turn's motion blur: normal darkness (sw_penn_prison_arena_01)",
    "a textured plaster or concrete wall lit bright yellow by a nearby lamp, filling half the view at point-blank range beside normally lit bars or walls: lamplight, not a flat yellow colour fault (sw_penn_prison_arena_01)",
    "the prison showers are nearly unlit: walking through them the view stays near-black for many seconds, with the HUD intact and at most a faint green-lit edge or the weapon's outline; the level's own lighting, checked in a replay (sw_penn_prison_arena_06)",
    "a near-black frame with only faint orange embers or glowing ash low in the view, the weapon lowered and the HUD reduced to the compass and grenades, is a dark burnt area: normal, neither missing lighting nor a yellow colour fault (sw_penn_prison_arena_16 / 17)",
    "Chimeran biomass on walls (dark, veined, organic growth) with glowing yellow pods or egg-like spheres, lit by lamps, keeps its folds and shading: the game's art, not a flat yellow colour fault (sw_penn_prison_arena_18)",
    "in the whole prison pit area (from the pit opening to the pit exit) the view is pure black above an intact HUD for long stretches, at most faint green-lit edges, pipes or weapon glints: the pit gets one light that barely reaches the view, the game's look (sw_penn_prison_arena_18 / 21, replayed)",
    "in the prison pit a single round pool of warm orange light on the floor (around a drain, textured and mottled) with everything else near-black: a lamp's light, not a fire, explosion or fault (sw_penn_prison_arena_20)",
    "while the hero burns, flames fill the screen edges, the centre goes dark, a flame icon shows next to the compass and the health bar runs red: the game's burning effect, not missing lighting (sw_penn_prison_arena_15)",
    "a glowing green gas or smoke cloud, soft and translucent with brighter and darker patches, is the game's effect, not a flat green fault (sw_penn_prison_arena_15)",
    "the prison's cell blocks (cellblock_b and its exit) are unlit: the view is black above an intact HUD and compass, with only a distant red or blue light streak and dim orange or green highlights on the weapon: normal darkness, not missing lighting (cv_penn_prison_arena_10 / 11)",
    "in the rainy prison yard at night a red light or flare right next to the hero floods half the view red-orange, white at its core, while the weapon keeps its texture detail lit in red and raindrops show: a light source at point-blank range, not a flat colour fault (cv_penn_prison_arena_12)",
    "in a near-black room the hero's own muzzle flash lights only the first-person weapon bright white-yellow for a frame while the room stays black (at most faint distant lamp glows): normal, not missing lighting (cv_penn_prison_arena_13, cafeteria)",
    "in the burning prison cafeteria thick smoke lit deep red by the fire fills much of the view, with folds, darker cores and glowing red rims, while the floor tiles, tables and enemies behind keep their texture (often with the burning flame icon next to the compass): fire-lit smoke, not a colour fault (cv_penn_prison_arena_16)",
    "the prison arena battle at night in the rain is very dark: the hero fights with a sledgehammer (no crosshair, HUD reduced to compass and grenades) and inmates are barely visible silhouettes, at times a near-black frame: the game's look, not missing lighting (sv_penn_prison_arena_02, arena_battle_wardens)",
    "an explosion right next to the hero fills the view with a yellow-white-orange fireball while the game's concussion blur smears the scene radially into stepped, repeated copies (ghosted edges, streaks), the HUD intact: the game's explosion effect, not a colour fault or colour noise (sv_new_york_approach_01)",
    "the crashed C-130 in the New York snow burns: its fire lights the hull, nearby walls and the snow red-orange to near-white, with textures and snow detail intact: fire light, not a colour fault (sv_new_york_approach_16)",
    "the terraformer's white-blue Chimeran energy walls (a hexagon pattern) glow so brightly that at close range they wash most of the view out to white, the weapon and nearby structures intact: the game's effect, not a colour fault or overexposure (sv_new_york_terraformer_05 / 23)",
    "in New York, dark and near-black rooms and facades are the game's look (owner, investigations items 22 / 17, closed 2026-11-02): inside the terraformer long stretches are pure black above an intact HUD, the weapon dim or invisible, at most a few lamp glows; in the snowstorm near-black building fronts and the underside of the crashed C-130's wing stand beside bright snow. Report such a frame only if something else is wrong: garbage, colour noise, stretched geometry",
    "a Chimera in invisible camouflage shows as saturated blue fragments and shards with a few yellow bits, flying or splashing over the weapon and walls when it is hit or attacks: the game's cloaking effect (owner, investigations item 19; sv_new_york_approach_21)",
]
# Heavenly Sword (game_profile): R3's notes describe another game's world; this game starts with its own list
from game_profile import HS as _HS, HS_KNOWN_NORMAL as _HS_KNOWN_NORMAL
if _HS:
    KNOWN_NORMAL = list(_HS_KNOWN_NORMAL)
KNOWN_NORMAL_NOTE = "Known false alarms of earlier runs, all normal, do not report them: " + "; ".join(KNOWN_NORMAL) + "."
STATES = ["gameplay", "cutscene", "menu", "pause", "loading", "movie", "dead", "black", "other"]
HINTS = ["forward", "left", "right", "back", "turn_around", "look_up", "look_down", "jump", "none"]

PROMPT = """You are watching a test run of a PC port of the PlayStation 3 shooter Resistance 3 (first-person, 2011).
The renderer is new and can have bugs. Look at this screenshot and answer with JSON only:
{"state": one of %s,
 "anomaly": true or false,
 "anomaly_desc": "" or a short concrete description of what looks broken,
 "severity": 0 (none) to 3 (game-breaking),
 "hint": one of %s,
 "scene": a few words on where the player is,
 "notes": one or two sentences: what you see and why you answered as you did}
Count as anomalies only rendering faults: geometry stretched across the screen, rainbow / purple / green
noise on surfaces, flat untextured rectangles where an effect should be, missing textures (flat colour
or checkerboard), objects floating with no support, black or white flashes over large areas, a frozen or
torn picture, garbled text or HUD. The game is deliberately dark, grey, brown and dusty with fog, film
grain and motion blur; those are not anomalies. The game is dark and gritty, but this PC port's renderer can lose lighting or textures, and those ARE faults, never the game's style: surfaces pure black or flat and untextured while light sources, sky, the HUD or the weapon around them are lit; objects reduced to black silhouettes inside a lit area; walls or floors in one flat colour with no texture detail; a scene clearly darker than a moment before with no in-game cause. Report them as anomalies (say 'missing lighting' or 'missing textures'). Ordinary darkness keeps visible texture detail and soft shading. "hint" is the direction a player exploring the level
should go next (open paths, doors, corridors), "turn_around" when facing a wall.""" % (STATES, HINTS)


MENU_PRESSES = ["cross", "circle", "up", "down", "left", "right", "start", "none"]
MENU_GOAL = ('get into gameplay by continuing the single-player campaign from the last checkpoint ("Continue" / '
             '"Resume" / "Continue campaign")')
MENU_PROMPT = """You are driving the menus of the PS3 game Resistance 3 with a PS3 pad. Goal: %s;
dismiss notices, tips and intel pages (usually circle = Back, or cross = OK as the screen shows) and confirm prompts
that lead towards the goal. Do not change settings, delete saves or start multiplayer. During a loading screen,
movie or cutscene press nothing. Pad: cross = select / confirm, circle = back, up / down / left / right move the
highlight, start = start / skip / pause. Look at this screenshot and answer with JSON only:
{"screen": a few words naming the screen, "highlighted": the highlighted menu item or "",
 "target": the menu item or dialog option you want to choose next (e.g. "YES"), or "", "press": one of %s,
 "why": one short sentence}"""


HELP_PROMPT = """You are guiding a bot that plays the PS3 first-person shooter Resistance 3 to explore levels for testing.
The bot has made no progress for %d seconds (no new places, no new events). Its last actions: %s.
Bot state: %s. Look at the screenshot and decide how to get it going again: out of a corner, through a door or
gap, past an obstacle, onward along the level's path, or out of a menu / prompt. Answer with JSON only:
{"situation": a few words on what is happening, "plan": a list of 1 to 5 steps, each one of %s,
 "why": one short sentence}"""


SUPERVISE_PROMPT = """You supervise a bot that plays the PS3 first-person shooter Resistance 3 to explore levels for testing.
The first image is the screen %d seconds ago, the second is the screen now. The bot's actions since then: %s.
Bot state: %s.%s Judge two things and answer with JSON only:
1. Rendering faults in the second image (a PC port with a new renderer): geometry stretched across the screen,
   rainbow / purple / green noise on surfaces, flat untextured rectangles where an effect should be, missing
   textures, objects floating with no support, black or white flashes over large areas, garbled text or HUD.
   """ + COLOUR_RULE + """
   """ + KNOWN_NORMAL_NOTE + """
   The game is deliberately dark, grey, brown and dusty with fog, film grain and motion blur: not faults.
   The game is dark and gritty, but this PC port's renderer can lose lighting or textures, and those ARE faults, never the game's style: surfaces pure black or flat and untextured while light sources, sky, the HUD or the weapon around them are lit; objects reduced to black silhouettes inside a lit area; walls or floors in one flat colour with no texture detail; a scene clearly darker than a moment before with no in-game cause. Report them as anomalies (say 'missing lighting' or 'missing textures'). Ordinary darkness keeps visible texture detail and soft shading.
2. Whether the bot plays well for exploring: it should move through the level (doors, streets, corridors),
   look roughly level, aim at and shoot the living Chimera enemies it sees (aim_fire, move_fire, grenade), go around obstacles right in front (do not walk into walls, cars, fences or rubble), follow
   friendly human companions (they lead the way through the level), follow doorways,
   corridors and passages it sees, and fight the Chimera enemies it sees. In traversal it should head for the next
   brightly lit area ahead (lit doorways, lamps, windows, fires, daylight) and, once there, move on to the next lit area:
   not stay in, or turn back to, the lit area it has just reached. The game's OBJECTIVE MARKER comes before lit areas,
   passages and companions whenever it is on screen: a small white ring (about 20 pixels) with a compass needle inside,
   drawn over the scene where the objective is, with its distance beside it in grey (e.g. "27m"); when the objective is
   off screen the ring sits near the screen's left or
   right edge with a small white triangle beside it pointing the way. The bot should turn towards it and walk on towards it
   (enemies close by first). Bad play: the two images look the same (stuck), facing a wall or
   corner, staring at the sky or the floor, walking in circles, shooting at nothing for long, standing in a menu.
{"state": one of %s,
 "anomaly": true or false, "anomaly_desc": "" or a short description, "severity": 0 to 3,
 "bot_ok": true or false, "problem": "" or a few words on what the bot does wrong,
 "plan": [] if bot_ok, else 1 to 5 corrective steps, each one of %s,
 "scene": a few words on where the player is,
 "notes": one or two sentences: what you see and why you answered as you did}"""


# The game's objective marker, asked on its own about one full-size frame (owner, 2026-11-01: follow it first). As a
# field of the supervision look (two frames) the model never saw it (0 of 5); alone it found 26 of 27 (one miss, no false
# sightings; penn_prison_arena shots). The distance label tells an on-screen marker from the crosshair (one false "ahead").
GOAL_PROMPT = """Screenshot of the PS3 shooter Resistance 3. Look for the game's OBJECTIVE MARKER: a small white circle (about 20 pixels
across) with a compass needle inside, drawn over the scene (near an object to use it is a small white pointing hand
instead). Next to it there is either a small white triangle pointing left or right (sometimes up or down: the objective
is off screen that way), or a grey distance like "27m". It is NOT the crosshair in the centre and NOT the big compass ring
in the bottom left corner.
Answer with JSON only:
{"marker": true or false, "x": its horizontal position 0.0 (left edge) to 1.0 (right edge) or null,
 "triangle": "left", "right", "up", "down" or "none",
 "distance": the grey distance text next to the marker exactly as written (e.g. "27m") or null}"""


QUICK_PROMPT = """Live frame from a test run of the PS3 first-person shooter Resistance 3 (a PC port with a new
renderer). Answer with JSON only, quickly:
{"state": one of %s, "anomaly": true or false, "severity": 0 to 3, "anomaly_desc": "" or a few words,
 "passage": "none", "left", "ahead" or "right": a doorway, open door, corridor, stairway or gap the player could walk
 through, and on which side of the screen it is (the nearest one; "none" if there is none),
 "companion": "none", "left", "ahead" or "right": a friendly human companion (a resistance fighter or survivor in
 ordinary clothes or gear, often walking ahead to lead the way; NOT a grey, armoured or monstrous Chimera enemy), and
 on which side of the screen (the nearest; "none" if there is none),
 "blocked": true or false: an obstacle right in front of the player, a few steps away, that walking straight on would
 bump into (a wall, car, crate, fence, rubble, a closed door),
 "clear_side": "left", "right" or "none": the side with more open ground or a gap next to the obstacle (compare the
 left and right edges of the frame; either side is equally likely; "none" if not blocked),
 "enemy": "none", "left", "ahead" or "right": the nearest LIVING Chimera enemy (grey, armoured or monstrous creatures
 standing, moving or shooting; not a dead body lying still, not a human companion),
 "enemy_x": its horizontal position, 0.0 at the left edge to 1.0 at the right edge (null if none),
 "light": "none", "left", "ahead" or "right": the nearest brightly lit area further on that the player is NOT already
 standing in (a lit doorway, window, lamp-lit street or room, a fire, daylight at the end of a tunnel), and on which
 side of the screen ("none" if none is visible),
 "in_light": true or false: the player is standing in a lit area right now (the floor and walls close by are lit)}
Rendering faults only: geometry stretched across the screen, rainbow / purple / green noise, flat untextured
rectangles where an effect should be, checkerboard or magenta surfaces, large black or white flashes, garbled HUD.
""" + COLOUR_RULE + " " + KNOWN_NORMAL_NOTE + """
Fog, dust, film grain, motion blur and explosions are normal. This is a small 320 px thumbnail: texture detail and
soft lighting are not visible at this size, so do not report missing textures or missing lighting from it (full-size
looks judge those); report only what a thumbnail shows: colour faults, stretched geometry, large flashes.%s"""


CONFIRM_PROMPT = """Full-size frame from a test run of a PC port of the PS3 shooter Resistance 3. A quick look flagged it
for this rendering fault: "%s". Decide carefully whether that fault is really in the picture.
Real faults: geometry stretched across the screen, rainbow / purple / green noise, flat untextured rectangles where
an effect should be, objects floating with no support, surfaces pure black or untextured next to lit ones (missing
lighting), surfaces in one flat colour with no texture detail where detail belongs (missing textures), overly
bright clean magenta or green patches, colour noise patterns, or an object in a bright flat colour it never has, such
as a bright yellow tank (colour faults).
Not faults: the game's dark, foggy, dusty look; deep shadow and night that still show texture detail and soft
shading; fog that washes out distance; water, sky and smoke (smooth by nature); motion blur; film grain;
explosions, fire and muzzle flashes. Look at the surfaces: do they still show texture detail?
""" + KNOWN_NORMAL_NOTE + """
Answer with JSON only: {"real": true or false, "confidence": 0.0 to 1.0, "fault": a few words, "why": one sentence}"""


# The question that decides whether a flagged frame becomes a report. Neutral on purpose: this
# model agrees with whatever fault a question names (CONFIRM_PROMPT confirmed every false flag of
# the 2026-10-30 tests at 0.95), while this multiple choice put all five normal test frames on A
# and still found the rainbow decal (it missed the stretched blood and the floating car: the
# runtime alarms and the measured brightness drop cover what it misses).
CLASSIFY_PROMPT = """Frame from the PS3 first-person shooter Resistance 3 (dark, foggy, dusty post-apocalyptic look, film grain).
Which ONE describes this frame best?
A: a normal game picture (dark, foggy or dusty scenes included; smooth water, sky, smoke and fog are normal)
B: lighting is missing: the scene is pure black or almost black while the HUD is lit, with no visible shapes
C: textures are missing: well-lit walls or ground are one flat colour without any surface detail
D: geometry is stretched into long spikes or streaks across the screen
E: colour fault: overly bright, clean, flat magenta or green patches; colour noise (rainbow, speckles, stripes or
   blocks of unrelated bright colours) on surfaces, characters, decals or the sky; or an object in a bright flat colour
   it never has, such as a bright yellow tank or soldier (yellow light, dust and leaves are the game's normal look)
F: an object hangs in the air with nothing holding it
""" + KNOWN_NORMAL_NOTE + """
Answer with JSON only: {"choice": "A".."F", "confidence": 0.0 to 1.0, "why": one sentence}"""
# The full-size colour question (HUD cropped off) for colour flags of the quick looks: the multiple choice
# called a flat magenta patch and a flat yellow block "A" (2026-10-30 tests); this one finds both and
# rainbow noise, but also calls yellow signs or sunlit leaves faults now and then: its reports are
# labelled model-only and capped (autoplay.py).
COLOUR_PROMPT = """Frame from the PS3 first-person shooter Resistance 3. Its normal colours are muted greys, browns and dusty yellows;
yellow sunlight, sunlit leaves, painted signs with letters or symbols (a yellow STOP sign) and orange fire are normal.
Look for a colour fault: a patch, shape or object filled with one bright, flat, unshaded colour (magenta, green, or
yellow: a bright yellow tank, vehicle or soldier) with no texture at all, or rainbow / multicoloured noise. Describe
the brightest, most saturated region first.
""" + KNOWN_NORMAL_NOTE + """
Answer with JSON only: {"region": a few words, "flat_unshaded": true or false, "fault": true or false, "confidence": 0.0 to 1.0}"""
# Heavenly Sword (game_profile): the prompts above describe R3; the same questions with this game's name, genre and
# enemies (a third-person melee action game: the heroine Nariko with a sword, soldiers / warriors as enemies).
if _HS:
    def _hs_prompt(s: str) -> str:
        for a, b in (("the PlayStation 3 shooter Resistance 3 (first-person, 2011)", "the PlayStation 3 action game Heavenly Sword (third-person, 2007)"),
                     ("the PS3 first-person shooter Resistance 3", "the PS3 third-person action game Heavenly Sword"),
                     ("the PS3 shooter Resistance 3", "the PS3 third-person action game Heavenly Sword"),
                     ("the PS3 game Resistance 3", "the PS3 game Heavenly Sword"), ("Resistance 3", "Heavenly Sword"),
                     ("(dark, foggy, dusty post-apocalyptic look, film grain)", "(ancient Asian fortresses and battlefields, warm red / orange grading)"),
                     ("Its normal colours are muted greys, browns and dusty yellows", "Its normal colours are warm reds, oranges, browns and earth tones"),
                     ("living Chimera enemies", "living enemy soldiers"), ("Chimera enemies", "enemy soldiers"),
                     ("Chimera enemy", "enemy soldier"), ("Chimera", "enemy soldiers"), ("shoot", "attack")):
            s = s.replace(a, b)
        return s
    for _k in [k for k in list(globals()) if k.endswith("PROMPT") and isinstance(globals()[k], str)]:
        globals()[_k] = _hs_prompt(globals()[_k])
FAULTS = {"B": "missing lighting", "C": "missing textures", "D": "stretched geometry", "E": "colour fault (bright flat magenta / green, colour noise, or an object in a colour it never has)",
          "F": "floating object"}


def parse_reply(content: str) -> dict:
    """The JSON object in a model reply. One cut off at max_tokens (the model repeating itself in "notes":
    4 failed supervision looks in sw_stlouis_rescue_12) keeps its complete fields before the cut, marked
    _truncated. ValueError when there is nothing to keep."""
    body = content[content.find("{"):] if "{" in content else ""
    if "}" in body:
        return json.loads(body[:body.rfind("}") + 1])
    for cut in range(len(body) - 1, 0, -1):
        if body[cut] != ",":
            continue
        try:
            v = json.loads(body[:cut] + "}")
        except ValueError:
            continue
        v["_truncated"] = True
        return v
    raise ValueError("no complete JSON field in the reply")


class Observer:
    def __init__(self, log_path: Path):
        self.log_path = log_path
        self.proc = None
        self.last_error = ""

    def start(self, wait: float = 240.0) -> bool:
        if self.healthy():
            return True
        args = [str(SERVER), "-m", str(MODEL), "--mmproj", str(MMPROJ), "-ngl", "99", "-c", str(CONTEXT),
                "--host", "127.0.0.1", "--port", str(PORT), "--no-webui", "-np", str(SLOTS)]  # (quick looks + supervision side by side)
        log = open(self.log_path, "wb")
        self.proc = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT,
                                     creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS)
        end = time.time() + wait
        while time.time() < end:
            if self.proc.poll() is not None:
                return False
            if self.healthy():
                return True
            time.sleep(2)
        return False

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait(timeout=30)

    @staticmethod
    def healthy() -> bool:
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{PORT}/health", timeout=2) as r:
                return r.status == 200
        except (urllib.error.URLError, OSError):
            return False

    @staticmethod
    def slot_tokens() -> int:
        """The running server's context per slot (/props n_ctx): a server started earlier with a smaller -c is
        reused by start(), so the blind alarm compares against what actually runs. SLOT_TOKENS if unknown."""
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{PORT}/props", timeout=2) as r:
                return int(json.loads(r.read())["default_generation_settings"]["n_ctx"])
        except (urllib.error.URLError, OSError, ValueError, KeyError, TypeError):
            return SLOT_TOKENS

    def help(self, image: Path, idle: float, last_actions: list[str], state: str, actions: list[str], instruction: str = "") -> dict | None:
        """A short plan (bot action names) for a bot that has made no progress for `idle` seconds."""
        if instruction:
            state += f". Operator instruction (follow it when it applies): {instruction}"
        v = self.ask(image, HELP_PROMPT % (int(idle), ", ".join(last_actions[-6:]) or "none", state, actions), (960, 540))
        if v is not None:
            plan = v.get("plan") if isinstance(v.get("plan"), list) else []
            v["plan"] = [a for a in plan if a in actions][:5]
        return v

    def menu(self, image: Path, goal: str = "", history: str = "", banned: list[str] | None = None, instruction: str = "") -> dict | None:
        """Which button gets the game from this screen towards the goal (default: gameplay). `history`
        says what earlier presses on this same screen did; `banned` presses did not work here."""
        allowed = [p for p in MENU_PRESSES if p not in (banned or [])]
        text = MENU_PROMPT % (goal or MENU_GOAL, allowed)
        text += ("\nIn dialogs (Yes / No, OK / Cancel, Quit?) cross chooses the HIGHLIGHTED option. To choose another option,"
                 " first move the highlight (up / down / left / right) and press cross on a later step.")
        if history:
            text += "\nWhat happened before on this same screen:\n" + history
        if banned:
            text += f"\nDo not press {', '.join(banned)} here: it did not get anywhere. Choose something else."
        if instruction:
            text += f"\nOperator instruction (it takes precedence): {instruction}"
        v = self.ask(image, text, (960, 540))
        if v is not None and v.get("press") not in allowed:
            v["press"] = "none"
        return v

    def supervise(self, before: Path, now: Path, seconds: float, actions: list[str], state: str, all_actions: list[str],
                  instruction: str = "") -> dict | None:
        """Two frames `seconds` apart and the bot's actions in between: rendering faults in the newer
        one, and whether the bot plays well; if not, a corrective plan (bot action names). An
        operator's instruction (from the cockpit) takes precedence for the plan."""
        extra = f" Operator instruction, follow it when it applies (then bot_ok = false and a plan towards it): {instruction}." if instruction else ""
        text = SUPERVISE_PROMPT % (int(seconds), ", ".join(actions[-8:]) or "none", state, extra, STATES, all_actions)
        v = self.ask([before, now], text, NATURAL)  # (the frames as rendered: no downscale)
        if v is None:
            return None
        if v.get("state") not in STATES:
            v["state"] = "other"
        v["anomaly"] = bool(v.get("anomaly"))
        v["bot_ok"] = bool(v.get("bot_ok", True))
        try:
            v["severity"] = int(v.get("severity", 0))
        except (TypeError, ValueError):
            v["severity"] = 0
        plan = v.get("plan") if isinstance(v.get("plan"), list) else []
        v["plan"] = [a for a in plan if a in all_actions][:5]
        return v

    def classify(self, image) -> dict | None:
        """The neutral full-size question: which of A (normal) .. F (a fault) the frame shows."""
        v = self.ask(image, CLASSIFY_PROMPT, (1280, 720), max_tokens=120)
        if v is None:
            return None
        v["choice"] = str(v.get("choice", "A")).strip().upper()[:1] or "A"
        try:
            v["confidence"] = float(v.get("confidence", 0))
        except (TypeError, ValueError):
            v["confidence"] = 0.0
        v["fault"] = FAULTS.get(v["choice"], "")
        return v

    def colour(self, image) -> dict | None:
        """The colour question on the full-size frame without the HUD (the lowest quarter)."""
        img = (image if isinstance(image, Image.Image) else Image.open(image)).convert("RGB")
        img = img.crop((0, 0, img.width, img.height * 3 // 4))
        v = self.ask(img, COLOUR_PROMPT, (1280, 540), max_tokens=120)
        if v is None:
            return None
        v["fault"] = bool(v.get("fault")) and bool(v.get("flat_unshaded"))
        try:
            v["confidence"] = float(v.get("confidence", 0))
        except (TypeError, ValueError):
            v["confidence"] = 0.0
        return v

    def confirm(self, image, claim: str) -> dict | None:
        """A flagged fault looked at again, full size, with the claim in hand: real or not."""
        v = self.ask(image, CONFIRM_PROMPT % claim.replace('"', "'"), (1280, 720), max_tokens=150)
        if v is None:
            return None
        v["real"] = bool(v.get("real"))
        try:
            v["confidence"] = float(v.get("confidence", 0))
        except (TypeError, ValueError):
            v["confidence"] = 0.0
        return v

    def goal(self, image) -> dict:
        """The objective marker in one full-size frame: {"goal": "none" / "left" / "ahead" / "right", "x", "distance"}.
        A triangle gives the side (its x can be wrong); without one the marker must carry its distance label."""
        v = self.ask(image, GOAL_PROMPT, NATURAL, max_tokens=60) or {}
        tri = v.get("triangle") if v.get("triangle") in ("left", "right", "up", "down") else None
        dist = str(v.get("distance") or "").strip()
        # (an up / down triangle: the objective above or below, straight on: sw_penn_prison_arena_21's hand marker)
        side = "none" if v.get("marker") is not True else (
            {"up": "ahead", "down": "ahead"}.get(tri, tri) or ("ahead" if re.fullmatch(r"\d+\s*m", dist) else "none"))
        try:
            x = min(1.0, max(0.0, float(v["x"]))) if side != "none" and v.get("x") is not None else None
        except (TypeError, ValueError):
            x = None
        if tri in ("left", "right") and x is not None and (x < 0.5) != (tri == "left"):
            x = None  # (the triangle wins over a position on the other side)
        return {"goal": side, "goal_x": x, "distance": dist if side != "none" else "", "_seconds": v.get("_seconds")}

    def quick(self, image) -> dict | None:
        """The fast question for the live frames (every ~1 s, 320 x 180): which screen, anything broken."""
        v = self.ask(image, QUICK_PROMPT % (STATES, ""), (320, 180), max_tokens=170, text_first=True)  # (320 px: owner, for speed)
        if v is None:
            return None
        if v.get("state") not in STATES:
            v["state"] = "other"
        v["anomaly"] = bool(v.get("anomaly"))
        try:
            v["severity"] = int(v.get("severity", 0))
        except (TypeError, ValueError):
            v["severity"] = 0
        for k in ("passage", "companion", "light"):
            v[k] = str(v.get(k, "none")).lower() if str(v.get(k, "none")).lower() in ("left", "ahead", "right") else "none"
        v["enemy"] = str(v.get("enemy", "none")).lower() if str(v.get("enemy", "none")).lower() in ("left", "ahead", "right") else "none"
        try:
            v["enemy_x"] = min(1.0, max(0.0, float(v["enemy_x"]))) if v["enemy"] != "none" and v.get("enemy_x") is not None else None
        except (TypeError, ValueError):
            v["enemy_x"] = None
        v["in_light"] = v.get("in_light") is True or str(v.get("in_light")).lower() == "true"
        v["blocked"] = bool(v.get("blocked")) and str(v.get("clear_side", "none")).lower() in ("left", "right")
        v["clear_side"] = str(v.get("clear_side", "none")).lower() if v["blocked"] else "none"
        return v

    def ask(self, images, text: str, size: tuple[int, int], max_tokens: int = 300, text_first: bool = False,
            retry: bool = True) -> dict | None:
        """One question about one or more images (paths or PIL images, oldest first); the reply's
        JSON object. text_first: the question before the image, so llama-server reuses the cached
        prompt (the quick looks' long fixed text: 0.7-1.0 s a look otherwise)."""
        content = [{"type": "text", "text": text}] if text_first else []
        for image in images if isinstance(images, (list, tuple)) else [images]:
            img = (image if isinstance(image, Image.Image) else Image.open(image)).convert("RGB")
            img.thumbnail(size)
            buf = io.BytesIO()
            img.save(buf, "JPEG", quality=88)
            content.append({"type": "image_url", "image_url": {"url": "data:image/jpeg;base64," + base64.b64encode(buf.getvalue()).decode("ascii")}})
        if not text_first:
            content.append({"type": "text", "text": text})
        body = {"messages": [{"role": "user", "content": content}],
                "temperature": 0.1, "max_tokens": max_tokens, "response_format": {"type": "json_object"}}
        req = urllib.request.Request(f"http://127.0.0.1:{PORT}/v1/chat/completions", data=json.dumps(body).encode(),
                                     headers={"Content-Type": "application/json"})
        content = ""
        try:
            t0 = time.time()
            with urllib.request.urlopen(req, timeout=120) as r:
                reply = json.loads(r.read())
            content = reply["choices"][0]["message"]["content"]
            v = parse_reply(content)
        except (urllib.error.URLError, OSError, KeyError, ValueError) as e:
            # (why the look failed, for the look_failed cue: 6 supervision looks failed in
            # sw_haven_town_defense_04 with nothing in the server log)
            self.last_error = f"{type(e).__name__}: {str(e)[:120]}; reply {content[-160:]!r}"
            # (the model sometimes answers in prose, "the question asks to judge rendering faults, which are not
            # present ...", with an operator instruction set more often: 6 failed supervision looks a run.
            # Once more, told to answer with the object only)
            if retry and content and "{" not in content:
                return self.ask(images, text + "\nReply with the JSON object only, starting with {.", size, max_tokens,
                                text_first, retry=False)
            return None
        v.update(_seconds=round(time.time() - t0, 2), _raw=content, _size=list(img.size), _tokens=reply.get("usage", {}))
        return v

    def look(self, image: Path, extra: str = "", size: tuple[int, int] = (640, 360)) -> dict | None:
        """The model's verdict on one screenshot (None if it did not answer usable JSON). Routine
        looks use a small thumbnail (fast); a flagged picture is looked at again at full size."""
        img = Image.open(image).convert("RGB")
        img.thumbnail(size)
        buf = io.BytesIO()
        img.save(buf, "JPEG", quality=88)
        url = "data:image/jpeg;base64," + base64.b64encode(buf.getvalue()).decode("ascii")
        text = PROMPT + ("\n" + extra if extra else "")
        body = {
            "messages": [{"role": "user", "content": [
                {"type": "image_url", "image_url": {"url": url}},
                {"type": "text", "text": text}]}],
            "temperature": 0.1,
            "max_tokens": 300,
            "response_format": {"type": "json_object"},
        }
        req = urllib.request.Request(f"http://127.0.0.1:{PORT}/v1/chat/completions", data=json.dumps(body).encode(),
                                     headers={"Content-Type": "application/json"})
        try:
            t0 = time.time()
            with urllib.request.urlopen(req, timeout=120) as r:
                reply = json.loads(r.read())
            content = reply["choices"][0]["message"]["content"]
            v = parse_reply(content)
            v["_seconds"] = round(time.time() - t0, 2)
            v["_raw"] = content
            v["_size"] = list(img.size)
            v["_tokens"] = reply.get("usage", {})
        except (urllib.error.URLError, OSError, KeyError, ValueError):
            return None
        if v.get("state") not in STATES:
            v["state"] = "other"
        if v.get("hint") not in HINTS:
            v["hint"] = "none"
        v["anomaly"] = bool(v.get("anomaly"))
        try:
            v["severity"] = int(v.get("severity", 0))
        except (TypeError, ValueError):
            v["severity"] = 0
        return v

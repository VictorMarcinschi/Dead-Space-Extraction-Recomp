# Boot log: Dead Space Extraction (NPEB00347)

Findings in the order they came up: what was seen, the cause, the fix, how it was checked. Runs are
`tools\boot_headless.ps1 -Tag dse_bootNN` (logs in `userdata\dse_bootNN.err.log`).

## 2026-11-11: first recompile and first boots (dse_boot01 .. 04)

**Recompile.** First `rfom-recomp` run: 24,887 functions, 1 unresolved bctr, 0 unsupported, and nine "TOCs" that
were data tables. Two recompiler fixes (commit f70c869, details in `DISCOVERY_NPEB00347.md`): secondary TOCs must
be file-backed and shared by >= 16 different functions; a switch bound may test a zero-extended copy of the
index. Result: **24,580 functions, 292 jump tables, 0 unresolved, 0 unsupported**. `rfom.exe` builds from 17
generated files.

**HDD game.** PARAM.SFO CATEGORY is `HG`: the game expects to run from `/dev_hdd0/game/NPEB00347`. Runtime
(commit 17baf91): the game folder is mounted there read-only (mounts may have several path components; a path
missing in it falls through to the writable `/dev_hdd0` in userdata), argv[0] is
`/dev_hdd0/game/NPEB00347/USRDIR/EBOOT.BIN`, `cellGameBootCheck` answers type 2 (HDD) with the directory name.
Checked in dse_boot01: "cellGameBootCheck: HDD game boot", `cellGameContentPermit: /dev_hdd0/game/NPEB00347`,
every data file opens through that path.

**dse_boot01** (30 s): CRT, TLS (image 0 / 0x128 bytes), three `sys_memory_allocate` (1 + 23 + 143 MB),
`sys_spu_initialize(6, 1)`, `_cellGcmInitBody` (IO 2 MB + three `cellGcmMapMainMemory`), 1280x720, SPURS with 5
SPUs, libmixer's three threads, audio port (8 channels), `EV_PS3.TXT`, `VALID.EDAT`, `FILELIST.BIN` / `.000`.
The loader starts **one SPURS taskset + one task per file operation** (ELF 0x005BE700, entry 0x3050, the
`SPURS_Mixer`-named program; each exits with code 0 and the taskset is joined): about 13 before the stop. Works
on the interpreter (11-55 k instructions per SPU so far).
Stop: `[fatal] rsx: unknown DMA context 00000000`.
- Cause (dse_boot02, the message now names its user): an **NV308A image-from-CPU upload whose NV3062
  destination context was never written** (offset 0x01DC9430). PSGL relies on the DMA objects the console binds
  for a context before the game's first command; engines that program the RSX directly set every one they use.
- Fix: `rsx::Core::reset` sets those defaults (NV4097 DMA A / B, colour A-D, zeta, vertex A / B; NV0039 in = main,
  out = local; NV3062 source / destination = local; NV3089 source = local). The report and semaphore contexts are
  left as they were (a report written through an unset context still stops loudly).

**dse_boot03** (40 s) with these imports added: `_cellGcmSetFlipCommandWithWaitLabel` (NID 0xD8F88E1A: semaphore
offset = index * 0x10, acquire = value, then the flip), `cellGcmGetFlipStatus` / `cellGcmResetFlipStatus`
(0 done / 1 waiting, cleared at a flip), `cellGcmGetLastFlipTime`, `cellPadPeriphGetInfo` (CellPadInfo2 +
pclass type / profile, 180 bytes), `sceNpDrmIsAvailable` (as `...2`).
- **The game flips**: flip 494 after ~25 s, then a steady 59.9 flips/s, 3 draws per frame, frame median 16.7 ms
  (dse_boot04). It loads `COMMON.MNI` / `COMMON.MNM`, `FILE_COM.BIN`, `FILE_USA.BIN` and their `.000` packs.
- It then loads the PAMF module and creates its **cellSail** player: 12 unimplemented cellSail calls in a row
  (0x346EBBA3, 0x17932B26, 0x3D0D3B72, 0x1139A206, 0x1C983864, 0x2E3CCB5E, 0x18BCD21B, 0x4CC54F8E, 0xBDF21B0F,
  0x3A2D806C, 0x9553AF65, then 0x7EB8D6B5 from 0x004788D4) and waits. Screenshots of flips 120 and 400
  (`gamedata\shots\boot04_*.png`) are **black**: the logo movie `VG.PAM` never starts or ends.
- Also unimplemented on the way: `cellMsgDialogClose` (from 0x00475AD4).

**VALID.EDAT.** `sub_002B8AC0` (called from `sub_000D4178`; decompile in `gamedata\decomp\edat_check.c`): sets a
byte at object + 2 to 1, calls `sceNpDrmIsAvailable(klicensee, "<usrdir>/VALID.EDAT")`, opens the file
(`cellFsOpen` with an 8-byte argument), fstats and reads it, builds a string with a format and three strings of
its own and compares it with the file's text; on equality the byte becomes 0. So byte = 1 means "not validated".
The runtime has no keys: the file reads as encrypted bytes, the compare fails, the byte stays 1, and **the boot
goes on anyway** (what the byte gates is open: a trial / unlock flag is likely). `cell_fs.cpp` serves a decrypted
copy when the user puts one next to the file (`VALID.EDAT.dec`, `VALID.unedat` or `VALID.EDAT.unedat`) and warns
once otherwise. **To do:** find the readers of that byte in Ghidra; a user-decrypted copy is the fallback if it
gates content.

**Next, in log order:** cellSail (first a player that opens the stream and reports it finished, so the logo
movie is skipped and the front end can come up; then real playback: PAMF demux, H.264 through the existing
Media Foundation path, ATRAC3plus or LPCM audio), `cellMsgDialogClose` and the other dialog calls, cellResc if
the front end flips through it, save data, then the SPU image list for the two embedded programs.

## 2026-11-11 (later): cellSail as empty sessions; title screen, main menu, chapter briefing (dse_boot05 .. 08)

**The game's movie player** (decompiles in `gamedata\decomp\sail*.c`): object with the CellSailPlayer at +0x28, sound
adapter +0x428, graphics adapter +0x528, the player's state at +0x754, the game's own state at +0x760
(1 create descriptor + open, 2 opening, 3 start, 4 starting, 5 playing, 7 finished, 8 stop, 9 stopping, 10 done /
error). `sub_00478C10` starts a movie, `sub_00477C10` is the per-frame update (returns "still playing" while the
state is not 9 / 10), `sub_00477B40` the state step. The first event handler (`sub_004787C8`) completes the boot
future and replaces itself with `sub_00476C6C`, which only forwards each event to an event port
(`sys_event_port_send`, 4 tries 5 ms apart); `sub_00477440` reads one event per update and switches on the event's
major: 1 error -> 10; 2 call completed (minor 2 open stream: 2 -> 3; minor 10 start: 4 -> 5; minor 3: PTS reset);
3 state changed (stores it; in 7 -> 8); 4 stream opened; 5 stream closed (DestroyDescriptor); 8 session finished
-> 7. Its descriptor setup (`sub_004775D8`) has PAMF, MP4 and AVI branches; PAMF uses `cellPamfReader*`.

**`runtime/src/cell_sail.cpp`** (new): a player without decoders. Boot, OpenStream, Start and Stop send the real
player's events in order (on the calling thread), a started stream finishes at once, the adapters never have a
frame, futures are `{set, result}` in the guest's structure. 38 cellSail imports + 2 cellPamf. Argument order of
`cellSailPlayerInitialize` taken from the game's call (r4 = 6, r5 allocator, r6 handler, r7 argument).
`RFOM_SAIL_LOG=1` logs events. Checked in dse_boot05: boot, CLOSED, `VG.PAM` descriptor, open, start, finished,
stop, all handled; the logo movie is skipped (**real playback is still to do**).

**Result (dse_boot05):** the **title screen renders** (planet, asteroids, "Press START button", the copyright
line) at 59.9 flips/s, ~189 draws per frame, 0 skipped draws (`gamedata\shots\boot05_*.png`).
**dse_boot06** (`RFOM_PAD_SCRIPT=30:start,40:cross,50:cross`): Main Menu (Story Mode, Challenge Mode, Options,
Credits, BACK; the selected entry is white) and then the **Chapter 1 briefing "Worlds Apart"** with BACK /
CONTINUE. No save-data call was made on the way.

**Open: the chapter briefing takes no input** (dse_boot07 / 08: d-pad right / down / left, left stick down /
right, cross after each; neither BACK nor CONTINUE ever becomes white). Candidates, to check in this order:
1. the screen's own input: on a pointer game the two buttons may want the on-screen cursor (the right stick or the
   SIXAXIS / Move pointer) or another button (e.g. cross only after a selection made with the cursor); find the
   screen's update in Ghidra from the pad read;
2. the "not validated" byte of the `VALID.EDAT` check (object + 2, `sub_002B8AC0`): find its readers;
3. something the screen waits for (`cellMsgDialogClose` is called once at boot, no dialog is ever opened; the
   Rating field is empty).
Also to check against console footage: the title screen may lack its logo, and the menus have no frames or
panels (0 draws are skipped, so a missing element would be a blend / texture problem, not a skipped draw).

## 2026-11-11 (evening): the VALID.EDAT check, save system on, Select Profile (dse_boot09 .. 16)

**Why the chapter briefing took no input: the game ran without its save system.** `sub_000D4178` (boot) calls
`sub_002B8AC0` (the VALID.EDAT check, see above) and then, only when the check's byte is 0, `sub_002B76C8` (the
save-data manager: `%s/DATA_DSE/SYSIMAGE`, the `enginex_*` save callbacks, a 0xC800-byte buffer) and
`sub_002B8908` (trophies, NPWR01462). The compare is `strcmp(file text, sprintf("%s %s %s", three strings of the
executable))` at 0x002B8C90; its result is tested at 0x002B8C98.
- **Game patch: hook 0x002B8C98 makes the result 0** (`dse_edat_compare_hook`,
  `RFOM_DSE_EDAT_CHECK=0` off, four code words checked). dse_boot09: "VALID.EDAT compare failed ... treated as
  equal", then `sceNpTrophyInit`, `cellSaveDataListAutoSave` (prefix `NPEB00347-AUTO`, 0 saves, the fixed callback
  ends the operation) and three `cellSaveDataAutoLoad("NPEB00347-AUTO0..2")` (no save: the status callback
  returns -4, the game's "no data" answer).
- Story Mode now leads to **Select Profile** (three "New Profile" slots, BACK / CREATE) instead of straight to
  the briefing.

**Added on the way:** `cellSaveDataFixedSave2` / `FixedLoad2` (ListAuto without the errDialog argument; not called
yet), `cellMsgDialogOpen2` / `OpenErrorCode` / `Close` / `Abort` / progress calls with deferred callbacks from
`cellSysutilCheckCallback` (no dialog UI: text logged, button dialogs answered YES / OK, a no-button notice
with cancel allowed is dismissed, one with cancel disabled stays until the game closes it), `cellL10n`
(`l10n_get_converter`, `l10n_convert_str`, `UCS2stoUTF8s`: UTF-8 / UTF-16 / UCS-2 / ISO-8859-1), the RSX hardware
cursor calls (`cellGcmInitCursor`, `SetCursorPosition`, ...: state kept and logged; **the game does not call
them**, so its pointer is its own drawing). The game's autosave notice is a type 0x81 dialog (no buttons, cancel
disabled) that the game opens and closes itself during boot.

**SPU, static list v1** (`tools/spurecomp/images_NPEB00347.txt`): both embedded ELFs, 4 images, 61 functions,
6,886 instructions, 1 undecodable word; linked into `rfom.exe` (`generated_spu`). **Not verified yet**: the runs
above used `RFOM_SPU_RECOMPILED=0`; a lockstep run (`RFOM_SPU_LOCKSTEP=1`) is the next SPU step.

**Open: the menus are driven by a pointer that is not visible.** Measured with scripted stick values and
`tools/shots/RegionBrightness.java` (which entry is white in each screenshot):
- at rest the entry under the screen centre is lit (Select Profile: the middle slot);
- left stick fully right for 4 s: the lit entry goes middle -> right slot -> none within 40 flips (dse_boot13);
- lx=149 with ly stepped 195 / 210 / 225 / 240 / 250 / 255 (1 s each): the middle slot goes dark and **CREATE is
  lit in one sample** 20 flips later (dse_boot14);
- lx=139, ly=160 for 5 s: the middle slot stays lit (dse_boot15: a dead zone, or too small a move);
- lx=149, ly=233 for 4 s with cross at 2 s and 3 s: nothing lit afterwards, still Select Profile (dse_boot16).
So the left stick moves a pointer and cross did not act on CREATE in passing; whether the stick sets a position
or a speed is **not settled** (boot14 fits both, boot15 / 16 disagree with the simple forms of each), and the
pointer is never drawn (a render gap, or hidden for a controller). `sub_00473438` is the controller assignment
(cellPadPeriphGetInfo at object + 0x944, pad data at + 0x540 + port * 0x84, Move through cellGemGetState), not
the pointer. Flip numbers do not map to script seconds reliably between runs (t = 50 s was flip ~2950 in one
run and ~3110 in the next): use `RFOM_PAD_LIVE` or more samples for timing.
**Next:** find the pointer's coordinates (the readers of the pad data's stick bytes, or a memory diff between two
stick positions), log them, then drive the menus by position; find why the pointer sprite is not drawn. On PC
the pointer is the natural place for the mouse.

## 2026-11-11 (night): the pointer found; a profile is created and saved; first 3D scene (dse_boot17 .. 21)

**The pointer.** Found with memory snapshots at known stick positions (`RFOM_MEM_SNAP` + `tools/shots/MemDiff.java`:
rest, stick right, rest, stick down, stick left) and a hardware write-watch (`RFOM_HW_WATCH=928AC0:4:w`):
- one 0x90-byte record per player from **0x00928A80** (initialised for four players by `sub_004C8098`): an aim
  ray (points and a direction) at +0x00 .. +0x3F, the **normalised position at +0x40 / +0x44** (0.5, 0.5 at rest;
  0..1), a -1..1 copy at +0x48 / +0x4C, **display pixels at +0x50 / +0x54** (640, 360 at rest);
- every frame `sub_004C8B48` (cursor object in r3, its record at +0x180) calls `sub_004C89E8` -> `sub_004C86F4`,
  which adds `stick axis * sensitivity * frame time` to x / y for a controller (for a Move it takes the
  controller's position), then `sub_004C7FB4`, which writes the pixels. The position **accumulates, stays when
  the stick is released and clamps at the screen edges** (full deflection crosses the screen in well under a
  second), which is what the earlier measurements could not tell apart;
- the raw left stick as a float is at 0x0092DA20. The pointer sprite is still **not drawn**.
- **Hook 0x004C7FB4** (`dse_pointer_hook`, four code words checked): `RFOM_PAD_SCRIPT` / `RFOM_PAD_LIVE` item
  **`a-b:point=x/y`** holds the pointer at that display pixel; `RFOM_DSE_POINTER_LOG=1` logs it. Without either
  the hook changes nothing. This is also where direct mouse aim will go.

**The front end, by pointer** (pixels at 1280x720; cross confirms what is under the pointer):
Press START -> Main Menu (cross: Story Mode has the default focus) -> **Select Profile** (slots at 300 / 580 /
878, 195; BACK 498, 657; CREATE 746, 657) -> "Create new profile?" (Yes 635, 258; No 635, 415) -> the game saves
(`cellSaveDataAutoSave("NPEB00347-AUTO1")`: ICON0.PNG 84,872 bytes and SYS-DATA 51,200 bytes, in
`userdata\dev_hdd0\home\00000001\savedata\`) -> Main Menu (Story Mode 440, 134; Challenge Mode 875, 124; Options
893, 425; Credits 878, 538; BACK 635, 657).
With the save present (dse_boot21) each boot runs three `enginex_auto_load` threads; AUTO1 reads back
(SYS-DATA, 51,200 bytes). Script used:
`30:start,40:cross,50-52:point=580/195,51:cross,55-57:point=746/657,56:cross,62-64:point=440/134,63:cross,`
`70-72:point=775/657,71:cross,...` (CONTINUE at 775, 657 repeated).

**First 3D scene (dse_boot21).** After those presses the game opens `M00.MNC` and renders a scene: a figure in
an engineering suit in a dark room with spot-lit suit lockers; **~1,430 draws per frame at 30.0 flips/s** (frame
median 33.4 ms: the game's own rate in a level). The screenshots of flips 6200 and 7100 are identical: it waits
for something (an overlay or prompt that is not visible, or input). Renderer gaps logged there, both skipping
draws: **texture format 97** (142 draws per 150 frames) and **sampling the bound depth surface while writing it**
(131 per 150 frames).

Still to do, in this order: what the scene waits for (and the missing 2D layer: pointer sprite, menu panels,
logo, prompts); the two renderer gaps; the SPU lockstep run (every run so far used `RFOM_SPU_RECOMPILED=0`);
movie playback.

## 2026-11-11 (late): the missing 2D layer and faces were culled front faces; Chapter 1 plays (dse_boot22 .. 25)

**Cause of the "missing" picture parts.** Frame captures (`--rsx-capture gamedata\captures\auto --rsx-capture-at
2400,6500`; a path with spaces breaks the boot script's argument list, use a relative one) replayed with
`rfom-rsx-replay --headless --draws`: the menu's text is drawn with depth test and culling off, but its panels,
cards, buttons, prompts and the pointer are quads drawn **with culling on and FRONT_FACE never written** (0).
PSGL leaves the rasteriser state at the context's start values, as it does the DMA objects. The renderer took
"front 0" as clockwise, so every culled draw lost its front faces: no menu panels, no logo, no pointer, an
asteroid without its lit side, and in the level the whole foreground layer.
- Fix: `rsx::Core::reset` sets CULL_FACE = BACK (0x405) and FRONT_FACE = CCW (0x901); the pipeline also treats a
  0 from older captures as CCW. `rfom-rsx-replay --draws` prints cull face and front face.
- Replays of both captures before / after (`gamedata\replay\`): frame 2400 goes from bare text over the planet
  to the full Select Profile screen (frames, three profile cards with emblems, button prompt, BACK / CONTINUE,
  the pointer's cross-hair lines and ring); frame 6500 from "a suited figure in a dark room" to **the opening's
  video-log hologram** (a woman speaking, scanlines) in front of that room. Both replays: 0 skipped draws, end
  state matches the game.

**So the level was running all along:** the opening is about two minutes of video log (sound on the front
channels the whole time), then the camera moves through the facility and out to the dig site. START opens the
Pause menu (Weapon Info, Options, How To Play, Restart Level, Quit To Main Menu, RESUME GAME).

**dse_boot25** (330 s, native SPU code on, the script below): title screen with the logo, Main Menu, Select
Profile, **Select Difficulty** (Normal / Hard / Expert / Impossible), the briefing, the level; at flip 12300
gameplay with the aiming reticle, a companion and the dig site; 30.0 flips/s, 1,340-1,980 draws per frame.
`30:start,40:cross,50-52:point=580/195,51:cross,55-57:point=746/657,56:cross,62-64:point=440/134,63:cross,`
`70-72:point=775/657,71:cross,80-82:point=775/657,81:cross,90-92:point=775/657,91:cross,100-102:point=775/657,101:cross`

**Also in this round**
- Texture formats **R5G5B5A1 (0x97)** and D1R5G5B5 (0x9D): rewritten to A1R5G5B5 at upload (142 draws per 150
  frames were skipped for 0x97 before).
- **SPU, static list v1 verified by use:** `RFOM_SPU_LOCKSTEP=1` run to the level (dse_boot24) reported no
  mismatch (the totals line is printed at exit and the run was ended by its timeout), and dse_boot25 ran on the
  compiled code. The game's SPU use is light: 16 short task runs in a boot.
- `RFOM_MSGDIALOG` / pointer / snapshot tools as described above.

**Open**
- **"Sampling the bound depth surface while writing it"**: still skips 35-110 draws per 150 frames in the level
  (an A8R8G8B8 read of the bound Z24S8 surface with depth writes on); the captured frame 6500 has none, so it
  needs a capture of a frame that has one.
- Movies are skipped (cellSail without decoders); message dialogs have no UI; the hardware-cursor calls are
  unused.
- Nothing has been played by a person yet: input is a controller's left stick moving the pointer (fast), or
  the script's `point=`. Direct mouse aim belongs in `dse_pointer_hook`.
- Not compared with console footage; not shown to anyone in a window yet.

## 2026-11-12: first visible run, and the input layer for a pointer game (dse_visible01, dse_boot26 .. 29)

**First visible run (dse_visible01, ~10 minutes, window with sound).** Reported from it: picture and sound are
right; there are performance drops, sometimes with sound noise (handed to a separate performance pass,
`docs/PERFORMANCE_NPEB00347.md`); **the controller did nothing**, sticks included.
- The controller was read (an Xbox pad on port 0; its stick and button edges are in the run's pad log), but the
  first mouse option set the pointer from the cursor position every frame. The engine's shared key layer
  captures the cursor at the window centre for mouse look, so the pointer was pinned there and
  every stick movement was overwritten in the same frame.
- The same layer had no "gameplay" keys for this game, treated every screen as the front end
  (Enter sent START with cross: it paused in the level) and turned mouse movement into right-stick input.

**The game's controls** (its own Pause > How To Play pages, read in headless runs dse_boot27 / 28; three pages:
motion controller, motion + navigation controller, wireless controller). Wireless controller: **R1 fire, R2
alt-fire mode, L1 or square reload (again in the shaded zone: instant reload), d-pad change weapon, L2 melee,
cross Kinesis (again: drop; R1: shoot away), circle held: faster reticule**, START pause. The left stick moves
the reticule. (START does not open the pause menu during the opening video log; it does afterwards.)

**New input layer for this title** (`cell_pad.cpp`, selected by TITLE_ID NPEB00347; the shared table and
mouse look are unchanged):
- **Mouse = pointer.** The captured mouse's counts go to `pad_pointer_delta`; `dse_pointer_hook` adds them to
  player 1's pointer record (0x00928A80 only), one count = one display pixel x `RFOM_DSE_MOUSE_SENS`. Added
  after the game's own stick integration of the frame, so **controller and mouse both move it**.
  `RFOM_DSE_MOUSE_POINTER=0` turns the mouse part off; F2 frees the cursor (F1 opens the control map).
- **Keys** (`userdata\keybindings.txt`, rewritten with these defaults; the old file was the previous layout's):
  left button fire (R1; before a level is loaded: confirm), right button alt-fire (R2), R reload (L1),
  middle button / V / F melee (L2), E Kinesis (cross), Q triangle (a guess for Stasis), Shift faster reticule
  (circle), arrows / WASD / wheel d-pad, Esc pause (START; before a level: back), Enter / Space confirm (cross;
  START too before a level, for the title screen), Backspace back, Tab SELECT.
- "A level is loaded" = the game has opened a `DATA_DSE/M<nn>.MNC` (`cell_fs.cpp` note_level). **Known gap:**
  in the pause menu inside a level the left button is fire, so entries are confirmed with Enter or Space.
- `RFOM_MOUSE_SCRIPT=a-b:dx:dy` (counts per pad poll) drives the pointer in pointer titles, for headless tests.

**Checked headless (dse_boot29), keyboard and mouse only:** Enter on the title and main menu, scripted mouse
moves landing within a few pixels of their targets (579, 209 for the profile card; 760, 666 for CONTINUE; 460,
126 for Story Mode), left click confirming each, the level loading; in the level the same keys log as R1
(left button), START (Esc) and cross alone (Enter). **Not checked: a real controller and a real mouse in a
window** (to be confirmed in a visible run); the pointer's speed under the stick (about 1,000 pixels per second
at full deflection) has not been compared with the console.

## 2026-11-12: second visible run, pause menu and shake (dse_visible02, dse_boot30 .. 35)

**Second visible run (dse_visible02, ~9 minutes, mouse and keyboard; no controller was tried).** Picture and
sound reported very good at 60. Three input gaps reported: the left button does not confirm in the pause menu,
Esc pressed again in the pause menu quits instead of resuming, and the game's "shake the controller" prompt has
no key.

**What the pause menu does (dse_boot30 / 31).** START opens it; a second START does **not** resume: it confirms
the entry under the pointer (RESUME GAME when the pointer rests there, Quit To Main Menu in the visible run),
and does nothing when the pointer is on no entry. Circle does nothing either. Only a cross on RESUME GAME (640,
657) resumes; a page's BACK button is at the same place.

**The paused state.** The cursor object (r3 of `sub_004C7FB4`) keeps a stack of focus owners at +0x1C4 /
+0x1C8, but they are heap windows of one class with nothing that names the pause menu (`RFOM_DSE_POINTER_DUMP=1`
logs them). Snapshots of the heap and the data segment in both states (`RFOM_MEM_SNAP`, new
`tools/shots/MemState.java`: memory that holds one value in every snapshot of state A and another in every
snapshot of state B) gave two globals: **the word at 0x00769954 (game-state block 0x00769500 + 0x454) is 1
while paused**, 0 while the level runs (read by about twenty gameplay functions, e.g. `sub_001800D8`,
`sub_002479B0`), and the app state handler's byte at 0x0064EA18 is its inverse. Both also read "paused" while
a level is loading.

**Changes** (`cell_pad.cpp`, `game_patches.cpp` `dse_paused()`: read only, code words of two readers checked):
- While paused the key table's menu column applies: **the left button confirms** (cross).
- **Esc in the pause menu clicks the bottom button**: the pointer is held on (640, 657) for 400 ms and cross is
  pressed from 150 to 300 ms of it. On the Pause page that is RESUME GAME, on a page (How To Play, ...) BACK.
  Not handled: the "Are you sure you want to quit?" box has no button there (click Cancel). A controller's
  START is passed through unchanged, as on the console.
- **Shake**: the game's pad reader (`sub_00472118`) tests the raw sensor words (x and z outside 475..555, y
  outside 330..470). New action `shake` (default key **X**, held): the sensor words swing past those limits 7
  times a second. On a controller without an accelerometer (Xbox pads) holding a stick click (L3 / R3) does the
  same; the game's own controls do not use the stick clicks.

**Checked headless (dse_boot35):** Esc pauses, a left click on How To Play opens it, Esc goes back, Esc again
resumes, Esc pauses again, a left click on Quit To Main Menu opens the confirmation box. The shake key's
on / off is logged; **its effect on a shake prompt has not been seen** (no prompt reached in a test run), and
nothing of this round has been tried in a window.

## 2026-11-12: movie pictures play (dse_movie01 .. 03, opt-in)

**The files.** `VG.PAM` (logo, 11.3 s) and `OUTRO.PAM` (40.8 s) are PAMF 0041: a 2048-byte header, then an MPEG-2
program stream in 2048-byte packs. Video is PES stream 0xE0, H.264 High 4.1 at 1280x720 and 29.97 Hz with access
unit delimiters; sound is private stream 1 (0xBD, sub-stream 0), **ATRAC3plus**.

**How the game takes frames** (`gamedata\decomp\sail2.c`, `sail5.c`): it allocates three 0x151800-byte buffers
(1280 x 720 x 1.5) and hands them to the library through the graphics adapter's allocation callback
(`sub_004772FC`: `alloc(arg, size, count, u8** frames)` returns 3). Once per flip `sub_00478DAC` calls
`cellSailGraphicsAdapterGetFrame`; on a new session it reads the format (width, height, pitch, aspect ratio
at +0x11) and draws the buffer as three textures (Y, then U and V at half size). The sound adapter is polled
from the mixer callback (`sub_00478858`) and wants 48 kHz float samples in 2, 6 or 8 channels.

**`cell_sail.cpp`, `RFOM_SAIL_PLAY=1`** (off by default): a worker thread demuxes the file, splits the video
stream at the delimiters and decodes it with the engine's H.264 decoder into a queue of six planar frames.
GetFrame hands out the frame due on the movie's clock (the host's, started with the first frame, stopped by
`cellSailPlayerSetPaused`) in the next of the game's buffers, and sends SESSION_FINISHED once the last frame's
time has passed. Two things found on the way: the URI is `x-cell-fs:////dev_hdd0/...` (scheme stripped), and
the decoder's picture times follow input order, so with B pictures a quarter of the frames looked late and were
dropped (92 of 342); pictures now take the earliest outstanding time (3 dropped).

Checked headless (dse_movie03): the logo movie plays for its 11 s at 60 flips/s, 339 of 342 frames shown, then
the front end comes up as before. **Not done: sound (no ATRAC3plus decoder in the project), A/V sync calls,
`OUTRO.PAM` was not reached in a test, and nobody has watched it in a window yet.**

## 2026-11-12 (later): movie sound (dse_movie04)

**Decoder.** FFmpeg's ATRAC3plus decoder in the standalone form the PPSSPP project extracted
(`third_party/at3_standalone`, LGPL-2.1-or-later). Its three PPSSPP
dependencies are replaced by stand-ins in `rfom_shim/` (config header, aligned allocation, log function);
the decoder sources are unchanged.

**Stream.** Private stream 1: each PES payload starts with a 4-byte sub-stream header; the rest is a run of
frames, each behind an 8-byte header (`0F D0`, 3 bits rate, 3 bits channel configuration, 10 bits
(bytes / 8 - 1), 4 more bytes). Both movies: stereo, 688-byte frames, 2048 samples a frame at 48 kHz.

**Player.** The worker decodes the sound in the same pass into one interleaved stereo buffer.
`cellSailSoundAdapterGetFrame(adapter, samples, info)` (the game's mixer callback, 256 samples a block) returns
the next block as big-endian floats in a guest buffer of ours, read from where the movie's clock is: more than
0.15 s behind it jumps, more than 0.15 s ahead it waits. `GetFormat` reports 2 channels at 48 kHz. The
video queue went from 6 to 24 frames so the worker reaches the sound of a moment before it is due.

Checked headless (dse_movie04): 270 sound frames decoded, 2,141 blocks (11.4 s) handed to the game with no
jump, decoded peak 1.14, mixer output peak 0.77 while the movie ran; 340 of 342 pictures shown. **Nobody has
heard it yet**: level, channel order and sync still need a listening test. The decoder's start-up delay
is not compensated.

**Later the same day (dse_visible05):** the logo movie was watched and heard in a window (picture, colours, sound
level and sync judged right). Movies now play by default; `RFOM_SAIL_PLAY=0` skips them as before.

## 2026-11-12 (evening): depth feedback draws, dialog window, start screen and settings overlay

**Draws that sample the bound depth surface while writing it** (`rsx_d3d12.cpp`, the A8R8G8B8 read of a Z24S8
surface): they were skipped ("sampling the bound depth surface while writing it"; five frame samples with one
skipped draw each in a 30-minute run). They now read the depth-as-colour copy taken before the draw, as the
same draws already did with depth writes off; the copy is stale again after each such draw, so each costs one
conversion. `RFOM_DEPTH_FEEDBACK_SKIP=1` is the old behaviour. The two captures at hand replay pixel-identical
(neither contains such a draw): **the new path itself has not run yet.**

**System dialogs** (`cell_sysutil.cpp`, `settings.cpp`): `RFOM_MSGDIALOG_UI=1` shows a cellMsgDialog in the
settings overlay's look over the dimmed picture. The dialog call queues it and posts to the game window; the
window thread shows it (`settings::show_message`) and queues the game's callback with the answer (YES / NO,
OK, or ESCAPE for a notice). A dialog without buttons (the autosave notice at boot, type 0x81) stays until the
game closes it: the panel polls a "closed by the game" flag every 15 ms. Without a visible window, and without
the switch, dialogs are answered at once as before. Looked at as preview images only.

**Start screen and settings overlay.** The shader preparation screen is restyled (cyan on near-black,
Bahnschrift, segment marks; the art is still the user's own PIC1 / ICON0). The F10 overlay's rows are this
game's: frame rate in levels (`DSE_FPS`), resolution scale, fullscreen, v-sync, HDR, movies (`SAIL_PLAY`), edge
smoothing, sharpening, anisotropic filtering, frame pacing (`VBLANK_LOCK`), sound thread priority, index cache,
shader preparation, mouse pointer speed (`DSE_MOUSE_SENS`), dead zone, rumble, audio device. Rows that do not
apply to this game (a 60 fps hook, MSAA, shadow, gamma and job-system options) are gone. Previews:
`rfom --precompile-preview <png>` and `rfom --settings-preview <dir>`.

**Menu keys after "Quit To Main Menu" (seen in dse_visible07).** The key layer took "a level file was opened"
as "in a level", which stays true after quitting: back in the menus the left button fired instead of
confirming and Enter no longer sent START on the title screen. It now asks the game (`dse_level_state()`):
the paused word (pause menu / loading) and the app state byte at 0x0064EA18, which is 1 only while a level
runs and 0 in the front end before and after one. Built, not run yet.

## 2026-12-25: device lost early in Chapter 1 on a slower GPU; overlay on the controller

**Symptom** (a player's log, Radeon 780M, 2x resolution): `Present failed (887A0005, reason 887A0006)` about a
minute into the level, then `cannot allocate a 4194304-byte buffer`.

**Cause.** `retire()` filed resources under the current slot, but after `end_frame()` that is already the next one,
whose fence is a command list older. `flip()` empties the index cache in that window once its pages reach 1 GB
(stale lists never give their space back), so the pages were freed while the submitted frame still read them. A
GPU that finishes the frame first never shows it. **Fix:** between lists, `retire()` files under the slot
submitted last.

**Checked headless** with `RFOM_INDEX_CACHE_MB=16` (frequent clears), 2x. Before, on an AMD integrated GPU: same
errors, with a page fault in a recently freed resource (dse_idx_old_amd). After: 115 s into Chapter 1 on that GPU
and on an RTX 5080 with no error (dse_idx_fixed_AMD / _NVIDIA). Not run up to the default 1 GB cap.

**Added:** `RFOM_GPU=<part of a name>` picks the adapter; `RFOM_DRED=1` logs what the GPU was doing when the device
was lost. Back + Start on the controller opens the settings overlay, which has EXIT TO DESKTOP: both
used with an Xbox controller in the menus (dse_visible09, 10); the combo has not been pressed inside a level.

## 2026-12-25: button prompts per device, control map on F1, launcher

**Prompts** (`RFOM_PROMPTS=auto|kbm|xbox|ps`, `0` = the game's own; `auto` is the default). The game keeps every button icon in one 512x256
texture and names an icon in its texts by a token: `(D_...)` for the wireless controller, `(M_...)` for the motion
controller, `(S_...)` for the navigation controller. `ui_glyphs.cpp` redraws that texture at four times the size for the
device in use (from `keybindings.txt` for the keyboard) and the texture-pack path swaps it live. Texts that name a button
in words, or only say "shake", get an icon token instead: `dse_prompt_texts` serves `DATA_DSE/FILELIST.000` with 30
places changed, each checked by a hash first; the file itself is not touched, and one mismatch drops the whole set.
English only: the other languages keep their words.

Two things the runs showed: the front end's "clear the selected profile" uses the *motion* controller's triangle, and
How To Play has two pages about that controller even when none is connected. Those pages now say that it is not used.
The triangle had no key in the menus; Q (Stasis) sends it there too.

**F1** opens the control map over the picture for the device in use; a running level is paused with START and resumed
through the menu's RESUME GAME. **F2** frees the mouse (F1 did before).

**Launcher** (`rfom --launcher`): PLAY starts the same program again without that argument, so every switch the
settings changed is there from the start; the game ends with the launcher and its exit code is passed on.

**Checked:** title screen, profile page, How To Play and the F1 pause and resume in Chapter 1, headless (dse_prompt02 to
08); the launcher with a hidden
window (settings changed, saved, PLAY, both processes end together). **Not checked:** any of it in a visible window,
the prompts inside a level, switching with a real controller.

**Played in a window (dse_visible11, 12; mouse and keyboard):** launcher, menus and Chapter 1 at 60 fps. One prompt was missed:
when an enemy grabs the player the game shows a large cross, which is not in the icon texture but a 64x64 texture
of its own. A grab has two steps: the text asks for a shake (key X, held under a second is enough), then the large cross
asks for cross (key E). The cross looks like the letter X, so a keyboard player went on shaking. It is now drawn for the
device too (`kPromptAction`); checked by replaying a capture of that moment for all three devices, and in the running
game (below). The packs hold two more large
icons, L2 and the motion controller's button, next to it; they appear to be the same prompt for the
controllers this version does not use, and stay as they are. `rfom-rsx-replay --sfo <PARAM.SFO>` tells the replay which title it draws; with the default (`auto`) add `--loops 6`, as the device is picked at a flip and a single frame is drawn before the first one.

**Starting Chapter 1 in its second part** (`RFOM_DSE_START=M00b`, off by default, for testing). `sub_000D4810(game, level
id)` starts every level; the menu's CONTINUE passes the id from the chapter table at 0x00643E04 (28 bytes per entry, id
at +12: M00 = 0x01000384), and the game goes on to M00b (0x0100044A) through the same function. The hook at its entry
changes the id once per process; `sub_000DEA64` turns ids into file names. The game saves only when an option changes and
when a chapter is completed, so leaving in the middle of one starts it again. Headless with a copy of a profile: M00b
loads and plays; the plasma cutter waits at (480, 385) for cross, then ACCEPT at (768, 650); the grab comes 34 s later.
Without a press the player dies and the part restarts; key X, then E at the large icon, throws the enemy off.
Without the switch M00 loads as before. Finishing the chapter this way counts as finishing it: use a copy of the profile.

## Light above white with HDR output (2026-12-26)
Report: with HDR on, lit surfaces glow in a strange way, "not bright enough, but blown out still" (capture near the
end of Chapter 2, a ship over the walkway). Cause: the game doubles its vertex light (vertex constant 467.y = 2, so
128 is full light) and the ship's baked colours go up to 207, about 1.6 times white. The 8-bit scene surface cuts that to a
flat 255, and the HDR pass then guessed a brightness from it: near white its curve is so steep that the film grain of
the last pass turned into jumps between about 200 and 700 nits, on the ship as much as on real lamps.

`RFOM_HDR_SCENE=1` (opt-in, settings row "HDR light from the game"; does nothing unless HDR output is active) keeps
colour surfaces of 1280x720 and larger in FP16: shader outputs are clamped below 0 and in alpha only, and the HDR
pass shows values up to white as SDR does, at the paper white, and rolls off what is above towards the display's
peak. `force` also applies without HDR output (replays, headless runs). Measured: off = pixel-identical (2 captures); the
previous-frame blend of Chapter 1's grab settles at 2.8 times white (60 replays); about 0.6 ms more per frame at
4K; 90 s of the level headless at 60 flips/s. Seen on an HDR display for 6.5 minutes (dse_visible15): no complaint. The
screen-space and ray-traced effects look for an 8-bit scene surface and stay off with it.

The same capture pair shows a lamp's glow missing in its second frame: a full-screen quad's vertices were already
overwritten by the frame after next. The game keeps two vertex buffers, one per frame in turn, and recording a
capture stops the RSX side for 0.4 s. `RFOM_FLIP_AHEAD_LOG=1` counts further frames queued at each flip: 3 of about
9,000 flips, all in the run that also took 4K screenshots. Not a fault in normal play; do not trust the second frame of a pair.

## Quit to desktop in the main menu (2026-12-26)
The main menu has QUIT TO DESKTOP next to BACK (`RFOM_DSE_QUIT=0` or the settings row "Quit button in the main menu": off). The menus are
page data in `DATA_DSE/FILELIST.000` (page table at 0x1F418C: 16-byte rows with the page's hash and its offset from
0x1F4040). The main menu is one of the pages 0x04000A1D (the one seen in the test runs), 0x04000A1E or 0x04000A3A.

- **Buttons at the bottom**: one record of 37 words per page (word 3 = 0x160000A3). Word 5 holds which buttons are shown (0x3 one,
  0x3003 two), words 7-10 the button ids, words 18-21 the page items they are drawn with, word 24 a further item.
- **Labels**: the table at 0x82C maps a button id to its text hash (rows of 9 words); 0x46300009 is used by no page.
- **Click**: `sub_000E83F8(page object, click)`, button id at click + 0x1C, page hash at object + 0x124.

The change is data served through the file overlay plus a hook at that entry; the page needed a panel for the second
button, for which the off-screen item 0x15000581 (record word 24) is reused: hovering looks as before without it. With a
visible window the runtime asks "Quit to desktop?"; without one it ends at once. Headless: both buttons light up, the
click ends the process with code 0, BACK, Story Mode, Options and Select Profile's CONTINUE work, also with
`RFOM_PROMPTS=0`. In a window (dse_visible16) the question came up and yes ended the game. Not seen yet: the other two pages, the other five languages' labels.

## SPU scheduler: a crash after a taskset ended (2026-12-26)
A visible run stopped in Chapter 3 after 6.5 minutes and about 38,000 joins: `guest read of unmapped address 00000010` in
`taskset_dispatch`. `cellSpursJoinTaskset` freed the taskset's host object as soon as the last task had exited, while the SPU worker
that ran that task was still leaving the dispatcher. Workers are now counted per workload from the moment they select it, and the
join waits for the count to reach 0 (2 s limit, then the object is kept and a warning logged). `RFOM_SPURS_EXIT_DELAY_US=<n>` holds
a worker there for testing: with 1000 the old code stopped at join 20 during start, the new code ran 75 s and more than 6,000 joins at 60
flips/s. No long session in a window since.

## The rail cannon in Chapter 4 did not fire with the mouse (2026-12-26)
A player reported that the cannon at the start of Chapter 4 does not shoot. Reproduced headless (dse_cannon03): the left button
sent cross instead of R1, and Esc and the other keys had their menu meaning too. R1 from a pad script fires, so a controller was
not affected. Cause: `dse_level_state()` took the byte at 0x0064EA18 for "a level runs", but `sub_000D5C70` sets it only while no
scripted camera has the view; at the cannon it is 0. The check now reads the app state that function tests, 0x007698C0
(game-state block + 0x3C0), which is 8 in a level, together with the paused word.

Checked headless with keyboard and mouse input (dse_cannon04): the left button fires both barrels and destroys an asteroid, the
mouse moves the reticle, Esc pauses and resumes, Quit To Main Menu gives the menu keys back (Enter sends START and cross, the left button
cross). Not tried with a real controller.

`RFOM_DSE_START` also takes a chapter number now (`4` = Chapter 4; the first level started is replaced once per process). The
cannon comes about 60 s after the start.
In a window (dse_visible17): the mouse sent R1 throughout the cannon scene, and the level went on to the section after it
at 60 flips/s. The controller was not used in that run.

## The compiler on a PC without Visual Studio (2026-12-30)
Without a Visual Studio that has clang-cl and a Windows SDK, `--prepare` ends with code 11 unless both `--accept-msvc-license` and
`--accept-sdk-license` are given; the setup window and RecompLauncher's ticks add them. `launcher/toolchain.ps1` then fetches the
files of `launcher/toolchain.txt` (about 145 MB in parts of Microsoft's own packages, each file checked by SHA-256) into
`recompdata\compiler`, about 600 MB. Nothing is installed in Windows.

- `python -I tools/installer/toolchain_list.py` writes the list anew from the Visual Studio installed here. Needed when Microsoft
  removes a package, or when the game links another library (`LIBS` there).
- That build links the **C++ runtime statically** (`CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`): a clean Windows has no `msvcp140.dll`.
- Those packages have no `dxc`. `make_release.ps1` puts the four compiled ray tracing shaders into `src/runtime/shaders/prebuilt`,
  used when CMake finds no `dxc`.
- `DSE_TOOLCHAIN=download` acts as if there were no Visual Studio (testing).
- The setup window also opens when RecompLauncher starts a game that is not built; closing it gives exit code 20.

## Setup from the Dead Space 2 disc (2026-12-30)
`DeadSpaceExtraction.exe` takes the BLES01040 disc (folder or ISO, encrypted or not), the installed game, or an image of its
files (`launcher/dse_source.cpp`); `--setup` asks with a window (`dse_setup_window.cpp`), which also opens while the game is not
built. `INSTALL.PKG` and `EBOOT.BIN` are decrypted by RPCS3 (`--headless --installpkg` / `--decrypt`), chosen with `--rpcs3=`
or downloaded with `--get-rpcs3` (one fixed build, checked by its SHA-256).

- **RPCS3 runs as a private copy** (exe, DLLs, `qt6`) in the work folder: only one instance may use a folder, and the user's library
  stays untouched. `RPCS3_CONFIG_DIR` is cleared for it, or it would use the user's folder after all.
- **RPCS3's exit code is not used**: after a complete install it can crash on the way out (0xC0000409). The files are counted and the
  EBOOT.elf hash checked instead. The package's own SHA-1 is checked before unpacking.
- A usable `EBOOT.elf` (or a decrypted `EBOOT.BIN`) is taken as it is. One with other bytes is made again from `EBOOT.BIN`.

Test image: rebuilt from the disc's IRD, files and key; its encrypted region has the IRD's checksum (the system update file, in the
last region, was missing).

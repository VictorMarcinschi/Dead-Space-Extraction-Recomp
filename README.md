# Dead Space Extraction Recomp

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

A native Windows build of **Dead Space Extraction** (PlayStation 3, 2010; Visceral Games and Eurocom), made by
statically recompiling the game's own PowerPC and SPU code into C++ and compiling that into a Windows executable.
There is no emulator underneath: the game's code runs as x86-64 code, the PS3's system libraries are
reimplemented, and the RSX graphics chip's commands are translated to Direct3D 12.

You need your own copy of the game. This repository contains no game code, no game assets, no firmware, no keys
and nothing generated from them. You build the executable on your own PC from your own files; the result stays
on your machine.

**Target:** NPEB00347 (Europe, app version 01.00), the PS3 release that came with the Dead Space 2 Limited
Edition (disc BLES01040, "Bonus Content").

**Status: work in progress.** The game boots through its menus, creates and loads a save, and the first chapter
has been played by hand with keyboard and mouse at 60 frames per second; nothing beyond it has been tested. See
[Status and known issues](#status-and-known-issues).

## How to play

You need the game for PS3, from your own Dead Space 2 Limited Edition disc (Europe, BLES01040): see
[What you need](#what-you-need). The setup takes the disc as an **ISO image** (no disc key needed) or as a
**folder**, or the installed game's folder (NPEB00347).

1. With [RecompLauncher](https://recomplauncher.com): choose your copy and press Set Up, then Play. The release
   carries a `recomplauncher.json`, which the launcher reads.
2. Without it: unpack the zip from the Releases page anywhere and start `DeadSpaceExtraction.exe`. While the game is
   not built yet, a setup window asks for your copy, shows the progress and starts the game. The folder's path must
   not contain `& ^ % ! ( )`.

The game is compiled on your PC. Without a suitable Visual Studio, the setup offers to download Microsoft's compiler
(about 145 MB) into its own folder once you accept Microsoft's licenses; nothing is installed in Windows.

The game on the disc is encrypted, and **RPCS3** decrypts it: the setup asks for your `rpcs3.exe`, or downloads RPCS3
from its GitHub page if you want that. It works with a private copy of the program, so an RPCS3 that is running, its
games and its settings are left alone. A copy that is already decrypted (`EBOOT.elf` in `USRDIR`) is used as it is and
needs no RPCS3.

The same from a command line, without windows:

```bat
start /wait DeadSpaceExtraction.exe --prepare --game="D:\path\to\disc.iso" --rpcs3="D:\path\to\rpcs3.exe"
```

`--get-rpcs3` in place of `--rpcs3=...` downloads RPCS3. `--accept-msvc-license --accept-sdk-license` accepts Microsoft's
licenses for the [compiler](https://go.microsoft.com/fwlink/?LinkId=2327714) and the
[Windows SDK](https://aka.ms/WinSDKLicenseURL), and lets the setup download them if this PC has none.

The setup copies the game (3.5 GB) and builds `rfom.exe` from it once, on your PC; later releases build it again
from that copy. Everything the game and the setup write (saves, settings, logs, the build) is in one folder,
`recompdata` next to the program; `--data <folder>` or the `RECOMPLAUNCHER_DATA` variable moves it.
`DeadSpaceExtraction.exe` itself contains no game code. To uninstall, delete the folder.

## Screenshots

Captured from the recompiled game in headless test runs on Windows at 1280x720 (the game's own resolution);
converted to JPEG only.

![Title screen](docs/screenshots/title_screen.jpg)

The title screen, rendered through Direct3D 12 at 60 frames per second.

![Select Difficulty](docs/screenshots/select_difficulty.jpg)

The difficulty menu, with the game's on-screen pointer on CONTINUE.

![Chapter 1](docs/screenshots/chapter1_gameplay.jpg)

Chapter 1, "Worlds Apart": the dig site, with the aiming reticle.

## What works so far

- **The whole executable, as native code.** 24,580 PPU functions and 292 jump tables recompiled, with 0
  unresolved indirect branches and 0 unsupported instructions. The two SPU programs embedded in the executable
  (the surround mixer's SPURS task among them) are compiled ahead of time too; an SPU interpreter stays as a
  logged safety net.
- **The PS3 underneath.** Lv-2 kernel calls, SPURS (tasksets, event flags, queues), cellGcm and the RSX command
  stream, cellFs with the game's HDD-game layout (`/dev_hdd0/game/NPEB00347`), libmixer audio, cellPad,
  message dialogs and save data are reimplemented for Windows.
- **Rendering.** The game draws through Sony's PSGL; its RSX commands are translated to Direct3D 12. The menus
  and the first chapter render at a steady 60 flips per second, with 1,300 to 2,800 draws per frame in the
  level. The console runs levels at 30; `RFOM_DSE_FPS=30` keeps that.
- **Saves.** The game creates a profile, writes its save (`NPEB00347-AUTO<n>`) into `userdata\` and loads it
  again on the next start.
- **Movies play.** The game's movie player (cellSail) is reimplemented: the PAMF files' H.264 picture goes
  through the decoder that ships with Windows, their ATRAC3plus sound through FFmpeg's decoder. The logo movie
  has been watched and heard; the outro movie has not been reached yet. `RFOM_SAIL_PLAY=0` skips movies.
- **PlayStation Move and the PlayStation Eye** report "not connected"; the game is meant to be played with a
  controller (and later a mouse for aiming).
- **One small game patch,** documented and switchable: the boot-time `VALID.EDAT` self-check counts as passed,
  because the runtime has no keys to decrypt that file (`RFOM_DSE_EDAT_CHECK=0` turns the patch off). If you
  place a copy you decrypted yourself next to it as `VALID.EDAT.dec`, the game's own check passes and the patch
  changes nothing.

## What you need

- Your own **Dead Space 2 Limited Edition** disc for PS3 (Europe, **BLES01040**), as an ISO image or a folder, or the
  **Dead Space Extraction (NPEB00347)** it installs. On the disc the game is the package
  `PS3_GAME\PKGDIR\PKG00\INSTALL.PKG`; both ways give the same files.
- **RPCS3** (free) to decrypt it: the setup uses yours or downloads it. The game's NPDRM licence is a free one, so
  no RAP file is needed. Not needed for a copy that is already decrypted.
- A Windows 10/11 x64 PC with a CPU that supports AVX2 and a Direct3D 12 GPU.
- **A compiler:** the setup downloads Microsoft's if you have none. An installed Visual Studio (or its Build Tools) with
  the C++ workload and the component "C++ Clang tools for Windows" is used as it is. To work on the source: Visual Studio
  2026 (v18) with these, CMake 3.20+, Ninja and the Windows SDK (for `dxc`); the Java tools in `tools/` need a JDK 21.
- About 10 GB of free disk space (game files 3.5 GB, the same again for a moment when they come from an ISO, and the
  build).

## Building

Everything is plain scripts; `build_tools.cmd` and `build_game.cmd` set up the Visual Studio x64 environment
themselves.

```bat
:: 1. the host tools: recompilers, disc extractor, RSX replay and shader test
build_tools.cmd

:: 2. your disc image or folder -> a decrypted copy in <data>\game\PS3_GAME (the setup program, see "How to play");
::    or by hand: take the package out of the image, install it in RPCS3 (File, Install Packages), copy
::    dev_hdd0\game\NPEB00347 to gamedata\NPEB00347\PS3_GAME
build\rfom-discdec.exe --iso <your image> --extract <folder> --only PS3_GAME/PKGDIR/PKG00

:: 3. decrypt gamedata\NPEB00347\PS3_GAME\USRDIR\EBOOT.BIN with RPCS3 (Utilities, Decrypt PS3 Binaries) to EBOOT.elf
::    in the same folder

:: 4. translate the PPU and SPU code to C++
build\rfom-recomp.exe --elf gamedata\NPEB00347\PS3_GAME\USRDIR\EBOOT.elf --out generated --config tools\recomp\hooks_NPEB00347.txt
build\rfom-spurecomp.exe --elf gamedata\NPEB00347\PS3_GAME\USRDIR\EBOOT.elf --images tools\spurecomp\images_NPEB00347.txt --out generated_spu

:: 5. compile the game
build_game.cmd

:: 6. run
build\rfom.exe --elf gamedata\NPEB00347\PS3_GAME\USRDIR\EBOOT.elf --game gamedata\NPEB00347
```

The pipeline, from your files to the executable:

```
disc image ──rfom-discdec──▶ INSTALL.PKG ──RPCS3 install──▶ gamedata\NPEB00347\PS3_GAME
EBOOT.BIN  ──RPCS3 decrypt──▶ EBOOT.elf
        │
 rfom-recomp      PowerPC ──▶ C++ in generated\        (hooks_NPEB00347.txt: game patches)
 rfom-spurecomp   SPU     ──▶ C++ in generated_spu\    (images_NPEB00347.txt: the SPU programs)
 cmake + ninja    + runtime (Lv-2 kernel, cell* libraries, SPURS) + RSX ──▶ Direct3D 12
        │
        ▼
 build\rfom.exe   game data read from gamedata\NPEB00347 at run time
```

Useful switches for test runs: `--headless` (no window), `RFOM_MUTE=1` (no sound), `RFOM_SAIL_LOG=1` (log the
movie player's events), `RFOM_PAD_SCRIPT=30:start,40:cross` (press buttons at given seconds).
`tools\boot_headless.ps1 -Tag <name>` runs a bounded headless boot and keeps its log in `userdata\`.

## Status and known issues

It is an early port. The first chapter has been played by hand with keyboard and mouse; nothing beyond that has
been tested.

- **Controls are new and lightly tested** (one session each with keyboard and mouse and with an Xbox
  controller). A controller works as on the console (left stick moves the reticule,
  R1 fires). With keyboard and mouse the mouse moves the reticule and the left button fires; the full list is
  written to `userdata\keybindings.txt` on first start and can be edited there. In the pause menu the left button
  confirms and Esc resumes (or goes back a page). Hold X where the game asks you to shake the controller; on a
  controller without a motion sensor, hold a stick click.
- **Effects that read the depth buffer while writing it** (a few draws per second in levels) used to be
  skipped; they are now drawn from a copy of the depth buffer taken before the draw. Not yet checked on a frame
  that contains one (`RFOM_DEPTH_FEEDBACK_SKIP=1` skips them as before).
- **The outro movie is untested** (the logo movie plays; see above).
- **System dialogs are answered automatically by default**; their text goes to the log. `RFOM_MSGDIALOG_UI=1`
  shows them in a window over the picture instead (keyboard, mouse or controller); new and untried in play.
- **F1 shows the control map** of the device in use (keyboard and mouse, Xbox or PlayStation controller; the
  arrow keys or LB / RB show the others). A running level is paused meanwhile. F2 frees the mouse pointer.
- **Button prompts follow the device**: the icons in the game show the keys or buttons of what was used last, after
  the bindings in `keybindings.txt`. English texts that named a PS3 button in words use the icon too. The settings
  overlay, INPUT & SOUND, "Button prompts" fixes them to one device or brings the PS3 icons back
  (`RFOM_PROMPTS=kbm`, `xbox`, `ps` or `0`). Played with keyboard and mouse only so far.
- **A start window in the style of the game's menus**: `launcher.cmd`, or `DeadSpaceExtraction.exe --launcher`
  in a release. It starts the game, shows the control map and edits every setting, with an ADVANCED page that also
  takes any other `RFOM_` switch.
- **F10, or Back (Select) + Start on a controller (hold Back, then press Start), opens a settings overlay**. Its
  EXIT TO DESKTOP button closes the game, as does QUIT TO DESKTOP in the game's main menu (`RFOM_DSE_QUIT=0` hides
  it). The rows are frame rate in levels, movies, resolution scale, pacing
  and input; several of its picture options are carried over from the engine and not tested with this game yet.
- Only NPEB00347 version 01.00 is supported: the recompiled code and the game patch addresses are made for that
  executable.
- Windows only.
- The picture has been compared with footage of the console version in one scene only.

The engineering notes are in `docs/`: `DISCOVERY_NPEB00347.md` (what the game's files and executable contain)
and `BOOT_NPEB00347.md` (every boot step, the cause and the fix, in order).

## Repository layout

| Path | What |
|---|---|
| `runtime/` | the PS3 underneath: Lv-2 kernel, cell* libraries, SPURS, audio, input, RSX -> Direct3D 12 renderer |
| `launcher/` | the entry points: `rfom.exe` (`main.cpp`) and the program a release ships (`dse_main.cpp`) |
| `tools/installer/` | `make_release.ps1`, the release zip; `recomplauncher.json` at the top of the repository describes it to RecompLauncher |
| `tools/recomp/` | `rfom-recomp`, the PPU recompiler; `hooks_NPEB00347.txt`, the game patches |
| `tools/spurecomp/` | `rfom-spurecomp`, the SPU recompiler; `images_NPEB00347.txt`, the SPU program list |
| `tools/discdec/` | `rfom-discdec`, the disc image extractor |
| `tools/rsx/` | RSX capture replay and shader tests |
| `tools/ghidra/`, `tools/elf/` | analysis scripts for Ghidra and single-file Java ELF tools |
| `tools/autoplay/` | an automated test bot (optional) |
| `tests/` | recompiler, SPU, RSX and disc tests |
| `third_party/` | SDL3, liba52 and the ATRAC3plus decoder (see `THIRD_PARTY_NOTICES.md`) |
| `docs/` | discovery and boot notes, design notes, screenshots |
| `gamedata/` | your files (git-ignored, never committed) |

## Legal

- This project is not affiliated with, endorsed or sponsored by Electronic Arts, Visceral Games, Eurocom or Sony
  Interactive Entertainment.
- **Dead Space** and **Dead Space Extraction** are trademarks of Electronic Arts Inc. The game was developed by
  Visceral Games and Eurocom Entertainment Software and published by Electronic Arts. **PlayStation**, **PS3**,
  **PlayStation Move**, **PlayStation Eye**, **DualShock** and **SIXAXIS** are trademarks of Sony Interactive
  Entertainment Inc. **Cell Broadband Engine** is a trademark of Sony Interactive Entertainment Inc. **Windows**,
  **DirectX** and **Direct3D** are trademarks of Microsoft Corporation. **Wii** is a trademark of Nintendo. Other
  trademarks belong to their owners and are used here only to describe compatibility.
- The screenshots show the game's own artwork and text, © 2010 Electronic Arts Inc.; they are included only to
  document the project's progress.
- No game code, assets, firmware or keys are included, nor anything derived from them. The build translates the
  code of a copy you own, on your PC, for your own use. You must own the game and dump it yourself. Do not share
  the built executable, `generated*/` or anything in `gamedata/`.
- The project's own source code is under the [MIT license](LICENSE). Third-party code keeps its own licenses;
  see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) (note that liba52 is GPL-2.0-or-later, which covers any
  executable built with it; the ATRAC3plus decoder is LGPL-2.1-or-later).

# Discovery: Dead Space Extraction (NPEB00347)

Facts read from a dump of the game. Counts here become regression checks. Executable sections were filled in once
EBOOT.BIN had been decrypted.

## Image and title (2026-11-11)
- `DSEXTRACTION.ISO`: 3,697,082,368 bytes = 1,805,216 sectors. Sector 0's region table
  has one plain region over the whole volume (0 .. 0x1B8B9F): the image is **already decrypted**. Sector 1 disc
  ID `TEST-00000` (a homebrew ISO builder's). ISO 9660 volume `PS3VOLUME`.
- The image root is a PS3_GAME folder's contents (PARAM.SFO, USRDIR/, TROPDIR/ at the root; no PS3_DISC.SFB).
  Extracted to `gamedata/NPEB00347/PS3_GAME/` (46 files, 3.5 GB; list with sizes in
  `gamedata/NPEB00347/extract.log`).
- PARAM.SFO: TITLE_ID **NPEB00347**, CATEGORY `HG` (hard-disk game), APP_VER / VERSION 01.00,
  PS3_SYSTEM_VER 03.4100, TITLE "Dead Space Extraction (Disc)" (EN / FR / ES variants).
- DISC.SFO: TITLE_ID **BLES01040**, "Dead Space 2 / Bonus Content", PS3_SYSTEM_VER 03.5000: this is the bonus
  game from the Dead Space 2 Limited Edition disc, installed by that disc as an HDD game.
- **The retail disc (BLES01040, checked 2026-12-30)** holds the game as `PS3_GAME/PKGDIR/PKG00/INSTALL.PKG` (3,696,852,448
  bytes, content ID `EP0006-NPEB00347_00-DSEXTRACTIONEDAT`; the last 32 bytes start with the SHA-1 of the rest). Installed
  with RPCS3 it gives 45 files, 3,696,848,588 bytes, **identical** to the files above (only DISC.SFO is not among them);
  EBOOT.BIN decrypts to the same EBOOT.elf. So one build serves both copies.
- The disc's region table: plain 0..6655 and 5,298,816..7,243,967, encrypted between. The package lies at sectors
  5,307,739..7,112,842, in the second **plain** region: an undecrypted ISO needs no disc key for this game.
- Trophies: `TROPDIR/NPWR01462_00/TROPHY.TRP` (out of scope: installed, empty, working set).

## Executable
- `USRDIR/EBOOT.BIN`, 7,646,544 bytes: SCE header, SELF version 2, key revision 4, category 1 (SELF).
  NPD block at file offset 0x440: version 1, **license type 3 (free)**, content ID
  `EP0006-NPEB00347_00-DSEXTRACTIONEDAT`. RPCS3 decrypts it without a RAP.
- `USRDIR/VALID.EDAT` (352 bytes): an NPDRM EDAT with the same content ID (NPD version 3, license 3). The game
  probably opens it at boot as a license check (`sceNpDrm*` / `cellFsOpen` of an EDAT): the runtime must let that
  succeed. Not decrypted by us.
- No `game.self` or other SELF / SPRX on the image.

## Data (`USRDIR/DATA_DSE/`)
| Files | Size | What it looks like |
|---|---|---|
| `FILELIST.000` + `FILELIST.BIN` | 1,881,620,480 + 33,792 | pack data + index (big-endian). `.000` starts with a `GEOM` chunk; the `.BIN` header starts `00000007 00008400 000001E2 00010000 ...` (version 7?, 0x1E2 = 482 entries?) |
| `FILE_COM.000` + `.BIN` | 1,482,467,328 + 150,016 | same format; "common" pack (index header `... 00000630` = 1,584 entries?) |
| `FILE_USA.000` + `.BIN` | 248,348,672 + 174,880 | same format; language pack (English; `0x896` = 2,198 entries?) |
| `C00 .. C34*.MNC` (10), `M00 .. M34*.MNC` (13), `OTHER.MNC`, `COMMON.MNI`, `COMMON.MNM` | 4-125 KB | small big-endian tables with float data; names follow the chapters (C = ?, M = ?; 00, 11, 12, 21, 22a, 22c, 23, 32, 33, 34): candidates for the level / chapter list |
| `OUTRO.PAM`, `VG.PAM` | 52,080,640, 14,458,880 | **PAMF** movies (`PAMF0041`): Sony's container, H.264 video; audio probably ATRAC3plus. Played through cellPamf + cellDmux + cellVdec + cellAdec |
| `EV_PS3.TXT` | 6 | a short version / build marker |
| `SYSIMAGE/ICON0.PNG`, `LOADING.PNG`, `SAVING.PNG` | | save-data / system images (cellSaveData icons) |

The `FILELIST.000` / `.BIN` pair is the archive layout Eurocom used in its games (to confirm from the executable's
strings and the loader). Middleware strings (Havok, FMOD, Bink, Edge, ...) to be read from the executable.

## What the runtime already has for this title
- PlayStation Move / Eye: `cell_gem_camera.cpp` reports neither device connected. The PS3
  version of Extraction can be played with a controller; check that the game accepts "no Move" without a
  prompt loop.
- Movies: `cell_codec.cpp` has cellVdec (H.264 through Media Foundation) and cellAdec for AC3 only.
  **To check:** cellPamf and cellDmux (PAMF demuxing) and ATRAC3plus audio may be missing.

## Executable, decrypted (2026-11-11; `tools/elf/ElfSurvey.java`, reports in `gamedata\discovery\elfsurvey\`)
`EBOOT.BIN` decrypted with RPCS3: `EBOOT.elf`, 7,643,808 bytes, SHA-1
`bff381d753083b5093bbef43e4a533c4aa21d58b`. One program (no exitspawn target in the strings).

| | |
|---|---|
| Entry | OPD 0x005F6700 -> 0x00010230, TOC 0x0063BA00 |
| SDK | **3.40** (proc_param sdk_version 0x00340001, version 0x330000); primary thread prio 1001, stack 64 KB, malloc page 1 MB; libspurs / libdma / libc / libstdc++ `s340001` |
| Segments | text + rodata 0x00010000..0x005C76E8 (R-X), data 0x005D0000 (file 0x1877E4, memory 0x3638B0), TLS 0x00641C68 (memory 0x128, no file bytes) |
| TOCs | **one** (31,330 descriptors, 24,350 different functions share 0x0063BA00) |
| PPU recompile | **24,580 functions, 1,458,215 instructions, 292 jump tables (232 bounded), 0 unresolved bctr, 0 unsupported** (after the two rfom-recomp fixes of 2026-11-11 below) |
| Imports | 229 in 18 modules; 226 named; 110 registered by the runtime, 119 not (ElfSurvey over-reports names registered in loops) |
| Embedded SPU ELFs | **2**: 0x005BDA80 (0x8D4 bytes with headers / 0xC34 scanned, entry 0xE0) and 0x005BE700 (0x8804 / 0x8F30, entry 0x3050, `ReleaseSpursMixer/SPURS_Mixer.elf`: the surround mixer's SPURS task). No `C0DEC0DE` job images |
| RSX programs | 3 Cg binaries in the executable (1 vertex 0x3E40 bytes at file 0x0063A410, 2 fragment at 0x0063E420 / 0x0063E610); **none found in the three packs** by header scan (`gamedata\discovery\staticscan.txt`): the packs' shaders are compressed or stored without the Cg header (open) |
| Ghidra | project `gamedata\ghidra\dse` (import with `RfomImportFunctions.java ... 63BA00 noanalyze`: 24,580 functions; analysis run succeeded) |

**Engine: Eurocom's EngineX** (`enginex_*` save-data names, `ENGINEX`, `EX...` classes such as `EXFileList`,
`EXPtrArray`, build path `x:\dspace\Binary\_bin_PS3\BuildData\Filelist.bin`). Game classes: `XTrigger_*`,
`AI_HighLevel_Controller_*`, `Boss_StateData`. Paths the game builds: `/dev_hdd0/game/%s/USRDIR`, `/app_home/%s`,
`%s/DATA_DSE/%s`, `%s.MNC`, `COMMON.MNI` / `COMMON.MNM`, `%s/DATA_DSE/EV_PS3.TXT`, `%s/DATA_DSE/SYSIMAGE`,
`%s/VALID.EDAT` (with "EDATA File open / FStat / Read error" messages: it reads the EDAT at boot),
`x-cell-fs:///%s/DATA_DSE/%s.PAM` (the movies, a cellSail URI).

**Middleware, all Sony's:** **PSGL** (statically linked; `_jsAsyncCopyInit ... psglInit`, wants a raw SPU for its
async copy), **libmixer / surround mixer** (`_cellsurMixerMain`, `_sys_MixerChStripMain`, the `SPURS_Mixer` task),
**cellSail** (movie player), **cellResc** (resolution conversion / scaler), **libgem + cellCamera** (Move).
No Havok, FMOD, Bink or Scaleform strings.

### rfom-recomp fixes this title needed (2026-11-11, commit f70c869)
- **Data tables taken for TOCs.** The first run reported nine extra "TOCs" (0x005D3000 and eight values in .bss,
  0x00800000..0x00832A0C) from tables of word pairs that look like descriptors, and seeded 107 false function
  starts (0x00011C6C, 0x00019C6C, ... every 0x8000) inside real code. A secondary TOC must now lie in the
  file-backed part of a data segment and be shared by >= 16 different functions.
- **Switch bound on a zero-extended copy of the index** (bctr 0x003FC77C): `clrlwi r0,r9,24 ; cmplwi r0,15 ; bgt ;
  rlwinm r9,r9,2,22,29 ; lwzx r0,r9,r29` with the table after the bctr and its base in a loop-invariant register.
- Checked against other PS3 executables: their function and jump-table counts are unchanged or gain proven
  bounds, and false function starts go away.

### Imports the runtime lacks (119; the boot loop takes them in log order)
- **cellSail, 41 of 41**: player (Initialize, Boot, Create / Add / DestroyDescriptor, OpenStream, Start, Stop,
  SetPaused, SetSoundAdapter, SetGraphicsAdapter, ReplaceEventHandler, GetDescriptorCount), descriptors
  (CreateDatabase, Open, SetEs, SetAutoSelection, GetStreamType), sound and graphics adapters (GetFrame, GetFormat,
  UpdateAvSync, PtsToTimePosition, SetPreferredFormat), futures, the memory allocator; 3 NIDs unnamed
  (0x5783A454, 0xC2D90EC9, 0xDDEBD2A5). Used for two movies only (`VG.PAM`, `OUTRO.PAM`). First step: a player
  that reports the stream finished at once; a real one needs PAMF demux + the existing H.264 path + ATRAC3plus.
- **cellResc, 17 of 17**: Init / Exit, SetDisplayMode, SetSrc, SetDsts, SetBufferAddress, GetBufferSize,
  SetConvertAndFlip, SetWaitFlip, flip status / handlers, GcmSurface2RescSrc, VideoOutResolutionId2RescBufferMode,
  AdjustAspectRatio, CreateInterlaceTable. The game flips through libresc, so this is on the way to the first
  picture: HLE it as "present the source surface" (the scaler itself is the PC's job).
- **cellGcmSys, 16 of 39**: cursor calls (6), flip status (Get / Reset), `cellGcmGetLastFlipTime`,
  `cellGcmIoOffsetToAddress`, default FIFO / segment sizes, `cellGcmGetReport`, `cellGcmGetReportDataLocation`,
  `_cellGcmSetFlipCommandWithWaitLabel`.
- **cellSysutil, 12 of 26**: message dialogs (Open2, OpenErrorCode, Close, Abort, progress bar), save data
  (ListLoad2 / ListSave2 / FixedLoad2 / FixedSave2 / Delete2), `cellAudioOutGetNumberOfDevice`. To check against
  the runtime: several of these exist under loop registration.
- **libgem 14 of 19, cellCamera 6 of 11**: the remaining Move / Eye calls; "not connected" answers.
- **cellPamf 2** (ReaderSetStreamWithTypeAndIndex, ReaderGetNumberOfSpecificStreams), **cellL10n 3**
  (UCS2stoUTF8s, l10n_convert_str, l10n_get_converter), **cellSpurs 2** (Shutdown / JoinJobChain: shutdown only),
  **sceNpTrophy 3** (DestroyContext, DestroyHandle, AbortHandle), `sceNpDrmIsAvailable`, `cellPadPeriphGetInfo`,
  `sys_prx_register_library`.

# Performance: Dead Space Extraction (NPEB00347)

What the frame-rate drops and the audio crackle were, how they were measured, what was changed, and what is
left. Measured 2026-11-12 on the development PC (8 logical processors), headless at BelowNormal priority, with
the scripted run from `BOOT_NPEB00347.md` (title screen, menus, profile, Chapter 1: about two minutes of video
log, then gameplay). Logs: `userdata_perf\dse_perfNN.err.log`, per-flip data `dse_perfNN.pacing.csv`
(`RFOM_PACING_LOG`), profiles with `RFOM_PROFILE=key:<s>` and a trigger file.

## Summary

| Symptom | Cause | Fix | Before -> after |
|---|---|---|---|
| A 33 ms frame every 14 to 30 frames in a level (2 to 4 stutters a second) | The engine's adaptive frame-rate governor stayed at 56-58 fps in levels, where the game wants 30 | The governor is clamped to its ceiling at each flip; the ceiling is 60 in levels (30 with `RFOM_DSE_FPS=30`) | 33-70 long frames per 1,000 -> 0 |
| A burst of 50 ms frames every 16.7 s at 30 fps | The game's 30.000 fps deadline drifts against two 59.94 Hz vblanks | The runtime's vblank timer follows the game's frame period | 98 off-beat frames of 6,656 in the level -> 2 of 6,626 |
| Crackle (gaps of silence inside sound) when the PC is busy | The game's sound threads ran at ordinary host priority and came late | Guest threads of priority 200 or better, and the SPU workers they use, run at a raised host priority | 330-430 empty blocks per 10 s under load -> 0 |
| 280 log lines a second | Three lines per taskset the sound thread creates every 10 ms | Rate-limited | - |

Not a cause in these runs: shader and pipeline-state compiles (one background compile in the ten-minute
visible run, 0 created in the scripted runs with the pipeline library present), the GPU (0.5 ms a frame), the
audio device queue (it stayed at 20 to 30 ms in the visible run).

## Where the drops were

From the first visible run's log (ten minutes, menus then Chapter 1) and the scripted runs:

| Section | Flips/s | Long frames | Why |
|---|---|---|---|
| Menus | 59.9 | a 33 ms frame about every 17 s | 60.000 fps deadline against a 59.94 Hz vblank |
| Level, governor at 56-58 (visible run until the dig site; runs 02-04) | 56-58 | one 33 ms frame every 14 (56 fps) to 30 (58 fps) frames | the governor's period (17.2-17.9 ms) is not a vblank multiple |
| Level, governor at 30 (visible run from the dig site on; run 01) | 30.0 | 2 to 5 frames of 50 ms close together, every ~490 frames | deadline drifts 33 us a frame across the vblank |
| Level start | - | one frame of 130 to 440 ms | the level load; longer when the PC is busy |

## The frame-rate governor

The main thread spends about three quarters of each frame spinning on `sys_time_get_system_time` (profile: 74 %
of the main thread under `sub_00489F34` -> `sub_004B2E0C`). That loop is EngineX's adaptive tick:

- `sub_00489F34(app)`: waits until the deadline at `app + 0xB8`, runs update and render, then adds
  `1,000,000 / fps` to the deadline. `fps` is at `app + 0xC0`; the time step follows it (`sub_0039601C`).
- After each frame: finished more than one period late -> `fps - 1`, not below the floor (`0x0064E868`, 30);
  in time -> `fps + 3`, up to the ceiling (`0x0064E86C`). More than three periods late -> `fps` = floor.
- The state handler `sub_000D5C70` sets the ceiling to 60 in the front end and to **30 in a level** (50 for
  50 Hz video). Nothing lowers `fps` to a new ceiling: the game relies on a level's frames being late at 60.

On this PC a level frame takes 10 to 19 ms, so the frames are not late and `fps` stays wherever the last late
frame left it: 56-58 after the menus (each missed vblank costs one step), 30 after a load hitch of more than
three periods, anything in between on a busy PC (one earlier run drifted from 58 to 42 over the video log).
That explains why the same level ran at "56" in one run and "30" in the next.

**Fix (`cell_gcm_sys.cpp`, `dse_frame_rate`, checked by the code words of `sub_00489F34`; the ceiling write
also in `sys_prx_for_user.cpp`, `sys_time_get_system_time`):** at each flip, an
`fps` above the ceiling is set to the ceiling, and the ceiling itself stays at 60 in a level.
- Default: **60 in levels**. The time step follows the governor, so game speed is unchanged. The governor
  still works as the game wrote it: a late frame lowers `fps` by one, good frames bring it back to 60.
- `RFOM_DSE_FPS=30`: the game's own ceiling is kept, a level runs at the console's 30 from its first frame.
- `RFOM_DSE_FPS=0`: the governor is left alone (the old behaviour).

## The vblank lock

The flip waits in the command stream for a label the game's vblank handler writes. The game's deadline period
is 33,333 us; two vblanks of the runtime's 59.94 Hz timer are 33,367 us. The frame's start therefore moves
33 us earlier per frame relative to the vblank, and every 16.7 s the end of the frame crosses a vblank: for a
few frames it lands on either side, each miss a 50 ms frame (`idle_ms` in the pacing CSV shows the sawtooth).

**Fix (`vblank_lock`):** the wait of each flip for its label is the frame's margin. The vblank timer's period
is adjusted by at most 60 us (0.36 %) so that the margin settles near 6 ms; the vblank then runs at exactly the
game's rate (60.000 Hz). Only frames at a regular distance that actually waited steer it. On by default for
this title, `RFOM_VBLANK_LOCK=0` off (`=1` turns it on for any title). The log prints
`vblank lock: flip slack ...` for the first windows; the pacing CSV's `limiter_slack_ms` column holds the margin.

| Run (quiet PC, same script; frames from flip 6000 on) | Level frames | 16.7 ms | 20 to 40 ms | 50 ms |
|---|---|---|---|---|
| 01 before (governor happened to be at 30) | 6,656 | 56 | 6,558 | 42 |
| 02 before (governor at 58) | 13,261 | 12,818 | 443 | 0 |
| 04 before (governor at 56) | 11,131 | 10,348 | 783 | 0 |
| 05 after, 30 in levels (now `RFOM_DSE_FPS=30`) | 6,626 | 1 | 6,624 | 1 |
| 06 after, 60 in levels (now the default) | 13,741 | 13,738 | 3 | 0 |
| 14 60 as the default, first version, **PC not quiet** | 8,731 | 3,875 | 4,816 | 40 of 40 ms and more |
| 17 60 as the default, fixed (below), quiet PC | 13,766 | 13,765 | 1 | 0 |
| 19 the same, four competing threads | 13,651 | 13,582 | 41 | 28 of 40 ms and more |
| 20 the same, eight competing threads | 12,571 | 12,449 | 104 | 18 of 40 ms and more |
| 18 the same, eight competing threads (an earlier run) | 6,746 | 3,442 | 2,506 | 798 of 40 ms and more |

**The ceiling has to be written on the game's thread.** Run 14 (something else was using the PC: 34 hitch
lines against 3 in runs 06 and 12) held 60 for the first 2,440 level frames; then two frames of 80 and 87 ms
sent the governor to its floor, and it stayed at 30 to 38 fps for the remaining 110 s, uneven on a 60 Hz
vblank. The reason: the state handler writes its 30 again in every level frame, the first version wrote the
60 at the flip, on the renderer's thread, and whenever that thread was behind, the governor read 30 and could
not raise `fps`. The 60 is now also written inside `sys_time_get_system_time`, which the governor calls right
before it reads the ceiling. With that the governor recovers from a hitch within about 15 frames (runs 19 and
20 log it with `RFOM_DSE_FPS_LOG=1`: after a long frame `fps` falls as low as 15 and is back at 60 inside the
same 600-flip window).

Runs 18 and 20 are the same build (20 only adds the log) under the same eight competing threads and differ
widely: with every core contended the result depends on what the scheduler does. Each of runs 19 and 20 had
one empty audio block, at 328.9 s, two seconds before the run was stopped.

**Fallback to a steady 30 (`RFOM_DSE_FPS_FALLBACK=0` off):** when the governor is below 60 at 40 of 120 level
flips, the game's own ceiling of 30 is left in place for 20 s (doubled up to 160 s when 60 fails again within
a minute of the retry), then 60 is tried again. **It has not triggered in any run since the fix above**, not
even in run 18, so it is untested in its final form; an earlier form engaged in runs 15 and 16 and held 30.

In run 01 the off-beat frames (56 short, 42 long) are the bursts at the vblank crossing; in runs 02 and 04 the
long frames are the regular beat of the governor's period.

In the menus the lock removes the 17 s beat as well (4,000 frames of 16.7 ms without exception in run 05).

## The audio crackle

Sound path: EngineX's sound thread (guest priority 100) wakes every 10 ms, creates a SPURS taskset, runs one
SPU task (`SPURS_Mixer`) that produces 512 samples and joins it; Sony's libmixer (`_cellsurMixerMain` and two
more threads, priorities 99 to 103) wakes on every 256-sample block of cellAudio and mixes what is there into
the block the output takes next. The sound thread can produce about 7 % faster than the output consumes. On the
console these threads preempt the game (priority 1001).

Here guest priorities were not mapped to the host. A wake-up that comes late on busy cores leaves the mixer
without data for a moment, and it writes a block of silence in the middle of the sound: 5.3 ms gaps, heard as
crackle. The log counts them as "dropouts" (an empty block right after one with sound).

- Quiet PC: 2 in 330 s (both at a menu transition, probably real silence).
- The visible run (other programs were running tests at the same time): 5, 3, 1, 14, 1 and 14 in six of its
  forty 10 s windows.
- An earlier headless run on a busy PC: 1 to 7 in most windows, 32 in the window with the level load.
- Eight competing CPU-bound threads at the game's priority: **330 to 430 per 10 s** (about a fifth of all blocks).

So the noise follows CPU contention. Long frames and the noise share that cause (a load or a busy PC); the long
frame itself does not empty anything: the device queue never ran low.

**Fix (`lv2_thread.cpp`, `cell_spurs*.cpp`):** a guest thread created with priority 200 or better runs at the
audio clock's host priority (this title: the three libmixer threads, the sound thread and one idle thread; the
game's own threads start at 800), and the workers of a SPURS instance that such a thread starts tasksets on run
one step above normal. `RFOM_AUDIO_THREAD_PRIORITY=0` off. In the profile these threads use 0.3 to 12 % of a core.

| Run (eight competing threads, same script, 240 s) | Empty blocks per 10 s window |
|---|---|
| 09 before | 116, then 331 to 433 in every window |
| 11 after | 0 in all 24 windows |

A first attempt made the output clock wait for the empty block (up to 10 ms, covered by the device queue). It
was removed: in about 6,000 cases the block never came during the wait (it is not late, the mixer had no data),
and the clock only lost time. `RFOM_AUDIO_LOG=1` logs each dropout with its time.

## What is left

- **To confirm by ear and eye (visible run):** that the crackle is gone while other programs load the PC; how a
  level at 60 feels (pointer, cutscene timing, sound sync) and that `RFOM_DSE_FPS=30` is a steady 30. The
  runs here were headless: frame pacing in a window also depends on the display's refresh rate, which the vblank
  lock does not know about.
- The level load is still one long frame (130 ms quiet, up to 440 ms on a busy PC): file reads and uploads on
  the game's side, not looked at.
- Under heavy CPU contention the frame rate itself still suffers (the main and RSX threads each need a core:
  both spin while waiting). Only the sound is protected.
- First run without a pipeline library: shader and pipeline compiles happen in the background and skip draws
  instead of stalling (117 ms for one vertex program in the visible run); a precompiled set for this title does
  not exist yet.
- "Sampling the bound depth surface while writing it" still skips 35 to 110 draws per 150 frames in the level:
  a picture gap, not a performance one.
- 60 fps in levels is the default but has not been played yet; it held 60.0 in the first chapter's opening on a
  quiet PC (frames need 10 to 11 ms there), heavier scenes are untested. Where a scene cannot hold 60 the
  fallback should put it at a steady 30, but that path has not been seen working since the last change;
  `RFOM_DSE_FPS=30` sets 30 by hand.

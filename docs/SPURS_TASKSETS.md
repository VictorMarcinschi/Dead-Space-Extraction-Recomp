# SPURS tasksets, event flags and LF queues (HLE design, 2026-10-26)

`runtime/src/cell_spurs_taskset.cpp` (shared state with the kernel HLE in
`cell_spurs_internal.hpp`). Some engines run FIOS's Edge zlib decompression as a
SPURS task, so such a game cannot load a single `.psarc` without them.

## What a taskset is

A SPURS *workload* whose policy module (PM) schedules up to 128 SPU **tasks** — small SPU ELFs
(code at LS 0x3000+) with their own `cellSpursMain(argTask, argTaskset)`. The taskset PM is part
of libspurs (not in the game), so the HLE *is* the PM: `taskset_dispatch` runs on a SPURS worker
when the kernel picks a taskset workload (`Worker::dispatch` branches on `Spurs::taskset_of_wid`).

Structures are the SDK's, in guest memory, because the SPU-side libspurs code linked into the
task ELFs reads and atomically updates them (layouts as documented by RPCS3's `cellSpurs.h` /
`cellSync.h`; offsets in the source):

- `CellSpursTaskset` (0x1900): six 128-bit task bitsets (running / ready / pending_ready /
  enabled / signalled / waiting; task n = bit 127-n of the big-endian value), spurs, args,
  `last_scheduled_task`, `wid`, 128 × TaskInfo (args u128, elf, context | alloc_ls_blocks,
  ls_pattern).
- `CellSpursEventFlag` (128): events / spuTaskPendingRecv / ppuWaitMask / ppuWaitSlotAndMode /
  ppuPendingRecv, spuTaskUsedWaitSlots, spuTaskWaitMode, spuPort, isIwl, direction, clearMode,
  spuTaskWaitMask[16], pendingRecvTaskEvents[16], waitingTaskId[16], waitingTaskWklId[16], addr.
- `CellSpursLFQueue` = libsync `CellSyncLFQueue` (128): pop1/push1 quadruplets of u16
  (base / completion bits / event flag / next pointer), size, depth, buffer, direction, push2/pop2
  packs with the `m_hs1/2[15]` signal-target rings, `m_eaSignal` (taskset, or spurs | 1).

## Task execution

- **Selection**: runnable = `(pending | ready | signalled) & enabled & ~running`; round robin from
  `last_scheduled_task`. Between tasks the kernel is asked (`Worker::select(wid)`) whether another
  workload wants the SPU. The workload's **ready count** (what the kernel schedules on) is published
  as the number of runnable tasks after every state change (`publish_ready`, plus the signal bit).
- **Start**: LS 0x3000..0x40000 zeroed, task ELF PT_LOAD segments copied, gpr3 = task argument
  (u128), gpr4 = {taskset args (high), spurs address (low)}, pc = entry.
- **Taskset context** (LS 0x2700..0x2FFF, `SpursTasksetContext`): taskset header copy at 0x2700,
  TaskInfo copy at 0x2780, taskset EA 0x27B8, kernelMgmtAddr 0x27C0 = 0x100, **syscallAddr
  0x27C4 = `kTaskSyscallTrap` (LS 0x2B0, `stop 0x3FF3`)**, spuNum, dmaTagId, taskId, moduleId
  "SPURSTASK MODULE" 0x2840, tasksetMgmtAddr 0x2FB8 = 0x2700, guidAddr 0x2FBC, taskExitCode 0x2FD0.
  The Edge task reads `[0x2FB8] + 0xC4` and `bisl`s to it: this is the whole syscall ABI
  (gpr3 = number, gpr4 = argument, result in gpr3, return through gpr0).
- **Syscalls**: 0 EXIT (task destroyed, all bits cleared), 1 YIELD (keeps running when no other
  task is runnable and the kernel wants nothing else — with a 10 µs host sleep, the Edge task polls
  its queue this way; otherwise the context is saved, ready + waiting set), 2 WAIT_SIGNAL (returns
  at once if signalled, else context saved + waiting), 3 POLL (FOUND_TASK 1 | FOUND_WORKLOAD 2),
  4 RECV_WKL_FLAG (not modelled: the task sleeps, warning).
- **Contexts** are saved host-side (`TaskContext`: all 128 registers, pc, event / tag masks, LS
  0x3000..0x40000) — a superset of the real PM's save (lr, sp, r80–127, pattern blocks) so no
  ls_pattern bookkeeping is needed. `stop 0x102` from a task (SPU-thread style exit) is accepted as
  an exit with a warning.
- **Signals** (`_cellSpursSendSignal`, event flags, LF queues): `signalled` bit; a waiting task
  becomes runnable, a running one skips its next WAIT_SIGNAL. A task resumed from WAIT_SIGNAL
  consumes the signal; a yielded task keeps it (`Taskset::yielded`).

## Event flags

PPU side per the SDK semantics (wait slots, OR / AND modes, auto clear). SPU → PPU wake-ups: the
SPU-side `cellSpursEventFlagSet` updates the structure itself and writes `port << 24` to the
interrupt mailbox; `cellSpursEventFlagAttachLv2EventQueue` here allocates a SPURS port
(`Spurs::flag_ports`) and **no lv2 queue**: `Worker::on_out_intr_mbox` → `taskset_port_event`
→ a host condition variable that `cellSpursEventFlagWait` polls (1 ms) together with
`ppuPendingRecv`. PPU → SPU: `cellSpursEventFlagSet` evaluates the SPU wait slots and signals the
tasks (taskset from `waitingTaskWklId` through `Spurs::taskset_of_wid` when `isIwl`).

## LF queues

PPU push / pop follow the libsync algorithm (GetPushPointer / CompletePushPointer with the
`push2` pack and `m_hs1` ring; same for pop) under `spu::LineLock`, so they interoperate with the
SPU-side pop / push in the task ELFs. A blocked SPU popper registers `wid << 8 | taskId` in the
ring for a spurs-owned queue (`m_eaSignal & 1`), just `taskId` for a taskset-owned one;
`lfq_send_signal` resolves it (verified on a real game: entry 0x0200 = workload 2, task 0).

**HLE choice**: `direction` 3 (ANY2ANY) queues are initialised as **PPU2SPU** (direction 2). The
ANY2ANY variant of the algorithm is undocumented (RPCS3 never implemented it) and the queues seen so far are
pushed by the PPU and popped by SPU tasks only; the SPU-side code branches on the direction byte
in the structure, so both sides agree. SPU pushes or PPU pops on such a queue fail with PERM (logged).
`m_bs` stays -1 (no event queue): the PPU side spins instead of blocking on queue events.

## Kernel-side findings (cell_spurs.cpp)

- The real kernel copies the first 128 bytes of `CellSpurs` into its context (LS 0x100) at every
  workload selection; the WWS job manager reads the ready counts from that copy ("restore to old
  value"). `Worker::sync_kernel_ctx` does this at dispatch and at every select trap, and fills
  wklLocContention, wklRunnable1 (0x1EC), spuIdling, wklUniqueId (0x220).
- The select trap returns `(selected id << 32) | poll status` in the preferred doubleword; the PM
  gets the poll status of its dispatch in gpr5 (READYCOUNT 1, SIGNAL 2).
- `cellSpursGetWorkloadInfo` (0x30 bytes: data, priority, policyModule, size, nameClass,
  nameInstance, contention, min/max contention, readyCount, idleSpuRequest, hasSignal, hooks).
  The WWS job manager's `JobArrayContainer::IsJobArrayFinished` asserts on it: a job array is finished once
  readyCount and contention are 0 — a wrong layout here was the "job array not finished" assert.
- `LineLock` is a striped spinlock: never hold two (a stripe collision self-deadlocks and starves
  every worker that needs the stripe — the first taskset build hung both SPURS instances).

## Diagnostics

- `RFOM_SPURS_WATCH_DATA=1`: logs a policy module's DMA into its workload data for the first
  dispatches, and every dispatch's exit (instructions, time, ready / idle counts).
- `RFOM_LINE_WATCH=ea:size,...` (4 ranges, 32-byte snapshots) shows every SPU atomic / DMA and the
  bytes that changed — how the WWS job manager's claim / completion counters were read.
- Thread dumps (`--dump-after`, and now the fatal path) print per-taskset bitsets and counters.
- Boot runs: `tools\boot_headless.ps1 -Seconds N -Tag name [-ExtraArgs @(...)]`.

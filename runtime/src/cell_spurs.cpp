// cellSpurs: the SPU runtime system. The PPU-side library functions operate on
// the guest CellSpurs structure; each SPU is a host worker thread running the
// SPURS kernel loop in host code and the workloads' policy modules (SPU code)
// on the SPU interpreter.
//
// Only the raw workload API is implemented (what this game uses): the game
// supplies its own policy module, so no Sony SPU code is needed. CellSpurs
// field offsets follow the public description of the structure; the DMA watch
// logs which fields the policy module touches so they can be verified.
#include "modules.hpp"
#include "cell_spurs_internal.hpp"
#include <rfom/lv2.hpp>
#include <rfom/spu.hpp>
#include <rfom/spu_isa.hpp>
#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace rfom::hle {

// Shared state and types: cell_spurs_internal.hpp (also used by cell_spurs_taskset.cpp).
namespace spurs {

using namespace lv2;

std::mutex g_mutex;
std::map<u32, std::unique_ptr<Spurs>> g_spurs;
// SPU thread / thread group ids, unique across SPURS instances (R3 runs two; the first instance gets
// the ids a single instance always had: threads 0x02000100 + k, group 0x04000100).
u32 g_next_spu_thread = 0x02000100, g_next_spu_group = 0x04000100;
void pm_write_guard(spu::SPUContext& c, u32 lsa, u32 size);  // PM code guard (RFOM_SPURS_PM_CHECK)
// RFOM_SPU_WATCH=<hex LS address> (debugging): every write that covers it on a SPURS SPU is logged
// (thread, SPU pc, instructions executed, the word after the write; first 400), through the guard.
thread_local int t_worker_index = -1;  // the SPURS worker this thread is (Worker::run), -1 for others
u32 ls_watch() {
    static const u32 w = [] { const char* e = std::getenv("RFOM_SPU_WATCH"); return e && *e ? u32(std::strtoul(e, nullptr, 16)) : 0u; }();
    return w;
}
bool pm_guard_enabled() {
    const char* e = std::getenv("RFOM_SPURS_PM_CHECK");
    return !e || std::strcmp(e, "0") != 0;
}

// Heavenly Sword's job manager (its SPURS policy module, 0x2B80 bytes; RFOM_HS_JOBLIST_FRESH=0 off): the take-next-job
// function at LS 0x22C8 getllar's the job list header, then reads the entry at next-job from a private copy of its
// 128-byte line (LS 0x0D00, EA cached at LS 0x1490) and claims it with a putllc on the header. The copy is fetched
// only when the entry's line differs from the cached one and dropped only when it shows a zero entry, so an SPU that
// finished the last job of a list while the PPU's whole-list wait (FUN_00CAE254) passed, the list was reset and
// rebuilt, claims entry 0 of the new list from its copy of the old one: an old descriptor address (the pool rewinds
// every frame, so the address of a descriptor being rewritten: jump to LS 0) and a new job that never runs (the clipper
// "done" with results never written). Walkways cp0 / 2 / 6, 2026-11-04. Patch: the `brnz $59` at LS 0x2354 that skips
// the get on a cache hit becomes `lnop`, so the entry line is read inside the header reservation every time (entries
// 0-11 share the header's line; a reset or publish in between fails the putllc and the take retries).
void hs_jobmanager_patch(u8* ls, u32 size) {
    static const bool on = [] { const char* e = std::getenv("RFOM_HS_JOBLIST_FRESH"); return !e || std::strcmp(e, "0") != 0; }();
    if (!on || size != 0x2B80) return;
    static const struct { u32 lsa, word; } expect[] = {
        {0x22C8, 0x42004032}, {0x22D8, 0x40806803}, {0x2304, 0x3082923B}, {0x234C, 0x7800DDBB},
        {0x2354, 0x2100053B}, {0x2374, 0x20829203}, {0x2380, 0x388D9BB7}, {0x2434, 0x20829233}};
    for (auto [lsa, word] : expect)
        if (read_be32(ls + lsa) != word) return;
    write_be32(ls + 0x2354, 0x00200000);  // lnop
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) log(Log::Info, "spurs: HS job manager patched (job list entry read fresh at every take)");
}

// The job manager's claim-ahead (2026-11-06, the jury's verdict, scratchpad jury/verdict.md; RFOM_HS_CLAIM_AHEAD=0
// applies it, unset / =1 keeps the game's word: opt-in, owner test H). The job-side service exit of the policy
// module (LS 0x1918..0x1954) polls the kernel (brsl 0x2BC8) and, when it may keep the SPU, branches at 0x1938 to
// 0x2EA0: take the NEXT list entry and load its descriptor while the current job still runs (three job slots at LS
// 0x1430 / 0x1450 / 0x1470; the per-SPU header word holds the lowest held index, so the trace only sees the entry at
// the predecessor's done: "done N, claim M" in one putllc). On the Cell that hid the descriptor and code DMA; here it
// binds an entry to an SPU busy for another 0.1-4 ms while other workers park: 171 of 324 kingbattle jobs a frame are
// claimed ahead, 7.7 ms a frame of bound jobs wait while an SPU is idle (battlefield 4.5 ms; the GpAnimator
// "same-SPU chain" of 3.7 + 3.9 ms was this), and the prefetch is worth 0.19 ms of SPU time a frame in all. Patch:
// `brnz $3, 0x2EA0` becomes `brnz $3, 0x1948` (straight to the epilogue: reload $0 / $1, bi $0; NOT 0x193C, the
// fall-through that marks LS 0x12C0 negative = yield to the kernel), so a job claims nothing while it runs and the
// main loop's take at 0x2B4C, the path every first job of a dispatch and every job behind a wait entry already
// uses, claims the next entry after the done. The compiled module carries the same word (`patch 01938 21000203` in
// the image list); with the switch off that block fails its byte check and runs interpreted, as 0x2354 does.
void hs_claim_ahead_patch(u8* ls, u32 size) {
    static const bool on = [] { const char* e = std::getenv("RFOM_HS_CLAIM_AHEAD"); return e && *e == '0'; }();
    if (!on || size != 0x2B80) return;
    static const struct { u32 lsa, word; } expect[] = {
        {0x1930, 0x33025300}, {0x1934, 0x420CA400}, {0x1938, 0x2102AD03}, {0x193C, 0x30825800}, {0x1940, 0x04FC0000},
        {0x1944, 0x20825800}, {0x1948, 0x34024080}, {0x194C, 0x34000081}, {0x1954, 0x35000000}, {0x2B44, 0x30825802},
        {0x2B4C, 0x21006A82}, {0x2EA0, 0x30827E03}, {0x2EA8, 0x2082AA00}, {0x3024, 0x3082AA00}};
    for (auto [lsa, word] : expect)
        if (read_be32(ls + lsa) != word) return;
    write_be32(ls + 0x1938, 0x21000203);  // brnz $3, 0x1948
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) log(Log::Info, "spurs: HS job manager patched (no claim-ahead: a job takes the next list entry after its done)");
}

u8* B() { return mem::base(); }
Spurs* find(u32 addr) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_spurs.find(addr);
    return it == g_spurs.end() ? nullptr : it->second.get();
}
u32 info(Spurs& s, u32 wid) { return s.addr + SP_WKL_INFO1 + 0x20 * wid; }
void wake(Spurs& s) { s.cv.notify_all(); }

// --- kernel ----------------------------------------------------------------------------------
// Picks the next workload for this SPU (SPURS1 rules). Caller holds s.m and the line lock.
// polling >= 0: the policy module of that workload, running on this SPU, asks whether it should
// keep the SPU (cellSpursModulePoll): it is ranked as if this SPU were free, and nothing changes.
int Worker::select(int polling) {
    u8* sp = B() + s->addr;
    u16 signal = read_be16(sp + SP_SIGNAL1);
    u32 enabled = read_be32(sp + SP_ENABLED);
    int best = -1;
    u32 best_weight = 0;
    last_poll_status = 0;
    // Starvation relief (RFOM_SPURS_RELIEF=0 off): R2 pins each WWS job list to one SPU through
    // its priorities (SharedList1_0 only on SPU 0, priority 4), and the long list SharedList1_0L
    // (priority 6, also SPU 0) sometimes holds that SPU for 2-10 s while it waits inside a job; the
    // ready list 1 then starved with SPUs 1 and 2 idle and the main thread waited for it: 7 s
    // freezes in the bay level (play runs 4 / 5, four in a minute at one spot). A workload ready
    // and not running for 20 ms may take an idle SPU outside its priority set, ranked below every
    // regular candidate; its maximum contention still holds.
    static const bool relief_on = [] { const char* e = std::getenv("RFOM_SPURS_RELIEF"); return !(e && *e == '0'); }();
    const auto now = std::chrono::steady_clock::now();
    for (u32 w = 0; w < kMaxWorkloads; w++) {
        if (s->disabled[w] || !(enabled & (0x80000000u >> w)) || sp[SP_STATE1 + w] != WKL_RUNNABLE) continue;
        u8 prio = B()[info(*s, w) + 0x18 + index];
        u8 cur = sp[SP_CUR_CONTENTION + w] & 0xF, maxc = sp[SP_MAX_CONTENTION + w] & 0xF;
        if (int(w) == polling && cur) cur--;  // its own instance on this SPU does not count
        if (cur >= maxc) continue;
        u8 ready = std::min<u8>(sp[SP_READY_COUNT + w], kMaxSpus), idle = std::min<u8>(sp[SP_IDLE_OR_READY2 + w], kMaxSpus);
        bool sig = signal & (0x8000 >> w);
        if (!(sig || (ready != 0 && ready + idle > cur))) {
            s->starved_since[w] = {};
            continue;
        }
        bool relief = false;
        if (prio == 0) {
            if (!relief_on || polling >= 0 || cur != 0) continue;
            bool somewhere = false;  // (a workload parked on every SPU stays parked)
            for (u32 k = 0; k < s->nspus && k < 8; k++) somewhere |= B()[info(*s, w) + 0x18 + k] != 0;
            if (!somewhere) continue;
            if (s->starved_since[w] == std::chrono::steady_clock::time_point{}) { s->starved_since[w] = now; continue; }
            if (now - s->starved_since[w] < std::chrono::milliseconds(20)) continue;
            relief = true;
        }
        u32 weight = relief ? 1u : ((sig || ready > cur) ? 0x8000 : 0) | (u32(0x10 - std::min<u8>(prio, 0xF)) << 8) |
                     (int(w) == last_wid ? 0x80 : 0) | ((8 - cur) << 2) | (int(w) == loaded_wid ? 2 : 0) | 1;
        if (weight > best_weight) {
            best_weight = weight;
            best = int(w);
            // CELL_SPURS_MODULE_POLL_STATUS_READYCOUNT 1 / SIGNAL 2 (FLAG 4: workload flag, not modelled)
            last_poll_status = (ready > cur ? 1u : 0u) | (sig ? 2u : 0u);
        }
    }
    if (polling >= 0) return best;
    if (best >= 0) {
        if (B()[info(*s, best) + 0x18 + index] == 0 && s->starvation_reliefs++ < 16)
            log(Log::Info, "spurs: workload %d starved for %lld ms: run on SPU %u outside its priority set", best,
                (long long)std::chrono::duration_cast<std::chrono::milliseconds>(now - s->starved_since[best]).count(), index);
        s->starved_since[best] = {};
        if (signal & (0x8000 >> best)) write_be16(sp + SP_SIGNAL1, u16(signal & ~(0x8000 >> best)));
        sp[SP_CUR_CONTENTION + best] = u8((sp[SP_CUR_CONTENTION + best] & 0xF0) | ((sp[SP_CUR_CONTENTION + best] & 0xF) + 1));
    }
    return best;
}

// RFOM_SPURS_PROBE_US=<us> (experiment, default off): Heavenly Sword's job manager stores its own ready count 0 and
// returns to the kernel when the next list entry waits on a halfword that is not 0 yet (take LS 0x22C8 -> 0x34C8);
// only the PPU's next cellSpursReadyCountStore brings the other SPUs back, so after each barrier one SPU carries the
// list (battlefield cp2: workers ~46 % idle while the main thread waits on the list, 2026-11-04). An idle SPU re-runs
// such a parked workload (ready count 0 while the PPU's last store was not), at most once per <us> per workload across
// the instance; the module then takes what the barrier released or parks again.
int Worker::probe_pick(bool forced) {
    static const int probe_us = [] { const char* e = std::getenv("RFOM_SPURS_PROBE_US"); return e ? std::atoi(e) : 0; }();
    if (probe_us <= 0 && !forced) return -1;
    u8* sp = B() + s->addr;
    const u32 enabled = read_be32(sp + SP_ENABLED);
    const auto now = std::chrono::steady_clock::now();
    for (u32 w = 0; w < kMaxWorkloads; w++) {
        if (s->disabled[w] || s->taskset_of_wid[w] || !(enabled & (0x80000000u >> w)) || sp[SP_STATE1 + w] != WKL_RUNNABLE) continue;
        if (sp[SP_READY_COUNT + w] != 0 || s->ppu_ready[w] == 0 || B()[info(*s, w) + 0x18 + index] == 0) continue;
        const u8 cur = sp[SP_CUR_CONTENTION + w] & 0xF, maxc = sp[SP_MAX_CONTENTION + w] & 0xF;
        if (cur >= maxc || (!forced && now - s->last_probe[w] < std::chrono::microseconds(probe_us))) continue;
        s->last_probe[w] = now;
        sp[SP_CUR_CONTENTION + w] = u8((sp[SP_CUR_CONTENTION + w] & 0xF0) | (cur + 1));
        last_poll_status = 0;
        return int(w);
    }
    return -1;
}

// RFOM_SPURS_WAKE_ON_SYNC=1 (2026-11-06, opt-in): a successful putllc of a worker's SPU (a job claimed or done, a
// barrier counter moved) lets one idle worker re-run a parked workload at once (probe_pick(forced)); a job it then
// claims syncs again, so the parked workers come back one by one as long as the list has work. Battlefield cp2's
// clipper block (56 independent jobs, 7-8 ms) ran on one SPU with five parked after the PPU's ready-count stores
// stopped changing anything (BOOT 2026-11-05 late). At most one wake per 20 us per instance.
const ab::Switch g_wake_on_sync = ab::make("RFOM_SPURS_WAKE_ON_SYNC", false);
void Worker::on_sync() {
    if (!g_wake_on_sync.on() || s->idle.load(std::memory_order_relaxed) == 0) return;
    const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - s->last_sync_wake_ns.load(std::memory_order_relaxed) < 20000) return;
    s->last_sync_wake_ns.store(now, std::memory_order_relaxed);
    s->sync_probe.store(true, std::memory_order_release);
    s->sync_wakes.fetch_add(1, std::memory_order_relaxed);
    s->cv.notify_all();
}

// RFOM_SPURS_WAKE_ON_READY (Killzone 2 2026-11-10; default on since 2026-11-11, =0 off): a policy module's own store
// into the CellSpurs line (a putllc from an SPU of this instance) that raises a workload's ready count or sets a
// signal bit wakes the idle workers at once. Only the PPU's calls did (cellSpursReadyCountStore, the taskset HLE); a
// count the WWS job manager raised itself was found by an idle worker at its next timed look, ~1 ms later on Windows
// (a 1.6 s trace of the first level at 60 fps: 843 idle waits ended with work after such a store, median 339 us
// later, p90 2 ms; after a PPU call: 7 us). Stores that lower counts or only move contention wake nobody.
// Measured on the quiet PC: Killzone 2's SPU post-processing chain 17.6 -> 10.9 ms a frame, the opening at 60 fps
// 19-22 -> 16.7 ms; 30 fps unchanged; lockstep 2.36 M calls, 0 mismatched; the owner saw it (kz2_visible06_60).
const ab::Switch g_wake_on_ready = ab::make("RFOM_SPURS_WAKE_ON_READY", true);
void Worker::on_line_stored(u32 line, const u8* before, const u8* after) {
    if (line != s->addr || !g_wake_on_ready.on() || s->idle.load(std::memory_order_relaxed) == 0) return;
    bool raised = read_be16(after + SP_SIGNAL1) & ~read_be16(before + SP_SIGNAL1);
    for (u32 w = 0; w < kMaxWorkloads && !raised; w++) raised = after[SP_READY_COUNT + w] > before[SP_READY_COUNT + w];
    if (!raised) return;
    s->ready_wakes.fetch_add(1, std::memory_order_relaxed);
    { std::lock_guard<std::mutex> lk(s->m); }  // (a worker between its select and its wait gets the notify)
    s->cv.notify_all();
}

// What the real kernel leaves in its context for the policy module: a copy of the first 128 bytes
// of CellSpurs (ready counts, contention, signals, states; refreshed at every select), the local
// contention of this SPU, the runnable mask and the workloads' unique ids. The WWS job manager
// (R2) reads the ready counts from this copy ("restore to old value"); Insomniac's FoM module did not.
void Worker::sync_kernel_ctx(int current_wid) {
    spu::SPUContext& c = *spu;
    u8* ctx = c.ls + kCtx;
    const u8* sp = B() + s->addr;
    std::memcpy(ctx, sp, 0x80);
    std::memset(ctx + 0x80, 0, 0x20);                       // 0x180 wklLocContention, 0x190 wklLocPendingContention
    if (current_wid >= 0) ctx[0x80 + current_wid] = 1;
    u16 runnable = 0;
    for (u32 w = 0; w < kMaxWorkloads; w++) {
        if (sp[SP_STATE1 + w] == WKL_RUNNABLE && !s->disabled[w]) runnable |= u16(0x8000 >> w);
        ctx[0x120 + w] = B()[info(*s, w) + 0x14];            // 0x220 wklUniqueId
    }
    write_be16(ctx + 0xEC, runnable);                        // 0x1EC wklRunnable1
    ctx[0xEB] = current_wid < 0 ? 1 : 0;                     // 0x1EB spuIdling
    spu::ls_written(c, kCtx, 0x190);
}

// The SPURS instance is the SPU thread group: SPU thread n is worker n (the order of the thread ids
// cellSpursGetInfo reports, which R3's igPm also uses for its SNR indices).
spu::SPUContext* Worker::group_peer(u32 n) {
    return n < s->workers.size() ? s->workers[n]->spu.get() : nullptr;
}

void Worker::dispatch(int wid) {
    spu::SPUContext& c = *spu;
    if (u32 ts = s->taskset_of_wid[wid]) {  // HLE taskset: no policy module image
        last_wid = wid;
        s->dispatches[wid]++;
        running_wid.store(wid, std::memory_order_release);
        taskset_dispatch(*this, wid, ts);
        running_wid.store(-1, std::memory_order_release);
        return;
    }
    u32 wi = info(*s, u32(wid));
    u32 pm = u32(read_be64(B() + wi)), size = read_be32(B() + wi + 0x10);
    u64 arg = read_be64(B() + wi + 8);
    u8 unique = B()[wi + 0x14];
    // The SPURS kernel reloads a policy module only when its address changes: workloads sharing one
    // PM image (R3: three Wws_Job lists on a one-SPU instance) keep the PM's LS state across
    // switches. Reloading per workload id wiped the WWS job manager's buffer-set tables mid
    // pipeline (R3: `stopd` at LS 0x1700, no job header array for the job about to run).
    // A re-added workload (same id, new unique id) is still loaded fresh.
    if (pm_ea != pm || pm_size != size || (loaded_wid == wid && loaded_unique != unique)) {
        if (size > spu::kLsSize - kPmBase || !mem::is_committed(pm)) {
            log(Log::Error, "spurs: workload %d policy module %08X+0x%X cannot be loaded", wid, pm, size);
            s->disabled[wid] = true;
            return;
        }
        pm_size = 0;
        std::memcpy(c.ls + kPmBase, B() + pm, size);
        hs_jobmanager_patch(c.ls, size);
        hs_claim_ahead_patch(c.ls, size);
        spu::ls_written(c, kPmBase, size);
        if (RFOM_UNLIKELY(spu::survey_enabled())) spu::survey_dma(c, pm, kPmBase, size);
        loaded_wid = wid;
        loaded_unique = unique;
        pm_ea = pm;
        pm_size = size;
        // (FoM's job-chain PM only, by its game.self's code bytes: Heavenly Sword's SPURS PM has the same size
        // and keeps data at LS 0x1540 / 0x1550, which the guard took for code corruption, hs_boot07)
        static const bool guard = pm_guard_enabled() && fom_game_self();
        if (guard && size == 0x2B80) {
            for (u32 l = 0xA00 >> 7; l < 0xB00 >> 7; l++) c.code_lines[l] |= 2;
            for (u32 l = 0x1500 >> 7; l < (kPmBase + size + 127) >> 7; l++) c.code_lines[l] |= 2;
            c.write_guard = pm_write_guard;
        }
        if (const u32 w = ls_watch()) {
            c.code_lines[(w & spu::kLsMask) >> 7] |= 2;
            c.write_guard = pm_write_guard;
        }
    }
    loaded_wid = wid;  // the workload whose (possibly shared) PM image is in LS now
    loaded_unique = unique;
    // RFOM_SPURS_PM_CORRUPT=<s> (test of the PM code guard): once, <s> seconds after the first
    // dispatch, spurs1 gets stall29's corruption at LS 0xA70 (two copies of the PM entry quad,
    // last word 0), written the way a store or DMA would (ls_written). Without the guard
    // (RFOM_SPURS_PM_CHECK=0) the next interrupt runs the PM main loop on the job's stack.
    static const double corrupt_at = [] { const char* e = std::getenv("RFOM_SPURS_PM_CORRUPT"); return e ? std::atof(e) : 0.0; }();
    if (corrupt_at > 0 && index == 1 && size == 0x2B80) {
        static const auto t0 = std::chrono::steady_clock::now();
        static std::atomic<bool> done{false};
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() >= corrupt_at && !done.exchange(true)) {
            u8 q[16];
            std::memcpy(q, c.ls + 0xA20, 16);
            std::memset(q + 12, 0, 4);
            std::memcpy(c.ls + 0xA70, q, 16);
            std::memcpy(c.ls + 0xA80, q, 16);
            spu::ls_written(c, 0xA70, 32);
            log(Log::Warn, "spurs: RFOM_SPURS_PM_CORRUPT: wrote stall29's corruption at %s LS 0xA70", c.name.c_str());
        }
    }
    // kernel context
    {
        std::lock_guard<std::mutex> lk(s->m);
        spu::LineLock ll(s->addr);
        sync_kernel_ctx(wid);
    }
    u8* ctx = c.ls + kCtx;
    for (u32 w = 0; w < kMaxWorkloads; w++) {
        u8 p = B()[info(*s, w) + 0x18 + index];
        ctx[0xA0 + w] = p == 0 ? 0 : u8(0x10 - std::min<u8>(p, 0xF));  // 0x1A0 priority
    }
    write_be64(ctx + 0xC0, s->addr);         // 0x1C0 spurs
    write_be32(ctx + 0xC8, index);           // 0x1C8 spuNum
    write_be32(ctx + 0xCC, 31);              // 0x1CC dmaTagId
    write_be64(ctx + 0xD0, pm);              // 0x1D0 wklCurrentAddr
    write_be32(ctx + 0xD8, unique);          // 0x1D8 wklCurrentUniqueId
    write_be32(ctx + 0xDC, u32(wid));        // 0x1DC wklCurrentId
    write_be32(ctx + 0xE0, kExitTrap);       // 0x1E0 exitToKernelAddr
    write_be32(ctx + 0xE4, kSelectTrap);     // 0x1E4 selectWorkloadAddr
    // entry registers
    for (auto& r : c.gpr) r = v128{};
    c.gpr[0].w[3] = kExitTrap;
    c.gpr[1].w[3] = 0x3FFB0;
    c.gpr[3].w[3] = kCtx;
    c.gpr[4].d[1] = arg;
    c.gpr[5].w[3] = last_poll_status;  // CELL_SPURS_MODULE_POLL_STATUS_* of the selection that dispatched us
    c.pc = kPmBase;
    // The kernel enters a policy module with SPU interrupts disabled. Killzone 2's WWS job manager runs with them
    // enabled; left on, the next workload on that SPU (Havok's taskset) took its first reservation-lost event as an
    // interrupt to LS 0, where it has no handler (kz2_boot15 / 16: stop 0x0 at 0x00000). RFOM_SPURS_IE_RESET=0: off.
    if (spurs_ie_reset()) c.int_enabled = false;
    last_wid = wid;
    s->dispatches[wid]++;
    running_wid.store(wid, std::memory_order_release);
    // RFOM_SPURS_WATCH_DATA=1: log the policy module's DMA into its workload data (first dispatches)
    static const bool watch_data = [] { const char* e = std::getenv("RFOM_SPURS_WATCH_DATA"); return e && *e == '1'; }();
    if (watch_data && s->dispatches[wid] <= 4) spu::set_dma_watch(u32(arg), 0x1000, "wkl data");
    const u64 executed_before = c.executed;
    const auto t0 = std::chrono::steady_clock::now();
    spu::Exit e = spu::run(c);
    running_wid.store(-1, std::memory_order_release);
    if (s->dispatches[wid] <= 8 || watch_data) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        log(Log::Info, "spurs: workload %d dispatch %llu on SPU %u: %s after %llu instructions, %.2f ms ($3 %08X, ready %u, idle %u)", wid,
            (unsigned long long)s->dispatches[wid].load(), index, e == spu::Exit::Stop && c.exit_code == kStopExit ? "returned to the kernel" : "stopped",
            (unsigned long long)(c.executed - executed_before), ms, c.gpr[3].w[3], B()[s->addr + SP_READY_COUNT + wid], B()[s->addr + SP_IDLE_OR_READY2 + wid]);
    }
    if (e == spu::Exit::Requested) return;
    if (e != spu::Exit::Stop || c.exit_code != kStopExit) {
        log(Log::Error, "spurs: workload %d on SPU %u stopped unexpectedly (exit %d, code 0x%X) at LS %05X: %s%s", wid, index,
            int(e), c.exit_code, c.pc, spu::disassemble(spu::ls_read32(c, c.pc), c.pc).c_str(),
            c.fault.empty() ? "" : (" - " + c.fault).c_str());
        for (int r = 0; r < 8; r++)
            log(Log::Error, "  $%d = %08X %08X %08X %08X", r, c.gpr[r].w[3], c.gpr[r].w[2], c.gpr[r].w[1], c.gpr[r].w[0]);
        spu::dump_fault_now(c, "workload stopped");
        // the worker goes on with other workloads and overwrites this LS: save it now (game code: gamedata only)
        if (const char* dir = std::getenv("RFOM_SPU_LS_DUMP")) {
            static std::atomic<int> faults{0};
            std::string path = std::string(dir) + "/fault_" + c.name + "_wid" + std::to_string(wid) + "_" + std::to_string(faults++) + ".bin";
            if (FILE* f = std::fopen(path.c_str(), "wb")) {
                std::fwrite(c.ls, 1, spu::kLsSize, f);
                std::fwrite(c.gpr, 1, sizeof c.gpr, f);
                std::fclose(f);
                log(Log::Error, "  local store + registers at the fault -> %s", path.c_str());
            }
        }
        std::lock_guard<std::mutex> lk(s->m);
        s->disabled[wid] = true;  // keep it out of rotation; the error above is the diagnosis
    }
}

// RFOM_SPURS_STATS=1: every 10 s per instance, how many dispatches each workload got and how
// many ready-count stores the PPU made (job hand-off rates; worker 0 calls it when idle, s->m held).
void spurs_stats(Spurs& s) {
    static const bool on = [] { const char* e = std::getenv("RFOM_SPURS_STATS"); return e && *e == '1'; }();
    if (!on) return;
    const auto now = std::chrono::steady_clock::now();
    if (s.stats_t0 == std::chrono::steady_clock::time_point{}) { s.stats_t0 = now; return; }
    if (now - s.stats_t0 < std::chrono::seconds(10)) return;
    const double secs = std::chrono::duration<double>(now - s.stats_t0).count();
    std::string line;
    for (u32 w = 0; w < kMaxWorkloads; w++) {
        const u64 d = s.dispatches[w].load();
        if (d == s.stats_dispatches[w]) continue;
        char b[64];
        std::snprintf(b, sizeof b, " wid %u: %.0f/s", w, double(d - s.stats_dispatches[w]) / secs);
        line += b;
        s.stats_dispatches[w] = d;
    }
    const u64 r = s.ready_stores.load(), rs = s.ready_same.load();
    const u64 pr = s.probes.load(), ph = s.probe_hits.load(), sw = s.sync_wakes.load();
    const u64 rw = s.ready_wakes.load();
    log(Log::Info, "spurs %08X stats: ready stores %.0f/s (%.0f/s unchanged, no wake), dispatches%s; barrier probes %.0f/s (%.0f/s ran a job), sync wakes %.0f/s, SPU ready-count wakes %.0f/s", s.addr,
        double(r - s.stats_ready) / secs, double(rs - s.stats_ready_same) / secs, line.empty() ? " none" : line.c_str(), double(pr - s.stats_probes) / secs,
        double(ph - s.stats_probe_hits) / secs, double(sw - s.stats_sync_wakes) / secs, double(rw - s.stats_ready_wakes) / secs);
    s.stats_ready_wakes = rw;
    s.stats_probes = pr;
    s.stats_probe_hits = ph;
    s.stats_sync_wakes = sw;
    s.stats_ready = r;
    s.stats_ready_same = rs;
    s.stats_t0 = now;
}

void Worker::run() {
    prof::thread_begin(("spurs worker " + std::to_string(index)).c_str(), &spu->pc, &spu->executed);
    t_worker_index = int(index);
    hwwatch::set_spu_ls(spu->ls, spu->gpr);
    // (the tag carries the instance: Killzone 2 has a second, one-SPU instance whose worker is index 0 too)
    strace::set_thread(0x0B000000 + ((s->addr & 0xFFFF) << 8) + index, "spurs worker " + std::to_string(index) + (s->nspus == 1 ? " (one-SPU instance)" : ""));
    spu::register_spu(spu.get());
    // kernel trampolines
    spu::ls_write32(*spu, 0x000, kStopNull);
    spu::ls_write32(*spu, kExitTrap, kStopExit);
    spu::ls_write32(*spu, kSelectTrap, kStopSelect);
    spu::ls_write32(*spu, kTaskSyscallTrap, kStopTaskSyscall);
    bool raised = false;
    for (;;) {
        int wid;
        bool probe = false, in_taskset = false;
#ifdef _WIN32
        if (!raised && s->urgent.load(std::memory_order_relaxed)) {
            raised = true;
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        }
#endif
        {
            std::unique_lock<std::mutex> lk(s->m);
            if (s->exiting) break;
            {
                spu::LineLock ll(s->addr);
                wid = select();
                if (wid < 0 && s->sync_probe.load(std::memory_order_acquire) && s->sync_probe.exchange(false) && (wid = probe_pick(true)) >= 0) probe = true;
                if (wid < 0 && (wid = probe_pick()) >= 0) probe = true;
            }
            if (wid < 0) {
                // Idle: wait for a ready count / signal change (PPU HLE notifies; guest stores are polled).
                // (Polling with yields instead, 2026-10-23, did not change the opening-action frame rate.)
                static const int probe_us = [] { const char* e = std::getenv("RFOM_SPURS_PROBE_US"); return e ? std::atoi(e) : 0; }();
                s->idle_line_version = spu::line_write_version(s->addr);  // (what this select saw: cellSpursReadyCountStore)
                s->idle.fetch_add(1, std::memory_order_relaxed);
                strace::ev('Z', nullptr, index, 0);  // (Z / z: this worker idle in the kernel)
                s->cv.wait_for(lk, std::chrono::microseconds(probe_us > 0 ? std::min(probe_us, 200) : 200));
                s->idle.fetch_sub(1, std::memory_order_relaxed);
                strace::ev('z', nullptr, index, 0);
                if (index == 0) spurs_stats(*s);
                continue;
            }
            // (cellSpursJoinTaskset waits for these before it frees the taskset)
            if (s->taskset_of_wid[wid]) in_taskset = true, s->taskset_users[wid].fetch_add(1, std::memory_order_acq_rel);
        }
        strace::ev('K', nullptr, u32(wid), index);
        const u64 executed0 = spu->executed;
        dispatch(wid);
        if (probe) {
            s->probes.fetch_add(1, std::memory_order_relaxed);
            if (spu->executed - executed0 > 4000) s->probe_hits.fetch_add(1, std::memory_order_relaxed);  // (ran a job, not only a take)
        }
        strace::ev('k', nullptr, u32(wid), index);
        std::lock_guard<std::mutex> lk(s->m);
        spu::LineLock ll(s->addr);
        u8& cur = B()[s->addr + SP_CUR_CONTENTION + wid];
        if (cur & 0xF) cur = u8(cur - 1);
        if (in_taskset) s->taskset_users[wid].fetch_sub(1, std::memory_order_acq_rel);
    }
    spu::unregister_spu(spu.get());
}

bool Worker::on_stop(spu::SPUContext& c, u32 code) {
    switch (code) {
    case kStopExit: return false;  // policy module returned to the kernel
    case kStopSelect: {
        // The kernel's select-workload call ($3 = 1: poll, from cellSpursModulePoll): returns the
        // workload this SPU should run; the policy module yields when that is not its own id
        // (the game's PM compares $3 with wklCurrentId at 0x1DC). Returning 0 always made
        // workload 0 keep its SPU forever and every other workload yield; with three busy
        // workloads on three SPUs the job chains (WaterUpdate) starved — the level 3 stall.
        int keep = last_wid, best;
        {
            std::lock_guard<std::mutex> lk(s->m);
            spu::LineLock ll(s->addr);
            best = select(keep);
            sync_kernel_ctx(keep);  // the real kernel refreshes its CellSpurs copy at every select
        }
        c.gpr[3] = v128{};
        c.gpr[3].w[3] = u32(best >= 0 ? best : keep);  // (selected id << 32 | poll status) in the preferred doubleword
        c.gpr[3].w[2] = best >= 0 ? last_poll_status : 0;
        c.pc = c.gpr[0].w[3] & 0x3FFFC;
        return true;
    }
    case kStopNull:
        c.fault = "branch to LS 0 (SPU interrupt or null pointer)";
        return false;
    case kStopTaskSyscall:  // a task's syscall: taskset_dispatch handles it from the registers
        return false;
    default:
        if (code == 0x3FFF) {  // the interpreter reports `stopd` as 0x3FFF: R2's jobs use it as their assert
            log(Log::Error, "spurs: SPU %u hit a stopd (job assert) at %05X", index, c.pc - 4);
            spu::log_dispatch_ring(c);
        }
        else
            log(Log::Error, "spurs: SPU %u executed unsupported stop 0x%X at %05X", index, code, c.pc - 4);
        return false;
    }
}

// PM code guard (on by default; RFOM_SPURS_PM_CHECK=0 turns it off, =<ms> sets the poll interval,
// default 20): writes into the policy module's code are trapped as they happen (below) and a
// poller compares the code in each worker's LS with its image in guest memory; both log the
// change (old/new bytes, registers / pc, the job being run), save that worker's LS + registers
// once to RFOM_SPU_LS_DUMP (gamedata only) and put the image bytes back, so the PM never runs
// corrupted code (owner 2026-10-25: patching for stability is fine). Stall rec29: four 32-byte
// blocks of spurs1's PM code (LS 0xA70, 0xD70, 0x1570, 0x1670) were overwritten; the interrupt
// handler then fell into the main loop on the job's stack and the job never finished. Only the
// game's job-chain PM (0x2B80 bytes; every workload uses it) has known code ranges: LS
// 0xA00-0xAFF (entry, interrupt handler) and 0x1530-0x357F; the rest of its image is data.
// The same ranges trap writes as they happen (SPU stores and DMA into LS go through
// code_written_at for lines marked with code_lines bit 1): the first 20 are logged with the
// registers that locate the store, and the first one also saves the LS (RFOM_SPU_LS_DUMP).
bool pm_code_range(u32 lsa, u32 size) {
    return (lsa < 0xB00 && 0xA00 < lsa + size) || (lsa < kPmBase + 0x2B80 && 0x1530 < lsa + size);
}
// Puts the image back over [lsa, lsa + size) within the code ranges (the PM never writes there:
// checked on the healthy SPUs of stall29).
void pm_repair(Worker& w, spu::SPUContext& c, u32 lsa, u32 size) {
    const u8* img = B() + w.pm_ea;
    for (auto [lo, hi] : {std::pair<u32, u32>{0xA00, 0xB00}, {0x1530, kPmBase + 0x2B80}}) {
        u32 a = std::max(lsa, lo), e = std::min(lsa + size, hi);
        if (a < e) std::memcpy(c.ls + a, img + (a - kPmBase), e - a);
    }
}
void pm_write_guard(spu::SPUContext& c, u32 lsa, u32 size) {
    if (const u32 wa = ls_watch(); wa && lsa <= (wa & spu::kLsMask) && (wa & spu::kLsMask) < lsa + size) {
        static std::atomic<u32> logged{0}, big{0};
        if ((size <= 0x400 || big++ < 3) && logged++ < 400)
            log(Log::Info, "spu watch %05X on %s: write %05X+%X by %s %d, SPU pc %05X, executed %llu -> %08X", wa, c.name.c_str(), lsa, size,
                t_worker_index >= 0 ? "spurs worker" : "another thread, hash", t_worker_index >= 0 ? t_worker_index : int(std::hash<std::thread::id>{}(std::this_thread::get_id()) & 0xFFFF),
                c.pc, (unsigned long long)c.executed, spu::ls_read32(c, wa & 0x3FFFC));
    }
    Worker& w = *static_cast<Worker*>(c.host);
    if (w.pm_size != 0x2B80 || !pm_code_range(lsa, size)) return;  // pm_size is 0 while the kernel loads the PM
    static std::atomic<u64> reports{0};
    u64 n = reports++;
    if (n >= 20) {
        pm_repair(w, c, lsa, size);
        if ((n & (n - 1)) == 0) log(Log::Error, "spurs pm guard: %llu writes into PM code repaired", (unsigned long long)n);
        return;
    }
    u32 q[4];
    for (int k = 0; k < 4; k++) q[k] = read_be32(c.ls + (lsa & 0x3FFF0) + 4 * k);
    log(Log::Error, "spurs pm guard: %s wrote LS %05X (+%u): %08X %08X %08X %08X; pc %05X $0 %05X $1 %05X $2 %08X $3 %08X; "
        "last MFC lsa %05X ea %08X size %X; wid %d, job %08X", c.name.c_str(), lsa, size, q[0], q[1], q[2], q[3], c.pc,
        c.gpr[0].w[3], c.gpr[1].w[3], c.gpr[2].w[3], c.gpr[3].w[3], c.mfc_lsa, c.mfc_eal, c.mfc_size, w.loaded_wid,
        read_be32(c.ls + 0x1408));
    if (n == 0) spu::dump_fault_now(c, "pm guard");
    if (n == 0)
        if (const char* dir = std::getenv("RFOM_SPU_LS_DUMP")) {
            std::string path = std::string(dir) + "/pmwrite_" + c.name + ".bin";
            if (FILE* f = std::fopen(path.c_str(), "wb")) {
                std::fwrite(c.ls, 1, spu::kLsSize, f);
                std::fwrite(c.gpr, 1, sizeof c.gpr, f);
                std::fclose(f);
                log(Log::Error, "spurs pm guard: %s local store at the write -> %s", c.name.c_str(), path.c_str());
            }
            // and guest memory the jobs read (RFOM_PM_GUARD_MEM="ea:len,..." hex; default: the physics
            // scratch and the collision descriptors) as gsnap chunks ([u32 ea][u32 len][bytes])
            const char* e = std::getenv("RFOM_PM_GUARD_MEM");
            std::string list = e ? e : "400F0000:30000,10321F00:200,10325C00:200";
            path = std::string(dir) + "/pmwrite_mem_" + c.name + ".bin";
            if (FILE* f = std::fopen(path.c_str(), "wb")) {
                for (size_t p = 0; p < list.size();) {
                    size_t q = list.find(',', p);
                    std::string item = list.substr(p, q - p);
                    p = q == std::string::npos ? list.size() : q + 1;
                    size_t colon = item.find(':');
                    if (colon == std::string::npos) continue;
                    const u32 ea = u32(std::strtoul(item.substr(0, colon).c_str(), nullptr, 16));
                    const u32 len = u32(std::strtoul(item.substr(colon + 1).c_str(), nullptr, 16));
                    if (!len || !mem::is_committed(ea) || !mem::is_committed(ea + len - 1)) continue;
                    std::fwrite(&ea, 4, 1, f);
                    std::fwrite(&len, 4, 1, f);
                    std::fwrite(B() + ea, 1, len, f);
                }
                std::fclose(f);
                log(Log::Error, "spurs pm guard: guest memory at the write -> %s", path.c_str());
            }
        }
    pm_repair(w, c, lsa, size);  // the store has landed; the code is never run corrupted
}

void pm_guard(Spurs* s, u32 every_ms) {
    struct Seen { u32 logged = 0; bool dumped = false; };
    std::vector<Seen> seen(s->workers.size());
    for (;;) {
        precise_sleep_for(std::chrono::milliseconds(every_ms));
        {
            std::lock_guard<std::mutex> lk(s->m);
            if (s->exiting) return;
        }
        for (size_t i = 0; i < s->workers.size(); i++) {
            Worker& w = *s->workers[i];
            u32 pm = w.pm_ea, size = w.pm_size;
            if (size != 0x2B80 || !pm) continue;
            const u8* ls = w.spu->ls;
            const u8* img = B() + pm;
            for (u32 a : {0xA00u, 0x1530u}) {
                u32 end = a == 0xA00 ? 0xB00 : kPmBase + size;
                for (; a < end; a += 16) {
                    if (std::memcmp(ls + a, img + (a - kPmBase), 16) == 0) continue;
                    if (w.pm_ea != pm || w.pm_size != size) break;  // being reloaded
                    u32 now[4], was[4], pc = w.spu->pc;
                    for (int k = 0; k < 4; k++) now[k] = read_be32(ls + a + 4 * k), was[k] = read_be32(img + (a - kPmBase) + 4 * k);
                    if (seen[i].logged++ < 20)
                        log(Log::Error, "spurs pm guard: %s LS %05X changed: %08X %08X %08X %08X (image %08X %08X %08X %08X), pc %05X, "
                            "wid %d, job %08X %08X; repaired", w.spu->name.c_str(), a, now[0], now[1], now[2], now[3], was[0], was[1], was[2],
                            was[3], pc, w.loaded_wid, read_be32(ls + 0x1404), read_be32(ls + 0x1408));
                    if (!seen[i].dumped) {
                        seen[i].dumped = true;
                        if (const char* dir = std::getenv("RFOM_SPU_LS_DUMP")) {
                            std::string path = std::string(dir) + "/pmguard_" + w.spu->name + ".bin";
                            if (FILE* f = std::fopen(path.c_str(), "wb")) {
                                std::fwrite(ls, 1, spu::kLsSize, f);
                                std::fwrite(w.spu->gpr, 1, sizeof w.spu->gpr, f);
                                std::fclose(f);
                                log(Log::Error, "spurs pm guard: %s local store -> %s", w.spu->name.c_str(), path.c_str());
                            }
                        }
                    }
                    std::memcpy(w.spu->ls + a, img + (a - kPmBase), 16);  // repair (a store that bypassed the write trap)
                }
            }
        }
    }
}

// sys_spu_thread_send_event / throw_event / event flag set from SPU code.
void Worker::on_out_intr_mbox(spu::SPUContext& c, u32 v) {
    u32 code = v >> 24, data0 = v & 0xFFFFFF, data1 = 0;
    spu::pop_out_mbox(c, data1);
    strace::ev('E', nullptr, v, data1);
    if (code < 128) {
        u8 port = u8(code & 63);
        if (taskset_port_event(*s, port, data0, data1)) {  // event flag / LF queue ports (HLE, no lv2 queue)
            s->events_sent[port]++;
            if (code < 64) spu::push_in_mbox(c, CELL_OK);
            return;
        }
        u32 q = 0;
        {
            std::lock_guard<std::mutex> lk(s->m);
            auto it = s->ports.find(port);
            if (it != s->ports.end()) q = it->second;
        }
        u32 r = q ? event_queue_send(q, 0xFFFFFFFF53505501ull, thread_id, (u64(port) << 32) | data0, data1) : CELL_ENOTCONN_SPU;
        s->events_sent[port]++;
        {
            auto& e = s->ev_ring[s->ev_count.fetch_add(1) & 31];
            e = {u64(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()),
                 index, c.pc, port, data0, data1, r, q};
        }
        // RFOM_SPURS_EVENT_LOG=1 (debugging, Heavenly Sword's tutorial livelock): every port event with its data and
        // the send status, first 4,000 (the game's job system reports through these; which ones repeat?)
        static const bool ev_log = [] { const char* e = std::getenv("RFOM_SPURS_EVENT_LOG"); return e && *e == '1'; }();
        if (RFOM_UNLIKELY(ev_log)) {
            static std::atomic<u32> n{0};
            if (n.fetch_add(1) < 4000)
                log(Log::Info, "spurs event: SPU %u port %u data0 %06X data1 %08X -> queue %08X status %08X (pc %05X)", index, port, data0, data1, q,
                    r, c.pc);
        }
        if (r != CELL_OK && q) log(Log::Warn, "spurs: event on port %u to queue %08X failed (%08X)", port, q, r);
        if (!q) log(Log::Warn, "spurs: SPU %u sent event on unbound port %u (data %06X %08X)", index, port, data0, data1);
        if (code < 64) spu::push_in_mbox(c, r);  // send_event waits for the status, throw_event does not
        return;
    }
    log(Log::Error, "spurs: SPU %u wrote %08X to the interrupt mailbox (event flag operations are not implemented)", index, v);
    if (code == 128) spu::push_in_mbox(c, CELL_ESRCH);
}

// --- PPU side -----------------------------------------------------------------------------------
// The SPURS instance setup shared by cellSpursInitialize and cellSpursInitializeWithAttribute.
u32 spurs_initialize(u8* base, u32 addr, s32 n, s32 spu_priority, s32 ppu_priority) {
    if (!addr) return CELL_SPURS_CORE_ERROR_NULL_POINTER;
    if (addr & 127) return CELL_SPURS_CORE_ERROR_ALIGN;
    if (n < 1 || n > s32(kMaxSpus)) return CELL_SPURS_CORE_ERROR_INVAL;
    auto s = std::make_unique<Spurs>();
    s->addr = addr;
    s->game_nspus = u32(n);
    // RFOM_SPURS_SPUS=<n> (experiment, 2026-11-04, opt-in): more SPURS workers than the game asked for (up to 8), and
    // workloads whose maximum contention was the game's SPU count get the new count. Only where the game's SPU-side code
    // copes with more SPU indices: Heavenly Sword's job lists hold six per-SPU words (+0x14..+0x1F), so at most 6 there.
    static const s32 more = [] { const char* e = std::getenv("RFOM_SPURS_SPUS"); return e ? std::atoi(e) : 0; }();
    // Not an instance the game made with one SPU: that is a serial lane on purpose. Killzone 2's "LowPriority" instance
    // (Edge zlib and the "no name" job list, contention 1..1) got six workers and 1..6 with RFOM_SPURS_SPUS=6, and the
    // owner's visible run kz2_visible07_60 had broken sound: 120-531 audio dropouts per 10 s, 0 with five workers.
    if (more > n && n > 1 && more <= s32(kMaxSpus)) {
        log(Log::Info, "spurs: %d SPUs instead of the game's %d (RFOM_SPURS_SPUS)", more, n);
        n = more;
    }
    s->nspus = u32(n);
    s->spu_priority = spu_priority;
    s->ppu_priority = ppu_priority;
    std::memset(base + addr, 0, SP_SIZE);
    base[addr + SP_NSPUS] = u8(n);
    Spurs* sp = s.get();
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (g_spurs.count(addr)) return CELL_SPURS_CORE_ERROR_STAT;
        sp->group_id = g_next_spu_group++;
        for (u32 k = 0; k < u32(n); k++) sp->workers.push_back(std::make_unique<Worker>());
        for (auto& w : sp->workers) w->thread_id = g_next_spu_thread++;
        g_spurs[addr] = std::move(s);
    }
    spu::set_dma_watch(addr, SP_SIZE, "CellSpurs");
    for (u32 k = 0; k < u32(n); k++) {
        Worker* w = sp->workers[k].get();
        w->s = sp;
        w->index = k;
        w->spu = std::make_unique<spu::SPUContext>();
        w->spu->host = w;
        w->spu->id = w->thread_id;
        w->spu->name = "spurs" + std::to_string(w->thread_id - 0x02000100);
    }
    for (auto& w : sp->workers) w->thread = std::thread([wp = w.get()] { wp->run(); });
    if (pm_guard_enabled() && fom_game_self()) {  // (FoM's PM only: see the write guard in Worker::load_pm)
        const char* e = std::getenv("RFOM_SPURS_PM_CHECK");
        u32 ms = e ? u32(std::strtoul(e, nullptr, 10)) : 0;
        sp->guard = std::thread(pm_guard, sp, ms ? ms : 20);
    }
    log(Log::Info, "cellSpursInitialize(%08X): %d SPUs, SPU priority %d, PPU priority %d", addr, n, sp->spu_priority, sp->ppu_priority);
    return CELL_OK;
}

// cellSpursInitialize(spurs, nSpu, spuPriority, ppuPriority, exitIfNoWork)
void cellSpursInitialize(PPUContext& ctx, u8* base) {
    ctx.r[3] = spurs_initialize(base, u32(ctx.r[3]), s32(ctx.r[4]), s32(ctx.r[5]), s32(ctx.r[6]));
}

// CellSpursAttribute (512 bytes): +0 revision, +4 sdkVersion, +8 nSpus, +C spuPriority, +10 ppuPriority,
// +14 exitIfNoWork (u8), +15 prefix[15], +24 prefixSize, +28 flags, +2C container.
constexpr u32 ATTR_REVISION = 0x0, ATTR_SDK = 0x4, ATTR_NSPUS = 0x8, ATTR_SPU_PRIO = 0xC, ATTR_PPU_PRIO = 0x10,
              ATTR_EXIT_IF_NO_WORK = 0x14, ATTR_PREFIX = 0x15, ATTR_PREFIX_SIZE = 0x24, ATTR_FLAGS = 0x28,
              ATTR_CONTAINER = 0x2C, ATTR_SIZE = 512;

// _cellSpursAttributeInitialize(attr, revision, sdkVersion, nSpus, spuPriority, ppuPriority, exitIfNoWork)
void _cellSpursAttributeInitialize(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[3]);
    if (!attr) { ctx.r[3] = CELL_SPURS_CORE_ERROR_NULL_POINTER; return; }
    if (attr & 7) { ctx.r[3] = CELL_SPURS_CORE_ERROR_ALIGN; return; }
    std::memset(base + attr, 0, ATTR_SIZE);
    write_be32(base + attr + ATTR_REVISION, u32(ctx.r[4]));
    write_be32(base + attr + ATTR_SDK, u32(ctx.r[5]));
    write_be32(base + attr + ATTR_NSPUS, u32(ctx.r[6]));
    write_be32(base + attr + ATTR_SPU_PRIO, u32(ctx.r[7]));
    write_be32(base + attr + ATTR_PPU_PRIO, u32(ctx.r[8]));
    base[attr + ATTR_EXIT_IF_NO_WORK] = u8(ctx.r[9] & 1);
    ctx.r[3] = CELL_OK;
}

// cellSpursAttributeSetSpuThreadGroupType(attr, type): SYS_SPU_THREAD_GROUP_TYPE_* bits; our SPU workers
// have no group types, the value is only recorded (R2 passes 0x18 = cooperate with system).
void cellSpursAttributeSetSpuThreadGroupType(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[3]), type = u32(ctx.r[4]);
    if (!attr) { ctx.r[3] = CELL_SPURS_CORE_ERROR_NULL_POINTER; return; }
    write_be32(base + attr + ATTR_FLAGS, read_be32(base + attr + ATTR_FLAGS) | (type << 16));
    log(Log::Info, "cellSpursAttributeSetSpuThreadGroupType(%08X, 0x%X)", attr, type);
    ctx.r[3] = CELL_OK;
}

// cellSpursAttributeSetNamePrefix(attr, prefix, size)
void cellSpursAttributeSetNamePrefix(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[3]), prefix = u32(ctx.r[4]), size = u32(ctx.r[5]);
    if (!attr || !prefix) { ctx.r[3] = CELL_SPURS_CORE_ERROR_NULL_POINTER; return; }
    if (size > 15) { ctx.r[3] = CELL_SPURS_CORE_ERROR_INVAL; return; }
    std::memcpy(base + attr + ATTR_PREFIX, base + prefix, size);
    write_be32(base + attr + ATTR_PREFIX_SIZE, size);
    ctx.r[3] = CELL_OK;
}

// cellSpursAttributeSetMemoryContainerForSpuThread(attr, container) / EnableSpuPrintfIfAvailable(attr) /
// EnableSystemWorkload(attr, ...): recorded or ignored, nothing in our worker model depends on them.
void cellSpursAttributeSetMemoryContainerForSpuThread(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[3]);
    if (!attr) { ctx.r[3] = CELL_SPURS_CORE_ERROR_NULL_POINTER; return; }
    write_be32(base + attr + ATTR_CONTAINER, u32(ctx.r[4]));
    ctx.r[3] = CELL_OK;
}
void cellSpursAttributeEnableSpuPrintfIfAvailable(PPUContext& ctx, u8*) { ctx.r[3] = u32(ctx.r[3]) ? CELL_OK : CELL_SPURS_CORE_ERROR_NULL_POINTER; }
void cellSpursAttributeEnableSystemWorkload(PPUContext& ctx, u8*) {
    log(Log::Warn, "cellSpursAttributeEnableSystemWorkload(%08X): system workload not supported, ignored", u32(ctx.r[3]));
    ctx.r[3] = u32(ctx.r[3]) ? CELL_OK : CELL_SPURS_CORE_ERROR_NULL_POINTER;
}

// cellSpursInitializeWithAttribute(spurs, attr) / cellSpursInitializeWithAttribute2(spurs, attr)
void cellSpursInitializeWithAttribute(PPUContext& ctx, u8* base) {
    u32 spurs = u32(ctx.r[3]), attr = u32(ctx.r[4]);
    if (!attr) { ctx.r[3] = CELL_SPURS_CORE_ERROR_NULL_POINTER; return; }
    if (attr & 7) { ctx.r[3] = CELL_SPURS_CORE_ERROR_ALIGN; return; }
    const u32 flags = read_be32(base + attr + ATTR_FLAGS), prefix_size = std::min<u32>(read_be32(base + attr + ATTR_PREFIX_SIZE), 15);
    std::string prefix(reinterpret_cast<const char*>(base + attr + ATTR_PREFIX), prefix_size);
    log(Log::Info, "cellSpursInitializeWithAttribute(%08X): revision %u, sdk %08X, prefix \"%s\", exitIfNoWork %u, flags %08X, container %08X",
        spurs, read_be32(base + attr + ATTR_REVISION), read_be32(base + attr + ATTR_SDK), prefix.c_str(), base[attr + ATTR_EXIT_IF_NO_WORK],
        flags, read_be32(base + attr + ATTR_CONTAINER));
    ctx.r[3] = spurs_initialize(base, spurs, s32(read_be32(base + attr + ATTR_NSPUS)), s32(read_be32(base + attr + ATTR_SPU_PRIO)),
                                s32(read_be32(base + attr + ATTR_PPU_PRIO)));
}

void cellSpursFinalize(PPUContext& ctx, u8*) {
    std::unique_ptr<Spurs> s;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_spurs.find(u32(ctx.r[3]));
        if (it == g_spurs.end()) { ctx.r[3] = CELL_SPURS_CORE_ERROR_SRCH; return; }
        s = std::move(it->second);
        g_spurs.erase(it);
    }
    {
        std::lock_guard<std::mutex> lk(s->m);
        s->exiting = true;
    }
    for (auto& w : s->workers) w->spu->stop_request = true;
    wake(*s);
    for (auto& w : s->workers) w->thread.join();
    if (s->guard.joinable()) s->guard.join();
    spu::set_dma_watch(0, 0, "");
    ctx.r[3] = CELL_OK;
}

// cellSpursGetInfo(spurs, CellSpursInfo*)
void cellSpursGetInfo(PPUContext& ctx, u8* base) {
    Spurs* s = find(u32(ctx.r[3]));
    u32 p = u32(ctx.r[4]);
    if (!p) { ctx.r[3] = CELL_SPURS_CORE_ERROR_NULL_POINTER; return; }
    if (!s) { ctx.r[3] = CELL_SPURS_CORE_ERROR_SRCH; return; }
    std::memset(base + p, 0, 0x110);
    st32(base, p + 0x00, s->nspus);
    st32(base, p + 0x04, u32(s->spu_priority));
    st32(base, p + 0x08, u32(s->ppu_priority));
    st32(base, p + 0x24, s->group_id);  // SPU thread group id
    for (u32 k = 0; k < s->nspus; k++) st32(base, p + 0x28 + 4 * k, s->workers[k]->thread_id);
    std::memcpy(base + p + 0x50, "rfomspurs", 9);
    st32(base, p + 0x60, 9);
    ctx.r[3] = CELL_OK;
}

// sys_spu_thread_write_snr(thread id, s32 number, u32 value) (syscall 184): writes a signal
// notification register of an SPU thread. SPURS workers are the only SPU threads here; R3 sends each
// SPU of its igPm instance its index this way (thread ids from cellSpursGetInfo).
void sys_spu_thread_write_snr(PPUContext& ctx, u8*) {
    u32 id = u32(ctx.r[3]), value = u32(ctx.r[5]);
    s32 number = s32(ctx.r[4]);
    if (number != 0 && number != 1) { ctx.r[3] = CELL_EINVAL; return; }
    spu::SPUContext* c = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        for (auto& [a, s] : g_spurs)
            for (auto& w : s->workers)
                if (w->thread_id == id) c = w->spu.get();
    }
    if (!c) c = spu_thread_context(id);  // SPU thread groups (Heavenly Sword)
    if (!c) { ctx.r[3] = CELL_ESRCH; return; }
    spu::write_snr(*c, u32(number), value);
    log(Log::Info, "sys_spu_thread_write_snr(%08X, %d, %08X)", id, number, value);
    ctx.r[3] = CELL_OK;
}

// cellSpursAttachLv2EventQueue(spurs, queue, u8* port, isDynamic)
void cellSpursAttachLv2EventQueue(PPUContext& ctx, u8* base) {
    Spurs* s = find(u32(ctx.r[3]));
    u32 queue = u32(ctx.r[4]), pport = u32(ctx.r[5]);
    bool dynamic = ctx.r[6] != 0;
    if (!pport) { ctx.r[3] = CELL_SPURS_CORE_ERROR_NULL_POINTER; return; }
    if (!s) { ctx.r[3] = CELL_SPURS_CORE_ERROR_SRCH; return; }
    if (!event_queue_exists(queue)) { ctx.r[3] = CELL_SPURS_CORE_ERROR_INVAL; return; }
    std::lock_guard<std::mutex> lk(s->m);
    u8 port = ld8(base, pport);
    if (dynamic) {
        port = 0xFF;
        for (u8 p = 0x10; p < 0x40; p++)
            if (!s->ports.count(p)) { port = p; break; }
        if (port == 0xFF) { ctx.r[3] = CELL_SPURS_CORE_ERROR_BUSY; return; }
    } else if (port > 0x3F) {
        ctx.r[3] = CELL_SPURS_CORE_ERROR_INVAL;
        return;
    }
    if (s->ports.count(port)) { ctx.r[3] = CELL_SPURS_CORE_ERROR_BUSY; return; }
    s->ports[port] = queue;
    st8(base, pport, port);
    log(Log::Info, "cellSpursAttachLv2EventQueue: port %u -> queue %08X", port, queue);
    ctx.r[3] = CELL_OK;
}

void cellSpursDetachLv2EventQueue(PPUContext& ctx, u8*) {
    Spurs* s = find(u32(ctx.r[3]));
    if (!s) { ctx.r[3] = CELL_SPURS_CORE_ERROR_SRCH; return; }
    std::lock_guard<std::mutex> lk(s->m);
    ctx.r[3] = s->ports.erase(u8(ctx.r[4])) ? CELL_OK : CELL_SPURS_CORE_ERROR_SRCH;
}

// Job-chain policy module patch (2026-10-25, game data patched in memory, never on disk;
// `RFOM_PM_CACHE_PATCH=0` off). The PM claims a job with a getllar of the list's header line into
// LS 0x80 but reads the entry (ready flag + descriptor EA) from its own copy of the entry's line
// at LS 0xD00, refreshed by a GET (LS 0x2318..0x2338) only when that line's address differs from
// the cached one (LS 0x1490; cleared only on the "no job" path). After a claim the cache stays
// valid, so a worker that finished its job and polls again after the PPU reset and refilled the
// list reads the fresh header (B = 0 or 1) with the PREVIOUS phase's entries: entry[B] is ready,
// it claims that ticket and runs the old descriptor while the PPU rebuilds its record (the
// physics stalls of 2026-10-25; fx2: sim list A 2 B 2, slot 0 held, entry 0 zero, entry 1 the
// real job). On the Cell the poll follows the slot release within nanoseconds, before the PPU
// can reset; here the worker thread can be descheduled in between. The patch turns the
// `brnz $59, 0x233C` at LS 0x2314 (skip the refresh) into a nop, so every claim re-reads the
// entry line. It fixed the stall (4 of 4 repro runs clean) but the changed word makes the
// recompiled block 0x22B8 fail verification, so the claim path runs on the interpreter and the
// game dropped to 15-30 fps: OFF by default (`RFOM_PM_CACHE_PATCH=1`); the default fix is
// job_list_reset_hook clearing the cache address in every worker's LS at each list reset.
void patch_job_chain_pm(u8* base, u32 pm, u32 size) {
    static const bool on = [] { const char* e = std::getenv("RFOM_PM_CACHE_PATCH"); return e && *e == '1'; }();
    if (!on || size != 0x2B80 || !mem::is_committed(pm + size - 1)) return;
    const u32 at = pm + (0x2314 - kPmBase), w = read_be32(base + at);
    if (w == 0x40200000) return;  // already patched
    if (w != 0x2100053B) {
        log(Log::Warn, "spurs: policy module %08X: unexpected word %08X at +0x%X, cache patch not applied", pm, w, at - pm);
        return;
    }
    write_be32(base + at, 0x40200000);  // nop
    log(Log::Info, "spurs: policy module %08X patched: the job claim always re-reads the list entries (LS 0x2314)", pm);
}

// The workload registration shared by cellSpursAddWorkload and cellSpursAddWorkloadWithAttribute.
// prio = guest address of the 8 per-SPU priorities.
u32 add_workload(u8* base, Spurs* s, u32 pwid, u32 pm, u32 size, u64 data, u32 prio, u32 minc, u32 maxc, const char* name) {
    if (!pwid || !pm || !prio) return CELL_SPURS_POLICY_MODULE_ERROR_NULL_POINTER;
    if (!s) return CELL_SPURS_POLICY_MODULE_ERROR_SRCH;
    if (pm & 15) return CELL_SPURS_POLICY_MODULE_ERROR_ALIGN;
    if (minc == 0 || !size) return CELL_SPURS_POLICY_MODULE_ERROR_INVAL;
    patch_job_chain_pm(base, pm, size);
    std::lock_guard<std::mutex> lk(s->m);
    spu::LineLock ll(s->addr);
    u8* sp = base + s->addr;
    u32 wid = 0;
    while (wid < kMaxWorkloads && sp[SP_STATE1 + wid] != WKL_NONE) wid++;
    if (wid == kMaxWorkloads) return CELL_SPURS_POLICY_MODULE_ERROR_AGAIN;
    u32 wi = info(*s, wid);
    std::memset(base + wi, 0, 0x20);
    write_be64(base + wi, pm);
    write_be64(base + wi + 8, data);
    write_be32(base + wi + 0x10, size);
    base[wi + 0x14] = s->next_unique++;
    std::memcpy(base + wi + 0x18, base + prio, 8);
    sp[SP_READY_COUNT + wid] = 0;
    sp[SP_IDLE_OR_READY2 + wid] = 0;
    sp[SP_CUR_CONTENTION + wid] = 0;
    sp[SP_MIN_CONTENTION + wid] = u8(minc);
    // (RFOM_SPURS_SPUS: a workload allowed on all of the game's SPUs is allowed on all of ours)
    if (s->game_nspus && s->nspus > s->game_nspus && maxc == s->game_nspus) maxc = s->nspus;
    sp[SP_MAX_CONTENTION + wid] = u8(std::min<u32>(maxc, s->nspus) & 0xF);
    sp[SP_STATE1 + wid] = WKL_RUNNABLE;
    write_be32(sp + SP_ENABLED, read_be32(sp + SP_ENABLED) | (0x80000000u >> wid));
    s->disabled[wid] = false;
    st32(base, pwid, wid);
    // (the first 64, then every 1,000th: Dead Space Extraction's sound thread creates and joins a taskset every 10 ms,
    // three log lines each, 280 lines a second from a thread on the audio path)
    static std::atomic<u64> added{0};
    if (const u64 nth = added.fetch_add(1); nth < 64 || nth % 1000 == 0)
    log(Log::Info, "cellSpursAddWorkload: wid %u%s%s, policy module %08X+0x%X, data %llX, contention %u..%u, priority %02X%02X%02X%02X%02X%02X%02X%02X",
        wid, name ? " " : "", name ? name : "", pm, size, (unsigned long long)data, minc, maxc, base[prio], base[prio + 1], base[prio + 2],
        base[prio + 3], base[prio + 4], base[prio + 5], base[prio + 6], base[prio + 7]);
    return CELL_OK;
}

// cellSpursAddWorkload(spurs, u32* wid, pm, size, u64 data, const u8 priority[8], minContention, maxContention)
void cellSpursAddWorkload(PPUContext& ctx, u8* base) {
    ctx.r[3] = add_workload(base, find(u32(ctx.r[3])), u32(ctx.r[4]), u32(ctx.r[5]), u32(ctx.r[6]), ctx.r[7], u32(ctx.r[8]),
                            u32(ctx.r[9]), u32(ctx.r[10]), nullptr);
}

// CellSpursWorkloadAttribute (512 bytes): +0 revision, +4 sdkVersion, +8 pm, +C size, +10 data (u64),
// +18 priority[8], +20 minContention, +24 maxContention, +28 nameClass, +2C nameInstance, +30 hook, +34 hookArg.
constexpr u32 WATTR_REVISION = 0x0, WATTR_SDK = 0x4, WATTR_PM = 0x8, WATTR_SIZE = 0xC, WATTR_DATA = 0x10, WATTR_PRIORITY = 0x18,
              WATTR_MIN_CONTENTION = 0x20, WATTR_MAX_CONTENTION = 0x24, WATTR_NAME_CLASS = 0x28, WATTR_NAME_INSTANCE = 0x2C,
              WATTR_HOOK = 0x30, WATTR_HOOK_ARG = 0x34, WATTR_BYTES = 512;

// _cellSpursWorkloadAttributeInitialize(attr, revision, sdkVersion, pm, size, u64 data, const u8 priority[8],
//                                       minContention, maxContention)
void _cellSpursWorkloadAttributeInitialize(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[3]), pm = u32(ctx.r[6]), size = u32(ctx.r[7]), prio = u32(ctx.r[9]);
    if (!attr || !pm || !prio) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_NULL_POINTER; return; }
    if ((attr & 7) || (pm & 15)) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_ALIGN; return; }
    if (!size || u32(ctx.r[10]) == 0) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_INVAL; return; }
    std::memset(base + attr, 0, WATTR_BYTES);
    write_be32(base + attr + WATTR_REVISION, u32(ctx.r[4]));
    write_be32(base + attr + WATTR_SDK, u32(ctx.r[5]));
    write_be32(base + attr + WATTR_PM, pm);
    write_be32(base + attr + WATTR_SIZE, size);
    write_be64(base + attr + WATTR_DATA, ctx.r[8]);
    std::memcpy(base + attr + WATTR_PRIORITY, base + prio, 8);
    write_be32(base + attr + WATTR_MIN_CONTENTION, u32(ctx.r[10]));
    // maxContention is the 9th argument: on the caller's stack at r1 + 0x70 (64-bit slot)
    write_be32(base + attr + WATTR_MAX_CONTENTION, u32(read_be64(base + u32(ctx.r[1]) + 0x70)));
    ctx.r[3] = CELL_OK;
}

// cellSpursWorkloadAttributeSetName(attr, nameClass, nameInstance)
void cellSpursWorkloadAttributeSetName(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[3]);
    if (!attr) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_NULL_POINTER; return; }
    write_be32(base + attr + WATTR_NAME_CLASS, u32(ctx.r[4]));
    write_be32(base + attr + WATTR_NAME_INSTANCE, u32(ctx.r[5]));
    ctx.r[3] = CELL_OK;
}

// cellSpursWorkloadAttributeSetShutdownCompletionEventHook(attr, hook, arg)
void cellSpursWorkloadAttributeSetShutdownCompletionEventHook(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[3]);
    if (!attr || !ctx.r[4]) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_NULL_POINTER; return; }
    write_be32(base + attr + WATTR_HOOK, u32(ctx.r[4]));
    write_be32(base + attr + WATTR_HOOK_ARG, u32(ctx.r[5]));
    log(Log::Warn, "cellSpursWorkloadAttributeSetShutdownCompletionEventHook(%08X): hook %08X recorded but never called", attr, u32(ctx.r[4]));
    ctx.r[3] = CELL_OK;
}

std::string guest_cstr(const u8* base, u32 addr, size_t max = 64) {
    std::string s;
    for (size_t i = 0; addr && i < max && base[addr + i]; i++) s += char(base[addr + i]);
    return s;
}

// cellSpursAddWorkloadWithAttribute(spurs, u32* wid, const attr)
void cellSpursAddWorkloadWithAttribute(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[5]);
    if (!attr) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_NULL_POINTER; return; }
    if (attr & 7) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_ALIGN; return; }
    std::string name = guest_cstr(base, read_be32(base + attr + WATTR_NAME_CLASS)) + "/" + guest_cstr(base, read_be32(base + attr + WATTR_NAME_INSTANCE));
    Spurs* s = find(u32(ctx.r[3]));
    u32 pwid = u32(ctx.r[4]);
    ctx.r[3] = add_workload(base, s, pwid, read_be32(base + attr + WATTR_PM), read_be32(base + attr + WATTR_SIZE),
                            read_be64(base + attr + WATTR_DATA), attr + WATTR_PRIORITY, read_be32(base + attr + WATTR_MIN_CONTENTION),
                            read_be32(base + attr + WATTR_MAX_CONTENTION), name.c_str());
    if (ctx.r[3] == CELL_OK && s) {
        u32 wid = read_be32(base + pwid);
        std::lock_guard<std::mutex> lk(s->m);
        s->wkl_name_class[wid] = read_be32(base + attr + WATTR_NAME_CLASS);
        s->wkl_name_instance[wid] = read_be32(base + attr + WATTR_NAME_INSTANCE);
    }
}

// cellSpursReadyCountStore(spurs, wid, value)
void cellSpursReadyCountStore(PPUContext& ctx, u8* base) {
    Spurs* s = find(u32(ctx.r[3]));
    u32 wid = u32(ctx.r[4]), v = u32(ctx.r[5]);
    if (!s) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_SRCH; return; }
    if (wid >= kMaxWorkloads || v > 0xFF) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_INVAL; return; }
    // A store of the value the count already holds, with no SPU-side write to the CellSpurs line since the idle
    // workers last looked (their select saw this state), changes nothing they could act on, so it wakes nobody
    // (2026-11-05; RFOM_SPURS_WAKE_SAME=1 wakes as before). Heavenly Sword stores 5 once per job it adds, ~7,000
    // times a second in the battles, and every notify_all woke up to six idle workers through the kernel (~4 % of
    // the main thread, on the critical path between job phases). The SPU side's own stores (the job manager's
    // "parked" 0 and the list's count after a claim, PM LS 0x34C8 via putllc) bump the line version, so a byte an
    // SPU wrote after the last idle select still wakes them, as the PPU's store did by accident before.
    static const bool wake_same = [] { const char* e = std::getenv("RFOM_SPURS_WAKE_SAME"); return e && *e == '1'; }();
    bool changed;
    {
        std::lock_guard<std::mutex> lk(s->m);
        spu::LineLock ll(s->addr);
        if (base[s->addr + SP_STATE1 + wid] != WKL_RUNNABLE) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_STAT; return; }
        changed = base[s->addr + SP_READY_COUNT + wid] != u8(v) || spu::line_write_version(s->addr) != s->idle_line_version;
        base[s->addr + SP_READY_COUNT + wid] = u8(v);
        s->ppu_ready[wid] = u8(v);
        if (s->ready_logs++ < 32) log(Log::Info, "cellSpursReadyCountStore(wid %u, %u)", wid, v);
    }
    s->ready_stores.fetch_add(1, std::memory_order_relaxed);
    if (!changed) s->ready_same.fetch_add(1, std::memory_order_relaxed);
    if (RFOM_UNLIKELY(spu::jobtrace_on())) spu::jobtrace(3, s->addr, wid, v);
    strace::ev('r', nullptr, wid, v | (changed ? 0x100u : 0u));
    if (changed || wake_same) wake(*s);
    ctx.r[3] = CELL_OK;
}

// cellSpursRequestIdleSpu(spurs, wid, count)
void cellSpursRequestIdleSpu(PPUContext& ctx, u8* base) {
    Spurs* s = find(u32(ctx.r[3]));
    u32 wid = u32(ctx.r[4]), n = u32(ctx.r[5]);
    if (!s) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_SRCH; return; }
    if (wid >= kMaxWorkloads) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_INVAL; return; }
    {
        std::lock_guard<std::mutex> lk(s->m);
        spu::LineLock ll(s->addr);
        base[s->addr + SP_IDLE_OR_READY2 + wid] = u8(std::min<u32>(n, 0xFF));
    }
    wake(*s);
    ctx.r[3] = CELL_OK;
}

// cellSpursSetPriorities(spurs, wid, const u8 priorities[8])
void cellSpursSetPriorities(PPUContext& ctx, u8* base) {
    Spurs* s = find(u32(ctx.r[3]));
    u32 wid = u32(ctx.r[4]), p = u32(ctx.r[5]);
    if (!s) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_SRCH; return; }
    if (wid >= kMaxWorkloads || !p) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_INVAL; return; }
    std::lock_guard<std::mutex> lk(s->m);
    std::memcpy(base + info(*s, wid) + 0x18, base + p, 8);
    wake(*s);
    ctx.r[3] = CELL_OK;
}

// cellSpursSetExceptionEventHandler(spurs, wid, handler, arg): recorded; SPU faults are logged.
void cellSpursSetExceptionEventHandler(PPUContext& ctx, u8*) {
    Spurs* s = find(u32(ctx.r[3]));
    if (!s) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_SRCH; return; }
    std::lock_guard<std::mutex> lk(s->m);
    s->exception_handler = u32(ctx.r[5]);
    s->exception_arg = u32(ctx.r[6]);
    ctx.r[3] = CELL_OK;
}

// cellSpursSetGlobalExceptionEventHandler(spurs, eaHandler, arg): called on SPU exceptions in any
// workload; SPU faults here stop with a report instead, so the handler is only logged.
void cellSpursSetGlobalExceptionEventHandler(PPUContext& ctx, u8*) {
    Spurs* s = find(u32(ctx.r[3]));
    if (!s) { ctx.r[3] = CELL_SPURS_CORE_ERROR_SRCH; return; }
    log(Log::Info, "cellSpursSetGlobalExceptionEventHandler(%08X): handler %08X, arg %08X (not called: SPU faults stop)",
        s->addr, u32(ctx.r[4]), u32(ctx.r[5]));
    ctx.r[3] = CELL_OK;
}

// cellSpursWakeUp(spurs): wakes the instance's idle SPUs so they look for work again.
void cellSpursWakeUp(PPUContext& ctx, u8*) {
    Spurs* s = find(u32(ctx.r[3]));
    if (!s) { ctx.r[3] = CELL_SPURS_CORE_ERROR_SRCH; return; }
    wake(*s);
    ctx.r[3] = CELL_OK;
}

u8 contention(Spurs& s, u32 wid) { return B()[s.addr + SP_CUR_CONTENTION + wid] & 0xF; }

void cellSpursShutdownWorkload(PPUContext& ctx, u8* base) {
    Spurs* s = find(u32(ctx.r[3]));
    u32 wid = u32(ctx.r[4]);
    if (!s) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_SRCH; return; }
    if (wid >= kMaxWorkloads) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_INVAL; return; }
    std::lock_guard<std::mutex> lk(s->m);
    spu::LineLock ll(s->addr);
    u8& st = base[s->addr + SP_STATE1 + wid];
    if (st != WKL_RUNNABLE) { ctx.r[3] = st == WKL_NONE ? CELL_SPURS_POLICY_MODULE_ERROR_SRCH : CELL_SPURS_POLICY_MODULE_ERROR_STAT; return; }
    st = contention(*s, wid) ? WKL_SHUTTING_DOWN : WKL_REMOVABLE;
    ctx.r[3] = CELL_OK;
}

void cellSpursWaitForWorkloadShutdown(PPUContext& ctx, u8* base) {
    Spurs* s = find(u32(ctx.r[3]));
    u32 wid = u32(ctx.r[4]);
    if (!s) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_SRCH; return; }
    if (wid >= kMaxWorkloads) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_INVAL; return; }
    ppu_thread_will_block();
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(s->m);
            spu::LineLock ll(s->addr);
            u8& st = base[s->addr + SP_STATE1 + wid];
            if (st == WKL_NONE || st == WKL_RUNNABLE) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_STAT; return; }
            if (!contention(*s, wid)) { st = WKL_REMOVABLE; break; }
        }
        precise_sleep_for(std::chrono::microseconds(100));
    }
    ctx.r[3] = CELL_OK;
}

void cellSpursRemoveWorkload(PPUContext& ctx, u8* base) {
    Spurs* s = find(u32(ctx.r[3]));
    u32 wid = u32(ctx.r[4]);
    if (!s) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_SRCH; return; }
    if (wid >= kMaxWorkloads) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_INVAL; return; }
    std::lock_guard<std::mutex> lk(s->m);
    spu::LineLock ll(s->addr);
    u8* sp = base + s->addr;
    if (sp[SP_STATE1 + wid] != WKL_REMOVABLE) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_STAT; return; }
    sp[SP_STATE1 + wid] = WKL_NONE;
    write_be32(sp + SP_ENABLED, read_be32(sp + SP_ENABLED) & ~(0x80000000u >> wid));
    ctx.r[3] = CELL_OK;
}

// Collision job descriptor guard (game.self patch, 2026-10-25, stall rec35 = gamedata/captures/
// stall35). The physics collision jobs are built by sub_001C24A8 (three per frame from the caller
// at 0x001B2D78..0x001B2DE8): sub_00528344 starts a descriptor at the builder's cursor (builder
// object [r30-32752], r30 = [r2-31208]) and the class / input calls fill it in place; the cursor
// starts over every frame, so a frame's first job overwrites the previous frame's first
// descriptor (0x10321F80). The job list ([[r30-32764]+4] = 0x10325000: +0x10 pushed count A,
// +0x12 claim cursor B, +0x14 six SPU slots = oldest ticket each SPU holds) still had that job in
// flight on spurs2 (slot 0) when the next frame rebuilt it: the PM read the half-built
// descriptor (class 2 count 0, class-2 inputs) and could never place the inputs — frames
// stopped, "Physics SPU Collision Timed Out!" every 2 s. On the Cell the SPU copies the
// descriptor microseconds after the push; here a worker can be late. Hooked at the builder's
// entry: before the frame's first job ([[r30-32760]] = 0 jobs so far) wait until the list is
// idle (min(B, slots) >= A), at most 2 s, and log each wait.
// True while a SPURS worker runs a job of the workload whose data is `list` (the job-chain PM's
// running set at LS 0x12E0 is 0..2; 0xFFFF when no job runs). The ticket alone is not enough:
// a job may call the PM's early-completion service (LS 0x1640: outputs written, ticket released,
// next job claimed) and go on running its tail, which still reads main memory (stall repro fp2,
// gamedata/captures/spu_ls/fp2: every SPU slot FFFF while spurs1 ran job 0x10321F80's item loop;
// the PPU had moved on and rewritten the physics scratch, the job read float data as item
// pointers and wrote over the PM's code).
bool job_active_for_list(u32 list) {
    std::lock_guard<std::mutex> lk(g_mutex);
    for (auto& [addr, s] : g_spurs)
        for (auto& w : s->workers) {
            const int wid = w->running_wid.load(std::memory_order_acquire);
            if (wid < 0 || w->pm_size != 0x2B80) continue;
            if (u32(read_be64(B() + info(*s, u32(wid)) + 8)) != list) continue;
            if (read_be32(w->spu->ls + 0x12E0) < 3) return true;
        }
    return false;
}

// True while a SPURS worker of `list`'s workload is between claiming a job and starting it, i.e.
// still copying that job's inputs (the PM's loading set at LS 0x12D0 is 0..2).
bool job_loading_for_list(u32 list) {
    std::lock_guard<std::mutex> lk(g_mutex);
    for (auto& [addr, s] : g_spurs)
        for (auto& w : s->workers) {
            const int wid = w->running_wid.load(std::memory_order_acquire);
            if (wid < 0 || w->pm_size != 0x2B80) continue;
            if (u32(read_be64(B() + info(*s, u32(wid)) + 8)) != list) continue;
            if (read_be32(w->spu->ls + 0x12D0) < 3) return true;
        }
    return false;
}

constexpr u32 kCollList = 0x10325000, kSimList = 0x10328E00;

// True while a SPURS worker of `list`'s workload has a job anywhere between claiming it and
// finishing it: PM state (LS 0x12A0) past "claim", or a loading / running set.
bool pm_busy_for_list(u32 list, u32* state = nullptr, u32* loading = nullptr, u32* running = nullptr) {
    std::lock_guard<std::mutex> lk(g_mutex);
    for (auto& [addr, s] : g_spurs)
        for (auto& w : s->workers) {
            const int wid = w->running_wid.load(std::memory_order_acquire);
            if (wid < 0 || w->pm_size != 0x2B80) continue;
            if (u32(read_be64(B() + info(*s, u32(wid)) + 8)) != list) continue;
            const u32 st = read_be32(w->spu->ls + 0x12A0), ld = read_be32(w->spu->ls + 0x12D0), rn = read_be32(w->spu->ls + 0x12E0);
            if (st != 0 || ld < 3 || rn < 3) {
                if (state) *state = st, *loading = ld, *running = rn;
                return true;
            }
        }
    return false;
}

// The game's done check jq_IsJobDone(handle, ticket) at 0x005290DC: ticket <= min(claim cursor B,
// the six SPU slots). Repros lr2 / zd2 (2026-10-25): a phys_coll job copied its record after the
// PPU had passed the collision wait and written the solver packets over the arena (record copy =
// memory at 0x400FB480 = the middle of solver packet 0; the job list then said A = 2, B = 2, the
// worker's slot = 1 again). So "done" was seen while the job was claimed but no slot showed it.
// For the physics lists, when the check is about to say done but a policy module of that list
// still has a job between claim and finish, wait (max 2 s, logged with the PM state).
void job_done_check_hook(PPUContext& ctx, u8* base) {
    static const bool on = [] { const char* e = std::getenv("RFOM_JOB_DONE_GUARD"); return !e || std::strcmp(e, "0") != 0; }();
    if (!on) return;
    const u32 handle = u32(ctx.r[3]), ticket = u32(ctx.r[4]) & 0xFFFF;
    if (!mem::is_committed(handle + 4)) return;
    const u32 list = ld32(base, handle + 4);
    if (list != kCollList && list != kSimList) return;
    if (!mem::is_committed(list + 0x20)) return;
    auto done = [&] {
        u16 d = ld16(base, list + 0x12);
        for (u32 i = 0; i < 6; i++) d = std::min<u16>(d, ld16(base, list + 0x14 + 2 * i));
        return ticket <= d;
    };
    u32 st = 0, ld = 0, rn = 0;
    if (!done() || !pm_busy_for_list(list, &st, &ld, &rn)) return;
    const u32 ab = ld32(base, list + 0x10), s01 = ld32(base, list + 0x14);
    const auto t0 = std::chrono::steady_clock::now();
    while (pm_busy_for_list(list) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2)) precise_sleep_for(std::chrono::microseconds(50));
    static std::atomic<u64> waits{0};
    const u64 n = ++waits;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (n <= 30 || (n & (n - 1)) == 0 || ms >= 2000)
        log(ms >= 2000 ? Log::Warn : Log::Info,
            "spurs: job list %08X ticket %u looked done while a policy module still had a job (state %X loading %X running %X; A/B %08X slots %08X): "
            "waited %.2f ms%s (%llu so far)",
            list, ticket, st, ld, rn, ab, s01, ms, ms >= 2000 ? " — gave up" : "", (unsigned long long)n);
}

// Waits (max 2 s) until the collision job list has nothing in flight; `where` names the hook.
void wait_collision_list_idle(PPUContext& ctx, u8* base, bool first_build_only, const char* where) {
    const u32 r30 = ld32(base, u32(ctx.r[2]) - 31208);
    if (!mem::is_committed(r30 - 32764) || !mem::is_committed(r30 - 32760)) return;
    const u32 count_p = ld32(base, r30 - 32760), handle = ld32(base, r30 - 32764);
    if (!mem::is_committed(count_p) || !mem::is_committed(handle + 4)) return;
    if (first_build_only && ld32(base, count_p) != 0) return;
    const u32 list = ld32(base, handle + 4);
    if (!mem::is_committed(list) || !mem::is_committed(list + 0x20)) return;
    auto in_flight = [&] {
        const u16 a = ld16(base, list + 0x10);
        u16 done = ld16(base, list + 0x12);
        for (u32 i = 0; i < 6; i++) done = std::min<u16>(done, ld16(base, list + 0x14 + 2 * i));
        return done < a || job_active_for_list(list);
    };
    if (!in_flight()) return;
    const auto t0 = std::chrono::steady_clock::now();
    while (in_flight() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2))
        precise_sleep_for(std::chrono::microseconds(100));
    static std::atomic<u64> waits{0};
    const u64 n = ++waits;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (n <= 20 || (n & (n - 1)) == 0 || ms >= 2000)
        log(ms >= 2000 ? Log::Warn : Log::Info, "spurs: collision job list %08X still busy %s: waited %.2f ms%s (%llu waits so far)",
            list, where, ms, ms >= 2000 ? " — gave up" : "", (unsigned long long)n);
}

// Waits (max 2 s, logged) until job list `list` has no pushed-but-unfinished ticket and no SPURS
// worker running one of its jobs.
void wait_list_idle(u8* base, u32 list, const char* where) {
    if (!mem::is_committed(list) || !mem::is_committed(list + 0x20) || read_be32(base + list) != 0x10176E80) return;
    auto in_flight = [&] {
        const u16 a = ld16(base, list + 0x10);
        u16 done = ld16(base, list + 0x12);
        for (u32 i = 0; i < 6; i++) done = std::min<u16>(done, ld16(base, list + 0x14 + 2 * i));
        return done < a || job_active_for_list(list);
    };
    if (!in_flight()) return;
    const auto t0 = std::chrono::steady_clock::now();
    while (in_flight() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2)) precise_sleep_for(std::chrono::microseconds(50));
    static std::atomic<u64> waits{0};
    const u64 n = ++waits;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (n <= 20 || (n & (n - 1)) == 0 || ms >= 2000)
        log(ms >= 2000 ? Log::Warn : Log::Info, "spurs: physics job list %08X busy %s: waited %.2f ms%s (%llu waits so far)", list, where, ms,
            ms >= 2000 ? " — gave up" : "", (unsigned long long)n);
}

// The physics phases share arena A (REA agent, docs/PHYSICS_JOBS.md: collision records and
// simulation packets both start at the arena with the same cursor / table, 0x10321D00..), per
// substep: collision push all + wait all (sub_001B2998), simulation push all + wait all
// (sub_001B2488); a frame can run several substeps. A phase may only start writing the arena
// once the other phase's jobs are really done (repro sz1/sz2: phys_sim jobs read float data as
// their packet header). Simulation phase: the packet writer sub_001C7450's entry.
void phys_sim_packet_hook(PPUContext&, u8* base) { wait_list_idle(base, kCollList, "when a simulation packet was written"); }

// Record check (diagnostic, 2026-10-25): a copy of every collision record (r3 of sub_001C24A8:
// +0 total size, +4 prim array offset 0x20) at its push, compared when the phase's wait returns
// (collision_wait_exit_hook). A record that changed while its job could read it names the
// overwritten offsets; a record already inconsistent at the push points at the PPU side.
struct RecordCopy { u32 ea = 0, frame = 0; std::vector<u8> bytes; };
std::mutex g_record_mutex;
std::vector<RecordCopy> g_records;
std::atomic<u32> g_record_frame{0};

bool record_check_enabled() {
    static const bool on = [] { const char* e = std::getenv("RFOM_PHYS_RECORD_CHECK"); return e && *e == '1'; }();
    return on;
}

void record_push(u8* base, u32 rec) {
    if (!record_check_enabled() || !mem::is_committed(rec) || !mem::is_committed(rec + 0x20)) return;
    const u32 size = ld32(base, rec), prims = ld32(base, rec + 4), after_prims = ld32(base, rec + 0x10), after_self = ld32(base, rec + 0x14);
    static std::atomic<u64> odd{0};
    if (size < 0x20 || size > 0x10000 || prims != 0x20 || after_prims > size || after_self > size || after_prims > after_self) {
        const u64 n = ++odd;
        if (n <= 20 || (n & (n - 1)) == 0)
            log(Log::Warn, "spurs: collision record %08X inconsistent at its push: size 0x%X prims at 0x%X, after prims 0x%X, after self 0x%X (%llu so far)", rec, size,
                prims, after_prims, after_self, (unsigned long long)n);
        if (size < 0x20 || size > 0x10000) return;
    }
    if (!mem::is_committed(rec + size - 1)) return;
    RecordCopy c;
    c.ea = rec, c.frame = g_record_frame.load();
    c.bytes.assign(base + rec, base + rec + size);
    std::lock_guard<std::mutex> lk(g_record_mutex);
    if (g_records.size() < 512) g_records.push_back(std::move(c));
}

void record_check(u8* base) {
    if (!record_check_enabled()) return;
    std::vector<RecordCopy> recs;
    {
        std::lock_guard<std::mutex> lk(g_record_mutex);
        recs.swap(g_records);
    }
    g_record_frame.fetch_add(1);
    static std::atomic<u64> changed{0}, checked{0};
    for (auto& r : recs) {
        ++checked;
        const u8* now = base + r.ea;
        u32 first = ~0u, last = 0, diff = 0;
        for (u32 i = 0; i < r.bytes.size(); i++)
            if (now[i] != r.bytes[i]) { first = std::min(first, i); last = i; diff++; }
        if (!diff) continue;
        const u64 n = ++changed;
        if (n <= 30 || (n & (n - 1)) == 0) {
            const u32 o = first & ~3u;
            log(Log::Warn, "spurs: collision record %08X (size 0x%X) changed while its job ran: %u bytes in +0x%X..+0x%X, at +0x%X %08X -> %08X (%llu of %llu records)",
                r.ea, u32(r.bytes.size()), diff, first, last, o, read_be32(r.bytes.data() + o), read_be32(now + o), (unsigned long long)n,
                (unsigned long long)checked.load());
        }
    }
}

// Cheap push / phase checks (diagnostic, always on, logged only on a mismatch): at each push the
// job list's pushed count A must equal the phase's own push count ([[r30-32760]]) and B <= A; a
// record's size word (+0, which sets the job's input size, rounded up to 1 KB) must not change
// before the phase's wait returns (repro l31fix: descriptor 1 KB, record 0x800 bytes).
std::mutex g_size_mutex;
std::vector<std::pair<u32, u32>> g_record_sizes;

// Ring of the last job-list events on the PPU side (reset / push / wait-return), dumped with a
// push-count mismatch: thread id, phase count, A/B and the first two slots.
struct ListEvent { char kind; u32 thread, n, ab, slots, extra; u64 t; };
std::mutex g_ev_mutex;
std::array<ListEvent, 24> g_events{};
u32 g_ev_next = 0;
void list_event(char kind, PPUContext& ctx, u8* base, u32 list, u32 n, u32 extra) {
    std::lock_guard<std::mutex> lk(g_ev_mutex);
    g_events[g_ev_next++ % g_events.size()] = {kind, ctx.thread_id, n, ld32(base, list + 0x10), ld32(base, list + 0x14), extra,
                                               u64(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count())};
}
void dump_list_events() {
    std::lock_guard<std::mutex> lk(g_ev_mutex);
    const u64 t0 = g_events[(g_ev_next + g_events.size() - 1) % g_events.size()].t;
    for (u32 i = 0; i < g_events.size(); i++) {
        const ListEvent& e = g_events[(g_ev_next + i) % g_events.size()];
        if (!e.kind) continue;
        log(Log::Warn, "  %c thread %08X n %u A/B %08X slots %08X %08X  %+lld us", e.kind, e.thread, e.n, e.ab, e.slots, e.extra, (long long)(e.t - t0));
    }
    spu::dump_line_watch();  // RFOM_LINE_WATCH=10325000:40: the SPU atomics / PPU stwcx on the list header
}

// The reset's return (blr at 0x0052A5F0): the list after the game's own stores.
void job_list_reset_exit_hook(PPUContext& ctx, u8* base) {
    const u32 handle = u32(ctx.r[3]);
    if (!mem::is_committed(handle + 4)) return;
    const u32 list = ld32(base, handle + 4);
    if ((list == kCollList || list == kSimList) && mem::is_committed(list + 0x20)) list_event(list == kCollList ? 'r' : 'q', ctx, base, list, 0, 0);
}
void fault_extra() { dump_list_events(); }

void push_counts_check(PPUContext& ctx, u8* base, u32 rec) {
    const u32 r30 = ld32(base, u32(ctx.r[2]) - 31208);
    if (!mem::is_committed(r30 - 32764) || !mem::is_committed(r30 - 32760)) return;
    const u32 count_p = ld32(base, r30 - 32760), handle = ld32(base, r30 - 32764);
    if (!mem::is_committed(count_p) || !mem::is_committed(handle + 4)) return;
    const u32 list = ld32(base, handle + 4);
    if (!mem::is_committed(list + 0x20)) return;
    const u32 n = ld32(base, count_p), a = ld16(base, list + 0x10), b = ld16(base, list + 0x12);
    list_event('P', ctx, base, list, n, rec);
    static std::atomic<u64> odd{0};
    if (a != n || b > a) {
        const u64 k = ++odd;
        if (k <= 30 || (k & (k - 1)) == 0) {
            log(Log::Warn, "spurs: collision push %u of this phase found job list A %u B %u slots %08X %08X %08X (record %08X, thread %08X; %llu so far)", n, a, b,
                ld32(base, list + 0x14), ld32(base, list + 0x18), ld32(base, list + 0x1C), rec, ctx.thread_id, (unsigned long long)k);
            for (u32 i = 0; i < std::max(a, n) + 1 && i < 8; i++)
                log(Log::Warn, "  entry %u: %08X %08X", i, ld32(base, list + 0x20 + 8 * i), ld32(base, list + 0x24 + 8 * i));
            dump_list_events();
        }
    }
    if (mem::is_committed(rec)) {
        std::lock_guard<std::mutex> lk(g_size_mutex);
        if (n == 0) g_record_sizes.clear();
        if (g_record_sizes.size() < 256) g_record_sizes.push_back({rec, ld32(base, rec)});
    }
}

void record_sizes_check(u8* base) {
    std::vector<std::pair<u32, u32>> v;
    {
        std::lock_guard<std::mutex> lk(g_size_mutex);
        v.swap(g_record_sizes);
    }
    static std::atomic<u64> changed{0};
    for (auto [rec, size] : v) {
        const u32 now = ld32(base, rec);
        if (now == size) continue;
        const u64 k = ++changed;
        if (k <= 30 || (k & (k - 1)) == 0)
            log(Log::Warn, "spurs: collision record %08X size changed after its push: 0x%X -> 0x%X (%llu so far)", rec, size, now, (unsigned long long)k);
    }
}

void collision_job_build_hook(PPUContext& ctx, u8* base) {
    push_counts_check(ctx, base, u32(ctx.r[3]));
    record_push(base, u32(ctx.r[3]));
    {
        const u32 r30 = ld32(base, u32(ctx.r[2]) - 31208);
        if (mem::is_committed(r30 - 32760) && mem::is_committed(ld32(base, r30 - 32760)) && ld32(base, ld32(base, r30 - 32760)) == 0)
            wait_list_idle(base, kSimList, "when a collision phase started");
    }
    // Capacity check (REA agent's Ghidra reading, docs/PHYSICS_JOBS.md): output region B, the
    // tickets / descriptors and the record table hold 128 collision jobs; nothing bounds the count
    // (up to 254). Log new per-frame maxima from 64 on.
    const u32 r30 = ld32(base, u32(ctx.r[2]) - 31208);
    if (mem::is_committed(r30 - 32760)) {
        const u32 count_p = ld32(base, r30 - 32760);
        if (mem::is_committed(count_p)) {
            static u32 max_seen = 0;
            const u32 n = ld32(base, count_p);
            if (n > max_seen && n >= 64) {
                max_seen = n;
                log(n >= 128 ? Log::Warn : Log::Info, "spurs: %u collision jobs in one pass%s", n, n >= 128 ? " — over the 128-job capacity" : "");
            }
        }
    }
    wait_collision_list_idle(ctx, base, true, "at the next frame's first build");
}

// phys_sim push sub_001C9254(packet, packet, 0) (REA agent: packet n at arena + n * 0x10000,
// input size at +0x4C, the solver's in-place output size at +0x30; only sub_001C8300 checks
// round1K(in) + round1K(out) <= ~230 KB): an output above 64 KB overwrites packet n + 1 before its
// job may have copied it. Log packets above 64 KB (and new maxima from 32 KB).
void phys_sim_push_hook(PPUContext& ctx, u8* base) {
    if (u32(ctx.r[5]) != 0) return;
    const u32 pkt = u32(ctx.r[3]);
    if (mem::is_committed(kSimList + 0x20)) list_event('S', ctx, base, kSimList, ld32(base, kSimList + 0x24), pkt);
    if (!mem::is_committed(pkt) || !mem::is_committed(pkt + 0x50)) return;
    const u32 in = ld32(base, pkt + 0x4C), out = ld32(base, pkt + 0x30);
    static u32 max_in = 0, max_out = 0;
    static std::atomic<u64> over{0};
    const bool big = in > 0x10000 || out > 0x10000;
    if (big) {
        const u64 n = ++over;
        if (n <= 20 || (n & (n - 1)) == 0)
            log(Log::Warn, "spurs: phys_sim packet %08X input 0x%X output 0x%X — over the 64 KB packet stride (%llu so far)", pkt, in, out,
                (unsigned long long)n);
    }
    if ((in > max_in || out > max_out) && std::max(in, out) >= 0x8000) {
        max_in = std::max(max_in, in), max_out = std::max(max_out, out);
        if (!big) log(Log::Info, "spurs: phys_sim packet sizes up to input 0x%X output 0x%X", max_in, max_out);
    }
}

// The collision job's input data lives in the game's frame heap (0x400FB000..: the allocator
// sub_00025AF0 / sub_00050AA0 writes its free-block headers there too), which the game frees and
// reuses right after the push — on the Cell an SPU has copied the inputs microseconds later.
// Here a worker can be late (busy with another workload, idle timer), so the job copied whatever
// was allocated there next (repro fp2: job 0x10321F80's descriptor said 1 KB for class 1, the
// header it then copied said 4.6 KB; it read past its buffer into float data used as item
// pointers). Hooked at the builder's return (0x001C26AC, after the push): wait until every
// pushed job has been claimed and no PM of the list is still copying inputs (max 50 ms, logged
// above 1 ms).
void collision_job_pushed_hook(PPUContext& ctx, u8* base) {
    const u32 r30 = ld32(base, u32(ctx.r[2]) - 31208);
    if (!mem::is_committed(r30 - 32764)) return;
    const u32 handle = ld32(base, r30 - 32764);
    if (!mem::is_committed(handle + 4)) return;
    const u32 list = ld32(base, handle + 4);
    if (!mem::is_committed(list) || !mem::is_committed(list + 0x20)) return;
    auto loading = [&] { return ld16(base, list + 0x12) < ld16(base, list + 0x10) || job_loading_for_list(list); };
    if (!loading()) return;
    const auto t0 = std::chrono::steady_clock::now();
    while (loading() && std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(50)) std::this_thread::yield();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    static std::atomic<u64> waits{0}, slow{0};
    ++waits;
    if (ms >= 1.0) {
        const u64 n = ++slow;
        if (n <= 20 || (n & (n - 1)) == 0)
            log(ms >= 50 ? Log::Warn : Log::Info, "spurs: collision job inputs not copied %.2f ms after the push%s (%llu slow of %llu waits)", ms,
                ms >= 50 ? " — gave up" : "", (unsigned long long)n, (unsigned long long)waits.load());
    }
}

// The frame-end wait sub_001C326C returns (both paths meet at 0x001C33D0) once its own done
// checks pass; stall rec39 (gamedata/captures/stall39): a collision job read a torn input item
// (type float at item +144 -> cfltu index into the function table at LS 0xE900) and jumped into
// data at LS 0x39380 — the game had moved on and rewritten its physics data. At the exit, wait
// until the job list is really idle.
void collision_wait_exit_hook(PPUContext& ctx, u8* base) {
    wait_collision_list_idle(ctx, base, false, "when the frame-end wait returned");
    if (mem::is_committed(kCollList + 0x20)) list_event('W', ctx, base, kCollList, 0, 0);
    record_sizes_check(base);
    record_check(base);
}

// Frame guard for the physics job lists (game.self patch, 2026-10-25, stalls rec35 / rec39 /
// rec47 = gamedata/captures/stall35, stall39, stall_rec47): the physics jobs (phys_coll, job
// list 0x10325000; phys_sim, 0x10328E00 — job-chain objects at 0x1032xxxx named at +0x4C) read
// descriptors and per-frame scratch (0x400FB000 / 0x4010B000) that the next frame rewrites in
// place. On the Cell they finish well inside the frame; a late SPURS worker here read them half
// rewritten (rec47: a phys_sim job got its record count / base from float data, wrote 240-byte
// strides over the policy module's code and its own, and faulted). All three stalls were 60 fps
// runs (half the time per frame). Hooked at the game's frame limiter sub_001E5D0C (main thread,
// once per frame): wait until those lists have nothing in flight, at most 2 s, logged.
// RFOM_FRAME_JOB_LISTS="hex,hex" overrides the lists ("0" = off).
void wait_physics_lists_idle(u8* base, const char* where);

void frame_job_guard_hook(PPUContext&, u8* base) { wait_physics_lists_idle(base, "at the frame boundary"); }

// Physics arena hand-back sub_001B6AD4 (end of the physics update 0x00020FD0): it resets the
// frame allocator's offset ([[r30-32656]+8]) to where sub_001B6CB0 took the record arena A
// (4 MB) and output region B, so the next frame allocation (the renderer's draw builder
// sub_0008A474 writes there) reuses that memory at once. A physics job still reading its record
// or writing its output then would see / leave the renderer's data. Wait here (logged).
void physics_arena_release_hook(PPUContext&, u8* base) { wait_physics_lists_idle(base, "when the physics arena was given back"); }

// Job list reset sub_0052A564(handle) (game.self patch, 2026-10-25; the phys_coll / phys_sim
// faults rec39 / rec47 / gfx6 / gfx8 / gfx11 / gfx12 / gfx14-16 / xp1 / md1 / zd1 / lr2 / pc1 / ev1):
// list = [handle+4]. The game stores slot 5 / slot 0 = FFFF, claim cursor B (+0x12) = 0, pushed
// count A (+0x10) = 0, the other slots, THEN zeroes the 12 entries at +0x20 (8 bytes each: size <<
// 16 | ready flag 1, descriptor EA) and dcbz's the rest. The job-chain policy module claims a job
// from the list's first 128-byte line alone (getllar at PM LS 0x2298: header + entries 0..11 in one
// snapshot): if entry[B] carries the ready flag it takes ticket B, B += 1, A = max(A, B + 1), slot
// = B, and runs that entry's descriptor. So between the header stores and the entry stores the
// line reads "A = 0, B = 0, entry 0 still ready" and a polling worker claims ticket 0 of the
// previous phase's first descriptor (0x10321F80) while the PPU rebuilds it and its record for the
// new phase (ev1: 9 us after the reset the list read A 1 B 1 slot 0 = 0 with entry 0 already
// zeroed; the push then took entry 1). A few PPU instructions on the Cell; here the PPU thread can
// be preempted in that window while three workers poll. At the entry, zero the entries first and
// then the header, all under the line lock (and break reservations), so the line never shows a
// ready entry below A.
void job_list_reset_hook(PPUContext& ctx, u8* base) {
    const u32 handle = u32(ctx.r[3]);
    if (!mem::is_committed(handle + 4)) return;
    const u32 list = ld32(base, handle + 4);
    if (!mem::is_committed(list) || !mem::is_committed(list + 0x80) || read_be32(base + list) != 0x10176E80) return;
    if (list == kCollList || list == kSimList) list_event(list == kCollList ? 'R' : 'Q', ctx, base, list, 0, u32(ctx.lr));
    rfom::reservation_lock(list);
    // Invalidate every job-chain PM's entry-line cache (LS 0x1490 = address of the line copied
    // to LS 0xD00; 0 = none, as at PM entry) before the list changes: a worker that polls again
    // after this reset then re-GETs the entries instead of claiming from last phase's copy (the
    // stale-claim stall; see patch_job_chain_pm for the code-patch variant and the PM protocol).
    // Done first: a PM whose getllar predates the reset sees the old header (A == B, all claimed)
    // and entry[B] empty either way; one whose getllar follows it reads the cleared address.
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        for (auto& [addr, s] : g_spurs)
            for (auto& w : s->workers)
                if (w->pm_size == 0x2B80) std::memset(w->spu->ls + 0x1490, 0, 16);
    }
    std::memset(base + list + 0x20, 0, 0x60);
    write_be16(base + list + 0x10, 0);
    write_be16(base + list + 0x12, 0);
    for (u32 i = 0; i < 6; i++) write_be16(base + list + 0x14 + 2 * i, 0xFFFF);
    rfom::reservation_unlock(list, true);
}

// Physics arena take sub_001B6CB0 (start of the physics update): record arena A begins at the
// frame allocator's free offset ([[r30-32656]+8], 0x400FB000 in level 3-1), the same memory the
// animation code's scratch heap 0x1019A620 (sub_00050538 / sub_00050674 / sub_0005058C, from
// 0x00172B20 / 0x00172C2C) hands out between physics updates (hardware watch fw1: its block
// pointers 0x400FC420 / 0x400FD310 while physics held A). SPURS jobs still writing into such
// blocks (animation outputs are matrices) would put float data into the physics records — the
// symptom of every phys_coll / phys_sim fault so far. Diagnostic + guard: before the take, wait
// (max 100 ms) until every job-chain job list (policy module 0x10176E80) is idle, and log which
// lists were busy.
void physics_arena_take_hook(PPUContext&, u8* base) {
    std::vector<u32> lists;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        for (auto& [addr, s] : g_spurs)
            for (u32 w = 0; w < kMaxWorkloads; w++) {
                if (!B()[s->addr + SP_STATE1 + w]) continue;
                const u32 wi = info(*s, w);
                if (u32(read_be64(B() + wi)) != 0x10176E80) continue;
                lists.push_back(u32(read_be64(B() + wi + 8)));
            }
    }
    auto in_flight = [&](u32 list) {
        if (!mem::is_committed(list) || !mem::is_committed(list + 0x20) || read_be32(base + list) != 0x10176E80) return false;
        const u16 a = ld16(base, list + 0x10);
        u16 done = ld16(base, list + 0x12);
        for (u32 i = 0; i < 6; i++) done = std::min<u16>(done, ld16(base, list + 0x14 + 2 * i));
        return done < a || job_active_for_list(list);
    };
    std::string busy;
    for (u32 l : lists)
        if (in_flight(l)) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%s%08X", busy.empty() ? "" : " ", l);
            busy += buf;
        }
    if (busy.empty()) return;
    const auto t0 = std::chrono::steady_clock::now();
    auto any = [&] {
        for (u32 l : lists)
            if (in_flight(l)) return true;
        return false;
    };
    while (any() && std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(100)) precise_sleep_for(std::chrono::microseconds(50));
    static std::atomic<u64> waits{0};
    const u64 n = ++waits;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (n <= 40 || (n & (n - 1)) == 0 || ms >= 100)
        log(ms >= 100 ? Log::Warn : Log::Info, "spurs: job lists busy when physics took its arena: %s; waited %.2f ms%s (%llu waits so far)", busy.c_str(), ms,
            ms >= 100 ? " — gave up" : "", (unsigned long long)n);
}

void wait_physics_lists_idle(u8* base, const char* where) {
    static const std::vector<u32> lists = [] {
        std::vector<u32> v;
        const char* e = std::getenv("RFOM_FRAME_JOB_LISTS");
        std::string s = e ? e : "10325000,10328E00";
        for (size_t p = 0; p < s.size();) {
            size_t q = s.find(',', p);
            const u32 a = u32(std::strtoul(s.substr(p, q - p).c_str(), nullptr, 16));
            if (a) v.push_back(a);
            p = q == std::string::npos ? s.size() : q + 1;
        }
        return v;
    }();
    for (u32 list : lists) {
        if (!mem::is_committed(list) || !mem::is_committed(list + 0x20)) continue;
        if (read_be32(base + list) != 0x10176E80) continue;  // not (yet) a job list of the job-chain PM
        auto in_flight = [&] {
            const u16 a = ld16(base, list + 0x10);
            u16 done = ld16(base, list + 0x12);
            for (u32 i = 0; i < 6; i++) done = std::min<u16>(done, ld16(base, list + 0x14 + 2 * i));
            return done < a || job_active_for_list(list);
        };
        if (!in_flight()) continue;
        const auto t0 = std::chrono::steady_clock::now();
        while (in_flight() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2))
            precise_sleep_for(std::chrono::microseconds(100));
        static std::atomic<u64> waits{0};
        const u64 n = ++waits;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (n <= 20 || (n & (n - 1)) == 0 || ms >= 2000)
            log(ms >= 2000 ? Log::Warn : Log::Info, "spurs: physics job list %08X busy %s: waited %.2f ms%s (%llu waits so far)",
                list, where, ms, ms >= 2000 ? " — gave up" : "", (unsigned long long)n);
    }
}

// Raw-SPU collision request sub_00052630 (game.self patch, 2026-10-25; stalls rec45 / xp2 / hw1,
// gamedata/captures/stall_rec45): it writes the request descriptor 0x10295F80 (+0x10..+0x3F,
// command halfword at +0x18) and only then waits (loc_000528D4) for the previous request to
// finish: status word [[r30-32760]] (0x102960A0) bit 0x40 and work line [[r30-32536]]
// (0x10296080) bit 0x8 clear. Raw SPU 0 fetches the descriptor with every batch of queue items
// and at the end of a batch (LS 0xD528) writes +0x10..+0x1F back from its local copy with
// 0x8000 ("done") in the command, then clears work-line bits 0x28 (0x20 = batch claimed). When
// raw0 runs late, that write-back lands on the new descriptor: the next batch reads command
// 0x8003, indexes its handler table at LS 0xEB2C with it, branches to LS 0 and stops (flips
// stop). raw0 also fetches the descriptor for every batch it claims from the item queue (work
// line +4 head / +8 tail, items in raw SPU 1's LS), so a rewrite while items are still queued
// is read half-done or with the next request's command (hw2: 0xFFFF = the PPU's "no request"
// form -> table entry -1 -> raw0 branched into data at LS 0x1BB60). raw SPU 1 reads it too (it
// starts a request on the go bit, resets the queue, pushes items, and acks like raw0 at LS
// 0x31C0), so a go still waiting for raw1 is the same hazard. On the Cell the previous
// request is long done by then. At the function's entry, wait until the game's own condition
// and the batch bit are clear and the queue is empty (at most 200 ms, logged).
void raw_collision_request_hook(PPUContext& ctx, u8* base) {
    const u32 r30 = ld32(base, u32(ctx.r[2]) - 32384);
    const u32 status_ptr = ld32(base, r30 - 32760), work_ptr = ld32(base, r30 - 32536);
    if (!mem::is_committed(status_ptr) || !mem::is_committed(work_ptr)) return;
    const u32 status = ld32(base, status_ptr), work = ld32(base, work_ptr);
    if (!mem::is_committed(status) || !mem::is_committed(work)) return;
    // Status cycle (hardware watch, level 50): 0x180 | 0x2 = the PPU's go (loc_0005291C) -> 0x184 =
    // raw SPU 1 took it and runs the request (its write-back of +0x00..+0x0F at LS 0x2EC0, id |=
    // 0x0100 "taken", happens in this phase: gfx7 = a build without bit 0x4 here, raw1 later
    // dispatched id 0x0102 and branched to LS 0) -> 0x180 = raw1 done -> sub_00050E2C writes 0.
    // Work line bits 0x22 / 0x2A = raw1's claim (LS 0x2C50, resets the queue), 0x20 = raw0's
    // batch. All of them are 0 when the collision SPUs are idle.
    auto busy = [&] {
        return (ld32(base, status) & 0x46) != 0 || (ld32(base, work) & 0x2A) != 0 || ld32(base, work + 4) != ld32(base, work + 8);
    };
    if (!busy()) return;
    const auto t0 = std::chrono::steady_clock::now();
    while (busy() && std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(200))
        precise_sleep_for(std::chrono::microseconds(50));
    static std::atomic<u64> waits{0};
    const u64 n = ++waits;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (n <= 20 || (n & (n - 1)) == 0 || ms >= 200)
        log(ms >= 200 ? Log::Warn : Log::Info, "spurs: raw collision SPU still busy with the previous request: waited %.2f ms%s (status %08X, work line %08X, queue %08X..%08X; %llu waits so far)",
            ms, ms >= 200 ? " — gave up" : "", ld32(base, status), ld32(base, work), ld32(base, work + 4), ld32(base, work + 8), (unsigned long long)n);
}

} // namespace spurs

using namespace spurs;

void dump_spurs() {
    std::lock_guard<std::mutex> lk(g_mutex);
    for (auto& [addr, s] : g_spurs) {
        u8* sp = B() + addr;
        taskset_dump(*s);
        std::fprintf(stderr, "[dump] SPURS %08X workloads (state ready/idle cur/max dispatches):", addr);
        for (u32 w = 0; w < kMaxWorkloads; w++)
            if (sp[SP_STATE1 + w])
                std::fprintf(stderr, " %u:[%u %u/%u %u/%u %llu%s]", w, sp[SP_STATE1 + w], sp[SP_READY_COUNT + w], sp[SP_IDLE_OR_READY2 + w],
                             sp[SP_CUR_CONTENTION + w] & 0xF, sp[SP_MAX_CONTENTION + w] & 0xF,
                             (unsigned long long)s->dispatches[w].load(), s->disabled[w] ? " DISABLED" : "");
        std::fprintf(stderr, "\n[dump] SPURS events per port:");
        for (u32 p = 0; p < 64; p++)
            if (s->events_sent[p]) std::fprintf(stderr, " %u:%llu", p, (unsigned long long)s->events_sent[p].load());
        std::fprintf(stderr, "\n");
        const u32 n = s->ev_count.load();
        const u64 now = u64(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        std::fprintf(stderr, "[dump] SPURS last port events (oldest first: ms ago, SPU, pc, port, data0 data1 -> queue, status):\n");
        for (u32 k = n > 32 ? n - 32 : 0; k < n; k++) {
            const auto& e = s->ev_ring[k & 31];
            std::fprintf(stderr, "  %9.1f ms SPU %u pc %05X port %u %06X %08X -> %08X %08X\n", (now - e.us) / 1000.0, e.spu, e.pc, e.port, e.d0,
                         e.d1, e.queue, e.status);
        }
    }
}

void register_cell_spurs() {
    const char* m = "cellSpurs";
    register_import(m, "cellSpursInitialize", cellSpursInitialize);
    register_import(m, "cellSpursFinalize", cellSpursFinalize);
    register_import(m, "cellSpursGetInfo", cellSpursGetInfo);
    register_import(m, "cellSpursSetGlobalExceptionEventHandler", cellSpursSetGlobalExceptionEventHandler);
    register_import(m, "cellSpursWakeUp", cellSpursWakeUp);
    lv2::register_syscall(184, "sys_spu_thread_write_snr", sys_spu_thread_write_snr);
    register_import(m, "cellSpursAttachLv2EventQueue", cellSpursAttachLv2EventQueue);
    register_import(m, "cellSpursDetachLv2EventQueue", cellSpursDetachLv2EventQueue);
    register_import(m, "cellSpursAddWorkload", cellSpursAddWorkload);
    register_import(m, "_cellSpursAttributeInitialize", _cellSpursAttributeInitialize);
    register_import(m, "cellSpursAttributeSetSpuThreadGroupType", cellSpursAttributeSetSpuThreadGroupType);
    register_import(m, "cellSpursAttributeSetNamePrefix", cellSpursAttributeSetNamePrefix);
    register_import(m, "cellSpursAttributeSetMemoryContainerForSpuThread", cellSpursAttributeSetMemoryContainerForSpuThread);
    register_import(m, "cellSpursAttributeEnableSpuPrintfIfAvailable", cellSpursAttributeEnableSpuPrintfIfAvailable);
    register_import(m, "cellSpursAttributeEnableSystemWorkload", cellSpursAttributeEnableSystemWorkload);
    register_import(m, "cellSpursInitializeWithAttribute", cellSpursInitializeWithAttribute);
    register_import(m, "cellSpursInitializeWithAttribute2", cellSpursInitializeWithAttribute);
    register_import(m, "_cellSpursWorkloadAttributeInitialize", _cellSpursWorkloadAttributeInitialize);
    register_import(m, "cellSpursWorkloadAttributeSetName", cellSpursWorkloadAttributeSetName);
    register_import(m, "cellSpursWorkloadAttributeSetShutdownCompletionEventHook", cellSpursWorkloadAttributeSetShutdownCompletionEventHook);
    register_import(m, "cellSpursAddWorkloadWithAttribute", cellSpursAddWorkloadWithAttribute);
    register_import(m, "cellSpursReadyCountStore", cellSpursReadyCountStore);
    register_import(m, "cellSpursRequestIdleSpu", cellSpursRequestIdleSpu);
    register_import(m, "cellSpursSetPriorities", cellSpursSetPriorities);
    register_import(m, "cellSpursSetExceptionEventHandler", cellSpursSetExceptionEventHandler);
    register_import(m, "cellSpursShutdownWorkload", cellSpursShutdownWorkload);
    register_import(m, "cellSpursWaitForWorkloadShutdown", cellSpursWaitForWorkloadShutdown);
    register_import(m, "cellSpursRemoveWorkload", cellSpursRemoveWorkload);
    register_cell_spurs_taskset(m);
    register_guest_hook(0x001C24A8, fom_only<collision_job_build_hook>);  // game.self only (hooks_BCES00001.txt)
    register_guest_hook(0x001C33D0, fom_only<collision_wait_exit_hook>);
    // collision_job_pushed_hook (0x001C26AC) is not registered: holding the PPU until the inputs
    // were copied did not stop the bad inputs (repro pp1/pp2, 2026-10-25) and may delay data the
    // game writes after the push (the indirect input lists).
    register_guest_hook(0x001E5D0C, fom_only<frame_job_guard_hook>);
    register_guest_hook(0x001C9254, fom_only<phys_sim_push_hook>);
    register_guest_hook(0x001C7450, fom_only<phys_sim_packet_hook>);
    register_guest_hook(0x00052630, fom_only<raw_collision_request_hook>);
    register_guest_hook(0x001B6AD4, fom_only<physics_arena_release_hook>);
    register_guest_hook(0x001B6CB0, fom_only<physics_arena_take_hook>);
    register_guest_hook(0x0052A564, fom_only<job_list_reset_hook>);
    register_guest_hook(0x0052A5F0, fom_only<job_list_reset_exit_hook>);
    spu::g_fault_extra = fault_extra;
    register_guest_hook(0x005290DC, fom_only<job_done_check_hook>);
}

} // namespace rfom::hle

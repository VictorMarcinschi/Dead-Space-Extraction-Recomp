// SPU (Synergistic Processor Unit) execution state.
//
// Registers use the same byte-reversed storage as PPU vector registers (see
// v128 in ppu.hpp): logical element i of an N-element vector lives at host
// index N-1-i, so the SPU "preferred slot" (logical word 0) is w[3]. The local
// store is kept in guest (big-endian) byte order.
#pragma once
#include "ppu.hpp"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace rfom::spu {

constexpr u32 kLsSize = 0x40000;
constexpr u32 kLsMask = kLsSize - 1;
// Instructions after an MFC command during which its completion is not delivered as an interrupt
// (SPUContext::dma_hold_until; RFOM_SPU_DMA_HOLD=0 turns the model off).
constexpr u32 kDmaInterruptHold = 256;

// SPU channels (CBEA names).
enum Channel : u32 {
    SPU_RdEventStat = 0, SPU_WrEventMask = 1, SPU_WrEventAck = 2, SPU_RdSigNotify1 = 3, SPU_RdSigNotify2 = 4,
    SPU_WrDec = 7, SPU_RdDec = 8, SPU_RdEventMask = 11, SPU_RdMachStat = 13, SPU_WrSRR0 = 14, SPU_RdSRR0 = 15,
    MFC_LSA = 16, MFC_EAH = 17, MFC_EAL = 18, MFC_Size = 19, MFC_TagID = 20, MFC_Cmd = 21, MFC_WrTagMask = 22,
    MFC_WrTagUpdate = 23, MFC_RdTagStat = 24, MFC_RdListStallStat = 25, MFC_WrListStallAck = 26,
    MFC_RdAtomicStat = 27, SPU_WrOutMbox = 28, SPU_RdInMbox = 29, SPU_WrOutIntrMbox = 30,
};

// SPU events (SPU_RdEventStat / SPU_WrEventMask bits).
enum Event : u32 {
    EV_TG = 0x0001,  // tag group status update
    EV_SN = 0x0002,  // list stall-and-notify
    EV_QV = 0x0008,  // MFC queue vacancy
    EV_MB = 0x0010,  // outbound interrupt mailbox available
    EV_TM = 0x0020,  // decrementer
    EV_ME = 0x0040,  // inbound mailbox has data
    EV_LE = 0x0080,  // outbound mailbox available
    EV_S2 = 0x0100, EV_S1 = 0x0200,
    EV_LR = 0x0400,  // lock-line reservation lost
};

// MFC atomic status (MFC_RdAtomicStat).
enum : u32 { MFC_PUTLLC_SUCCESS = 0, MFC_PUTLLC_FAILURE = 1, MFC_PUTLLUC_SUCCESS = 2, MFC_GETLLAR_SUCCESS = 4 };

struct SPUContext;

// What the SPU's environment provides (SPURS kernel, SPU thread, test runner).
struct SPUHost {
    virtual ~SPUHost() = default;
    // "stop code" executed; pc already points past the stop. Return false to leave run().
    virtual bool on_stop(SPUContext& spu, u32 code) = 0;
    // SPU_WrOutIntrMbox write (sys_spu_thread_send_event / throw_event / event flags).
    virtual void on_out_intr_mbox(SPUContext& spu, u32 value) = 0;
    // A command the MFC does not implement (e.g. signals to other SPUs). Return false to fault.
    virtual bool on_unsupported_mfc(SPUContext&, u32 /*cmd*/) { return false; }
    // SPU thread `index` of the same thread group, for DMA through the SPU thread LS window
    // (EA 0xF0000000 + index * 0x100000); nullptr if there is none.
    virtual SPUContext* group_peer(u32 /*index*/) { return nullptr; }
    // After one of this SPU's putllc succeeded (a shared structure changed: a job claimed or done, a counter
    // moved); the SPURS HLE lets a parked worker re-check its workload (RFOM_SPURS_WAKE_ON_SYNC).
    virtual void on_sync() {}
    // The same putllc, with the line it stored and the bytes before / after: the SPURS HLE wakes idle workers when a
    // policy module raises a ready count in the CellSpurs line itself (RFOM_SPURS_WAKE_ON_READY).
    virtual void on_line_stored(u32 /*line*/, const u8* /*before*/, const u8* /*after*/) {}
};

// Block: run_interpreter(c, true) stopped after a taken branch / interrupt (dispatcher fallback).
enum class Exit : u8 { Stop, Halt, Fault, Requested, Block };

struct alignas(128) SPUContext {
    v128 gpr[128];
    u32 pc = 0;
    u8* ls = nullptr;  // 256 KB, big-endian
    SPUHost* host = nullptr;
    u32 id = 0;        // for logs / events (SPU thread id)
    std::string name;

    // MFC command parameters
    u32 mfc_lsa = 0, mfc_eah = 0, mfc_eal = 0, mfc_size = 0, mfc_tag = 0;
    u32 tag_mask = 0, tag_update = 0;
    bool tag_update_pending = false;
    // Stalled DMA list (stall-and-notify)
    struct StalledList {
        bool active = false;
        bool get = false;
        u32 tag = 0, lsa = 0, list = 0, remaining = 0, eah = 0;
    } stalled;
    u32 list_stall_stat = 0;
    // The MFC queues up to 16 commands, and a stalled list stays in the queue: a plain list may run while another
    // is stalled (stalled_more), a fenced / barriered command on a tag with a stalled list waits for it (deferred:
    // replayed through execute_mfc). Killzone 2's job manager, 2026-11-10 ("DMA list issued while ... stalled").
    std::vector<StalledList> stalled_more;
    struct DeferredMfc { u32 cmd, tag, lsa, eal, size, eah; };
    std::vector<DeferredMfc> deferred_mfc;
    // Atomic unit
    u32 atomic_stat = 0;
    bool atomic_stat_valid = false;
    bool res_valid = false;
    u32 res_addr = 0;
    u32 res_version = 0;  // the line's write version at getllar (spu_channels.cpp)
    alignas(128) u8 res_data[128];
    // Events
    u32 event_mask = 0, event_stat = 0;
    // Decrementer
    u32 dec_value = 0;
    u64 dec_start_tb = 0;
    // Mailboxes (shared with host threads)
    std::mutex mbox_mutex;
    std::condition_variable mbox_cv;
    std::deque<u32> in_mbox;  // up to 4 entries
    bool out_mbox_full = false;
    u32 out_mbox = 0;
    // Signal notification registers 1 / 2 (under mbox_mutex): written by sys_spu_thread_write_snr,
    // a read blocks until a value is there and clears it (overwrite mode).
    u32 snr[2] = {};
    bool snr_valid[2] = {};
    u32 srr0 = 0;
    bool int_enabled = false;   // set/cleared by the E/D flags of indirect branches
    // DMAs complete when issued; real ones take hundreds of cycles. Until `executed` reaches this,
    // events that only DMA completion raises (EV_TG, EV_SN) are not delivered as interrupts
    // (R3's WWS job manager clears a buffer set's table a few instructions after the DMA that the
    // completion interrupt then parses).
    u64 dma_hold_until = 0;
    u64 interrupts_taken = 0;
    u64 native_calls = 0;  // native kernels run (spu_recomp.hpp g_native_on): lockstep compares those calls at the ABI
    std::atomic<bool> stop_request{false};
    u64 executed = 0;
    struct Survey* survey = nullptr;  // RFOM_SPU_SURVEY block recording (spu_survey.cpp)
    // Recompiled code (spu_dispatch.cpp). A compiled block is trusted while
    // blk_epoch[id] == code_epoch. A write into an LS line marked in code_lines invalidates the
    // blocks verified on that line (line_blocks: successes and cached failures), on this SPU's own
    // thread; writers on other threads (a peer's DMA, the PPU) bump the epoch: everything.
    u32 code_epoch = 1;
    std::atomic<bool> force_interp{false};  // RFOM_STALL_INTERP: compiled blocks no longer verify (interpreter only)
    // The last 512 DMA transfers (written with dump_all_ls as <stem>_<spu>_dma.txt, plus the
    // current main-memory bytes of each get's source in <stem>_<spu>_dma.bin): where a job's LS
    // data came from (the loose-attachment stall).
    struct DmaRec { u32 pc, lsa, ea, size; u8 get; };
    DmaRec dma_ring[512] = {};
    u32 dma_n = 0;
    u32 call_depth = 0;
    u64 interpreted = 0;  // instructions the dispatcher left to the interpreter (part of `executed`)
    // dispatcher statistics (logged every 10 s by spu::run)
    u64 st_epochs = 0, st_verify = 0, st_verify_failed = 0, st_misses = 0, st_dispatch = 0, st_line_inv = 0;
    u64 st_window_tb = 0, st_window_executed = 0, st_window_interpreted = 0;
    u32* blk_epoch = nullptr;
    std::vector<u32>* line_blocks = nullptr;  // per LS line: blocks verified (or failed) on it (owner thread only)
    // Relocatable compiled code (CompiledFn::reloc): the offset the dispatcher enters it at, and per
    // block the offset it was last verified at (the same job at another LS address verifies again).
    u32 reloc = 0;
    u32* blk_reloc = nullptr;
    struct RelocHit { u32 pc, cand; };
    RelocHit* reloc_cache = nullptr;  // dispatcher: LS pc -> relocatable candidate (direct-mapped)
    u32* cand_cache = nullptr;        // dispatcher: per LS word, the candidate that matched there last (spu_dispatch.cpp)
    // bit 0: the line holds verified compiled code (any write invalidates it); bit 1 (debugging):
    // guarded, every write into it is reported to write_guard first (set by the host, kept across
    // invalidations); bit 2: cached verification failures (only DMA / host writes clear them: SPU
    // stores into data lines kept re-trying failed candidates, 120 M failed verifications per 10 s)
    u8 code_lines[kLsSize / 128] = {};
    std::vector<u32>* line_fails = nullptr;  // per LS line: blocks whose verification failed there (owner thread only)
    void (*write_guard)(SPUContext& c, u32 lsa, u32 size) = nullptr;
    // Diagnostics: last stop / halt / fault
    u32 exit_code = 0;
    std::string fault;

    SPUContext();
    // Local store provided by the caller (raw SPUs: guest memory at their LS window).
    explicit SPUContext(u8* external_ls);
    ~SPUContext();
    bool owns_ls = true;
    SPUContext(const SPUContext&) = delete;
    SPUContext& operator=(const SPUContext&) = delete;

    void reset();
};

// Compiled code may have changed anywhere in this LS: invalidate it all (spu_dispatch.cpp). Safe
// from any thread (writers on other threads, resets).
void code_written(SPUContext& c);
// A write on the SPU's own thread hit LS lines marked in code_lines: invalidates the blocks
// verified on those lines, and with `host` (DMA, kernel copies) also the failures cached there
// (RFOM_SPU_LINE_INV=0: everything, as code_written).
void code_written_lines(SPUContext& c, u32 lsa, u32 size, bool host);
// An SPU store into a line marked with bit 0 or 1: reports guarded lines to c.write_guard first.
inline void code_written_at(SPUContext& c, u32 lsa, u32 size) {
    if (RFOM_UNLIKELY(c.write_guard != nullptr)) c.write_guard(c, lsa & kLsMask, size);
    code_written_lines(c, lsa, size, false);
}

// Lockstep verification (RFOM_SPU_LOCKSTEP, spu_dispatch.cpp): the channel traffic of a compiled
// call is recorded (reads with their results, writes with their values, and the LS bytes DMA /
// atomics delivered after each operation) and replayed to the interpreter re-running the call.
struct LockstepLog {
    struct Op {
        char kind;  // 'R' read, 'C' count, 'W' write, 'D' LS bytes delivered by the previous op
        u32 ch, value, addr;
        std::vector<u8> bytes;
    };
    std::vector<Op> ops;
    size_t pos = 0;
    bool diverged = false;
    std::string why;
};
extern thread_local LockstepLog* t_lockstep_rec;   // recording (compiled run)
extern thread_local LockstepLog* t_lockstep_play;  // replaying (interpreter run)
extern thread_local u64 t_lockstep_stop_at;        // while replaying: the interpreter stops at this count
extern thread_local bool t_lockstep_replay_stop;    // the replay reached a stop (not run: host side effects); call skipped
void lockstep_note_ls(SPUContext& c, u32 lsa, u32 size);

// Host-side writes into LS (DMA, kernel copies): invalidates compiled code they overlap.
inline void ls_written(SPUContext& c, u32 lsa, u32 size) {
    if (!size) return;
    if (RFOM_UNLIKELY(t_lockstep_rec != nullptr)) lockstep_note_ls(c, lsa, size);
    u32 first = (lsa & kLsMask) >> 7, last = ((lsa & kLsMask) + size - 1) >> 7;
    if (last >= kLsSize / 128) last = kLsSize / 128 - 1;
    for (u32 l = first; l <= last; l++)
        if (c.code_lines[l]) {  // (any mark: host writes also clear cached failures)
            if (RFOM_UNLIKELY(c.write_guard != nullptr)) c.write_guard(c, lsa & kLsMask, size);
            code_written_lines(c, lsa, size, true);
            return;
        }
}
// The same from another thread (a peer SPU's DMA through the SPU thread LS window): the owner's
// per-line lists are not touched there, so all of its compiled code is invalidated.
inline void ls_written_remote(SPUContext& c, u32 lsa, u32 size) {
    if (!size) return;
    if (RFOM_UNLIKELY(t_lockstep_rec != nullptr)) lockstep_note_ls(c, lsa, size);
    u32 first = (lsa & kLsMask) >> 7, last = ((lsa & kLsMask) + size - 1) >> 7;
    if (last >= kLsSize / 128) last = kLsSize / 128 - 1;
    for (u32 l = first; l <= last; l++)
        if (c.code_lines[l]) {
            if (RFOM_UNLIKELY(c.write_guard != nullptr)) c.write_guard(c, lsa & kLsMask, size);
            code_written(c);
            return;
        }
}

// --- Local store access ---------------------------------------------------------------------
RFOM_FORCEINLINE v128 ls_load(const SPUContext& c, u32 a) {
    const u8* p = c.ls + (a & 0x3FFF0);
    v128 r;
    for (int i = 0; i < 16; i++) r.b[15 - i] = p[i];
    return r;
}
RFOM_FORCEINLINE void ls_store(SPUContext& c, u32 a, const v128& v) {
    u8* p = c.ls + (a & 0x3FFF0);
    for (int i = 0; i < 16; i++) p[i] = v.b[15 - i];
    if (RFOM_UNLIKELY(c.code_lines[(a & 0x3FFF0) >> 7] & 3)) code_written_at(c, a & 0x3FFF0, 16);
}
RFOM_FORCEINLINE u32 ls_read32(const SPUContext& c, u32 a) { return read_be32(c.ls + (a & 0x3FFFC)); }
RFOM_FORCEINLINE void ls_write32(SPUContext& c, u32 a, u32 v) { write_be32(c.ls + (a & 0x3FFFC), v); }

// Interpreter: runs until the host stops it, a halt instruction, a fault or a stop request.
// one_block: also returns Exit::Block after the first taken branch or interrupt.
Exit run_interpreter(SPUContext& c, bool one_block = false);
// Execution entry for SPU threads: recompiled code where available (and verified against the
// LS bytes), the interpreter elsewhere. RFOM_SPU_INTERP=1 forces the interpreter.
Exit run(SPUContext& c);
// Diagnostic (spu_dispatch.cpp): logs compiled blocks still trusted whose words no longer match
// the LS; `quiet` logs only if there are any.
void report_stale_blocks(SPUContext& c, bool quiet = false);

// Channels (spu_channels.cpp). Reads may block the calling (SPU) thread.
u32 read_channel(SPUContext& c, u32 ch);
void write_channel(SPUContext& c, u32 ch, u32 v);
u32 channel_count(SPUContext& c, u32 ch);

// PPU-side mailbox access (for hosts / SPU thread syscalls).
void push_in_mbox(SPUContext& c, u32 v);      // blocks while the inbound mailbox is full
bool pop_out_mbox(SPUContext& c, u32& v);     // non-blocking
// Problem-state mailbox access (raw SPUs): never blocks. A write to a full inbound
// mailbox overwrites the newest entry, as the hardware does.
void write_in_mbox_mmio(SPUContext& c, u32 v);
void write_snr(SPUContext& c, u32 n, u32 v);   // signal notification register n (0 / 1)
u32 mbox_status(SPUContext& c);               // SPU_Mbox_Stat: out count | in free << 8 | out-intr count << 16

// MFC proxy command queue (PPU-issued DMA through problem-state registers). Runs the
// command synchronously; returns false with `err` set for anything the proxy queue does
// not accept (lists, atomics, bad sizes/addresses). Does not touch the SPU's own MFC state.
bool proxy_command(SPUContext& c, u32 cmd, u32 lsa, u32 eah, u32 ea, u32 size, std::string& err);

// Survey (env RFOM_SPU_SURVEY=<dir>): every executed block (LS address + hash of its first
// 32 bytes) with entry and instruction counts, written to <dir>/spu_<name>.txt every 20 s.
bool survey_enabled();
void survey_attach(SPUContext& c);
void survey_enter(SPUContext& c, u32 target, u32 branch_pc, bool indirect);
void survey_dma(SPUContext& c, u32 ea, u32 lsa, u32 size);  // a transfer into LS

// Disassembly of one instruction (for diagnostics and the disassembler tool).
std::string disassemble(u32 insn, u32 pc);

// Registry of live SPUs for thread dumps.
void register_spu(SPUContext* c);
void unregister_spu(SPUContext* c);
void dump_spus();
// LS + registers + RFOM_SPU_DUMP_MEM ranges right now (a fault; RFOM_SPU_LS_DUMP, first 4 per run)
void dump_fault_now(const SPUContext& c, const char* why);
void dump_all_ls(const std::string& stem);  // snapshot of every SPU's LS + registers (profiler windows)
// The calling thread's last dispatches (spu_dispatch.cpp: entry pc, compiled function start or
// "interp", where it continued, interrupts taken), logged oldest first (job asserts).
void log_dispatch_ring(const SPUContext& c);
// Every SPU from now on runs the interpreter only (compiled code leaves at its next block start).
// Flip watchdog with RFOM_STALL_INTERP=1: tells a recompiler fault from a game-side loop.
void force_interpreter_all();
// RFOM_SPU_PC_SNAP="<pc>:<word>" (hex): every time an SPU enters LS <pc> while the word there is
// <word>, its LS + registers are copied to a per-SPU RAM buffer (that block runs on the
// interpreter); the flip watchdog writes the latest copies as <stem>_<spu>_entry.bin. For a job
// that hangs: its state at entry, to be replayed offline with rfom-spu-run --resume.
void pc_snapshot_write(const std::string& stem);
// rfom.exe --spu-bench <snapshot>... [--loops N] (spu_bench.cpp): RFOM_SPU_FN_SNAP files re-run on the interpreter and
// on the compiled code, compared after the function returns, and the compiled run timed. Exit code 1 on any difference.
int bench_main(int argc, char** argv);
extern void (*g_fault_extra)();  // called by dump_fault_now (cell_spurs: job-list event ring)
void dump_line_watch();  // RFOM_LINE_WATCH history (also part of dump_spus)

// A host-side write to guest memory [ea, ea+size) that may take an SPU's reservation (HLE
// stores into SPU-visible structures): wakes SPUs blocked on the reservation-lost event.
void notify_reservation_waiters(u32 ea, u32 size);

// RFOM_HS_JOBTRACE=<file> (Heavenly Sword 60 fps work): job-list claims / dones seen in the SPURS workers' putllc of a
// list header and the PPU's ready-count stores, timestamped, written once the ring is full (RFOM_HS_JOBTRACE_START=<s>:
// recording starts that many seconds after the first event). kind: 1 claim, 2 done, 3 kick (a = workload, b = count).
bool jobtrace_on();
void jobtrace(u32 kind, u32 line, u32 a, u32 b);
// (RFOM_HS_JOBTRACE) slot + 1 of the job this worker thread just claimed, until the dispatcher records the first compiled
// code it enters outside the kernel and policy module (kind 8: slot, LS pc, compiled function start; kind 9: slot, the
// word at pc, the relocation offset): which job code each claim runs
extern thread_local u32 t_job_claimed;
extern thread_local u32 t_job_slot;

// Debugging: log each distinct (command, offset) of SPU DMA into [addr, addr+size), once.
void set_dma_watch(u32 addr, u32 size, const char* label);

// Lock striping shared by SPU 128-byte atomics, PPU reservations and HLE
// updates of SPU-visible structures: hold it while reading/writing a line atomically.
struct LineLock {
    explicit LineLock(u32 addr);
    ~LineLock();
    u32 slot;
};
// The write version of the line's lock slot (bumped by every SPU / PPU write the runtime sees: putllc, DMA puts,
// stwcx.); the SPURS HLE compares it to know whether SPU code changed the CellSpurs line since a worker went idle.
u32 line_write_version(u32 addr);

} // namespace rfom::spu

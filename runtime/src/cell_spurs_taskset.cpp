// SPURS tasksets, event flags and lock-free queues (libspurs, SDK 2.40 as used by Resistance 2).
//
// A taskset is a SPURS workload whose policy module schedules up to 128 SPU "tasks" (small SPU
// ELFs) on the SPUs the kernel gives it. The real taskset policy module is part of libspurs
// (not in the game), so this file is that module: `taskset_dispatch` runs on a SPURS worker
// when the kernel picks a taskset workload, selects a task from the taskset's bitsets, loads the
// task ELF into LS 0x3000.. (or restores the task's saved context), fills the taskset context the
// SPU-side libspurs reads (LS 0x2700.., in particular the syscall entry at 0x27C4, read through
// 0x2FB8) and runs it. Task syscalls (exit / yield / wait signal / poll) call a trap in LS
// (kTaskSyscallTrap); the handler below does the bookkeeping and switches tasks. Task contexts are
// saved host-side (registers + the task LS region), a superset of what the real module saves.
//
// Event flags and LF queues are the same 128-byte structures the SPU-side libspurs code inside the
// task ELFs operates on with atomic DMA, so the PPU side here keeps their exact layout and the
// lock-free queue algorithm (libsync), under the SPU line locks. SPU -> PPU wake-ups come through
// the SPURS event port the flag / queue was attached to (Worker::on_out_intr_mbox ->
// taskset_port_event); no lv2 event queue is created for them.
//
// Layouts after the public SDK structures (as documented by RPCS3's cellSpurs.h / cellSync.h).
#include "cell_spurs_internal.hpp"
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>

namespace rfom::hle::spurs {

namespace {

using namespace lv2;

// --- CellSpursTaskset (0x1900 bytes, 128-aligned) ----------------------------------------------
enum : u32 {
    TS_RUNNING = 0x00, TS_READY = 0x10, TS_PENDING_READY = 0x20, TS_ENABLED = 0x30, TS_SIGNALLED = 0x40,
    TS_WAITING = 0x50,          // u128 task bitsets: task n = bit (127 - n) of the big-endian value
    TS_SPURS = 0x60,            // u64
    TS_ARGS = 0x68,             // u64
    TS_ENABLE_CLEAR_LS = 0x70,  // u8
    TS_WKL_FLAG_WAIT_TASK = 0x72,
    TS_LAST_SCHEDULED = 0x73,
    TS_WID = 0x74,              // u32
    TS_TASK_INFO = 0x80,        // 128 x 0x30: u128 args, u64 elf, u64 context | alloc_ls_blocks, u128 ls_pattern
    TS_EXCEPTION_HANDLER = 0x1880, TS_EXCEPTION_ARG = 0x1888,
    TS_SIZE_FIELD = 0x1890,
    TS_SIZE = 0x1900,
};
enum : u32 { TI_ARGS = 0x0, TI_ELF = 0x10, TI_CONTEXT = 0x18, TI_LS_PATTERN = 0x20, TI_SIZE = 0x30 };
// CellSpursTasksetAttribute (512 bytes)
enum : u32 { TSA_REVISION = 0x0, TSA_SDK = 0x4, TSA_ARGS = 0x8, TSA_PRIORITY = 0x10, TSA_MAX_CONTENTION = 0x18, TSA_NAME = 0x1C,
             TSA_SIZE_FIELD = 0x20, TSA_ENABLE_CLEAR_LS = 0x24, TSA_BYTES = 512 };

constexpr u32 kMaxTasks = 128;
constexpr u32 kTaskTop = 0x3000, kTaskBottom = spu::kLsSize, kTaskCtx = 0x2700;
constexpr u32 kTaskCtxSize = 0x900;
constexpr u32 kTaskExecutionContextSize = 0x400;
enum : u32 { SYS_EXIT = 0, SYS_YIELD = 1, SYS_WAIT_SIGNAL = 2, SYS_POLL = 3, SYS_RECV_WKL_FLAG = 4 };
enum : u32 { POLL_FOUND_TASK = 1, POLL_FOUND_WORKLOAD = 2 };

// --- CellSpursEventFlag (128 bytes) -------------------------------------------------------------
enum : u32 {
    EF_EVENTS = 0x00,              // u16
    EF_SPU_TASK_PENDING_RECV = 0x02,  // u16, bit (0x8000 >> slot)
    EF_PPU_WAIT_MASK = 0x04,       // u16
    EF_PPU_WAIT_SLOT_AND_MODE = 0x06,  // u8: slot << 4 | mode
    EF_PPU_PENDING_RECV = 0x07,    // u8
    EF_SPU_TASK_USED_WAIT_SLOTS = 0x08,  // u16, bit (0x8000 >> slot)
    EF_SPU_TASK_WAIT_MODE = 0x0A,  // u16, bit set = AND
    EF_SPU_PORT = 0x0C, EF_IS_IWL = 0x0D, EF_DIRECTION = 0x0E, EF_CLEAR_MODE = 0x0F,
    EF_SPU_TASK_WAIT_MASK = 0x10,  // u16[16]
    EF_PENDING_RECV_TASK_EVENTS = 0x30,  // u16[16]
    EF_WAITING_TASK_ID = 0x50,     // u8[16]
    EF_WAITING_TASK_WKL_ID = 0x60, // u8[16]
    EF_ADDR = 0x70,                // u64: taskset, or spurs when isIwl
    EF_EVENT_PORT_ID = 0x78, EF_EVENT_QUEUE_ID = 0x7C,
};
enum : u32 { EF_MODE_OR = 0, EF_MODE_AND = 1 };
enum : u32 { EF_CLEAR_AUTO = 0, EF_CLEAR_MANUAL = 1 };
enum : u32 { EF_SPU2SPU = 0, EF_SPU2PPU = 1, EF_PPU2SPU = 2, EF_ANY2ANY = 3 };
constexpr u8 EF_INVALID_PORT = 0xFF;
constexpr u32 kFakeQueueId = 0x53505545;  // "SPUE": marks an event flag / queue port with no lv2 queue

// --- CellSyncLFQueue (128 bytes) ----------------------------------------------------------------
enum : u32 {
    LQ_POP1 = 0x00,    // u16 m_h1 (pop base), m_h2 (pop completion bits), m_h3, m_h4 (next pop pointer)
    LQ_PUSH1 = 0x08,   // u16 m_h5 (push base), m_h6 (push completion bits), m_h7, m_h8 (next push pointer)
    LQ_SIZE = 0x10, LQ_DEPTH = 0x14,
    LQ_BUFFER = 0x18,  // u64 (bit 0 set for ANY2ANY)
    LQ_BS = 0x20,      // u8[4]
    LQ_DIRECTION = 0x24, LQ_V1 = 0x28, LQ_INIT = 0x2C,
    LQ_PUSH2 = 0x30,   // u16 pack
    LQ_HS1 = 0x32,     // u16[15]
    LQ_POP2 = 0x50,    // u16 pack
    LQ_HS2 = 0x52,     // u16[15]
    LQ_EA_SIGNAL = 0x70,  // u64: taskset, or spurs | 1
    LQ_V2 = 0x78, LQ_EQ_ID = 0x7C,
};
enum : u32 { LQ_SPU2SPU = 0, LQ_SPU2PPU = 1, LQ_PPU2SPU = 2, LQ_ANY2ANY = 3 };
constexpr u32 CELL_SYNC_ERROR_AGAIN = 0x80410101, CELL_SYNC_ERROR_INVAL = 0x80410102, CELL_SYNC_ERROR_PERM = 0x80410109,
              CELL_SYNC_ERROR_BUSY = 0x8041010A, CELL_SYNC_ERROR_STAT = 0x8041010F, CELL_SYNC_ERROR_ALIGN = 0x80410110,
              CELL_SYNC_ERROR_NULL_POINTER = 0x80410111;
u32 sync_to_spurs_error(u32 r) { return (r & 0x80000000) ? (0x80410900 | (r & 0xFF)) : r; }

// --- host state ----------------------------------------------------------------------------------
struct TaskContext {
    v128 gpr[128];
    u32 pc = 0;
    u32 event_mask = 0, tag_mask = 0;
    std::vector<u8> ls;  // LS [kTaskTop, kTaskBottom)
};

struct Taskset {
    u32 addr = 0;
    Spurs* s = nullptr;
    u32 wid = 0;
    std::string name;
    std::mutex m;
    std::map<u32, TaskContext> saved;  // task id -> context of a yielded / waiting task
    std::set<u32> yielded;             // tasks whose saved context came from a yield (not a wait)
    u64 dispatches = 0, exits = 0, yields = 0, waits = 0;
};

std::mutex g_ts_mutex;
std::map<u32, std::unique_ptr<Taskset>> g_tasksets;  // by CellSpursTaskset address
std::mutex g_wait_mutex;                              // PPU waits on event flags / queues
std::condition_variable g_wait_cv;

// Exit code containers of tasks created with an attribute (cellSpursCreateTaskWithAttribute).
std::mutex g_exit_mutex;
std::map<std::pair<u32, u32>, u32> g_exit_containers;  // (taskset, task) -> CellSpursTaskExitCode

Taskset* find_taskset(u32 addr) {
    std::lock_guard<std::mutex> lk(g_ts_mutex);
    auto it = g_tasksets.find(addr);
    return it == g_tasksets.end() ? nullptr : it->second.get();
}

struct Bits128 {
    u64 hi = 0, lo = 0;  // hi = bytes 0..7 (tasks 0..63), lo = bytes 8..15 (tasks 64..127)
    bool test(u32 n) const { return n < 64 ? (hi >> (63 - n)) & 1 : (lo >> (127 - n)) & 1; }
    void set(u32 n) { if (n < 64) hi |= 1ull << (63 - n); else lo |= 1ull << (127 - n); }
    void clear(u32 n) { if (n < 64) hi &= ~(1ull << (63 - n)); else lo &= ~(1ull << (127 - n)); }
    bool any() const { return hi | lo; }
    u32 count() const { return u32(std::popcount(hi) + std::popcount(lo)); }
    Bits128 operator|(Bits128 o) const { return {hi | o.hi, lo | o.lo}; }
    Bits128 operator&(Bits128 o) const { return {hi & o.hi, lo & o.lo}; }
    Bits128 operator~() const { return {~hi, ~lo}; }
};
Bits128 ld128(const u8* p) { return {read_be64(p), read_be64(p + 8)}; }
void st128(u8* p, Bits128 v) { write_be64(p, v.hi); write_be64(p + 8, v.lo); }
v128 be_quad(const u8* p) {
    v128 r;
    for (int i = 0; i < 16; i++) r.b[15 - i] = p[i];
    return r;
}

// Taskset bitsets (first line of the taskset). Caller holds LineLock(ts).
struct TsState {
    Bits128 running, ready, pending, enabled, signalled, waiting;
    static TsState load(const u8* t) {
        return {ld128(t + TS_RUNNING), ld128(t + TS_READY), ld128(t + TS_PENDING_READY), ld128(t + TS_ENABLED),
                ld128(t + TS_SIGNALLED), ld128(t + TS_WAITING)};
    }
    void store(u8* t) const {
        st128(t + TS_RUNNING, running); st128(t + TS_READY, ready); st128(t + TS_PENDING_READY, pending);
        st128(t + TS_ENABLED, enabled); st128(t + TS_SIGNALLED, signalled); st128(t + TS_WAITING, waiting);
    }
    // Tasks the taskset could run now: newly created, yielded, or signalled (a pending signal makes
    // a waiting task runnable and lets a running one skip its next wait), and not running.
    Bits128 runnable() const { return (pending | ready | signalled) & enabled & ~running; }
};

// The kernel sees the taskset through its ready count: the number of runnable tasks (`n`, computed
// under the taskset line lock). Takes the SPURS line lock: the caller must NOT hold another line
// lock (LineLock is a striped spinlock; two lines can share a stripe).
void publish_ready(Taskset& ts, u32 n) {
    Spurs& s = *ts.s;
    n = std::min<u32>(n, 255);
    {
        spu::LineLock ll(s.addr);
        u8* sp = B() + s.addr;
        if (sp[SP_STATE1 + ts.wid] == WKL_RUNNABLE) sp[SP_READY_COUNT + ts.wid] = u8(n);
        if (n) write_be16(sp + SP_SIGNAL1, u16(read_be16(sp + SP_SIGNAL1) | (0x8000 >> ts.wid)));
    }
    wake(s);
}

// --- task ELF -------------------------------------------------------------------------------------
// Loads the PT_LOAD segments of the SPU ELF at guest address `elf` into the task region of `c`.
// Returns the entry point and the lowest load address, or 0 on failure.
bool load_task_elf(spu::SPUContext& c, u32 elf, u32& entry, u32& lowest, bool skip_writable) {
    elf &= ~0xFu;
    if (!elf || !mem::is_committed(elf) || !mem::is_committed(elf + 0x34)) return false;
    const u8* f = B() + elf;
    if (f[0] != 0x7F || f[1] != 'E' || f[2] != 'L' || f[3] != 'F' || f[4] != 1 || f[5] != 2 || read_be16(f + 18) != 0x17) return false;
    entry = read_be32(f + 24);
    u32 phoff = read_be32(f + 28);
    u16 phnum = read_be16(f + 44), phentsize = read_be16(f + 42);
    lowest = kTaskBottom;
    for (u32 k = 0; k < phnum; k++) {
        const u8* p = f + phoff + k * phentsize;
        if (read_be32(p) != 1) continue;  // PT_LOAD
        u32 off = read_be32(p + 4), va = read_be32(p + 8), fs = read_be32(p + 16), ms = read_be32(p + 20), flags = read_be32(p + 24);
        if (va < kTaskTop || va + ms > kTaskBottom || fs > ms) return false;
        if (skip_writable && (flags & 2)) continue;
        if (!mem::is_committed(elf + off) || (fs && !mem::is_committed(elf + off + fs - 1))) return false;
        std::memcpy(c.ls + va, f + off, fs);
        std::memset(c.ls + va + fs, 0, ms - fs);
        lowest = std::min(lowest, va);
    }
    spu::ls_written(c, kTaskTop, kTaskBottom - kTaskTop);
    return true;
}

// --- the taskset policy module ------------------------------------------------------------------
// Fills the taskset context (LS 0x2700..0x2FFF) and the kernel context fields a task may read.
void setup_task_context(Worker& w, Taskset& ts, u32 task, u32 lowest) {
    spu::SPUContext& c = *w.spu;
    u8* ls = c.ls;
    std::memset(ls + kTaskCtx, 0, kTaskCtxSize);
    std::memcpy(ls + kTaskCtx, B() + ts.addr, 0x80);                               // taskset header copy
    std::memcpy(ls + kTaskCtx + 0x80, B() + ts.addr + TS_TASK_INFO + task * TI_SIZE, TI_SIZE);  // TaskInfo copy
    write_be64(ls + 0x27B8, ts.addr);
    write_be32(ls + 0x27C0, kCtx);                 // kernelMgmtAddr
    write_be32(ls + 0x27C4, kTaskSyscallTrap);     // syscallAddr: tasks call here (read via 0x2FB8 + 0xC4)
    write_be32(ls + 0x27CC, w.index);              // spuNum
    write_be32(ls + 0x27D0, 31);                   // dmaTagId
    write_be32(ls + 0x27D4, task);                 // taskId
    std::memcpy(ls + 0x2840, "SPURSTASK MODULE", 16);
    write_be32(ls + 0x2FB8, kTaskCtx);             // tasksetMgmtAddr
    write_be32(ls + 0x2FBC, lowest);               // guidAddr
    // kernel context, as the kernel fills it for a policy module
    u8* kc = ls + kCtx;
    write_be64(kc + 0xC0, ts.s->addr);
    write_be32(kc + 0xC8, w.index);
    write_be32(kc + 0xCC, 31);
    write_be64(kc + 0xD0, ts.addr);
    write_be32(kc + 0xDC, ts.wid);
    write_be32(kc + 0xE0, kExitTrap);
    write_be32(kc + 0xE4, kSelectTrap);
    kc[0xE8] = 'T'; kc[0xE9] = 'K';
    spu::ls_written(c, kCtx, 0x190);
    spu::ls_written(c, kTaskCtx, kTaskCtxSize);
}

void save_context(Worker& w, Taskset& ts, u32 task, u32 resume_pc) {
    spu::SPUContext& c = *w.spu;
    TaskContext& t = ts.saved[task];
    std::memcpy(t.gpr, c.gpr, sizeof t.gpr);
    t.gpr[3] = v128{};  // the syscall's return value when the task resumes
    t.pc = resume_pc & 0x3FFFC;
    t.event_mask = c.event_mask;
    t.tag_mask = c.tag_mask;
    t.ls.assign(c.ls + kTaskTop, c.ls + kTaskBottom);
}

bool restore_context(Worker& w, Taskset& ts, u32 task) {
    spu::SPUContext& c = *w.spu;
    auto it = ts.saved.find(task);
    if (it == ts.saved.end()) return false;
    TaskContext& t = it->second;
    std::memcpy(c.ls + kTaskTop, t.ls.data(), t.ls.size());
    spu::ls_written(c, kTaskTop, u32(t.ls.size()));
    std::memcpy(c.gpr, t.gpr, sizeof c.gpr);
    c.event_mask = t.event_mask;
    c.tag_mask = t.tag_mask;
    c.pc = t.pc;
    if (spurs_ie_reset()) c.int_enabled = false;  // (tasks run with SPU interrupts disabled: see cell_spurs.cpp)
    ts.saved.erase(it);
    return true;
}

void log_task_fault(Worker& w, Taskset& ts, u32 task, spu::Exit e) {
    spu::SPUContext& c = *w.spu;
    log(Log::Error, "spurs taskset %08X (%s): task %u on SPU %u stopped unexpectedly (exit %d, code 0x%X) at LS %05X: %s%s", ts.addr,
        ts.name.c_str(), task, w.index, int(e), c.exit_code, c.pc, spu::disassemble(spu::ls_read32(c, c.pc), c.pc).c_str(),
        c.fault.empty() ? "" : (" - " + c.fault).c_str());
    for (int r = 0; r < 8; r++)
        log(Log::Error, "  $%d = %08X %08X %08X %08X", r, c.gpr[r].w[3], c.gpr[r].w[2], c.gpr[r].w[1], c.gpr[r].w[0]);
    spu::dump_fault_now(c, "task stopped");
}

// Removes a task from every bitset (exit or fault). Caller holds ts.m; takes the line lock.
void destroy_task(Taskset& ts, u32 task) {
    u32 n;
    {
        spu::LineLock ll(ts.addr);
        u8* t = B() + ts.addr;
        TsState st = TsState::load(t);
        st.running.clear(task); st.ready.clear(task); st.pending.clear(task); st.enabled.clear(task);
        st.signalled.clear(task); st.waiting.clear(task);
        st.store(t);
        n = st.runnable().count();
    }
    ts.saved.erase(task);
    ts.yielded.erase(task);
    spu::notify_reservation_waiters(ts.addr, 128);
    publish_ready(ts, n);
}

} // namespace

void taskset_dispatch(Worker& w, int wid, u32 tsaddr) {
    Taskset* tsp = find_taskset(tsaddr);
    if (!tsp) { log(Log::Error, "spurs: workload %d is a taskset at %08X that no longer exists", wid, tsaddr); return; }
    Taskset& ts = *tsp;
    spu::SPUContext& c = *w.spu;
    Spurs& s = *ts.s;
    w.loaded_wid = -1;  // the task region replaces whatever policy module was in this LS
    w.pm_size = 0;
    for (;;) {
        // Another workload may be due on this SPU (the kernel's selection as if we were idle).
        {
            std::lock_guard<std::mutex> lk(s.m);
            spu::LineLock ll(s.addr);
            int best = w.select(wid);
            if (best >= 0 && best != wid) return;
        }
        // Select a task: round robin over the runnable set from the last scheduled task.
        u32 task = kMaxTasks;
        bool resume = false;
        {
            std::lock_guard<std::mutex> lk(ts.m);
            u32 n;
            {
                spu::LineLock ll(ts.addr);
                u8* t = B() + ts.addr;
                TsState st = TsState::load(t);
                Bits128 r = st.runnable();
                u8 last = t[TS_LAST_SCHEDULED];
                for (u32 k = 1; k <= kMaxTasks; k++) {
                    u32 c = (last + k) % kMaxTasks;
                    if (r.test(c)) { task = c; break; }
                }
                if (task != kMaxTasks) {
                    resume = st.waiting.test(task);
                    st.running.set(task);
                    st.pending.clear(task);
                    st.ready.clear(task);
                    st.waiting.clear(task);
                    // A task that blocked in WAIT_SIGNAL is resumed by its signal and consumes it; a
                    // yielded task keeps a pending signal for its next wait.
                    if (resume && st.signalled.test(task) && !ts.yielded.count(task)) st.signalled.clear(task);
                    t[TS_LAST_SCHEDULED] = u8(task);
                    st.store(t);
                }
                n = st.runnable().count();
            }
            ts.yielded.erase(task);
            spu::notify_reservation_waiters(ts.addr, 128);
            publish_ready(ts, n);
            if (task == kMaxTasks) return;  // nothing to run: back to the kernel
            ts.dispatches++;
        }
        w.running_task.store(int(task), std::memory_order_release);
        bool exited = false;

        // Load or restore the task
        u32 entry = 0, lowest = kTaskTop;
        const u8* ti = B() + ts.addr + TS_TASK_INFO + task * TI_SIZE;
        const u32 elf = u32(read_be64(ti + TI_ELF));
        bool ok;
        if (resume) {
            std::lock_guard<std::mutex> lk(ts.m);
            ok = restore_context(w, ts, task);
            if (!ok) log(Log::Error, "spurs taskset %08X: task %u has no saved context to resume", ts.addr, task);
            lowest = kTaskTop;
        } else {
            std::memset(c.ls + kTaskTop, 0, kTaskBottom - kTaskTop);
            ok = load_task_elf(c, elf, entry, lowest, false);
            if (!ok) log(Log::Error, "spurs taskset %08X: task %u: cannot load the SPU ELF at %08X", ts.addr, task, elf);
            for (auto& r : c.gpr) r = v128{};
            c.gpr[3] = be_quad(ti + TI_ARGS);
            c.gpr[4].d[1] = read_be64(B() + ts.addr + TS_ARGS);
            c.gpr[4].d[0] = ts.s->addr;
            c.pc = entry;
            c.event_mask = 0;
            c.tag_mask = 0;
            if (spurs_ie_reset()) c.int_enabled = false;
        }
        if (!ok) {
            std::lock_guard<std::mutex> lk(ts.m);
            destroy_task(ts, task);
            w.running_task.store(-1, std::memory_order_release);
            continue;
        }
        setup_task_context(w, ts, task, lowest);
        strace::ev('T', nullptr, task, (resume ? 0x100u : 0u) | u32(wid));  // (T / t: a task runs on this worker until syscall t)
        if (!resume) {
            static int logged = 0;
            if (logged++ < 16)
                log(Log::Info, "spurs taskset %08X (%s): task %u starts on SPU %u: elf %08X entry %05X, args %08X %08X %08X %08X", ts.addr,
                    ts.name.c_str(), task, w.index, elf, entry, c.gpr[3].w[3], c.gpr[3].w[2], c.gpr[3].w[1], c.gpr[3].w[0]);
        }

        // Run the task until it exits, waits or yields the SPU
        for (;;) {
            spu::Exit e = spu::run(c);
            if (e == spu::Exit::Requested) { w.running_task.store(-1, std::memory_order_release); return; }
            if (e == spu::Exit::Stop && c.exit_code == kStopTaskSyscall) {
                const u32 num = c.gpr[3].w[3], arg = c.gpr[4].w[3], lr = c.gpr[0].w[3];
                strace::ev('t', nullptr, task, num & 0xF);
                switch (num & 0xF) {
                case SYS_EXIT: {
                    const u32 code = spu::ls_read32(c, 0x2FD0);
                    std::lock_guard<std::mutex> lk(ts.m);
                    ts.exits++;
                    static int logged = 0;
                    if (logged++ < 16 || code) log(code ? Log::Warn : Log::Info, "spurs taskset %08X (%s): task %u exited (code %u) on SPU %u", ts.addr, ts.name.c_str(), task, code, w.index);
                    {
                        std::lock_guard<std::mutex> le(g_exit_mutex);
                        if (auto it = g_exit_containers.find({ts.addr, task}); it != g_exit_containers.end()) {
                            static std::atomic<u32> unwritten{0};
                            if (unwritten.fetch_add(1) < 8)
                                log(Log::Info, "spurs taskset %08X: task %u exit code %u not written to its container %08X (layout unknown)", ts.addr, task,
                                    code, it->second);
                            g_exit_containers.erase(it);
                        }
                    }
                    destroy_task(ts, task);
                    exited = true;
                    goto next_task;
                }
                case SYS_YIELD: {
                    bool switch_wl;
                    {
                        std::lock_guard<std::mutex> lk(s.m);
                        spu::LineLock ll(s.addr);
                        int best = w.select(wid);
                        switch_wl = best >= 0 && best != wid;
                    }
                    bool keep;
                    {
                        std::lock_guard<std::mutex> lk(ts.m);
                        u32 n = 0;
                        {
                            spu::LineLock ll(ts.addr);
                            u8* t = B() + ts.addr;
                            TsState st = TsState::load(t);
                            keep = !switch_wl && !st.runnable().any();  // nobody else wants the SPU
                            if (!keep) {
                                ts.yields++;
                                save_context(w, ts, task, lr);
                                ts.yielded.insert(task);
                                st.running.clear(task);
                                st.waiting.set(task);
                                st.ready.set(task);  // runnable again without a signal
                                st.store(t);
                                n = st.runnable().count();
                            }
                        }
                        if (!keep) {
                            spu::notify_reservation_waiters(ts.addr, 128);
                            publish_ready(ts, n);
                        }
                    }
                    if (!keep) goto next_task;
                    c.gpr[3] = v128{};
                    c.pc = lr & 0x3FFFC;
                    precise_sleep_for(std::chrono::microseconds(10));  // the task polls; spare the host core
                    continue;
                }
                case SYS_WAIT_SIGNAL: {
                    std::lock_guard<std::mutex> lk(ts.m);
                    u32 n;
                    bool had_signal;
                    {
                        spu::LineLock ll(ts.addr);
                        u8* t = B() + ts.addr;
                        TsState st = TsState::load(t);
                        had_signal = st.signalled.test(task);
                        if (had_signal) {  // the signal came first
                            st.signalled.clear(task);
                        } else {
                            ts.waits++;
                            save_context(w, ts, task, lr);
                            st.running.clear(task);
                            st.waiting.set(task);
                        }
                        st.store(t);
                        n = st.runnable().count();
                    }
                    spu::notify_reservation_waiters(ts.addr, 128);
                    publish_ready(ts, n);
                    if (had_signal) {
                        c.gpr[3] = v128{};
                        c.pc = lr & 0x3FFFC;
                        continue;
                    }
                    goto next_task;
                }
                case SYS_POLL: {
                    u32 rc = 0;
                    {
                        std::lock_guard<std::mutex> lk(s.m);
                        spu::LineLock ll(s.addr);
                        int best = w.select(wid);
                        if (best >= 0 && best != wid) rc |= POLL_FOUND_WORKLOAD;
                    }
                    {
                        std::lock_guard<std::mutex> lk(ts.m);
                        spu::LineLock ll(ts.addr);
                        if (TsState::load(B() + ts.addr).runnable().any()) rc |= POLL_FOUND_TASK;
                    }
                    c.gpr[3] = v128{};
                    c.gpr[3].w[3] = rc;
                    c.pc = lr & 0x3FFFC;
                    continue;
                }
                case SYS_RECV_WKL_FLAG: {
                    static int logged = 0;
                    if (logged++ < 4) log(Log::Warn, "spurs taskset %08X (%s): task %u waits for the workload flag (arg %u): not supported, the task sleeps", ts.addr, ts.name.c_str(), task, arg);
                    std::lock_guard<std::mutex> lk(ts.m);
                    u32 n;
                    {
                        spu::LineLock ll(ts.addr);
                        u8* t = B() + ts.addr;
                        TsState st = TsState::load(t);
                        save_context(w, ts, task, lr);
                        st.running.clear(task);
                        st.waiting.set(task);
                        t[TS_WKL_FLAG_WAIT_TASK] = u8(task);
                        st.store(t);
                        n = st.runnable().count();
                    }
                    publish_ready(ts, n);
                    goto next_task;
                }
                default:
                    log(Log::Warn, "spurs taskset %08X: task %u made unknown syscall %u (arg %08X)", ts.addr, task, num, arg);
                    c.gpr[3] = v128{};
                    c.gpr[3].w[3] = CELL_SPURS_TASK_ERROR_NOSYS;
                    c.pc = lr & 0x3FFFC;
                    continue;
                }
            }
            if (e == spu::Exit::Stop && (c.exit_code == 0x102 || c.exit_code == 0x101)) {
                // sys_spu_thread_exit / group exit: the task's runtime ended like an SPU thread
                u32 code = 0;
                spu::pop_out_mbox(c, code);
                log(Log::Warn, "spurs taskset %08X (%s): task %u ended with stop 0x%X (exit code %u) instead of the exit syscall", ts.addr,
                    ts.name.c_str(), task, c.exit_code, code);
                std::lock_guard<std::mutex> lk(ts.m);
                destroy_task(ts, task);
                goto next_task;
            }
            // fault / halt / unknown stop
            log_task_fault(w, ts, task, e);
            {
                std::lock_guard<std::mutex> lk(ts.m);
                destroy_task(ts, task);
            }
            goto next_task;
        }
    next_task:
        w.running_task.store(-1, std::memory_order_release);
        // RFOM_SPURS_EXIT_DELAY_US=<n> (test of cellSpursJoinTaskset's wait): this worker lingers in the taskset after
        // a task's exit, when the game may already join and free it.
        static const int linger = [] { const char* e = std::getenv("RFOM_SPURS_EXIT_DELAY_US"); return e ? std::atoi(e) : 0; }();
        if (RFOM_UNLIKELY(linger > 0) && exited) precise_sleep_for(std::chrono::microseconds(linger));
    }
}

bool taskset_port_event(Spurs& s, u8 port, u32 data0, u32 data1) {
    bool hit;
    {
        std::lock_guard<std::mutex> lk(s.m);
        hit = s.flag_ports.count(port) || s.lfq_ports.count(port);
    }
    if (!hit) return false;
    (void)data0; (void)data1;
    {
        std::lock_guard<std::mutex> lk(g_wait_mutex);
    }
    g_wait_cv.notify_all();
    return true;
}

void taskset_dump(Spurs& s) {
    std::unique_lock<std::mutex> lk(g_ts_mutex, std::try_to_lock);  // a dump must never hang on a busy lock
    if (!lk.owns_lock()) { std::fprintf(stderr, "[dump] tasksets: registry busy\n"); return; }
    for (auto& [addr, ts] : g_tasksets) {
        if (ts->s != &s) continue;
        TsState st = TsState::load(B() + addr);
        std::fprintf(stderr, "[dump] taskset %08X (%s) wid %u: enabled %016llX%016llX running %016llX%016llX pending %016llX%016llX ready %016llX%016llX "
                     "signalled %016llX%016llX waiting %016llX%016llX; %llu dispatches, %llu exits, %llu yields, %llu waits, %zu saved contexts\n",
                     addr, ts->name.c_str(), ts->wid, (unsigned long long)st.enabled.hi, (unsigned long long)st.enabled.lo,
                     (unsigned long long)st.running.hi, (unsigned long long)st.running.lo, (unsigned long long)st.pending.hi, (unsigned long long)st.pending.lo,
                     (unsigned long long)st.ready.hi, (unsigned long long)st.ready.lo, (unsigned long long)st.signalled.hi, (unsigned long long)st.signalled.lo,
                     (unsigned long long)st.waiting.hi, (unsigned long long)st.waiting.lo, (unsigned long long)ts->dispatches, (unsigned long long)ts->exits,
                     (unsigned long long)ts->yields, (unsigned long long)ts->waits, ts->saved.size());
    }
}

namespace {

// --- PPU side: tasksets ------------------------------------------------------------------------
std::string guest_str(const u8* base, u32 addr, size_t max = 48) {
    std::string r;
    for (size_t i = 0; addr && mem::is_committed(addr + u32(i)) && i < max && base[addr + i]; i++) r += char(base[addr + i]);
    return r;
}

// _cellSpursTasksetAttributeInitialize(attr, revision, sdkVersion, u64 args, const u8 priority[8], maxContention)
void _cellSpursTasksetAttributeInitialize(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[3]), prio = u32(ctx.r[7]);
    if (!attr || !prio) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (attr & 7) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    for (int i = 0; i < 8; i++) if (base[prio + i] > 0xF) { ctx.r[3] = CELL_SPURS_TASK_ERROR_INVAL; return; }
    std::memset(base + attr, 0, TSA_BYTES);
    write_be32(base + attr + TSA_REVISION, u32(ctx.r[4]));
    write_be32(base + attr + TSA_SDK, u32(ctx.r[5]));
    write_be64(base + attr + TSA_ARGS, ctx.r[6]);
    std::memcpy(base + attr + TSA_PRIORITY, base + prio, 8);
    write_be32(base + attr + TSA_MAX_CONTENTION, u32(ctx.r[8]));
    write_be32(base + attr + TSA_SIZE_FIELD, TS_SIZE);
    ctx.r[3] = CELL_OK;
}

void cellSpursTasksetAttributeSetName(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[3]), name = u32(ctx.r[4]);
    if (!attr || !name) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    write_be32(base + attr + TSA_NAME, name);
    ctx.r[3] = CELL_OK;
}

void cellSpursTasksetAttributeSetTasksetSize(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[3]), size = u32(ctx.r[4]);
    if (!attr) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (size != TS_SIZE && size != 10496) { ctx.r[3] = CELL_SPURS_TASK_ERROR_INVAL; return; }
    write_be32(base + attr + TSA_SIZE_FIELD, size);
    ctx.r[3] = CELL_OK;
}

void cellSpursTasksetAttributeEnableClearLS(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[3]);
    if (!attr) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    write_be32(base + attr + TSA_ENABLE_CLEAR_LS, u32(ctx.r[4]) ? 1 : 0);
    ctx.r[3] = CELL_OK;
}

u32 create_taskset(u8* base, u32 spurs_addr, u32 taskset, u64 args, u32 prio, u32 max_contention, const std::string& name, u32 size, bool clear_ls) {
    Spurs* s = find(spurs_addr);
    if (!spurs_addr || !taskset) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if ((spurs_addr & 127) || (taskset & 127)) return CELL_SPURS_TASK_ERROR_ALIGN;
    if (!s) return CELL_SPURS_TASK_ERROR_SRCH;
    if (size != TS_SIZE && size != 10496) return CELL_SPURS_TASK_ERROR_INVAL;
    if (!mem::is_committed(taskset) || !mem::is_committed(taskset + size - 1)) return CELL_SPURS_TASK_ERROR_FAULT;
    std::memset(base + taskset, 0, size);
    write_be64(base + taskset + TS_SPURS, spurs_addr);
    write_be64(base + taskset + TS_ARGS, args);
    base[taskset + TS_ENABLE_CLEAR_LS] = clear_ls ? 1 : 0;
    base[taskset + TS_WKL_FLAG_WAIT_TASK] = 0x80;
    write_be32(base + taskset + TS_SIZE_FIELD, size);
    // The workload: no policy module image (the HLE runs it); pm / data = the taskset itself.
    u32 wid_tmp_addr = taskset + TS_WID;
    std::string wname = "SPURS_TASKSET/" + (name.empty() ? std::string("no name") : name);
    u32 r = add_workload(base, s, wid_tmp_addr, taskset, size, taskset, prio, 1, max_contention ? max_contention : kMaxSpus, wname.c_str());
    if (r != CELL_OK) return r == CELL_SPURS_POLICY_MODULE_ERROR_AGAIN ? CELL_SPURS_TASK_ERROR_AGAIN : r;
    u32 wid = read_be32(base + taskset + TS_WID);
    auto ts = std::make_unique<Taskset>();
    ts->addr = taskset;
    ts->s = s;
    ts->wid = wid;
    ts->name = name;
    {
        std::lock_guard<std::mutex> lk(g_ts_mutex);
        g_tasksets[taskset] = std::move(ts);
    }
    {
        std::lock_guard<std::mutex> lk(s->m);
        s->taskset_of_wid[wid] = taskset;
    }
    // (a taskset started by an audio thread, see lv2_thread.cpp: its tasks must not wait behind busy cores either)
    if (lv2::ppu_thread_is_urgent() && !s->urgent.exchange(true))
        log(Log::Info, "spurs %08X: tasksets come from a raised-priority thread; its SPU workers run at a raised host priority", spurs_addr);
    static std::atomic<u64> created{0};  // (logged like cellSpursAddWorkload: the first 64, then every 1,000th)
    if (const u64 nth = created.fetch_add(1); nth < 64 || nth % 1000 == 0)
    log(Log::Info, "cellSpursCreateTaskset(%08X, spurs %08X): \"%s\" wid %u, args %llX, max contention %u, priority %02X%02X%02X%02X%02X%02X%02X%02X", taskset,
        spurs_addr, name.c_str(), wid, (unsigned long long)args, max_contention, base[prio], base[prio + 1], base[prio + 2], base[prio + 3],
        base[prio + 4], base[prio + 5], base[prio + 6], base[prio + 7]);
    return CELL_OK;
}

// cellSpursCreateTasksetWithAttribute(spurs, taskset, attr)
void cellSpursCreateTasksetWithAttribute(PPUContext& ctx, u8* base) {
    u32 attr = u32(ctx.r[5]);
    if (!attr) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (attr & 7) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    if (read_be32(base + attr + TSA_REVISION) != 1) { ctx.r[3] = CELL_SPURS_TASK_ERROR_INVAL; return; }
    ctx.r[3] = create_taskset(base, u32(ctx.r[3]), u32(ctx.r[4]), read_be64(base + attr + TSA_ARGS), attr + TSA_PRIORITY,
                              read_be32(base + attr + TSA_MAX_CONTENTION), guest_str(base, read_be32(base + attr + TSA_NAME)),
                              read_be32(base + attr + TSA_SIZE_FIELD), read_be32(base + attr + TSA_ENABLE_CLEAR_LS) != 0);
}

// cellSpursCreateTaskset(spurs, taskset, u64 args, const u8 priority[8], maxContention)
void cellSpursCreateTaskset(PPUContext& ctx, u8* base) {
    if (!ctx.r[6]) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    ctx.r[3] = create_taskset(base, u32(ctx.r[3]), u32(ctx.r[4]), ctx.r[5], u32(ctx.r[6]), u32(ctx.r[7]), "", TS_SIZE, false);
}

// cellSpursCreateTask(taskset, u32* taskId, elf, context, size, lsPattern*, argument*)
thread_local u32 g_last_created_task = 0;  // (cellSpursCreateTaskWithAttribute: the id when the game passes no id pointer)

void cellSpursCreateTask(PPUContext& ctx, u8* base) {
    u32 taskset = u32(ctx.r[3]), ptid = u32(ctx.r[4]), elf = u32(ctx.r[5]), context = u32(ctx.r[6]), size = u32(ctx.r[7]);
    u32 pattern = u32(ctx.r[8]), argument = u32(ctx.r[9]);
    if (!taskset || !elf) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if ((taskset & 127) || (elf & 15) || (context & 127)) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    Taskset* ts = find_taskset(taskset);
    if (!ts) { ctx.r[3] = CELL_SPURS_TASK_ERROR_SRCH; return; }
    u32 alloc_ls_blocks = 0;
    if (context) {
        if (size < kTaskExecutionContextSize) { ctx.r[3] = CELL_SPURS_TASK_ERROR_INVAL; return; }
        alloc_ls_blocks = size > 0x3D400 ? 0x7A : ((size - 0x400) >> 11);
        if (pattern) {
            Bits128 lp = ld128(base + pattern);
            if (lp.count() > alloc_ls_blocks || (lp.hi & 0xFC00000000000000ull)) { ctx.r[3] = CELL_SPURS_TASK_ERROR_INVAL; return; }
        }
    }
    u32 id, n;
    {
        std::lock_guard<std::mutex> lk(ts->m);
        {   // allocate the slot (enabled bit); the task is not runnable yet
            spu::LineLock ll(taskset);
            u8* t = base + taskset;
            TsState st = TsState::load(t);
            for (id = 0; id < kMaxTasks && st.enabled.test(id); id++) {}
            if (id == kMaxTasks) { ctx.r[3] = CELL_SPURS_TASK_ERROR_AGAIN; return; }
            st.enabled.set(id);
            st.store(t);
        }
        {   // its TaskInfo (another line)
            u8* ti = base + taskset + TS_TASK_INFO + id * TI_SIZE;
            spu::LineLock li(taskset + TS_TASK_INFO + id * TI_SIZE);
            std::memset(ti, 0, TI_SIZE);
            if (argument) std::memcpy(ti + TI_ARGS, base + argument, 16);
            write_be64(ti + TI_ELF, elf);
            write_be64(ti + TI_CONTEXT, u64(context) | alloc_ls_blocks);
            if (pattern) std::memcpy(ti + TI_LS_PATTERN, base + pattern, 16);
        }
        {   // task_start: pending ready
            spu::LineLock ll(taskset);
            u8* t = base + taskset;
            TsState st = TsState::load(t);
            st.pending.set(id);
            st.store(t);
            n = st.runnable().count();
        }
        spu::notify_reservation_waiters(taskset, 128);
        publish_ready(*ts, n);
    }
    if (ptid) st32(base, ptid, id);
    g_last_created_task = id;
    // (logged for the first 64 tasks, then every 10,000th: Killzone 2 creates a Havok task per job, 131,000 in 8 minutes)
    static std::atomic<u64> created{0};
    const u64 nth = created.fetch_add(1);
    if (nth < 64 || nth % 10000 == 0)
    log(Log::Info, "cellSpursCreateTask(%08X \"%s\"): task %u, elf %08X, context %08X+0x%X (%u LS blocks), ls pattern %016llX%016llX, args %08X %08X %08X %08X",
        taskset, ts->name.c_str(), id, elf, context, size, alloc_ls_blocks, pattern ? (unsigned long long)read_be64(base + pattern) : 0ull,
        pattern ? (unsigned long long)read_be64(base + pattern + 8) : 0ull, argument ? read_be32(base + argument) : 0,
        argument ? read_be32(base + argument + 4) : 0, argument ? read_be32(base + argument + 8) : 0, argument ? read_be32(base + argument + 12) : 0);
    ctx.r[3] = CELL_OK;
}

// --- task attributes (Killzone 2's Havok taskset, 2026-11-10) -------------------------------------------------
// CellSpursTaskAttribute (256 bytes, 16-aligned) is only read through this API, so its layout is the runtime's
// own: the cellSpursCreateTask arguments, the LS pattern and argument copied in (as the SDK copies them), and
// the exit code container. CellSpursTaskExitCode (128 bytes, 128-aligned): the game imports no
// cellSpursTaskExitCodeGet / TryGet, so the container is recorded and a task's exit is logged as not written
// there (its internal layout is not known here).
constexpr u32 TA_MAGIC = 0x00, TA_ELF = 0x08, TA_CONTEXT = 0x10, TA_SIZE = 0x18, TA_HAS = 0x1C, TA_PATTERN = 0x20, TA_ARGS = 0x30,
              TA_EXIT_CODE = 0x40, kTaskAttrMagic = 0x52544154;  // 'RTAT'

// _cellSpursTaskAttributeInitialize(attr, revision, sdkVersion, elf, lsPattern*, argument*): six arguments at SDK 2.40
// (Havok's sub_007F80C0: (attr, 1, 0x240001, elf, 0, &args[i])); no context here (the SDK sets one separately,
// with calls Killzone 2 does not import). The fifth is null in every call seen and is taken as the LS pattern.
// A first version read eight arguments (context, size, pattern, argument): the per-task argument landed in
// the size, every Havok task started with zero arguments and DMAed from 0 (kz2_boot11).
void _cellSpursTaskAttributeInitialize(PPUContext& ctx, u8* base) {
    const u32 attr = u32(ctx.r[3]), elf = u32(ctx.r[6]), pattern = u32(ctx.r[7]), argument = u32(ctx.r[8]);
    const u32 context = 0, size = 0;
    if (!attr || !elf) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if ((attr & 15) || (elf & 15)) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    u8* a = base + attr;
    std::memset(a, 0, 256);
    write_be32(a + TA_MAGIC, kTaskAttrMagic);
    write_be64(a + TA_ELF, elf);
    write_be64(a + TA_CONTEXT, context);
    write_be32(a + TA_SIZE, size);
    write_be32(a + TA_HAS, (pattern ? 1u : 0u) | (argument ? 2u : 0u));
    if (pattern) std::memcpy(a + TA_PATTERN, base + pattern, 16);
    if (argument) std::memcpy(a + TA_ARGS, base + argument, 16);
    ctx.r[3] = CELL_OK;
}

// cellSpursTaskAttributeSetExitCodeContainer(attr, CellSpursTaskExitCode* exitCode)
void cellSpursTaskAttributeSetExitCodeContainer(PPUContext& ctx, u8* base) {
    const u32 attr = u32(ctx.r[3]), exit_code = u32(ctx.r[4]);
    if (!attr) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if ((attr & 15) || (exit_code & 127)) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    write_be32(base + attr + TA_EXIT_CODE, exit_code);
    ctx.r[3] = CELL_OK;
}

// cellSpursTaskExitCodeInitialize(CellSpursTaskExitCode* exitCode)
void cellSpursTaskExitCodeInitialize(PPUContext& ctx, u8* base) {
    const u32 e = u32(ctx.r[3]);
    if (!e) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (e & 127) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    std::memset(base + e, 0, 128);
    ctx.r[3] = CELL_OK;
}

// cellSpursCreateTaskWithAttribute(taskset, u32* taskId, const CellSpursTaskAttribute* attr): cellSpursCreateTask
// with the attribute's arguments (its pattern / argument copies are in guest memory, inside the attribute).
void cellSpursCreateTaskWithAttribute(PPUContext& ctx, u8* base) {
    const u32 taskset = u32(ctx.r[3]), ptid = u32(ctx.r[4]), attr = u32(ctx.r[5]);
    if (!taskset || !attr) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    const u8* a = base + attr;
    if (read_be32(a + TA_MAGIC) != kTaskAttrMagic) {
        log(Log::Warn, "cellSpursCreateTaskWithAttribute(%08X): attribute %08X was not initialised here", taskset, attr);
        ctx.r[3] = CELL_SPURS_TASK_ERROR_INVAL;
        return;
    }
    const u32 has = read_be32(a + TA_HAS), exit_code = read_be32(a + TA_EXIT_CODE);
    ctx.r[5] = read_be64(a + TA_ELF);
    ctx.r[6] = read_be64(a + TA_CONTEXT);
    ctx.r[7] = read_be32(a + TA_SIZE);
    ctx.r[8] = (has & 1) ? attr + TA_PATTERN : 0;
    ctx.r[9] = (has & 2) ? attr + TA_ARGS : 0;
    cellSpursCreateTask(ctx, base);
    if (u32(ctx.r[3]) == CELL_OK && exit_code) {
        std::lock_guard<std::mutex> lk(g_exit_mutex);
        g_exit_containers[{taskset, g_last_created_task}] = exit_code;
    }
}

// Sends a signal to a task: a waiting task becomes runnable, a running one skips its next wait.
u32 send_signal(u8* base, u32 taskset, u32 task) {
    if (!taskset) return CELL_SPURS_TASK_ERROR_NULL_POINTER;
    if (taskset & 127) return CELL_SPURS_TASK_ERROR_ALIGN;
    if (task >= kMaxTasks) return CELL_SPURS_TASK_ERROR_INVAL;
    Taskset* ts = find_taskset(taskset);
    if (!ts) return CELL_SPURS_TASK_ERROR_SRCH;
    std::lock_guard<std::mutex> lk(ts->m);
    u32 n;
    {
        spu::LineLock ll(taskset);
        u8* t = base + taskset;
        TsState st = TsState::load(t);
        if (!st.enabled.test(task)) return CELL_SPURS_TASK_ERROR_SRCH;
        st.signalled.set(task);
        st.store(t);
        n = st.runnable().count();
    }
    spu::notify_reservation_waiters(taskset, 128);
    publish_ready(*ts, n);
    return CELL_OK;
}

void _cellSpursSendSignal(PPUContext& ctx, u8* base) { ctx.r[3] = send_signal(base, u32(ctx.r[3]), u32(ctx.r[4])); }

// cellSpursJoinTaskset(taskset): waits until every task has exited, then removes the workload.
void cellSpursJoinTaskset(PPUContext& ctx, u8* base) {
    u32 taskset = u32(ctx.r[3]);
    Taskset* ts = find_taskset(taskset);
    if (!taskset) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (!ts) { ctx.r[3] = CELL_SPURS_TASK_ERROR_SRCH; return; }
    ppu_thread_will_block();
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        {
            spu::LineLock ll(taskset);
            if (!ld128(base + taskset + TS_ENABLED).any()) break;
        }
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(30)) {
            log(Log::Warn, "cellSpursJoinTaskset(%08X \"%s\"): tasks still enabled after 30 s, giving up the wait", taskset, ts->name.c_str());
            break;
        }
        precise_sleep_for(std::chrono::microseconds(200));
    }
    // The last task is marked done before its worker leaves the taskset (it looks for another task first), and a
    // worker may have selected the workload without having entered it. Stop the selection, then wait for those workers:
    // they still use the Taskset, the guest's CellSpursTaskset and the workload id. (Dead Space Extraction joins ~100
    // tasksets a second; a worker read the freed one after ~38,000 joins, dse_visible15.)
    Spurs& s = *ts->s;
    const u32 wid = ts->wid;
    {
        std::lock_guard<std::mutex> lk(s.m);
        spu::LineLock ll(s.addr);
        u8* sp = base + s.addr;
        sp[SP_STATE1 + wid] = WKL_REMOVABLE;  // (not selected any more, the id not free yet)
        write_be32(sp + SP_ENABLED, read_be32(sp + SP_ENABLED) & ~(0x80000000u >> wid));
    }
    const auto t1 = std::chrono::steady_clock::now();
    bool left = true;
    for (u32 spins = 0; s.taskset_users[wid].load(std::memory_order_acquire) != 0; spins++) {
        if (std::chrono::steady_clock::now() - t1 > std::chrono::seconds(2)) { left = false; break; }
        if (spins < 64) std::this_thread::yield();
        else precise_sleep_for(std::chrono::microseconds(20));
    }
    {
        std::lock_guard<std::mutex> lk(g_ts_mutex);
        if (auto it = g_tasksets.find(taskset); it != g_tasksets.end()) {
            if (!left) {  // (never free what a worker still uses)
                log(Log::Warn, "cellSpursJoinTaskset(%08X): an SPU worker is still in the taskset after 2 s; its host state is kept", taskset);
                static std::vector<std::unique_ptr<Taskset>> kept;
                kept.push_back(std::move(it->second));
            }
            g_tasksets.erase(it);
        }
    }
    {
        std::lock_guard<std::mutex> lk(s.m);
        spu::LineLock ll(s.addr);
        s.taskset_of_wid[wid] = 0;
        base[s.addr + SP_STATE1 + wid] = WKL_NONE;
    }
    static std::atomic<u64> joined{0};
    if (const u64 nth = joined.fetch_add(1); nth < 64 || nth % 1000 == 0)
        log(Log::Info, "cellSpursJoinTaskset(%08X): workload removed (join %llu)", taskset, (unsigned long long)(nth + 1));
    ctx.r[3] = CELL_OK;
}

// cellSpursShutdownTaskset(taskset): the workload stops being scheduled once its tasks are done.
void cellSpursShutdownTaskset(PPUContext& ctx, u8* base) {
    u32 taskset = u32(ctx.r[3]);
    Taskset* ts = find_taskset(taskset);
    if (!taskset) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (!ts) { ctx.r[3] = CELL_SPURS_TASK_ERROR_SRCH; return; }
    Spurs& s = *ts->s;
    std::lock_guard<std::mutex> lk(s.m);
    spu::LineLock ll(s.addr);
    u8& st = base[s.addr + SP_STATE1 + ts->wid];
    if (st != WKL_RUNNABLE) { ctx.r[3] = CELL_SPURS_TASK_ERROR_STAT; return; }
    st = (base[s.addr + SP_CUR_CONTENTION + ts->wid] & 0xF) ? WKL_SHUTTING_DOWN : WKL_REMOVABLE;
    log(Log::Info, "cellSpursShutdownTaskset(%08X \"%s\")", taskset, ts->name.c_str());
    ctx.r[3] = CELL_OK;
}

void cellSpursGetTasksetId(PPUContext& ctx, u8* base) {
    u32 taskset = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!taskset || !out) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (!find_taskset(taskset)) { ctx.r[3] = CELL_SPURS_TASK_ERROR_SRCH; return; }
    st32(base, out, read_be32(base + taskset + TS_WID));
    ctx.r[3] = CELL_OK;
}

void cellSpursTasksetGetSpursAddress(PPUContext& ctx, u8* base) {
    u32 taskset = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!taskset || !out) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    st32(base, out, u32(read_be64(base + taskset + TS_SPURS)));
    ctx.r[3] = CELL_OK;
}

// cellSpursTasksetUnsetExceptionEventHandler(taskset) (Killzone 2, right after creating its tasksets): exception
// handlers are never called here (an SPU fault stops with a report), so there is nothing to remove.
void cellSpursTasksetUnsetExceptionEventHandler(PPUContext& ctx, u8*) {
    u32 taskset = u32(ctx.r[3]);
    if (!taskset) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (!find_taskset(taskset)) { ctx.r[3] = CELL_SPURS_TASK_ERROR_SRCH; return; }
    ctx.r[3] = CELL_OK;
}

// cellSpursLookUpTasksetAddress(spurs, u32* taskset, wid)
void cellSpursLookUpTasksetAddress(PPUContext& ctx, u8* base) {
    Spurs* s = find(u32(ctx.r[3]));
    u32 out = u32(ctx.r[4]), wid = u32(ctx.r[5]);
    if (!out) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (!s) { ctx.r[3] = CELL_SPURS_TASK_ERROR_SRCH; return; }
    if (wid >= kMaxWorkloads) { ctx.r[3] = CELL_SPURS_TASK_ERROR_INVAL; return; }
    u32 ts;
    {
        std::lock_guard<std::mutex> lk(s->m);
        ts = s->taskset_of_wid[wid];
    }
    if (!ts) { ctx.r[3] = CELL_SPURS_TASK_ERROR_SRCH; return; }
    st32(base, out, ts);
    ctx.r[3] = CELL_OK;
}

// cellSpursGetWorkloadInfo(spurs, wid, CellSpursWorkloadInfo* info). CellSpursWorkloadInfo (0x30 bytes):
// +0 u64 data, +8 u8 priority[8], +0x10 u32 policyModule, +0x14 u32 sizePolicyModule, +0x18 nameClass,
// +0x1C nameInstance, +0x20 contention, +0x21 minContention, +0x22 maxContention, +0x23 readyCount,
// +0x24 idleSpuRequest, +0x25 hasSignal, +0x28 shutdown hook, +0x2C hook argument.
// R2's WWS job manager polls this: a job array counts as finished once readyCount and contention
// are both 0 (JobArrayContainer::IsJobArrayFinished).
void cellSpursGetWorkloadInfo(PPUContext& ctx, u8* base) {
    Spurs* s = find(u32(ctx.r[3]));
    u32 wid = u32(ctx.r[4]), out = u32(ctx.r[5]);
    if (!out) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_NULL_POINTER; return; }
    if (!s) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_SRCH; return; }
    if (wid >= kMaxWorkloads) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_INVAL; return; }
    u8 o[0x30];
    {
        std::lock_guard<std::mutex> lk(s->m);
        spu::LineLock ll(s->addr);
        const u8* sp = base + s->addr;
        if (sp[SP_STATE1 + wid] == WKL_NONE) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_SRCH; return; }
        const u8* wi = base + info(*s, wid);
        std::memset(o, 0, sizeof o);
        std::memcpy(o, wi + 8, 8);                       // data
        std::memcpy(o + 8, wi + 0x18, 8);                // priority
        write_be32(o + 0x10, u32(read_be64(wi)));        // policy module
        write_be32(o + 0x14, read_be32(wi + 0x10));      // its size
        write_be32(o + 0x18, s->wkl_name_class[wid]);
        write_be32(o + 0x1C, s->wkl_name_instance[wid]);
        o[0x20] = sp[SP_CUR_CONTENTION + wid] & 0xF;
        o[0x21] = sp[SP_MIN_CONTENTION + wid];
        o[0x22] = sp[SP_MAX_CONTENTION + wid] & 0xF;
        o[0x23] = sp[SP_READY_COUNT + wid];
        o[0x24] = sp[SP_IDLE_OR_READY2 + wid];
        o[0x25] = (read_be16(sp + SP_SIGNAL1) & (0x8000 >> wid)) ? 1 : 0;
    }
    std::memcpy(base + out, o, sizeof o);
    ctx.r[3] = CELL_OK;
}

// cellSpursGetWorkloadData(spurs, u64* data, wid)
void cellSpursGetWorkloadData(PPUContext& ctx, u8* base) {
    Spurs* s = find(u32(ctx.r[3]));
    u32 out = u32(ctx.r[4]), wid = u32(ctx.r[5]);
    if (!out) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_NULL_POINTER; return; }
    if (!s) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_SRCH; return; }
    if (wid >= kMaxWorkloads) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_INVAL; return; }
    if (base[s->addr + SP_STATE1 + wid] == WKL_NONE) { ctx.r[3] = CELL_SPURS_POLICY_MODULE_ERROR_SRCH; return; }
    write_be64(base + out, read_be64(base + info(*s, wid) + 8));
    ctx.r[3] = CELL_OK;
}

// --- event flags ---------------------------------------------------------------------------------
// Wake-up of PPU waiters (SPU writes come through taskset_port_event, PPU writes call this).
void notify_waiters() {
    { std::lock_guard<std::mutex> lk(g_wait_mutex); }
    g_wait_cv.notify_all();
}

// _cellSpursEventFlagInitialize(spurs, taskset, eventFlag, clearMode, direction)
void _cellSpursEventFlagInitialize(PPUContext& ctx, u8* base) {
    u32 spurs_addr = u32(ctx.r[3]), taskset = u32(ctx.r[4]), ef = u32(ctx.r[5]), clear = u32(ctx.r[6]), dir = u32(ctx.r[7]);
    if ((!spurs_addr && !taskset) || !ef) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if ((spurs_addr & 127) || (taskset & 127) || (ef & 127)) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    if (dir > EF_ANY2ANY || clear > EF_CLEAR_MANUAL) { ctx.r[3] = CELL_SPURS_TASK_ERROR_INVAL; return; }
    if (taskset && read_be32(base + taskset + TS_WID) >= kMaxWorkloads) { ctx.r[3] = CELL_SPURS_TASK_ERROR_INVAL; return; }
    spu::LineLock ll(ef);
    std::memset(base + ef, 0, 128);
    base[ef + EF_DIRECTION] = u8(dir);
    base[ef + EF_CLEAR_MODE] = u8(clear);
    base[ef + EF_SPU_PORT] = EF_INVALID_PORT;
    if (taskset) write_be64(base + ef + EF_ADDR, taskset);
    else { base[ef + EF_IS_IWL] = 1; write_be64(base + ef + EF_ADDR, spurs_addr); }
    log(Log::Info, "cellSpursEventFlagInitialize(%08X): %s %08X, direction %u, clear mode %u", ef, taskset ? "taskset" : "spurs", taskset ? taskset : spurs_addr, dir, clear);
    ctx.r[3] = CELL_OK;
}

Spurs* flag_spurs(u8* base, u32 ef) {
    u32 addr = u32(read_be64(base + ef + EF_ADDR));
    if (!base[ef + EF_IS_IWL]) addr = u32(read_be64(base + addr + TS_SPURS));
    return find(addr);
}

// cellSpursEventFlagAttachLv2EventQueue(eventFlag): SPU -> PPU wake-ups need a SPURS event port.
void cellSpursEventFlagAttachLv2EventQueue(PPUContext& ctx, u8* base) {
    u32 ef = u32(ctx.r[3]);
    if (!ef) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (ef & 127) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    u8 dir = base[ef + EF_DIRECTION];
    if (dir != EF_SPU2PPU && dir != EF_ANY2ANY) { ctx.r[3] = CELL_SPURS_TASK_ERROR_PERM; return; }
    if (base[ef + EF_SPU_PORT] != EF_INVALID_PORT) { ctx.r[3] = CELL_SPURS_TASK_ERROR_STAT; return; }
    Spurs* s = flag_spurs(base, ef);
    if (!s) { ctx.r[3] = CELL_SPURS_TASK_ERROR_SRCH; return; }
    u8 port = 0xFF;
    {
        std::lock_guard<std::mutex> lk(s->m);
        for (u8 p = 0x10; p < 0x40; p++)
            if (!s->ports.count(p) && !s->flag_ports.count(p) && !s->lfq_ports.count(p)) { port = p; break; }
        if (port == 0xFF) { ctx.r[3] = CELL_SPURS_TASK_ERROR_AGAIN; return; }
        s->flag_ports[port] = ef;
    }
    {
        spu::LineLock ll(ef);
        base[ef + EF_SPU_PORT] = port;
        write_be32(base + ef + EF_EVENT_QUEUE_ID, kFakeQueueId);
        write_be32(base + ef + EF_EVENT_PORT_ID, kFakeQueueId);
    }
    log(Log::Info, "cellSpursEventFlagAttachLv2EventQueue(%08X): SPU port %u", ef, port);
    ctx.r[3] = CELL_OK;
}

void cellSpursEventFlagDetachLv2EventQueue(PPUContext& ctx, u8* base) {
    u32 ef = u32(ctx.r[3]);
    if (!ef) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (ef & 127) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    u8 port = base[ef + EF_SPU_PORT];
    if (port == EF_INVALID_PORT) { ctx.r[3] = CELL_SPURS_TASK_ERROR_STAT; return; }
    if (read_be16(base + ef + EF_PPU_WAIT_MASK) || base[ef + EF_PPU_PENDING_RECV]) { ctx.r[3] = CELL_SPURS_TASK_ERROR_BUSY; return; }
    if (Spurs* s = flag_spurs(base, ef)) {
        std::lock_guard<std::mutex> lk(s->m);
        s->flag_ports.erase(port);
    }
    spu::LineLock ll(ef);
    base[ef + EF_SPU_PORT] = EF_INVALID_PORT;
    write_be32(base + ef + EF_EVENT_QUEUE_ID, 0);
    write_be32(base + ef + EF_EVENT_PORT_ID, 0);
    ctx.r[3] = CELL_OK;
}

// cellSpursEventFlagWait / TryWait(eventFlag, u16* mask, mode)
void event_flag_wait(PPUContext& ctx, u8* base, bool block) {
    u32 ef = u32(ctx.r[3]), pmask = u32(ctx.r[4]), mode = u32(ctx.r[5]);
    if (!ef || !pmask) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (ef & 127) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    if (mode > EF_MODE_AND) { ctx.r[3] = CELL_SPURS_TASK_ERROR_INVAL; return; }
    u8 dir = base[ef + EF_DIRECTION];
    if (dir != EF_SPU2PPU && dir != EF_ANY2ANY) { ctx.r[3] = CELL_SPURS_TASK_ERROR_PERM; return; }
    if (block && base[ef + EF_SPU_PORT] == EF_INVALID_PORT) { ctx.r[3] = CELL_SPURS_TASK_ERROR_STAT; return; }
    const u16 mask = read_be16(base + pmask);
    u32 slot = 0;
    {
        spu::LineLock ll(ef);
        u8* f = base + ef;
        if (read_be16(f + EF_PPU_WAIT_MASK) || f[EF_PPU_PENDING_RECV]) { ctx.r[3] = CELL_SPURS_TASK_ERROR_BUSY; return; }
        u16 events = read_be16(f + EF_EVENTS);
        u16 relevant = events & mask;
        bool recv = mode == EF_MODE_OR ? relevant != 0 : (mask & ~events) == 0;
        if (recv) {
            if (f[EF_CLEAR_MODE] == EF_CLEAR_AUTO) write_be16(f + EF_EVENTS, u16(events & ~relevant));
            write_be16(base + pmask, relevant);
            spu::notify_reservation_waiters(ef, 128);
            ctx.r[3] = CELL_OK;
            return;
        }
        if (!block) { ctx.r[3] = CELL_SPURS_TASK_ERROR_BUSY; return; }
        if (dir == EF_ANY2ANY) {  // the PPU takes one of the 16 wait slots
            u16 used = read_be16(f + EF_SPU_TASK_USED_WAIT_SLOTS);
            for (slot = 0; slot < 16 && (used & (0x8000 >> slot)); slot++) {}
            if (slot == 16) { ctx.r[3] = CELL_SPURS_TASK_ERROR_BUSY; return; }
            write_be16(f + EF_SPU_TASK_USED_WAIT_SLOTS, u16(used | (0x8000 >> slot)));
        }
        write_be16(f + EF_PPU_WAIT_MASK, mask);
        f[EF_PPU_WAIT_SLOT_AND_MODE] = u8((slot << 4) | mode);
        spu::notify_reservation_waiters(ef, 128);
    }
    // Block until an SPU (or a PPU cellSpursEventFlagSet) delivers the events to our slot.
    ppu_thread_will_block();
    static int logged = 0;
    if (logged++ < 8) log(Log::Info, "cellSpursEventFlagWait(%08X, mask %04X, %s): waiting", ef, mask, mode == EF_MODE_OR ? "OR" : "AND");
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_wait_mutex);
            g_wait_cv.wait_for(lk, std::chrono::milliseconds(1));
        }
        spu::LineLock ll(ef);
        u8* f = base + ef;
        if (!f[EF_PPU_PENDING_RECV]) continue;
        u16 got = read_be16(f + EF_PENDING_RECV_TASK_EVENTS + 2 * slot);
        f[EF_PPU_PENDING_RECV] = 0;
        f[EF_PPU_WAIT_SLOT_AND_MODE] = 0;
        write_be16(f + EF_PPU_WAIT_MASK, 0);
        if (dir == EF_ANY2ANY) write_be16(f + EF_SPU_TASK_USED_WAIT_SLOTS, u16(read_be16(f + EF_SPU_TASK_USED_WAIT_SLOTS) & ~(0x8000 >> slot)));
        write_be16(base + pmask, got);
        spu::notify_reservation_waiters(ef, 128);
        if (logged <= 8) log(Log::Info, "cellSpursEventFlagWait(%08X): received %04X", ef, got);
        break;
    }
    ctx.r[3] = CELL_OK;
}
void cellSpursEventFlagWait(PPUContext& ctx, u8* base) { event_flag_wait(ctx, base, true); }
void cellSpursEventFlagTryWait(PPUContext& ctx, u8* base) { event_flag_wait(ctx, base, false); }

// cellSpursEventFlagSet(eventFlag, bits)
void cellSpursEventFlagSet(PPUContext& ctx, u8* base) {
    u32 ef = u32(ctx.r[3]);
    u16 bits = u16(ctx.r[4]);
    if (!ef) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (ef & 127) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    u8 dir = base[ef + EF_DIRECTION];
    if (dir != EF_PPU2SPU && dir != EF_ANY2ANY) { ctx.r[3] = CELL_SPURS_TASK_ERROR_PERM; return; }
    bool send = false;
    u16 pending_recv = 0;
    u8 task_ids[16], wkl_ids[16];
    u64 addr;
    bool iwl;
    {
        spu::LineLock ll(ef);
        u8* f = base + ef;
        u16 events = read_be16(f + EF_EVENTS), spu_pending = read_be16(f + EF_SPU_TASK_PENDING_RECV), ppu_mask = read_be16(f + EF_PPU_WAIT_MASK);
        u8 ppu_slot_mode = f[EF_PPU_WAIT_SLOT_AND_MODE];
        u16 to_clear = 0;
        const u16 all = events | bits;
        if (dir == EF_ANY2ANY && ppu_mask) {
            u16 rel = all & ppu_mask;
            if ((ppu_mask & ~rel) == 0 || ((ppu_slot_mode & 0xF) == EF_MODE_OR && rel)) {
                f[EF_PPU_PENDING_RECV] = 1;
                write_be16(f + EF_PPU_WAIT_MASK, 0);
                write_be16(f + EF_PENDING_RECV_TASK_EVENTS + 2 * (ppu_slot_mode >> 4), rel);
                to_clear |= rel;
                send = true;
            }
        }
        u16 used = read_be16(f + EF_SPU_TASK_USED_WAIT_SLOTS), wait_mode = read_be16(f + EF_SPU_TASK_WAIT_MODE);
        u16 relevant_slots = used & ~spu_pending;
        for (u32 slot = 0; slot < 16; slot++) {
            u16 sb = u16(0x8000 >> slot);
            if (!(relevant_slots & sb)) continue;
            u16 wmask = read_be16(f + EF_SPU_TASK_WAIT_MASK + 2 * slot);
            u16 rel = all & wmask;
            bool is_and = wait_mode & sb;
            if ((wmask & ~rel) == 0 || (!is_and && rel)) {
                to_clear |= rel;
                pending_recv |= sb;
                write_be16(f + EF_PENDING_RECV_TASK_EVENTS + 2 * slot, rel);
                task_ids[slot] = f[EF_WAITING_TASK_ID + slot];
                wkl_ids[slot] = f[EF_WAITING_TASK_WKL_ID + slot];
            }
        }
        u16 ev = all;
        if (f[EF_CLEAR_MODE] == EF_CLEAR_AUTO) ev &= ~to_clear;
        write_be16(f + EF_EVENTS, ev);
        write_be16(f + EF_SPU_TASK_PENDING_RECV, u16(spu_pending | pending_recv));
        addr = read_be64(f + EF_ADDR);
        iwl = f[EF_IS_IWL] != 0;
        spu::notify_reservation_waiters(ef, 128);
    }
    if (send) notify_waiters();
    u32 rc = CELL_OK;
    for (u32 slot = 0; slot < 16 && pending_recv; slot++) {
        if (!(pending_recv & (0x8000 >> slot))) continue;
        u32 taskset = u32(addr);
        if (iwl) {
            Spurs* s = find(u32(addr));
            taskset = 0;
            if (s && wkl_ids[slot] < kMaxWorkloads) { std::lock_guard<std::mutex> lk(s->m); taskset = s->taskset_of_wid[wkl_ids[slot]]; }
        }
        u32 r = taskset ? send_signal(base, taskset, task_ids[slot]) : CELL_SPURS_TASK_ERROR_SRCH;
        if (r != CELL_OK) { log(Log::Warn, "cellSpursEventFlagSet(%08X): signal to task %u of workload %u failed (%08X)", ef, task_ids[slot], wkl_ids[slot], r); rc = CELL_SPURS_TASK_ERROR_FATAL; }
    }
    ctx.r[3] = rc;
}

void cellSpursEventFlagClear(PPUContext& ctx, u8* base) {
    u32 ef = u32(ctx.r[3]);
    if (!ef) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (ef & 127) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    spu::LineLock ll(ef);
    write_be16(base + ef + EF_EVENTS, u16(read_be16(base + ef + EF_EVENTS) & ~u16(ctx.r[4])));
    spu::notify_reservation_waiters(ef, 128);
    ctx.r[3] = CELL_OK;
}

void cellSpursEventFlagGetDirection(PPUContext& ctx, u8* base) {
    u32 ef = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!ef || !out) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    st32(base, out, base[ef + EF_DIRECTION]);
    ctx.r[3] = CELL_OK;
}
void cellSpursEventFlagGetClearMode(PPUContext& ctx, u8* base) {
    u32 ef = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!ef || !out) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    st32(base, out, base[ef + EF_CLEAR_MODE]);
    ctx.r[3] = CELL_OK;
}
void cellSpursEventFlagGetTasksetAddress(PPUContext& ctx, u8* base) {
    u32 ef = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!ef || !out) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    st32(base, out, base[ef + EF_IS_IWL] ? 0 : u32(read_be64(base + ef + EF_ADDR)));
    ctx.r[3] = CELL_OK;
}

// --- lock-free queues ----------------------------------------------------------------------------
// The queue signals a blocked popper / pusher through eaSignal: a taskset (task id in the hs entry)
// or spurs | 1 (the entry then names the workload too: wid << 8 | task id — verified against the
// SPU-side pop code of the Edge zlib task; see docs).
u32 lfq_send_signal(u8* base, u64 ea_signal, u32 entry) {
    u32 taskset = u32(ea_signal & ~1ull);
    u32 task = entry & 0xFF;
    if (ea_signal & 1) {
        Spurs* s = find(taskset);
        u32 wid = (entry >> 8) & 0xFF;
        taskset = 0;
        if (s && wid < kMaxWorkloads) { std::lock_guard<std::mutex> lk(s->m); taskset = s->taskset_of_wid[wid]; }
        static int logged = 0;
        if (logged++ < 8) log(Log::Info, "spurs lfqueue: signal entry %04X -> workload %u task %u (taskset %08X)", entry, wid, task, taskset);
        if (!taskset) return CELL_SPURS_TASK_ERROR_SRCH;
    }
    return send_signal(base, taskset, task);
}

u32 clz16(u32 v) { return u32(std::countl_zero(u32(u16(v)))) - 16; }

// _cellSyncLFQueueGetPushPointer (PPU2SPU queues, no event queue): reserves the next push slot.
u32 lfq_get_push_pointer(u8* base, u32 q, s32& pointer, bool blocking) {
    const s32 depth = s32(read_be32(base + q + LQ_DEPTH));
    for (;;) {
        {
            spu::LineLock ll(q);
            u8* p = base + q;
            u16 h8 = read_be16(p + LQ_PUSH1 + 6), h1 = read_be16(p + LQ_POP1);
            s32 var2 = s16(h8);
            var2 -= s32(h1);
            if (var2 < 0) var2 += depth * 2;
            if (var2 < depth) {
                pointer = s16(h8);
                write_be16(p + LQ_PUSH1 + 6, u16(pointer + 1 >= depth * 2 ? 0 : pointer + 1));
                spu::notify_reservation_waiters(q, 128);
                return CELL_OK;
            }
            if (!blocking) return CELL_SYNC_ERROR_AGAIN;
        }
        precise_sleep_for(std::chrono::microseconds(50));  // full: wait for a popper
    }
}

// _cellSyncLFQueueCompletePushPointer: publishes the pushed slot; signals a blocked popper.
u32 lfq_complete_push_pointer(u8* base, u32 q, s32 pointer) {
    const s32 depth = s32(read_be32(base + q + LQ_DEPTH));
    for (;;) {
        u32 var6;
        u64 ea_signal;
        {
            spu::LineLock ll(q);
            u8* p = base + q;
            u16 pack = read_be16(p + LQ_PUSH2);
            u16 h5 = read_be16(p + LQ_PUSH1), h6 = read_be16(p + LQ_PUSH1 + 2);
            u16 pop_h1 = read_be16(p + LQ_POP1), pop_h4 = read_be16(p + LQ_POP1 + 6);
            s32 var1 = pointer - h5;
            if (var1 < 0) var1 += depth * 2;
            s32 var2 = s32(s16(pop_h4)) - s32(pop_h1);
            if (var2 < 0) var2 += depth * 2;
            s32 var9_ = 15 - var1;
            var9_ = (var9_ & 0x30) ? 0 : 1 << var9_;
            s32 var9 = s32(clz16(~(u32(var9_) | h6)));
            s32 var5 = h6 | var9_;
            var5 = (var9 & 0x30) ? 0 : var5 << var9;
            s32 var3 = h5 + var9;
            if (var3 >= depth * 2) var3 -= depth * 2;
            s32 var4 = ((pack >> 10) & 0x1F) - ((pack >> 5) & 0x1F);
            if (var4 < 0) var4 += 0x1E;
            if (var2 + var4 <= 15 && ((pack >> 10) & 0x1F) != (pack & 0x1F)) {
                s32 var11 = (pack >> 10) & 0x1F;
                if (var11 >= 15) var11 -= 15;
                u16 var12 = u16((pack >> 10) & 0x1F);
                var12 = var12 == 0x1D ? 0 : u16((var12 + 1) << 10);
                pack = u16((pack & 0x83FF) | var12);
                var6 = read_be16(p + LQ_HS1 + 2 * var11);
            } else {
                var6 = 0xFFFFFFFF;
            }
            write_be16(p + LQ_PUSH2, pack);
            if (var6 != 0xFFFFFFFF || (pack & 0x1F) == ((pack >> 10) & 0x1F)) {
                write_be16(p + LQ_PUSH1, u16(var3));
                write_be16(p + LQ_PUSH1 + 2, u16(var5));
                ea_signal = read_be64(p + LQ_EA_SIGNAL);
                spu::notify_reservation_waiters(q, 128);
                if (var6 == 0xFFFFFFFF) return CELL_OK;
            } else {
                spu::notify_reservation_waiters(q, 128);
                ea_signal = 0;
            }
        }
        if (ea_signal) return lfq_send_signal(base, ea_signal, var6);
        precise_sleep_for(std::chrono::microseconds(20));  // other pushers must complete first
    }
}

// _cellSyncLFQueueGetPopPointer (SPU2PPU queues)
u32 lfq_get_pop_pointer(u8* base, u32 q, s32& pointer, bool blocking) {
    const s32 depth = s32(read_be32(base + q + LQ_DEPTH));
    for (;;) {
        {
            spu::LineLock ll(q);
            u8* p = base + q;
            u16 h4 = read_be16(p + LQ_POP1 + 6), h5 = read_be16(p + LQ_PUSH1);
            s32 var2 = s16(h4);
            var2 = s32(h5) - var2;
            if (var2 < 0) var2 += depth * 2;
            if (var2 > 0) {
                pointer = s16(h4);
                write_be16(p + LQ_POP1 + 6, u16(pointer + 1 >= depth * 2 ? 0 : pointer + 1));
                spu::notify_reservation_waiters(q, 128);
                return CELL_OK;
            }
            if (!blocking) return CELL_SYNC_ERROR_AGAIN;
        }
        precise_sleep_for(std::chrono::microseconds(50));
    }
}

u32 lfq_complete_pop_pointer(u8* base, u32 q, s32 pointer) {
    const s32 depth = s32(read_be32(base + q + LQ_DEPTH));
    for (;;) {
        u32 var6;
        u64 ea_signal;
        {
            spu::LineLock ll(q);
            u8* p = base + q;
            u16 pack = read_be16(p + LQ_POP2);
            u16 h1 = read_be16(p + LQ_POP1), h2 = read_be16(p + LQ_POP1 + 2);
            u16 push_h5 = read_be16(p + LQ_PUSH1), push_h8 = read_be16(p + LQ_PUSH1 + 6);
            s32 var1 = pointer - h1;
            if (var1 < 0) var1 += depth * 2;
            s32 var2 = s32(s16(push_h8)) - s32(push_h5);
            if (var2 < 0) var2 += depth * 2;
            s32 var9_ = 15 - var1;
            var9_ = (var9_ & 0x30) ? 0 : 1 << var9_;
            s32 var9 = s32(clz16(~(u32(var9_) | h2)));
            s32 var5 = h2 | var9_;
            var5 = (var9 & 0x30) ? 0 : var5 << var9;
            s32 var3 = h1 + var9;
            if (var3 >= depth * 2) var3 -= depth * 2;
            s32 var4 = ((pack >> 10) & 0x1F) - ((pack >> 5) & 0x1F);
            if (var4 < 0) var4 += 0x1E;
            if (var2 + var4 > 15 || ((pack >> 10) & 0x1F) == (pack & 0x1F)) {
                var6 = 0xFFFFFFFF;
            } else {
                s32 var11 = (pack >> 10) & 0x1F;
                if (var11 >= 15) var11 -= 15;
                u16 var12 = u16((pack >> 10) & 0x1F);
                var12 = var12 == 0x1D ? 0 : u16((var12 + 1) << 10);
                pack = u16((pack & 0x83FF) | var12);
                var6 = read_be16(p + LQ_HS2 + 2 * var11);
            }
            write_be16(p + LQ_POP2, pack);
            if (var6 != 0xFFFFFFFF || (pack & 0x1F) == ((pack >> 10) & 0x1F)) {
                write_be16(p + LQ_POP1, u16(var3));
                write_be16(p + LQ_POP1 + 2, u16(var5));
                ea_signal = read_be64(p + LQ_EA_SIGNAL);
                spu::notify_reservation_waiters(q, 128);
                if (var6 == 0xFFFFFFFF) return CELL_OK;
            } else {
                spu::notify_reservation_waiters(q, 128);
                ea_signal = 0;
            }
        }
        if (ea_signal) return lfq_send_signal(base, ea_signal, var6);
        precise_sleep_for(std::chrono::microseconds(20));
    }
}

// _cellSpursLFQueueInitialize(spurs | taskset, queue, buffer, size, depth, direction)
void _cellSpursLFQueueInitialize(PPUContext& ctx, u8* base) {
    u32 owner = u32(ctx.r[3]), q = u32(ctx.r[4]), buffer = u32(ctx.r[5]), size = u32(ctx.r[6]), depth = u32(ctx.r[7]), dir = u32(ctx.r[8]);
    if (!q || (size && !buffer)) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if ((q & 127) || (buffer & 15)) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    if (size > 0x4000 || (size & 15) || !depth || depth > 0x7FFF || dir > 3) { ctx.r[3] = CELL_SPURS_TASK_ERROR_INVAL; return; }
    // HLE choice: ANY2ANY queues run the directional algorithm as PPU -> SPU. The SPU-side libspurs
    // code in the task ELFs branches on this byte, so both sides agree; the ANY2ANY variant
    // (push/pop from either side) is undocumented and R2's queues (Edge zlib requests) are pushed
    // by the PPU and popped by SPU tasks only. SPU pushes / PPU pops on such a queue would fail
    // with PERM and be logged.
    if (dir == LQ_ANY2ANY) {
        log(Log::Warn, "cellSpursLFQueueInitialize(%08X): ANY2ANY queue initialised as PPU2SPU (HLE: directional algorithm only)", q);
        dir = LQ_PPU2SPU;
    }
    spu::LineLock ll(q);
    u8* p = base + q;
    std::memset(p, 0, 128);
    write_be32(p + LQ_SIZE, size);
    write_be32(p + LQ_DEPTH, depth);
    write_be64(p + LQ_BUFFER, dir == LQ_ANY2ANY ? (u64(buffer) | 1) : u64(buffer));
    write_be32(p + LQ_DIRECTION, dir);
    write_be64(p + LQ_EA_SIGNAL, owner);
    if (dir == LQ_ANY2ANY) {
        p[LQ_BS] = p[LQ_BS + 1] = 0xFF;
        write_be32(p + LQ_V1, 0xFFFFFFFF);
        write_be16(p + LQ_PUSH2, 0xFFFF);
        write_be16(p + LQ_POP2, 0xFFFF);
    } else {
        write_be32(p + LQ_BS, 0xFFFFFFFF);
    }
    spu::notify_reservation_waiters(q, 128);
    log(Log::Info, "cellSpursLFQueueInitialize(%08X): owner %08X%s, buffer %08X, %u x %u bytes, direction %u", q, owner & ~1u, (owner & 1) ? " (spurs)" : " (taskset)",
        buffer, depth, size, dir);
    ctx.r[3] = CELL_OK;
}

Spurs* lfq_spurs(u8* base, u32 q) {
    u64 owner = read_be64(base + q + LQ_EA_SIGNAL);
    u32 addr = u32(owner & ~1ull);
    if (!(owner & 1)) addr = u32(read_be64(base + addr + TS_SPURS));
    return find(addr);
}

// cellSpursLFQueueAttachLv2EventQueue(queue): a SPURS port for SPU -> PPU wake-ups
void cellSpursLFQueueAttachLv2EventQueue(PPUContext& ctx, u8* base) {
    u32 q = u32(ctx.r[3]);
    if (!q) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (q & 127) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    Spurs* s = lfq_spurs(base, q);
    if (!s) { ctx.r[3] = CELL_SPURS_TASK_ERROR_SRCH; return; }
    u8 port = 0xFF;
    {
        std::lock_guard<std::mutex> lk(s->m);
        for (u8 p = 0x10; p < 0x40; p++)
            if (!s->ports.count(p) && !s->flag_ports.count(p) && !s->lfq_ports.count(p)) { port = p; break; }
        if (port == 0xFF) { ctx.r[3] = CELL_SPURS_TASK_ERROR_AGAIN; return; }
        s->lfq_ports[port] = q;
    }
    spu::LineLock ll(q);
    write_be32(base + q + LQ_EQ_ID, kFakeQueueId);
    // m_bs stays -1: the PPU side here never blocks through the event path (it polls), so the SPU
    // side must not try to send queue events either.
    spu::notify_reservation_waiters(q, 128);
    log(Log::Info, "cellSpursLFQueueAttachLv2EventQueue(%08X): SPU port %u", q, port);
    ctx.r[3] = CELL_OK;
}

void cellSpursLFQueueDetachLv2EventQueue(PPUContext& ctx, u8* base) {
    u32 q = u32(ctx.r[3]);
    if (!q) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if (Spurs* s = lfq_spurs(base, q)) {
        std::lock_guard<std::mutex> lk(s->m);
        for (auto it = s->lfq_ports.begin(); it != s->lfq_ports.end();) it = it->second == q ? s->lfq_ports.erase(it) : std::next(it);
    }
    spu::LineLock ll(q);
    write_be32(base + q + LQ_EQ_ID, 0);
    write_be32(base + q + LQ_BS, 0xFFFFFFFF);
    ctx.r[3] = CELL_OK;
}

// _cellSpursLFQueuePushBody(queue, const void* buffer, isBlocking)
void _cellSpursLFQueuePushBody(PPUContext& ctx, u8* base) {
    u32 q = u32(ctx.r[3]), buffer = u32(ctx.r[4]);
    bool blocking = ctx.r[5] != 0;
    if (!q || !buffer) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if ((q & 127) || (buffer & 15)) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    u32 dir = read_be32(base + q + LQ_DIRECTION);
    if (dir != LQ_PPU2SPU) {
        log(Log::Error, "cellSpursLFQueuePush(%08X): direction %u not supported from the PPU", q, dir);
        ctx.r[3] = sync_to_spurs_error(CELL_SYNC_ERROR_PERM);
        return;
    }
    if (blocking) ppu_thread_will_block();
    s32 pos = 0;
    u32 r = lfq_get_push_pointer(base, q, pos, blocking);
    if (r != CELL_OK) { ctx.r[3] = sync_to_spurs_error(r); return; }
    const s32 depth = s32(read_be32(base + q + LQ_DEPTH)), size = s32(read_be32(base + q + LQ_SIZE));
    const u32 addr = u32((read_be64(base + q + LQ_BUFFER) & ~1ull) + u32(size) * u32(pos >= depth ? pos - depth : pos));
    std::memcpy(base + addr, base + buffer, size);
    spu::notify_reservation_waiters(addr, size);
    static int logged = 0;
    if (logged++ < 8) log(Log::Info, "cellSpursLFQueuePush(%08X): slot %d -> %08X (%d bytes)", q, pos, addr, size);
    ctx.r[3] = sync_to_spurs_error(lfq_complete_push_pointer(base, q, pos));
}

// _cellSpursLFQueuePopBody(queue, void* buffer, isBlocking)
void _cellSpursLFQueuePopBody(PPUContext& ctx, u8* base) {
    u32 q = u32(ctx.r[3]), buffer = u32(ctx.r[4]);
    bool blocking = ctx.r[5] != 0;
    if (!q || !buffer) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    if ((q & 127) || (buffer & 15)) { ctx.r[3] = CELL_SPURS_TASK_ERROR_ALIGN; return; }
    u32 dir = read_be32(base + q + LQ_DIRECTION);
    if (dir != LQ_SPU2PPU) {
        log(Log::Error, "cellSpursLFQueuePop(%08X): direction %u not supported from the PPU", q, dir);
        ctx.r[3] = sync_to_spurs_error(CELL_SYNC_ERROR_PERM);
        return;
    }
    if (blocking) ppu_thread_will_block();
    s32 pos = 0;
    u32 r = lfq_get_pop_pointer(base, q, pos, blocking);
    if (r != CELL_OK) { ctx.r[3] = sync_to_spurs_error(r); return; }
    const s32 depth = s32(read_be32(base + q + LQ_DEPTH)), size = s32(read_be32(base + q + LQ_SIZE));
    const u32 addr = u32((read_be64(base + q + LQ_BUFFER) & ~1ull) + u32(size) * u32(pos >= depth ? pos - depth : pos));
    std::memcpy(base + buffer, base + addr, size);
    ctx.r[3] = sync_to_spurs_error(lfq_complete_pop_pointer(base, q, pos));
}

void cellSpursLFQueueGetTasksetAddress(PPUContext& ctx, u8* base) {
    u32 q = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!q || !out) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    u64 owner = read_be64(base + q + LQ_EA_SIGNAL);
    st32(base, out, (owner & 1) ? 0 : u32(owner));
    ctx.r[3] = CELL_OK;
}

void cellSpursLFQueueSize(PPUContext& ctx, u8* base) {
    u32 q = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!q || !out) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    spu::LineLock ll(q);
    u32 h1 = read_be16(base + q + LQ_POP1), h5 = read_be16(base + q + LQ_PUSH1), depth = read_be32(base + q + LQ_DEPTH);
    st32(base, out, h1 <= h5 ? h5 - h1 : h5 - h1 + depth * 2);
    ctx.r[3] = CELL_OK;
}

void cellSpursLFQueueDepth(PPUContext& ctx, u8* base) {
    u32 q = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!q || !out) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    st32(base, out, read_be32(base + q + LQ_DEPTH));
    ctx.r[3] = CELL_OK;
}

void cellSpursLFQueueClear(PPUContext& ctx, u8* base) {
    u32 q = u32(ctx.r[3]);
    if (!q) { ctx.r[3] = CELL_SPURS_TASK_ERROR_NULL_POINTER; return; }
    spu::LineLock ll(q);
    u8* p = base + q;
    std::memcpy(p + LQ_POP1, p + LQ_PUSH1, 8);  // pop = push: empty
    spu::notify_reservation_waiters(q, 128);
    ctx.r[3] = CELL_OK;
}

// --- cellSyncMutex (Heavenly Sword) ---------------------------------------------------------------
// CellSyncMutex (4 bytes, 4-aligned): be16 rel (tickets released), be16 acq (tickets handed out).
// A ticket lock: Lock takes ticket acq++ and waits until rel reaches it, Unlock does rel++. SPU code
// takes the same mutex with getllar / putllc, so every update runs under the line lock and bumps the
// line's version like a PPU store.
u32 sync_mutex_check(u32 m) {
    if (!m) return CELL_SYNC_ERROR_NULL_POINTER;
    if (m & 3) return CELL_SYNC_ERROR_ALIGN;
    return CELL_OK;
}

void cellSyncMutexInitialize(PPUContext& ctx, u8* base) {
    u32 m = u32(ctx.r[3]);
    if (u32 e = sync_mutex_check(m)) { ctx.r[3] = e; return; }
    {
        spu::LineLock ll(m);
        std::memset(base + m, 0, 4);
    }
    spu::notify_reservation_waiters(m, 4);
    ctx.r[3] = CELL_OK;
}

void cellSyncMutexLock(PPUContext& ctx, u8* base) {
    u32 m = u32(ctx.r[3]);
    if (u32 e = sync_mutex_check(m)) { ctx.r[3] = e; return; }
    u16 ticket;
    {
        spu::LineLock ll(m);
        ticket = read_be16(base + m + 2);
        write_be16(base + m + 2, u16(ticket + 1));
    }
    spu::notify_reservation_waiters(m, 4);
    for (u32 spins = 0;; spins++) {
        u16 rel;
        {
            spu::LineLock ll(m);
            rel = read_be16(base + m);
        }
        if (rel == ticket) break;
        if (spins < 64) std::this_thread::yield();
        else precise_sleep_for(std::chrono::microseconds(20));
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    ctx.r[3] = CELL_OK;
}

void cellSyncMutexTryLock(PPUContext& ctx, u8* base) {
    u32 m = u32(ctx.r[3]);
    if (u32 e = sync_mutex_check(m)) { ctx.r[3] = e; return; }
    {
        spu::LineLock ll(m);
        u16 rel = read_be16(base + m), acq = read_be16(base + m + 2);
        if (rel != acq) { ctx.r[3] = CELL_SYNC_ERROR_BUSY; return; }
        write_be16(base + m + 2, u16(acq + 1));
    }
    spu::notify_reservation_waiters(m, 4);
    ctx.r[3] = CELL_OK;
}

void cellSyncMutexUnlock(PPUContext& ctx, u8* base) {
    u32 m = u32(ctx.r[3]);
    if (u32 e = sync_mutex_check(m)) { ctx.r[3] = e; return; }
    std::atomic_thread_fence(std::memory_order_release);
    {
        spu::LineLock ll(m);
        write_be16(base + m, u16(read_be16(base + m) + 1));
    }
    spu::notify_reservation_waiters(m, 4);
    ctx.r[3] = CELL_OK;
}

} // namespace

void register_cell_spurs_taskset(const char* m) {
    register_import(m, "_cellSpursTasksetAttributeInitialize", _cellSpursTasksetAttributeInitialize);
    register_import(m, "cellSpursTasksetAttributeSetName", cellSpursTasksetAttributeSetName);
    register_import(m, "cellSpursTasksetAttributeSetTasksetSize", cellSpursTasksetAttributeSetTasksetSize);
    register_import(m, "cellSpursTasksetAttributeEnableClearLS", cellSpursTasksetAttributeEnableClearLS);
    register_import(m, "cellSpursCreateTasksetWithAttribute", cellSpursCreateTasksetWithAttribute);
    register_import(m, "cellSpursCreateTaskset", cellSpursCreateTaskset);
    register_import(m, "cellSpursCreateTask", cellSpursCreateTask);
    register_import(m, "cellSpursCreateTaskWithAttribute", cellSpursCreateTaskWithAttribute);
    register_import(m, "_cellSpursTaskAttributeInitialize", _cellSpursTaskAttributeInitialize);
    register_import(m, "cellSpursTaskAttributeSetExitCodeContainer", cellSpursTaskAttributeSetExitCodeContainer);
    register_import(m, "cellSpursTaskExitCodeInitialize", cellSpursTaskExitCodeInitialize);
    register_import(m, "_cellSpursSendSignal", _cellSpursSendSignal);
    register_import(m, "cellSpursJoinTaskset", cellSpursJoinTaskset);
    register_import(m, "cellSpursShutdownTaskset", cellSpursShutdownTaskset);
    register_import(m, "cellSpursGetTasksetId", cellSpursGetTasksetId);
    register_import(m, "cellSpursTasksetGetSpursAddress", cellSpursTasksetGetSpursAddress);
    register_import(m, "cellSpursTasksetUnsetExceptionEventHandler", cellSpursTasksetUnsetExceptionEventHandler);
    register_import(m, "cellSpursLookUpTasksetAddress", cellSpursLookUpTasksetAddress);
    register_import(m, "cellSpursGetWorkloadInfo", cellSpursGetWorkloadInfo);
    register_import(m, "cellSpursGetWorkloadData", cellSpursGetWorkloadData);
    register_import(m, "_cellSpursEventFlagInitialize", _cellSpursEventFlagInitialize);
    register_import(m, "cellSpursEventFlagAttachLv2EventQueue", cellSpursEventFlagAttachLv2EventQueue);
    register_import(m, "cellSpursEventFlagDetachLv2EventQueue", cellSpursEventFlagDetachLv2EventQueue);
    register_import(m, "cellSpursEventFlagWait", cellSpursEventFlagWait);
    register_import(m, "cellSpursEventFlagTryWait", cellSpursEventFlagTryWait);
    register_import(m, "cellSpursEventFlagSet", cellSpursEventFlagSet);
    register_import(m, "cellSpursEventFlagClear", cellSpursEventFlagClear);
    register_import(m, "cellSpursEventFlagGetDirection", cellSpursEventFlagGetDirection);
    register_import(m, "cellSpursEventFlagGetClearMode", cellSpursEventFlagGetClearMode);
    register_import(m, "cellSpursEventFlagGetTasksetAddress", cellSpursEventFlagGetTasksetAddress);
    register_import(m, "_cellSpursLFQueueInitialize", _cellSpursLFQueueInitialize);
    register_import(m, "cellSpursLFQueueAttachLv2EventQueue", cellSpursLFQueueAttachLv2EventQueue);
    register_import(m, "cellSpursLFQueueDetachLv2EventQueue", cellSpursLFQueueDetachLv2EventQueue);
    register_import(m, "_cellSpursLFQueuePushBody", _cellSpursLFQueuePushBody);
    register_import(m, "_cellSpursLFQueuePopBody", _cellSpursLFQueuePopBody);
    register_import(m, "cellSpursLFQueueGetTasksetAddress", cellSpursLFQueueGetTasksetAddress);
    register_import(m, "cellSpursLFQueueSize", cellSpursLFQueueSize);
    register_import(m, "cellSpursLFQueueDepth", cellSpursLFQueueDepth);
    register_import(m, "cellSpursLFQueueClear", cellSpursLFQueueClear);
    register_import("cellSync", "cellSyncMutexInitialize", cellSyncMutexInitialize);
    register_import("cellSync", "cellSyncMutexLock", cellSyncMutexLock);
    register_import("cellSync", "cellSyncMutexTryLock", cellSyncMutexTryLock);
    register_import("cellSync", "cellSyncMutexUnlock", cellSyncMutexUnlock);
}

} // namespace rfom::hle::spurs

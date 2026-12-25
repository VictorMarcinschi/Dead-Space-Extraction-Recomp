// Internal: the SPURS kernel HLE state shared by cell_spurs.cpp (kernel, workloads, job-chain
// policy modules) and cell_spurs_taskset.cpp (tasksets, event flags, lock-free queues).
#pragma once
#include "modules.hpp"
#include <rfom/lv2.hpp>
#include <rfom/spu.hpp>
#include <array>
#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace rfom::hle::spurs {

constexpr u32 CELL_SPURS_CORE_ERROR_INVAL = 0x80410702, CELL_SPURS_CORE_ERROR_BUSY = 0x8041070A,
              CELL_SPURS_CORE_ERROR_STAT = 0x8041070F, CELL_SPURS_CORE_ERROR_ALIGN = 0x80410710,
              CELL_SPURS_CORE_ERROR_NULL_POINTER = 0x80410711, CELL_SPURS_CORE_ERROR_SRCH = 0x80410705;
constexpr u32 CELL_SPURS_POLICY_MODULE_ERROR_AGAIN = 0x80410801, CELL_SPURS_POLICY_MODULE_ERROR_INVAL = 0x80410802,
              CELL_SPURS_POLICY_MODULE_ERROR_SRCH = 0x80410805, CELL_SPURS_POLICY_MODULE_ERROR_BUSY = 0x8041080A,
              CELL_SPURS_POLICY_MODULE_ERROR_STAT = 0x8041080F, CELL_SPURS_POLICY_MODULE_ERROR_ALIGN = 0x80410810,
              CELL_SPURS_POLICY_MODULE_ERROR_NULL_POINTER = 0x80410811;
constexpr u32 CELL_SPURS_TASK_ERROR_AGAIN = 0x80410901, CELL_SPURS_TASK_ERROR_INVAL = 0x80410902,
              CELL_SPURS_TASK_ERROR_NOSYS = 0x80410903, CELL_SPURS_TASK_ERROR_NOMEM = 0x80410904,
              CELL_SPURS_TASK_ERROR_SRCH = 0x80410905, CELL_SPURS_TASK_ERROR_NOEXEC = 0x80410907,
              CELL_SPURS_TASK_ERROR_PERM = 0x80410909, CELL_SPURS_TASK_ERROR_BUSY = 0x8041090A,
              CELL_SPURS_TASK_ERROR_FAULT = 0x8041090D, CELL_SPURS_TASK_ERROR_STAT = 0x8041090F,
              CELL_SPURS_TASK_ERROR_ALIGN = 0x80410910, CELL_SPURS_TASK_ERROR_NULL_POINTER = 0x80410911,
              CELL_SPURS_TASK_ERROR_FATAL = 0x80410914, CELL_SPURS_TASK_ERROR_SHUTDOWN = 0x80410920;

constexpr u32 CELL_ENOTCONN_SPU = 0x80010016;  // CELL_ENOTCONN: port not bound to a queue

constexpr u32 kMaxWorkloads = 16, kMaxSpus = 8;
enum : u8 { WKL_NONE = 0, WKL_PREPARING = 1, WKL_RUNNABLE = 2, WKL_SHUTTING_DOWN = 3, WKL_REMOVABLE = 4 };

// CellSpurs layout (SPURS1, 16 workloads)
enum : u32 {
    SP_READY_COUNT = 0x00,      // u8[16]
    SP_IDLE_OR_READY2 = 0x10,   // u8[16]
    SP_CUR_CONTENTION = 0x20,   // u8[16] (low nibble)
    SP_PEND_CONTENTION = 0x30,  // u8[16]
    SP_MIN_CONTENTION = 0x40,   // u8[16]
    SP_MAX_CONTENTION = 0x50,   // u8[16] (low nibble)
    SP_WKL_FLAG = 0x60,         // {u64, u32, u32 flag}
    SP_SIGNAL1 = 0x70,          // u16, bit (0x8000 >> wid)
    SP_NSPUS = 0x76,
    SP_FLAG_RECEIVER = 0x77,
    SP_STATE1 = 0x80,           // u8[16]
    SP_STATUS1 = 0x90,          // u8[16]
    SP_EVENT1 = 0xA0,           // u8[16]
    SP_ENABLED = 0xB0,          // u32, bit (0x80000000 >> wid)
    SP_SPU_PORT = 0xD1,
    SP_WKL_INFO1 = 0xB00,       // 0x20 each: u64 addr, u64 arg, u32 size, u8 uniqueId, pad[3], u8 priority[8]
    SP_SIZE = 0x1000,
};

// SPU local store layout used by the kernel
constexpr u32 kCtx = 0x100;             // kernel context
constexpr u32 kExitTrap = 0x290;        // PM returns here: "stop 0x3FF0"
constexpr u32 kSelectTrap = 0x2A0;      // poll / select workload: "stop 0x3FF1"
constexpr u32 kTaskSyscallTrap = 0x2B0; // taskset HLE: a task's syscall call lands here: "stop 0x3FF3"
constexpr u32 kPmBase = 0xA00;
constexpr u32 kStopExit = 0x3FF0, kStopSelect = 0x3FF1, kStopNull = 0x3FF2, kStopTaskSyscall = 0x3FF3;

struct Spurs;

struct Worker : spu::SPUHost {
    Spurs* s = nullptr;
    u32 index = 0;
    u32 thread_id = 0;
    std::unique_ptr<spu::SPUContext> spu;
    std::thread thread;
    int loaded_wid = -1;
    u8 loaded_unique = 0;
    int last_wid = -1;
    std::atomic<u32> pm_ea{0}, pm_size{0};  // the policy module in LS (PM code guard)
    std::atomic<int> running_wid{-1};       // the workload whose PM runs now (-1: kernel)
    std::atomic<int> running_task{-1};      // taskset HLE: the task running on this SPU (-1: none)
    u32 last_poll_status = 0;               // CELL_SPURS_MODULE_POLL_STATUS_* of the last select()

    bool on_stop(spu::SPUContext& c, u32 code) override;
    void on_out_intr_mbox(spu::SPUContext& c, u32 v) override;
    spu::SPUContext* group_peer(u32 n) override;  // SPU n of this SPURS instance (the thread group)
    void run();
    int select(int polling = -1);
    int probe_pick(bool forced = false);  // RFOM_SPURS_PROBE_US: a parked workload to probe (caller holds s->m and the line lock); forced: RFOM_SPURS_WAKE_ON_SYNC
    void on_sync() override;  // a putllc of this worker's SPU succeeded: let one idle worker re-check a parked workload
    void on_line_stored(u32 line, const u8* before, const u8* after) override;  // RFOM_SPURS_WAKE_ON_READY
    void sync_kernel_ctx(int current_wid);  // LS 0x100..0x17F = CellSpurs[0..0x7F] + the kernel's own fields
    void dispatch(int wid);
};

struct Spurs {
    u32 addr = 0;
    u32 nspus = 0;
    u32 game_nspus = 0;  // the count the game asked for (nspus differs with RFOM_SPURS_SPUS)
    s32 spu_priority = 0, ppu_priority = 0;
    u32 group_id = 0;  // SPU thread group id reported by cellSpursGetInfo (unique per instance)
    std::vector<std::unique_ptr<Worker>> workers;
    std::mutex m;
    std::condition_variable cv;
    bool exiting = false;
    std::map<u8, u32> ports;        // SPU port -> event queue
    std::map<u8, u32> flag_ports;   // SPU port -> CellSpursEventFlag (cell_spurs_taskset.cpp)
    std::map<u8, u32> lfq_ports;    // SPU port -> CellSpursLFQueue
    u32 exception_handler = 0, exception_arg = 0;
    bool disabled[kMaxWorkloads] = {};  // workloads that faulted
    u32 taskset_of_wid[kMaxWorkloads] = {};  // HLE taskset workloads: the CellSpursTaskset address
    std::atomic<u32> taskset_users[kMaxWorkloads] = {};  // workers between selecting a taskset workload and leaving it
    u32 wkl_name_class[kMaxWorkloads] = {}, wkl_name_instance[kMaxWorkloads] = {};  // guest strings (cellSpursGetWorkloadInfo)
    u8 next_unique = 1;
    u32 ready_logs = 0;
    std::atomic<u64> events_sent[64] = {};
    // The last 32 port events (time, SPU, pc, port, data, status), printed by dump_spurs: Heavenly Sword's purgatory
    // deadlock (2026-11-03) left a PPU service thread and an SPU job waiting on each other; which request was the last?
    struct EventRec { u64 us; u32 spu, pc, port, d0, d1, status, queue; };
    EventRec ev_ring[32] = {};
    std::atomic<u32> ev_count{0};
    std::atomic<u64> dispatches[kMaxWorkloads] = {};
    std::atomic<u64> ready_stores{0};  // cellSpursReadyCountStore calls (PPU -> SPU hand-offs)
    std::atomic<u64> ready_same{0};    // of them, stores of the value the count already held (no wake)
    u32 idle_line_version = 0;         // version of the CellSpurs line when a worker last went idle (under m)
    // RFOM_SPURS_STATS=1: every 10 s, dispatches per workload and ready stores since the last line
    u64 stats_dispatches[kMaxWorkloads] = {}, stats_ready = 0, stats_ready_same = 0;
    std::chrono::steady_clock::time_point stats_t0{};
    // Worker::select: when a ready workload was first passed over by an idle SPU outside its
    // priority set (0 = not waiting), and how often it was then run there (starvation relief)
    std::chrono::steady_clock::time_point starved_since[kMaxWorkloads] = {};
    u64 starvation_reliefs = 0;
    // Barrier probe (RFOM_SPURS_PROBE_US, experiment 2026-11-04): the ready count the PPU stored last per workload, when
    // an idle SPU last re-ran a workload whose own policy module had parked it (ready count 0 while the PPU's is not),
    // and how many probes ran / found work.
    u8 ppu_ready[kMaxWorkloads] = {};
    std::chrono::steady_clock::time_point last_probe[kMaxWorkloads] = {};
    // RFOM_SPURS_WAKE_ON_SYNC: workers waiting idle, a pending forced probe (consumed by the first idle worker that
    // sees it), the last wake's time (at most one per 20 us), counts for the stats line
    std::atomic<u32> idle{0};
    std::atomic<bool> urgent{false};  // a raised-priority guest thread starts tasksets here: the workers run raised too
    std::atomic<bool> sync_probe{false};
    std::atomic<s64> last_sync_wake_ns{0};
    std::atomic<u64> sync_wakes{0};
    std::atomic<u64> ready_wakes{0};  // RFOM_SPURS_WAKE_ON_READY: idle workers woken by an SPU's own ready-count store
    u64 stats_ready_wakes = 0;
    u64 stats_sync_wakes = 0;
    std::atomic<u64> probes{0}, probe_hits{0};
    u64 stats_probes = 0, stats_probe_hits = 0;
    std::thread guard;
};

extern std::mutex g_mutex;
extern std::map<u32, std::unique_ptr<Spurs>> g_spurs;

u8* B();
Spurs* find(u32 addr);          // by CellSpurs address (g_mutex inside)
u32 info(Spurs& s, u32 wid);    // guest address of the workload info block
void wake(Spurs& s);
// Workload registration (cellSpursAddWorkload); prio = guest address of 8 per-SPU priorities.
u32 add_workload(u8* base, Spurs* s, u32 pwid, u32 pm, u32 size, u64 data, u32 prio, u32 minc, u32 maxc, const char* name);

// cell_spurs_taskset.cpp
void taskset_dispatch(Worker& w, int wid, u32 taskset);                 // runs the HLE taskset policy module
bool taskset_port_event(Spurs& s, u8 port, u32 data0, u32 data1);       // an SPU event on an event flag / queue port
void taskset_dump(Spurs& s);
void register_cell_spurs_taskset(const char* module);
// RFOM_SPURS_IE_RESET (default on): policy modules and tasks start with SPU interrupts disabled, as the SPURS kernel runs.
inline bool spurs_ie_reset() {
    static const bool on = [] { const char* e = std::getenv("RFOM_SPURS_IE_RESET"); return !(e && e[0] == '0'); }();
    return on;
}

} // namespace rfom::hle::spurs

// CELL OS Lv-2 kernel (syscall) emulation.
#pragma once
#include "runtime.hpp"
#include <atomic>
#include <string>
#include <vector>

namespace rfom {

namespace spu { struct SPUContext; }

struct ProcessExit {
    s32 code;
};
// Thrown by sys_ppu_thread_exit to unwind a guest thread.
struct ThreadExit {
    u64 status;
};

namespace lv2 {

// CELL error codes (subset)
enum : u32 {
    CELL_OK = 0,
    CELL_EAGAIN = 0x80010001,
    CELL_EINVAL = 0x80010002,
    CELL_ENOSYS = 0x80010003,
    CELL_ENOMEM = 0x80010004,
    CELL_ESRCH = 0x80010005,
    CELL_ENOENT = 0x80010006,
    CELL_EFAULT = 0x8001000D,
    CELL_EBUSY = 0x8001000A,
    CELL_ETIMEDOUT = 0x8001000B,
    CELL_EPERM = 0x80010009,
    CELL_EDEADLK = 0x80010008,
    CELL_EALIGN = 0x80010010,
    CELL_EKRESOURCE = 0x80010011,
    CELL_EISDIR = 0x80010012,
    CELL_EEXIST = 0x80010014,
    CELL_EFBIG = 0x80010020,
    CELL_EBADF = 0x8001002A,
    CELL_EIO = 0x8001002B,
};

using SyscallFn = void (*)(PPUContext& ctx, u8* base);

void init(const elf::Image& img, const LaunchOptions& opts);
void setup_main_thread(PPUContext& ctx, const elf::Image& img, const LaunchOptions& opts);
void register_syscall(u32 num, const char* name, SyscallFn fn);
// Records a PPU thread's stack (for sys_ppu_thread_get_stack_information).
void set_thread_stack(u32 thread_id, u32 addr, u32 size);

// PPU threads (lv2_thread.cpp). `entry_opd` is a function descriptor
// {code, toc}; `tls_r13` is the thread pointer prepared by sysPrxForUser.
constexpr u64 SYS_PPU_THREAD_CREATE_JOINABLE = 1, SYS_PPU_THREAD_CREATE_INTERRUPT = 2;
u32 ppu_thread_create(u32 entry_opd, u64 arg, s32 prio, u32 stack_size, u64 flags, const std::string& name,
                      u64 tls_r13, u32* out_id);
[[noreturn]] void ppu_thread_exit(u64 status);
// Called by every blocking primitive just before the calling guest thread sleeps.
// Lets a creator wait until a newly created higher-priority thread has blocked,
// which is what the PS3's strict-priority scheduler guarantees.
void ppu_thread_will_block();
// True on a guest thread that runs at a raised host priority (the audio path, see lv2_thread.cpp).
bool ppu_thread_is_urgent();
// Number of blocking calls a PPU thread has entered, and a wait until it enters
// another one (for HLE work that the console completes asynchronously, so its
// completion arrives after the submitting thread has gone to sleep).
u64 ppu_thread_block_seq(u32 thread_id);
bool ppu_thread_wait_blocked(u32 thread_id, u64 seq, u32 timeout_us);
// Scheduling priority of a PPU thread (lower runs first); 3071 if unknown.
s32 ppu_thread_priority(u32 thread_id);

// Sleep-queue ordering shared by the kernel and HLE synchronisation objects:
// SYS_SYNC_PRIORITY(_INHERIT) wakes the highest-priority waiter, FIFO the oldest.
constexpr u32 SYS_SYNC_FIFO = 1, SYS_SYNC_PRIORITY = 2, SYS_SYNC_PRIORITY_INHERIT = 3;
struct SleepWaiter {
    u32 tid;
    s32 prio;
    u64 seq;
    u32 data;  // object-specific (e.g. recursion count to restore)
};
// Index of the waiter to wake next, or -1 if empty.
inline int pick_waiter(const std::vector<SleepWaiter>& q, u32 protocol) {
    int best = -1;
    for (int i = 0; i < int(q.size()); i++) {
        if (best < 0) { best = i; continue; }
        bool by_prio = protocol == SYS_SYNC_PRIORITY || protocol == SYS_SYNC_PRIORITY_INHERIT;
        const auto &a = q[i], &b = q[best];
        if (by_prio ? (a.prio < b.prio || (a.prio == b.prio && a.seq < b.seq)) : a.seq < b.seq) best = i;
    }
    return best;
}
// Called by the process bootstrap for the primary thread.
void register_main_thread(PPUContext& ctx, const std::string& name, s32 prio);

// Syscall groups living in their own files (called from the default registration).
void register_sync_syscalls();
void register_thread_syscalls();
void register_raw_spu_syscalls();
void register_spu_thread_syscalls();  // SPU thread groups (lv2_spu_thread.cpp)
void register_spu_image_imports();    // sys_spu_image_import / close (sysPrxForUser), from register_modules

// Raw SPUs (lv2_raw_spu.cpp). sys_spu_initialize sets how many may exist.
void set_raw_spu_limit(u32 n);
u32 raw_spu_create(u32* id);  // CELL_OK, CELL_EAGAIN when all are in use
u32 raw_spu_destroy(u32 id);

// Event queues (lv2_sync.cpp), for HLE libraries that post events to guest queues.
u32 event_queue_send(u32 queue_id, u64 source, u64 d1, u64 d2, u64 d3);
// Host time (steady clock, us) at which the event this thread received last (sys_event_queue_receive) was sent, and
// the same clock now (Heavenly Sword's SPU service patch tells duplicate requests from new ones by it).
s64 last_received_event_sent_us();
s64 host_time_us();
// Host-side receive (SPU thread receive_event): out = {source, d1, d2, d3}. block: waits until an
// event arrives, the queue is destroyed (ECANCELED) or *cancel turns true (ECANCELED); otherwise
// EBUSY when empty.
u32 event_queue_receive_host(u32 queue_id, bool block, const std::atomic<bool>* cancel, u64 out[4]);
// SPU threads of thread groups (lv2_spu_thread.cpp): the context of an SPU thread id, or nullptr.
spu::SPUContext* spu_thread_context(u32 thread_id);
bool event_queue_exists(u32 queue_id);
u32 event_queue_by_key(u64 ipc_key);  // 0 if no queue has this key
void dump_sync_objects();             // debugging: owners and waiters of contended objects

// Small allocations from the user memory window (charged to the user budget),
// for HLE libraries that allocate on the game's behalf. Returns 0 on failure.
u32 user_alloc(u32 size, u32 align);
bool user_free(u32 addr);

// Memory mapper (lv2.cpp): physical memory objects mapped at reserved addresses.
u32 mmapper_allocate_memory(u32 size, u64 flags, u32* mem_id);
u32 mmapper_free_memory(u32 mem_id);
u32 mmapper_map_memory(u32 addr, u32 mem_id, u64 flags);
u32 mmapper_unmap_memory(u32 addr, u32* mem_id);

} // namespace lv2
} // namespace rfom

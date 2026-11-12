// sysPrxForUser: TLS setup, lightweight mutexes / condition variables and
// process-level helpers. The real library pairs a user-mode fast path with
// kernel sleep queues (syscalls 95-99, 107-111); since we replace the library
// at the import level, the kernel half lives here as host objects keyed by the
// sleep-queue id stored in the guest control block.
#include "modules.hpp"
#include <rfom/lv2.hpp>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <atomic>
#include <vector>

namespace rfom::hle {

extern std::atomic<bool> g_dse_ceiling60;        // (cell_gcm_sys.cpp)
extern std::atomic<u32> g_dse_ceiling_rewrites;

namespace {

using namespace lv2;

// --- TLS ------------------------------------------------------------------------
// Layout per thread: 0x30-byte header, then the TLS image; r13 points 0x7000
// past the image start (PowerPC TLS ABI bias).
u32 g_tls_image = 0, g_tls_filesz = 0, g_tls_memsz = 0;

std::mutex g_tls_mutex;
u32 alloc_tls() {
    std::lock_guard<std::mutex> lk(g_tls_mutex);
    u32 block = mem::alloc(0x30 + g_tls_memsz, 0x80);
    std::memset(mem::base() + block, 0, 0x30 + g_tls_memsz);
    if (g_tls_filesz) std::memcpy(mem::base() + block + 0x30, mem::base() + g_tls_image, g_tls_filesz);
    return block + 0x30 + 0x7000;
}

// sys_initialize_tls(main_thread_id, tls_seg_addr, tls_seg_size, tls_mem_size)
void sys_initialize_tls(PPUContext& ctx, u8*) {
    if (ctx.r[13]) return;  // already initialised
    g_tls_image = u32(ctx.r[4]);
    g_tls_filesz = u32(ctx.r[5]);
    g_tls_memsz = u32(ctx.r[6]);
    ctx.r[13] = alloc_tls();
    log(Log::Info, "sys_initialize_tls: image %08X (%X/%X bytes), r13=%08llX", g_tls_image, g_tls_filesz, g_tls_memsz,
        (unsigned long long)ctx.r[13]);
}

// --- Sleep queues ------------------------------------------------------------------
std::mutex g_sync;  // guards every lwmutex/lwcond control block and queue
struct SleepQueue {
    std::condition_variable cv;
    u32 waiters = 0;
    std::vector<SleepWaiter> queue;  // lwmutex: data = recursion count; lwcond: data = 1 once signalled
    std::string name;
};
u64 g_wait_seq = 0;
std::map<u32, std::unique_ptr<SleepQueue>> g_queues;
u32 g_next_queue_id = 0x85000100;

SleepQueue* queue(u32 id) {
    auto it = g_queues.find(id);
    return it == g_queues.end() ? nullptr : it->second.get();
}
u32 create_queue(u8* base, u32 name_addr) {
    auto q = std::make_unique<SleepQueue>();
    if (name_addr) q->name.assign(reinterpret_cast<const char*>(base + name_addr), strnlen(reinterpret_cast<const char*>(base + name_addr), 8));
    u32 id = g_next_queue_id++;
    g_queues[id] = std::move(q);
    return id;
}

using Clock = std::chrono::steady_clock;
// (a timeout the clock cannot add, e.g. a sign-extended 0xFFFFFFFF80000000, is treated as decades, not as the past)
Clock::time_point deadline_after(u64 timeout_us) { return Clock::now() + std::chrono::microseconds(std::min<u64>(timeout_us, u64(1) << 50)); }

// --- lwmutex -----------------------------------------------------------------------
// sys_lwmutex_t: owner, waiter, attribute, recursive_count, sleep_queue, pad
// sys_lwmutex_attribute_t: protocol, recursive, name[8]
constexpr u32 kLwFree = 0xFFFFFFFF, kLwDead = 0xFFFFFFFE;
constexpr u32 SYS_SYNC_RECURSIVE = 0x10, SYS_SYNC_NOT_RECURSIVE = 0x20;
enum : u32 { LW_OWNER = 0, LW_WAITER = 4, LW_ATTR = 8, LW_COUNT = 12, LW_QUEUE = 16 };

void sys_lwmutex_create(PPUContext& ctx, u8* base) {
    u32 m = u32(ctx.r[3]), attr = u32(ctx.r[4]);
    if (!m || !attr) { ctx.r[3] = CELL_EFAULT; return; }
    u32 protocol = ld32(base, attr), recursive = ld32(base, attr + 4);
    if ((recursive != SYS_SYNC_RECURSIVE && recursive != SYS_SYNC_NOT_RECURSIVE) || protocol < 1 || protocol > 4) {
        ctx.r[3] = CELL_EINVAL;
        return;
    }
    std::lock_guard<std::mutex> lk(g_sync);
    st32(base, m + LW_OWNER, kLwFree);
    st32(base, m + LW_WAITER, 0);
    st32(base, m + LW_ATTR, protocol | recursive);
    st32(base, m + LW_COUNT, 0);
    st32(base, m + LW_QUEUE, create_queue(base, attr + 8));
    st32(base, m + 20, 0);
    ctx.r[3] = CELL_OK;
}

void sys_lwmutex_destroy(PPUContext& ctx, u8* base) {
    u32 m = u32(ctx.r[3]);
    if (!m) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_sync);
    SleepQueue* q = queue(ld32(base, m + LW_QUEUE));
    if (!q) { ctx.r[3] = CELL_ESRCH; return; }
    if (ld32(base, m + LW_OWNER) != kLwFree || q->waiters) { ctx.r[3] = CELL_EBUSY; return; }
    g_queues.erase(ld32(base, m + LW_QUEUE));
    st32(base, m + LW_OWNER, kLwDead);
    ctx.r[3] = CELL_OK;
}

// Acquires `m` for `tid`; caller holds g_sync. timeout_us == 0 waits forever.
u32 lwmutex_acquire(std::unique_lock<std::mutex>& lk, u8* base, u32 m, u32 tid, u64 timeout_us, bool try_only,
                    u32 count = 1) {
    SleepQueue* q = queue(ld32(base, m + LW_QUEUE));
    u32 owner = ld32(base, m + LW_OWNER);
    if (!q || owner == kLwDead) return CELL_ESRCH;
    if (owner == tid) {
        if (!(ld32(base, m + LW_ATTR) & SYS_SYNC_RECURSIVE)) return CELL_EDEADLK;
        u32 c = ld32(base, m + LW_COUNT);
        if (c == 0xFFFFFFFF) return CELL_EKRESOURCE;
        st32(base, m + LW_COUNT, c + 1);
        return CELL_OK;
    }
    if (owner == kLwFree) {
        st32(base, m + LW_OWNER, tid);
        st32(base, m + LW_COUNT, count);
        return CELL_OK;
    }
    if (try_only) return CELL_EBUSY;
    // Wait for the releasing thread to hand the lock to us.
    auto deadline = deadline_after(timeout_us);
    ppu_thread_will_block();
    q->queue.push_back({tid, ppu_thread_priority(tid), g_wait_seq++, count});
    q->waiters++;
    st32(base, m + LW_WAITER, q->waiters);
    auto mine = [&] { return ld32(base, m + LW_OWNER) == tid || ld32(base, m + LW_OWNER) == kLwDead; };
    bool ok = true;
    if (!timeout_us) q->cv.wait(lk, mine);
    else ok = q->cv.wait_until(lk, deadline, mine);
    q->waiters--;
    st32(base, m + LW_WAITER, q->waiters);
    if (!ok) {
        for (auto it = q->queue.begin(); it != q->queue.end(); ++it)
            if (it->tid == tid) { q->queue.erase(it); break; }
        return CELL_ETIMEDOUT;
    }
    if (ld32(base, m + LW_OWNER) == kLwDead) return CELL_ESRCH;
    return CELL_OK;  // owner and count were set by the releasing thread
}

// Fully releases `m` (any recursion depth), handing it to the next waiter;
// caller holds g_sync and owns it.
void lwmutex_release(u8* base, u32 m) {
    SleepQueue* q = queue(ld32(base, m + LW_QUEUE));
    int i = q ? pick_waiter(q->queue, ld32(base, m + LW_ATTR) & 0xF) : -1;
    if (i < 0) {
        st32(base, m + LW_OWNER, kLwFree);
        st32(base, m + LW_COUNT, 0);
        return;
    }
    st32(base, m + LW_OWNER, q->queue[i].tid);
    st32(base, m + LW_COUNT, q->queue[i].data);
    q->queue.erase(q->queue.begin() + i);
    q->cv.notify_all();
}

// sys_lwmutex_lock(lwmutex, timeout_us)
void sys_lwmutex_lock(PPUContext& ctx, u8* base) {
    u32 m = u32(ctx.r[3]);
    if (!m) { ctx.r[3] = CELL_EFAULT; return; }
    std::unique_lock<std::mutex> lk(g_sync);
    ctx.r[3] = lwmutex_acquire(lk, base, m, ctx.thread_id, ctx.r[4], false);
}

void sys_lwmutex_trylock(PPUContext& ctx, u8* base) {
    u32 m = u32(ctx.r[3]);
    if (!m) { ctx.r[3] = CELL_EFAULT; return; }
    std::unique_lock<std::mutex> lk(g_sync);
    ctx.r[3] = lwmutex_acquire(lk, base, m, ctx.thread_id, 0, true);
}

void sys_lwmutex_unlock(PPUContext& ctx, u8* base) {
    u32 m = u32(ctx.r[3]);
    if (!m) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_sync);
    if (ld32(base, m + LW_OWNER) != ctx.thread_id) { ctx.r[3] = CELL_EPERM; return; }
    u32 c = ld32(base, m + LW_COUNT);
    if (c > 1) st32(base, m + LW_COUNT, c - 1);
    else lwmutex_release(base, m);
    ctx.r[3] = CELL_OK;
}

// --- lwcond ------------------------------------------------------------------------
// sys_lwcond_t: lwmutex (address), lwcond_queue (id); sys_lwcond_attribute_t: name[8]
enum : u32 { LC_MUTEX = 0, LC_QUEUE = 4 };

// sys_lwcond_create(lwcond, lwmutex, attr)
void sys_lwcond_create(PPUContext& ctx, u8* base) {
    u32 c = u32(ctx.r[3]), m = u32(ctx.r[4]), attr = u32(ctx.r[5]);
    if (!c || !m) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_sync);
    st32(base, c + LC_MUTEX, m);
    st32(base, c + LC_QUEUE, create_queue(base, attr));
    ctx.r[3] = CELL_OK;
}

void sys_lwcond_destroy(PPUContext& ctx, u8* base) {
    u32 c = u32(ctx.r[3]);
    if (!c) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_sync);
    SleepQueue* q = queue(ld32(base, c + LC_QUEUE));
    if (!q) { ctx.r[3] = CELL_ESRCH; return; }
    if (q->waiters) { ctx.r[3] = CELL_EBUSY; return; }
    g_queues.erase(ld32(base, c + LC_QUEUE));
    ctx.r[3] = CELL_OK;
}

// Marks the next unsignalled waiter (by the lwmutex's protocol), all of them,
// or a specific thread as woken.
void lwcond_wake(u8* base, u32 c, bool all, u32 target, PPUContext& ctx) {
    std::lock_guard<std::mutex> lk(g_sync);
    SleepQueue* q = queue(ld32(base, c + LC_QUEUE));
    if (!q) { ctx.r[3] = CELL_ESRCH; return; }
    ctx.r[3] = CELL_OK;
    if (target) {
        ctx.r[3] = CELL_EPERM;
        for (auto& w : q->queue)
            if (w.tid == target && !w.data) { w.data = 1; ctx.r[3] = CELL_OK; }
    } else if (all) {
        for (auto& w : q->queue) w.data = 1;
    } else {
        std::vector<SleepWaiter> pending;
        for (auto& w : q->queue)
            if (!w.data) pending.push_back(w);
        u32 m = ld32(base, c + LC_MUTEX);
        if (int i = pick_waiter(pending, ld32(base, m + LW_ATTR) & 0xF); i >= 0)
            for (auto& w : q->queue)
                if (w.tid == pending[i].tid) w.data = 1;
    }
    q->cv.notify_all();
}
void sys_lwcond_signal(PPUContext& ctx, u8* base) {
    if (!ctx.r[3]) { ctx.r[3] = CELL_EFAULT; return; }
    lwcond_wake(base, u32(ctx.r[3]), false, 0, ctx);
}
void sys_lwcond_signal_all(PPUContext& ctx, u8* base) {
    if (!ctx.r[3]) { ctx.r[3] = CELL_EFAULT; return; }
    lwcond_wake(base, u32(ctx.r[3]), true, 0, ctx);
}
// sys_lwcond_signal_to(lwcond, ppu_thread_id)
void sys_lwcond_signal_to(PPUContext& ctx, u8* base) {
    if (!ctx.r[3]) { ctx.r[3] = CELL_EFAULT; return; }
    lwcond_wake(base, u32(ctx.r[3]), false, u32(ctx.r[4]), ctx);
}

// sys_lwcond_wait(lwcond, timeout_us): releases the lwmutex, sleeps, re-acquires it.
void sys_lwcond_wait(PPUContext& ctx, u8* base) {
    u32 c = u32(ctx.r[3]);
    u64 timeout_us = ctx.r[4];
    if (!c) { ctx.r[3] = CELL_EFAULT; return; }
    std::unique_lock<std::mutex> lk(g_sync);
    SleepQueue* q = queue(ld32(base, c + LC_QUEUE));
    u32 m = ld32(base, c + LC_MUTEX);
    if (!q) { ctx.r[3] = CELL_ESRCH; return; }
    if (ld32(base, m + LW_OWNER) != ctx.thread_id) { ctx.r[3] = CELL_EPERM; return; }
    u32 tid = ctx.thread_id, saved = ld32(base, m + LW_COUNT);
    lwmutex_release(base, m);
    ppu_thread_will_block();
    q->queue.push_back({tid, ppu_thread_priority(tid), g_wait_seq++, 0});
    q->waiters++;
    auto signalled = [&] {
        for (auto& w : q->queue)
            if (w.tid == tid) return w.data != 0;
        return true;
    };
    if (!timeout_us) q->cv.wait(lk, signalled);
    else q->cv.wait_until(lk, deadline_after(timeout_us), signalled);
    bool timed_out = !signalled();
    for (auto it = q->queue.begin(); it != q->queue.end(); ++it)
        if (it->tid == tid) { q->queue.erase(it); break; }
    q->waiters--;
    u32 r = lwmutex_acquire(lk, base, m, tid, 0, false, saved);
    ctx.r[3] = r != CELL_OK ? r : timed_out ? CELL_ETIMEDOUT : CELL_OK;
}

// --- Process / thread helpers ----------------------------------------------------
void sys_process_exit(PPUContext& ctx, u8*) {
    log(Log::Info, "sys_process_exit(%d)", s32(ctx.r[3]));
    throw ProcessExit{s32(ctx.r[3])};
}
void sys_prx_exitspawn_with_level(PPUContext&, u8*) {
    log(Log::Error, "sys_prx_exitspawn_with_level: not supported; exiting");
    throw ProcessExit{1};
}
// _sys_process_atexitspawn(func, ...) / _sys_process_at_Exitspawn(func, ...): the CRT registers its
// exitspawn-time handlers (R2 does so at startup). Our exitspawn path does not run guest handlers.
void _sys_process_atexitspawn(PPUContext& ctx, u8*) {
    log(Log::Info, "_sys_process_atexitspawn(%08X): recorded, not run at exitspawn", u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}

std::vector<std::string> guest_strings(u8* base, u32 arr) {  // NULL-terminated array of 32-bit pointers
    std::vector<std::string> v;
    for (u32 i = 0; arr && i < 256; i++) {
        u32 s = read_be32(base + arr + 4 * i);
        if (!s) break;
        v.emplace_back(reinterpret_cast<const char*>(base + s), strnlen(reinterpret_cast<const char*>(base + s), 4096));
    }
    return v;
}

// sys_game_process_exitspawn(path, argv, envp, data, data_size, prio, flags): replaces this
// process with another executable of the game. Each recompiled executable is its own host
// program (rfom-<name>.exe next to this one, built from the user's decrypted <name>.elf),
// so the handover starts it with the guest's arguments and ends this process.
void sys_game_process_exitspawn(PPUContext& ctx, u8* base) {
    u32 path_addr = u32(ctx.r[3]), data = u32(ctx.r[6]), data_size = u32(ctx.r[7]);
    std::string path = path_addr ? std::string(reinterpret_cast<const char*>(base + path_addr)) : std::string();
    auto argv = guest_strings(base, u32(ctx.r[4])), envp = guest_strings(base, u32(ctx.r[5]));
    log(Log::Info, "sys_game_process_exitspawn(\"%s\", %zu args, %zu env, data %08X+0x%X, prio %d, flags %llX)", path.c_str(),
        argv.size(), envp.size(), data, data_size, s32(ctx.r[8]), (unsigned long long)ctx.r[9]);
    for (const auto& a : argv) log(Log::Info, "  argv: \"%s\"", a.c_str());
    for (const auto& e : envp) log(Log::Info, "  envp: \"%s\"", e.c_str());

    namespace fs = std::filesystem;
    auto self = fs_host_path(path);
    if (!self) { log(Log::Error, "exitspawn: %s is not on a mounted device", path.c_str()); throw ProcessExit{1}; }
    fs::path elf = fs::path(*self).replace_extension(".elf");
    std::string stem = fs::path(*self).stem().string();
    // The front end (EBOOT.BIN) is rfom.exe; game.self quits back to it ("Save and Quit").
    const bool front_end = stem == "EBOOT";
    fs::path exe = fs::path(host_exe_dir()) / (front_end ? std::string("rfom.exe") : "rfom-" + stem + ".exe");
    std::error_code ec;
    if (!fs::exists(elf, ec)) {
        log(Log::Error, "exitspawn: %s not found - decrypt %s with RPCS3 (Utilities > Decrypt PS3 Binaries)",
            elf.string().c_str(), self->string().c_str());
        throw ProcessExit{1};
    }
    if (!fs::exists(exe, ec)) {
        log(Log::Error, "exitspawn: %s not built - recompile %s and build it (see README)", exe.string().c_str(),
            elf.string().c_str());
        throw ProcessExit{1};
    }

    const LaunchOptions& opts = launch_options();
    std::vector<std::string> args = {"--elf", elf.string(), "--game", fs_host_path("/dev_bdvd")->string(), "--user",
                                     fs_writable_host_path("/dev_hdd0")->parent_path().string()};
    args.insert(args.end(), opts.forward_args.begin(), opts.forward_args.end());
    // The new process sees the path as argv[0], then the arguments it was given.
    if (argv.empty() || argv[0] != path) argv.insert(argv.begin(), path);
    for (const auto& a : argv) { args.push_back("--arg"); args.push_back(a); }
    for (const auto& e : envp) { args.push_back("--env"); args.push_back(e); }
    if (data && data_size) {
        // exitspawn_data.bin is the front end's block for game.self (direct launches of
        // rfom-game.exe pass it with --spawn-data); blocks for other targets get their own file.
        fs::path f = fs_writable_host_path("/dev_hdd0")->parent_path() / (stem == "game" ? "exitspawn_data.bin" : "exitspawn_data_" + stem + ".bin");
        std::ofstream(f, std::ios::binary).write(reinterpret_cast<const char*>(base + data), data_size);
        args.push_back("--spawn-data");
        args.push_back(f.string());
    }
    if (!spawn_host_process(exe.string(), args)) {
        log(Log::Error, "exitspawn: could not start %s", exe.string().c_str());
        throw ProcessExit{1};
    }
    log(Log::Info, "exitspawn: handed over to %s", exe.string().c_str());
    throw ProcessExit{0};
}

// sys_time_get_system_time() -> microseconds
void sys_time_get_system_time(PPUContext& ctx, u8* base) {
    static const auto t0 = Clock::now();
    // Dead Space Extraction (cell_gcm_sys.cpp, dse_frame_rate; the flag is only set for that executable): its
    // frame governor calls this right before it reads the frame-rate ceiling at 0x0064E86C, so the ceiling kept
    // at 60 is written here, on the governor's own thread.
    if (g_dse_ceiling60.load(std::memory_order_relaxed) && read_be32(base + 0x0064E86C) == 30) {
        write_be32(base + 0x0064E86C, 60);
        g_dse_ceiling_rewrites.fetch_add(1, std::memory_order_relaxed);
    }
    ctx.r[3] = u64(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count()) + 1000000;
}

// sys_ppu_thread_create(u64* thread_id, entry OPD, u64 arg, s32 prio, u32 stacksize, u64 flags, char* name)
void sys_ppu_thread_create(PPUContext& ctx, u8* base) {
    u32 pid = u32(ctx.r[3]), entry = u32(ctx.r[4]), name_addr = u32(ctx.r[9]);
    if (!pid) { ctx.r[3] = CELL_EFAULT; return; }
    std::string name = name_addr ? std::string(reinterpret_cast<const char*>(base + name_addr),
                                               strnlen(reinterpret_cast<const char*>(base + name_addr), 27))
                                 : std::string();
    u32 id = 0;
    u32 r = ppu_thread_create(entry, ctx.r[5], s32(ctx.r[6]), u32(ctx.r[7]), ctx.r[8], name, alloc_tls(), &id);
    if (r == CELL_OK) st64(base, pid, id);
    ctx.r[3] = r;
}

void sys_ppu_thread_exit(PPUContext& ctx, u8*) { ppu_thread_exit(ctx.r[3]); }

// sys_ppu_thread_get_id(u64* thread_id)
void sys_ppu_thread_get_id(PPUContext& ctx, u8* base) {
    if (!ctx.r[3]) { ctx.r[3] = CELL_EFAULT; return; }
    st64(base, ctx.r[3], ctx.thread_id);
    ctx.r[3] = CELL_OK;
}

// --- Memory mapper wrappers --------------------------------------------------------
// sys_mmapper_allocate_memory(u32 size, u64 flags, u32* mem_id)
void sys_mmapper_allocate_memory(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[5]);
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    u32 id = 0;
    u32 r = mmapper_allocate_memory(u32(ctx.r[3]), ctx.r[4], &id);
    if (r == CELL_OK) st32(base, out, id);
    ctx.r[3] = r;
}
void sys_mmapper_free_memory(PPUContext& ctx, u8*) { ctx.r[3] = mmapper_free_memory(u32(ctx.r[3])); }
// sys_mmapper_map_memory(u32 addr, u32 mem_id, u64 flags)
void sys_mmapper_map_memory(PPUContext& ctx, u8*) {
    ctx.r[3] = mmapper_map_memory(u32(ctx.r[3]), u32(ctx.r[4]), ctx.r[5]);
}
// sys_mmapper_unmap_memory(u32 addr, u32* mem_id)
void sys_mmapper_unmap_memory(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[4]), id = 0;
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    u32 r = mmapper_unmap_memory(u32(ctx.r[3]), &id);
    if (r == CELL_OK) st32(base, out, id);
    ctx.r[3] = r;
}

// --- _sys_heap: simple named heaps backed by user memory -------------------------------
std::mutex g_heap_mutex;
std::map<u32, std::vector<u32>> g_heaps;  // heap id -> live blocks
u32 g_next_heap = 0x48000001;

// _sys_heap_create_heap(const char* name, u32, u32, u32) -> heap id
void _sys_heap_create_heap(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_heap_mutex);
    u32 id = g_next_heap++;
    g_heaps[id];
    ctx.r[3] = id;
}
void heap_alloc(PPUContext& ctx, u32 heap, u32 align, u32 size) {
    u32 a = user_alloc(size, align);
    std::lock_guard<std::mutex> lk(g_heap_mutex);
    auto it = g_heaps.find(heap);
    if (a && it != g_heaps.end()) it->second.push_back(a);
    if (!a) log(Log::Warn, "_sys_heap: out of memory (0x%X bytes)", size);
    ctx.r[3] = a;
}
void _sys_heap_malloc(PPUContext& ctx, u8*) { heap_alloc(ctx, u32(ctx.r[3]), 16, u32(ctx.r[4])); }
void _sys_heap_memalign(PPUContext& ctx, u8*) { heap_alloc(ctx, u32(ctx.r[3]), u32(ctx.r[4]), u32(ctx.r[5])); }
void _sys_heap_free(PPUContext& ctx, u8*) {
    u32 heap = u32(ctx.r[3]), a = u32(ctx.r[4]);
    std::lock_guard<std::mutex> lk(g_heap_mutex);
    auto it = g_heaps.find(heap);
    if (it != g_heaps.end()) std::erase(it->second, a);
    ctx.r[3] = user_free(a) ? CELL_OK : CELL_EINVAL;
}
void _sys_heap_delete_heap(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_heap_mutex);
    auto it = g_heaps.find(u32(ctx.r[3]));
    if (it == g_heaps.end()) { ctx.r[3] = CELL_ESRCH; return; }
    for (u32 a : it->second) user_free(a);
    g_heaps.erase(it);
    ctx.r[3] = CELL_OK;
}

// sys_process_is_stack(addr): thread stacks live in the 0xD0000000 segment
void sys_process_is_stack(PPUContext& ctx, u8*) { ctx.r[3] = (u32(ctx.r[3]) >> 28) == 0xD ? 1 : 0; }

} // namespace

u32 alloc_thread_tls() { return alloc_tls(); }

void init_callback_context(PPUContext& ctx, u32 thread_id, u32 stack_size, const char* name) {
    u32 top = alloc_stack(stack_size);
    init_context(ctx, top);
    ctx.r[13] = alloc_tls();
    ctx.thread_id = thread_id;
    lv2::set_thread_stack(thread_id, top - stack_size, stack_size);
    log(Log::Info, "callback thread %08X \"%s\" ready", thread_id, name);
}

void call_guest_opd(PPUContext& ctx, u32 opd) {
    u8* base = mem::base();
    ctx.r[2] = read_be32(base + opd + 4);
    call_indirect(ctx, base, read_be32(base + opd));
}

u64 call_guest_callback(PPUContext& ctx, u32 opd, std::initializer_list<u64> args) {
    PPUContext saved = ctx;
    int n = 3;
    for (u64 a : args) ctx.r[n++] = a;
    call_guest_opd(ctx, opd);
    u64 r = ctx.r[3];
    ctx = saved;
    return r;
}

u32 GuestStackScratch::alloc(u32 size) {
    u8* base = mem::base();
    // The first block also skips the 288-byte protected zone the ABI grants below the stack pointer.
    u32 top = u32(ctx_.r[1]) - (ctx_.r[1] == saved_sp_ ? 288 : 0);
    u32 block = (top - ((size + 15) & ~15u)) & ~15u;
    std::memset(base + block, 0, size);
    // Below the block: a frame for the callee's linkage/parameter save area (0x70 bytes in
    // the 64-bit ABI), with the back chain pointing at the HLE caller's frame.
    ctx_.r[1] = block - 0x80;
    st64(base, ctx_.r[1], saved_sp_);
    return block;
}

void register_sys_prx_for_user() {
    const char* m = "sysPrxForUser";
    register_import(m, "sys_initialize_tls", sys_initialize_tls);
    register_import(m, "sys_lwmutex_create", sys_lwmutex_create);
    register_import(m, "sys_lwmutex_destroy", sys_lwmutex_destroy);
    register_import(m, "sys_lwmutex_lock", sys_lwmutex_lock);
    register_import(m, "sys_lwmutex_trylock", sys_lwmutex_trylock);
    register_import(m, "sys_lwmutex_unlock", sys_lwmutex_unlock);
    register_import(m, "sys_lwcond_create", sys_lwcond_create);
    register_import(m, "sys_lwcond_destroy", sys_lwcond_destroy);
    register_import(m, "sys_lwcond_signal", sys_lwcond_signal);
    register_import(m, "sys_lwcond_signal_all", sys_lwcond_signal_all);
    register_import(m, "sys_lwcond_signal_to", sys_lwcond_signal_to);
    register_import(m, "sys_lwcond_wait", sys_lwcond_wait);
    register_import(m, "sys_process_exit", sys_process_exit);
    register_import(m, "sys_prx_exitspawn_with_level", sys_prx_exitspawn_with_level);
    register_import(m, "_sys_process_atexitspawn", _sys_process_atexitspawn);
    register_import(m, "_sys_process_at_Exitspawn", _sys_process_atexitspawn);
    register_import(m, "sys_game_process_exitspawn", sys_game_process_exitspawn);
    register_import(m, "sys_time_get_system_time", sys_time_get_system_time);
    register_import(m, "sys_ppu_thread_get_id", sys_ppu_thread_get_id);
    register_import(m, "sys_ppu_thread_create", sys_ppu_thread_create);
    register_import(m, "sys_ppu_thread_exit", sys_ppu_thread_exit);
    register_import(m, "sys_mmapper_allocate_memory", sys_mmapper_allocate_memory);
    register_import(m, "sys_mmapper_free_memory", sys_mmapper_free_memory);
    register_import(m, "sys_mmapper_map_memory", sys_mmapper_map_memory);
    register_import(m, "sys_mmapper_unmap_memory", sys_mmapper_unmap_memory);
    register_import(m, "_sys_heap_create_heap", _sys_heap_create_heap);
    register_import(m, "_sys_heap_delete_heap", _sys_heap_delete_heap);
    register_import(m, "_sys_heap_malloc", _sys_heap_malloc);
    register_import(m, "_sys_heap_memalign", _sys_heap_memalign);
    register_import(m, "_sys_heap_free", _sys_heap_free);
    register_import(m, "sys_process_is_stack", sys_process_is_stack);
}

} // namespace rfom::hle

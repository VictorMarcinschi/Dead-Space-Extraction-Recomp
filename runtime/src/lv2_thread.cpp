// PPU threads: every guest thread is a host thread running recompiled code on
// its own PPUContext, stack and TLS. Guest memory is shared.
#include <rfom/lv2.hpp>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace rfom::lv2 {

namespace {

// Host priority for the guest's audio threads (Dead Space Extraction, 2026-11-12). On the console the sound
// path runs at priorities 99-103 (Sony's libmixer: _cellsurMixerMain, _sys_MixerChStripMain, _sys_mixerSurBusReq;
// EngineX's sound thread at 100, which every 10 ms runs an SPU task that produces the next 512 samples) and
// preempts the game (1001). Guest priorities are otherwise left to the host scheduler, where a thread that
// becomes ready waits for a free core like any other. The sound thread can only produce about 7 % faster than
// the output consumes, so every wake-up that came late on busy cores (another program, shader compiles, a load)
// left the mixer a moment without data: blocks of silence in the middle of the sound, heard as crackle (330-430
// such blocks per 10 s with eight competing threads). Threads created with a guest priority of 200 or better
// (the game's own threads start at 800) run at the audio clock's host priority; they sleep nearly all the time.
// RFOM_AUDIO_THREAD_PRIORITY=0: as before.
thread_local bool t_urgent = false;

void apply_host_priority(const std::string& name, s32 prio) {
#ifdef _WIN32
    static const bool on = [] { const char* e = std::getenv("RFOM_AUDIO_THREAD_PRIORITY"); return !(e && *e == '0'); }();
    if (!on || prio > 200) return;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    t_urgent = true;
    log(Log::Info, "ppu thread \"%s\" (guest priority %d): host priority raised (RFOM_AUDIO_THREAD_PRIORITY=0 leaves it)", name.c_str(), prio);
#else
    (void)name; (void)prio;
#endif
}

struct PPUThread {
    u32 id = 0;
    std::string name;
    PPUContext ctx{};
    u32 entry = 0;           // code address
    s32 prio = 0;
    bool joinable = false;
    bool exited = false;
    bool joining = false;
    u64 exit_status = 0;
    bool blocked_once = false;  // reached its first blocking call (or exited)
    std::atomic<u64> block_seq{0};  // number of blocking calls entered
    std::condition_variable cv;
};
thread_local PPUThread* t_self = nullptr;

std::mutex g_mutex;
std::map<u32, std::shared_ptr<PPUThread>> g_threads;
u32 g_next_id = 0x01000001;  // the primary thread is 0x01000000

[[noreturn]] void terminate_process(int code) {
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(code);
}

void thread_main(std::shared_ptr<PPUThread> t) {
    set_crash_context(&t->ctx);
    prof::thread_begin(("ppu " + t->name).c_str());
    strace::set_thread(t->id, "ppu " + t->name);
    t_self = t.get();
    apply_host_priority(t->name, t->prio);
    u64 status = 0;
    try {
        call_indirect(t->ctx, mem::base(), t->entry);
        status = t->ctx.r[3];
    } catch (const ThreadExit& e) {
        status = e.status;
    } catch (const ProcessExit& e) {
        log(Log::Info, "guest exited with code %d (from thread \"%s\")", e.code, t->name.c_str());
        terminate_process(e.code);
    }
    clear_crash_context();
    prof::thread_end();
    std::lock_guard<std::mutex> lk(g_mutex);
    t->exited = true;
    t->blocked_once = true;
    t->exit_status = status;
    t->cv.notify_all();
    log(Log::Info, "ppu thread %08X \"%s\" exited (status %llX)", t->id, t->name.c_str(), (unsigned long long)status);
    if (!t->joinable) g_threads.erase(t->id);
}

std::shared_ptr<PPUThread> find(u32 id) {
    auto it = g_threads.find(id);
    return it == g_threads.end() ? nullptr : it->second;
}

// --- Syscalls ------------------------------------------------------------------------
void sys_ppu_thread_exit(PPUContext& ctx, u8*) { ppu_thread_exit(ctx.r[3]); }

// sys_ppu_thread_join(thread_id, u64* vptr)
void sys_ppu_thread_join(PPUContext& ctx, u8* base) {
    u32 id = u32(ctx.r[3]), vptr = u32(ctx.r[4]);
    std::unique_lock<std::mutex> lk(g_mutex);
    auto t = find(id);
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    if (id == ctx.thread_id) { ctx.r[3] = CELL_EDEADLK; return; }
    if (!t->joinable || t->joining) { ctx.r[3] = CELL_EINVAL; return; }
    t->joining = true;
    t->cv.wait(lk, [&] { return t->exited; });
    if (vptr) st64(base, vptr, t->exit_status);
    g_threads.erase(id);
    ctx.r[3] = CELL_OK;
}

void sys_ppu_thread_detach(PPUContext& ctx, u8*) {
    u32 id = u32(ctx.r[3]);
    std::lock_guard<std::mutex> lk(g_mutex);
    auto t = find(id);
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    if (!t->joinable || t->joining) { ctx.r[3] = CELL_EINVAL; return; }
    t->joinable = false;
    if (t->exited) g_threads.erase(id);
    ctx.r[3] = CELL_OK;
}

// sys_ppu_thread_get_join_state(s32* isjoinable)
void sys_ppu_thread_get_join_state(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[3]);
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_mutex);
    auto t = find(ctx.thread_id);
    st32(base, out, t && t->joinable ? 1 : 0);
    ctx.r[3] = CELL_OK;
}

// Priorities are recorded but host scheduling is left to the OS.
void sys_ppu_thread_set_priority(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto t = find(u32(ctx.r[3]));
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    t->prio = s32(ctx.r[4]);
    ctx.r[3] = CELL_OK;
}

void sys_ppu_thread_get_priority(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[4]);
    std::lock_guard<std::mutex> lk(g_mutex);
    auto t = find(u32(ctx.r[3]));
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    st32(base, out, u32(t->prio));
    ctx.r[3] = CELL_OK;
}

void sys_ppu_thread_rename(PPUContext& ctx, u8* base) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto t = find(u32(ctx.r[3]));
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    if (u32 name = u32(ctx.r[4])) t->name.assign(reinterpret_cast<const char*>(base + name), strnlen(reinterpret_cast<const char*>(base + name), 27));
    ctx.r[3] = CELL_OK;
}

} // namespace

void register_thread_syscalls() {
    register_syscall(41, "sys_ppu_thread_exit", sys_ppu_thread_exit);
    register_syscall(44, "sys_ppu_thread_join", sys_ppu_thread_join);
    register_syscall(45, "sys_ppu_thread_detach", sys_ppu_thread_detach);
    register_syscall(46, "sys_ppu_thread_get_join_state", sys_ppu_thread_get_join_state);
    register_syscall(47, "sys_ppu_thread_set_priority", sys_ppu_thread_set_priority);
    register_syscall(48, "sys_ppu_thread_get_priority", sys_ppu_thread_get_priority);
    register_syscall(56, "sys_ppu_thread_rename", sys_ppu_thread_rename);
}

void register_main_thread(PPUContext& ctx, const std::string& name, s32 prio) {
    auto t = std::make_shared<PPUThread>();
    t->id = ctx.thread_id;
    t->name = name;
    t->prio = prio;
    t_self = t.get();
    std::lock_guard<std::mutex> lk(g_mutex);
    g_threads[t->id] = t;
}

s32 ppu_thread_priority(u32 thread_id) {
    if (t_self && t_self->id == thread_id) return t_self->prio;
    std::lock_guard<std::mutex> lk(g_mutex);
    auto t = find(thread_id);
    return t ? t->prio : 3071;
}

u64 ppu_thread_block_seq(u32 thread_id) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto t = find(thread_id);
    return t ? t->block_seq.load() : 0;
}

bool ppu_thread_wait_blocked(u32 thread_id, u64 seq, u32 timeout_us) {
    std::shared_ptr<PPUThread> t;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        t = find(thread_id);
    }
    if (!t) return false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(std::min<u64>(timeout_us, u64(1) << 50));
    while (t->block_seq.load() == seq) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        precise_sleep_for(std::chrono::microseconds(20));
    }
    return true;
}

bool ppu_thread_is_urgent() { return t_urgent; }

void ppu_thread_will_block() {
    PPUThread* t = t_self;
    if (!t) return;
    t->block_seq.fetch_add(1);
    if (t->blocked_once) return;
    std::lock_guard<std::mutex> lk(g_mutex);
    t->blocked_once = true;
    t->cv.notify_all();
}

u32 ppu_thread_create(u32 entry_opd, u64 arg, s32 prio, u32 stack_size, u64 flags, const std::string& name,
                      u64 tls_r13, u32* out_id) {
    u8* base = mem::base();
    if (!entry_opd || !mem::is_committed(entry_opd)) return CELL_EFAULT;
    if (flags & SYS_PPU_THREAD_CREATE_INTERRUPT) {
        log(Log::Warn, "ppu_thread_create: interrupt threads are not supported (\"%s\")", name.c_str());
        return CELL_EPERM;
    }
    stack_size = std::max<u32>((stack_size + 0xFFF) & ~0xFFFu, 0x4000);
    auto t = std::make_shared<PPUThread>();
    t->name = name;
    t->prio = prio;
    t->joinable = (flags & SYS_PPU_THREAD_CREATE_JOINABLE) != 0;
    t->entry = read_be32(base + entry_opd);
    u32 top = alloc_stack(stack_size);
    init_context(t->ctx, top);
    t->ctx.r[2] = read_be32(base + entry_opd + 4);
    t->ctx.r[3] = arg;
    t->ctx.r[13] = tls_r13;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        t->id = g_next_id++;
        t->ctx.thread_id = t->id;
        g_threads[t->id] = t;
    }
    set_thread_stack(t->id, top - stack_size, stack_size);
    *out_id = t->id;
    log(Log::Info, "ppu thread %08X \"%s\": entry %08X arg %llX prio %d stack 0x%X%s", t->id, name.c_str(), t->entry,
        (unsigned long long)arg, prio, stack_size, t->joinable ? " joinable" : "");
    std::thread(thread_main, t).detach();
    // A higher-priority thread (lower number) would run first on the PS3 and
    // usually reach its idle wait before the creator continues.
    PPUThread* creator = t_self;
    if (creator && prio < creator->prio) {
        std::unique_lock<std::mutex> lk(g_mutex);
        t->cv.wait_for(lk, std::chrono::milliseconds(50), [&] { return t->blocked_once; });
    }
    return CELL_OK;
}

[[noreturn]] void ppu_thread_exit(u64 status) { throw ThreadExit{status}; }

} // namespace rfom::lv2

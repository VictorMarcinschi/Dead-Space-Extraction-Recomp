// SPU thread groups (Heavenly Sword): SPU programs the game runs itself through the Lv-2 SPU thread
// syscalls, besides SPURS (cell_spurs.cpp) and raw SPUs (lv2_raw_spu.cpp).
//
// A group holds up to 6 SPU threads; sys_spu_thread_initialize loads an image (sys_spu_image_import
// of an SPU ELF) into a thread's own local store, sys_spu_thread_group_start runs every thread on
// its own host thread with the interpreter / recompiled code (spu::run), and the group ends when its
// threads have all exited (or one exits the group, or the PPU terminates it); sys_spu_thread_group_join
// waits for that. The SPU side talks to the kernel with stop codes:
//   0x100 yield, 0x101 group exit (status in the outbound mailbox), 0x102 thread exit (same),
//   0x110 / 0x111 receive / try-receive an event from a queue bound with sys_spu_thread_bind_queue
//   (queue number in the outbound mailbox; status + 3 data words come back in the inbound mailbox),
// and sys_spu_thread_send_event / throw_event through the outbound interrupt mailbox (port << 24 |
// data0, data1 in the outbound mailbox) to the queue connected to that port.
// Any other stop code is reported and ends that thread (fail loudly).
#include <rfom/lv2.hpp>
#include <rfom/spu.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace rfom::lv2 {

namespace {

constexpr u32 CELL_ESTAT = 0x8001000F, CELL_ENOTCONN = 0x80010016, CELL_ECANCELED = 0x80010013;
constexpr u32 kMaxThreads = 6;
constexpr u32 kStopYield = 0x100, kStopGroupExit = 0x101, kStopThreadExit = 0x102, kStopReceive = 0x110,
              kStopTryReceive = 0x111;
// sys_spu_thread_group_join causes
constexpr u32 JOIN_GROUP_EXIT = 1, JOIN_ALL_THREADS_EXIT = 2, JOIN_TERMINATED = 4;
// sys_spu_segment types
constexpr s32 SEG_COPY = 1, SEG_FILL = 2, SEG_INFO = 4;
constexpr u64 kUserEventKey = 0xFFFFFFFF53505501ull, kGroupRunKey = 0xFFFFFFFF53505500ull;

struct Group;

struct SpuThread final : spu::SPUHost {
    Group* g = nullptr;
    u32 id = 0, index = 0;
    std::string name;
    std::unique_ptr<spu::SPUContext> ctx = std::make_unique<spu::SPUContext>();
    std::thread thread;
    // initial state, restored at every group start
    u32 entry = 0;
    u64 args[4] = {};
    // event ports (spup -> queue) and bound queues for receive_event (spuq number -> queue)
    std::mutex m;
    std::map<u8, u32> ports;
    std::map<u32, u32> queues;
    u64 cfg = 0;
    s32 exit_status = 0;
    bool exited = false;

    bool on_stop(spu::SPUContext& c, u32 code) override;
    void on_out_intr_mbox(spu::SPUContext& c, u32 v) override;
    spu::SPUContext* group_peer(u32 n) override;
    void thread_main();
};

struct Group {
    u32 id = 0, num = 0, type = 0;
    s32 prio = 0;
    std::string name;
    std::array<std::unique_ptr<SpuThread>, kMaxThreads> threads;
    std::mutex m;
    std::condition_variable cv;
    bool started = false;  // between start and the end of the run
    u32 running = 0;       // host threads still running SPU code
    bool group_exit = false, terminated = false;
    u32 cause = 0;
    s32 status = 0;
    u32 run_queue = 0;     // sys_spu_thread_group_connect_event(SYS_SPU_THREAD_GROUP_EVENT_RUN)

    void stop_all() {
        for (auto& t : threads)
            if (t) {
                t->ctx->stop_request = true;
                std::lock_guard<std::mutex> lk(t->ctx->mbox_mutex);
                t->ctx->mbox_cv.notify_all();
            }
    }
};

std::mutex g_mutex;
std::map<u32, std::unique_ptr<Group>> g_groups;
std::map<u32, SpuThread*> g_threads;
u32 g_next_group = 0x04100100, g_next_thread = 0x02100100;

Group* find_group(u32 id) {
    auto it = g_groups.find(id);
    return it == g_groups.end() ? nullptr : it->second.get();
}
SpuThread* find_thread(u32 id) {
    auto it = g_threads.find(id);
    return it == g_threads.end() ? nullptr : it->second;
}

void set_preferred_u64(v128& r, u64 v) {  // logical doubleword 0 = words 0 / 1 = w[3] / w[2]
    r = {};
    r.w[3] = u32(v >> 32);
    r.w[2] = u32(v);
}

bool SpuThread::on_stop(spu::SPUContext& c, u32 code) {
    switch (code) {
    case kStopYield: return true;
    case kStopThreadExit: case kStopGroupExit: {
        u32 v = 0;
        spu::pop_out_mbox(c, v);
        {
            std::lock_guard<std::mutex> lk(m);
            exit_status = s32(v);
            exited = true;
        }
        if (code == kStopGroupExit) {
            std::lock_guard<std::mutex> lk(g->m);
            g->group_exit = true;
            g->status = s32(v);
        }
        log(Log::Info, "SPU thread %08X (%s): %s, status %d", id, name.c_str(), code == kStopGroupExit ? "group exit" : "thread exit", s32(v));
        if (code == kStopGroupExit) g->stop_all();
        return false;
    }
    case kStopReceive: case kStopTryReceive: {
        u32 spuq = 0;
        spu::pop_out_mbox(c, spuq);
        u32 q = 0;
        {
            std::lock_guard<std::mutex> lk(m);
            auto it = queues.find(spuq);
            if (it != queues.end()) q = it->second;
        }
        if (!q) {
            log(Log::Warn, "SPU thread %08X: receive_event on unbound queue number %u", id, spuq);
            spu::push_in_mbox(c, CELL_EINVAL);
            return true;
        }
        u64 e[4] = {};
        u32 r = event_queue_receive_host(q, code == kStopReceive, &c.stop_request, e);
        if (r == CELL_ECANCELED && c.stop_request) return false;  // group terminated while waiting
        if (r != CELL_OK) { spu::push_in_mbox(c, r); return true; }
        spu::push_in_mbox(c, CELL_OK);
        spu::push_in_mbox(c, u32(e[1]));
        spu::push_in_mbox(c, u32(e[2]));
        spu::push_in_mbox(c, u32(e[3]));
        return true;
    }
    }
    log(Log::Error, "SPU thread %08X (%s): unsupported stop code 0x%X at LS %05X: thread stopped", id, name.c_str(), code, c.pc - 4);
    spu::dump_fault_now(c, "unsupported SPU thread stop code");
    return false;
}

// sys_spu_thread_send_event (port < 64, waits for the status) / throw_event (64..127, does not).
void SpuThread::on_out_intr_mbox(spu::SPUContext& c, u32 v) {
    u32 code = v >> 24, data0 = v & 0xFFFFFF, data1 = 0;
    spu::pop_out_mbox(c, data1);
    if (code >= 128) {
        log(Log::Error, "SPU thread %08X wrote %08X to the interrupt mailbox (event flag operations are not implemented)", id, v);
        if (code == 128) spu::push_in_mbox(c, CELL_ESRCH);
        return;
    }
    const u8 port = u8(code & 63);
    u32 q = 0;
    {
        std::lock_guard<std::mutex> lk(m);
        auto it = ports.find(port);
        if (it != ports.end()) q = it->second;
    }
    u32 r = q ? event_queue_send(q, kUserEventKey, id, (u64(port) << 32) | data0, data1) : CELL_ENOTCONN;
    if (!q) {
        static int logged = 0;
        if (logged++ < 8) log(Log::Warn, "SPU thread %08X sent an event on unconnected port %u (data %06X %08X)", id, port, data0, data1);
    } else if (r != CELL_OK) {
        log(Log::Warn, "SPU thread %08X: event on port %u to queue %08X failed (%08X)", id, port, q, r);
    }
    if (code < 64) spu::push_in_mbox(c, r);
}

spu::SPUContext* SpuThread::group_peer(u32 n) {
    if (n >= kMaxThreads || !g->threads[n]) return nullptr;
    return g->threads[n]->ctx.get();
}

void SpuThread::thread_main() {
    prof::thread_begin(("spu thread " + name).c_str(), &ctx->pc, &ctx->executed);
    strace::set_thread(0x0D000000 + (id & 0xFFFF), "spu thread " + name);
    spu::code_written(*ctx);
    spu::Exit e = spu::run(*ctx);
    if (e == spu::Exit::Fault) {
        log(Log::Error, "SPU thread %08X (%s) fault at %05X: %s", id, name.c_str(), ctx->pc, ctx->fault.c_str());
        spu::dump_spus();
    } else if (e == spu::Exit::Halt) {
        log(Log::Error, "SPU thread %08X (%s) halted at %05X", id, name.c_str(), ctx->pc);
    }
    std::lock_guard<std::mutex> lk(g->m);
    if (--g->running == 0) {
        g->cause = g->terminated ? JOIN_TERMINATED : g->group_exit ? JOIN_GROUP_EXIT : JOIN_ALL_THREADS_EXIT;
        g->cv.notify_all();
        log(Log::Info, "SPU thread group %08X (%s) ended: cause %u, status %d", g->id, g->name.c_str(), g->cause, g->status);
    }
}

void join_host_threads(Group& g) {
    for (auto& t : g.threads)
        if (t && t->thread.joinable()) t->thread.join();
}

// --- sys_spu_image (sysPrxForUser) ------------------------------------------------------------
// sys_spu_image {u32 type, u32 entry_point, u32 segs, s32 nsegs};
// sys_spu_segment {s32 type, u32 ls_start, s32 size, u32 addr | value} (16 bytes).
// sys_spu_image_import(img, src (SPU ELF in memory), type): one COPY segment per PT_LOAD's file
// bytes (pointing at the ELF in memory) and a FILL segment for its zero tail.
void sys_spu_image_import(PPUContext& ctx, u8* base) {
    u32 img = u32(ctx.r[3]), src = u32(ctx.r[4]), type = u32(ctx.r[5]);
    if (!img || !src) { ctx.r[3] = CELL_EFAULT; return; }
    if (read_be32(base + src) != 0x7F454C46 || base[src + 4] != 1) {
        log(Log::Error, "sys_spu_image_import(%08X): not a 32-bit SPU ELF", src);
        ctx.r[3] = CELL_EINVAL;
        return;
    }
    const u32 entry = read_be32(base + src + 0x18), phoff = read_be32(base + src + 0x1C);
    const u32 phentsize = read_be16(base + src + 0x2A), phnum = read_be16(base + src + 0x2C);
    struct Seg { s32 type; u32 ls, size, addr; };
    std::vector<Seg> segs;
    for (u32 k = 0; k < phnum; k++) {
        const u8* ph = base + src + phoff + k * phentsize;
        if (read_be32(ph) != 1) continue;  // PT_LOAD
        const u32 off = read_be32(ph + 4), vaddr = read_be32(ph + 8), filesz = read_be32(ph + 0x10), memsz = read_be32(ph + 0x14);
        if (filesz) segs.push_back({SEG_COPY, vaddr, filesz, src + off});
        if (memsz > filesz) segs.push_back({SEG_FILL, vaddr + filesz, memsz - filesz, 0});
    }
    const u32 arr = user_alloc(u32(16 * std::max<size_t>(segs.size(), 1)), 16);
    if (!arr) { ctx.r[3] = CELL_ENOMEM; return; }
    for (size_t k = 0; k < segs.size(); k++) {
        st32(base, arr + 16 * k + 0, u32(segs[k].type));
        st32(base, arr + 16 * k + 4, segs[k].ls);
        st32(base, arr + 16 * k + 8, segs[k].size);
        st32(base, arr + 16 * k + 12, segs[k].addr);
    }
    st32(base, img + 0, type);
    st32(base, img + 4, entry);
    st32(base, img + 8, arr);
    st32(base, img + 12, u32(segs.size()));
    log(Log::Info, "sys_spu_image_import(%08X, src %08X, type %u): entry %05X, %zu segments", img, src, type, entry, segs.size());
    ctx.r[3] = CELL_OK;
}
void sys_spu_image_close(PPUContext& ctx, u8* base) {
    u32 img = u32(ctx.r[3]);
    if (!img) { ctx.r[3] = CELL_EFAULT; return; }
    if (u32 arr = ld32(base, img + 8)) user_free(arr);
    st32(base, img + 8, 0);
    st32(base, img + 12, 0);
    ctx.r[3] = CELL_OK;
}

// --- syscalls -----------------------------------------------------------------------------------
// 170 sys_spu_thread_group_create(u32* id, u32 num, s32 prio, attr {u32 nsize, u32 name, s32 type, u32 ct})
void sys_spu_thread_group_create(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[3]), num = u32(ctx.r[4]), attr = u32(ctx.r[6]);
    if (!out || !attr) { ctx.r[3] = CELL_EFAULT; return; }
    if (num < 1 || num > kMaxThreads) { ctx.r[3] = CELL_EINVAL; return; }
    auto g = std::make_unique<Group>();
    g->num = num;
    g->prio = s32(ctx.r[5]);
    g->type = ld32(base, attr + 8);
    if (u32 name = ld32(base, attr + 4)) g->name = std::string(reinterpret_cast<const char*>(base + name), strnlen(reinterpret_cast<const char*>(base + name), std::min<u32>(ld32(base, attr), 128)));
    std::lock_guard<std::mutex> lk(g_mutex);
    g->id = g_next_group++;
    st32(base, out, g->id);
    log(Log::Info, "sys_spu_thread_group_create(\"%s\", %u threads, prio %d, type %X) -> %08X", g->name.c_str(), num, g->prio, g->type, g->id);
    g_groups[g->id] = std::move(g);
    ctx.r[3] = CELL_OK;
}

// 171 sys_spu_thread_group_destroy(id)
void sys_spu_thread_group_destroy(PPUContext& ctx, u8*) {
    std::unique_ptr<Group> g;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto it = g_groups.find(u32(ctx.r[3]));
        if (it == g_groups.end()) { ctx.r[3] = CELL_ESRCH; return; }
        {
            std::lock_guard<std::mutex> gl(it->second->m);
            if (it->second->running) { ctx.r[3] = CELL_EBUSY; return; }
        }
        g = std::move(it->second);
        g_groups.erase(it);
        for (auto& t : g->threads)
            if (t) g_threads.erase(t->id);
    }
    join_host_threads(*g);
    for (auto& t : g->threads)
        if (t) spu::unregister_spu(t->ctx.get());
    log(Log::Info, "sys_spu_thread_group_destroy(%08X)", g->id);
    ctx.r[3] = CELL_OK;
}

// 172 sys_spu_thread_initialize(u32* thread, group, spu_num, img*, attr {u32 name, u32 nsize, u32 option}, arg {u64 x4})
void sys_spu_thread_initialize(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[3]), gid = u32(ctx.r[4]), index = u32(ctx.r[5]), img = u32(ctx.r[6]), attr = u32(ctx.r[7]), arg = u32(ctx.r[8]);
    if (!out || !img || !attr || !arg) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_mutex);
    Group* g = find_group(gid);
    if (!g) { ctx.r[3] = CELL_ESRCH; return; }
    if (index >= g->num) { ctx.r[3] = CELL_EINVAL; return; }
    if (g->threads[index] || g->started) { ctx.r[3] = CELL_EBUSY; return; }
    auto t = std::make_unique<SpuThread>();
    t->g = g;
    t->index = index;
    t->id = g_next_thread++;
    if (u32 name = ld32(base, attr)) t->name = std::string(reinterpret_cast<const char*>(base + name), strnlen(reinterpret_cast<const char*>(base + name), std::min<u32>(ld32(base, attr + 4), 128)));
    if (t->name.empty()) t->name = std::to_string(index);
    t->entry = ld32(base, img + 4);
    for (int k = 0; k < 4; k++) t->args[k] = ld64(base, arg + 8 * k);
    spu::SPUContext& c = *t->ctx;
    c.host = t.get();
    c.id = t->id;
    c.name = "spu thread " + t->name;
    const u32 segs = ld32(base, img + 8), nsegs = ld32(base, img + 12);
    for (u32 k = 0; k < nsegs; k++) {
        const u32 s = segs + 16 * k;
        const s32 type = s32(ld32(base, s));
        const u32 ls = ld32(base, s + 4), size = ld32(base, s + 8), v = ld32(base, s + 12);
        if (type == SEG_INFO) continue;
        if (ls >= spu::kLsSize || size > spu::kLsSize - ls) { ctx.r[3] = CELL_EINVAL; return; }
        if (type == SEG_COPY) std::memcpy(c.ls + ls, base + v, size);
        else if (type == SEG_FILL) for (u32 o = 0; o + 4 <= size; o += 4) write_be32(c.ls + ls + o, v);
        else { log(Log::Error, "sys_spu_thread_initialize: segment type %d is not supported", type); ctx.r[3] = CELL_EINVAL; return; }
    }
    st32(base, out, t->id);
    log(Log::Info, "sys_spu_thread_initialize(group %08X, index %u, \"%s\", entry %05X, args %llX %llX %llX %llX) -> %08X", gid, index,
        t->name.c_str(), t->entry, (unsigned long long)t->args[0], (unsigned long long)t->args[1], (unsigned long long)t->args[2],
        (unsigned long long)t->args[3], t->id);
    spu::register_spu(&c);
    g_threads[t->id] = t.get();
    g->threads[index] = std::move(t);
    ctx.r[3] = CELL_OK;
}

// 173 sys_spu_thread_group_start(id): every thread from its entry point with its arguments
void sys_spu_thread_group_start(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    Group* g = find_group(u32(ctx.r[3]));
    if (!g) { ctx.r[3] = CELL_ESRCH; return; }
    join_host_threads(*g);  // (a previous run's threads have returned: join cleared `started`)
    std::lock_guard<std::mutex> gl(g->m);
    if (g->started) { ctx.r[3] = CELL_ESTAT; return; }
    u32 n = 0;
    for (auto& t : g->threads) if (t) n++;
    if (n != g->num) { ctx.r[3] = CELL_ESTAT; return; }
    g->started = true;
    g->group_exit = g->terminated = false;
    g->cause = 0;
    g->status = 0;
    g->running = n;
    for (auto& t : g->threads) {
        if (!t) continue;  // (slots past the group's thread count)
        spu::SPUContext& c = *t->ctx;
        for (auto& r : c.gpr) r = {};
        for (int k = 0; k < 4; k++) set_preferred_u64(c.gpr[3 + k], t->args[k]);
        c.gpr[1].w[3] = 0x3FFF0;  // stack pointer at the top of LS
        c.pc = t->entry & 0x3FFFC;
        c.stop_request = false;
        t->exited = false;
        t->thread = std::thread([p = t.get()] { p->thread_main(); });
    }
    if (g->run_queue) event_queue_send(g->run_queue, kGroupRunKey, g->id, 0, 0);
    log(Log::Info, "sys_spu_thread_group_start(%08X \"%s\"): %u threads", g->id, g->name.c_str(), n);
    ctx.r[3] = CELL_OK;
}

// 177 sys_spu_thread_group_terminate(id, s32 value)
void sys_spu_thread_group_terminate(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    Group* g = find_group(u32(ctx.r[3]));
    if (!g) { ctx.r[3] = CELL_ESRCH; return; }
    {
        std::lock_guard<std::mutex> gl(g->m);
        if (!g->started) { ctx.r[3] = CELL_ESTAT; return; }
        g->terminated = true;
        g->status = s32(ctx.r[4]);
    }
    g->stop_all();
    log(Log::Info, "sys_spu_thread_group_terminate(%08X, %d)", g->id, s32(ctx.r[4]));
    ctx.r[3] = CELL_OK;
}

// 178 sys_spu_thread_group_join(id, u32* cause, s32* status)
void sys_spu_thread_group_join(PPUContext& ctx, u8* base) {
    Group* g;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g = find_group(u32(ctx.r[3]));
    }
    if (!g) { ctx.r[3] = CELL_ESRCH; return; }
    std::unique_lock<std::mutex> gl(g->m);
    if (!g->started) { ctx.r[3] = CELL_ESTAT; return; }
    g->cv.wait(gl, [&] { return g->running == 0; });
    g->started = false;
    if (ctx.r[4]) st32(base, u32(ctx.r[4]), g->cause);
    if (ctx.r[5]) st32(base, u32(ctx.r[5]), u32(g->status));
    ctx.r[3] = CELL_OK;
}

// 174 / 175 / 176: suspend / resume / yield. The host scheduler runs SPU threads; a suspended group
// keeps running (logged once).
void sys_spu_thread_group_suspend_resume(PPUContext& ctx, u8*) {
    static int logged = 0;
    if (logged++ < 4) log(Log::Warn, "sys_spu_thread_group_suspend / resume(%08X): not modelled (group keeps running)", u32(ctx.r[3]));
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = find_group(u32(ctx.r[3])) ? CELL_OK : CELL_ESRCH;
}
void sys_spu_thread_group_yield(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = find_group(u32(ctx.r[3])) ? CELL_OK : CELL_ESRCH;
}
// 179 / 180 set / get priority
void sys_spu_thread_group_set_priority(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    Group* g = find_group(u32(ctx.r[3]));
    if (!g) { ctx.r[3] = CELL_ESRCH; return; }
    g->prio = s32(ctx.r[4]);
    ctx.r[3] = CELL_OK;
}
void sys_spu_thread_group_get_priority(PPUContext& ctx, u8* base) {
    std::lock_guard<std::mutex> lk(g_mutex);
    Group* g = find_group(u32(ctx.r[3]));
    if (!g) { ctx.r[3] = CELL_ESRCH; return; }
    if (!ctx.r[4]) { ctx.r[3] = CELL_EFAULT; return; }
    st32(base, u32(ctx.r[4]), u32(g->prio));
    ctx.r[3] = CELL_OK;
}

// 181 sys_spu_thread_write_ls(thread, lsa, u64 value, type) / 182 read_ls(thread, lsa, u64* value, type)
void sys_spu_thread_write_ls(PPUContext& ctx, u8*) {
    u32 lsa = u32(ctx.r[4]), type = u32(ctx.r[6]);
    u64 v = ctx.r[5];
    std::lock_guard<std::mutex> lk(g_mutex);
    SpuThread* t = find_thread(u32(ctx.r[3]));
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    if ((type != 1 && type != 2 && type != 4 && type != 8) || (lsa & (type - 1)) || lsa >= spu::kLsSize) { ctx.r[3] = CELL_EINVAL; return; }
    u8* p = t->ctx->ls + lsa;
    for (u32 k = 0; k < type; k++) p[k] = u8(v >> (8 * (type - 1 - k)));
    spu::ls_written_remote(*t->ctx, lsa, type);
    ctx.r[3] = CELL_OK;
}
void sys_spu_thread_read_ls(PPUContext& ctx, u8* base) {
    u32 lsa = u32(ctx.r[4]), out = u32(ctx.r[5]), type = u32(ctx.r[6]);
    std::lock_guard<std::mutex> lk(g_mutex);
    SpuThread* t = find_thread(u32(ctx.r[3]));
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    if ((type != 1 && type != 2 && type != 4 && type != 8) || (lsa & (type - 1)) || lsa >= spu::kLsSize) { ctx.r[3] = CELL_EINVAL; return; }
    const u8* p = t->ctx->ls + lsa;
    u64 v = 0;
    for (u32 k = 0; k < type; k++) v = (v << 8) | p[k];
    st64(base, out, v);
    ctx.r[3] = CELL_OK;
}

// 185 sys_spu_thread_group_connect_event(group, queue, type) / 186 disconnect
void sys_spu_thread_group_connect_event(PPUContext& ctx, u8*) {
    u32 type = u32(ctx.r[5]);
    std::lock_guard<std::mutex> lk(g_mutex);
    Group* g = find_group(u32(ctx.r[3]));
    if (!g) { ctx.r[3] = CELL_ESRCH; return; }
    if (type == 1) g->run_queue = u32(ctx.r[4]);  // SYS_SPU_THREAD_GROUP_EVENT_RUN
    else log(Log::Warn, "sys_spu_thread_group_connect_event(%08X, queue %08X, type %u): only RUN events are raised", g->id, u32(ctx.r[4]), type);
    ctx.r[3] = CELL_OK;
}
void sys_spu_thread_group_disconnect_event(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    Group* g = find_group(u32(ctx.r[3]));
    if (!g) { ctx.r[3] = CELL_ESRCH; return; }
    if (u32(ctx.r[4]) == 1) g->run_queue = 0;
    ctx.r[3] = CELL_OK;
}

// 187 / 188 sys_spu_thread_set_spu_cfg / get_spu_cfg (signal notification OR modes)
void sys_spu_thread_set_spu_cfg(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    SpuThread* t = find_thread(u32(ctx.r[3]));
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    if (ctx.r[4] > 3) { ctx.r[3] = CELL_EINVAL; return; }
    t->cfg = ctx.r[4];
    if (t->cfg) log(Log::Warn, "sys_spu_thread_set_spu_cfg(%08X, %llu): signal OR mode is not modelled (overwrite)", t->id, (unsigned long long)t->cfg);
    ctx.r[3] = CELL_OK;
}
void sys_spu_thread_get_spu_cfg(PPUContext& ctx, u8* base) {
    std::lock_guard<std::mutex> lk(g_mutex);
    SpuThread* t = find_thread(u32(ctx.r[3]));
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    if (!ctx.r[4]) { ctx.r[3] = CELL_EFAULT; return; }
    st64(base, u32(ctx.r[4]), t->cfg);
    ctx.r[3] = CELL_OK;
}

// 190 sys_spu_thread_write_spu_mb(thread, value)
void sys_spu_thread_write_spu_mb(PPUContext& ctx, u8*) {
    SpuThread* t;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        t = find_thread(u32(ctx.r[3]));
    }
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    spu::push_in_mbox(*t->ctx, u32(ctx.r[4]));
    ctx.r[3] = CELL_OK;
}

// 191 sys_spu_thread_connect_event(thread, queue, type, spup) / 192 disconnect(thread, type, spup)
void sys_spu_thread_connect_event(PPUContext& ctx, u8*) {
    u32 q = u32(ctx.r[4]), type = u32(ctx.r[5]), spup = u32(ctx.r[6]);
    std::lock_guard<std::mutex> lk(g_mutex);
    SpuThread* t = find_thread(u32(ctx.r[3]));
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    if (type != 1 || spup > 63) {  // SYS_SPU_THREAD_EVENT_USER only
        log(Log::Warn, "sys_spu_thread_connect_event(%08X, queue %08X, type %u, port %u): unsupported", t->id, q, type, spup);
        ctx.r[3] = CELL_EINVAL;
        return;
    }
    if (!event_queue_exists(q)) { ctx.r[3] = CELL_ESRCH; return; }
    std::lock_guard<std::mutex> tl(t->m);
    if (t->ports.count(u8(spup))) { ctx.r[3] = 0x80010015; return; }  // CELL_EISCONN
    t->ports[u8(spup)] = q;
    ctx.r[3] = CELL_OK;
}
void sys_spu_thread_disconnect_event(PPUContext& ctx, u8*) {
    u32 spup = u32(ctx.r[5]);
    std::lock_guard<std::mutex> lk(g_mutex);
    SpuThread* t = find_thread(u32(ctx.r[3]));
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    std::lock_guard<std::mutex> tl(t->m);
    ctx.r[3] = t->ports.erase(u8(spup)) ? CELL_OK : CELL_ENOTCONN;
}

// 193 sys_spu_thread_bind_queue(thread, queue, spuq_num) / 194 unbind(thread, spuq_num)
void sys_spu_thread_bind_queue(PPUContext& ctx, u8*) {
    u32 q = u32(ctx.r[4]), num = u32(ctx.r[5]);
    std::lock_guard<std::mutex> lk(g_mutex);
    SpuThread* t = find_thread(u32(ctx.r[3]));
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    if (!event_queue_exists(q)) { ctx.r[3] = CELL_ESRCH; return; }
    std::lock_guard<std::mutex> tl(t->m);
    if (t->queues.count(num)) { ctx.r[3] = CELL_EBUSY; return; }
    t->queues[num] = q;
    ctx.r[3] = CELL_OK;
}
void sys_spu_thread_unbind_queue(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    SpuThread* t = find_thread(u32(ctx.r[3]));
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    std::lock_guard<std::mutex> tl(t->m);
    ctx.r[3] = t->queues.erase(u32(ctx.r[4])) ? CELL_OK : CELL_ESRCH;
}

// 251 sys_spu_thread_group_connect_event_all_threads(group, queue, u64 req (port mask), u8* spup)
void sys_spu_thread_group_connect_event_all_threads(PPUContext& ctx, u8* base) {
    u32 q = u32(ctx.r[4]), out = u32(ctx.r[6]);
    u64 req = ctx.r[5];
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_mutex);
    Group* g = find_group(u32(ctx.r[3]));
    if (!g) { ctx.r[3] = CELL_ESRCH; return; }
    if (!event_queue_exists(q)) { ctx.r[3] = CELL_ESRCH; return; }
    for (u32 port = 0; port < 64; port++) {
        if (!((req >> port) & 1)) continue;
        bool used = false;
        for (auto& t : g->threads)
            if (t) { std::lock_guard<std::mutex> tl(t->m); used |= t->ports.count(u8(port)) != 0; }
        if (used) continue;
        for (auto& t : g->threads)
            if (t) { std::lock_guard<std::mutex> tl(t->m); t->ports[u8(port)] = q; }
        base[out] = u8(port);
        log(Log::Info, "sys_spu_thread_group_connect_event_all_threads(%08X, queue %08X): port %u", g->id, q, port);
        ctx.r[3] = CELL_OK;
        return;
    }
    ctx.r[3] = CELL_EBUSY;
}
// 252 sys_spu_thread_group_disconnect_event_all_threads(group, u8 spup)
void sys_spu_thread_group_disconnect_event_all_threads(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    Group* g = find_group(u32(ctx.r[3]));
    if (!g) { ctx.r[3] = CELL_ESRCH; return; }
    for (auto& t : g->threads)
        if (t) { std::lock_guard<std::mutex> tl(t->m); t->ports.erase(u8(ctx.r[4])); }
    ctx.r[3] = CELL_OK;
}

// 165 sys_spu_thread_get_exit_status(thread, s32* status)
void sys_spu_thread_get_exit_status(PPUContext& ctx, u8* base) {
    std::lock_guard<std::mutex> lk(g_mutex);
    SpuThread* t = find_thread(u32(ctx.r[3]));
    if (!t) { ctx.r[3] = CELL_ESRCH; return; }
    if (!ctx.r[4]) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> tl(t->m);
    if (!t->exited) { ctx.r[3] = CELL_ESTAT; return; }
    st32(base, u32(ctx.r[4]), u32(t->exit_status));
    ctx.r[3] = CELL_OK;
}

} // namespace

spu::SPUContext* spu_thread_context(u32 thread_id) {
    std::lock_guard<std::mutex> lk(g_mutex);
    SpuThread* t = find_thread(thread_id);
    return t ? t->ctx.get() : nullptr;
}

void register_spu_thread_syscalls() {
    register_syscall(165, "sys_spu_thread_get_exit_status", sys_spu_thread_get_exit_status);
    register_syscall(170, "sys_spu_thread_group_create", sys_spu_thread_group_create);
    register_syscall(171, "sys_spu_thread_group_destroy", sys_spu_thread_group_destroy);
    register_syscall(172, "sys_spu_thread_initialize", sys_spu_thread_initialize);
    register_syscall(173, "sys_spu_thread_group_start", sys_spu_thread_group_start);
    register_syscall(174, "sys_spu_thread_group_suspend", sys_spu_thread_group_suspend_resume);
    register_syscall(175, "sys_spu_thread_group_resume", sys_spu_thread_group_suspend_resume);
    register_syscall(176, "sys_spu_thread_group_yield", sys_spu_thread_group_yield);
    register_syscall(177, "sys_spu_thread_group_terminate", sys_spu_thread_group_terminate);
    register_syscall(178, "sys_spu_thread_group_join", sys_spu_thread_group_join);
    register_syscall(179, "sys_spu_thread_group_set_priority", sys_spu_thread_group_set_priority);
    register_syscall(180, "sys_spu_thread_group_get_priority", sys_spu_thread_group_get_priority);
    register_syscall(181, "sys_spu_thread_write_ls", sys_spu_thread_write_ls);
    register_syscall(182, "sys_spu_thread_read_ls", sys_spu_thread_read_ls);
    register_syscall(185, "sys_spu_thread_group_connect_event", sys_spu_thread_group_connect_event);
    register_syscall(186, "sys_spu_thread_group_disconnect_event", sys_spu_thread_group_disconnect_event);
    register_syscall(187, "sys_spu_thread_set_spu_cfg", sys_spu_thread_set_spu_cfg);
    register_syscall(188, "sys_spu_thread_get_spu_cfg", sys_spu_thread_get_spu_cfg);
    register_syscall(190, "sys_spu_thread_write_spu_mb", sys_spu_thread_write_spu_mb);
    register_syscall(191, "sys_spu_thread_connect_event", sys_spu_thread_connect_event);
    register_syscall(192, "sys_spu_thread_disconnect_event", sys_spu_thread_disconnect_event);
    register_syscall(193, "sys_spu_thread_bind_queue", sys_spu_thread_bind_queue);
    register_syscall(194, "sys_spu_thread_unbind_queue", sys_spu_thread_unbind_queue);
    register_syscall(251, "sys_spu_thread_group_connect_event_all_threads", sys_spu_thread_group_connect_event_all_threads);
    register_syscall(252, "sys_spu_thread_group_disconnect_event_all_threads", sys_spu_thread_group_disconnect_event_all_threads);
}

// (imports are bound from hle's register_modules, not with the syscalls)
void register_spu_image_imports() {
    hle::register_import("sysPrxForUser", "sys_spu_image_import", sys_spu_image_import);
    hle::register_import("sysPrxForUser", "sys_spu_image_close", sys_spu_image_close);
}

} // namespace rfom::lv2

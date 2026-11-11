// Raw SPUs: SPUs the PPU drives directly through memory-mapped registers
// (sys_raw_spu_create + problem-state MMIO), without an SPU thread group.
//
// Raw SPU n owns the 1 MB window 0xE0000000 + n * 0x100000:
//   +0x00000  local store (256 KB): real guest memory, shared with the SPU's
//             SPUContext, so PPU loads/stores and SPU DMA to it need no emulation;
//   +0x40000  problem-state registers (128 KB): never committed; 32-bit PPU
//             accesses reach raw_spu_read/raw_spu_write through mmio_ld32/st32
//             (ppu.hpp), anything else faults loudly.
// Each raw SPU runs the interpreter on its own host thread while SPU_RunCntl is 1.
// Proxy DMA (MFC_* registers) completes synchronously. Raw SPU interrupts
// (sys_raw_spu_create_interrupt_tag & co.) are not implemented.
#include <rfom/lv2.hpp>
#include <rfom/spu.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace rfom::lv2 {

namespace {

constexpr u32 kRawBase = 0xE0000000, kRawStride = 0x100000, kProbOffset = 0x40000, kProbSize = 0x20000;
constexpr u32 kMaxRaw = 5;

// Problem-state register offsets (CBEA)
enum : u32 {
    MFC_LSA_R = 0x3004, MFC_EAH_R = 0x3008, MFC_EAL_R = 0x300C, MFC_Size_Tag_R = 0x3010, MFC_Class_CMD_R = 0x3014,
    MFC_QStatus_R = 0x3104, Prxy_QueryType_R = 0x3204, Prxy_QueryMask_R = 0x321C, Prxy_TagStatus_R = 0x322C,
    SPU_Out_MBox_R = 0x4004, SPU_In_MBox_R = 0x400C, SPU_MBox_Status_R = 0x4014, SPU_RunCntl_R = 0x401C,
    SPU_Status_R = 0x4024, SPU_NPC_R = 0x4034, SPU_Sig_Notify_1_R = 0x1400C, SPU_Sig_Notify_2_R = 0x1C00C,
};
// SPU_Status bits; the stop code is in bits 31-16 when STOPPED_BY_STOP is set.
enum : u32 { SPU_STATUS_RUNNING = 0x1, SPU_STATUS_STOPPED_BY_STOP = 0x2, SPU_STATUS_STOPPED_BY_HALT = 0x4 };

struct RawSpu final : spu::SPUHost {
    const u32 id;
    spu::SPUContext ctx;
    std::mutex m;
    std::condition_variable cv;
    bool run = false, running = false, quit = false;
    u32 npc = 0, status = 0;
    // MFC proxy command parameters and the tag-group query
    std::mutex proxy_mutex;
    u32 lsa = 0, eah = 0, eal = 0, size_tag = 0, cmd_status = 0, query_type = 0, query_mask = 0;
    std::deque<u32> out_intr;  // SPU_WrOutIntrMbox values (read with sys_raw_spu_read_puint_mb)
    bool warned_empty_out = false;
    std::thread thread;

    explicit RawSpu(u32 n) : id(n), ctx(mem::base() + kRawBase + n * kRawStride) {
        ctx.host = this;
        ctx.id = n;
        ctx.name = "raw" + std::to_string(n);
    }
    bool on_stop(spu::SPUContext&, u32) override { return false; }  // a raw SPU simply stops
    void on_out_intr_mbox(spu::SPUContext&, u32 v) override {
        std::lock_guard<std::mutex> lk(m);
        out_intr.push_back(v);
    }

    void thread_main() {
        prof::thread_begin(("raw spu " + std::to_string(id)).c_str(), &ctx.pc, &ctx.executed);
        strace::set_thread(0x0C000000 + id, "raw spu " + std::to_string(id));
        for (;;) {
            std::unique_lock<std::mutex> lk(m);
            cv.wait(lk, [&] { return run || quit; });
            if (quit) return;
            ctx.pc = npc & 0x3FFFC;
            ctx.stop_request = false;
            running = true;
            status = SPU_STATUS_RUNNING;
            lk.unlock();
            spu::code_written(ctx);  // the PPU writes this LS directly while the SPU is stopped
            spu::Exit e = spu::run(ctx);
            lk.lock();
            running = false;
            run = false;
            npc = ctx.pc;
            switch (e) {
            case spu::Exit::Stop:
                status = (ctx.exit_code << 16) | SPU_STATUS_STOPPED_BY_STOP;
                log(Log::Info, "raw SPU %u stopped with code 0x%X (next LS %05X, $0=%05X $2=%08X $4=%08X, %llu instructions)", id,
                    ctx.exit_code, ctx.pc, ctx.gpr[0].w[3], ctx.gpr[2].w[3], ctx.gpr[4].w[3], (unsigned long long)ctx.executed);
                spu::report_stale_blocks(ctx);
                spu::dump_line_watch();
                break;
            case spu::Exit::Requested: case spu::Exit::Block: status = 0; break;
            case spu::Exit::Halt:
                status = SPU_STATUS_STOPPED_BY_HALT;
                log(Log::Error, "raw SPU %u halted at %05X", id, ctx.pc);
                break;
            case spu::Exit::Fault:
                status = SPU_STATUS_STOPPED_BY_HALT;
                log(Log::Error, "raw SPU %u fault at %05X: %s", id, ctx.pc, ctx.fault.c_str());
                spu::dump_spus();
                break;
            }
            cv.notify_all();
        }
    }

    // SPU_RunCntl
    void set_run(u32 v) {
        if (v == 1) {
            std::lock_guard<std::mutex> lk(m);
            if (!running) { run = true; cv.notify_all(); }
        } else if (v == 0) {
            std::unique_lock<std::mutex> lk(m);
            run = false;
            if (running) {
                ctx.stop_request = true;
                ctx.mbox_cv.notify_all();
                cv.wait(lk, [&] { return !running; });
            }
        } else {
            fatal("raw SPU %u: SPU_RunCntl value %u (isolation mode) is not supported", id, v);
        }
    }
};

std::mutex g_mutex;
std::array<std::atomic<RawSpu*>, kMaxRaw> g_spus{};
std::array<std::unique_ptr<RawSpu>, kMaxRaw> g_owned;
u32 g_limit = kMaxRaw;

RawSpu& spu_at(u32 id, u32 off, bool write) {
    RawSpu* r = id < kMaxRaw ? g_spus[id].load(std::memory_order_acquire) : nullptr;
    if (!r) fatal("%s of raw SPU %u problem-state register +0x%05X, but that raw SPU does not exist", write ? "write" : "read", id, off);
    return *r;
}

u32 raw_spu_read(u32 id, u32 off) {
    RawSpu& r = spu_at(id, off, false);
    switch (off) {
    case MFC_LSA_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); return r.lsa; }
    case MFC_EAH_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); return r.eah; }
    case MFC_EAL_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); return r.eal; }
    case MFC_Size_Tag_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); return r.size_tag; }
    case MFC_Class_CMD_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); return r.cmd_status; }  // 0: enqueued
    case MFC_QStatus_R: return 0x80000008;  // queue empty, 8 free entries
    case Prxy_QueryType_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); return r.query_type; }
    case Prxy_QueryMask_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); return r.query_mask; }
    // Proxy DMA is synchronous: every queried tag group is complete.
    case Prxy_TagStatus_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); return r.query_mask; }
    case SPU_Out_MBox_R: {
        u32 v = 0;
        if (!spu::pop_out_mbox(r.ctx, v) && !r.warned_empty_out) {
            r.warned_empty_out = true;
            log(Log::Warn, "raw SPU %u: SPU_Out_MBox read while empty (returns 0)", id);
        }
        return v;
    }
    case SPU_MBox_Status_R: {
        u32 s = spu::mbox_status(r.ctx);
        std::lock_guard<std::mutex> lk(r.m);
        return s | (u32(std::min<size_t>(r.out_intr.size(), 1)) << 16);
    }
    case SPU_RunCntl_R: { std::lock_guard<std::mutex> lk(r.m); return r.run || r.running ? 1 : 0; }
    case SPU_Status_R: { std::lock_guard<std::mutex> lk(r.m); return r.running ? SPU_STATUS_RUNNING : r.status; }
    case SPU_NPC_R: { std::lock_guard<std::mutex> lk(r.m); return r.running ? r.ctx.pc : r.npc; }
    }
    fatal("read of unknown raw SPU %u problem-state register +0x%05X", id, off);
}

void raw_spu_write(u32 id, u32 off, u32 v) {
    RawSpu& r = spu_at(id, off, true);
    switch (off) {
    case MFC_LSA_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); r.lsa = v; return; }
    case MFC_EAH_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); r.eah = v; return; }
    case MFC_EAL_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); r.eal = v; return; }
    case MFC_Size_Tag_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); r.size_tag = v; return; }
    case MFC_Class_CMD_R: {
        std::lock_guard<std::mutex> lk(r.proxy_mutex);
        std::string err;
        if (!spu::proxy_command(r.ctx, v & 0xFF, r.lsa, r.eah, r.eal, r.size_tag >> 16, err))
            fatal("raw SPU %u proxy DMA: %s", id, err.c_str());
        r.cmd_status = 0;
        return;
    }
    case Prxy_QueryType_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); r.query_type = v; return; }
    case Prxy_QueryMask_R: { std::lock_guard<std::mutex> lk(r.proxy_mutex); r.query_mask = v; return; }
    case SPU_In_MBox_R: spu::write_in_mbox_mmio(r.ctx, v); return;
    case SPU_RunCntl_R: r.set_run(v); return;
    case SPU_NPC_R: {
        std::lock_guard<std::mutex> lk(r.m);
        if (r.running) fatal("raw SPU %u: SPU_NPC written while the SPU runs", id);
        r.npc = v;
        return;
    }
    case SPU_Sig_Notify_1_R: case SPU_Sig_Notify_2_R:
        fatal("raw SPU %u: signal notification registers are not implemented (write %08X to +0x%05X)", id, v, off);
    }
    fatal("write of %08X to unknown raw SPU %u problem-state register +0x%05X", v, id, off);
}

bool is_problem_state(u32 ea, u32& id, u32& off) {
    if (ea < kRawBase || ea >= kRawBase + kMaxRaw * kRawStride) return false;
    u32 rel = ea - kRawBase, w = rel & (kRawStride - 1);
    if (w < kProbOffset || w >= kProbOffset + kProbSize) return false;
    id = rel / kRawStride;
    off = w - kProbOffset;
    return true;
}

// --- Syscalls ------------------------------------------------------------------------------
// sys_raw_spu_create(u32* id, attr)
void sys_raw_spu_create(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[3]);
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    u32 id = 0;
    u32 r = raw_spu_create(&id);
    if (r == CELL_OK) st32(base, out, id);
    ctx.r[3] = r;
}
void sys_raw_spu_destroy(PPUContext& ctx, u8*) { ctx.r[3] = raw_spu_destroy(u32(ctx.r[3])); }
// sys_raw_spu_set_int_stat(id, class_id, u64 stat): acknowledges interrupt status bits of class 0 / 2.
// Raw SPU interrupts are not modelled (the games poll the mailboxes), so there is nothing to clear.
void sys_raw_spu_set_int_stat(PPUContext& ctx, u8*) {
    u32 id = u32(ctx.r[3]), cls = u32(ctx.r[4]);
    if (id >= kMaxRaw || !g_spus[id].load()) { ctx.r[3] = CELL_ESRCH; return; }
    if (cls != 0 && cls != 2) { ctx.r[3] = CELL_EINVAL; return; }
    static int logged = 0;
    if (logged++ < 4) log(Log::Info, "sys_raw_spu_set_int_stat(%u, class %u, %llX): no interrupt state, ignored", id, cls, (unsigned long long)ctx.r[5]);
    ctx.r[3] = CELL_OK;
}
// sys_raw_spu_read_puint_mb(id, u32* value): SPU_WrOutIntrMbox values
void sys_raw_spu_read_puint_mb(PPUContext& ctx, u8* base) {
    u32 id = u32(ctx.r[3]), out = u32(ctx.r[4]);
    RawSpu* r = id < kMaxRaw ? g_spus[id].load() : nullptr;
    if (!r) { ctx.r[3] = CELL_ESRCH; return; }
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    u32 v = 0;
    {
        std::lock_guard<std::mutex> lk(r->m);
        if (!r->out_intr.empty()) { v = r->out_intr.front(); r->out_intr.pop_front(); }
    }
    st32(base, out, v);
    ctx.r[3] = CELL_OK;
}

} // namespace

void set_raw_spu_limit(u32 n) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_limit = std::min(n, kMaxRaw);
}

u32 raw_spu_create(u32* id) {
    std::lock_guard<std::mutex> lk(g_mutex);
    for (u32 n = 0; n < g_limit; n++) {
        if (g_owned[n]) continue;
        u32 ls = kRawBase + n * kRawStride;
        if (!mem::commit(ls, spu::kLsSize)) {
            log(Log::Error, "sys_raw_spu_create: cannot commit local store at %08X", ls);
            return CELL_ENOMEM;
        }
        g_owned[n] = std::make_unique<RawSpu>(n);
        RawSpu* r = g_owned[n].get();
        r->thread = std::thread([r] { r->thread_main(); });
        spu::register_spu(&r->ctx);
        g_spus[n].store(r, std::memory_order_release);
        *id = n;
        log(Log::Info, "sys_raw_spu_create -> raw SPU %u (LS %08X, problem state %08X)", n, ls, ls + kProbOffset);
        return CELL_OK;
    }
    log(Log::Warn, "sys_raw_spu_create: all %u raw SPUs are in use", g_limit);
    return CELL_EAGAIN;
}

u32 raw_spu_destroy(u32 id) {
    std::unique_ptr<RawSpu> r;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (id >= kMaxRaw || !g_owned[id]) return CELL_ESRCH;
        g_spus[id].store(nullptr, std::memory_order_release);
        r = std::move(g_owned[id]);
    }
    r->set_run(0);
    {
        std::lock_guard<std::mutex> lk(r->m);
        r->quit = true;
        r->cv.notify_all();
    }
    r->thread.join();
    spu::unregister_spu(&r->ctx);
    log(Log::Info, "sys_raw_spu_destroy(%u)", id);
    return CELL_OK;
}

void register_raw_spu_syscalls() {
    register_syscall(160, "sys_raw_spu_create", sys_raw_spu_create);
    register_syscall(161, "sys_raw_spu_destroy", sys_raw_spu_destroy);
    register_syscall(153, "sys_raw_spu_set_int_stat", sys_raw_spu_set_int_stat);
    register_syscall(163, "sys_raw_spu_read_puint_mb", sys_raw_spu_read_puint_mb);
}

} // namespace rfom::lv2

namespace rfom {

u32 mmio_ld32(u32 ea) {
    u32 id, off;
    if (lv2::is_problem_state(ea, id, off)) return lv2::raw_spu_read(id, off);
    return read_be32(mem::base() + ea);  // LS windows and other memory (faults if unmapped)
}

void mmio_st32(u32 ea, u32 v) {
    u32 id, off;
    if (lv2::is_problem_state(ea, id, off)) { lv2::raw_spu_write(id, off, v); return; }
    write_be32(mem::base() + ea, v);
}

} // namespace rfom

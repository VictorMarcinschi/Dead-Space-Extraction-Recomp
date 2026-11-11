// SPU interpreter: reference semantics for every SPU instruction.
//
// Floating point: SPU single precision rounds toward zero and flushes
// denormals, so the interpreter runs with MXCSR = RZ | FTZ | DAZ. Double
// precision follows IEEE (round to nearest, denormals), so double ops switch
// the mode temporarily. SPU single precision has no infinities or NaNs
// (exponent 255 is an ordinary binade, overflow saturates; spu_xfloat.hpp);
// reciprocal estimates of zero saturate to the largest float.
#include <rfom/spu.hpp>
#include <rfom/spu_isa.hpp>
#include <rfom/spu_recomp.hpp>
#include <rfom/spu_xfloat.hpp>
#include <rfom/runtime.hpp>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <immintrin.h>

namespace rfom::spu {

void ev_note(const SPUContext& c, char op, u32 val);  // (spu_channels.cpp: event-channel history for the dump)

namespace {

using u128 = unsigned __int128;
RFOM_FORCEINLINE u128 q(const v128& v) { u128 r; std::memcpy(&r, &v, 16); return r; }  // big-endian quadword value
RFOM_FORCEINLINE v128 vq(u128 x) { v128 r; std::memcpy(&r, &x, 16); return r; }
RFOM_FORCEINLINE f64 dget(const v128& v, int k) { return bit_cast<f64>(v.d[k]); }
RFOM_FORCEINLINE void dset(v128& v, int k, f64 x) { v.d[k] = bit_cast<u64>(x); }
RFOM_FORCEINLINE v128 pref(u32 x) { v128 r{}; r.w[3] = x; return r; }  // value in the preferred slot

constexpr u32 kSpuCsr = 0x1F80 | 0x6000 | 0x8000 | 0x0040;  // exceptions masked, round toward zero, FTZ, DAZ
constexpr u32 kDoubleCsr = 0x1F80;                 // all exceptions masked, round to nearest

struct DoubleMode {
    u32 saved;
    DoubleMode() : saved(_mm_getcsr()) { _mm_setcsr(kDoubleCsr); }
    ~DoubleMode() { _mm_setcsr(saved); }
};

// Hardware fused multiply-add (FMA3, part of the AVX2 baseline): honours MXCSR, unlike the CRT's fmaf.
RFOM_FORCEINLINE f32 fma32(f32 a, f32 b, f32 c) {
    return _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(b), _mm_set_ss(c)));
}
RFOM_FORCEINLINE f64 fma64(f64 a, f64 b, f64 c) {
    return _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(a), _mm_set_sd(b), _mm_set_sd(c)));
}

f32 sat_recip(f32 x) { return x == 0.0f ? std::copysign(FLT_MAX, x) : 1.0f / x; }
f32 sat_rsqrt(f32 x) { x = std::fabs(x); return x == 0.0f ? FLT_MAX : 1.0f / std::sqrt(x); }

s32 cvt_s32(f64 v) {
    if (std::isnan(v)) return 0;
    if (v >= 2147483647.0) return 0x7FFFFFFF;
    if (v <= -2147483648.0) return s32(0x80000000);
    return s32(v);  // truncation
}
u32 cvt_u32(f64 v) {
    if (std::isnan(v) || v <= 0.0) return 0;
    if (v >= 4294967295.0) return 0xFFFFFFFF;
    return u32(v);
}

// shufb byte selection
RFOM_FORCEINLINE u8 shuf_byte(const v128& a, const v128& b, u8 c) {
    if (c & 0x80) return c >= 0xE0 ? 0x80 : c >= 0xC0 ? 0xFF : 0x00;
    u32 i = c & 0x1F;
    return i < 16 ? a.lb(int(i)) : b.lb(int(i - 16));
}

// Insertion controls for cbd/chd/cwd/cdd (+ the x forms).
v128 insertion_control(u32 addr, u32 size) {
    v128 r;
    for (int k = 0; k < 16; k++) r.lb(k) = u8(0x10 + k);
    u32 t = addr & (16 - size) & 0xF;
    for (u32 k = 0; k < size; k++) r.lb(int(t + k)) = u8((size == 1 ? 3 : size == 2 ? 2 : 0) + k);
    return r;
}

[[noreturn]] void bad(SPUContext& c, const char* why) {
    c.fault = why;
    throw Exit::Fault;
}

// RFOM_SPU_TRACE="<hex LS address>:<path>" (debugging; interpreter only, so with
// RFOM_SPU_RECOMPILED=0): every SPU thread keeps its last kTraceN instructions with the target
// register's value afterwards; the first quadword store to that LS address whose x, y, z words
// form a vector longer than 1.5 (a bad matrix row; the corpse bug) writes that SPU's history to
// <path> (text; game code: gamedata only) once. RFOM_SPU_TRACE_NTH=<n>: at the n-th store instead.
struct TraceEntry { u32 pc, insn; v128 rt; };
constexpr u32 kTraceN = 32768;
struct TraceCfg { bool on = false; u32 value = 0; std::string path; };
const TraceCfg& trace_cfg() {
    static const TraceCfg cfg = [] {
        TraceCfg t;
        const char* e = std::getenv("RFOM_SPU_TRACE");
        if (!e || !*e) return t;
        char* end;
        t.value = u32(std::strtoul(e, &end, 16));
        if (*end == ':') t.path = end + 1;
        t.on = !t.path.empty();
        return t;
    }();
    return cfg;
}
std::atomic<bool> g_trace_written{false};
thread_local TraceEntry* t_trace = nullptr;
thread_local u32 t_trace_n = 0;

void trace_dump(const SPUContext& c, u32 store_addr) {
    if (g_trace_written.exchange(true)) return;
    if (FILE* f = std::fopen(trace_cfg().path.c_str(), "w")) {
        std::fprintf(f, "bad row stored to LS %05X at pc %05X; oldest first\n", store_addr, c.pc);
        u32 n = std::min(t_trace_n, kTraceN);
        for (u32 k = t_trace_n - n; k < t_trace_n; k++) {
            const TraceEntry& e = t_trace[k % kTraceN];
            std::fprintf(f, "%05X: %08X  %-32s -> %08X %08X %08X %08X  (%g %g %g %g)\n", e.pc, e.insn, disassemble(e.insn, e.pc).c_str(),
                         e.rt.w[3], e.rt.w[2], e.rt.w[1], e.rt.w[0], e.rt.f[3], e.rt.f[2], e.rt.f[1], e.rt.f[0]);
        }
        std::fclose(f);
    }
    log(Log::Info, "spu trace: bad row stored to LS %05X: last %u instructions -> %s", store_addr,
        std::min(t_trace_n, kTraceN), trace_cfg().path.c_str());
}
void trace_check(const SPUContext& c, u32 addr, const v128& v) {
    if (addr != trace_cfg().value) return;
    // RFOM_SPU_TRACE_NTH=<n>: trigger on the n-th quadword store to the address, whatever it stores
    // (R3's WWS buffer-set row cleared at LS 0x0E00 by an unexpected path).
    static const u32 nth = [] { const char* e = std::getenv("RFOM_SPU_TRACE_NTH"); return e && *e ? u32(std::strtoul(e, nullptr, 10)) : 0u; }();
    if (nth) {
        static thread_local u32 seen = 0;  // per SPU thread
        if (++seen == nth) trace_dump(c, addr);
        return;
    }
    // RFOM_SPU_TRACE_W1=<hex>: trigger on that second word instead of the vector length
    static const u32 w1 = [] { const char* e = std::getenv("RFOM_SPU_TRACE_W1"); return e && *e ? u32(std::strtoul(e, nullptr, 16)) : 0u; }();
    f64 x = v.f[3], y = v.f[2], z = v.f[1];
    if (w1 ? v.w[2] == w1 : x * x + y * y + z * z > 2.25) trace_dump(c, addr);
}

} // namespace

Exit run_interpreter(SPUContext& c, bool one_block) {
    const u32 saved_csr = _mm_getcsr();
    _mm_setcsr(kSpuCsr);
    v128* R = c.gpr;
    Exit result = Exit::Stop;
    if (RFOM_UNLIKELY(!c.survey && survey_enabled())) survey_attach(c);
    if (RFOM_UNLIKELY(c.survey != nullptr)) survey_enter(c, c.pc, ~0u, false);
    const bool tracing = trace_cfg().on && !g_trace_written.load(std::memory_order_relaxed);
    if (RFOM_UNLIKELY(tracing && !t_trace)) t_trace = new TraceEntry[kTraceN];
    try {
        for (;;) {
            if (RFOM_UNLIKELY(c.stop_request.load(std::memory_order_relaxed))) { result = Exit::Requested; break; }
            if (RFOM_UNLIKELY(t_lockstep_play != nullptr) && c.executed >= t_lockstep_stop_at) { result = Exit::Block; break; }
            const u32 pc = c.pc;
            const u32 i = read_be32(c.ls + pc);
            u32 next = (pc + 4) & kLsMask;
            const Op op = decode(i);
            c.executed++;
            v128& T = R[rt(i)];
            const v128& A = R[ra(i)];
            const v128& B = R[rb(i)];
            bool branched;
            switch (op) {
            // --- control ------------------------------------------------------------------------
            case Op::stop:
            case Op::stopd: {
                u32 code = op == Op::stop ? (i & 0x3FFF) : 0x3FFF;
                c.pc = next;
                c.exit_code = code;
                // A lockstep replay must not reach the host: its stop handlers have real side effects (an
                // SPU thread's receive_event pops the outbound mailbox, takes a queue event and pushes the
                // status into the inbound mailbox; Heavenly Sword's FMOD thread then read a stray EINVAL
                // and the game deadlocked, hs_lockstep_b). The replay ends here and the call is skipped.
                if (RFOM_UNLIKELY(t_lockstep_play != nullptr)) { t_lockstep_replay_stop = true; _mm_setcsr(saved_csr); return Exit::Stop; }
                if (!c.host || !c.host->on_stop(c, code)) { _mm_setcsr(saved_csr); return Exit::Stop; }
                if (RFOM_UNLIKELY(c.survey != nullptr)) survey_enter(c, c.pc, pc, false);
                if (one_block) goto block_end;
                continue;  // host may have changed pc
            }
            case Op::lnop: case Op::nop: case Op::hbr: case Op::hbra: case Op::hbrr: break;
            case Op::sync: case Op::dsync: std::atomic_thread_fence(std::memory_order_seq_cst); break;
            case Op::mfspr: T = v128{}; break;  // SPRs are not implemented by the CBEA for problem state
            case Op::mtspr: break;
            case Op::rdch: T = pref(read_channel(c, ra(i))); break;
            case Op::rchcnt: T = pref(channel_count(c, ra(i))); break;
            case Op::wrch: write_channel(c, ra(i), T.w[3]); break;
            case Op::heq: if (A.w[3] == B.w[3]) goto halt; break;
            case Op::heqi: if (A.w[3] == u32(i10(i))) goto halt; break;
            case Op::hgt: if (s32(A.w[3]) > s32(B.w[3])) goto halt; break;
            case Op::hgti: if (s32(A.w[3]) > i10(i)) goto halt; break;
            case Op::hlgt: if (A.w[3] > B.w[3]) goto halt; break;
            case Op::hlgti: if (A.w[3] > u32(i10(i))) goto halt; break;

            // --- branches -----------------------------------------------------------------------
            case Op::br: next = (pc + (u32(i16(i)) << 2)) & 0x3FFFC; break;
            case Op::bra: next = (u32(i16(i)) << 2) & 0x3FFFC; break;
            case Op::brsl: { u32 t = (pc + (u32(i16(i)) << 2)) & 0x3FFFC; T = pref(next); next = t; break; }
            case Op::brasl: { u32 t = (u32(i16(i)) << 2) & 0x3FFFC; T = pref(next); next = t; break; }
            case Op::brz: if (T.w[3] == 0) next = (pc + (u32(i16(i)) << 2)) & 0x3FFFC; break;
            case Op::brnz: if (T.w[3] != 0) next = (pc + (u32(i16(i)) << 2)) & 0x3FFFC; break;
            case Op::brhz: if (T.h[6] == 0) next = (pc + (u32(i16(i)) << 2)) & 0x3FFFC; break;
            case Op::brhnz: if (T.h[6] != 0) next = (pc + (u32(i16(i)) << 2)) & 0x3FFFC; break;
            case Op::bi: next = A.w[3] & 0x3FFFC; break;
            case Op::bisl: { u32 t = A.w[3] & 0x3FFFC; T = pref(next); next = t; break; }
            case Op::bisled: {
                u32 t = A.w[3] & 0x3FFFC;
                T = pref(next);
                if (c.event_stat & c.event_mask) next = t;
                break;
            }
            case Op::iret: next = c.srr0 & 0x3FFFC; break;
            case Op::biz: if (T.w[3] == 0) next = A.w[3] & 0x3FFFC; break;
            case Op::binz: if (T.w[3] != 0) next = A.w[3] & 0x3FFFC; break;
            case Op::bihz: if (T.h[6] == 0) next = A.w[3] & 0x3FFFC; break;
            case Op::bihnz: if (T.h[6] != 0) next = A.w[3] & 0x3FFFC; break;

            // --- loads / stores -----------------------------------------------------------------
            case Op::lqd: T = ls_load(c, A.w[3] + (u32(i10(i)) << 4)); break;
            case Op::lqx: T = ls_load(c, A.w[3] + B.w[3]); break;
            case Op::lqa: T = ls_load(c, u32(i16(i)) << 2); break;
            case Op::lqr: T = ls_load(c, pc + (u32(i16(i)) << 2)); break;
            case Op::stqd:
                if (RFOM_UNLIKELY(tracing)) trace_check(c, (A.w[3] + (u32(i10(i)) << 4)) & 0x3FFF0, T);
                ls_store(c, A.w[3] + (u32(i10(i)) << 4), T);
                break;
            case Op::stqx:
                if (RFOM_UNLIKELY(tracing)) trace_check(c, (A.w[3] + B.w[3]) & 0x3FFF0, T);
                ls_store(c, A.w[3] + B.w[3], T);
                break;
            case Op::stqa: ls_store(c, u32(i16(i)) << 2, T); break;
            case Op::stqr: ls_store(c, pc + (u32(i16(i)) << 2), T); break;
            case Op::cbd: T = insertion_control(A.w[3] + u32(i7(i)), 1); break;
            case Op::chd: T = insertion_control(A.w[3] + u32(i7(i)), 2); break;
            case Op::cwd: T = insertion_control(A.w[3] + u32(i7(i)), 4); break;
            case Op::cdd: T = insertion_control(A.w[3] + u32(i7(i)), 8); break;
            case Op::cbx: T = insertion_control(A.w[3] + B.w[3], 1); break;
            case Op::chx: T = insertion_control(A.w[3] + B.w[3], 2); break;
            case Op::cwx: T = insertion_control(A.w[3] + B.w[3], 4); break;
            case Op::cdx: T = insertion_control(A.w[3] + B.w[3], 8); break;

            // --- constants ------------------------------------------------------------------------
            case Op::il: { u32 v = u32(i16(i)); for (auto& w : T.w) w = v; break; }
            case Op::ilh: { u16 v = u16(u16f(i)); for (auto& h : T.h) h = v; break; }
            case Op::ilhu: { u32 v = u16f(i) << 16; for (auto& w : T.w) w = v; break; }
            case Op::iohl: { u32 v = u16f(i); for (auto& w : T.w) w |= v; break; }
            case Op::ila: { u32 v = i18(i); for (auto& w : T.w) w = v; break; }
            case Op::fsmbi: { u32 v = u16f(i); for (int j = 0; j < 16; j++) T.b[j] = (v >> j) & 1 ? 0xFF : 0; break; }

            // --- integer arithmetic -------------------------------------------------------------
            case Op::a: for (int k = 0; k < 4; k++) T.w[k] = A.w[k] + B.w[k]; break;
            case Op::ah: for (int k = 0; k < 8; k++) T.h[k] = u16(A.h[k] + B.h[k]); break;
            case Op::ai: { u32 v = u32(i10(i)); for (int k = 0; k < 4; k++) T.w[k] = A.w[k] + v; break; }
            case Op::ahi: { u16 v = u16(i10(i)); for (int k = 0; k < 8; k++) T.h[k] = u16(A.h[k] + v); break; }
            case Op::sf: for (int k = 0; k < 4; k++) T.w[k] = B.w[k] - A.w[k]; break;
            case Op::sfh: for (int k = 0; k < 8; k++) T.h[k] = u16(B.h[k] - A.h[k]); break;
            case Op::sfi: { u32 v = u32(i10(i)); for (int k = 0; k < 4; k++) T.w[k] = v - A.w[k]; break; }
            case Op::sfhi: { u16 v = u16(i10(i)); for (int k = 0; k < 8; k++) T.h[k] = u16(v - A.h[k]); break; }
            case Op::addx: for (int k = 0; k < 4; k++) T.w[k] = A.w[k] + B.w[k] + (T.w[k] & 1); break;
            case Op::sfx: for (int k = 0; k < 4; k++) T.w[k] = B.w[k] + ~A.w[k] + (T.w[k] & 1); break;
            case Op::cg: for (int k = 0; k < 4; k++) T.w[k] = u32((u64(A.w[k]) + B.w[k]) >> 32); break;
            case Op::cgx: for (int k = 0; k < 4; k++) T.w[k] = u32((u64(A.w[k]) + B.w[k] + (T.w[k] & 1)) >> 32); break;
            case Op::bg: for (int k = 0; k < 4; k++) T.w[k] = B.w[k] >= A.w[k] ? 1 : 0; break;
            case Op::bgx:
                for (int k = 0; k < 4; k++) T.w[k] = (T.w[k] & 1) ? (B.w[k] >= A.w[k] ? 1 : 0) : (B.w[k] > A.w[k] ? 1 : 0);
                break;
            case Op::mpy: for (int k = 0; k < 4; k++) T.w[k] = u32(s32(s16(A.w[k])) * s32(s16(B.w[k]))); break;
            case Op::mpyu: for (int k = 0; k < 4; k++) T.w[k] = u32(u16(A.w[k])) * u32(u16(B.w[k])); break;
            case Op::mpyh: for (int k = 0; k < 4; k++) T.w[k] = ((A.w[k] >> 16) * u32(u16(B.w[k]))) << 16; break;
            case Op::mpys: for (int k = 0; k < 4; k++) T.w[k] = u32((s32(s16(A.w[k])) * s32(s16(B.w[k]))) >> 16); break;
            case Op::mpyhh: for (int k = 0; k < 4; k++) T.w[k] = u32(s32(s16(A.w[k] >> 16)) * s32(s16(B.w[k] >> 16))); break;
            case Op::mpyhhu: for (int k = 0; k < 4; k++) T.w[k] = (A.w[k] >> 16) * (B.w[k] >> 16); break;
            case Op::mpyhha: for (int k = 0; k < 4; k++) T.w[k] += u32(s32(s16(A.w[k] >> 16)) * s32(s16(B.w[k] >> 16))); break;
            case Op::mpyhhau: for (int k = 0; k < 4; k++) T.w[k] += (A.w[k] >> 16) * (B.w[k] >> 16); break;
            case Op::mpyi: { s32 v = i10(i); for (int k = 0; k < 4; k++) T.w[k] = u32(s32(s16(A.w[k])) * v); break; }
            case Op::mpyui: { u32 v = u16(i10(i)); for (int k = 0; k < 4; k++) T.w[k] = u32(u16(A.w[k])) * v; break; }
            case Op::mpya: {
                v128& D = R[rrr_rt(i)];
                const v128 &a = R[ra(i)], &b = R[rb(i)], &cc = R[rrr_rc(i)];
                v128 r;
                for (int k = 0; k < 4; k++) r.w[k] = u32(s32(s16(a.w[k])) * s32(s16(b.w[k]))) + cc.w[k];
                D = r;
                break;
            }
            case Op::clz: for (int k = 0; k < 4; k++) T.w[k] = u32(std::countl_zero(A.w[k])); break;
            case Op::cntb: for (int k = 0; k < 16; k++) T.b[k] = u8(std::popcount(A.b[k])); break;
            case Op::avgb: for (int k = 0; k < 16; k++) T.b[k] = u8((u32(A.b[k]) + B.b[k] + 1) >> 1); break;
            case Op::absdb: for (int k = 0; k < 16; k++) T.b[k] = u8(A.b[k] > B.b[k] ? A.b[k] - B.b[k] : B.b[k] - A.b[k]); break;
            case Op::sumb: {
                v128 r;
                for (int k = 0; k < 4; k++) {
                    u32 sa = 0, sb = 0;
                    for (int j = 0; j < 4; j++) { sa += A.b[4 * k + j]; sb += B.b[4 * k + j]; }
                    r.w[k] = (sb << 16) | sa;
                }
                T = r;
                break;
            }
            case Op::xsbh: for (int k = 0; k < 8; k++) T.h[k] = u16(s16(s8(A.h[k] & 0xFF))); break;
            case Op::xshw: for (int k = 0; k < 4; k++) T.w[k] = u32(s32(s16(A.w[k] & 0xFFFF))); break;
            case Op::xswd: for (int k = 0; k < 2; k++) T.d[k] = u64(s64(s32(u32(A.d[k])))); break;
            case Op::fsmb: { u32 v = A.w[3] & 0xFFFF; for (int j = 0; j < 16; j++) T.b[j] = (v >> j) & 1 ? 0xFF : 0; break; }
            case Op::fsmh: { u32 v = A.w[3] & 0xFF; for (int j = 0; j < 8; j++) T.h[j] = (v >> j) & 1 ? 0xFFFF : 0; break; }
            case Op::fsm: { u32 v = A.w[3] & 0xF; for (int j = 0; j < 4; j++) T.w[j] = (v >> j) & 1 ? 0xFFFFFFFF : 0; break; }
            case Op::gbb: { u32 v = 0; for (int j = 0; j < 16; j++) v |= u32(A.b[j] & 1) << j; T = pref(v); break; }
            case Op::gbh: { u32 v = 0; for (int j = 0; j < 8; j++) v |= u32(A.h[j] & 1) << j; T = pref(v); break; }
            case Op::gb: { u32 v = 0; for (int j = 0; j < 4; j++) v |= (A.w[j] & 1) << j; T = pref(v); break; }

            // --- logical ------------------------------------------------------------------------
            case Op::and_: for (int k = 0; k < 4; k++) T.w[k] = A.w[k] & B.w[k]; break;
            case Op::andc: for (int k = 0; k < 4; k++) T.w[k] = A.w[k] & ~B.w[k]; break;
            case Op::or_: for (int k = 0; k < 4; k++) T.w[k] = A.w[k] | B.w[k]; break;
            case Op::orc: for (int k = 0; k < 4; k++) T.w[k] = A.w[k] | ~B.w[k]; break;
            case Op::xor_: for (int k = 0; k < 4; k++) T.w[k] = A.w[k] ^ B.w[k]; break;
            case Op::nand: for (int k = 0; k < 4; k++) T.w[k] = ~(A.w[k] & B.w[k]); break;
            case Op::nor: for (int k = 0; k < 4; k++) T.w[k] = ~(A.w[k] | B.w[k]); break;
            case Op::eqv: for (int k = 0; k < 4; k++) T.w[k] = ~(A.w[k] ^ B.w[k]); break;
            case Op::andbi: { u8 v = u8(i10(i)); for (int k = 0; k < 16; k++) T.b[k] = A.b[k] & v; break; }
            case Op::andhi: { u16 v = u16(i10(i)); for (int k = 0; k < 8; k++) T.h[k] = A.h[k] & v; break; }
            case Op::andi: { u32 v = u32(i10(i)); for (int k = 0; k < 4; k++) T.w[k] = A.w[k] & v; break; }
            case Op::orbi: { u8 v = u8(i10(i)); for (int k = 0; k < 16; k++) T.b[k] = A.b[k] | v; break; }
            case Op::orhi: { u16 v = u16(i10(i)); for (int k = 0; k < 8; k++) T.h[k] = A.h[k] | v; break; }
            case Op::ori: { u32 v = u32(i10(i)); for (int k = 0; k < 4; k++) T.w[k] = A.w[k] | v; break; }
            case Op::xorbi: { u8 v = u8(i10(i)); for (int k = 0; k < 16; k++) T.b[k] = A.b[k] ^ v; break; }
            case Op::xorhi: { u16 v = u16(i10(i)); for (int k = 0; k < 8; k++) T.h[k] = A.h[k] ^ v; break; }
            case Op::xori: { u32 v = u32(i10(i)); for (int k = 0; k < 4; k++) T.w[k] = A.w[k] ^ v; break; }
            case Op::orx: T = pref(A.w[0] | A.w[1] | A.w[2] | A.w[3]); break;
            case Op::selb: {
                v128& D = R[rrr_rt(i)];
                const v128 &a = R[ra(i)], &b = R[rb(i)], &cc = R[rrr_rc(i)];
                v128 r;
                for (int k = 0; k < 4; k++) r.w[k] = (a.w[k] & ~cc.w[k]) | (b.w[k] & cc.w[k]);
                D = r;
                break;
            }
            case Op::shufb:  // the recompiler's pshufb form (19% of the interpreter's time as a byte loop, profile 2026-10-26)
                R[rrr_rt(i)] = rc::shufb(R[ra(i)], R[rb(i)], R[rrr_rc(i)]);
                break;

            // --- shifts and rotates (element) -------------------------------------------------
            case Op::shlh: for (int k = 0; k < 8; k++) { u32 s = B.h[k] & 0x1F; T.h[k] = s > 15 ? 0 : u16(A.h[k] << s); } break;
            case Op::shlhi: { u32 s = u7(i) & 0x1F; for (int k = 0; k < 8; k++) T.h[k] = s > 15 ? 0 : u16(A.h[k] << s); break; }
            case Op::shl: for (int k = 0; k < 4; k++) { u32 s = B.w[k] & 0x3F; T.w[k] = s > 31 ? 0 : A.w[k] << s; } break;
            case Op::shli: { u32 s = u7(i) & 0x3F; for (int k = 0; k < 4; k++) T.w[k] = s > 31 ? 0 : A.w[k] << s; break; }
            case Op::roth: for (int k = 0; k < 8; k++) { u32 s = B.h[k] & 0xF; T.h[k] = u16((A.h[k] << s) | (A.h[k] >> ((16 - s) & 15))); } break;
            case Op::rothi: { u32 s = u7(i) & 0xF; for (int k = 0; k < 8; k++) T.h[k] = u16((A.h[k] << s) | (A.h[k] >> ((16 - s) & 15))); break; }
            case Op::rot: for (int k = 0; k < 4; k++) T.w[k] = std::rotl(A.w[k], int(B.w[k] & 0x1F)); break;
            case Op::roti: { int s = int(u7(i) & 0x1F); for (int k = 0; k < 4; k++) T.w[k] = std::rotl(A.w[k], s); break; }
            case Op::rothm: for (int k = 0; k < 8; k++) { u32 s = (0u - B.h[k]) & 0x1F; T.h[k] = s > 15 ? 0 : u16(A.h[k] >> s); } break;
            case Op::rothmi: { u32 s = (0u - u7(i)) & 0x1F; for (int k = 0; k < 8; k++) T.h[k] = s > 15 ? 0 : u16(A.h[k] >> s); break; }
            case Op::rotm: for (int k = 0; k < 4; k++) { u32 s = (0u - B.w[k]) & 0x3F; T.w[k] = s > 31 ? 0 : A.w[k] >> s; } break;
            case Op::rotmi: { u32 s = (0u - u7(i)) & 0x3F; for (int k = 0; k < 4; k++) T.w[k] = s > 31 ? 0 : A.w[k] >> s; break; }
            case Op::rotmah: for (int k = 0; k < 8; k++) { u32 s = (0u - B.h[k]) & 0x1F; T.h[k] = u16(s16(A.h[k]) >> (s > 15 ? 15 : s)); } break;
            case Op::rotmahi: { u32 s = (0u - u7(i)) & 0x1F; for (int k = 0; k < 8; k++) T.h[k] = u16(s16(A.h[k]) >> (s > 15 ? 15 : s)); break; }
            case Op::rotma: for (int k = 0; k < 4; k++) { u32 s = (0u - B.w[k]) & 0x3F; T.w[k] = u32(s32(A.w[k]) >> (s > 31 ? 31 : s)); } break;
            case Op::rotmai: { u32 s = (0u - u7(i)) & 0x3F; for (int k = 0; k < 4; k++) T.w[k] = u32(s32(A.w[k]) >> (s > 31 ? 31 : s)); break; }

            // --- shifts and rotates (quadword) ------------------------------------------------
            case Op::shlqbi: T = vq(q(A) << (B.w[3] & 7)); break;
            case Op::shlqbii: T = vq(q(A) << (u7(i) & 7)); break;
            case Op::shlqby: { u32 s = B.w[3] & 0x1F; T = s > 15 ? v128{} : vq(q(A) << (8 * s)); break; }
            case Op::shlqbyi: { u32 s = u7(i) & 0x1F; T = s > 15 ? v128{} : vq(q(A) << (8 * s)); break; }
            case Op::shlqbybi: { u32 s = (B.w[3] >> 3) & 0x1F; T = s > 15 ? v128{} : vq(q(A) << (8 * s)); break; }
            case Op::rotqbi: { u32 s = B.w[3] & 7; u128 x = q(A); T = vq(s ? (x << s) | (x >> (128 - s)) : x); break; }
            case Op::rotqbii: { u32 s = u7(i) & 7; u128 x = q(A); T = vq(s ? (x << s) | (x >> (128 - s)) : x); break; }
            case Op::rotqby: { u32 s = 8 * (B.w[3] & 0xF); u128 x = q(A); T = vq(s ? (x << s) | (x >> (128 - s)) : x); break; }
            case Op::rotqbyi: { u32 s = 8 * (u7(i) & 0xF); u128 x = q(A); T = vq(s ? (x << s) | (x >> (128 - s)) : x); break; }
            case Op::rotqbybi: { u32 s = 8 * ((B.w[3] >> 3) & 0xF); u128 x = q(A); T = vq(s ? (x << s) | (x >> (128 - s)) : x); break; }
            case Op::rotqmbi: T = vq(q(A) >> ((0u - B.w[3]) & 7)); break;
            case Op::rotqmbii: T = vq(q(A) >> ((0u - u7(i)) & 7)); break;
            case Op::rotqmby: { u32 s = (0u - B.w[3]) & 0x1F; T = s > 15 ? v128{} : vq(q(A) >> (8 * s)); break; }
            case Op::rotqmbyi: { u32 s = (0u - u7(i)) & 0x1F; T = s > 15 ? v128{} : vq(q(A) >> (8 * s)); break; }
            case Op::rotqmbybi: { u32 s = (0u - (B.w[3] >> 3)) & 0x1F; T = s > 15 ? v128{} : vq(q(A) >> (8 * s)); break; }

            // --- compares -------------------------------------------------------------------------
            case Op::ceq: for (int k = 0; k < 4; k++) T.w[k] = A.w[k] == B.w[k] ? ~0u : 0; break;
            case Op::ceqh: for (int k = 0; k < 8; k++) T.h[k] = A.h[k] == B.h[k] ? 0xFFFF : 0; break;
            case Op::ceqb: for (int k = 0; k < 16; k++) T.b[k] = A.b[k] == B.b[k] ? 0xFF : 0; break;
            case Op::ceqi: { u32 v = u32(i10(i)); for (int k = 0; k < 4; k++) T.w[k] = A.w[k] == v ? ~0u : 0; break; }
            case Op::ceqhi: { u16 v = u16(i10(i)); for (int k = 0; k < 8; k++) T.h[k] = A.h[k] == v ? 0xFFFF : 0; break; }
            case Op::ceqbi: { u8 v = u8(i10(i)); for (int k = 0; k < 16; k++) T.b[k] = A.b[k] == v ? 0xFF : 0; break; }
            case Op::cgt: for (int k = 0; k < 4; k++) T.w[k] = s32(A.w[k]) > s32(B.w[k]) ? ~0u : 0; break;
            case Op::cgth: for (int k = 0; k < 8; k++) T.h[k] = s16(A.h[k]) > s16(B.h[k]) ? 0xFFFF : 0; break;
            case Op::cgtb: for (int k = 0; k < 16; k++) T.b[k] = s8(A.b[k]) > s8(B.b[k]) ? 0xFF : 0; break;
            case Op::cgti: { s32 v = i10(i); for (int k = 0; k < 4; k++) T.w[k] = s32(A.w[k]) > v ? ~0u : 0; break; }
            case Op::cgthi: { s16 v = s16(i10(i)); for (int k = 0; k < 8; k++) T.h[k] = s16(A.h[k]) > v ? 0xFFFF : 0; break; }
            case Op::cgtbi: { s8 v = s8(i10(i)); for (int k = 0; k < 16; k++) T.b[k] = s8(A.b[k]) > v ? 0xFF : 0; break; }
            case Op::clgt: for (int k = 0; k < 4; k++) T.w[k] = A.w[k] > B.w[k] ? ~0u : 0; break;
            case Op::clgth: for (int k = 0; k < 8; k++) T.h[k] = A.h[k] > B.h[k] ? 0xFFFF : 0; break;
            case Op::clgtb: for (int k = 0; k < 16; k++) T.b[k] = A.b[k] > B.b[k] ? 0xFF : 0; break;
            case Op::clgti: { u32 v = u32(i10(i)); for (int k = 0; k < 4; k++) T.w[k] = A.w[k] > v ? ~0u : 0; break; }
            case Op::clgthi: { u16 v = u16(i10(i)); for (int k = 0; k < 8; k++) T.h[k] = A.h[k] > v ? 0xFFFF : 0; break; }
            case Op::clgtbi: { u8 v = u8(i10(i)); for (int k = 0; k < 16; k++) T.b[k] = A.b[k] > v ? 0xFF : 0; break; }

            // --- single precision -------------------------------------------------------------
            // Host results with exponent 255 (Inf/NaN) are redone with the SPU's extended range (spu_xfloat.hpp).
            case Op::fa: { v128 r; for (int k = 0; k < 4; k++) { r.f[k] = A.f[k] + B.f[k]; if (xf::special(r.w[k])) r.w[k] = xf::add(A.w[k], B.w[k]); } T = r; break; }
            case Op::fs: { v128 r; for (int k = 0; k < 4; k++) { r.f[k] = A.f[k] - B.f[k]; if (xf::special(r.w[k])) r.w[k] = xf::sub(A.w[k], B.w[k]); } T = r; break; }
            case Op::fm: { v128 r; for (int k = 0; k < 4; k++) { r.f[k] = A.f[k] * B.f[k]; if (xf::special(r.w[k])) r.w[k] = xf::mul(A.w[k], B.w[k]); } T = r; break; }
            case Op::fma: case Op::fnms: case Op::fms: {
                v128& D = R[rrr_rt(i)];
                const v128 &a = R[ra(i)], &b = R[rb(i)], &cc = R[rrr_rc(i)];
                v128 r;
                for (int k = 0; k < 4; k++) {
                    if (op == Op::fma) r.f[k] = fma32(a.f[k], b.f[k], cc.f[k]);
                    else if (op == Op::fms) r.f[k] = fma32(a.f[k], b.f[k], -cc.f[k]);
                    else r.f[k] = -fma32(a.f[k], b.f[k], -cc.f[k]);  // c - a*b
                    if (xf::special(r.w[k]))
                        r.w[k] = op == Op::fma ? xf::madd(a.w[k], b.w[k], cc.w[k]) : op == Op::fms ? xf::msub(a.w[k], b.w[k], cc.w[k])
                                                                                       : xf::nmsub(a.w[k], b.w[k], cc.w[k]);
                }
                D = r;
                break;
            }
            case Op::frest: { v128 r; for (int k = 0; k < 4; k++) r.w[k] = xf::special(A.w[k]) ? xf::recip(A.w[k]) : bit_cast<u32>(sat_recip(A.f[k])); T = r; break; }
            case Op::frsqest: { v128 r; for (int k = 0; k < 4; k++) r.w[k] = xf::special(A.w[k]) ? xf::rsqrt(A.w[k]) : bit_cast<u32>(sat_rsqrt(A.f[k])); T = r; break; }
            case Op::fi: T = B; break;  // estimates above are already exact
            case Op::fceq: for (int k = 0; k < 4; k++) T.w[k] = xf::key(A.w[k]) == xf::key(B.w[k]) ? ~0u : 0; break;
            case Op::fcgt: for (int k = 0; k < 4; k++) T.w[k] = xf::key(A.w[k]) > xf::key(B.w[k]) ? ~0u : 0; break;
            case Op::fcmeq: for (int k = 0; k < 4; k++) T.w[k] = xf::mkey(A.w[k]) == xf::mkey(B.w[k]) ? ~0u : 0; break;
            case Op::fcmgt: for (int k = 0; k < 4; k++) T.w[k] = xf::mkey(A.w[k]) > xf::mkey(B.w[k]) ? ~0u : 0; break;
            case Op::cflts: { f64 s = std::ldexp(1.0, 173 - int(i8(i))); for (int k = 0; k < 4; k++) T.w[k] = u32(cvt_s32(xf::get(A.w[k]) * s)); break; }
            case Op::cfltu: { f64 s = std::ldexp(1.0, 173 - int(i8(i))); for (int k = 0; k < 4; k++) T.w[k] = cvt_u32(xf::get(A.w[k]) * s); break; }
            case Op::csflt: { f64 s = std::ldexp(1.0, -(155 - int(i8(i)))); for (int k = 0; k < 4; k++) T.f[k] = f32(f64(s32(A.w[k])) * s); break; }
            case Op::cuflt: { f64 s = std::ldexp(1.0, -(155 - int(i8(i)))); for (int k = 0; k < 4; k++) T.f[k] = f32(f64(A.w[k]) * s); break; }
            case Op::fscrrd: T = v128{}; break;
            case Op::fscrwr: break;

            // --- double precision --------------------------------------------------------------
            case Op::fesd: { DoubleMode m; v128 r; dset(r, 1, f64(A.f[3])); dset(r, 0, f64(A.f[1])); T = r; break; }
            case Op::frds: { DoubleMode m; v128 r{}; r.f[3] = f32(dget(A, 1)); r.f[1] = f32(dget(A, 0)); T = r; break; }
            case Op::dfa: { DoubleMode m; for (int k = 0; k < 2; k++) dset(T, k, dget(A, k) + dget(B, k)); break; }
            case Op::dfs: { DoubleMode m; for (int k = 0; k < 2; k++) dset(T, k, dget(A, k) - dget(B, k)); break; }
            case Op::dfm: { DoubleMode m; for (int k = 0; k < 2; k++) dset(T, k, dget(A, k) * dget(B, k)); break; }
            case Op::dfma: { DoubleMode m; for (int k = 0; k < 2; k++) dset(T, k, fma64(dget(A, k), dget(B, k), dget(T, k))); break; }
            case Op::dfms: { DoubleMode m; for (int k = 0; k < 2; k++) dset(T, k, fma64(dget(A, k), dget(B, k), -dget(T, k))); break; }
            case Op::dfnms: { DoubleMode m; for (int k = 0; k < 2; k++) dset(T, k, -fma64(dget(A, k), dget(B, k), -dget(T, k))); break; }
            case Op::dfnma: { DoubleMode m; for (int k = 0; k < 2; k++) dset(T, k, -fma64(dget(A, k), dget(B, k), dget(T, k))); break; }
            case Op::dfceq: { DoubleMode m; for (int k = 0; k < 2; k++) T.d[k] = dget(A, k) == dget(B, k) ? ~0ull : 0; break; }
            case Op::dfcgt: { DoubleMode m; for (int k = 0; k < 2; k++) T.d[k] = dget(A, k) > dget(B, k) ? ~0ull : 0; break; }
            case Op::dfcmeq: { DoubleMode m; for (int k = 0; k < 2; k++) T.d[k] = std::fabs(dget(A, k)) == std::fabs(dget(B, k)) ? ~0ull : 0; break; }
            case Op::dfcmgt: { DoubleMode m; for (int k = 0; k < 2; k++) T.d[k] = std::fabs(dget(A, k)) > std::fabs(dget(B, k)) ? ~0ull : 0; break; }
            case Op::dftsv: {
                u32 m = u7(i);
                for (int k = 0; k < 2; k++) {
                    f64 x = dget(A, k);
                    bool neg = std::signbit(x), hit = false;
                    if (std::isnan(x)) hit = m & 0x40;
                    else if (std::isinf(x)) hit = m & (neg ? 0x10 : 0x20);
                    else if (x == 0.0) hit = m & (neg ? 0x04 : 0x08);
                    else if (std::fpclassify(x) == FP_SUBNORMAL) hit = m & (neg ? 0x01 : 0x02);
                    T.d[k] = hit ? ~0ull : 0;
                }
                break;
            }

            case Op::invalid:
            default: {
                char msg[96];
                std::snprintf(msg, sizeof msg, "undecodable instruction %08X", i);
                bad(c, msg);
            }
            }
            if (RFOM_UNLIKELY(tracing)) t_trace[t_trace_n++ % kTraceN] = {pc, i, T};
            branched = next != ((pc + 4) & kLsMask);
            if (RFOM_UNLIKELY(c.survey != nullptr) && branched) survey_enter(c, next, pc, false);
            c.pc = next;
            // Indirect branches carry interrupt enable (E) / disable (D) flags.
            if (RFOM_UNLIKELY((i & 0x000C0000) && (op == Op::bi || op == Op::bisl || op == Op::biz || op == Op::binz ||
                                                  op == Op::bihz || op == Op::bihnz || op == Op::iret || op == Op::bisled))) {
                if (i & 0x00040000) c.int_enabled = true;
                if (i & 0x00080000) c.int_enabled = false;
            } else if (RFOM_LIKELY(op != Op::rdch && op != Op::wrch && op != Op::rchcnt) &&
                       RFOM_LIKELY(!c.dma_hold_until || !branched)) {
                if (RFOM_UNLIKELY(one_block && branched)) goto block_end;
                continue;
            }
            // Interrupt delivery: events only change in channel operations, so this is the
            // only place a newly pending, enabled event can appear; while a DMA-completion
            // event is held back (dma_hold_until), taken branches check it again.
            u32 pending_ev = c.int_enabled ? c.event_stat & c.event_mask : 0;
            if (RFOM_UNLIKELY(c.dma_hold_until != 0)) {
                if (c.executed >= c.dma_hold_until) c.dma_hold_until = 0;
                else pending_ev &= ~u32(EV_TG | EV_SN);
            }
            if (pending_ev) {
                ev_note(c, 'I', pending_ev);
                c.srr0 = c.pc;
                c.pc = 0;
                c.int_enabled = false;
                c.interrupts_taken++;
                if (RFOM_UNLIKELY(c.survey != nullptr)) survey_enter(c, 0, ~0u, false);
                if (one_block) goto block_end;
            }
            if (RFOM_UNLIKELY(one_block && branched)) goto block_end;
            continue;
        halt:
            c.pc = pc;
            c.exit_code = i;
            c.fault = "halt instruction";
            result = Exit::Halt;
            break;
        block_end:
            result = Exit::Block;
            break;
        }
    } catch (Exit e) {
        result = e;
    }
    _mm_setcsr(saved_csr);
    if (result == Exit::Halt || result == Exit::Fault)
        log(Log::Error, "SPU %s (%08X): %s at LS %05X [%08X] %s", c.name.c_str(), c.id, result == Exit::Halt ? "halted" : "faulted",
            c.pc, read_be32(c.ls + (c.pc & 0x3FFFC)), c.fault.c_str());
    return result;
}

} // namespace rfom::spu

// SPU channels and the MFC: DMA (single and list, with stall-and-notify),
// 128-byte atomic reservations, tag status, events, mailboxes, decrementer.
//
// DMA transfers complete when they are issued, so a tag group is always
// complete unless a list on that tag is stalled. Anything the CBEA defines but
// we do not implement faults the SPU with a message instead of being ignored.
#include <rfom/spu.hpp>
#include <rfom/spu_isa.hpp>
#include <rfom/runtime.hpp>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <set>
#include <string>
#include <thread>
#include <vector>
#ifdef _MSC_VER
#include <immintrin.h>
#include <intrin.h>  // __rdtsc
#else
#include <x86intrin.h>
#endif

#ifdef _WIN32
extern "C" __declspec(dllimport) void* __stdcall GetCurrentThread();
extern "C" __declspec(dllimport) int __stdcall QueryThreadCycleTime(void* thread, unsigned long long* cycles);
#endif
namespace {
// CPU cycles the calling thread has run (RFOM_HS_JOBTRACE kind 6: a job's CPU time against its wall time)
unsigned long long thread_cycles() {
    unsigned long long v = 0;
#ifdef _WIN32
    QueryThreadCycleTime(GetCurrentThread(), &v);
#endif
    return v;
}
} // namespace

namespace rfom::spu {

void ev_note(const SPUContext& c, char op, u32 val);  // (event-channel history for the dump, below)

namespace {

[[noreturn]] void fault(SPUContext& c, const char* fmt, u32 a = 0, u32 b = 0) {
    char msg[160];
    std::snprintf(msg, sizeof msg, fmt, a, b);
    c.fault = msg;
    throw Exit::Fault;
}

// --- Line locks --------------------------------------------------------------------------
// 65,536 slots: lines 8 MB apart share a lock and a version (with 1,024, a 16 KB DMA put bumped
// an eighth of all versions and made unrelated reservations fail).
constexpr u32 kLineSlots = 65536;
constexpr u32 line_slot(u32 addr) { return (addr >> 7) & (kLineSlots - 1); }
std::array<std::atomic_flag, kLineSlots> g_line_locks;
// Per lock slot: bumped by every write we can see to a line in it (SPU putllc / putlluc / put
// DMA, PPU stwcx. / stdcx.). A reservation is lost when its line was written even if the bytes
// came back the same (the hardware loses it on any store); comparing bytes alone let an SPU's
// putllc succeed after the line went away and back (two collision SPUs claimed one job).
std::array<std::atomic<u32>, kLineSlots> g_line_version{};
// Per lock slot: bumped by every release of the slot's lock (LineLock, PPU reservation_unlock), by its holder. Lock-free
// DMA gets (transfer) accept a copy only when the lock was free and this did not change around it.
std::array<std::atomic<u32>, kLineSlots> g_line_seq{};
RFOM_FORCEINLINE void line_seq_bump(u32 slot) { g_line_seq[slot].store(g_line_seq[slot].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }
u32 line_version(u32 addr) { return g_line_version[line_slot(addr)].load(std::memory_order_acquire); }
// The reserved line was written since getllar (version) or differs from the snapshot (plain stores).
bool reservation_lost(const SPUContext& c) {
    return line_version(c.res_addr) != c.res_version || std::memcmp(mem::base() + c.res_addr, c.res_data, 128) != 0;
}

// putllc's store: `line` becomes `desired` only if it still equals `expected`, atomically against
// plain PPU stores (which take no line lock): eight 16-byte compare-and-swaps, each failing if a
// store landed in its chunk since getllar; chunks already swapped are swapped back on failure.
// (Comparing and then copying lost a PPU store landing in between — a lost collision job.)
bool line_cas(u8* line, const u8* expected, const u8* desired) {
#if defined(_MSC_VER)
    int done = 0;
    for (; done < 8; done++) {
        alignas(16) long long cmp[2], val[2];
        std::memcpy(cmp, expected + 16 * done, 16);
        std::memcpy(val, desired + 16 * done, 16);
        if (!_InterlockedCompareExchange128(reinterpret_cast<volatile long long*>(line + 16 * done), val[1], val[0], cmp)) break;
    }
    if (done == 8) return true;
    while (done-- > 0) {
        alignas(16) long long cmp[2], val[2];
        std::memcpy(cmp, desired + 16 * done, 16);
        std::memcpy(val, expected + 16 * done, 16);
        _InterlockedCompareExchange128(reinterpret_cast<volatile long long*>(line + 16 * done), val[1], val[0], cmp);
    }
    return false;
#else
    if (std::memcmp(line, expected, 128) != 0) return false;
    std::memcpy(line, desired, 128);
    return true;
#endif
}

// SPUs blocked on events while holding a reservation (see SPU_RdEventStat)
std::mutex g_res_waiters_mutex;
std::vector<SPUContext*> g_res_waiters;
std::atomic<u32> g_res_waiter_count{0};

void register_reservation_waiter(SPUContext& c) {
    std::lock_guard<std::mutex> lk(g_res_waiters_mutex);
    g_res_waiters.push_back(&c);
    g_res_waiter_count.fetch_add(1);
}
void unregister_reservation_waiter(SPUContext& c) {
    std::lock_guard<std::mutex> lk(g_res_waiters_mutex);
    auto it = std::find(g_res_waiters.begin(), g_res_waiters.end(), &c);
    if (it != g_res_waiters.end()) { g_res_waiters.erase(it); g_res_waiter_count.fetch_sub(1); }
}

// How long an SPU waiting for an event polls (yielding) before it sleeps on its condition variable: 200 us
// unless RFOM_SPU_POLL_SPIN_US says otherwise (the job-kick latency of plain PPU stores, 2026-11-03).
u32 poll_spin_us() {
    static const u32 v = [] { const char* e = std::getenv("RFOM_SPU_POLL_SPIN_US"); return e && *e ? u32(std::strtoul(e, nullptr, 10)) : 200u; }();
    return v;
}

void watch_dma(SPUContext& c, u32 cmd, u32 ea, u32 size);
void lw_note(const char* who, u32 pc, u32 cmd, u32 ea, u32 size, u32 ok);

u8* guest(SPUContext& c, u32 eah, u32 ea, u32 size) {
    if (eah) fault(c, "DMA to a 64-bit effective address (EAH=%08X)", eah);
    if (size && !mem::is_committed(ea)) fault(c, "DMA to unmapped guest memory %08X (size 0x%X)", ea, size);
    return mem::base() + ea;
}

// Blocks until `ready` holds, waking on mailbox activity or every millisecond; honours stop requests.
template <class Pred> void block(SPUContext& c, std::unique_lock<std::mutex>& lk, Pred ready) {
    while (!ready()) {
        if (c.stop_request.load(std::memory_order_relaxed)) throw Exit::Requested;
        c.mbox_cv.wait_for(lk, std::chrono::milliseconds(1));
    }
}

// SPU thread LS window: EA 0xF0000000 + n * 0x100000 is SPU thread n of the same group, its local
// store at +0 and its problem state at +0x40000 (signal notification 1 / 2 at +0x5400C / +0x5C00C).
// R3's igPm jobs DMA into each other's local stores this way.
constexpr u32 kSpuThreadWindow = 0xF0000000, kSpuThreadWindowEnd = 0xF0800000;
constexpr u32 kSpuThreadSnr1 = 0x5400C, kSpuThreadSnr2 = 0x5C00C;
void transfer_group_peer(SPUContext& c, bool get, u32 lsa, u32 ea, u32 size) {
    const u32 n = (ea - kSpuThreadWindow) >> 20, off = ea & 0xFFFFF, l = lsa & kLsMask;
    SPUContext* peer = c.host ? c.host->group_peer(n) : nullptr;
    if (!peer) fault(c, "DMA to the SPU thread LS window (EA %08X): no SPU %u in this thread group", ea, n);
    if (!get && size == 4 && (off == kSpuThreadSnr1 || off == kSpuThreadSnr2)) {
        write_snr(*peer, off == kSpuThreadSnr1 ? 0 : 1, read_be32(c.ls + l));
        return;
    }
    if (u64(off) + size > kLsSize || u64(l) + size > kLsSize)
        fault(c, "DMA to the SPU thread window at EA %08X (size 0x%X) is outside a local store", ea, size);
    if (get) {
        std::memmove(c.ls + l, peer->ls + off, size);
        ls_written(c, l, size);
    } else {
        std::memmove(peer->ls + off, c.ls + l, size);
        ls_written_remote(*peer, off, size);  // (the peer's own thread owns its line lists)
    }
}

// A get rewrote LS bytes under a code-line mark: invalidate as ls_written does (without its
// lockstep note, which transfer makes once for the whole DMA).
void ls_code_rewritten(SPUContext& c, u32 lsa, u32 size) {
    const u32 first = lsa >> 7, last = std::min<u32>((lsa + size - 1) >> 7, kLsSize / 128 - 1);
    for (u32 l = first; l <= last; l++)
        if (c.code_lines[l]) {
            if (RFOM_UNLIKELY(c.write_guard != nullptr)) c.write_guard(c, lsa, size);
            code_written_lines(c, lsa, size, true);
            return;
        }
}

// A whole get in one copy (2026-11-05; **opt-in**, RFOM_SPU_DMA_BATCH=1): every line of the range unlocked and its
// release sequence sampled, one memmove, then every line checked again; a line whose lock or sequence changed is copied
// again under its lock (the per-unit argument below, applied to all units at once). Code lines compare each unit with
// what it replaced, as the per-unit path does. The per-unit loop (one memmove call and three atomic loads per 128 bytes,
// up to 128 of them per DMA) was ~3 % of every SPURS worker in Heavenly Sword's battles, but idle-mode A/B runs
// (s10, BOOT 2026-11-05 night) had battlefield cp2 slower with it (per-second p5 39 / 43 vs 47-48, median -1 to -2)
// and kingbattle level: off by default. False: a line was locked, take the per-unit path.
bool get_batch(SPUContext& c, u32 l, const u8* g, u32 ea, u32 size, bool same_off) {
    const u32 first = ea & ~127u, nlines = (((ea + size - 1) & ~127u) - first) / 128 + 1;
    u32 v[0x4000 / 128 + 2];
    for (u32 i = 0; i < nlines; i++) {
        const u32 slot = line_slot(first + i * 128);
        if (g_line_locks[slot].test(std::memory_order_acquire)) return false;
        v[i] = g_line_seq[slot].load(std::memory_order_acquire);
    }
    bool code = false;
    for (u32 k = l >> 7; k <= (l + size - 1) >> 7; k++) code |= c.code_lines[k] != 0;
    alignas(16) u8 old[0x4000];
    if (code && !same_off) std::memcpy(old, c.ls + l, size);
    std::memmove(c.ls + l, g, size);
    std::atomic_thread_fence(std::memory_order_acquire);
    for (u32 i = 0; i < nlines; i++) {
        const u32 a = first + i * 128, slot = line_slot(a);
        if (g_line_locks[slot].test(std::memory_order_relaxed) || g_line_seq[slot].load(std::memory_order_relaxed) != v[i]) {
            const u32 s = std::max(a, ea), e = std::min(a + 128, ea + size);
            LineLock lk(a);
            std::memmove(c.ls + l + (s - ea), g + (s - ea), e - s);
        }
    }
    if (code) {
        for (u32 done = 0; done < size;) {
            const u32 a = ea + done, n = std::min(size - done, 128 - (a & 127)), at = l + done;
            if ((c.code_lines[at >> 7] || c.code_lines[(at + n - 1) >> 7]) && (same_off || std::memcmp(old + done, c.ls + at, n) != 0))
                ls_code_rewritten(c, at, n);
            done += n;
        }
    }
    return true;
}

void transfer(SPUContext& c, bool get, u32 lsa, u32 eah, u32 ea, u32 size) {
    if (size > 0x4000) fault(c, "DMA size 0x%X exceeds 16 KB", size);
    if (!size) return;
    c.dma_ring[c.dma_n++ % 512] = {c.pc, lsa & kLsMask, ea, size, u8(get)};
    // job trace kinds 11 (get) / 12 (put): line = EA, a = size, b = the SPU's job-list slot + 1 | LS address << 8
    // (2026-11-05 night: which main-memory ranges each job reads and writes, for the dependency analysis of the
    // serialized job chains, scratchpad jt/deps.py)
    if (RFOM_UNLIKELY(jobtrace_on())) jobtrace(get ? 11 : 12, ea, size, t_job_slot | ((lsa & kLsMask) << 8));
    if (RFOM_UNLIKELY(!eah && ea >= kSpuThreadWindow && ea < kSpuThreadWindowEnd)) {
        transfer_group_peer(c, get, lsa, ea, size);
        return;
    }
    u8* g = guest(c, eah, ea, size);
    u32 l = lsa & kLsMask;
    if (l + size > kLsSize) fault(c, "DMA beyond local store (LSA %05X size 0x%X)", l, size);
    // Line by line under the line locks, like the hardware's 128-byte DMA units: a get never sees
    // half of a putllc / stcx. to the line, and a put cannot land between a putllc's check and its
    // write (the put would otherwise be lost). memmove: a raw SPU's LS is guest memory, so an EA
    // can alias its own LS.
    // Gets into LS lines holding compiled code (or cached failures) compare each unit with what it
    // replaced: jobs DMA their code in again at every run, mostly byte-identical, and invalidating it
    // made the igPm SPU re-verify every block of each job (mta_complex, 2026-10-31: 40 % of spurs2 in
    // verify_block_at, the main thread waiting on it). RFOM_SPU_DMA_SAME=0: every get invalidates.
    static const bool same_off = [] { const char* e = std::getenv("RFOM_SPU_DMA_SAME"); return e && *e == '0'; }();
    // Gets copy a unit without the lock when the line is not being written (2026-11-05; RFOM_SPU_DMA_LOCKFREE=0 off): lock
    // free and g_line_seq v before, the copy, lock free and still v after (every lock holder bumps the sequence before
    // it releases the lock), else the unit is copied again under the lock. One lock RMW + release per 128 bytes was the
    // largest runtime cost of HS's many small battle jobs (LineLock ~3 % of every SPURS worker).
    static const bool lockfree_off = [] { const char* e = std::getenv("RFOM_SPU_DMA_LOCKFREE"); return e && *e == '0'; }();
    static const bool batch_on = [] { const char* e = std::getenv("RFOM_SPU_DMA_BATCH"); return e && *e == '1'; }();
    // (16-byte gets keep the single SSE access below)
    const bool batched = get && size > 16 && !lockfree_off && batch_on && get_batch(c, l, g, ea, size, same_off);
    for (u32 done = 0; done < size && !batched;) {
        const u32 a = ea + done, n = std::min(size - done, 128 - (a & 127));
        // 16-byte aligned units as single SSE accesses: whole against a PPU stvx (vmx.hpp) of the
        // same quadword, which the line lock does not cover (plain PPU stores take no lock)
        const bool q16 = n == 16 && !((a | (l + done)) & 15);
        if (get) {
            const u32 at = l + done;
            const bool code = c.code_lines[at >> 7] || c.code_lines[(at + n - 1) >> 7];
            alignas(16) u8 old[128];
            if (code && !same_off) std::memcpy(old, c.ls + at, n);
            auto copy = [&] {
                if (q16) _mm_store_si128(reinterpret_cast<__m128i*>(c.ls + at), _mm_load_si128(reinterpret_cast<const __m128i*>(g + done)));
                else std::memmove(c.ls + at, g + done, n);
            };
            const u32 slot = line_slot(a);
            bool copied = false;
            if (!lockfree_off && !g_line_locks[slot].test(std::memory_order_acquire)) {
                const u32 v = g_line_seq[slot].load(std::memory_order_acquire);
                copy();
                std::atomic_thread_fence(std::memory_order_acquire);
                copied = !g_line_locks[slot].test(std::memory_order_relaxed) && g_line_seq[slot].load(std::memory_order_relaxed) == v;
            }
            if (!copied) {
                LineLock lk(a & ~127u);
                copy();
            }
            if (code && (same_off || std::memcmp(old, c.ls + at, n) != 0)) ls_code_rewritten(c, at, n);
        } else {
            LineLock lk(a & ~127u);
            if (q16) _mm_store_si128(reinterpret_cast<__m128i*>(g + done), _mm_load_si128(reinterpret_cast<const __m128i*>(c.ls + l + done)));
            else std::memmove(g + done, c.ls + l + done, n);
            g_line_version[line_slot(a)].fetch_add(1, std::memory_order_acq_rel);
        }
        done += n;
    }
    // RFOM_SPU_TORN_GET=1 (diagnostic, 2026-11-04): a get whose source changed while it was copied had a concurrent
    // writer (on the Cell a DMA takes ~100 ns; here the copying thread can be preempted for milliseconds).
    // Heavenly Sword's job manager copied a descriptor whose first 0x48 bytes were zero and the rest written
    // (fy / fh walkways hangs). Logs the range and where every PPU thread is at that moment.
    static const bool torn_check = [] { const char* e = std::getenv("RFOM_SPU_TORN_GET"); return e && *e == '1'; }();
    if (get && torn_check && std::memcmp(c.ls + l, g, size) != 0) {
        u32 first = 0, last = size - 1;
        while (first < size && c.ls[l + first] == g[first]) first++;
        while (last > first && c.ls[l + last] == g[last]) last--;
        static std::atomic<u32> torn{0};
        const u32 k = torn.fetch_add(1);
        if (k < 32 || (k & (k - 1)) == 0) {
            log(Log::Warn, "spu %s pc %05X: DMA get %08X size 0x%X (LS %05X) changed while copied: bytes +0x%X..+0x%X, copied %08X %08X, now %08X %08X (%u so far)",
                c.name.c_str(), c.pc, ea, size, l, first, last, read_be32(c.ls + l + (first & ~3u)), read_be32(c.ls + l + (first & ~3u) + 4),
                read_be32(g + (first & ~3u)), read_be32(g + (first & ~3u) + 4), k + 1);
        }
        // (thread positions for the job manager's descriptor copies at LS 0x0C00, the hangs' case, else the first 4)
        static std::atomic<u32> dumps{0};
        if ((l == 0x0C00 || k < 4) && dumps.fetch_add(1) < 16) dump_guest_threads_brief("torn SPU DMA get");
    }
    // RFOM_SPU_PUT_TRACE="ea:size" (hex, debugging): a put into that range logs the SPU's last 96
    // DMAs (what the job read before writing it; first 6 puts): e.g. which inputs R3's sky-light cube
    // job reads (INVESTIGATIONS 21)
    if (!get) {
        static const std::pair<u32, u32> put_trace = [] {
            std::pair<u32, u32> r{0, 0};
            if (const char* e = std::getenv("RFOM_SPU_PUT_TRACE")) std::sscanf(e, "%x:%x", &r.first, &r.second);
            return r;
        }();
        if (RFOM_UNLIKELY(put_trace.second != 0) && ea < put_trace.first + put_trace.second && ea + size > put_trace.first) {
            static std::atomic<int> n{0};
            if (n++ < 6) {
                log(Log::Info, "spu put trace: %s pc %05X put LS %05X size 0x%X -> EA %08X; its last DMAs (oldest first):", c.name.c_str(), c.pc, l, size, ea);
                const u32 k = std::min<u32>(c.dma_n, 96);
                for (u32 i = c.dma_n - k; i < c.dma_n; i++) {
                    const auto& r = c.dma_ring[i % 512];
                    log(Log::Info, "spu put trace:   pc %05X %s EA %08X size 0x%X LS %05X", r.pc, r.get ? "get" : "put", r.ea, r.size, r.lsa);
                }
            }
        }
    }
    if (get) {
        // (code invalidation happened per unit above; ls_written's lockstep note for the whole get)
        if (RFOM_UNLIKELY(t_lockstep_rec != nullptr)) lockstep_note_ls(c, l, size);
        if (RFOM_UNLIKELY(c.survey != nullptr)) survey_dma(c, ea, l, size);
        // RFOM_SPU_DMA_LOG_EA="lo:hi" (hex, debugging): every get from [lo, hi) is logged with the SPU,
        // pc, size and LS destination (first 3000)
        static const std::pair<u32, u32> log_ea = [] {
            std::pair<u32, u32> r{0, 0};
            if (const char* e = std::getenv("RFOM_SPU_DMA_LOG_EA")) std::sscanf(e, "%x:%x", &r.first, &r.second);
            return r;
        }();
        // RFOM_SPU_DMA_LOG_LS=<hex>: only gets that start at that LS address
        static const u32 log_ls = [] { const char* e = std::getenv("RFOM_SPU_DMA_LOG_LS"); return e && *e ? u32(std::strtoul(e, nullptr, 16)) : ~0u; }();
        if (RFOM_UNLIKELY(log_ea.second != 0) && ea < log_ea.second && ea + size > log_ea.first && (log_ls == ~0u || l == log_ls)) {
            static std::atomic<int> n{0};
            if (n++ < 3000)
                log(Log::Info, "spu dma log: %s pc %05X get EA %08X size 0x%X -> LS %05X [%08X %08X %08X %08X]", c.name.c_str(), c.pc, ea, size, l,
                    read_be32(c.ls + l), read_be32(c.ls + l + 4), read_be32(c.ls + l + 8), read_be32(c.ls + l + 12));
        }
        // RFOM_SPU_DMA_ZERO_EA=<ea>[:<list>] (hex, debugging, physics jobs): a get that covers ea while
        // the word there is 0 logs the SPU, pc, size, the job-chain PM state in its LS (state /
        // loading / running / finished sets, the list's cached counters at LS 0xD10) and the job
        // list's counters in memory (first 40).
        static const std::pair<u32, u32> zero_ea = [] {
            std::pair<u32, u32> r{0, 0x10325000};
            if (const char* e = std::getenv("RFOM_SPU_DMA_ZERO_EA")) std::sscanf(e, "%x:%x", &r.first, &r.second);
            return r;
        }();
        if (RFOM_UNLIKELY(zero_ea.first != 0) && ea <= zero_ea.first && ea + size >= zero_ea.first + 4 && read_be32(g + (zero_ea.first - ea)) == 0) {
            static std::atomic<int> n{0};
            const u8* lm = mem::base() + zero_ea.second;
            if (n++ < 40)
                log(Log::Warn, "spu dma zero: %s pc %05X get EA %08X size 0x%X -> LS %05X; PM state %X loading %X running %X finished %X, LS list %08X %08X; "
                    "list %08X in memory %08X %08X %08X %08X",
                    c.name.c_str(), c.pc, ea, size, l, read_be32(c.ls + 0x12A0), read_be32(c.ls + 0x12D0), read_be32(c.ls + 0x12E0), read_be32(c.ls + 0x12F0),
                    read_be32(c.ls + 0xD10), read_be32(c.ls + 0xD14), zero_ea.second, read_be32(lm + 0x10), read_be32(lm + 0x14), read_be32(lm + 0x18),
                    read_be32(lm + 0x1C));
        }
        // RFOM_SPU_DMA_WATCH_LS=<hex LS address> (debugging, the corpse bug): a get that brings a
        // quadword longer than 1.5 (x, y, z as floats) to that LS address logs its source EA;
        // with RFOM_SPU_DMA_WATCH_W1=<hex> instead: when its second word equals that value.
        static const u32 watch_ls = [] { const char* e = std::getenv("RFOM_SPU_DMA_WATCH_LS"); return e && *e ? u32(std::strtoul(e, nullptr, 16)) : ~0u; }();
        static const u32 watch_w1 = [] { const char* e = std::getenv("RFOM_SPU_DMA_WATCH_W1"); return e && *e ? u32(std::strtoul(e, nullptr, 16)) : 0u; }();
        static const bool watch_any = std::getenv("RFOM_SPU_DMA_WATCH_ANY") != nullptr;  // log every get to that address
        if (RFOM_UNLIKELY(watch_ls != ~0u) && watch_ls >= l && watch_ls + 16 <= l + size && ea >= 0x20000000) {  // not code loads
            const u8* q = c.ls + watch_ls;
            auto fl = [&](int k) { u32 w = u32(q[4 * k]) << 24 | u32(q[4 * k + 1]) << 16 | u32(q[4 * k + 2]) << 8 | q[4 * k + 3]; return f64(std::bit_cast<f32>(w)); };
            f64 len2 = fl(0) * fl(0) + fl(1) * fl(1) + fl(2) * fl(2);
            static std::atomic<int> logged{0};
            const u32 w1 = u32(q[4]) << 24 | u32(q[5]) << 16 | u32(q[6]) << 8 | q[7];
            if ((watch_any || (watch_w1 ? w1 == watch_w1 : len2 > 2.25)) && logged.fetch_add(1) < 4000)
                log(Log::Info, "spu dma watch: %s pc %05X get EA %08X size 0x%X -> LS %05X: LS %05X now (%g %g %g) [%08X %08X %08X %08X], from EA %08X",
                    c.name.c_str(), c.pc, ea, size, l, watch_ls, fl(0), fl(1), fl(2), u32(q[0]) << 24 | u32(q[1]) << 16 | u32(q[2]) << 8 | q[3], w1,
                    u32(q[8]) << 24 | u32(q[9]) << 16 | u32(q[10]) << 8 | q[11], u32(q[12]) << 24 | u32(q[13]) << 16 | u32(q[14]) << 8 | q[15],
                    ea + (watch_ls - l));
        }
    } else {
        notify_reservation_waiters(ea, size);
    }
    // RFOM_DMA_RANGE_LOG=<hex ea>:<hex size>[,...] (debugging, up to 4 ranges; Killzone 2's post-processing jobs): the
    // first RFOM_DMA_RANGE_LOG_N (default 4000) gets and puts overlapping them, with the SPU pc, the job header at LS
    // 0x4000 (its first 16 bytes tell the job images apart; they load there) and the first data words
    static const std::vector<std::pair<u32, u32>> range_log = [] {
        std::vector<std::pair<u32, u32>> r;
        for (const char* p = std::getenv("RFOM_DMA_RANGE_LOG"); p && *p && r.size() < 4;) {
            char* q;
            const u32 a = u32(std::strtoul(p, &q, 16));
            if (*q != ':') break;
            const u32 n = u32(std::strtoul(q + 1, &q, 16));
            r.push_back({a, n});
            if (*q != ',') break;
            p = q + 1;
        }
        return r;
    }();
    if (RFOM_UNLIKELY(!range_log.empty())) {
        static const u32 limit = [] { const char* e = std::getenv("RFOM_DMA_RANGE_LOG_N"); return e ? u32(std::atoi(e)) : 4000u; }();
        static std::atomic<u32> logged{0};
        // RFOM_DMA_RANGE_LOG_AT=<seconds>: only from that long after the first DMA (a steady frame of a level)
        static const auto log_t0 = std::chrono::steady_clock::now();
        static const double log_at = [] { const char* e = std::getenv("RFOM_DMA_RANGE_LOG_AT"); return e ? std::atof(e) : 0.0; }();
        if (log_at > 0 && std::chrono::duration<double>(std::chrono::steady_clock::now() - log_t0).count() < log_at) goto range_log_done;
        for (const auto& [a, n] : range_log)
            if (ea < a + n && ea + size > a && logged.fetch_add(1) < limit) {
                const u8* d = c.ls + l;
                log(Log::Info, "spu dma range: %s pc %05X %s EA %08X size 0x%X LS %05X job %08X %08X %08X %08X data %08X %08X %08X %08X", c.name.c_str(), c.pc,
                    get ? "get" : "put", ea, size, l, read_be32(c.ls + 0x4000), read_be32(c.ls + 0x4004), read_be32(c.ls + 0x4008), read_be32(c.ls + 0x400C),
                    read_be32(d), size >= 8 ? read_be32(d + 4) : 0u, size >= 12 ? read_be32(d + 8) : 0u, size >= 16 ? read_be32(d + 12) : 0u);
                break;
            }
    }
range_log_done:
    lw_note(c.name.c_str(), c.pc, get ? 0x40 : 0x20, ea, size, 1);
}

// Processes list elements until the end or a stall-and-notify element.
void run_list(SPUContext& c, bool get, u32 tag, u32 lsa, u32 list, u32 count, u32 eah) {
    for (u32 n = 0; n < count; n++) {
        u32 w0 = ls_read32(c, list + 8 * n), ea = ls_read32(c, list + 8 * n + 4);
        u32 size = w0 & 0x7FFF;
        if (size) { watch_dma(c, get ? 0x44 : 0x24, ea, size); transfer(c, get, lsa | (ea & 0xF), eah, ea, size); }
        lsa += (size + 15) & ~15u;
        if (w0 & 0x80000000) {
            if (n + 1 < count) {
                const SPUContext::StalledList s{true, get, tag, lsa, list + 8 * (n + 1), count - n - 1, eah};
                if (!c.stalled.active) c.stalled = s;
                else c.stalled_more.push_back(s);  // (another list is stalled already)
            }
            c.list_stall_stat |= 1u << tag;
            c.event_stat |= EV_SN;
            ev_note(c, 'N', tag);
            return;
        }
    }
}

// getllar's snapshot: atomic on the Cell, but plain PPU stores take no line lock, so a single copy
// can catch a line half-updated (and SPU code acts on getllar data without a putllc, e.g. "no
// work left, mark the job done"). Copy until two consecutive copies agree.
void line_snapshot(u8* dst, const u8* line) {
    alignas(16) u8 again[128];
    std::memcpy(dst, line, 128);
    for (int k = 0; k < 64; k++) {
        std::atomic_signal_fence(std::memory_order_seq_cst);  // a real second read, not the first one again
        std::memcpy(again, line, 128);
        if (std::memcmp(again, dst, 128) == 0) return;
        std::memcpy(dst, again, 128);
    }
}

// Line watch (debugging): RFOM_LINE_WATCH="ea:size[,ea:size]" (hex, up to 4 ranges). Every SPU
// DMA / atomic and PPU store-conditional touching those ranges is kept with a snapshot of the
// first 32 bytes of each range after it, in a lock-free ring (it must not change the timing of
// the races it looks for: a mutex + full snapshots hid them); the last RFOM_LINE_WATCH_DUMP
// (default 400) entries are printed when a raw SPU stops and with SPU dumps. Changes between two
// entries that no entry explains were plain PPU stores.
struct LwRange { u32 ea, size; };
constexpr u32 kLwMaxRanges = 4, kLwSnap = 32;
struct LwEntry {
    u64 tsc;
    const char* who;
    u32 pc, cmd, ea, size, ok;
    u8 snap[kLwMaxRanges * kLwSnap];
};
std::vector<LwRange> g_lw_ranges = [] {
    std::vector<LwRange> r;
    if (const char* e = std::getenv("RFOM_LINE_WATCH"))
        for (const char* p = e; *p;) {
            char* end;
            u32 ea = u32(std::strtoul(p, &end, 16)), size = 0;
            if (*end == ':') size = u32(std::strtoul(end + 1, &end, 16));
            if (size && r.size() < kLwMaxRanges) r.push_back({ea, size});
            p = *end ? end + 1 : end;
        }
    return r;
}();
constexpr u64 kLwEntries = 1 << 15;
std::vector<LwEntry> g_lw(g_lw_ranges.empty() ? 0 : kLwEntries);  // entry n at n % kLwEntries
std::atomic<u64> g_lw_count{0};

bool lw_hit(u32 ea, u32 size) {
    for (const LwRange& r : g_lw_ranges)
        if (ea < r.ea + r.size && r.ea < ea + size) return true;
    return false;
}
void lw_note(const char* who, u32 pc, u32 cmd, u32 ea, u32 size, u32 ok) {
    if (g_lw_ranges.empty() || !lw_hit(ea, size)) return;
    LwEntry& e = g_lw[g_lw_count.fetch_add(1, std::memory_order_relaxed) % kLwEntries];
    e.tsc = __rdtsc();
    e.who = who;
    e.pc = pc; e.cmd = cmd; e.ea = ea; e.size = size; e.ok = ok;
    for (u32 k = 0; k < g_lw_ranges.size(); k++) std::memcpy(e.snap + k * kLwSnap, mem::base() + g_lw_ranges[k].ea, kLwSnap);
    // RFOM_LINE_WATCH_TOKENS=1 (Heavenly Sword's Havok service slots, 2026-11-03): the slot word keeps its free tokens
    // as bits 8-14 (one in the healthy runs seen); the first time a watched word holds two or more, dump the history
    // right away (the stall dump came minutes later, its 400 entries no longer reached back to the extra release).
    static const bool tokens = [] { const char* v = std::getenv("RFOM_LINE_WATCH_TOKENS"); return v && *v == '1'; }();
    static std::atomic<bool> fired{false};
    if (tokens && ok && !fired.load(std::memory_order_relaxed))
        for (u32 k = 0; k < g_lw_ranges.size(); k++)
            if (std::popcount(read_be32(e.snap + k * kLwSnap) & 0x7F00u) >= 2 && !fired.exchange(true)) {
                log(Log::Warn, "line watch: %08X holds %d tokens after %s pc %05X: dumping", g_lw_ranges[k].ea,
                    std::popcount(read_be32(e.snap + k * kLwSnap) & 0x7F00u), who, pc);
                dump_line_watch();
                break;
            }
}

// DMA watch (set_dma_watch): which parts of a guest structure SPU code touches.
std::atomic<u32> g_watch_addr{0}, g_watch_size{0};
const char* g_watch_label = "";
std::mutex g_watch_mutex;
std::set<u64> g_watch_seen;

void watch_dma(SPUContext& c, u32 cmd, u32 ea, u32 size) {
    u32 wa = g_watch_addr.load(std::memory_order_relaxed), ws = g_watch_size.load(std::memory_order_relaxed);
    if (!ws || ea + size <= wa || ea >= wa + ws) return;
    std::lock_guard<std::mutex> lk(g_watch_mutex);
    u64 key = (u64(cmd) << 32) | (ea - wa) | (u64(size) << 48);
    if (g_watch_seen.size() > 512 || !g_watch_seen.insert(key).second) return;
    log(Log::Info, "spu dma watch: %s %s cmd %02X offset +0x%X size 0x%X (SPU %s, pc %05X)", g_watch_label,
        (cmd & 0x40) || cmd == 0xD0 ? "read" : "write", cmd, ea - wa, size, c.name.c_str(), c.pc);
}

bool tag_has_stalled_list(const SPUContext& c, u32 tag) {
    if (c.stalled.active && c.stalled.tag == tag) return true;
    for (const auto& s : c.stalled_more)
        if (s.tag == tag) return true;
    return false;
}

void execute_mfc(SPUContext& c, u32 v) {
    u32 cmd = v & 0xFF, tag = c.mfc_tag & 0x1F, lsa = c.mfc_lsa & kLsMask, ea = c.mfc_eal, size = c.mfc_size;
    // A fenced / barriered get / put (list) or sndsig on a tag whose list is stalled waits for that list (the CBEA's
    // tag-group ordering): queued and replayed once the tag has no stalled list (MFC_WrListStallAck).
    if ((cmd & 3) && (cmd < 0x80 || (cmd >= 0xA0 && cmd <= 0xA2)) && tag_has_stalled_list(c, tag)) {
        c.deferred_mfc.push_back({v, tag, c.mfc_lsa, c.mfc_eal, c.mfc_size, c.mfc_eah});
        return;
    }
    const bool atomic = cmd == 0xD0 || cmd == 0xB4 || cmd == 0xB0 || cmd == 0xB8;
    static const bool dma_hold = [] { const char* e = std::getenv("RFOM_SPU_DMA_HOLD"); return !(e && e[0] == '0'); }();
    if (!atomic && dma_hold) c.dma_hold_until = c.executed + kDmaInterruptHold;
    if (atomic) watch_dma(c, cmd, ea & ~127u, 128);
    else if (cmd < 0x80 && !(cmd & 0x04)) watch_dma(c, cmd, ea, size);  // plain get/put; lists log per element
    if (RFOM_UNLIKELY(g_chaos)) chaos_delay(3);  // RFOM_CHAOS: before any DMA / atomic
    switch (cmd) {
    case 0x40: case 0x41: case 0x42:                                   // get, getb, getf
        std::atomic_thread_fence(std::memory_order_acquire);
        transfer(c, true, lsa, c.mfc_eah, ea, size);
        // RFOM_HS_JOBTRACE: Heavenly Sword's job manager fetching a wait entry's halfword (16 bytes into LS 0x14A0,
        // take LS 0x2400): kind 5, line = the (16-byte aligned) EA, a = mask of the nonzero halfwords, b = SPU pc
        if (RFOM_UNLIKELY(size == 16 && (lsa & kLsMask) == 0x14A0 && jobtrace_on())) {
            u32 nz = 0;
            for (u32 k = 0; k < 8; k++) nz |= (read_be16(c.ls + 0x14A0 + 2 * k) != 0) << k;
            jobtrace(5, ea, nz, c.pc);
        }
        return;
    case 0x20: case 0x21: case 0x22: case 0x30: case 0x31: case 0x32:  // put(r), putb, putf
        strace::ev('P', nullptr, ea, size);
        transfer(c, false, lsa, c.mfc_eah, ea, size);
        std::atomic_thread_fence(std::memory_order_release);
        return;
    case 0x44: case 0x45: case 0x46:                                   // getl, getlb, getlf
    case 0x24: case 0x25: case 0x26: case 0x34: case 0x35: case 0x36:  // putl, putlb, putlf (r)
        // (a plain list runs even while another list is stalled: the stalled one waits in the MFC queue)
        run_list(c, (cmd & 0x40) != 0, tag, lsa, ea & 0x3FFF8, size / 8, c.mfc_eah);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return;
    case 0xD0: {  // getllar
        u32 line = ea & ~127u;
        u8* g = guest(c, c.mfc_eah, line, 128);
        // RFOM_SPU_GETLLAR_LOCKFREE=1 (opt-in, Killzone 2 2026-11-10): the snapshot without the line lock when no
        // writer holds it, accepted only if the lock is still free and neither the slot's release sequence nor the
        // line's version moved around the copy (every locked writer bumps both before it lets go); else under the lock
        // as before. Havok's SPU critical section is a ticket lock that polls its line with getllar in a tight loop
        // (task LS 0x1741C: getllar, compare "now serving", again): three or four workers took the line lock 1.6 M
        // times a second, against the one putllc / PPU stwcx. that ends their wait (which yields when it finds the
        // lock taken). A version read early only makes the reservation look lost (a retry), never valid.
        static const ab::Switch lockfree = ab::make("RFOM_SPU_GETLLAR_LOCKFREE", false);
        bool snapped = false;
        if (const u32 slot = line_slot(line); lockfree.on() && !g_line_locks[slot].test(std::memory_order_acquire)) {
            const u32 seq = g_line_seq[slot].load(std::memory_order_acquire), ver = g_line_version[slot].load(std::memory_order_acquire);
            line_snapshot(c.res_data, g);
            std::atomic_thread_fence(std::memory_order_acquire);
            snapped = !g_line_locks[slot].test(std::memory_order_acquire) && g_line_seq[slot].load(std::memory_order_acquire) == seq &&
                      g_line_version[slot].load(std::memory_order_acquire) == ver;
            if (snapped) c.res_version = ver;
        }
        if (!snapped) {
            LineLock lk(line);
            line_snapshot(c.res_data, g);
            c.res_version = line_version(line);
        }
        std::memcpy(c.ls + (lsa & 0x3FF80), c.res_data, 128);
        ls_written(c, lsa & 0x3FF80, 128);
        c.res_valid = true;
        c.res_addr = line;
        if (static const bool trace_g = std::getenv("RFOM_SYNC_TRACE_G") != nullptr; trace_g) strace::ev('G', nullptr, line, 0);
        lw_note(c.name.c_str(), c.pc, 0xD0, line, 128, 1);
        c.atomic_stat = MFC_GETLLAR_SUCCESS;
        c.atomic_stat_valid = true;
        if (RFOM_UNLIKELY(jobtrace_on())) jobtrace(13, line, 0, t_job_slot);  // (kind 13: a job's getllar line)
        if (RFOM_UNLIKELY(g_chaos)) chaos_delay(4);  // widen the getllar -> putllc window
        return;
    }
    case 0xB4: {  // putllc
        u32 line = ea & ~127u;
        u8* g = guest(c, c.mfc_eah, line, 128);
        bool ok = false, lost = false;
        {
            LineLock lk(line);
            if (c.res_valid && c.res_addr == line) {
                if (line_version(line) == c.res_version && line_cas(g, c.res_data, c.ls + (lsa & 0x3FF80))) {
                    g_line_version[line_slot(line)].fetch_add(1, std::memory_order_acq_rel);
                    ok = true;
                } else {
                    lost = true;  // another processor wrote the line: the reservation was lost
                }
            }
        }
        c.res_valid = false;
        strace::ev('L', nullptr, line, ok ? 1u : 0u);
        lw_note(c.name.c_str(), c.pc, 0xB4, line, 128, ok);
        if (ok) notify_reservation_waiters(line, 128);
        if (ok && c.host) c.host->on_sync();
        if (ok && c.host) c.host->on_line_stored(line, c.res_data, c.ls + (lsa & 0x3FF80));
        if (RFOM_UNLIKELY(jobtrace_on())) jobtrace(14, line, ok ? 1u : 0u, t_job_slot);  // (kind 14: a job's putllc line)
        // RFOM_PUTLLC_LOG=<n>[:<line hex>]: the first n successful putllc (of that line; all lines without one) that
        // change the line, with its 32 words before and the words that changed: a job manager's list header layout, read
        // off a run (Killzone 2's WWS job manager against Heavenly Sword's, which RFOM_HS_JOBTRACE decodes).
        if (static const char* pl = std::getenv("RFOM_PUTLLC_LOG"); RFOM_UNLIKELY(pl && ok)) {
            static const u32 want = [] { const char* c = std::strchr(pl, ':'); return c ? u32(std::strtoul(c + 1, nullptr, 16)) : 0u; }();
            static std::atomic<int> left{std::atoi(pl)};
            const u8* nw = c.ls + (lsa & 0x3FF80);
            if ((!want || want == line) && std::memcmp(nw, c.res_data, 128) != 0 && left.fetch_sub(1) > 0) {
                char o[320], n[640];
                int no = 0, nn = 0;
                for (u32 k = 0; k < 32; k++) {
                    const u32 a = read_be32(c.res_data + 4 * k), b = read_be32(nw + 4 * k);
                    no += std::snprintf(o + no, sizeof o - size_t(no), "%08X ", a);
                    if (a != b) nn += std::snprintf(n + nn, sizeof n - size_t(nn), "+%02X: %08X -> %08X  ", 4 * k, a, b);
                }
                log(Log::Info, "putllc %08X by %s pc %05X:\n    was %s\n    now %s", line, c.name.c_str(), c.pc, o, n);
            }
        }
        if (RFOM_UNLIKELY(ok && jobtrace_on())) {
            // a job-list header (Heavenly Sword's job manager): +0x12 next job, +0x14 + 2 * SPU current job (0xFFFF: none)
            const u8* o = c.res_data;
            const u8* n = c.ls + (lsa & 0x3FF80);
            for (u32 k = 0; k < 6; k++) {
                const u16 a = read_be16(o + 0x14 + 2 * k), b = read_be16(n + 0x14 + 2 * k);
                if (a == b) continue;
                if (a != 0xFFFF) jobtrace(2, line, k, a);  // (a job index straight to the next one: done, then claim)
                if (b != 0xFFFF) { jobtrace(1, line, k, b); t_job_claimed = k + 1; t_job_slot = k + 1; }
                // the worker's CPU cycles and the TSC at that moment: a job's CPU time against its wall time
                const u64 cyc = thread_cycles(), tsc = __rdtsc();
                jobtrace(6, k, u32(cyc), u32(cyc >> 32));
                jobtrace(7, k, u32(tsc), u32(tsc >> 32));
            }
        }
        // The store that took the reservation also latched the lock-line-reservation-lost
        // event; code waits for it after a failed putllc before retrying.
        if (lost) c.event_stat |= EV_LR;
        c.atomic_stat = ok ? MFC_PUTLLC_SUCCESS : MFC_PUTLLC_FAILURE;
        c.atomic_stat_valid = true;
        return;
    }
    case 0xB0: case 0xB8: {  // putlluc, putqlluc
        u32 line = ea & ~127u;
        u8* g = guest(c, c.mfc_eah, line, 128);
        {
            LineLock lk(line);
            std::memcpy(g, c.ls + (lsa & 0x3FF80), 128);
            g_line_version[line_slot(line)].fetch_add(1, std::memory_order_acq_rel);
        }
        if (c.res_valid && c.res_addr == line) c.res_valid = false;
        strace::ev('U', nullptr, line, 0);
        lw_note(c.name.c_str(), c.pc, cmd, line, 128, 1);
        notify_reservation_waiters(line, 128);
        if (cmd == 0xB0) { c.atomic_stat = MFC_PUTLLUC_SUCCESS; c.atomic_stat_valid = true; }
        return;
    }
    case 0xC0: case 0xC8: case 0xCC:  // barrier, mfceieio, mfcsync
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return;
    default:
        if (c.host && c.host->on_unsupported_mfc(c, v)) return;
        fault(c, "unsupported MFC command %02X (tag %u)", cmd, tag);
    }
}

u32 tag_status(SPUContext& c) {
    u32 incomplete = c.stalled.active ? (1u << c.stalled.tag) : 0;
    for (const auto& s : c.stalled_more) incomplete |= 1u << s.tag;
    for (const auto& d : c.deferred_mfc) incomplete |= 1u << d.tag;
    return c.tag_mask & ~incomplete;
}

u32 current_decrementer(SPUContext& c) { return c.dec_value - u32(get_timebase() - c.dec_start_tb); }

// Level-triggered conditions and the lock-line monitor feed the latched status. Like the
// hardware, a lost reservation is latched whether or not the event is enabled.
void update_events(SPUContext& c) {
    // Without the line lock (2026-11-04: SPUs polling for the loss of their job-list reservation took the lock the
    // claiming SPUs needed, LineLock's spin was the runtime's hottest line, ~2.5 % of a SPURS worker): the version only
    // grows, and bytes seen mid-write belong to a locked writer that bumps the version anyway (putllc, put DMA), so an
    // early "lost" is one the next check would report; a PPU plain store is caught by the compare as before.
    if (c.res_valid) {
        if (reservation_lost(c)) {
            c.res_valid = false;
            c.event_stat |= EV_LR;
        }
    }
    if (s32(current_decrementer(c)) < 0) c.event_stat |= EV_TM;
    std::lock_guard<std::mutex> lk(c.mbox_mutex);
    if (!c.in_mbox.empty()) c.event_stat |= EV_ME;
    if (c.snr_valid[0]) c.event_stat |= EV_S1;
    if (c.snr_valid[1]) c.event_stat |= EV_S2;
    if (!c.out_mbox_full) c.event_stat |= EV_LE;
    c.event_stat |= EV_MB | EV_QV;
    if (c.tag_update_pending) c.event_stat |= EV_TG;
}

} // namespace

u32 line_write_version(u32 addr) { return line_version(addr); }

namespace {
// Host thread id of each line lock's holder (diagnostic for a lock that is never released).
std::array<std::atomic<u32>, kLineSlots> g_line_holder{};
u32 host_thread_id() {
    static thread_local const u32 id = current_host_thread_id();
    return id;
}
} // namespace

LineLock::LineLock(u32 addr) : slot(line_slot(addr)) {
    u64 spins = 0;
    std::chrono::steady_clock::time_point t0{};
    bool warned = false;
    while (g_line_locks[slot].test_and_set(std::memory_order_acquire)) {
        // A holder keeps a line for a 128-byte copy or compare: spin on a plain read (no cache-line ping-pong) for a
        // while before giving the core away; a yield per failed try was 4 % of every SPURS worker in Heavenly Sword's
        // kingbattle at 60 fps (2026-11-04).
        if (spins < 256) {
            for (int k = 0; k < 8 && g_line_locks[slot].test(std::memory_order_relaxed); k++) _mm_pause();
            ++spins;
            continue;
        }
        std::this_thread::yield();
        // (diagnostic, 2026-11-03: an SPU never saw its reservation lost though the line was written; held for good?
        // By time, not spins: on a loaded PC a yield can take a millisecond, so 4 M spins were over an hour.)
        if ((++spins & 1023) == 0 && !warned) {
            const auto now = std::chrono::steady_clock::now();
            if (spins == 1024) t0 = now;
            else if (now - t0 > std::chrono::milliseconds(500)) {
                warned = true;
                log(Log::Warn, "line lock: slot %04X (line %08X) still taken after %llu spins / 0.5 s, holder thread %08X (waiter %08X)",
                    slot, addr & ~127u, (unsigned long long)spins, g_line_holder[slot].load(std::memory_order_relaxed), host_thread_id());
            }
        }
    }
    g_line_holder[slot].store(host_thread_id(), std::memory_order_relaxed);
}

// Per SPU, beside the context (the generated code depends on SPUContext's layout): laps of the blocking
// SPU_RdEventStat loop, the step of the lap it is in, when it last started a lap, and its host thread. dump_spus
// prints them: a waiter whose lap count stands still with a lap far in the past is blocked inside the runtime
// (its host stack follows), one whose count climbs never sees its event.
struct WaitDiag {
    enum Phase : u32 { Out = 0, Events = 1, Spin = 2, Register = 3, Lock = 4, Wait = 5 };
    std::atomic<u64> laps{0};
    std::atomic<u32> phase{Out};
    std::atomic<u64> last_lap_ms{0};
    std::atomic<u32> thread_id{0};
    std::atomic<void*> thread{nullptr};  // a host thread handle (print_host_stack)
    // The last event-channel operations (diagnostic, 2026-11-03: fx_ch2_walkways_00's job manager waited inside its
    // interrupt handler for a list stall-notify event that was no longer pending; who consumed it?). Written by the
    // SPU's own thread only, read racily by the dump.
    struct EvOp { u64 t_ms; u32 pc, srr0, val, stat, mask, stall; char op; bool ie; };
    EvOp ev[32] = {};
    std::atomic<u32> ev_n{0};
    void bind_current_thread() {
        const u32 id = host_thread_id();
        if (thread_id.load(std::memory_order_relaxed) == id) return;
        void* old = thread.exchange(duplicate_current_thread_handle());
        thread_id.store(id, std::memory_order_relaxed);
        close_host_handle(old);
    }
    static u64 now_ms() {
        return u64(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
};
WaitDiag& wait_diag(const SPUContext& c) {
    static std::mutex m;
    static std::unordered_map<const SPUContext*, std::unique_ptr<WaitDiag>> all;
    std::lock_guard<std::mutex> lk(m);
    auto& p = all[&c];
    if (!p) p = std::make_unique<WaitDiag>();
    return *p;
}
// op: R event read (val = returned events), A ack, M mask write, N list stalled (val = tag), S stall status read,
// K stall ack (val = tag), I interrupt seen at a read (val = pending).
void ev_note(const SPUContext& c, char op, u32 val) {
    thread_local const SPUContext* t_c = nullptr;
    thread_local WaitDiag* t_wd = nullptr;
    if (t_c != &c) { t_wd = &wait_diag(c); t_c = &c; }
    const u32 n = t_wd->ev_n.load(std::memory_order_relaxed);
    t_wd->ev[n % 32] = {WaitDiag::now_ms(), c.pc, c.srr0, val, c.event_stat, c.event_mask, c.list_stall_stat, op, c.int_enabled};
    t_wd->ev_n.store(n + 1, std::memory_order_relaxed);
}
// Is an SPU waiting for the loss of its reservation on the line of `addr`? (Registered waiters only: after their
// first ~200 us of waiting. Heavenly Sword's Havok service retry asks, game_patches.cpp.)
bool reservation_waiter_on_line(u32 addr) {
    if (!g_res_waiter_count.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lk(g_res_waiters_mutex);
    for (SPUContext* w : g_res_waiters)
        if (w->res_valid && (w->res_addr & ~127u) == (addr & ~127u)) return true;
    return false;
}
LineLock::~LineLock() {
    line_seq_bump(slot);
    g_line_locks[slot].clear(std::memory_order_release);
}

// RFOM_HS_JOBTRACE (spu.hpp): a fixed ring, filled once and written to the file (24-byte records: u64 steady-clock ns,
// u32 kind, u32 line, u32 a, u32 b), then off.
namespace {
struct JobEv { u64 ns; u32 kind, line, a, b; };
constexpr u32 kJobEvs = 12u << 20;  // (288 MB; DMA events, kinds 11-14, fill ~1 M a second in the battles)
JobEv* g_jobev = nullptr;
std::atomic<u32> g_jobev_n{0};
std::atomic<s64> g_jobev_t0{0};
const char* jobtrace_file() { static const char* f = std::getenv("RFOM_HS_JOBTRACE"); return f && *f ? f : nullptr; }
}  // namespace
thread_local u32 t_job_claimed = 0;
thread_local u32 t_job_slot = 0;  // the job-list slot this worker last claimed in, + 1 (0: none yet); never reset
bool jobtrace_on() {
    static const bool on = [] {
        if (!jobtrace_file()) return false;
        g_jobev = new JobEv[kJobEvs];
        return true;
    }();
    return on && g_jobev_n.load(std::memory_order_relaxed) < kJobEvs;
}
void jobtrace(u32 kind, u32 line, u32 a, u32 b) {
    static const s64 start_ns = [] { const char* e = std::getenv("RFOM_HS_JOBTRACE_START"); return s64((e ? std::atof(e) : 0.0) * 1e9); }();
    const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    s64 t0 = g_jobev_t0.load(std::memory_order_relaxed);
    if (!t0) { s64 z = 0; g_jobev_t0.compare_exchange_strong(z, now); t0 = g_jobev_t0.load(); }
    if (now - t0 < start_ns) return;
    // RFOM_HS_JOBTRACE_SECS=<s> (default 20): the recording time; the ring is written when it is over or full
    static const s64 secs_ns = [] { const char* e = std::getenv("RFOM_HS_JOBTRACE_SECS"); return s64((e ? std::atof(e) : 20.0) * 1e9); }();
    const bool over = now - t0 - start_ns > secs_ns;
    const u32 i = over ? g_jobev_n.exchange(kJobEvs, std::memory_order_relaxed) : g_jobev_n.fetch_add(1, std::memory_order_relaxed);
    if (i >= kJobEvs) return;
    if (!over) g_jobev[i] = {u64(now), kind, line, a, b};
    const u32 n = over ? i : i + 1;
    if (over || i == kJobEvs - 1)
        if (FILE* f = std::fopen(jobtrace_file(), "wb")) {
            std::fwrite(g_jobev, sizeof(JobEv), n, f);  // (records still being written by other threads: zero ns, skipped)
            std::fclose(f);
            log(Log::Info, "RFOM_HS_JOBTRACE: %u events written to %s", n, jobtrace_file());
        }
}

// A write to [ea, ea + size): ends reservations on those lines (version) and wakes SPUs waiting
// for the loss of a reservation in that range.
void notify_reservation_waiters(u32 ea, u32 size) {
    if (size) {
        const u32 first = ea >> 7, last = (ea + size - 1) >> 7;
        for (u32 l = first; l <= last && l - first < kLineSlots; l++) g_line_version[l & (kLineSlots - 1)].fetch_add(1, std::memory_order_acq_rel);
    }
    if (!g_res_waiter_count.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(g_res_waiters_mutex);
    for (SPUContext* w : g_res_waiters)
        if (w->res_addr + 128 > ea && w->res_addr < ea + size) {
            std::lock_guard<std::mutex> l2(w->mbox_mutex);
            w->mbox_cv.notify_all();
        }
}

} // namespace rfom::spu

namespace rfom {
u32 reservation_version(u32 addr) { return spu::line_version(addr); }
void reservation_lock(u32 addr) {
    auto& l = spu::g_line_locks[spu::line_slot(addr)];
    // RFOM_PPU_LINE_SPIN=1 (opt-in, Killzone 2 2026-11-10): like LineLock, wait on a plain read for a while before
    // yielding. A holder keeps the line for a 128-byte copy or compare; a yield on a busy PC can cost the PPU thread a
    // millisecond (the main thread and Havok's PPU thread release the SPU tasks' locks and semaphores this way).
    static const ab::Switch spin = ab::make("RFOM_PPU_LINE_SPIN", false);
    u32 spins = 0;
    while (l.test_and_set(std::memory_order_acquire)) {
        if (spin.on() && spins++ < 256) {
            for (int k = 0; k < 8 && l.test(std::memory_order_relaxed); k++) _mm_pause();
            continue;
        }
        std::this_thread::yield();
    }
}
// (PPU stwcx./stdcx.: a store that happened ends SPU reservations on the line)
void reservation_unlock(u32 addr, bool written) {
    if (written) spu::g_line_version[spu::line_slot(addr)].fetch_add(1, std::memory_order_acq_rel);
    spu::line_seq_bump(spu::line_slot(addr));
    spu::g_line_locks[spu::line_slot(addr)].clear(std::memory_order_release);
    if (written) spu::notify_reservation_waiters(addr & ~127u, 128);
    spu::lw_note("ppu", 0, 'S', addr, 4, written);  // store-conditional (pc unknown here)
}
} // namespace rfom

namespace rfom::spu {

SPUContext::SPUContext() {
    ls = static_cast<u8*>(::operator new(kLsSize, std::align_val_t(128)));
    reset();
}
SPUContext::SPUContext(u8* external_ls) : owns_ls(false) {
    ls = external_ls;
    reset();
}
SPUContext::~SPUContext() {
    if (owns_ls) ::operator delete(ls, std::align_val_t(128));
    delete[] blk_epoch;
    delete[] blk_reloc;
    delete[] line_blocks;
    delete[] line_fails;
    delete[] reloc_cache;
    delete[] cand_cache;
}

void SPUContext::reset() {
    std::memset(gpr, 0, sizeof(gpr));
    std::memset(ls, 0, kLsSize);
    code_written(*this);
    pc = 0;
    mfc_lsa = mfc_eah = mfc_eal = mfc_size = mfc_tag = 0;
    tag_mask = tag_update = 0;
    tag_update_pending = false;
    stalled = {};
    stalled_more.clear();
    deferred_mfc.clear();
    list_stall_stat = 0;
    atomic_stat = 0;
    atomic_stat_valid = res_valid = false;
    event_mask = event_stat = 0;
    int_enabled = false;
    interrupts_taken = 0;
    dma_hold_until = 0;
    dec_value = 0;
    dec_start_tb = get_timebase();
    std::lock_guard<std::mutex> lk(mbox_mutex);
    in_mbox.clear();
    out_mbox_full = false;
    stop_request = false;
}

// RFOM_SPU_DUMP_MEM="ea:size[,ea:size]" (hex): guest memory written with SPU dumps, gsnap format
// (u32 ea, u32 size little-endian, bytes). Physics jobs: 400F0000:600000 = the frame allocator's
// arena, which still holds what a faulting job read while the PPU waits for it.
void write_dump_memory(const std::string& path) {
    const char* m = std::getenv("RFOM_SPU_DUMP_MEM");
    if (!m) return;
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    for (const char* p = m; *p;) {
        u32 ea = 0, size = 0;
        if (std::sscanf(p, "%x:%x", &ea, &size) == 2 && size && mem::is_committed(ea) && mem::is_committed(ea + size - 1))
            std::fwrite(&ea, 4, 1, f), std::fwrite(&size, 4, 1, f), std::fwrite(mem::base() + ea, 1, size, f);
        const char* q = std::strchr(p, ',');
        if (!q) break;
        p = q + 1;
    }
    std::fclose(f);
    log(Log::Info, "  guest memory %s -> %s", m, path.c_str());
}

// The moment a SPU goes wrong (fault, branch to LS 0): its LS + registers and RFOM_SPU_DUMP_MEM,
// before the game moves on (first 4 per run; RFOM_SPU_LS_DUMP names the directory).
void (*g_fault_extra)() = nullptr;
void dump_fault_now(const SPUContext& c, const char* why) {
    if (g_fault_extra) g_fault_extra();
    const char* dir = std::getenv("RFOM_SPU_LS_DUMP");
    if (!dir) return;
    static std::atomic<int> n{0};
    const int k = n++;
    if (k >= 4) return;
    const std::string stem = std::string(dir) + "/now" + std::to_string(k) + "_" + c.name;
    if (FILE* f = std::fopen((stem + ".bin").c_str(), "wb")) {
        std::fwrite(c.ls, 1, kLsSize, f);
        std::fwrite(c.gpr, 1, sizeof(c.gpr), f);
        std::fclose(f);
    }
    write_dump_memory(stem + "_mem.bin");
    log(Log::Info, "  %s: local store + registers -> %s.bin", why, stem.c_str());
}

std::mutex g_spus_mutex;
std::set<SPUContext*> g_spus;
void register_spu(SPUContext* c) { std::lock_guard<std::mutex> lk(g_spus_mutex); g_spus.insert(c); }
void unregister_spu(SPUContext* c) { std::lock_guard<std::mutex> lk(g_spus_mutex); g_spus.erase(c); }
// Every SPU's LS + registers as "<stem>_<name>.bin" (the SPUs keep running: a snapshot for
// reading code, not state). The profiler calls it at the end of a window when RFOM_SPU_LS_DUMP is set.
void dump_all_ls(const std::string& stem) {
    {  // (a missing RFOM_SPU_LS_DUMP folder made every dump fail silently: hs_fort_lsdump, 2026-11-02)
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(stem).parent_path(), ec);
    }
    std::lock_guard<std::mutex> lk(g_spus_mutex);
    for (SPUContext* c : g_spus) {
        const std::string path = stem + "_" + c->name + ".bin";
        if (FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(c->ls, 1, kLsSize, f);
            std::fwrite(c->gpr, 1, sizeof(c->gpr), f);
            std::fclose(f);
            log(Log::Info, "  %s: pc %05X, local store + registers -> %s", c->name.c_str(), c->pc, path.c_str());
        } else {
            log(Log::Warn, "  %s: cannot write the local store dump %s", c->name.c_str(), path.c_str());
        }
        // the DMA ring, oldest first, and each get's source as it is now (u32 ea, u32 size, bytes)
        if (FILE* t = std::fopen((stem + "_" + c->name + "_dma.txt").c_str(), "w")) {
            FILE* b = std::fopen((stem + "_" + c->name + "_dma.bin").c_str(), "wb");
            const u32 n = std::min<u32>(c->dma_n, 512);
            for (u32 k = c->dma_n - n; k != c->dma_n; k++) {
                const SPUContext::DmaRec& r = c->dma_ring[k % 512];
                std::fprintf(t, "%s pc %05X ls %05X ea %08X size %X\n", r.get ? "get" : "put", r.pc, r.lsa, r.ea, r.size);
                if (b && r.get && mem::is_committed(r.ea) && mem::is_committed(r.ea + r.size - 1)) {
                    std::fwrite(&r.ea, 4, 1, b);
                    std::fwrite(&r.size, 4, 1, b);
                    std::fwrite(mem::base() + r.ea, 1, r.size, b);
                }
            }
            if (b) std::fclose(b);
            std::fclose(t);
        }
    }
}
void force_interpreter_all() {
    std::lock_guard<std::mutex> lk(g_spus_mutex);
    for (SPUContext* c : g_spus) {
        c->force_interp.store(true);
        c->code_epoch++;  // (racy by design: the owning thread re-checks its blocks at the next start)
        log(Log::Warn, "spu %s: switched to the interpreter (pc %05X)", c->name.c_str(), c->pc);
    }
}
void dump_spus() {
    std::lock_guard<std::mutex> lk(g_spus_mutex);
    std::fprintf(stderr, "[dump] %zu SPUs:\n", g_spus.size());
    for (SPUContext* c : g_spus) {
        u32 pc = c->pc;
        std::fprintf(stderr, "  SPU %-12s pc=%05X [%s] $3=%08X events stat %X mask %X int %s (%llu taken), LS[0]=%08X, %llu insns\n",
                     c->name.c_str(), pc, disassemble(read_be32(c->ls + (pc & 0x3FFFC)), pc).c_str(), c->gpr[3].w[3],
                     c->event_stat, c->event_mask, c->int_enabled ? "on" : "off", (unsigned long long)c->interrupts_taken,
                     read_be32(c->ls), (unsigned long long)c->executed);
        {
            static const char* const kPhase[] = {"out", "update_events", "spin", "register", "mbox lock", "cv wait"};
            WaitDiag& wd = wait_diag(*c);
            const u32 ph = wd.phase.load();
            const u64 last = wd.last_lap_ms.load(), ago = last ? WaitDiag::now_ms() - last : 0;
            std::fprintf(stderr, "      event-wait laps %llu, step %s, last lap %llu ms ago, host thread %08X\n",
                         (unsigned long long)wd.laps.load(), ph < 6 ? kPhase[ph] : "?", (unsigned long long)ago, wd.thread_id.load());
            // Inside the wait and no lap for 100 ms: blocked in the runtime (a lap takes ~50 us). Where?
            if (ph != WaitDiag::Out && ago > 100) print_host_stack(wd.thread.load(), "        ");
            std::fprintf(stderr, "      srr0 %05X, list stall stat %X, stalled list %s (tag %u, %u elements left)\n", c->srr0,
                         c->list_stall_stat, c->stalled.active ? "yes" : "none", c->stalled.tag, c->stalled.remaining);
            // The last event-channel operations, oldest first (ev_note: R read, A ack, M mask, N list stalled,
            // S stall status read, K stall ack, I interrupt taken).
            const u32 n = wd.ev_n.load();
            if (n) {
                std::fprintf(stderr, "      event ops (oldest first: ms ago, op, value, pc, srr0, stat, mask, stall stat, int):\n");
                const u64 now = WaitDiag::now_ms();
                for (u32 k = n > 32 ? n - 32 : 0; k < n; k++) {
                    const WaitDiag::EvOp& e = wd.ev[k % 32];
                    std::fprintf(stderr, "        %6llu %c %08X pc %05X srr0 %05X stat %X mask %X stall %X int %s\n",
                                 (unsigned long long)(now - e.t_ms), e.op, e.val, e.pc, e.srr0, e.stat, e.mask, e.stall, e.ie ? "on" : "off");
                }
            }
        }
        if (c->res_valid) {
            std::fprintf(stderr, "      reservation on line %08X (%s since getllar), tag mask %X, in-mbox %zu, out-mbox %s\n",
                         c->res_addr, reservation_lost(*c) ? "changed" : "unchanged",
                         c->tag_mask, c->in_mbox.size(), c->out_mbox_full ? "full" : "empty");
            std::fprintf(stderr, "      line now:");  // (the words a waiting job expects someone to change)
            for (u32 k = 0; k < 32; k++)
                std::fprintf(stderr, "%s%08X", k == 0 ? " " : k % 8 ? " " : "\n                ", read_be32(mem::base() + c->res_addr + k * 4));
            std::fprintf(stderr, "\n");
        } else
            std::fprintf(stderr, "      no reservation, tag mask %X, in-mbox %zu, out-mbox %s\n", c->tag_mask, c->in_mbox.size(),
                         c->out_mbox_full ? "full" : "empty");
    }
    // Where each SPU spends its time: ~2,000 pc samples over ~200 ms (a job looping forever shows
    // up as a handful of addresses).
    {
        std::vector<SPUContext*> spus(g_spus.begin(), g_spus.end());
        std::vector<std::vector<u32>> samples(spus.size());
        for (int k = 0; k < 2000; k++) {
            for (size_t i = 0; i < spus.size(); i++) samples[i].push_back(spus[i]->pc & 0x3FFFC);
            auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(100);
            while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
        }
        for (size_t i = 0; i < spus.size(); i++) {
            std::vector<u32>& s = samples[i];
            std::sort(s.begin(), s.end());
            std::vector<std::pair<u32, u32>> hist;  // count, pc
            for (size_t a = 0; a < s.size();) {
                size_t b = a;
                while (b < s.size() && s[b] == s[a]) b++;
                hist.push_back({u32(b - a), s[a]});
                a = b;
            }
            std::sort(hist.rbegin(), hist.rend());
            std::fprintf(stderr, "  SPU %-12s pc samples (%zu distinct):", spus[i]->name.c_str(), hist.size());
            for (size_t k = 0; k < hist.size() && k < 16; k++) std::fprintf(stderr, " %05X:%u", hist[k].second, hist[k].first);
            std::fprintf(stderr, "\n");
        }
        // RFOM_SPU_LS_DUMP=<dir under gamedata>: each SPU's local store (256 KB) followed by its 128
        // registers (16 bytes each, w[3] first as stored) -> <dir>/ls_<name>_<n>.bin. Game code: gamedata only.
        if (const char* dir = std::getenv("RFOM_SPU_LS_DUMP")) {
            static int dumps = 0;
            int n = dumps++;
            for (SPUContext* c : spus) {
                std::string path = std::string(dir) + "/ls_" + c->name + "_" + std::to_string(n) + ".bin";
                if (FILE* f = std::fopen(path.c_str(), "wb")) {
                    std::fwrite(c->ls, 1, kLsSize, f);
                    std::fwrite(c->gpr, 1, sizeof(c->gpr), f);
                    std::fclose(f);
                    std::fprintf(stderr, "  wrote %s (pc %05X)\n", path.c_str(), c->pc);
                }
            }
            write_dump_memory(std::string(dir) + "/mem_" + std::to_string(n) + ".bin");
        }
    }
    dump_line_watch();
}

// RFOM_LINE_WATCH history, oldest first: the first entry's snapshot in full, then per entry the
// 32-bit words that changed since the previous one.
void dump_line_watch() {
    if (g_lw_ranges.empty()) return;
    static const u64 want = std::getenv("RFOM_LINE_WATCH_DUMP") ? std::strtoull(std::getenv("RFOM_LINE_WATCH_DUMP"), nullptr, 0) : 400;
    const u64 count = g_lw_count.load(), n = std::min<u64>({count, kLwEntries - 16, want});
    std::fprintf(stderr, "[dump] line watch: last %llu of %llu accesses (time in thousands of TSC ticks before the last)\n",
                 (unsigned long long)n, (unsigned long long)count);
    const LwEntry* prev = nullptr;
    const u64 t_end = n ? g_lw[(count - 1) % kLwEntries].tsc : 0;
    for (u64 k = count - n; k < count; k++) {
        const LwEntry& e = g_lw[k % kLwEntries];
        const char* name = e.cmd == 0x40 ? "get" : e.cmd == 0x20 ? "put" : e.cmd == 0xD0 ? "getllar" : e.cmd == 0xB4 ? "putllc"
                         : e.cmd == 'S' ? "stcx" : "putlluc";
        std::fprintf(stderr, "  %10.1f %-6s pc %05X %-7s %08X/%X%s\n", -double(s64(t_end - e.tsc)) / 1000.0, e.who ? e.who : "?", e.pc, name,
                     e.ea, e.size, e.ok ? "" : " FAILED");
        for (u32 r = 0; r < g_lw_ranges.size(); r++) {
            std::string line;
            for (u32 w = 0; w < kLwSnap; w += 4) {
                const u32 v = read_be32(e.snap + r * kLwSnap + w);
                if (prev && read_be32(prev->snap + r * kLwSnap + w) == v) continue;
                char s[40];
                if (prev) std::snprintf(s, sizeof s, " +%X:%08X->%08X", w, read_be32(prev->snap + r * kLwSnap + w), v);
                else std::snprintf(s, sizeof s, " +%X:%08X", w, v);
                line += s;
            }
            if (!line.empty()) std::fprintf(stderr, "      %08X%s\n", g_lw_ranges[r].ea, line.c_str());
        }
        prev = &e;
    }
}

void set_dma_watch(u32 addr, u32 size, const char* label) {
    std::lock_guard<std::mutex> lk(g_watch_mutex);
    g_watch_label = label;
    g_watch_seen.clear();
    g_watch_addr = addr;
    g_watch_size = size;
}

// A SPU program spinning on the decrementer (R2's raw SPU 0 polls it between short loop bodies
// and took 0.8 of a core in the front end, profile 2026-10-26): after 64 reads with no other
// channel operation in between, each further read sleeps 50 us — a wait for a deadline stays a
// wait for that deadline, only sampled less often.
thread_local u32 t_dec_reads = 0;
// (the channel-count poll throttle below: declared here so channel writes can reset it)
thread_local u32 t_poll_empty = 0;
thread_local std::chrono::steady_clock::time_point t_poll_since;

// RFOM_SPU_WAIT_STATS=1 (diagnostic, 2026-11-04): where an SPU thread's wall time goes inside SPU code, every
// 10 s per thread: decrementer-poll sleeps, channel-count sleeps, event-count polls that waited and blocking
// SPU_RdEventStat reads (count, total ms, the last pc): which waits inside jobs hold Heavenly Sword's battle job chains.
enum WaitKind { WDec, WCount, WPoll, WEvent, WKinds };
struct WaitStats {
    u64 n[WKinds]{}, ns[WKinds]{};
    u32 pc[WKinds]{};
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
};
thread_local WaitStats t_ws;
bool wait_stats_on() { static const bool v = [] { const char* e = std::getenv("RFOM_SPU_WAIT_STATS"); return e && *e == '1'; }(); return v; }
void wait_note(SPUContext& c, WaitKind k, std::chrono::steady_clock::time_point t0) {
    const auto now = std::chrono::steady_clock::now();
    WaitStats& w = t_ws;
    w.n[k]++;
    w.ns[k] += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(now - t0).count());
    w.pc[k] = c.pc;
    if (now - w.since < std::chrono::seconds(10)) return;
    const double s = std::chrono::duration<double>(now - w.since).count();
    log(Log::Info, "spu wait %s (%.1f s): dec sleeps %llu (%.0f ms, pc %05X), count sleeps %llu (%.0f ms, pc %05X), event polls %llu (%.0f ms, pc %05X), event waits %llu (%.0f ms, pc %05X)",
        c.name.c_str(), s, (unsigned long long)w.n[WDec], w.ns[WDec] / 1e6, w.pc[WDec], (unsigned long long)w.n[WCount], w.ns[WCount] / 1e6, w.pc[WCount],
        (unsigned long long)w.n[WPoll], w.ns[WPoll] / 1e6, w.pc[WPoll], (unsigned long long)w.n[WEvent], w.ns[WEvent] / 1e6, w.pc[WEvent]);
    w = WaitStats{};
}

u32 read_channel_impl(SPUContext& c, u32 ch) {
    if (ch != SPU_RdDec) t_dec_reads = 0;
    else if (++t_dec_reads > 64) {
        const auto t0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::microseconds(50));
        if (RFOM_UNLIKELY(wait_stats_on())) wait_note(c, WDec, t0);
    }
    switch (ch) {
    case SPU_RdEventStat: {
        // Waiting for an event. A lost reservation (another processor wrote the reserved line)
        // is the common one: the collision SPUs wait on a shared work line. A timed condition
        // wait lasts ~1 ms on Windows, which made every such hand-off cost 1-3 ms, so writers
        // of a reserved line wake the waiter (notify_reservation_waiters), and plain PPU stores,
        // which cannot be seen, are caught by polling for the first 200 us.
        const auto t0 = std::chrono::steady_clock::now();
        bool registered = false;
        WaitDiag& wd = wait_diag(c);
        wd.bind_current_thread();
        for (;;) {
            wd.laps.fetch_add(1, std::memory_order_relaxed);
            wd.last_lap_ms.store(WaitDiag::now_ms(), std::memory_order_relaxed);
            wd.phase.store(WaitDiag::Events, std::memory_order_relaxed);
            update_events(c);
            if (u32 s = c.event_stat & c.event_mask) {
                if (registered) unregister_reservation_waiter(c);
                wd.phase.store(WaitDiag::Out, std::memory_order_relaxed);
                ev_note(c, 'R', s);
                if (RFOM_UNLIKELY(wait_stats_on())) wait_note(c, WEvent, t0);
                return s;
            }
            if (c.stop_request.load(std::memory_order_relaxed)) {
                if (registered) unregister_reservation_waiter(c);
                wd.phase.store(WaitDiag::Out, std::memory_order_relaxed);
                throw Exit::Requested;
            }
            if (!c.event_mask) fault(c, "SPU_RdEventStat with an empty event mask would block forever");
            if (std::chrono::steady_clock::now() - t0 < std::chrono::microseconds(poll_spin_us())) {
                wd.phase.store(WaitDiag::Spin, std::memory_order_relaxed);
                std::this_thread::yield();
                continue;
            }
            wd.phase.store(WaitDiag::Register, std::memory_order_relaxed);
            if (c.res_valid && !registered) { register_reservation_waiter(c); registered = true; }
            wd.phase.store(WaitDiag::Lock, std::memory_order_relaxed);
            std::unique_lock<std::mutex> lk(c.mbox_mutex);
            if (c.res_valid && reservation_lost(c)) continue;  // written meanwhile
            wd.phase.store(WaitDiag::Wait, std::memory_order_relaxed);
            c.mbox_cv.wait_for(lk, std::chrono::microseconds(50));
        }
    }
    case SPU_RdEventMask: return c.event_mask;
    case SPU_RdDec: return current_decrementer(c);
    case SPU_RdMachStat: return c.int_enabled ? 1 : 0;  // bit 0 IE, bit 1 isolation (never): R2's job DMA helpers assert IE
    case SPU_RdSRR0: return c.srr0;
    case MFC_RdTagStat: {
        if (!c.tag_update_pending && c.tag_update != 0) fault(c, "MFC_RdTagStat without a tag status update request");
        c.tag_update_pending = false;
        c.event_stat &= ~EV_TG;
        u32 s = tag_status(c);
        if (c.tag_update == 2 && s != c.tag_mask)
            fault(c, "MFC_RdTagStat (all) would block on stalled list tag %u", c.stalled.tag);
        return s;
    }
    case MFC_RdListStallStat: {
        if (!c.list_stall_stat) fault(c, "MFC_RdListStallStat with no stalled list would block forever");
        u32 s = c.list_stall_stat;
        c.list_stall_stat = 0;
        ev_note(c, 'S', s);
        return s;
    }
    case MFC_RdAtomicStat: {
        if (!c.atomic_stat_valid) fault(c, "MFC_RdAtomicStat without a completed atomic command");
        c.atomic_stat_valid = false;
        return c.atomic_stat;
    }
    case SPU_RdInMbox: {
        std::unique_lock<std::mutex> lk(c.mbox_mutex);
        block(c, lk, [&] { return !c.in_mbox.empty(); });
        u32 v = c.in_mbox.front();
        c.in_mbox.pop_front();
        c.mbox_cv.notify_all();
        return v;
    }
    case SPU_RdSigNotify1: case SPU_RdSigNotify2: {
        // R3's igPm policy module reads its SPU index from SNR1 at entry, written by the PPU with
        // sys_spu_thread_write_snr, possibly after the SPU got there first.
        const u32 n = ch == SPU_RdSigNotify1 ? 0 : 1;
        std::unique_lock<std::mutex> lk(c.mbox_mutex);
        block(c, lk, [&] { return c.snr_valid[n]; });
        c.snr_valid[n] = false;
        return c.snr[n];
    }
    default:
        fault(c, "read from unknown channel %u", ch);
    }
}

void write_channel_impl(SPUContext& c, u32 ch, u32 v) {
    t_dec_reads = 0;
    // A channel write between two polls means the program is doing work, not spinning: Heavenly Sword's Havok
    // collide job polls `rchcnt ch0` / `rchcnt ch29` (always empty) a dozen times in each block allocation, between
    // DMAs and atomics; the count never reset, every poll slept ~1 ms and each allocation took ~16 ms (fort at
    // ~5 fps, the main thread waiting for physics, 2026-11-03).
    t_poll_empty = 0;
    switch (ch) {
    case SPU_WrEventMask: c.event_mask = v; ev_note(c, 'M', v); return;
    case SPU_WrEventAck: ev_note(c, 'A', v); c.event_stat &= ~v; return;
    case SPU_WrDec: c.dec_value = v; c.dec_start_tb = get_timebase(); c.event_stat &= ~EV_TM; return;
    case SPU_WrSRR0: c.srr0 = v; return;
    case MFC_LSA: c.mfc_lsa = v; return;
    case MFC_EAH: c.mfc_eah = v; return;
    case MFC_EAL: c.mfc_eal = v; return;
    case MFC_Size: c.mfc_size = v & 0xFFFF; return;
    case MFC_TagID: c.mfc_tag = v & 0x1F; return;
    case MFC_Cmd: execute_mfc(c, v); return;
    case MFC_WrTagMask: c.tag_mask = v; return;
    case MFC_WrTagUpdate:
        if (v > 2) fault(c, "invalid MFC_WrTagUpdate value %u", v);
        c.tag_update = v;
        c.tag_update_pending = true;
        return;
    case MFC_WrListStallAck: {
        u32 tag = v & 0x1F;
        ev_note(c, 'K', tag);
        // the oldest stalled list of the tag goes on
        SPUContext::StalledList s{};
        if (c.stalled.active && c.stalled.tag == tag) {
            s = c.stalled;
            c.stalled = {};
            if (!c.stalled_more.empty()) {  // (the next stalled list moves up)
                c.stalled = c.stalled_more.front();
                c.stalled_more.erase(c.stalled_more.begin());
            }
        } else {
            for (size_t k = 0; k < c.stalled_more.size(); k++)
                if (c.stalled_more[k].tag == tag) {
                    s = c.stalled_more[k];
                    c.stalled_more.erase(c.stalled_more.begin() + std::ptrdiff_t(k));
                    break;
                }
        }
        if (s.active) run_list(c, s.get, s.tag, s.lsa, s.list, s.remaining, s.eah);
        // then the fenced / barriered commands that waited for the tag, in order, while it has no stalled list
        for (size_t k = 0; k < c.deferred_mfc.size() && !tag_has_stalled_list(c, tag);) {
            if (c.deferred_mfc[k].tag != tag) { k++; continue; }
            const SPUContext::DeferredMfc d = c.deferred_mfc[k];
            c.deferred_mfc.erase(c.deferred_mfc.begin() + std::ptrdiff_t(k));
            const u32 lsa0 = c.mfc_lsa, eal0 = c.mfc_eal, size0 = c.mfc_size, eah0 = c.mfc_eah, tag0 = c.mfc_tag;
            c.mfc_lsa = d.lsa, c.mfc_eal = d.eal, c.mfc_size = d.size, c.mfc_eah = d.eah, c.mfc_tag = d.tag;
            execute_mfc(c, d.cmd);
            c.mfc_lsa = lsa0, c.mfc_eal = eal0, c.mfc_size = size0, c.mfc_eah = eah0, c.mfc_tag = tag0;
        }
        return;
    }
    case SPU_WrOutMbox: {
        std::unique_lock<std::mutex> lk(c.mbox_mutex);
        block(c, lk, [&] { return !c.out_mbox_full; });
        c.out_mbox = v;
        c.out_mbox_full = true;
        c.mbox_cv.notify_all();
        return;
    }
    case SPU_WrOutIntrMbox:
        if (!c.host) fault(c, "SPU_WrOutIntrMbox (%08X) without a host", v);
        c.host->on_out_intr_mbox(c, v);
        return;
    // Performance-monitor channels (CBEA): 69 SPU_Set_Bkmk_Tag (a bookmark for the trace unit), 70 / 71
    // SPU_PM_Start_Ev / SPU_PM_Stop_Ev. No effect on execution; Heavenly Sword's SPURS policy module
    // writes bookmarks once it has patched its trace calls in (hs_boot08, four SPUs faulted on ch 69).
    case 69: case 70: case 71:
        return;
    default:
        fault(c, "write of %08X to unknown channel %u", v, ch);
    }
}

// A program busy-polling a channel count (rchcnt on an empty mailbox / no pending event) is the
// other spin: after 64 consecutive "nothing yet" answers (no channel write in between) each further one sleeps 50 us.
u32 poll_result(SPUContext& c, u32 v) {
    if (v) t_poll_empty = 0;
    else if (++t_poll_empty > 64) {
        const auto t0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::microseconds(50));
        if (RFOM_UNLIKELY(wait_stats_on())) wait_note(c, WCount, t0);
    }
    return v;
}

// Event-count polls wait like the blocking read: Heavenly Sword's job manager polls `rchcnt ch0` for the loss
// of its work-line reservation (LS 1C43C), and the 50 us sleep is a whole-millisecond Sleep on Windows, a
// millisecond per job hand-off (main thread waiting on physics jobs ~45 % of a 60 fps frame, 2026-11-03).
// After 64 empty polls the SPU registers as a reservation waiter and waits on its condition variable, which
// a writer of the line (or a mailbox / signal write) ends at once. RFOM_SPU_POLL_WAIT=0: the sleep as before.
u32 event_poll(SPUContext& c) {
    update_events(c);
    if (c.event_stat & c.event_mask) { t_poll_empty = 0; return 1; }
    static const bool wait_on = [] { const char* e = std::getenv("RFOM_SPU_POLL_WAIT"); return !(e && *e == '0'); }();
    if (++t_poll_empty <= 64) {
        if (t_poll_empty == 1) t_poll_since = std::chrono::steady_clock::now();
        return 0;
    }
    // (RFOM_SPU_POLL_SPIN_US: keep yielding that long before the timed wait, which lasts ~1 ms on Windows unless
    // a writer ends it; plain PPU stores to the line do not)
    if (std::chrono::steady_clock::now() - t_poll_since < std::chrono::microseconds(poll_spin_us())) {
        std::this_thread::yield();
        return 0;
    }
    const auto t0 = std::chrono::steady_clock::now();
    if (!wait_on) {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
        if (RFOM_UNLIKELY(wait_stats_on())) wait_note(c, WPoll, t0);
        return 0;
    }
    const bool reg = c.res_valid;
    if (reg) register_reservation_waiter(c);
    {
        std::unique_lock<std::mutex> lk(c.mbox_mutex);
        if (!(c.res_valid && reservation_lost(c)) && c.in_mbox.empty() && !c.snr_valid[0] && !c.snr_valid[1])
            c.mbox_cv.wait_for(lk, std::chrono::microseconds(50));
    }
    if (reg) unregister_reservation_waiter(c);
    if (RFOM_UNLIKELY(wait_stats_on())) wait_note(c, WPoll, t0);
    return 0;
}

u32 channel_count_impl(SPUContext& c, u32 ch) {
    switch (ch) {
    case SPU_RdEventStat: return event_poll(c);
    case MFC_WrTagUpdate: return 1;
    case MFC_RdTagStat: return poll_result(c, c.tag_update_pending ? 1 : 0);
    case MFC_RdListStallStat: return c.list_stall_stat ? 1 : 0;
    case MFC_RdAtomicStat: return c.atomic_stat_valid ? 1 : 0;
    case MFC_Cmd: return 16;  // queue always empty
    case SPU_WrOutMbox: { std::lock_guard<std::mutex> lk(c.mbox_mutex); return poll_result(c, c.out_mbox_full ? 0 : 1); }
    case SPU_RdInMbox: { std::lock_guard<std::mutex> lk(c.mbox_mutex); return poll_result(c, u32(c.in_mbox.size())); }
    case SPU_RdSigNotify1: { std::lock_guard<std::mutex> lk(c.mbox_mutex); return poll_result(c, c.snr_valid[0] ? 1 : 0); }
    case SPU_RdSigNotify2: { std::lock_guard<std::mutex> lk(c.mbox_mutex); return poll_result(c, c.snr_valid[1] ? 1 : 0); }
    case SPU_WrOutIntrMbox: return 1;
    case SPU_WrEventMask: case SPU_WrEventAck: case SPU_WrDec: case SPU_RdDec: case SPU_RdEventMask:
    case MFC_LSA: case MFC_EAH: case MFC_EAL: case MFC_Size: case MFC_TagID: case MFC_WrTagMask:
    case MFC_WrListStallAck:
    case 69: case 70: case 71:  // performance-monitor channels (write_channel_impl)
        return 1;
    default:
        fault(c, "channel count of unknown channel %u", ch);
    }
}

// --- lockstep record / replay (RFOM_SPU_LOCKSTEP) --------------------------------------------
thread_local LockstepLog* t_lockstep_rec = nullptr;
thread_local LockstepLog* t_lockstep_play = nullptr;
thread_local u64 t_lockstep_stop_at = 0;
thread_local bool t_lockstep_replay_stop = false;

void lockstep_note_ls(SPUContext& c, u32 lsa, u32 size) {
    u32 a = lsa & kLsMask;
    if (a + size > kLsSize) size = kLsSize - a;
    LockstepLog::Op op{'D', 0, 0, a, std::vector<u8>(c.ls + a, c.ls + a + size)};
    t_lockstep_rec->ops.push_back(std::move(op));
}

namespace {
// The next recorded operation must be `kind` on `ch` (and, for writes, carry `value`); returns
// its result and applies the LS bytes that followed it. A mismatch marks the replay diverged.
u32 lockstep_replay(SPUContext& c, char kind, u32 ch, u32 value) {
    LockstepLog& l = *t_lockstep_play;
    if (l.diverged) return 0;
    if (l.pos >= l.ops.size() || l.ops[l.pos].kind != kind || l.ops[l.pos].ch != ch || (kind == 'W' && l.ops[l.pos].value != value)) {
        char b[160];
        if (l.pos >= l.ops.size()) std::snprintf(b, sizeof b, "interpreter did %c ch%u (%08X) at pc %05X after the recorded %zu channel ops", kind, ch, value, c.pc, l.ops.size());
        else std::snprintf(b, sizeof b, "op %zu: interpreter %c ch%u %08X at pc %05X, compiled %c ch%u %08X", l.pos, kind, ch, value, c.pc,
                           l.ops[l.pos].kind, l.ops[l.pos].ch, l.ops[l.pos].value);
        l.why = b;
        l.diverged = true;
        return 0;
    }
    const u32 r = l.ops[l.pos++].value;
    while (l.pos < l.ops.size() && l.ops[l.pos].kind == 'D') {
        const LockstepLog::Op& d = l.ops[l.pos++];
        std::memcpy(c.ls + d.addr, d.bytes.data(), d.bytes.size());
    }
    return r;
}
size_t lockstep_push(char kind, u32 ch, u32 value) {
    t_lockstep_rec->ops.push_back({kind, ch, value, 0, {}});
    return t_lockstep_rec->ops.size() - 1;
}
} // namespace

u32 read_channel(SPUContext& c, u32 ch) {
    if (RFOM_UNLIKELY(t_lockstep_play != nullptr)) return lockstep_replay(c, 'R', ch, 0);
    if (RFOM_UNLIKELY(t_lockstep_rec != nullptr)) {
        size_t i = lockstep_push('R', ch, 0);
        u32 v = read_channel_impl(c, ch);
        t_lockstep_rec->ops[i].value = v;
        return v;
    }
    return read_channel_impl(c, ch);
}
void write_channel(SPUContext& c, u32 ch, u32 v) {
    if (RFOM_UNLIKELY(t_lockstep_play != nullptr)) { lockstep_replay(c, 'W', ch, v); return; }
    if (RFOM_UNLIKELY(t_lockstep_rec != nullptr)) lockstep_push('W', ch, v);
    write_channel_impl(c, ch, v);
}
u32 channel_count(SPUContext& c, u32 ch) {
    if (RFOM_UNLIKELY(t_lockstep_play != nullptr)) return lockstep_replay(c, 'C', ch, 0);
    if (RFOM_UNLIKELY(t_lockstep_rec != nullptr)) {
        size_t i = lockstep_push('C', ch, 0);
        u32 v = channel_count_impl(c, ch);
        t_lockstep_rec->ops[i].value = v;
        return v;
    }
    return channel_count_impl(c, ch);
}

void push_in_mbox(SPUContext& c, u32 v) {
    std::unique_lock<std::mutex> lk(c.mbox_mutex);
    c.mbox_cv.wait(lk, [&] { return c.in_mbox.size() < 4; });
    c.in_mbox.push_back(v);
    c.mbox_cv.notify_all();
}

bool pop_out_mbox(SPUContext& c, u32& v) {
    std::lock_guard<std::mutex> lk(c.mbox_mutex);
    if (!c.out_mbox_full) return false;
    v = c.out_mbox;
    c.out_mbox_full = false;
    c.mbox_cv.notify_all();
    return true;
}

void write_in_mbox_mmio(SPUContext& c, u32 v) {
    std::lock_guard<std::mutex> lk(c.mbox_mutex);
    if (c.in_mbox.size() >= 4) c.in_mbox.back() = v;
    else c.in_mbox.push_back(v);
    c.mbox_cv.notify_all();
}

void write_snr(SPUContext& c, u32 n, u32 v) {
    std::lock_guard<std::mutex> lk(c.mbox_mutex);
    c.snr[n & 1] = v;
    c.snr_valid[n & 1] = true;
    c.mbox_cv.notify_all();
}

u32 mbox_status(SPUContext& c) {
    std::lock_guard<std::mutex> lk(c.mbox_mutex);
    return (c.out_mbox_full ? 1u : 0u) | (u32(4 - c.in_mbox.size()) << 8);
}

bool proxy_command(SPUContext& c, u32 cmd, u32 lsa, u32 eah, u32 ea, u32 size, std::string& err) {
    char msg[160];
    auto fail = [&](const char* what) {
        std::snprintf(msg, sizeof msg, "%s (cmd %02X, LSA %05X, EA %08X, size 0x%X)", what, cmd, lsa, ea, size);
        err = msg;
        return false;
    };
    const bool get = cmd == 0x40 || cmd == 0x41 || cmd == 0x42;
    const bool put = cmd == 0x20 || cmd == 0x21 || cmd == 0x22 || cmd == 0x30 || cmd == 0x31 || cmd == 0x32;
    if (cmd == 0xC0 || cmd == 0xC8 || cmd == 0xCC) { std::atomic_thread_fence(std::memory_order_seq_cst); return true; }
    if (!get && !put) return fail("command not supported by the MFC proxy queue");
    if (eah) return fail("64-bit effective address");
    if (size > 0x4000) return fail("DMA size exceeds 16 KB");
    if (!size) return true;
    if ((lsa & 15) != (ea & 15) || (size >= 16 && (size & 15)))
        if (!(size == 1 || size == 2 || size == 4 || size == 8) || (lsa & (size - 1)) || (ea & (size - 1)))
            return fail("misaligned DMA");
    u32 l = lsa & kLsMask;
    if (l + size > kLsSize) return fail("DMA beyond local store");
    if (!mem::is_committed(ea) || !mem::is_committed(ea + size - 1)) return fail("DMA to unmapped guest memory");
    u8* g = mem::base() + ea;
    if (get) {
        std::atomic_thread_fence(std::memory_order_acquire);
        std::memmove(c.ls + l, g, size);
        ls_written(c, l, size);
        if (RFOM_UNLIKELY(survey_enabled())) survey_dma(c, ea, l, size);
    } else {
        std::memmove(g, c.ls + l, size);
        std::atomic_thread_fence(std::memory_order_release);
    }
    return true;
}

// --- Disassembly ------------------------------------------------------------------------------
std::string disassemble(u32 i, u32 pc) {
    Op op = decode(i);
    const OpInfo& o = kOpInfo[u32(op)];
    char b[96];
    auto rel = [&](s32 off) { return (pc + (u32(off) << 2)) & 0x3FFFC; };
    switch (op) {
    case Op::invalid: std::snprintf(b, sizeof b, ".long 0x%08X", i); break;
    case Op::stop: std::snprintf(b, sizeof b, "stop 0x%X", i & 0x3FFF); break;
    case Op::lnop: case Op::nop: case Op::sync: case Op::dsync: case Op::stopd: std::snprintf(b, sizeof b, "%s", o.name); break;
    case Op::rdch: case Op::rchcnt: std::snprintf(b, sizeof b, "%s $%u, ch%u", o.name, rt(i), ra(i)); break;
    case Op::wrch: std::snprintf(b, sizeof b, "wrch ch%u, $%u", ra(i), rt(i)); break;
    case Op::bi: case Op::iret: std::snprintf(b, sizeof b, "%s $%u", o.name, ra(i)); break;
    case Op::br: std::snprintf(b, sizeof b, "br 0x%05X", rel(i16(i))); break;
    case Op::bra: std::snprintf(b, sizeof b, "bra 0x%05X", (u32(i16(i)) << 2) & 0x3FFFC); break;
    case Op::brsl: case Op::brz: case Op::brnz: case Op::brhz: case Op::brhnz:
        std::snprintf(b, sizeof b, "%s $%u, 0x%05X", o.name, rt(i), rel(i16(i)));
        break;
    case Op::brasl: std::snprintf(b, sizeof b, "brasl $%u, 0x%05X", rt(i), (u32(i16(i)) << 2) & 0x3FFFC); break;
    case Op::lqa: case Op::stqa: std::snprintf(b, sizeof b, "%s $%u, 0x%05X", o.name, rt(i), (u32(i16(i)) << 2) & 0x3FFFC); break;
    case Op::lqr: case Op::stqr: std::snprintf(b, sizeof b, "%s $%u, 0x%05X", o.name, rt(i), rel(i16(i))); break;
    case Op::lqd: case Op::stqd: std::snprintf(b, sizeof b, "%s $%u, %d($%u)", o.name, rt(i), i10(i) * 16, ra(i)); break;
    default:
        switch (o.form) {
        case Form::RR: std::snprintf(b, sizeof b, "%s $%u, $%u, $%u", o.name, rt(i), ra(i), rb(i)); break;
        case Form::RRR: std::snprintf(b, sizeof b, "%s $%u, $%u, $%u, $%u", o.name, rrr_rt(i), ra(i), rb(i), rrr_rc(i)); break;
        case Form::RI7: std::snprintf(b, sizeof b, "%s $%u, $%u, %d", o.name, rt(i), ra(i), i7(i)); break;
        case Form::RI8: std::snprintf(b, sizeof b, "%s $%u, $%u, %u", o.name, rt(i), ra(i), i8(i)); break;
        case Form::RI10: std::snprintf(b, sizeof b, "%s $%u, $%u, %d", o.name, rt(i), ra(i), i10(i)); break;
        case Form::RI16: std::snprintf(b, sizeof b, "%s $%u, 0x%04X", o.name, rt(i), u16f(i)); break;
        case Form::RI18: std::snprintf(b, sizeof b, "%s $%u, 0x%05X", o.name, rt(i), i18(i)); break;
        }
    }
    return b;
}

} // namespace rfom::spu

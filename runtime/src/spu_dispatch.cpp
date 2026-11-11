// SPU execution: recompiled code where it matches the LS, the interpreter elsewhere
// (docs/SPU_PLAN.md §7). Compiled functions come from rfom-spurecomp (spu_recomp.hpp).
//
// The unit of trust is a block (label to the next label): compiled code checks
// blk_epoch[id] == code_epoch at every block start. Verifying a block compares its instruction
// words with the LS (masked words under their mask) and marks the 128-byte lines they occupy;
// any write into a marked line (DMA, SPU store, host copy) bumps the epoch, so blocks are
// re-verified lazily. A failed verification is cached as ~code_epoch.
#include <rfom/spu_recomp.hpp>
#include <rfom/spu_isa.hpp>
#include <rfom/runtime.hpp>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace rfom::spu {

void lockstep_log_stats();  // below

namespace {

constexpr u32 kSpuCsr = 0x1F80 | 0x6000 | 0x8000 | 0x0040;  // as the interpreter: RZ, FTZ, DAZ

struct Candidate {
    u32 fn, block;
    // The entry's first two words as the verification sees them (key_word), so find can skip
    // candidates whose code is not what LS holds without touching their block state; keys: 0 none
    // (always verified), 1 the first word, 2 both.
    u32 k0 = 0, k1 = 0, keys = 0;
};
const CompiledSet* g_set = nullptr;
std::vector<u32> g_first;  // per LS word: candidates are g_cands[g_first[w] .. g_first[w + 1])
std::vector<Candidate> g_cands;
// Misses already reported, by LS address and the block's first 16 bytes (jobs load different code at the
// same LS addresses; keyed by address only, a second unsurveyed job there went unreported). Hashed into
// 2^21 bits: a collision only drops a report.
constexpr u32 kMissBits = 1u << 21;
std::atomic<u64> g_missed[kMissBits / 64];
std::atomic<u32> g_miss_logs{0};

bool g_use_by_default = false;

bool env_is(const char* name, char v) {
    const char* e = std::getenv(name);
    return e && *e == v;
}

bool interp_forced() {
    static const bool v = env_is("RFOM_SPU_INTERP", '1') || env_is("RFOM_SPU_RECOMPILED", '0') ||
                          (!g_use_by_default && !env_is("RFOM_SPU_RECOMPILED", '1'));
    return v;
}

// RFOM_SPU_PC_SNAP (spu.hpp)
struct PcSnap { u32 pc = ~0u, word = 0; };
const PcSnap g_pc_snap = [] {
    PcSnap s;
    if (const char* e = std::getenv("RFOM_SPU_PC_SNAP")) std::sscanf(e, "%x:%x", &s.pc, &s.word);
    return s;
}();
std::mutex g_snap_mutex;
std::unordered_map<std::string, std::vector<u8>> g_snaps;  // SPU name -> LS + registers
void take_pc_snapshot(SPUContext& c) {
    std::lock_guard<std::mutex> lk(g_snap_mutex);
    std::vector<u8>& v = g_snaps[c.name];
    v.resize(kLsSize + sizeof c.gpr);
    std::memcpy(v.data(), c.ls, kLsSize);
    std::memcpy(v.data() + kLsSize, c.gpr, sizeof c.gpr);
}

// Relocatable functions (CompiledFn::reloc): job code the game loads wherever its allocator puts it
// (R3's junkyard: one job at 977 LS addresses 16 bytes apart), compiled once. They are found by the
// entry's first two words under the verification masks (one word for single-word blocks), at any
// 16-byte offset d from their compiled address; the block is then verified at that offset.
struct RelocCand {
    u32 fn, block, entry;
};
std::vector<RelocCand> g_rcands;
std::unordered_map<u64, std::vector<u32>> g_rindex2, g_rindex1;  // key -> g_rcands indices
constexpr u32 kRelocCache = 1024;                                 // per SPU: pc -> candidate (SPUContext::reloc_cache)

// The word as the verification sees it: loader-patched immediates and hint targets masked out
// (the masks of rfom-spurecomp's MaskedWord entries).
u32 key_word(u32 w) {
    switch (decode(w)) {
    case Op::ila: return w & 0xFE00007Fu;
    case Op::lqa: case Op::stqa: return w & 0xFF80007Fu;
    case Op::hbr: return w & 0xFFE00000u;
    case Op::hbra: case Op::hbrr: return w & 0xFE000000u;
    default: return w;
    }
}
// Word `a` of block b as compiled (masked words under their mask); false if the block lacks it.
bool block_word(const CompiledBlock& b, u32 a, u32& w) {
    for (u32 k = 0; k < b.nranges; k++)
        if (a >= b.ranges[k].start && a + 4 <= b.ranges[k].start + b.ranges[k].size) { w = read_be32(b.ranges[k].bytes + (a - b.ranges[k].start)); return true; }
    for (u32 k = 0; k < b.nmasked; k++)
        if (b.masked[k].addr == a) { w = b.masked[k].value & b.masked[k].mask; return true; }
    return false;
}

constexpr u32 kCacheReloc = 0x80000000u;  // cand_cache entry: a relocatable candidate (index + 1 in the low bits)

// slot: find's cand_cache entry for pc, which then remembers the hit (nullptr: RFOM_SPU_CAND_CACHE=0)
u32 find_reloc(SPUContext& c, u32 pc, u32* slot) {
    if (RFOM_UNLIKELY(!c.reloc_cache)) c.reloc_cache = new SPUContext::RelocHit[kRelocCache]();
    SPUContext::RelocHit& h = c.reloc_cache[(pc >> 2) & (kRelocCache - 1)];
    if (h.pc == pc && h.cand) {
        const RelocCand& r = g_rcands[h.cand - 1];
        const u32 d = (pc - r.entry) & kLsMask;
        if ((c.blk_epoch[r.block] == c.code_epoch && c.blk_reloc[r.block] == d) || verify_block_at(c, r.block, d)) {
            if (slot) *slot = h.cand | kCacheReloc;
            c.reloc = d;
            return r.fn;
        }
    }
    const u32 w0 = key_word(ls_read32(c, pc)), w1 = key_word(ls_read32(c, (pc + 4) & kLsMask));
    for (int two = 1; two >= 0; two--) {
        const auto& index = two ? g_rindex2 : g_rindex1;
        auto it = index.find(two ? (u64(w0) << 32 | w1) : u64(w0) << 32);
        if (it == index.end()) continue;
        for (u32 ci : it->second) {
            const RelocCand& r = g_rcands[ci];
            const u32 d = (pc - r.entry) & kLsMask;
            if ((d & 15) || r.fn == ~0u) continue;  // (job images sit at 16-byte offsets; RFOM_SPU_FN_OFF)
            if ((c.blk_epoch[r.block] == c.code_epoch && c.blk_reloc[r.block] == d) || verify_block_at(c, r.block, d)) {
                h = {pc, ci + 1};
                if (slot) *slot = (ci + 1) | kCacheReloc;
                c.reloc = d;
                return r.fn;
            }
        }
    }
    return ~0u;
}

// Per SPU and LS word: the candidate (index + 1) that matched there last. Job images the game loads
// into the same LS slot are compiled at the same addresses, so one entry point can have hundreds of
// candidates, and find walked them all (a blk_epoch cache miss each) at every dispatch: 20-35 % of
// the igPm SPU in mta_complex (2026-10-31). A field of the context since 2026-11-05 (a thread-local lookup per
// dispatch before; HS battles: ~5 M dispatches a second per SPU). RFOM_SPU_CAND_CACHE=0: off.
u32* cand_cache(SPUContext& c) {
    if (RFOM_UNLIKELY(!c.cand_cache)) c.cand_cache = new u32[kLsSize / 4]();  // (zero: nothing cached)
    return c.cand_cache;
}

// RFOM_SPU_CAND_CACHE=0 / RFOM_SPU_RELOC=0 (below), read once: function-local statics cost a thread-safe-init guard
// check through TLS at every dispatch (2026-11-04, ~0.5 % of a SPURS worker in Heavenly Sword's battles)
const bool g_cache_off = env_is("RFOM_SPU_CAND_CACHE", '0');
const bool g_reloc_off = env_is("RFOM_SPU_RELOC", '0');

// The compiled function to run at pc (c.reloc = its offset), or ~0u.
u32 find(SPUContext& c, u32 pc) {
    u32 w = (pc & kLsMask) >> 2;
    if (RFOM_UNLIKELY((pc & 0x3FFFC) == g_pc_snap.pc)) return ~0u;  // that block on the interpreter (snapshot)
    u32* cache = g_cache_off ? nullptr : cand_cache(c);
    if (cache && cache[w]) {  // (a stale entry is usually the same job loaded again: verify it first)
        // Relocatable hits are kept here too (2026-11-04, HS battlefield cp2: every streamed job is relocatable,
        // and each entry walked this word's candidates, then find_reloc's direct-mapped cache, whose 1,024 slots
        // collide for entry points 4 KB apart, then its hash index: ~1/3 of the dispatcher's time).
        if (const u32 e = cache[w]; e & kCacheReloc) {
            const RelocCand& r = g_rcands[(e & ~kCacheReloc) - 1];
            const u32 d = ((pc & 0x3FFFC) - r.entry) & kLsMask;
            if ((c.blk_epoch[r.block] == c.code_epoch && c.blk_reloc[r.block] == d) || verify_block_at(c, r.block, d)) { c.reloc = d; return r.fn; }
        } else {
            const Candidate& cd = g_cands[e - 1];
            if (c.blk_epoch[cd.block] == c.code_epoch || verify_block(c, cd.block)) { c.reloc = 0; return cd.fn; }
        }
    }
    const u32 k0 = g_first[w], k1 = g_first[w + 1];
    const u32 w0 = k0 == k1 ? 0 : key_word(ls_read32(c, pc & 0x3FFFC)), w1 = k0 == k1 ? 0 : key_word(ls_read32(c, (pc + 4) & 0x3FFFC));
    for (u32 k = k0; k < k1; k++) {
        const Candidate& cd = g_cands[k];
        if ((cd.keys >= 1 && cd.k0 != w0) || (cd.keys == 2 && cd.k1 != w1)) continue;  // (not this code)
        if (c.blk_epoch[cd.block] == c.code_epoch || verify_block(c, cd.block)) {
            if (cache) cache[w] = k + 1;
            c.reloc = 0;
            return cd.fn;
        }
    }
    // RFOM_SPU_RELOC=0: relocatable code is never entered (its jobs run interpreted, as before d44a691)
    return g_rcands.empty() || g_reloc_off ? ~0u : find_reloc(c, pc & 0x3FFFC, cache ? &cache[w] : nullptr);
}

// RFOM_SPU_MISS_HIST=1: count misses per LS address and SPU; the stats line lists the top ones.
struct MissHist {
    std::vector<u32> count = std::vector<u32>(kLsSize / 4);
    std::vector<u32> cands = std::vector<u32>(kLsSize / 4);  // candidates that failed verification
};
std::mutex g_hist_mutex;
std::unordered_map<const SPUContext*, MissHist> g_hist;
bool hist_on() { static const bool v = std::getenv("RFOM_SPU_MISS_HIST") != nullptr; return v; }
// RFOM_SPU_DISPATCH_HIST=1 (diagnostic, 2026-11-05): compiled entries per LS address and the SPU instructions they ran
// until they came back to the dispatcher; the stats line lists the most frequent (HS battles: ~5 M dispatches a second
// per SPU, one per ~175 instructions).
const bool g_disp_hist = env_is("RFOM_SPU_DISPATCH_HIST", '1');
struct DispHist { std::vector<u32> count = std::vector<u32>(kLsSize / 4); std::vector<u64> instr = std::vector<u64>(kLsSize / 4); u32 ret[kLsSize / 4] = {}; };
std::unordered_map<const SPUContext*, std::unique_ptr<DispHist>> g_disp;
DispHist& disp_hist(const SPUContext& c) {
    std::lock_guard<std::mutex> lk(g_hist_mutex);
    auto& p = g_disp[&c];
    if (!p) p = std::make_unique<DispHist>();
    return *p;
}

void note_miss(SPUContext& c, u32 pc) {
    u32 w = (pc & kLsMask) >> 2;
    if (hist_on()) {
        std::lock_guard<std::mutex> lk(g_hist_mutex);
        MissHist& h = g_hist[&c];
        h.count[w]++;
        h.cands[w] = g_first[w + 1] - g_first[w];
    }
    u32 code = 2166136261u;  // FNV-1a of the block's first four words
    for (u32 k = 0; k < 4; k++) {
        const u32 v = ls_read32(c, (pc + k * 4) & kLsMask);
        for (u32 b = 0; b < 4; b++) code = (code ^ ((v >> (24 - b * 8)) & 0xFF)) * 16777619u;
    }
    const u32 key = ((w * 0x9E3779B1u) ^ code) & (kMissBits - 1);
    u64 bit = 1ull << (key & 63);
    if (g_missed[key >> 6].fetch_or(bit, std::memory_order_relaxed) & bit) return;
    if (events_on())  // (each LS address and code once per run: SPU code the recompiled set does not have)
        event("spu_miss", "\"spu\":\"%s\",\"pc\":\"%05X\",\"word\":\"%08X\",\"code\":\"%08X\"", c.name.c_str(), pc,
              ls_read32(c, pc), code);
    if (g_miss_logs.fetch_add(1) < 256)
        log(Log::Info, "spu: no compiled code for LS %05X [%08X] on %s; interpreting", pc, ls_read32(c, pc), c.name.c_str());
}

// A block whose first word matches but a later word does not is the right code with modified
// words (data inside the block, or a patched instruction). Logged once per block.
std::vector<std::atomic<u8>> g_partial_logged;
std::atomic<u32> g_partial_logs{0};
void note_partial_mismatch(SPUContext& c, u32 id, const CodeRange& r, u32 d) {
    const CompiledBlock& b = g_set->blocks[id];
    const u32 s0 = (b.ranges[0].start + d) & kLsMask;
    if (s0 + 4 > kLsSize || std::memcmp(c.ls + s0, b.ranges[0].bytes, 4) != 0) return;
    if (g_partial_logged[id].exchange(1)) return;
    u32 a = r.start;
    while (a < r.start + r.size && ((a + d) & kLsMask) + 4 <= kLsSize && std::memcmp(c.ls + ((a + d) & kLsMask), r.bytes + (a - r.start), 4) == 0) a += 4;
    if (g_partial_logs.fetch_add(1) < 64)
        log(Log::Info, "spu: block %05X (#%u) differs from LS at %05X (LS %08X, compiled %08X) on %s", (b.start + d) & kLsMask, id, (a + d) & kLsMask,
            ls_read32(c, (a + d) & kLsMask), read_be32(r.bytes + (a - r.start)), c.name.c_str());
}

// Every ~10 s of guest time per SPU (checked every 64 K dispatches): where its instructions ran.
void report_stats(SPUContext& c) {
    const u64 tb = get_timebase();
    if (!c.st_window_tb) { c.st_window_tb = tb; c.st_window_executed = c.executed; c.st_window_interpreted = c.interpreted; return; }
    if (tb - c.st_window_tb < 79800000ull * 10) return;  // timebase 79.8 MHz
    const u64 ex = c.executed - c.st_window_executed, in = c.interpreted - c.st_window_interpreted;
    log(Log::Info, "spu stats %s: %.1f%% of %llu M instructions interpreted; %llu epoch bumps, %llu verifications (%llu failed), %llu misses, %llu dispatches, %llu line invalidations",
        c.name.c_str(), ex ? 100.0 * double(in) / double(ex) : 0.0, (unsigned long long)(ex / 1000000), (unsigned long long)c.st_epochs,
        (unsigned long long)c.st_verify, (unsigned long long)c.st_verify_failed, (unsigned long long)c.st_misses, (unsigned long long)c.st_dispatch,
        (unsigned long long)c.st_line_inv);
    if (events_on())  // (the share of SPU work without compiled code: a level that needs a survey)
        event("spu_stats", "\"spu\":\"%s\",\"interp_pct\":%.2f,\"minstr\":%llu", c.name.c_str(), ex ? 100.0 * double(in) / double(ex) : 0.0,
              (unsigned long long)(ex / 1000000));
    if (hist_on()) {
        std::lock_guard<std::mutex> lk(g_hist_mutex);
        MissHist& h = g_hist[&c];
        std::vector<u32> idx;
        for (u32 w = 0; w < kLsSize / 4; w++)
            if (h.count[w]) idx.push_back(w);
        std::sort(idx.begin(), idx.end(), [&](u32 a, u32 b) { return h.count[a] > h.count[b]; });
        std::string s;
        for (size_t k = 0; k < idx.size() && k < 12; k++) {
            char b[64];
            std::snprintf(b, sizeof b, " %05X x%u (%u cand, [%08X])", idx[k] * 4, h.count[idx[k]], h.cands[idx[k]], ls_read32(c, idx[k] * 4));
            s += b;
        }
        log(Log::Info, "spu misses %s:%s", c.name.c_str(), s.c_str());
        std::fill(h.count.begin(), h.count.end(), 0u);
    }
    if (g_disp_hist) {
        DispHist& h = disp_hist(c);
        std::vector<u32> idx;
        for (u32 w = 0; w < kLsSize / 4; w++)
            if (h.count[w]) idx.push_back(w);
        std::sort(idx.begin(), idx.end(), [&](u32 a, u32 b) { return h.count[a] > h.count[b]; });
        std::string s;
        for (size_t k = 0; k < idx.size() && k < 16; k++) {
            char b[80];
            std::snprintf(b, sizeof b, " %05X x%u (%.0f instr, -> %X)", idx[k] * 4, h.count[idx[k]], double(h.instr[idx[k]]) / h.count[idx[k]], h.ret[idx[k]]);
            s += b;
        }
        log(Log::Info, "spu dispatches %s:%s", c.name.c_str(), s.c_str());
        std::fill(h.count.begin(), h.count.end(), 0u);
        std::fill(h.instr.begin(), h.instr.end(), 0ull);
    }
    report_stale_blocks(c, true);
    lockstep_log_stats();
    c.st_window_tb = tb;
    c.st_window_executed = c.executed;
    c.st_window_interpreted = c.interpreted;
    c.st_epochs = c.st_verify = c.st_verify_failed = c.st_misses = c.st_dispatch = c.st_line_inv = 0;
}

// --- lockstep verification (phase F3) --------------------------------------------------------
// RFOM_SPU_LOCKSTEP=N: every Nth compiled call on each SPU is checked against the interpreter.
// The call runs compiled with its channel traffic recorded; then the registers and LS from before
// the call are restored and the interpreter re-runs it (same instruction count) with the traffic
// replayed (no real side effects); registers, LS, pc and the traffic must match. The compiled
// results are restored afterwards, so the game runs exactly as without lockstep. Calls that end
// in a stop / miss / interrupt are skipped. Mismatches are logged (first 40, one per entry pc).
struct LockstepStats { std::atomic<u64> checked{0}, skipped{0}, mismatched{0}, interp_interrupts{0}, native{0}; };
LockstepStats g_ls_stats;
std::atomic<u32> g_ls_logs{0};
std::mutex g_ls_mutex;
std::unordered_map<u32, u32> g_ls_reported;  // entry pc -> mismatches

u32 lockstep_every() {
    static const u32 v = [] { const char* e = std::getenv("RFOM_SPU_LOCKSTEP"); return e && *e ? u32(std::strtoul(e, nullptr, 10)) : 0u; }();
    return v;
}

struct SpuSnap {
    std::vector<u8> ls = std::vector<u8>(kLsSize);
    v128 gpr[128];
    u32 pc = 0, srr0 = 0;
    bool int_enabled = false;
    u64 executed = 0, dma_hold_until = 0;
    void save(const SPUContext& c) {
        std::memcpy(ls.data(), c.ls, kLsSize);
        std::memcpy(gpr, c.gpr, sizeof gpr);
        pc = c.pc; srr0 = c.srr0; int_enabled = c.int_enabled; executed = c.executed; dma_hold_until = c.dma_hold_until;
    }
    void restore(SPUContext& c) const {
        std::memcpy(c.ls, ls.data(), kLsSize);
        std::memcpy(c.gpr, gpr, sizeof gpr);
        c.pc = pc; c.srr0 = srr0; c.int_enabled = int_enabled; c.executed = executed; c.dma_hold_until = dma_hold_until;
    }
};

void lockstep_report(SPUContext& c, u32 entry, u32 fn, const char* what) {
    g_ls_stats.mismatched++;
    {
        std::lock_guard<std::mutex> lk(g_ls_mutex);
        if (g_ls_reported[entry]++ > 0) return;
    }
    if (g_ls_logs.fetch_add(1) < 40)
        log(Log::Warn, "spu lockstep %s: compiled function %05X entered at %05X differs from the interpreter: %s", c.name.c_str(),
            g_set->fns[fn].start, entry, what);
}

// Runs compiled function `id` at `pc` with verification; returns its result like the plain call.
u32 lockstep_call(SPUContext& c, u32 id, u32 pc) {
    static thread_local SpuSnap before, after;
    before.save(c);
    LockstepLog rec;
    const u64 interrupts = c.interrupts_taken, natives = c.native_calls;
    t_lockstep_rec = &rec;
    u32 r;
    try {
        r = g_set->fns[id].code(c, pc);
    } catch (...) {
        t_lockstep_rec = nullptr;
        throw;
    }
    t_lockstep_rec = nullptr;
    if (r >= kLsSize || c.interrupts_taken != interrupts) { g_ls_stats.skipped++; return r; }
    const u64 interrupts_compiled = c.interrupts_taken;
    const bool native_ran = c.native_calls != natives;  // (compared at the ABI: spu_recomp.hpp g_native_on)
    c.pc = r;
    after.save(c);
    // RFOM_SPU_LOCKSTEP_SELFTEST=1: corrupt $3 of the first checked call's compiled result (the
    // check must report it; the game then continues with that corrupted register)
    static std::atomic<bool> selftest{std::getenv("RFOM_SPU_LOCKSTEP_SELFTEST") != nullptr};
    if (RFOM_UNLIKELY(selftest.load(std::memory_order_relaxed)) && selftest.exchange(false)) after.gpr[3].w[0] ^= 1;
    before.restore(c);
    const u32 epoch = c.code_epoch;
    const u64 line_inv = c.st_line_inv;  // (the replay's stores into code lines: invalidate all after it)
    t_lockstep_play = &rec;
    t_lockstep_stop_at = after.executed;
    t_lockstep_replay_stop = false;
    bool stopped = false;
    try {
        while (c.executed < after.executed && !rec.diverged) {
            if (run_interpreter(c, false) != Exit::Block) { stopped = true; break; }
        }
    } catch (...) {
        stopped = true;
    }
    t_lockstep_play = nullptr;
    // The replay reached a stop the compiled run handed to the host inline (an SPU thread's kernel call):
    // the host's side of it is not recorded traffic, so the call cannot be compared (the interpreter did
    // not call the host, see spu_interpreter.cpp). Skipped like calls that end in a stop.
    if (t_lockstep_replay_stop) {
        t_lockstep_replay_stop = false;
        g_ls_stats.skipped++;
        c.interrupts_taken = interrupts_compiled;
        after.restore(c);
        if (c.code_epoch != epoch || c.st_line_inv != line_inv) code_written(c);
        return r;
    }
    // An interrupt the interpreter's re-run took (the compiled run took none, see above): interrupt
    // delivery is checked per instruction there and at block entries in compiled code, and the
    // DMA completion that raises it has already happened by the re-run — when it is taken is not
    // part of the comparison (R3's WWS policy module, 2026-10-29: "exit pc 00000", or the handler's
    // RdMachStat at 025D4 as the first channel op). Counted, not compared.
    if (c.interrupts_taken != interrupts_compiled) {
        g_ls_stats.skipped++;
        g_ls_stats.interp_interrupts++;
        c.interrupts_taken = interrupts_compiled;
        after.restore(c);
        if (c.code_epoch != epoch || c.st_line_inv != line_inv) code_written(c);
        return r;
    }
    g_ls_stats.checked++;
    if (native_ran) g_ls_stats.native++;
    char what[256] = "";
    if (rec.diverged) std::snprintf(what, sizeof what, "channel traffic: %s", rec.why.c_str());
    else if (stopped) std::snprintf(what, sizeof what, "interpreter stopped / faulted at %05X", c.pc);
    else if (c.executed != after.executed) std::snprintf(what, sizeof what, "instruction count %llu vs %llu (interpreter at %05X)",
                                                         (unsigned long long)(c.executed - before.executed), (unsigned long long)(after.executed - before.executed), c.pc);
    else if (c.pc != after.pc) std::snprintf(what, sizeof what, "exit pc %05X vs compiled %05X", c.pc, after.pc);
    else if (rec.pos != rec.ops.size()) std::snprintf(what, sizeof what, "interpreter used %zu of %zu channel ops", rec.pos, rec.ops.size());
    else {
        for (int k = 0; k < 128 && !*what; k++)
            if ((!native_ran || k == 0 || k == 1 || k == 3 || k >= 80) && std::memcmp(&c.gpr[k], &after.gpr[k], sizeof(v128)) != 0)
                std::snprintf(what, sizeof what, "$%d interpreter %08X %08X %08X %08X, compiled %08X %08X %08X %08X", k, c.gpr[k].w[3], c.gpr[k].w[2],
                              c.gpr[k].w[1], c.gpr[k].w[0], after.gpr[k].w[3], after.gpr[k].w[2], after.gpr[k].w[1], after.gpr[k].w[0]);
        if (!*what && std::memcmp(c.ls, after.ls.data(), kLsSize) != 0) {
            u32 a = 0;
            while (a < kLsSize && c.ls[a] == after.ls[a]) a++;
            a &= ~3u;
            std::snprintf(what, sizeof what, "LS %05X interpreter %08X, compiled %08X", a, read_be32(c.ls + a), read_be32(after.ls.data() + a));
        }
    }
    if (*what) lockstep_report(c, pc, id, what);
    // RFOM_SPU_LOCKSTEP_TRACE=1 (Killzone 2, 2026-11-10): for the first register mismatches (two per entry, eight per
    // run) the interpreter runs the call once more, one instruction at a time. Every float instruction's result is
    // compared with the compiled code's helper (spu_recomp.hpp) on the same operands: an operation the two
    // implement differently is logged with its operands; none logged = the difference comes from how the generator
    // combines instructions. The last instructions that wrote the register are logged too.
    static const bool trace_on = std::getenv("RFOM_SPU_LOCKSTEP_TRACE") != nullptr;
    static std::atomic<u32> traces{0};
    static std::mutex trace_m;
    static std::unordered_map<u32, u32> traced;  // entry pc -> traces
    int reg = -1;
    bool trace = trace_on && *what == '$' && (reg = std::atoi(what + 1)) >= 0 && reg < 128;
    if (trace) {
        std::lock_guard<std::mutex> lk(trace_m);
        trace = traced[pc]++ < 2 && traces.fetch_add(1) < 8;
    }
    if (trace) {
        before.restore(c);
        rec.pos = 0;
        rec.diverged = false;
        t_lockstep_play = &rec;
        struct W { u32 pc, word; v128 a, b, cc, t, out; u64 n; } last[4] = {};
        u32 nw = 0, op_diffs = 0;
        // (the backward slice: every instruction with its target and the instructions that last wrote its sources)
        struct Step { u32 pc, word; int dest; int src[3]; v128 out; };
        std::vector<Step> steps;
        int writer[128];
        std::fill(std::begin(writer), std::end(writer), -1);
        std::unordered_map<int, u64> float_ops;
        auto vs = [](const v128& x) { char b[48]; std::snprintf(b, sizeof b, "%08X %08X %08X %08X", x.w[3], x.w[2], x.w[1], x.w[0]); return std::string(b); };
        try {
            while (c.executed < after.executed && !rec.diverged) {
                const u32 ipc = c.pc & kLsMask, w = ls_read32(c, ipc);
                const v128 prev = c.gpr[reg];
                W cur{ipc, w, c.gpr[ra(w)], c.gpr[rb(w)], c.gpr[rrr_rc(w)], c.gpr[rrr_rt(w)], {}, c.executed - before.executed};
                t_lockstep_stop_at = c.executed + 1;
                if (run_interpreter(c, false) != Exit::Block) break;
                if (std::memcmp(&prev, &c.gpr[reg], sizeof(v128)) != 0) { cur.out = c.gpr[reg]; last[nw++ % 4] = cur; }
                if (steps.size() < 4000000) {
                    const Op sop = decode(w);
                    const Form form = kOpInfo[u32(sop)].form;
                    Step st{ipc, w, -1, {-1, -1, -1}, {}};
                    const bool store = sop == Op::stqd || sop == Op::stqx || sop == Op::stqa || sop == Op::stqr || sop == Op::wrch;
                    if (form == Form::RR || form == Form::RRR || form == Form::RI7 || form == Form::RI8 || form == Form::RI10) st.src[0] = writer[ra(w)];
                    if (form == Form::RR || form == Form::RRR) st.src[1] = writer[rb(w)];
                    if (form == Form::RRR) st.src[2] = writer[rrr_rc(w)];
                    else if (store || sop == Op::iohl) st.src[2] = writer[rt(w)];
                    const u32 d = form == Form::RRR ? rrr_rt(w) : rt(w);
                    const bool branch = sop == Op::br || sop == Op::bra || sop == Op::brz || sop == Op::brnz || sop == Op::brhz || sop == Op::brhnz ||
                                        sop == Op::bi || sop == Op::biz || sop == Op::binz || sop == Op::bihz || sop == Op::bihnz || sop == Op::iret ||
                                        sop == Op::hbr || sop == Op::hbra || sop == Op::hbrr || sop == Op::stop || sop == Op::stopd || sop == Op::nop ||
                                        sop == Op::lnop || sop == Op::sync || sop == Op::dsync;
                    if (!store && !branch) { st.dest = int(d); st.out = c.gpr[d]; writer[d] = int(steps.size()); }
                    steps.push_back(st);
                }
                const Op op = decode(w);
                v128 want{};
                u32 dest = rt(w);
                bool have = true;
                switch (op) {
                case Op::fa: want = rc::fa(cur.a, cur.b); break;
                case Op::fs: want = rc::fs(cur.a, cur.b); break;
                case Op::fm: want = rc::fm(cur.a, cur.b); break;
                case Op::fma: want = rc::fma(cur.a, cur.b, cur.cc); dest = rrr_rt(w); break;
                case Op::fms: want = rc::fms(cur.a, cur.b, cur.cc); dest = rrr_rt(w); break;
                case Op::fnms: want = rc::fnms(cur.a, cur.b, cur.cc); dest = rrr_rt(w); break;
                case Op::frest: want = rc::frest(cur.a); break;
                case Op::frsqest: want = rc::frsqest(cur.a); break;
                case Op::csflt: want = rc::csflt(cur.a, std::ldexp(1.0, int(i8(w)) - 155)); break;
                case Op::cuflt: want = rc::cuflt(cur.a, std::ldexp(1.0, int(i8(w)) - 155)); break;
                case Op::cflts: want = rc::cflts(cur.a, std::ldexp(1.0, 173 - int(i8(w)))); break;
                case Op::cfltu: want = rc::cfltu(cur.a, std::ldexp(1.0, 173 - int(i8(w)))); break;
                default: have = false; break;
                }
                if (have || op == Op::fi || op == Op::fesd || op == Op::frds || op == Op::dfa || op == Op::dfs || op == Op::dfm || op == Op::dfma ||
                    op == Op::dfms || op == Op::dfnms || op == Op::dfnma || op == Op::fscrrd || op == Op::fscrwr)
                    float_ops[int(op)]++;
                if (have && std::memcmp(&want, &c.gpr[dest], sizeof(v128)) != 0 && op_diffs++ < 6)
                    log(Log::Warn, "  op differs #%llu %05X: %08X  %s: interpreter %s, compiled helper %s | ra %s | rb %s | rc %s", (unsigned long long)cur.n, ipc,
                        w, disassemble(w, ipc).c_str(), vs(c.gpr[dest]).c_str(), vs(want).c_str(), vs(cur.a).c_str(), vs(cur.b).c_str(), vs(cur.cc).c_str());
            }
        } catch (...) {}
        t_lockstep_play = nullptr;
        std::string ops;
        for (auto& [o, n] : float_ops) ops += std::string(" ") + op_name(Op(o)) + " x" + std::to_string(n);
        log(Log::Warn, "spu lockstep trace %s: entry %05X, %llu instructions, $%d written %u times; compiled result %s; %u float operations differ; float ops:%s",
            c.name.c_str(), pc, (unsigned long long)(after.executed - before.executed), reg, nw, vs(after.gpr[reg]).c_str(), op_diffs, ops.c_str());
        for (u32 k = nw > 4 ? nw - 4 : 0; k < nw; k++) {
            const W& x = last[k % 4];
            log(Log::Warn, "  #%llu %05X: %08X  %s -> %s | ra %s | rb %s | rc %s | rt4 %s", (unsigned long long)x.n, x.pc, x.word, disassemble(x.word, x.pc).c_str(),
                vs(x.out).c_str(), vs(x.a).c_str(), vs(x.b).c_str(), vs(x.cc).c_str(), vs(x.t).c_str());
        }
        {  // every register that differs, with the instruction that wrote it last in the interpreter's run (earliest first)
            std::vector<std::pair<int, int>> diff;  // (last writer, register)
            for (int k = 0; k < 128; k++)
                if (std::memcmp(&c.gpr[k], &after.gpr[k], sizeof(v128)) != 0) diff.push_back({writer[k], k});
            std::sort(diff.begin(), diff.end());
            u32 ls_diff = 0, ls_first = 0;
            for (u32 a = 0; a < kLsSize; a += 4)
                if (std::memcmp(c.ls + a, after.ls.data() + a, 4) != 0 && ls_diff++ == 0) ls_first = a;
            log(Log::Warn, "  %zu registers differ after the call; %u LS words differ (first at %05X); interpreter pc %05X, compiled %05X", diff.size(), ls_diff,
                ls_first, c.pc, after.pc);
            for (size_t k = 0; k < diff.size() && k < 24; k++) {
                const int w = diff[k].first, r = diff[k].second;
                log(Log::Warn, "  $%d interpreter %s, compiled %s; last written at #%d %05X: %s", r, vs(c.gpr[r]).c_str(), vs(after.gpr[r]).c_str(), w,
                    w >= 0 ? steps[w].pc : 0u, w >= 0 ? disassemble(steps[w].word, steps[w].pc).c_str() : "(not in this call)");
            }
        }
        if (writer[reg] >= 0) {  // the slice behind the register's final value: at most 40 instructions, latest first
            std::vector<int> work{writer[reg]}, shown;
            std::unordered_map<int, bool> seen;
            while (!work.empty() && shown.size() < 40) {
                std::sort(work.begin(), work.end());
                const int k = work.back();
                work.pop_back();
                if (seen[k]) continue;
                seen[k] = true;
                shown.push_back(k);
                for (int s : steps[k].src) if (s >= 0 && !seen[s]) work.push_back(s);
            }
            for (int k : shown)
                log(Log::Warn, "  slice #%d %05X: %08X  %-28s -> $%d %s", k, steps[k].pc, steps[k].word, disassemble(steps[k].word, steps[k].pc).c_str(), steps[k].dest,
                    vs(steps[k].out).c_str());
        }
    }
    after.restore(c);
    if (c.code_epoch != epoch || c.st_line_inv != line_inv) code_written(c);  // the replay's stores may have touched code lines
    return r;
}

} // namespace

void pc_snapshot_write(const std::string& stem) {
    std::lock_guard<std::mutex> lk(g_snap_mutex);
    for (auto& [name, v] : g_snaps) {
        const std::string path = stem + "_" + name + "_entry.bin";
        if (FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(v.data(), 1, v.size(), f);
            std::fclose(f);
            log(Log::Info, "  %s: state at the last entry of LS %05X -> %s", name.c_str(), g_pc_snap.pc, path.c_str());
        }
    }
}

void lockstep_log_stats() {
    if (!lockstep_every()) return;
    log(Log::Info, "spu lockstep: %llu calls checked, %llu mismatched, %llu skipped (stop / miss / interrupt; %llu of them interrupts in the re-run); %llu checked calls ran native kernels",
        (unsigned long long)g_ls_stats.checked.load(), (unsigned long long)g_ls_stats.mismatched.load(), (unsigned long long)g_ls_stats.skipped.load(),
        (unsigned long long)g_ls_stats.interp_interrupts.load(), (unsigned long long)g_ls_stats.native.load());
}

// Diagnostic: blocks still trusted for this epoch whose words no longer match the LS (code
// replaced by a writer that does not bump the epoch, e.g. the PPU storing into a raw SPU's LS).
// `quiet`: log only when there are stale blocks.
void report_stale_blocks(SPUContext& c, bool quiet) {
    if (!g_set || !c.blk_epoch) return;
    u32 stale = 0, trusted = 0;
    std::string list;
    for (u32 id = 0; id < g_set->nblocks; id++) {
        if (c.blk_epoch[id] != c.code_epoch) continue;
        trusted++;
        const CompiledBlock& b = g_set->blocks[id];
        const u32 d = c.blk_reloc[id];  // (0 unless relocatable)
        bool ok = true;
        for (u32 k = 0; k < b.nranges && ok; k++)
            ok = ((b.ranges[k].start + d) & kLsMask) + b.ranges[k].size <= kLsSize && std::memcmp(c.ls + ((b.ranges[k].start + d) & kLsMask), b.ranges[k].bytes, b.ranges[k].size) == 0;
        for (u32 k = 0; k < b.nmasked && ok; k++)
            ok = ((read_be32(c.ls + ((b.masked[k].addr + d) & kLsMask)) ^ b.masked[k].value) & b.masked[k].mask) == 0;
        if (ok) continue;
        if (stale++ < 12) {
            char s[16];
            std::snprintf(s, sizeof s, " %05X", (b.start + d) & kLsMask);
            list += s;
        }
    }
    if (stale || !quiet)
        log(Log::Warn, "spu %s: %u of %u trusted blocks no longer match the LS%s", c.name.c_str(), stale, trusted, list.c_str());
}

void register_compiled(const CompiledSet* set, bool use_by_default) {
    g_set = set;
    g_use_by_default = use_by_default;
    g_partial_logged = std::vector<std::atomic<u8>>(set->nblocks);
    std::vector<u32> count(kLsSize / 4 + 1, 0);
    for (u32 id = 0; id < set->count; id++)
        if (!set->fns[id].reloc)
            for (u32 e = 0; e < set->fns[id].nentries; e++) count[(set->fns[id].entries[e] & kLsMask) >> 2]++;
    g_first.assign(kLsSize / 4 + 1, 0);
    for (u32 w = 0; w < kLsSize / 4; w++) g_first[w + 1] = g_first[w] + count[w];
    g_cands.assign(g_first.back(), {});
    std::vector<u32> fill(g_first.begin(), g_first.end() - 1);
    // RFOM_SPU_FN_OFF="a-b,c" (debugging): those compiled functions (table indices) are never
    // entered — the interpreter runs their code. Bisects a misbehaving function without a rebuild.
    std::vector<std::pair<u32, u32>> off;
    for (const char* p = std::getenv("RFOM_SPU_FN_OFF"); p && *p;) {
        char* q;
        u32 a = u32(std::strtoul(p, &q, 10)), b = a;
        if (*q == '-') b = u32(std::strtoul(q + 1, &q, 10));
        off.push_back({a, b});
        if (*q != ',') break;
        p = q + 1;
    }
    // RFOM_SPU_RELOC_RANGE=a:b (debugging): only relocatable functions a..b (counted in table order
    // among the relocatable ones) are entered: bisects a relocatable cause without a rebuild.
    u32 rr_a = 0, rr_b = ~0u;
    if (const char* e = std::getenv("RFOM_SPU_RELOC_RANGE")) std::sscanf(e, "%u:%u", &rr_a, &rr_b);
    u32 n_off = 0, n_reloc = 0;
    g_rcands.clear();
    g_rindex1.clear();
    g_rindex2.clear();
    for (u32 id = 0; id < set->count; id++) {
        const CompiledFn& f = set->fns[id];
        const bool skip = std::any_of(off.begin(), off.end(), [&](const auto& r) { return id >= r.first && id <= r.second; }) ||
                          (f.reloc && (n_reloc < rr_a || n_reloc > rr_b));
        n_off += skip;
        n_reloc += f.reloc != 0;
        for (u32 e = 0; e < f.nentries; e++) {
            if (!f.reloc) {
                Candidate cd{skip ? ~0u : id, f.entry_blocks[e]};
                const CompiledBlock& eb = set->blocks[f.entry_blocks[e]];
                if (block_word(eb, f.entries[e], cd.k0)) {
                    cd.k0 = key_word(cd.k0);
                    cd.keys = block_word(eb, f.entries[e] + 4, cd.k1) ? 2 : 1;
                    cd.k1 = key_word(cd.k1);
                }
                g_cands[fill[(f.entries[e] & kLsMask) >> 2]++] = cd;
                continue;
            }
            const CompiledBlock& b = set->blocks[f.entry_blocks[e]];
            u32 w0, w1;
            if (!block_word(b, f.entries[e], w0)) continue;  // (an entry block without words: never enterable)
            const u32 ci = u32(g_rcands.size());
            g_rcands.push_back({skip ? ~0u : id, f.entry_blocks[e], f.entries[e]});
            if (block_word(b, f.entries[e] + 4, w1)) g_rindex2[u64(key_word(w0)) << 32 | key_word(w1)].push_back(ci);
            else g_rindex1[u64(key_word(w0)) << 32].push_back(ci);
        }
    }
    if (n_off) log(Log::Info, "spu: RFOM_SPU_FN_OFF: %u compiled functions left to the interpreter", n_off);
    log(Log::Info, "spu: %u recompiled functions (%u relocatable, %zu entry points), %u blocks, %zu entry points (%s); %s", set->count, n_reloc,
        g_rcands.size(), set->nblocks, g_cands.size(), set->description,
        interp_forced() ? "using the interpreter (RFOM_SPU_INTERP=1 / RFOM_SPU_RECOMPILED=0, or not the default here)" : "running recompiled code");
}

void code_written(SPUContext& c) {
    c.code_epoch++;
    c.st_epochs++;
    for (u8& l : c.code_lines) l &= 2;  // guard marks stay
    // (line_blocks keep their entries: invalidating an already invalid block is harmless, and the
    // lists belong to the owner thread, which may not be this one)
}

// Per-line invalidation (2026-10-31, mta_complex at 2-5 fps): a whole-LS epoch bump on every write
// into a code line made relocatable jobs, reloaded at shifting LS addresses, re-verify every block
// at each dispatch (two thirds of an SPU's time in find + verify_block_at). Now only the blocks
// verified on the written lines are invalidated. Cached failures sit on lists of their own (bit 2)
// that only host writes (DMA, kernel copies: how job code arrives) clear: with failures on the
// verified-code lists, SPU stores into data lines kept clearing them, and spurs3 re-tried failed
// candidates 120 M times per 10 s (fps 30 -> 4 in the first A/B).
constexpr size_t kLineListMax = 512;  // a line with more entries drops them all (their blocks re-verify)

void code_written_lines(SPUContext& c, u32 lsa, u32 size, bool host) {
    static const bool off = env_is("RFOM_SPU_LINE_INV", '0');
    if (off || !c.line_blocks || !size) { code_written(c); return; }
    lsa &= kLsMask;
    u32 first = lsa >> 7, last = (lsa + size - 1) >> 7;
    if (last >= kLsSize / 128) last = kLsSize / 128 - 1;
    for (u32 l = first; l <= last; l++) {
        if (c.code_lines[l] & 1) {
            std::vector<u32>& v = c.line_blocks[l];
            for (u32 id : v) c.blk_epoch[id] = 0;  // neither trusted nor a cached failure
            v.clear();
            c.code_lines[l] &= ~1;
            c.st_line_inv++;
        }
        if (host && (c.code_lines[l] & 4)) {
            std::vector<u32>& v = c.line_fails[l];
            for (u32 id : v)
                if (c.blk_epoch[id] == ~c.code_epoch) c.blk_epoch[id] = 0;  // (only still-cached failures)
            v.clear();
            c.code_lines[l] &= ~4;
        }
    }
}

namespace {
// The LS lines block `id` occupies at offset d learn it: verified blocks on line_blocks (bit 0, any
// write invalidates), failures on line_fails (bit 2, host writes clear them).
void note_block_lines(SPUContext& c, u32 id, u32 d, bool failed) {
    const CompiledBlock& b = g_set->blocks[id];
    const u8 bit = failed ? 4 : 1;
    std::vector<u32>* lists = failed ? c.line_fails : c.line_blocks;
    auto add = [&](u32 l) {
        c.code_lines[l] |= bit;
        if (!lists) return;  // (no lists yet: writes there invalidate everything, code_written_lines)
        std::vector<u32>& v = lists[l];
        if (!v.empty() && v.back() == id) return;
        if (v.size() >= kLineListMax) {
            for (u32 k : v) c.blk_epoch[k] = 0;
            v.clear();
        }
        v.push_back(id);
    };
    for (u32 k = 0; k < b.nranges; k++) {
        const u32 a = (b.ranges[k].start + d) & kLsMask;
        if (a + b.ranges[k].size > kLsSize) continue;
        for (u32 l = a >> 7; l <= (a + b.ranges[k].size - 1) >> 7; l++) add(l);
    }
    for (u32 k = 0; k < b.nmasked; k++) add(((b.masked[k].addr + d) & kLsMask) >> 7);
}
} // namespace

bool verify_block(SPUContext& c, u32 id) { return verify_block_at(c, id, 0); }

// d: the offset of relocatable code (0 for everything else). A failure is cached for that offset.
bool verify_block_at(SPUContext& c, u32 id, u32 d) {
    if (c.blk_epoch[id] == ~c.code_epoch && c.blk_reloc[id] == d) return false;
    if (RFOM_UNLIKELY(c.force_interp.load(std::memory_order_relaxed))) return false;
    c.st_verify++;
    const CompiledBlock& b = g_set->blocks[id];
    auto fail = [&] {
        c.blk_epoch[id] = ~c.code_epoch;
        c.blk_reloc[id] = d;
        c.st_verify_failed++;
        note_block_lines(c, id, d, true);  // (a DMA into its lines may make it match: try again then)
        return false;
    };
    // (addresses + d wrap around the LS like the SPU's own address arithmetic; a range may not)
    for (u32 k = 0; k < b.nranges; k++) {
        const CodeRange& r = b.ranges[k];
        const u32 a = (r.start + d) & kLsMask;
        if (a + r.size > kLsSize || std::memcmp(c.ls + a, r.bytes, r.size) != 0) {
            note_partial_mismatch(c, id, r, d);
            return fail();
        }
    }
    for (u32 k = 0; k < b.nmasked; k++) {
        const MaskedWord& m = b.masked[k];
        if (((read_be32(c.ls + ((m.addr + d) & kLsMask)) ^ m.value) & m.mask) != 0) return fail();
    }
    note_block_lines(c, id, d, false);
    c.blk_epoch[id] = c.code_epoch;
    c.blk_reloc[id] = d;
    return true;
}

u32 call_compiled(SPUContext& c, u32 target) {
    if (c.call_depth >= kMaxCallDepth) return target;
    u32 id = find(c, target);
    if (id == ~0u) return target;
    c.call_depth++;
    u32 r = g_set->fns[id].code(c, target);
    c.call_depth--;
    return r;
}

const bool g_jump_chain = !env_is("RFOM_SPU_JUMP_CHAIN", '0') && !jobtrace_on();
u32 jump_compiled(SPUContext& c, u32 target) {
    if (!g_jump_chain || c.call_depth >= kMaxJumpChain) return target;
    const u32 id = find(c, target);
    if (id == ~0u) return target;
    c.call_depth++;
    const u32 r = g_set->fns[id].code(c, target);
    c.call_depth--;
    return r;
}

// The thread's last dispatches (log_dispatch_ring): what led to a job assert.
struct DispatchRec { u32 pc, fn_start, next; u32 interrupts; u64 executed; };
constexpr u32 kRing = 256;
thread_local DispatchRec t_ring[kRing];
thread_local u32 t_ring_n = 0;

void log_dispatch_ring(const SPUContext& c) {
    const u32 n = std::min(t_ring_n, kRing);
    log(Log::Error, "spu %s: last %u dispatches (oldest first; fn = compiled function start, - = interpreter):", c.name.c_str(), n);
    for (u32 k = t_ring_n - n; k < t_ring_n; k++) {
        const DispatchRec& d = t_ring[k % kRing];
        char fn[8] = "  -  ";
        if (d.fn_start != ~0u) std::snprintf(fn, sizeof fn, "%05X", d.fn_start);
        log(Log::Error, "  %05X fn %s -> %05X  int %u  executed %llu", d.pc, fn, d.next, d.interrupts, (unsigned long long)d.executed);
    }
}

Exit run(SPUContext& c) {
    // RFOM_SPU_INTERP=raw: raw SPUs (collision) on the interpreter, SPURS recompiled
    static const bool raw_interp = [] { const char* e = std::getenv("RFOM_SPU_INTERP"); return e && std::strcmp(e, "raw") == 0; }();
    if (!g_set || interp_forced() || (raw_interp && c.name.rfind("raw", 0) == 0)) return run_interpreter(c);
    if (!c.blk_epoch) {
        c.blk_epoch = new u32[g_set->nblocks]();
        c.blk_reloc = new u32[g_set->nblocks]();
        c.line_blocks = new std::vector<u32>[kLsSize / 128];
        c.line_fails = new std::vector<u32>[kLsSize / 128];
    }
    const u32 saved_csr = _mm_getcsr();
    _mm_setcsr(kSpuCsr);
    Exit result = Exit::Stop;
    bool from_compiled = false;
    // (out of the loop: the lockstep setting's static guard and the thread-local ring's address at every dispatch)
    const u32 every = lockstep_every();
    static thread_local u32 ls_n = 0;
    DispatchRec* const ring = t_ring;
    u32& ring_n = t_ring_n;
    u32& job_claimed = t_job_claimed;
    try {
        for (;;) {
            if (RFOM_UNLIKELY(c.stop_request.load(std::memory_order_relaxed))) { result = Exit::Requested; break; }
            const u32 pc = c.pc & 0x3FFFC;
            const u32 id = find(c, pc);
            c.st_dispatch++;
            if (RFOM_UNLIKELY((c.st_dispatch & 0xFFFF) == 0)) report_stats(c);
            if (RFOM_LIKELY(id != ~0u)) {
                if (RFOM_UNLIKELY(job_claimed) && pc >= 0x3580) {  // (the job's own code: past the kernel and the policy module)
                    jobtrace(8, job_claimed - 1, pc, g_set->fns[id].start);
                    jobtrace(9, job_claimed - 1, ls_read32(c, pc), c.reloc);
                    // the job program: the first two words of its image (four ila words unique per program; compiled base 0x4000 + d)
                    jobtrace(10, job_claimed - 1, ls_read32(c, (0x4000u + c.reloc) & kLsMask), ls_read32(c, (0x4004u + c.reloc) & kLsMask));
                    job_claimed = 0;
                }
                c.call_depth = 0;
                from_compiled = true;
                const u64 interrupts = c.interrupts_taken;
                const u64 ex0 = c.executed;
                const u32 r = RFOM_UNLIKELY(every && ++ls_n % every == 0) ? lockstep_call(c, id, pc) : g_set->fns[id].code(c, pc);
                if (RFOM_UNLIKELY(g_disp_hist)) {
                    static thread_local DispHist* h = nullptr;
                    if (!h) h = &disp_hist(c);
                    h->count[pc >> 2]++;
                    h->instr[pc >> 2] += c.executed - ex0;
                    h->ret[pc >> 2] = r;
                }
                from_compiled = false;
                ring[ring_n++ % kRing] = {pc, g_set->fns[id].start, r, u32(c.interrupts_taken), c.executed};
                // Compiled code continuing at LS 0 without an interrupt: a return / branch to 0
                // (the stalled-game case: a raw SPU ran into the zero word below its program).
                if (RFOM_UNLIKELY(r == 0 && c.interrupts_taken == interrupts)) {
                    log(Log::Warn, "spu %s: compiled code continued at LS 0 from the block at %05X (entered at %05X; $0=%05X $1=%05X $3=%08X)",
                        c.name.c_str(), c.pc, pc, c.gpr[0].w[3], c.gpr[1].w[3], c.gpr[3].w[3]);
                    dump_fault_now(c, "continued at LS 0");
                    std::string regs;
                    for (u32 r : {2u, 4u, 5u, 6u, 7u, 80u, 81u, 82u, 83u, 84u, 85u, 86u, 87u, 88u, 89u}) {
                        char s[24];
                        std::snprintf(s, sizeof s, " $%u=%08X", r, c.gpr[r].w[3]);
                        regs += s;
                    }
                    log(Log::Warn, "spu %s: registers%s", c.name.c_str(), regs.c_str());
                    report_stale_blocks(c);
                }
                if (RFOM_LIKELY(r < kLsSize)) { c.pc = r; continue; }
                if (r & kRetExit) { result = Exit(r & 0xFF); break; }
                c.pc = r & 0x3FFFC;
                if (r & kRetMiss) continue;  // another candidate, or the interpreter
            } else {
                c.st_misses++;
                note_miss(c, pc);
                if (RFOM_UNLIKELY(pc == g_pc_snap.pc) && ls_read32(c, pc) == g_pc_snap.word) take_pc_snapshot(c);
            }
            const u64 before = c.executed;
            const Exit e = run_interpreter(c, true);
            ring[ring_n++ % kRing] = {pc, ~0u, c.pc, u32(c.interrupts_taken), c.executed};
            c.interpreted += c.executed - before;
            if (e != Exit::Block) { result = e; break; }
        }
    } catch (Exit e) {
        result = e;
        if (from_compiled && (e == Exit::Halt || e == Exit::Fault))
            log(Log::Error, "SPU %s (%08X): faulted in recompiled code at LS %05X: %s", c.name.c_str(), c.id, c.pc, c.fault.c_str());
    }
    _mm_setcsr(saved_csr);
    return result;
}

// RFOM_SPU_NATIVE=0: native kernels off (spu_recomp.hpp)
namespace rc {
bool g_native_on = !env_is("RFOM_SPU_NATIVE", '0');
}  // namespace rc

} // namespace rfom::spu

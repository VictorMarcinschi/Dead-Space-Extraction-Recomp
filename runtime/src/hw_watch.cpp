// Hardware data watchpoints over guest memory (debugging; env RFOM_HW_WATCH="addr:len[:w][,...]",
// hex guest addresses, len 1/2/4/8 and aligned to it, up to 4; ":w" = writes only, default reads
// and writes). Every host thread that registers with prof::thread_begin gets the x86 debug
// registers set, so PPU threads, SPU threads and HLE code all report. Each hit records the host
// instruction after the access and a few host frames; every 10 s (RFOM_HW_WATCH_EVERY) the sites
// seen since the start are printed with the recompiled guest function they are in, its callers,
// the hit count and the watched value after the last hit. RFOM_HW_WATCH_FILE=<path> re-reads the
// list from a file whenever it changes (watch a running game). Generated code has no line info: to
// find the guest instruction, look in that function for an access at the watched offset.
#include "modules.hpp"
#include <rfom/runtime.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#endif

namespace rfom {

std::vector<std::pair<u64, u32>> function_host_addresses();  // runtime.cpp

namespace hwwatch {
#ifdef _WIN32
namespace {

struct Watch { u32 addr = 0, len = 0; bool write_only = false; };
std::vector<Watch> g_watches;
bool g_on = false;
std::mutex g_threads_mutex;
std::vector<HANDLE> g_threads;  // every thread armed so far (re-armed when the watch file changes)

constexpr int kFrames = 4;
constexpr u32 kSlots = 4096;
struct Site {
    std::atomic<u64> rip{0};
    std::atomic<u64> hits{0};
    u64 frames[kFrames] = {};
    u32 guest_bt[8] = {};  // PPU threads: saved LRs along the guest back chain at the first hit
    u32 guest_r[3] = {};   // and r3, r4, r31 then
    std::atomic<u32> which{0};
};
Site g_sites[kSlots];
std::atomic<u64> g_lost{0};
thread_local const u32* t_spu_pc = nullptr;  // SPU threads: their program counter (prof::thread_begin)
thread_local const u8* t_spu_ls = nullptr;   // and their local store (set_spu_ls)
thread_local const u8* t_spu_gpr = nullptr;  // and registers (128 x 16 bytes, host layout)
// RFOM_HW_WATCH_LS=<dir under gamedata>: the local store of the first SPU hit after each new
// watch list, written as <dir>/hw_ls_<pc>.bin (256 KB, then the 128 registers as 16 bytes each in the host v128 layout: word 3 = preferred slot; game code: gamedata only).
std::string g_ls_dir;
u8 g_ls_snap[0x40000 + 128 * 16];
std::atomic<int> g_ls_state{0};  // 0 armed, 1 copying, 2 ready to write, 3 written
u32 g_ls_pc = 0;

// The most recent hits in order: site, value of the watch that fired (after the access), SPU pc.
struct Recent { u32 site, value, spu_pc, which; };
constexpr u32 kRecent = 64;
Recent g_recent[kRecent];
std::atomic<u32> g_recent_n{0};

u32 peek_word(u32 which);

void record(u64 rip, const CONTEXT* c, u32 which) {
    u32 h = u32((rip * 0x9E3779B97F4A7C15ull) >> 52) % kSlots;
    for (u32 i = 0; i < 64; i++, h = (h + 1) % kSlots) {
        Site& s = g_sites[h];
        u64 cur = s.rip.load(std::memory_order_acquire);
        if (cur == 0) {
            if (!s.rip.compare_exchange_strong(cur, rip)) {
                if (cur != rip) continue;
            } else {
                // first hit at this site: keep a few host frames (function starts)
                CONTEXT u = *c;
                for (int f = 0; f < kFrames && u.Rip; f++) {
                    DWORD64 image = 0;
                    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(u.Rip, &image, nullptr);
                    if (!rf) break;
                    s.frames[f] = image + rf->BeginAddress;
                    PVOID hd;
                    DWORD64 fr;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, u.Rip, rf, &u, &hd, &fr, nullptr);
                }
                // guest back chain (host frames lose tail calls and folded functions): caller's
                // frame at +0, saved LR at +16
                if (const PPUContext* g = current_guest_context()) {
                    s.guest_r[0] = u32(g->r[3]), s.guest_r[1] = u32(g->r[4]), s.guest_r[2] = u32(g->r[31]);
                    u32 sp = u32(g->r[1]);
                    for (int d = 0; d < 8 && sp && mem::is_committed(sp) && mem::is_committed(sp + 7); d++) {
                        u32 next = u32(ld64(mem::base(), sp));
                        if (next <= sp || !mem::is_committed(next + 23)) break;
                        s.guest_bt[d] = u32(ld64(mem::base(), next + 16));
                        sp = next;
                    }
                }
            }
        } else if (cur != rip) {
            continue;
        }
        s.which.fetch_or(which, std::memory_order_relaxed);
        s.hits.fetch_add(1, std::memory_order_relaxed);
        u32 k = g_recent_n.fetch_add(1, std::memory_order_relaxed) % kRecent;
        g_recent[k] = {h, peek_word(which), t_spu_pc ? *t_spu_pc : ~0u, which};
        int st = 0;
        if (t_spu_ls && !g_ls_dir.empty() && g_ls_state.compare_exchange_strong(st, 1)) {
            std::memcpy(g_ls_snap, t_spu_ls, 0x40000);
            if (t_spu_gpr) std::memcpy(g_ls_snap + 0x40000, t_spu_gpr, 128 * 16);
            g_ls_pc = t_spu_pc ? *t_spu_pc : 0;
            g_ls_state = 2;
        }
        return;
    }
    g_lost.fetch_add(1, std::memory_order_relaxed);
}

thread_local bool t_in_handler = false;

LONG CALLBACK on_exception(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    u32 which = u32(c->Dr6 & 0xF);
    if (!which) return EXCEPTION_CONTINUE_SEARCH;
    // a read watch fires again when the handler reads the watched value (peek_word)
    if (!t_in_handler) {
        t_in_handler = true;
        record(c->Rip, c, which);
        t_in_handler = false;
    }
    c->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

std::vector<Watch> parse(const char* e) {
    std::vector<Watch> out;
    for (const char* p = e; *p && out.size() < 4;) {
        Watch w;
        char* end;
        w.addr = u32(std::strtoul(p, &end, 16));
        if (*end == ':') w.len = u32(std::strtoul(end + 1, &end, 10));
        if (*end == ':') { w.write_only = end[1] == 'w'; end += 2; }
        if (w.len == 1 || w.len == 2 || w.len == 4 || w.len == 8) {
            w.addr &= ~(w.len - 1);
            out.push_back(w);
        }
        while (*end == '\r' || *end == '\n' || *end == ' ') end++;
        p = *end ? end + 1 : end;
    }
    return out;
}

void arm(HANDLE th) {
    if (GetThreadId(th) == GetCurrentThreadId()) return;
    if (SuspendThread(th) == DWORD(-1)) return;
    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(th, &c)) {
        u64 dr7 = 0;
        for (size_t i = 0; i < g_watches.size(); i++) {
            const Watch& w = g_watches[i];
            (&c.Dr0)[i] = u64(uintptr_t(mem::base())) + w.addr;
            u64 rw = w.write_only ? 1 : 3, ln = w.len == 1 ? 0 : w.len == 2 ? 1 : w.len == 8 ? 2 : 3;
            dr7 |= 1ull << (2 * i) | rw << (16 + 4 * i) | ln << (18 + 4 * i);
        }
        for (size_t i = g_watches.size(); i < 4; i++) (&c.Dr0)[i] = 0;
        c.Dr7 = dr7;
        SetThreadContext(th, &c);
    }
    ResumeThread(th);
}

std::string fmt_text(const char* f, ...) {
    char buf[256];
    va_list a;
    va_start(a, f);
    std::vsnprintf(buf, sizeof buf, f, a);
    va_end(a);
    return buf;
}

u32 peek(const Watch& w) {
    const u8* p = mem::base() + w.addr;
    u32 v = 0;
    for (u32 i = 0; i < std::min<u32>(w.len, 4); i++) v = v << 8 | p[i];
    return v;
}
u32 peek_word(u32 which) {  // the first watch whose bit is set in DR6 (no lock: exception context)
    for (size_t i = 0; i < g_watches.size() && i < 4; i++)
        if (which >> i & 1) return peek(g_watches[i]);
    return 0;
}

// Host symbol (runtime functions; this executable's PDB) for addresses outside recompiled code.
std::string host_symbol(u64 a) {
    alignas(SYMBOL_INFO) char sbuf[sizeof(SYMBOL_INFO) + 256];
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(sbuf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 disp = 0;
    if (SymFromAddr(GetCurrentProcess(), a, &disp, sym)) return fmt_text("%s+%llX", sym->Name, (unsigned long long)disp);
    return fmt_text("host %llX", (unsigned long long)a);
}

void reporter(double every) {
    std::vector<std::pair<u64, u32>> funcs;  // filled after the first interval: the table exists once the ELF is loaded
    std::unordered_map<u64, u32> exact;
    u64 lo = ~0ull, hi = 0;
    auto guest_fn = [&](u64 a, u64* start) -> u32 {  // the recompiled function containing host address a
        if (a < lo || a > hi + 0x100000) return 0;
        auto it = std::upper_bound(funcs.begin(), funcs.end(), std::make_pair(a, ~0u));
        if (it == funcs.begin()) return 0;
        *start = std::prev(it)->first;
        return std::prev(it)->second;
    };
    for (;;) {
        precise_sleep_for(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(every)));
        if (funcs.empty()) {
            funcs = function_host_addresses();
            std::sort(funcs.begin(), funcs.end());
            exact = std::unordered_map<u64, u32>(funcs.begin(), funcs.end());
            if (!funcs.empty()) { lo = funcs.front().first; hi = funcs.back().first; }
            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
            SymInitialize(GetCurrentProcess(), nullptr, TRUE);
        }
        struct Row { u64 hits, rip; u32 which; const Site* s; };
        std::vector<Row> rows;
        for (const Site& s : g_sites)
            if (u64 r = s.rip.load()) rows.push_back({s.hits.load(), r, s.which.load(), &s});
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.hits > b.hits; });
        std::string vals;
        {
            std::lock_guard<std::mutex> lk(g_threads_mutex);
            if (g_watches.empty()) continue;
            for (const Watch& w : g_watches) vals += fmt_text(" %08X=%0*X", w.addr, int(std::min<u32>(w.len, 4) * 2), peek(w));
        }
        log(Log::Info, "hw watch: %zu sites (%llu hits lost), now%s", rows.size(), (unsigned long long)g_lost.load(), vals.c_str());
        for (size_t i = 0; i < rows.size() && i < 40; i++) {
            const Row& r = rows[i];
            std::string callers;
            for (int f = 1; f < kFrames && r.s->frames[f]; f++) {
                auto it = exact.find(r.s->frames[f]);
                callers += it != exact.end() ? fmt_text(" <- %08X", it->second) : " <- " + host_symbol(r.s->frames[f]);
            }
            u64 start = 0;
            u32 g = guest_fn(r.rip, &start);
            std::string where = g ? fmt_text("guest %08X +%llX", g, (unsigned long long)(r.rip - start)) : host_symbol(r.rip);
            log(Log::Info, "hw watch:   %8llu x  watch %X  in %s%s", (unsigned long long)r.hits, r.which, where.c_str(), callers.c_str());
            if (r.s->guest_bt[0]) {
                std::string bt;
                for (u32 lr : r.s->guest_bt) if (lr) bt += fmt_text(" %08X", lr);
                log(Log::Info, "hw watch:              first hit: r3 %08X r4 %08X r31 %08X, guest bt:%s", r.s->guest_r[0],
                    r.s->guest_r[1], r.s->guest_r[2], bt.c_str());
            }
        }
        // the last hits in order (site = row above by host address)
        u32 n = g_recent_n.load();
        std::string seq;
        for (u32 i = n > 24 ? n - 24 : 0; i < n; i++) {
            const Recent& e = g_recent[i % kRecent];
            u64 start = 0;
            u64 rip = g_sites[e.site].rip.load();
            u32 g = guest_fn(rip, &start);
            seq += g ? fmt_text("  [%X %08X+%llX=%08X]", e.which, g, (unsigned long long)(rip - start), e.value)
                     : fmt_text("  [%X spu pc %05X=%08X]", e.which, e.spu_pc, e.value);
        }
        log(Log::Info, "hw watch: last hits:%s", seq.c_str());
        if (g_ls_state == 2) {
            std::string path = fmt_text("%s/hw_ls_%05X.bin", g_ls_dir.c_str(), g_ls_pc);
            if (FILE* f = std::fopen(path.c_str(), "wb")) { std::fwrite(g_ls_snap, 1, sizeof g_ls_snap, f); std::fclose(f); }
            log(Log::Info, "hw watch: SPU local store at the first SPU hit (pc %05X) -> %s", g_ls_pc, path.c_str());
            g_ls_state = 3;
        }
    }
}

} // namespace

void log_watches() {
    for (const Watch& w : g_watches) log(Log::Info, "hw watch: %08X len %u %s", w.addr, w.len, w.write_only ? "writes" : "reads + writes");
}

// RFOM_HW_WATCH_FILE=<path>: the watch list (same syntax) is read from that file whenever it
// changes, so a watch can be set on a running game (e.g. on an address found by scanning its
// memory). The hit table starts over with each new list.
void file_watcher(std::string path) {
    std::string last;
    for (;;) {
        precise_sleep_for(std::chrono::milliseconds(500));
        std::string text;
        if (FILE* f = std::fopen(path.c_str(), "rb")) {
            char buf[512];
            size_t n = std::fread(buf, 1, sizeof buf - 1, f);
            std::fclose(f);
            text.assign(buf, n);
        }
        if (text == last) continue;
        last = text;
        std::vector<Watch> w = parse(text.c_str());
        std::lock_guard<std::mutex> lk(g_threads_mutex);
        g_watches = w;
        for (Site& s : g_sites) { s.rip = 0; s.hits = 0; s.which = 0; std::memset(s.frames, 0, sizeof s.frames); }
        g_recent_n = 0;
        g_ls_state = 0;
        for (HANDLE th : g_threads) arm(th);
        log(Log::Info, "hw watch: %zu watches from %s, %zu threads armed", w.size(), path.c_str(), g_threads.size());
        log_watches();
    }
}

void init() {
    const char* e = std::getenv("RFOM_HW_WATCH");
    const char* file = std::getenv("RFOM_HW_WATCH_FILE");
    if ((!e || !*e) && (!file || !*file)) return;
    if (e) g_watches = parse(e);
    if (const char* d = std::getenv("RFOM_HW_WATCH_LS")) g_ls_dir = d;
    g_on = true;
    AddVectoredExceptionHandler(1, on_exception);
    const char* ev = std::getenv("RFOM_HW_WATCH_EVERY");
    double every = ev && *ev ? std::strtod(ev, nullptr) : 10.0;
    std::thread(reporter, std::max(1.0, every)).detach();
    if (file && *file) std::thread(file_watcher, std::string(file)).detach();
    log_watches();
}

// Sets the debug registers of the calling thread (from a helper thread: a thread cannot
// reliably change its own context) and keeps its handle for later re-arming.
void thread_arm(const u32* spu_pc) {
    if (!g_on) return;
    t_spu_pc = spu_pc;
    HANDLE th = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &th,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0);
    if (!th) return;
    std::lock_guard<std::mutex> lk(g_threads_mutex);
    g_threads.push_back(th);
    if (!g_watches.empty()) std::thread(arm, th).join();
}
void set_spu_ls(const u8* ls, const void* gpr) { t_spu_ls = ls; t_spu_gpr = static_cast<const u8*>(gpr); }
#else
void init() {}
void thread_arm(const u32*) {}
void set_spu_ls(const u8*, const void*) {}
#endif
} // namespace hwwatch
} // namespace rfom

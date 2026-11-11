// Sampling profiler (env RFOM_PROFILE="start:seconds[:hz]", times in seconds after process start,
// or "key:seconds[:hz]" = a window on every F9 press / RFOM_PROFILE_TRIGGER file;
// default 200 Hz: at 1 kHz the sampling itself slowed gameplay from ~23 to ~1 fps).
// Host threads that run guest code or emulation register themselves with prof::thread_begin.
// During the window a sampler thread reads each registered thread's CPU time and, when the
// thread used CPU since the previous tick, suspends it, unwinds its host stack and resumes it.
// Host frames map to recompiled guest functions (FuncEntry table) or to host symbols
// (dbghelp, after the window). SPU threads also record the SPU program counter.
// The report (per-thread CPU use, hottest leaf functions, hottest guest functions including
// callees, hottest SPU addresses) goes to stderr.
#include "modules.hpp"
#include <rfom/runtime.hpp>
#include <rfom/spu.hpp>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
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

// Host address of every recompiled function's code -> its guest address (runtime.cpp).
std::vector<std::pair<u64, u32>> function_host_addresses();

namespace prof {
#ifdef _WIN32
namespace {

constexpr int kMaxFrames = 64;
constexpr ULONG64 kBusyCycles = 200000;  // ~40 us at 5 GHz

struct Thread {
    std::string name;
    HANDLE handle = nullptr;
    DWORD tid = 0;
    const u32* guest_pc = nullptr;
    const u64* guest_count = nullptr;  // instructions executed (SPU)
    u64 count_start = 0, count_end = 0;
    bool alive = true;
    ULONG64 cycles = 0;          // QueryThreadCycleTime at the previous tick
    u64 cpu_start = 0, cpu_end = 0;  // user+kernel time (100 ns) at window start / end (or exit)
    u32 running = 0, idle = 0;   // ticks with / without CPU use
    std::unordered_map<u64, u32> leaf;      // host function start (or raw address | 1) -> samples
    std::unordered_map<u64, u32> inclusive; // host function start of guest functions on the stack
    std::unordered_map<u32, u32> spu_pc;
    std::unordered_map<u64, u32> rip;       // exact leaf address (source lines in the report)
    // Nearest runtime function (this executable, not recompiled) below the leaf, with the
    // nearest guest function below that: what a thread waits in, and who called it.
    std::map<std::pair<u64, u32>, u32> via;
    // Innermost guest function on the stack with the guest function that called it (who sits in a wait loop).
    std::map<std::pair<u32, u32>, u32> from;
};

std::mutex g_mutex;
std::vector<std::unique_ptr<Thread>> g_threads;
thread_local Thread* t_me = nullptr;
bool g_enabled = false, g_window = false;
u64 g_exe_lo = 0, g_exe_hi = 0;

u64 thread_cpu(HANDLE h) {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(h, &c, &e, &k, &u)) return 0;
    auto v = [](FILETIME f) { return u64(f.dwHighDateTime) << 32 | f.dwLowDateTime; };
    return v(k) + v(u);
}

// Unwinds a suspended thread's stack into frames[] (function starts; addresses without
// unwind data are stored | 1). No locks or allocation: the thread may hold the heap lock.
int unwind(CONTEXT c, u64* frames) {
    int n = 0;
    __try {
        while (n < kMaxFrames && c.Rip) {
            DWORD64 image = 0;
            PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(c.Rip, &image, nullptr);
            if (!rf) {
                frames[n++] = c.Rip | 1;
                c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);  // leaf function: return address on top
                c.Rsp += 8;
                continue;
            }
            frames[n++] = image + rf->BeginAddress;
            PVOID handler_data;
            DWORD64 frame;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, rf, &c, &handler_data, &frame, nullptr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

void sample_all(const std::unordered_map<u64, u32>& guest_of) {
    static u64 frames[kMaxFrames];
    std::lock_guard<std::mutex> lk(g_mutex);
    for (auto& t : g_threads) {
        if (!t->alive) continue;
        ULONG64 cyc = 0;
        QueryThreadCycleTime(t->handle, &cyc);
        // Threads that only woke briefly since the previous tick count as idle: suspending
        // every thread each tick disturbs the game's spin-wait hand-offs badly.
        bool used = cyc - t->cycles > kBusyCycles;
        t->cycles = cyc;
        if (!used) { t->idle++; continue; }
        if (SuspendThread(t->handle) == DWORD(-1)) continue;
        CONTEXT c{};
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        int n = GetThreadContext(t->handle, &c) ? unwind(c, frames) : 0;
        u32 spc = t->guest_pc ? *t->guest_pc : 0;
        ResumeThread(t->handle);
        t->running++;
        if (!n) continue;
        t->leaf[frames[0]]++;
        t->rip[c.Rip]++;
        // Each guest function once per sample, however deep the recursion.
        u64 seen[kMaxFrames];
        int ns = 0;
        for (int i = 0; i < n; i++) {
            if (!guest_of.count(frames[i]) || std::find(seen, seen + ns, frames[i]) != seen + ns) continue;
            seen[ns++] = frames[i];
            t->inclusive[frames[i]]++;
        }
        if (ns) {
            u32 caller = ns > 1 ? guest_of.at(seen[1]) : 0;
            t->from[{guest_of.at(seen[0]), caller}]++;
        }
        if (t->guest_pc) t->spu_pc[spc & ~3u]++;
        for (int i = 0; i < n; i++) {
            u64 f = frames[i];
            if (f < g_exe_lo || f >= g_exe_hi || guest_of.count(f)) continue;
            u32 caller = 0;
            for (int j = i + 1; j < n && !caller; j++)
                if (auto it = guest_of.find(frames[j]); it != guest_of.end()) caller = it->second;
            t->via[{f, caller}]++;
            break;
        }
    }
}

std::string host_name(u64 addr, const std::unordered_map<u64, u32>& guest_of) {
    char buf[512];
    if (auto it = guest_of.find(addr); it != guest_of.end()) {
        std::snprintf(buf, sizeof buf, "guest %08X", it->second);
        return buf;
    }
    u64 a = addr & ~u64(1);
    alignas(SYMBOL_INFO) char sbuf[sizeof(SYMBOL_INFO) + 256];
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(sbuf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 disp = 0;
    HMODULE mod = nullptr;
    char mname[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(a), &mod)) {
        GetModuleFileNameA(mod, mname, MAX_PATH);
        if (const char* s = std::strrchr(mname, '\\')) std::memmove(mname, s + 1, std::strlen(s));
    }
    if (SymFromAddr(GetCurrentProcess(), a, &disp, sym))
        std::snprintf(buf, sizeof buf, "%s!%s%s", mname, sym->Name, (addr & 1) ? "+?" : "");
    else
        std::snprintf(buf, sizeof buf, "%s+%llX", mname, (unsigned long long)(a - u64(uintptr_t(mod))));
    return buf;
}

template <class K>
std::vector<std::pair<K, u32>> top(const std::unordered_map<K, u32>& m, size_t n) {
    std::vector<std::pair<K, u32>> v(m.begin(), m.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    if (v.size() > n) v.resize(n);
    return v;
}

void report(double secs, int hz, const std::unordered_map<u64, u32>& guest_of) {
    static const bool sym_ok = [] {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        return SymInitialize(GetCurrentProcess(), nullptr, TRUE) != FALSE;
    }();
    (void)sym_ok;
    std::lock_guard<std::mutex> lk(g_mutex);
    std::vector<Thread*> order;
    u64 total = 0;
    for (auto& t : g_threads) {
        if (t->alive) t->cpu_end = thread_cpu(t->handle);
        total += t->cpu_end - t->cpu_start;
        order.push_back(t.get());
    }
    std::sort(order.begin(), order.end(), [](Thread* a, Thread* b) { return a->cpu_end - a->cpu_start > b->cpu_end - b->cpu_start; });
    FILETIME pc, pe, pk, pu;
    GetProcessTimes(GetCurrentProcess(), &pc, &pe, &pk, &pu);
    std::fprintf(stderr, "[prof] ===== %.1f s window, %d Hz; registered threads used %.1f cores =====\n", secs, hz,
                 double(total) / 1e7 / secs);
    for (Thread* t : order) {
        double cpu = double(t->cpu_end - t->cpu_start) / 1e7 / secs * 100;
        if (cpu < 0.5 && t->running < 5) continue;
        std::fprintf(stderr, "[prof] %5.1f%% cpu  %-28s (%u running / %u idle ticks)", cpu, t->name.c_str(), t->running, t->idle);
        if (t->guest_count) {
            if (t->alive) t->count_end = *t->guest_count;
            std::fprintf(stderr, ", %.1f M guest instructions/s", double(t->count_end - t->count_start) / 1e6 / secs);
        }
        std::fprintf(stderr, "\n");
        double n = std::max<u32>(1, t->running);
        std::vector<std::pair<std::pair<u64, u32>, u32>> via(t->via.begin(), t->via.end());
        std::sort(via.begin(), via.end(), [](auto& a, auto& b) { return a.second > b.second; });
        for (size_t i = 0; i < via.size() && i < 8; i++)
            std::fprintf(stderr, "[prof]      via  %5.1f%%  %s <- guest %08X\n", via[i].second * 100 / n,
                         host_name(via[i].first.first, guest_of).c_str(), via[i].first.second);
        std::vector<std::pair<std::pair<u32, u32>, u32>> from(t->from.begin(), t->from.end());
        std::sort(from.begin(), from.end(), [](auto& a, auto& b) { return a.second > b.second; });
        for (size_t i = 0; i < from.size() && i < 12; i++)
            std::fprintf(stderr, "[prof]      from %5.1f%%  guest %08X <- guest %08X\n", from[i].second * 100 / n, from[i].first.first,
                         from[i].first.second);
        // RFOM_PROFILE_TOP=<n>: list n self entries (default 12) and at least n source lines (default 40): the long tail of
        // SPU workers is runtime and job code (with -DRFOM_SPU_LINE_INFO=ON the lines include generated_spu)
        static const size_t ntop = [] { const char* e = std::getenv("RFOM_PROFILE_TOP"); return e ? size_t(std::atoi(e)) : size_t(12); }();
        for (auto& [a, k] : top(t->leaf, ntop))
            std::fprintf(stderr, "[prof]      self %5.1f%%  %s\n", k * 100 / n, host_name(a, guest_of).c_str());
        for (auto& [a, k] : top(t->inclusive, 12))
            std::fprintf(stderr, "[prof]      incl %5.1f%%  %s\n", k * 100 / n, host_name(a, guest_of).c_str());
        for (auto& [a, k] : top(t->spu_pc, 16))
            std::fprintf(stderr, "[prof]      spu  %5.1f%%  LS %05X\n", k * 100 / n, a);
        // source lines of this executable's runtime code (not recompiled guest code: no line info)
        std::unordered_map<std::string, u32> lines;
        for (auto& [a, k] : t->rip) {
            if (a < g_exe_lo || a >= g_exe_hi) continue;
            IMAGEHLP_LINE64 li{};
            li.SizeOfStruct = sizeof li;
            DWORD disp = 0;
            if (!SymGetLineFromAddr64(GetCurrentProcess(), a, &disp, &li) || !li.FileName) continue;
            const char* f = std::strrchr(li.FileName, '\\');
            char key[300];
            std::snprintf(key, sizeof key, "%s:%lu", f ? f + 1 : li.FileName, li.LineNumber);
            lines[key] += k;
        }
        for (auto& [s, k] : top(lines, std::max<size_t>(40, ntop)))
            std::fprintf(stderr, "[prof]      line %5.1f%%  %s\n", k * 100 / n, s.c_str());
    }
    std::fflush(stderr);
}

void window(double secs, int hz, const std::unordered_map<u64, u32>& guest_of) {
    using namespace std::chrono;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        for (auto& t : g_threads) {
            t->cpu_start = t->alive ? thread_cpu(t->handle) : t->cpu_end;
            if (t->guest_count) t->count_start = *t->guest_count;
            QueryThreadCycleTime(t->handle, &t->cycles);
            t->running = t->idle = 0;
            t->leaf.clear();
            t->inclusive.clear();
            t->spu_pc.clear();
            t->rip.clear();
            t->via.clear();
            t->from.clear();
        }
        g_window = true;
    }
    log(Log::Info, "profiler: sampling %zu threads at %d Hz for %.0f s", g_threads.size(), hz, secs);
    auto t0 = steady_clock::now(), next = t0;
    auto period = duration_cast<nanoseconds>(duration<double>(1.0 / hz));
    while (steady_clock::now() - t0 < duration<double>(secs)) {
        sample_all(guest_of);
        next += period;
        precise_sleep_until(next);
    }
    report(duration<double>(steady_clock::now() - t0).count(), hz, guest_of);
    // with RFOM_SPU_LS_DUMP: every SPU's local store, so the hottest LS addresses can be read
    if (const char* dir = std::getenv("RFOM_SPU_LS_DUMP")) {
        static int windows = 0;
        spu::dump_all_ls(std::string(dir) + "/prof" + std::to_string(windows++));
    }
    std::lock_guard<std::mutex> lk(g_mutex);
    g_window = false;
}

// start < 0 (RFOM_PROFILE="key:seconds[:hz]"): a window starts whenever F9 is pressed (any
// application in front) or the file named by RFOM_PROFILE_TRIGGER appears (it is deleted), as
// often as wanted — for profiling a spot reached in play.
void sampler(double start, double secs, int hz) {
    using namespace std::chrono;
    std::unordered_map<u64, u32> guest_of;
    if (start >= 0) {
        precise_sleep_for(duration_cast<nanoseconds>(duration<double>(start)));
        for (auto& [h, g] : function_host_addresses()) guest_of.emplace(h, g);
        window(secs, hz, guest_of);
        return;
    }
    const char* trig = std::getenv("RFOM_PROFILE_TRIGGER");
    const std::string trigger = trig ? trig : "";
    log(Log::Info, "profiler: F9%s%s starts a %.0f s window", trigger.empty() ? "" : " or the file ", trigger.c_str(), secs);
    for (;;) {
        bool go = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
        if (!go && !trigger.empty() && GetFileAttributesA(trigger.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileA(trigger.c_str());
            go = true;
        }
        if (!go) {
            precise_sleep_for(milliseconds(100));
            continue;
        }
        if (guest_of.empty())
            for (auto& [h, g] : function_host_addresses()) guest_of.emplace(h, g);
        window(secs, hz, guest_of);
        while (GetAsyncKeyState(VK_F9) & 0x8000) precise_sleep_for(milliseconds(100));
    }
}

} // namespace

void init() {
    const char* spec = std::getenv("RFOM_PROFILE");
    if (!spec || !*spec) return;
    double start = 0, secs = 10;
    int hz = 200;
    if (std::strncmp(spec, "key", 3) == 0) {
        start = -1;
        std::sscanf(spec + 3, ":%lf:%d", &secs, &hz);
    } else {
        std::sscanf(spec, "%lf:%lf:%d", &start, &secs, &hz);
    }
    hz = std::clamp(hz, 10, 5000);
    g_enabled = true;
    auto* exe = reinterpret_cast<const u8*>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(exe + reinterpret_cast<const IMAGE_DOS_HEADER*>(exe)->e_lfanew);
    g_exe_lo = u64(uintptr_t(exe));
    g_exe_hi = g_exe_lo + nt->OptionalHeader.SizeOfImage;
    std::thread(sampler, start, secs, hz).detach();
}

void thread_begin(const char* name, const u32* guest_pc, const u64* guest_count) {
    hwwatch::thread_arm(guest_pc);
    if (!g_enabled) return;
    auto t = std::make_unique<Thread>();
    t->name = name;
    t->tid = GetCurrentThreadId();
    t->guest_pc = guest_pc;
    t->guest_count = guest_count;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t->handle,
                    THREAD_QUERY_INFORMATION | THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_window) {
        t->cpu_start = thread_cpu(t->handle);
        QueryThreadCycleTime(t->handle, &t->cycles);
    }
    t_me = t.get();
    g_threads.push_back(std::move(t));
}

void thread_end() {
    if (!t_me) return;
    std::lock_guard<std::mutex> lk(g_mutex);
    t_me->cpu_end = g_window ? thread_cpu(t_me->handle) : t_me->cpu_start;
    if (t_me->guest_count) t_me->count_end = g_window ? *t_me->guest_count : t_me->count_start;
    t_me->alive = false;
    t_me = nullptr;
}
#else
void init() {}
void thread_begin(const char*, const u32* guest_pc, const u64*) { hwwatch::thread_arm(guest_pc); }
void thread_end() {}
#endif
} // namespace prof
} // namespace rfom

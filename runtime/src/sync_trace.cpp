// Timestamped event trace for latency analysis (env RFOM_SYNC_TRACE="start:seconds:file", times
// in seconds after process start). Threads record syscalls, HLE imports, SPURS kernel decisions
// and SPU DMA / events into a preallocated buffer while the window is open; at its end the
// buffer is written as text: "<ns> <thread> <kind> <name> <a> <b> <cycles>", preceded by "# thread
// <tag> <name>" lines and "# cycles_per_ms <n>". <cycles> is the recording thread's CPU cycle count for the kinds that
// bound an interval (syscalls, imports, SPURS dispatches and tasks, FIFO loops and flips; 0 for the others): the CPU
// time of an interval against its wall time says how long the thread was off the CPU (a busy PC), so a frame's
// critical path can be told from its starvation. Recording is a relaxed load when the window is closed.
#include <rfom/runtime.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
#endif

namespace rfom::strace {

namespace {

struct Entry {
    u64 ns;
    const char* name;
    u32 tid, a, b;
    char kind;
    u64 cycles;
};

constexpr size_t kCapacity = 4u << 20;  // 4 M events (~160 MB), allocated when tracing is set up
u64 g_tsc0 = 0, g_tsc1 = 0;             // the time-stamp counter when the window opened / closed (cycles per ms)
u64 g_ns0 = 0, g_ns1 = 0;
std::vector<Entry> g_buf;
std::atomic<size_t> g_next{0};
std::mutex g_names_mutex;
std::map<u32, std::string> g_names;
thread_local u32 t_tag = 0;
const auto g_t0 = std::chrono::steady_clock::now();

u64 now_ns() { return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_t0).count()); }

void write_out(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "w");
    if (!f) { log(Log::Warn, "sync trace: cannot write %s", path.c_str()); return; }
    {
        std::lock_guard<std::mutex> lk(g_names_mutex);
        for (auto& [tag, name] : g_names) std::fprintf(f, "# thread %08X %s\n", tag, name.c_str());
    }
    if (g_ns1 > g_ns0) std::fprintf(f, "# cycles_per_ms %.0f\n", double(g_tsc1 - g_tsc0) / (double(g_ns1 - g_ns0) / 1e6));
    size_t n = std::min(g_next.load(), kCapacity);
    for (size_t k = 0; k < n; k++) {
        const Entry& e = g_buf[k];
        std::fprintf(f, "%llu %08X %c %s %X %X %llu\n", (unsigned long long)e.ns, e.tid, e.kind, e.name ? e.name : "-", e.a, e.b, (unsigned long long)e.cycles);
    }
    std::fclose(f);
    log(Log::Info, "sync trace: %zu events written to %s%s", n, path.c_str(), g_next.load() > kCapacity ? " (buffer full)" : "");
}

} // namespace

std::atomic<bool> g_active{false};
std::atomic<u32> g_user_commands{0};  // counted by cell_gcm_sys.cpp (the trace's "user:<n>" trigger)

void init() {
    const char* spec = std::getenv("RFOM_SYNC_TRACE");
    if (!spec) return;
    double start = 0, secs = 0;
    char path[512] = {};
    if (std::sscanf(spec, "%lf:%lf:%511s", &start, &secs, path) != 3) { log(Log::Warn, "RFOM_SYNC_TRACE: expected start:seconds:file"); return; }
    g_buf.resize(kCapacity);
    std::string p = path;
    // RFOM_SYNC_TRACE_TRIGGER=<file>: the window opens when that file appears (and <start> seconds have passed), e.g.
    // some seconds after a level started, whenever that is (tools\load_time.ps1 -TraceInLevel).
    // RFOM_SYNC_TRACE_TRIGGER=user:<n>: at the n-th GCM user command (Killzone 2: one per frame once the level's
    // post-processing runs; the level start's first seconds have none).
    const char* trig = std::getenv("RFOM_SYNC_TRACE_TRIGGER");
    const std::string trigger = trig ? trig : "";
    std::thread([start, secs, p, trigger] {
        precise_sleep_until(g_t0 + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(start)));
        while (!trigger.empty()) {
            if (trigger.rfind("user:", 0) == 0) { if (g_user_commands.load() >= u32(std::atoi(trigger.c_str() + 5))) break; }
            else if (std::FILE* f = std::fopen(trigger.c_str(), "rb")) { std::fclose(f); break; }
            precise_sleep_for(std::chrono::milliseconds(20));
        }
        log(Log::Info, "sync trace: recording for %.1f s", secs);
#ifdef _WIN32
        g_tsc0 = __rdtsc();
#endif
        g_ns0 = now_ns();
        g_active.store(true);
        precise_sleep_for(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(secs)));
        g_active.store(false);
#ifdef _WIN32
        g_tsc1 = __rdtsc();
#endif
        g_ns1 = now_ns();
        precise_sleep_for(std::chrono::milliseconds(50));  // let in-flight recorders finish
        write_out(p);
    }).detach();
}

void set_thread(u32 tag, const std::string& name) {
    t_tag = tag;
    std::lock_guard<std::mutex> lk(g_names_mutex);
    g_names[tag] = name;
}

void record(char kind, const char* name, u32 a, u32 b) {
    size_t k = g_next.fetch_add(1, std::memory_order_relaxed);
    if (k >= kCapacity) return;
    u64 cycles = 0;
#ifdef _WIN32
    switch (kind) {  // (the kinds that bound an interval: see the header comment)
    case 'S': case 's': case 'I': case 'i': case 'K': case 'k': case 'T': case 't': case 'J': case 'j': case 'F': case 'W': case 'u': case 'H': case 'h':
    case 'Z': case 'z': case 'B': case 'b':
        QueryThreadCycleTime(GetCurrentThread(), &cycles);
        break;
    default: break;
    }
#endif
    g_buf[k] = {now_ns(), name, t_tag, a, b, kind, cycles};
}

} // namespace rfom::strace

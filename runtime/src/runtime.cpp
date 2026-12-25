#include "modules.hpp"
#include <rfom/runtime.hpp>
#include <rfom/settings.hpp>
#include <rfom/lv2.hpp>
#include <rfom/spu.hpp>
#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <cfenv>
#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <cpuid.h>
#define __cpuid(r, leaf) __cpuid_count(leaf, 0, (r)[0], (r)[1], (r)[2], (r)[3])
#define __cpuidex(r, leaf, sub) __cpuid_count(leaf, sub, (r)[0], (r)[1], (r)[2], (r)[3])
#endif
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#else
#include <sys/mman.h>
#endif

namespace rfom {

// ---------------------------------------------------------------------------
// Logging
static Log g_log_level = Log::Info;
void set_log_level(Log lvl) { g_log_level = lvl; }
void log(Log lvl, const char* fmt, ...) {
    if (lvl < g_log_level) return;
    static const char* tags[] = {"trace", "info", "warn", "error"};
    static std::mutex m;
    // RFOM_LOG_TIME=1: seconds since the first log line in front of every line (load-time measurements).
    static const bool stamp = [] { const char* e = std::getenv("RFOM_LOG_TIME"); return e && *e && *e != '0'; }();
    static const auto t0 = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lk(m);
    if (stamp) std::fprintf(stderr, "%9.3f ", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    std::fprintf(stderr, "[%s] ", tags[int(lvl)]);
    va_list ap; va_start(ap, fmt); std::vfprintf(stderr, fmt, ap); va_end(ap);
    std::fputc('\n', stderr);
}
// ---------------------------------------------------------------------------
// Test-run events (RFOM_EVENTS)
namespace rsx { void capture_request(u32 frames = 0, bool shot = false); }
std::atomic<u64> g_event_flip{0};
static FILE* event_file() {
    static FILE* f = [] {
        const char* e = std::getenv("RFOM_EVENTS");
        FILE* h = e && *e ? std::fopen(e, "ab") : nullptr;
        if (e && *e && !h) log(Log::Warn, "events: cannot open %s", e);
        return h;
    }();
    return f;
}
bool events_on() { return event_file() != nullptr; }
void event(const char* kind, const char* fields, ...) {
    FILE* f = event_file();
    if (!f) return;
    static const auto t0 = std::chrono::steady_clock::now();
    char buf[1024];
    int n = 0;
    if (fields) {
        va_list ap; va_start(ap, fields); n = std::vsnprintf(buf, sizeof buf, fields, ap); va_end(ap);
    }
    static std::mutex m;
    std::lock_guard<std::mutex> lk(m);
    std::fprintf(f, "{\"t\":%.3f,\"flip\":%llu,\"kind\":\"%s\"%s%.*s}\n",
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
                 (unsigned long long)g_event_flip.load(std::memory_order_relaxed), kind, n > 0 ? "," : "", n > 0 ? std::min(n, int(sizeof buf) - 1) : 0, buf);
    std::fflush(f);
}
bool event_capture() {
    static const u32 limit = [] { const char* e = std::getenv("RFOM_EVENT_CAPTURES"); return e ? u32(std::atoi(e)) : 0u; }();
    static std::atomic<u32> taken{0};
    static std::atomic<s64> last_ms{-1000000};
    if (!limit || !events_on()) return false;
    const s64 now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    s64 prev = last_ms.load();
    if (now - prev < 30000 || taken.load() >= limit || !last_ms.compare_exchange_strong(prev, now)) return false;
    taken++;
    rsx::capture_request();
    event("capture", "\"n\":%u", taken.load());
    return true;
}
// ---------------------------------------------------------------------------
// Sleeping
void precise_sleep_until(std::chrono::steady_clock::time_point t) {
    using namespace std::chrono;
#ifdef _WIN32
    // One high-resolution waitable timer per thread: ~0.5 ms granularity (Windows 10 1803+).
    thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    constexpr auto kSpin = microseconds(600);  // what the timer may overshoot by
    auto left = t - steady_clock::now();
    if (left <= nanoseconds(0)) { SwitchToThread(); return; }
    // Very short sleeps (<= 50 us) yield up to the deadline: a timer wait took ~0.5 ms, and R3's
    // SPU job wait (SpuJob::SyncJob, guest 0x0082C190) polls with usleep(30) after its first
    // millisecond, so every longer job wait overshot by up to half a millisecond (4K profile k4_b:
    // the main thread waiting there while the SPUs were half idle).
    static const bool short_spin = [] { const char* e = std::getenv("RFOM_SHORT_SLEEP_SPIN"); return !(e && *e == '0'); }();
    if (short_spin && left <= microseconds(50)) {
        // RFOM_SHORT_SLEEP_PAUSE=1 (opt-in, Killzone 2 2026-11-10): pause instead of yielding. A yield hands the core to
        // any ready thread of the machine: the game's usleep(1) job polls and its usleep(30) wait for the RSX label took
        // 100-1,350 us each while other processes were busy (RFOM_USLEEP_STATS), on the critical path of every frame.
        static const ab::Switch pause = ab::make("RFOM_SHORT_SLEEP_PAUSE", false);
        if (pause.on()) { while (steady_clock::now() < t) _mm_pause(); return; }
        while (steady_clock::now() < t) SwitchToThread();
        return;
    }
    if (!timer) { std::this_thread::sleep_until(t); return; }
    // Short sleeps: one timer wait (~0.5 ms) instead of burning a core in a guest polling loop.
    // Long sleeps: wait until shortly before the deadline, then yield up to it.
    auto wait = left < 2 * kSpin ? left : left - kSpin;
    LARGE_INTEGER due;
    due.QuadPart = -std::max<LONGLONG>(1, duration_cast<nanoseconds>(wait).count() / 100);
    if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) WaitForSingleObject(timer, INFINITE);
    else std::this_thread::sleep_until(t);
    if (left >= 2 * kSpin)
        while (steady_clock::now() < t) SwitchToThread();
#else
    std::this_thread::sleep_until(t);
#endif
}
void precise_sleep_for(std::chrono::nanoseconds d) { precise_sleep_until(std::chrono::steady_clock::now() + d); }

// A/B switches (runtime.hpp)
namespace ab {
std::atomic<bool> g_phase{false};
bool g_any = false;
namespace {
const char* spec() { static const char* e = std::getenv("RFOM_AB"); return e && *e ? e : nullptr; }
s64 period_ms() {
    static const s64 v = [] { const char* c = spec() ? std::strrchr(spec(), ':') : nullptr; const s64 p = c ? std::atoll(c + 1) : 0; return p > 0 ? p : 1000; }();
    return v;
}
}  // namespace
Switch make(const char* env_name, bool default_on) {
    Switch s;
    const char* e = std::getenv(env_name);
    s.fixed = e && *e ? *e != '0' : default_on;
    if (const char* list = spec()) {
        const size_t n = std::strlen(env_name);
        for (const char* p = list; (p = std::strstr(p, env_name)) != nullptr; p += n) {
            const bool starts = p == list || p[-1] == ',', ends = p[n] == 0 || p[n] == ',' || p[n] == ':';
            if (starts && ends) { s.alternates = true; g_any = true; break; }  // (no log here: switches are made in static initialisers too)
        }
    }
    return s;
}
void at_flip() {
    if (!g_any) return;
    static const auto t0 = [] { log(Log::Info, "RFOM_AB: %s, the switches listed alternate every %lld ms", spec(), (long long)period_ms()); return std::chrono::steady_clock::now(); }();
    const s64 ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    g_phase.store(((ms / period_ms()) & 1) != 0, std::memory_order_relaxed);
}
}  // namespace ab

void init_host_timers() {
#ifdef _WIN32
    // Per-process request (winmm); makes condition-variable timeouts ~1 ms instead of ~15.6 ms.
    if (HMODULE m = LoadLibraryW(L"winmm.dll"))
        if (auto begin = reinterpret_cast<UINT(WINAPI*)(UINT)>(GetProcAddress(m, "timeBeginPeriod"))) begin(1);
#endif
}

// RFOM_CHAOS="<per mille>:<max us>" (testing): at each synchronisation point (PPU lwarx/ldarx,
// stwcx./stdcx., every SPU MFC command, after getllar) delay with that probability for a random
// 1..max us (spinning with yields; sleeping above 1 ms). Seeded per thread; off unless set.
bool g_chaos = false;
static u32 g_chaos_permille = 0, g_chaos_max_us = 0;
static std::atomic<u64> g_chaos_hits{0};
void init_chaos() {
    const char* e = std::getenv("RFOM_CHAOS");
    if (!e) return;
    unsigned pm = 0, us = 0;
    if (std::sscanf(e, "%u:%u", &pm, &us) != 2 || !pm || !us) { log(Log::Warn, "RFOM_CHAOS=\"%s\": expected <per mille>:<max us>", e); return; }
    g_chaos_permille = std::min(pm, 1000u);
    g_chaos_max_us = us;
    g_chaos = true;
    log(Log::Info, "RFOM_CHAOS: %u per mille of sync points delayed by up to %u us", g_chaos_permille, g_chaos_max_us);
}
void chaos_delay(int /*site*/) {
    thread_local u64 s = 0x9E3779B97F4A7C15ull ^ u64(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    s ^= s << 13; s ^= s >> 7; s ^= s << 17;  // xorshift64
    if (s % 1000 >= g_chaos_permille) return;
    const u32 us = 1 + u32((s >> 20) % g_chaos_max_us);
    g_chaos_hits.fetch_add(1, std::memory_order_relaxed);
    if (us >= 1000) { std::this_thread::sleep_for(std::chrono::microseconds(us)); return; }
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
}

void init_host_power() {
    init_chaos();
#ifdef _WIN32
    // Like any game: no display power-off or idle sleep while the game runs (there is no
    // keyboard/mouse input during controller play or unattended test runs). Windows drops
    // the request when the process exits.
    if (!SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED))
        log(Log::Warn, "could not keep the display on (SetThreadExecutionState failed)");
#endif
}

bool check_host_cpu() {
#if defined(_M_X64) || defined(__x86_64__)
    int r1[4], r7[4] = {};
    __cpuid(r1, 1);
    int max_leaf[4];
    __cpuid(max_leaf, 0);
    if (max_leaf[0] >= 7) __cpuidex(r7, 7, 0);
    const bool osxsave = (r1[2] >> 27) & 1, avx = (r1[2] >> 28) & 1, fma = (r1[2] >> 12) & 1;
    const bool avx2 = (r7[1] >> 5) & 1;
    const bool os_ymm = osxsave && (_xgetbv(0) & 6) == 6;  // the OS saves XMM/YMM state
    if (avx && avx2 && fma && os_ymm) return true;
    std::fprintf(stderr,
                 "This build needs an x86-64 CPU with AVX2 and FMA3 (Intel Core 4th generation \"Haswell\" or newer, "
                 "AMD Ryzen or newer).\nMissing:%s%s%s%s\n",
                 avx ? "" : " AVX", avx2 ? "" : " AVX2", fma ? "" : " FMA3", os_ymm ? "" : " (OS support for AVX state)");
    return false;
#else
    return true;
#endif
}

// ---------------------------------------------------------------------------
// Host processes
std::string host_exe_dir() {
#ifdef _WIN32
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, DWORD(std::size(buf)));
    auto u = std::filesystem::path(std::wstring(buf, n)).parent_path().u8string();
    return std::string(u.begin(), u.end());
#else
    return std::filesystem::canonical("/proc/self/exe").parent_path().string();
#endif
}

static bool spawn_host_process(const std::string& exe, const std::vector<std::string>& args, void** process) {
#ifdef _WIN32
    // Command line with the quoting rules of the MSVC runtime's argv parser.
    auto quote = [](const std::wstring& a) {
        std::wstring q = L"\"";
        size_t slashes = 0;
        for (wchar_t c : a) {
            if (c == L'\\') { slashes++; continue; }
            q.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
            slashes = 0;
            q += c;
        }
        q.append(2 * slashes, L'\\');
        return q + L"\"";
    };
    auto wide = [](const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())).wstring(); };
    std::wstring cmd = quote(wide(exe));
    for (const auto& a : args) cmd += L" " + quote(wide(a));
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    std::fflush(stdout);
    std::fflush(stderr);
    if (!CreateProcessW(wide(exe).c_str(), cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return false;
    CloseHandle(pi.hThread);
    if (process) *process = pi.hProcess;
    else CloseHandle(pi.hProcess);
    return true;
#else
    (void)exe; (void)args; (void)process;
    return false;
#endif
}
bool spawn_host_process(const std::string& exe, const std::vector<std::string>& args) { return spawn_host_process(exe, args, nullptr); }

int run_self(const std::vector<std::string>& args) {
#ifdef _WIN32
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {  // this process and everything it starts from here end together
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    wchar_t self[4096];
    GetModuleFileNameW(nullptr, self, DWORD(std::size(self)));
    HANDLE child = nullptr;
    const auto u = std::filesystem::path(self).u8string();
    if (!spawn_host_process(std::string(u.begin(), u.end()), args, &child)) return -1;
    if (job) AssignProcessToJobObject(job, child);
    WaitForSingleObject(child, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(child, &code);
    CloseHandle(child);
    return int(code);
#else
    (void)args;
    return -1;
#endif
}

void trace_flush();
static void dump_guest_context();
[[noreturn]] void fatal(const char* fmt, ...) {
    trace_flush();
    std::fprintf(stderr, "[fatal] ");
    va_list ap; va_start(ap, fmt); std::vfprintf(stderr, fmt, ap); va_end(ap);
    std::fputc('\n', stderr);
    dump_guest_context();
    std::fflush(stderr);
    {
        char what[256];
        va_list ap; va_start(ap, fmt); std::vsnprintf(what, sizeof what, fmt, ap); va_end(ap);
        for (char& ch : what) if (ch == '"' || ch == '\\' || (ch > 0 && ch < 32)) ch = ' ';
        event("fatal", "\"what\":\"%s\"", what);
    }
    // The SPU / SPURS / thread state at the fault (once; a second fatal while dumping just aborts).
    static std::atomic<bool> dumping{false};
    if (!dumping.exchange(true)) {
        dump_guest_threads();
        spu::dump_line_watch();  // RFOM_LINE_WATCH history (empty without it)
        std::fflush(stderr);
    }
    std::abort();
}

// ---------------------------------------------------------------------------
// Guest memory
namespace mem {
static u8* g_base = nullptr;
static constexpr u64 kReserve = (1ull << 32) + (1ull << 16); // + guard for unaligned tail accesses
static constexpr u32 kPage = 0x10000;
static std::vector<u8> g_committed; // one flag per 64 KiB page
static std::mutex g_mutex;
static u32 g_alloc_cur = 0xD0000000u;
static constexpr u32 kAllocEnd = 0xE0000000u;

static bool g_write_watch = false;

bool init(bool write_watch) {
    if (g_base) return true;
#ifdef _WIN32
    g_base = static_cast<u8*>(VirtualAlloc(nullptr, kReserve, MEM_RESERVE | (write_watch ? MEM_WRITE_WATCH : 0), PAGE_NOACCESS));
    g_write_watch = write_watch && g_base;
#else
    void* p = mmap(nullptr, kReserve, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    g_base = p == MAP_FAILED ? nullptr : static_cast<u8*>(p);
#endif
    g_committed.assign(size_t((1ull << 32) / kPage), 0);
    return g_base != nullptr;
}
void shutdown() {
    if (!g_base) return;
#ifdef _WIN32
    VirtualFree(g_base, 0, MEM_RELEASE);
#else
    munmap(g_base, kReserve);
#endif
    g_base = nullptr;
}
u8* base() { return g_base; }

bool commit(u32 addr, u32 size) {
    if (!size) return true;
    std::lock_guard<std::mutex> lk(g_mutex);
    u64 start = addr & ~u64(kPage - 1);
    u64 end = (u64(addr) + size + kPage - 1) & ~u64(kPage - 1);
    for (u64 a = start; a < end; a += kPage) {
        size_t idx = size_t(a / kPage);
        if (g_committed[idx]) continue;
#ifdef _WIN32
        if (!VirtualAlloc(g_base + a, kPage, MEM_COMMIT, PAGE_READWRITE)) return false;
#else
        if (mprotect(g_base + a, kPage, PROT_READ | PROT_WRITE) != 0) return false;
#endif
        g_committed[idx] = 1;
    }
    return true;
}
bool is_committed(u32 addr) { return g_committed[addr / kPage] != 0; }

bool write_watch_enabled() { return g_write_watch; }

void take_written(u32 addr, u32 size, std::vector<u32>& pages) {
    pages.clear();
#ifdef _WIN32
    if (!g_write_watch || !size) return;
    std::vector<void*> hits(4096);
    for (;;) {
        ULONG_PTR count = hits.size();
        ULONG granularity = 0;
        if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, g_base + addr, size, hits.data(), &count, &granularity) != 0) return;
        for (ULONG_PTR i = 0; i < count; i++) pages.push_back(u32(static_cast<u8*>(hits[i]) - g_base));
        if (count < hits.size()) return;  // a full buffer means there may be more (they were reset)
    }
#else
    (void)addr;
    (void)size;
#endif
}

static std::mutex g_watch_mutex;
static std::vector<std::pair<u32, u32>> g_watch_ranges;
static std::vector<void (*)(const std::vector<u32>&)> g_write_listeners;
static std::vector<u32> g_page_gen;  // generation that last saw each 4 KB page written
static u32 g_generation = 0;

void watch_range(u32 addr, u32 size) {
    std::lock_guard<std::mutex> lk(g_watch_mutex);
    for (auto& r : g_watch_ranges)
        if (r.first == addr && r.second == size) return;
    g_watch_ranges.push_back({addr, size});
}

void add_write_listener(void (*fn)(const std::vector<u32>& pages)) {
    std::lock_guard<std::mutex> lk(g_watch_mutex);
    g_write_listeners.push_back(fn);
}

u32 poll_writes() {
    std::lock_guard<std::mutex> lk(g_watch_mutex);
    if (!g_write_watch) return 0;
    if (g_page_gen.empty()) g_page_gen.assign(size_t(1) << 20, 0);
    g_generation++;
    std::vector<u32> all, pages;
    for (auto [a, s] : g_watch_ranges) {
        take_written(a, s, pages);
        for (u32 p : pages) g_page_gen[p >> 12] = g_generation;
        all.insert(all.end(), pages.begin(), pages.end());
    }
    for (auto fn : g_write_listeners) fn(all);
    return g_generation;
}

bool written_since(u32 addr, u32 size, u32 generation) {
    if (!g_write_watch || g_page_gen.empty() || !size) return true;
    for (u64 p = addr >> 12, e = (u64(addr) + size - 1) >> 12; p <= e; p++)
        if (g_page_gen[size_t(p)] > generation) return true;
    return false;
}

u32 alloc(u32 size, u32 align) {
    u32 a;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        a = (g_alloc_cur + align - 1) & ~(align - 1);
        if (u64(a) + size > kAllocEnd) fatal("runtime guest allocator exhausted");
        g_alloc_cur = a + size;
    }
    if (!commit(a, size)) fatal("commit failed at %08X", a);
    return a;
}
} // namespace mem

// ---------------------------------------------------------------------------
// Function table
static std::vector<PPUFunc> g_table;
static u32 g_table_lo = 0, g_table_hi = 0;

void register_functions(const FuncEntry* funcs, size_t count) {
    if (!count) return;
    u32 lo = ~0u, hi = 0;
    for (size_t k = 0; k < count; k++) { lo = std::min(lo, funcs[k].addr); hi = std::max(hi, funcs[k].addr); }
    g_table_lo = lo; g_table_hi = hi + 4;
    g_table.assign((g_table_hi - g_table_lo) / 4, nullptr);
    for (size_t k = 0; k < count; k++) g_table[(funcs[k].addr - lo) / 4] = funcs[k].fn;
}
PPUFunc lookup_function(u32 addr) {
    if (addr >= g_table_lo && addr < g_table_hi && !(addr & 3)) return g_table[(addr - g_table_lo) / 4];
    return nullptr;
}
// For the profiler: host code address of each recompiled function and its guest address.
std::vector<std::pair<u64, u32>> function_host_addresses() {
    std::vector<std::pair<u64, u32>> out;
    for (size_t i = 0; i < g_table.size(); i++)
        if (g_table[i]) out.emplace_back(u64(reinterpret_cast<uintptr_t>(g_table[i])), g_table_lo + u32(i) * 4);
    return out;
}

u32 current_host_thread_id() {
#ifdef _WIN32
    return GetCurrentThreadId();
#else
    return u32(std::hash<std::thread::id>{}(std::this_thread::get_id()));
#endif
}
void* duplicate_current_thread_handle() {
#ifdef _WIN32
    HANDLE h = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0))
        return nullptr;
    return h;
#else
    return nullptr;
#endif
}
void close_host_handle(void* h) {
#ifdef _WIN32
    if (h) CloseHandle(static_cast<HANDLE>(h));
#else
    (void)h;
#endif
}

// Prints another host thread's stack (frames named by recompiled guest function, else PDB symbol): what an
// SPU worker blocked inside the runtime waits in. Unwinds while the thread is suspended (no locks, no
// allocation: it may hold the heap lock) and names the frames after resuming it.
void print_host_stack(void* thread, const char* indent) {
#ifdef _WIN32
    HANDLE h = static_cast<HANDLE>(thread);
    if (!h || GetThreadId(h) == GetCurrentThreadId()) return;
    u64 rips[24];
    int n = 0;
    if (SuspendThread(h) == DWORD(-1)) return;
    CONTEXT u{};
    u.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (GetThreadContext(h, &u)) {
        __try {
            while (n < 24 && u.Rip) {
                rips[n++] = u.Rip;
                DWORD64 image = 0;
                PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(u.Rip, &image, nullptr);
                if (!rf) {
                    u.Rip = *reinterpret_cast<DWORD64*>(u.Rsp);
                    u.Rsp += 8;
                    continue;
                }
                PVOID hd;
                DWORD64 fr;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, u.Rip, rf, &u, &hd, &fr, nullptr);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    ResumeThread(h);
    auto funcs = function_host_addresses();
    std::sort(funcs.begin(), funcs.end());
    static std::once_flag sym_once;
    std::call_once(sym_once, [] { SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS); SymInitialize(GetCurrentProcess(), nullptr, TRUE); });
    for (int f = 0; f < n; f++) {
        alignas(SYMBOL_INFO) char sbuf[sizeof(SYMBOL_INFO) + 256];
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(sbuf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        if (SymFromAddr(GetCurrentProcess(), rips[f], &disp, sym))
            std::fprintf(stderr, "%shost #%d %s+%llX", indent, f, sym->Name, (unsigned long long)disp);
        else
            std::fprintf(stderr, "%shost #%d %llX", indent, f, (unsigned long long)rips[f]);
        auto it = std::upper_bound(funcs.begin(), funcs.end(), std::make_pair(u64(rips[f]), ~0u));
        if (it != funcs.begin() && rips[f] - std::prev(it)->first < 0x100000)
            std::fprintf(stderr, " (guest sub_%08X)", std::prev(it)->second);
        std::fprintf(stderr, "\n");
    }
#else
    (void)thread; (void)indent;
#endif
}

// HLE dispatch: code addresses in [kHleCode, kHleCode + 4*N) map to handlers.
static constexpr u32 kHleCode = 0xE8000000u;
struct HleSlot { HLEFunc fn; const char* name; };
static std::vector<HleSlot> g_hle;
static std::mutex g_hle_mutex;

u32 hle_make_opd(HLEFunc fn, const char* name, u32 toc) {
    u32 code;
    {
        std::lock_guard<std::mutex> lk(g_hle_mutex);
        code = kHleCode + u32(g_hle.size()) * 4;
        g_hle.push_back({fn, name});
    }
    u32 opd = mem::alloc(8, 8);
    write_be32(mem::base() + opd, code);
    write_be32(mem::base() + opd + 4, toc);
    return opd;
}
const char* hle_name_at(u32 code) {
    if (code < kHleCode) return nullptr;
    size_t idx = (code - kHleCode) / 4;
    std::lock_guard<std::mutex> lk(g_hle_mutex);
    return idx < g_hle.size() ? g_hle[idx].name : nullptr;
}

static thread_local u32 g_hle_current = 0;
u32 hle_current_code() { return g_hle_current; }

void call_indirect(PPUContext& ctx, u8* base, u64 target) {
    u32 t = u32(target);
    if (PPUFunc f = lookup_function(t)) { f(ctx, base); return; }
    if (t >= kHleCode) {
        size_t idx = (t - kHleCode) / 4;
        HLEFunc fn = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_hle_mutex);
            if (idx < g_hle.size()) fn = g_hle[idx].fn;
        }
        if (fn) {
            u32 prev = g_hle_current;
            g_hle_current = t;
            fn(ctx, base);
            g_hle_current = prev;
            return;
        }
    }
    fatal("call_indirect: no recompiled function at %08X (lr=%08llX, cia=%08X)", t,
          (unsigned long long)ctx.lr, ctx.cia);
}

static thread_local PPUContext* g_crash_ctx = nullptr;
// Function-entry trace: one line per guest call, plus notes from HLE/syscalls.
bool g_trace_funcs = false;
static std::FILE* g_trace_file = nullptr;
static std::mutex g_trace_mutex;
static bool g_trace_ring_funcs = false;
void trace_note(const char* fmt, ...);
void trace_func_enter(PPUContext& ctx, u32 addr) {
    if (g_trace_ring_funcs) {
        trace_note("F %08X lr=%08llX r3=%llX r4=%llX", addr, (unsigned long long)ctx.lr, (unsigned long long)ctx.r[3],
                   (unsigned long long)ctx.r[4]);
        return;
    }
    std::lock_guard<std::mutex> lk(g_trace_mutex);
    if (g_trace_file)
        std::fprintf(g_trace_file, "%08X lr=%08llX r3=%llX r4=%llX r5=%llX\n", addr, (unsigned long long)ctx.lr,
                     (unsigned long long)ctx.r[3], (unsigned long long)ctx.r[4], (unsigned long long)ctx.r[5]);
}
static bool g_trace_notes = false;
// In-memory ring of recent notes (--trace-ring): cheap enough not to disturb timing.
static bool g_trace_ring = false;
bool trace_ring_enabled() { return g_trace_ring; }
static constexpr size_t kRingSize = 262144;
static std::vector<std::string> g_ring(kRingSize);
static size_t g_ring_next = 0;
void trace_note(const char* fmt, ...) {
    if (g_trace_ring) {
        char buf[256];
        int n = std::snprintf(buf, sizeof(buf), "[%08X] ", g_crash_ctx ? g_crash_ctx->thread_id : 0);
        va_list ap; va_start(ap, fmt); std::vsnprintf(buf + n, sizeof(buf) - n, fmt, ap); va_end(ap);
        std::lock_guard<std::mutex> lk(g_trace_mutex);
        g_ring[g_ring_next++ % kRingSize] = buf;
        return;
    }
    if (!g_trace_notes) return;
    std::lock_guard<std::mutex> lk(g_trace_mutex);
    if (!g_trace_file) return;
    std::fprintf(g_trace_file, "-- [%08X] ", g_crash_ctx ? g_crash_ctx->thread_id : 0);
    va_list ap; va_start(ap, fmt); std::vfprintf(g_trace_file, fmt, ap); va_end(ap);
    std::fputc('\n', g_trace_file);
}
void trace_flush() {
    std::lock_guard<std::mutex> lk(g_trace_mutex);
    if (g_trace_file) std::fflush(g_trace_file);
}
static void trace_close() {
    std::lock_guard<std::mutex> lk(g_trace_mutex);
    if (g_trace_file) { std::fclose(g_trace_file); g_trace_file = nullptr; }
    g_trace_funcs = false;
    g_trace_notes = false;
}

void trap(PPUContext& ctx, u8*, u32 addr) {
    fatal("guest trap at %08X (r3=%016llX lr=%08llX)", addr, (unsigned long long)ctx.r[3], (unsigned long long)ctx.lr);
}
void unimplemented_insn(PPUContext&, u8*, u32 addr, u32 insn) {
    fatal("unimplemented instruction %08X at %08X", insn, addr);
}

// Game hooks (recomp config "hook <addr>"). Registered once at startup, before guest code
// runs; looked up per call (a handful of hooks, called a few times per frame).
static std::vector<std::pair<u32, GuestHookFn>> g_guest_hooks;
void register_guest_hook(u32 addr, GuestHookFn fn) { g_guest_hooks.emplace_back(addr, fn); }
void guest_hook(PPUContext& ctx, u8* base, u32 addr) {
    for (auto& [a, fn] : g_guest_hooks)
        if (a == addr) fn(ctx, base);
}

u64 get_timebase() {
    using namespace std::chrono;
    static const auto t0 = steady_clock::now();
    u64 ns = u64(duration_cast<nanoseconds>(steady_clock::now() - t0).count());
    // PS3 timebase frequency: 79.8 MHz
    return u64((static_cast<unsigned long long>(ns) * 798ull) / 10000ull);
}

void update_fp_rounding(u32 fpscr) {
    static const int modes[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};
    std::fesetround(modes[fpscr & 3]);
}

// ---------------------------------------------------------------------------
// Process bootstrap
bool load_elf_into_memory(const elf::Image& img) {
    for (auto& s : img.segments) {
        if (s.type != elf::PT_LOAD || !s.memsz) continue;
        if (s.vaddr + s.memsz > 0xFFFFFFFFull) return false;
        if (!mem::commit(u32(s.vaddr), u32(s.memsz))) return false;
        std::memcpy(mem::base() + s.vaddr, img.file.data() + s.offset, size_t(s.filesz));
        std::memset(mem::base() + s.vaddr + s.filesz, 0, size_t(s.memsz - s.filesz));
    }
    return true;
}

u32 alloc_stack(u32 size) {
    u32 lo = mem::alloc(size + 0x1000, 0x1000);
    return lo + size + 0x1000; // top (16-byte aligned)
}

void init_context(PPUContext& ctx, u32 stack_top) {
    std::memset(&ctx, 0, sizeof(ctx));
    ctx.r[1] = stack_top - 0x70;
    ctx.vscr_nj = 1;
}

static void hle_process_return(PPUContext& ctx, u8*) { throw ProcessExit{s32(ctx.r[3])}; }

// Guest context of the thread running guest code, for crash reports.
// Registry of guest contexts for thread dumps: what each guest thread is doing.
struct GuestThreadInfo {
    PPUContext* ctx;
    std::atomic<const char*> call{nullptr};  // syscall / import currently executing
};
static std::mutex g_threads_mutex;
static std::map<PPUContext*, std::unique_ptr<GuestThreadInfo>> g_guest_threads;
static thread_local GuestThreadInfo* g_my_info = nullptr;

void set_crash_context(PPUContext* ctx) {
    g_crash_ctx = ctx;
    std::lock_guard<std::mutex> lk(g_threads_mutex);
    auto& slot = g_guest_threads[ctx];
    if (!slot) {
        slot = std::make_unique<GuestThreadInfo>();
        slot->ctx = ctx;
    }
    g_my_info = slot.get();
}
void clear_crash_context() {
    std::lock_guard<std::mutex> lk(g_threads_mutex);
    if (g_crash_ctx) g_guest_threads.erase(g_crash_ctx);
    g_crash_ctx = nullptr;
    g_my_info = nullptr;
}
PPUContext* current_guest_context() { return g_crash_ctx; }
void set_current_call(const char* name) {
    if (g_my_info) g_my_info->call.store(name, std::memory_order_relaxed);
}
static void dump_trace_ring(size_t count) {
    std::lock_guard<std::mutex> lk(g_trace_mutex);
    if (!g_trace_ring) return;
    size_t n = std::min(count, std::min(g_ring_next, kRingSize));
    std::fprintf(stderr, "[ring] last %zu notes:\n", n);
    for (size_t i = g_ring_next - n; i < g_ring_next; i++) std::fprintf(stderr, "  %s\n", g_ring[i % kRingSize].c_str());
    // The whole ring goes to a file (polling threads fill the tail quickly).
    if (std::FILE* f = std::fopen("rfom_ring.txt", "w")) {
        size_t all = std::min(g_ring_next, kRingSize);
        for (size_t i = g_ring_next - all; i < g_ring_next; i++) std::fprintf(f, "%s\n", g_ring[i % kRingSize].c_str());
        std::fclose(f);
        std::fprintf(stderr, "[ring] %zu notes written to rfom_ring.txt\n", all);
    }
}
// One line per guest thread (hitch watchdog, RFOM_HITCH_DUMP): where it is and what HLE call it
// is in, plus a short back chain. Cheap enough to run during a 150 ms frame.
void dump_guest_threads_brief(const char* why) {
    std::lock_guard<std::mutex> lk(g_threads_mutex);
    std::string s;
    for (auto& [c, info] : g_guest_threads) {
        const char* call = info->call.load(std::memory_order_relaxed);
        char line[160];
        std::snprintf(line, sizeof line, "\n  %08X cia=%08X lr=%08llX %s%s bt:", c->thread_id, c->cia, (unsigned long long)c->lr,
                      call ? "in " : "running", call ? call : "");
        s += line;
        u32 sp = u32(c->r[1]);
        for (int depth = 0; depth < 6 && sp && mem::is_committed(sp) && mem::is_committed(sp + 23); depth++) {
            u32 next = u32(ld64(mem::base(), sp));
            if (next <= sp) break;
            if (mem::is_committed(next + 23)) {
                std::snprintf(line, sizeof line, " %08X", u32(ld64(mem::base(), next + 16)));
                s += line;
            }
            sp = next;
        }
    }
    log(Log::Warn, "%s: %zu guest threads:%s", why, g_guest_threads.size(), s.c_str());
}
void dump_guest_threads() {
    dump_trace_ring(400);
    lv2::dump_sync_objects();
    spu::dump_spus();
    hle::dump_spurs();
    std::lock_guard<std::mutex> lk(g_threads_mutex);
    std::fprintf(stderr, "[dump] %zu guest threads:\n", g_guest_threads.size());
    for (auto& [c, info] : g_guest_threads) {
        const char* call = info->call.load(std::memory_order_relaxed);
        std::fprintf(stderr, "  %08X cia=%08X lr=%08llX r3=%llX r4=%llX r31=%llX %s%s\n", c->thread_id, c->cia,
                     (unsigned long long)c->lr, (unsigned long long)c->r[3], (unsigned long long)c->r[4],
                     (unsigned long long)c->r[31], call ? "in " : "running", call ? call : "");
        std::fprintf(stderr, "      r24-r30:");
        for (int i = 24; i < 31; i++) std::fprintf(stderr, " %llX", (unsigned long long)c->r[i]);
        // Back chain: each frame holds the caller's frame at +0 and the saved LR at +16.
        std::fprintf(stderr, "\n      bt:");
        u32 sp = u32(c->r[1]);
        for (int depth = 0; depth < 14 && sp && mem::is_committed(sp) && mem::is_committed(sp + 23); depth++) {
            u32 next = u32(ld64(mem::base(), sp));
            if (next <= sp) break;
            if (mem::is_committed(next + 23)) std::fprintf(stderr, " %08X", u32(ld64(mem::base(), next + 16)));
            sp = next;
        }
        std::fprintf(stderr, "\n");
        // If r31 looks like a C++ object, show its vtable slot +56 (debugging virtual calls).
        u32 obj = u32(c->r[31]);
        if (obj && mem::is_committed(obj)) {
            u32 vt = read_be32(mem::base() + obj);
            if (vt && mem::is_committed(vt) && mem::is_committed(vt + 56)) {
                u32 opd = read_be32(mem::base() + vt + 56);
                if (opd && mem::is_committed(opd))
                    std::fprintf(stderr, "      [r31] vtable %08X, slot +56 -> opd %08X -> code %08X\n", vt, opd,
                                 read_be32(mem::base() + opd));
            }
        }
    }
    // RFOM_DUMP_MEM="addr:len[,addr:len...]" (hex): guest memory shown with every dump.
    if (const char* spec = std::getenv("RFOM_DUMP_MEM")) {
        for (const char* p = spec; *p;) {
            char* end;
            u32 a = u32(std::strtoul(p, &end, 16)), n = 0;
            if (*end == ':') n = u32(std::strtoul(end + 1, &end, 16));
            for (u32 off = 0; off < n; off += 16) {
                if (!mem::is_committed(a + off)) break;
                std::fprintf(stderr, "  [mem] %08X:", a + off);
                for (u32 k = 0; k < 16 && off + k < n; k++) std::fprintf(stderr, "%s%02X", k % 4 ? "" : " ", mem::base()[a + off + k]);
                std::fprintf(stderr, "\n");
            }
            if (*end != ',') break;
            p = end + 1;
        }
    }
    std::fflush(stderr);
}
static void dump_guest_context() {
    PPUContext* c = g_crash_ctx;
    if (!c) return;
    std::fprintf(stderr, "  thread %08X cia=%08X lr=%08llX ctr=%08llX (cia is only tracked in code built with --cia)\n",
                 c->thread_id, c->cia, (unsigned long long)c->lr, (unsigned long long)c->ctr);
    for (int i = 0; i < 32; i += 4)
        std::fprintf(stderr, "  r%-2d=%016llX r%-2d=%016llX r%-2d=%016llX r%-2d=%016llX\n", i, (unsigned long long)c->r[i],
                     i + 1, (unsigned long long)c->r[i + 1], i + 2, (unsigned long long)c->r[i + 2], i + 3,
                     (unsigned long long)c->r[i + 3]);
}

#ifdef _WIN32
// Report host faults (usually a guest access to unmapped memory) instead of dying silently.
static LONG WINAPI on_host_fault(EXCEPTION_POINTERS* ep) {
    auto* rec = ep->ExceptionRecord;
    u8* b = mem::base();
    if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2) {
        auto* addr = reinterpret_cast<u8*>(rec->ExceptionInformation[1]);
        const char* kind = rec->ExceptionInformation[0] == 1 ? "write" : "read";
        if (b && addr >= b && addr < b + (1ull << 32))
            std::fprintf(stderr, "[fatal] guest %s of unmapped address %08llX\n", kind, (unsigned long long)(addr - b));
        else
            std::fprintf(stderr, "[fatal] host %s access violation at %p\n", kind, (void*)addr);
    } else {
        std::fprintf(stderr, "[fatal] host exception %08lX\n", rec->ExceptionCode);
    }
    dump_guest_context();
    // Where it happened: cia is only the last syscall without --cia, so unwind the host stack and
    // name each frame by its recompiled guest function (else the PDB symbol), then the guest back
    // chain (frame at +0, saved LR at +16).
    {
        auto funcs = function_host_addresses();
        std::sort(funcs.begin(), funcs.end());
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);
        CONTEXT u = *ep->ContextRecord;
        for (int f = 0; f < 24 && u.Rip; f++) {
            auto it = std::upper_bound(funcs.begin(), funcs.end(), std::make_pair(u64(u.Rip), ~0u));
            alignas(SYMBOL_INFO) char sbuf[sizeof(SYMBOL_INFO) + 256];
            auto* sym = reinterpret_cast<SYMBOL_INFO*>(sbuf);
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 255;
            DWORD64 disp = 0;
            if (SymFromAddr(GetCurrentProcess(), u.Rip, &disp, sym))
                std::fprintf(stderr, "  host #%d %s+%llX", f, sym->Name, (unsigned long long)disp);
            else
                std::fprintf(stderr, "  host #%d %llX", f, (unsigned long long)u.Rip);
            if (it != funcs.begin() && u.Rip - std::prev(it)->first < 0x100000)
                std::fprintf(stderr, " (guest sub_%08X)", std::prev(it)->second);
            std::fprintf(stderr, "\n");
            DWORD64 image = 0;
            PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(u.Rip, &image, nullptr);
            if (!rf) break;
            PVOID hd;
            DWORD64 fr;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, u.Rip, rf, &u, &hd, &fr, nullptr);
        }
        if (PPUContext* c = g_crash_ctx) {
            std::fprintf(stderr, "  guest back chain:");
            u32 sp = u32(c->r[1]);
            for (int d = 0; d < 16 && sp && mem::is_committed(sp) && mem::is_committed(sp + 7); d++) {
                u32 next = u32(ld64(mem::base(), sp));
                if (next <= sp || !mem::is_committed(next + 23)) break;
                std::fprintf(stderr, " %08X", u32(ld64(mem::base(), next + 16)));
                sp = next;
            }
            std::fprintf(stderr, "\n");
        }
    }
    std::fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

static LaunchOptions g_launch_options;
const LaunchOptions& launch_options() { return g_launch_options; }

void prepare_launcher(const LaunchOptions& opts) {
    g_launch_options = opts;
    settings::load(opts.user_root);
    std::filesystem::path game = opts.game_root;
    if (game.empty()) game = std::filesystem::path(opts.elf_path).parent_path().parent_path().parent_path();
    hle::sfo_load(game / "PS3_GAME" / "PARAM.SFO");
}

int run(const RecompInfo& info, const LaunchOptions& opts) {
    g_launch_options = opts;
    settings::load(opts.user_root);  // settings.ini -> RFOM_* environment (before anything reads it)
#ifdef _WIN32
    SetUnhandledExceptionFilter(on_host_fault);
#endif
    init_host_timers();
    init_host_power();
    prof::init();
    prof::thread_begin("main");
    strace::init();
    strace::set_thread(0x01000000, "main");
    elf::Image img;
    {
        std::ifstream in(opts.elf_path, std::ios::binary);
        if (!in) { log(Log::Error, "cannot open game executable %s", opts.elf_path.c_str()); return 1; }
        img.file.assign(std::istreambuf_iterator<char>(in), {});
    }
    if (auto err = elf::parse(img)) { log(Log::Error, "%s: %s", opts.elf_path.c_str(), err->c_str()); return 1; }
    u64 h = 0xcbf29ce484222325ull;
    for (u8 c : img.file) { h ^= c; h *= 0x100000001b3ull; }
    if (h != info.image_hash) {
        log(Log::Error, "game executable does not match the recompiled code (hash %016llX, expected %016llX). "
            "Re-run the installer against your game files.", (unsigned long long)h, (unsigned long long)info.image_hash);
        return 1;
    }
    // Write watching: the renderer's texture cache and frame capture see which pages changed.
    if (!mem::init(true)) { log(Log::Error, "failed to reserve guest address space"); return 1; }
    hwwatch::init();
    hwwatch::thread_arm();  // main registered with the profiler before guest memory existed
    if (!load_elf_into_memory(img)) { log(Log::Error, "failed to load ELF segments"); return 1; }
    register_functions(info.funcs, info.func_count);
    hle::fs_configure(opts);
    hle::patch_imports(img, info.toc, opts.trace_calls);
    if (opts.list_imports) { hle::print_imports(); return 0; }
    lv2::init(img, opts);
    {  // shaders: built before the game's first instruction (RFOM_PRECOMPILE; programs read from the loaded segments)
        std::vector<std::pair<u32, u32>> ranges;
        for (const auto& s : img.segments)
            if (s.type == elf::PT_LOAD && s.filesz) ranges.push_back({u32(s.vaddr), u32(s.vaddr + s.filesz)});
        hle::precompile_shaders(ranges);
    }

    PPUContext ctx;
    u32 stack = img.proc_param.present && img.proc_param.primary_stacksize ? img.proc_param.primary_stacksize : 0x100000;
    u32 stack_top = alloc_stack(stack);
    init_context(ctx, stack_top);
    ctx.r[2] = info.toc;
    lv2::setup_main_thread(ctx, img, opts);
    // Started by exitspawn: the parent's data block occupies whole 4 KB pages at the top of
    // the primary stack, starting a page boundary below the top; the stack continues below.
    // (The game reads it at stack top - 4096 via sys_ppu_thread_get_stack_information.)
    if (!opts.spawn_data.empty()) {
        std::ifstream in(opts.spawn_data, std::ios::binary);
        std::vector<char> data((std::istreambuf_iterator<char>(in)), {});
        if (!in.good() && !in.eof()) { log(Log::Error, "cannot read exitspawn data %s", opts.spawn_data.c_str()); return 1; }
        u32 n = u32(std::min<size_t>(data.size(), stack / 2));
        u32 area = (n + 0xFFF) & ~0xFFFu;
        std::memcpy(mem::base() + stack_top - area, data.data(), n);
        ctx.r[1] -= area;
        log(Log::Info, "exitspawn data: 0x%X bytes at %08X", n, stack_top - area);
    }
    lv2::set_thread_stack(ctx.thread_id, stack_top - stack, stack);
    lv2::register_main_thread(ctx, "main", img.proc_param.present ? img.proc_param.primary_prio : 1001);
    ctx.lr = read_be32(mem::base() + hle_make_opd(hle_process_return, "process_return"));

    PPUFunc entry = lookup_function(info.entry_func);
    if (!entry) { log(Log::Error, "entry function %08X not recompiled", info.entry_func); return 1; }
    if (!opts.trace_file.empty()) {
        g_trace_file = std::fopen(opts.trace_file.c_str(), "w");
        if (!g_trace_file) { log(Log::Error, "cannot write trace file %s", opts.trace_file.c_str()); return 1; }
        std::setvbuf(g_trace_file, nullptr, _IONBF, 0);  // survive host crashes
        g_trace_funcs = !opts.trace_syscalls_only;
        g_trace_notes = true;
        log(Log::Info, "tracing %s to %s", opts.trace_syscalls_only ? "syscalls and imports" : "guest function calls",
            opts.trace_file.c_str());
    }
    log(Log::Info, "starting guest at %08X (toc %08X, stack %08llX)", info.entry_func, info.toc, (unsigned long long)ctx.r[1]);
    set_crash_context(&ctx);
    g_trace_ring = opts.trace_ring || opts.trace_ring_funcs;
    if (opts.trace_ring_funcs) { g_trace_ring_funcs = true; g_trace_funcs = true; }
    if (opts.dump_after_s) {
        std::thread([s = opts.dump_after_s] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(s));
                dump_guest_threads();
            }
        }).detach();
    }
    try {
        entry(ctx, mem::base());
    } catch (const ProcessExit& e) {
        trace_close();
        log(Log::Info, "guest exited with code %d", e.code);
        // Other guest threads may still be running: leave without unwinding them.
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(e.code);
    } catch (const ThreadExit&) {
        // The primary thread may end while others keep the process alive.
        log(Log::Info, "primary ppu thread exited; waiting for the process to exit");
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    trace_close();
    log(Log::Info, "guest entry returned (r3=%lld)", (long long)s64(ctx.r[3]));
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(int(ctx.r[3]));
}

} // namespace rfom

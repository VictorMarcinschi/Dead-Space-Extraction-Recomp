// Runtime services for recompiled PS3 code.
#pragma once
#include "ppu.hpp"
#include "elf.hpp"
#include <atomic>
#include <chrono>
#include <string>
#include <vector>
#include <functional>

namespace rfom {

struct FuncEntry {
    u32 addr;
    PPUFunc fn;
};

struct RecompInfo {
    u64 image_hash;
    u32 entry_func;
    u32 toc;
    const FuncEntry* funcs;
    size_t func_count;
};

// ---------------------------------------------------------------------------
// Guest memory: a 4 GiB reserved host region; pages are committed on demand.
namespace mem {
// write_watch: track writes per 4 KB page (Windows write watch) for take_written().
bool init(bool write_watch = false);
bool write_watch_enabled();
// 4 KB pages written in [addr, addr+size) since the previous call covering them (resets them).
void take_written(u32 addr, u32 size, std::vector<u32>& pages);
// Shared write tracking (renderer texture cache, frame capture): poll_writes() takes the pages
// written in the watched ranges since the previous poll, stamps them with a new generation and
// hands them to the listeners. Returns the new generation (0 without write watching).
void watch_range(u32 addr, u32 size);
void add_write_listener(void (*fn)(const std::vector<u32>& pages));
u32 poll_writes();
bool written_since(u32 addr, u32 size, u32 generation);  // any page stamped after `generation`
void shutdown();
u8* base();
bool commit(u32 addr, u32 size);   // make [addr, addr+size) accessible (zero-filled)
bool is_committed(u32 addr);
// Simple bump/range allocator for runtime-owned regions (stacks, TLS, HLE data).
u32 alloc(u32 size, u32 align = 16);
} // namespace mem

// ---------------------------------------------------------------------------
// Function lookup.
void register_functions(const FuncEntry* funcs, size_t count);
PPUFunc lookup_function(u32 addr);

// HLE (high-level emulation) handlers: host functions reachable via guest
// code addresses inside a reserved range.
using HLEFunc = void (*)(PPUContext& ctx, u8* base);
struct HLEEntry {
    const char* module;
    u32 nid;
    const char* name;
    HLEFunc fn;
};
// Allocates a guest OPD whose code address dispatches to `fn`; returns the OPD address.
u32 hle_make_opd(HLEFunc fn, const char* debug_name, u32 toc = 0);
const char* hle_name_at(u32 code_addr);
// Guest code address of the HLE handler currently executing on this thread.
u32 hle_current_code();

// Imported PRX functions (module + NID) resolved to HLE handlers.
namespace hle {
// Registers an implementation; imports without one log on first call and return CELL_OK.
void register_import(const char* module, u32 nid, const char* name, HLEFunc fn);
// Same, with the NID computed from the SDK function name.
void register_import(const char* module, const char* name, HLEFunc fn);
u32 nid_of(const char* name);
// Points every imported function slot of `img` at an HLE handler.
void patch_imports(const elf::Image& img, u32 toc, bool trace);
void print_imports();  // module, NID, name, implemented?
// Best-effort function name for a NID (computed from known SDK names), or nullptr.
const char* nid_name(u32 nid);
} // namespace hle

// ---------------------------------------------------------------------------
// Process bootstrap.
struct LaunchOptions {
    std::string elf_path;          // decrypted main executable from the user's game files
    std::string game_root;         // directory containing PS3_GAME (user's own dump); derived from elf_path if empty
    std::string user_root = "userdata";  // writable console storage (/dev_hdd0, /dev_hdd1)
    bool trace_calls = false;
    bool list_imports = false;     // print the import table and exit
    std::string trace_file;        // function-entry trace output (code built with --trace-funcs)
    bool trace_syscalls_only = false;  // trace file gets only syscalls/imports (any generated code)
    u32 dump_after_s = 0;          // print a guest thread dump after this many seconds (0 = never)
    bool trace_ring = false;       // keep recent syscall/import notes in memory, printed with the dump
    bool trace_ring_funcs = false; // also record function entries in the ring (code built with --trace-funcs)
    // Process arguments seen by the guest (argv[0] first); empty = { "/app_home/EBOOT.BIN" }.
    // Set when this process was started by another one's exitspawn.
    std::vector<std::string> guest_argv, guest_envp;
    std::string spawn_data;        // host file with the exitspawn data block (empty = none)
    std::vector<std::string> forward_args;  // launcher options handed on to an exitspawned process
    std::string exe_path;          // this host executable
    bool headless = false;         // no window (automated runs)
    // RSX frame capture: directory for captures (F12 in the window captures the next frame),
    // and flip numbers to capture automatically.
    std::string rsx_capture_dir;
    std::vector<u64> rsx_capture_at;
};
// The options this process was started with.
const LaunchOptions& launch_options();
// For a process that shows the launcher instead of running the game: the options, settings.ini and PARAM.SFO.
void prepare_launcher(const LaunchOptions& opts);
// Starts this program again with `args` and the same console / log handles, waits for it and returns its exit code
// (-1: did not start). It ends with this process.
int run_self(const std::vector<std::string>& args);

// Adds a line to the function trace (no-op unless tracing).
void trace_note(const char* fmt, ...);
bool trace_ring_enabled();  // callers can skip formatting trace_note's arguments when it is off

// Guest context of the calling host thread, used for crash reports and thread dumps.
void set_crash_context(PPUContext* ctx);
void clear_crash_context();  // when the calling guest thread ends
PPUContext* current_guest_context();  // the calling thread's (nullptr outside guest threads)
// Records the syscall/import the calling guest thread is executing (nullptr when done).
void set_current_call(const char* name);
// Prints every guest thread's position and current call to stderr.
void dump_guest_threads();
void dump_guest_threads_brief(const char* why);  // one line per thread (hitch watchdog)
// Prints another host thread's stack (a Windows thread HANDLE), one "<indent>host #n ..." line per frame.
void print_host_stack(void* thread, const char* indent);
u32 current_host_thread_id();
void* duplicate_current_thread_handle();  // a handle print_host_stack can use from another thread
void close_host_handle(void* h);

// Sampling profiler, enabled by env RFOM_PROFILE="start:seconds[:hz]" (seconds after start).
// Host threads that run guest code or emulation register themselves; guest_pc (e.g. an SPU
// context's pc) is sampled too, and guest_count (instructions executed) gives a rate.
// The report goes to stderr when the window ends.
namespace prof {
void init();
void thread_begin(const char* name, const u32* guest_pc = nullptr, const u64* guest_count = nullptr);
void thread_end();  // when the calling thread ends
} // namespace prof
// Hardware data watchpoints on guest addresses (hw_watch.cpp, env RFOM_HW_WATCH): init after
// guest memory exists; prof::thread_begin arms every registered thread.
namespace hwwatch {
void init();
void thread_arm(const u32* spu_pc = nullptr);  // the calling thread (SPU threads: their pc)
void set_spu_ls(const u8* ls, const void* gpr);  // SPU threads: local store + registers (LS snapshots)
} // namespace hwwatch

// Loads the ELF segments into guest memory, verifies the recompiled image
// matches, sets up stack/TOC and runs the entry point. Returns process exit code.
int run(const RecompInfo& info, const LaunchOptions& opts);

// Lower-level helpers (used by tests).
bool load_elf_into_memory(const elf::Image& img);
void init_context(PPUContext& ctx, u32 stack_top);
u32 alloc_stack(u32 size);

// Logging
enum class Log { Trace, Info, Warn, Error };
void log(Log lvl, const char* fmt, ...);
void set_log_level(Log lvl);

// Test-run events (RFOM_EVENTS=<file>): one JSON object per line, {"t": seconds since start,
// "flip": n, "kind": kind, ...fields}, for an automated driver (tools/autoplay) to react to.
// `fields` is printf-formatted JSON without the braces ("\"pc\":%u"), or nullptr. Free when off.
bool events_on();
void event(const char* kind, const char* fields, ...);
extern std::atomic<u64> g_event_flip;  // the flip count events carry (cell_gcm_sys sets it)
// RFOM_EVENT_CAPTURES=<n>: events marked capture-worthy request an RSX capture (as F12, needs
// --rsx-capture), at most n per run and one per 30 s. True when one was requested.
bool event_capture();

// Sleeping. Windows' default timer granularity turns every short sleep into ~15.6 ms,
// which halves frame rates of guest code that polls with short sleeps. These wake within
// ~0.5 ms for short sleeps and close to the deadline for longer ones.
void precise_sleep_for(std::chrono::nanoseconds d);
void precise_sleep_until(std::chrono::steady_clock::time_point t);
// Raises the process timer resolution (condition-variable timeouts); call once at startup.
void init_host_timers();
// Keeps the display and system awake while the game runs; call once at startup.
void init_host_power();
// A/B switches (Killzone 2, 2026-11-10: frame-time comparisons on a PC whose load drifts from minute to minute).
// RFOM_AB="NAME[,NAME...][:<period ms>]" (default 1000) makes the listed opt-in switches alternate between off and
// on inside one run, all in step: the two settings are measured seconds apart in the same scene, and the pacing
// log's `ab` column says which half a frame belongs to (tools/ab_summary.py). A switch not listed is what its own
// environment variable says ("1" on, "0" off, unset: its default).
namespace ab {
extern std::atomic<bool> g_phase;  // the half the run is in (set at flips, cell_gcm_sys.cpp)
extern bool g_any;                 // some switch alternates
struct Switch {
    bool fixed = false, alternates = false;
    bool on() const { return alternates ? g_phase.load(std::memory_order_relaxed) : fixed; }
};
Switch make(const char* env_name, bool default_on);
void at_flip();                    // moves the phase with the clock
}  // namespace ab
// RFOM_CHAOS (testing): random delays at PPU/SPU synchronisation points (runtime.cpp).
extern bool g_chaos;
void chaos_delay(int site);
// Latency tracing (sync_trace.cpp, env RFOM_SYNC_TRACE="start:seconds:file"). Kinds used:
// S/s syscall enter/exit, I/i HLE import enter/exit, K SPURS workload picked, k PM returned,
// E SPU interrupt-mailbox event, P SPU put DMA, L putllc, U putlluc, G getllar, M PPU->SPU mailbox.
namespace strace {
extern std::atomic<bool> g_active;
void init();
void set_thread(u32 tag, const std::string& name);  // names the calling thread in the trace
void record(char kind, const char* name, u32 a, u32 b);
inline void ev(char kind, const char* name, u32 a, u32 b) {
    if (RFOM_UNLIKELY(g_active.load(std::memory_order_relaxed))) record(kind, name, a, b);
}
} // namespace strace

// The build requires x86-64 with AVX2 + FMA3 (see README). Prints what is missing and returns
// false on an older CPU; call first thing in main.
bool check_host_cpu();

// Host processes (exitspawn). The directory of this executable, and starting another host
// program that shares this console and standard handles; returns false on failure.
std::string host_exe_dir();
bool spawn_host_process(const std::string& exe, const std::vector<std::string>& args);

} // namespace rfom

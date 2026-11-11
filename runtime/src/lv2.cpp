// Lv-2 syscall dispatch. Only a minimal set exists so far; every unknown
// syscall is logged once and returns CELL_ENOSYS so we can see what the game
// needs next.
#include <rfom/lv2.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <thread>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

namespace rfom::hle { std::string fs_boot_path(); }  // cell_fs.cpp: argv[0] (an HDD game boots from its own folder)

namespace rfom::lv2 {

namespace {
struct SyscallEntry {
    const char* name = nullptr;
    SyscallFn fn = nullptr;
};
std::array<SyscallEntry, 1024> g_syscalls;
std::string g_game_root;

void sys_process_exit(PPUContext& ctx, u8*) { throw ProcessExit{s32(ctx.r[3])}; }

void sys_tty_write(PPUContext& ctx, u8* base) {
    u32 buf = u32(ctx.r[4]), len = u32(ctx.r[5]), pwritten = u32(ctx.r[6]);
    std::fwrite(base + buf, 1, len, stdout);
    std::fflush(stdout);
    if (pwritten) st32(base, pwritten, len);
    ctx.r[3] = CELL_OK;
}

void sys_process_getpid(PPUContext& ctx, u8*) { ctx.r[3] = 0x01000500; }

// --- User memory (sys_memory_*) -------------------------------------------------
// Retail games get ~213 MB of main memory, handed out at 0x30000000 upwards.
constexpr u32 kUserMemBase = 0x30000000;
constexpr u32 kUserMemSize = 0x0D500000;
constexpr u64 SYS_MEMORY_PAGE_SIZE_64K = 0x200;
std::mutex g_mem_mutex;
std::map<u32, u32> g_user_allocs;  // addr -> size
u32 g_user_used = 0;

// First-fit allocation in the user memory window; caller holds g_mem_mutex.
u32 user_alloc_locked(u32 size, u32 align) {
    u32 addr = kUserMemBase;
    for (auto& [a, s] : g_user_allocs) {
        if (u64(addr) + size <= a) break;
        addr = u32((u64(a) + s + align - 1) & ~u64(align - 1));
    }
    if (u64(addr) + size > u64(kUserMemBase) + kUserMemSize || u64(g_user_used) + size > kUserMemSize) return 0;
    if (!mem::commit(addr, size)) return 0;
    std::memset(mem::base() + addr, 0, size);
    g_user_allocs[addr] = size;
    g_user_used += size;
    return addr;
}

// sys_memory_allocate(size, flags, u32* alloc_addr)
void sys_memory_allocate(PPUContext& ctx, u8* base) {
    u32 size = u32(ctx.r[3]), out = u32(ctx.r[5]);
    u32 align = (ctx.r[4] & SYS_MEMORY_PAGE_SIZE_64K) ? 0x10000 : 0x100000;
    if (!size || (size & (align - 1))) { ctx.r[3] = CELL_EALIGN; return; }
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    u32 addr = user_alloc_locked(size, align);
    if (!addr) { ctx.r[3] = CELL_ENOMEM; return; }
    st32(base, out, addr);
    log(Log::Info, "sys_memory_allocate(0x%X, 0x%llX) -> %08X", size, (unsigned long long)ctx.r[4], addr);
    ctx.r[3] = CELL_OK;
}

void sys_memory_free(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    auto it = g_user_allocs.find(u32(ctx.r[3]));
    if (it == g_user_allocs.end()) { ctx.r[3] = CELL_EINVAL; return; }
    g_user_used -= it->second;
    g_user_allocs.erase(it);  // pages stay committed; contents are re-zeroed on reuse
    ctx.r[3] = CELL_OK;
}

// sys_memory_get_user_memory_size(sys_memory_info_t* {total, available})
void sys_memory_get_user_memory_size(PPUContext& ctx, u8* base) {
    u32 info = u32(ctx.r[3]);
    if (!info) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    st32(base, info, kUserMemSize);
    st32(base, info + 4, kUserMemSize - g_user_used);
    ctx.r[3] = CELL_OK;
}
void sys_time_get_timebase_frequency(PPUContext& ctx, u8*) { ctx.r[3] = 79800000; }

// --- Memory containers --------------------------------------------------------------
// A container reserves part of the user memory budget; allocations from it are
// placed in the same user memory window.
struct Container {
    u32 size, used = 0;
};
std::map<u32, Container> g_containers;
u32 g_next_container = 0x3F000001;

// sys_memory_container_create(u32* cid, u32 size)
void sys_memory_container_create(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[3]), size = u32(ctx.r[4]);
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    if (!size || (size & 0xFFFFF)) { ctx.r[3] = CELL_EALIGN; return; }
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    if (u64(g_user_used) + size > kUserMemSize) { ctx.r[3] = CELL_ENOMEM; return; }
    g_user_used += size;
    u32 id = g_next_container++;
    g_containers[id] = {size};
    st32(base, out, id);
    ctx.r[3] = CELL_OK;
}
void sys_memory_container_destroy(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    auto it = g_containers.find(u32(ctx.r[3]));
    if (it == g_containers.end()) { ctx.r[3] = CELL_ESRCH; return; }
    if (it->second.used) { ctx.r[3] = CELL_EBUSY; return; }
    g_user_used -= it->second.size;
    g_containers.erase(it);
    ctx.r[3] = CELL_OK;
}
// sys_memory_container_get_size(sys_memory_info_t*, cid)
void sys_memory_container_get_size(PPUContext& ctx, u8* base) {
    u32 info = u32(ctx.r[3]);
    if (!info) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    auto it = g_containers.find(u32(ctx.r[4]));
    if (it == g_containers.end()) { ctx.r[3] = CELL_ESRCH; return; }
    st32(base, info, it->second.size);
    st32(base, info + 4, it->second.size - it->second.used);
    ctx.r[3] = CELL_OK;
}

// --- Memory mapper ---------------------------------------------------------------
// Address ranges are reserved in 256 MB units between 0x40000000 and 0xC0000000
// (RSX local memory starts at 0xC0000000); memory objects are charged against
// the user memory budget and committed when mapped.
constexpr u32 kMapAreaBase = 0x40000000, kMapAreaEnd = 0xC0000000, kMapUnit = 0x10000000;
struct MemObject {
    u32 size, page;
    u32 mapped_at = 0;
    std::vector<u32> also_at;  // further mappings of the same object (separate copies here: see mmapper_map_memory)
    bool zeroed = false;
};
std::map<u32, u32> g_map_areas;  // addr -> size
std::map<u32, MemObject> g_mem_objects;
u32 g_next_mem_id = 0x08000001;

// sys_mmapper_allocate_address(u64 size, u64 flags, u64 alignment, u32* alloc_addr)
void sys_mmapper_allocate_address(PPUContext& ctx, u8* base) {
    u64 size = ctx.r[3], align = ctx.r[5];
    u32 out = u32(ctx.r[6]);
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    if (!size || (size % kMapUnit)) { ctx.r[3] = CELL_EALIGN; return; }
    if (align == 0) align = kMapUnit;
    if (align % kMapUnit) { ctx.r[3] = CELL_EALIGN; return; }
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    for (u64 a = kMapAreaBase; a + size <= kMapAreaEnd; a += align) {
        bool free = true;
        for (auto& [b, s] : g_map_areas)
            if (a < u64(b) + s && u64(b) < a + size) { free = false; break; }
        if (!free) continue;
        g_map_areas[u32(a)] = u32(size);
        st32(base, out, u32(a));
        log(Log::Info, "sys_mmapper_allocate_address(0x%llX) -> %08X", (unsigned long long)size, u32(a));
        ctx.r[3] = CELL_OK;
        return;
    }
    ctx.r[3] = CELL_ENOMEM;
}

bool in_map_area(u32 addr, u32 size) {
    for (auto& [b, s] : g_map_areas)
        if (addr >= b && u64(addr) + size <= u64(b) + s) return true;
    return false;
}

// sys_spu_initialize(max_usable_spu, max_raw_spu)
void sys_spu_initialize(PPUContext& ctx, u8*) {
    log(Log::Info, "sys_spu_initialize(%llu usable, %llu raw)", (unsigned long long)ctx.r[3], (unsigned long long)ctx.r[4]);
    if (ctx.r[3] > 6 || ctx.r[4] > 5) { ctx.r[3] = CELL_EINVAL; return; }
    set_raw_spu_limit(u32(ctx.r[4]));
    ctx.r[3] = CELL_OK;
}

// --- PPU threads ---------------------------------------------------------------
std::mutex g_thread_mutex;
std::map<u32, std::pair<u32, u32>> g_thread_stacks;  // thread id -> (addr, size)

// sys_ppu_thread_get_stack_information(sys_ppu_thread_stack_t* {u32 addr, u32 size})
void sys_ppu_thread_get_stack_information(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[3]);
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(g_thread_mutex);
    auto it = g_thread_stacks.find(ctx.thread_id);
    if (it == g_thread_stacks.end()) { ctx.r[3] = CELL_ESRCH; return; }
    st32(base, out, it->second.first);
    st32(base, out + 4, it->second.second);
    ctx.r[3] = CELL_OK;
}

// --- Timers ----------------------------------------------------------------------
// RFOM_USLEEP_STATS=1 (Killzone 2, 2026-11-10: what the main thread waits on at 60 fps): every 10 s, the sleeps by
// caller (the link register) and requested time: calls, and the time they really took.
namespace {
struct UsleepStat { u64 calls = 0, ns = 0; };
std::mutex g_usleep_mutex;
std::map<std::pair<u64, u64>, UsleepStat> g_usleep_stats;  // (lr, requested us)
std::chrono::steady_clock::time_point g_usleep_report = std::chrono::steady_clock::now();
void usleep_stat(u64 lr, u64 us, u64 ns) {
    std::lock_guard<std::mutex> lk(g_usleep_mutex);
    UsleepStat& s = g_usleep_stats[{lr, us}];
    s.calls++;
    s.ns += ns;
    const auto now = std::chrono::steady_clock::now();
    if (now - g_usleep_report < std::chrono::seconds(10)) return;
    g_usleep_report = now;
    std::vector<std::pair<u64, std::pair<u64, u64>>> v;
    for (auto& [k, st] : g_usleep_stats) v.push_back({st.ns, k});
    std::sort(v.rbegin(), v.rend());
    std::string out;
    for (size_t i = 0; i < v.size() && i < 8; i++) {
        const UsleepStat& st = g_usleep_stats[v[i].second];
        char b[96];
        std::snprintf(b, sizeof b, " lr %08llX usleep(%llu) x%llu = %.0f ms (%.0f us each);", (unsigned long long)v[i].second.first, (unsigned long long)v[i].second.second,
                      (unsigned long long)st.calls, double(st.ns) / 1e6, double(st.ns) / 1e3 / double(st.calls));
        out += b;
    }
    log(Log::Info, "usleep stats (10 s):%s", out.c_str());
    g_usleep_stats.clear();
}
}  // namespace
void sys_timer_usleep(PPUContext& ctx, u8*) {
    ppu_thread_will_block();
    static const bool stats = std::getenv("RFOM_USLEEP_STATS") != nullptr;
    const auto t0 = stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    precise_sleep_for(std::chrono::microseconds(ctx.r[3]));
    if (stats) usleep_stat(ctx.lr, ctx.r[3], u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()));
    ctx.r[3] = CELL_OK;
}
void sys_timer_sleep(PPUContext& ctx, u8*) {
    ppu_thread_will_block();
    std::this_thread::sleep_for(std::chrono::seconds(u32(ctx.r[3])));
    ctx.r[3] = CELL_OK;
}
// sys_time_get_current_time(s64* sec, s64* nsec): wall-clock time
void sys_time_get_current_time(PPUContext& ctx, u8* base) {
    u32 psec = u32(ctx.r[3]), pnsec = u32(ctx.r[4]);
    if (!psec || !pnsec) { ctx.r[3] = CELL_EFAULT; return; }
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    st64(base, psec, u64(ns / 1000000000));
    st64(base, pnsec, u64(ns % 1000000000));
    ctx.r[3] = CELL_OK;
}
// sys_time_get_timezone(s32* timezone_minutes, s32* summertime)
void sys_time_get_timezone(PPUContext& ctx, u8* base) {
    if (!ctx.r[3] || !ctx.r[4]) { ctx.r[3] = CELL_EFAULT; return; }
    st32(base, ctx.r[3], 0);
    st32(base, ctx.r[4], 0);
    ctx.r[3] = CELL_OK;
}

void sys_ppu_thread_yield(PPUContext& ctx, u8*) {
    std::this_thread::yield();
    ctx.r[3] = CELL_OK;
}

bool g_registered = false;
void register_defaults() {
    if (g_registered) return;
    g_registered = true;
    register_sync_syscalls();
    register_thread_syscalls();
    register_raw_spu_syscalls();
    register_spu_thread_syscalls();
    register_syscall(1, "sys_process_getpid", sys_process_getpid);
    register_syscall(3, "sys_process_exit", sys_process_exit);
    register_syscall(22, "sys_process_exit", sys_process_exit);
    register_syscall(43, "sys_ppu_thread_yield", sys_ppu_thread_yield);
    register_syscall(49, "sys_ppu_thread_get_stack_information", sys_ppu_thread_get_stack_information);
    register_syscall(169, "sys_spu_initialize", sys_spu_initialize);
    register_syscall(330, "sys_mmapper_allocate_address", sys_mmapper_allocate_address);
    register_syscall(144, "sys_time_get_timezone", sys_time_get_timezone);
    register_syscall(145, "sys_time_get_current_time", sys_time_get_current_time);
    register_syscall(141, "sys_timer_usleep", sys_timer_usleep);
    register_syscall(142, "sys_timer_sleep", sys_timer_sleep);
    register_syscall(147, "sys_time_get_timebase_frequency", sys_time_get_timebase_frequency);
    register_syscall(348, "sys_memory_allocate", sys_memory_allocate);
    register_syscall(349, "sys_memory_free", sys_memory_free);
    register_syscall(352, "sys_memory_get_user_memory_size", sys_memory_get_user_memory_size);
    register_syscall(341, "sys_memory_container_create", sys_memory_container_create);
    register_syscall(342, "sys_memory_container_destroy", sys_memory_container_destroy);
    // 324 / 325: the debug-kernel numbers of the same calls (R3's PS Move kit creates its container with 324)
    register_syscall(324, "sys_memory_container_create (324)", sys_memory_container_create);
    register_syscall(325, "sys_memory_container_destroy (325)", sys_memory_container_destroy);
    register_syscall(343, "sys_memory_container_get_size", sys_memory_container_get_size);
    register_syscall(403, "sys_tty_write", sys_tty_write);
}
} // namespace

u32 user_alloc(u32 size, u32 align) {
    if (!size) return 0;
    align = std::max<u32>(align, 16);
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    return user_alloc_locked((size + 15) & ~15u, align);
}

bool user_free(u32 addr) {
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    auto it = g_user_allocs.find(addr);
    if (it == g_user_allocs.end()) return false;
    g_user_used -= it->second;
    g_user_allocs.erase(it);
    return true;
}

u32 mmapper_allocate_memory(u32 size, u64 flags, u32* mem_id) {
    u32 page = (flags & SYS_MEMORY_PAGE_SIZE_64K) ? 0x10000 : 0x100000;
    if (!size || (size & (page - 1))) return CELL_EALIGN;
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    if (u64(g_user_used) + size > kUserMemSize) return CELL_ENOMEM;
    g_user_used += size;
    u32 id = g_next_mem_id++;
    g_mem_objects[id] = {size, page};
    *mem_id = id;
    return CELL_OK;
}

u32 mmapper_free_memory(u32 mem_id) {
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    auto it = g_mem_objects.find(mem_id);
    if (it == g_mem_objects.end()) return CELL_ESRCH;
    if (it->second.mapped_at || !it->second.also_at.empty()) return CELL_EBUSY;
    g_user_used -= it->second.size;
    g_mem_objects.erase(it);
    return CELL_OK;
}

u32 mmapper_map_memory(u32 addr, u32 mem_id, u64) {
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    auto it = g_mem_objects.find(mem_id);
    if (it == g_mem_objects.end()) return CELL_ESRCH;
    MemObject& m = it->second;
    if (addr & (m.page - 1)) return CELL_EALIGN;
    if (!in_map_area(addr, m.size)) return CELL_EINVAL;
    auto overlaps = [&](u32 at, u32 size) { return at && addr < u64(at) + size && at < u64(addr) + m.size; };
    for (auto& [id, o] : g_mem_objects) {
        if (overlaps(o.mapped_at, o.size)) return CELL_EBUSY;
        for (u32 a : o.also_at)
            if (overlaps(a, o.size)) return CELL_EBUSY;
    }
    if (m.mapped_at) {
        // A second mapping of the same object (Killzone 2's coroutine stacks, sub_00072060: every 64 KB object read-only
        // at a slot and read-write right above it; the read-only copy is the stack's guard). Real aliasing would need
        // OS views of guest memory; here the second range is a separate, zeroed copy, which is what a guard needs.
        // The first time this happens it is logged: a title that reads one mapping through the other would show it.
        if (!mem::commit(addr, m.size)) return CELL_ENOMEM;
        std::memset(mem::base() + addr, 0, m.size);
        m.also_at.push_back(addr);
        static bool logged = false;
        if (!logged) {
            logged = true;
            log(Log::Info, "sys_mmapper_map_memory(%08X, mem %08X): already mapped at %08X; mapped again as a separate copy (not aliased)",
                addr, mem_id, m.mapped_at);
        }
        return CELL_OK;
    }
    if (!mem::commit(addr, m.size)) return CELL_ENOMEM;
    // Contents belong to the memory object; we only support re-mapping at the same address.
    if (!m.zeroed) { std::memset(mem::base() + addr, 0, m.size); m.zeroed = true; }
    m.mapped_at = addr;
    log(Log::Info, "sys_mmapper_map_memory(%08X, mem %08X, 0x%X bytes)", addr, mem_id, m.size);
    return CELL_OK;
}

u32 mmapper_unmap_memory(u32 addr, u32* mem_id) {
    std::lock_guard<std::mutex> lk(g_mem_mutex);
    for (auto& [id, o] : g_mem_objects)
        if (o.mapped_at == addr) {
            o.mapped_at = 0;
            if (!o.also_at.empty()) { o.mapped_at = o.also_at.back(); o.also_at.pop_back(); }  // (the object stays mapped there)
            *mem_id = id;
            return CELL_OK;
        } else if (auto a = std::find(o.also_at.begin(), o.also_at.end(), addr); a != o.also_at.end()) {
            o.also_at.erase(a);
            *mem_id = id;
            return CELL_OK;
        }
    return CELL_EINVAL;
}

void set_thread_stack(u32 thread_id, u32 addr, u32 size) {
    std::lock_guard<std::mutex> lk(g_thread_mutex);
    g_thread_stacks[thread_id] = {addr, size};
}

void register_syscall(u32 num, const char* name, SyscallFn fn) {
    if (num < g_syscalls.size()) g_syscalls[num] = {name, fn};
}

void init(const elf::Image&, const LaunchOptions& opts) {
    register_defaults();
    g_game_root = opts.game_root;
}

// A NULL-terminated array of 64-bit pointers to copies of `strings`.
static u32 guest_string_array(const std::vector<std::string>& strings) {
    u32 arr = mem::alloc(u32(8 * (strings.size() + 1)), 16);
    for (size_t i = 0; i < strings.size(); i++) {
        u32 len = u32(strings[i].size()) + 1;
        u32 str = mem::alloc(len, 16);
        std::memcpy(mem::base() + str, strings[i].c_str(), len);
        write_be64(mem::base() + arr + 8 * u32(i), str);
    }
    write_be64(mem::base() + arr + 8 * u32(strings.size()), 0);
    return arr;
}

void setup_main_thread(PPUContext& ctx, const elf::Image& img, const LaunchOptions& opts) {
    register_defaults();
    // argv defaults to { "/app_home/EBOOT.BIN" } (an HDD game: its folder on /dev_hdd0); an exitspawned process gets its parent's
    // arguments. The kernel passes both arrays as 64-bit pointers; the CRT compacts them
    // to 32-bit in place.
    std::vector<std::string> args = opts.guest_argv.empty() ? std::vector<std::string>{hle::fs_boot_path()} : opts.guest_argv;
    ctx.r[3] = args.size();  // argc
    ctx.r[4] = guest_string_array(args);
    ctx.r[5] = guest_string_array(opts.guest_envp);
    ctx.r[6] = opts.guest_envp.size();  // envc
    ctx.r[7] = 0x01000000; // main thread id
    ctx.r[8] = img.tls.addr;
    ctx.r[9] = img.tls.filesz;
    ctx.r[10] = img.tls.memsz;
    // The kernel also passes the entry OPD and the malloc page size; the CRT
    // stores r12 into libc's heap page-size variable (0 makes every malloc fail).
    ctx.r[11] = img.entry;
    ctx.r[12] = img.proc_param.present && img.proc_param.malloc_pagesize ? img.proc_param.malloc_pagesize : 0x100000;
    ctx.thread_id = 0x01000000;
}

} // namespace rfom::lv2

namespace rfom {
void syscall(PPUContext& ctx, u8* base) {
    using namespace lv2;
    register_defaults();
    u64 num = ctx.r[11];
    trace_note("syscall %llu (%s) r3=%llX r4=%llX", (unsigned long long)num,
               num < g_syscalls.size() && g_syscalls[num].name ? g_syscalls[num].name : "?",
               (unsigned long long)ctx.r[3], (unsigned long long)ctx.r[4]);
    if (num < g_syscalls.size() && g_syscalls[num].fn) {
        set_current_call(g_syscalls[num].name);
        strace::ev('S', g_syscalls[num].name, u32(ctx.r[3]), u32(ctx.lr));  // (b = the caller: which wait loop)
        g_syscalls[num].fn(ctx, base);
        strace::ev('s', g_syscalls[num].name, u32(ctx.r[3]), 0);
        set_current_call(nullptr);
        trace_note("  %s -> %llX", g_syscalls[num].name, (unsigned long long)ctx.r[3]);
        return;
    }
    static std::mutex m;
    static std::set<u64> reported;
    {
        std::lock_guard<std::mutex> lk(m);
        if (reported.insert(num).second)
            log(Log::Warn, "unimplemented syscall %llu at %08X (r3=%llX r4=%llX)", (unsigned long long)num, ctx.cia,
                (unsigned long long)ctx.r[3], (unsigned long long)ctx.r[4]);
    }
    ctx.r[3] = CELL_ENOSYS;
}
} // namespace rfom

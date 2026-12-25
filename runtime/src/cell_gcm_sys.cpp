// cellGcmSys: the game's interface to the RSX. This provides the GCM state
// (configuration, IO mapping, control register, labels, display buffers), the
// command-buffer context with its out-of-space callback, a FIFO thread that
// consumes the command stream, and a VBlank thread.
//
// The FIFO thread does the flow control (jump/call/return) and hands every method
// to the RSX core (rsx_core.cpp), which executes semaphores, inline transfers and
// flips and keeps the register state. Rendering is not implemented yet.
#include "modules.hpp"
#include <rfom/spu.hpp>
#include "rsx_core.hpp"
#include "rsx_d3d12.hpp"
#include <rfom/lv2.hpp>
#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rfom::strace { extern std::atomic<u32> g_user_commands; }  // (sync_trace.cpp: the "user:<n>" trigger)

namespace rfom::hle {

// Dead Space Extraction's frame-rate ceiling (dse_frame_rate below; the write in sys_time_get_system_time).
std::atomic<bool> g_dse_ceiling60{false};      // keep the ceiling word at 60 where the game writes 30
std::atomic<u32> g_dse_ceiling_rewrites{0};    // how often a 30 was replaced

// The live view's rate (RFOM_FEED_FPS at start; RFOM_PAD_LIVE "feed=<fps>" during the run: tools/autoplay records the
// owner's play at 10 a second while the owner has control, the bot's own runs keep 8).
std::atomic<double> g_feed_fps{0.0};
void feed_fps_request(double fps) {
    if (fps > 0.5 && fps <= 60.0 && g_feed_fps.exchange(fps) != fps)  // (the bot resends it until the window change is logged)
        log(Log::Info, "feed: %.1f frames a second (live)", fps);
}

namespace {

using namespace lv2;
using Clock = std::chrono::steady_clock;
using rsx::DisplayBuffer;
using rsx::kFlipMethod;
using rsx::kLocalBase;
using rsx::kLocalSize;

constexpr u32 CELL_GCM_ERROR_FAILURE = 0x802100FF;
constexpr u32 CELL_GCM_ERROR_INVALID_VALUE = 0x80210002;
constexpr u32 kFragment = 32 * 1024;  // default command buffer fragment

struct Gcm {
    bool initialised = false;
    u32 io_address = 0, io_size = 0;
    u32 context = 0;   // CellGcmContextData {begin, end, current, callback}
    u32 control = 0;   // CellGcmControl {put, get, ref}
    u32 labels = 0;    // 256 labels, 16 bytes apart
    u32 cmd_size = 0;  // default command buffer size
    u32 callback_opd = 0;
    u32 flip_mode = 0;
    u32 vblank_handler = 0;
} g;
std::mutex g_mutex;  // HLE state, and the core's display buffers (written by the game, read at flips)
std::atomic<u32> g_flip_status{0};        // cellGcmGetFlipStatus: 0 done, 1 waiting (reset by the game, cleared at a flip)
std::atomic<s64> g_last_flip_time_us{0};  // cellGcmGetLastFlipTime
rsx::Core g_core;    // executes the methods the FIFO thread reads

u8* B() { return mem::base(); }
u32 io_to_addr(u32 off) { return g_core.cfg.io_ea(off); }  // (through the IO page table: rsx_core.hpp)

rsx::Renderer* g_renderer = nullptr;
std::atomic<Clock::rep> g_last_flip{0};  // Clock ticks of the last flip (0: none yet)

// Flip watchdog (vblank thread): when flips stop for 3 s once the game has been flipping, dump
// every guest thread, SPU and sync object once per stall, with the FIFO position.
// What the FIFO thread is doing (watchdog diagnostics): bit 31 = inside a method (reg in the
// low bits), 0 = between commands; `g_fifo_methods` counts executed methods, `g_fifo_alive`
// is the last loop pass (steady clock ms).
std::atomic<u32> g_fifo_stage{0};
std::atomic<u64> g_fifo_methods{0};
// (RFOM_PACING_LOG, 2026-11-10) per flip: jumps / calls / returns the FIFO took, how many of them went back to where
// they stood or earlier within 64 bytes (a command stream that holds the RSX in a loop), and zero words skipped
u64 g_fifo_jumps = 0, g_fifo_loops = 0, g_fifo_nops = 0;
u64 g_fifo_loop_tsc = 0;  // cycles the FIFO spent in such loops
std::atomic<s64> g_fifo_alive{0};
std::atomic<u64> g_fifo_idle_ns{0};  // time spent with GET == PUT
// The FIFO thread's last control transfers (jump / call / return), for the post-mortems: GET
// outside the IO window (rsx_thread) and a FIFO that runs but no longer flips (watchdog).
// put: PUT when the transfer ran; woke / idle: the transfer was the first word after an idle stretch
// and the word seen while idle (investigations item 23, 2026-11-02: GET took a jump word the game had
// patched into the frame-body start and restored again; whether it woke there was not recorded).
struct FifoHop { u32 at, cmd, next, put, idle; bool woke; };
FifoHop g_fifo_hops[64];
u32 g_fifo_hop_n = 0;
std::string fifo_hops_text() {  // (written by the FIFO thread: a racy read, diagnostics only)
    std::string s;
    for (u32 k = 0; k < 64; k++) {
        const FifoHop& h = g_fifo_hops[(g_fifo_hop_n + k) % 64];
        char buf[96];
        if (h.at || h.cmd) {
            if (h.woke) std::snprintf(buf, sizeof buf, " [%08X: %08X -> %08X put %08X, woke: word %08X while idle]", h.at, h.cmd, h.next, h.put, h.idle);
            else std::snprintf(buf, sizeof buf, " [%08X: %08X -> %08X put %08X]", h.at, h.cmd, h.next, h.put);
            s += buf;
        }
    }
    return s;
}
// The packet the FIFO thread is executing (header address, word): for the post-mortem below.
u32 g_fifo_packet_at = 0, g_fifo_packet_cmd = 0;
std::string fifo_words(u32 off, u32 n) {
    std::string w;
    for (u32 k = 0; k < n; k++) {
        char b[12];
        const u32 o = off + 4 * k;
        std::snprintf(b, sizeof b, " %08X", o < g.io_size ? read_be32(B() + io_to_addr(o)) : 0xDEADBEEFu);
        w += b;
    }
    return w;
}
// The first method no handler knows: usually the FIFO running into data (autoplay boat_08,
// 2026-10-31: 183 unknown methods on subchannel 5 from float pairs, then the NV308A size fatal).
// Where the packet is, the words around it and the last control transfers that led there.
void on_unhandled_method(rsx::Core&, u32 reg, u32 arg) {
    static std::atomic<u32> n{0};
    if (n.fetch_add(1) != 0) return;
    const u32 at = g_fifo_packet_at, put = read_be32(B() + g.control);
    log(Log::Error, "rsx: method %04X (subchannel %u, arg %08X) from packet %08X at IO %08X (put %08X); last control transfers (at: word -> next):%s",
        reg & 0x1FFF, reg >> 13, arg, g_fifo_packet_cmd, at, put, fifo_hops_text().c_str());
    log(Log::Error, "rsx:   packet %08X-64:%s", at - 64, fifo_words(at - 64, 16).c_str());
    log(Log::Error, "rsx:   packet %08X:%s", at, fifo_words(at, 16).c_str());
    for (u32 k = 60; k < 64; k++) {
        const FifoHop& h = g_fifo_hops[(g_fifo_hop_n + k) % 64];
        if (!(h.at || h.cmd)) continue;
        log(Log::Error, "rsx:   hop at %08X-16:%s", h.at - 16, fifo_words(h.at - 16, 12).c_str());
        log(Log::Error, "rsx:   hop next %08X:%s", h.next, fifo_words(h.next, 12).c_str());
    }
    if (const char* e = std::getenv("RFOM_FIFO_DUMP")) {
        if (FILE* f = std::fopen(e, "wb")) {
            std::fwrite(B() + g.control, 1, 0x100, f);
            std::fwrite(B() + g.io_address, 1, g.io_size, f);
            std::fclose(f);
            log(Log::Error, "rsx:   control register + IO window (%u MB) written to %s", g.io_size >> 20, e);
        }
    }
}
void check_flip_stall() {
    static bool dumped = false;
    Clock::rep t = g_last_flip.load(std::memory_order_relaxed);
    if (!t) return;
    auto since = Clock::now() - Clock::time_point(Clock::duration(t));
    if (since < std::chrono::seconds(3)) { dumped = false; return; }
    if (dumped) return;
    dumped = true;
    u32 put = read_be32(B() + g.control), get = read_be32(B() + g.control + 4);
    const u32 stage = g_fifo_stage.load();
    const u64 m0 = g_fifo_methods.load();
    const s64 alive_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() - g_fifo_alive.load();
    char where[48];
    if (stage & 0x80000000u) std::snprintf(where, sizeof where, "inside method %04X", stage & 0xFFFF);
    else std::snprintf(where, sizeof where, "between commands");
    log(Log::Warn, "flip watchdog: no flip for %.1f s (flip %llu; FIFO put %08X get %08X; fifo thread %s, last pass %lld ms ago, %llu methods); dumping threads",
        std::chrono::duration<double>(since).count(), (unsigned long long)g_core.st.flips, put, get, where, (long long)alive_ms, (unsigned long long)m0);
    dump_guest_threads();
    // with RFOM_SPU_LS_DUMP: every SPU's local store + registers as well (live run 102: SPURS SPU 2
    // looped inside a job while the game waited for it, "LooseAttAtomicSync timeout")
    if (const char* dir = std::getenv("RFOM_SPU_LS_DUMP")) {
        static int stalls = 0;
        spu::pc_snapshot_write(std::string(dir) + "/stall" + std::to_string(stalls));
        spu::dump_all_ls(std::string(dir) + "/stall" + std::to_string(stalls++));
    }
    // RFOM_STALL_INTERP=1: then every SPU continues on the interpreter. If the game flips again,
    // recompiled code was looping where the interpreter does not (the loose-attachment job).
    if (const char* e = std::getenv("RFOM_STALL_INTERP"); e && *e == '1') spu::force_interpreter_all();
    // a second look 2 s later: is the FIFO thread moving at all?
    std::thread([m0, get] {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        const u32 get2 = read_be32(B() + g.control + 4);
        const u64 since = g_fifo_methods.load() - m0;
        log(Log::Warn, "flip watchdog: 2 s later: FIFO get %08X (was %08X), %llu methods since, fifo thread %s", get2, get,
            (unsigned long long)since, g_fifo_stage.load() & 0x80000000u ? "inside a method" : "between commands");
        // GET moving with no methods = the FIFO circling through jumps (autoplay run ap_diag2: it
        // had run pointer tables as methods first); where it went (at: word -> next)
        if (since == 0 && get2 != get) log(Log::Warn, "flip watchdog: last FIFO control transfers:%s", fifo_hops_text().c_str());
        // RFOM_FIFO_DUMP=<file>: a stuck FIFO also writes the control register + IO window
        if (const char* e = std::getenv("RFOM_FIFO_DUMP"); e && since == 0) {
            if (FILE* f = std::fopen(e, "wb")) {
                std::fwrite(B() + g.control, 1, 0x100, f);
                std::fwrite(B() + g.io_address, 1, g.io_size, f);
                std::fclose(f);
                log(Log::Warn, "flip watchdog: control register + IO window written to %s", e);
            }
        }
    }).detach();
}

// RFOM_FPS=<n> (game.self, BCES00001): frame rate target instead of the game's 30. The game is
// variable-timestep: its frame clock at 0x10330B40 holds the limiter's period at +4 (1/30 s;
// the limiter sub_001E5D0C waits 0.9 x that per frame), the measured frame time at +0x14,
// smoothed at +0x1C, capped at +8 (0.08 s). Writing +4 on every flip raises the cap; game speed
// follows the measured time. Checked by code bytes so other executables are left alone.
// Flips are also paced by the game's vblank handler (sub_000927E8): it counts down from the
// interval at 0x102A8968 (2 = every other 59.94 Hz vblank) and then raises the frame flag;
// above 30 fps the interval becomes 1.
// Cutscenes and title cards are paced by frames, not time (owner, 2026-10-24: broken at 60), so
// they stay at 30: the float at 0x1017A684 is 0 there and 0.5 in gameplay (found by diffing
// memory snapshots of title card / in-engine cinematic vs. gameplay in levels 1 and 3; it stays
// 0.5 through movement, firing and the pause menu).
// In-engine cutscenes are the level scripts' "Non-Interactive Scene - Start" nodes
// (sub_00238780 -> sub_00030EA4): the scene manager object [0x1017DD08] holds the playing scene's
// id at +0xC4, -1 when none (level 3-0 intro: 10 for its 25 s, -1 in gameplay and the pause menu).
// Returns -1 when no scene plays, the object does not exist (yet) or this is not game.self.
bool is_game_self() {  // game.self of BCES00001, checked by the code bytes of its frame limiter
    constexpr u32 kLimiter = 0x001E5D0C;
    static const bool is_game = mem::is_committed(kLimiter) && read_be32(B() + kLimiter) == 0xF821FF61 &&
                                read_be32(B() + kLimiter + 0xC) == 0x83C28698;  // stdu r1,-160(r1) ... lwz r30,-31080(r2)
    return is_game;
}
s32 playing_scene() {
    constexpr u32 kSceneManager = 0x1017DD08;
    if (!is_game_self() || !mem::is_committed(kSceneManager)) return -1;
    const u32 g = read_be32(B() + kSceneManager);
    if (!g || !mem::is_committed(g + 0xC4)) return -1;
    return s32(read_be32(B() + g + 0xC4));
}

// R2 (BCES00226, experimental): its vblank handler sub_006B55C4 (code bytes checked) counts down
// from the interval in a struct at [[0x00DE6238] - 0x8000] (+0 interval, 2; +4 countdown; +8 the
// frame flag's address) and raises the flag that releases the next frame: 29.97 fps. RFOM_FPS >= 31
// sets the interval to 1. Whether R2's game speed follows the frame time (variable timestep) and
// which states must stay at 30 (cutscenes) is not established yet.
void apply_fps_target_r2(float period) {
    constexpr u32 kHandler = 0x006B55C4, kToc = 0x00DE6238;
    static const bool is_r2 = mem::is_committed(kHandler) && read_be32(B() + kHandler) == 0xFBC1FFF0 &&
                              read_be32(B() + kHandler + 4) == 0x83C29230;  // std r30,-16(r1); lwz r30,-28112(r2)
    static bool told = false;
    if (!told) { told = true; log(Log::Info, "RFOM_FPS (R2): handler check %s", is_r2 ? "ok" : "failed (not R2)"); }
    if (!is_r2 || !mem::is_committed(kToc)) return;
    // The frame limiter sub_00635D28(vblanks) (main loop: sub_002C8E34 passes 2.0) sleeps until a
    // timebase deadline at [timing + 0x208], then advances it by vblanks x the float at
    // [timing + 0x238] (seconds per vblank, 1/59.94); timing = [[0x00DE6128] - 0x7FF8]. Scaling
    // that float by fps / 30 raises the cap.
    {
        constexpr u32 kLimToc = 0x00DE6128;
        const u32 q = read_be32(B() + kLimToc) - 0x7FF8;
        const u32 t = mem::is_committed(q) ? read_be32(B() + q) : 0u;
        if (t && mem::is_committed(t + 0x23C)) {
            static float orig = 0.0f;
            const float scale = std::bit_cast<float>(read_be32(B() + t + 0x238));
            // RFOM_FPS_DUMP=1 (investigation): the timing object's words 0x1F0..0x260 every 300 flips
            static const bool dump = std::getenv("RFOM_FPS_DUMP") != nullptr;
            static u32 n = 0;
            if (dump && ++n % 300 == 0) {
                std::string s;
                for (u32 o = 0x1F0; o < 0x260; o += 4) {
                    const u32 v = read_be32(B() + t + o);
                    char b[40];
                    std::snprintf(b, sizeof b, " %03X:%08X(%g)", o, v, std::bit_cast<float>(v));
                    s += b;
                }
                log(Log::Info, "RFOM_FPS (R2): timing%s", s.c_str());
            }
            if (orig == 0.0f && scale > 0.01f && scale < 0.02f) orig = scale;
            if (orig != 0.0f) {
                const float want_scale = orig * period * 29.97f;
                static u32 logs = 0;
                if (scale != want_scale) {
                    if (logs++ < 4) log(Log::Info, "RFOM_FPS (R2): limiter timing at %08X, seconds per vblank %g -> %g", t, scale, want_scale);
                    write_be32(B() + t + 0x238, std::bit_cast<u32>(want_scale));
                }
            }
        }
    }
    const u32 p = read_be32(B() + kToc) - 0x8000;
    if (!mem::is_committed(p)) return;
    const u32 s = read_be32(B() + p);
    if (!s || !mem::is_committed(s + 8)) return;
    const u32 want = period < 1.0f / 31.0f ? 1u : 2u;
    const u32 iv = read_be32(B() + s);
    static u32 seen = 0;
    if (seen++ == 300) log(Log::Info, "RFOM_FPS (R2): struct at %08X: interval %u countdown %u flag @%08X", s, iv, read_be32(B() + s + 4), read_be32(B() + s + 8));
    if (iv >= 1 && iv <= 4 && iv != want) {
        static u32 logs = 0;
        if (logs++ < 4) log(Log::Info, "RFOM_FPS (R2): vblank interval at %08X %u -> %u", s, iv, want);
        write_be32(B() + s, want);
    }
}

// R3 (BCES01118): the level scripts' cinematics with CinematicControl.camera / camera_and_hero
// take the camera. Playing cinematics: count at 0x011A3504 (<= 64), player indices at 0x011A3404,
// players at [0x011A3400] + i x 0x1D0 with the cinematic's handle at +0xC8 (sub_003D214C starts one,
// sub_003D0308 stops it; lis r4,0x11a / lwz r3,0x3504(r4) at 0x003D0318 / 30 checked). Definitions
// (Lua `define`): count at 0x012AE490, 32-byte entries at 0x01283090 with the handle at +0x18 and
// the control flags at +0x0A (bit 0 camera, bit 1 hero; set_cinematic_control) — the lookup
// sub_006FC04C, bytes checked. A playing cinematic with camera control = cutscene, as the game's own
// stop code tests it. Ambient / looping cinematics without camera control do not count. (0x011A3548
// only holds a pending camera cinematic for one update.) Returns its handle, 0 for none (or when
// the code bytes are not R3's).
bool r3_cinematic_code_ok() {
    static const bool ok = mem::is_committed(0x006FC06C) && read_be32(B() + 0x003D0318) == 0x3C80011A &&
                           read_be32(B() + 0x003D0330) == 0x80643504 && read_be32(B() + 0x006FC04C) == 0x3CA0012B &&
                           read_be32(B() + 0x006FC058) == 0x8125E490 && read_be32(B() + 0x006FC068) == 0x3D000128 &&
                           read_be32(B() + 0x006FC06C) == 0x310830A8;
    return ok;
}

u64 r3_camera_cinematic() {
    if (!r3_cinematic_code_ok()) return 0;
    constexpr u32 kPlayers = 0x011A3400, kIndex = 0x011A3404, kCount = 0x011A3504, kDefs = 0x01283090, kDefCount = 0x012AE490;
    if (!mem::is_committed(kCount) || !mem::is_committed(kDefCount)) return 0;
    const u32 n = std::min(read_be32(B() + kCount), 64u), defs = read_be32(B() + kDefCount), base = read_be32(B() + kPlayers);
    if (!n || !base || defs > 4096 || !mem::is_committed(kDefs + defs * 0x20)) return 0;
    for (u32 i = 0; i < n; i++) {
        const u32 p = base + read_be32(B() + kIndex + 4 * i) * 0x1D0;
        if (!mem::is_committed(p + 0xD0)) continue;
        const u64 h = u64(read_be32(B() + p + 0xC8)) << 32 | read_be32(B() + p + 0xCC);
        if (!h) continue;
        for (u32 d = 0; d < defs; d++) {
            const u32 e = kDefs + d * 0x20;
            if ((u64(read_be32(B() + e + 0x18)) << 32 | read_be32(B() + e + 0x1C)) != h) continue;
            if (read_be16(B() + e + 0xA) & 1) return h;
            break;
        }
    }
    return 0;
}

// R3: the main loop's end of frame sub_00411030 calls the frame limiter sub_00736BB0(vblanks) with
// the float at 0x00411000 (2.0: two vblanks of 1/59.94 s, 29.97 fps), loaded by lis r3,0x41 /
// addi r3,r3,0x1000 / lfs f1,0(r3) at 0x00411060 / 68 / 70 (bytes checked). RFOM_FPS sets that
// count to 59.94 x period (1.0 at 60). Returns false when the code is not R3's.
bool apply_fps_target_r3(float period) {
    constexpr u32 kCount = 0x00411000;
    static const bool is_r3 = mem::is_committed(0x00411070) && read_be32(B() + 0x00411060) == 0x3C600041 &&
                              read_be32(B() + 0x00411068) == 0x38631000 && read_be32(B() + 0x00411070) == 0xC0230000;
    if (!is_r3) return false;
    // In-engine cutscenes stay at 30 (owner rule: cutscenes at 30): a cinematic with the camera
    // (r3_camera_cinematic). RFOM_FPS_CUTSCENES=1: cutscenes at the target too.
    const bool cine_ok = r3_cinematic_code_ok();
    static const bool cine_fast = [] { const char* e = std::getenv("RFOM_FPS_CUTSCENES"); return e && *e == '1'; }();
    const u64 cine = cine_ok && !cine_fast && period < 1.0f / 31.0f ? r3_camera_cinematic() : 0;
    const bool cutscene = cine != 0;
    {
        static int was = -1;
        if (int(cutscene) != was && period < 1.0f / 31.0f) {
            if (was >= 0 || cutscene)
            {
                char what[64] = "gameplay";
                if (cutscene) std::snprintf(what, sizeof what, "cutscene (cinematic %016llX has the camera)", (unsigned long long)cine);
                log(Log::Info, "RFOM_FPS (R3): %s -> %.0f fps", what, cutscene ? 30.0 : 1.0 / period);
            }
            was = int(cutscene);
        }
        if (!cine_ok && period < 1.0f / 31.0f) {
            static bool told = false;
            if (!told) { told = true; log(Log::Warn, "RFOM_FPS (R3): cinematic player code bytes differ: cutscenes not held at 30"); }
        }
    }
    if (cutscene) period = 1.0f / 30.0f;
    float want = std::max(0.5f, period * 59.94f);
    if (std::fabs(want - std::round(want)) < 0.05f) want = std::round(want);  // (30 -> 2.0 exactly, 60 -> 1.0)
    const float now = std::bit_cast<float>(read_be32(B() + kCount));
    if (now != want && now >= 0.5f && now <= 4.0f) {
        static u32 logs = 0;
        if (logs++ < 8) log(Log::Info, "RFOM_FPS (R3): limiter vblanks %g -> %g", now, want);
        write_be32(B() + kCount, std::bit_cast<u32>(want));
    }
    // Game time: the time manager at 0x012DAD68 (+4 minimum frame time 1/30, +8 maximum 0.2, +0x10
    // scale 1, +0x14 / +0x18 the measured frame time and rate; sub_00411030 loads +4 at 0x004110C8 /
    // D0 / D8, bytes checked) counts every frame as at least the minimum. At 60 fps the opening
    // cutscene and the chapter title ran twice as fast (headless speed30 / speed60, screenshots at the
    // same wall-clock offsets). As on R2 the minimum becomes 1/120 s (RFOM_GAME_DT_FLOOR=0: the game's).
    static const bool floor_on = [] { const char* e = std::getenv("RFOM_GAME_DT_FLOOR"); return !(e && *e == '0'); }();
    static const bool tm_ok = read_be32(B() + 0x004110C8) == 0x3C80012E && read_be32(B() + 0x004110D0) == 0x3084AD68 &&
                              read_be32(B() + 0x004110D8) == 0xC0440004;
    constexpr u32 kMinDt = 0x012DAD6C;
    constexpr float kFloor = 1.0f / 120.0f;
    if (floor_on && tm_ok && mem::is_committed(kMinDt + 4)) {
        const float lo = std::bit_cast<float>(read_be32(B() + kMinDt)), hi = std::bit_cast<float>(read_be32(B() + kMinDt + 4));
        if (lo > kFloor && lo < 0.05f && hi > lo) {
            static u32 logs = 0;
            if (logs++ < 4) log(Log::Info, "RFOM_FPS (R3): game time minimum frame time %g -> %g s", lo, kFloor);
            write_be32(B() + kMinDt, std::bit_cast<u32>(kFloor));
        }
    }
    return true;
}

// R2's game time (FUN_006BFD50, the time manager at [[0x00DE6280] - 0x8000]): each frame's real
// time is clamped to [+4, +8] seconds, then added to the game clocks (+0x70, +0xA0: scale, dt,
// fps, ..., total at +0x14 of each; real time = clock 0 at +0x10, total at +0x24). Levels set the
// minimum to 1/30 s (the front end 1/75), the maximum 0.08. The PS3 paces frames exactly, so the
// minimum never applies there; here every catch-up frame after a slow one (and every frame above
// 30 fps) was counted as 1/30: game time ran x1.004 at 30 fps headless (boot 127), x1.05-1.14 at
// 31-34 fps (boot 135), more with the frame jitter of visible runs — the owner's "cinematics
// slightly fast" (to confirm) — and would run at double speed at 60. The minimum becomes 1/120 s
// (RFOM_GAME_DT_FLOOR=0 keeps the game's value). Checked by the code bytes of FUN_006BFD50 and
// FUN_006BFAD4 (lwz r30,-28040(r2) = the TOC slot 0x00DE6280).
// R2 state for RFOM_FPS, refreshed each flip by r2_game_time(): the time manager's state (0 running,
// 2 paused: pause menu, Bink movies; -1 unknown) and the current level, from the path of the
// level's cached pack in the pack table entry at 0x00F51240 (+0x34: "/packed/levels/<name>/
// level_cached"; "lobby" = the front end).
s32 g_r2_time_state = -1;
std::string g_r2_level;

void r2_game_time() {
    static const bool on = [] { const char* e = std::getenv("RFOM_GAME_DT_FLOOR"); return !(e && *e == '0'); }();
    static const bool dump = std::getenv("RFOM_FPS_DUMP") != nullptr;
    constexpr u32 kTimeMgr = 0x006BFD50, kTick = 0x006BFAD4, kSlot = 0x00DE6280, kPackPath = 0x00F51274;
    static const bool is_r2 = mem::is_committed(kTimeMgr) && read_be32(B() + kTimeMgr) == 0xF821FF51 &&
                              read_be32(B() + kTimeMgr + 4) == 0x7C8802A6 && read_be32(B() + kTick + 0xC) == 0x83C29278;
    if (!is_r2 || !mem::is_committed(kSlot)) return;
    {
        constexpr char kPrefix[] = "/packed/levels/";
        const char* s = reinterpret_cast<const char*>(B() + kPackPath);
        std::string level;
        if (mem::is_committed(kPackPath + 64) && std::strncmp(s, kPrefix, sizeof kPrefix - 1) == 0) {
            const char* name = s + sizeof kPrefix - 1;
            const char* end = static_cast<const char*>(std::memchr(name, '/', 32));
            if (end) level.assign(name, end);
        }
        if (level != g_r2_level) {
            log(Log::Info, "game: level \"%s\"", level.c_str());
            g_r2_level = level;
        }
    }
    const u32 tq = read_be32(B() + kSlot) - 0x8000;
    const u32 tm = mem::is_committed(tq) ? read_be32(B() + tq) : 0u;
    if (!tm || !mem::is_committed(tm + 0xC0)) { g_r2_time_state = -1; return; }
    g_r2_time_state = s32(read_be32(B() + tm));
    auto f = [&](u32 o) { return std::bit_cast<float>(read_be32(B() + tm + o)); };
    constexpr float kFloor = 1.0f / 120.0f;
    const float lo = f(4);
    if (on && lo > kFloor && lo < 0.05f && f(8) > lo) {
        static u32 logs = 0;
        if (logs++ < 4) log(Log::Info, "game time: time manager %08X minimum frame time %g -> %g s", tm, lo, kFloor);
        write_be32(B() + tm + 4, std::bit_cast<u32>(kFloor));
    }
    static u32 n = 0;
    static float real0 = 0, game0 = 0;
    static u32 n0 = 0;
    ++n;
    if (dump && n % 30 == 0)
        log(Log::Info, "game time: flip %u state %u lo %g dt %g display draws %u", n, read_be32(B() + tm), f(4), f(0xA4), g_core.last_display_draws());
    if (dump && n % 300 == 0) {
        const float real = f(0x24), game = f(0xB4);
        if (real0 != 0)
            log(Log::Info, "game time: state %u clamp %g..%g: real +%.3f s, game +%.3f s (x%.4f) over %u flips", read_be32(B() + tm), f(4), f(8),
                real - real0, game - game0, (game - game0) / (real - real0), n - n0);
        real0 = real; game0 = game; n0 = n;
    }
}

void apply_fps_target() {
    // RFOM_FPS, or the main menu's PC SETTINGS > FRAME RATE (live; 30 = 1/30, the game's own)
    const float wanted = pc_fps_period();
    if (wanted == 0.0f) return;
    if (apply_fps_target_r3(wanted)) {  // (R3: everywhere for now; the cutscene rule to establish)
        static const bool dump = std::getenv("RFOM_FPS_DUMP") != nullptr;
        static u32 n = 0;
        if (dump && ++n % 30 == 0) log(Log::Info, "RFOM_FPS (R3): display draws %u", g_core.last_display_draws());
        return;
    }
    // HUD test (both games): sequences without the HUD (cinematics, loading) draw few times into
    // the display buffer per frame (FoM gameplay ~75, menus ~60, cinematic ~4; R2 gameplay ~25,
    // pause menu ~78, iceland's opening cinematic 5, loading 1-10). Hysteresis: that state changes
    // after 4 frames in a row.
    static bool hud = true;
    static int streak = 0;
    const u32 hud_min = g_r2_time_state >= 0 ? 15u : 20u;
    const bool hud_now = g_core.last_display_draws() >= hud_min;
    streak = hud_now != hud ? streak + 1 : 0;
    if (streak >= 4) { hud = hud_now; streak = 0; }
    if (g_r2_time_state >= 0) {
        // R2: the target only in gameplay. The front end and the pause menu animate per frame
        // (the main menu's ticker ran twice as fast at 60); the time manager is paused (state 2)
        // for the pause menu and the Bink movies; cinematics hide the HUD. Game speed follows the
        // frame time (r2_game_time's floor).
        // Front end: the level slot is empty before the first level loads; after quitting to the
        // main menu the last uncached pack opened is the lobby's.
        static u32 tick = 0;
        static std::string pack;
        if (tick++ % 30 == 0) pack = fs_last_level_pack();
        const bool front = g_r2_level.empty() || g_r2_level == "lobby" || pack == "lobby";
        // Gameplay without the HUD (swimming: HUD and weapon hidden, live run 123 — 30 fps there
        // with the GPU half idle): the player update running with input not locked counts as
        // gameplay; the HUD test decides only when it does not run (loading, cinematics).
        const bool control = r2_player_in_control();
        const int state = front ? 0 : g_r2_time_state != 0 ? 1 : (!hud && !control) ? 2 : 3;
        const float period = state == 3 ? wanted : 1.0f / 30.0f;
        static int was_state = -1;
        static bool was_hud = true;
        if (state != was_state || (state == 3 && hud != was_hud)) {
            was_state = state;
            was_hud = hud;
            static const char* const kNames[] = {"front end", "paused / movie", "no HUD (cinematic / loading)", "gameplay"};
            log(Log::Info, "RFOM_FPS: %s%s -> %.0f fps (%s)", kNames[state], state == 3 && !hud ? " (no HUD, player in control)" : "", 1.0 / period,
                r2_player_state_text().c_str());
        }
        apply_fps_target_r2(period);
        return;
    }
    apply_fps_target_r2(wanted);
    constexpr u32 kClock = 0x10330B40, kGameplay = 0x1017A684;
    if (!is_game_self() || !mem::is_committed(kClock + 4)) return;
    // Mid-level in-engine cutscenes keep that float at 0.5: the scene manager says when one plays
    // (scripted scenes); the HUD test above catches sequences that do not go through it.
    // Scripted sequences can also replay recorded controller input to the player (level 3-1
    // opening): the recording advances one entry per frame, so they stay at 30 too.
    const s32 scene = playing_scene();
    // That float is 0 for all of level 3-2 (owner runs rec47 / rec48: 30 fps there): the player
    // update running (the aim hook, cell_pad.cpp) counts as gameplay too.
    const bool in_play = (mem::is_committed(kGameplay) && read_be32(B() + kGameplay) != 0) || game_player_active();
    // menu / scene / no HUD / recorded input / gameplay
    const int state = !in_play ? 0 : scene >= 0 ? 1 : !hud ? 2 : game_input_playback() ? 3 : 4;
    const float period = state == 4 ? wanted : 1.0f / 30.0f;
    static int was_state = 0;
    if (state != was_state) {
        was_state = state;
        static const char* const kNames[] = {"title card / menu", "scripted scene", "no HUD", "recorded input", "gameplay"};
        if (state == 1)
            log(Log::Info, "RFOM_FPS: scripted scene %d -> %.0f fps", scene, 1.0 / period);
        else
            log(Log::Info, "RFOM_FPS: %s -> %.0f fps", kNames[state], 1.0 / period);
    }
    float cur = std::bit_cast<float>(read_be32(B() + kClock + 4));
    // The game sets the period to 0 (no limiter) and the vblank interval back to 2 at times (the
    // pause menu): the interval below is enforced regardless, the period only while it is set.
    if (cur > 0.002f && cur < 0.2f && cur != period) write_be32(B() + kClock + 4, std::bit_cast<u32>(period));
    constexpr u32 kVblankInterval = 0x102A8968;
    const u32 want = period < 1.0f / 31.0f ? 1u : 2u;
    if (mem::is_committed(kVblankInterval)) {
        u32 iv = read_be32(B() + kVblankInterval);
        if (iv >= 1 && iv <= 4 && iv != want) write_be32(B() + kVblankInterval, want);
    }
}

// Pausing cutscenes (game.self): the game opens no pause menu during scripted scenes, recorded-
// input sequences or movies. A START tap (< 0.4 s; holding it 0.75 s skips instead, see
// game_patches.cpp) pauses here: the flip waits, so the game's frame loop stops, and the audio
// block clock stops, so its sound and movie threads wait too. Another tap resumes. The game does
// not poll the pad meanwhile: START is read directly (pad0_start_now).
void cutscene_pause() {
    if (!is_game_self()) return;
    static bool was_down = false;
    static Clock::time_point down_since{};
    const bool down = pad0_start_now();
    const auto now = Clock::now();
    if (down && !was_down) down_since = now;
    const bool tap = !down && was_down && now - down_since < std::chrono::milliseconds(400);
    was_down = down;
    if (!tap) return;
    const s32 scene = playing_scene();
    const bool recorded = game_input_playback(), movie = game_movie_playing();
    if (scene < 0 && !recorded && !movie) return;
    log(Log::Info, "pause: %s paused (START)", movie ? "movie" : scene >= 0 ? "scripted scene" : "recorded-input sequence");
    audio_set_paused(true);
    bool prev = false, pressed = false;
    for (;;) {
        precise_sleep_for(std::chrono::milliseconds(10));
        g_last_flip.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);  // flip watchdog
        const bool d = pad0_start_now();
        if (d && !prev) pressed = true;
        if (!d && prev && pressed) break;  // resume on the release of a new press
        prev = d;
    }
    audio_set_paused(false);
    log(Log::Info, "pause: resumed");
}

// --- Flip: present the display buffer and log the frame rate ------------------------------
// RFOM_FIND_WORDS="flip:hexA[,hexB[,gap]]" (investigation): at that flip, every place in guest
// memory where the big-endian word A sits (with B within gap bytes, default 16), logged. Finds
// run-time structures by their values (R3's time manager: 1/30 next to 0.08).
void find_words_once() {
    static const struct Spec { u64 flip = 0; u32 a = 0, b = 0, gap = 16; bool has_b = false; } spec = [] {
        Spec s;
        const char* e = std::getenv("RFOM_FIND_WORDS");
        if (!e) return s;
        char* p;
        s.flip = std::strtoull(e, &p, 10);
        if (*p == ':') s.a = u32(std::strtoul(p + 1, &p, 16));
        if (*p == ',') { s.b = u32(std::strtoul(p + 1, &p, 16)); s.has_b = true; }
        if (*p == ',') s.gap = u32(std::strtoul(p + 1, &p, 10));
        return s;
    }();
    static u64 flips = 0;
    if (!spec.flip || ++flips != spec.flip) return;
    u32 hits = 0;
    for (u32 page = 0x00010000; page < 0xC0000000u && hits < 64; page += 0x1000) {
        if (!mem::is_committed(page)) continue;
        for (u32 o = 0; o < 0x1000; o += 4) {
            if (read_be32(B() + page + o) != spec.a) continue;
            const u32 at = page + o;
            if (spec.has_b) {
                bool near = false;
                for (u32 d = 4; d <= spec.gap && !near; d += 4)
                    near = (at + d < page + 0x1000 && read_be32(B() + at + d) == spec.b) || (o >= d && read_be32(B() + at - d) == spec.b);
                if (!near) continue;
            }
            std::string s;
            for (u32 k = 0; k < 16 && mem::is_committed(at - 16 + 4 * k); k++) {
                char w[12];
                std::snprintf(w, sizeof w, " %08X", read_be32(B() + at - 16 + 4 * k));
                s += w;
            }
            log(Log::Info, "RFOM_FIND_WORDS: %08X at %08X: words from -0x10:%s", spec.a, at, s.c_str());
            if (++hits >= 64) break;
        }
    }
    log(Log::Info, "RFOM_FIND_WORDS: %u hits at flip %llu", hits, (unsigned long long)spec.flip);
}

// RFOM_FEED: one frame, box-filtered to RFOM_FEED_WIDTH pixels wide, as a bottom-up 24-bit BMP
// (written to <file>.tmp and renamed over <file>).
void write_feed(const char* path, const std::vector<u32>& px, u32 w, u32 h) {
    static const u32 want = [] { const char* e = std::getenv("RFOM_FEED_WIDTH"); const u32 v = e ? u32(std::atoi(e)) : 480u; return std::clamp(v, 64u, 1920u); }();
    const u32 ow = std::min(want, w), oh = std::max(1u, u32(u64(h) * ow / w));
    const u32 row = (ow * 3 + 3) & ~3u;
    std::vector<u8> out(54 + size_t(row) * oh, 0);
    auto le32 = [&](size_t at, u32 v) { for (int i = 0; i < 4; i++) out[at + i] = u8(v >> (8 * i)); };
    out[0] = 'B'; out[1] = 'M';
    le32(2, u32(out.size())); le32(10, 54); le32(14, 40); le32(18, ow); le32(22, oh);
    out[26] = 1; out[28] = 24; le32(34, u32(row) * oh);
    for (u32 y = 0; y < oh; y++) {
        const u32 y0 = u32(u64(y) * h / oh), y1 = std::max(y0 + 1, u32(u64(y + 1) * h / oh));
        u8* dst = out.data() + 54 + size_t(oh - 1 - y) * row;
        for (u32 x = 0; x < ow; x++) {
            const u32 x0 = u32(u64(x) * w / ow), x1 = std::max(x0 + 1, u32(u64(x + 1) * w / ow));
            u32 r = 0, g = 0, b = 0, n = 0;
            for (u32 yy = y0; yy < y1; yy++)
                for (u32 xx = x0; xx < x1; xx++) {
                    const u32 p = px[size_t(yy) * w + xx];
                    r += (p >> 16) & 0xFF; g += (p >> 8) & 0xFF; b += p & 0xFF; n++;
                }
            dst[3 * x] = u8(b / n); dst[3 * x + 1] = u8(g / n); dst[3 * x + 2] = u8(r / n);
        }
    }
    const std::string tmp = std::string(path) + ".tmp";
    if (FILE* f = std::fopen(tmp.c_str(), "wb")) {
        std::fwrite(out.data(), 1, out.size(), f);
        std::fclose(f);
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
    }
}

void flip_handler_notify();  // cellGcmSetFlipHandler (below)

// --- Dead Space Extraction: the engine's frame-rate governor and the vblank it flips on (2026-11-12) ---------
// EngineX's main loop (sub_00489F34, the adaptive tick chosen by the byte at 0x0064E7CC) spins on the system
// time until a deadline at app + 0xB8, runs the frame, and adds 1,000,000 / fps to the deadline; fps is at
// app + 0xC0 and the time step follows it (sub_0039601C). After each frame: later than one period -> fps - 1
// (not below the floor at 0x0064E868, 30); in time -> fps + 3 up to the ceiling at 0x0064E86C. The game's state
// handler (sub_000D5C70) sets the ceiling to 60 in the front end and to 30 in a level, and relies on the level's
// frames being late at 60 to bring fps down. Here they are not late: fps stayed wherever the last late frame
// left it (56-58 after the menus, 30 after a load hitch, anything in between on a busy PC), and a 57 fps
// deadline against a 59.94 Hz vblank is a 33 ms frame every half second.
//  - The governor's fps is clamped to its ceiling at each flip, and the ceiling stays at 60 in a level (the
//    default, the owner's choice 2026-11-12). RFOM_DSE_FPS=30 keeps the game's own ceiling (a level runs at the
//    console's 30); RFOM_DSE_FPS=0 leaves the governor alone.
//  - The vblank is locked to the game's deadline (RFOM_VBLANK_LOCK, below): a 30.000 fps deadline against two
//    59.94 Hz vblanks drifts 33 us a frame, and every 16.7 s it crossed a vblank with a burst of 50 ms frames.
constexpr u32 kDseGovernor = 0x00489F34, kDseAppPtrToc = 0x00640574, kDseFpsFloor = 0x0064E868, kDseFpsCeiling = 0x0064E86C;

bool is_dse() {  // NPEB00347's EBOOT, by the code words of its adaptive tick
    static const bool yes = mem::is_committed(kDseGovernor) && mem::is_committed(0x0048A1C4) && mem::is_committed(kDseFpsCeiling) &&
                            read_be32(B() + kDseGovernor) == 0xF821FF41 && read_be32(B() + kDseGovernor + 4) == 0x7C0802A6 &&
                            read_be32(B() + kDseGovernor + 8) == 0xFB410090 && read_be32(B() + 0x0048A1C4) == 0x917F00C0 &&
                            read_be32(B() + kDseAppPtrToc) != 0;
    return yes;
}

std::atomic<u32> g_dse_fps{0};  // the governor's fps after the last flip (0: not this title / not running yet)

void dse_frame_rate() {
    if (!is_dse()) return;
    static const int mode = [] {  // -1 leave alone, 0 the game's ceiling, else the ceiling to keep in a level
        const char* e = std::getenv("RFOM_DSE_FPS");
        if (!e || !*e) return 60;
        const int v = std::atoi(e);
        return v == 0 ? -1 : v == 30 ? 0 : 60;
    }();
    if (mode < 0) return;
    u8* base = B();
    const u32 holder = read_be32(base + kDseAppPtrToc);
    if (!mem::is_committed(holder)) return;
    const u32 app = read_be32(base + holder);
    if (!app || !mem::is_committed(app + 0xC0)) return;
    u32 ceiling = read_be32(base + kDseFpsCeiling);
    const u32 floor = read_be32(base + kDseFpsFloor);
    // Fallback (RFOM_DSE_FPS_FALLBACK=0 off): a level that cannot keep 60 would sit between 30 and 60, which is
    // uneven on a 60 Hz vblank (one 80 ms hitch on a busy PC left a run at 30-38 fps for its remaining 110 s).
    // When the governor is below 60 at 40 of 120 flips, the game's own ceiling of 30 is restored for a hold
    // time (20 s, doubled up to 160 s when 60 fails again within a minute of the retry), then 60 is tried again.
    using clk = std::chrono::steady_clock;
    static const bool fallback = [] { const char* e = std::getenv("RFOM_DSE_FPS_FALLBACK"); return !(e && *e == '0'); }();
    //
    // The game writes its ceiling again during a level's frames, and the governor reads it on the main thread
    // right after a sys_time_get_system_time call, while this function runs on the FIFO thread: a 60 written
    // only here lost that race whenever the FIFO thread was behind, and the governor then never rose again.
    // So the write is also done inside that call (sys_prx_for_user.cpp) while g_dse_ceiling60 is set; its
    // counter tells a level (the game keeps writing 30) from the front end (the game's own 60).
    static bool holding = false;
    static u32 win_n = 0, win_low = 0, hold_s = 20, fb_logs = 0, seen_rewrites = 0;
    static clk::time_point hold_until{}, retry_at{};
    if (holding && (ceiling != 30 || clk::now() >= hold_until)) {  // (ceiling changed: the game left the level)
        holding = false;
        retry_at = clk::now();
        win_n = win_low = 0;
        if (fb_logs++ < 40) log(Log::Info, "frame governor: trying 60 fps again");
    }
    g_dse_ceiling60.store(mode == 60 && !holding, std::memory_order_relaxed);
    if (mode == 60 && ceiling == 30 && !holding) {
        static bool logged = false;
        if (!logged) log(Log::Info, "frame governor: the level's frame-rate ceiling stays at 60 (the game sets 30; RFOM_DSE_FPS=30 keeps the game's)");
        logged = true;
        write_be32(base + kDseFpsCeiling, 60);
        ceiling = 60;
        g_dse_ceiling_rewrites.fetch_add(1, std::memory_order_relaxed);
    }
    const u32 rewrites = g_dse_ceiling_rewrites.load(std::memory_order_relaxed);
    const bool level = rewrites != seen_rewrites;  // the game wrote its 30 since the last flip
    seen_rewrites = rewrites;
    const u32 fps = read_be32(base + app + 0xC0);
    if (!level) win_n = win_low = 0;
    if (level) {  // RFOM_DSE_FPS_LOG=1: what the governor did over each 600 level flips
        static const bool stat_log = [] { const char* e = std::getenv("RFOM_DSE_FPS_LOG"); return e && *e == '1'; }();
        static u32 n = 0, low = 0, lo = 60;
        n++;
        if (fps < 60) low++;
        lo = std::min(lo, fps);
        if (n == 600) {
            if (stat_log) log(Log::Info, "frame governor: %u of 600 level flips below 60 fps (lowest %u)%s", low, lo, holding ? ", holding 30" : "");
            n = low = 0;
            lo = 60;
        }
    }
    if (fallback && level && !holding && ceiling == 60 && fps <= 60) {
        win_n++;
        if (fps < 60) win_low++;
        if (win_low >= 40) {
            const auto now = clk::now();
            hold_s = now - retry_at < std::chrono::seconds(60) && retry_at != clk::time_point{} ? std::min(hold_s * 2, 160u) : 20;
            holding = true;
            hold_until = now + std::chrono::seconds(hold_s);
            g_dse_ceiling60.store(false, std::memory_order_relaxed);
            write_be32(base + kDseFpsCeiling, 30);
            ceiling = 30;
            if (fb_logs++ < 40)
                log(Log::Info, "frame governor: 60 fps not held (%u of the last %u flips below it, now %u): a steady 30 for %u s (RFOM_DSE_FPS_FALLBACK=0 off)",
                    win_low, win_n, fps, hold_s);
            win_n = win_low = 0;
        } else if (win_n >= 120) {
            win_n = win_low = 0;
        }
    }
    if (ceiling >= 20 && ceiling <= 60 && floor <= ceiling && fps > ceiling && fps <= 60) {
        static u32 logs = 0;
        if (logs++ < 6) log(Log::Info, "frame governor: %u fps -> the ceiling %u (RFOM_DSE_FPS=0 leaves it; =30 keeps the game's 30 in levels)", fps, ceiling);
        write_be32(base + app + 0xC0, ceiling);
        g_dse_fps.store(ceiling, std::memory_order_relaxed);
    } else {
        g_dse_fps.store(fps, std::memory_order_relaxed);
    }
}

// Vblank lock (RFOM_VBLANK_LOCK=1 / 0; default on for Dead Space Extraction, off elsewhere). The flip waits in
// the command stream for a label the game's vblank handler writes, so `slack` (how long that wait was) is the
// frame's margin before its vblank. The vblank timer is a clock of ours: it is slewed by up to 60 us a period
// (0.36 %: 59.73 .. 60.16 Hz) so that the slack settles at kVblankLockTarget, which makes the vblank follow the
// game's own frame period (16.667 or 33.333 ms) instead of beating against it. Only frames that waited and came
// at a regular distance steer it; a late frame, a load or a pause leaves the period alone.
std::atomic<s32> g_vblank_slew_ns{0};  // added to each vblank period
constexpr double kVblankLockTargetMs = 6.0;

void vblank_lock(float frame_ms) {
    static const int on = [] { const char* e = std::getenv("RFOM_VBLANK_LOCK"); return e && *e ? (*e == '0' ? 0 : 1) : -1; }();
    if (on == 0 || (on < 0 && !is_dse())) return;
    const double slack_ms = double(rsx::ft::g_acquire_wait_ns) / 1e6;
    rsx::ft::g_acquire_wait_ns = 0;
    static double sum = 0, lo = 1e9, hi = 0;
    static u32 n = 0, steered = 0;
    s32 slew = 0;
    if (slack_ms > 0.0 && slack_ms < 17.5 && frame_ms > 15.0f && frame_ms < 36.0f) {
        // (slack above the target: the frame is ready early, the vblank may come sooner -> shorter periods)
        const double err_ms = slack_ms - kVblankLockTargetMs;
        slew = s32(std::clamp(-err_ms * 1e6 * 0.01, -60000.0, 60000.0));
        steered++;
        sum += slack_ms;
        lo = std::min(lo, slack_ms);
        hi = std::max(hi, slack_ms);
    }
    g_vblank_slew_ns.store(slew, std::memory_order_relaxed);
    if (++n == 600) {
        static u32 logs = 0;
        if (steered && (logs++ < 6 || logs % 20 == 0))
            log(Log::Info, "vblank lock: flip slack %.1f..%.1f ms (mean %.1f, target %.1f) over %u of the last 600 flips; governor %u fps",
                lo, hi, sum / steered, kVblankLockTargetMs, steered, g_dse_fps.load(std::memory_order_relaxed));
        n = steered = 0;
        sum = hi = 0;
        lo = 1e9;
    }
}

// RFOM_FLIP_AHEAD_LOG=1 (diagnostics): how many further frames the game had queued completely when the RSX reached
// a flip, every 600 flips. The game's immediate vertices live in two buffers, one per frame in turn: with one more
// frame queued it may already be writing the buffer of the frame that is still drawn.
std::atomic<u64> g_flips_queued{0};
void flip_ahead_log() {
    static const bool on = std::getenv("RFOM_FLIP_AHEAD_LOG") != nullptr;
    if (!on) return;
    static u64 executed = 0;
    static u32 hist[4] = {}, n = 0;
    executed++;
    const u64 q = g_flips_queued.load(std::memory_order_acquire);
    hist[std::min<u64>(q > executed ? q - executed : 0, 3)]++;
    if (++n < 600) return;
    log(Log::Info, "flips ahead: of 600 flips %u with no further frame queued, %u with 1, %u with 2, %u with more", hist[0], hist[1], hist[2], hist[3]);
    for (u32& h : hist) h = 0;
    n = 0;
}

void on_flip(rsx::Core& c, u32 buffer) {
    flip_ahead_log();
    strace::ev('F', nullptr, u32(c.st.flips), buffer);
    g_flip_status.store(0, std::memory_order_release);
    g_last_flip_time_us.store(lv2::host_time_us(), std::memory_order_relaxed);
    ab::at_flip();
    g_last_flip.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    find_words_once();
    cutscene_pause();
    r2_game_time();
    r3_test_tools();
    apply_fps_target();
    dse_frame_rate();
    flip_handler_notify();
    DisplayBuffer d;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        d = c.st.display[buffer];
    }
    static bool display_ok = d.width && present_init(d.width, d.height);
    present_window_poll(d.width, d.height);  // (live control: a headless run's window shown / hidden)
    // Drawn by the renderer: presented from its GPU surface; otherwise what memory holds.
    // RFOM_SCREENSHOT="flip[,flip...]:file.png": the rendered display buffer of those flips to
    // PNG files ("{flip}" in the name becomes the flip number).
    static std::vector<u64> shot_at;
    static std::string shot_path;
    if (static bool once = false; !once) {
        once = true;
        if (const char* e = std::getenv("RFOM_SCREENSHOT"); e && std::strchr(e, ':')) {
            for (const char* p = e; *p && *p != ':';) {
                char* end;
                const u64 flip = std::strtoull(p, &end, 10);
                // (anything but digits and commas before the ':' used to spin here forever, inside the first
                // flip: kz2_boot05's "flips:600,...:file" held the FIFO thread at flip 1)
                if (end == p || (*end != ',' && *end != ':')) {
                    log(Log::Warn, "RFOM_SCREENSHOT=\"%s\": expected \"flip[,flip...]:file.png\"; no screenshots", e);
                    shot_at.clear();
                    break;
                }
                shot_at.push_back(flip);
                p = *end == ',' ? end + 1 : end;
            }
            shot_path = std::strchr(e, ':') + 1;
        }
    }
    std::vector<u32> shot;
    u32 shot_w = 0, shot_h = 0;
    // (RFOM_PAD_LIVE: a screenshot asked for by the agent playing)
    std::string live_path;
    const bool live_shot = pad_live_shot(live_path);
    // (a capture run that asked for a screenshot of the flip its last frame ends with)
    std::string cap_shot_path;
    const bool cap_shot = rsx::capture_shot_path(cap_shot_path);
    // RFOM_MEM_SNAP="flip[,flip...]:file{flip}.bin:addr+len[,addr+len...]" (hex ranges): the committed
    // guest memory of those ranges written to a file at those flips (uncommitted pages as zeros), for
    // comparing game state between two moments (tools/shots/MemDiff.java). Debugging aid; the files are
    // game memory: keep them under gamedata\.
    {
        static const char* spec = std::getenv("RFOM_MEM_SNAP");
        if (spec) {
            static std::vector<u64> at;
            static std::string path;
            static std::vector<std::pair<u32, u32>> ranges;
            static bool parsed = false;
            if (!parsed) {
                parsed = true;
                const std::string s = spec;
                const size_t c1 = s.find(':');
                const size_t c2 = s.rfind(':');
                if (c1 != std::string::npos && c2 != c1) {
                    for (size_t i = 0; i < c1;) { at.push_back(std::strtoull(s.c_str() + i, nullptr, 10)); size_t j = s.find(',', i); if (j == std::string::npos || j > c1) break; i = j + 1; }
                    path = s.substr(c1 + 1, c2 - c1 - 1);
                    for (size_t i = c2 + 1; i < s.size();) {
                        char* e;
                        const u32 a = u32(std::strtoul(s.c_str() + i, &e, 16));
                        const u32 n = *e == '+' ? u32(std::strtoul(e + 1, &e, 16)) : 0;
                        if (n) ranges.emplace_back(a, n);
                        if (*e != ',') break;
                        i = size_t(e - s.c_str()) + 1;
                    }
                }
                log(Log::Info, "RFOM_MEM_SNAP: %zu flips, %zu ranges -> %s", at.size(), ranges.size(), path.c_str());
            }
            if (std::find(at.begin(), at.end(), c.st.flips) != at.end()) {
                std::string p = path;
                if (size_t k = p.find("{flip}"); k != std::string::npos) p.replace(k, 6, std::to_string(c.st.flips));
                if (std::FILE* out = std::fopen(p.c_str(), "wb")) {
                    static const std::vector<u8> zeros(0x1000, 0);
                    for (auto [a, n] : ranges)
                        for (u32 off = 0; off < n; off += 0x1000)
                            std::fwrite(mem::is_committed(a + off) ? mem::base() + a + off : zeros.data(), 1, std::min(0x1000u, n - off), out);
                    std::fclose(out);
                    log(Log::Info, "memory snapshot of flip %llu written to %s", (unsigned long long)c.st.flips, p.c_str());
                }
            }
        }
    }
    const bool env_shot = std::find(shot_at.begin(), shot_at.end(), c.st.flips) != shot_at.end();
    const bool png_shot = live_shot || cap_shot || env_shot;
    // RFOM_FEED=<file> (the autoplay cockpit's live view): the rendered frame scaled down to
    // RFOM_FEED_WIDTH pixels wide (default 480, box filter) as a 24-bit BMP, RFOM_FEED_FPS times a
    // second (default 8), replaced atomically (the cockpit streams it as MJPEG). Each one reads the
    // frame back from the GPU like a screenshot: for test runs.
    static const char* feed = std::getenv("RFOM_FEED");
    bool want_feed = false;
    if (feed && *feed) {
        static const bool fps_init = [] {  // (RFOM_PAD_LIVE "feed=<fps>" changes it during the run: feed_fps_request)
            const char* e = std::getenv("RFOM_FEED_FPS");
            const double f = e ? std::atof(e) : 8.0;
            double unset = 0.0;  // (a live request before the first feed frame wins)
            g_feed_fps.compare_exchange_strong(unset, f > 0.5 && f <= 60.0 ? f : 8.0);
            return true;
        }();
        (void)fps_init;
        const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / g_feed_fps.load()));
        static auto next_feed = Clock::now();
        const auto t = Clock::now();
        if (t >= next_feed) {
            want_feed = true;
            next_feed = std::max(next_feed + period, t - period);
        }
    }
    // The live view's frames are read back asynchronously (a frame or so later) and written by a
    // thread of their own: read back synchronously, each one held the flip until the GPU had
    // finished the frame (frame pacing, 2026-10-31). RFOM_FEED_SYNC=1: the old way.
    static const bool feed_sync = [] { const char* e = std::getenv("RFOM_FEED_SYNC"); return e && *e == '1'; }();
    const bool feed_async = want_feed && !png_shot && !feed_sync;
    const bool want_shot = png_shot || want_feed;
    const auto t_flip = Clock::now();
    bool presented = g_renderer && g_renderer->flip(c, buffer, want_shot ? &shot : nullptr, &shot_w, &shot_h, feed_async);
    if (want_feed && !shot.empty()) write_feed(feed, shot, shot_w, shot_h);
    // The finished readbacks are taken by a thread of their own: copying a 4K frame out of the
    // readback buffer here held the flip 3-4 ms eight times a second (4K60 junkyard, 2026-11-03:
    // frame p90 20.5 ms with the live view, 16.9 without; the automated player's reference runs).
    if (feed && *feed && !feed_sync && g_renderer) {
        static const bool reader = [] {
            std::thread([] {
                std::vector<u32> px;
                for (;;) {
                    u32 fw = 0, fh = 0;
                    if (g_renderer->take_readback(px, fw, fh)) write_feed(feed, px, fw, fh);
                    else std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            }).detach();
            return true;
        }();
        (void)reader;
    }
    const auto t_flipped = Clock::now();
    if (png_shot && !shot.empty()) {
        if (cap_shot) {
            rsx::write_png(cap_shot_path, shot, shot_w, shot_h);
            log(Log::Info, "screenshot of flip %llu written to %s", (unsigned long long)c.st.flips, cap_shot_path.c_str());
        }
        if (live_shot || env_shot) {
            std::string path = live_shot ? live_path : shot_path;
            if (size_t at = path.find("{flip}"); at != std::string::npos) path.replace(at, 6, std::to_string(c.st.flips));
            rsx::write_png(path, shot, shot_w, shot_h);
            log(Log::Info, "screenshot of flip %llu written to %s", (unsigned long long)c.st.flips, path.c_str());
        }
    }
    u32 addr = kLocalBase + d.offset;
    if (!presented && display_ok && d.width && mem::is_committed(addr) && mem::is_committed(addr + d.pitch * d.height - 1))
        present_frame(B() + addr, d.pitch, d.width, d.height);
    // RFOM_VIEW_LOG=1 (debugging): the game's view direction per flip (the frustum rows at
    // 0x1032BB20 / 0x1032BB40, see the mouse-aim notes) and every jump of more than ~17 degrees
    // between two flips — frames rendered from a camera that is not the player's (owner, level
    // 3-2: single frames from elsewhere in the level, "models popping").
    static const bool view_log = [] { const char* e = std::getenv("RFOM_VIEW_LOG"); return e && *e == '1'; }();
    if (view_log && is_game_self() && mem::is_committed(0x1032BB4C)) {
        float v[4], u[4];
        for (int i = 0; i < 4; i++) {
            v[i] = std::bit_cast<float>(read_be32(B() + 0x1032BB40 + 4 * i));
            u[i] = std::bit_cast<float>(read_be32(B() + 0x1032BB20 + 4 * i));
        }
        static float pv[3] = {0, 0, 0};
        static bool have = false;
        const float dot = v[0] * pv[0] + v[1] * pv[1] + v[2] * pv[2];
        const float l1 = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]), l0 = std::sqrt(pv[0] * pv[0] + pv[1] * pv[1] + pv[2] * pv[2]);
        const bool jump = have && l0 > 0.0f && l1 > 0.0f && dot / (l0 * l1) < 0.955f;
        if (jump || (c.st.flips % 60) == 0)
            log(Log::Info, "view: flip %llu%s row40 %.4f %.4f %.4f %.3f row20 %.4f %.4f %.4f %.3f", (unsigned long long)c.st.flips, jump ? " JUMP" : "",
                v[0], v[1], v[2], v[3], u[0], u[1], u[2], u[3]);
        pv[0] = v[0]; pv[1] = v[1]; pv[2] = v[2];
        have = true;
    }
    static auto last = Clock::now(), prev_flip = Clock::now();
    static u64 last_n = 0, last_draws = 0;
    static std::vector<float> frame_ms;  // flip-to-flip times of the current 5-s window (frame pacing)
    u64 n = c.st.flips;
    g_event_flip.store(n, std::memory_order_relaxed);
    auto now = Clock::now();
    frame_ms.push_back(std::chrono::duration<float, std::milli>(now - prev_flip).count());
    const double flip_slack_ms = double(rsx::ft::g_acquire_wait_ns) / 1e6;  // (read before vblank_lock clears it)
    vblank_lock(frame_ms.back());
    // RFOM_PACING_LOG=<file.csv> (frame pacing, 2026-10-31): one line per flip — flip-to-flip ms,
    // when the FIFO reached the flip relative to the previous flip's end, ms in the renderer's flip
    // (+ live-view write), feed / screenshot readback on this flip, and R3's frame limiter slack
    // (sub_00736BB0 stores target - timebase at its entry into 0x012B29B8 as s64; 0 = it ran late).
    // Then the FIFO thread's own frame (rsx::ft, 2026-11-03): idle_ms waiting for PUT, run_ms the
    // thread actually ran (its cycle count: busy minus time preempted), tail_ms from the last PUT
    // move it saw to here, methods, ms per rsx::ft kind, texture uploads, surfaces created, upload
    // MB and pipelines created on the thread.
    if (static FILE* pacing = [] { const char* e = std::getenv("RFOM_PACING_LOG"); return e && *e ? std::fopen(e, "w") : nullptr; }(); pacing) {
        static const bool r3_slack = mem::is_committed(0x00736C04) && read_be32(B() + 0x00736C04) == 0xF8C529B8;
        if (static bool head = false; !head) {
            head = true;
            std::fprintf(pacing, "flip,ms,arrive_ms,flip_ms,feed,shot,limiter_slack_ms,draws,idle_ms,run_ms,tail_ms,methods");
            for (const char* k : rsx::ft::kNames) std::fprintf(pacing, ",%s", k);
            std::fprintf(pacing, ",textures,surfaces,upload_mb,inline_pso_ms,jumps,loop_jumps,nops,loop_ms,ab\n");
        }
        static u64 pacing_draws = 0, ft_methods = 0, ft_idle_ns = 0, ft_cycles = 0, ft_textures = 0, ft_surfaces = 0;
        const double slack = r3_slack ? double(s64(read_be64(B() + 0x012B29B8))) / 79800.0 : flip_slack_ms;  // (else: the flip's wait for its label)
        std::fprintf(pacing, "%llu,%.2f,%.2f,%.2f,%d,%d,%.2f,%llu", (unsigned long long)n, frame_ms.back(),
                     std::chrono::duration<double, std::milli>(t_flip - prev_flip).count(),
                     std::chrono::duration<double, std::milli>(t_flipped - t_flip).count(), want_feed ? 1 : 0, png_shot ? 1 : 0, slack,
                     (unsigned long long)(c.st.draws - pacing_draws));
        pacing_draws = c.st.draws;
        // (cycles -> ms from the run so far)
        static const u64 tsc0 = rsx::ft::now();
        static const auto clock0 = Clock::now();
        const u64 tsc = rsx::ft::now();
        const double ms_per_tsc = tsc > tsc0 ? std::chrono::duration<double, std::milli>(Clock::now() - clock0).count() / double(tsc - tsc0) : 0.0;
        const u64 cycles = rsx::ft::thread_cycles();
        const u64 m =g_fifo_methods.load(std::memory_order_relaxed), idle = g_fifo_idle_ns.load(std::memory_order_relaxed);
        std::fprintf(pacing, ",%.2f,%.2f,%.2f,%llu", double(idle - ft_idle_ns) / 1e6, ft_cycles ? double(cycles - ft_cycles) * ms_per_tsc : 0.0,
                     rsx::ft::g_put_tsc && tsc > rsx::ft::g_put_tsc ? double(tsc - rsx::ft::g_put_tsc) * ms_per_tsc : 0.0, (unsigned long long)(m - ft_methods));
        for (u64& t : rsx::ft::g_tsc) {
            std::fprintf(pacing, ",%.2f", double(t) * ms_per_tsc);
            t = 0;
        }
        std::fprintf(pacing, ",%llu,%llu,%.2f,%.1f", (unsigned long long)(rsx::ft::g_textures - ft_textures),
                     (unsigned long long)(rsx::ft::g_surfaces - ft_surfaces), double(rsx::ft::g_upload_bytes) / 1048576.0, rsx::ft::g_inline_pso_ms);
        static u64 ft_jumps = 0, ft_loops = 0, ft_nops = 0, ft_loop_tsc = 0;
        // (ab: which half of an RFOM_AB run the frame was in; 2 = the phase changed inside it)
        static bool ab_prev = false;
        const bool ab_now = ab::g_phase.load(std::memory_order_relaxed);
        std::fprintf(pacing, ",%llu,%llu,%llu,%.2f,%d\n", (unsigned long long)(g_fifo_jumps - ft_jumps), (unsigned long long)(g_fifo_loops - ft_loops),
                     (unsigned long long)(g_fifo_nops - ft_nops), double(g_fifo_loop_tsc - ft_loop_tsc) * ms_per_tsc, ab_now != ab_prev ? 2 : ab_now ? 1 : 0);
        ab_prev = ab_now;
        ft_jumps = g_fifo_jumps; ft_loops = g_fifo_loops; ft_nops = g_fifo_nops; ft_loop_tsc = g_fifo_loop_tsc;
        ft_methods = m;
        ft_idle_ns = idle;
        ft_cycles = cycles;
        ft_textures = rsx::ft::g_textures;
        ft_surfaces = rsx::ft::g_surfaces;
        rsx::ft::g_on = true;
        if (n % 30 == 0) std::fflush(pacing);
    }
    // Hitch log (owner, 2026-10-26: 300-800 ms frames at the streaming spots of level 1): a flip
    // more than 150 ms after the previous one logs what the FIFO did in between.
    // RFOM_HITCH_LOG_MS=<ms> sets that threshold (line and "hitch" event) on its own; unset, it
    // follows RFOM_HITCH_DUMP (the watchdog's snapshots), else 150 ms.
    {
        static u64 hitch_methods = 0, hitch_idle_ns = 0;
        static u32 hitch_count = 0;
        const u64 m = g_fifo_methods.load(std::memory_order_relaxed), idle = g_fifo_idle_ns.load(std::memory_order_relaxed);
        static const float hitch_threshold = [] {
            const char* e = std::getenv("RFOM_HITCH_LOG_MS");
            if (!e || !*e) e = std::getenv("RFOM_HITCH_DUMP");
            return e && *e ? float(std::atof(e)) : 150.0f;
        }();
        if (frame_ms.back() > hitch_threshold && hitch_count++ < 40)
            log(Log::Warn, "rsx: hitch: flip %llu came %.0f ms after the previous one; FIFO ran %llu methods, idle %.0f ms of it",
                (unsigned long long)n, frame_ms.back(), (unsigned long long)(m - hitch_methods), double(idle - hitch_idle_ns) / 1e6);
        // (the event carries the FIFO figures too: the log line stops after 40 hitches)
        if (frame_ms.back() > hitch_threshold)
            event("hitch", "\"ms\":%.0f,\"methods\":%llu,\"idle_ms\":%.0f", frame_ms.back(), (unsigned long long)(m - hitch_methods),
                  double(idle - hitch_idle_ns) / 1e6);
        hitch_methods = m;
        hitch_idle_ns = idle;
    }
    prev_flip = now;
    if (n == 1 || now - last > std::chrono::seconds(5)) {
        double secs = std::chrono::duration<double>(now - last).count();
        std::sort(frame_ms.begin(), frame_ms.end());
        auto pct = [&](double p) { return frame_ms.empty() ? 0.0f : frame_ms[std::min(frame_ms.size() - 1, size_t(p * double(frame_ms.size())))]; };
        // (owner's target, 2026-10-31: p95 >= 29 fps, i.e. 95 % of frames within 34.5 ms; the event
        // carries the window's frame count and its frames over 34.5 ms, so a whole run's share adds up)
        const size_t over = size_t(frame_ms.end() - std::upper_bound(frame_ms.begin(), frame_ms.end(), 34.5f));
        log(Log::Info, "rsx: flip %llu (buffer %u), %.1f flips/s, %.1f draws/frame, frame ms median %.1f / p90 %.1f / p95 %.1f / max %.1f",
            (unsigned long long)n, buffer, n == 1 ? 0.0 : double(n - last_n) / secs,
            double(c.st.draws - last_draws) / double(std::max<u64>(1, n - last_n)), pct(0.5), pct(0.9), pct(0.95), frame_ms.empty() ? 0.0f : frame_ms.back());
        event("stats", "\"fps\":%.1f,\"draws\":%.0f,\"median_ms\":%.1f,\"p90_ms\":%.1f,\"p95_ms\":%.1f,\"max_ms\":%.1f,\"frames\":%zu,\"over_34_5\":%zu",
              n == 1 ? 0.0 : double(n - last_n) / secs, double(c.st.draws - last_draws) / double(std::max<u64>(1, n - last_n)), pct(0.5),
              pct(0.9), pct(0.95), frame_ms.empty() ? 0.0f : frame_ms.back(), frame_ms.size(), over);
        frame_ms.clear();
        last = now;
        last_n = n;
        last_draws = c.st.draws;
    }
}

// --- RSX FIFO --------------------------------------------------------------------------
void rsx_thread() {
    prof::thread_begin("rsx fifo");
    strace::set_thread(0x0F000001, "rsx fifo");
    u8* base = B();
    u32 ctrl = g.control;
    std::vector<u32> call_stack;
    u64 idle_spins = 0;
    // RFOM_FIFO_LAG=<ms> (experiment, 2026-10-26): the FIFO follows a PUT that is at least that old.
    // The owner's stalls (boots 77, 83, 86, 87) were the FIFO executing a called segment whose
    // end held stale words (an old jump into memory that now holds data): the PPU had advanced
    // PUT past a call into a segment an SPU job was still writing. On the PS3 the RSX runs
    // behind the PPU by a frame or so and never gets there in time; here it gets there at once.
    static const int fifo_lag_ms = std::getenv("RFOM_FIFO_LAG") ? std::atoi(std::getenv("RFOM_FIFO_LAG")) : 0;
    struct PutSample { s64 ms; u32 put; };
    std::vector<PutSample> put_history;
    // R2's frame flip (FUN_0063AFC4) relies on the RSX fetching the word at GET the instant PUT
    // moves: with the RSX idle (GET == PUT) it saves the word at GET, overwrites it with a jump
    // to a block it just wrote, moves PUT, does other work, then RESTORES the saved word (which is
    // whatever was there long ago — a jump into memory that is now SPU scratch / Scaleform
    // textures). The hardware has consumed the jump by then; this thread, asleep in its idle
    // loop, sometimes read the word after the restore and ran into data (the owner's stalls,
    // boots 77-91, 2026-10-26). So while idle the loop spins and keeps the latest word at GET
    // ("prefetched" like the hardware's fetch unit); when PUT moves and the word has changed
    // since, the prefetched one is used.
    u32 idle_word = 0;
    bool idle_word_valid = false;
    static const int wake_delay_us = std::getenv("RFOM_FIFO_WAKE_US") ? std::atoi(std::getenv("RFOM_FIFO_WAKE_US")) : 0;  // experiments only
    bool was_idle = true;
    u32 idle_passes = 0, seen_put = 0;
    for (;;) {
        u32 put = read_be32(base + ctrl), get = read_be32(base + ctrl + 4);
        if (put != seen_put) {  // (per-frame timing: when the game last moved PUT)
            seen_put = put;
            if (rsx::ft::g_on) rsx::ft::g_put_tsc = rsx::ft::now();
        }
        static auto idle_since = std::chrono::steady_clock::now();
        if (get == put) {
            // The clock is read every 256th pass only: QueryPerformanceCounter was 54 % of this
            // thread's time while idle (profile of boot 96).
            if (!was_idle) { idle_since = std::chrono::steady_clock::now(); strace::ev('B', nullptr, get, 0); }  // (B .. b: idle, GET == PUT)
            was_idle = true;
            if (get < g.io_size) {
                idle_word = read_be32(base + io_to_addr(get));
                idle_word_valid = true;
            }
            if ((++idle_passes & 0xFF) == 0)
                g_fifo_alive.store(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
            _mm_pause();
            continue;
        }
        // (the clock every 64th packet while busy: QueryPerformanceCounter per packet was 9 % of
        // this thread at the Bay Area overlook, live run 151, ~8 000 draws a frame)
        static u32 busy_passes = 0;
        s64 now_ms = 0;
        if (was_idle || fifo_lag_ms > 0 || (++busy_passes & 63) == 0) {
            now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            g_fifo_alive.store(now_ms, std::memory_order_relaxed);
        }
        if (was_idle && wake_delay_us > 0) {
            was_idle = false;
            precise_sleep_for(std::chrono::microseconds(wake_delay_us));
            continue;
        }
        if (was_idle) strace::ev('b', nullptr, get, put);
        if (was_idle) g_fifo_idle_ns.fetch_add(u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - idle_since).count()), std::memory_order_relaxed);
        was_idle = false;
        if (fifo_lag_ms > 0) {
            if (put_history.empty() || put_history.back().put != put) put_history.push_back({now_ms, put});
            u32 lagged = put_history.front().put;
            size_t keep = 0;
            for (size_t k = 0; k < put_history.size(); k++)
                if (now_ms - put_history[k].ms >= fifo_lag_ms) { lagged = put_history[k].put; keep = k; }
            if (keep) put_history.erase(put_history.begin(), put_history.begin() + keep);
            put = lagged;
        }
        if (get == put) {  // (RFOM_FIFO_LAG only: the lagged PUT caught up)
            if (++idle_spins > 1000) precise_sleep_for(std::chrono::microseconds(50));
            else std::this_thread::yield();
            continue;
        }
        idle_spins = 0;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (get >= g.io_size && get >= g.io_address && get < g.io_address + g.io_size) {
            // An effective address where an IO offset belongs (owner run boot 77, 2026-10-26: GET
            // 4376F750 after 20 minutes of play, the FIFO stopped and the game stalled). Our IO
            // window is an identity mapping, so the offset is recoverable; logged, then continued.
            static std::atomic<u32> warned{0};
            if (warned.fetch_add(1) < 8) log(Log::Warn, "rsx: GET %08X is an effective address (put %08X): using IO offset %08X", get, put, get - g.io_address);
            get -= g.io_address;
            write_be32(base + ctrl + 4, get);
        }
        // The last control transfers, for the post-mortem below (boots 77 / 83, 2026-10-26: GET
        // landed on float data — 3F13CD3C is 1/sqrt(3) — after 2-3k frames of play).
        using Hop = FifoHop;
        Hop* const hops = g_fifo_hops;
        u32& hop_n = g_fifo_hop_n;
        if (get >= g.io_size) {
            log(Log::Error, "rsx: GET %08X outside the IO region (put %08X); stopping the FIFO. Last control transfers (at: word -> next):%s", get, put,
                fifo_hops_text().c_str());
            // the memory around the last transfers and around PUT, as it is now
            auto words = [&](u32 off, u32 n) {
                std::string w;
                for (u32 k = 0; k < n; k++) {
                    char b[12];
                    const u32 o = off + 4 * k;
                    std::snprintf(b, sizeof b, " %08X", o < g.io_size ? read_be32(base + io_to_addr(o)) : 0xDEADBEEFu);
                    w += b;
                }
                return w;
            };
            for (u32 k = 58; k < 64; k++) {
                const Hop& h = hops[(hop_n + k) % 64];
                if (!(h.at || h.cmd)) continue;
                log(Log::Error, "rsx:   at %08X-16:%s", h.at - 16, words(h.at - 16, 12).c_str());
                log(Log::Error, "rsx:   next %08X:%s", h.next, words(h.next, 12).c_str());
            }
            log(Log::Error, "rsx:   put %08X-32:%s", put - 32, words(put - 32, 12).c_str());
            // RFOM_FIFO_DUMP=<file>: the control register and the whole IO window as they are now
            // (game data: userdata/ or gamedata/ only), for an offline walk of the command chains
            if (const char* e = std::getenv("RFOM_FIFO_DUMP")) {
                if (FILE* f = std::fopen(e, "wb")) {
                    std::fwrite(base + ctrl, 1, 0x100, f);
                    std::fwrite(base + g.io_address, 1, g.io_size, f);
                    std::fclose(f);
                    log(Log::Error, "rsx:   control register + IO window (%u MB) written to %s", g.io_size >> 20, e);
                }
            }
            return;
        }
        u32 cmd = read_be32(base + io_to_addr(get));
        bool woke = false;  // a wake where the idle word or the new one is a jump: kept in the hop list (item 23)
        const u32 woke_idle = idle_word;
        if (idle_word_valid) {
            // the first word after an idle stretch: if it changed since the idle loop last saw it,
            // the game has already restored its old value — the hardware consumed the patched one
            // Only a restored *command*: when the new word is itself a jump, the game re-targeted the
            // jump (R3 moves its command stream to a new buffer this way) and the idle one points into
            // the previous buffer: the RSX replayed one old frame forever (owner's first visible run:
            // a frozen picture at 170 flips/s).
            // A "jump" out of the IO region is no re-target but whatever the game stored over the slot
            // after moving PUT, while this thread was preempted (investigations item 23, 2026-11-02:
            // idle on the flip block's jump back 234DFD20 at 007EA170, then C42A241D there; the FIFO
            // stopped at C42A241C). RFOM_FIFO_IDLE_TARGET=0: any jump counts as a re-target (before).
            static const bool check_target = !(std::getenv("RFOM_FIFO_IDLE_TARGET") && *std::getenv("RFOM_FIFO_IDLE_TARGET") == '0');
            const bool new_is_jump = (cmd & 0xE0000003) == 0x20000000 || (cmd & 3) == 1;
            const u32 new_target = (cmd & 0xE0000003) == 0x20000000 ? (cmd & 0x1FFFFFFC) : (cmd & 0xFFFFFFFC);
            const bool new_is_retarget = new_is_jump && (!check_target || new_target < g.io_size);
            woke = new_is_jump || (idle_word & 0xE0000003) == 0x20000000 || (idle_word & 3) == 1;
            if (cmd != idle_word && (idle_word & 0xE0000003) == 0x20000000 && !new_is_retarget) {
                static std::atomic<u32> n{0};
                if (n.fetch_add(1) < 4) log(Log::Info, "rsx: FIFO woke at %08X: word is %08X now, was %08X while idle; using the idle one", get, cmd, idle_word);
                cmd = idle_word;
            }
            idle_word_valid = false;
        }
        u32 next = get + 4;
        const bool hop = woke || (cmd & 3) != 0 || (cmd & 0xE0000003) == 0x20000000 || cmd == 0x00020000;
        if (hop) hops[hop_n % 64] = {get, cmd, 0, put, woke_idle, woke};  // next filled below
        if ((cmd & 0xE0000003) == 0x20000000) {          // old-style jump
            next = cmd & 0x1FFFFFFC;
        } else if ((cmd & 3) == 1) {                     // jump
            next = cmd & 0xFFFFFFFC;
        } else if ((cmd & 3) == 2) {                     // call
            call_stack.push_back(get + 4);
            next = cmd & 0xFFFFFFFC;
        } else if (cmd == 0x00020000) {                  // return
            if (call_stack.empty()) { log(Log::Error, "rsx: return with empty call stack at %08X", get); return; }
            next = call_stack.back();
            call_stack.pop_back();
        } else if (cmd != 0) {
            u32 count = (cmd >> 18) & 0x7FF, reg = cmd & 0xFFFC;
            bool non_increment = (cmd & 0x40000000) != 0;
            // The hardware fetches ahead of execution: GET is past a packet before its methods
            // run. Read the packet, publish GET, then execute. Live run 109 (2026-10-27): with GET
            // written after the methods, R2's frame end (FUN_0063AFC4) saw the semaphore release
            // of label 0x41 — the last command before PUT — read GET while it still pointed at
            // that packet and spun forever on `while (put != saved_get)` (no syscall: the main
            // thread looked "running" in sub_00636268's usleep).
            static u32 args[0x800];
            // A packet that starts before PUT and ends past it: GET skips PUT and runs on into
            // whatever follows (item 23). Logged once with the words around it; nothing changes.
            if (get < put && get + 4 + 4 * count > put) {
                static std::atomic<u32> straddles{0};
                if (straddles.fetch_add(1) == 0)
                    log(Log::Warn, "rsx: packet %08X at %08X (%u words) runs past PUT %08X; words at %08X:%s", cmd, get, count, put, get - 16,
                        fifo_words(get - 16, 12).c_str());
            }
            g_fifo_packet_at = get;
            g_fifo_packet_cmd = cmd;
            for (u32 i = 0; i < count; i++) args[i] = read_be32(base + io_to_addr(get + 4 + 4 * i));
            std::atomic_thread_fence(std::memory_order_acquire);
            write_be32(base + ctrl + 4, get + 4 + 4 * count);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            for (u32 i = 0; i < count; i++) {
                u32 arg = args[i];
                const u32 r = non_increment ? reg : reg + 4 * i;
                g_fifo_stage.store(0x80000000u | r, std::memory_order_relaxed);
                g_core.method(r, arg);
            }
            g_fifo_stage.store(0, std::memory_order_relaxed);
            g_fifo_methods.fetch_add(count, std::memory_order_relaxed);  // (once per packet: an atomic add per method was measurable)
            next = get + 4 + 4 * count;
        }
        if (hop) hops[hop_n++ % 64].next = next;
        {  // a jump back onto itself (or a few words back): the command stream holds the RSX until the game patches the word
            static u32 loop_at = ~0u, loop_cmd = 0, loop_logs = 0;
            static u64 loop_tsc = 0;
            const bool is_jump = (cmd & 3) != 0 || (cmd & 0xE0000003) == 0x20000000 || cmd == 0x00020000;
            const bool loops = is_jump && next <= get && get - next <= 64;
            if (is_jump) { g_fifo_jumps++; if (loops) g_fifo_loops++; else strace::ev('N', nullptr, get, next); }  // (N: a jump / call / return elsewhere)
            if (loops && loop_at == ~0u) { loop_at = get; loop_cmd = cmd; loop_tsc = rsx::ft::now(); strace::ev('J', nullptr, get, cmd); }
            else if (!loops && loop_at != ~0u && (get > loop_at || get + 64 < loop_at)) {
                const u64 dt = rsx::ft::now() - loop_tsc;
                strace::ev('j', nullptr, get, cmd);  // (RFOM_SYNC_TRACE: J / j = held in a jump loop from .. to)
                g_fifo_loop_tsc += dt;
                if (static const bool sites = std::getenv("RFOM_PACING_LOG") != nullptr; sites) {  // where, per ~2000 loops
                    static std::map<u32, std::pair<u64, u64>> site;  // loop address -> (times, cycles)
                    static u32 exits = 0;
                    auto& e = site[loop_at & 0xFFFF];
                    e.first++;
                    e.second += dt;
                    if (++exits % 2000 == 0) {
                        std::string s;
                        for (auto& [a, v] : site) { char b[80]; std::snprintf(b, sizeof b, " +%04X x%llu %.0f M cycles;", a, (unsigned long long)v.first, double(v.second) / 1e6); s += b; }
                        log(Log::Info, "rsx: jump loops by buffer offset (2000 loops):%s", s.c_str());
                        site.clear();
                    }
                }
                if (std::getenv("RFOM_PACING_LOG") && dt > 3000000 && loop_logs < 12 && ++loop_logs)
                    log(Log::Info, "rsx: FIFO held in a jump loop at %08X (word %08X) for %.2f M cycles; the word there is %08X now, next command %08X at %08X",
                        loop_at, loop_cmd, double(dt) / 1e6, read_be32(base + io_to_addr(loop_at)), cmd, get);
                loop_at = ~0u;
            }
        }
        if (cmd == 0) g_fifo_nops++;
        // Reaching PUT: the word there is read before GET says so, as the idle loop would. R3's frame
        // end (FUN_00734a30) runs a block from its data ring at 007EA100 by patching the frame-body
        // start with a jump to it, puts a jump back at the block's end and sets PUT there; once GET
        // equals PUT (FUN_007e5808) it restores the body start, moves PUT on and reuses the ring for the
        // next frame. The hardware takes the jump back within microseconds; this thread, preempted
        // between publishing GET and reading the word, found the next frame's data there and ran it
        // (investigations item 23: cv_new_york_terraformer_21). RFOM_FIFO_PREFETCH_IDLE=0: off.
        static const bool prefetch_idle = !(std::getenv("RFOM_FIFO_PREFETCH_IDLE") && *std::getenv("RFOM_FIFO_PREFETCH_IDLE") == '0');
        if (prefetch_idle && next == put && next < g.io_size) {
            idle_word = read_be32(base + io_to_addr(next));
            idle_word_valid = true;
            std::atomic_signal_fence(std::memory_order_seq_cst);  // (the read stays before the GET store; x86 keeps the order)
        }
        write_be32(base + ctrl + 4, next);
    }
}

void on_user_command(rsx::Core&, u32 cause);  // user interrupt (below)

// --- VBlank ------------------------------------------------------------------------------
void vblank_thread() {
    PPUContext ctx;
    init_callback_context(ctx, 0x01FF0001, 0x10000, "gcm vblank");
    strace::set_thread(0x01FF0001, "gcm vblank");
    set_crash_context(&ctx);
    prof::thread_begin("gcm vblank");
    auto next = Clock::now();
    const auto period = std::chrono::nanoseconds(16683350);  // 59.94 Hz
    for (;;) {
        next += period + std::chrono::nanoseconds(g_vblank_slew_ns.load(std::memory_order_relaxed));
        precise_sleep_until(next);
        u32 handler;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            handler = g.vblank_handler;
        }
        if (!handler) continue;
        ctx.r[3] = 1;  // head
        strace::ev('V', nullptr, 0, 0);
        call_guest_opd(ctx, handler);
    }
}

// --- Command buffer callback ---------------------------------------------------------------
// Called by the game's libgcm when the current fragment is full: chain to the
// next fragment with a JUMP, wait until the RSX has left it, and continue there.
void gcm_callback(PPUContext& ctx, u8* base) {
    u32 c = u32(ctx.r[3]);
    u32 begin = read_be32(base + c), current = read_be32(base + c + 8);
    u32 frags = std::max<u32>(1, g.cmd_size / kFragment);
    u32 idx = (begin - g.io_address) / kFragment;
    u32 n = (idx + 1) % frags;
    u32 frag_start = g.io_address + n * kFragment;
    u32 new_begin = n == 0 ? frag_start + 4096 : frag_start;
    u32 new_end = frag_start + kFragment - 4;
    u32 new_off = new_begin - g.io_address;
    write_be32(base + current, 0x20000000 | new_off);  // old-style jump to the next fragment
    std::atomic_thread_fence(std::memory_order_release);
    write_be32(base + g.control, new_off);              // put
    // Wait until GET has left the fragment we are about to overwrite.
    u32 start_off = frag_start - g.io_address, end_off = start_off + kFragment;
    for (;;) {
        u32 get = read_be32(base + g.control + 4);
        if (get == new_off || get < start_off || get >= end_off) break;
        std::this_thread::yield();
    }
    write_be32(base + c + 0, new_begin);
    write_be32(base + c + 4, new_end);
    write_be32(base + c + 8, new_begin);
    ctx.r[3] = CELL_OK;
}

// --- Imports ---------------------------------------------------------------------------------
// _cellGcmInitBody(CellGcmContextData** context, u32 cmdSize, u32 ioSize, u32 ioAddress)
void _cellGcmInitBody(PPUContext& ctx, u8* base) {
    u32 pctx = u32(ctx.r[3]), cmd_size = u32(ctx.r[4]), io_size = u32(ctx.r[5]), io_address = u32(ctx.r[6]);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g.initialised) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    if (!pctx || (io_address & 0xFFFFF) || (io_size & 0xFFFFF) || cmd_size > io_size || cmd_size < kFragment) {
        ctx.r[3] = CELL_GCM_ERROR_INVALID_VALUE;
        return;
    }
    if (!mem::commit(kLocalBase, kLocalSize)) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    g.io_address = io_address;
    g.io_size = io_size;
    g.cmd_size = cmd_size;
    g.context = mem::alloc(0x100, 0x100);
    g.control = mem::alloc(0x100, 0x100);
    g.labels = mem::alloc(0x1000, 0x1000);
    log(Log::Info, "_cellGcmInitBody: control register at %08X (put +0, get +4, ref +8), labels at %08X", g.control, g.labels);
    std::memset(base + g.labels, 0, 0x1000);
    g.callback_opd = hle_make_opd(gcm_callback, "cellGcmCallback");
    write_be32(base + g.context + 0, io_address + 4096);          // begin (first 4 KB reserved)
    write_be32(base + g.context + 4, io_address + kFragment - 4);  // end (room for the jump)
    write_be32(base + g.context + 8, io_address + 4096);          // current
    write_be32(base + g.context + 12, g.callback_opd);
    write_be32(base + g.control + 0, 0);       // put
    write_be32(base + g.control + 4, 0);       // get
    write_be32(base + g.control + 8, 0xFFFFFFFF);  // ref
    write_be32(base + pctx, g.context);
    g.initialised = true;
    g_core.cfg = {io_address, io_size, g.control, g.labels};
    g_core.on_flip = on_flip;
    g_core.on_user_command = on_user_command;
    g_core.on_unhandled_method = on_unhandled_method;
    if (!std::getenv("RFOM_NO_RENDERER")) {
        if (!g_renderer) g_renderer = rsx::Renderer::create();  // (else made by the startup precompile)
        g_core.backend = g_renderer;
    }
    log(Log::Info, "_cellGcmInitBody: cmd 0x%X, io %08X+0x%X, local %08X+0x%X", cmd_size, io_address, io_size,
        kLocalBase, kLocalSize);
    rsx_survey_init(kLocalBase, io_address);
    const LaunchOptions& opts = launch_options();
    if (!opts.rsx_capture_dir.empty()) rsx::capture_configure(opts.rsx_capture_dir, opts.rsx_capture_at);
    std::thread(rsx_thread).detach();
    std::thread(vblank_thread).detach();
    // RFOM_HITCH_DUMP=<ms>: a frame that has not flipped for that long gets a brief dump of every
    // guest thread (where it is, which HLE call it sits in) while it is still stuck — for the
    // streaming hitches of level 1 (first 24 per run).
    static const u32 hitch_ms = [] { const char* e = std::getenv("RFOM_HITCH_DUMP"); return e && *e ? u32(std::strtoul(e, nullptr, 10)) : 0u; }();
    std::thread([] {  // flip watchdog: a host thread of its own, so a hung guest cannot stop it
        u32 dumps = 0;
        Clock::rep dumped_flip = 0;
        for (;;) {
            precise_sleep_for(std::chrono::milliseconds(hitch_ms ? 20 : 500));
            check_flip_stall();
            if (!hitch_ms || dumps >= 24) continue;
            const Clock::rep t = g_last_flip.load(std::memory_order_relaxed);
            if (!t || t == dumped_flip) continue;
            const auto since = Clock::now() - Clock::time_point(Clock::duration(t));
            if (since < std::chrono::milliseconds(hitch_ms)) continue;
            dumped_flip = t;
            dumps++;
            char why[96];
            std::snprintf(why, sizeof why, "hitch watchdog: no flip for %.0f ms after flip %llu (FIFO put %08X get %08X)",
                          std::chrono::duration<double, std::milli>(since).count(), (unsigned long long)g_core.st.flips,
                          read_be32(B() + g.control), read_be32(B() + g.control + 4));
            dump_guest_threads_brief(why);
        }
    }).detach();
    ctx.r[3] = CELL_OK;
}

// cellGcmGetConfiguration(CellGcmConfig*)
void cellGcmGetConfiguration(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[3]);
    if (!p) { ctx.r[3] = CELL_GCM_ERROR_INVALID_VALUE; return; }
    st32(base, p + 0, kLocalBase);
    st32(base, p + 4, g.io_address);
    st32(base, p + 8, kLocalSize);
    st32(base, p + 12, g.io_size);
    st32(base, p + 16, 650000000);  // memory frequency
    st32(base, p + 20, 500000000);  // core frequency
    ctx.r[3] = CELL_OK;
}

void cellGcmGetControlRegister(PPUContext& ctx, u8*) { ctx.r[3] = g.control; }
void cellGcmGetLabelAddress(PPUContext& ctx, u8*) { ctx.r[3] = g.labels + 0x10 * (u32(ctx.r[3]) & 0xFF); }

// cellGcmAddressToOffset(u32 address, u32* offset)
void cellGcmAddressToOffset(PPUContext& ctx, u8* base) {
    u32 a = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!out) { ctx.r[3] = CELL_GCM_ERROR_INVALID_VALUE; return; }
    u32 off;
    if (a >= kLocalBase && a < kLocalBase + kLocalSize) off = a - kLocalBase;
    else if (a >= g.io_address && a < g.io_address + g.io_size) off = a - g.io_address;
    else {
        // (pages mapped outside the identity window: rsx::Config::io_delta)
        u32 p = 0;
        for (; p < 256; p++)
            if (const u32 d = g_core.cfg.io_delta[p]; d && a >= d + (p << 20) && a - (d + (p << 20)) < (1u << 20)) break;
        if (p == 256) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
        off = a - g_core.cfg.io_delta[p];
    }
    st32(base, out, off);
    ctx.r[3] = CELL_OK;
}

void cellGcmSetFlipMode(PPUContext& ctx, u8*) {
    g.flip_mode = u32(ctx.r[3]);
    log(Log::Info, "cellGcmSetFlipMode(%u)", g.flip_mode);
    ctx.r[3] = CELL_OK;
}

// cellGcmSetDisplayBuffer(id, offset, pitch, width, height)
void cellGcmSetDisplayBuffer(PPUContext& ctx, u8*) {
    u32 id = u32(ctx.r[3]);
    if (id >= 8) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    std::lock_guard<std::mutex> lk(g_mutex);
    g_core.st.display[id] = {u32(ctx.r[4]), u32(ctx.r[5]), u32(ctx.r[6]), u32(ctx.r[7])};
    log(Log::Info, "cellGcmSetDisplayBuffer(%u): offset %08X pitch %u %ux%u", id, u32(ctx.r[4]), u32(ctx.r[5]),
        u32(ctx.r[6]), u32(ctx.r[7]));
    ctx.r[3] = CELL_OK;
}

// Reserves `words` in the command buffer, calling the context callback when full.
u32 reserve(PPUContext& ctx, u8* base, u32 c, u32 words) {
    u32 current = read_be32(base + c + 8), end = read_be32(base + c + 4);
    if (current + 4 * words > end) {
        PPUContext saved = ctx;
        ctx.r[3] = c;
        ctx.r[4] = words;
        call_guest_opd(ctx, read_be32(base + c + 12));
        u32 r = u32(ctx.r[3]);
        ctx = saved;
        if (r != CELL_OK) return 0;
        current = read_be32(base + c + 8);
    }
    return current;
}

// cellGcmSetFlip(CellGcmContextData*, id): queues a flip in the command stream
void cellGcmSetFlip(PPUContext& ctx, u8* base) {
    u32 c = u32(ctx.r[3]), id = u32(ctx.r[4]);
    if (id >= 8) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    u32 at = reserve(ctx, base, c, 2);
    if (!at) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    write_be32(base + at, (1u << 18) | kFlipMethod);
    write_be32(base + at + 4, id);
    write_be32(base + c + 8, at + 8);
    g_flips_queued.fetch_add(1, std::memory_order_release);
    ctx.r[3] = CELL_OK;
}

// _cellGcmSetFlipCommandWithWaitLabel(CellGcmContextData*, id, label index, label value) (PSGL in Dead
// Space Extraction, 2026-11-11): the flip waits in the command stream until the label holds the value
// (the game's vblank handler writes it), as libgcm's cellGcmSetFlipWithWaitLabel does:
// NV406E_SEMAPHORE_OFFSET = index * 0x10, NV406E_SEMAPHORE_ACQUIRE = value, then the flip.
void cellGcmSetFlipWithWaitLabel(PPUContext& ctx, u8* base) {
    u32 c = u32(ctx.r[3]), id = u32(ctx.r[4]), index = u32(ctx.r[5]), value = u32(ctx.r[6]);
    if (id >= 8) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    u32 at = reserve(ctx, base, c, 6);
    if (!at) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    write_be32(base + at, (1u << 18) | 0x0064);       // NV406E_SEMAPHORE_OFFSET
    write_be32(base + at + 4, index * 0x10);
    write_be32(base + at + 8, (1u << 18) | 0x0068);   // NV406E_SEMAPHORE_ACQUIRE
    write_be32(base + at + 12, value);
    write_be32(base + at + 16, (1u << 18) | kFlipMethod);
    write_be32(base + at + 20, id);
    write_be32(base + c + 8, at + 24);
    g_flips_queued.fetch_add(1, std::memory_order_release);
    ctx.r[3] = CELL_OK;
}

// Flip status (CELL_GCM_DISPLAY_FLIP_STATUS_DONE = 0, _WAITING = 1): the game resets it to "waiting"
// and polls until a flip has set it back to "done" (on_flip).
void cellGcmGetFlipStatus(PPUContext& ctx, u8*) { ctx.r[3] = g_flip_status.load(std::memory_order_acquire); }
void cellGcmResetFlipStatus(PPUContext&, u8*) { g_flip_status.store(1, std::memory_order_release); }
// cellGcmGetLastFlipTime(): system time (microseconds) of the last flip.
void cellGcmGetLastFlipTime(PPUContext& ctx, u8*) { ctx.r[3] = u64(g_last_flip_time_us.load(std::memory_order_relaxed)); }

// RSX hardware cursor (Dead Space Extraction, 2026-11-11: the on-screen pointer of its menus and of the
// rail gun). cellGcmInitCursor(), cellGcmSetCursorImageOffset(io offset of a 64x64 ARGB image),
// cellGcmSetCursorPosition(x, y) in display pixels, cellGcmSetCursorEnable / Disable, cellGcmUpdateCursor()
// (latches the changes). The state is kept and logged (the position at most twice a second, or every
// change with RFOM_CURSOR_LOG=1); **the cursor is not drawn yet** (present path: to do).
struct GcmCursor { bool enabled = false; s32 x = 0, y = 0; u32 image = 0; };
GcmCursor g_cursor;  // g_mutex
void cellGcmInitCursor(PPUContext& ctx, u8*) {
    log(Log::Info, "cellGcmInitCursor (hardware cursor: tracked, not drawn yet)");
    ctx.r[3] = CELL_OK;
}
void cellGcmSetCursorImageOffset(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_cursor.image != u32(ctx.r[3])) log(Log::Info, "cellGcmSetCursorImageOffset(%08X)", u32(ctx.r[3]));
    g_cursor.image = u32(ctx.r[3]);
    ctx.r[3] = CELL_OK;
}
void cellGcmSetCursorPosition(PPUContext& ctx, u8*) {
    static const bool every = std::getenv("RFOM_CURSOR_LOG") != nullptr;
    static std::chrono::steady_clock::time_point last;
    std::lock_guard<std::mutex> lk(g_mutex);
    const s32 x = s32(ctx.r[3]), y = s32(ctx.r[4]);
    const auto now = std::chrono::steady_clock::now();
    if ((x != g_cursor.x || y != g_cursor.y) && (every || now - last > std::chrono::milliseconds(500))) {
        last = now;
        log(Log::Info, "gcm cursor at %d, %d%s", x, y, g_cursor.enabled ? "" : " (disabled)");
    }
    g_cursor.x = x; g_cursor.y = y;
    ctx.r[3] = CELL_OK;
}
void cursor_enable(PPUContext& ctx, bool on) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_cursor.enabled != on) log(Log::Info, "gcm cursor %s (at %d, %d)", on ? "enabled" : "disabled", g_cursor.x, g_cursor.y);
    g_cursor.enabled = on;
    ctx.r[3] = CELL_OK;
}
void cellGcmSetCursorEnable(PPUContext& ctx, u8*) { cursor_enable(ctx, true); }
void cellGcmSetCursorDisable(PPUContext& ctx, u8*) { cursor_enable(ctx, false); }
void cellGcmUpdateCursor(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }

// Flips complete as soon as the FIFO reaches them, so there is nothing to wait for.
void cellGcmSetWaitFlip(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }

void cellGcmSetVBlankHandler(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g.vblank_handler = u32(ctx.r[3]);
    log(Log::Info, "cellGcmSetVBlankHandler(%08X)", g.vblank_handler);
    ctx.r[3] = CELL_OK;
}

// Tiling and Z-cull only matter to a real renderer; record nothing yet (the survey notes them).
// cellGcmSetTile(index, location, offset, size, pitch, comp, base, bank)
void cellGcmSetTile(PPUContext& ctx, u8*) {
    if (rsx_survey_on()) {
        char b[160];
        std::snprintf(b, sizeof b, "SetTile(%u, loc %u, offset %08X, size %X, pitch %u, comp %u, base %X, bank %u)",
                      u32(ctx.r[3]), u32(ctx.r[4]), u32(ctx.r[5]), u32(ctx.r[6]), u32(ctx.r[7]), u32(ctx.r[8]),
                      u32(ctx.r[9]), u32(ctx.r[10]));
        rsx_survey_note(b);
    }
    ctx.r[3] = u32(ctx.r[3]) < 15 ? CELL_OK : CELL_GCM_ERROR_INVALID_VALUE;
}
// cellGcmSetZcull(index, offset, width, height, cullStart, zFormat, aaFormat, zcullDir, zcullFormat, sFunc, sRef, sMask)
void cellGcmSetZcull(PPUContext& ctx, u8*) {
    if (rsx_survey_on()) {
        char b[160];
        std::snprintf(b, sizeof b, "SetZcull(%u, offset %08X, %ux%u, start %X, zfmt %u, aa %u, ...)", u32(ctx.r[3]),
                      u32(ctx.r[4]), u32(ctx.r[5]), u32(ctx.r[6]), u32(ctx.r[7]), u32(ctx.r[8]), u32(ctx.r[9]));
        rsx_survey_note(b);
    }
    ctx.r[3] = u32(ctx.r[3]) < 8 ? CELL_OK : CELL_GCM_ERROR_INVALID_VALUE;
}
// The split forms (Killzone 2): cellGcmSetTileInfo takes cellGcmSetTile's arguments and cellGcmBindTile(index) makes
// the region live; cellGcmBindZcull takes cellGcmSetZcull's. Not modelled either (the CPU sees tiled memory linearly).
void cellGcmSetTileInfo(PPUContext& ctx, u8* base) { cellGcmSetTile(ctx, base); }
void cellGcmBindTile(PPUContext& ctx, u8*) { ctx.r[3] = u32(ctx.r[3]) < 15 ? CELL_OK : CELL_GCM_ERROR_INVALID_VALUE; }
void cellGcmUnbindTile(PPUContext& ctx, u8*) { ctx.r[3] = u32(ctx.r[3]) < 15 ? CELL_OK : CELL_GCM_ERROR_INVALID_VALUE; }
void cellGcmBindZcull(PPUContext& ctx, u8* base) { cellGcmSetZcull(ctx, base); }
void cellGcmUnbindZcull(PPUContext& ctx, u8*) { ctx.r[3] = u32(ctx.r[3]) < 8 ? CELL_OK : CELL_GCM_ERROR_INVALID_VALUE; }
void _cellGcmFunc15(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }

// cellGcmSetUserHandler(handler(cause)): the handler of the user interrupt, raised when the RSX
// reaches a cellGcmSetUserCommand(cause) (method 0xEB00). The RSX does not wait for it: the FIFO
// thread queues the cause and a PPU interrupt thread calls the handler, in order. R3 kicks its
// igPm SPU jobs (igBucketer) from there; without it the job waits until the game's 5 s job
// timeout traps (0x0082B66C).
u32 g_user_handler = 0;
std::mutex g_user_mutex;
std::condition_variable g_user_cv;
std::deque<u32> g_user_causes;

void user_interrupt_thread() {
    PPUContext ctx;
    init_callback_context(ctx, 0x01FF0002, 0x10000, "gcm user");
    strace::set_thread(0x01FF0002, "gcm user");
    set_crash_context(&ctx);
    prof::thread_begin("gcm user");
    for (;;) {
        u32 cause;
        {
            std::unique_lock<std::mutex> lk(g_user_mutex);
            g_user_cv.wait(lk, [] { return !g_user_causes.empty(); });
            cause = g_user_causes.front();
            g_user_causes.pop_front();
        }
        u32 handler;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            handler = g_user_handler;
        }
        if (!handler) continue;
        ctx.r[3] = cause;
        strace::ev('H', nullptr, cause, 0);  // (H / h: the game's user handler runs)
        call_guest_opd(ctx, handler);
        strace::ev('h', nullptr, cause, 0);
    }
}

void on_user_command(rsx::Core&, u32 cause) {
    strace::g_user_commands.fetch_add(1, std::memory_order_relaxed);
    static std::once_flag started;
    std::call_once(started, [cause] {
        std::thread(user_interrupt_thread).detach();
        log(Log::Info, "gcm: first user command (cause %08X), user interrupt thread started", cause);
    });
    std::lock_guard<std::mutex> lk(g_user_mutex);
    g_user_causes.push_back(cause);
    g_user_cv.notify_one();
}

void cellGcmSetUserHandler(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    // (logged when it changes: Killzone 2 sets the same handler every frame, 97 % of a boot log)
    if (u32(ctx.r[3]) != g_user_handler) log(Log::Info, "cellGcmSetUserHandler(%08X)", u32(ctx.r[3]));
    g_user_handler = u32(ctx.r[3]);
    ctx.r[3] = CELL_OK;
}

// cellGcmSetFlipHandler(handler(head)): called after each flip completes (Heavenly Sword, SDK 1.80).
// Like the user interrupt it runs on its own PPU thread, in order; flips that pile up while the
// handler is still running are delivered one by one.
u32 g_flip_handler = 0;
std::mutex g_flip_mutex;
std::condition_variable g_flip_cv;
u32 g_flips_pending = 0;

void flip_handler_thread() {
    PPUContext ctx;
    init_callback_context(ctx, 0x01FF0003, 0x10000, "gcm flip");
    set_crash_context(&ctx);
    prof::thread_begin("gcm flip");
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_flip_mutex);
            g_flip_cv.wait(lk, [] { return g_flips_pending != 0; });
            g_flips_pending--;
        }
        u32 handler;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            handler = g_flip_handler;
        }
        if (!handler) continue;
        ctx.r[3] = 1;  // head
        call_guest_opd(ctx, handler);
    }
}

void flip_handler_notify() {
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (!g_flip_handler) return;
    }
    std::lock_guard<std::mutex> lk(g_flip_mutex);
    g_flips_pending++;
    g_flip_cv.notify_one();
}

void cellGcmSetFlipHandler(PPUContext& ctx, u8*) {
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_flip_handler = u32(ctx.r[3]);
    }
    static std::once_flag started;
    if (u32(ctx.r[3])) std::call_once(started, [] { std::thread(flip_handler_thread).detach(); });
    log(Log::Info, "cellGcmSetFlipHandler(%08X)", u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}

// cellGcmSetGraphicsHandler(handler) / cellGcmSetQueueHandler(handler): RSX error and queue-event
// handlers. The renderer raises neither; recorded for the log only.
void cellGcmSetGraphicsHandler(PPUContext& ctx, u8*) {
    log(Log::Info, "cellGcmSetGraphicsHandler(%08X) (never raised)", u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}
void cellGcmSetQueueHandler(PPUContext& ctx, u8*) {
    log(Log::Info, "cellGcmSetQueueHandler(%08X) (never raised)", u32(ctx.r[3]));
    ctx.r[3] = CELL_OK;
}
void cellGcmSetDebugOutputLevel(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }
// cellGcmSetInvalidateTile(index): tiling is not modelled (see cellGcmSetTile).
void cellGcmSetInvalidateTile(PPUContext& ctx, u8*) { ctx.r[3] = u32(ctx.r[3]) < 15 ? CELL_OK : CELL_GCM_ERROR_INVALID_VALUE; }

// cellGcmGetTiledPitchSize(size): the smallest tile-compatible pitch >= size (0 if none)
void cellGcmGetTiledPitchSize(PPUContext& ctx, u8*) {
    static const u32 kPitches[] = {0x200, 0x300, 0x400, 0x500, 0x600, 0x700, 0x800, 0xA00, 0xC00, 0xD00, 0xE00, 0x1000, 0x1400,
                                   0x1800, 0x1A00, 0x1C00, 0x2000, 0x2800, 0x3000, 0x3400, 0x3800, 0x4000, 0x5000, 0x6000,
                                   0x6800, 0x7000, 0x8000, 0xA000, 0xC000, 0xD000, 0xE000, 0x10000};
    u32 size = u32(ctx.r[3]), r = 0;
    for (u32 p : kPitches) if (p >= size) { r = p; break; }
    ctx.r[3] = r;
}

void refresh_offset_tables();  // cellGcmGetOffsetTable (below)

// IO pages outside the identity window (rsx::Config::io_delta: ea - offset per 1 MB page). The identity window
// [0, io_size) stays as it was for R2 / R3 / HS; a mapping that cannot be identity-shaped (Killzone 2's
// cellGcmMapMainMemory at 0x40200000, 255 MB above its window) takes pages of the table. g_mutex held.
bool io_pages_remapped(u32 io, u32 size) {
    for (u64 p = io >> 20; p < (u64(io) + size + 0xFFFFF) >> 20 && p < 256; p++)
        if (g_core.cfg.io_delta[p]) return true;
    return false;
}
bool io_pages_free(u32 io, u32 size) {
    if (u64(io) + size > 0x10000000u || io < g.io_size) return false;
    return !io_pages_remapped(io, size);
}
struct IoMapping { u32 ea, io, size; };
std::vector<IoMapping> g_io_maps;  // the page-table mappings (for the unmaps)
void io_map_pages(u32 ea, u32 io, u32 size) {
    for (u32 p = io >> 20; p < (io + size) >> 20; p++) g_core.cfg.io_delta[p] = ea - io;
    g_io_maps.push_back({ea, io, size});
    mem::watch_range(ea, size);  // the renderer watches IO memory for texture coherence
    refresh_offset_tables();
}
// Unmaps the page-table mapping that starts at `ea` (by_ea) or at IO offset `io`; false if there is none.
bool io_unmap_pages(u32 key, bool by_ea) {
    for (size_t k = 0; k < g_io_maps.size(); k++) {
        const IoMapping m = g_io_maps[k];
        if ((by_ea ? m.ea : m.io) != key) continue;
        for (u32 p = m.io >> 20; p < (m.io + m.size) >> 20; p++) g_core.cfg.io_delta[p] = 0;
        g_io_maps.erase(g_io_maps.begin() + std::ptrdiff_t(k));
        refresh_offset_tables();
        log(Log::Info, "cellGcmUnmap%s(%08X): io %08X+0x%X (ea %08X) unmapped", by_ea ? "EaIoAddress" : "IoAddress", key, m.io, m.size, m.ea);
        return true;
    }
    return false;
}

// cellGcmMapEaIoAddress(ea, io offset, size): maps main memory into the RSX IO window. Our IO
// window is one identity mapping (io_address + offset == ea), which is how R2 uses it. R3 maps
// 1 MB pieces right after the window cellGcmInit set up (ea 0x40100000 -> io 0x100000, ...):
// identity-shaped mappings past the end grow the window (offsets stay io_address + offset); any other
// mapping takes pages of the IO page table (io_map_pages).
void cellGcmMapEaIoAddress(PPUContext& ctx, u8*) {
    u32 ea = u32(ctx.r[3]), io = u32(ctx.r[4]), size = u32(ctx.r[5]);
    if ((ea & 0xFFFFF) || (io & 0xFFFFF) || (size & 0xFFFFF) || !size) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    if (ea == g.io_address + io && io + size <= g.io_size) {
        log(Log::Info, "cellGcmMapEaIoAddress(%08X, io %08X, 0x%X): inside the IO window", ea, io, size);
        ctx.r[3] = CELL_OK;
        return;
    }
    std::lock_guard<std::mutex> lk(g_mutex);
    if (ea == g.io_address + io && u64(io) + size <= 0x10000000u && !io_pages_remapped(io, size)) {
        g.io_size = std::max(g.io_size, io + size);
        g_core.cfg.io_size = g.io_size;
        mem::watch_range(ea, size);  // the renderer watches the IO window for texture coherence
        refresh_offset_tables();
        log(Log::Info, "cellGcmMapEaIoAddress(%08X, io %08X, 0x%X): IO window grown to %08X+0x%X", ea, io, size,
            g.io_address, g.io_size);
        ctx.r[3] = CELL_OK;
        return;
    }
    if (io_pages_free(io, size)) {
        io_map_pages(ea, io, size);
        log(Log::Info, "cellGcmMapEaIoAddress(%08X, io %08X, 0x%X): mapped outside the IO window %08X+0x%X", ea, io, size,
            g.io_address, g.io_size);
        ctx.r[3] = CELL_OK;
        return;
    }
    log(Log::Error, "cellGcmMapEaIoAddress(%08X, io %08X, 0x%X): IO pages in use or beyond 256 MB (window %08X+0x%X)", ea, io, size,
        g.io_address, g.io_size);
    ctx.r[3] = CELL_GCM_ERROR_FAILURE;
}

// cellGcmGetOffsetTable(CellGcmOffsetTable* {u16* ioAddress, u16* eaAddress}) (Heavenly Sword):
// per-MB translation tables in guest memory: ioAddress[ea >> 20] = io >> 20 and
// eaAddress[io >> 20] = ea >> 20, 0xFFFF where nothing is mapped. The game reads them directly, so
// they are rebuilt whenever the IO window grows.
constexpr u32 kIoTableEntries = 4096, kEaTableEntries = 512;  // all of the 32-bit space / 512 MB of IO
u32 g_io_table = 0, g_ea_table = 0;

void refresh_offset_tables() {
    if (!g_io_table) return;
    u8* base = B();
    for (u32 k = 0; k < kIoTableEntries; k++) write_be16(base + g_io_table + 2 * k, 0xFFFF);
    for (u32 k = 0; k < kEaTableEntries; k++) write_be16(base + g_ea_table + 2 * k, 0xFFFF);
    const u32 ea_mb = g.io_address >> 20, mbs = g.io_size >> 20;
    for (u32 k = 0; k < mbs && k < kEaTableEntries && ea_mb + k < kIoTableEntries; k++) {
        write_be16(base + g_io_table + 2 * (ea_mb + k), u16(k));
        write_be16(base + g_ea_table + 2 * k, u16(ea_mb + k));
    }
    for (u32 p = 0; p < 256; p++)  // (pages outside the identity window)
        if (const u32 d = g_core.cfg.io_delta[p]) {
            const u32 e = (d + (p << 20)) >> 20;
            write_be16(base + g_io_table + 2 * e, u16(p));
            write_be16(base + g_ea_table + 2 * p, u16(e));
        }
}

void cellGcmGetOffsetTable(PPUContext& ctx, u8* base) {
    u32 t = u32(ctx.r[3]);
    if (!t) { ctx.r[3] = CELL_GCM_ERROR_INVALID_VALUE; return; }
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (!g_io_table) {
            g_io_table = mem::alloc(2 * kIoTableEntries, 128);
            g_ea_table = mem::alloc(2 * kEaTableEntries, 128);
            refresh_offset_tables();
            log(Log::Info, "cellGcmGetOffsetTable: ioAddress %08X, eaAddress %08X (window %08X+0x%X)", g_io_table, g_ea_table,
                g.io_address, g.io_size);
        }
    }
    st32(base, t, g_io_table);
    st32(base, t + 4, g_ea_table);
    ctx.r[3] = CELL_OK;
}

// cellGcmMapMainMemory(ea, size, u32* offset): maps main memory and lets the library pick the IO offset: the
// lowest free one, as the SDK library does. When that is ea - io_address the identity window grows (R3's maps
// right after its window); otherwise the pages go into the IO page table. Killzone 2 maps 0x40000000 and
// 0x40100000 (1 MB each), then 0x40200000 + 54 MB and more 1 MB pieces: identity offsets there (0x0FD00000 ...)
// filled the 256 MB IO space after two maps (kz2_boot07).
void cellGcmMapMainMemory(PPUContext& ctx, u8* base) {
    u32 ea = u32(ctx.r[3]), size = u32(ctx.r[4]), out = u32(ctx.r[5]);
    if ((ea & 0xFFFFF) || (size & 0xFFFFF) || !size || !out) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    std::lock_guard<std::mutex> lk(g_mutex);
    u32 io = g.io_size;
    while (u64(io) + size <= 0x10000000u && !io_pages_free(io, size)) io += 1u << 20;
    if (u64(io) + size > 0x10000000u) {
        log(Log::Error, "cellGcmMapMainMemory(%08X, 0x%X): no free IO pages (window %08X+0x%X)", ea, size, g.io_address, g.io_size);
        ctx.r[3] = CELL_GCM_ERROR_FAILURE;
        return;
    }
    if (io == g.io_size && ea == g.io_address + io) {
        g.io_size = io + size;
        g_core.cfg.io_size = g.io_size;
        mem::watch_range(ea, size);
        refresh_offset_tables();
        log(Log::Info, "cellGcmMapMainMemory(%08X, 0x%X): io %08X (window %08X+0x%X)", ea, size, io, g.io_address, g.io_size);
    } else {
        io_map_pages(ea, io, size);
        log(Log::Info, "cellGcmMapMainMemory(%08X, 0x%X): io %08X (IO page table; window %08X+0x%X)", ea, size, io, g.io_address,
            g.io_size);
    }
    st32(base, out, io);
    ctx.r[3] = CELL_OK;
}

// cellGcmUnmapEaIoAddress(ea) / cellGcmUnmapIoAddress(io): page-table mappings are freed (Killzone 2 unmaps and maps
// again around level loads); the identity window keeps its pages (OK, as before).
void cellGcmUnmapEaIoAddress(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    io_unmap_pages(u32(ctx.r[3]), true);
    ctx.r[3] = CELL_OK;
}
void cellGcmUnmapIoAddress(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    io_unmap_pages(u32(ctx.r[3]), false);
    ctx.r[3] = CELL_OK;
}

} // namespace

s32 game_playing_scene() { return playing_scene(); }
bool fom_game_self() { return is_game_self(); }
u64 r3_cutscene_cinematic() { return r3_camera_cinematic(); }

// Startup precompile: the renderer is created here (cellGcmInit takes it over) and builds every
// shader and pipeline state of its inventory and of the executable before the game runs, the
// window showing the progress (1280x720: R2's display buffer size). Visible runs by default;
// RFOM_PRECOMPILE=0 off, =1 also headless (no screen), =exit: precompile, then end the process
// (a setup step / test).
void precompile_shaders(const std::vector<std::pair<u32, u32>>& exe_ranges) {
    if (std::getenv("RFOM_NO_RENDERER")) return;
    const char* hl = std::getenv("RFOM_HEADLESS");
    const bool headless = launch_options().headless || (hl && *hl == '1');
    const char* e = std::getenv("RFOM_PRECOMPILE");
    if (e && *e ? *e == '0' : headless) return;
    g_renderer = rsx::Renderer::create();
    if (!g_renderer) return;
    const bool screen = !headless && present_init(1280, 720);
    g_renderer->precompile(exe_ranges, [&](u32 done, u32 total, const char* phase) {
        if (screen) precompile_screen(done, total, phase);
    });
    if (e && !std::strcmp(e, "exit")) {
        log(Log::Info, "precompile: done (RFOM_PRECOMPILE=exit)");
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(0);
    }
}

void register_cell_gcm_sys() {
    const char* m = "cellGcmSys";
    register_import(m, "_cellGcmInitBody", _cellGcmInitBody);
    register_import(m, "cellGcmGetConfiguration", cellGcmGetConfiguration);
    register_import(m, "cellGcmGetControlRegister", cellGcmGetControlRegister);
    register_import(m, "cellGcmGetLabelAddress", cellGcmGetLabelAddress);
    register_import(m, "cellGcmAddressToOffset", cellGcmAddressToOffset);
    register_import(m, "cellGcmSetFlipMode", cellGcmSetFlipMode);
    register_import(m, "cellGcmSetDisplayBuffer", cellGcmSetDisplayBuffer);
    register_import(m, "cellGcmSetFlip", cellGcmSetFlip);
    register_import(m, "cellGcmSetWaitFlip", cellGcmSetWaitFlip);
    register_import(m, "_cellGcmSetFlipCommandWithWaitLabel", cellGcmSetFlipWithWaitLabel);
    register_import(m, "cellGcmGetFlipStatus", cellGcmGetFlipStatus);
    register_import(m, "cellGcmResetFlipStatus", cellGcmResetFlipStatus);
    register_import(m, "cellGcmGetLastFlipTime", cellGcmGetLastFlipTime);
    register_import(m, "cellGcmInitCursor", cellGcmInitCursor);
    register_import(m, "cellGcmSetCursorImageOffset", cellGcmSetCursorImageOffset);
    register_import(m, "cellGcmSetCursorPosition", cellGcmSetCursorPosition);
    register_import(m, "cellGcmSetCursorEnable", cellGcmSetCursorEnable);
    register_import(m, "cellGcmSetCursorDisable", cellGcmSetCursorDisable);
    register_import(m, "cellGcmUpdateCursor", cellGcmUpdateCursor);
    register_import(m, "cellGcmSetVBlankHandler", cellGcmSetVBlankHandler);
    register_import(m, "cellGcmSetTile", cellGcmSetTile);
    register_import(m, "cellGcmSetZcull", cellGcmSetZcull);
    register_import(m, "cellGcmSetTileInfo", cellGcmSetTileInfo);
    register_import(m, "cellGcmBindTile", cellGcmBindTile);
    register_import(m, "cellGcmUnbindTile", cellGcmUnbindTile);
    register_import(m, "cellGcmBindZcull", cellGcmBindZcull);
    register_import(m, "cellGcmUnbindZcull", cellGcmUnbindZcull);
    register_import(m, "_cellGcmFunc15", _cellGcmFunc15);
    register_import(m, "_cellGcmSetFlipCommand", cellGcmSetFlip);  // the libgcm-internal form of cellGcmSetFlip (context, id)
    register_import(m, "cellGcmSetUserHandler", cellGcmSetUserHandler);
    register_import(m, "cellGcmGetTiledPitchSize", cellGcmGetTiledPitchSize);
    register_import(m, "cellGcmMapEaIoAddress", cellGcmMapEaIoAddress);
    register_import(m, "cellGcmMapEaIoAddressWithFlags", cellGcmMapEaIoAddress);  // + flags (r6): same mapping
    register_import(m, "cellGcmUnmapEaIoAddress", cellGcmUnmapEaIoAddress);
    register_import(m, "cellGcmUnmapIoAddress", cellGcmUnmapIoAddress);
    register_import(m, "cellGcmMapMainMemory", cellGcmMapMainMemory);
    register_import(m, "cellGcmGetOffsetTable", cellGcmGetOffsetTable);
    register_import(m, "cellGcmSetFlipHandler", cellGcmSetFlipHandler);
    register_import(m, "cellGcmSetGraphicsHandler", cellGcmSetGraphicsHandler);
    register_import(m, "cellGcmSetQueueHandler", cellGcmSetQueueHandler);
    register_import(m, "cellGcmSetDebugOutputLevel", cellGcmSetDebugOutputLevel);
    register_import(m, "cellGcmSetInvalidateTile", cellGcmSetInvalidateTile);
}

} // namespace rfom::hle

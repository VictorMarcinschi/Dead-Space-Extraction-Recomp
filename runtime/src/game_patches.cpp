// Game-side fixes for Dead Space Extraction through recomp hooks (tools/recomp/hooks_<ID>.txt).
// Each patch checks the guest code bytes it expects before it acts, and is listed in CLAUDE.md with its
// off switch. CLAUDE.md "Approach": the goal is a working game, not a bit-exact PS3.
//
// The earlier titles' patches are in this file's git history and their notes:
// - Killzone 2 (BCES00081; asset streaming thread start wait, swapcontext coroutines on host fibers,
//   60 fps vblank reload): commit 0ebd38a, docs/kz2/CLAUDE_KZ2.md. The fiber machinery itself
//   (ppu_fibers.cpp, guest_context_saved / guest_context_restore) is generic and stays;
// - Heavenly Sword (BCES00078): commit b2f910a, docs/hs/CLAUDE_HS.md;
// - Resistance 3 / R2 / FoM: docs/r3/CLAUDE_R3.md, docs/r2/CLAUDE_R2.md, docs/fom/CLAUDE_FOM.md.
// They hooked their own titles' addresses; re-derive for Dead Space Extraction, never just change the addresses.
#include "modules.hpp"
#include <rfom/runtime.hpp>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace rfom::hle {

namespace {

// VALID.EDAT self-check (owner's decision, 2026-11-11). At boot sub_002B8AC0 sets its object's byte +2 to 1
// ("not validated"), reads USRDIR/VALID.EDAT (an NPDRM file the PS3 kernel decrypts on read) and compares the
// text with a phrase it builds from three strings of its own; only on equality (strcmp result 0 at 0x002B8C98)
// does it store 0. With the byte set, sub_000D4178 skips the save-data manager (sub_002B76C8) and the trophy
// setup (sub_002B8908): the Chapter 1 briefing then never continues. The runtime has no keys, so the file
// reads as encrypted bytes and the compare fails. The hook sits on the `cmpwi cr7,r3,0` after the strcmp and
// makes the result "equal". Not applied when a decrypted copy is next to the file (cell_fs.cpp serves it and
// the game's own compare decides). RFOM_DSE_EDAT_CHECK=0: off (the game's compare as it is).
constexpr u32 kDseEdatCompareHook = 0x002B8C98;
void dse_edat_compare_hook(PPUContext& ctx, u8* base) {
    static const bool on = [base] {
        const bool bytes = read_be32(base + 0x002B8C90) == 0x4823C0A1u &&  // bl sub_004F4D30 (strcmp)
                           read_be32(base + 0x002B8C98) == 0x2F830000u &&  // cmpwi cr7,r3,0
                           read_be32(base + 0x002B8C9C) == 0x409EFF44u &&  // bne cr7 -> exit
                           read_be32(base + 0x002B8CA0) == 0x987C0002u;    // stb r3,2(r28)
        const char* e = std::getenv("RFOM_DSE_EDAT_CHECK");
        const bool want = !(e && e[0] == '0');
        log(Log::Info, "game patch: VALID.EDAT self-check counts as passed %s",
            !bytes ? "off (code bytes differ)" : want ? "on" : "off (RFOM_DSE_EDAT_CHECK=0)");
        return bytes && want;
    }();
    if (!on) return;
    if (ctx.r[3] != 0) {
        log(Log::Info, "game patch: VALID.EDAT compare failed (no decrypted copy); treated as equal");
        ctx.r[3] = 0;
    }
}


// On-screen pointer (2026-11-11). The menus and the rail gun follow a pointer the game keeps per player in
// the 0x90-byte records at 0x00928A80 (normalised x / y at +0x40 / +0x44, 0.5 = centre; display pixels at
// +0x50 / +0x54; an aim ray before them). sub_004C86F4 adds stick * sensitivity * frame time to x / y every
// frame (or takes the Move's position), sub_004C7FB4 turns them into pixels. The hook at sub_004C7FB4's entry
// (r3 = the cursor object, its record at +0x180) can set x / y:
// - RFOM_PAD_SCRIPT / RFOM_PAD_LIVE "a-b:point=x/y" holds the pointer at that display pixel (test scripts);
// - the mouse moves player 1.s pointer (relative counts from the key layer; RFOM_DSE_MOUSE_POINTER=0 off);
// - RFOM_DSE_POINTER_LOG=1 logs the position whenever it has moved, at most four times a second.
// Without either it changes nothing. (The place for direct mouse aim later.)
constexpr u32 kDsePointerHook = 0x004C7FB4;
void dse_pointer_hook(PPUContext& ctx, u8* base) {
    static const bool ok = [base] {
        const bool bytes = read_be32(base + 0x004C7FB4) == 0x81625424u &&  // lwz r11,0x5424(r2)
                           read_be32(base + 0x004C7FB8) == 0x81425420u &&  // lwz r10,0x5420(r2)
                           read_be32(base + 0x004C7FBC) == 0x81030180u &&  // lwz r8,0x180(r3)
                           read_be32(base + 0x004C7FC0) == 0x812B00ACu;    // lwz r9,0xAC(r11)
        if (!bytes) log(Log::Info, "game patch: pointer hook off (code bytes differ)");
        return bytes;
    }();
    if (!ok) return;
    const u32 rec = ld32(base, u32(ctx.r[3]) + 0x180);
    if (!rec || !mem::is_committed(rec + 0x54)) return;
    s32 px, py;
    bool have = pad_script_point(px, py);
    // The mouse (2026-11-11, after the first visible run): the counts the key layer gathered since the last
    // frame (cell_pad.cpp pad_pointer_delta; the mouse is captured while the window has the focus, F1 frees it)
    // are added to player 1's pointer, one count = one display pixel times RFOM_DSE_MOUSE_SENS (default 1).
    // Added, not set: the game's own stick movement of the same frame stays, so a controller and the mouse
    // both move the pointer. RFOM_DSE_MOUSE_POINTER=0: off. (The first version set the position from the
    // cursor every frame, which froze the pointer under a captured cursor and overrode the controller.)
    static const bool mouse_on = [] { const char* e = std::getenv("RFOM_DSE_MOUSE_POINTER"); return !(e && e[0] == '0'); }();
    static const float mouse_sens = [] { const char* e = std::getenv("RFOM_DSE_MOUSE_SENS"); const float v = e ? std::strtof(e, nullptr) : 1.0f; return v > 0.0f ? v : 1.0f; }();
    if (!have && mouse_on && rec == 0x00928A80u) {
        int dx, dy;
        if (pad_pointer_delta(dx, dy)) {
            u32 bx = ld32(base, rec + 0x40), by = ld32(base, rec + 0x44);
            float x, y;
            std::memcpy(&x, &bx, 4); std::memcpy(&y, &by, 4);
            x = std::clamp(x + float(dx) * mouse_sens / 1280.0f, 0.0f, 1.0f);
            y = std::clamp(y + float(dy) * mouse_sens / 720.0f, 0.0f, 1.0f);
            std::memcpy(&bx, &x, 4); std::memcpy(&by, &y, 4);
            st32(base, rec + 0x40, bx);
            st32(base, rec + 0x44, by);
        }
    }
    if (have) {
        const float x = std::clamp(float(px) / 1280.0f, 0.0f, 1.0f), y = std::clamp(float(py) / 720.0f, 0.0f, 1.0f);
        u32 bx, by;
        std::memcpy(&bx, &x, 4); std::memcpy(&by, &y, 4);
        st32(base, rec + 0x40, bx);
        st32(base, rec + 0x44, by);
    }
    static const bool log_on = std::getenv("RFOM_DSE_POINTER_LOG") != nullptr;
    if (log_on) {
        static u32 last_x = 0, last_y = 0;
        static std::chrono::steady_clock::time_point last;
        const u32 bx = ld32(base, rec + 0x40), by = ld32(base, rec + 0x44);
        const auto now = std::chrono::steady_clock::now();
        if ((bx != last_x || by != last_y) && now - last > std::chrono::milliseconds(250)) {
            last = now; last_x = bx; last_y = by;
            float x, y;
            std::memcpy(&x, &bx, 4); std::memcpy(&y, &by, 4);
            log(Log::Info, "pointer (record %08X): %.3f, %.3f = pixel %d, %d", rec, x, y, int(x * 1280.0f), int(y * 720.0f));
        }
    }
    // RFOM_DSE_POINTER_DUMP=1 (debugging aid): once a second, the caller and the cursor object's first 0x200 bytes
    static const bool dump_on = std::getenv("RFOM_DSE_POINTER_DUMP") != nullptr;
    if (dump_on) {
        static u32 calls = 0;
        const u32 obj = u32(ctx.r[3]);
        if (calls++ % 60 == 0 && mem::is_committed(obj + 0x1FF)) {
            std::string s;
            char w[12];
            for (u32 o = 0; o < 0x200; o += 4) { std::snprintf(w, sizeof w, " %08X", ld32(base, obj + o)); s += w; }
            log(Log::Info, "pointer dump: object %08X lr %08X:%s", obj, u32(ctx.lr), s.c_str());
            for (u32 f : {0x1C4u, 0x1C8u}) {
                const u32 o = ld32(base, obj + f);
                static u32 seen[2] = {};
                if (!o || o == seen[f == 0x1C4u] || !mem::is_committed(o - 0x40) || !mem::is_committed(o + 0x4FF)) continue;
                seen[f == 0x1C4u] = o;
                s.clear();
                for (u32 k = 0; k < 0x540; k += 4) { std::snprintf(w, sizeof w, " %08X", ld32(base, o - 0x40 + k)); s += w; }
                log(Log::Info, "pointer owner +%X = %08X, from -0x40:%s", f, o, s.c_str());
            }
        }
    }
}

} // namespace

// Dead Space Extraction: the game is paused (the pause menu or one of its pages is up). The word at 0x00769954
// (the game-state block 0x00769500 + 0x454; about twenty gameplay functions read it, e.g. sub_001800D8 and
// sub_002479B0) is 1 while the pause menu is open and 0 while the level runs (found with RFOM_MEM_SNAP of the
// heap and data in both states, dse_boot34). Read only: the key layer uses it so a click confirms and Esc
// leaves the menu (cell_pad.cpp). False for any other executable (code words of two readers checked).
bool dse_paused() {
    static const bool ok = [] {
        const u8* b = mem::base();
        const bool bytes = mem::is_committed(0x001800D8) && mem::is_committed(0x002479C8) && mem::is_committed(0x00769954) &&
                           read_be32(b + 0x001800D8) == 0x8162D194u &&  // lwz r11,-0x2E6C(r2)
                           read_be32(b + 0x001800E4) == 0x812B0454u &&  // lwz r9,0x454(r11)
                           read_be32(b + 0x002479C8) == 0x812A0454u;    // lwz r9,0x454(r10)
        return bytes;
    }();
    if (!ok) return false;
    const bool paused = read_be32(mem::base() + 0x00769954) == 1;
    static const bool log_on = std::getenv("RFOM_PAD_LOG") != nullptr;
    if (log_on) {
        static int was = -1, run_was = -1;
        const int run = mem::base()[0x0064EA18];  // (the app state handler's byte, logged to learn what it means)
        if (int(paused) != was || run != run_was) log(Log::Info, "pad log: game paused %d, state byte %d", int(paused), run);
        was = paused; run_was = run;
    }
    return paused;
}

// Dead Space Extraction: 0 = front end (title screen, menus; also after "Quit To Main Menu"), 1 = a level is
// running, 2 = the pause menu is up or a level is loading. From the paused word (dse_paused) and the app state
// handler's byte at 0x0064EA18, which is 1 only while a level runs (dse_visible07: 0 / 0 in the front end before
// and after a level, paused 0 / byte 1 in play, paused 1 / byte 0 in the pause menu and while loading). Read only.
int dse_level_state() {
    if (dse_paused()) return 2;
    return mem::is_committed(0x0064EA18) && mem::base()[0x0064EA18] == 1 ? 1 : 0;
}

// game.self's movie player is polling a movie (R3 only; no other title has the hook).
bool game_movie_playing() { return false; }

// R3's RFOM_GOD / RFOM_INFINITE_AMMO / status file, called at every flip (cell_gcm_sys.cpp). Nothing here.
void r3_test_tools() {}

void register_game_patches() {
    register_guest_hook(kDseEdatCompareHook, dse_edat_compare_hook);
    register_guest_hook(kDsePointerHook, dse_pointer_hook);
}

}  // namespace rfom::hle

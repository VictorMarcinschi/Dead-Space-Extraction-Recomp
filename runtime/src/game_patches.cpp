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
#include <cstdlib>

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

} // namespace

// game.self's movie player is polling a movie (R3 only; no other title has the hook).
bool game_movie_playing() { return false; }

// R3's RFOM_GOD / RFOM_INFINITE_AMMO / status file, called at every flip (cell_gcm_sys.cpp). Nothing here.
void r3_test_tools() {}

void register_game_patches() {
    register_guest_hook(kDseEdatCompareHook, dse_edat_compare_hook);
}

}  // namespace rfom::hle

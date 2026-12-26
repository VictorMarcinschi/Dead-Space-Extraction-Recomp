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
#include <fstream>
#include <memory>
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
    // frame (cell_pad.cpp pad_pointer_delta; the mouse is captured while the window has the focus, F2 frees it)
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
// running, 2 = the pause menu is up or a level is loading. From the paused word (dse_paused) and the game's app
// state at 0x007698C0 (the game-state block 0x00769500 + 0x3C0), which is 8 while a level runs: sub_000D5C70, the
// per-frame update, tests it. The byte at 0x0064EA18 is not enough: that function sets it only while no scripted
// camera has the view, so it is 0 at the rail cannon that opens Chapter 4, where the left button then sent cross
// instead of R1 and the cannon did not fire (a player's report, 2026-12-26). Read only.
int dse_level_state() {
    if (dse_paused()) return 2;
    static const bool ok = mem::is_committed(0x000D5D44) && mem::is_committed(0x007698C0) &&
                           read_be32(mem::base() + 0x000D5D40) == 0x801B03C0u &&  // lwz r0,0x3C0(r27)
                           read_be32(mem::base() + 0x000D5D44) == 0x2F800008u;    // cmpwi cr7,r0,8
    if (!mem::is_committed(0x0064EA18)) return 0;
    const bool byte = mem::base()[0x0064EA18] == 1;
    if (!ok) return byte ? 1 : 0;
    const bool level = read_be32(mem::base() + 0x007698C0) == 8;
    return level && (byte || read_be32(mem::base() + 0x00769954) == 0) ? 1 : 0;  // (0x00769954: menus open over the level)
}

// Texts that name a console button or the console's controller in words ("... START button", "shake ...") get the
// button's icon instead, so the drawn prompts (RFOM_PROMPTS, rsx_texpack.cpp) follow the input device there too.
// No code is patched: the English texts are UTF-16 in DATA_DSE/FILELIST.000 and that file is served with other
// bytes (fs_add_overlay). (M_START) and (M_CROSS) are the motion controller's icons: the drawn texture has the
// front end's START and the shake key there. Without that controller the game shows them only on the two How To Play
// pages about it, which say here that it is not used. Each place is checked by a hash of the
// text it expects (length and FNV-1a), and the whole overlay is dropped if one differs (another release).
static void dse_prompt_texts(std::ifstream& in, FileOverlay& ov) {
    const char* e = std::getenv("RFOM_PROMPTS");
    if (e && (!std::strcmp(e, "0") || !std::strcmp(e, "off"))) return;
    struct Text { u32 at; u16 length; u32 hash; char pad; const char* text; };  // pad 0: a whole string; ' ': a line of a page
    static constexpr const char *kTitle = "Press (M_START)", *kTips = "Press (D_START) for options and play tips.", *kShake = "Hold (M_CROSS) to shake!",
                                *kCharge = "Hold (M_CROSS) to charge the Glow Worm.", *kAgain = "Hold (M_CROSS) now and then to recharge the Glow Worm.",
                                *kDark = "In the dark, hold (M_CROSS) to charge the Glow Worm, and again when it fades.",
                                *kMove = "This page is about the motion controller, which this version does not use.\\n\\n"
                                         "The controls are on the page \"wireless controller\".\\nF1 shows them for your device at any time.",
                                *kRig = "Press (D_SELECT) for your RIG status.", *kRigPage = "Press (D_SELECT) for your RIG status: health, ammo, weapon, upgrades.";
    static constexpr Text texts[] = {
        {0x2BCEF58, 200, 0x6EBAAB2A, 0, kMove}, {0x2BCFF48, 200, 0x873779BC, 0, kMove}, {0x2C7BF58, 200, 0x6EBAAB2A, 0, kMove}, {0x2C7CF48, 200, 0x873779BC, 0, kMove},
        {0x2BE5618, 18, 0xC60E9CDA, 0, kTitle}, {0x2C92618, 18, 0xC60E9CDA, 0, kTitle},
        {0x2BD66C8, 74, 0x6E2103DF, 0, kTips}, {0x2BD73C8, 74, 0x6E2103DF, 0, kTips}, {0x2BD8028, 74, 0x6E2103DF, 0, kTips},
        {0x2C836C8, 74, 0x6E2103DF, 0, kTips}, {0x2C843C8, 74, 0x6E2103DF, 0, kTips}, {0x2C85028, 74, 0x6E2103DF, 0, kTips},
        {0x2BD7BE0, 30, 0x356F9805, 0, kShake}, {0x2C84BE0, 30, 0x356F9805, 0, kShake}, {0x2D2C390, 30, 0x356F9805, 0, kShake},
        {0x2BD7D40, 54, 0x452EBBFC, 0, kCharge}, {0x2C84D40, 54, 0x452EBBFC, 0, kCharge}, {0x2D2C46C, 54, 0x452EBBFC, 0, kCharge},
        {0x2BD7DB0, 69, 0x0A5F0A84, 0, kAgain}, {0x2C84DB0, 69, 0x0A5F0A84, 0, kAgain}, {0x2D2C4DC, 69, 0x0A5F0A84, 0, kAgain},
        {0x2BD1750, 123, 0xD30DA04C, ' ', kDark}, {0x2C7E750, 123, 0xD30DA04C, ' ', kDark}, {0x2D289A2, 123, 0xD30DA04C, ' ', kDark},
        {0x2BD6F34, 44, 0x6FF903D5, 0, kRig}, {0x2BD7C64, 44, 0x6FF903D5, 0, kRig}, {0x2C83F34, 44, 0x6FF903D5, 0, kRig}, {0x2C84C64, 44, 0x6FF903D5, 0, kRig},
        {0x2BD1688, 95, 0xADE54E41, ' ', kRigPage}, {0x2C7E688, 95, 0xADE54E41, ' ', kRigPage}};
    std::vector<std::pair<u64, std::vector<u8>>> patches;
    for (const Text& t : texts) {
        std::vector<u8> b(size_t(t.length) * 2);
        in.seekg(std::streamoff(t.at));
        in.read(reinterpret_cast<char*>(b.data()), std::streamsize(b.size()));
        u32 h = 0x811C9DC5u;
        for (u8 c : b) h = (h ^ c) * 0x01000193u;
        const size_t n = std::strlen(t.text);
        if (!in || h != t.hash || n > t.length) {
            log(Log::Info, "prompts: the texts are not the expected ones (at %08X); they stay as they are", t.at);
            return;
        }
        for (size_t i = 0; i < t.length; i++) b[i * 2] = 0, b[i * 2 + 1] = u8(i < n ? t.text[i] : t.pad);
        patches.emplace_back(t.at, std::move(b));
    }
    log(Log::Info, "prompts: %zu texts name the button by its icon", patches.size());
    for (auto& p : patches) ov.patches.push_back(std::move(p));
}

// QUIT TO DESKTOP in the main menu (2026-12-26, RFOM_DSE_QUIT=0 off): a second button next to BACK. The menu pages are
// data in DATA_DSE/FILELIST.000 and a page's row of buttons has room for four, of which the main menu uses one, so the
// button is data (served through the file overlay, nothing is written): the record at `record` gets button id 0x46300009
// (which no page uses; its label's text becomes the one below) with item 0x150000AC, the page's one graphic
// that sits below the screen (item 0x15000581, no code names it) becomes the button's panel, and BACK moves to where the
// two-button pages have it. Three pages: 0x04000A1D, 0x04000A1E and 0x04000A3A (chosen by the game). Every word is
// checked before anything is changed. The click arrives in dse_menu_click_hook.
constexpr u32 kDseQuitButton = 0x46300009;
static bool g_dse_quit_button = false;
static void dse_quit_button(std::ifstream& in, FileOverlay& ov) {
    const char* e = std::getenv("RFOM_DSE_QUIT");
    if (e && !std::strcmp(e, "0")) return;
    // the hook's place, sub_000E83F8(page object, click)
    const u8* base = mem::base();
    static constexpr u32 code[] = {0xF821FF51u, 0x7C0802A6u, 0xFB410080u, 0xF80100C0u};
    for (u32 i = 0; i < 4; i++)
        if (!mem::is_committed(0x000E83F8 + i * 4) || read_be32(base + 0x000E83F8 + i * 4) != code[i]) return;
    std::vector<std::pair<u64, std::vector<u8>>> patches;
    bool ok = true;
    auto read = [&](u32 at, size_t n) {
        std::vector<u8> b(n);
        in.seekg(std::streamoff(at));
        in.read(reinterpret_cast<char*>(b.data()), std::streamsize(n));
        ok = ok && bool(in);
        return b;
    };
    auto word = [&](u32 at, u32 was, u32 now) {
        const auto b = read(at, 4);
        ok = ok && read_be32(b.data()) == was;
        patches.emplace_back(at, std::vector<u8>{u8(now >> 24), u8(now >> 16), u8(now >> 8), u8(now)});
    };
    struct Page { u32 record, panel, back, label, place; };  // button record, spare graphic's command, and the key values
    static constexpr Page pages[] = {{0x222DF8, 0x222E8C, 0x223804, 0x223828, 0x223864},
                                     {0x2240A8, 0x22413C, 0x224BE4, 0x224C08, 0x224C44},
                                     {0x221B78, 0x221C0C, 0x222584, 0x2225A8, 0x2225E4}};
    for (const Page& p : pages) {
        word(p.record + 0x14, 0x00000003, 0x00003003);       // shown buttons
        word(p.record + 0x28, 0xFFFFFFFF, kDseQuitButton);   // the second one's id
        word(p.record + 0x54, 0xFFFFFFFF, 0x150000AC);       // and its item
        word(p.record + 0x60, 0x15000581, 0xFFFFFFFF);       // (the reused graphic's old item)
        word(p.panel + 0x0C, 0x15000581, 0x150000AC);
        word(p.panel + 0x14, 0x82000039, 0x8200000B);        // drawn with BACK's graphic
        word(p.back, 0x00000000, 0xC1200000);                // BACK: x 0 -> -10
        word(p.label, 0x41000000, 0xC0000000);               // the row of labels: x 8 -> -2
        word(p.place, 0x00000000, 0x41000000);               // the panel: x 0 -> 8, y -35 -> -23.2, in front, full size
        word(p.place + 4, 0xC20C0000, 0xC1B9999A);
        word(p.place + 8, 0x00000000, 0xBDCCCCCD);
        word(p.place + 16, 0x3F4CCCCC, 0x3F800000);
        word(p.place + 20, 0x3F3FFFFF, 0x3F800000);
    }
    // the label in the six language tables (length and FNV-1a of the text expected there)
    struct Text { u32 at; u16 length; u32 hash; const char16_t* text; };
    static constexpr Text texts[] = {
        {0x2BC35B4, 17, 0x46D7A015, u"QUIT TO DESKTOP"}, {0x2C705B4, 17, 0x46D7A015, u"QUIT TO DESKTOP"},
        {0x2D1D578, 16, 0xB3F171D3, u"\u7D42\u4E86"},  // Japanese: "end"
        {0x2D7EDD0, 18, 0x7CE52567, u"QUITTER LE JEU"}, {0x2E2F5D4, 15, 0xD6B0FD0A, u"SPIEL BEENDEN"},
        {0x2EEF5C4, 17, 0x42D799C9, u"ESCI DAL GIOCO"},
    };
    for (const Text& t : texts) {
        auto b = read(t.at, size_t(t.length) * 2);
        u32 h = 0x811C9DC5u;
        for (u8 c : b) h = (h ^ c) * 0x01000193u;
        const size_t n = std::char_traits<char16_t>::length(t.text);
        ok = ok && h == t.hash && n <= t.length;
        for (size_t i = 0; i < t.length; i++) {
            const char16_t c = i < n ? t.text[i] : u'\0';
            b[i * 2] = u8(c >> 8), b[i * 2 + 1] = u8(c);
        }
        patches.emplace_back(t.at, std::move(b));
    }
    if (!ok) {
        log(Log::Info, "main menu: the pages are not the expected ones; no quit button");
        return;
    }
    for (auto& p : patches) ov.patches.push_back(std::move(p));
    g_dse_quit_button = true;
    log(Log::Info, "main menu: QUIT TO DESKTOP button on (RFOM_DSE_QUIT=0: off)");
}

// The entry of sub_000E83F8(page object, click): the front end's handler of a clicked button (id at click + 0x1C, page
// at object + 0x124). The game does nothing with the id above; the question goes to the window thread, which ends the
// process on yes. A run without a visible window has nobody to ask and ends at once.
constexpr u32 kDseMenuClickHook = 0x000E83F8;
void dse_menu_click_hook(PPUContext& ctx, u8* base) {
    if (!g_dse_quit_button) return;
    const u32 click = u32(ctx.r[4]);
    if (!mem::is_committed(click + 0x1F) || ld32(base, click + 0x1C) != kDseQuitButton) return;
    log(Log::Info, "main menu: QUIT TO DESKTOP clicked (page %08X)", ld32(base, u32(ctx.r[3]) + 0x124));
    if (present_post_quit_question()) return;
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(0);
}

// The game's data file served with our changes (one overlay per file, so all of them go into the same one).
void dse_file_overlay(const std::filesystem::path& game) {
    if (sfo_string("TITLE_ID") != "NPEB00347") return;
    const auto file = game / "PS3_GAME" / "USRDIR" / "DATA_DSE" / "FILELIST.000";
    std::error_code ec;
    auto ov = std::make_shared<FileOverlay>();
    ov->host_size = u64(std::filesystem::file_size(file, ec));
    std::ifstream in(file, std::ios::binary);
    if (ec || !in) return;
    dse_prompt_texts(in, *ov);
    in.clear();
    dse_quit_button(in, *ov);
    if (!ov->patches.empty()) fs_add_overlay("DATA_DSE/FILELIST.000", ov);
}

// game.self's movie player is polling a movie (R3 only; no other title has the hook).
bool game_movie_playing() { return false; }

// R3's RFOM_GOD / RFOM_INFINITE_AMMO / status file, called at every flip (cell_gcm_sys.cpp). Nothing here.
void r3_test_tools() {}

// RFOM_DSE_START (testing, off by default): the first level that starts is another one. "M00b" is Chapter 1's second
// part, "1" to "10" a chapter's first level. sub_000D4810(game, level id) starts every level: the menu's CONTINUE passes
// the id from the chapter table at 0x00643E04 (28 bytes per chapter, id at +12), and the game goes on to a chapter's
// next part through the same function. The hook at its entry changes the id once per process.
constexpr u32 kDseLevelStartHook = 0x000D4810;
void dse_level_start_hook(PPUContext& ctx, u8* base) {
    static u32 target = [base]() -> u32 {
        const char* e = std::getenv("RFOM_DSE_START");
        if (!e || !*e || !std::strcmp(e, "0")) return 0;
        const bool bytes = read_be32(base + 0x000D4810) == 0xF821FF41u && read_be32(base + 0x000D4814) == 0x7C0802A6u &&
                           read_be32(base + 0x000D481C) == 0x8302A840u && read_be32(base + 0x000D4820) == 0x2F840000u &&
                           ld32(base, 0x00643E04 + 12) == 0x01000384u;
        const int chapter = std::atoi(e);
        const u32 id = !bytes ? 0 : !std::strcmp(e, "M00b") ? 0x0100044Au
                     : chapter >= 1 && chapter <= 10 ? ld32(base, 0x00643E04 + u32(chapter - 1) * 28 + 12) : 0;
        log(Log::Info, "game patch: start at %s (RFOM_DSE_START) %s", e,
            id ? "on" : !bytes ? "off (code bytes differ)" : "off (M00b or a chapter, 1 to 10)");
        return id;
    }();
    if (!target) return;
    log(Log::Info, "game patch: level %08X requested, %08X started instead (RFOM_DSE_START)", u32(ctx.r[4]), target);
    ctx.r[4] = target;
    target = 0;
}

void register_game_patches() {
    register_guest_hook(kDseLevelStartHook, dse_level_start_hook);
    register_guest_hook(kDseMenuClickHook, dse_menu_click_hook);
    register_guest_hook(kDseEdatCompareHook, dse_edat_compare_hook);
    register_guest_hook(kDsePointerHook, dse_pointer_hook);
}

}  // namespace rfom::hle

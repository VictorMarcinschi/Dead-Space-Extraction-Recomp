// cellGame: game data (/dev_hdd0/game/<dirName>), the console-storage area a disc
// game uses for installed or downloaded data. cellGameDataCheckCreate(2) reports
// the state of the directory to the game's status callback and creates it (with
// its PARAM.SFO) when the callback accepts. Host side: userdata\dev_hdd0\game.
#include "modules.hpp"
#include <rfom/lv2.hpp>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace rfom::hle {

namespace {

using namespace lv2;
namespace fs = std::filesystem;

constexpr s32 CBRESULT_OK_CANCEL = 1, CBRESULT_OK = 0, CBRESULT_ERR_NOSPACE = -1, CBRESULT_ERR_BROKEN = -3,
              CBRESULT_ERR_NODATA = -4, CBRESULT_ERR_INVALID = -5;
constexpr u32 CELL_GAMEDATA_ERROR_CBRESULT = 0x8002B601, CELL_GAMEDATA_ERROR_ACCESS_ERROR = 0x8002B602,
              CELL_GAMEDATA_ERROR_PARAM = 0x8002B604, CELL_GAMEDATA_ERROR_BROKEN = 0x8002B606;
constexpr u32 CELL_GAMEDATA_VERSION_CURRENT = 0;
constexpr s32 CELL_GAMEDATA_SIZEKB_NOTCALC = -1;
constexpr u32 kTitleSize = 128, kLanguages = 20, kTitleIdSize = 10, kVersionSize = 6;
// Reported free space: large, but small enough that games multiplying by 1024 in 32 bits do not wrap to 0.
constexpr s32 kHddFreeSizeKB = 40 * 1024 * 1024 - 256;

// CellGameDataSystemFileParam (2972 bytes)
constexpr u32 SYSP_TITLE = 0, SYSP_TITLE_LANG = 128, SYSP_TITLE_ID = 2688, SYSP_DATA_VERSION = 2700,
              SYSP_PARENTAL_LEVEL = 2708, SYSP_ATTRIBUTE = 2712, kSyspSize = 2972;
// CellGameDataStatGet: {s32 hddFreeSizeKB, u32 isNewData, char contentInfoPath[PATH_MAX], char gameDataPath[PATH_MAX],
// u64 st_atime/mtime/ctime (8-aligned), CellGameDataSystemFileParam getParam, s32 sizeKB, s32 sysSizeKB, u8 reserved[68]}.
// CELL_GAMEDATA_PATH_MAX is 1055 in the SDK 2.x headers (R2, SDK 2.40: its status callback writes the
// title block at +0x860 and copies 0x41F-byte paths), 128 in the layout FoM (launch title, early SDK 1.x)
// was verified with. Heavenly Sword (SDK 1.80, 2026-11-02) already has the 1055-byte layout: its status
// callback (sub_004F2B38) addresses getParam at get + 0x860, and with the old layout it read an empty
// gameDataPath and looked for its installed audio at "/content_ps3/audio/..." ("problem accessing
// critical game data").
struct StatGetLayout { u32 content_info_path, game_data_path, atime, mtime, ctime, param, size_kb, sys_size_kb, size, path_max; };
constexpr u32 GET_HDD_FREE = 0, GET_IS_NEW = 4;
StatGetLayout stat_get_layout() {
    if (game_sdk_version() >= 0x180000) return {8, 0x427, 0x848, 0x850, 0x858, 0x860, 0x860 + 2972, 0x860 + 2976, 0x860 + 2980 + 68, 1055};
    return {8, 136, 272, 280, 288, 296, 3268, 3272, 3344, 128};
}

std::string guest_str(u8* base, u32 addr, size_t max) {
    const char* s = reinterpret_cast<const char*>(base + addr);
    return std::string(s, strnlen(s, max));
}
void put_str(u8* base, u32 addr, const std::string& s, size_t field) {
    std::memcpy(base + addr, s.data(), std::min(s.size(), field - 1));
}

// Directory names: 1..31 characters, upper-case letters, digits, '_' and '-'.
bool valid_dir_name(const std::string& s) {
    if (s.empty() || s.size() >= 32) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'; });
}

s32 size_kb(const fs::path& dir) {
    std::error_code ec;
    u64 bytes = 0;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file(ec)) bytes += (it->file_size(ec) + 1023) & ~u64(1023);
    return s32(bytes / 1024);
}

// cellGameDataCheckCreate(2)(version, dirName, errDialog, funcStat, container)
void check_create(PPUContext& ctx, u8* base, bool calc_size) {
    u32 version = u32(ctx.r[3]), name_addr = u32(ctx.r[4]), err_dialog = u32(ctx.r[5]), func_stat = u32(ctx.r[6]);
    std::string name = name_addr ? guest_str(base, name_addr, 32) : std::string();
    if (version != CELL_GAMEDATA_VERSION_CURRENT || !func_stat || !valid_dir_name(name)) {
        log(Log::Warn, "cellGameDataCheckCreate: bad parameters (version %u, dir \"%s\")", version, name.c_str());
        ctx.r[3] = CELL_GAMEDATA_ERROR_PARAM;
        return;
    }
    std::string guest = "/dev_hdd0/game/" + name;
    auto host = fs_writable_host_path(guest);
    if (!host) { ctx.r[3] = CELL_GAMEDATA_ERROR_ACCESS_ERROR; return; }
    Sfo sfo;
    bool exists = sfo.load(*host / "PARAM.SFO");
    if (exists) {
        std::string cat = sfo.str("CATEGORY");
        if (cat != "GD" && cat != "DG") {
            log(Log::Warn, "cellGameDataCheckCreate(\"%s\"): PARAM.SFO category \"%s\" -> broken", name.c_str(), cat.c_str());
            ctx.r[3] = CELL_GAMEDATA_ERROR_BROKEN;
            return;
        }
    }

    const StatGetLayout L = stat_get_layout();
    GuestStackScratch scratch(ctx);
    u32 result = scratch.alloc(16), get = scratch.alloc(L.size), set = scratch.alloc(8);
    st32(base, get + GET_HDD_FREE, u32(kHddFreeSizeKB));
    st32(base, get + GET_IS_NEW, exists ? 0 : 1);
    put_str(base, get + L.content_info_path, guest, L.path_max);
    put_str(base, get + L.game_data_path, guest + "/USRDIR", L.path_max);
    if (exists) {
        s64 t = fs_mtime_unix(*host);
        st64(base, get + L.atime, u64(t));
        st64(base, get + L.mtime, u64(t));
        st64(base, get + L.ctime, u64(t));
        u32 p = get + L.param;
        put_str(base, p + SYSP_TITLE, sfo.str("TITLE"), kTitleSize);
        for (u32 i = 0; i < kLanguages; i++) {
            char key[16];
            std::snprintf(key, sizeof key, "TITLE_%02u", i);
            put_str(base, p + SYSP_TITLE_LANG + i * kTitleSize, sfo.str(key), kTitleSize);
        }
        put_str(base, p + SYSP_TITLE_ID, sfo.str("TITLE_ID"), kTitleIdSize);
        put_str(base, p + SYSP_DATA_VERSION, sfo.str("APP_VER", sfo.str("VERSION")), kVersionSize);
        st32(base, p + SYSP_PARENTAL_LEVEL, sfo.num("PARENTAL_LEVEL"));
        st32(base, p + SYSP_ATTRIBUTE, 0);
    }
    st32(base, get + L.size_kb, u32(calc_size && exists ? size_kb(*host) : CELL_GAMEDATA_SIZEKB_NOTCALC));
    st32(base, get + L.sys_size_kb, 0);

    log(Log::Info, "cellGameDataCheckCreate(\"%s\"): %s, calling status callback %08X", name.c_str(),
        exists ? "existing data" : "new data", func_stat);
    call_guest_callback(ctx, func_stat, {result, get, set});

    s32 r = s32(ld32(base, result));
    u32 set_param = ld32(base, set);
    switch (r) {
    case CBRESULT_OK_CANCEL:
        log(Log::Info, "cellGameDataCheckCreate(\"%s\"): callback cancelled", name.c_str());
        ctx.r[3] = CELL_OK;
        return;
    case CBRESULT_OK: break;
    default: {
        u32 msg = ld32(base, result + 8);
        const char* what = r == CBRESULT_ERR_NOSPACE ? "no space" : r == CBRESULT_ERR_BROKEN ? "broken"
                         : r == CBRESULT_ERR_NODATA ? "no data" : r == CBRESULT_ERR_INVALID ? "invalid" : "unknown result";
        log(Log::Warn, "cellGameDataCheckCreate(\"%s\"): callback error %d (%s, need %d KB, errDialog %u)%s%s", name.c_str(), r,
            what, s32(ld32(base, result + 4)), err_dialog, msg ? ": " : "", msg ? guest_str(base, msg, 256).c_str() : "");
        ctx.r[3] = CELL_GAMEDATA_ERROR_CBRESULT;
        return;
    }
    }
    if (!exists && !set_param) {
        log(Log::Warn, "cellGameDataCheckCreate(\"%s\"): new data without setParam", name.c_str());
        ctx.r[3] = CELL_GAMEDATA_ERROR_PARAM;
        return;
    }
    std::error_code ec;
    if (!exists) {
        fs::create_directories(*host / "USRDIR", ec);
        if (ec) { ctx.r[3] = CELL_GAMEDATA_ERROR_ACCESS_ERROR; return; }
    }
    if (set_param) {
        if (!exists) sfo.set_str("CATEGORY", "GD", 4);
        sfo.set_str("TITLE_ID", guest_str(base, set_param + SYSP_TITLE_ID, kTitleIdSize), 16);
        sfo.set_str("TITLE", guest_str(base, set_param + SYSP_TITLE, kTitleSize), kTitleSize);
        sfo.set_str("VERSION", guest_str(base, set_param + SYSP_DATA_VERSION, kVersionSize), 8);
        sfo.set_num("PARENTAL_LEVEL", ld32(base, set_param + SYSP_PARENTAL_LEVEL));
        for (u32 i = 0; i < kLanguages; i++) {
            std::string t = guest_str(base, set_param + SYSP_TITLE_LANG + i * kTitleSize, kTitleSize);
            char key[16];
            std::snprintf(key, sizeof key, "TITLE_%02u", i);
            if (!t.empty()) sfo.set_str(key, t, kTitleSize);
        }
        if (!sfo.save(*host / "PARAM.SFO")) { ctx.r[3] = CELL_GAMEDATA_ERROR_ACCESS_ERROR; return; }
        log(Log::Info, "cellGameDataCheckCreate(\"%s\"): %s PARAM.SFO \"%s\" (%s)", name.c_str(), exists ? "updated" : "created",
            sfo.str("TITLE").c_str(), sfo.str("TITLE_ID").c_str());
    }
    ctx.r[3] = CELL_OK;
}

void cellGameDataCheckCreate(PPUContext& ctx, u8* base) { check_create(ctx, base, true); }
void cellGameDataCheckCreate2(PPUContext& ctx, u8* base) { check_create(ctx, base, false); }

// cellGameDataExitBroken(): on a PS3 shows the "game data is corrupted" dialog and quits the game.
// R2 polls it after a failed create (sub_006C313C loop); here it only logs and returns OK.
void cellGameDataExitBroken(PPUContext& ctx, u8*) {
    log(Log::Warn, "cellGameDataExitBroken: the game reports broken game data (a PS3 would quit here)");
    ctx.r[3] = CELL_OK;
}

// The newer content API (module cellGame; R3, SDK 3.60): cellGameBootCheck or cellGameDataCheck
// selects a content directory, cellGameGetParam* reads its PARAM.SFO, cellGameCreateGameData
// prepares new game data, cellGameContentPermit hands out the paths and ends the sequence.
constexpr u32 CELL_GAME_RET_NONE = 2;
constexpr u32 CELL_GAME_ERROR_NOTFOUND = 0x8002CB04, CELL_GAME_ERROR_PARAM = 0x8002CB07,
              CELL_GAME_ERROR_ACCESS_ERROR = 0x8002CB09, CELL_GAME_ERROR_FAILURE = 0x8002CB22,
              CELL_GAME_ERROR_BUSY = 0x8002CB23, CELL_GAME_ERROR_INVALID_ID = 0x8002CB25,
              CELL_GAME_ERROR_EXIST = 0x8002CB26;
constexpr u32 CELL_GAME_GAMETYPE_DISC = 1, CELL_GAME_GAMETYPE_HDD = 2, CELL_GAME_GAMETYPE_GAMEDATA = 3;
constexpr u32 CELL_GAME_PATH_MAX = 128;
// CellGameSetInitParams: title[128], titleId[10], reserved[2], version[6], reserved[66]
constexpr u32 INIT_TITLE = 0, INIT_TITLE_ID = 128, INIT_VERSION = 140;
// cellGameGetParamInt / String ids
constexpr u32 PARAMID_TITLE = 0, PARAMID_TITLE_DEFAULT = 1, PARAMID_TITLE_LANG0 = 2, PARAMID_TITLE_ID = 100,
              PARAMID_VERSION = 101, PARAMID_PARENTAL_LEVEL = 102, PARAMID_RESOLUTION = 103,
              PARAMID_SOUND_FORMAT = 104, PARAMID_APP_VER = 106;

struct Content {
    bool active = false, create = false, created = false;
    u32 type = 0;
    std::string dir;       // guest content directory ("/dev_bdvd/PS3_GAME", "/dev_hdd0/game/<name>")
    Sfo sfo;               // its PARAM.SFO (loaded, or being built by a create)
};
Content g_content;

// CellGameContentSize {s32 hddFreeSizeKB, s32 sizeKB, s32 sysSizeKB}
void put_content_size(u8* base, u32 p, s32 size) {
    if (!p) return;
    st32(base, p + 0, u32(kHddFreeSizeKB));
    st32(base, p + 4, u32(size));
    st32(base, p + 8, 0);
}

// cellGameBootCheck(u32* type, u32* attributes, CellGameContentSize* size, char dirName[32]): a disc
// boot (dirName is only written for HDD games).
void cellGameBootCheck(PPUContext& ctx, u8* base) {
    u32 ptype = u32(ctx.r[3]), pattr = u32(ctx.r[4]), psize = u32(ctx.r[5]);
    if (!ptype || !pattr) { ctx.r[3] = CELL_GAME_ERROR_PARAM; return; }
    if (g_content.active) { ctx.r[3] = CELL_GAME_ERROR_BUSY; return; }
    g_content = {};
    g_content.active = true;
    // An HDD game (PARAM.SFO CATEGORY "HG": Dead Space Extraction) boots from /dev_hdd0/game/<TITLE_ID>
    // (cell_fs.cpp mounts the user's game folder there) and gets its directory name.
    const bool hdd = fs_hdd_game();
    const std::string name = sfo_string("TITLE_ID");
    g_content.type = hdd ? CELL_GAME_GAMETYPE_HDD : CELL_GAME_GAMETYPE_DISC;
    g_content.dir = hdd ? "/dev_hdd0/game/" + name : std::string("/dev_bdvd/PS3_GAME");
    if (auto h = fs_host_path(g_content.dir + "/PARAM.SFO")) g_content.sfo.load(*h);
    st32(base, ptype, g_content.type);
    st32(base, pattr, 0);
    put_content_size(base, psize, CELL_GAMEDATA_SIZEKB_NOTCALC);
    if (hdd && ctx.r[6]) { std::memset(base + u32(ctx.r[6]), 0, 32); put_str(base, u32(ctx.r[6]), name, 32); }
    log(Log::Info, "cellGameBootCheck: %s boot, %s \"%s\"", hdd ? "HDD game" : "disc", g_content.sfo.str("TITLE_ID").c_str(),
        g_content.sfo.str("TITLE").c_str());
    ctx.r[3] = CELL_OK;
}

// cellGameDataCheck(u32 type, const char* dirName, CellGameContentSize* size): CELL_GAME_RET_NONE
// when HDD game / game data does not exist yet.
void cellGameDataCheck(PPUContext& ctx, u8* base) {
    u32 type = u32(ctx.r[3]), name_addr = u32(ctx.r[4]), psize = u32(ctx.r[5]);
    if (g_content.active) { ctx.r[3] = CELL_GAME_ERROR_BUSY; return; }
    g_content = {};
    g_content.type = type;
    if (type == CELL_GAME_GAMETYPE_DISC) {
        g_content.dir = "/dev_bdvd/PS3_GAME";
    } else {
        std::string name = name_addr ? guest_str(base, name_addr, 32) : std::string();
        if ((type != CELL_GAME_GAMETYPE_HDD && type != CELL_GAME_GAMETYPE_GAMEDATA) || !valid_dir_name(name)) {
            log(Log::Warn, "cellGameDataCheck: bad parameters (type %u, dir \"%s\")", type, name.c_str());
            ctx.r[3] = CELL_GAME_ERROR_PARAM;
            return;
        }
        g_content.dir = "/dev_hdd0/game/" + name;
    }
    g_content.active = true;
    auto host = fs_host_path(g_content.dir + "/PARAM.SFO");
    bool exists = host && g_content.sfo.load(*host);
    if (!exists) {
        put_content_size(base, psize, 0);
        log(Log::Info, "cellGameDataCheck(%u, \"%s\"): none", type, g_content.dir.c_str());
        ctx.r[3] = CELL_GAME_RET_NONE;
        return;
    }
    auto dir = fs_host_path(g_content.dir);
    put_content_size(base, psize, type == CELL_GAME_GAMETYPE_DISC || !dir ? CELL_GAMEDATA_SIZEKB_NOTCALC : size_kb(*dir));
    log(Log::Info, "cellGameDataCheck(%u, \"%s\"): exists (\"%s\")", type, g_content.dir.c_str(),
        g_content.sfo.str("TITLE").c_str());
    ctx.r[3] = CELL_OK;
}

// cellGameCreateGameData(CellGameSetInitParams* init, char tmpContentInfoPath[128], char tmpUsrdirPath[128]):
// after a cellGameDataCheck that returned NONE. The directory is created in place (a PS3 builds it
// in a temporary folder and moves it on cellGameContentPermit); PARAM.SFO is written on permit.
void cellGameCreateGameData(PPUContext& ctx, u8* base) {
    u32 init = u32(ctx.r[3]), pcontent = u32(ctx.r[4]), pusrdir = u32(ctx.r[5]);
    if (!init) { ctx.r[3] = CELL_GAME_ERROR_PARAM; return; }
    if (!g_content.active || g_content.type == CELL_GAME_GAMETYPE_DISC) { ctx.r[3] = CELL_GAME_ERROR_FAILURE; return; }
    if (!g_content.sfo.str("TITLE_ID").empty()) { ctx.r[3] = CELL_GAME_ERROR_EXIST; return; }
    auto host = fs_writable_host_path(g_content.dir);
    std::error_code ec;
    if (!host || (fs::create_directories(*host / "USRDIR", ec), ec)) { ctx.r[3] = CELL_GAME_ERROR_ACCESS_ERROR; return; }
    Sfo& s = g_content.sfo;
    s.set_str("CATEGORY", g_content.type == CELL_GAME_GAMETYPE_HDD ? "HG" : "GD", 4);
    s.set_str("TITLE", guest_str(base, init + INIT_TITLE, kTitleSize), kTitleSize);
    s.set_str("TITLE_ID", guest_str(base, init + INIT_TITLE_ID, kTitleIdSize), 16);
    s.set_str("VERSION", guest_str(base, init + INIT_VERSION, kVersionSize), 8);
    s.set_num("PARENTAL_LEVEL", 0);
    s.set_num("ATTRIBUTE", 0);
    g_content.create = true;
    if (pcontent) { std::memset(base + pcontent, 0, CELL_GAME_PATH_MAX); put_str(base, pcontent, g_content.dir, CELL_GAME_PATH_MAX); }
    if (pusrdir) { std::memset(base + pusrdir, 0, CELL_GAME_PATH_MAX); put_str(base, pusrdir, g_content.dir + "/USRDIR", CELL_GAME_PATH_MAX); }
    log(Log::Info, "cellGameCreateGameData(\"%s\"): \"%s\" (%s)", g_content.dir.c_str(), s.str("TITLE").c_str(),
        s.str("TITLE_ID").c_str());
    ctx.r[3] = CELL_OK;
}

// cellGameContentPermit(char contentInfoPath[128], char usrdirPath[128])
void cellGameContentPermit(PPUContext& ctx, u8* base) {
    u32 pcontent = u32(ctx.r[3]), pusrdir = u32(ctx.r[4]);
    if (!pcontent || !pusrdir) { ctx.r[3] = CELL_GAME_ERROR_PARAM; return; }
    if (!g_content.active) { ctx.r[3] = CELL_GAME_ERROR_FAILURE; return; }
    if (g_content.create) {
        auto host = fs_writable_host_path(g_content.dir);
        if (!host || !g_content.sfo.save(*host / "PARAM.SFO")) { ctx.r[3] = CELL_GAME_ERROR_ACCESS_ERROR; return; }
        log(Log::Info, "cellGameContentPermit: created PARAM.SFO in %s", g_content.dir.c_str());
    } else if (g_content.type != CELL_GAME_GAMETYPE_DISC && g_content.sfo.str("TITLE_ID").empty()) {
        g_content.active = false;  // checked, found nothing, created nothing
        ctx.r[3] = CELL_GAME_ERROR_NOTFOUND;
        return;
    }
    std::memset(base + pcontent, 0, CELL_GAME_PATH_MAX);
    std::memset(base + pusrdir, 0, CELL_GAME_PATH_MAX);
    put_str(base, pcontent, g_content.dir, CELL_GAME_PATH_MAX);
    put_str(base, pusrdir, g_content.dir + "/USRDIR", CELL_GAME_PATH_MAX);
    log(Log::Info, "cellGameContentPermit: %s", g_content.dir.c_str());
    g_content.active = false;
    ctx.r[3] = CELL_OK;
}

// cellGameGetParamInt(u32 id, s32* value)
void cellGameGetParamInt(PPUContext& ctx, u8* base) {
    u32 id = u32(ctx.r[3]), pv = u32(ctx.r[4]);
    if (!pv) { ctx.r[3] = CELL_GAME_ERROR_PARAM; return; }
    if (!g_content.active) { ctx.r[3] = CELL_GAME_ERROR_FAILURE; return; }
    const char* key = id == PARAMID_PARENTAL_LEVEL ? "PARENTAL_LEVEL" : id == PARAMID_RESOLUTION ? "RESOLUTION"
                    : id == PARAMID_SOUND_FORMAT ? "SOUND_FORMAT" : nullptr;
    if (!key) { ctx.r[3] = CELL_GAME_ERROR_INVALID_ID; return; }
    st32(base, pv, g_content.sfo.num(key));
    ctx.r[3] = CELL_OK;
}

// SFO key for a string parameter id; TITLE follows the system language (English here).
std::string string_param_key(u32 id) {
    if (id == PARAMID_TITLE || id == PARAMID_TITLE_DEFAULT) return "TITLE";
    if (id >= PARAMID_TITLE_LANG0 && id < PARAMID_TITLE_LANG0 + kLanguages) {
        char key[16];
        std::snprintf(key, sizeof key, "TITLE_%02u", id - PARAMID_TITLE_LANG0);
        return key;
    }
    if (id == PARAMID_TITLE_ID) return "TITLE_ID";
    if (id == PARAMID_VERSION) return "VERSION";
    if (id == PARAMID_APP_VER) return "APP_VER";
    return {};
}

// cellGameGetParamString(u32 id, char* buf, u32 bufsize)
void cellGameGetParamString(PPUContext& ctx, u8* base) {
    u32 id = u32(ctx.r[3]), buf = u32(ctx.r[4]), size = u32(ctx.r[5]);
    if (!buf || !size) { ctx.r[3] = CELL_GAME_ERROR_PARAM; return; }
    if (!g_content.active) { ctx.r[3] = CELL_GAME_ERROR_FAILURE; return; }
    std::string key = string_param_key(id);
    if (key.empty()) { ctx.r[3] = CELL_GAME_ERROR_INVALID_ID; return; }
    std::string v = g_content.sfo.str(key);
    if (v.empty() && key.rfind("TITLE_", 0) == 0 && key != "TITLE_ID") v = g_content.sfo.str("TITLE");
    std::memset(base + buf, 0, size);
    put_str(base, buf, v, size);
    ctx.r[3] = CELL_OK;
}

// cellGameSetParamString(u32 id, const char* buf): titles of game data being created.
void cellGameSetParamString(PPUContext& ctx, u8* base) {
    u32 id = u32(ctx.r[3]), buf = u32(ctx.r[4]);
    if (!buf) { ctx.r[3] = CELL_GAME_ERROR_PARAM; return; }
    if (!g_content.active || !g_content.create) { ctx.r[3] = CELL_GAME_ERROR_FAILURE; return; }
    std::string key = string_param_key(id);
    if (key.empty() || key.rfind("TITLE", 0) != 0 || key == "TITLE_ID") { ctx.r[3] = CELL_GAME_ERROR_INVALID_ID; return; }
    g_content.sfo.set_str(key, guest_str(base, buf, kTitleSize), kTitleSize);
    ctx.r[3] = CELL_OK;
}

// cellGameContentErrorDialog(s32 type, s32 errNeedSizeKB, const char* dirName): on a PS3 a system
// dialog; here a log line.
void cellGameContentErrorDialog(PPUContext& ctx, u8* base) {
    u32 name_addr = u32(ctx.r[5]);
    log(Log::Warn, "cellGameContentErrorDialog(type %d, need %d KB, \"%s\")", s32(ctx.r[3]), s32(ctx.r[4]),
        name_addr ? guest_str(base, name_addr, 32).c_str() : "");
    ctx.r[3] = CELL_OK;
}

} // namespace

void register_cell_game() {
    const char* m = "cellSysutil";
    register_import(m, "cellGameDataCheckCreate", cellGameDataCheckCreate);
    register_import(m, "cellGameDataCheckCreate2", cellGameDataCheckCreate2);
    register_import(m, "cellGameDataExitBroken", cellGameDataExitBroken);
    const char* g = "cellGame";
    register_import(g, "cellGameBootCheck", cellGameBootCheck);
    register_import(g, "cellGameDataCheck", cellGameDataCheck);
    register_import(g, "cellGameCreateGameData", cellGameCreateGameData);
    register_import(g, "cellGameContentPermit", cellGameContentPermit);
    register_import(g, "cellGameGetParamInt", cellGameGetParamInt);
    register_import(g, "cellGameGetParamString", cellGameGetParamString);
    register_import(g, "cellGameSetParamString", cellGameSetParamString);
    register_import(g, "cellGameContentErrorDialog", cellGameContentErrorDialog);
}

} // namespace rfom::hle

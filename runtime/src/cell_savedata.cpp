// cellSaveData: auto save/load of a single save directory
// (/dev_hdd0/home/00000001/savedata/<dirName>, host side userdata\dev_hdd0\home\...).
// The game drives each operation through two callbacks:
//   funcStat(result, CellSaveDataStatGet*, CellSaveDataStatSet*)  - directory state, PARAM.SFO
//   funcFile(result, CellSaveDataFileGet*, CellSaveDataFileSet*)  - one file operation per call,
//                                                                   until it returns OK_LAST
// Changes go to a working copy that replaces the save directory only when the whole
// operation succeeds, so an error or a crash part-way never leaves a half-written save.
// Secure files are stored unencrypted; PARAM.SFO marks them with "*<name>" keys (the
// convention RPCS3 uses, so its saves can be copied in).
#include "modules.hpp"
#include <rfom/lv2.hpp>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace rfom::hle {

namespace {

using namespace lv2;
namespace fs = std::filesystem;

constexpr s32 CBRESULT_OK_LAST_NOCONFIRM = 2, CBRESULT_OK_LAST = 1, CBRESULT_OK_NEXT = 0;
constexpr u32 CELL_SAVEDATA_ERROR_CBRESULT = 0x8002B401, CELL_SAVEDATA_ERROR_ACCESS_ERROR = 0x8002B402,
              CELL_SAVEDATA_ERROR_PARAM = 0x8002B404, CELL_SAVEDATA_ERROR_BROKEN = 0x8002B406,
              CELL_SAVEDATA_ERROR_FAILURE = 0x8002B407, CELL_SAVEDATA_ERROR_BUSY = 0x8002B408;
constexpr u32 FILEOP_READ = 0, FILEOP_WRITE = 1, FILEOP_DELETE = 2, FILEOP_WRITE_NOTRUNC = 3;
constexpr u32 FILETYPE_SECUREFILE = 0, FILETYPE_NORMALFILE = 1, FILETYPE_CONTENT_ICON0 = 2, FILETYPE_CONTENT_ICON1 = 3,
              FILETYPE_CONTENT_PIC1 = 4, FILETYPE_CONTENT_SND0 = 5;
constexpr u32 RECREATE_NO = 0, RECREATE_NO_NOBROKEN = 1, RECREATE_YES = 2, RECREATE_YES_RESET_OWNER = 3,
              RECREATE_MASK = 0xFFFEFFFF;
constexpr s32 kHddFreeSizeKB = 40 * 1024 * 1024 - 256;
constexpr s32 kSysSizeKB = 35;
constexpr const char* kSaveRoot = "/dev_hdd0/home/00000001/savedata/";

// CellSaveDataSetBuf
constexpr u32 SETBUF_FILE_LIST_MAX = 4, SETBUF_BUF_SIZE = 32, SETBUF_BUF = 36;
// CellSaveDataCBResult (20 bytes)
constexpr u32 CB_RESULT = 0, CB_INVALID_MSG = 12, CB_USERDATA = 16, kCbSize = 20;
// CellSaveDataSystemFileParam (1552 bytes)
constexpr u32 SYSP_TITLE = 0, SYSP_SUB_TITLE = 128, SYSP_DETAIL = 256, SYSP_ATTRIBUTE = 1280, SYSP_PARENTAL_LEVEL = 1284,
              SYSP_LIST_PARAM = 1288;
// CellSaveDataStatGet (1704 bytes, 8-aligned)
constexpr u32 GET_HDD_FREE = 0, GET_IS_NEW = 4, GET_DIR_ATIME = 8, GET_DIR_MTIME = 16, GET_DIR_CTIME = 24, GET_DIR_NAME = 32,
              GET_PARAM = 64, GET_BIND = 1616, GET_SIZE_KB = 1620, GET_SYS_SIZE_KB = 1624, GET_FILE_NUM = 1628,
              GET_FILE_LIST_NUM = 1632, GET_FILE_LIST = 1636, kGetSize = 1704;
// CellSaveDataStatSet
constexpr u32 SET_PARAM = 0, SET_RECREATE = 4, kSetSize = 12;
// CellSaveDataFileStat (56 bytes)
constexpr u32 FSTAT_TYPE = 0, FSTAT_SIZE = 8, FSTAT_ATIME = 16, FSTAT_MTIME = 24, FSTAT_CTIME = 32, FSTAT_NAME = 40,
              kFileStatSize = 56;
// CellSaveDataFileGet (68 bytes) / CellSaveDataFileSet (48 bytes)
constexpr u32 FGET_EXC_SIZE = 0, kFileGetSize = 68;
constexpr u32 FSET_OP = 0, FSET_TYPE = 8, FSET_NAME = 28, FSET_OFFSET = 32, FSET_SIZE = 36, FSET_BUF_SIZE = 40, FSET_BUF = 44,
              kFileSetSize = 48;

std::mutex g_busy;  // one save-data operation at a time, like the system utility

std::string guest_str(u8* base, u32 addr, size_t max) {
    const char* s = reinterpret_cast<const char*>(base + addr);
    return std::string(s, strnlen(s, max));
}
void put_str(u8* base, u32 addr, const std::string& s, size_t field) {
    std::memcpy(base + addr, s.data(), std::min(s.size(), field - 1));
}

bool valid_dir_name(const std::string& s) {
    if (s.empty() || s.size() >= 32) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'; });
}
// File names: up to 12 characters of upper-case letters, digits, '_', '-' and '.'; not the system files.
bool valid_file_name(const std::string& s) {
    if (s.empty() || s.size() > 12 || s[0] == '.' || s == "PARAM.SFO" || s == "PARAM.PFD") return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'; });
}
bool is_system_file(const std::string& s) { return s == "PARAM.SFO" || s == "PARAM.PFD"; }

u32 file_type_of(const std::string& name, const Sfo& sfo) {
    if (name == "ICON0.PNG") return FILETYPE_CONTENT_ICON0;
    if (name == "ICON1.PAM") return FILETYPE_CONTENT_ICON1;
    if (name == "PIC1.PNG") return FILETYPE_CONTENT_PIC1;
    if (name == "SND0.AT3") return FILETYPE_CONTENT_SND0;
    return sfo.num("*" + name, 0) ? FILETYPE_SECUREFILE : FILETYPE_NORMALFILE;
}

// The save directory and its working copy.
struct SaveDir {
    fs::path dir, work, backup;
    bool working = false;

    const fs::path& active() const { return working ? work : dir; }
    // Starts the working copy (a copy of the current save unless `fresh`).
    bool begin_write(bool fresh) {
        if (working) return true;
        std::error_code ec;
        fs::remove_all(work, ec);
        fs::create_directories(work, ec);
        if (ec) {
            log(Log::Warn, "cellSaveData: could not create %s: %s", path_utf8(work).c_str(), ec.message().c_str());
            return false;
        }
        std::error_code missing;  // a new save has no directory yet: not an error
        if (!fresh && fs::is_directory(dir, missing)) fs::copy(dir, work, fs::copy_options::recursive, ec);
        working = !ec;
        if (!working) log(Log::Warn, "cellSaveData: could not prepare %s: %s", path_utf8(work).c_str(), ec.message().c_str());
        return working;
    }
    bool commit() {
        std::error_code ec;
        fs::remove_all(backup, ec);
        if (fs::exists(dir, ec)) { fs::rename(dir, backup, ec); if (ec) return false; }
        fs::rename(work, dir, ec);
        if (ec) { std::error_code ec2; fs::rename(backup, dir, ec2); return false; }
        fs::remove_all(backup, ec);
        working = false;
        return true;
    }
    void discard() {
        std::error_code ec;
        fs::remove_all(work, ec);
        working = false;
    }
};

const char* op_name(u32 op) {
    switch (op) {
    case FILEOP_READ: return "read";
    case FILEOP_WRITE: return "write";
    case FILEOP_DELETE: return "delete";
    case FILEOP_WRITE_NOTRUNC: return "write (no truncate)";
    }
    return "?";
}

// One file operation from the file callback; returns CELL_OK or an error code.
u32 file_op(u8* base, u32 fset, u32 fget, SaveDir& sd, Sfo& sfo, bool& modified, const std::string& dir_name) {
    u32 op = ld32(base, fset + FSET_OP), type = ld32(base, fset + FSET_TYPE);
    std::string name;
    switch (type) {
    case FILETYPE_SECUREFILE:
    case FILETYPE_NORMALFILE: {
        u32 n = ld32(base, fset + FSET_NAME);
        name = n ? guest_str(base, n, 13) : std::string();
        if (!valid_file_name(name)) {
            log(Log::Warn, "cellSaveData(\"%s\"): invalid file name \"%s\"", dir_name.c_str(), name.c_str());
            return CELL_SAVEDATA_ERROR_PARAM;
        }
        break;
    }
    case FILETYPE_CONTENT_ICON0: name = "ICON0.PNG"; break;
    case FILETYPE_CONTENT_ICON1: name = "ICON1.PAM"; break;
    case FILETYPE_CONTENT_PIC1: name = "PIC1.PNG"; break;
    case FILETYPE_CONTENT_SND0: name = "SND0.AT3"; break;
    default:
        log(Log::Warn, "cellSaveData(\"%s\"): unknown file type %u", dir_name.c_str(), type);
        return CELL_SAVEDATA_ERROR_PARAM;
    }
    u32 offset = ld32(base, fset + FSET_OFFSET), size = ld32(base, fset + FSET_SIZE),
        buf_size = ld32(base, fset + FSET_BUF_SIZE), buf = ld32(base, fset + FSET_BUF);
    std::error_code ec;

    if (op == FILEOP_READ) {
        if (size > buf_size || (size && !buf)) return CELL_SAVEDATA_ERROR_PARAM;
        fs::path p = sd.active() / name;
        std::ifstream f(p, std::ios::binary);
        u64 have = f ? u64(fs::file_size(p, ec)) : 0;
        if (!f || ec || offset > have) {
            log(Log::Info, "cellSaveData(\"%s\"): read %s: no such file", dir_name.c_str(), name.c_str());
            return CELL_SAVEDATA_ERROR_FAILURE;
        }
        u32 n = u32(std::min<u64>(size, have - offset));
        f.seekg(offset);
        f.read(reinterpret_cast<char*>(base + buf), n);
        st32(base, fget + FGET_EXC_SIZE, n);
        log(Log::Info, "cellSaveData(\"%s\"): read %s @%u: %u bytes", dir_name.c_str(), name.c_str(), offset, n);
        return CELL_OK;
    }
    if (op == FILEOP_WRITE || op == FILEOP_WRITE_NOTRUNC) {
        if (size > buf_size || (size && !buf)) return CELL_SAVEDATA_ERROR_PARAM;
        if (!sd.begin_write(false)) return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        fs::path p = sd.work / name;
        if (!fs::exists(p, ec)) std::ofstream(p, std::ios::binary);
        {
            std::fstream f(p, std::ios::in | std::ios::out | std::ios::binary);
            if (!f) {
                log(Log::Warn, "cellSaveData(\"%s\"): could not open %s for writing", dir_name.c_str(), path_utf8(p).c_str());
                return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
            }
            u64 have = u64(fs::file_size(p, ec));
            if (offset > have) {  // the gap reads back as zeros
                f.seekp(0, std::ios::end);
                std::vector<char> zeros(size_t(offset - have), 0);
                f.write(zeros.data(), std::streamsize(zeros.size()));
            }
            f.seekp(offset);
            f.write(reinterpret_cast<const char*>(base + buf), size);
            if (!f) return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        }
        if (op == FILEOP_WRITE) fs::resize_file(p, u64(offset) + size, ec);
        if (ec) {
            log(Log::Warn, "cellSaveData(\"%s\"): could not truncate %s", dir_name.c_str(), name.c_str());
            return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        }
        if (type <= FILETYPE_NORMALFILE) sfo.set_num("*" + name, type == FILETYPE_SECUREFILE ? 1 : 0);
        st32(base, fget + FGET_EXC_SIZE, size);
        modified = true;
        log(Log::Info, "cellSaveData(\"%s\"): %s %s @%u: %u bytes", dir_name.c_str(), op_name(op), name.c_str(), offset, size);
        return CELL_OK;
    }
    if (op == FILEOP_DELETE) {
        if (!fs::exists(sd.active() / name, ec)) return CELL_SAVEDATA_ERROR_FAILURE;
        if (!sd.begin_write(false)) return CELL_SAVEDATA_ERROR_ACCESS_ERROR;
        fs::remove(sd.work / name, ec);
        sfo.entries.erase("*" + name);
        st32(base, fget + FGET_EXC_SIZE, 0);
        modified = true;
        log(Log::Info, "cellSaveData(\"%s\"): delete %s", dir_name.c_str(), name.c_str());
        return CELL_OK;
    }
    log(Log::Warn, "cellSaveData(\"%s\"): unknown file operation %u", dir_name.c_str(), op);
    return CELL_SAVEDATA_ERROR_PARAM;
}

void log_cb_error(u8* base, u32 result, const char* stage, const std::string& dir_name, s32 r) {
    u32 msg = ld32(base, result + CB_INVALID_MSG);
    log(Log::Warn, "cellSaveData(\"%s\"): %s callback returned error %d%s%s", dir_name.c_str(), stage, r, msg ? ": " : "",
        msg ? guest_str(base, msg, 256).c_str() : "");
}

// The status + file callback phases shared by the Auto and ListAuto operations, on `dir_name`.
// Caller holds g_busy; `scratch` is the caller's guest scratch (the list phase may have used it).
void auto_body(PPUContext& ctx, u8* base, const char* what, const std::string& dir_name, u32 set_buf, u32 func_stat, u32 func_file,
               u32 userdata, GuestStackScratch& scratch) {
    auto root = fs_writable_host_path(kSaveRoot);
    if (!root) { ctx.r[3] = CELL_SAVEDATA_ERROR_ACCESS_ERROR; return; }
    std::error_code ec;
    fs::create_directories(*root, ec);
    SaveDir sd{*root / dir_name, *root / (".working_" + dir_name), *root / (".backup_" + dir_name)};
    fs::remove_all(sd.work, ec);  // left over from an interrupted save
    Sfo sfo;
    bool exists = sfo.load(sd.dir / "PARAM.SFO");

    u32 result = scratch.alloc(kCbSize), get = scratch.alloc(kGetSize), set = scratch.alloc(kSetSize);
    st32(base, result + CB_USERDATA, userdata);  // the game's callbacks read it (R2's keep their manager there)

    // --- status ---
    st32(base, get + GET_HDD_FREE, u32(kHddFreeSizeKB));
    st32(base, get + GET_IS_NEW, exists ? 0 : 1);
    put_str(base, get + GET_DIR_NAME, dir_name, 32);
    u32 list = ld32(base, set_buf + SETBUF_BUF), buf_size = ld32(base, set_buf + SETBUF_BUF_SIZE);
    u32 list_max = std::min(ld32(base, set_buf + SETBUF_FILE_LIST_MAX), list ? buf_size / kFileStatSize : 0u);
    st32(base, get + GET_FILE_LIST, list);
    if (exists) {
        s64 t = fs_mtime_unix(sd.dir);
        st64(base, get + GET_DIR_ATIME, u64(t));
        st64(base, get + GET_DIR_MTIME, u64(t));
        st64(base, get + GET_DIR_CTIME, u64(t));
        u32 p = get + GET_PARAM;
        put_str(base, p + SYSP_TITLE, sfo.str("TITLE"), 128);
        put_str(base, p + SYSP_SUB_TITLE, sfo.str("SUB_TITLE"), 128);
        put_str(base, p + SYSP_DETAIL, sfo.str("DETAIL"), 1024);
        st32(base, p + SYSP_ATTRIBUTE, sfo.num("ATTRIBUTE"));
        st32(base, p + SYSP_PARENTAL_LEVEL, sfo.num("PARENTAL_LEVEL"));
        put_str(base, p + SYSP_LIST_PARAM, sfo.str("SAVEDATA_LIST_PARAM"), 8);
        if (list) std::memset(base + list, 0, buf_size);
        std::vector<fs::path> files;
        for (auto it = fs::directory_iterator(sd.dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
            if (it->is_regular_file(ec) && !is_system_file(it->path().filename().string())) files.push_back(it->path());
        std::sort(files.begin(), files.end());
        u64 bytes = 0;
        u32 listed = 0;
        for (const auto& f : files) {
            u64 size = u64(fs::file_size(f, ec));
            bytes += (size + 1023) & ~u64(1023);
            if (listed >= list_max) continue;
            u32 e = list + listed++ * kFileStatSize;
            std::string name = f.filename().string();
            s64 mt = fs_mtime_unix(f);
            st32(base, e + FSTAT_TYPE, file_type_of(name, sfo));
            st64(base, e + FSTAT_SIZE, size);
            st64(base, e + FSTAT_ATIME, u64(mt));
            st64(base, e + FSTAT_MTIME, u64(mt));
            st64(base, e + FSTAT_CTIME, u64(mt));
            put_str(base, e + FSTAT_NAME, name, 13);
        }
        st32(base, get + GET_FILE_NUM, u32(files.size()));
        st32(base, get + GET_FILE_LIST_NUM, listed);
        st32(base, get + GET_SIZE_KB, u32(bytes / 1024 + kSysSizeKB));
    }
    st32(base, get + GET_BIND, 0);
    st32(base, get + GET_SYS_SIZE_KB, u32(kSysSizeKB));

    log(Log::Info, "%s(\"%s\"): %s, %u file(s)", what, dir_name.c_str(), exists ? "existing save" : "no save yet",
        ld32(base, get + GET_FILE_NUM));
    call_guest_callback(ctx, func_stat, {result, get, set});
    s32 r = s32(ld32(base, result + CB_RESULT));
    if (r == CBRESULT_OK_LAST || r == CBRESULT_OK_LAST_NOCONFIRM) {
        log(Log::Info, "%s(\"%s\"): status callback finished the operation", what, dir_name.c_str());
        ctx.r[3] = CELL_OK;
        return;
    }
    if (r != CBRESULT_OK_NEXT) {
        log_cb_error(base, result, "status", dir_name, r);
        ctx.r[3] = r < 0 && r >= -5 ? CELL_SAVEDATA_ERROR_CBRESULT : CELL_SAVEDATA_ERROR_PARAM;
        return;
    }

    bool modified = false;
    u32 set_param = ld32(base, set + SET_PARAM), recreate = ld32(base, set + SET_RECREATE) & RECREATE_MASK;
    log(Log::Info, "%s(\"%s\"): status callback -> next (setParam %08X, reCreateMode %u)", what, dir_name.c_str(), set_param,
        recreate);
    if (set_param) {
        u32 attribute = ld32(base, set_param + SYSP_ATTRIBUTE), parental = ld32(base, set_param + SYSP_PARENTAL_LEVEL);
        if (attribute > 1 || parental > 11) {
            log(Log::Warn, "%s(\"%s\"): invalid setParam (attribute %u, parental level %u)", what, dir_name.c_str(), attribute, parental);
            ctx.r[3] = CELL_SAVEDATA_ERROR_PARAM;
            return;
        }
        sfo.set_str("CATEGORY", "SD", 4);
        sfo.set_str("TITLE", guest_str(base, set_param + SYSP_TITLE, 128), 128);
        sfo.set_str("SUB_TITLE", guest_str(base, set_param + SYSP_SUB_TITLE, 128), 128);
        sfo.set_str("DETAIL", guest_str(base, set_param + SYSP_DETAIL, 1024), 1024);
        sfo.set_str("SAVEDATA_LIST_PARAM", guest_str(base, set_param + SYSP_LIST_PARAM, 8), 8);
        sfo.set_str("SAVEDATA_DIRECTORY", dir_name, 64);
        sfo.set_num("ATTRIBUTE", attribute);
        sfo.set_num("PARENTAL_LEVEL", parental);
        modified = true;
    } else if (!exists) {
        log(Log::Warn, "%s(\"%s\"): new save without setParam", what, dir_name.c_str());
        ctx.r[3] = CELL_SAVEDATA_ERROR_PARAM;
        return;
    }
    switch (recreate) {
    case RECREATE_NO:
    case RECREATE_NO_NOBROKEN: break;
    case RECREATE_YES:
    case RECREATE_YES_RESET_OWNER:
        if (!set_param) { ctx.r[3] = CELL_SAVEDATA_ERROR_PARAM; return; }
        for (auto it = sfo.entries.begin(); it != sfo.entries.end();)
            it = it->first.starts_with("*") ? sfo.entries.erase(it) : std::next(it);
        if (!sd.begin_write(true)) { ctx.r[3] = CELL_SAVEDATA_ERROR_ACCESS_ERROR; return; }
        log(Log::Info, "%s(\"%s\"): recreating the save", what, dir_name.c_str());
        break;
    default:
        log(Log::Warn, "%s(\"%s\"): invalid reCreateMode %08X", what, dir_name.c_str(), recreate);
        ctx.r[3] = CELL_SAVEDATA_ERROR_PARAM;
        return;
    }

    // --- files ---
    u32 fget = scratch.alloc(kFileGetSize), fset = scratch.alloc(kFileSetSize);
    u32 status = CELL_OK;
    for (;;) {
        std::memset(base + fset, 0, kFileSetSize);
        std::memset(base + result, 0, kCbSize);
        st32(base, result + CB_USERDATA, userdata);
        call_guest_callback(ctx, func_file, {result, fget, fset});
        r = s32(ld32(base, result + CB_RESULT));
        if (r == CBRESULT_OK_LAST || r == CBRESULT_OK_LAST_NOCONFIRM) {
            log(Log::Info, "%s(\"%s\"): file callback finished", what, dir_name.c_str());
            break;
        }
        if (r != CBRESULT_OK_NEXT) {
            log_cb_error(base, result, "file", dir_name, r);
            status = r < 0 && r >= -5 ? CELL_SAVEDATA_ERROR_CBRESULT : CELL_SAVEDATA_ERROR_PARAM;
            break;
        }
        status = file_op(base, fset, fget, sd, sfo, modified, dir_name);
        if (status != CELL_OK) break;
    }
    if (status != CELL_OK) {
        log(Log::Warn, "%s(\"%s\"): failed with %08X; the save is unchanged", what, dir_name.c_str(), status);
        sd.discard();
        ctx.r[3] = status;
        return;
    }
    if (modified) {
        if (!sd.begin_write(false) || !sfo.save(sd.work / "PARAM.SFO") || !sd.commit()) {
            log(Log::Error, "%s(\"%s\"): could not write the save to %s", what, dir_name.c_str(), path_utf8(sd.dir).c_str());
            sd.discard();
            ctx.r[3] = CELL_SAVEDATA_ERROR_ACCESS_ERROR;
            return;
        }
        log(Log::Info, "%s(\"%s\"): saved to %s", what, dir_name.c_str(), path_utf8(sd.dir).c_str());
    }
    ctx.r[3] = CELL_OK;
}

// cellSaveData[User]AutoSave/AutoLoad(version, [userId,] dirName, errDialog, setBuf, funcStat, funcFile, container,
// userdata). The User forms (Killzone 2) shift every argument by one, so userdata is the ninth: in the caller's
// parameter save area (argument 8 at r1 + 0x30 + 8 * 8). One user: any user id is the current one.
void auto_op(PPUContext& ctx, u8* base, bool save, bool user = false) {
    const char* what = user ? (save ? "cellSaveDataUserAutoSave" : "cellSaveDataUserAutoLoad")
                            : (save ? "cellSaveDataAutoSave" : "cellSaveDataAutoLoad");
    const u32 o = user ? 1 : 0;
    u32 name_addr = u32(ctx.r[4 + o]), set_buf = u32(ctx.r[6 + o]), func_stat = u32(ctx.r[7 + o]), func_file = u32(ctx.r[8 + o]);
    const u32 userdata = user ? u32(read_be64(base + u32(ctx.r[1]) + 0x30 + 8 * 8)) : u32(ctx.r[10]);
    if (user && u32(ctx.r[4]) > 1) log(Log::Info, "%s: user id %u treated as the current user", what, u32(ctx.r[4]));
    std::string dir_name = name_addr ? guest_str(base, name_addr, 32) : std::string();
    if (!valid_dir_name(dir_name) || !set_buf || !func_stat || !func_file) {
        log(Log::Warn, "%s: bad parameters (dir \"%s\", setBuf %08X, funcStat %08X, funcFile %08X)", what, dir_name.c_str(),
            set_buf, func_stat, func_file);
        ctx.r[3] = CELL_SAVEDATA_ERROR_PARAM;
        return;
    }
    std::unique_lock<std::mutex> busy(g_busy, std::try_to_lock);
    if (!busy) { ctx.r[3] = CELL_SAVEDATA_ERROR_BUSY; return; }
    GuestStackScratch scratch(ctx);
    auto_body(ctx, base, what, dir_name, set_buf, func_stat, func_file, userdata, scratch);
}

void cellSaveDataAutoSave(PPUContext& ctx, u8* base) { auto_op(ctx, base, true); }
void cellSaveDataAutoLoad(PPUContext& ctx, u8* base) { auto_op(ctx, base, false); }
void cellSaveDataUserAutoSave(PPUContext& ctx, u8* base) { auto_op(ctx, base, true, true); }
void cellSaveDataUserAutoLoad(PPUContext& ctx, u8* base) { auto_op(ctx, base, false, true); }

// cellSaveData[User]ListAutoSave/Load: the game picks the save directory in its "fixed" callback
// from the list of existing saves whose names start with one of the prefixes of setList
// ('|'-separated); then the status and file phases run as for the Auto operations.
// CellSaveDataSetList {u32 sortType, u32 sortOrder, char* dirNamePrefix, reserved}
// CellSaveDataListGet {u32 dirNum, u32 dirListNum, CellSaveDataDirList* dirList, u8 reserved[64]}
// CellSaveDataDirList {char dirName[32], char listParam[8], u8 reserved[8]} (48 bytes)
// CellSaveDataFixedSet {char* dirName, CellSaveDataNewDataIcon* newIcon, u32 option}
constexpr u32 SETLIST_PREFIX = 8, LGET_DIR_NUM = 0, LGET_DIR_LIST_NUM = 4, LGET_DIR_LIST = 8, kListGetSize = 80, kDirListSize = 48,
              FSET_DIR_NAME = 0, kFixedSetSize = 12, SETBUF_DIR_LIST_MAX = 0;

// cellSaveDataFixedSave2 / FixedLoad2 (version, setList, setBuf, funcFixed, funcStat, funcFile, container, userdata;
// Dead Space Extraction): the same operation without the errDialog argument (fixed2: every argument one
// register earlier, userdata in r10).
void list_auto_op(PPUContext& ctx, u8* base, bool save, bool user, bool fixed2 = false) {
    const char* what = fixed2 ? (save ? "cellSaveDataFixedSave2" : "cellSaveDataFixedLoad2")
                     : user ? (save ? "cellSaveDataUserListAutoSave" : "cellSaveDataUserListAutoLoad")
                            : (save ? "cellSaveDataListAutoSave" : "cellSaveDataListAutoLoad");
    // (version, [userId,] errDialog, setList, setBuf, funcFixed, funcStat, funcFile, container, userdata):
    // the first eight arguments are in r3..r10 either way, the rest on the stack (unused here).
    const s32 o = fixed2 ? -1 : user ? 1 : 0;
    u32 set_list = u32(ctx.r[5 + o]), set_buf = u32(ctx.r[6 + o]), func_fixed = u32(ctx.r[7 + o]), func_stat = u32(ctx.r[8 + o]),
        func_file = u32(ctx.r[9 + o]);
    // 9th / 10th arguments (container, userdata) in the caller's parameter save area: argument n (0-based)
    // at r1 + 0x30 + 8 * n; userdata is argument 8 (List) or 9 (UserList).
    const u32 userdata = 8 + o < 8 ? u32(ctx.r[3 + 8 + o]) : u32(read_be64(base + u32(ctx.r[1]) + 0x30 + 8 * (8 + o)));
    if (user && u32(ctx.r[4]) > 1) log(Log::Info, "%s: user id %u treated as the current user", what, u32(ctx.r[4]));
    // funcStat / funcFile may be NULL when the fixed callback ends the operation itself: R3 lists
    // its saves for the main menu that way (0x00412DE0); refusing it hid "Continue" and the game
    // then re-created both save slots with fresh progress. Checked again before the status phase.
    if (!set_list || !set_buf || !func_fixed) {
        log(Log::Warn, "%s: bad parameters (setList %08X, setBuf %08X, funcFixed %08X, funcStat %08X, funcFile %08X)", what, set_list, set_buf,
            func_fixed, func_stat, func_file);
        ctx.r[3] = CELL_SAVEDATA_ERROR_PARAM;
        return;
    }
    std::unique_lock<std::mutex> busy(g_busy, std::try_to_lock);
    if (!busy) { ctx.r[3] = CELL_SAVEDATA_ERROR_BUSY; return; }

    // existing saves matching the prefixes
    std::vector<std::string> prefixes;
    {
        std::string all = guest_str(base, ld32(base, set_list + SETLIST_PREFIX), 256);
        for (size_t p = 0; p <= all.size();) {
            size_t q = all.find('|', p);
            prefixes.push_back(all.substr(p, q == std::string::npos ? std::string::npos : q - p));
            if (q == std::string::npos) break;
            p = q + 1;
        }
    }
    std::vector<std::pair<std::string, std::string>> dirs;  // dirName, listParam
    if (auto root = fs_writable_host_path(kSaveRoot)) {
        std::error_code ec;
        for (auto it = fs::directory_iterator(*root, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            if (!it->is_directory(ec)) continue;
            std::string name = it->path().filename().string();
            if (name.starts_with(".")) continue;
            bool match = false;
            for (auto& p : prefixes) if (name.starts_with(p)) match = true;
            if (!match) continue;
            Sfo sfo;
            if (!sfo.load(it->path() / "PARAM.SFO")) continue;
            dirs.emplace_back(name, sfo.str("SAVEDATA_LIST_PARAM"));
        }
        std::sort(dirs.begin(), dirs.end());
    }

    GuestStackScratch scratch(ctx);
    u32 result = scratch.alloc(kCbSize), lget = scratch.alloc(kListGetSize), fset = scratch.alloc(kFixedSetSize);
    st32(base, result + CB_USERDATA, userdata);
    u32 buf = ld32(base, set_buf + SETBUF_BUF), buf_size = ld32(base, set_buf + SETBUF_BUF_SIZE);
    u32 list_max = std::min(ld32(base, set_buf + SETBUF_DIR_LIST_MAX), buf ? buf_size / kDirListSize : 0u);
    u32 listed = 0;
    if (buf) std::memset(base + buf, 0, std::min(buf_size, list_max * kDirListSize));
    for (auto& [name, param] : dirs) {
        if (listed >= list_max) break;
        u32 e = buf + listed++ * kDirListSize;
        put_str(base, e, name, 32);
        put_str(base, e + 32, param, 8);
    }
    st32(base, lget + LGET_DIR_NUM, u32(dirs.size()));
    st32(base, lget + LGET_DIR_LIST_NUM, listed);
    st32(base, lget + LGET_DIR_LIST, buf);
    log(Log::Info, "%s: %zu save(s) match \"%s\" (setBuf: dirListMax %u, buf %08X+0x%X; funcFixed %08X, funcStat %08X, funcFile %08X)", what,
        dirs.size(), guest_str(base, ld32(base, set_list + SETLIST_PREFIX), 256).c_str(), ld32(base, set_buf + SETBUF_DIR_LIST_MAX), buf, buf_size,
        func_fixed, func_stat, func_file);
    call_guest_callback(ctx, func_fixed, {result, lget, fset});
    s32 r = s32(ld32(base, result + CB_RESULT));
    if (r == CBRESULT_OK_LAST || r == CBRESULT_OK_LAST_NOCONFIRM) {
        log(Log::Info, "%s: fixed callback finished the operation", what);
        ctx.r[3] = CELL_OK;
        return;
    }
    if (r != CBRESULT_OK_NEXT) {
        log_cb_error(base, result, "fixed", "", r);
        ctx.r[3] = r < 0 && r >= -5 ? CELL_SAVEDATA_ERROR_CBRESULT : CELL_SAVEDATA_ERROR_PARAM;
        return;
    }
    std::string dir_name = guest_str(base, ld32(base, fset + FSET_DIR_NAME), 32);
    if (!valid_dir_name(dir_name)) {
        log(Log::Warn, "%s: the fixed callback chose an invalid directory name \"%s\"", what, dir_name.c_str());
        ctx.r[3] = CELL_SAVEDATA_ERROR_PARAM;
        return;
    }
    log(Log::Info, "%s: fixed callback chose \"%s\"", what, dir_name.c_str());
    if (!func_stat || !func_file) {
        log(Log::Warn, "%s: bad parameters (funcStat %08X, funcFile %08X) after the fixed callback", what, func_stat, func_file);
        ctx.r[3] = CELL_SAVEDATA_ERROR_PARAM;
        return;
    }
    auto_body(ctx, base, what, dir_name, set_buf, func_stat, func_file, userdata, scratch);
}

void cellSaveDataListAutoSave(PPUContext& ctx, u8* base) { list_auto_op(ctx, base, true, false); }
void cellSaveDataListAutoLoad(PPUContext& ctx, u8* base) { list_auto_op(ctx, base, false, false); }
void cellSaveDataUserListAutoSave(PPUContext& ctx, u8* base) { list_auto_op(ctx, base, true, true); }
void cellSaveDataUserListAutoLoad(PPUContext& ctx, u8* base) { list_auto_op(ctx, base, false, true); }
void cellSaveDataFixedSave2(PPUContext& ctx, u8* base) { list_auto_op(ctx, base, true, false, true); }
void cellSaveDataFixedLoad2(PPUContext& ctx, u8* base) { list_auto_op(ctx, base, false, false, true); }

} // namespace

void register_cell_savedata() {
    const char* m = "cellSysutil";
    register_import(m, "cellSaveDataAutoSave", cellSaveDataAutoSave);
    register_import(m, "cellSaveDataAutoLoad", cellSaveDataAutoLoad);
    // The "2" forms (Heavenly Sword, SDK 1.80) take the same arguments, userdata in r10 included.
    register_import(m, "cellSaveDataAutoSave2", cellSaveDataAutoSave);
    register_import(m, "cellSaveDataAutoLoad2", cellSaveDataAutoLoad);
    register_import(m, "cellSaveDataUserAutoSave", cellSaveDataUserAutoSave);
    register_import(m, "cellSaveDataUserAutoLoad", cellSaveDataUserAutoLoad);
    register_import(m, "cellSaveDataListAutoSave", cellSaveDataListAutoSave);
    register_import(m, "cellSaveDataListAutoLoad", cellSaveDataListAutoLoad);
    register_import(m, "cellSaveDataUserListAutoSave", cellSaveDataUserListAutoSave);
    register_import(m, "cellSaveDataUserListAutoLoad", cellSaveDataUserListAutoLoad);
    register_import(m, "cellSaveDataFixedSave2", cellSaveDataFixedSave2);
    register_import(m, "cellSaveDataFixedLoad2", cellSaveDataFixedLoad2);
}

} // namespace rfom::hle

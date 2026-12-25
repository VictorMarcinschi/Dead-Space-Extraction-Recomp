// cellFs (sys_fs): the game's view of the console file system, mapped onto
// host folders. The disc (/dev_bdvd, /app_home) is the user's own extracted
// game folder and is read-only; console storage (/dev_hdd0, /dev_hdd1) lives
// in a writable user folder.
#include "modules.hpp"
#include <rfom/lv2.hpp>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace rfom::hle {

namespace {

using namespace lv2;
namespace fs = std::filesystem;

// Error codes we are not sure of are mapped to the closest certain one:
// not-a-directory -> EINVAL, read-only file system -> EPERM.
constexpr u32 CELL_FS_O_ACCMODE = 3, CELL_FS_O_CREAT = 0x40, CELL_FS_O_EXCL = 0x80, CELL_FS_O_TRUNC = 0x200,
              CELL_FS_O_APPEND = 0x400;
constexpr s32 CELL_FS_S_IFDIR = 0x4000, CELL_FS_S_IFREG = 0x8000;
constexpr u8 CELL_FS_TYPE_DIRECTORY = 1, CELL_FS_TYPE_REGULAR = 2;
constexpr u32 kDirentSize = 258;  // CellFsDirent: u8 type, u8 namlen, char name[256]

// Guest paths are UTF-8; C++20 spells UTF-8 strings as char8_t.
fs::path from_utf8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
std::string to_utf8(const fs::path& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

struct Mount {
    std::string guest;  // e.g. "/dev_bdvd"
    fs::path host;
    bool writable;
    // Read-only mounts: files directly in the mount root (not in subfolders) may be written to
    // this folder instead, and are read from it first. /app_home's checkpoint file quick.sav goes
    // to userdata/app_home; the game folder itself is never written.
    fs::path overlay = {};
};
std::vector<Mount> g_mounts;

std::mutex g_level_mutex;
std::string g_level_pack;  // the last level whose level_uncached.psarc was opened (cellFsOpen)

struct Resolved {
    fs::path host;
    bool writable;
};

// NPDRM data files (*.EDAT) are encrypted; on a PS3 the kernel decrypts them as the game reads. There
// are no keys here: the user decrypts the file with their own tool (RPCS3, as for EBOOT.BIN) and puts
// the result next to it as <name>.EDAT.dec (or <name>.unedat / <name>.EDAT.unedat); the game's opens,
// stats and reads of the EDAT then see that file. Without one the game gets the encrypted bytes and
// a warning is logged once per file (Dead Space Extraction compares VALID.EDAT's text at boot).
std::optional<fs::path> edat_plain(const fs::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    if (ext != ".edat") return std::nullopt;
    std::error_code ec;
    fs::path a = p; a += ".dec";
    fs::path b = p; b.replace_extension(".unedat");
    fs::path c = p; c += ".unedat";
    for (const fs::path& q : {a, b, c})
        if (fs::is_regular_file(q, ec)) return q;
    static std::mutex m;
    static std::set<fs::path> warned;
    std::lock_guard<std::mutex> lk(m);
    if (fs::exists(p, ec) && warned.insert(p).second)
        log(Log::Warn, "fs: %s is an encrypted NPDRM file and no decrypted copy (%s) is next to it: the game reads encrypted bytes",
            to_utf8(p).c_str(), to_utf8(a.filename()).c_str());
    return std::nullopt;
}

// Maps a guest path to a host path; nullopt if no mount matches.
std::optional<Resolved> resolve(const std::string& guest) {
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < guest.size()) {
        size_t j = guest.find('/', i);
        if (j == std::string::npos) j = guest.size();
        std::string c = guest.substr(i, j - i);
        if (c == "..") { if (!parts.empty()) parts.pop_back(); }
        else if (!c.empty() && c != ".") parts.push_back(c);
        i = j + 1;
    }
    if (parts.empty()) return std::nullopt;
    std::string norm;
    for (const auto& c : parts) norm += "/" + c;
    for (const auto& m : g_mounts) {
        // ".." was resolved above, so a path can never climb out of its mount. A mount is one component
        // ("/dev_bdvd") or, for an HDD game's own folder (PARAM.SFO CATEGORY "HG": Dead Space Extraction),
        // several ("/dev_hdd0/game/<TITLE_ID>" -> the read-only game folder). Such a mount is listed before
        // the device it lies on, and a path that does not exist in it falls through to the device, so
        // files the game creates in its own folder land in userdata.
        if (norm != m.guest && norm.compare(0, m.guest.size() + 1, m.guest + "/") != 0) continue;
        const size_t depth = size_t(std::count(m.guest.begin(), m.guest.end(), '/'));
        fs::path p = m.host;
        for (size_t k = depth; k < parts.size(); k++) p /= from_utf8(parts[k]);
        if (depth > 1) {
            std::error_code ec;
            if (!fs::exists(p, ec)) continue;
        }
        if (!m.overlay.empty() && parts.size() == depth + 1) {
            // overlay copy if there is one; else the mount's file, read-only if it exists
            std::error_code ec;
            fs::path o = m.overlay / from_utf8(parts[depth]);
            if (fs::exists(o, ec) || !fs::exists(p, ec)) return Resolved{o, true};
        }
        if (!m.writable) if (auto d = edat_plain(p)) return Resolved{*d, false};
        return Resolved{p, m.writable};
    }
    return std::nullopt;
}

std::string guest_str(u8* base, u32 addr) {
    if (!addr) return {};
    const char* s = reinterpret_cast<const char*>(base + addr);
    return std::string(s, strnlen(s, 1024));
}

// Read-only files served with other bytes (fs_add_overlay): guest path suffix, overlay.
std::mutex g_overlay_mutex;
std::vector<std::pair<std::string, std::shared_ptr<const FileOverlay>>> g_overlays;

std::shared_ptr<const FileOverlay> overlay_for(const std::string& guest, const fs::path& host) {
    std::lock_guard<std::mutex> lk(g_overlay_mutex);
    for (const auto& [suffix, ov] : g_overlays) {
        if (guest.size() < suffix.size() || guest.compare(guest.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        std::error_code ec;
        if (u64(fs::file_size(host, ec)) == ov->host_size && !ec) return ov;  // the file the overlay was made for
    }
    return nullptr;
}

struct OpenFile {
    std::FILE* f = nullptr;
    std::string guest;
    bool append = false;
    std::shared_ptr<const FileOverlay> ov;  // reads come from the overlay (position: `pos`)
    u64 pos = 0;
    std::mutex m;
    ~OpenFile() { if (f) std::fclose(f); }
};
struct OpenDir {
    std::vector<std::pair<std::string, bool>> entries;  // name, is_dir
    size_t next = 0;
};
std::mutex g_fd_mutex;
std::map<s32, std::shared_ptr<OpenFile>> g_files;
std::map<s32, std::shared_ptr<OpenDir>> g_dirs;
s32 g_next_fd = 3;

std::shared_ptr<OpenFile> file(s32 fd) {
    std::lock_guard<std::mutex> lk(g_fd_mutex);
    auto it = g_files.find(fd);
    return it == g_files.end() ? nullptr : it->second;
}

bool seek(std::FILE* f, s64 off, int whence) {
#ifdef _WIN32
    return _fseeki64(f, off, whence) == 0;
#else
    return fseeko(f, off, whence) == 0;
#endif
}
s64 tell(std::FILE* f) {
#ifdef _WIN32
    return _ftelli64(f);
#else
    return ftello(f);
#endif
}

// A read through a file's overlay at its position (the caller holds f.m).
u64 overlay_read(OpenFile& f, u8* dst, u64 n) {
    const FileOverlay& o = *f.ov;
    const u64 pos = f.pos, end = std::min(pos + n, o.size());
    if (pos >= end) return 0;
    if (pos < o.host_size) {
        const u64 hn = std::min(end, o.host_size) - pos;
        const u64 got = seek(f.f, s64(pos), SEEK_SET) ? u64(std::fread(dst, 1, size_t(hn), f.f)) : 0;
        for (const auto& [off, bytes] : o.patches) {
            const u64 a = std::max(pos, off), b = std::min(pos + got, off + bytes.size());
            if (a < b) std::memcpy(dst + (a - pos), bytes.data() + (a - off), size_t(b - a));
        }
        if (got < hn) { f.pos += got; return got; }
    }
    if (end > o.host_size) {
        const u64 from = std::max(pos, o.host_size);
        std::memcpy(dst + (from - pos), o.tail.data() + (from - o.host_size), size_t(end - from));
    }
    f.pos = end;
    return end - pos;
}

s64 to_unix(fs::file_time_type t) {
    using namespace std::chrono;
    auto sys = time_point_cast<seconds>(t - fs::file_time_type::clock::now() + system_clock::now());
    return sys.time_since_epoch().count();
}

// CellFsStat (52 bytes, 4-aligned): mode, uid, gid, atime, mtime, ctime, size, blksize
u32 write_stat(u8* base, u32 sb, const fs::path& p, bool writable) {
    std::error_code ec;
    auto st = fs::status(p, ec);
    if (ec || !fs::exists(st)) return CELL_ENOENT;
    bool dir = fs::is_directory(st);
    s32 mode = dir ? (CELL_FS_S_IFDIR | (writable ? 0777 : 0555)) : (CELL_FS_S_IFREG | (writable ? 0666 : 0444));
    u64 size = dir ? 0 : u64(fs::file_size(p, ec));
    s64 mtime = to_unix(fs::last_write_time(p, ec));
    st32(base, sb + 0, u32(mode));
    st32(base, sb + 4, 0);
    st32(base, sb + 8, 0);
    st64(base, sb + 12, u64(mtime));
    st64(base, sb + 20, u64(mtime));
    st64(base, sb + 28, u64(mtime));
    st64(base, sb + 36, size);
    st64(base, sb + 44, 4096);
    return CELL_OK;
}

// RFOM_SKIP_MOVIES=1: movie files (…/movies/….avi for FoM, ….bik for R2) look absent, so the
// game skips them.
bool skipped_movie(const std::string& path) {
    static const bool on = [] { const char* e = std::getenv("RFOM_SKIP_MOVIES"); return e && *e == '1'; }();
    if (!on || path.find("/movies/") == std::string::npos || path.size() < 4) return false;
    const std::string ext = path.substr(path.size() - 4);
    return ext == ".avi" || ext == ".bik";
}

// The level pack the game opened last (…/packed/levels/level<N>/…): N, -1 before the first.
std::atomic<s32> g_level{-1};
void note_level(const std::string& path) {
    // Dead Space Extraction: a level's data file DATA_DSE/M<nn>.MNC (the key layer's "a level is loaded")
    if (const size_t d = path.rfind("/DATA_DSE/M"); d != std::string::npos && path.size() > 4 && path.compare(path.size() - 4, 4, ".MNC") == 0) {
        std::lock_guard<std::mutex> lk(g_level_mutex);
        g_level_pack = path.substr(d + 10);
        return;
    }
    size_t p = path.find("/packed/levels/level");
    if (p == std::string::npos) return;
    s32 n = std::atoi(path.c_str() + p + 20);
    if (n > 0) g_level.store(n, std::memory_order_relaxed);
}

// RFOM_GAME_CONFIG="key=value;key=value" (Heavenly Sword, test runs): the game's boot config
// content_ps3/game.config is served from a copy in the user folder (/dev_hdd0/rfom/game.config) with
// those keys replaced, or appended when the disc's file does not set them. The parser knows developer
// keys the retail file leaves out (startlevel, startcheckpoint, straight_to_game, skip_level_select,
// skip_movies, disable_boot_splash_screens, invulnerability, ...: strings at 0x00F67400-0x00F67D00).
// The disc file is never changed.
std::optional<fs::path> game_config_overlay(const std::string& guest, const fs::path& disc_file) {
    static const char* e = std::getenv("RFOM_GAME_CONFIG");
    if (!e || !*e) return std::nullopt;
    const std::string suffix = "/content_ps3/game.config";
    if (guest.size() < suffix.size() || guest.compare(guest.size() - suffix.size(), suffix.size(), suffix) != 0) return std::nullopt;
    std::vector<std::pair<std::string, std::string>> over;
    for (std::string item; const char c : std::string(e) + ";") {
        if (c != ';') { item += c; continue; }
        if (auto eq = item.find('='); eq != std::string::npos) over.emplace_back(item.substr(0, eq), item.substr(eq + 1));
        item.clear();
    }
    std::ifstream in(disc_file, std::ios::binary);
    if (!in) return std::nullopt;
    std::string out, line;
    std::vector<bool> used(over.size(), false);
    while (std::getline(in, line)) {
        std::string key = line.substr(0, line.find_first_of(" \t=\r"));
        for (size_t k = 0; k < over.size(); k++)
            if (!key.empty() && key == over[k].first) {
                line = over[k].first + "\t= " + over[k].second;
                used[k] = true;
            }
        out += line + "\n";
    }
    out += "\n-- RFOM_GAME_CONFIG\n";
    for (size_t k = 0; k < over.size(); k++)
        if (!used[k]) out += over[k].first + "\t= " + over[k].second + "\n";
    auto host = fs_writable_host_path("/dev_hdd0/rfom/game.config");
    if (!host) return std::nullopt;
    std::error_code ec;
    fs::create_directories(host->parent_path(), ec);
    std::ofstream(*host, std::ios::binary | std::ios::trunc) << out;
    for (auto& [k, v] : over) log(Log::Info, "RFOM_GAME_CONFIG: %s = %s", k.c_str(), v.c_str());
    return host;
}

// cellFsOpen(path, flags, s32* fd, const void* arg, u64 size)
void cellFsOpen(PPUContext& ctx, u8* base) {
    std::string path = guest_str(base, u32(ctx.r[3]));
    note_level(path);
    u32 flags = u32(ctx.r[4]), pfd = u32(ctx.r[5]);
    if (!pfd || path.empty()) { ctx.r[3] = CELL_EFAULT; return; }
    auto r = resolve(path);
    auto fail = [&](u32 err, const char* why) {
        log(Log::Info, "cellFsOpen(\"%s\", 0x%X): %s", path.c_str(), flags, why);
        ctx.r[3] = err;
    };
    if (!r) return fail(CELL_ENOENT, "no such device");
    if (skipped_movie(path)) return fail(CELL_ENOENT, "movie skipped (RFOM_SKIP_MOVIES=1)");
    if ((flags & CELL_FS_O_ACCMODE) == 0)
        if (auto o = game_config_overlay(path, r->host)) r = Resolved{*o, false};
    u32 acc = flags & CELL_FS_O_ACCMODE;
    bool writing = acc != 0 || (flags & (CELL_FS_O_CREAT | CELL_FS_O_TRUNC | CELL_FS_O_APPEND));
    std::error_code ec;
    bool exists = fs::exists(r->host, ec);
    if (exists && fs::is_directory(r->host, ec)) return fail(CELL_EISDIR, "is a directory");
    if (writing && !r->writable) return fail(exists ? CELL_EPERM : CELL_ENOENT, "read-only device");
    if (!exists && !(flags & CELL_FS_O_CREAT)) return fail(CELL_ENOENT, "not found");
    if (exists && (flags & CELL_FS_O_CREAT) && (flags & CELL_FS_O_EXCL)) return fail(CELL_EEXIST, "exists");
    if (writing && !exists) fs::create_directories(r->host.parent_path(), ec);  // e.g. userdata/app_home
    const char* mode = acc == 0 && !writing ? "rb" : (exists && !(flags & CELL_FS_O_TRUNC)) ? "r+b" : "w+b";
    std::FILE* f = nullptr;
#ifdef _WIN32
    _wfopen_s(&f, r->host.wstring().c_str(), std::wstring(mode, mode + std::strlen(mode)).c_str());
#else
    f = std::fopen(r->host.c_str(), mode);
#endif
    if (!f) return fail(exists ? CELL_EIO : CELL_ENOENT, "host open failed");
    auto of = std::make_shared<OpenFile>();
    of->f = f;
    of->guest = path;
    of->append = (flags & CELL_FS_O_APPEND) != 0;
    if (!writing) of->ov = overlay_for(path, r->host);
    s32 fd;
    {
        std::lock_guard<std::mutex> lk(g_fd_mutex);
        fd = g_next_fd++;
        g_files[fd] = of;
    }
    st32(base, pfd, u32(fd));
    log(Log::Info, "cellFsOpen(\"%s\", 0x%X) -> fd %d (caller lr %08llX)%s", path.c_str(), flags, fd, (unsigned long long)ctx.lr,
        of->ov ? " (patched)" : "");
    // R2 opens a level's uncached pack when it loads that level ("lobby" = the front end)
    if (size_t at = path.find("/levels/"), end = path.rfind("/level_uncached.psarc");
        at != std::string::npos && end != std::string::npos && end > at + 8) {
        std::lock_guard<std::mutex> lk(g_level_mutex);
        g_level_pack = path.substr(at + 8, end - at - 8);
    }
    ctx.r[3] = CELL_OK;
}

void cellFsClose(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_fd_mutex);
    ctx.r[3] = g_files.erase(s32(ctx.r[3])) ? CELL_OK : CELL_EBADF;
}

// cellFsRead(fd, buf, u64 nbytes, u64* nread)
void cellFsRead(PPUContext& ctx, u8* base) {
    auto f = file(s32(ctx.r[3]));
    u32 buf = u32(ctx.r[4]), pnread = u32(ctx.r[6]);
    u64 n = ctx.r[5];
    if (!f) { ctx.r[3] = CELL_EBADF; return; }
    if (!buf && n) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(f->m);
    if (f->ov) {
        const u64 got = n ? overlay_read(*f, base + buf, n) : 0;
        if (pnread) st64(base, pnread, got);
        ctx.r[3] = CELL_OK;
        return;
    }
    size_t got = n ? std::fread(base + buf, 1, size_t(n), f->f) : 0;
    if (pnread) st64(base, pnread, got);
    ctx.r[3] = (got < n && std::ferror(f->f)) ? CELL_EIO : CELL_OK;
}

// cellFsWrite(fd, buf, u64 nbytes, u64* nwrite)
void cellFsWrite(PPUContext& ctx, u8* base) {
    auto f = file(s32(ctx.r[3]));
    u32 buf = u32(ctx.r[4]), pnwrite = u32(ctx.r[6]);
    u64 n = ctx.r[5];
    if (!f) { ctx.r[3] = CELL_EBADF; return; }
    if (!buf && n) { ctx.r[3] = CELL_EFAULT; return; }
    std::lock_guard<std::mutex> lk(f->m);
    if (f->append) seek(f->f, 0, SEEK_END);
    size_t put = n ? std::fwrite(base + buf, 1, size_t(n), f->f) : 0;
    std::fflush(f->f);
    if (pnwrite) st64(base, pnwrite, put);
    ctx.r[3] = put < n ? CELL_EIO : CELL_OK;
}

// cellFsLseek(fd, s64 offset, s32 whence, u64* pos)
void cellFsLseek(PPUContext& ctx, u8* base) {
    auto f = file(s32(ctx.r[3]));
    s64 off = s64(ctx.r[4]);
    u32 whence = u32(ctx.r[5]), ppos = u32(ctx.r[6]);
    if (!f) { ctx.r[3] = CELL_EBADF; return; }
    if (whence > 2) { ctx.r[3] = CELL_EINVAL; return; }
    std::lock_guard<std::mutex> lk(f->m);
    if (f->ov) {
        const s64 to = off + (whence == 0 ? 0 : whence == 1 ? s64(f->pos) : s64(f->ov->size()));
        if (to < 0) { ctx.r[3] = CELL_EINVAL; return; }
        f->pos = u64(to);
        if (ppos) st64(base, ppos, f->pos);
        ctx.r[3] = CELL_OK;
        return;
    }
    static const int kWhence[3] = {SEEK_SET, SEEK_CUR, SEEK_END};
    if (!seek(f->f, off, kWhence[whence])) { ctx.r[3] = CELL_EINVAL; return; }
    if (ppos) st64(base, ppos, u64(tell(f->f)));
    ctx.r[3] = CELL_OK;
}

void cellFsFstat(PPUContext& ctx, u8* base) {
    auto f = file(s32(ctx.r[3]));
    u32 sb = u32(ctx.r[4]);
    if (!f) { ctx.r[3] = CELL_EBADF; return; }
    if (!sb) { ctx.r[3] = CELL_EFAULT; return; }
    auto r = resolve(f->guest);
    ctx.r[3] = r ? write_stat(base, sb, r->host, r->writable) : CELL_EBADF;
    if (ctx.r[3] == CELL_OK && f->ov) st64(base, sb + 36, f->ov->size());
}

// cellFsFsync(fd): our writes go straight to the host file; flush its buffer.
void cellFsFsync(PPUContext& ctx, u8*) {
    auto f = file(s32(ctx.r[3]));
    if (!f) { ctx.r[3] = CELL_EBADF; return; }
    std::lock_guard<std::mutex> lk(f->m);
    if (f->f) std::fflush(f->f);
    ctx.r[3] = CELL_OK;
}

void cellFsStat(PPUContext& ctx, u8* base) {
    std::string path = guest_str(base, u32(ctx.r[3]));
    u32 sb = u32(ctx.r[4]);
    if (!sb || path.empty()) { ctx.r[3] = CELL_EFAULT; return; }
    auto r = resolve(path);
    ctx.r[3] = r && !skipped_movie(path) ? write_stat(base, sb, r->host, r->writable) : CELL_ENOENT;
    if (ctx.r[3] != CELL_OK) log(Log::Info, "cellFsStat(\"%s\"): not found", path.c_str());
    else if (r) if (auto ov = overlay_for(path, r->host)) st64(base, sb + 36, ov->size());
}

// cellFsOpendir(path, s32* fd)
void cellFsOpendir(PPUContext& ctx, u8* base) {
    std::string path = guest_str(base, u32(ctx.r[3]));
    u32 pfd = u32(ctx.r[4]);
    if (!pfd || path.empty()) { ctx.r[3] = CELL_EFAULT; return; }
    auto r = resolve(path);
    std::error_code ec;
    if (!r || !fs::exists(r->host, ec)) { log(Log::Info, "cellFsOpendir(\"%s\"): not found", path.c_str()); ctx.r[3] = CELL_ENOENT; return; }
    if (!fs::is_directory(r->host, ec)) { ctx.r[3] = CELL_EINVAL; return; }
    auto d = std::make_shared<OpenDir>();
    d->entries.push_back({".", true});
    d->entries.push_back({"..", true});
    for (auto& e : fs::directory_iterator(r->host, ec)) d->entries.push_back({to_utf8(e.path().filename()), e.is_directory(ec)});
    s32 fd;
    {
        std::lock_guard<std::mutex> lk(g_fd_mutex);
        fd = g_next_fd++;
        g_dirs[fd] = d;
    }
    st32(base, pfd, u32(fd));
    ctx.r[3] = CELL_OK;
}

// cellFsReaddir(fd, CellFsDirent*, u64* nread): nread is 0 at the end
void cellFsReaddir(PPUContext& ctx, u8* base) {
    s32 fd = s32(ctx.r[3]);
    u32 de = u32(ctx.r[4]), pnread = u32(ctx.r[5]);
    std::shared_ptr<OpenDir> d;
    {
        std::lock_guard<std::mutex> lk(g_fd_mutex);
        auto it = g_dirs.find(fd);
        if (it != g_dirs.end()) d = it->second;
    }
    if (!d) { ctx.r[3] = CELL_EBADF; return; }
    if (!de || !pnread) { ctx.r[3] = CELL_EFAULT; return; }
    if (d->next >= d->entries.size()) { st64(base, pnread, 0); ctx.r[3] = CELL_OK; return; }
    auto& [name, is_dir] = d->entries[d->next++];
    size_t len = std::min<size_t>(name.size(), 255);
    std::memset(base + de, 0, kDirentSize);
    st8(base, de, is_dir ? CELL_FS_TYPE_DIRECTORY : CELL_FS_TYPE_REGULAR);
    st8(base, de + 1, u8(len));
    std::memcpy(base + de + 2, name.data(), len);
    st64(base, pnread, kDirentSize);
    ctx.r[3] = CELL_OK;
}

void cellFsClosedir(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_fd_mutex);
    ctx.r[3] = g_dirs.erase(s32(ctx.r[3])) ? CELL_OK : CELL_EBADF;
}

// Mutating path operations: only on writable devices.
std::optional<Resolved> writable_path(PPUContext& ctx, u8* base, u32 addr, std::string* out = nullptr) {
    std::string path = guest_str(base, addr);
    if (out) *out = path;
    if (path.empty()) { ctx.r[3] = CELL_EFAULT; return std::nullopt; }
    auto r = resolve(path);
    if (!r) { ctx.r[3] = CELL_ENOENT; return std::nullopt; }
    if (!r->writable) { ctx.r[3] = CELL_EPERM; return std::nullopt; }
    return r;
}

void cellFsMkdir(PPUContext& ctx, u8* base) {
    std::string path;
    auto r = writable_path(ctx, base, u32(ctx.r[3]), &path);
    if (!r) return;
    std::error_code ec;
    if (fs::exists(r->host, ec)) { ctx.r[3] = CELL_EEXIST; return; }
    if (!fs::exists(r->host.parent_path(), ec)) { ctx.r[3] = CELL_ENOENT; return; }
    ctx.r[3] = fs::create_directory(r->host, ec) ? CELL_OK : CELL_EIO;
    log(Log::Info, "cellFsMkdir(\"%s\") -> %08llX", path.c_str(), (unsigned long long)ctx.r[3]);
}

void cellFsRename(PPUContext& ctx, u8* base) {
    u32 to_addr = u32(ctx.r[4]);
    auto from = writable_path(ctx, base, u32(ctx.r[3]));
    if (!from) return;
    auto to = writable_path(ctx, base, to_addr);
    if (!to) return;
    std::error_code ec;
    if (!fs::exists(from->host, ec)) { ctx.r[3] = CELL_ENOENT; return; }
    fs::rename(from->host, to->host, ec);
    ctx.r[3] = ec ? CELL_EIO : CELL_OK;
}

void cellFsUnlink(PPUContext& ctx, u8* base) {
    auto r = writable_path(ctx, base, u32(ctx.r[3]));
    if (!r) return;
    std::error_code ec;
    if (!fs::exists(r->host, ec)) { ctx.r[3] = CELL_ENOENT; return; }
    if (fs::is_directory(r->host, ec)) { ctx.r[3] = CELL_EISDIR; return; }
    ctx.r[3] = fs::remove(r->host, ec) ? CELL_OK : CELL_EIO;
}

// cellFsTruncate(path, u64 size): sets a file's length (Heavenly Sword).
void cellFsTruncate(PPUContext& ctx, u8* base) {
    auto r = writable_path(ctx, base, u32(ctx.r[3]));
    if (!r) return;
    std::error_code ec;
    if (!fs::exists(r->host, ec)) { ctx.r[3] = CELL_ENOENT; return; }
    if (fs::is_directory(r->host, ec)) { ctx.r[3] = CELL_EISDIR; return; }
    fs::resize_file(r->host, ctx.r[4], ec);
    ctx.r[3] = ec ? CELL_EIO : CELL_OK;
}

void cellFsRmdir(PPUContext& ctx, u8* base) {
    auto r = writable_path(ctx, base, u32(ctx.r[3]));
    if (!r) return;
    std::error_code ec;
    if (!fs::exists(r->host, ec)) { ctx.r[3] = CELL_ENOENT; return; }
    if (!fs::is_directory(r->host, ec)) { ctx.r[3] = CELL_EINVAL; return; }
    if (!fs::is_empty(r->host, ec)) { ctx.r[3] = CELL_EBUSY; return; }
    ctx.r[3] = fs::remove(r->host, ec) ? CELL_OK : CELL_EIO;
}

// cellFsGetFreeSize(path, u32* block_size, u64* block_count): the host disk's free space under the
// mapped path, in 4 KB blocks. R3's FIOS disables its /dev_hdd1 cache when this reports too little.
void cellFsGetFreeSize(PPUContext& ctx, u8* base) {
    std::string path = guest_str(base, u32(ctx.r[3]));
    u32 pbs = u32(ctx.r[4]), pbc = u32(ctx.r[5]);
    auto r = resolve(path);
    if (!pbs || !pbc) { ctx.r[3] = CELL_EFAULT; return; }
    if (!r) { ctx.r[3] = CELL_ENOENT; return; }
    std::error_code ec;
    fs::path p = r->host;
    while (!p.empty() && !fs::exists(p, ec)) p = p.parent_path();
    auto sp = fs::space(p.empty() ? fs::current_path(ec) : p, ec);
    u64 free_bytes = ec ? 0 : sp.available;
    st32(base, pbs, 4096);
    st64(base, pbc, free_bytes / 4096);
    log(Log::Info, "cellFsGetFreeSize(\"%s\"): %llu MB free", path.c_str(), (unsigned long long)(free_bytes >> 20));
    ctx.r[3] = CELL_OK;
}

// cellFsGetBlockSize(path, u64* sector_size, u64* block_size)
void cellFsGetBlockSize(PPUContext& ctx, u8* base) {
    std::string path = guest_str(base, u32(ctx.r[3]));
    u32 pss = u32(ctx.r[4]), pbs = u32(ctx.r[5]);
    if (!pss || !pbs) { ctx.r[3] = CELL_EFAULT; return; }
    if (!resolve(path)) { ctx.r[3] = CELL_ENOENT; return; }
    st64(base, pss, 512);
    st64(base, pbs, 4096);
    ctx.r[3] = CELL_OK;
}

} // namespace

std::string fs_last_level_pack() {
    std::lock_guard<std::mutex> lk(g_level_mutex);
    return g_level_pack;
}

// The game is an HDD game (PARAM.SFO CATEGORY "HG"), installed in /dev_hdd0/game/<TITLE_ID>, not a disc.
bool fs_hdd_game() { return sfo_string("CATEGORY") == "HG" && !sfo_string("TITLE_ID").empty(); }

// argv[0] of the booted program.
std::string fs_boot_path() {
    return fs_hdd_game() ? "/dev_hdd0/game/" + sfo_string("TITLE_ID") + "/USRDIR/EBOOT.BIN" : std::string("/app_home/EBOOT.BIN");
}

void fs_configure(const LaunchOptions& opts) {
    fs::path game = opts.game_root;
    if (game.empty()) {
        // <root>/PS3_GAME/USRDIR/EBOOT.elf
        game = fs::path(opts.elf_path).parent_path().parent_path().parent_path();
    }
    std::error_code ec;
    game = fs::absolute(game, ec);
    fs::path user = fs::absolute(opts.user_root.empty() ? fs::path("userdata") : fs::path(opts.user_root), ec);
    fs::create_directories(user / "dev_hdd0", ec);
    fs::create_directories(user / "dev_hdd1", ec);
    if (!fs::exists(game / "PS3_GAME", ec))
        log(Log::Warn, "game folder %s has no PS3_GAME directory; pass --game <extracted disc folder>", to_utf8(game).c_str());
    g_mounts = {
        {"/dev_bdvd", game, false},
        {"/app_home", game / "PS3_GAME" / "USRDIR", false, user / "app_home"},
        {"/dev_hdd0", user / "dev_hdd0", true},
        {"/dev_hdd1", user / "dev_hdd1", true},
    };
    // PC SETTINGS, and the patched main menu (front_end_menu.cpp: an overlay of global_cached.psarc)
    pc_settings_init(user);
    front_end_init(game, user);
    log(Log::Info, "fs: /dev_bdvd -> %s, /dev_hdd0 -> %s", to_utf8(game).c_str(), to_utf8(user / "dev_hdd0").c_str());
    if (sfo_load(game / "PS3_GAME" / "PARAM.SFO")) {
        log(Log::Info, "PARAM.SFO: %s (%s) version %s, parental level %u", sfo_string("TITLE_ID").c_str(),
            sfo_string("TITLE").c_str(), sfo_string("APP_VER").c_str(), sfo_int("PARENTAL_LEVEL"));
        // An HDD game (CATEGORY "HG": Dead Space Extraction, NPEB00347) runs from /dev_hdd0/game/<TITLE_ID>:
        // the user's game folder is mounted there, read-only, before the /dev_hdd0 device (see resolve()).
        if (fs_hdd_game()) {
            const std::string dir = "/dev_hdd0/game/" + sfo_string("TITLE_ID");
            g_mounts.insert(g_mounts.begin(), Mount{dir, game / "PS3_GAME", false});
            log(Log::Info, "fs: HDD game, %s -> %s", dir.c_str(), to_utf8(game / "PS3_GAME").c_str());
        }
        dse_file_overlay(game);
    } else
        log(Log::Warn, "could not read PS3_GAME/PARAM.SFO from the game folder");
}

s32 fs_current_level() { return g_level.load(std::memory_order_relaxed); }

bool fs_mkdirs(const std::string& guest_path) {
    auto r = resolve(guest_path);
    if (!r || !r->writable) return false;
    std::error_code ec;
    if (fs::is_directory(r->host, ec)) return true;
    fs::create_directories(r->host, ec);
    return false;
}

s64 fs_mtime_unix(const std::filesystem::path& host) {
    std::error_code ec;
    auto t = fs::last_write_time(host, ec);
    return ec ? 0 : to_unix(t);
}

std::optional<std::filesystem::path> fs_host_path(const std::string& guest_path) {
    auto r = resolve(guest_path);
    if (!r) return std::nullopt;
    return r->host;
}

std::optional<std::filesystem::path> fs_writable_host_path(const std::string& guest_path) {
    auto r = resolve(guest_path);
    if (!r || !r->writable) return std::nullopt;
    return r->host;
}

void fs_add_overlay(const std::string& suffix, std::shared_ptr<const FileOverlay> overlay) {
    std::lock_guard<std::mutex> lk(g_overlay_mutex);
    g_overlays.emplace_back(suffix, std::move(overlay));
}

void register_cell_fs() {
    const char* m = "sys_fs";
    // R2 also issues the file-system syscalls directly (sys_fs_stat / sys_fs_fstat on its cache files;
    // sys_fs_open from its statically linked libc open(): path, flags, fd*, mode, arg, size — the first
    // three as cellFsOpen, mode ignored).
    // The other sys_fs syscalls take the cellFs arguments too (the libc read / close after a
    // failed open leaked a host FILE* per retry until the CRT's 512-stream limit).
    lv2::register_syscall(801, "sys_fs_open", cellFsOpen);
    lv2::register_syscall(802, "sys_fs_read", cellFsRead);
    lv2::register_syscall(803, "sys_fs_write", cellFsWrite);
    lv2::register_syscall(804, "sys_fs_close", cellFsClose);
    lv2::register_syscall(805, "sys_fs_opendir", cellFsOpendir);
    lv2::register_syscall(806, "sys_fs_readdir", cellFsReaddir);
    lv2::register_syscall(807, "sys_fs_closedir", cellFsClosedir);
    lv2::register_syscall(808, "sys_fs_stat", cellFsStat);
    lv2::register_syscall(809, "sys_fs_fstat", cellFsFstat);
    lv2::register_syscall(811, "sys_fs_mkdir", cellFsMkdir);
    lv2::register_syscall(812, "sys_fs_rename", cellFsRename);
    lv2::register_syscall(813, "sys_fs_rmdir", cellFsRmdir);
    lv2::register_syscall(814, "sys_fs_unlink", cellFsUnlink);
    lv2::register_syscall(818, "sys_fs_lseek", cellFsLseek);
    register_import(m, "cellFsFsync", cellFsFsync);
    register_import(m, "cellFsOpen", cellFsOpen);
    register_import(m, "cellFsClose", cellFsClose);
    register_import(m, "cellFsRead", cellFsRead);
    register_import(m, "cellFsWrite", cellFsWrite);
    register_import(m, "cellFsLseek", cellFsLseek);
    register_import(m, "cellFsFstat", cellFsFstat);
    register_import(m, "cellFsStat", cellFsStat);
    register_import(m, "cellFsOpendir", cellFsOpendir);
    register_import(m, "cellFsReaddir", cellFsReaddir);
    register_import(m, "cellFsClosedir", cellFsClosedir);
    register_import(m, "cellFsMkdir", cellFsMkdir);
    register_import(m, "cellFsRename", cellFsRename);
    register_import(m, "cellFsUnlink", cellFsUnlink);
    register_import(m, "cellFsTruncate", cellFsTruncate);
    register_import(m, "cellFsRmdir", cellFsRmdir);
    register_import(m, "cellFsGetFreeSize", cellFsGetFreeSize);
    register_import(m, "cellFsGetBlockSize", cellFsGetBlockSize);
}

} // namespace rfom::hle

// Finds the game in what the player picked and makes the copy the build reads.
//
// Dead Space Extraction came as an install package on the Dead Space 2 Limited Edition disc (BLES01040,
// PS3_GAME\PKGDIR\PKG00\INSTALL.PKG); installed, it is the hard-disk game NPEB00347. The player can pick the disc's
// folder, its image or the installed game. What is encrypted there (the package, EBOOT.BIN) is decrypted by the
// player's RPCS3, never here: this program holds no console keys. What is already decrypted is used as it is.
#include "dse_source.hpp"

#include <atomic>
#include <memory>
#include <optional>

#include "../tools/discdec/src/disc.hpp"

namespace {

// The installed game, without EBOOT.elf: RPCS3 may end with an error although it unpacked everything, so the
// result is what counts.
constexpr unsigned long long kGameFiles = 45, kGameBytes = 3696848588ull;

// The RPCS3 build the setup downloads: tested with it, checked by its hash.
constexpr wchar_t kRpcs3Archive[] = L"rpcs3-v0.0.43-20375-0dec46b1_win64_msvc.7z";
constexpr wchar_t kRpcs3Url[] = L"https://github.com/RPCS3/rpcs3-binaries-win/releases/download/"
                                L"build-0dec46b12e856756ba04271207a99a1de2208720/rpcs3-v0.0.43-20375-0dec46b1_win64_msvc.7z";
constexpr char kRpcs3Sha256[] = "9cb45e282a968e17e490d92b649e556cab7ae89a9feb648ab7e134aac173f5eb";

constexpr char kOtherVersion[] = "The game's program is not the one of NPEB00347 version 01.00, which this needs.";
constexpr char kNoPackage[] = "That is Dead Space 2 without Dead Space Extraction. The game is on the Limited Edition disc "
                              "(BLES01040), as PS3_GAME\\PKGDIR\\PKG00\\INSTALL.PKG.";

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower(u8(c)));
    return s;
}

// A PS3 package names its content at 0x30: EP0006-NPEB00347_00-...
bool is_package(const u8* p, size_t n) {
    return n >= 0x60 && std::memcmp(p, "\x7FPKG", 4) == 0 && std::memcmp(p + 0x37, kTitleId, 9) == 0;
}

bool is_package(const fs::path& p) {
    u8 head[0x60] = {};
    std::ifstream in(p, std::ios::binary);
    in.read(reinterpret_cast<char*>(head), sizeof head);
    return is_package(head, size_t(in.gcount()));
}

bool has_title(const fs::path& sfo) { return read_text(sfo).find(kTitleId) != std::string::npos; }

bool is_game_folder(const fs::path& p) {
    std::error_code ec;
    return fs::exists(p / "PARAM.SFO", ec) && fs::is_directory(p / "USRDIR", ec);
}

fs::path package_in(const fs::path& ps3_game) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(ps3_game / "PKGDIR", ec))
        if (is_package(e.path() / "INSTALL.PKG")) return e.path() / "INSTALL.PKG";
    return {};
}

// ---- disc images ----

struct Image {
    FileSource file;
    Disc disc;
    Iso iso;
    explicit Image(const fs::path& p) : file(p), disc(file), iso(disc) {}
};

// Looks for the game. `listed`: its files are named in the image, readable or not.
bool find_in_image(Image& im, Source& s, bool& listed) {
    std::vector<u8> head;
    listed = false;
    for (const Entry& e : im.iso.entries()) {
        const std::string p = lower(e.path);
        if (e.dir || p.rfind("ps3_game/pkgdir/", 0) != 0 || !p.ends_with("/install.pkg")) continue;
        listed = true;
        if (!read_file(im.disc, e, 0x60, head) || !is_package(head.data(), head.size())) continue;
        s.kind = Source::kImagePackage;
        s.inner = e.path;
        s.bytes = e.size();
        return true;
    }
    for (const char* dir : {"", "PS3_GAME/"}) {
        const Entry* sfo = im.iso.find(std::string(dir) + "PARAM.SFO");
        if (!sfo || !read_file(im.disc, *sfo, 1 << 20, head)) continue;
        if (std::string(head.begin(), head.end()).find(kTitleId) == std::string::npos) continue;
        listed = true;
        const Entry* bin = im.iso.find(std::string(dir) + "USRDIR/EBOOT.BIN");
        const Entry* elf = im.iso.find(std::string(dir) + "USRDIR/EBOOT.elf");
        if (!bin && !elf) continue;
        std::vector<u8> program;
        bool good = false;
        for (const Entry* e : {elf, bin}) {
            if (!e || !read_file(im.disc, *e, 64ull << 20, program) || program.size() < 4) continue;
            good |= std::memcmp(program.data(), "SCE\0", 4) == 0 || std::memcmp(program.data(), "\x7F" "ELF", 4) == 0;
            Sha1 h;
            h.add(program.data(), program.size());
            s.has_program |= hex(h.raw()) == kEbootSha1;
        }
        if (!good) continue;
        s.kind = Source::kImageFolder;
        s.inner = dir;
        s.bytes = 0;
        for (const Entry& e : im.iso.entries())
            if (!e.dir && lower(e.path).rfind(lower(dir), 0) == 0) s.bytes += e.size();
        return true;
    }
    return false;
}

int identify_image(const fs::path& image, Source& s) {
    s.path = image;
    std::string err;
    bool listed = false, readable = false;
    {
        Image im(image);
        if (!im.file.ok()) return wrong_game("The file can't be opened.");
        readable = im.iso.init(err);
        if (readable && find_in_image(im, s, listed)) return kOk;
        // The file list of a retail disc is not encrypted: another game is known without a key.
        if (readable && !listed) {
            const Entry* sfo = im.iso.find("PS3_GAME/PARAM.SFO");
            std::vector<u8> data;
            if (sfo) read_file(im.disc, *sfo, 1 << 20, data);
            return wrong_game(std::string(data.begin(), data.end()).find("BLES01040") != std::string::npos
                                  ? kNoPackage
                                  : "That image does not hold the game. This needs the Dead Space 2 Limited Edition disc (BLES01040).");
        }
    }
    // On the BLES01040 disc the package lies outside the encrypted regions, so an undecrypted image will do.
    if (readable) return wrong_game("The game in this image is encrypted or damaged. Decrypt the image with your disc key and choose it again.");
    return wrong_game("That is not an image of a PS3 disc.");
}

std::unique_ptr<Image> open_image(const Source& s, std::string& err) {
    auto im = std::make_unique<Image>(s.path);
    return im->iso.init(err) ? std::move(im) : nullptr;
}

// ---- progress and checks ----

struct Bar {
    double from, to;
    const char* text;
    unsigned long long total, done = 0;
    int shown = -1;
    void add(unsigned long long n) { set(done + n); }
    void set(unsigned long long at) {
        done = at;
        const double part = total ? std::min(1.0, double(done) / double(total)) : 1.0;
        if (int(part * 50) == shown) return;
        shown = int(part * 50);
        progress(from + (to - from) * part, text);
    }
};

// A package ends with the SHA-1 of everything before its last 32 bytes.
struct PackageCheck {
    unsigned long long left;  // bytes still to hash
    Sha1 sha;
    std::string tail;
    explicit PackageCheck(unsigned long long size) : left(size - 32) {}
    void add(const u8* p, size_t n) {
        const size_t h = size_t(std::min<unsigned long long>(n, left));
        sha.add(p, h);
        left -= h;
        tail.append(reinterpret_cast<const char*>(p) + h, n - h);
    }
    bool ok() { return left == 0 && tail.size() == 32 && sha.raw() == tail.substr(0, 20); }
};

void folder_size(const fs::path& dir, unsigned long long& files, unsigned long long& bytes) {
    files = bytes = 0;
    std::error_code ec, size_ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(size_ec) || lower(utf8(it->path().filename().wstring())) == "eboot.elf") continue;
        const auto n = fs::file_size(it->path(), size_ec);  // asks the file: a listing lags behind a writer
        if (size_ec) continue;
        files++;
        bytes += n;
    }
}

// ---- RPCS3 ----

// Runs a private copy of the program files with an own, empty hard disk: the player's RPCS3 may be running, and
// its games and settings are not ours to change.
class Rpcs3 {
public:
    Rpcs3(const fs::path& from, const fs::path& to) : from_(from), dir_(to) {}

    const fs::path& dir() const { return dir_; }

    // `at_work`: called while it runs, returns a number that changes as long as it gets on.
    bool run(std::vector<std::wstring> args, int patience_s, const std::function<unsigned long long()>& at_work = nullptr) {
        if (!copy()) return false;
        args.insert(args.begin(), {(dir_ / "rpcs3.exe").wstring(), L"--headless"});
        unsigned long long last = 0;
        ULONGLONG since = GetTickCount64(), looked = 0;
        const int rc = run_lines(args, dir_, {}, nullptr, [&] {
            const ULONGLONG now = GetTickCount64();
            if (at_work && now - looked > 1000) {
                looked = now;
                if (const auto v = at_work(); v != last) { last = v; since = now; }
            }
            if (now - since < ULONGLONG(patience_s) * 1000) return true;
            log_line("RPCS3 got no further and was stopped");
            return false;
        });
        if (rc == -1) say("RPCS3 did not start (Windows error " + std::to_string(GetLastError()) + ").");
        return rc != -1;
    }

    // The end of its own log, for ours.
    void log_tail() const {
        for (const fs::path& p : {dir_ / "log" / "RPCS3.log", dir_ / "RPCS3.log"}) {
            const std::string t = read_text(p);
            if (!t.empty()) { log_line("RPCS3.log ends with:\n" + t.substr(t.size() > 6000 ? t.size() - 6000 : 0)); return; }
        }
    }

private:
    bool copy() {
        std::error_code ec;
        if (fs::exists(dir_ / "rpcs3.exe", ec)) return true;
        fs::create_directories(dir_, ec);
        for (const auto& e : fs::directory_iterator(from_, ec)) {
            const std::string name = lower(utf8(e.path().filename().wstring()));
            std::error_code one;
            if (name.ends_with(".dll")) fs::copy_file(e.path(), dir_ / e.path().filename(), one);
            else if (name == "qt6") fs::copy(e.path(), dir_ / "qt6", fs::copy_options::recursive, one);
            if (one) ec = one;
        }
        if (!ec) fs::copy_file(from_ / "rpcs3.exe", dir_ / "rpcs3.exe", ec);  // last: marks the copy as whole
        if (ec) say("Could not copy RPCS3 from " + utf8(from_.wstring()) + ".");
        return !ec;
    }

    fs::path from_, dir_;
};

std::string sha256_hex(const fs::path& p) {
    std::string data = read_text(p), h(32, '\0');
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(data.data()), ULONG(data.size()),
                   reinterpret_cast<PUCHAR>(h.data()), 32) != 0) return {};
    return hex(h);
}

int download_rpcs3(const fs::path& data, const fs::path& dir) {
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::error_code ec;
    const fs::path tmp = data / "rpcs3.new", archive = data / kRpcs3Archive;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    if (sha256_hex(archive) != kRpcs3Sha256) {  // else: the player put it there
        progress(0.012, "Downloading RPCS3 (37 MB)");
        const int rc = run_lines({(fs::path(sys) / "curl.exe").wstring(), L"--fail", L"--location", L"--proto", L"=https",
                                  L"--silent", L"--show-error", L"--retry", L"2", L"--connect-timeout", L"30", L"--speed-limit",
                                  L"1000", L"--speed-time", L"60", L"--output", archive.wstring(), kRpcs3Url}, data, {}, nullptr);
        if (rc != 0 || sha256_hex(archive) != kRpcs3Sha256) {
            fs::remove(archive, ec);
            fs::remove_all(tmp, ec);
            return wrong_input("rpcs3", rc != 0 ? "RPCS3 could not be downloaded. Check the internet connection, or get it from rpcs3.net and choose it."
                                                : "The downloaded RPCS3 is not the expected file and was deleted. Get it from rpcs3.net and choose it.");
        }
    }
    progress(0.016, "Unpacking RPCS3");
    const int rc = run_lines({(fs::path(sys) / "tar.exe").wstring(), L"-xf", L"..\\" + std::wstring(kRpcs3Archive)}, tmp, {}, nullptr);
    if (rc != 0 || !fs::exists(tmp / "rpcs3.exe", ec)) {
        fs::remove_all(tmp, ec);
        return wrong_input("rpcs3", "This Windows can't unpack RPCS3's archive. Unpack " + utf8(archive.wstring()) + " yourself (7-Zip) and choose its folder.");
    }
    fs::remove_all(dir, ec);
    fs::rename(tmp, dir, ec);
    if (ec) { say("Could not write " + utf8(dir.wstring()) + "."); return kFailed; }
    fs::remove(archive, ec);
    return kOk;
}

// ---- the program ----

// EBOOT.elf in `folder`: there already, a decrypted EBOOT.BIN under its own name, or decrypted by RPCS3.
int make_program(const fs::path& folder, const fs::path& work, const fs::path& rpcs3) {
    const fs::path usrdir = folder / "USRDIR", elf = usrdir / "EBOOT.elf", bin = usrdir / "EBOOT.BIN";
    if (program_ok(elf)) return kOk;
    std::error_code ec;
    const fs::path made = work / "program" / "EBOOT.elf";
    fs::create_directories(made.parent_path(), ec);
    if (program_ok(bin)) fs::copy_file(bin, made, fs::copy_options::overwrite_existing, ec);
    else {
        progress(0.098, "Decrypting the game's program with RPCS3");
        const fs::path in = made.parent_path() / "EBOOT.BIN";
        fs::copy_file(bin, in, fs::copy_options::overwrite_existing, ec);
        Rpcs3 r(rpcs3, work / "rpcs3");
        if (ec || !r.run({L"--decrypt", in.wstring()}, 60)) return kFailed;
        if (!fs::exists(made, ec)) {
            r.log_tail();
            return wrong_input("rpcs3", "RPCS3 could not decrypt EBOOT.BIN. Choose another version of RPCS3, or let the setup download one.");
        }
    }
    if (!program_ok(made)) return wrong_game(kOtherVersion);
    if (!MoveFileExW(made.c_str(), elf.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        say("Could not write " + utf8(elf.wstring()) + ".");
        return kFailed;
    }
    return kOk;
}

// ---- making the copy ----

struct CopyItem { fs::path from, to; unsigned long long size; };

// The files of `src` that `dst` does not have yet with the same size and time.
std::vector<CopyItem> files_to_copy(const fs::path& src, const fs::path& dst) {
    std::vector<CopyItem> v;
    std::error_code ec;
    if (fs::equivalent(src, dst, ec)) return v;
    const bool program = program_ok(src / "USRDIR" / "EBOOT.elf");
    for (const auto& e : fs::recursive_directory_iterator(src)) {
        if (!e.is_regular_file()) continue;
        const fs::path rel = fs::relative(e.path(), src), to = dst / rel;
        if (!program && lower(utf8(rel.wstring())) == "usrdir\\eboot.elf") continue;  // made from EBOOT.BIN instead
        if (fs::exists(to, ec) && fs::file_size(to, ec) == e.file_size() && fs::last_write_time(to, ec) == e.last_write_time()) continue;
        v.push_back({e.path(), to, e.file_size()});
    }
    return v;
}

struct CopyState { Bar bar; unsigned long long before; };

DWORD CALLBACK copy_progress(LARGE_INTEGER, LARGE_INTEGER done, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE, LPVOID p) {
    auto* s = static_cast<CopyState*>(p);
    s->bar.set(s->before + done.QuadPart);
    return PROGRESS_CONTINUE;
}

bool copy_all(const std::vector<CopyItem>& items) {
    CopyState st{{0.02, 0.095, "Copying your game files", 0}, 0};
    for (const auto& i : items) st.bar.total += i.size;
    std::error_code ec;
    for (const auto& i : items) {
        fs::create_directories(i.to.parent_path(), ec);
        const fs::path part = i.to.wstring() + L".part";  // never a half file under the real name
        SetFileAttributesW(i.to.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!CopyFileExW(i.from.c_str(), part.c_str(), copy_progress, &st, nullptr, 0)) {
            say("Could not copy " + utf8(i.from.wstring()) + " (Windows error " + std::to_string(GetLastError()) + ").");
            return false;
        }
        SetFileAttributesW(part.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!MoveFileExW(part.c_str(), i.to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            say("Could not write " + utf8(i.to.wstring()) + ".");
            return false;
        }
        st.before += i.size;
    }
    return true;
}

int extract_from_image(const Source& s, const fs::path& to, PackageCheck* check) {
    std::string err;
    const auto im = open_image(s, err);
    if (!im) { say("Could not read the disc image: " + err + "."); return kFailed; }
    Bar bar{0.02, check ? 0.055 : 0.095, "Reading the disc image", s.bytes};
    for (const Entry& e : im->iso.entries()) {
        fs::path out = to;
        if (check) {
            if (e.path != s.inner) continue;
        } else {
            if (e.path.rfind(s.inner, 0) != 0 || e.path.size() == s.inner.size()) continue;
            const std::string rel = e.path.substr(s.inner.size());
            if (!safe_path(rel)) { say("The disc image holds a file name that can't be used."); return kFailed; }
            out = to / wide(rel);
        }
        std::error_code ec;
        fs::create_directories(e.dir ? out : out.parent_path(), ec);
        if (e.dir) continue;
        if (!extract_file(im->disc, e, out, err, [&](const u8* p, size_t n) { if (check) check->add(p, n); bar.add(n); })) {
            say("Could not copy " + e.path + " out of the disc image: " + err + ".");
            return kFailed;
        }
    }
    return kOk;
}

int unpack_package(const fs::path& package, const fs::path& work, const fs::path& rpcs3, fs::path& unpacked) {
    Rpcs3 r(rpcs3, work / "rpcs3");
    unpacked = r.dir() / "dev_hdd0" / "game" / kTitleId;
    Bar bar{0.06, 0.095, "Unpacking the game with RPCS3", kGameBytes};
    bar.set(0);
    unsigned long long files, bytes;
    if (!r.run({L"--installpkg", package.wstring()}, 300, [&] {
            folder_size(unpacked, files, bytes);
            bar.set(bytes);
            return bytes + files;
        })) return kFailed;
    folder_size(unpacked, files, bytes);
    log_line("unpacked: " + std::to_string(files) + " files, " + std::to_string(bytes) + " bytes");
    if (files != kGameFiles || bytes != kGameBytes) {
        r.log_tail();
        return wrong_input("rpcs3", "RPCS3 did not unpack the whole game. Choose another version of RPCS3, or let the setup download one.");
    }
    return kOk;
}

void write_copied(const fs::path& game_dir) {
    std::string list = std::string(kTitleId) + "\n";
    const fs::path copy = game_dir / "PS3_GAME";
    for (const auto& e : fs::recursive_directory_iterator(copy))
        if (e.is_regular_file()) list += std::to_string(e.file_size()) + " " + utf8(fs::relative(e.path(), copy).wstring()) + "\n";
    std::ofstream(game_dir / "copied.txt", std::ios::binary) << list;
}

}  // namespace

bool program_ok(const fs::path& elf) {
    std::error_code ec;
    return fs::is_regular_file(elf, ec) && fs::file_size(elf, ec) < (64ull << 20) && sha1_hex(elf) == kEbootSha1;
}

int identify(const Answers& a, Source& s) {
    std::error_code ec;
    if (fs::is_regular_file(a.game, ec)) return identify_image(a.game, s);
    if (!fs::is_directory(a.game, ec)) return wrong_game("There is nothing at " + utf8(a.game.wstring()) + ".");

    // The folder picked, its PS3_GAME, the parent of a picked USRDIR or PKGDIR, and the same one level down (an
    // unpacked archive often holds one folder more).
    std::vector<fs::path> places = {a.game, a.game / "PS3_GAME", a.game.parent_path()};
    for (const auto& e : fs::directory_iterator(a.game, fs::directory_options::skip_permission_denied, ec))
        if (e.is_directory(ec)) { places.push_back(e.path()); places.push_back(e.path() / "PS3_GAME"); }
    bool dead_space_2 = false, other = false;
    for (const fs::path& p : places) {
        if (!is_game_folder(p)) continue;
        if (has_title(p / "PARAM.SFO")) {
            s.kind = Source::kFolder;
            s.path = p;
            const fs::path elf = p / "USRDIR" / "EBOOT.elf", bin = p / "USRDIR" / "EBOOT.BIN";
            s.has_program = program_ok(elf) || program_ok(bin);
            if (s.has_program || fs::exists(bin, ec)) return kOk;
            return wrong_game(fs::exists(elf, ec) ? kOtherVersion : "USRDIR has no EBOOT.BIN. Copy the whole game folder again.");
        }
        if (const fs::path pkg = package_in(p); !pkg.empty()) {
            s.kind = Source::kPackage;
            s.path = pkg;
            s.bytes = fs::file_size(pkg, ec);
            return kOk;
        }
        (read_text(p / "PARAM.SFO").find("BLES01040") != std::string::npos ? dead_space_2 : other) = true;
    }
    if (dead_space_2) return wrong_game(kNoPackage);
    if (other) return wrong_game("That is another game. This needs Dead Space Extraction (NPEB00347) or the Dead Space 2 Limited Edition disc (BLES01040).");
    return wrong_game("That folder has no PARAM.SFO and USRDIR in it. Choose the disc's folder (with PS3_GAME) or the game's own (NPEB00347).");
}

unsigned long long space_needed(const Source& s, const fs::path& copy) {
    constexpr unsigned long long kRpcs3 = 200ull << 20;
    switch (s.kind) {
    case Source::kPackage: return kGameBytes + kRpcs3;
    case Source::kImagePackage: return s.bytes + kGameBytes + kRpcs3;
    case Source::kImageFolder: return s.bytes + kRpcs3;
    case Source::kFolder: break;
    }
    unsigned long long n = 0;
    for (const auto& i : files_to_copy(s.path, copy)) n += i.size;
    return n + (s.has_program || program_ok(copy / "USRDIR" / "EBOOT.elf") ? 0 : kRpcs3);
}

bool copy_complete(const fs::path& game_dir) {
    std::error_code ec;
    if (!fs::exists(game_dir / "copied.txt", ec) || !program_ok(game_dir / "PS3_GAME" / "USRDIR" / "EBOOT.elf")) return false;
    std::istringstream in(read_text(game_dir / "copied.txt"));
    std::string line;
    std::getline(in, line);  // the title ID; releases up to 0.1.3 wrote only that
    while (std::getline(in, line)) {
        const size_t sp = line.find(' ');
        if (sp == std::string::npos) continue;
        const auto n = fs::file_size(game_dir / "PS3_GAME" / wide(line.substr(sp + 1)), ec);
        if (ec || std::to_string(n) != line.substr(0, sp)) return false;
    }
    return true;
}

int find_rpcs3(const Answers& a, const fs::path& data, fs::path& dir) {
    std::error_code ec;
    if (!a.rpcs3.empty()) {
        dir = fs::is_directory(a.rpcs3, ec) ? a.rpcs3 : a.rpcs3.parent_path();
        if (fs::exists(dir / "rpcs3.exe", ec)) return kOk;
        return wrong_input("rpcs3", "There is no rpcs3.exe there. Choose the rpcs3.exe of your RPCS3.");
    }
    dir = data / "rpcs3";
    if (fs::exists(dir / "rpcs3.exe", ec)) return kOk;
    if (a.get_rpcs3) return download_rpcs3(data, dir);
    return wrong_input("rpcs3", "This copy of the game is encrypted, and the free program RPCS3 decrypts it. Choose your rpcs3.exe, or let the setup download RPCS3.");
}

int make_copy(const Source& s, const fs::path& game_dir, const fs::path& work, const fs::path& rpcs3) {
    std::error_code ec;
    const fs::path copy = game_dir / "PS3_GAME", package = work / "INSTALL.PKG";
    if (s.kind == Source::kFolder) {
        fs::remove(game_dir / "copied.txt", ec);
        if (!copy_all(files_to_copy(s.path, copy))) return kFailed;
        if (const int rc = make_program(copy, work, rpcs3)) return rc;
        write_copied(game_dir);
        return kOk;
    }

    fs::create_directories(work, ec);
    fs::path made = work / "unpacked";
    if (s.kind == Source::kImageFolder) {
        if (const int rc = extract_from_image(s, made, nullptr)) return rc;
    } else {
        if (s.bytes < 64) return wrong_game("INSTALL.PKG is damaged.");
        PackageCheck check(s.bytes);
        if (s.kind == Source::kImagePackage) {
            if (const int rc = extract_from_image(s, package, &check)) return rc;
        } else {
            Bar bar{0.02, 0.055, "Checking the game's package", s.bytes};
            std::ifstream in(s.path, std::ios::binary);
            std::vector<char> buf(4 << 20);
            while (in.read(buf.data(), std::streamsize(buf.size())), in.gcount() > 0) {
                check.add(reinterpret_cast<const u8*>(buf.data()), size_t(in.gcount()));
                bar.add(size_t(in.gcount()));
            }
        }
        if (!check.ok()) return wrong_game("INSTALL.PKG is damaged: its checksum does not match. Dump the disc again.");
        if (const int rc = unpack_package(s.kind == Source::kPackage ? s.path : package, work, rpcs3, made)) return rc;
        fs::remove(package, ec);
    }
    if (const int rc = make_program(made, work, rpcs3)) return rc;

    // The old copy goes only now that the new one is whole.
    fs::create_directories(game_dir, ec);
    fs::remove(game_dir / "copied.txt", ec);
    fs::remove_all(copy, ec);
    fs::rename(made, copy, ec);
    if (ec) { say("Could not write " + utf8(copy.wstring()) + "."); return kFailed; }
    write_copied(game_dir);
    return kOk;
}

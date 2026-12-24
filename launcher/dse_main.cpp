// DeadSpaceExtraction.exe: the one program a release ships. It holds no game code.
//
//   DeadSpaceExtraction.exe --prepare --game=<folder> [--data <folder>]
//       builds the game on this PC from the player's own files, without a window and without asking
//       anything (RecompLauncher's setup step). Prints "progress <0-1> <text>" lines.
//   DeadSpaceExtraction.exe [--data <folder>] [arguments for the game]
//       starts the built game.
//
// Everything it writes goes into one data folder: --data, else RECOMPLAUNCHER_DATA, else "recompdata"
// next to this program.
//   game\PS3_GAME   the copy of the player's game (a later rebuild needs nothing else)
//   build\          rfom.exe and built.txt (build version; written last)
//   user\           saves, settings.ini, keybindings.txt, shader cache
//   logs\           the last setup and game logs
//   work\           the build in progress; removed when it is done, and at the start of the next run
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr char kTitleId[] = "NPEB00347";
constexpr char kEbootSha1[] = "bff381d753083b5093bbef43e4a533c4aa21d58b";
constexpr char kHelpUrl[] = "https://github.com/VictorMarcinschi/Dead-Space-Extraction-Recomp#what-you-need";
constexpr unsigned long long kBuildSpace = 1ull << 30;  // the work folder stays under 0.5 GB

// Exit codes (1 to 125, not 3, 5 or 9: a crash can look like those).
enum : int { kOk = 0, kFailed = 1, kUsage = 2, kWrongInput = 10, kNoTools = 11, kNoSpace = 12, kBadFolder = 13, kNotBuilt = 20 };

HANDLE g_out = nullptr;
bool g_out_console = false;
FILE* g_log = nullptr;

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::wstring env(const wchar_t* name) {
    const DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (!n) return {};
    std::wstring v(n, L'\0');
    v.resize(GetEnvironmentVariableW(name, v.data(), n));
    return v;
}

void open_output() {
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if ((!g_out || g_out == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS))
        g_out = CreateFileW(L"CONOUT$", GENERIC_WRITE | GENERIC_READ, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (g_out == INVALID_HANDLE_VALUE) g_out = nullptr;
    DWORD mode;
    g_out_console = g_out && GetConsoleMode(g_out, &mode);
}

void log_line(const std::string& s) {
    if (g_log) { std::fprintf(g_log, "%s\n", s.c_str()); std::fflush(g_log); }
}

void say(const std::string& s) {
    log_line(s);
    if (!g_out) return;
    const std::string line = s + "\n";
    DWORD n;
    if (g_out_console) { const std::wstring w = wide(line); WriteConsoleW(g_out, w.data(), DWORD(w.size()), &n, nullptr); }
    else WriteFile(g_out, line.data(), DWORD(line.size()), &n, nullptr);
}

void progress(double at, const std::string& text) {
    char head[32];
    std::snprintf(head, sizeof head, "progress %.3f ", at);
    say(head + text);
}

int wrong_game(const std::string& reason) {
    say("wrong-input game " + reason);
    return kWrongInput;
}

// logs\<kind>_<time>.log; keeps the newest five of each kind.
fs::path new_log(const fs::path& data, const wchar_t* kind) {
    const fs::path dir = data / "logs";
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::vector<fs::path> old;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.path().filename().wstring().rfind(std::wstring(kind) + L"_", 0) == 0) old.push_back(e.path());
    std::sort(old.begin(), old.end());
    for (size_t i = 0; i + 4 < old.size(); i++) fs::remove(old[i], ec);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf_s(name, L"%s_%04u%02u%02u_%02u%02u%02u.log", kind, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return dir / name;
}

std::string read_text(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

std::string sha1_hex(const fs::path& p) {
    std::string data = read_text(p);
    UCHAR h[20];
    if (BCryptHash(BCRYPT_SHA1_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(data.data()), ULONG(data.size()), h, sizeof h) != 0) return {};
    std::string hex;
    char b[3];
    for (UCHAR c : h) { std::snprintf(b, sizeof b, "%02x", c); hex += b; }
    return hex;
}

// ---- child processes ----

// One argument, quoted by the rules CommandLineToArgvW reads.
std::wstring quote(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring q = L"\"";
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { slashes++; continue; }
        q.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        q += c;
    }
    q.append(slashes * 2, L'\\');
    return q + L"\"";
}

std::wstring command(const std::vector<std::wstring>& args) {
    std::wstring s;
    for (const auto& a : args) s += (s.empty() ? L"" : L" ") + quote(a);
    return s;
}

// Runs a program without a window and hands its output (stdout and stderr) to `on_data`. -1: did not start.
int run(std::wstring cmd, const fs::path& cwd, const std::wstring& env_block, DWORD priority,
        const std::function<void(const char*, size_t)>& on_data) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | priority,
                                   env_block.empty() ? nullptr : const_cast<wchar_t*>(env_block.data()),
                                   cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { CloseHandle(rd); return -1; }
    char buf[8192];
    DWORD n;
    while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) on_data(buf, n);
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return int(code);
}

// As run(), line by line into the log and to `on_line`.
int run_lines(const std::vector<std::wstring>& args, const fs::path& cwd, const std::wstring& env_block,
              const std::function<void(const std::string&)>& on_line) {
    log_line("> " + utf8(command(args)));
    std::string line;
    auto flush = [&] {
        if (line.empty()) return;
        log_line(line);
        if (on_line) on_line(line);
        line.clear();
    };
    const int rc = run(command(args), cwd, env_block, BELOW_NORMAL_PRIORITY_CLASS, [&](const char* p, size_t n) {
        for (size_t i = 0; i < n; i++)
            if (p[i] == '\n' || p[i] == '\r') flush();
            else line += p[i];
    });
    flush();
    log_line("exit code " + std::to_string(rc));
    return rc;
}

// ---- the compiler ----

struct Tools {
    std::wstring env_block;  // the Visual Studio x64 environment
    fs::path cmake, ninja;
};

fs::path find_on_path(const std::wstring& path, const wchar_t* exe) {
    wchar_t buf[2048];
    const DWORD n = SearchPathW(path.c_str(), exe, nullptr, DWORD(std::size(buf)), buf, nullptr);
    return n && n < std::size(buf) ? fs::path(buf) : fs::path();
}

bool find_tools(Tools& t) {
    std::wstring pf86 = env(L"ProgramFiles(x86)");
    if (pf86.empty()) pf86 = L"C:\\Program Files (x86)";
    const fs::path installer = fs::path(pf86) / "Microsoft Visual Studio" / "Installer";
    const fs::path vswhere = installer / "vswhere.exe";
    std::error_code ec;
    if (!fs::exists(vswhere, ec)) return false;
    std::vector<fs::path> found;
    run_lines({vswhere.wstring(), L"-products", L"*", L"-sort", L"-utf8", L"-property", L"installationPath"}, {}, {},
              [&](const std::string& l) { found.push_back(wide(l)); });
    for (const fs::path& vs : found) {
        const fs::path vcvars = vs / "VC" / "Auxiliary" / "Build" / "vcvars64.bat";
        const fs::path clang = vs / "VC" / "Tools" / "Llvm" / "x64" / "bin" / "clang-cl.exe";
        if (!fs::exists(vcvars, ec) || !fs::exists(clang, ec)) continue;
        // vcvars64 looks for vswhere on PATH; "set" under cmd /u writes the resulting variables as UTF-16
        SetEnvironmentVariableW(L"PATH", (installer.wstring() + L";" + env(L"PATH")).c_str());
        std::wstring cmd = L"cmd.exe /d /u /s /c \"\"" + vcvars.wstring() + L"\" >nul 2>&1 && set\"";
        std::string raw;
        if (run(cmd, {}, {}, 0, [&](const char* p, size_t n) { raw.append(p, n); }) != 0) continue;
        const std::wstring text(reinterpret_cast<const wchar_t*>(raw.data()), raw.size() / 2);
        std::wstring path;
        t.env_block.clear();
        for (size_t p = 0; p < text.size();) {
            size_t e = text.find(L'\n', p);
            if (e == std::wstring::npos) e = text.size();
            std::wstring l = text.substr(p, e - p);
            p = e + 1;
            while (!l.empty() && l.back() == L'\r') l.pop_back();
            if (l.find(L'=') == std::wstring::npos) continue;
            if (_wcsnicmp(l.c_str(), L"PATH=", 5) == 0) path = l.substr(5);
            t.env_block += l + L'\0';
        }
        t.env_block += L'\0';
        const fs::path vs_cmake = vs / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake";
        t.cmake = vs_cmake / "CMake" / "bin" / "cmake.exe";
        if (!fs::exists(t.cmake, ec)) t.cmake = find_on_path(path, L"cmake.exe");
        t.ninja = vs_cmake / "Ninja" / "ninja.exe";
        if (!fs::exists(t.ninja, ec)) t.ninja = find_on_path(path, L"ninja.exe");
        if (t.cmake.empty() || t.ninja.empty() || path.empty()) continue;
        log_line("compiler: " + utf8(clang.wstring()));
        return true;
    }
    return false;
}

// ---- the player's copy ----

// The folder that holds PARAM.SFO and USRDIR: the one picked, its PS3_GAME, or the parent of a picked USRDIR.
fs::path game_folder(const fs::path& picked) {
    std::error_code ec;
    for (const fs::path& p : {picked, picked / "PS3_GAME", picked.parent_path()})
        if (fs::exists(p / "PARAM.SFO", ec) && fs::is_directory(p / "USRDIR", ec)) return p;
    return {};
}

int check_copy(const fs::path& picked, fs::path& folder) {
    std::error_code ec;
    folder = game_folder(picked);
    if (folder.empty()) return wrong_game("That folder has no PARAM.SFO and USRDIR in it. Choose the game's own folder (NPEB00347 or PS3_GAME).");
    if (read_text(folder / "PARAM.SFO").find(kTitleId) == std::string::npos)
        return wrong_game("That is another game. This needs Dead Space Extraction, NPEB00347 (Europe).");
    const fs::path elf = folder / "USRDIR" / "EBOOT.elf";
    if (!fs::exists(elf, ec))
        return wrong_game("USRDIR has no EBOOT.elf. Make it from your EBOOT.BIN with RPCS3 (Utilities, Decrypt PS3 Binaries), put it next to EBOOT.BIN and choose the folder again.");
    const std::string sha = sha1_hex(elf);
    log_line("EBOOT.elf SHA-1 " + sha);
    if (sha != kEbootSha1)
        return wrong_game("EBOOT.elf is not the decrypted program of NPEB00347 version 01.00. Decrypt EBOOT.BIN from your copy again with RPCS3.");
    return kOk;
}

struct CopyItem { fs::path from, to; unsigned long long size; };

// The files of `src` that `dst` does not have yet with the same size and time.
std::vector<CopyItem> files_to_copy(const fs::path& src, const fs::path& dst) {
    std::vector<CopyItem> v;
    std::error_code ec;
    if (fs::equivalent(src, dst, ec)) return v;
    for (const auto& e : fs::recursive_directory_iterator(src)) {
        if (!e.is_regular_file()) continue;
        const fs::path to = dst / fs::relative(e.path(), src);
        if (fs::exists(to, ec) && fs::file_size(to, ec) == e.file_size() && fs::last_write_time(to, ec) == e.last_write_time()) continue;
        v.push_back({e.path(), to, e.file_size()});
    }
    return v;
}

struct CopyState { unsigned long long before, total; int shown; };

DWORD CALLBACK copy_progress(LARGE_INTEGER, LARGE_INTEGER done, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE, LPVOID p) {
    auto* s = static_cast<CopyState*>(p);
    const double part = s->total ? double(s->before + done.QuadPart) / double(s->total) : 1.0;
    if (int(part * 50) != s->shown) {
        s->shown = int(part * 50);
        progress(0.02 + 0.08 * part, "Copying your game files");
    }
    return PROGRESS_CONTINUE;
}

bool copy_all(const std::vector<CopyItem>& items) {
    CopyState st{0, 0, -1};
    for (const auto& i : items) st.total += i.size;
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

// ---- the build ----

int compile_jobs() {
    const int asked = _wtoi(env(L"DSE_JOBS").c_str());
    if (asked > 0) return asked;
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    MEMORYSTATUSEX ms{sizeof ms};
    GlobalMemoryStatusEx(&ms);
    const int by_memory = int(ms.ullAvailPhys / (2ull << 30));  // the generated files are large: 2 GB for each compiler
    return std::clamp(std::min(int(si.dwNumberOfProcessors), by_memory), 1, 32);
}

// Ninja's "[12/345] ..." as progress between two marks.
std::function<void(const std::string&)> ninja_progress(double from, double to, const char* text) {
    return [=, last = -1](const std::string& l) mutable {
        int done, total;
        if (std::sscanf(l.c_str(), "[%d/%d]", &done, &total) != 2 || total <= 0 || done == last) return;
        last = done;
        progress(from + (to - from) * done / total, std::string(text) + " (" + std::to_string(done) + " of " + std::to_string(total) + ")");
    };
}

int failed(const char* what, const fs::path& log) {
    say(std::string(what) + " failed. The full log is " + utf8(log.wstring()));
    return kFailed;
}

int prepare(const fs::path& install, const fs::path& data, const fs::path& picked) {
    std::error_code ec;
    fs::create_directories(data, ec);
    const fs::path log = new_log(data, L"setup");
    g_log = _wfopen(log.c_str(), L"wb");

    // Everything started from here ends with this program, so a cancelled setup leaves nothing running.
    if (HANDLE job = CreateJobObjectW(nullptr, nullptr)) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
        AssignProcessToJobObject(job, GetCurrentProcess());
    }

    const fs::path src = install / "src", work = data / "work", game = data / "game", build = data / "build";
    const fs::path copy = game / "PS3_GAME", copied = game / "copied.txt", stamp = build / "built.txt", exe = build / "rfom.exe";
    if (!fs::exists(src / "CMakeLists.txt", ec)) {
        say("The folder src is missing next to this program. Unpack the whole release again.");
        return kFailed;
    }
    // CMake and Visual Studio's own scripts fail with these in a path.
    if ((src.wstring() + work.wstring()).find_first_of(L"&^%!()") != std::wstring::npos) {
        say("The game can't be built in a folder with & ^ % ! ( or ) in its path: " + utf8(install.wstring()));
        say("Move it to a folder without those characters, then press Set Up again.");
        return kBadFolder;
    }
    fs::remove_all(work, ec);  // a run that was cancelled

    progress(0.0, "Checking your copy of the game");
    std::vector<CopyItem> todo;
    if (!picked.empty()) {
        fs::path folder;
        if (const int rc = check_copy(picked, folder)) return rc;
        todo = files_to_copy(folder, copy);
    } else if (!fs::exists(copied, ec) || sha1_hex(copy / "USRDIR" / "EBOOT.elf") != kEbootSha1) {
        return wrong_game("Choose your copy of the game: the one kept from the last setup is not complete.");
    }

    const std::string version = trim(read_text(src / "build_version.txt")) + " " + kEbootSha1;
    const bool built = fs::exists(exe, ec) && trim(read_text(stamp)) == version;
    if (built && todo.empty() && fs::exists(copied, ec)) {
        progress(1.0, "Already built");
        return kOk;
    }

    Tools tools;
    if (!built) {
        progress(0.01, "Looking for the C++ compiler");
        if (!find_tools(tools)) {
            say("The game is built on your PC, and the compiler for that is missing.");
            say("Install Visual Studio or its Build Tools (free, from Microsoft) with \"Desktop development with C++\" and the component \"C++ Clang tools for Windows\", then press Set Up again.");
            say(std::string("Details: ") + kHelpUrl);
            return kNoTools;
        }
    }

    unsigned long long need = built ? 0 : kBuildSpace;
    for (const auto& i : todo) need += i.size;
    const auto space = fs::space(data, ec);
    if (!ec && space.available < need) {
        say("Not enough free space on this drive: the setup needs " + std::to_string((need >> 30) + 1) + " GB, " +
            std::to_string(space.available >> 30) + " GB are free.");
        return kNoSpace;
    }

    if (!todo.empty() || !fs::exists(copied, ec)) {
        fs::remove(copied, ec);
        if (!copy_all(todo)) return kFailed;
        std::ofstream(copied) << kTitleId << "\n";
    }
    if (built) {
        progress(1.0, "Ready");
        return kOk;
    }

    fs::remove(stamp, ec);
    fs::create_directories(work, ec);
    const std::wstring jobs = std::to_wstring(compile_jobs());
    // Inside the build folder: CMake names the objects of sources elsewhere after their full path.
    const std::wstring gen = (work / "build" / "generated").generic_wstring(), gen_spu = (work / "build" / "generated_spu").generic_wstring();
    // The recompilers get paths relative to the work folder: a player's folder may hold characters outside
    // the system's code page.
    const std::wstring elf = L"..\\game\\PS3_GAME\\USRDIR\\EBOOT.elf";
    const std::wstring rel_src = fs::relative(src, work, ec).wstring();
    const std::vector<std::wstring> configure = {tools.cmake.wstring(), L"-S", src.wstring(), L"-B", L"build", L"-G", L"Ninja",
        L"-DCMAKE_MAKE_PROGRAM=" + tools.ninja.generic_wstring(), L"-DCMAKE_C_COMPILER=clang-cl", L"-DCMAKE_CXX_COMPILER=clang-cl",
        L"-DCMAKE_BUILD_TYPE=Release"};
    const std::vector<std::wstring> compile = {tools.cmake.wstring(), L"--build", L"build", L"-j", jobs, L"--target"};
    auto with = [](std::vector<std::wstring> v, std::initializer_list<std::wstring> more) { v.insert(v.end(), more); return v; };

    progress(0.10, "Preparing the build tools");
    if (run_lines(configure, work, tools.env_block, nullptr)) return failed("Preparing the build tools", log);
    if (run_lines(with(compile, {L"rfom-recomp", L"rfom-spurecomp"}), work, tools.env_block, ninja_progress(0.11, 0.14, "Building the tools")))
        return failed("Building the tools", log);

    progress(0.14, "Translating the game's program");
    if (run_lines({(work / "build" / "rfom-recomp.exe").wstring(), L"--elf", elf, L"--out", L"build\\generated", L"--config",
                   rel_src + L"\\tools\\recomp\\hooks_NPEB00347.txt"}, work, tools.env_block, nullptr))
        return failed("Translating the game's program", log);
    progress(0.18, "Translating the game's SPU programs");
    if (run_lines({(work / "build" / "rfom-spurecomp.exe").wstring(), L"--elf", elf, L"--images",
                   rel_src + L"\\tools\\spurecomp\\images_NPEB00347.txt", L"--out", L"build\\generated_spu"}, work, tools.env_block, nullptr))
        return failed("Translating the game's SPU programs", log);

    progress(0.19, "Compiling the game");
    if (run_lines(with(configure, {L"-DRFOM_GENERATED_DIR=" + gen, L"-DRFOM_SPU_GENERATED_DIR=" + gen_spu}), work, tools.env_block, nullptr))
        return failed("Preparing the build", log);
    if (run_lines(with(compile, {L"rfom"}), work, tools.env_block, ninja_progress(0.20, 0.98, "Compiling the game")))
        return failed("Compiling the game", log);

    fs::create_directories(build, ec);
    if (!MoveFileExW((work / "build" / "rfom.exe").c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        say("Could not put the built game in place. Close the game if it is running, then press Set Up again.");
        return kFailed;
    }
    progress(0.99, "Cleaning up");
    fs::remove_all(work, ec);
    std::ofstream(stamp, std::ios::binary) << version << "\n";  // last: a build cut short never looks finished
    progress(1.0, "Ready");
    return kOk;
}

// ---- play ----

int play(const fs::path& data, const std::vector<std::wstring>& extra) {
    std::error_code ec;
    if (!fs::exists(data / "build" / "rfom.exe", ec) || !fs::exists(data / "build" / "built.txt", ec)) {
        const std::string text = "The game is not built yet. It is built once on your PC from your own copy (NPEB00347).\n\n"
                                 "Set it up in RecompLauncher, or run in a terminal, in this folder:\n\n"
                                 "DeadSpaceExtraction.exe --prepare --game=\"<your game folder>\"";
        say(text);
        if (env(L"RECOMPLAUNCHER").empty()) MessageBoxW(nullptr, wide(text).c_str(), L"Dead Space Extraction", MB_ICONINFORMATION);
        return kNotBuilt;
    }
    // Relative paths, for the same reason as in prepare(); the game's working folder is the data folder.
    std::vector<std::wstring> args = {(data / "build" / "rfom.exe").wstring(), L"--elf", L"game\\PS3_GAME\\USRDIR\\EBOOT.elf",
                                      L"--game", L"game", L"--user", L"user"};
    args.insert(args.end(), extra.begin(), extra.end());
    const fs::path log = new_log(data, L"game");
    g_log = _wfopen(log.c_str(), L"wb");
    const int rc = run(command(args), data, {}, 0, [&](const char* p, size_t n) {
        if (g_log) { std::fwrite(p, 1, n, g_log); std::fflush(g_log); }
    });
    if (rc == -1) say("The game did not start (Windows error " + std::to_string(GetLastError()) + ").");
    return rc;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    open_output();
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wchar_t self[4096];
    GetModuleFileNameW(nullptr, self, DWORD(std::size(self)));
    const fs::path install = fs::path(self).parent_path();
    fs::path data = env(L"RECOMPLAUNCHER_DATA"), game;
    bool do_prepare = false;
    std::vector<std::wstring> extra;
    for (int i = 1; i < argc; i++) {
        const std::wstring a = argv[i];
        auto value = [&](const wchar_t* name, fs::path& to) {
            const std::wstring n = name;
            if (a.rfind(n + L"=", 0) == 0) { to = a.substr(n.size() + 1); return true; }
            if (a == n && i + 1 < argc) { to = argv[++i]; return true; }
            return false;
        };
        if (a == L"--prepare") do_prepare = true;
        else if (value(L"--data", data) || value(L"--game", game)) continue;
        else extra.push_back(a);
    }
    if (data.empty()) data = install / "recompdata";
    std::error_code ec;
    data = fs::absolute(data, ec).lexically_normal();
    if (!game.empty()) game = fs::absolute(game, ec).lexically_normal();
    if (!game.empty() && !game.has_filename()) game = game.parent_path();  // a trailing backslash
    try {
        if (!do_prepare) return play(data, extra);
        if (!extra.empty()) { say("Unknown argument: " + utf8(extra[0])); return kUsage; }
        return prepare(install, data, game);
    } catch (const std::exception& e) {
        say(std::string("The setup stopped: ") + e.what());
        return kFailed;
    }
}

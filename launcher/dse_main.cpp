// DeadSpaceExtraction.exe: the one program a release ships. It holds no game code.
//
//   DeadSpaceExtraction.exe --prepare --game=<folder or image>
//                           [--rpcs3=<rpcs3.exe> | --get-rpcs3] [--data <folder>]
//                           [--accept-msvc-license --accept-sdk-license]
//       builds the game on this PC from the player's own files, without a window and without asking
//       anything (RecompLauncher's setup step). Prints "progress <0-1> <text>" lines, and
//       "wrong-input <game|rpcs3> <reason>" when an answer is missing or wrong. The game is the Dead Space 2
//       Limited Edition disc (BLES01040; folder or ISO) or the installed game (NPEB00347; dse_source.cpp).
//       Without Visual Studio, the two --accept switches let it download Microsoft's compiler (toolchain.ps1).
//   DeadSpaceExtraction.exe --setup [the same arguments]
//       the same with a window that asks (dse_setup_window.cpp); opens by itself while the game is not built,
//       also when RecompLauncher starts the game.
//   DeadSpaceExtraction.exe [--data <folder>] [arguments for the game]
//       starts the built game.
//
// Everything it writes goes into one data folder: --data, else RECOMPLAUNCHER_DATA, else "recompdata"
// next to this program.
//   game\PS3_GAME   the copy of the player's game (a later rebuild needs nothing else)
//   build\          rfom.exe and built.txt (build version; written last)
//   user\           saves, settings.ini, keybindings.txt, shader cache
//   logs\           the last setup and game logs
//   compiler\       Microsoft's compiler, if the player had the setup download it
//   rpcs3\          RPCS3, if the player had the setup download it
//   work\           the build in progress; removed when it is done, and at the start of the next run
#include "dse_setup_window.hpp"
#include "dse_source.hpp"

namespace {

// ---- the compiler ----

struct Tools {
    std::wstring env_block;  // the Visual Studio x64 environment
    fs::path cmake, ninja;
    bool own_runtime = false;  // link the C++ runtime into the game: this PC may not have it
};

fs::path find_on_path(const std::wstring& path, const wchar_t* exe) {
    wchar_t buf[2048];
    const DWORD n = SearchPathW(path.c_str(), exe, nullptr, DWORD(std::size(buf)), buf, nullptr);
    return n && n < std::size(buf) ? fs::path(buf) : fs::path();
}

bool find_tools(Tools& t) {
    if (env(L"DSE_TOOLCHAIN") == L"download") return false;  // testing: as if there were no Visual Studio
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
        bool sdk = false;
        t.env_block.clear();
        for (size_t p = 0; p < text.size();) {
            size_t e = text.find(L'\n', p);
            if (e == std::wstring::npos) e = text.size();
            std::wstring l = text.substr(p, e - p);
            p = e + 1;
            while (!l.empty() && l.back() == L'\r') l.pop_back();
            if (l.find(L'=') == std::wstring::npos) continue;
            if (_wcsnicmp(l.c_str(), L"PATH=", 5) == 0) path = l.substr(5);
            if (_wcsnicmp(l.c_str(), L"WindowsSdkDir=", 14) == 0) sdk = true;
            t.env_block += l + L'\0';
        }
        t.env_block += L'\0';
        const fs::path vs_cmake = vs / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake";
        t.cmake = vs_cmake / "CMake" / "bin" / "cmake.exe";
        if (!fs::exists(t.cmake, ec)) t.cmake = find_on_path(path, L"cmake.exe");
        t.ninja = vs_cmake / "Ninja" / "ninja.exe";
        if (!fs::exists(t.ninja, ec)) t.ninja = find_on_path(path, L"ninja.exe");
        if (t.cmake.empty() || t.ninja.empty() || path.empty() || !sdk) continue;
        log_line("compiler: " + utf8(clang.wstring()));
        return true;
    }
    return false;
}

// The compiler an earlier setup downloaded to `dir`, whole and the one this release names.
bool own_tools_ready(const fs::path& src, const fs::path& dir) {
    return trim(read_text(dir / "complete.txt")) == sha1_hex(src / "launcher" / "toolchain.txt");
}

int download_tools(const fs::path& src, const fs::path& dir) {
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::string last;
    const int rc = run_lines({(fs::path(sys) / "WindowsPowerShell" / "v1.0" / "powershell.exe").wstring(), L"-NoProfile", L"-NonInteractive",
                              L"-ExecutionPolicy", L"Bypass", L"-File", (src / "launcher" / "toolchain.ps1").wstring(), L"-Folder", dir.wstring()},
                             {}, {}, [&](const std::string& l) {
        double at;
        int skip = 0;
        if (std::sscanf(l.c_str(), "progress %lf %n", &at, &skip) == 1 && skip) progress(0.01 + 0.07 * at, l.substr(size_t(skip)));
        else last = l;
    });
    if (rc == 0 && own_tools_ready(src, dir)) { g_progress_from = 0.08; return kOk; }
    say(last.empty() ? "The compiler could not be set up." : last);
    return kFailed;
}

// The build sees the downloaded tools and nothing of a compiler that is installed.
void use_own_tools(const fs::path& src, const fs::path& dir, Tools& t) {
    std::string version;
    std::istringstream list(read_text(src / "launcher" / "toolchain.txt"));
    for (std::string l; version.empty() && std::getline(list, l);)
        if (l.rfind("msc-version\t", 0) == 0) version = trim(l.substr(12));
    const std::wstring d = dir.wstring(), windows = env(L"SystemRoot");
    struct NoCase { bool operator()(const std::wstring& a, const std::wstring& b) const { return _wcsicmp(a.c_str(), b.c_str()) < 0; } };
    std::map<std::wstring, std::wstring, NoCase> vars;
    wchar_t* const all = GetEnvironmentStringsW();
    for (const wchar_t* p = all; *p; p += wcslen(p) + 1)
        if (const wchar_t* eq = wcschr(p + 1, L'=')) vars[std::wstring(p, eq)] = eq + 1;
    FreeEnvironmentStringsW(all);
    for (const wchar_t* v : {L"VCINSTALLDIR", L"VCToolsInstallDir", L"VSINSTALLDIR", L"WindowsSdkDir", L"WindowsSdkVerBinPath", L"_CL_", L"LINK", L"_LINK_", L"CC", L"CXX", L"CFLAGS", L"CXXFLAGS", L"LDFLAGS"})
        vars.erase(v);
    vars[L"PATH"] = d + L"\\bin;" + d + L"\\cmake\\bin;" + windows + L"\\System32;" + windows;
    const std::wstring inc = d + L"\\sdk\\include\\";
    vars[L"INCLUDE"] = d + L"\\crt\\include;" + inc + L"ucrt;" + inc + L"um;" + inc + L"shared;" + inc + L"winrt";
    vars[L"LIB"] = d + L"\\crt\\lib;" + d + L"\\sdk\\lib\\ucrt\\x64;" + d + L"\\sdk\\lib\\um\\x64";
    vars[L"CL"] = L"-fms-compatibility-version=" + wide(version);  // clang-cl otherwise asks Visual Studio's cl.exe
    t.env_block.clear();
    for (const auto& [k, v] : vars) t.env_block += k + L"=" + v + L'\0';
    t.env_block += L'\0';
    t.cmake = dir / "cmake" / "bin" / "cmake.exe";
    t.ninja = dir / "bin" / "ninja.exe";
    t.own_runtime = true;
    log_line("compiler: " + utf8(d));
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

int prepare(const fs::path& install, const fs::path& data, const Answers& answers) {
    std::error_code ec;
    fs::create_directories(data, ec);
    const fs::path log = new_log(data, L"setup");
    g_log = _wfopen(log.c_str(), L"wb");

    // RPCS3 reads this as the place of its games and settings; the private copy must not use the player's.
    SetEnvironmentVariableW(L"RPCS3_CONFIG_DIR", nullptr);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);  // inherited: no crash box from a child

    // Everything started from here ends with this program, so a cancelled setup leaves nothing running.
    if (HANDLE job = CreateJobObjectW(nullptr, nullptr)) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
        AssignProcessToJobObject(job, GetCurrentProcess());
    }

    const fs::path src = install / "src", work = data / "work", game = data / "game", build = data / "build";
    const fs::path copy = game / "PS3_GAME", stamp = build / "built.txt", exe = build / "rfom.exe";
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
    const bool complete = copy_complete(game);
    Source source;
    bool copy_needed = !complete;
    if (complete && (answers.game.empty() || fs::is_regular_file(answers.game, ec))) {
        log_line("using the copy of the last setup");
    } else if (answers.game.empty()) {
        return wrong_game("Choose your copy of the game: the one kept from the last setup is not complete.");
    } else {
        if (const int rc = identify(answers, source)) return rc;
        log_line("source: " + utf8(source.path.wstring()) + (source.inner.empty() ? "" : " : " + source.inner));
        if (complete && source.kind == Source::kFolder) copy_needed = space_needed(source, copy) > 0;
    }

    const std::string version = trim(read_text(src / "build_version.txt")) + " " + kEbootSha1;
    const bool built = fs::exists(exe, ec) && trim(read_text(stamp)) == version;
    if (built && !copy_needed) {
        progress(1.0, "Already built");
        return kOk;
    }

    Tools tools;
    const fs::path own_tools = data / "compiler";
    bool tools_needed = false;
    if (!built) {
        progress(0.01, "Looking for the C++ compiler");
        if (!find_tools(tools)) {
            tools_needed = !own_tools_ready(src, own_tools);
            if (tools_needed && !(answers.msvc_license && answers.sdk_license)) {
                say("The game is built on your PC, and the compiler for that is missing.");
                say("The setup can download it (about 145 MB from Microsoft, nothing is installed in Windows): accept Microsoft's two licenses in the setup, or add --accept-msvc-license --accept-sdk-license.");
                say("Visual Studio or its Build Tools with \"Desktop development with C++\" and \"C++ Clang tools for Windows\" work too.");
                say(std::string("Details: ") + kHelpUrl);
                return kNoTools;
            }
            if (!tools_needed) use_own_tools(src, own_tools, tools);
        }
    }

    unsigned long long need = (built ? 0 : kBuildSpace) + (tools_needed ? kToolsSpace : 0) + (copy_needed ? space_needed(source, copy) : 0);
    const auto space = fs::space(data, ec);
    if (!ec && space.available < need) {
        say("Not enough free space on this drive: the setup needs " + std::to_string((need >> 30) + 1) + " GB, " +
            std::to_string(space.available >> 30) + " GB are free.");
        return kNoSpace;
    }

    if (tools_needed) {
        if (const int rc = download_tools(src, own_tools)) return rc;
        use_own_tools(src, own_tools, tools);
    }
    if (copy_needed) {
        const bool decrypt = source.kind == Source::kPackage || source.kind == Source::kImagePackage ||
                             (!source.has_program && !(source.kind == Source::kFolder && program_ok(copy / "USRDIR" / "EBOOT.elf")));
        fs::path rpcs3;
        if (decrypt)
            if (const int rc = find_rpcs3(answers, data, rpcs3)) return rc;
        if (const int rc = make_copy(source, game, work, rpcs3)) return rc;
        fs::remove_all(work, ec);  // RPCS3's private copy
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
    std::vector<std::wstring> configure = {tools.cmake.wstring(), L"-S", src.wstring(), L"-B", L"build", L"-G", L"Ninja",
        L"-DCMAKE_MAKE_PROGRAM=" + tools.ninja.generic_wstring(), L"-DCMAKE_C_COMPILER=clang-cl", L"-DCMAKE_CXX_COMPILER=clang-cl",
        L"-DCMAKE_BUILD_TYPE=Release"};
    if (tools.own_runtime) configure.push_back(L"-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded");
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
        say("The game is not built yet. It is built once on your PC from your own copy. Start it again and choose your copy, or press Set Up in RecompLauncher.");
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
    fs::path data = env(L"RECOMPLAUNCHER_DATA");
    Answers answers;
    bool do_prepare = false, do_setup = false;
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
        else if (a == L"--setup") do_setup = true;
        else if (a == L"--get-rpcs3") answers.get_rpcs3 = true;
        else if (a == L"--accept-msvc-license") answers.msvc_license = true;
        else if (a == L"--accept-sdk-license") answers.sdk_license = true;
        else if (value(L"--data", data) || value(L"--game", answers.game) || value(L"--rpcs3", answers.rpcs3)) continue;
        else extra.push_back(a);
    }
    if (data.empty()) data = install / "recompdata";
    std::error_code ec;
    data = fs::absolute(data, ec).lexically_normal();
    for (fs::path* p : {&answers.game, &answers.rpcs3}) {
        if (p->empty()) continue;
        *p = fs::absolute(*p, ec).lexically_normal();
        if (!p->has_filename() && p->has_relative_path()) *p = p->parent_path();  // a trailing backslash
    }
    try {
        if (do_prepare) {
            if (!extra.empty()) { say("Unknown argument: " + utf8(extra[0])); return kUsage; }
            return prepare(install, data, answers);
        }
        const bool built = fs::exists(data / "build" / "rfom.exe", ec) && fs::exists(data / "build" / "built.txt", ec);
        if ((do_setup || !built) && !setup_window(self, data, answers)) return do_setup ? kOk : kNotBuilt;
        return play(data, extra);
    } catch (const std::exception& e) {
        say(std::string("The setup stopped: ") + e.what());
        return kFailed;
    }
}

// What the parts of DeadSpaceExtraction.exe share: text, log, hashes, child processes.
#pragma once
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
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
#include <thread>
#include <vector>

namespace fs = std::filesystem;

inline constexpr char kTitleId[] = "NPEB00347";
inline constexpr char kEbootSha1[] = "bff381d753083b5093bbef43e4a533c4aa21d58b";
inline constexpr char kHelpUrl[] = "https://github.com/VictorMarcinschi/Dead-Space-Extraction-Recomp#what-you-need";
inline constexpr unsigned long long kBuildSpace = 1ull << 30;  // the work folder stays under 0.5 GB
inline constexpr unsigned long long kToolsSpace = 1ull << 30;  // the downloaded compiler

// Exit codes (1 to 125, not 3, 5 or 9: a crash can look like those).
enum : int { kOk = 0, kFailed = 1, kUsage = 2, kWrongInput = 10, kNoTools = 11, kNoSpace = 12, kBadFolder = 13, kNotBuilt = 20 };

inline HANDLE g_out = nullptr;
inline bool g_out_console = false;
inline FILE* g_log = nullptr;
inline double g_progress_from = 0;  // where the steps after an extra one (the compiler's download) begin

inline std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

inline std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

inline std::wstring env(const wchar_t* name) {
    const DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (!n) return {};
    std::wstring v(n, L'\0');
    v.resize(GetEnvironmentVariableW(name, v.data(), n));
    return v;
}

inline void open_output() {
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if ((!g_out || g_out == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS))
        g_out = CreateFileW(L"CONOUT$", GENERIC_WRITE | GENERIC_READ, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (g_out == INVALID_HANDLE_VALUE) g_out = nullptr;
    DWORD mode;
    g_out_console = g_out && GetConsoleMode(g_out, &mode);
}

inline void log_line(const std::string& s) {
    if (g_log) { std::fprintf(g_log, "%s\n", s.c_str()); std::fflush(g_log); }
}

inline void say(const std::string& s) {
    log_line(s);
    if (!g_out) return;
    const std::string line = s + "\n";
    DWORD n;
    if (g_out_console) { const std::wstring w = wide(line); WriteConsoleW(g_out, w.data(), DWORD(w.size()), &n, nullptr); }
    else WriteFile(g_out, line.data(), DWORD(line.size()), &n, nullptr);
}

inline void progress(double at, const std::string& text) {
    char head[32];
    std::snprintf(head, sizeof head, "progress %.3f ", g_progress_from + at * (1 - g_progress_from));
    say(head + text);
}

// RecompLauncher (and the setup window) ask for the named input again: game or rpcs3.
inline int wrong_input(const char* id, const std::string& reason) {
    say(std::string("wrong-input ") + id + " " + reason);
    return kWrongInput;
}
inline int wrong_game(const std::string& reason) { return wrong_input("game", reason); }

// logs\<kind>_<time>.log; keeps the newest five of each kind.
inline fs::path new_log(const fs::path& data, const wchar_t* kind) {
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

inline std::string read_text(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

inline std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

inline std::string hex(const std::string& bytes) {
    std::string s;
    char b[3];
    for (unsigned char c : bytes) { std::snprintf(b, sizeof b, "%02x", c); s += b; }
    return s;
}

inline std::string sha1_hex(const fs::path& p) {
    std::string data = read_text(p);
    UCHAR h[20];
    if (BCryptHash(BCRYPT_SHA1_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(data.data()), ULONG(data.size()), h, sizeof h) != 0) return {};
    return hex({reinterpret_cast<const char*>(h), sizeof h});
}

// SHA-1 of data that comes in pieces.
class Sha1 {
public:
    Sha1() { BCryptCreateHash(BCRYPT_SHA1_ALG_HANDLE, &h_, nullptr, 0, nullptr, 0, 0); }
    ~Sha1() { if (h_) BCryptDestroyHash(h_); }
    Sha1(const Sha1&) = delete;
    Sha1& operator=(const Sha1&) = delete;
    void add(const void* p, size_t n) { BCryptHashData(h_, static_cast<PUCHAR>(const_cast<void*>(p)), ULONG(n), 0); }
    std::string raw() { std::string s(20, '\0'); BCryptFinishHash(h_, reinterpret_cast<PUCHAR>(s.data()), 20, 0); return s; }
private:
    BCRYPT_HASH_HANDLE h_ = nullptr;
};

// ---- child processes ----

// One argument, quoted by the rules CommandLineToArgvW reads.
inline std::wstring quote(const std::wstring& a) {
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

inline std::wstring command(const std::vector<std::wstring>& args) {
    std::wstring s;
    for (const auto& a : args) s += (s.empty() ? L"" : L" ") + quote(a);
    return s;
}

// Runs a program without a window and hands its output (stdout and stderr) to `on_data`. -1: did not start.
// `poll` runs about five times a second on another thread; returning false ends the program.
inline int run(std::wstring cmd, const fs::path& cwd, const std::wstring& env_block, DWORD priority,
        const std::function<void(const char*, size_t)>& on_data, const std::function<bool()>& poll = nullptr) {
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
    std::thread watch;
    if (poll) watch = std::thread([&] {
        while (WaitForSingleObject(pi.hProcess, 200) == WAIT_TIMEOUT)
            if (!poll()) { TerminateProcess(pi.hProcess, 1); break; }
    });
    char buf[8192];
    DWORD n;
    while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) on_data(buf, n);
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    if (watch.joinable()) watch.join();
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return int(code);
}

// As run(), line by line into the log and to `on_line`.
inline int run_lines(const std::vector<std::wstring>& args, const fs::path& cwd, const std::wstring& env_block,
              const std::function<void(const std::string&)>& on_line, const std::function<bool()>& poll = nullptr) {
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
    }, poll);
    flush();
    log_line("exit code " + std::to_string(rc));
    return rc;
}


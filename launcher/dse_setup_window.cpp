// The setup's questions and progress, as Windows task dialogs. Holds no rules of its own: it runs
// `DeadSpaceExtraction.exe --prepare`, and asks for whatever that names in a "wrong-input" line.
#include "dse_setup_window.hpp"

#include <commctrl.h>
#include <shobjidl.h>

#include <atomic>
#include <mutex>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='amd64' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

constexpr wchar_t kTitle[] = L"Dead Space Extraction Setup";
enum : int { kFirst = 100, kSecond = 101 };

// Links in a question open in the browser.
HRESULT CALLBACK open_link(HWND w, UINT m, WPARAM, LPARAM link, LONG_PTR) {
    if (m == TDN_HYPERLINK_CLICKED) ShellExecuteW(w, L"open", reinterpret_cast<PCWSTR>(link), nullptr, nullptr, SW_SHOWNORMAL);
    return S_OK;
}

// A question with up to two answers and Cancel. Returns kFirst, kSecond or IDCANCEL.
int ask(PCWSTR icon, const std::wstring& head, const std::wstring& text, const wchar_t* first, const wchar_t* second, const wchar_t* cancel = nullptr, bool links = false) {
    TASKDIALOG_BUTTON b[3] = {{kFirst, first}, {kSecond, second}};
    UINT n = second ? 2 : 1;
    if (cancel) b[n++] = {IDCANCEL, cancel};
    TASKDIALOGCONFIG c{sizeof c};
    c.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    c.dwCommonButtons = cancel ? 0 : TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainIcon = icon;
    c.pszMainInstruction = head.c_str();
    c.pszContent = text.c_str();
    if (links) { c.dwFlags |= TDF_ENABLE_HYPERLINKS; c.pfCallback = open_link; }  // only for fixed text: it reads tags
    c.cButtons = n;
    c.pButtons = b;
    int pressed = IDCANCEL;
    TaskDialogIndirect(&c, &pressed, nullptr, nullptr);
    return pressed;
}

fs::path pick(bool folder, const wchar_t* title, const wchar_t* kind = nullptr, const wchar_t* pattern = nullptr) {
    fs::path result;
    IFileOpenDialog* d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&d)))) return result;
    d->SetTitle(title);
    FILEOPENDIALOGOPTIONS o = 0;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : 0));
    if (kind) {
        const COMDLG_FILTERSPEC f[] = {{kind, pattern}, {L"All files", L"*.*"}};
        d->SetFileTypes(2, f);
    }
    IShellItem* item = nullptr;
    if (SUCCEEDED(d->Show(nullptr)) && SUCCEEDED(d->GetResult(&item))) {
        PWSTR p = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) { result = p; CoTaskMemFree(p); }
        item->Release();
    }
    d->Release();
    return result;
}

bool ask_game(const std::string& problem, fs::path& game) {
    for (;;) {
        const int a = ask(problem.empty() ? TD_INFORMATION_ICON : TD_WARNING_ICON,
                          problem.empty() ? L"Choose your copy of the game" : L"This copy can't be used",
                          (problem.empty() ? L"" : wide(problem) + L"\n\n") +
                              L"Dead Space Extraction is on the Dead Space 2 Limited Edition disc for PS3 (Europe, BLES01040). "
                              L"The game is built on your PC from your own copy; nothing in it is changed.",
                          L"A disc image\nAn ISO file of the disc, encrypted or not",
                          L"A folder\nThe disc's folder (with PS3_GAME), or the installed game (NPEB00347)");
        if (a != kFirst && a != kSecond) return false;
        const fs::path p = a == kFirst ? pick(false, L"Choose the disc image", L"Disc images", L"*.iso") : pick(true, L"Choose the disc's or the game's folder");
        if (!p.empty()) { game = p; return true; }
    }
}

bool ask_rpcs3(const std::string& problem, Answers& answers) {
    for (;;) {
        const int a = ask(TD_INFORMATION_ICON, L"RPCS3 is needed to decrypt the game",
                          wide(problem) + L"\n\nThe setup works with a private copy: your games and settings in RPCS3 stay as they are.",
                          L"I have RPCS3\nChoose your rpcs3.exe",
                          L"Download RPCS3\n37 MB from RPCS3's page on github.com, free software under the GPL-2.0, kept in the setup's own folder");
        if (a == kSecond) { answers.rpcs3.clear(); answers.get_rpcs3 = true; return true; }
        if (a != kFirst) return false;
        const fs::path p = pick(false, L"Choose rpcs3.exe", L"RPCS3", L"rpcs3.exe");
        if (!p.empty()) { answers.rpcs3 = p; answers.get_rpcs3 = false; return true; }
    }
}

bool ask_compiler(Answers& answers) {
    const int a = ask(TD_INFORMATION_ICON, L"A compiler is needed to build the game",
                      L"The game is built on your PC, and this PC has no suitable C++ compiler. The setup can download Microsoft's (about 145 MB).\n\n"
                      L"It is kept in the setup's own folder, nothing is installed in Windows, and later updates use it again.\n\n"
                      L"Microsoft's licenses: <a href=\"https://go.microsoft.com/fwlink/?LinkId=2327714\">Visual Studio Build Tools</a>, "
                      L"<a href=\"https://aka.ms/WinSDKLicenseURL\">Windows SDK</a>",
                      L"Accept both licenses and download\nThe setup goes on by itself",
                      L"Look again\nAfter you installed Visual Studio or its Build Tools with \"Desktop development with C++\" and \"C++ Clang tools for Windows\"",
                      nullptr, true);
    if (a == kFirst) answers.msvc_license = answers.sdk_license = true;
    return a == kFirst || a == kSecond;
}

// One run of --prepare behind a progress window.
struct Job {
    std::mutex lock;
    double at = 0;
    std::string text = "Starting";
    std::vector<std::string> said;  // the lines that are not progress
    int code = kFailed;
    std::atomic<bool> done = false, cancel = false;
};

HRESULT CALLBACK job_window(HWND w, UINT m, WPARAM wp, LPARAM, LONG_PTR data) {
    Job& j = *reinterpret_cast<Job*>(data);
    if (m == TDN_CREATED) SendMessageW(w, TDM_SET_PROGRESS_BAR_RANGE, 0, MAKELPARAM(0, 1000));
    if (m == TDN_TIMER) {
        if (j.done) { SendMessageW(w, TDM_CLICK_BUTTON, IDCANCEL, 0); return S_OK; }
        std::lock_guard g(j.lock);
        SendMessageW(w, TDM_SET_PROGRESS_BAR_POS, WPARAM(j.at * 1000), 0);
        SendMessageW(w, TDM_UPDATE_ELEMENT_TEXT, TDE_CONTENT, LPARAM(wide(j.cancel ? "Stopping" : j.text).c_str()));
    }
    if (m == TDN_BUTTON_CLICKED && wp == IDCANCEL && !j.done) { j.cancel = true; return S_FALSE; }  // closes once it has ended
    return S_OK;
}

void run_job(Job& j, const fs::path& self, const fs::path& data, const Answers& a) {
    std::vector<std::wstring> args = {self.wstring(), L"--prepare", L"--game=" + a.game.wstring(), L"--data=" + data.wstring()};
    if (!a.rpcs3.empty()) args.push_back(L"--rpcs3=" + a.rpcs3.wstring());
    if (a.get_rpcs3) args.push_back(L"--get-rpcs3");
    if (a.msvc_license) args.push_back(L"--accept-msvc-license");
    if (a.sdk_license) args.push_back(L"--accept-sdk-license");
    std::thread worker([&] {
        j.code = run_lines(args, {}, {}, [&](const std::string& l) {
            std::lock_guard g(j.lock);
            double at;
            int skip = 0;
            if (std::sscanf(l.c_str(), "progress %lf %n", &at, &skip) == 1 && skip) { j.at = at; j.text = l.substr(size_t(skip)); }
            else j.said.push_back(l);
        }, [&] { return !j.cancel; });
        j.done = true;
    });
    TASKDIALOGCONFIG c{sizeof c};
    c.dwFlags = TDF_SHOW_PROGRESS_BAR | TDF_CALLBACK_TIMER | TDF_ALLOW_DIALOG_CANCELLATION | TDF_CAN_BE_MINIMIZED;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = kTitle;
    c.pszMainInstruction = L"Setting up Dead Space Extraction";
    c.pszContent = L"Starting";
    c.pszFooter = L"This takes a few minutes, once.";
    c.pszFooterIcon = TD_INFORMATION_ICON;
    c.pfCallback = job_window;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&j);
    TaskDialogIndirect(&c, nullptr, nullptr, nullptr);
    worker.join();
}

}  // namespace

bool setup_window(const fs::path& self, const fs::path& data, Answers answers) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (answers.game.empty() && !copy_complete(data / "game") && !ask_game({}, answers.game)) return false;
    for (;;) {
        Job j;
        run_job(j, self, data, answers);
        if (j.cancel) return false;
        if (j.code == kOk)
            return ask(TD_INFORMATION_ICON, L"Dead Space Extraction is ready", L"Start DeadSpaceExtraction.exe to play from now on.", L"Play", nullptr, L"Close") == kFirst;
        std::string id, reason, all;
        for (const std::string& l : j.said) {
            if (l.rfind("wrong-input ", 0) == 0) {
                const size_t sp = l.find(' ', 12);
                id = l.substr(12, sp - 12);
                reason = sp == std::string::npos ? "" : l.substr(sp + 1);
            }
            all += l + "\n";
        }
        if (id == "game") { if (!ask_game(reason, answers.game)) return false; }
        else if (id == "rpcs3") { if (!ask_rpcs3(reason, answers)) return false; }
        else if (j.code == kNoTools) { if (!ask_compiler(answers)) return false; }
        else if (ask(TD_ERROR_ICON, L"The setup did not finish", wide(all), L"Try again", nullptr, L"Close") != kFirst) return false;
    }
}

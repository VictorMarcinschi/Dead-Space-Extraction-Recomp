// User settings: settings.ini in the user data folder + the F10 settings overlay (see settings.hpp).
// Taken over from FoM's settings.cpp (2026-10-26) with R3's switches; FoM's in-game menu entries are
// left out (owner, 2026-11-03: a separate Windows window, not integrated into the game). Redrawn as a
// game-style overlay on 2026-11-04 (owner: "like the Special K one"): Direct2D / DirectWrite into a
// layered window over the dimmed game picture, driven by keyboard, mouse or controller.
#include <rfom/settings.hpp>
#include <rfom/runtime.hpp>
#include "modules.hpp"
#include "ui_paint.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <wincodec.h>
#include "settings_page.hpp"
#endif


namespace rfom::settings {
namespace {

enum class Kind { Bool, Choice, Number, Text };

// The user-facing switches. `def` is the value the runtime assumes when the key is absent (only
// values that differ from it are written). `spec`: Choice "value:label|value:label" (the label
// defaults to the value); Number "min:max:step[:label of the empty value]" (left / right steps, Enter
// types a value); Text the label of the empty value. `tab` is the overlay's section (kTabs), `hint`
// the line shown for the selected row. Add a row here when a new user-facing switch appears.
struct Setting {
    const char* key;    // environment name without RFOM_
    const char* label;
    Kind kind;
    const char* spec;
    const char* def;
    int tab;
    const char* hint;
};

const char* const kTabs[] = {"DISPLAY", "PICTURE", "PERFORMANCE", "INPUT & SOUND", "ADVANCED"};
constexpr int kTabCount = int(std::size(kTabs));

const Setting kSettings[] = {
    // DISPLAY
    {"DSE_FPS", "Frame rate in levels", Kind::Choice, ":60 fps|30:30 fps (the console's)", "", 0,
     "The console runs levels at 30 and menus at 60. 60 keeps levels at 60 too; game speed is unchanged."},
    {"RES_SCALE", "Internal resolution", Kind::Choice, "1:1x  1280x720|2:2x  2560x1440|3:3x  3840x2160|4:4x  5120x2880", "1", 0,
     "Renders the game at a multiple of the PS3's 1280x720. 3x is 4K. Not tested with this game yet."},
    {"FULLSCREEN", "Start in fullscreen", Kind::Bool, "", "0", 0, "Borderless fullscreen at start. F11 or Alt+Enter switches while playing."},
    {"VSYNC", "V-sync", Kind::Bool, "", "0", 0, "Waits for the display's refresh before showing a frame."},
    {"HDR", "HDR output", Kind::Bool, "", "0", 0, "Expands highlights to an HDR display's peak brightness. Needs HDR switched on in Windows."},
    {"HDR_SCENE", "HDR light from the game", Kind::Bool, "", "0", 0,
     "With HDR output: keeps the light the game computes above white, so lit surfaces keep detail and lamps stand out."},
    // PICTURE
    {"SAIL_PLAY", "Movies", Kind::Choice, ":play|0:skip", "", 1, "The logo movie at start and the outro. Skip goes straight to the title screen."},
    {"POSTAA", "Edge smoothing", Kind::Bool, "", "0", 1, "A post-process anti-aliasing pass after the game's own. Not tested with this game yet."},
    {"SHARPEN", "Sharpening", Kind::Number, "0.05:1:0.05:off", "", 1, "Sharpening strength from 0.05 to 1. Not tested with this game yet."},
    {"ANISO", "Anisotropic filtering", Kind::Choice, "0:off|2:2x|4:4x|8:8x|16:16x", "0", 1,
     "Sharper textures on surfaces seen at a grazing angle. Not tested with this game yet."},
    // PERFORMANCE
    {"VBLANK_LOCK", "Even frame pacing", Kind::Choice, ":on|0:off", "", 2,
     "Times each frame from the previous one, so frames stay evenly spaced under load. Off is the older pacing."},
    {"AUDIO_THREAD_PRIORITY", "Sound thread priority", Kind::Choice, ":raised|0:normal", "", 2,
     "Keeps the sound thread ahead of other work, so sound does not crackle while the PC is busy."},
    {"INDEX_CACHE", "Index cache", Kind::Choice, ":on|0:off", "", 2,
     "Keeps converted index lists on the GPU while their bytes are unchanged. Off reconverts every draw."},
    {"PRECOMPILE", "Prepare shaders at start", Kind::Bool, "", "1", 2,
     "Compiles every known shader before the game starts, so that play has no shader hitches."},
    // INPUT & SOUND
    {"PROMPTS", "Button prompts", Kind::Choice, "auto:follow the device|kbm:keyboard + mouse|xbox:Xbox|ps:PlayStation|0:the game's own (PS3)", "auto", 3,
     "Icons in the game's texts and prompts. Follow the device shows the keys or buttons of what you used last."},
    {"PAD_CLASSIC", "Controller layout", Kind::Choice, ":triggers shoot|1:shoulders shoot (PS3)", "", 3,
     "Triggers shoot: RT / R2 fires, LT / L2 reloads. The console's layout has both on the shoulder buttons."},
    {"PAD_GYRO", "Controller motion sensor", Kind::Bool, "", "0", 3,
     "Shake a DualShock 4 or DualSense for real where the game asks for it. Off: clicking a stick shakes."},
    {"DSE_MOUSE_SENS", "Mouse pointer speed", Kind::Number, "0.1:5:0.1", "1", 3, "How far the pointer and the reticule move per mouse count. 1 is one pixel."},
    {"PAD_DEADZONE", "Controller dead zone", Kind::Number, "0.01:0.5:0.01:raw", "", 3,
     "Radial dead zone of Xbox controllers as a fraction of the stick's travel. Raw passes the stick on unchanged."},
    {"RUMBLE", "Controller rumble", Kind::Number, "0:1:0.1", "1", 3, "Rumble strength. 0 never rumbles."},
    {"AUDIO_DEVICE", "Audio device", Kind::Text, "Windows default", "", 3, "Part of the output device's name. Empty follows the Windows default device."},
    // ADVANCED: switches for trouble and for tests
    {"NO_KBM", "Ignore keyboard and mouse", Kind::Bool, "", "0", 4, "The game reads the controller only and leaves the mouse to Windows."},
    {"DSE_MOUSE_POINTER", "Mouse moves the pointer", Kind::Choice, ":on|0:off", "", 4, "Off: the pointer and the reticule follow the controller's stick only."},
    {"DSE_QUIT", "Quit button in the main menu", Kind::Choice, ":on|0:off", "", 4, "Adds QUIT TO DESKTOP next to BACK in the game's main menu."},
    {"MSGDIALOG_UI", "System messages in a window", Kind::Bool, "", "0", 4,
     "Shows the console's messages (saving, overwriting) and waits for your answer. Off: they are answered with yes."},
    {"DSE_FPS_FALLBACK", "Fall back to a steady 30", Kind::Choice, ":on|0:off", "", 4, "When a level cannot hold 60 frames per second it runs at an even 30 for a while."},
    {"GPU", "Graphics card", Kind::Text, "Fastest one", "", 4, "Part of the card's name, for example AMD or Intel. Empty picks the fastest card."},
    {"INDEX_CACHE_MB", "Index cache size", Kind::Number, "64:4096:64:1024 MB", "", 4, "Video memory for converted index lists, in MB. Less for cards with little memory."},
    {"DEPTH_FEEDBACK_SKIP", "Skip depth feedback draws", Kind::Bool, "", "0", 4, "Leaves out effects that read the depth buffer they write to. A test for wrong smoke or glow."},
    {"DRED", "Graphics crash report", Kind::Bool, "", "0", 4, "Writes what the graphics card was doing into the log when it stops responding. Costs some speed."},
    {"*", "Other switches", Kind::Text, "KEY=value; KEY=value", "", 4, "Any other RFOM_ switch, without the prefix, separated by semicolons. README.md and docs list them."},
};
constexpr char kOther[] = "*";  // the row of the switches without one of their own (g_extra)

std::mutex g_mutex;
std::string g_user_root;
std::map<std::string, std::string> g_extra;  // keys of the file we do not know: kept as they were
std::set<std::string> g_outside;              // switches set in the environment, not by settings.ini (they win)
std::atomic<bool> g_dialog_open{false};

std::string env_name(const char* key) { return std::string("RFOM_") + key; }

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) b++;
    return s.substr(b);
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> v;
    for (size_t p = 0; p <= s.size();) {
        size_t q = s.find(sep, p);
        if (q == std::string::npos) q = s.size();
        v.push_back(s.substr(p, q - p));
        p = q + 1;
    }
    return v;
}

std::string other_switches() {
    std::string s;
    for (const auto& [k, v] : g_extra)
        if (!v.empty()) s += (s.empty() ? "" : "; ") + k + "=" + v;
    return s;
}

bool known(const std::string& key) {
    for (const Setting& s : kSettings)
        if (key == s.key) return true;
    return false;
}

// The value the runtime sees now: the environment (explicit, or set by load / save), else absent.
std::string effective(const Setting& s) {
    if (std::string(s.key) == kOther) return other_switches();
    const char* e = std::getenv(env_name(s.key).c_str());
    return e ? e : "";
}

std::map<std::string, std::string> read_file(const std::filesystem::path& path) {
    std::map<std::string, std::string> kv;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k.rfind("RFOM_", 0) == 0) k = k.substr(5);
        for (char& c : k) c = char(std::toupper(u8(c)));
        kv[k] = v;
    }
    return kv;
}

void set_env(const std::string& key, const std::string& value) {
#ifdef _WIN32
    _putenv_s(env_name(key.c_str()).c_str(), value.c_str());  // "" removes the variable
#else
    if (value.empty()) unsetenv(env_name(key.c_str()).c_str());
    else setenv(env_name(key.c_str()).c_str(), value.c_str(), 1);
#endif
}

// The "Other switches" row back into g_extra; switches no longer in it leave the environment. (g_mutex held)
void set_other_switches(const std::string& text) {
    std::map<std::string, std::string> now;
    for (const std::string& item : split(text, ';')) {
        const size_t eq = item.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(item.substr(0, eq)), v = trim(item.substr(eq + 1));
        for (char& c : k) c = char(std::toupper(u8(c)));
        if (k.rfind("RFOM_", 0) == 0) k = k.substr(5);
        if (k.empty() || v.empty() || known(k) || k.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos) {
            log(Log::Warn, "settings: other switches: \"%s\" left out%s", item.c_str(), known(k) ? " (it has a row of its own)" : "");
            continue;
        }
        now[k] = v;
    }
    for (const auto& [k, v] : g_extra)
        if (!now.count(k)) set_env(k, "");
    for (const auto& [k, v] : now) set_env(k, v);
    g_extra = std::move(now);
}

bool write_file(const std::filesystem::path& path, const std::map<std::string, std::string>& values) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::trunc);
    if (!out) return false;
    out << "# Dead Space Extraction (rfom) settings. KEY=value, one per line; the keys are the RFOM_* switches\n"
           "# without the prefix (see README.md). An RFOM_* variable in the environment wins.\n"
           "# Edited by the F10 settings window; most settings apply at the next start.\n";
    for (const Setting& s : kSettings) {
        if (std::string(s.key) == kOther) continue;
        auto it = values.find(s.key);
        if (it != values.end() && !it->second.empty()) out << s.key << "=" << it->second << "\n";
    }
    for (const auto& [k, v] : g_extra)
        if (!v.empty()) out << k << "=" << v << "\n";
    return bool(out);
}

}  // namespace

std::string file_path() { return (std::filesystem::path(g_user_root.empty() ? "userdata" : g_user_root) / "settings.ini").string(); }

void load(const std::string& user_root) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_user_root = user_root;
    // RFOM_SETTINGS_KEYS: the keys this process put into the environment from the file. The exitspawn
    // relaunch inherits them; they are the file's, not explicit variables, so the file applies again.
    const char* m = std::getenv("RFOM_SETTINGS_KEYS");
    const std::vector<std::string> inherited = split(m ? m : "", ',');
    auto from_file = [&](const std::string& k) { return std::find(inherited.begin(), inherited.end(), k) != inherited.end(); };
    const std::filesystem::path path = file_path();
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    const auto kv = exists ? read_file(path) : std::map<std::string, std::string>{};
    for (const Setting& s : kSettings)
        if (std::getenv(env_name(s.key).c_str()) && !from_file(s.key)) g_outside.insert(s.key);
    for (const std::string& k : inherited)  // the file no longer has it (saved as the default since)
        if (!k.empty()) {
            auto it = kv.find(k);
            if (it == kv.end() || it->second.empty()) set_env(k, "");
        }
    u32 applied = 0, overridden = 0;
    std::string keys;
    for (const auto& [k, v] : kv) {
        if (!known(k)) g_extra[k] = v;
        if (v.empty()) continue;
        if (std::getenv(env_name(k.c_str()).c_str()) && !from_file(k)) { overridden++; continue; }
        set_env(k, v);
        keys += (keys.empty() ? "" : ",") + k;
        applied++;
    }
    set_env("SETTINGS_KEYS", keys);
    if (exists)
        log(Log::Info, "settings: %u from %s applied (%u set by the environment instead; F10 in the game window edits them)", applied,
            path.string().c_str(), overridden);
}

bool dialog_open() { return g_dialog_open.load(std::memory_order_relaxed); }

#ifdef _WIN32
using namespace ui;
namespace {
using Microsoft::WRL::ComPtr;

// ---- the overlay's state and logic (no drawing) ----

struct Choice { std::string value, label; };
std::vector<Choice> parse_choices(const std::string& spec) {
    std::vector<Choice> v;
    for (const std::string& item : split(spec, '|')) {
        const size_t colon = item.find(':');
        if (colon == std::string::npos) v.push_back({item, item});
        else v.push_back({item.substr(0, colon), item.substr(colon + 1)});
    }
    return v;
}

struct NumSpec {
    double lo = 0, hi = 1, step = 0.1;
    bool has_empty = false;
    std::string empty;
};
NumSpec num_spec(const Setting& s) {
    NumSpec n;
    const auto p = split(s.spec, ':');
    if (p.size() >= 3) n.lo = std::atof(p[0].c_str()), n.hi = std::atof(p[1].c_str()), n.step = std::atof(p[2].c_str());
    if (p.size() >= 4) n.has_empty = true, n.empty = p[3];
    return n;
}
bool parse_num(const std::string& s, double& v) {
    char* e = nullptr;
    v = std::strtod(s.c_str(), &e);
    return !s.empty() && e && *e == 0;
}
std::string fmt_num(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.3f", v);
    std::string s = b;
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s == "-0" ? "0" : s;
}

enum Key { K_UP, K_DOWN, K_LEFT, K_RIGHT, K_OK, K_BACK, K_SAVE, K_DEFAULT, K_PREV, K_NEXT };
enum class Act { None, Close, Save, Exit };
enum HitKind { H_TAB, H_ROW, H_LEFT, H_RIGHT, H_BUTTON, H_MODAL, H_DEVICE };
enum { kBtnExit = 0, kBtnCancel = 1, kBtnSave = 2 };
struct Hit {
    D2D1_RECT_F r;
    HitKind kind;
    int a;
};
}  // namespace

struct Ui {
    std::vector<std::string> val, orig;  // per kSettings entry; the runtime's default when unset
    std::vector<char> outside;           // set in the environment: wins over the file
    int tab = 0, focus = 0;              // focus: a row of the tab, then the buttons (rows + kBtn*)
    bool editing = false;
    std::string edit;
    int modal = 0, modal_focus = 1;  // 1 exit to desktop, 2 discard changes; focus 0 = the action, 1 = back
    // modal 3: a system message of the game (show_message): only its box is drawn. msg_buttons: 0 none (stays
    // until the game closes it), 1 YES / NO, 2 OK, 3 a notice the player dismisses. msg_result: 1 yes / ok,
    // 2 no, 3 dismissed, 0 closed by the game.
    std::string msg_text;
    int msg_buttons = 0, msg_result = 0;
    // modal 4: the control map (F1): `device` is the one shown (pad0_active_device() kind)
    u32 device = 1;
    bool device_chosen = false;      // picked by hand: no longer follows the input
    bool embedded = false;           // a page of the launcher: no EXIT TO DESKTOP
    bool pad = false;                // the last input came from the controller: its prompts in the header
    u32 pad_kind = 2;                // pad0_active_device() kind: 3 = PlayStation symbols
    std::vector<Hit> hits;           // filled by paint(), in logical units
};

namespace {
void init_ui(Ui& u) {
    for (const Setting& s : kSettings) {
        const std::string v = effective(s);
        u.val.push_back(v.empty() ? s.def : v);
        u.outside.push_back(g_outside.count(s.key) ? 1 : 0);
    }
    u.orig = u.val;
}

std::vector<int> rows_of(int tab) {
    std::vector<int> r;
    for (int i = 0; i < int(std::size(kSettings)); i++)
        if (kSettings[i].tab == tab) r.push_back(i);
    return r;
}
int focused_setting(const Ui& u) {
    const auto r = rows_of(u.tab);
    return u.focus >= 0 && u.focus < int(r.size()) ? r[size_t(u.focus)] : -1;
}
int dirty(const Ui& u, int tab = -1) {
    int n = 0;
    for (size_t i = 0; i < u.val.size(); i++)
        if (u.val[i] != u.orig[i] && (tab < 0 || kSettings[i].tab == tab)) n++;
    return n;
}
bool is_on(const std::string& v) { return !v.empty() && v != "0"; }

void step(Ui& u, int i, int dir) {
    const Setting& s = kSettings[i];
    std::string& v = u.val[size_t(i)];
    switch (s.kind) {
    case Kind::Bool: v = is_on(v) ? "0" : "1"; break;
    case Kind::Choice: {
        const auto c = parse_choices(s.spec);
        int k = 0;
        for (size_t j = 0; j < c.size(); j++)
            if (c[j].value == v) k = int(j);
        v = c[size_t((k + dir + int(c.size())) % int(c.size()))].value;
        break;
    }
    case Kind::Number: {
        const NumSpec n = num_spec(s);
        double x = 0;
        if (!parse_num(v, x)) {  // empty: up to the minimum
            if (dir > 0 || !n.has_empty) v = fmt_num(n.lo);
            break;
        }
        x = n.lo + std::round((x + dir * n.step - n.lo) / n.step) * n.step;
        v = x < n.lo - 1e-9 ? (n.has_empty ? "" : fmt_num(n.lo)) : fmt_num(std::min(x, n.hi));
        break;
    }
    case Kind::Text: break;
    }
}
void activate(Ui& u, int i) {
    if (kSettings[i].kind == Kind::Bool || kSettings[i].kind == Kind::Choice) return step(u, i, +1);
    u.editing = true;
    u.edit = u.val[size_t(i)];
}
void commit_edit(Ui& u) {
    const int i = focused_setting(u);
    u.editing = false;
    if (i < 0) return;
    const Setting& s = kSettings[i];
    const std::string t = trim(u.edit);
    double x;
    if (s.kind == Kind::Number && !(t.empty() ? (num_spec(s).has_empty || !*s.def) : parse_num(t, x))) return;  // not a number: kept
    u.val[size_t(i)] = t;
}

Act close_request(Ui& u) {
    if (!dirty(u)) return Act::Close;
    u.modal = 2;
    u.modal_focus = 1;
    return Act::None;
}

// The control map's devices: keyboard + mouse, Xbox (also any other pad), PlayStation.
void cycle_device(Ui& u, int dir) {
    const u32 at = u.device <= 1 ? 0 : u.device == 3 ? 2 : 1;
    static const u32 order[3] = {1, 2, 3};
    u.device = order[(at + u32(3 + dir)) % 3];
    u.device_chosen = true;
}

Act press(Ui& u, Key k) {
    if (u.modal == 4) {
        if (k == K_BACK || k == K_OK) return Act::Close;
        if (k == K_LEFT || k == K_PREV) cycle_device(u, -1);
        if (k == K_RIGHT || k == K_NEXT) cycle_device(u, +1);
        return Act::None;
    }
    if (u.modal == 3) {  // the game's message: the answer closes it
        if (u.msg_buttons == 0) return Act::None;
        if (u.msg_buttons == 1) {
            if (k == K_LEFT || k == K_RIGHT || k == K_UP || k == K_DOWN) { u.modal_focus ^= 1; return Act::None; }
            if (k == K_BACK) { u.msg_result = 2; return Act::Close; }
            if (k == K_OK) { u.msg_result = u.modal_focus == 0 ? 1 : 2; return Act::Close; }
            return Act::None;
        }
        if (k == K_OK || k == K_BACK) { u.msg_result = u.msg_buttons == 3 ? 3 : 1; return Act::Close; }
        return Act::None;
    }
    if (u.modal) {
        if (k == K_LEFT || k == K_RIGHT || k == K_UP || k == K_DOWN) u.modal_focus ^= 1;
        else if (k == K_BACK) u.modal = 0;
        else if (k == K_OK) {
            if (u.modal_focus == 0) return u.modal == 1 ? Act::Exit : Act::Close;
            u.modal = 0;
        }
        return Act::None;
    }
    if (u.editing) {
        if (k == K_OK || k == K_SAVE) commit_edit(u);
        else if (k == K_BACK) u.editing = false;
        if (k != K_SAVE) return Act::None;
    }
    const int n = int(rows_of(u.tab).size()), i = focused_setting(u);
    switch (k) {
    case K_UP: u.focus = u.focus >= n ? n - 1 : std::max(0, u.focus - 1); break;
    case K_DOWN: u.focus = u.focus < n - 1 ? u.focus + 1 : u.focus < n ? n + kBtnSave : u.focus; break;
    case K_LEFT:
        if (i >= 0) step(u, i, -1);
        else if (u.focus > n + (u.embedded ? kBtnCancel : kBtnExit)) u.focus--;
        break;
    case K_RIGHT:
        if (i >= 0) step(u, i, +1);
        else if (u.focus < n + kBtnSave) u.focus++;
        break;
    case K_OK:
        if (i >= 0) activate(u, i);
        else if (u.focus == n + kBtnExit) u.modal = 1, u.modal_focus = 1;
        else if (u.focus == n + kBtnCancel) return close_request(u);
        else return Act::Save;
        break;
    case K_BACK: return close_request(u);
    case K_SAVE: return Act::Save;
    case K_DEFAULT:
        if (i >= 0) u.val[size_t(i)] = kSettings[i].def;
        break;
    case K_PREV:
    case K_NEXT: {
        const bool on_buttons = u.focus >= n;
        u.tab = (u.tab + (k == K_NEXT ? 1 : kTabCount - 1)) % kTabCount;
        const int m = int(rows_of(u.tab).size());
        u.focus = on_buttons ? m + (u.focus - n) : std::min(u.focus, m - 1);
        break;
    }
    }
    return Act::None;
}

std::wstring describe(const Ui& u) {
    const int i = focused_setting(u);
    if (u.editing) return L"Type a value. Enter keeps it, Esc cancels.";
    if (i >= 0) {
        std::string d = kSettings[i].hint;
        if (u.outside[size_t(i)]) d += std::string("  RFOM_") + kSettings[i].key + " is set for this run outside settings.ini and wins over the file.";
        return widen(d);
    }
    const int b = u.focus - int(rows_of(u.tab).size());
    if (b == kBtnExit) return L"Closes the game. Progress since the last checkpoint is lost.";
    if (b == kBtnCancel) return u.embedded ? L"Goes back and keeps the settings as they were." : L"Closes this window and keeps the settings as they were.";
    return u.embedded ? L"Writes settings.ini. PLAY starts the game with them." : L"Writes settings.ini. Most changes apply the next time the game starts.";
}

void save_values(const Ui& u) {
    std::map<std::string, std::string> values;
    std::string other;
    for (size_t i = 0; i < std::size(kSettings); i++)  // the runtime's default: not written, variable removed
        if (std::string(kSettings[i].key) == kOther) other = u.val[i];
        else values[kSettings[i].key] = u.val[i] == kSettings[i].def ? "" : u.val[i];
    std::lock_guard<std::mutex> lk(g_mutex);
    set_other_switches(other);
    std::string keys;
    for (const auto& [k, v] : values) {
        set_env(k, v);
        if (!v.empty()) keys += (keys.empty() ? "" : ",") + k;
    }
    for (const auto& [k, v] : g_extra)
        if (!v.empty()) keys += (keys.empty() ? "" : ",") + k;
    set_env("SETTINGS_KEYS", keys);
    const std::filesystem::path path = file_path();
    if (write_file(path, values)) log(Log::Info, "settings: saved to %s (most settings apply at the next start)", path.string().c_str());
    else log(Log::Warn, "settings: cannot write %s", path.string().c_str());
}

// ---- drawing (Direct2D / DirectWrite, logical units: the panel is kW x kH) ----

constexpr float kW = 980, kH = 700, kHead = 88, kFoot = 76, kTabW = 224, kRowH = 38, kRowStep = 41;
// A keyboard key cap or a controller face button ("@A" / "@B" / "@X" / "@Y"), right edge at `right`;
// returns its width.
float glyph(Painter& p, const std::wstring& k, float right, float cy, u32 kind) {
    if (k.size() == 2 && k[0] == L'@') {
        struct Face { wchar_t xbox; const wchar_t* ps; u32 xbox_col, ps_col; };
        static const Face faces[] = {{L'A', L"✕", 0x6CC04A, 0x7FA8E6}, {L'B', L"○", 0xE5484D, 0xE76D72},
                                     {L'X', L"□", 0x3B8EEA, 0xD68CC8}, {L'Y', L"△", 0xF2C744, 0x46C2A6}};
        const Face& f = faces[k[1] == L'A' ? 0 : k[1] == L'B' ? 1 : k[1] == L'X' ? 2 : 3];
        const bool ps = kind == 3;
        p.dot(right - 10, cy, 10, col(0x252A30));
        p.rt->DrawEllipse(D2D1::Ellipse({right - 10, cy}, 9.5f, 9.5f), p.b(col(0xFFFFFF, .16f)), 1);
        p.text(ps ? std::wstring(f.ps) : std::wstring(1, f.xbox), {right - 20, cy - 11, right, cy + 10},
               ps ? Font{L"Segoe UI Symbol", 15, DWRITE_FONT_WEIGHT_BOLD} : Font{L"Bahnschrift", 13, DWRITE_FONT_WEIGHT_BOLD},
               col(ps ? f.ps_col : f.xbox_col), DWRITE_TEXT_ALIGNMENT_CENTER);
        return 20;
    }
    const bool arrows = k[0] >= 0x2190 && k[0] <= 0x2193;  // the arrow pairs: a larger symbol font
    const Font& f = arrows ? Font{L"Segoe UI Symbol", 14, DWRITE_FONT_WEIGHT_BOLD} : kKeycap;
    const float w = std::max(22.f, p.measure(k, f) + 12);
    const D2D1_RECT_F r{right - w, cy - 10, right, cy + 10};
    p.fill(r, col(0xFFFFFF, .07f), 4);
    p.frame(r, col(0xFFFFFF, .22f), 4);
    p.text(k, {r.left, r.top - (arrows ? 1.f : 0.f), r.right, r.bottom}, f, col(kText), DWRITE_TEXT_ALIGNMENT_CENTER);
    return w;
}

void draw_hints(Painter& p, const Ui& u) {
    struct H { std::vector<std::wstring> keys; const wchar_t* label; };
    std::vector<H> hs;
    if (u.pad) {
        const bool ps = u.pad_kind == 3;
        hs = {{{ps ? L"L1" : L"LB", ps ? L"R1" : L"RB"}, L"Section"}, {{L"@A"}, L"Change"}, {{L"@X"}, L"Default"}, {{L"@Y"}, L"Save"},
              {{L"@B"}, L"Close"}};
    } else {
        hs = {{{L"↑↓"}, L"Select"}, {{L"←→"}, L"Change"}, {{L"Enter"}, L"Edit"}, {{L"Tab"}, L"Section"},
              {{L"Del"}, L"Default"}, {{L"Esc"}, L"Close"}};
    }
    float x = kW - 32;
    const float cy = 46;
    for (auto it = hs.rbegin(); it != hs.rend(); ++it) {
        const float lw = p.measure(it->label, kSmall);
        p.text(it->label, {x - lw, cy - 12, x, cy + 12}, kSmall, col(kText2));
        x -= lw + 7;
        for (auto k = it->keys.rbegin(); k != it->keys.rend(); ++k) x -= glyph(p, *k, x, cy, u.pad_kind) + 4;
        x -= 14;
    }
}

void button(Painter& p, Ui& u, D2D1_RECT_F r, const wchar_t* label, int style, bool focus, HitKind kind, int id) {
    D2D1_COLOR_F fill, edge, txt;
    if (style == 0) {  // primary
        fill = col(focus ? kAccentHi : kAccent), edge = focus ? col(0xFFFFFF, .85f) : col(kAccent), txt = col(0x15181B);
    } else if (style == 2) {  // danger
        fill = col(kDanger, focus ? .9f : .12f), edge = col(kDanger, .75f), txt = focus ? col(0xFFFFFF) : col(0xF0A9A6);
    } else {
        fill = col(0xFFFFFF, focus ? .16f : .06f), edge = focus ? col(kAccent) : col(0xFFFFFF, .16f), txt = col(kText);
    }
    p.fill(r, fill, 5);
    p.frame(r, edge, 5, focus ? 2.f : 1.f);
    p.text(label, r, kCaps, txt, DWRITE_TEXT_ALIGNMENT_CENTER, 1.2f);
    u.hits.push_back({r, kind, id});
}

void draw_row(Painter& p, Ui& u, int i, int r, float y) {
    const Setting& s = kSettings[i];
    const std::string& v = u.val[size_t(i)];
    const bool sel = u.focus == r && !u.modal, editing = sel && u.editing;
    const float cx0 = kTabW + 32, cx1 = kW - 32, vx1 = cx1 - 12, vx0 = vx1 - 300, cy = y + kRowH / 2;
    const D2D1_RECT_F row{cx0 - 12, y, cx1, y + kRowH};
    if (sel) {
        p.fill(row, col(kAccent, .13f), 4);
        p.fill({cx0 - 12, y + 7, cx0 - 9, y + kRowH - 7}, col(kAccent));
    }
    p.text(widen(s.label), {cx0, y, vx0 - 24, y + kRowH}, sel ? kLabelSel : kLabel, col(sel ? 0xFFFFFF : kText));
    if (v != u.orig[size_t(i)]) p.dot(vx0 - 12, cy, 3.5f, col(kAccent));  // changed, not saved yet
    u.hits.push_back({row, H_ROW, r});
    if (s.kind == Kind::Bool) {
        const bool on = is_on(v);
        p.fill({vx1 - 46, cy - 11, vx1, cy + 11}, col(on ? kAccent : kTrack), 11);
        p.dot(on ? vx1 - 11 : vx1 - 35, cy, 8, col(on ? 0x14171A : 0x8A9097));
        p.text(on ? L"ON" : L"OFF", {vx0, y, vx1 - 58, y + kRowH}, kValue, col(on ? kText : kText2), DWRITE_TEXT_ALIGNMENT_TRAILING, 1);
    } else if (s.kind == Kind::Text || editing) {
        const D2D1_RECT_F box{vx0, y + 5, vx1, y + kRowH - 5};
        p.fill(box, col(0x07090B, .9f), 4);
        p.frame(box, editing ? col(kAccent) : col(0xFFFFFF, .12f), 4, editing ? 1.5f : 1.f);
        const std::wstring t = widen(editing ? u.edit : v);
        const std::wstring empty = widen(s.kind == Kind::Text ? s.spec : num_spec(s).empty);
        const float tw = p.text(t.empty() && !editing ? empty : t, {vx0 + 10, y, vx1 - 10, y + kRowH}, t.empty() && !editing ? kFieldEmpty : kField,
                                col(t.empty() && !editing ? kText3 : kText));
        if (editing) {
            const float x = std::min(vx0 + 11 + tw, vx1 - 10);
            p.line(x, cy - 9, x, cy + 9, col(kAccentHi), 1.5f);
        }
    } else {  // Choice / Number: < value > with a position bar under the value
        const D2D1_COLOR_F arrow = sel ? col(kAccentHi) : col(kText3);
        p.chevron(vx0 + 10, cy - 2, -1, arrow);
        p.chevron(vx1 - 10, cy - 2, +1, arrow);
        std::wstring t;
        float frac = -1;
        int k = 0, n = 0;
        if (s.kind == Kind::Choice) {
            const auto c = parse_choices(s.spec);
            n = int(c.size());
            for (size_t j = 0; j < c.size(); j++)
                if (c[j].value == v) k = int(j), t = widen(c[j].label);
            if (t.empty()) t = widen(v);
        } else {
            const NumSpec ns = num_spec(s);
            double x;
            t = widen(v.empty() ? ns.empty : v);
            frac = parse_num(v, x) ? float(std::clamp((x - ns.lo) / (ns.hi - ns.lo), 0.0, 1.0)) : 0.f;
        }
        p.text(t, {vx0 + 26, y + 1, vx1 - 26, y + kRowH - 8}, kValue, col(v.empty() && s.kind == Kind::Number ? kText2 : sel ? 0xFFFFFF : kText),
               DWRITE_TEXT_ALIGNMENT_CENTER, .5f);
        if (n > 0) {
            const float gap = 4, w = std::min(26.f, (vx1 - vx0 - 80 - gap * float(n - 1)) / float(n)), total = w * float(n) + gap * float(n - 1);
            float x = (vx0 + vx1 - total) / 2;
            for (int j = 0; j < n; j++, x += w + gap) p.fill({x, y + kRowH - 7, x + w, y + kRowH - 4}, col(j == k ? kAccent : kTrack), 1.5f);
        } else {
            const D2D1_RECT_F tr{vx0 + 40, y + kRowH - 7, vx1 - 40, y + kRowH - 4};
            p.fill(tr, col(kTrack), 1.5f);
            if (frac > 0) p.fill({tr.left, tr.top, tr.left + (tr.right - tr.left) * frac, tr.bottom}, col(kAccent), 1.5f);
        }
        u.hits.push_back({{vx0 - 4, y, vx0 + 26, y + kRowH}, H_LEFT, r});
        u.hits.push_back({{vx1 - 26, y, vx1 + 4, y + kRowH}, H_RIGHT, r});
    }
}

void paint_controls(Painter& p, Ui& u) {
    const D2D1_RECT_F panel{0, 0, kW, kH};
    p.gradient(panel, {0, 0}, {0, kH}, col(0x1A1F24, .96f), col(0x0C0E11, .97f), 10);
    p.frame(panel, col(0xFFFFFF, .09f), 10);
    p.text(L"DEAD SPACE EXTRACTION", {36, 12, 500, 30}, {L"Bahnschrift", 13, DWRITE_FONT_WEIGHT_SEMI_BOLD}, col(kAccent), DWRITE_TEXT_ALIGNMENT_LEADING, 3.f);
    p.text(L"CONTROLS", {34, 28, 400, 70}, {L"Bahnschrift", 32, DWRITE_FONT_WEIGHT_BOLD}, col(kText), DWRITE_TEXT_ALIGNMENT_LEADING, 1.f);
    p.gradient({0, 80, kW, 82}, {0, 0}, {kW * .7f, 0}, col(kAccent, .9f), col(kAccent, 0));
    static const std::pair<u32, const wchar_t*> tabs[] = {{3, L"PLAYSTATION"}, {2, L"XBOX"}, {1, L"KEYBOARD + MOUSE"}};
    float x = kW - 32;
    for (const auto& [d, name] : tabs) {
        const float w = p.measure(name, kCaps, 1.f) + 28;
        const D2D1_RECT_F r{x - w, 28, x, 62};
        const bool sel = d == u.device || (d == 2 && u.device == 4);
        p.fill(r, col(sel ? kAccent : 0xFFFFFF, sel ? .2f : .04f), 5);
        p.frame(r, sel ? col(kAccent) : col(0xFFFFFF, .14f), 5, sel ? 1.5f : 1.f);
        p.text(name, r, kCaps, col(sel ? kAccentHi : kText2), DWRITE_TEXT_ALIGNMENT_CENTER, 1.f);
        u.hits.push_back({r, H_DEVICE, int(d)});
        x -= w + 8;
    }
    paint_control_map(p, u.device, {32, 98, kW - 32, kH - 44});
    std::wstring foot = u.pad ? (u.pad_kind == 3 ? L"○  back     L1 / R1  other device" : L"B  back     LB / RB  other device")
                              : (u.embedded ? L"Esc  back     ← →  other device" : L"F1 or Esc  back to the game     ← →  other device");
    if (u.device <= 1) foot += L"     Keys can be changed in keybindings.txt";
    p.text(foot, {32, kH - 38, kW - 32, kH - 12}, kSmall, col(kText2), DWRITE_TEXT_ALIGNMENT_CENTER);
}

void paint(ID2D1RenderTarget* rt, Ui& u) {
    Painter p{rt};
    if (FAILED(rt->CreateSolidColorBrush(col(0), p.br.GetAddressOf()))) return;
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    u.hits.clear();
    if (u.modal == 4) return paint_controls(p, u);
    const D2D1_RECT_F panel{0, 0, kW, kH};
    if (u.modal == 3) {  // a system message of the game: the box alone, over the dimmed picture
        const D2D1_RECT_F box{kW / 2 - 330, kH / 2 - 130, kW / 2 + 330, kH / 2 + 130};
        p.fill(box, col(0x15191D, .97f), 8);
        p.frame(box, col(kAccent, .5f), 8);
        p.fill({box.left + 10, box.top, box.right - 10, box.top + 3}, col(kAccent));
        p.text(L"DEAD SPACE EXTRACTION", {box.left + 32, box.top + 20, box.right - 32, box.top + 40}, {L"Bahnschrift", 13, DWRITE_FONT_WEIGHT_SEMI_BOLD},
               col(kAccent), DWRITE_TEXT_ALIGNMENT_LEADING, 3.f);
        const float bottom = u.msg_buttons ? box.bottom - 80 : box.bottom - 24;
        p.text(widen(u.msg_text), {box.left + 32, box.top + 52, box.right - 32, bottom}, {L"Segoe UI", 16}, col(kText), DWRITE_TEXT_ALIGNMENT_LEADING, 0, true);
        if (u.msg_buttons == 1) {
            button(p, u, {box.left + 32, box.bottom - 64, box.left + 232, box.bottom - 24}, L"YES", 0, u.modal_focus == 0, H_MODAL, 0);
            button(p, u, {box.right - 232, box.bottom - 64, box.right - 32, box.bottom - 24}, L"NO", 1, u.modal_focus == 1, H_MODAL, 1);
        } else if (u.msg_buttons) {
            button(p, u, {box.right - 232, box.bottom - 64, box.right - 32, box.bottom - 24}, L"OK", 0, true, H_MODAL, 0);
        }
        return;
    }
    p.gradient(panel, {0, 0}, {0, kH}, col(0x1A1F24, .96f), col(0x0C0E11, .97f), 10);
    rt->PushAxisAlignedClip({0, kH - kFoot, kW, kH}, D2D1_ANTIALIAS_MODE_ALIASED);  // footer: darker, the panel's round corners
    p.fill({0, kH - kFoot - 20, kW, kH}, col(0x000000, .28f), 10);
    rt->PopAxisAlignedClip();
    p.fill({0, kHead, kTabW, kH - kFoot}, col(0x000000, .18f));
    p.frame(panel, col(0xFFFFFF, .09f), 10);

    // header
    p.text(L"DEAD SPACE EXTRACTION", {36, 16, 500, 34}, {L"Bahnschrift", 13, DWRITE_FONT_WEIGHT_SEMI_BOLD}, col(kAccent), DWRITE_TEXT_ALIGNMENT_LEADING, 3.f);
    p.text(L"PC SETTINGS", {34, 32, 500, 74}, {L"Bahnschrift", 32, DWRITE_FONT_WEIGHT_BOLD}, col(kText), DWRITE_TEXT_ALIGNMENT_LEADING, 1.f);
    p.gradient({0, kHead - 1, kW, kHead + 1}, {0, 0}, {kW * .7f, 0}, col(kAccent, .9f), col(kAccent, 0));
    draw_hints(p, u);

    // sections
    for (int t = 0; t < kTabCount; t++) {
        const float y = kHead + 22 + float(t) * 50;
        const D2D1_RECT_F r{0, y, kTabW, y + 44};
        const bool sel = t == u.tab;
        if (sel) {
            p.gradient(r, {0, 0}, {kTabW, 0}, col(kAccent, .2f), col(kAccent, .02f));
            p.fill({0, y, 4, y + 44}, col(kAccent));
        }
        p.text(widen(kTabs[t]), {32, y, kTabW - 30, y + 44}, kCaps, col(sel ? kAccentHi : kText2), DWRITE_TEXT_ALIGNMENT_LEADING, 1.5f);
        if (dirty(u, t)) p.dot(kTabW - 22, y + 22, 3.5f, col(kAccent));
        u.hits.push_back({r, H_TAB, t});
    }
    p.line(kTabW, kHead + 1, kTabW, kH - kFoot, col(0xFFFFFF, .06f));

    // the section's rows and the selected row's description
    const float cx0 = kTabW + 32, cx1 = kW - 32;
    p.text(widen(kTabs[u.tab]), {cx0, kHead + 16, cx1, kHead + 50}, {L"Bahnschrift", 22, DWRITE_FONT_WEIGHT_SEMI_BOLD}, col(kText),
           DWRITE_TEXT_ALIGNMENT_LEADING, 1.5f);
    p.text(u.embedded ? L"Used when the game starts" : L"Changes apply the next time the game starts", {cx0, kHead + 16, cx1, kHead + 50}, kTiny, col(kText3), DWRITE_TEXT_ALIGNMENT_TRAILING);
    const auto rows = rows_of(u.tab);
    for (size_t r = 0; r < rows.size(); r++) draw_row(p, u, rows[r], int(r), kHead + 62 + float(r) * kRowStep);
    const float dy = kH - kFoot - 56;
    p.fill({cx0 - 12, dy, cx1, dy + 46}, col(0xFFFFFF, .035f), 6);
    p.text(describe(u), {cx0, dy + 3, cx1 - 12, dy + 43}, kSmall, col(kText2), DWRITE_TEXT_ALIGNMENT_LEADING, 0, true);

    // footer
    const float fy = kH - kFoot + 18, bh = 40;
    const int n = int(rows.size()), btn = u.focus - n;
    if (!u.embedded) button(p, u, {32, fy, 232, fy + bh}, L"EXIT TO DESKTOP", 2, btn == kBtnExit && !u.modal, H_BUTTON, kBtnExit);
    button(p, u, {kW - 344, fy, kW - 194, fy + bh}, L"CANCEL", 1, btn == kBtnCancel && !u.modal, H_BUTTON, kBtnCancel);
    button(p, u, {kW - 182, fy, kW - 32, fy + bh}, L"SAVE", 0, btn == kBtnSave && !u.modal, H_BUTTON, kBtnSave);
    const int d = dirty(u);
    p.text(d ? std::to_wstring(d) + (d == 1 ? L" unsaved change" : L" unsaved changes") : std::wstring(L"No unsaved changes"),
           {256, fy, kW - 368, fy + 20}, kSmall, col(d ? kAccentHi : kText3), DWRITE_TEXT_ALIGNMENT_CENTER);
    p.text(widen(file_path()), {256, fy + 20, kW - 368, fy + 40}, kTiny, col(kText3), DWRITE_TEXT_ALIGNMENT_CENTER);

    if (u.modal) {  // confirmation: exit to desktop / discard changes
        p.fill(panel, col(0x000000, .55f), 10);
        const D2D1_RECT_F box{kW / 2 - 260, kH / 2 - 110, kW / 2 + 260, kH / 2 + 110};
        p.fill(box, col(0x15191D), 8);
        p.frame(box, col(kAccent, .5f), 8);
        p.fill({box.left + 10, box.top, box.right - 10, box.top + 3}, col(kAccent));
        const bool exit = u.modal == 1;
        p.text(exit ? L"EXIT TO DESKTOP?" : L"DISCARD CHANGES?", {box.left + 32, box.top + 22, box.right - 32, box.top + 58},
               {L"Bahnschrift", 22, DWRITE_FONT_WEIGHT_SEMI_BOLD}, col(kText), DWRITE_TEXT_ALIGNMENT_LEADING, 1.5f);
        const std::wstring msg = exit ? L"The game closes. Progress since the last checkpoint is lost."
                                      : std::to_wstring(d) + (d == 1 ? L" setting was" : L" settings were") + L" changed and not saved.";
        p.text(msg, {box.left + 32, box.top + 62, box.right - 32, box.top + 110}, {L"Segoe UI", 14.5f}, col(kText2), DWRITE_TEXT_ALIGNMENT_LEADING, 0,
               true);
        button(p, u, {box.left + 32, box.bottom - 64, box.left + 232, box.bottom - 24}, exit ? L"EXIT" : L"DISCARD", 2, u.modal_focus == 0, H_MODAL, 0);
        button(p, u, {box.right - 232, box.bottom - 64, box.right - 32, box.bottom - 24}, exit ? L"BACK" : L"KEEP EDITING", 1, u.modal_focus == 1,
               H_MODAL, 1);
    }
}

const Hit* hit_at(const Ui& u, float x, float y) {
    for (auto it = u.hits.rbegin(); it != u.hits.rend(); ++it)
        if (inside(it->r, x, y) && (!u.modal || it->kind == H_MODAL || it->kind == H_DEVICE)) return &*it;
    return nullptr;
}

bool hover(Ui& u, float x, float y) {
    const Hit* h = hit_at(u, x, y);
    if (!h || u.editing) return false;
    const int f = u.focus, mf = u.modal_focus;
    if (h->kind == H_ROW || h->kind == H_LEFT || h->kind == H_RIGHT) u.focus = h->a;
    else if (h->kind == H_BUTTON) u.focus = int(rows_of(u.tab).size()) + h->a;
    else if (h->kind == H_MODAL) u.modal_focus = h->a;
    return f != u.focus || mf != u.modal_focus;
}

Act click(Ui& u, float x, float y) {
    const Hit* hp = hit_at(u, x, y);
    if (u.editing) {
        if (hp && hp->kind == H_ROW && hp->a == u.focus) return Act::None;  // in the field being edited
        commit_edit(u);
    }
    if (!hp) return Act::None;
    const Hit h = *hp;
    const auto rows = rows_of(u.tab);
    switch (h.kind) {
    case H_TAB: u.tab = h.a, u.focus = 0; break;
    case H_ROW: u.focus = h.a, activate(u, rows[size_t(h.a)]); break;
    case H_LEFT:
    case H_RIGHT: u.focus = h.a, step(u, rows[size_t(h.a)], h.kind == H_LEFT ? -1 : 1); break;
    case H_BUTTON: u.focus = int(rows.size()) + h.a; return press(u, K_OK);
    case H_MODAL: u.modal_focus = h.a; return press(u, K_OK);
    case H_DEVICE: u.device = u32(h.a), u.device_chosen = true; break;
    }
    return Act::None;
}

// ---- input shared by the overlay's window and the launcher's ----

// A key; `swallow`: the character it types starts an edit and is not part of it. False: not one of the panel's.
bool key_down(Ui& u, WPARAM w, Act& a, bool& swallow) {
    a = Act::None;
    u.pad = false;
    if (u.editing && w != VK_F10) {
        if (w == VK_RETURN) commit_edit(u);
        else if (w == VK_ESCAPE) u.editing = false;
        else if (w == 'V' && GetKeyState(VK_CONTROL) < 0 && OpenClipboard(nullptr)) {
            if (HANDLE h = GetClipboardData(CF_UNICODETEXT))
                if (const auto* t = static_cast<const wchar_t*>(GlobalLock(h))) {
                    for (; *t && *t >= 32; t++) u.edit += narrow(std::wstring(1, *t));
                    GlobalUnlock(h);
                }
            CloseClipboard();
        } else if (w == VK_BACK && !u.edit.empty()) {
            u.edit.pop_back();
            while (!u.edit.empty() && (u8(u.edit.back()) & 0xC0) == 0x80) u.edit.pop_back();  // a whole UTF-8 character
        }
        return true;
    }
    const bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    int k = -1;
    switch (w) {
    case VK_UP: k = K_UP; break;
    case VK_DOWN: k = K_DOWN; break;
    case VK_LEFT: k = K_LEFT; break;
    case VK_RIGHT: k = K_RIGHT; break;
    case VK_RETURN:
    case VK_SPACE: k = K_OK; break;
    case VK_F1: k = u.modal == 4 ? K_BACK : -1; break;
    case VK_ESCAPE:
    case VK_F10: k = K_BACK; break;
    case VK_TAB: k = shift ? K_PREV : K_NEXT; break;
    case VK_PRIOR:
    case 'Q': k = K_PREV; break;
    case VK_NEXT:
    case 'E': k = K_NEXT; break;
    case VK_DELETE:
    case VK_BACK: k = K_DEFAULT; break;
    case 'S': k = ctrl ? K_SAVE : -1; break;
    }
    if (k < 0) return false;
    a = press(u, Key(k));
    swallow = u.editing;  // the key that started editing is not typed into the field
    return true;
}

bool typed(Ui& u, WPARAM w, bool& swallow) {
    if (swallow) {
        swallow = false;
        if (w == L' ') return false;
    }
    if (!u.editing || w < 32 || w == 127) return false;
    u.edit += narrow(std::wstring(1, wchar_t(w)));
    return true;
}

bool wheel(Ui& u, float x, float y, int delta) {  // over a value: steps it
    const Hit* hp = hit_at(u, x, y);
    if (!hp || u.editing || u.modal || (hp->kind != H_ROW && hp->kind != H_LEFT && hp->kind != H_RIGHT)) return false;
    const int row = hp->a, i = rows_of(u.tab)[size_t(row)];
    u.focus = row;
    if (kSettings[i].kind == Kind::Choice || kSettings[i].kind == Kind::Number) step(u, i, delta > 0 ? 1 : -1);
    return true;
}

}  // namespace

u32 PadRepeat::poll(u32* kind) {
    const u32 b = hle::pad0_menu_buttons(kind);
    u32 pressed = b & ~prev;
    constexpr u32 dirs = hle::MENU_UP | hle::MENU_DOWN | hle::MENU_LEFT | hle::MENU_RIGHT;
    const u64 now = GetTickCount64();
    if (b & dirs) {  // held: repeats after 380 ms, every 90 ms
        if (pressed & dirs) repeat_at = now + 380;
        else if (now >= repeat_at) pressed |= b & dirs, repeat_at = now + 90;
    }
    prev = b;
    return pressed;
}

namespace {

// Newly pressed controller buttons as the panel's keys.
Act pad_press(Ui& u, u32 pressed, u32 kind) {
    u.pad = true;
    if (kind) u.pad_kind = kind;
    if (u.modal == 4 && kind && !u.device_chosen) u.device = kind;
    static const std::pair<u32, Key> map[] = {{hle::MENU_UP, K_UP},     {hle::MENU_DOWN, K_DOWN},       {hle::MENU_LEFT, K_LEFT}, {hle::MENU_RIGHT, K_RIGHT},
                                              {hle::MENU_A, K_OK},      {hle::MENU_B, K_BACK},          {hle::MENU_BACK, K_BACK}, {hle::MENU_Y, K_SAVE},
                                              {hle::MENU_START, K_SAVE}, {hle::MENU_X, K_DEFAULT},      {hle::MENU_LB, K_PREV},   {hle::MENU_RB, K_NEXT}};
    Act a = Act::None;
    for (const auto& [bit, k] : map)
        if ((pressed & bit) && a == Act::None) a = press(u, k);
    return a;
}

// ---- the window: a dimming layer over the game window's client area and the panel above it ----

bool (*g_message_closed)() = nullptr;  // show_message: true once the game has closed its message (polled by the panel's timer)

struct Window {
    HWND owner = nullptr, back = nullptr, wnd = nullptr;
    float s = 1;           // device pixels per logical unit
    int x = 0, y = 0, w = 0, h = 0;  // the panel on the screen
    HDC mem = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ old = nullptr;
    ComPtr<ID2D1DCRenderTarget> rt;
    Ui ui;
    bool done = false, saved = false, swallow_char = false;
    PadRepeat pad;
    float mouse_x = -1, mouse_y = -1, moved = 0;
};
Window* g_win = nullptr;

void present(Window& v) {
    if (!v.rt) {
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        if (FAILED(g_d2d->CreateDCRenderTarget(&props, v.rt.GetAddressOf()))) return;
    }
    const RECT rc{0, 0, v.w, v.h};
    if (FAILED(v.rt->BindDC(v.mem, &rc))) return;
    v.rt->BeginDraw();
    v.rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    v.rt->SetTransform(D2D1::Matrix3x2F::Scale(v.s, v.s));
    paint(v.rt.Get(), v.ui);
    if (v.rt->EndDraw() == D2DERR_RECREATE_TARGET) v.rt.Reset();
    POINT src{0, 0}, pos{v.x, v.y};
    SIZE sz{v.w, v.h};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(v.wnd, nullptr, &pos, &sz, v.mem, &src, 0, &bf, ULW_ALPHA);
}

void act(Window& v, Act a) {
    if (a == Act::Close) v.done = true;
    if (a == Act::Save) save_values(v.ui), v.saved = true, v.done = true;
    if (a == Act::Exit) {  // Exit to desktop (owner request 2026-11-03): like closing the game window
        log(Log::Info, "settings: exit to desktop");
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(0);
    }
}

void poll_pad(Window& v) {
    u32 kind = 0;
    const u32 pressed = v.pad.poll(&kind);
    if (!pressed) return;
    act(v, pad_press(v.ui, pressed, kind));
    present(v);
}

LRESULT CALLBACK panel_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    Window* v = g_win;
    if (!v || h != v->wnd) return DefWindowProcW(h, msg, w, l);
    Ui& u = v->ui;
    switch (msg) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        if (msg == WM_SYSKEYDOWN && w != VK_F10) break;  // Alt+F4 and the like: Windows' handling
        Act a;
        if (!key_down(u, w, a, v->swallow_char)) return 0;
        act(*v, a);
        present(*v);
        return 0;
    }
    case WM_CHAR:
        if (typed(u, w, v->swallow_char)) present(*v);
        return 0;
    case WM_MOUSEMOVE: {
        const float x = float(GET_X_LPARAM(l)) / v->s, y = float(GET_Y_LPARAM(l)) / v->s;
        if (x == v->mouse_x && y == v->mouse_y) return 0;
        if (v->mouse_x >= 0) v->moved += std::abs(x - v->mouse_x) + std::abs(y - v->mouse_y);
        v->mouse_x = x, v->mouse_y = y;
        if (u.modal == 4 && !u.device_chosen && u.device != 1 && v->moved > 60) {  // the player moved to the mouse
            u.device = 1, u.pad = false;
            present(*v);
        }
        const bool was_pad = u.pad;
        u.pad = false;
        if (hover(u, x, y) || was_pad) present(*v);
        return 0;
    }
    case WM_LBUTTONDOWN:
        u.pad = false;
        act(*v, click(u, float(GET_X_LPARAM(l)) / v->s, float(GET_Y_LPARAM(l)) / v->s));
        present(*v);
        return 0;
    case WM_MOUSEWHEEL: {  // over a value: steps it
        POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(h, &pt);
        if (wheel(u, float(pt.x) / v->s, float(pt.y) / v->s, GET_WHEEL_DELTA_WPARAM(w))) present(*v);
        return 0;
    }
    case WM_TIMER:
        if (u.modal == 3 && g_message_closed && g_message_closed()) { u.msg_result = 0; v->done = true; return 0; }  // the game closed its message
        poll_pad(*v);
        return 0;
    case WM_CLOSE:
        act(*v, u.modal >= 3 ? press(u, K_BACK) : close_request(u));
        present(*v);
        return 0;
    case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512))); return TRUE;
    }
    return DefWindowProcW(h, msg, w, l);
}

LRESULT CALLBACK back_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;  // the panel keeps the keyboard
    if (msg == WM_SETCURSOR) { SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512))); return TRUE; }
    return DefWindowProcW(h, msg, w, l);
}

const Ui* g_preset = nullptr;  // show_message, show_controls: what the window being opened shows (window thread)
int g_message_result = 0;

}  // namespace

// A system message of the game (cellMsgDialog) over the game picture; window thread; returns the answer
// (1 yes / ok, 2 no, 3 dismissed, 0 closed by the game or no window). The game keeps running meanwhile.
int show_message(void* owner_hwnd, const std::string& text, int buttons, bool (*closed)()) {
    g_message_closed = closed;
    Ui preset;
    preset.modal = 3;
    preset.modal_focus = 0;
    preset.msg_text = text;
    preset.msg_buttons = buttons;
    g_preset = &preset;
    g_message_result = 0;
    show_dialog(owner_hwnd);
    g_preset = nullptr;
    g_message_closed = nullptr;
    return g_message_result;
}

// F1: the control map over the game picture. A running level waits in its pause menu meanwhile.
void show_controls(void* owner_hwnd) {
    if (g_dialog_open.load()) return;
    Ui preset;
    preset.modal = 4;
    preset.device = hle::pad0_prompt_device();
    hle::pad_control_map_opened();
    g_preset = &preset;
    show_dialog(owner_hwnd);
    g_preset = nullptr;
    hle::pad_control_map_closed();
}

void show_dialog(void* owner_hwnd) {
    if (g_dialog_open.exchange(true)) return;  // already open
    if (!ensure_factories()) {
        log(Log::Warn, "settings: Direct2D / DirectWrite not available, no settings window");
        g_dialog_open = false;
        return;
    }
    HWND owner = static_cast<HWND>(owner_hwnd);
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = panel_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.lpszClassName = L"rfom_settings";
        WNDCLASSEXW bc = wc;
        bc.lpfnWndProc = back_proc;
        bc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        bc.lpszClassName = L"rfom_settings_dim";
        registered = RegisterClassExW(&wc) != 0 && RegisterClassExW(&bc) != 0;
    }
    Window v;
    v.owner = owner;
    init_ui(v.ui);
    const bool message = g_preset != nullptr;
    if (message) {
        v.ui.modal = g_preset->modal;
        v.ui.device = g_preset->device;
        v.ui.pad = v.ui.modal == 4 && v.ui.device > 1;
        v.ui.modal_focus = g_preset->modal_focus;
        v.ui.msg_text = g_preset->msg_text;
        v.ui.msg_buttons = g_preset->msg_buttons;
    }
    RECT c{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    if (owner) {  // the game picture (in fullscreen too: owned windows stay above the game window)
        GetClientRect(owner, &c);
        MapWindowPoints(owner, nullptr, reinterpret_cast<POINT*>(&c), 2);
    }
    const int cw = std::max(1, int(c.right - c.left)), ch = std::max(1, int(c.bottom - c.top));
    using GetDpiFn = UINT(WINAPI*)(HWND);
    auto dpi_fn = reinterpret_cast<GetDpiFn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    const float k = float(dpi_fn && owner ? dpi_fn(owner) : 96) / 96.f;
    // the DPI scale, or bigger on a large game window, but never more than fits
    v.s = std::min(std::max(k, float(ch) / 1100.f), std::min(.96f * float(cw) / kW, .94f * float(ch) / kH));
    v.w = int(std::ceil(kW * v.s)), v.h = int(std::ceil(kH * v.s));
    v.x = c.left + (cw - v.w) / 2, v.y = c.top + (ch - v.h) / 2;
    v.back = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"rfom_settings_dim", L"", WS_POPUP, c.left, c.top, cw, ch, owner,
                             nullptr, GetModuleHandleW(nullptr), nullptr);
    if (v.back) SetLayeredWindowAttributes(v.back, 0, 150, LWA_ALPHA);
    v.wnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW, L"rfom_settings", L"Dead Space Extraction settings", WS_POPUP, v.x, v.y, v.w, v.h,
                            v.back ? v.back : owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), v.w, -v.h, 1, 32, BI_RGB};
    void* bits = nullptr;
    if (v.wnd) v.dib = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (v.dib) v.mem = CreateCompatibleDC(nullptr);
    if (!v.mem) {
        log(Log::Warn, "settings: cannot create the settings window");
        if (v.dib) DeleteObject(v.dib);
        if (v.wnd) DestroyWindow(v.wnd);
        if (v.back) DestroyWindow(v.back);
        g_dialog_open = false;
        return;
    }
    v.old = SelectObject(v.mem, v.dib);
    u32 kind = 0;
    v.pad.prev = hle::pad0_menu_buttons(&kind);  // buttons held now do not count as presses
    if (kind) v.ui.pad_kind = kind;
    g_win = &v;
    if (owner) EnableWindow(owner, FALSE);  // the mouse look frees the cursor itself (dialog_open)
    present(v);
    if (v.back) ShowWindow(v.back, SW_SHOWNOACTIVATE);
    ShowWindow(v.wnd, SW_SHOW);
    SetForegroundWindow(v.wnd);
    SetFocus(v.wnd);
    SetTimer(v.wnd, 1, 15, nullptr);  // the controller
    if (!message) log(Log::Info, "settings: window open (F10), %dx%d at scale %.2f", v.w, v.h, double(v.s));
    if (v.ui.modal == 4) log(Log::Info, "settings: control map open (F1), device %u", v.ui.device);
    MSG msg;
    while (!v.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message >= WM_KEYFIRST && msg.message <= WM_KEYLAST && msg.hwnd != v.wnd) msg.hwnd = v.wnd;  // keys are the panel's
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    KillTimer(v.wnd, 1);
    g_message_result = v.ui.msg_result;
    g_win = nullptr;
    if (owner) EnableWindow(owner, TRUE);
    DestroyWindow(v.wnd);
    if (v.back) DestroyWindow(v.back);
    SelectObject(v.mem, v.old);
    DeleteDC(v.mem);
    DeleteObject(v.dib);
    if (owner) SetForegroundWindow(owner);
    if (!message) log(Log::Info, "settings: window closed (%s)", v.saved ? "saved" : "cancelled");
    g_dialog_open = false;
}

void render_preview(const std::string& out_dir, const std::string& background) {
    if (!ensure_factories()) return;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.GetAddressOf())))) return;
    ComPtr<IWICFormatConverter> bg;
    UINT bw = 1920, bh = 1080;
    if (!background.empty()) {
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> fr;
        if (SUCCEEDED(wic->CreateDecoderFromFilename(widen(background).c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, dec.GetAddressOf())) &&
            SUCCEEDED(dec->GetFrame(0, fr.GetAddressOf())) && SUCCEEDED(wic->CreateFormatConverter(bg.GetAddressOf())) &&
            SUCCEEDED(bg->Initialize(fr.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
            bg->GetSize(&bw, &bh);
        else bg.Reset();
    }
    struct Shot { const char* name; int tab, focus, modal; bool edit, pad, change; UINT w, h; u32 device = 1; };
    const Shot shots[] = {{"display", 0, 0, 0, false, false, false, 1920, 1080},  {"picture", 1, 1, 0, false, false, true, 1920, 1080},
                          {"performance", 2, 1, 0, false, true, false, 1920, 1080}, {"input_ps", 3, 1, 0, false, true, false, 1920, 1080},
                          {"sound", 3, 0, 0, false, false, false, 1920, 1080},    {"edit", 1, 2, 0, true, false, false, 1920, 1080},
                          {"save_button", 0, 7, 0, false, false, true, 1920, 1080}, {"exit", 0, 5, 1, false, false, false, 1920, 1080},
                          {"discard", 0, 0, 2, false, false, true, 1920, 1080},   {"display_4k", 0, 2, 0, false, false, false, 3840, 2160},
                          {"window_720p", 1, 0, 0, false, false, false, 1280, 720}, {"message_notice", 0, 0, 3, false, false, false, 1280, 720},
                          {"message_yesno", 0, 0, 3, false, false, false, 1920, 1080}, {"advanced", 4, 8, 0, false, false, false, 1920, 1080},
                          {"controls_kbm", 0, 0, 4, false, false, false, 1920, 1080, 1}, {"controls_xbox", 0, 0, 4, false, true, false, 1920, 1080, 2},
                          {"controls_ps", 0, 0, 4, false, true, false, 1920, 1080, 3}};
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    for (const Shot& sh : shots) {
        Ui u;
        init_ui(u);
        u.tab = sh.tab, u.focus = sh.focus, u.modal = sh.modal, u.pad = sh.pad;
        u.device = sh.device;
        if (std::string(sh.name) == "input_ps" || sh.device == 3) u.pad_kind = 3;
        if (sh.change) step(u, rows_of(u.tab)[0], +1);
        if (sh.edit) u.editing = true, u.edit = "0.3";
        if (sh.modal == 3) {
            const bool yn = std::string(sh.name) == "message_yesno";
            u.modal_focus = 0;
            u.msg_buttons = yn ? 1 : 0;
            u.msg_text = yn ? "Do you want to overwrite the existing save data?"
                            : "The game saves data automatically at certain points.\nDo not switch off the system when the HDD access indicator is flashing.";
        }
        ComPtr<IWICBitmap> bmp;
        ComPtr<ID2D1RenderTarget> rt;
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        if (FAILED(wic->CreateBitmap(sh.w, sh.h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, bmp.GetAddressOf())) ||
            FAILED(g_d2d->CreateWicBitmapRenderTarget(bmp.Get(), &props, rt.GetAddressOf())))
            continue;
        rt->BeginDraw();
        rt->Clear(col(0x30363B));
        ComPtr<ID2D1Bitmap> b;
        if (bg && SUCCEEDED(rt->CreateBitmapFromWicBitmap(bg.Get(), b.GetAddressOf()))) rt->DrawBitmap(b.Get(), {0, 0, float(sh.w), float(sh.h)});
        ComPtr<ID2D1SolidColorBrush> dim;
        rt->CreateSolidColorBrush(col(0, 150.f / 255.f), dim.GetAddressOf());
        rt->FillRectangle({0, 0, float(sh.w), float(sh.h)}, dim.Get());  // the dimming layer
        const float s = std::min(std::max(1.f, float(sh.h) / 1100.f), std::min(.96f * float(sh.w) / kW, .94f * float(sh.h) / kH));
        rt->SetTransform(D2D1::Matrix3x2F::Scale(s, s) *
                         D2D1::Matrix3x2F::Translation(std::floor((float(sh.w) - kW * s) / 2), std::floor((float(sh.h) - kH * s) / 2)));
        paint(rt.Get(), u);
        rt->EndDraw();
        const std::wstring path = widen((std::filesystem::path(out_dir) / (std::string("settings_") + sh.name + ".png")).string());
        ComPtr<IWICStream> st;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> fe;
        WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
        const bool ok = SUCCEEDED(wic->CreateStream(st.GetAddressOf())) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
                        SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf())) &&
                        SUCCEEDED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(fe.GetAddressOf(), nullptr)) &&
                        SUCCEEDED(fe->Initialize(nullptr)) && SUCCEEDED(fe->SetSize(sh.w, sh.h)) && SUCCEEDED(fe->SetPixelFormat(&pf)) &&
                        SUCCEEDED(fe->WriteSource(bmp.Get(), nullptr)) && SUCCEEDED(fe->Commit()) && SUCCEEDED(enc->Commit());
        std::printf("%s %s\n", ok ? "wrote" : "FAILED", narrow(path).c_str());
    }
}

// ---- a page of the launcher ----

Page::Page(bool controls) : ui(std::make_unique<Ui>()) {
    init_ui(*ui);
    ui->embedded = true;
    if (controls) ui->modal = 4, ui->device = hle::pad0_prompt_device();
}
Page::~Page() = default;
void Page::draw(ID2D1RenderTarget* rt) { paint(rt, *ui); }
bool Page::size(float& w, float& h) { w = kW, h = kH; return true; }
void Page::done(int act) {
    if (act == int(Act::Save)) save_values(*ui);
    if (act != int(Act::None)) closed = true;
}
bool Page::key(WPARAM w) {
    Act a;
    if (!key_down(*ui, w, a, swallow)) return false;
    done(int(a));
    return true;
}
bool Page::character(WPARAM w) { return typed(*ui, w, swallow); }
bool Page::move(float x, float y) { ui->pad = false; return hover(*ui, x, y); }
void Page::button_down(float x, float y) { ui->pad = false; done(int(click(*ui, x, y))); }
bool Page::scroll(float x, float y, int delta) { return wheel(*ui, x, y, delta); }
void Page::pad(u32 pressed, u32 kind) { done(int(pad_press(*ui, pressed, kind))); }
void Page::close() { done(int(ui->modal >= 3 ? press(*ui, K_BACK) : close_request(*ui))); }

// A setting as its row shows it (the launcher's status line).
std::wstring shown_value(const char* key) {
    for (const Setting& s : kSettings) {
        if (std::string(s.key) != key) continue;
        std::string v = effective(s);
        if (v.empty()) v = s.def;
        if (s.kind == Kind::Bool) return is_on(v) ? L"on" : L"off";
        for (const Choice& c : parse_choices(s.spec))
            if (c.value == v) return widen(c.label);
        return widen(v);
    }
    return {};
}
#else
void show_controls(void*) {}
int show_message(void*, const std::string&, int, bool (*)()) { return 0; }
void show_dialog(void*) {}
void render_preview(const std::string&, const std::string&) {}
#endif

}  // namespace rfom::settings

// cellPad (sys_io): controller input. Port 0 is a DualShock-style pad fed from the SDL3 gamepad
// used last (Xbox through XInput, DualSense / DualShock 4 through HIDAPI;
// hot-plug, rumble, gyro — see host_pad_thread) plus keyboard and mouse while the game window
// has focus (modern FPS layout: the kKbmActions table); without either it reports neutral input.
#include "modules.hpp"
#include "rsx_core.hpp"
#include "rsx_texpack.hpp"
#include <rfom/lv2.hpp>
#include <rfom/settings.hpp>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <SDL3/SDL.h>

namespace rfom {
extern std::atomic<u32> g_rt_off;  // rsx_d3d12.cpp: RTAO / RTSHADOW / RTREFLECT switched off (bits 0-2; F5-F7, RFOM_PAD_LIVE "rtoff=")
std::atomic<int> g_mouse_wheel{0};  // wheel notches from the game window (rsx_present_d3d12.cpp)
std::atomic<int> g_mouse_raw_x{0}, g_mouse_raw_y{0};  // raw mouse counts (WM_INPUT, same window)
std::atomic<bool> g_mouse_raw{false};
// F2 (window procedure, rsx_present_d3d12.cpp; F1 before the control map took that key): the mouse is detached
// from the game — cursor free and visible, no mouse look, no mouse buttons — until F2 again (the snipping tool).
std::atomic<bool> g_mouse_detached{false};
}

namespace rfom::hle {

namespace {

using namespace lv2;

constexpr u32 CELL_PAD_ERROR_NOT_INITIALIZED = 0x80121103, CELL_PAD_ERROR_ALREADY_INITIALIZED = 0x80121102,
              CELL_PAD_ERROR_INVALID_PARAMETER = 0x80121104, CELL_PAD_ERROR_NO_DEVICE = 0x80121107;
constexpr u32 kMaxPorts = 7;
constexpr u8 CELL_PAD_STATUS_CONNECTED = 1, CELL_PAD_STATUS_ASSIGN_CHANGES = 2;

// Digital button bits (CELL_PAD_BTN_OFFSET_DIGITAL1 / DIGITAL2)
enum : u16 {
    BTN_LEFT = 0x80, BTN_DOWN = 0x40, BTN_RIGHT = 0x20, BTN_UP = 0x10, BTN_START = 0x08, BTN_R3 = 0x04, BTN_L3 = 0x02,
    BTN_SELECT = 0x01,
    BTN_SQUARE = 0x80, BTN_CROSS = 0x40, BTN_CIRCLE = 0x20, BTN_TRIANGLE = 0x10, BTN_R1 = 0x08, BTN_L1 = 0x04,
    BTN_R2 = 0x02, BTN_L2 = 0x01,
};

std::mutex g_mutex;
bool g_initialised = false;
u32 g_max_connect = 0;
u32 g_press_mode = 0, g_sensor_mode = 0;
bool g_assign_pending = false;

struct PadState {
    u16 d1 = 0, d2 = 0;
    u8 rx = 0x80, ry = 0x80, lx = 0x80, ly = 0x80;
    u8 l2 = 0, r2 = 0;
};

bool env_on(const char* name) { const char* e = std::getenv(name); return e && *e && *e != '0'; }

// --- host controller layer (SDL3) --------------------------------------------------------------
// One thread owns SDL (gamepad subsystem only: no video / audio): it pumps SDL's events (hot-plug),
// opens every gamepad SDL reports, gives port 0 to the one used last (a button, a trigger or a
// stick pushed past half way while the current one rests: a DualShock 3 left connected does not
// shadow an Xbox pad picked up later), copies that pad's state into `g_host` every 2 ms, sends it
// the rumble and reads the gyro / accelerometer when enabled. The game's pad poll (read_pad, any
// guest thread) only reads the snapshot. Xbox One / Series / Elite pads come through XInput, wired,
// on the wireless adapter and over Bluetooth (Windows' xinputhid; the SDK's GameInput.h is the v0
// API, so SDL's GameInput driver is not built and HIDAPI leaves Windows' Xbox HID endpoints alone).
// Headless runs (--headless / RFOM_HEADLESS=1) ignore the controller (gamepad_ignored below; RFOM_HEADLESS_PAD=1:
// they read it as a window does).
// RFOM_NO_PAD=1: no controller (deterministic test runs); RFOM_RUMBLE=<strength 0..1> (default 1,
// 0 = never rumble; also off in headless runs: a test must not shake a controller the owner is
// holding); RFOM_PAD_GYRO=1: the gyro / accelerometer are reported in the DualShock 3 sensor
// fields; RFOM_RUMBLE_TEST=1: a 0.6 s rumble pulse whenever a pad connects (path check).
enum HostButton : u32 {
    HB_SOUTH = 1u << 0, HB_EAST = 1u << 1, HB_WEST = 1u << 2, HB_NORTH = 1u << 3, HB_BACK = 1u << 4, HB_START = 1u << 5,
    HB_L3 = 1u << 6, HB_R3 = 1u << 7, HB_LB = 1u << 8, HB_RB = 1u << 9, HB_UP = 1u << 10, HB_DOWN = 1u << 11,
    HB_LEFT = 1u << 12, HB_RIGHT = 1u << 13, HB_GUIDE = 1u << 14, HB_TOUCHPAD = 1u << 15,
};
struct HostPad {
    bool connected = false;
    u32 kind = 0;     // pad0_active_device() value of this controller: 2 Xbox, 3 PlayStation, 4 other
    u32 buttons = 0;  // HostButton bits
    s16 lx = 0, ly = 0, rx = 0, ry = 0;  // SDL: -32768..32767, y positive = down
    u8 lt = 0, rt = 0;                   // 0..255
    bool has_accel = false, has_gyro = false;
    float accel[3] = {}, gyro[3] = {};  // m/s^2, rad/s (SDL axes: x right, y up, z toward the player)
    u32 generation = 0;                  // bumps when port 0 gets a controller after having none (ASSIGN_CHANGES once)
};
std::mutex g_host_mutex;
HostPad g_host;
std::atomic<u32> g_active_device{0};  // pad0_active_device(): the source of the last non-neutral input
std::atomic<bool> g_host_thread_started{false}, g_host_ready{false}, g_host_stop{false}, g_host_stopped{false};
std::atomic<u32> g_rumble_request{0};  // large motor (0..255) << 8 | small motor (0 / 1), from cellPadSetActDirect
std::atomic<s64> g_rumble_call_ms{-1000000};  // when the game last called cellPadSetActDirect for port 0 (steady clock, ms)

s64 now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

HostPad host_pad_raw() {
    std::lock_guard<std::mutex> lk(g_host_mutex);
    return g_host;
}

// A headless run ignores the physical gamepad. SDL reads it in the background (there is no window that could
// lose the focus), so whatever the owner pressed in another game reached every automated run on the PC: menus
// confirmed, the intro movie cut, a level started before the run's own script pressed anything (Killzone 2,
// kz2_f60_t2, 2026-11-10). The controller counts again while a window opened by live control is on screen
// (RFOM_PAD_LIVE "window=show", tools/autoplay's "take control": the owner plays). RFOM_HEADLESS_PAD=1: headless
// runs read it as before. Scripts, the live file, replays and RFOM_KEY_SCRIPT are not affected.
bool gamepad_ignored() {
    static const bool headless = (launch_options().headless || env_on("RFOM_HEADLESS")) && !env_on("RFOM_HEADLESS_PAD");
    return headless && !present_live_window_shown();
}

// The controller on port 0 as the game and the runtime's own readers get it (neutral while it is ignored)
HostPad host_pad() {
    HostPad h = host_pad_raw();
    if (h.connected && gamepad_ignored()) {
        HostPad none;
        none.generation = h.generation;
        return none;
    }
    return h;
}

u8 stick8(s16 v) { return u8((int(v) + 32768) >> 8); }  // 0..255 (SDL y down = PS3 y 255: no inversion)

// Xbox sticks. R2's stick filter (FUN_0011E084, both sticks, in the controller mapper FUN_0011E980)
// has a radial dead zone of 0.25 and reaches full deflection at 0.9 (then circle -> square and a
// 10 % axial snap): sized for the DualShock 3, it left a quarter of an Xbox stick's travel dead.
// Xbox pads get a radial dead zone of their own instead (RFOM_PAD_DEADZONE, a fraction of full
// travel, default 0.12; 0 = the raw stick and the game's dead zone) and the travel beyond it maps
// onto the game's live range 0.25..0.9, reached 0.05 before the stick's end (sticks that stop
// short of full scale still reach full speed): the stick responds right past the dead zone, the
// game's own curve and snap stay as they are.
// The 0.25 / 0.9 range is R2's (measured there); on other titles (R3, 2026-10-29: owner found
// vertical aim very slow with it) the default is the raw stick, and RFOM_PAD_DEADZONE opts in.
bool r2_aim_ok(u8* base);
float pad_deadzone() {
    static const float dz = [] {
        const char* e = std::getenv("RFOM_PAD_DEADZONE");
        const float v = e && *e ? std::clamp(std::strtof(e, nullptr), 0.0f, 0.5f) : r2_aim_ok(mem::base()) ? 0.12f : 0.0f;
        log(Log::Info, "pad: Xbox stick dead zone %.2f (RFOM_PAD_DEADZONE)%s", v, v > 0 ? ", mapped past the game's 0.25" : ": the game's own");
        return v;
    }();
    return dz;
}

void xbox_stick(s16 sx, s16 sy, u8& ox, u8& oy) {
    const float dz = pad_deadzone();
    if (dz <= 0) { ox = stick8(sx); oy = stick8(sy); return; }
    // (a little past the game's 0.25 / 0.9 whether it scales the 8-bit value by 127 or 128)
    constexpr float kGameDead = 0.255f, kGameFull = 0.92f, kOuter = 0.05f;
    const float x = std::max(-1.0f, sx / 32767.0f), y = std::max(-1.0f, sy / 32767.0f);
    const float m = std::sqrt(x * x + y * y);
    if (m <= dz) { ox = oy = 0x80; return; }
    const float t = std::min(1.0f, (m - dz) / (1.0f - dz - kOuter));
    const float k = (kGameDead + (kGameFull - kGameDead) * t) / m;
    ox = u8(std::clamp(int(std::lround(128 + x * k * 127)), 0, 255));
    oy = u8(std::clamp(int(std::lround(128 + y * k * 127)), 0, 255));
}

void sdl_log(void*, int, SDL_LogPriority prio, const char* msg) {
    log(prio >= SDL_LOG_PRIORITY_WARN ? Log::Warn : Log::Info, "sdl: %s", msg);
}

const char* gamepad_kind(SDL_GamepadType t) {
    switch (t) {
    case SDL_GAMEPAD_TYPE_XBOX360: return "Xbox 360";
    case SDL_GAMEPAD_TYPE_XBOXONE: return "Xbox One / Series";
    case SDL_GAMEPAD_TYPE_PS3: return "DualShock 3";
    case SDL_GAMEPAD_TYPE_PS4: return "DualShock 4";
    case SDL_GAMEPAD_TYPE_PS5: return "DualSense";
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO: return "Switch Pro";
    default: return "gamepad";
    }
}

// pad0_active_device() value of a controller: 2 Xbox (SDL's Xbox 360 / One types, or any
// Microsoft pad SDL could not type), 3 PlayStation, 4 other
u32 gamepad_device_kind(SDL_Gamepad* gp) {
    const SDL_GamepadType t = SDL_GetGamepadType(gp);
    if (t == SDL_GAMEPAD_TYPE_XBOX360 || t == SDL_GAMEPAD_TYPE_XBOXONE) return 2;
    if (t == SDL_GAMEPAD_TYPE_PS3 || t == SDL_GAMEPAD_TYPE_PS4 || t == SDL_GAMEPAD_TYPE_PS5) return 3;
    return SDL_GetGamepadVendor(gp) == 0x045E ? 2 : 4;
}

// One open controller of the host thread.
struct OpenPad {
    SDL_Gamepad* gp = nullptr;
    SDL_JoystickID id = 0;
    u32 kind = 0;
    bool accel = false, gyro = false;
    bool rumble_failed = false;  // SDL refused a rumble request (logged once per controller)
};

HostPad read_host_pad(const OpenPad& p) {
    HostPad s;
    s.connected = true;
    s.kind = p.kind;
    static const std::pair<SDL_GamepadButton, u32> kMap[] = {
        {SDL_GAMEPAD_BUTTON_SOUTH, HB_SOUTH}, {SDL_GAMEPAD_BUTTON_EAST, HB_EAST}, {SDL_GAMEPAD_BUTTON_WEST, HB_WEST},
        {SDL_GAMEPAD_BUTTON_NORTH, HB_NORTH}, {SDL_GAMEPAD_BUTTON_BACK, HB_BACK}, {SDL_GAMEPAD_BUTTON_START, HB_START},
        {SDL_GAMEPAD_BUTTON_LEFT_STICK, HB_L3}, {SDL_GAMEPAD_BUTTON_RIGHT_STICK, HB_R3},
        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, HB_LB}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, HB_RB},
        {SDL_GAMEPAD_BUTTON_DPAD_UP, HB_UP}, {SDL_GAMEPAD_BUTTON_DPAD_DOWN, HB_DOWN},
        {SDL_GAMEPAD_BUTTON_DPAD_LEFT, HB_LEFT}, {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, HB_RIGHT},
        {SDL_GAMEPAD_BUTTON_GUIDE, HB_GUIDE}, {SDL_GAMEPAD_BUTTON_TOUCHPAD, HB_TOUCHPAD},
    };
    for (const auto& [b, bit] : kMap)
        if (SDL_GetGamepadButton(p.gp, b)) s.buttons |= bit;
    s.lx = SDL_GetGamepadAxis(p.gp, SDL_GAMEPAD_AXIS_LEFTX);
    s.ly = SDL_GetGamepadAxis(p.gp, SDL_GAMEPAD_AXIS_LEFTY);
    s.rx = SDL_GetGamepadAxis(p.gp, SDL_GAMEPAD_AXIS_RIGHTX);
    s.ry = SDL_GetGamepadAxis(p.gp, SDL_GAMEPAD_AXIS_RIGHTY);
    s.lt = u8(std::max<int>(0, SDL_GetGamepadAxis(p.gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER)) >> 7);
    s.rt = u8(std::max<int>(0, SDL_GetGamepadAxis(p.gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) >> 7);
    s.has_accel = p.accel;
    s.has_gyro = p.gyro;
    if (s.has_accel) SDL_GetGamepadSensorData(p.gp, SDL_SENSOR_ACCEL, s.accel, 3);
    if (s.has_gyro) SDL_GetGamepadSensorData(p.gp, SDL_SENSOR_GYRO, s.gyro, 3);
    return s;
}

// Deliberate input that takes port 0 to this controller: a button (not the guide button), a
// trigger past the digital threshold, or a stick past half way (resting drift never does).
bool host_pad_used(const HostPad& s) {
    auto past_half = [](s16 v) { return v < -16384 || v > 16384; };
    return (s.buttons & ~u32(HB_GUIDE)) || s.lt > 30 || s.rt > 30 || past_half(s.lx) || past_half(s.ly) || past_half(s.rx) || past_half(s.ry);
}

void host_pad_thread() {
    prof::thread_begin("controller");
    const float rumble_strength = [] {
        if (launch_options().headless || env_on("RFOM_HEADLESS")) return 0.0f;
        const char* e = std::getenv("RFOM_RUMBLE");
        return e && *e ? std::clamp(std::strtof(e, nullptr), 0.0f, 1.0f) : 1.0f;
    }();
    const bool rumble = rumble_strength > 0;
    const bool gyro = env_on("RFOM_PAD_GYRO");
    const bool rumble_test = env_on("RFOM_RUMBLE_TEST");
    SDL_SetLogOutputFunction(sdl_log, nullptr);
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");  // no SDL window: never "in the background"
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        log(Log::Warn, "pad: SDL_Init(GAMEPAD) failed: %s; no controller", SDL_GetError());
        g_host_ready = true;
        return;
    }
    log(Log::Info, "pad: SDL %d.%d.%d gamepad layer (rumble %s, gyro %s)", SDL_VERSIONNUM_MAJOR(SDL_GetVersion()),
        SDL_VERSIONNUM_MINOR(SDL_GetVersion()), SDL_VERSIONNUM_MICRO(SDL_GetVersion()),
        rumble ? (rumble_strength < 1 ? "scaled" : "on") : "off", gyro ? "on" : "off");
    if (gamepad_ignored())
        log(Log::Info, "pad: headless run: the controller is ignored unless live control shows the window (RFOM_HEADLESS_PAD=1: read it)");
    g_host_ready = true;
    std::vector<OpenPad> pads;
    SDL_JoystickID cur = 0;  // the controller port 0 reads (0 = none)
    u32 generation = 0;
    auto find = [&](SDL_JoystickID id) { return std::find_if(pads.begin(), pads.end(), [&](const OpenPad& p) { return p.id == id; }); };
    auto open = [&](SDL_JoystickID id) {
        if (find(id) != pads.end()) return;
        OpenPad p;
        p.gp = SDL_OpenGamepad(id);
        if (!p.gp) { log(Log::Warn, "pad: cannot open gamepad %u: %s", unsigned(id), SDL_GetError()); return; }
        p.id = id;
        p.kind = gamepad_device_kind(p.gp);
        if (gyro) {
            p.accel = SDL_GamepadHasSensor(p.gp, SDL_SENSOR_ACCEL) && SDL_SetGamepadSensorEnabled(p.gp, SDL_SENSOR_ACCEL, true);
            p.gyro = SDL_GamepadHasSensor(p.gp, SDL_SENSOR_GYRO) && SDL_SetGamepadSensorEnabled(p.gp, SDL_SENSOR_GYRO, true);
        }
        const SDL_JoystickConnectionState conn = SDL_GetGamepadConnectionState(p.gp);
        const char* path = SDL_GetGamepadPath(p.gp);
        log(Log::Info, "pad: controller connected: %s (%s, vendor %04X product %04X, id %u, %s%s%s)%s%s", SDL_GetGamepadName(p.gp),
            gamepad_kind(SDL_GetGamepadType(p.gp)), SDL_GetGamepadVendor(p.gp), SDL_GetGamepadProduct(p.gp), unsigned(id),
            conn == SDL_JOYSTICK_CONNECTION_WIRED ? "wired" : conn == SDL_JOYSTICK_CONNECTION_WIRELESS ? "wireless" : "connection unknown",
            path ? ", " : "", path ? path : "", p.accel ? ", accelerometer" : "", p.gyro ? ", gyro" : "");
        if (rumble && rumble_test) {
            log(Log::Info, "pad: RFOM_RUMBLE_TEST: 0.6 s pulse -> %s", SDL_RumbleGamepad(p.gp, 0x8000, 0x8000, 600) ? "ok" : SDL_GetError());
        }
        pads.push_back(p);
    };
    auto close = [&](SDL_JoystickID id, const char* why) {
        auto it = find(id);
        if (it == pads.end()) return;
        log(Log::Info, "pad: controller %s (id %u)", why, unsigned(id));
        SDL_CloseGamepad(it->gp);
        pads.erase(it);
    };
    // Rumble: cellPadSetActDirect's motors (DualShock 3: motor 0 small on / off, motor 1 large
    // 0..255) -> SDL's high / low frequency motors on the port 0 controller. R2 sends both every
    // frame from its effect mixer (FUN_006B1598, ports 0 and 1; zeros while vibration is off or
    // paused). A request is held for 1 s and renewed every 250 ms while the game keeps calling; when
    // it stops calling for 500 ms (a loading screen, a stalled game) the motors stop by themselves.
    u32 sent = 0;
    SDL_JoystickID sent_to = 0;
    s64 sent_ms = 0;
    for (u32 iter = 0;; iter++) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {  // also pumps the joystick drivers (device scan + state)
            if (e.type == SDL_EVENT_GAMEPAD_ADDED) open(e.gdevice.which);
            else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) close(e.gdevice.which, "disconnected");
        }
        for (size_t i = pads.size(); i-- > 0;)
            if (!SDL_GamepadConnected(pads[i].gp)) close(pads[i].id, "lost");
        if (pads.empty() || iter % 500 == 0) {
            // pads SDL knew before this thread looked, or whose ADDED event was missed
            int n = 0;
            if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
                for (int i = 0; i < n; i++) open(ids[i]);
                SDL_free(ids);
            }
        }
        // read every controller; port 0 follows the one used last
        std::vector<HostPad> states(pads.size());
        size_t cur_i = pads.size(), used_i = pads.size();
        for (size_t i = 0; i < pads.size(); i++) {
            states[i] = read_host_pad(pads[i]);
            if (pads[i].id == cur) cur_i = i;
            else if (used_i == pads.size() && host_pad_used(states[i])) used_i = i;
        }
        const SDL_JoystickID prev = cur;
        if (used_i < pads.size() && (cur_i == pads.size() || !host_pad_used(states[cur_i]))) cur_i = used_i;
        if (cur_i == pads.size() && !pads.empty()) cur_i = 0;
        cur = cur_i < pads.size() ? pads[cur_i].id : 0;
        if (cur != prev) {
            if (!prev && cur) generation++;  // port 0 got a controller: the game sees ASSIGN_CHANGES once
            if (cur) {
                SDL_SetGamepadPlayerIndex(pads[cur_i].gp, 0);
                log(Log::Info, "pad: port 0 reads %s (id %u)", SDL_GetGamepadName(pads[cur_i].gp), unsigned(cur));
            } else {
                log(Log::Info, "pad: no controller on port 0");
            }
        }
        {
            std::lock_guard<std::mutex> lk(g_host_mutex);
            if (cur) g_host = states[cur_i];
            else g_host = HostPad{};
            g_host.generation = generation;
        }
        if (rumble) {
            const s64 now = now_ms();
            const u32 want = now - g_rumble_call_ms.load() < 500 ? g_rumble_request.load() : 0u;
            if (sent_to != cur) {  // port 0 moved: the controller it leaves stops, the new one starts from rest
                if (auto it = find(sent_to); sent && it != pads.end()) SDL_RumbleGamepad(it->gp, 0, 0, 0);
                sent = 0;
            }
            if (cur && (want != sent || (want && now - sent_ms >= 250))) {
                OpenPad& p = pads[cur_i];
                const u16 large = u16(((want >> 8) & 0xFF) * 257 * rumble_strength), small = (want & 1) ? u16(0xFFFF * rumble_strength) : 0;
                if (!SDL_RumbleGamepad(p.gp, large, small, (large || small) ? 1000 : 0) && !p.rumble_failed) {
                    p.rumble_failed = true;
                    log(Log::Warn, "pad: rumble failed on %s: %s (not reported again for this controller)", SDL_GetGamepadName(p.gp), SDL_GetError());
                }
                sent = want;
                sent_ms = now;
            }
            sent_to = cur;
        }
        if (g_host_stop.load()) {
            for (const OpenPad& p : pads) SDL_CloseGamepad(p.gp);
            SDL_Quit();
            g_host_stopped = true;
            return;
        }
        precise_sleep_for(std::chrono::milliseconds(2));
    }
}

void start_host_pad() {
    if (g_host_thread_started.exchange(true)) return;
    if (env_on("RFOM_NO_PAD")) {
        log(Log::Info, "pad: controller layer off (RFOM_NO_PAD)");
        g_host_ready = true;
        return;
    }
    std::thread(host_pad_thread).detach();
}

// Debugging aid: RFOM_PAD_SCRIPT="12.5:start,20:cross,..." presses buttons on port 0 for
// 150 ms at the given number of seconds after cellPadInit; "40-100:lup" holds from 40 s to 100 s
// (sticks: lup ldown lleft lright rleft rright; any button name works with a range too).
struct ScriptedPress { double at, until; u16 d1, d2; u8 lx, ly, rx; u8 ry = 0x80; bool ry_set = false; bool live = false;
                       bool point = false; s32 px = 0, py = 0; };  // "a-b:point=x/y": an on-screen pointer target (display pixels)
std::vector<ScriptedPress> g_script;
std::mutex g_script_mutex;  // (RFOM_PAD_LIVE adds presses while the game reads them)
std::chrono::steady_clock::time_point g_pad_epoch;

// RFOM_PAD_LOG=1 ("who pressed that?"): every edge of port 0's buttons, and of a stick pushed past half way, as
// the game's pad poll gets it, with the source that made it: the gamepad, the keyboard / mouse bindings (the key
// is named in a line of its own), RFOM_PAD_SCRIPT, RFOM_PAD_LIVE, RFOM_PAD_REPLAY. A controller a headless run
// ignores is listed too (marked: its presses do not reach the game). One line per poll and source,
// "pad log: +cross (pad script) at 45.003 s": seconds after cellPadInit, the scripts' clock (RFOM_LOG_TIME=1 adds
// the run's own).
const bool g_pad_log = env_on("RFOM_PAD_LOG");
enum PadSource : u32 { SRC_GAMEPAD, SRC_GAMEPAD_IGNORED, SRC_KBM, SRC_SCRIPT, SRC_LIVE, SRC_REPLAY, SRC_COUNT };

double pad_seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_pad_epoch).count(); }

u32 pad_log_bits(const PadState& s) {
    auto dir = [](u8 v) -> u32 { return v < 0x40 ? 1u : v > 0xC0 ? 2u : 0u; };
    return u32(s.d1 & 0xFF) | u32(s.d2 & 0xFF) << 8 | dir(s.lx) << 16 | dir(s.ly) << 18 | dir(s.rx) << 20 | dir(s.ry) << 22;
}

// `bits` (pad_log_bits) is what `src` holds down at this poll; changes since its last poll are logged.
void pad_log_edges(PadSource src, u32 bits) {
    static const char* const kNames[24] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                           "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square",
                                           "lleft", "lright", "lup", "ldown", "rleft", "rright", "rup", "rdown"};
    static const char* const kSource[SRC_COUNT] = {"gamepad", "gamepad, ignored: headless run, not passed to the game",
                                                   "keyboard / mouse", "pad script", "pad live", "pad replay"};
    static std::mutex m;
    static u32 last[SRC_COUNT] = {};
    std::lock_guard<std::mutex> lk(m);
    const u32 changed = bits ^ last[src];
    if (!changed) return;
    last[src] = bits;
    std::string edges;
    for (u32 i = 0; i < 24; i++)
        if (changed >> i & 1) { edges += (bits >> i & 1) ? " +" : " -"; edges += kNames[i]; }
    log(Log::Info, "pad log:%s (%s) at %.3f s", edges.c_str(), kSource[src], pad_seconds());
}

// RFOM_PAD_LIVE=<file> (an agent playing the game): the file is read again whenever it changes;
// its items use RFOM_PAD_SCRIPT's syntax with times in seconds from the moment it is read
// ("0-1.5:lup,0.2:cross,0-0.8:rx=200"), plus "shot" (a PNG of the next flip next to the file,
// live_<flip>.png; "shot=<path>" elsewhere), "capture" (as F12), "dump" (r2_player_tools) and
// "rtoff=<mask>" (the ray-traced features off as F5-F7: 1 RTAO, 2 RTSHADOW, 4 RTREFLECT; 0 = all
// on). Several lines or commas.
const char* g_pad_live = std::getenv("RFOM_PAD_LIVE");
std::mutex g_live_shot_mutex;
std::string g_live_shot;  // requested screenshot path ("{flip}" = the flip number), empty = none
std::atomic<bool> g_live_dump{false};  // "dump": the player object to a file (r2_player_tools)

size_t parse_pad_items(const std::string& s, double offset, std::vector<ScriptedPress>& out) {
    static const struct { const char* name; u16 d1, d2; u8 lx = 0x80, ly = 0x80, rx = 0x80; } kButtons[] = {
        {"start", BTN_START, 0}, {"select", BTN_SELECT, 0}, {"up", BTN_UP, 0}, {"down", BTN_DOWN, 0},
        {"left", BTN_LEFT, 0}, {"right", BTN_RIGHT, 0}, {"cross", 0, BTN_CROSS}, {"circle", 0, BTN_CIRCLE},
        {"square", 0, BTN_SQUARE}, {"triangle", 0, BTN_TRIANGLE}, {"l1", 0, BTN_L1}, {"r1", 0, BTN_R1},
        {"l2", 0, BTN_L2}, {"r2", 0, BTN_R2}, {"l3", BTN_L3, 0}, {"r3", BTN_R3, 0},
        {"lup", 0, 0, 0x80, 0x00}, {"ldown", 0, 0, 0x80, 0xFF}, {"lleft", 0, 0, 0x00, 0x80}, {"lright", 0, 0, 0xFF, 0x80},
        {"rleft", 0, 0, 0x80, 0x80, 0x00}, {"rright", 0, 0, 0x80, 0x80, 0xFF},
    };
    const size_t before = out.size();
    for (size_t i = 0; i < s.size();) {
        size_t j = s.find_first_of(",\r\n", i);
        if (j == std::string::npos) j = s.size();
        std::string item = s.substr(i, j - i);
        while (!item.empty() && item.back() == ' ') item.pop_back();
        while (!item.empty() && item.front() == ' ') item.erase(0, 1);
        if (item.empty()) { i = j + 1; continue; }
        size_t c = item.find(':');
        bool ok = false;
        // "a-b:point=x/y": the game's on-screen pointer is held at display pixel (x, y) for that time
        // (pad_script_point(); a title's pointer hook applies it: Dead Space Extraction's menus and aim).
        if (c != std::string::npos && item.compare(c + 1, 6, "point=") == 0) {
            const size_t slash = item.find('/', c);
            if (slash != std::string::npos) {
                const double at = std::atof(item.c_str()) + offset;
                const size_t dash = item.find('-');
                const double until = dash != std::string::npos && dash < c ? std::atof(item.c_str() + dash + 1) + offset : at + 0.5;
                ScriptedPress p{at, until, 0, 0, 0x80, 0x80, 0x80};
                p.point = true;
                p.px = std::atoi(item.c_str() + c + 7);
                p.py = std::atoi(item.c_str() + slash + 1);
                out.push_back(p);
                ok = true;
            }
        }
        // "a-b:rx=160" / "ry=" / "lx=" / "ly=": a stick axis at an exact value (measurements)
        if (!ok && c != std::string::npos && item.size() > c + 4 && item[c + 3] == '=' &&
            (item[c + 1] == 'r' || item[c + 1] == 'l') && (item[c + 2] == 'x' || item[c + 2] == 'y')) {
            const double at = std::atof(item.c_str()) + offset;
            const size_t dash = item.find('-');
            const double until = dash != std::string::npos && dash < c ? std::atof(item.c_str() + dash + 1) + offset : at + 0.15;
            const u8 v = u8(std::clamp(std::atoi(item.c_str() + c + 4), 0, 255));
            ScriptedPress p{at, until, 0, 0, 0x80, 0x80, 0x80};
            if (item[c + 1] == 'l') (item[c + 2] == 'x' ? p.lx : p.ly) = v;
            else if (item[c + 2] == 'x') p.rx = v;
            else p.ry = v;
            p.ry_set = item[c + 1] == 'r' && item[c + 2] == 'y';
            out.push_back(p);
            ok = true;
        }
        if (!ok && c != std::string::npos)
            for (const auto& b : kButtons)
                if (item.substr(c + 1) == b.name) {
                    const double at = std::atof(item.c_str()) + offset;
                    const size_t dash = item.find('-');
                    const double until = dash != std::string::npos && dash < c ? std::atof(item.c_str() + dash + 1) + offset : at + 0.15;
                    out.push_back({at, until, b.d1, b.d2, b.lx, b.ly, b.rx});
                    ok = true;
                }
        if (!ok) log(Log::Warn, "RFOM_PAD_SCRIPT: ignoring \"%s\"", item.c_str());
        i = j + 1;
    }
    return out.size() - before;
}

void load_pad_script() {
    const char* spec = std::getenv("RFOM_PAD_SCRIPT");
    if (!spec) return;
    std::lock_guard<std::mutex> lk(g_script_mutex);
    parse_pad_items(spec, 0.0, g_script);
    log(Log::Info, "RFOM_PAD_SCRIPT: %zu scripted presses", g_script.size());
}

#ifdef _WIN32
bool add_scripted_key(const std::string& item, double offset, const char* where);  // keyboard bindings, below
bool add_scripted_mouse(const std::string& item, double offset);                     // RFOM_MOUSE_SCRIPT, below
#endif

// RFOM_PAD_LIVE: at most every 50 ms, the file's write time; a new one = a new batch
void poll_pad_live(double now) {
    static double next = 0;
    static std::string last;
    if (!g_pad_live || now < next) return;
    next = now + 0.05;
    std::error_code ec;
    const auto when = std::filesystem::last_write_time(g_pad_live, ec);
    if (ec) return;
    const auto size = std::filesystem::file_size(g_pad_live, ec);
    if (ec) return;
    const std::string stamp = std::to_string(when.time_since_epoch().count()) + ":" + std::to_string(size);
    if (stamp == last) return;
    last = stamp;
    std::string text;
    if (FILE* f = std::fopen(g_pad_live, "rb")) {
        char buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
        std::fclose(f);
    }
    if (text.size() >= 3 && u8(text[0]) == 0xEF && u8(text[1]) == 0xBB && u8(text[2]) == 0xBF) text.erase(0, 3);  // (BOM)
    // commands first: "shot[=path]", "capture[=<frames>[:shot]]" (":shot": the flip the last
    // captured frame ends with also as <capture>.png, for live-versus-replay comparisons)
    std::string pad;
    bool shot = false, capture = false, capture_shot = false;
    u32 capture_frames = 0;
    std::string shot_path;
    for (size_t i = 0; i < text.size();) {
        size_t j = text.find_first_of(",\r\n", i);
        if (j == std::string::npos) j = text.size();
        std::string item = text.substr(i, j - i);
        while (!item.empty() && item.back() == ' ') item.pop_back();
        while (!item.empty() && item.front() == ' ') item.erase(0, 1);
        if (item == "capture") capture = true;
        else if (item.rfind("capture=", 0) == 0) {
            capture = true;
            capture_frames = u32(std::strtoul(item.c_str() + 8, nullptr, 10));
            capture_shot = item.find(":shot") != std::string::npos;
        }
        else if (item == "dump") g_live_dump = true;
        else if (item == "window=show" || item == "window=hide") present_window_request(item == "window=show");  // (live control)
        else if (item == "map=open") pad_control_map_opened();  // what F1 does to a running level (headless: no window)
        else if (item == "map=close") pad_control_map_closed();
        else if (item.rfind("feed=", 0) == 0) feed_fps_request(std::atof(item.c_str() + 5));  // (the live view's rate)
        else if (item.rfind("rtoff=", 0) == 0) {  // the ray-traced features off, as F5-F7: bit 0 RTAO, 1 RTSHADOW, 2 RTREFLECT
            g_rt_off.store(u32(std::strtoul(item.c_str() + 6, nullptr, 0)) & 7u, std::memory_order_relaxed);
            log(Log::Info, "RFOM_PAD_LIVE: ray-traced features off mask %u", g_rt_off.load());
        }
        else if (item == "shot" || item.rfind("shot=", 0) == 0) { shot = true; shot_path = item.size() > 5 ? item.substr(5) : ""; }
#ifdef _WIN32
        else if (item.find(":key=") != std::string::npos) add_scripted_key(item, now, "RFOM_PAD_LIVE");  // a keyboard / mouse key
        else if (item.find(":mouse=") != std::string::npos) add_scripted_mouse(item, now);  // "a-b:mouse=dx/dy" (RFOM_MOUSE_SCRIPT)
#endif
        else if (!item.empty()) pad += item + ",";
        i = j + 1;
    }
    size_t n = 0;
    {
        std::lock_guard<std::mutex> lk(g_script_mutex);
        // presses that have ended are dropped (the list stays short over a long session)
        std::erase_if(g_script, [&](const ScriptedPress& p) { return p.until < now; });
        n = parse_pad_items(pad, now, g_script);
        for (size_t i = g_script.size() - n; i < g_script.size(); i++) g_script[i].live = true;
    }
    if (shot) {
        if (shot_path.empty()) {
            std::string dir(g_pad_live);
            const size_t slash = dir.find_last_of("\\/");
            dir = slash == std::string::npos ? std::string() : dir.substr(0, slash + 1);
            shot_path = dir + "live_{flip}.png";
        }
        std::lock_guard<std::mutex> lk(g_live_shot_mutex);
        g_live_shot = shot_path;
    }
    if (capture) rsx::capture_request(capture_frames, capture_shot);
    log(Log::Info, "RFOM_PAD_LIVE: %zu presses at %.2f s%s%s", n, now, shot ? ", screenshot" : "", capture ? ", capture" : "");
}

void apply_pad_script(PadState& s) {
    double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_pad_epoch).count();
    poll_pad_live(t);
    PadState by[2];  // RFOM_PAD_LOG: what RFOM_PAD_SCRIPT [0] and RFOM_PAD_LIVE [1] hold at this poll
    {
        std::lock_guard<std::mutex> lk(g_script_mutex);
        auto press = [](PadState& o, const ScriptedPress& p) {
            o.d1 |= p.d1;
            o.d2 |= p.d2;
            if (p.lx != 0x80) o.lx = p.lx;
            if (p.ly != 0x80) o.ly = p.ly;
            if (p.rx != 0x80) o.rx = p.rx;
            if (p.ry_set) o.ry = p.ry;
        };
        for (const auto& p : g_script)
            if (t >= p.at && t < p.until) {
                press(s, p);
                if (g_pad_log) press(by[p.live], p);
            }
    }
    if (g_pad_log) {
        pad_log_edges(SRC_SCRIPT, pad_log_bits(by[0]));
        pad_log_edges(SRC_LIVE, pad_log_bits(by[1]));
    }
}

#ifdef _WIN32
// Keyboard + mouse on port 0 while a window of this process has focus: a modern FPS layout over
// the game's default control scheme. The keys are in one table, kKbmActions (below), which
// <user>/keybindings.txt can override; mouse look is on by default (F2 frees the cursor).
bool our_window_focused() {
    HWND w = GetForegroundWindow();
    DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    return w && pid == GetCurrentProcessId();
}
bool key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
u8 axis(bool neg, bool pos) { return neg == pos ? 0x80 : neg ? 0x00 : 0xFF; }

// Mouse look drives the right stick through the inverse of game.self's measured stick response
// (2026-10-25, owner's in-game sensitivity; the in-game setting scales all rates, so it still
// works as the mouse speed): stick offset from centre (128 +- d) -> steady turn rate in rad/s.
// Offsets inside the dead zone do nothing; the response is immediate (no smoothing). Yaw has a
// "turbo" from d >= 113 that ramps from ~2.5 to ~8 rad/s over ~0.9 s; pitch tops out ~1.5 rad/s.
struct RatePoint { float d, rate; };
constexpr RatePoint kYawRate[] = {{51, 0}, {55, 0.066f}, {60, 0.157f}, {70, 0.381f}, {80, 0.715f},
                                  {90, 1.187f}, {100, 1.817f}, {105, 2.227f}, {110, 2.719f}};
constexpr RatePoint kPitchRate[] = {{54, 0}, {55, 0.005f}, {58, 0.017f}, {62, 0.042f}, {66, 0.079f},
                                    {70, 0.127f}, {75, 0.204f}, {80, 0.278f}, {85, 0.411f}, {90, 0.507f},
                                    {95, 0.693f}, {100, 0.854f}, {105, 1.042f}, {110, 1.244f}};

template <size_t N> float rate_at(const RatePoint (&t)[N], float d) {
    if (d <= t[0].d) return 0;
    for (size_t i = 1; i < N; i++)
        if (d <= t[i].d) return t[i - 1].rate + (t[i].rate - t[i - 1].rate) * (d - t[i - 1].d) / (t[i].d - t[i - 1].d);
    return t[N - 1].rate;
}
template <size_t N> float offset_for(const RatePoint (&t)[N], float rate) {
    for (size_t i = 1; i < N; i++)
        if (rate <= t[i].rate) return t[i - 1].d + (t[i].d - t[i - 1].d) * (rate - t[i - 1].rate) / (t[i].rate - t[i - 1].rate);
    return t[N - 1].d;
}

// One look axis: `debt` is the rotation the mouse asked for that the stick has not delivered yet.
// Each poll picks the largest stick offset that does not turn further than the debt in this frame
// (dt = time since the previous poll; the game polls once per frame) and books the rotation that
// offset gives, so slow mouse moves come out as short low-rate pulses and nothing overshoots.
// Big flicks (yaw only) use the turbo zone, booked with its measured ramp.
struct LookAxis {
    float debt = 0, turbo_s = 0;
    template <size_t N> int step(const RatePoint (&t)[N], float dt, bool turbo) {
        const float want = std::abs(debt) / dt;
        const bool neg = debt < 0;
        int d = 0;
        float rate = 0;
        if (turbo && (turbo_s > 0 ? std::abs(debt) > t[N - 1].rate * dt * 2 : std::abs(debt) > 0.5f)) {
            rate = std::min(8.0f, 2.5f + 6.0f * turbo_s);
            if (rate * dt <= std::abs(debt)) d = 127;
        }
        if (d == 127) {
            turbo_s += dt;
        } else {
            turbo_s = 0;
            d = int(std::floor(offset_for(t, std::min(want, t[N - 1].rate))));
            rate = rate_at(t, float(d));
            if (rate == 0) d = 0;
        }
        debt -= std::copysign(rate * dt, debt);  // never more than |debt|: the sign stays
        return neg ? -d : d;
    }
};

// Direct mouse aim (game.self aim hook, see aim_hook): rotation handed from the pad poll to the
// player update, in radians (yaw: positive = mouse right; pitch: positive = mouse down).
std::mutex g_aim_mutex;
f32 g_aim_pending_yaw = 0, g_aim_pending_pitch = 0;
std::atomic<s64> g_aim_hook_ms{-1000000};  // when the aim hook last ran (steady clock, ms)
std::atomic<u32> g_player_ea{0};           // the local player object (aim hook r31)
s64 steady_ms(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
}
bool aim_hook_active(std::chrono::steady_clock::time_point now) { return steady_ms(now) - g_aim_hook_ms.load() < 250; }
// R2's aim hook (r2_aim_hook) ran recently: mouse look goes to it. Kept apart from FoM's, whose
// timestamp also switches on FoM's modern controller layout (FoM's button actions).
std::atomic<s64> g_r2_aim_ms{-1000000};
bool r2_aim_active(std::chrono::steady_clock::time_point now) { return steady_ms(now) - g_r2_aim_ms.load() < 250; }
// R3's aim hook (r3_aim_hook, RFOM_MOUSE_AIM=1) took the mouse in the last 250 ms
std::atomic<s64> g_r3_aim_ms{-1000000};
bool r3_aim_active(std::chrono::steady_clock::time_point now) { return steady_ms(now) - g_r3_aim_ms.load() < 250; }
// R2's player update reached the aim hook (any input mode: swimming too) in the last 250 ms;
// with it the look lockout (bits 0-1, r2_look_lockout), the player state [+0x4B8] (bits 8-15) and
// [+0x3D20] (bits 16-23)
std::atomic<s64> g_r2_player_ms{-1000000};
std::atomic<u32> g_r2_player_info{0};

// One timed test item of RFOM_LOOK_TEST / RFOM_AIM_TEST / RFOM_MOUSE_SCRIPT: from a to b seconds
// after cellPadInit, the values (x, y).
struct LookTest { f64 a, b; f32 x, y; };

struct MouseLook {
    bool want = true;  // F2 toggles; applied while our window has focus
    bool on = false, f1_was_down = false;
    LookAxis yaw, pitch;
    std::chrono::steady_clock::time_point last{};
};
MouseLook g_mouse;
std::atomic<int> g_pointer_dx{0}, g_pointer_dy{0};  // mouse counts not yet given to the pointer hook (pointer titles)

void capture_cursor(bool on) {
    if (on == g_mouse.on) return;
    g_mouse.on = on;
    if (on) {
        RECT r;
        GetWindowRect(GetForegroundWindow(), &r);
        ClipCursor(&r);
        ShowCursor(FALSE);
        g_mouse.last = std::chrono::steady_clock::now();
        g_mouse.yaw = g_mouse.pitch = LookAxis{};
        g_mouse_raw_x.exchange(0);
        g_mouse_raw_y.exchange(0);
        RECT c = r;
        SetCursorPos((c.left + c.right) / 2, (c.top + c.bottom) / 2);
    } else {
        ClipCursor(nullptr);
        ShowCursor(TRUE);
    }
}

// --- keyboard / mouse bindings -------------------------------------------------------------------
// kKbmActions is the one binding table: each action names the PS3 control it presses in gameplay
// (R2's player update ran in the last 250 ms) and in menus / everything else, and its default keys.
// <user>/keybindings.txt ("action = key, key", written with the defaults when missing) replaces
// the keys of the actions it names. A key keeps the control it pressed until it is released, so
// Esc opening the pause menu as START does not turn into the menu's back while still held.
// Key names: A-Z, 0-9, Space Enter Esc Tab Backspace Shift LShift RShift Ctrl LCtrl RCtrl Alt
// LAlt RAlt CapsLock Up Down Left Right Insert Delete Home End PageUp PageDown F3 F4 F8
// Num0-Num9 Minus Equals LBracket RBracket Backslash Semicolon Quote Comma Period Slash Backquote,
// Mouse1 (left) Mouse2 (right) Mouse3 (middle) Mouse4 Mouse5 (side buttons), WheelUp WheelDown
// (one 120 ms press per notch). F1, F2, F5-F7, F9, F10, F11 and F12 stay the runtime's.
// R2's default controls (Options > Controls, "Default Controls" preset, campaign): R1 primary fire,
// L1 zoom (held), R2 alt fire, L2 sprint / crouch ("Combine Sprint & Crouch" on: hold = sprint,
// tap = crouch), triangle weapon select (two weapons: a press switches), circle use grenade, cross
// jump, square reload (held: pick up a weapon), R3 melee, d-pad up / down grenade type, d-pad right
// flashlight, START menu; d-pad left, L3 and SELECT unused. In menus cross confirms, circle goes back.
enum class PadOut : u8 {
    None, Cross, Circle, Square, Triangle, L1, R1, L2, R2, L3, R3, Start, Select, Up, Down, Left, Right,
    MoveF, MoveB, MoveL, MoveR,
    L2Tap,       // L2 for 120 ms from the press, however long the key is held (R2's crouch is a tap)
    CrossStart,  // cross, and START too in the front end (the title screen only takes START)
    // R2's square is reload on a tap and use / pick up when held; one key each (owner 2026-10-29:
    // E on plain square reloaded): SquareTap = 120 ms, SquareHold = at least 700 ms (and while held)
    SquareTap, SquareHold,
    TriangleTap,  // weapon switch: one 120 ms press however long the key is held
    // sprint: L2 held at least 400 ms (and while the key is), so a quick press is never read as
    // R2's crouch tap (owner 2026-10-29: tapping Shift crouched)
    L2Hold,
    Shake,  // the motion sensor reads as a shaken controller while held (apply_kbm_bindings, shake_sensors)
    RsUp, RsDown,  // the right stick pushed up / down
};
struct KbmAction {
    const char* name;   // keybindings.txt
    const char* what;   // the game's action (the file's comments, prompts)
    PadOut game, menu;  // PS3 control in gameplay / in menus (None: nothing)
    const char* keys;   // default keys
};
constexpr KbmAction kKbmActions[] = {
    {"move_forward", "move forward", PadOut::MoveF, PadOut::MoveF, "W"},
    {"move_back", "move back", PadOut::MoveB, PadOut::MoveB, "S"},
    {"move_left", "strafe left", PadOut::MoveL, PadOut::MoveL, "A"},
    {"move_right", "strafe right", PadOut::MoveR, PadOut::MoveR, "D"},
    {"fire", "primary fire (R1)", PadOut::R1, PadOut::None, "Mouse1"},
    {"zoom", "zoom / weapon sights, held (L1)", PadOut::L1, PadOut::None, "Mouse2"},
    {"alt_fire", "secondary fire (R2)", PadOut::R2, PadOut::None, "C, Mouse4"},
    {"jump", "jump (cross)", PadOut::Cross, PadOut::None, "Space"},
    {"sprint", "sprint, held (L2, at least 400 ms)", PadOut::L2Hold, PadOut::None, "Shift"},
    {"crouch", "crouch (an L2 tap)", PadOut::L2Tap, PadOut::None, "Ctrl"},
    {"use", "use / pick up (square held)", PadOut::SquareHold, PadOut::None, "E"},  // (before reload: square prompts name E)
    {"reload", "reload (a square tap)", PadOut::SquareTap, PadOut::None, "R"},
    {"melee", "melee (R3)", PadOut::R3, PadOut::None, "Mouse3, V"},
    {"grenade", "throw grenade (circle)", PadOut::Circle, PadOut::None, "G"},
    {"weapon_switch", "next weapon (a triangle tap)", PadOut::TriangleTap, PadOut::None, "Q, WheelUp, WheelDown"},
    {"flashlight", "flashlight (d-pad right)", PadOut::Right, PadOut::None, "F"},
    {"pause", "pause menu (START) / menu back (circle)", PadOut::Start, PadOut::Circle, "Esc"},
    {"briefing", "briefing (SELECT)", PadOut::Select, PadOut::Select, "Tab"},
    {"menu_up", "grenade type (d-pad up; menus: up)", PadOut::Up, PadOut::Up, "Up"},
    {"menu_down", "grenade type (d-pad down; menus: down)", PadOut::Down, PadOut::Down, "Down"},
    {"menu_left", "d-pad left", PadOut::Left, PadOut::Left, "Left"},
    {"menu_right", "d-pad right (menus; flashlight in play)", PadOut::Right, PadOut::Right, "Right"},
    {"menu_confirm", "menu confirm (cross; START on the title)", PadOut::Cross, PadOut::CrossStart, "Enter"},
    {"menu_back", "menu back (circle)", PadOut::Circle, PadOut::Circle, "Backspace"},
};
// Dead Space Extraction (NPEB00347): a pointer game. The mouse moves the game's on-screen pointer
// (pad_pointer_delta -> the title's pointer hook), not a camera. Controls from the game's own "How To
// Play > wireless controller" page: R1 fire, R2 alt-fire mode, L1 / square reload, d-pad change weapon,
// L2 melee, cross Kinesis, circle held = faster reticule, START pause. "Gameplay" = a level is loaded
// and the game is not paused; before a level and in the pause menu (dse_paused) the menu column applies:
// the left button confirms, and the pause key clicks the pause menu's bottom button (g_menu_click_ms). The game's
// play tips add: triangle Stasis, the right stick's up / down the Ripper's blade distance.
constexpr KbmAction kKbmActionsDse[] = {
    {"fire", "fire (R1); menus before a level: confirm (cross)", PadOut::R1, PadOut::Cross, "Mouse1"},
    {"alt_fire", "alt-fire mode (R2)", PadOut::R2, PadOut::None, "Mouse2"},
    {"reload", "reload (L1)", PadOut::L1, PadOut::None, "R"},
    {"reload_alt", "reload (square)", PadOut::Square, PadOut::None, "C"},
    {"melee", "melee strike (L2)", PadOut::L2, PadOut::None, "Mouse3, V, F"},
    {"kinesis", "Kinesis: pull / drop (cross)", PadOut::Cross, PadOut::None, "E"},
    {"stasis", "Stasis; clear a profile in the menus (triangle)", PadOut::Triangle, PadOut::Triangle, "Q"},
    {"fast_reticule", "faster reticule, held (circle)", PadOut::Circle, PadOut::None, "Shift"},
    {"weapon_up", "change weapon (d-pad up)", PadOut::Up, PadOut::Up, "Up, W, WheelUp"},
    {"weapon_down", "change weapon (d-pad down)", PadOut::Down, PadOut::Down, "Down, S, WheelDown"},
    {"weapon_left", "change weapon (d-pad left)", PadOut::Left, PadOut::Left, "Left, A"},
    {"weapon_right", "change weapon (d-pad right)", PadOut::Right, PadOut::Right, "Right, D"},
    {"pause", "pause menu (START); menus before a level: back (circle)", PadOut::Start, PadOut::Circle, "Esc"},
    {"menu_confirm", "confirm (cross; START too before a level: the title screen)", PadOut::Cross, PadOut::CrossStart, "Enter, Space"},
    {"menu_back", "back (circle)", PadOut::Circle, PadOut::Circle, "Backspace"},
    {"select", "RIG status (SELECT)", PadOut::Select, PadOut::Select, "Tab"},
    {"shake", "shake the controller (the motion sensor), held", PadOut::Shake, PadOut::Shake, "X"},
    {"blade_out", "Ripper blade further out (right stick up)", PadOut::RsUp, PadOut::None, "T"},
    {"blade_in", "Ripper blade closer (right stick down)", PadOut::RsDown, PadOut::None, "G"},
};
// The game is one whose mouse moves an on-screen pointer (set from PARAM.SFO's TITLE_ID at first use).
bool pad_pointer_title() {
    static const bool v = sfo_string("TITLE_ID") == "NPEB00347";
    return v;
}
const KbmAction* kbm_tab() { return pad_pointer_title() ? kKbmActionsDse : kKbmActions; }
size_t kbm_n() { return pad_pointer_title() ? std::size(kKbmActionsDse) : std::size(kKbmActions); }
constexpr size_t kKbmCount = std::max(std::size(kKbmActions), std::size(kKbmActionsDse));  // array bound

constexpr u16 kWheelUp = 0x100, kWheelDown = 0x101;  // pseudo keys
struct KeyName { const char* name; u16 vk; };
constexpr KeyName kKeyNames[] = {
    {"Mouse1", VK_LBUTTON}, {"Mouse2", VK_RBUTTON}, {"Mouse3", VK_MBUTTON}, {"Mouse4", VK_XBUTTON1}, {"Mouse5", VK_XBUTTON2},
    {"WheelUp", kWheelUp}, {"WheelDown", kWheelDown},
    {"Space", VK_SPACE}, {"Enter", VK_RETURN}, {"Esc", VK_ESCAPE}, {"Tab", VK_TAB}, {"Backspace", VK_BACK},
    {"Shift", VK_SHIFT}, {"LShift", VK_LSHIFT}, {"RShift", VK_RSHIFT}, {"Ctrl", VK_CONTROL}, {"LCtrl", VK_LCONTROL},
    {"RCtrl", VK_RCONTROL}, {"Alt", VK_MENU}, {"LAlt", VK_LMENU}, {"RAlt", VK_RMENU}, {"CapsLock", VK_CAPITAL},
    {"Up", VK_UP}, {"Down", VK_DOWN}, {"Left", VK_LEFT}, {"Right", VK_RIGHT}, {"Insert", VK_INSERT}, {"Delete", VK_DELETE},
    {"Home", VK_HOME}, {"End", VK_END}, {"PageUp", VK_PRIOR}, {"PageDown", VK_NEXT},
    {"F3", VK_F3}, {"F4", VK_F4}, {"F8", VK_F8},
    {"Minus", VK_OEM_MINUS}, {"Equals", VK_OEM_PLUS}, {"LBracket", VK_OEM_4}, {"RBracket", VK_OEM_6}, {"Backslash", VK_OEM_5},
    {"Semicolon", VK_OEM_1}, {"Quote", VK_OEM_7}, {"Comma", VK_OEM_COMMA}, {"Period", VK_OEM_PERIOD}, {"Slash", VK_OEM_2},
    {"Backquote", VK_OEM_3},
};

// "W" / "7" / "Num7" / a kKeyNames entry (any case) -> virtual key, 0 if unknown
u16 key_code(std::string n) {
    while (!n.empty() && std::isspace(u8(n.back()))) n.pop_back();
    while (!n.empty() && std::isspace(u8(n.front()))) n.erase(0, 1);
    auto same = [](const std::string& a, const char* b) { return _stricmp(a.c_str(), b) == 0; };
    if (n.size() == 1 && std::isalnum(u8(n[0]))) return u16(std::toupper(u8(n[0])));
    if (n.size() == 4 && same(n.substr(0, 3), "Num") && std::isdigit(u8(n[3]))) return u16(VK_NUMPAD0 + (n[3] - '0'));
    for (const KeyName& k : kKeyNames)
        if (same(n, k.name)) return k.vk;
    return 0;
}
std::string key_label(u16 vk) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, char(vk));
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "Num" + std::to_string(vk - VK_NUMPAD0);
    for (const KeyName& k : kKeyNames)
        if (k.vk == vk) return k.name;
    return "?";
}

struct KbmKey {
    u16 vk = 0;
    u8 action = 0;
    bool down = false;
    bool scripted = false;      // the press came from RFOM_KEY_SCRIPT / the live file (RFOM_PAD_LOG)
    PadOut out = PadOut::None;  // the control this press latched (gameplay or menu, at the press)
    std::chrono::steady_clock::time_point since{};  // when it was pressed
};
struct KbmConfig {
    std::vector<KbmKey> keys;
    float mouse_sens = -1;  // degrees per count; < 0: not in the file
    int invert_y = -1;      // 0 / 1; < 0: not in the file
};

void write_default_bindings(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) return;
    std::fprintf(f,
                 "# Dead Space Extraction keyboard / mouse bindings: action = key, key, ...  (\"none\" = unbound)\n"
                 "# Delete this file to get the defaults back. Keys: A-Z 0-9 Space Enter Esc Tab Backspace\n"
                 "# Shift LShift RShift Ctrl LCtrl RCtrl Alt LAlt RAlt CapsLock Up Down Left Right Insert\n"
                 "# Delete Home End PageUp PageDown F3 F4 F8 Num0-Num9 Minus Equals LBracket RBracket\n"
                 "# Backslash Semicolon Quote Comma Period Slash Backquote Mouse1 (left) Mouse2 (right)\n"
                 "# Mouse3 (middle) Mouse4 Mouse5 (side) WheelUp WheelDown. F1 (control map), F2 (free the\n"
                 "# mouse), F5-F7, F9, F10 (settings), F11 and F12 belong to the runtime.\n\n");
    for (size_t i = 0; i < kbm_n(); i++) if (const KbmAction& a = kbm_tab()[i]; true) std::fprintf(f, "%-14s = %-24s # %s\n", a.name, a.keys, a.what);
    std::fprintf(f, "\n# mouse look: degrees per mouse count (RFOM_MOUSE_SENS wins), 1 = inverted vertical look\n"
                    "mouse_sensitivity = 0.06\ninvert_y = 0\n");
    std::fclose(f);
}

void add_keys(KbmConfig& c, u8 action, const std::string& list, const char* where) {
    for (size_t i = 0; i <= list.size();) {
        size_t j = list.find(',', i);
        if (j == std::string::npos) j = list.size();
        std::string k = list.substr(i, j - i);
        i = j + 1;
        k.erase(std::remove_if(k.begin(), k.end(), [](char ch) { return std::isspace(u8(ch)); }), k.end());
        if (k.empty() || _stricmp(k.c_str(), "none") == 0) continue;
        if (const u16 vk = key_code(k)) c.keys.push_back({vk, action});
        else log(Log::Warn, "pad: %s: unknown key \"%s\" for %s", where, k.c_str(), kbm_tab()[action].name);
    }
}

// The bindings: the defaults, with the keys of every action keybindings.txt names replaced.
const KbmConfig& kbm_config() {
    static const KbmConfig cfg = [] {
        KbmConfig c;
        std::string per[kKbmCount];
        bool named[kKbmCount] = {};
        for (size_t a = 0; a < kbm_n(); a++) per[a] = kbm_tab()[a].keys;
        const std::string path = (std::filesystem::path(launch_options().user_root) / "keybindings.txt").string();
        FILE* f = std::fopen(path.c_str(), "r");
        if (!f) {
            write_default_bindings(path);
            log(Log::Info, "pad: keyboard / mouse defaults (written to %s)", path.c_str());
        } else {
            char line[512];
            size_t n = 0;
            while (std::fgets(line, sizeof line, f)) {
                std::string l = line;
                if (const size_t h = l.find('#'); h != std::string::npos) l.erase(h);
                const size_t eq = l.find('=');
                if (eq == std::string::npos) continue;
                std::string name = l.substr(0, eq), value = l.substr(eq + 1);
                name.erase(std::remove_if(name.begin(), name.end(), [](char ch) { return std::isspace(u8(ch)); }), name.end());
                while (!value.empty() && std::isspace(u8(value.back()))) value.pop_back();
                if (name == "mouse_sensitivity") { c.mouse_sens = std::strtof(value.c_str(), nullptr); continue; }
                if (name == "invert_y") { c.invert_y = std::atoi(value.c_str()) != 0; continue; }
                size_t a = 0;
                while (a < kbm_n() && name != kbm_tab()[a].name) a++;
                if (a == kbm_n()) { log(Log::Warn, "pad: %s: unknown action \"%s\"", path.c_str(), name.c_str()); continue; }
                per[a] = value;
                named[a] = true;
                n++;
            }
            std::fclose(f);
            log(Log::Info, "pad: keyboard / mouse bindings from %s (%zu actions set)", path.c_str(), n);
        }
        for (size_t a = 0; a < kKbmCount; a++) add_keys(c, u8(a), per[a], named[a] ? path.c_str() : "defaults");
        return c;
    }();
    return cfg;
}
std::vector<KbmKey> g_kbm_keys;  // kbm_config().keys with their press state (the pad poll's)

// RFOM_KEY_SCRIPT="12.5:Enter,20-24:W,30:Mouse1,..." (headless tests of the bindings): keys held
// at those seconds after cellPadInit (150 ms, "a-b" a range), as if pressed in the game window.
// RFOM_PAD_LIVE takes the same as "<t>[-<t2>]:key=<name>" (seconds from the moment it is read).
struct ScriptedKey { double at, until; u16 vk; };
std::mutex g_key_script_mutex;
std::vector<ScriptedKey> g_key_script;
std::atomic<bool> g_key_script_any{false};

bool add_scripted_key(const std::string& item, double offset, const char* where) {
    const size_t colon = item.find(':');
    std::string name = colon == std::string::npos ? std::string() : item.substr(colon + 1);
    if (name.rfind("key=", 0) == 0) name.erase(0, 4);
    const u16 vk = name.empty() ? 0 : key_code(name);
    if (!vk) { log(Log::Warn, "%s: ignoring \"%s\"", where, item.c_str()); return false; }
    const double at = std::atof(item.c_str()) + offset;
    const size_t dash = item.find('-');
    std::lock_guard<std::mutex> lk(g_key_script_mutex);
    g_key_script.push_back({at, dash != std::string::npos && dash < colon ? std::atof(item.c_str() + dash + 1) + offset : at + 0.15, vk});
    g_key_script_any = true;
    return true;
}
void load_key_script() {
    static bool done = false;
    if (done) return;
    done = true;
    const char* e = std::getenv("RFOM_KEY_SCRIPT");
    size_t n = 0;
    for (const char* p = e; p && *p;) {
        const char* c = std::strchr(p, ',');
        const std::string item(p, c ? size_t(c - p) : std::strlen(p));
        p = c ? c + 1 : p + std::strlen(p);
        n += add_scripted_key(item, 0.0, "RFOM_KEY_SCRIPT");
    }
    if (n) log(Log::Info, "RFOM_KEY_SCRIPT: %zu scripted keys", n);
}
bool scripted_key(u16 vk, double t) {
    if (!g_key_script_any) return false;
    std::lock_guard<std::mutex> lk(g_key_script_mutex);
    for (const ScriptedKey& k : g_key_script)
        if (k.vk == vk && t >= k.at && t < k.until) return true;
    return false;
}

// Mouse wheel notches (window procedure) become presses of WheelUp / WheelDown: 120 ms pressed,
// 100 ms released, at most 4 queued per direction.
struct WheelTaps {
    int pending = 0;
    std::chrono::steady_clock::time_point press_until{}, next_at{};
    bool step(std::chrono::steady_clock::time_point now) {
        if (now < press_until) return true;
        if (pending <= 0 || now < next_at) return false;
        pending--;
        press_until = now + std::chrono::milliseconds(120);
        next_at = press_until + std::chrono::milliseconds(100);
        return true;
    }
};
WheelTaps g_wheel_up, g_wheel_down;

// "Shake the controller" without shaking one (Dead Space Extraction's shake prompts; its pad reader, sub_00472118,
// tests the raw sensor words: x and z outside 475..555, y outside 330..470). While the shake key is held, or a
// stick is clicked on a controller without an accelerometer (pointer titles; the game does not use L3 / R3), the
// sensor words swing past those limits 7 times a second (shake_sensors, at the end of read_pad).
bool g_shake = false;
// When the pause key was pressed in the pointer title's pause menu (steady_ms; 0 = not): for kMenuClickMs the
// pointer is held on the menu's bottom button (640, 657 of 1280x720: RESUME GAME, a page's BACK) and cross is
// pressed from 150 to 300 ms of it.
std::atomic<s64> g_menu_click_ms{0};
constexpr s64 kMenuClickMs = 400;

// (tap: an L2Tap is within its 120 ms; front: CrossStart adds START)
void press_out(PadState& s, PadOut o, int& mx, int& my, bool tap = true, bool front = false) {
    switch (o) {
    case PadOut::None: break;
    case PadOut::Shake: break;  // (not a button: apply_kbm_bindings sets g_shake)
    case PadOut::RsUp: s.ry = 0; break;
    case PadOut::RsDown: s.ry = 0xFF; break;
    case PadOut::L2Tap: if (tap) { s.d2 |= BTN_L2; s.l2 = 255; } break;
    case PadOut::SquareTap: if (tap) s.d2 |= BTN_SQUARE; break;
    case PadOut::TriangleTap: if (tap) s.d2 |= BTN_TRIANGLE; break;
    case PadOut::SquareHold: s.d2 |= BTN_SQUARE; break;
    case PadOut::L2Hold: s.d2 |= BTN_L2; s.l2 = 255; break;
    case PadOut::CrossStart: s.d2 |= BTN_CROSS; if (front) s.d1 |= BTN_START; break;
    case PadOut::Cross: s.d2 |= BTN_CROSS; break;
    case PadOut::Circle: s.d2 |= BTN_CIRCLE; break;
    case PadOut::Square: s.d2 |= BTN_SQUARE; break;
    case PadOut::Triangle: s.d2 |= BTN_TRIANGLE; break;
    case PadOut::L1: s.d2 |= BTN_L1; break;
    case PadOut::R1: s.d2 |= BTN_R1; break;
    case PadOut::L2: s.d2 |= BTN_L2; s.l2 = 255; break;
    case PadOut::R2: s.d2 |= BTN_R2; s.r2 = 255; break;
    case PadOut::L3: s.d1 |= BTN_L3; break;
    case PadOut::R3: s.d1 |= BTN_R3; break;
    case PadOut::Start: s.d1 |= BTN_START; break;
    case PadOut::Select: s.d1 |= BTN_SELECT; break;
    case PadOut::Up: s.d1 |= BTN_UP; break;
    case PadOut::Down: s.d1 |= BTN_DOWN; break;
    case PadOut::Left: s.d1 |= BTN_LEFT; break;
    case PadOut::Right: s.d1 |= BTN_RIGHT; break;
    case PadOut::MoveF: my |= 1; break;
    case PadOut::MoveB: my |= 2; break;
    case PadOut::MoveL: mx |= 1; break;
    case PadOut::MoveR: mx |= 2; break;
    }
}

// The bound keys -> PS3 controls. Real keys only while our window has focus (mouse buttons and the
// wheel not while F2 has the mouse detached); RFOM_KEY_SCRIPT keys always.
void apply_kbm_bindings(PadState& s, bool focused, bool detached, std::chrono::steady_clock::time_point now) {
    if (g_kbm_keys.empty()) g_kbm_keys = kbm_config().keys;
    bool gameplay = steady_ms(now) - g_r2_player_ms.load() < 250;
    // The pointer title's pause menu inside a level: the menu column applies (the left button confirms), and
    // the pause key clicks the menu's bottom button, RESUME GAME or a page's BACK (g_menu_click_ms). The game's
    // own START does not resume: it confirms whatever entry the pointer is on (Quit To Main Menu included).
    bool paused = false;
    if (pad_pointer_title()) {  // a level's data has been opened (cell_fs note_level)
        static std::string lvl;
        static u32 lt = 0;
        if (lt++ % 15 == 0) lvl = fs_last_level_pack();
        // ... and the game says a level is running or paused. A level file once opened says nothing after
        // "Quit To Main Menu" (owner, 2026-11-12: back in the menus the left button fired instead of confirming
        // and Enter no longer passed the title screen): the game's own state decides (dse_level_state).
        const int st = lvl.empty() ? 0 : dse_level_state();
        gameplay = st != 0;
        paused = st == 2;
        if (g_pad_log) {
            static int was = -1;
            if (st != was) log(Log::Info, "pad log: key layer: %s", st == 0 ? "front end (menu keys)" : st == 1 ? "level (game keys)" : "pause menu / loading (menu keys)");
            was = st;
        }
    }
    const double t = std::chrono::duration<double>(now - g_pad_epoch).count();
    if (int n = g_mouse_wheel.exchange(0); n && focused && !detached) {
        WheelTaps& w = n > 0 ? g_wheel_up : g_wheel_down;
        w.pending = std::min(w.pending + std::abs(n), 4);
    }
    const bool wheel_up = g_wheel_up.step(now), wheel_down = g_wheel_down.step(now);
    // the front end: no level loaded yet, or the lobby's pack (after quitting to the main menu)
    static std::string pack;
    static u32 tick = 0;
    if (!gameplay && tick++ % 15 == 0) pack = fs_last_level_pack();
    const bool front = !gameplay && (pack.empty() || pack == "lobby" || pad_pointer_title());  // (pointer title: its level file stays the last one opened)
    int mx = 0, my = 0;  // bit 0: negative (left / forward), bit 1: positive
    for (KbmKey& k : g_kbm_keys) {
        const bool mouse = k.vk == VK_LBUTTON || k.vk == VK_RBUTTON || k.vk == VK_MBUTTON || k.vk == VK_XBUTTON1 ||
                           k.vk == VK_XBUTTON2 || k.vk == kWheelUp || k.vk == kWheelDown;
        const bool scripted = scripted_key(k.vk, t);
        bool down = scripted;
        if (focused && !(mouse && detached))
            down = down || (k.vk == kWheelUp ? wheel_up : k.vk == kWheelDown ? wheel_down : key(k.vk));
        if (g_pad_log && down != k.down) {
            if (down) k.scripted = scripted;
            log(Log::Info, "pad log: key %s %s (%s; %s) at %.3f s", key_label(k.vk).c_str(), down ? "down" : "up",
                k.scripted ? "key script" : "our window has the focus", kbm_tab()[k.action].name, t);
        }
        if (down && !k.down) {
            k.out = gameplay && !paused ? kbm_tab()[k.action].game : kbm_tab()[k.action].menu;
            if (paused && kbm_tab()[k.action].game == PadOut::Start) {
                k.out = PadOut::None;
                g_menu_click_ms.store(steady_ms(now));
                if (g_pad_log) log(Log::Info, "pad log: pause key in the pause menu: clicking the bottom button at %.3f s", t);
            }
            k.since = now;
        }
        k.down = down;
        const bool tap = now - k.since < std::chrono::milliseconds(120);
        const bool tap_kind = k.out == PadOut::L2Tap || k.out == PadOut::SquareTap || k.out == PadOut::TriangleTap;
        const bool min_hold = (k.out == PadOut::SquareHold && now - k.since < std::chrono::milliseconds(700)) ||
                              (k.out == PadOut::L2Hold && now - k.since < std::chrono::milliseconds(400));
        if (down && k.out == PadOut::Shake) g_shake = true;
        if (down || (tap && tap_kind) || min_hold) press_out(s, k.out, mx, my, tap, front);  // (a tap / hold outlasts a quick release)
    }
    // pressed keys win on the sticks (both directions held = centre)
    if (mx) s.lx = axis(mx & 1, mx & 2) == 0x80 ? s.lx : axis(mx & 1, mx & 2);
    if (my) s.ly = axis(my & 1, my & 2) == 0x80 ? s.ly : axis(my & 1, my & 2);  // PS3: up is 0
}

// Any key bound to START (in gameplay or menus) held right now (pad0_start_now: no press state)
bool kbm_start_held() {
    for (const KbmKey& k : kbm_config().keys)
        if ((kbm_tab()[k.action].game == PadOut::Start || kbm_tab()[k.action].menu == PadOut::Start) && k.vk < 0x100 && key(k.vk))
            return true;
    return false;
}

// Mouse counts (raw input; cursor pixels if raw input is unavailable) become a camera rotation of
// RFOM_MOUSE_SENS degrees per count (else keybindings.txt's mouse_sensitivity, default 0.06), in
// radians here.
float mouse_rad_per_count() {
    static const float r = [] {
        const char* e = std::getenv("RFOM_MOUSE_SENS");
        const float file = kbm_config().mouse_sens;
        const float deg = e && *e ? std::strtof(e, nullptr) : file > 0 ? file : 0.06f;
        log(Log::Info, "pad: mouse look %.3f degrees per count (%s)", deg, e && *e ? "RFOM_MOUSE_SENS" : file > 0 ? "keybindings.txt" : "default");
        return deg * 3.14159265f / 180.0f;
    }();
    return r;
}

bool mouse_invert_y() {
    static const bool r = [] {
        const char* e = std::getenv("RFOM_MOUSE_INVERT_Y");
        return e && *e ? *e != '0' : kbm_config().invert_y == 1;
    }();
    return r;
}

// RFOM_MOUSE_SCRIPT="a-b:dx:dy,..." (headless tests of direct mouse aim): from a to b seconds after
// cellPadInit every poll adds (dx, dy) mouse counts (x right, y down), as a mouse moved while our
// window has focus would; only while a direct aim hook takes the mouse. RFOM_PAD_LIVE items
// "a-b:mouse=dx/dy" add moves with times from the moment the file is read.
std::mutex g_mouse_script_mutex;
std::vector<LookTest> g_mouse_script;

bool add_scripted_mouse(const std::string& item, double offset) {
    LookTest l{};
    if (std::sscanf(item.c_str(), "%lf-%lf:mouse=%f/%f", &l.a, &l.b, &l.x, &l.y) != 4) {
        log(Log::Warn, "RFOM_PAD_LIVE: ignoring \"%s\"", item.c_str());
        return false;
    }
    l.a += offset, l.b += offset;
    std::lock_guard<std::mutex> lk(g_mouse_script_mutex);
    std::erase_if(g_mouse_script, [offset](const LookTest& o) { return o.b < offset; });
    g_mouse_script.push_back(l);
    return true;
}

void apply_mouse_script(std::chrono::steady_clock::time_point now) {
    static const bool loaded = [] {
        std::lock_guard<std::mutex> lk(g_mouse_script_mutex);
        if (const char* e = std::getenv("RFOM_MOUSE_SCRIPT"))
            for (const char* p = e; *p;) {
                LookTest l{};
                if (std::sscanf(p, "%lf-%lf:%f:%f", &l.a, &l.b, &l.x, &l.y) == 4) g_mouse_script.push_back(l);
                const char* c = std::strchr(p, ',');
                p = c ? c + 1 : p + std::strlen(p);
            }
        if (!g_mouse_script.empty()) log(Log::Info, "RFOM_MOUSE_SCRIPT: %zu moves", g_mouse_script.size());
        return true;
    }();
    (void)loaded;
    if (pad_pointer_title()) {  // pointer titles: the scripted counts (per poll) move the pointer
        const f64 tp = std::chrono::duration<f64>(now - g_pad_epoch).count();
        std::lock_guard<std::mutex> lkp(g_mouse_script_mutex);
        for (const LookTest& l : g_mouse_script)
            if (tp >= l.a && tp < l.b) { g_pointer_dx.fetch_add(int(l.x)); g_pointer_dy.fetch_add(int(l.y)); }
        return;
    }
    if (!(aim_hook_active(now) || r2_aim_active(now) || r3_aim_active(now))) return;
    const f64 t = std::chrono::duration<f64>(now - g_pad_epoch).count();
    std::lock_guard<std::mutex> lk(g_mouse_script_mutex);
    for (const LookTest& l : g_mouse_script)
        if (t >= l.a && t < l.b) {
            std::lock_guard<std::mutex> lk2(g_aim_mutex);
            g_aim_pending_yaw += l.x * mouse_rad_per_count();
            g_aim_pending_pitch += (mouse_invert_y() ? -l.y : l.y) * mouse_rad_per_count();
        }
}

void apply_keyboard_mouse(PadState& s) {
    // RFOM_NO_KBM=1: no keyboard / mouse input (visible test windows must not capture the
    // owner's cursor or take keys meant for other windows)
    static const bool disabled = [] { const char* e = std::getenv("RFOM_NO_KBM"); return e && *e && *e != '0'; }();
    if (disabled) return;
    load_key_script();
    apply_mouse_script(std::chrono::steady_clock::now());
    const bool detached = g_mouse_detached.load();  // F2 (toggled in the window procedure)
    // (the settings window, F10: its keys and the cursor are its own while it is open)
    const bool focused = our_window_focused() && !settings::dialog_open();
    if (!focused || detached) {
        capture_cursor(false);
        g_mouse_wheel.exchange(0);
        g_mouse_raw_x.exchange(0);
        g_mouse_raw_y.exchange(0);
        // (detached and focused: the keyboard still plays; another window focused: nothing. The
        // keys used to stay live in other windows after it, a snipping tool for example.)
        // RFOM_KEY_SCRIPT keys still play (headless tests).
        if (!focused && !g_key_script_any) return;
    }
    if (focused) {
        g_mouse.want = !detached;
        capture_cursor(g_mouse.want);
    }
    if (g_mouse.on) {
        RECT r;
        GetWindowRect(GetForegroundWindow(), &r);
        POINT c{(r.left + r.right) / 2, (r.top + r.bottom) / 2}, p;
        GetCursorPos(&p);
        SetCursorPos(c.x, c.y);
        // Mouse counts -> radians (mouse_rad_per_count), times the in-game sensitivity relative to
        // the owner's for the stick emulation (see kYawRate).
        const float rad_per_count = mouse_rad_per_count();
        int mx = g_mouse_raw_x.exchange(0), my = g_mouse_raw_y.exchange(0);
        if (!g_mouse_raw) { mx = p.x - c.x; my = p.y - c.y; }
        const auto now = std::chrono::steady_clock::now();
        // In gameplay the aim hook (aim_hook below; R2 / R3: r2_aim_hook / r3_aim_hook) turns the
        // player directly: hand it the rotation and leave the right stick alone. Elsewhere (front
        // end, menus, other executables) the stick mapping below drives the camera.
        if (pad_pointer_title()) {
            // the mouse moves the game's pointer (the title's pointer hook takes the counts)
            g_pointer_dx.fetch_add(mx);
            g_pointer_dy.fetch_add(my);
            g_mouse.yaw = g_mouse.pitch = LookAxis{};
            g_mouse.last = now;
        } else if (aim_hook_active(now) || r2_aim_active(now) || r3_aim_active(now)) {
            std::lock_guard<std::mutex> lk(g_aim_mutex);
            g_aim_pending_yaw += mx * rad_per_count;
            g_aim_pending_pitch += (mouse_invert_y() ? -my : my) * rad_per_count;
            g_mouse.yaw = g_mouse.pitch = LookAxis{};
            g_mouse.last = now;
        } else {
            const float dt = std::clamp(std::chrono::duration<float>(now - g_mouse.last).count(), 0.004f, 0.1f);
            g_mouse.last = now;
            // owed rotation is capped so a big swipe while the game ignores the stick does not keep
            // turning for seconds: a half turn of yaw (flicks use the turbo zone), and for pitch what
            // its top rate covers in ~50 ms (owner 2026-10-25: pitch kept moving after the mouse
            // stopped; faster vertical swipes are cut to the game's ~70 degrees/s instead)
            const float pitch_cap = kPitchRate[std::size(kPitchRate) - 1].rate * 0.05f;
            g_mouse.yaw.debt = std::clamp(g_mouse.yaw.debt + mx * rad_per_count, -3.2f, 3.2f);
            g_mouse.pitch.debt = std::clamp(g_mouse.pitch.debt + my * rad_per_count, -pitch_cap, pitch_cap);
            if (int d = g_mouse.yaw.step(kYawRate, dt, true)) s.rx = u8(std::clamp(128 + d, 0, 255));
            if (int d = g_mouse.pitch.step(kPitchRate, dt, false)) s.ry = u8(std::clamp(128 + d, 0, 255));  // mouse down = look down
        }
    }
    apply_kbm_bindings(s, focused, detached, std::chrono::steady_clock::now());
}
#endif

// Debugging aid: RFOM_PAD_RECORD=<file> writes port 0's state whenever a poll changes it, as
// "<poll> <seconds> d1 d2 rx ry lx ly l2 r2" (hex after the seconds); RFOM_PAD_REPLAY=<file>
// plays such a file back instead of the controller / keyboard / script, by poll number (the game
// polls once per frame) or with RFOM_PAD_REPLAY_BY=time by seconds after cellPadInit.
struct PadRecord { u64 poll; double t; PadState s; };
std::mutex g_rec_mutex;
FILE* g_record = nullptr;
std::vector<PadRecord> g_replay;
size_t g_replay_at = 0;
bool g_replay_by_time = false;
u64 g_polls = 0;
PadState g_last_recorded;
bool g_recorded_any = false;

void load_pad_record_replay() {
    if (const char* r = std::getenv("RFOM_PAD_REPLAY")) {
        if (FILE* f = std::fopen(r, "r")) {
            PadRecord p{};
            unsigned long long poll;
            unsigned d1, d2, rx, ry, lx, ly, l2, r2;
            while (std::fscanf(f, "%llu %lf %x %x %x %x %x %x %x %x", &poll, &p.t, &d1, &d2, &rx, &ry, &lx, &ly, &l2, &r2) == 10) {
                p.poll = poll;
                p.s = {u16(d1), u16(d2), u8(rx), u8(ry), u8(lx), u8(ly), u8(l2), u8(r2)};
                g_replay.push_back(p);
            }
            std::fclose(f);
        }
        const char* by = std::getenv("RFOM_PAD_REPLAY_BY");
        g_replay_by_time = by && std::strcmp(by, "time") == 0;
        log(Log::Info, "RFOM_PAD_REPLAY: %zu states from %s (by %s)", g_replay.size(), r, g_replay_by_time ? "time" : "poll");
    }
    if (const char* w = std::getenv("RFOM_PAD_RECORD")) {
        g_record = std::fopen(w, "w");
        log(Log::Info, "RFOM_PAD_RECORD: %s%s", w, g_record ? "" : " (cannot open)");
    }
}

// Port 0, after the controller / keyboard / script: replay overrides, record notes changes.
void record_replay(PadState& s) {
    if (!g_record && g_replay.empty()) return;
    std::lock_guard<std::mutex> lk(g_rec_mutex);
    const u64 poll = ++g_polls;
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_pad_epoch).count();
    if (!g_replay.empty()) {
        auto due = [&](const PadRecord& p) { return g_replay_by_time ? p.t <= t : p.poll <= poll; };
        while (g_replay_at < g_replay.size() && due(g_replay[g_replay_at])) g_replay_at++;
        s = g_replay_at ? g_replay[g_replay_at - 1].s : PadState{};
        if (g_pad_log) pad_log_edges(SRC_REPLAY, pad_log_bits(s));
    }
    if (g_record && (!g_recorded_any || std::memcmp(&s, &g_last_recorded, sizeof s) != 0)) {
        std::fprintf(g_record, "%llu %.3f %X %X %X %X %X %X %X %X\n", (unsigned long long)poll, t, s.d1, s.d2, s.rx, s.ry, s.lx, s.ly, s.l2, s.r2);
        std::fflush(g_record);  // the run may end in a hang and be killed
        g_last_recorded = s;
        g_recorded_any = true;
    }
}

// Modern controller layout in gameplay (owner request 2026-10-25; RFOM_PAD_CLASSIC=1 keeps the
// PS3 layout). Game actions (in-game Controls): R1 fire, L1 alt fire, R2 weapon select (hold),
// R3 toggle zoom, circle grenade, L2 crouch, triangle action/melee, cross jump, square reload.
// Xbox (DualSense: the same positions): RT fire, LT hold = zoom (an R3 tap on press and on
// release), RB alt fire, LB weapon select, R3 grenade, L3 / B crouch; A X Y, d-pad, Start, Back
// unchanged. Only while the player update runs (aim_hook_active): menus and the pause menu keep
// the PS3 mapping (B = back, ...).
void apply_modern_layout(PadState& s, u32 b, bool lt, bool rt) {
    static const bool classic = [] { const char* e = std::getenv("RFOM_PAD_CLASSIC"); return e && *e && *e != '0'; }();
    static bool lt_was = false;
    static int attempts = 0;  // R3 taps sent for the current LT state without the zoom following
    static std::chrono::steady_clock::time_point tap_end{}, next_tap{};
    const auto now = std::chrono::steady_clock::now();
    // The player update stops while the weapon wheel is open (owner 2026-10-25: holding LB, the
    // wheel closed after a moment and LB fell back to L1 = alt fire): once on, the layout stays on
    // while any remapped control is held.
    static bool modern = false;
    const bool held = lt || rt || (b & (HB_LB | HB_RB | HB_L3 | HB_R3 | HB_EAST));
    modern = !classic && (aim_hook_active(now) || (modern && held));
    if (!modern) { lt_was = lt; attempts = 0; return; }
    s.d1 &= u16(~(BTN_R3 | BTN_L3));
    s.d2 &= u16(~(BTN_R1 | BTN_L1 | BTN_R2 | BTN_L2 | BTN_CIRCLE));
    s.l2 = s.r2 = 0;
    if (rt) s.d2 |= BTN_R1;
    if (b & HB_RB) s.d2 |= BTN_L1;
    if (b & HB_LB) { s.d2 |= BTN_R2; s.r2 = 255; }
    if (b & HB_R3) s.d2 |= BTN_CIRCLE;
    if (b & (HB_L3 | HB_EAST)) { s.d2 |= BTN_L2; s.l2 = 255; }
    // The game's zoom is a toggle (R3); its state is [player + 1688] (1 = zoomed; the aim update
    // sub_002A4D14 branches on it). Blind toggles drifted (owner 2026-10-25: zooming while a weapon
    // switch ran swapped the meaning of LT), so LT is the wanted state and R3 is tapped while the
    // game's state differs. The flag follows a tap only after a moment (owner: "often a delay"
    // with a 300 ms cooldown between taps), so for 400 ms after a tap the game is assumed to be
    // switching and the flag is trusted again after that: an LT change taps at once (70 ms tap,
    // 50 ms gap), and a flag that still disagrees later is corrected; taps that change nothing
    // (a weapon without zoom, a weapon switch) stop after three until LT changes or 1.2 s pass.
    // LT owns the zoom only from an LT change until its zoom-out has happened: a zoom toggled
    // otherwise (middle mouse button = R3 toggle) is left alone (owner 2026-10-25: a mouse zoom
    // was undone because LT was not held). Mouse: toggle; controller: hold.
    static bool before_tap = false, lt_owns = false;
    static std::chrono::steady_clock::time_point last_tap{};
    if (lt != lt_was) { lt_was = lt; attempts = 0; lt_owns = true; }
    const u32 player = g_player_ea.load(std::memory_order_relaxed);
    if (lt_owns && player && mem::is_committed(player + 1688 + 4)) {
        const bool flag = read_be32(mem::base() + player + 1688) != 0;
        const bool settling = now - last_tap < std::chrono::milliseconds(400);
        const bool zoomed = settling ? !before_tap : flag;
        if (!lt && !settling && !flag) lt_owns = false;  // released and zoomed out: hand back
        if (!settling && flag == lt) attempts = 0;
        else if (attempts >= 3 && now - last_tap >= std::chrono::milliseconds(1200)) attempts = 0;
        if (zoomed != lt && now >= next_tap && attempts < 3) {
            attempts++;
            before_tap = zoomed;
            last_tap = now;
            tap_end = now + std::chrono::milliseconds(70);
            next_tap = tap_end + std::chrono::milliseconds(50);
        }
    }
    if (now < tap_end) s.d1 |= BTN_R3;
}

// R2 on a gamepad: the triggers fire and aim, as in modern shooters (owner request 2026-10-28). The
// game's default scheme has R1 fire and L1 aim / zoom on the shoulder buttons and R2 / L2 (alt fire,
// grenade) on the triggers; the two pairs swap places: R2 / RT -> R1, L2 / LT -> L1, R1 / RB -> R2,
// L1 / LB -> L2. Everywhere, menus included, so the button prompts (tools/prompts: the game's L1
// glyph is drawn as L2 / LT ...) always name the button to press. Xbox and PlayStation pads alike;
// keyboard / mouse bind game buttons directly and are not swapped. RFOM_PAD_CLASSIC=1 keeps the PS3
// layout (and the game's own prompts, rsx_texpack.cpp).
void swap_triggers(PadState& s) {
    static const bool classic = env_on("RFOM_PAD_CLASSIC");
    if (classic) return;
    const u16 d2 = s.d2;
    s.d2 &= u16(~(BTN_L1 | BTN_R1 | BTN_L2 | BTN_R2));
    if (d2 & BTN_L2) s.d2 |= BTN_L1;
    if (d2 & BTN_R2) s.d2 |= BTN_R1;
    if (d2 & BTN_L1) s.d2 |= BTN_L2;
    if (d2 & BTN_R1) s.d2 |= BTN_R2;
    s.l2 = d2 & BTN_L1 ? 255 : 0;
    s.r2 = d2 & BTN_R1 ? 255 : 0;
}

// Sensor fields of CellPadData (DualShock 3: 10-bit values, 512 = 0; at rest flat on a table x 512,
// y 399 = 512 - 113 (1 g), z 512, gyro 512). Only with RFOM_PAD_GYRO=1 and a pad that has them;
// otherwise the resting values, as before. Scales are approximate (nothing in the game reads them).
struct Sensors { u16 x = 512, y = 399, z = 512, g = 512; };
Sensors pad_sensors(const HostPad& h) {
    Sensors r;
    auto q = [](float v) { return u16(std::clamp(int(std::lround(v)), 0, 1023)); };
    if (h.has_accel) {
        const float k = 113.0f / SDL_STANDARD_GRAVITY;
        r.x = q(512 + h.accel[0] * k);
        r.y = q(512 - h.accel[1] * k);
        r.z = q(512 + h.accel[2] * k);
    }
    if (h.has_gyro) r.g = q(512 + h.gyro[1] * 78.0f);  // yaw rate: ~123 counts per 90 degrees/s
    return r;
}
void shake_sensors(Sensors& r) {
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_pad_epoch).count();
    const double a = std::sin(t * 7.0 * 6.283185307179586), b = std::cos(t * 7.0 * 6.283185307179586);
    r.x = u16(512 + std::lround(220.0 * a));
    r.y = u16(399 - std::lround(160.0 * a));
    r.z = u16(512 + std::lround(220.0 * b));
}

// A controller's buttons, triggers and sticks as the DualShock 3's (with the trigger swap; no per-game layout)
void host_to_pad(const HostPad& h, PadState& s) {
    const u32 b = h.buttons;
    if (b & HB_LEFT) s.d1 |= BTN_LEFT;
    if (b & HB_DOWN) s.d1 |= BTN_DOWN;
    if (b & HB_RIGHT) s.d1 |= BTN_RIGHT;
    if (b & HB_UP) s.d1 |= BTN_UP;
    if (b & HB_START) s.d1 |= BTN_START;
    if (b & HB_R3) s.d1 |= BTN_R3;
    if (b & HB_L3) s.d1 |= BTN_L3;
    if (b & (HB_BACK | HB_TOUCHPAD)) s.d1 |= BTN_SELECT;  // DualSense: the touchpad press = SELECT
    if (b & HB_WEST) s.d2 |= BTN_SQUARE;
    if (b & HB_SOUTH) s.d2 |= BTN_CROSS;
    if (b & HB_EAST) s.d2 |= BTN_CIRCLE;
    if (b & HB_NORTH) s.d2 |= BTN_TRIANGLE;
    if (b & HB_RB) s.d2 |= BTN_R1;
    if (b & HB_LB) s.d2 |= BTN_L1;
    s.l2 = h.lt;
    s.r2 = h.rt;
    if (s.r2 > 30) s.d2 |= BTN_R2;  // (30 = XInput's trigger threshold)
    if (s.l2 > 30) s.d2 |= BTN_L2;
    if (h.kind == 2) {  // Xbox: own dead zone, mapped past the game's (xbox_stick)
        xbox_stick(h.lx, h.ly, s.lx, s.ly);
        xbox_stick(h.rx, h.ry, s.rx, s.ry);
    } else {
        s.lx = stick8(h.lx);
        s.ly = stick8(h.ly);  // PS3: up is 0 (SDL: up is negative)
        s.rx = stick8(h.rx);
        s.ry = stick8(h.ry);
    }
    swap_triggers(s);
}

// Back (Select) + Start opens the settings overlay (F10), whose EXIT TO DESKTOP leaves the game: a controller
// alone reaches both. Back first: Start is kept from the game while Back is held, so the pause menu stays shut.
// After the overlay has closed, the game sees no button until all are released (the press that closed it).
void settings_combo(HostPad& h) {
    static bool held = false, wait_release = false;
    const bool combo = h.connected && (h.buttons & HB_BACK) && (h.buttons & HB_START);
    if (settings::dialog_open()) wait_release = true;
    else if (combo && !held) {
        log(Log::Info, "pad: Back + Start: settings overlay");
        present_post_settings();
        wait_release = true;
    } else if (wait_release && !h.buttons) wait_release = false;
    held = combo;
    if (wait_release) h.buttons = 0;
    else if (h.buttons & HB_BACK) h.buttons &= ~u32(HB_START);
}

// The control map (F1) over a running level: START is tapped when it opens, so the level waits in its pause menu,
// and when it closes the pause menu's bottom button (RESUME GAME) is clicked, only if the pause did come up.
// (steady_ms times; 0 = none.)
std::atomic<s64> g_start_tap_ms{0}, g_resume_from_ms{0}, g_resume_until_ms{0};
void timed_presses(PadState& s) {
#ifdef _WIN32
    const s64 now = steady_ms(std::chrono::steady_clock::now());
    if (const s64 t = g_start_tap_ms.load()) {
        if (now - t < 150) s.d1 |= BTN_START;
        else g_start_tap_ms.store(0);
    }
    if (const s64 until = g_resume_until_ms.load()) {
        if (now >= g_resume_from_ms.load() && dse_level_state() == 2) {
            g_resume_until_ms.store(0);
            g_menu_click_ms.store(now);
        } else if (now > until) g_resume_until_ms.store(0);
    }
    if (const s64 c = g_menu_click_ms.load()) {  // the pointer is held on the button meanwhile (pad_script_point)
        const s64 d = now - c;
        if (d >= 150 && d < 300) s.d2 |= BTN_CROSS;
        if (d >= kMenuClickMs) g_menu_click_ms.store(0);
    }
#else
    (void)s;
#endif
}

PadState read_pad(u32 port, Sensors* sensors = nullptr) {
    PadState s;
    if (port == 0) {
        g_shake = false;
        HostPad h = host_pad();
        if (sensors) *sensors = pad_sensors(h);
        // The settings overlay opens on Back + Start, see settings_combo().
        settings_combo(h);
        if (h.connected && !settings::dialog_open()) {
            if (pad_pointer_title() && !h.has_accel && (h.buttons & (HB_L3 | HB_R3))) g_shake = true;  // (the settings overlay, F10, has the controller meanwhile)
            host_to_pad(h, s);
            apply_modern_layout(s, h.buttons, h.lt > 30, h.rt > 30);
            auto off_centre = [](u8 v) { return v < 0x80 - 0x20 || v > 0x80 + 0x20; };
            if (s.d1 || s.d2 || off_centre(s.lx) || off_centre(s.ly) || off_centre(s.rx) || off_centre(s.ry))
                g_active_device.store(h.kind, std::memory_order_relaxed);
        }
        if (g_pad_log) {
            pad_log_edges(SRC_GAMEPAD, pad_log_bits(s));
            PadState unseen;
            if (gamepad_ignored())
                if (const HostPad raw = host_pad_raw(); raw.connected) host_to_pad(raw, unseen);
            pad_log_edges(SRC_GAMEPAD_IGNORED, pad_log_bits(unseen));
        }
    }
#ifdef _WIN32
    if (port == 0) {
        const PadState before = s;
        // (a nudge of the desk is not the player moving to the mouse: 24 counts within a few polls are)
        static int mouse_moved = 0;
        mouse_moved = std::max(0, mouse_moved - 2) + std::abs(g_mouse_raw_x.load()) + std::abs(g_mouse_raw_y.load()) + 24 * std::abs(g_mouse_wheel.load());
        apply_keyboard_mouse(s);  // keys add to the controller; pressed keys win on the sticks
        if (g_pad_log) pad_log_edges(SRC_KBM, pad_log_bits(s) & ~pad_log_bits(before));
        if (std::memcmp(&before, &s, sizeof s) != 0 || (g_mouse.on && mouse_moved >= 24)) g_active_device.store(1, std::memory_order_relaxed);
        mouse_moved = std::min(mouse_moved, 48);
    }
#endif
    if (port == 0) timed_presses(s);
    if (port == 0 && (g_pad_live || !g_script.empty())) apply_pad_script(s);  // after the controller: scripted sticks win
    if (port == 0) record_replay(s);
    if (port == 0) {
        static bool was = false;
        if (g_pad_log && g_shake != was)
            log(Log::Info, "pad log: shake %s at %.3f s", g_shake ? "on" : "off",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - g_pad_epoch).count());
        was = g_shake;
        if (g_shake && sensors) shake_sensors(*sensors);
    }
    return s;
}

void cellPadInit(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_initialised) { ctx.r[3] = CELL_PAD_ERROR_ALREADY_INITIALIZED; return; }
    // max_connect may be up to 127 (CELL_MAX_PADS); only 7 ports exist (the game asks for 8).
    u32 n = u32(ctx.r[3]);
    if (n == 0 || n > 127) {
        log(Log::Warn, "cellPadInit(%u): invalid max_connect", n);
        ctx.r[3] = CELL_PAD_ERROR_INVALID_PARAMETER;
        return;
    }
    g_max_connect = std::min(n, kMaxPorts);
    g_initialised = true;
    g_assign_pending = true;
    g_pad_epoch = std::chrono::steady_clock::now();
    if (g_script.empty()) load_pad_script();
    static bool rr_loaded = false;
    if (!rr_loaded) { rr_loaded = true; load_pad_record_replay(); }
    start_host_pad();
    log(Log::Info, "cellPadInit(%u): port 0 reads the SDL gamepad used last (+ keyboard / mouse)", n);
    if (g_pad_log) log(Log::Info, "RFOM_PAD_LOG: port 0's button edges with their source (\"pad log:\" lines, seconds after this call)");
    ctx.r[3] = CELL_OK;
}

u32 g_assign_generation = 0;  // the host pad generation the game has been told about

// Port 0's status for cellPadGetInfo / cellPadGetInfo2 (g_mutex held): always connected (keyboard
// and mouse play without a controller); a newly connected pad also reports ASSIGN_CHANGES, once
// (games register the pad on it): at init, and again whenever port 0 gets a controller after
// having none (hot-plug; moving between connected controllers is seamless, as on one PS3 port).
u32 port0_status() {
    const u32 gen = host_pad().generation;
    if (gen != g_assign_generation) { g_assign_generation = gen; g_assign_pending = true; }
    const u32 st = CELL_PAD_STATUS_CONNECTED | (g_assign_pending ? CELL_PAD_STATUS_ASSIGN_CHANGES : 0);
    g_assign_pending = false;
    return st;
}

void cellPadEnd(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ctx.r[3] = g_initialised ? CELL_OK : CELL_PAD_ERROR_NOT_INITIALIZED;
    g_initialised = false;
}

// cellPadGetInfo(CellPadInfo*): u32 max_connect, now_connect, system_info,
// u16 vendor_id[127] @12, u16 product_id[127] @266, u8 status[127] @520 (CELL_MAX_PADS entries).
constexpr u32 kInfoVendor = 12, kInfoProduct = 266, kInfoStatus = 520, kInfoSize = 648;
void cellPadGetInfo(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[3]);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_PAD_ERROR_NOT_INITIALIZED; return; }
    if (!p) { ctx.r[3] = CELL_PAD_ERROR_INVALID_PARAMETER; return; }
    std::memset(base + p, 0, kInfoSize - 1);  // the struct is 647 bytes
    st32(base, p + 0, g_max_connect);
    st32(base, p + 4, 1);
    st32(base, p + 8, 0);
    st16(base, p + kInfoVendor, 0x054C);   // Sony
    st16(base, p + kInfoProduct, 0x0268);  // DualShock 3
    st8(base, p + kInfoStatus, u8(port0_status()));
    ctx.r[3] = CELL_OK;
}

// cellPadGetInfo2(CellPadInfo2*): u32 max_connect, now_connect, system_info, port_status[7] @12,
// port_setting[7] @40, device_capability[7] @68, device_type[7] @96. Port 0 is a DualShock 3
// (capabilities PS3 conformity | pressure | sensors | actuator, type standard). R2 reads the
// actuator bit (FUN_00299DB4); the campaign was not seen calling it.
void cellPadGetInfo2(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[3]);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_PAD_ERROR_NOT_INITIALIZED; return; }
    if (!p) { ctx.r[3] = CELL_PAD_ERROR_INVALID_PARAMETER; return; }
    constexpr u32 kPortStatus = 12, kPortSetting = 40, kCapability = 68, kDeviceType = 96, kSize = 124;
    constexpr u32 CELL_PAD_SETTING_PRESS_ON = 2, CELL_PAD_SETTING_SENSOR_ON = 4;
    constexpr u32 CELL_PAD_CAPABILITY_PS3_CONFORMITY = 1, CELL_PAD_CAPABILITY_PRESS_MODE = 2,
                  CELL_PAD_CAPABILITY_SENSOR_MODE = 4, CELL_PAD_CAPABILITY_ACTUATOR = 0x10;
    std::memset(base + p, 0, kSize);
    st32(base, p + 0, g_max_connect);
    st32(base, p + 4, 1);
    st32(base, p + 8, 0);
    st32(base, p + kPortStatus, port0_status());
    st32(base, p + kPortSetting, (g_press_mode ? CELL_PAD_SETTING_PRESS_ON : 0) | (g_sensor_mode ? CELL_PAD_SETTING_SENSOR_ON : 0));
    st32(base, p + kCapability, CELL_PAD_CAPABILITY_PS3_CONFORMITY | CELL_PAD_CAPABILITY_PRESS_MODE |
                                    CELL_PAD_CAPABILITY_SENSOR_MODE | CELL_PAD_CAPABILITY_ACTUATOR);
    st32(base, p + kDeviceType, 0);  // CELL_PAD_DEV_TYPE_STANDARD
    ctx.r[3] = CELL_OK;
}

// cellPadPeriphGetInfo(CellPadPeriphInfo*) (SDK 3.x; Dead Space Extraction): CellPadInfo2's fields plus
// pclass_type[7] @124 and pclass_profile[7] @152 (180 bytes). Port 0 is a standard pad (class 0, profile 0).
void cellPadPeriphGetInfo(PPUContext& ctx, u8* base) {
    const u32 p = u32(ctx.r[3]);
    cellPadGetInfo2(ctx, base);
    if (ctx.r[3] == CELL_OK) std::memset(base + p + 124, 0, 56);
}

// cellPadSetActDirect(port, CellPadActParam* {u8 motor[2]; u8 reserved[6]}): DualShock 3 motors,
// motor[0] small (0 / 1), motor[1] large (0..255) → SDL rumble on the port 0 controller
// (host_pad_thread). R2 calls it every frame for ports 0 and 1 (FUN_006B1598); FoM never imported it.
void cellPadSetActDirect(PPUContext& ctx, u8* base) {
    u32 port = u32(ctx.r[3]), p = u32(ctx.r[4]);
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_PAD_ERROR_NOT_INITIALIZED; return; }
    if (port >= g_max_connect || !p) { ctx.r[3] = CELL_PAD_ERROR_INVALID_PARAMETER; return; }
    if (port != 0) { ctx.r[3] = CELL_PAD_ERROR_NO_DEVICE; return; }
    const u32 req = u32(base[p + 1]) << 8 | (base[p] ? 1u : 0u);
    static const bool log_req = env_on("RFOM_RUMBLE_LOG");  // each change of the request (also headless, motors off)
    if (g_rumble_request.exchange(req) != req && log_req) log(Log::Info, "pad: rumble request small %u large %u", req & 1, req >> 8);
    g_rumble_call_ms = now_ms();
    ctx.r[3] = CELL_OK;
}

std::atomic<u32> g_pad0_digital{0};  // the game's last port 0 read: digital1 | digital2 << 16

// cellPadGetData(port, CellPadData* {s32 len, u16 button[64]})
void cellPadGetData(PPUContext& ctx, u8* base) {
    u32 port = u32(ctx.r[3]), p = u32(ctx.r[4]);
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (!g_initialised) { ctx.r[3] = CELL_PAD_ERROR_NOT_INITIALIZED; return; }
        if (port >= g_max_connect || !p) { ctx.r[3] = CELL_PAD_ERROR_INVALID_PARAMETER; return; }
    }
    if (port != 0) { ctx.r[3] = CELL_PAD_ERROR_NO_DEVICE; return; }
    Sensors sensors;
    PadState s = read_pad(port, &sensors);
    // During a movie START is the cutscene pause (cell_gcm_sys.cpp); the game's own movie skip
    // would also take it, so it only sees CROSS for that.
    if (game_movie_playing()) s.d1 &= u16(~BTN_START);
    g_pad0_digital.store(u32(s.d1) | u32(s.d2) << 16, std::memory_order_relaxed);
    constexpr u32 kLen = 24;
    std::memset(base + p, 0, 4 + 2 * 64);
    st32(base, p, kLen);
    auto btn = [&](u32 i, u16 v) { st16(base, p + 4 + 2 * i, v); };
    btn(0, 0);
    btn(1, 0x70 | (kLen / 2));
    btn(2, s.d1);
    btn(3, s.d2);
    btn(4, s.rx);
    btn(5, s.ry);
    btn(6, s.lx);
    btn(7, s.ly);
    // Pressure-sensitive buttons: right, left, up, down, triangle, circle, cross, square, L1, R1, L2, R2
    auto press = [](bool on) -> u16 { return on ? 255 : 0; };
    btn(8, press(s.d1 & BTN_RIGHT));
    btn(9, press(s.d1 & BTN_LEFT));
    btn(10, press(s.d1 & BTN_UP));
    btn(11, press(s.d1 & BTN_DOWN));
    btn(12, press(s.d2 & BTN_TRIANGLE));
    btn(13, press(s.d2 & BTN_CIRCLE));
    btn(14, press(s.d2 & BTN_CROSS));
    btn(15, press(s.d2 & BTN_SQUARE));
    btn(16, press(s.d2 & BTN_L1));
    btn(17, press(s.d2 & BTN_R1));
    btn(18, s.l2);
    btn(19, s.r2);
    btn(20, sensors.x);  // sensor x
    btn(21, sensors.y);  // sensor y (399 resting)
    btn(22, sensors.z);  // sensor z
    btn(23, sensors.g);  // gyro
    ctx.r[3] = CELL_OK;
}

void cellPadSetPressMode(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_PAD_ERROR_NOT_INITIALIZED; return; }
    if (u32(ctx.r[3]) >= kMaxPorts) { ctx.r[3] = CELL_PAD_ERROR_INVALID_PARAMETER; return; }
    g_press_mode = u32(ctx.r[4]);
    ctx.r[3] = CELL_OK;
}
void cellPadSetSensorMode(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_PAD_ERROR_NOT_INITIALIZED; return; }
    if (u32(ctx.r[3]) >= kMaxPorts) { ctx.r[3] = CELL_PAD_ERROR_INVALID_PARAMETER; return; }
    g_sensor_mode = u32(ctx.r[4]);
    ctx.r[3] = CELL_OK;
}
// cellPadSetPortSetting(port, setting) (Killzone 2): both modes at once, CELL_PAD_SETTING_PRESS_ON /
// _SENSOR_ON, as cellPadGetInfo2's port_setting reports them back.
void cellPadSetPortSetting(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_initialised) { ctx.r[3] = CELL_PAD_ERROR_NOT_INITIALIZED; return; }
    if (u32(ctx.r[3]) >= kMaxPorts) { ctx.r[3] = CELL_PAD_ERROR_INVALID_PARAMETER; return; }
    constexpr u32 CELL_PAD_SETTING_PRESS_ON = 2, CELL_PAD_SETTING_SENSOR_ON = 4;  // (as in cellPadGetInfo2)
    const u32 setting = u32(ctx.r[4]);
    g_press_mode = (setting & CELL_PAD_SETTING_PRESS_ON) ? 1 : 0;
    g_sensor_mode = (setting & CELL_PAD_SETTING_SENSOR_ON) ? 1 : 0;
    ctx.r[3] = CELL_OK;
}
// Both report "supported" (1) for the connected pad.
void cellPadInfoPressMode(PPUContext& ctx, u8*) { ctx.r[3] = u32(ctx.r[3]) == 0 ? 1 : 0; }
void cellPadInfoSensorMode(PPUContext& ctx, u8*) { ctx.r[3] = u32(ctx.r[3]) == 0 ? 1 : 0; }

// --- game.self look hook --------------------------------------------------------------------
// The controller mapper (sub_002B12A0) keeps a 64-frame input ring (96-byte entries, the current
// one in r31); after its second call of the stick filter (sub_002B0ED4: dead zone + response
// curve, in place) [r31 + 8] / [r31 + 12] hold the processed right stick x / y that the player
// code turns with. Hook "002B185C" (tools/recomp/hooks_BCES00001.txt) runs right there.
constexpr u32 kLookHook = 0x002B185C;

f32 guest_f32(const u8* p) { u32 w = u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; return std::bit_cast<f32>(w); }
void guest_set_f32(u8* p, f32 v) { u32 w = std::bit_cast<u32>(v); p[0] = u8(w >> 24); p[1] = u8(w >> 16); p[2] = u8(w >> 8); p[3] = u8(w); }

// RFOM_LOOK_TEST="a-b:x:y,..." (measurement): from a to b seconds after cellPadInit the processed
// look values are forced to (x, y).
const std::vector<LookTest>& look_tests() {
    static const std::vector<LookTest> t = [] {
        std::vector<LookTest> v;
        if (const char* e = std::getenv("RFOM_LOOK_TEST"))
            for (const char* p = e; *p;) {
                LookTest l{};
                int n = 0;
                if (std::sscanf(p, "%lf-%lf:%f:%f%n", &l.a, &l.b, &l.x, &l.y, &n) == 4) v.push_back(l);
                const char* c = std::strchr(p, ',');
                p = c ? c + 1 : p + std::strlen(p);
            }
        return v;
    }();
    return t;
}

void look_hook(PPUContext& ctx, u8* base) {
    u8* entry = base + u32(ctx.r[31]);
    const f64 t = std::chrono::duration<f64>(std::chrono::steady_clock::now() - g_pad_epoch).count();
    for (const LookTest& l : look_tests())
        if (t >= l.a && t < l.b) { guest_set_f32(entry + 8, l.x); guest_set_f32(entry + 12, l.y); return; }
}

// Player aim update (sub_002A4D14, called once per frame for the local player, r31 = player):
// [player + 868] is the yaw angle and [player + 864] the pitch angle in radians (adding 0.01 per
// frame turns 0.3 rad/s at 30 fps: 1:1), clamped by the game to [player + 944, player + 948].
// Both hook points sit right after the frame's stick deltas are stored (one per path, only one
// runs per frame); mouse look adds the rotation gathered since the last frame there, so it is
// 1:1 with no stick curve, turbo or speed cap (owner request 2026-10-25: the stick emulation
// felt like a mouse mapped to a controller, vertical much slower).
constexpr u32 kAimHook = 0x002A5350;   // the usual path (loc_002A533C)
constexpr u32 kAimHook2 = 0x002A5044;  // the frame-time-scaled path

// Earlier in the same update the game asks sub_00274FE4(player + 8) whether player control is
// locked (a lookup in a global manager: state 2) and, if so, zeroes this frame's stick input but
// still runs the update (owner 2026-10-25: the mouse turned the player in an in-engine cutscene,
// which the HUD heuristic of RFOM_FPS missed too). Hook right after the call: r3 = the answer.
constexpr u32 kInputLockHook = 0x002A4E88;
std::atomic<bool> g_input_locked{false};
bool g_lock_checked = false;  // in this update (one branch, [player + 16132] == 2, skips the check)

void input_lock_hook(PPUContext& ctx, u8*) {
    const bool locked = u32(ctx.r[3]) != 0;
    g_lock_checked = true;
    static bool first = true;
    if (g_input_locked.exchange(locked) != locked || first)
        log(Log::Info, "pad: player input %s by the game", locked ? "locked" : "unlocked");
    first = false;
}

// RFOM_AIM_TEST="a-b:yaw:pitch,..." (measurement): adds those values to the player's yaw / pitch
// (or the fields named by RFOM_AIM_TEST_OFF="x_offset:y_offset") every frame from a to b seconds.
const std::vector<LookTest>& aim_tests() {
    static const std::vector<LookTest> t = [] {
        std::vector<LookTest> v;
        if (const char* e = std::getenv("RFOM_AIM_TEST"))
            for (const char* p = e; *p;) {
                LookTest l{};
                if (std::sscanf(p, "%lf-%lf:%f:%f", &l.a, &l.b, &l.x, &l.y) == 4) v.push_back(l);
                const char* c = std::strchr(p, ',');
                p = c ? c + 1 : p + std::strlen(p);
            }
        return v;
    }();
    return t;
}

// The game turns the player by the stick delta times two scales (loc_002A5060: sub_001EAE48(obj,
// v, k) = v * k * obj[+4], with k = [[player + 16020] + 208] and obj = [r30 - 32052], r30 = the
// function's constant base): when their product is 0 the stick cannot turn the player, so the
// mouse must not either. Not read when the pointers look wrong (then the mouse stays on).
f32 stick_turn_scale(PPUContext& ctx, u8* base) {
    const u32 ctl = ld32(base, u32(ctx.r[31]) + 16020), obj_slot = u32(ctx.r[30]) - 32052;
    if (!mem::is_committed(obj_slot)) return 1.0f;
    const u32 obj = ld32(base, obj_slot);
    if (!ctl || !obj || !mem::is_committed(ctl + 208) || !mem::is_committed(obj + 4)) return 1.0f;
    return guest_f32(base + ctl + 208) * guest_f32(base + obj + 4);
}

// The controller mapper sub_002B12A0 (ctl = [player + 16016], one 96-byte input frame per poll)
// zeroes stick input with lockout timers the game sets and lets decay (sub_001EAD80): raw axis k
// (0 lx, 1 ly, 2 rx, 3 ry at frame +4k) while [ctl + 6272 + 4k] != 0; the logical look axes the
// player update reads (frame +24 / +28, taken from the frame offset in map bytes [[ctl + 6848] +
// 67 / 66]) while [ctl + 6296] / [ctl + 6300] != 0; all of it while [ctl + 6824] or [ctl + 6828]
// != 0. Owner 2026-10-25 (rec30/rec32, level 3-1 opening sequence): the right stick did not
// turn the player there but the mouse did. Bit 0: horizontal look locked, bit 1: vertical.
// Scripted sequences can also play recorded input instead (rec34, the level 3-1 opening): the
// mapper's input source [ctl + 6844] then walks through a buffer 0xE0 bytes per frame (0x48111400..
// for ~550 frames) instead of the live normalized sticks at 0x102CC15C (sub_000D4BC4's output).
constexpr u32 kLiveSticks = 0x102CC15C;
std::atomic<u32> g_player_ctl{0};  // [player + 16016], remembered by aim_hook (game.self only)

u32 look_lockout(u8* base, u32 player) {
    const u32 ctl = ld32(base, player + 16016);
    if (!ctl || !mem::is_committed(ctl + 6848 + 4)) return 0;
    if (ld32(base, ctl + 6844) != kLiveSticks) return 3;  // recorded input plays: the pad is not read
    auto busy = [&](u32 off) { return guest_f32(base + ctl + off) != 0.0f; };
    if (busy(6824) || busy(6828)) return 3;
    const u32 map = ld32(base, ctl + 6848);
    u32 r = 0;
    for (u32 k = 0; k < 2; k++) {
        bool locked = busy(k ? 6300 : 6296);
        if (map && mem::is_committed(map + 67)) {
            const u32 off = u32(base[map + (k ? 66 : 67)]) * 4;  // frame offset of the source value
            if (off < 16) locked = locked || busy(6272 + off);
        }
        if (locked) r |= 1u << k;
    }
    return r;
}

void aim_hook(PPUContext& ctx, u8* base) {
    u8* player = base + u32(ctx.r[31]);
    const auto now = std::chrono::steady_clock::now();
    const f32 turn_scale = stick_turn_scale(ctx, base);
    const u32 lockout = look_lockout(base, u32(ctx.r[31]));
    g_player_ctl = ld32(base, u32(ctx.r[31]) + 16016);
    g_player_ea = u32(ctx.r[31]);
    // RFOM_AIM_LOG: the mapper's input source / axis map pointers ([ctl + 6844] / [ctl + 6848]),
    // logged when they change (another way the game could cut the look input)
    static const bool log_ptrs = [] { const char* e = std::getenv("RFOM_AIM_LOG"); return e && *e && *e != '0'; }();
    if (log_ptrs) {
        static u32 last_src = 0, last_map = 0;
        const u32 ctl = ld32(base, u32(ctx.r[31]) + 16016);
        const u32 src = ctl ? ld32(base, ctl + 6844) : 0, map = ctl ? ld32(base, ctl + 6848) : 0;
        if (src != last_src || map != last_map) {
            last_src = src, last_map = map;
            log(Log::Info, "aim: controller %08X input source %08X, axis map %08X (look x/y from frame +%u / +%u)", ctl, src, map,
                map ? base[map + 67] * 4u : 0u, map ? base[map + 66] * 4u : 0u);
        }
    }
    static u32 last_lockout = 0;
    if (lockout != last_lockout) {
        last_lockout = lockout;
        log(Log::Info, "pad: look %s by the game (stick lockout / recorded input)",
            lockout == 3 ? "locked" : lockout ? (lockout == 1 ? "locked horizontally" : "locked vertically") : "unlocked");
    }
    if (!aim_tests().empty()) {
        const f64 t = std::chrono::duration<f64>(now - g_pad_epoch).count();
        static const std::pair<u32, u32> off = [] {
            std::pair<u32, u32> o{868, 864};
            if (const char* e = std::getenv("RFOM_AIM_TEST_OFF")) std::sscanf(e, "%u:%u", &o.first, &o.second);
            return o;
        }();
        for (const LookTest& l : aim_tests())
            if (t >= l.a && t < l.b) {
                guest_set_f32(player + off.first, guest_f32(player + off.first) + l.x);
                guest_set_f32(player + off.second, guest_f32(player + off.second) + l.y);
            }
    }
    // RFOM_AIM_LOG=1: once a second, how often the update ran and the player state it branches on
    static const bool aim_log = [] { const char* e = std::getenv("RFOM_AIM_LOG"); return e && *e && *e != '0'; }();
    if (aim_log) {
        static s64 last = 0;
        static u32 calls = 0, locked_calls = 0;
        calls++;
        locked_calls += g_lock_checked && g_input_locked;
        if (steady_ms(now) - last >= 1000) {
            last = steady_ms(now);
            const u32 ctl = ld32(base, u32(ctx.r[31]) + 16020), obj = ld32(base, u32(ctx.r[30]) - 32052);
            log(Log::Info, "aim: %u updates (%u locked), look lockout %u, scene %d, state984 %u, b1208 %u, s16132 %u, turn scale %g (ctl %08X+208 = %g, "
                "obj %08X+4 = %g), yaw %.3f pitch %.3f", calls, locked_calls, lockout, game_playing_scene(), ld32(base, u32(ctx.r[31]) + 984), base[u32(ctx.r[31]) + 1208],
                ld32(base, u32(ctx.r[31]) + 16132), turn_scale, ctl, ctl ? guest_f32(base + ctl + 208) : 0.0f, obj,
                obj ? guest_f32(base + obj + 4) : 0.0f, guest_f32(player + 868), guest_f32(player + 864));
            calls = locked_calls = 0;
        }
    }
#ifdef _WIN32
    g_aim_hook_ms = steady_ms(now);
    f32 yaw, pitch;
    {
        std::lock_guard<std::mutex> lk(g_aim_mutex);
        yaw = g_aim_pending_yaw;
        pitch = g_aim_pending_pitch;
        g_aim_pending_yaw = g_aim_pending_pitch = 0;
    }
    const bool locked = g_lock_checked && g_input_locked;
    g_lock_checked = false;
    // the game ignores the stick this frame, or an in-engine scene plays: the mouse does nothing
    if (locked || turn_scale == 0.0f || game_playing_scene() >= 0) return;
    if (yaw != 0 && !(lockout & 1)) guest_set_f32(player + 868, guest_f32(player + 868) - yaw);  // mouse right = yaw down
    if (pitch != 0 && !(lockout & 2)) {
        f32 p = guest_f32(player + 864) + pitch;  // mouse down = look down
        const f32 lo = guest_f32(player + 944), hi = guest_f32(player + 948);
        if (lo < hi && lo > -2.0f && hi < 2.0f) p = std::clamp(p, lo, hi);
        guest_set_f32(player + 864, p);
    }
#endif
}

// --- Resistance 2 (BCES00226) direct mouse aim ---------------------------------------------------
// R2 keeps FoM's controller mapper layout (64-frame ring of 0x60-byte input frames, live sticks via
// [ctl + 6844], axis map [ctl + 6848], lockouts at 6272 / 6296 / 6300 / 6824 / 6828); the live
// normalized sticks are at 0x012E09B0 (rx at +8, ry at +12) and the look axes the player reads at
// frame +0x18 / +0x1C come from map bytes 0x30 / 0x2F. The player update FUN_00107B04 (r31 =
// player) turns the stick into rates ([player + 1204] yaw, [player + 1200] pitch, plus the
// one-frame extras [player + 1372] / [player + 1376]), multiplies them by the zoom scales (f23 yaw,
// f21 pitch) and the frame time (FUN_006C00D0), and at 0x00108D10 holds the frame's changes in
// radians: f1 = yaw (before + f24), f29 = pitch; it then adds the pitch to the current one, clamps
// it and rotates the player's orientation matrix (+0x350) by the yaw. The hook adds the mouse
// rotation gathered since the last frame there: 1:1, no stick curve, scaled by the zoom scale like
// the stick. FUN_001A3548 (lock check, hook after its call at 0x00107EC0: r3 != 0) zeroes the
// stick in scripted moments; [player + 0x4B8] == 10 and [player + 0x3D20] >= 1 (other input
// sources: turrets / vehicles) leave the mouse on stick emulation.
constexpr u32 kR2LockHook = 0x00107EC0;
constexpr u32 kR2AimHook = 0x00108D10;
constexpr u32 kR2LiveSticks = 0x012E09B0;
constexpr u32 kR2CtlSlot = 0x00DE5170;  // TOC slot: [[slot] - 0x8000] -> {controller array, count byte at +1}
bool g_r2_lock_checked = false, g_r2_locked = false;

bool r2_aim_ok(u8* base) {
    static const int ok = [&] {
        const bool bytes = read_be32(base + 0x00107EB8) == 0x4809B691u &&  // bl FUN_001A3548
                           read_be32(base + kR2LockHook) == 0x7C630774u &&  // extsb r3,r3
                           read_be32(base + 0x00108CF8) == 0xEFA1602Au &&   // fadds f29,f1,f12 (pitch change)
                           read_be32(base + kR2AimHook) == 0xC2BE8008u &&   // lfs f21,-32760(r30)
                           read_be32(base + 0x00108D18) == 0xEFE1C02Au;     // fadds f31,f1,f24 (yaw change)
        log(Log::Info, "pad: R2 direct mouse aim %s", bytes ? "on" : "off (code bytes differ)");
        return bytes ? 1 : 0;
    }();
    return ok != 0;
}

void r2_lock_hook(PPUContext& ctx, u8* base) {
    if (!r2_aim_ok(base)) return;
    g_r2_lock_checked = true;
    const bool locked = (ctx.r[3] & 0xFF) != 0;
    static bool first = true;
    if (g_r2_locked != locked || first) log(Log::Info, "pad: player input %s by the game", locked ? "locked" : "unlocked");
    first = false;
    g_r2_locked = locked;
}

// Player 0's controller (the array FUN_0011F26C walks); 0 if the pointers look wrong.
u32 r2_controller(u8* base) {
    const u32 slot = ld32(base, kR2CtlSlot) - 0x8000;
    if (!mem::is_committed(slot)) return 0;
    const u32 arr = ld32(base, slot);
    if (!arr || !mem::is_committed(arr)) return 0;
    const u32 ctl = ld32(base, arr);
    return ctl && mem::is_committed(ctl + 0x1AC4) ? ctl : 0;
}

// Look lockouts as look_lockout (FoM), R2's map offsets and live-stick address.
u32 r2_look_lockout(u8* base, u32 ctl) {
    if (!ctl) return 0;
    if (ld32(base, ctl + 6844) != kR2LiveSticks) return 3;  // recorded input plays: the pad is not read
    auto busy = [&](u32 off) { return guest_f32(base + ctl + off) != 0.0f; };
    if (busy(6824) || busy(6828)) return 3;
    const u32 map = ld32(base, ctl + 6848);
    u32 r = 0;
    for (u32 k = 0; k < 2; k++) {
        bool locked = busy(k ? 6300 : 6296);
        if (map && mem::is_committed(map + 0x30)) {
            const u32 off = u32(base[map + (k ? 0x2F : 0x30)]) * 4;  // frame offset of the source value
            if (off < 16) locked = locked || busy(6272 + off);
        }
        if (locked) r |= 1u << k;
    }
    return r;
}

// For an agent playing (RFOM_PAD_LIVE) and testing: the player object, once per player update.
// RFOM_FREEZE="<offset>:<type><value>,..." rewrites fields of the player object every frame
// (type f = float, i = 32-bit, h = 16-bit, b = byte; "@<address>:..." = an absolute address):
// test cheats such as god mode / infinite ammo once their fields are known.
// With RFOM_PAD_LIVE, status.txt next to the live file is rewritten every 250 ms (seconds, player
// address, the four rows of the matrix at +0x350); the live command "dump" writes the player
// object's first 0x4000 bytes to dump_<n>.bin there (for finding fields by comparing dumps).
std::atomic<u32> g_r2_player{0};

void r2_player_tools(PPUContext& ctx, u8* base, u32 player, double t) {
    g_r2_player.store(player, std::memory_order_relaxed);
    // RFOM_GOD=1 (testing; an agent playing): every player update calls the game's own setter
    // behind the level-script command set_hero_health_min (FUN_00034854, descriptor 0x00D6EDE0,
    // found through the command table FUN_00065D54) with its largest argument, 4: for each hero
    // it raises the health component to (4 x 1/4) of its maximum through the component's own
    // functions, never lowering it — the player stays at full health (a single hit larger than
    // that still kills).
    static const bool god = [&] {
        const char* e = std::getenv("RFOM_GOD");
        if (!(e && *e == '1')) return false;
        const bool ok = read_be32(base + 0x00D6EDE0) == 0x00034854u && read_be32(base + 0x00034854) == 0xF821FF31u &&
                        read_be32(base + 0x00034858) == 0x7C0802A6u && read_be32(base + 0x00034864) == 0x83C280A4u;
        log(Log::Info, "RFOM_GOD: %s", ok ? "on (hero health kept full)" : "off (code bytes differ)");
        return ok;
    }();
    if (god) call_guest_callback(ctx, 0x00D6EDE0, {4});
    // The player's health component (FUN_000EBBD0, descriptor 0x00D76EF0, as FUN_00034854 gets
    // it): current health at +0xF8, maximum at +0xDC (FUN_00586978 clamps the one to the other).
    static const bool health_ok = read_be32(base + 0x00D76EF0) == 0x000EBBD0u;
    const u32 comp = health_ok ? u32(call_guest_callback(ctx, 0x00D76EF0, {player})) : 0u;
    // RFOM_INVULN=1: the flag set_invulnerability (FUN_00061C24) sets — bit 8 of the word at
    // object + 0x1F0 + 0x228, object = [moby + 0x40] (FUN_0018C464), moby taken here as
    // [player + 0x18] (to be confirmed: the status file shows the chain)
    const u32 moby = ld32(base, player + 0x18);
    const u32 gobj = moby && mem::is_committed(moby + 0x44) ? ld32(base, moby + 0x40) : 0u;
    static const bool invuln = [] { const char* e = std::getenv("RFOM_INVULN"); return e && *e == '1'; }();
    if (invuln && gobj && mem::is_committed(gobj + 0x41B)) write_be32(base + gobj + 0x418, ld32(base, gobj + 0x418) | 8u);
    struct Freeze { bool abs; u32 at; char type; u32 bits; };
    static const std::vector<Freeze> freeze = [] {
        std::vector<Freeze> v;
        const char* e = std::getenv("RFOM_FREEZE");
        for (const char* p = e; p && *p;) {
            Freeze f{};
            f.abs = *p == '@';
            if (f.abs) p++;
            char* end;
            f.at = u32(std::strtoul(p, &end, 0));
            if (*end != ':' || !end[1]) break;
            f.type = end[1];
            p = end + 2;
            if (f.type == 'f') {
                const float x = std::strtof(p, &end);
                f.bits = std::bit_cast<u32>(x);
            } else {
                f.bits = u32(std::strtol(p, &end, 0));
            }
            v.push_back(f);
            p = *end == ',' ? end + 1 : end;
            if (end == p && *p) break;
        }
        if (!v.empty()) log(Log::Info, "RFOM_FREEZE: %zu fields", v.size());
        return v;
    }();
    for (const Freeze& f : freeze) {
        const u32 a = f.abs ? f.at : player + f.at;
        if (!mem::is_committed(a) || !mem::is_committed(a + 3)) continue;
        switch (f.type) {
        case 'b': base[a] = u8(f.bits); break;
        case 'h': base[a] = u8(f.bits >> 8); base[a + 1] = u8(f.bits); break;
        default: write_be32(base + a, f.bits); break;
        }
    }
    if (!g_pad_live) return;
    std::string dir(g_pad_live);
    const size_t slash = dir.find_last_of("\\/");
    dir = slash == std::string::npos ? std::string() : dir.substr(0, slash + 1);
    if (g_live_dump.exchange(false) && mem::is_committed(player + 0x3FFF)) {
        static u32 n = 0;
        const std::string path = dir + "dump_" + std::to_string(++n) + ".bin";
        if (FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(base + player, 1, 0x4000, f);
            std::fclose(f);
            log(Log::Info, "RFOM_PAD_LIVE: player %08X dumped to %s", player, path.c_str());
        }
    }
    static double next = 0;
    if (t < next) return;
    next = t + 0.25;
    char line[160];
    std::snprintf(line, sizeof line, "time %.2f\nplayer %08X\n", t, player);
    std::string s = line;
    // world positions (x, height, z) seen in the player object: +0x3E0 (the player, to confirm)
    // and +0x5B0
    std::snprintf(line, sizeof line, "pos %.2f %.2f %.2f\npos2 %.2f %.2f %.2f\n", guest_f32(base + player + 0x3E0), guest_f32(base + player + 0x3E4),
                  guest_f32(base + player + 0x3E8), guest_f32(base + player + 0x5B0), guest_f32(base + player + 0x5B4), guest_f32(base + player + 0x5B8));
    s += line;
    if (comp && mem::is_committed(comp + 0xFC)) {
        std::snprintf(line, sizeof line, "health %.1f / %.1f (component %08X)\n", guest_f32(base + comp + 0xF8), guest_f32(base + comp + 0xDC), comp);
        s += line;
    }
    std::snprintf(line, sizeof line, "moby %08X object %08X flags %08X\n", moby, gobj, gobj && mem::is_committed(gobj + 0x41B) ? ld32(base, gobj + 0x418) : 0u);
    s += line;
    for (u32 r = 0; r < 4; r++) {
        std::snprintf(line, sizeof line, "m%u %g %g %g %g\n", r, guest_f32(base + player + 0x350 + r * 16), guest_f32(base + player + 0x354 + r * 16),
                      guest_f32(base + player + 0x358 + r * 16), guest_f32(base + player + 0x35C + r * 16));
        s += line;
    }
    const std::string tmp = dir + "status.tmp", out = dir + "status.txt";
    if (FILE* f = std::fopen(tmp.c_str(), "wb")) {
        std::fwrite(s.data(), 1, s.size(), f);
        std::fclose(f);
        std::error_code ec;
        std::filesystem::rename(tmp, out, ec);
    }
}

// R2's prompts name actions by characters U+E101-E116 (core_text_tags). FUN_002AB274 (at a
// control preset change, from FUN_002C2C18) gives each the glyph of its button: a switch on the
// action loads its button mask from the preset (crouch +0x18, use +0x2C, sprint +0x40, weapon
// switch +0x44), turns it into a button character (L2 E008, triangle E004, L3 E009, d-pad left
// E011, ...) and FUN_0076C5D8 stores it in a per-player alias table: player p, action c -> button
// at [[0x00DE65F8] - 0x8000] + 0xC + 4 (32 p + c - 0xE100). Crouch and sprint share L2, use and
// the weapon switch triangle; on the keyboard they are four keys. While the keyboard + mouse
// prompts are shown, crouch takes L3's cell and the weapon switch d-pad left's (both unused by R2's
// default preset), which the keyboard pack draws as Ctrl and Q (tools/prompts/layout_BCES00226.txt);
// with a gamepad the game's own aliases are back. Code bytes checked; RFOM_PROMPT_ALIASES=0 off.
void r2_prompt_aliases(u8* base) {
    static const bool ok = [base] {
        const std::pair<u32, u32> code[] = {{0x002AB34C, 0x813F0044}, {0x002AB36C, 0x813F0018}, {0x002AB3BC, 0x813F0040},
                                            {0x002AB518, 0x484C10C1}, {0x0076C5E4, 0x83C295F0}, {0x0076C610, 0x80FE8000},
                                            {0x0076C618, 0x90A4000C}};
        const char* e = std::getenv("RFOM_PROMPT_ALIASES");
        if (e && *e == '0') return false;
        for (auto [a, w] : code)
            if (ld32(base, a) != w) { log(Log::Info, "pad: R2 prompt aliases off (code at %08X differs)", a); return false; }
        return true;
    }();
    if (!ok) return;
    const u32 p = ld32(base, 0x00DE65F8);
    const u32 tbl = p >= 0x8000 && mem::is_committed(p - 0x8000) ? ld32(base, p - 0x8000) : 0;
    if (!tbl || !mem::is_committed(tbl) || !mem::is_committed(tbl + 0x10 + 4 * 0x20)) return;
    const bool kbm = rsx::texpack::kbm_prompts();
    struct Alias { u32 action, game, ours; };
    static constexpr Alias kAliases[] = {{0xE108, 0xE008, 0xE009}, {0xE104, 0xE004, 0xE011}};  // crouch -> L3, weapon switch -> d-pad left
    for (const Alias& a : kAliases) {
        const u32 at = tbl + 0xC + 4 * (a.action - 0xE100);  // (player 0)
        const u32 v = ld32(base, at);
        const u32 to = kbm && v == a.game ? a.ours : !kbm && v == a.ours ? a.game : v;
        if (to == v) continue;
        write_be32(base + at, to);
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 8) log(Log::Info, "pad: prompt glyph of action %04X: %04X -> %04X (%s prompts)", a.action, v, to, kbm ? "keyboard" : "gamepad");
    }
}

void r2_aim_hook(PPUContext& ctx, u8* base) {
    if (!r2_aim_ok(base)) return;
    r2_prompt_aliases(base);
    const u32 player = u32(ctx.r[31]);
    const auto now = std::chrono::steady_clock::now();
    g_r2_player_ms = steady_ms(now);
    g_r2_player_info = r2_look_lockout(base, r2_controller(base)) | (ld32(base, player + 0x4B8) & 0xFF) << 8 |
                       (std::min<u32>(ld32(base, player + 0x3D20), 0xFF) << 16);
    r2_player_tools(ctx, base, player, std::chrono::duration<double>(now - g_pad_epoch).count());
    const bool checked = g_r2_lock_checked, locked = checked && g_r2_locked;
    g_r2_lock_checked = false;
    // RFOM_AIM_LOG=1: once a second, the frame's own changes and scales (signs and units)
    static const bool aim_log = [] { const char* e = std::getenv("RFOM_AIM_LOG"); return e && *e && *e != '0'; }();
    if (aim_log) {
        static s64 last = 0;
        if (steady_ms(now) - last >= 1000) {
            last = steady_ms(now);
            const u32 ctl = r2_controller(base);
            log(Log::Info, "aim: player %08X yaw change %g pitch change %g (scales %g / %g, rates %g / %g) lock %d/%d state %u alt %d ctl %08X lockout %u",
                player, ctx.f[1], ctx.f[29], ctx.f[23], ctx.f[21], guest_f32(base + player + 1204), guest_f32(base + player + 1200), int(checked),
                int(g_r2_locked), ld32(base, player + 0x4B8), s32(ld32(base, player + 0x3D20)), ctl, r2_look_lockout(base, ctl));
        }
    }
    if (ld32(base, player + 0x4B8) == 10 || s32(ld32(base, player + 0x3D20)) >= 1) return;  // other input: stick emulation
#ifdef _WIN32
    g_r2_aim_ms = steady_ms(now);
    f32 yaw, pitch;
    {
        std::lock_guard<std::mutex> lk(g_aim_mutex);
        yaw = g_aim_pending_yaw;
        pitch = g_aim_pending_pitch;
        g_aim_pending_yaw = g_aim_pending_pitch = 0;
    }
    // RFOM_AIM_TEST="a-b:yaw:pitch" (R2): a simulated mouse turning by those radians per frame
    // (yaw positive = right, pitch positive = down) from a to b seconds after cellPadInit
    const f64 t = std::chrono::duration<f64>(now - g_pad_epoch).count();
    for (const LookTest& l : aim_tests())
        if (t >= l.a && t < l.b) { yaw += l.x; pitch += l.y; }
    if (locked) return;
    const u32 lockout = r2_look_lockout(base, r2_controller(base));
    // RFOM_AIM_SIGN="y:p" (calibration): multipliers for the yaw / pitch the mouse adds
    static const std::pair<f32, f32> sign = [] {
        std::pair<f32, f32> s{-1.0f, -1.0f};
        if (const char* e = std::getenv("RFOM_AIM_SIGN")) std::sscanf(e, "%f:%f", &s.first, &s.second);
        return s;
    }();
    if (yaw != 0 && !(lockout & 1)) ctx.f[1] += double(sign.first * yaw * f32(ctx.f[23]));
    if (pitch != 0 && !(lockout & 2)) ctx.f[29] = double(f32(ctx.f[29] + double(sign.second * pitch * f32(ctx.f[21]))));
#endif
}

// --- Resistance 3 (BCES01118) direct mouse aim (opt-in: RFOM_MOUSE_AIM=1) -------------------------
// R3 keeps the controller mapper of FoM / R2 (FUN_0019C360; controllers at [0x01069F00] + i x 0x1AC4,
// 64-frame ring of 0x60-byte input frames, current one at [ctl + 0x1AA4]); the look axes are frame
// +0x18 / +0x1C (from map bytes +99 / +98), zeroed while the lockout timers [ctl + 6296] / [ctl + 6300]
// run, all input while [ctl + 6824] / [ctl + 6828] do. The hero's input update FUN_0017BCE8 (r31 =
// hero, called from FUN_00196FB8) negates them, applies the invert-y setting (FUN_0017BA98), turns
// them into rates (FUN_0017B208, by control mode [hero + 0x534]: 0 on foot, 7 = no look), scales the
// rates (FUN_0017A458: pitch x [hero + 0x4EC], yaw x [hero + 0x4F0], and while zooming ([hero + 0x9F8]
// != [0x0017A444]) x the zoom multipliers it leaves at sp+0x228 (yaw) / sp+0x22C (pitch)) and stores
// them at [hero + 0x52C] (pitch) / [hero + 0x530] (yaw). Later (0x0017C68C ...) each rate x dt
// (FUN_007EEC70: rate x [moby + 0xD4] x [0x012DAE0C]) is added to f31 (the frame's pitch change) and
// f30 (yaw change), in radians; then the pitch (f17) is wrapped (FUN_00B78B50), clamped and the
// orientation rebuilt. Hook 0x0017C6B4 (the fcmpu after the yaw product) adds the mouse rotation
// gathered since the last frame to f31 / f30: 1:1, no stick curve, scaled by the game's zoom
// multipliers (hook 0x0017C0F8, after FUN_0017A458 returns). Not with another input source
// ([hero + 0x16B0] >= 1, scripted / remote) or another control mode (turrets, vehicles: stick
// emulation), and the mouse is dropped while the game locks the look (lockouts,
// control mode 7: the opening cinematic of haven_town_center), a cinematic has the camera
// (r3_cutscene_cinematic) or a scale is 0.
constexpr u32 kR3ZoomHook = 0x0017C0F8;
constexpr u32 kR3AimHook = 0x0017C6B4;
constexpr u32 kR3CtlArray = 0x01069F00;
f32 g_r3_zoom_yaw = 1, g_r3_zoom_pitch = 1;  // (the game's thread only)

bool r3_aim_ok(u8* base) {
    static const int ok = [&] {
        const char* e = std::getenv("RFOM_MOUSE_AIM");
        if (!(e && *e == '1')) return 0;
        const bool bytes = read_be32(base + 0x0017C0E0) == 0x30C10228u &&  // addic r6,r1,0x228 (zoom multiplier, yaw)
                           read_be32(base + 0x0017C0E4) == 0x30E1022Cu &&  // addic r7,r1,0x22C (pitch)
                           read_be32(base + 0x0017C0F4) == 0x4BFFE365u &&  // bl FUN_0017A458
                           read_be32(base + kR3ZoomHook) == 0xC0210210u &&  // lfs f1,0x210(r1)
                           read_be32(base + 0x0017A4D4) == 0xC02309F8u &&  // lfs f1,0x9F8(r3) (zoom state)
                           read_be32(base + 0x0017C69C) == 0xEFE1F82Au &&  // fadds f31,f1,f31 (pitch change)
                           read_be32(base + 0x0017C6A8) == 0xC03F0530u &&  // lfs f1,0x530(r31) (yaw rate)
                           read_be32(base + 0x0017C6B0) == 0x486725C1u &&  // bl FUN_007EEC70
                           read_be32(base + kR3AimHook) == 0xFC1F9000u &&  // fcmpu cr0,f31,f18
                           read_be32(base + 0x0017C6B8) == 0xEFC1F02Au;    // fadds f30,f1,f30 (yaw change)
        log(Log::Info, "pad: R3 direct mouse aim %s", bytes ? "on (RFOM_MOUSE_AIM)" : "off (code bytes differ)");
        return bytes ? 1 : 0;
    }();
    return ok != 0;
}

// Player 0's controller (FUN_0019D498 walks [0x01069F00] + i x 0x1AC4); 0 if the pointer looks wrong.
u32 r3_controller(u8* base) {
    const u32 arr = ld32(base, kR3CtlArray);
    return arr && mem::is_committed(arr + 0x1AC4) ? arr : 0;
}

// Bit 0: horizontal look locked, bit 1: vertical (lockout timers as r2_look_lockout, R3's offsets).
u32 r3_look_lockout(u8* base, u32 ctl) {
    if (!ctl) return 0;
    auto busy = [&](u32 off) { return guest_f32(base + ctl + off) != 0.0f; };
    if (busy(6824) || busy(6828)) return 3;
    const u32 map = ld32(base, ctl + 6848);
    u32 r = 0;
    for (u32 k = 0; k < 2; k++) {
        bool locked = busy(k ? 6300 : 6296);
        if (map && mem::is_committed(map + 99)) {
            const u32 off = u32(base[map + (k ? 98 : 99)]) * 4;  // frame offset of the raw source value
            if (off < 16) locked = locked || busy(6272 + off);
        }
        if (locked) r |= 1u << k;
    }
    return r;
}

void r3_zoom_hook(PPUContext& ctx, u8* base) {
    if (!r3_aim_ok(base)) return;
    const u32 hero = u32(ctx.r[31]), sp = u32(ctx.r[1]);
    const bool zoom = guest_f32(base + hero + 0x9F8) != guest_f32(base + 0x0017A444);
    g_r3_zoom_yaw = zoom ? guest_f32(base + sp + 0x228) : 1.0f;
    g_r3_zoom_pitch = zoom ? guest_f32(base + sp + 0x22C) : 1.0f;
}

// RFOM_HERO_STATE=1 (opt-in, the automated player's game-state feed): the hero object FUN_0017BCE8
// works on (r31 at the aim hook, whatever RFOM_MOUSE_AIM says), for r3_test_tools' status file.
std::atomic<u32> g_r3_hero_obj{0};

void r3_aim_hook(PPUContext& ctx, u8* base) {
    static const bool hero_state = [base] {
        const char* e = std::getenv("RFOM_HERO_STATE");
        return e && *e == '1' && read_be32(base + kR3AimHook) == 0xFC1F9000u &&  // fcmpu cr0,f31,f18
               read_be32(base + 0x0017C6A8) == 0xC03F0530u;                       // lfs f1,0x530(r31): r31 is the hero
    }();
    if (hero_state) g_r3_hero_obj.store(u32(ctx.r[31]), std::memory_order_relaxed);
    if (!r3_aim_ok(base)) return;
    const u32 hero = u32(ctx.r[31]);
    const auto now = std::chrono::steady_clock::now();
    const u32 mode = ld32(base, hero + 0x534);
    const s32 source = s32(ld32(base, hero + 0x16B0));
    const u32 ctl = r3_controller(base);
    const u32 lockout = r3_look_lockout(base, ctl);
    const u64 cine = r3_cutscene_cinematic();
    const f32 scale_pitch = guest_f32(base + hero + 0x4EC), scale_yaw = guest_f32(base + hero + 0x4F0);
    // RFOM_AIM_LOG=1: once a second, the frame's own changes, scales and the states the mouse
    // depends on; changes of the input source / mode / lockout / cinematic always
    static const bool aim_log = [] { const char* e = std::getenv("RFOM_AIM_LOG"); return e && *e && *e != '0'; }();
    {
        static u32 last_state = ~0u;
        static u64 last_cine = ~0ull;
        const u32 state = mode | u32(std::min(std::max(source, 0), 255)) << 8 | lockout << 16;
        if (state != last_state || cine != last_cine) {
            const bool stick = source >= 1 || (mode != 0 && mode != 7);
            log(Log::Info, "pad: R3 hero %08X control mode %u, input source %d, look lockout %u, camera cinematic %016llX: mouse %s", hero, mode,
                source, lockout, (unsigned long long)cine, stick ? "on stick" : mode == 0 && !lockout && !cine ? "aims" : "dropped");
            last_state = state, last_cine = cine;
        }
    }
    // (RFOM_AIM_LOG: the mouse rotation added and dropped since the last line, radians)
    static f64 added_yaw = 0, added_pitch = 0, dropped = 0;
    if (aim_log) {
        static s64 last = 0;
        if (steady_ms(now) - last >= 1000) {
            last = steady_ms(now);
            const u32 frame = ctl ? ctl + (ld32(base, ctl + 0x1AA4) & 63) * 0x60 : 0;
            log(Log::Info, "aim: hero %08X pitch %g, pitch change %g yaw change %g (rates %g / %g, scales %g / %g, zoom %g / %g) ctl %08X look %g %g "
                "src %08X; mouse added yaw %g pitch %g, dropped %g",
                hero, ctx.f[17], ctx.f[31], ctx.f[30], guest_f32(base + hero + 0x52C), guest_f32(base + hero + 0x530), scale_pitch, scale_yaw,
                g_r3_zoom_pitch, g_r3_zoom_yaw, ctl, frame ? guest_f32(base + frame + 0x18) : 0.0f, frame ? guest_f32(base + frame + 0x1C) : 0.0f,
                ctl ? ld32(base, ctl + 6844) : 0u, added_yaw, added_pitch, dropped);
            added_yaw = added_pitch = dropped = 0;
            // RFOM_AIM_LOG=2: also the game's invert-y setting ([[ctl + 6848] + 4]) and the hero's
            // orientation (FUN_007C7A14(.., yaw, pitch) -> hero + 0x370, rows of 4 floats)
            static const bool more = [] { const char* e = std::getenv("RFOM_AIM_LOG"); return e && *e == '2'; }();
            if (more) {
                const u32 map = ctl ? ld32(base, ctl + 6848) : 0;
                const u8* m = base + hero + 0x370;
                log(Log::Info, "aim: invert %u, orientation %.4f %.4f %.4f / %.4f %.4f %.4f / %.4f %.4f %.4f", map ? ld32(base, map + 4) : 0u,
                    guest_f32(m), guest_f32(m + 4), guest_f32(m + 8), guest_f32(m + 16), guest_f32(m + 20), guest_f32(m + 24),
                    guest_f32(m + 32), guest_f32(m + 36), guest_f32(m + 40));
            }
        }
    }
    if (source >= 1 || (mode != 0 && mode != 7)) return;  // other input (turrets, vehicles): stick emulation
#ifdef _WIN32
    g_r3_aim_ms = steady_ms(now);
    f32 yaw, pitch;
    {
        std::lock_guard<std::mutex> lk(g_aim_mutex);
        yaw = g_aim_pending_yaw;
        pitch = g_aim_pending_pitch;
        g_aim_pending_yaw = g_aim_pending_pitch = 0;
    }
    // RFOM_AIM_TEST="a-b:yaw:pitch" (R3 as R2): a simulated mouse turning by those radians per frame
    // (yaw positive = right, pitch positive = down) from a to b seconds after cellPadInit
    const f64 t = std::chrono::duration<f64>(now - g_pad_epoch).count();
    for (const LookTest& l : aim_tests())
        if (t >= l.a && t < l.b) { yaw += l.x; pitch += l.y; }
    if (cine || mode == 7) {  // a cinematic has the camera / the game takes the look away: the mouse does nothing
        dropped += std::abs(yaw) + std::abs(pitch);
        return;
    }
    // RFOM_AIM_SIGN="y:p" (calibration): multipliers for the yaw / pitch the mouse adds. As in R2,
    // stick right = negative yaw, stick down (game's invert off) = negative pitch, looking down
    // (headless calibration 2026-10-31: stick down -> pitch -1.48, the floor; mouse yaw -1.864 rad
    // turned the orientation at hero + 0x370 by 1.864 rad)
    static const std::pair<f32, f32> sign = [] {
        std::pair<f32, f32> s{-1.0f, -1.0f};
        if (const char* e = std::getenv("RFOM_AIM_SIGN")) std::sscanf(e, "%f:%f", &s.first, &s.second);
        return s;
    }();
    if (yaw != 0 && !(lockout & 1) && scale_yaw != 0.0f) {
        const f32 d = sign.first * yaw * g_r3_zoom_yaw;
        ctx.f[30] = double(f32(ctx.f[30] + double(d)));
        added_yaw += d;
    } else {
        dropped += std::abs(yaw);
    }
    if (pitch != 0 && !(lockout & 2) && scale_pitch != 0.0f) {
        const f32 d = sign.second * pitch * g_r3_zoom_pitch;
        ctx.f[31] = double(f32(ctx.f[31] + double(d)));
        added_pitch += d;
    } else {
        dropped += std::abs(pitch);
    }
#endif
}
} // namespace

// Mouse counts since the last call (pointer titles: the mouse is captured as for mouse look, F2 frees it).
bool pad_pointer_delta(int& dx, int& dy) {
    dx = g_pointer_dx.exchange(0);
    dy = g_pointer_dy.exchange(0);
    return dx || dy;
}

// The pointer target a script item ("point=x/y" in RFOM_PAD_SCRIPT / RFOM_PAD_LIVE) holds right now.
bool pad_script_point(s32& x, s32& y) {
    const auto now = std::chrono::steady_clock::now();
    if (const s64 c = g_menu_click_ms.load(); c && steady_ms(now) - c < kMenuClickMs) { x = 640; y = 657; return true; }
    const double t = std::chrono::duration<double>(now - g_pad_epoch).count();
    std::lock_guard<std::mutex> lk(g_script_mutex);
    for (const auto& p : g_script)
        if (p.point && t >= p.at && t < p.until) { x = p.px; y = p.py; return true; }
    return false;
}

u32 pad0_digital_buttons() { return g_pad0_digital.load(std::memory_order_relaxed); }

u32 pad0_active_device() { return g_active_device.load(std::memory_order_relaxed); }

u32 pad0_prompt_device() {
    if (const u32 d = pad0_active_device()) return d;
    const HostPad h = host_pad();
    return h.connected ? h.kind : 1;
}

void pad_host_start() { start_host_pad(); }
void pad_host_stop() {
    if (!g_host_thread_started.load() || env_on("RFOM_NO_PAD")) return;
    g_host_stop = true;
    for (int i = 0; i < 100 && !g_host_stopped.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

void pad_control_map_opened() {
#ifdef _WIN32
    g_resume_until_ms.store(0);
    if (!pad_pointer_title() || dse_level_state() != 1) return;
    const s64 now = steady_ms(std::chrono::steady_clock::now());
    g_start_tap_ms.store(now);
    g_resume_from_ms.store(now + 900);  // (the pause menu has slid in by then)
    log(Log::Info, "pad: control map over a level: pausing it");
#endif
}
void pad_control_map_closed() {
#ifdef _WIN32
    const s64 from = g_resume_from_ms.exchange(0);
    if (!from) return;
    const s64 now = steady_ms(std::chrono::steady_clock::now());
    g_resume_from_ms.store(std::max(from, now + 100));
    g_resume_until_ms.store(std::max(from, now) + 1500);
#endif
}

namespace {
#ifdef _WIN32
// The labels of an action's keys, in the order of the binding list.
std::vector<std::string> action_keys(const char* action) {
    std::vector<std::string> v;
    for (const KbmKey& k : kbm_config().keys)
        if (std::strcmp(kbm_tab()[k.action].name, action) == 0) v.push_back(key_label(k.vk));
    return v;
}
std::string key_spec(const std::string& l) {
    if (l == "Mouse1") return "mouse:L";
    if (l == "Mouse2") return "mouse:R";
    if (l == "Mouse3") return "mouse:M";
    if (l == "WheelUp" || l == "WheelDown") return "mouse:wheel";
    return "key:" + l;
}
std::string action_spec(const char* action) {
    const auto k = action_keys(action);
    return k.empty() ? std::string() : key_spec(k[0]);
}
// Up / left / down / right as one glyph: the letter keys if all four have one (WASD), else the first of each.
std::string weapon_spec() {
    static const char* const act[4] = {"weapon_up", "weapon_left", "weapon_down", "weapon_right"};
    std::string first, letters;
    for (int i = 0; i < 4; i++) {
        std::string f, l;
        for (const std::string& k : action_keys(act[i])) {
            if (k.rfind("Mouse", 0) == 0 || k.rfind("Wheel", 0) == 0) continue;
            if (f.empty()) f = k;
            if (l.empty() && k.size() == 1) l = k;
        }
        if (f.empty()) return {};
        first += (i ? "|" : "") + f;
        if (l.empty()) letters.clear();
        if (!l.empty() && (i == 0 || !letters.empty())) letters += (i ? "|" : "") + l;
    }
    return "quad:" + (std::count(letters.begin(), letters.end(), '|') == 3 ? letters : first);
}
#endif
// A pad's shoulder button for the game's L1 / R1 / L2 / R2, through swap_triggers: {the pad's own place, glyph}.
std::pair<std::string, std::string> shoulder(u32 device, char side, int n) {
    if (!env_on("RFOM_PAD_CLASSIC")) n = 3 - n;
    const bool ps = device == 3;
    const std::string s(1, side), xbox = s + (n == 1 ? "B" : "T");
    return {xbox, (n == 1 ? "bumper:" : "trigger:") + (ps ? s + char('0' + n) : xbox)};
}
bool motion_pad() { return env_on("RFOM_PAD_GYRO") && host_pad().has_accel; }
}  // namespace

std::string control_glyph(u32 device, const std::string& b) {
#ifdef _WIN32
    if (device <= 1) {
        static const std::pair<const char*, const char*> acts[] = {{"cross", "kinesis"}, {"circle", "fast_reticule"}, {"square", "reload_alt"},
            {"triangle", "stasis"}, {"l1", "reload"}, {"l2", "melee"}, {"r1", "fire"}, {"r2", "alt_fire"}, {"start", "pause"},
            {"start_menu", "menu_confirm"}, {"select", "select"}, {"shake", "shake"}};
        for (const auto& [n, a] : acts)
            if (b == n) return action_spec(a);
        if (b == "ls") return "mouse:move";
        if (b == "dpad") {  // the wheel reads better than four small keys
            const auto up = action_keys("weapon_up"), down = action_keys("weapon_down");
            if (std::count(up.begin(), up.end(), "WheelUp") && std::count(down.begin(), down.end(), "WheelDown")) return "mouse:wheel";
            return weapon_spec();
        }
        if (b == "rs") {
            const auto u = action_keys("blade_out"), d = action_keys("blade_in");
            return u.empty() || d.empty() ? std::string() : "pair:" + u[0] + "|" + d[0];
        }
        return {};
    }
#endif
    const bool ps = device == 3;
    if (b == "cross") return ps ? "psface:cross" : "face:A";
    if (b == "circle") return ps ? "psface:circle" : "face:B";
    if (b == "square") return ps ? "psface:square" : "face:X";
    if (b == "triangle") return ps ? "psface:triangle" : "face:Y";
    if (b == "l1") return shoulder(device, 'L', 1).second;
    if (b == "l2") return shoulder(device, 'L', 2).second;
    if (b == "r1") return shoulder(device, 'R', 1).second;
    if (b == "r2") return shoulder(device, 'R', 2).second;
    if (b == "ls") return ps ? "stick:L" : "stick:LS";
    if (b == "rs") return ps ? "vstick:R" : "vstick:RS";
    if (b == "dpad") return "dpad:all";
    if (b == "start" || b == "start_menu") return ps ? "pill:OPTIONS" : "menu:";
    if (b == "select") return ps ? "pill:CREATE" : "view:";
    if (b == "shake") return motion_pad() ? "shake:" : ps ? "click:L3" : "click:LS";
    return {};
}

std::vector<ControlRow> control_map(u32 device) {
    std::vector<ControlRow> v;
    auto g = [&](const char* b) { return control_glyph(device, b); };
    auto add = [&](int group, std::vector<std::string> glyphs, const char* what, const std::string& anchor = {}) {
        std::erase(glyphs, std::string());
        if (!glyphs.empty()) v.push_back({group, std::move(glyphs), what, anchor});
    };
    if (device <= 1) {
#ifdef _WIN32
        add(0, {g("ls")}, "Aim");
        add(0, {g("r1")}, "Fire");
        add(0, {g("r2")}, "Alternate fire mode");
        add(0, {g("l1"), g("square")}, "Reload (again in the marked zone: instant)");
        add(0, {g("l2")}, "Melee strike");
        add(0, {g("cross")}, "Kinesis, use; grabbed: after the shake");
        add(0, {g("triangle")}, "Stasis");
        add(0, {g("circle")}, "Faster reticule, held");
        add(0, {g("rs")}, "Ripper blade out / in");
        std::string wheel;
        for (const std::string& k : action_keys("weapon_up"))
            if (k.rfind("Wheel", 0) == 0) wheel = "mouse:wheel";
        add(1, {weapon_spec(), wheel}, "Change weapon");
        add(1, {g("shake")}, "Shake: Glow Worm, when grabbed");
        add(1, {g("select")}, "RIG status");
        add(2, {g("start")}, "Pause, resume, back");
        add(2, {"mouse:L", g("start_menu")}, "Confirm in menus");
        add(2, {action_spec("menu_back")}, "Back in menus");
        add(2, {"key:F1"}, "This control map");
        add(2, {"key:F2"}, "Free the mouse, take it back");
        add(2, {"key:F10"}, "PC settings, exit to desktop");
        add(2, {"key:F11"}, "Window / fullscreen");
#endif
        return v;
    }
    const auto L1 = shoulder(device, 'L', 1), L2 = shoulder(device, 'L', 2), R1 = shoulder(device, 'R', 1), R2 = shoulder(device, 'R', 2);
    const bool ps = device == 3, upper_l1 = L1.first == "LT", upper_r1 = R1.first == "RT";
    const char *reload = "Reload (again in the marked zone: instant)", *melee = "Melee strike", *fire = "Fire", *alt = "Alternate fire mode";
    add(0, {upper_l1 ? L1.second : L2.second}, upper_l1 ? reload : melee, "LT");
    add(0, {upper_l1 ? L2.second : L1.second}, upper_l1 ? melee : reload, "LB");
    add(0, {g("select")}, "RIG status", "BACK");
    if (ps) add(0, {g("dpad")}, "Change weapon", "DPAD");
    add(0, {g("ls")}, "Aim", "LS");
    if (!ps) add(0, {g("dpad")}, "Change weapon", "DPAD");
    add(1, {upper_r1 ? R1.second : R2.second}, upper_r1 ? fire : alt, "RT");
    add(1, {upper_r1 ? R2.second : R1.second}, upper_r1 ? alt : fire, "RB");
    add(1, {g("start")}, "Pause menu", "START");
    add(1, {g("triangle")}, "Stasis", "Y");
    add(1, {g("circle")}, "Faster reticule, held", "B");
    add(1, {g("square")}, "Reload", "X");
    add(1, {g("cross")}, "Kinesis, use; grabbed: after the shake", "A");
    add(1, {g("rs")}, "Ripper blade out / in", "RS");
    add(2, {g("shake")}, motion_pad() ? "Shake: Glow Worm, when grabbed" : "Click a stick to shake: Glow Worm, grabs");
    add(2, {g("select"), g("start")}, "PC settings, exit to desktop");
    return v;
}

u32 pad0_menu_buttons(u32* kind) {
    const HostPad h = host_pad();
    if (kind) *kind = h.kind;
    if (!h.connected) return 0;
    constexpr int kHalf = 16384;
    const u32 b = h.buttons;
    u32 m = 0;
    if ((b & HB_UP) || h.ly < -kHalf) m |= MENU_UP;
    if ((b & HB_DOWN) || h.ly > kHalf) m |= MENU_DOWN;
    if ((b & HB_LEFT) || h.lx < -kHalf) m |= MENU_LEFT;
    if ((b & HB_RIGHT) || h.lx > kHalf) m |= MENU_RIGHT;
    static const std::pair<u32, u32> map[] = {{HB_SOUTH, MENU_A}, {HB_EAST, MENU_B}, {HB_WEST, MENU_X}, {HB_NORTH, MENU_Y}, {HB_LB, MENU_LB},
                                              {HB_RB, MENU_RB},   {HB_START, MENU_START}, {HB_BACK, MENU_BACK}};
    for (const auto& [hb, mb] : map)
        if (b & hb) m |= mb;
    return m;
}

bool pad_live_shot(std::string& path) {
    if (!g_pad_live) return false;
    std::lock_guard<std::mutex> lk(g_live_shot_mutex);
    if (g_live_shot.empty()) return false;
    path.swap(g_live_shot);
    g_live_shot.clear();
    return true;
}

// START on port 0 right now, read directly (for code that runs while the game does not poll,
// e.g. the cutscene pause): gamepad Start, Esc while our window has focus (not with RFOM_NO_KBM),
// or a scripted press. No side effects (no mouse deltas, recording or replay).
bool pad0_start_now() {
    static const bool kbm_off = [] { const char* e = std::getenv("RFOM_NO_KBM"); return e && *e && *e != '0'; }();
    if (const HostPad h = host_pad(); h.connected && (h.buttons & HB_START)) return true;
#ifdef _WIN32
    if (!kbm_off && our_window_focused() && kbm_start_held()) return true;
#endif
    if (g_pad_live || !g_script.empty()) {
        PadState s;
        apply_pad_script(s);
        if (s.d1 & BTN_START) return true;
    }
    return false;
}

// Button prompts while keyboard / mouse is the active device: the name of the first key bound to
// the first action in kKbmActions that presses one of `button`'s bits (digital1 | digital2 << 16,
// as pad0_digital_buttons) in gameplay or in menus; "" if no key does.
std::string kbm_key_for_pad_button(u32 button, bool gameplay) {
#ifdef _WIN32
    for (size_t a = 0; a < kKbmCount; a++) {
        PadState p;
        int mx = 0, my = 0;
        press_out(p, gameplay ? kbm_tab()[a].game : kbm_tab()[a].menu, mx, my);
        if (!((u32(p.d1) | u32(p.d2) << 16) & button)) continue;
        for (const KbmKey& k : kbm_config().keys)
            if (k.action == a) return key_label(k.vk);
    }
#endif
    (void)button, (void)gameplay;
    return "";
}

bool game_player_active() { return aim_hook_active(std::chrono::steady_clock::now()); }

// (in-engine cutscenes keep the player update running with input unlocked (live run 124): look
// must not be locked out either)
bool r2_player_in_control() {
    return steady_ms(std::chrono::steady_clock::now()) - g_r2_player_ms.load() < 250 && !g_r2_locked && !(g_r2_player_info.load() & 3);
}

std::string r2_player_state_text() {
    const bool running = steady_ms(std::chrono::steady_clock::now()) - g_r2_player_ms.load() < 250;
    const u32 i = g_r2_player_info.load();
    if (!running) return "player update not running";
    char b[128];
    std::snprintf(b, sizeof b, "player update running, input %s, look lockout %u, state %u / %u", g_r2_locked ? "locked" : "unlocked", i & 3, (i >> 8) & 0xFF, i >> 16);
    return b;
}

bool game_input_playback() {
    const u32 ctl = g_player_ctl.load(std::memory_order_relaxed);
    if (!ctl || !aim_hook_active(std::chrono::steady_clock::now()) || !mem::is_committed(ctl + 6844 + 4)) return false;
    return read_be32(mem::base() + ctl + 6844) != kLiveSticks;
}

// --- cellKb / cellMouse / cellKey2Char (Heavenly Sword): initialised, no device connected ----------
// PC keyboard and mouse reach the game through hooks in its own input code (as in the Resistance
// projects), not through the PS3 USB keyboard / mouse libraries.
constexpr u32 CELL_KB_ERROR_NO_DEVICE = 0x80121007, CELL_MOUSE_ERROR_NO_DEVICE = 0x80121107;
static u32 g_kb_max = 0, g_mouse_max = 0;

static void cellKbInit(PPUContext& ctx, u8*) { g_kb_max = std::min<u32>(u32(ctx.r[3]), 127); ctx.r[3] = CELL_OK; }
static void cellMouseInit(PPUContext& ctx, u8*) { g_mouse_max = std::min<u32>(u32(ctx.r[3]), 127); ctx.r[3] = CELL_OK; }
static void kb_mouse_ok(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }
// CellKbInfo {u32 max_connect, now_connect, info; u8 status[127]}
static void cellKbGetInfo(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[3]);
    if (!p) { ctx.r[3] = 0x80121004; return; }  // CELL_KB_ERROR_INVALID_PARAMETER
    std::memset(base + p, 0, 12 + 127);
    st32(base, p, g_kb_max);
    ctx.r[3] = CELL_OK;
}
// CellMouseInfo {u32 max_connect, now_connect, info; u16 vendor_id[127], product_id[127]; u8 status[127]}
static void cellMouseGetInfo(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[3]);
    if (!p) { ctx.r[3] = 0x80121104; return; }  // CELL_MOUSE_ERROR_INVALID_PARAMETER
    std::memset(base + p, 0, 12 + 2 * 127 * 2 + 127);
    st32(base, p, g_mouse_max);
    ctx.r[3] = CELL_OK;
}
// CellKbConfig {u32 arrange, read_mode, code_type}
static void cellKbGetConfiguration(PPUContext& ctx, u8* base) {
    if (u32 p = u32(ctx.r[4])) std::memset(base + p, 0, 12);
    ctx.r[3] = CELL_KB_ERROR_NO_DEVICE;
}
static void kb_no_device(PPUContext& ctx, u8*) { ctx.r[3] = CELL_KB_ERROR_NO_DEVICE; }
static void mouse_no_device(PPUContext& ctx, u8*) { ctx.r[3] = CELL_MOUSE_ERROR_NO_DEVICE; }
static void cellKbCnvRawCode(PPUContext& ctx, u8*) { ctx.r[3] = 0; }  // (u16 character: none)
// cellKey2CharOpen(CellKey2CharHandle* (u32)) / Close / GetChar(handle, rawcode, ..., u32* charNum, ...) / SetMode
static void cellKey2CharOpen(PPUContext& ctx, u8* base) {
    if (u32 p = u32(ctx.r[3])) st32(base, p, 1);
    ctx.r[3] = CELL_OK;
}
static void cellKey2CharGetChar(PPUContext& ctx, u8* base) {
    if (u32 p = u32(ctx.r[6])) st32(base, p, 0);  // no characters
    if (u32 p = u32(ctx.r[7])) base[p] = 0;       // not processed
    ctx.r[3] = CELL_OK;
}

void register_cell_pad() {
    const char* m = "sys_io";
    register_import(m, "cellKbInit", cellKbInit);
    register_import(m, "cellKbEnd", kb_mouse_ok);
    register_import(m, "cellKbGetInfo", cellKbGetInfo);
    register_import(m, "cellKbGetConfiguration", cellKbGetConfiguration);
    register_import(m, "cellKbRead", kb_no_device);
    register_import(m, "cellKbClearBuf", kb_no_device);
    register_import(m, "cellKbSetCodeType", kb_no_device);
    register_import(m, "cellKbSetReadMode", kb_no_device);
    register_import(m, "cellKbCnvRawCode", cellKbCnvRawCode);
    register_import(m, "cellMouseInit", cellMouseInit);
    register_import(m, "cellMouseEnd", kb_mouse_ok);
    register_import(m, "cellMouseGetInfo", cellMouseGetInfo);
    register_import(m, "cellMouseGetData", mouse_no_device);
    register_import(m, "cellMouseClearBuf", mouse_no_device);
    register_import("cellKey2char", "cellKey2CharOpen", cellKey2CharOpen);
    register_import("cellKey2char", "cellKey2CharClose", kb_mouse_ok);
    register_import("cellKey2char", "cellKey2CharGetChar", cellKey2CharGetChar);
    register_import("cellKey2char", "cellKey2CharSetMode", kb_mouse_ok);
    register_import(m, "cellPadInit", cellPadInit);
    register_import(m, "cellPadEnd", cellPadEnd);
    register_import(m, "cellPadGetInfo", cellPadGetInfo);
    register_import(m, "cellPadGetInfo2", cellPadGetInfo2);
    register_import(m, "cellPadPeriphGetInfo", cellPadPeriphGetInfo);
    register_import(m, "cellPadGetData", cellPadGetData);
    register_import(m, "cellPadSetPressMode", cellPadSetPressMode);
    register_import(m, "cellPadSetSensorMode", cellPadSetSensorMode);
    register_import(m, "cellPadSetPortSetting", cellPadSetPortSetting);
    register_import(m, "cellPadSetActDirect", cellPadSetActDirect);
    register_import(m, "cellPadInfoPressMode", cellPadInfoPressMode);
    register_import(m, "cellPadInfoSensorMode", cellPadInfoSensorMode);
    register_guest_hook(kLookHook, fom_only<look_hook>);  // FoM game.self (BCES00001) only
    register_guest_hook(kAimHook, fom_only<aim_hook>);
    register_guest_hook(kAimHook2, fom_only<aim_hook>);
    register_guest_hook(kInputLockHook, fom_only<input_lock_hook>);
    register_guest_hook(kR2LockHook, r2_lock_hook);
    register_guest_hook(kR2AimHook, r2_aim_hook);
    register_guest_hook(kR3ZoomHook, r3_zoom_hook);  // R3 (BCES01118), RFOM_MOUSE_AIM=1 only
    register_guest_hook(kR3AimHook, r3_aim_hook);

}

// For other titles' player tools (game_patches.cpp, R3): the live command "dump" (taken once) and
// the folder of the RFOM_PAD_LIVE file ("" without it).
bool pad_live_take_dump() { return g_live_dump.exchange(false); }
u32 r3_hero_object() { return g_r3_hero_obj.load(std::memory_order_relaxed); }
std::string pad_live_dir() {
    if (!g_pad_live) return {};
    std::string dir(g_pad_live);
    const size_t slash = dir.find_last_of("\\/");
    return slash == std::string::npos ? std::string() : dir.substr(0, slash + 1);
}

} // namespace rfom::hle

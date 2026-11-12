// cellSysutil: system settings, system-event callbacks, video/audio output
// configuration and the system cache. The emulated console presents a 720p
// 16:9 display with stereo LPCM output.
#include "modules.hpp"
#include <rfom/lv2.hpp>
#include <rfom/settings.hpp>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace rfom::hle {

namespace {

using namespace lv2;

// --- System parameters -----------------------------------------------------------
enum : u32 {
    PARAM_LANG = 0x0111, PARAM_ENTER_BUTTON_ASSIGN = 0x0112, PARAM_NICKNAME = 0x0113, PARAM_DATE_FORMAT = 0x0114,
    PARAM_TIME_FORMAT = 0x0115, PARAM_TIMEZONE = 0x0116, PARAM_SUMMERTIME = 0x0117,
    PARAM_GAME_PARENTAL_LEVEL = 0x0121, PARAM_GAME_PARENTAL_LEVEL0_RESTRICT = 0x0123,
    PARAM_CURRENT_USERNAME = 0x0131, PARAM_CURRENT_USER_HAS_NP_ACCOUNT = 0x0141, PARAM_CAMERA_PLFREQ = 0x0151,
    PARAM_PAD_RUMBLE = 0x0152, PARAM_KEYBOARD_TYPE = 0x0153, PARAM_PAD_AUTOOFF = 0x0156,
};
constexpr u32 CELL_SYSUTIL_ERROR_VALUE = 0x8002B102;
constexpr u32 CELL_SYSUTIL_ERROR_SIZE = 0x8002B103;

s32 system_param_int(u32 id, bool& known) {
    known = true;
    switch (id) {
    case PARAM_LANG: return 1;                 // English (US)
    case PARAM_ENTER_BUTTON_ASSIGN: return 1;  // cross confirms
    case PARAM_DATE_FORMAT: return 1;          // DD/MM/YYYY
    case PARAM_TIME_FORMAT: return 1;          // 24-hour
    case PARAM_TIMEZONE: return 0;             // minutes from UTC
    case PARAM_SUMMERTIME: return 0;
    case PARAM_GAME_PARENTAL_LEVEL: return 0;  // parental control off
    case PARAM_GAME_PARENTAL_LEVEL0_RESTRICT: return 0;
    case PARAM_CURRENT_USER_HAS_NP_ACCOUNT: return 0;
    case PARAM_CAMERA_PLFREQ: return 0;
    case PARAM_PAD_RUMBLE: return 1;
    case PARAM_KEYBOARD_TYPE: return 0;
    case PARAM_PAD_AUTOOFF: return 0;
    }
    known = false;
    return 0;
}

// cellSysutilGetSystemParamInt(id, s32* value)
void cellSysutilGetSystemParamInt(PPUContext& ctx, u8* base) {
    u32 id = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    bool known;
    s32 v = system_param_int(id, known);
    if (!known) {
        // Older SDKs used ids we have no table for; report "off/0" rather than fail.
        static std::set<u32> warned;
        if (warned.insert(id).second) log(Log::Warn, "cellSysutilGetSystemParamInt: unknown id 0x%04X, returning 0", id);
    }
    st32(base, out, u32(v));
    ctx.r[3] = CELL_OK;
}

// cellSysutilGetSystemParamString(id, char* buf, u32 bufsize)
void cellSysutilGetSystemParamString(PPUContext& ctx, u8* base) {
    u32 id = u32(ctx.r[3]), buf = u32(ctx.r[4]), size = u32(ctx.r[5]);
    if (!buf) { ctx.r[3] = CELL_EFAULT; return; }
    const char* v;
    switch (id) {
    case PARAM_NICKNAME: v = "PS3"; break;
    case PARAM_CURRENT_USERNAME: v = "User"; break;
    default: ctx.r[3] = CELL_SYSUTIL_ERROR_VALUE; return;
    }
    size_t len = std::strlen(v) + 1;
    if (size < len) { ctx.r[3] = CELL_SYSUTIL_ERROR_SIZE; return; }
    std::memset(base + buf, 0, size);
    std::memcpy(base + buf, v, len);
    ctx.r[3] = CELL_OK;
}

// --- System callbacks ------------------------------------------------------------
// Four slots of {OPD, userdata}; events (exit request, XMB open/close, ...)
// will be delivered from cellSysutilCheckCallback once the host raises them.
std::mutex g_cb_mutex;
struct Callback { u32 func = 0, userdata = 0; } g_callbacks[4];

void cellSysutilRegisterCallback(PPUContext& ctx, u8*) {
    u32 slot = u32(ctx.r[3]);
    if (slot >= 4) { ctx.r[3] = CELL_SYSUTIL_ERROR_VALUE; return; }
    std::lock_guard<std::mutex> lk(g_cb_mutex);
    g_callbacks[slot] = {u32(ctx.r[4]), u32(ctx.r[5])};
    ctx.r[3] = CELL_OK;
}
void cellSysutilUnregisterCallback(PPUContext& ctx, u8*) {
    u32 slot = u32(ctx.r[3]);
    if (slot >= 4) { ctx.r[3] = CELL_SYSUTIL_ERROR_VALUE; return; }
    std::lock_guard<std::mutex> lk(g_cb_mutex);
    g_callbacks[slot] = {};
    ctx.r[3] = CELL_OK;
}
// Calls into the game that the system makes "at the next cellSysutilCheckCallback" (dialog results).
struct Deferred { u32 func; u64 a0, a1; };
std::vector<Deferred> g_deferred;  // g_cb_mutex

void cellSysutilCheckCallback(PPUContext& ctx, u8*) {
    std::vector<Deferred> run;
    {
        std::lock_guard<std::mutex> lk(g_cb_mutex);
        run.swap(g_deferred);
    }
    for (const Deferred& d : run) call_guest_callback(ctx, d.func, {d.a0, d.a1});
    ctx.r[3] = CELL_OK;
}

// --- Message dialogs -------------------------------------------------------------
// cellMsgDialogOpen2(type, const char* msg, callback(s32 button, void* userdata), userdata, extParam) and
// cellMsgDialogOpenErrorCode(errorCode, callback, userdata, extParam). There is no dialog on screen yet:
// the text is logged and the dialog is **answered at once** (Dead Space Extraction, 2026-11-11): a dialog
// with buttons gets YES / OK at the game's next cellSysutilCheckCallback; one without buttons (progress,
// "please wait") stays open until the game closes it, and the callback then gets BUTTON_NONE.
// RFOM_MSGDIALOG_ANSWER=no answers YES/NO dialogs with NO.
constexpr u32 CELL_MSGDIALOG_ERROR_PARAM = 0x8002B301, CELL_MSGDIALOG_ERROR_DIALOG_NOT_OPENED = 0x8002B302;
constexpr s32 CELL_MSGDIALOG_BUTTON_NONE = -1, CELL_MSGDIALOG_BUTTON_OK = 1, CELL_MSGDIALOG_BUTTON_YES = 1, CELL_MSGDIALOG_BUTTON_NO = 2,
              CELL_MSGDIALOG_BUTTON_ESCAPE = 3;
struct MsgDialog { bool open = false; u32 callback = 0, userdata = 0; } g_dialog;  // g_cb_mutex

// RFOM_MSGDIALOG_UI=1 (opt-in until seen in a window, 2026-11-12): the dialog is shown over the game picture
// in the settings overlay's look (settings::show_message, on the window thread) and the player's answer goes
// to the callback: YES / NO, OK, or BUTTON_ESCAPE for a notice; a dialog without buttons stays until the game
// closes it. Without a visible window (headless runs) and without the switch, the answers above.
struct ShownDialog { bool active = false; u32 seq = 0; int buttons = 0; std::string text; u32 callback = 0, userdata = 0; } g_shown;  // g_cb_mutex
std::atomic<bool> g_shown_closed{false};  // the game closed / aborted the dialog on screen
bool shown_closed() { return g_shown_closed.load(); }
bool dialog_ui() {
    static const bool on = [] { const char* e = std::getenv("RFOM_MSGDIALOG_UI"); return e && e[0] == '1'; }();
    return on;
}

void open_dialog(PPUContext& ctx, u32 button_type, const std::string& text, u32 callback, u32 userdata, bool cancel_ok = false, u32 type = 0) {
    static const bool answer_no = [] { const char* e = std::getenv("RFOM_MSGDIALOG_ANSWER"); return e && (e[0] == 'n' || e[0] == 'N'); }();
    std::string one_line = text;
    std::replace(one_line.begin(), one_line.end(), '\n', '|');
    std::lock_guard<std::mutex> lk(g_cb_mutex);
    if (dialog_ui()) {
        g_shown = {true, g_shown.seq + 1, button_type == 0 ? (cancel_ok ? 3 : 0) : button_type == 1 ? 1 : 2, text, callback, userdata};
        g_shown_closed = false;
        if (present_post_system_dialog()) {
            g_dialog = {true, callback, userdata};
            log(Log::Info, "msg dialog (%s, type %X): \"%s\" -> shown in a window", button_type == 1 ? "YES / NO" : button_type ? "OK" : cancel_ok ? "notice" : "no buttons",
                type, one_line.c_str());
            ctx.r[3] = CELL_OK;
            return;
        }
        g_shown.active = false;  // no visible window: answered as below
    }
    if (button_type == 0 && cancel_ok) {
        // No buttons, cancel allowed: a notice the player dismisses with the back button (Extraction's "saves data
        // automatically" text; the game waits for it). Dismissed at once: the callback gets BUTTON_ESCAPE.
        log(Log::Info, "msg dialog (notice, type %X): \"%s\" -> dismissed (no dialog UI yet)", type, one_line.c_str());
        g_dialog = {};
        if (callback) g_deferred.push_back({callback, u64(s64(CELL_MSGDIALOG_BUTTON_ESCAPE)), userdata});
    } else if (button_type == 0) {
        g_dialog = {true, callback, userdata};
        log(Log::Info, "msg dialog (no buttons, cancel disabled, type %X; open until the game closes it): \"%s\"", type, one_line.c_str());
    } else {
        const s32 button = button_type == 1 ? (answer_no ? CELL_MSGDIALOG_BUTTON_NO : CELL_MSGDIALOG_BUTTON_YES) : CELL_MSGDIALOG_BUTTON_OK;
        log(Log::Info, "msg dialog (%s): \"%s\" -> answered %s (no dialog UI yet)", button_type == 1 ? "YES / NO" : "OK", one_line.c_str(),
            button_type == 1 ? (answer_no ? "NO" : "YES") : "OK");
        g_dialog = {};
        if (callback) g_deferred.push_back({callback, u64(s64(button)), userdata});
    }
    ctx.r[3] = CELL_OK;
}
void cellMsgDialogOpen2(PPUContext& ctx, u8* base) {
    const u32 type = u32(ctx.r[3]), msg = u32(ctx.r[4]);
    if (!msg) { ctx.r[3] = CELL_MSGDIALOG_ERROR_PARAM; return; }
    const std::string text(reinterpret_cast<const char*>(base + msg), strnlen(reinterpret_cast<const char*>(base + msg), 512));
    open_dialog(ctx, (type >> 4) & 7, text, u32(ctx.r[5]), u32(ctx.r[6]), !(type & 0x80), type);  // CELL_MSGDIALOG_TYPE_BUTTON_TYPE_*: 0 none, 1 YESNO, 2 OK
}
void cellMsgDialogOpenErrorCode(PPUContext& ctx, u8*) {
    char text[64];
    std::snprintf(text, sizeof text, "error code 0x%08X", u32(ctx.r[3]));
    open_dialog(ctx, 2, text, u32(ctx.r[4]), u32(ctx.r[5]));
}
// cellMsgDialogClose(float delay ms): closes the open dialog; its callback gets BUTTON_NONE.
void cellMsgDialogClose(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_cb_mutex);
    if (!g_dialog.open) { ctx.r[3] = CELL_MSGDIALOG_ERROR_DIALOG_NOT_OPENED; return; }
    log(Log::Info, "msg dialog closed by the game");
    if (g_dialog.callback) g_deferred.push_back({g_dialog.callback, u64(s64(CELL_MSGDIALOG_BUTTON_NONE)), g_dialog.userdata});
    g_dialog = {};
    g_shown.active = false;
    g_shown_closed = true;
    ctx.r[3] = CELL_OK;
}
// cellMsgDialogAbort(): closes it without a callback.
void cellMsgDialogAbort(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_cb_mutex);
    ctx.r[3] = g_dialog.open ? CELL_OK : CELL_MSGDIALOG_ERROR_DIALOG_NOT_OPENED;
    g_dialog = {};
    g_shown.active = false;
    g_shown_closed = true;
}
void msg_dialog_progress(PPUContext& ctx, u8*) {
    std::lock_guard<std::mutex> lk(g_cb_mutex);
    ctx.r[3] = g_dialog.open ? CELL_OK : CELL_MSGDIALOG_ERROR_DIALOG_NOT_OPENED;
}

// --- Video out ---------------------------------------------------------------------
constexpr u32 CELL_VIDEO_OUT_ERROR_ILLEGAL_PARAMETER = 0x8002B222;
constexpr u32 CELL_VIDEO_OUT_ERROR_UNSUPPORTED_VIDEO_OUT = 0x8002B225;
constexpr u8 RES_1080 = 1, RES_720 = 2, RES_480 = 4, RES_576 = 5;
constexpr u8 kDisplayResolution = RES_720;
constexpr u8 ASPECT_16_9 = 2;

bool resolution_size(u32 id, u16& w, u16& h) {
    switch (id) {
    case RES_1080: w = 1920; h = 1080; return true;
    case RES_720: w = 1280; h = 720; return true;
    case RES_480: w = 720; h = 480; return true;
    case RES_576: w = 720; h = 576; return true;
    }
    return false;
}

std::mutex g_video_mutex;
u8 g_video_res = kDisplayResolution, g_video_aspect = ASPECT_16_9;

// cellVideoOutGetState(videoOut, deviceIndex, CellVideoOutState*)
void cellVideoOutGetState(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[3]), st = u32(ctx.r[5]);
    if (!st) { ctx.r[3] = CELL_EFAULT; return; }
    if (out > 1) { ctx.r[3] = CELL_VIDEO_OUT_ERROR_UNSUPPORTED_VIDEO_OUT; return; }
    std::memset(base + st, 0, 16);
    if (out == 1) { st8(base, st, 1); ctx.r[3] = CELL_OK; return; }  // secondary: disabled
    std::lock_guard<std::mutex> lk(g_video_mutex);
    st8(base, st + 0, 0);              // state: enabled
    st8(base, st + 1, 1);              // colour space: RGB
    st8(base, st + 8, g_video_res);    // displayMode.resolutionId
    st8(base, st + 9, 1);              // scanMode: progressive
    st8(base, st + 10, 0);             // conversion: none
    st8(base, st + 11, g_video_aspect);
    st16(base, st + 14, 0x0001);       // refresh rate: 59.94 Hz
    ctx.r[3] = CELL_OK;
}

// cellVideoOutGetResolution(resolutionId, CellVideoOutResolution* {u16 w, u16 h})
void cellVideoOutGetResolution(PPUContext& ctx, u8* base) {
    u32 id = u32(ctx.r[3]), out = u32(ctx.r[4]);
    if (!out) { ctx.r[3] = CELL_EFAULT; return; }
    u16 w, h;
    if (!resolution_size(id, w, h)) { ctx.r[3] = CELL_VIDEO_OUT_ERROR_ILLEGAL_PARAMETER; return; }
    st16(base, out, w);
    st16(base, out + 2, h);
    ctx.r[3] = CELL_OK;
}

// cellVideoOutGetResolutionAvailability(videoOut, resolutionId, aspect, option) -> 1/0
void cellVideoOutGetResolutionAvailability(PPUContext& ctx, u8*) {
    u32 out = u32(ctx.r[3]), id = u32(ctx.r[4]);
    ctx.r[3] = (out == 0 && (id == RES_720 || id == RES_480 || id == RES_576)) ? 1 : 0;
}

// cellVideoOutConfigure(videoOut, CellVideoOutConfiguration*, option*, waitForEvent)
void cellVideoOutConfigure(PPUContext& ctx, u8* base) {
    u32 out = u32(ctx.r[3]), cfg = u32(ctx.r[4]);
    if (!cfg) { ctx.r[3] = CELL_EFAULT; return; }
    if (out != 0) { ctx.r[3] = CELL_VIDEO_OUT_ERROR_UNSUPPORTED_VIDEO_OUT; return; }
    u8 res = ld8(base, cfg), format = ld8(base, cfg + 1), aspect = ld8(base, cfg + 2);
    u32 pitch = ld32(base, cfg + 12);
    u16 w, h;
    if (!resolution_size(res, w, h)) { ctx.r[3] = CELL_VIDEO_OUT_ERROR_ILLEGAL_PARAMETER; return; }
    {
        std::lock_guard<std::mutex> lk(g_video_mutex);
        g_video_res = res;
        if (aspect) g_video_aspect = aspect;
    }
    log(Log::Info, "cellVideoOutConfigure: %ux%u format %u aspect %u pitch %u", w, h, format, aspect, pitch);
    ctx.r[3] = CELL_OK;
}

// --- Audio out ---------------------------------------------------------------------
constexpr u32 CODING_LPCM = 0, FS_48KHZ = 0x04;

// cellAudioOutGetSoundAvailability(audioOut, type, fs, option) -> max channels
void cellAudioOutGetSoundAvailability(PPUContext& ctx, u8*) {
    u32 out = u32(ctx.r[3]), type = u32(ctx.r[4]), fsr = u32(ctx.r[5]);
    ctx.r[3] = (out == 0 && type == CODING_LPCM && (fsr & FS_48KHZ)) ? 2 : 0;
}

// cellAudioOutConfigure(audioOut, CellAudioOutConfiguration*, option*, waitForEvent)
void cellAudioOutConfigure(PPUContext& ctx, u8* base) {
    u32 cfg = u32(ctx.r[4]);
    if (!cfg) { ctx.r[3] = CELL_EFAULT; return; }
    // CellAudioOutConfiguration {u8 channel, u8 encoder, u8 reserved[10], u32 downMixer}
    log(Log::Info, "cellAudioOutConfigure: %u channels, encoder %u, down-mixer %u", ld8(base, cfg), ld8(base, cfg + 1), ld32(base, cfg + 12));
    audio_set_downmixer(ld32(base, cfg + 12));
    ctx.r[3] = CELL_OK;
}

// --- System cache ------------------------------------------------------------------
// cellSysCacheMount(CellSysCacheParam* {char cacheId[32], char getCachePath[1024], ...})
constexpr u32 CELL_SYSCACHE_RET_OK_CLEARED = 0, CELL_SYSCACHE_RET_OK_RELAYED = 1;
constexpr u32 CELL_SYSCACHE_ERROR_PARAM = 0x8002BC03;

void cellSysCacheMount(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[3]);
    if (!p) { ctx.r[3] = CELL_SYSCACHE_ERROR_PARAM; return; }
    std::string id(reinterpret_cast<const char*>(base + p), strnlen(reinterpret_cast<const char*>(base + p), 32));
    for (char c : id)
        if (!(std::isalnum(u8(c)) || c == '_' || c == '-')) { ctx.r[3] = CELL_SYSCACHE_ERROR_PARAM; return; }
    // (with the patched main menu the cache is <id>_menu: FIOS caches disc blocks there, the menu
    // archive's TOC included; front_end_menu.cpp)
    std::string guest = id.empty() ? "/dev_hdd1/caches" : "/dev_hdd1/caches/" + id + front_end_cache_suffix();
    std::memset(base + p + 32, 0, 1024);
    std::memcpy(base + p + 32, guest.c_str(), guest.size());
    // Host side: the writable user folder backs /dev_hdd1 (see cell_fs.cpp).
    ctx.r[3] = fs_mkdirs(guest) ? CELL_SYSCACHE_RET_OK_RELAYED : CELL_SYSCACHE_RET_OK_CLEARED;
    log(Log::Info, "cellSysCacheMount(\"%s\") -> %s", id.c_str(), guest.c_str());
}

// --- Disc game -----------------------------------------------------------------------
// cellDiscGameGetBootDiscInfo(CellDiscGameSystemFileParam* {char titleId[10], pad[2], u32 parentalLevel, pad[16]})
void cellDiscGameGetBootDiscInfo(PPUContext& ctx, u8* base) {
    u32 p = u32(ctx.r[3]);
    if (!p) { ctx.r[3] = CELL_EFAULT; return; }
    std::string id = sfo_string("TITLE_ID");
    std::memset(base + p, 0, 32);
    std::memcpy(base + p, id.data(), std::min<size_t>(id.size(), 9));
    st32(base, p + 12, sfo_int("PARENTAL_LEVEL"));
    ctx.r[3] = CELL_OK;
}
// Disc swaps never happen; the callbacks are accepted and never called.
void cellDiscGameRegisterDiscChangeCallback(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }
void cellDiscGameUnregisterDiscChangeCallback(PPUContext& ctx, u8*) { ctx.r[3] = CELL_OK; }

} // namespace

// Window thread (the game window's procedure, on present_post_system_dialog's message): shows the waiting
// dialog and queues the game's callback with the answer for its next cellSysutilCheckCallback. A dialog
// opened while another is on screen is shown after it.
void system_dialog_on_window_thread(void* hwnd) {
    static bool busy = false;
    if (busy) return;  // (re-entered through the message loop of the dialog on screen: the loop below takes it)
    busy = true;
    for (;;) {
        ShownDialog d;
        {
            std::lock_guard<std::mutex> lk(g_cb_mutex);
            if (!g_shown.active) break;
            d = g_shown;
        }
        const int r = settings::show_message(hwnd, d.text, d.buttons, shown_closed);
        std::lock_guard<std::mutex> lk(g_cb_mutex);
        if (!g_shown.active || g_shown.seq != d.seq) continue;  // closed by the game meanwhile (its callback is queued), or replaced
        g_shown.active = false;
        if (d.buttons == 0 || r == 0) break;  // no buttons: stays the game's to close (or no window could be made)
        const s32 button = d.buttons == 1 ? (r == 1 ? CELL_MSGDIALOG_BUTTON_YES : CELL_MSGDIALOG_BUTTON_NO)
                         : d.buttons == 3 ? CELL_MSGDIALOG_BUTTON_ESCAPE : CELL_MSGDIALOG_BUTTON_OK;
        log(Log::Info, "msg dialog answered in the window: %s", d.buttons == 1 ? (r == 1 ? "YES" : "NO") : d.buttons == 3 ? "dismissed" : "OK");
        g_dialog = {};
        if (d.callback) g_deferred.push_back({d.callback, u64(s64(button)), d.userdata});
    }
    busy = false;
}

void register_cell_sysutil() {
    const char* m = "cellSysutil";
    register_import(m, "cellSysutilGetSystemParamInt", cellSysutilGetSystemParamInt);
    register_import(m, "cellSysutilGetSystemParamString", cellSysutilGetSystemParamString);
    register_import(m, "cellSysutilRegisterCallback", cellSysutilRegisterCallback);
    register_import(m, "cellSysutilUnregisterCallback", cellSysutilUnregisterCallback);
    register_import(m, "cellSysutilCheckCallback", cellSysutilCheckCallback);
    register_import(m, "cellMsgDialogOpen2", cellMsgDialogOpen2);
    register_import(m, "cellMsgDialogOpenErrorCode", cellMsgDialogOpenErrorCode);
    register_import(m, "cellMsgDialogClose", cellMsgDialogClose);
    register_import(m, "cellMsgDialogAbort", cellMsgDialogAbort);
    register_import(m, "cellMsgDialogProgressBarSetMsg", msg_dialog_progress);
    register_import(m, "cellMsgDialogProgressBarInc", msg_dialog_progress);
    register_import(m, "cellVideoOutGetState", cellVideoOutGetState);
    register_import(m, "cellVideoOutGetResolution", cellVideoOutGetResolution);
    register_import(m, "cellVideoOutGetResolutionAvailability", cellVideoOutGetResolutionAvailability);
    register_import(m, "cellVideoOutConfigure", cellVideoOutConfigure);
    register_import(m, "cellAudioOutGetSoundAvailability", cellAudioOutGetSoundAvailability);
    register_import(m, "cellAudioOutConfigure", cellAudioOutConfigure);
    register_import(m, "cellSysCacheMount", cellSysCacheMount);
    register_import(m, "cellDiscGameGetBootDiscInfo", cellDiscGameGetBootDiscInfo);
    register_import(m, "cellDiscGameRegisterDiscChangeCallback", cellDiscGameRegisterDiscChangeCallback);
    register_import(m, "cellDiscGameUnregisterDiscChangeCallback", cellDiscGameUnregisterDiscChangeCallback);
}

} // namespace rfom::hle

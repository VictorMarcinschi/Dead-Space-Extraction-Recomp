// Internal: registration entry points of the HLE system-library modules.
#pragma once
#include <rfom/runtime.hpp>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace rfom::hle {

void register_sys_prx_for_user();
void register_cell_fs();
void register_cell_sysmodule();
void register_cell_sysutil();
void register_cell_gcm_sys();
void register_cell_pad();
void register_game_debug_hooks();  // game_debug_hooks.cpp
void register_game_patches();      // game_patches.cpp
s32 game_playing_scene();          // cell_gcm_sys.cpp: game.self's playing in-engine scene id, -1 = none
bool fom_game_self();              // cell_gcm_sys.cpp: this is FoM's game.self (BCES00001), by its frame limiter's code bytes
// FoM (BCES00001) hooks: run F only on FoM's game.self (code bytes checked), inert on other titles.
template <GuestHookFn F> void fom_only(PPUContext& ctx, u8* base) { if (fom_game_self()) F(ctx, base); }
std::string fs_last_level_pack();  // cell_fs.cpp: the last level whose level_uncached.psarc was opened
u32 pad0_digital_buttons();        // cell_pad.cpp: the game's last port 0 read, digital1 | digital2 << 16
bool pad0_start_now();             // cell_pad.cpp: START held right now (read directly, no side effects)
// cell_pad.cpp: the source of the last non-neutral port 0 input: 0 none yet, 1 keyboard / mouse,
// 2 Xbox controller, 3 PlayStation controller (DualShock / DualSense), 4 other gamepad.
u32 pad0_active_device();
u32 pad0_prompt_device();          // the same for prompts: before any input, the controller connected (else keyboard + mouse)
void pad_host_start();             // starts the controller thread (the launcher: no game calls cellPadInit)
void pad_host_stop();              // ends it and lets go of the controllers (for good in this process)
// A button of the game ("cross", "l1", "dpad", "start", "shake", ...) as it is pressed on a device: a glyph for
// ui_paint.hpp's draw_glyph, with the trigger layout and keybindings.txt applied. "": no key.
std::string control_glyph(u32 device, const std::string& button);
// The control map (F1, launcher): keyboard + mouse: group 0 combat, 1 weapons and RIG, 2 menus and PC; controllers:
// group 0 / 1 left / right of the drawn pad with a line to `anchor`, 2 below it.
struct ControlRow { int group; std::vector<std::string> glyphs; std::string what, anchor; };
std::vector<ControlRow> control_map(u32 device);
void pad_control_map_opened();     // the F1 map: pauses a running level, and resumes it when closed
void pad_control_map_closed();
// cell_pad.cpp: the controller on port 0 for the settings overlay (F10): MENU_* bits (directions from
// the d-pad or the left stick past half way) and its pad0_active_device() kind in *kind; 0 without one.
// While the overlay is open the game reads a neutral controller.
enum MenuButton : u32 {
    MENU_UP = 1u << 0, MENU_DOWN = 1u << 1, MENU_LEFT = 1u << 2, MENU_RIGHT = 1u << 3, MENU_A = 1u << 4, MENU_B = 1u << 5,
    MENU_X = 1u << 6, MENU_Y = 1u << 7, MENU_LB = 1u << 8, MENU_RB = 1u << 9, MENU_START = 1u << 10, MENU_BACK = 1u << 11,
};
u32 pad0_menu_buttons(u32* kind);
// cell_pad.cpp (kKbmActions + keybindings.txt): the key bound to a PS3 button (pad0_digital_buttons
// bits) in gameplay / in menus, e.g. "R", "Mouse1", "Space"; "" if none (button prompts)
std::string kbm_key_for_pad_button(u32 button, bool gameplay);
bool pad_live_shot(std::string& path);  // cell_pad.cpp: RFOM_PAD_LIVE requested a screenshot of the next flip (path, "{flip}")
bool game_movie_playing();         // game_patches.cpp: game.self's movie player is polling a movie
void r3_test_tools();              // game_patches.cpp: RFOM_GOD / RFOM_INFINITE_AMMO / status file, at every flip (R3)
bool pad_live_take_dump();         // cell_pad.cpp: the RFOM_PAD_LIVE command "dump" was given (taken once)
std::string pad_live_dir();        // cell_pad.cpp: the RFOM_PAD_LIVE file's folder ("" without it)
u32 r3_hero_object();              // cell_pad.cpp: R3's hero object (FUN_0017BCE8's r31) at its last input update, RFOM_HERO_STATE=1; 0 none
// front_end_menu.cpp: the main menu's PC SETTINGS (<user>/pc_settings.ini -> RFOM_ variables, before
// anything reads them) and the patched menu (an overlay of global_cached.psarc).
void pc_settings_init(const std::filesystem::path& user);
void front_end_init(const std::filesystem::path& game, const std::filesystem::path& user);
std::string front_end_cache_suffix();  // appended to the system cache id while the patched menu is served
float pc_fps_period();             // the frame-rate target's period (RFOM_FPS / menu), 0 = the game's own limiter
bool pc_vsync();                   // V-sync (RFOM_VSYNC / menu), live
void audio_set_paused(bool on);    // cell_audio.cpp: the block clock stops (silence out) while paused
bool game_input_playback();        // cell_pad.cpp: game.self plays recorded controller input (scripted sequence)
bool game_player_active();         // cell_pad.cpp: game.self's player update ran in the last 250 ms
bool r2_player_in_control();       // cell_pad.cpp: R2's player update ran in the last 250 ms, input / look not locked
std::string r2_player_state_text(); // cell_pad.cpp: the above's inputs, for logs
u64 r3_cutscene_cinematic();       // cell_gcm_sys.cpp: R3's playing cinematic that has the camera (its handle), 0 none
// cellAudioOutConfigure's down-mixer (0 none: an 8-channel port's front pair only, 1/2 fold-down).
void audio_set_downmixer(u32 type);
void register_cell_audio();
void register_cell_mic();
void register_cell_codec();
void register_cell_spurs();
void register_cell_game();
void register_cell_gem_camera();  // PS Move / PlayStation Eye: "no device" (out of scope)
void register_cell_sail();        // cellSail media player: empty sessions (no decoders yet)
void register_net_offline();      // cellNetCtl / sys_net: no network (out of scope)
void register_cell_savedata();
void register_sce_np();
void register_cell_font();  // cellFont / cellFontFT: installed, no system font glyphs (cell_font.cpp)
// Guest coroutines on host fibers (ppu_fibers.cpp): a title's hooks at its own swapcontext pair call these at
// the save routine's entry (r3 = the context block) and at the restore routine's entry (restore_fn = its address).
void guest_context_saved(u32 block);
void guest_context_restore(PPUContext& ctx, u8* base, u32 restore_fn);
void register_cell_misc();  // cellRtc, cellUserInfo, cellSysCache, out-of-scope stubs (trophies, sys_net)
// The SDK version the executable was built with (sys_process_param; 0 if absent): structure
// layouts that changed between SDKs are chosen by it.
u32 game_sdk_version();
void dump_spurs();  // thread dumps: workload state and SPU event counts

// Display output (rsx_present_d3d12.cpp): a window with a D3D12 swap chain. present_init
// returns false when headless (--headless / RFOM_HEADLESS=1) or if D3D12 is unavailable.
// present_frame converts a big-endian X8R8G8B8 image and presents it; with `readback`, it
// also returns the presented back buffer (B8G8R8A8, swap-chain size) — for tests.
bool present_init(u32 width, u32 height);
void present_frame(const u8* pixels, u32 pitch, u32 width, u32 height, std::vector<u32>* readback = nullptr);
// Live control (RFOM_PAD_LIVE "window=show" / "window=hide", tools/autoplay's take / yield control): the request,
// and its execution on the flip thread (creates the window and swap chain of a headless run on the first show).
void present_window_request(bool show);
void present_window_poll(u32 width, u32 height);
// A headless run's window is on screen right now ("window=show" took effect and it was not hidden again): someone
// took control, so the physical gamepad counts (cell_pad.cpp, headless runs ignore it otherwise).
bool present_live_window_shown();
// The live view's rate (RFOM_FEED): RFOM_PAD_LIVE "feed=<fps>" (cell_gcm_sys.cpp).
void feed_fps_request(double fps);
// System dialogs (cellMsgDialog) in a window over the game picture (RFOM_MSGDIALOG_UI=1): cell_sysutil.cpp
// queues the dialog and posts to the game window (false: no visible window); the window thread then runs
// system_dialog_on_window_thread, which shows it (settings::show_message) and delivers the answer.
bool present_post_system_dialog();
bool present_post_quit_question();  // "Quit to desktop?" over the picture, yes ends the process; false: no visible window
void present_post_settings();  // opens the settings overlay (F10) from another thread; nothing without a visible window
void system_dialog_on_window_thread(void* hwnd);
// The startup precompile's progress screen (rsx_d3d12.cpp Renderer::precompile), after present_init.
void precompile_screen(u32 done, u32 total, const char* phase);
// --precompile-preview (launcher): that screen at w x h to a PNG, without a window or GPU (the disc art from user / game folder).
bool precompile_screen_preview(const std::string& png, u32 w, u32 h, u32 done, u32 total, double eta_s, const std::string& user_root,
                               const std::string& game_root, const std::string& elf_path);
// Startup (runtime.cpp, before the guest starts): the renderer created early and every shader
// and pipeline state built, with that screen (cell_gcm_sys.cpp; RFOM_PRECOMPILE).
void precompile_shaders(const std::vector<std::pair<u32, u32>>& exe_ranges);

// RSX survey (rsx_survey.cpp; RFOM_RSX_SURVEY=<dir>): how the game drives the RSX.
void rsx_survey_init(u32 local_base, u32 io_base);
bool rsx_survey_on();
void rsx_survey_method(u32 reg, u32 arg);  // reg includes the subchannel (bits 15-13)
void rsx_survey_flip();
void rsx_survey_note(const char* what);

// Allocates a thread-local storage block from the process TLS image; returns r13.
u32 alloc_thread_tls();
// Prepares a context for running guest callbacks on a runtime-owned host thread.
void init_callback_context(PPUContext& ctx, u32 thread_id, u32 stack_size, const char* name);
// Calls the guest function described by `opd` ({code, toc}) on `ctx`.
void call_guest_opd(PPUContext& ctx, u32 opd);

// Calls a guest function with up to 8 integer arguments on `ctx` and returns its r3; all of
// the caller's registers are preserved (for callbacks made from inside an HLE import).
u64 call_guest_callback(PPUContext& ctx, u32 opd, std::initializer_list<u64> args);

// Scratch memory carved out of the calling guest thread's stack for the lifetime of the
// object (structures handed to guest callbacks). Blocks are zero-filled.
class GuestStackScratch {
public:
    explicit GuestStackScratch(PPUContext& ctx) : ctx_(ctx), saved_sp_(ctx.r[1]) {}
    ~GuestStackScratch() { ctx_.r[1] = saved_sp_; }
    GuestStackScratch(const GuestStackScratch&) = delete;
    GuestStackScratch& operator=(const GuestStackScratch&) = delete;
    u32 alloc(u32 size);
private:
    PPUContext& ctx_;
    u64 saved_sp_;
};

// Host paths the virtual file system maps guest devices onto.
void fs_configure(const LaunchOptions& opts);
// Creates a directory tree on a writable guest device; returns true if it already existed.
bool fs_mkdirs(const std::string& guest_path);
// Host path of a guest path on any mounted device; nullopt if unmapped.
std::optional<std::filesystem::path> fs_host_path(const std::string& guest_path);
// Host path of a guest path on a writable device (/dev_hdd0, /dev_hdd1); nullopt otherwise.
std::optional<std::filesystem::path> fs_writable_host_path(const std::string& guest_path);
// Last-modification time of a host file or directory in Unix seconds (0 if missing).
s64 fs_mtime_unix(const std::filesystem::path& host);
// The level pack the game opened last (packed/levels/level<N>): N, -1 before any (texture dump index).
s32 fs_current_level();
// A read-only host file served with other bytes: `patches` (file offset, bytes) replace ranges of
// it and `tail` follows its end. fs_add_overlay applies it to files opened by a guest path ending in
// `suffix` whose host file still has `host_size` bytes (front_end_menu.cpp: global_cached.psarc).
struct FileOverlay {
    u64 host_size = 0;
    std::vector<std::pair<u64, std::vector<u8>>> patches;
    std::vector<u8> tail;
    u64 size() const { return host_size + tail.size(); }
};
void fs_add_overlay(const std::string& suffix, std::shared_ptr<const FileOverlay> overlay);
void dse_file_overlay(const std::filesystem::path& game);  // game_patches.cpp: button texts (RFOM_PROMPTS), the main menu's quit button (RFOM_DSE_QUIT)

// PARAM.SFO contents (see param_sfo.cpp).
struct Sfo {
    static constexpr u16 kRaw = 0x0004, kString = 0x0204, kInt = 0x0404;
    struct Value {
        u16 fmt;
        std::string str;  // kString / kRaw
        u32 num;          // kInt
        u32 max;          // reserved length in the data table
    };
    std::map<std::string, Value> entries;

    bool load(const std::filesystem::path& path);
    bool save(const std::filesystem::path& path) const;
    std::string str(const std::string& key, const std::string& fallback = {}) const;
    u32 num(const std::string& key, u32 fallback = 0) const;
    void set_str(const std::string& key, const std::string& value, u32 max_len);
    void set_num(const std::string& key, u32 value);
};

// The game's PARAM.SFO (loaded by fs_configure from the user's disc).
bool sfo_load(const std::filesystem::path& path);
std::string sfo_string(const std::string& key, const std::string& fallback = {});
u32 sfo_int(const std::string& key, u32 fallback = 0);
bool fs_hdd_game();          // PARAM.SFO CATEGORY "HG": installed in /dev_hdd0/game/<TITLE_ID>
// A path for the log. path::string() throws when the path has characters outside the system's code page.
inline std::string path_utf8(const std::filesystem::path& p) {
    const auto s = p.u8string();
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}
std::string fs_boot_path();  // argv[0] of the booted program
// RFOM_PAD_SCRIPT / RFOM_PAD_LIVE "a-b:point=x/y": the pointer target (display pixels) held right now.
bool pad_script_point(s32& x, s32& y);
// Mouse counts since the last call, for a title whose mouse moves an on-screen pointer (cell_pad.cpp).
bool pad_pointer_delta(int& dx, int& dy);
// Dead Space Extraction's pause menu (or one of its pages) is up (game_patches.cpp; false for other titles).
bool dse_paused();
int dse_level_state();  // 0 front end, 1 level running, 2 pause menu / loading

} // namespace rfom::hle

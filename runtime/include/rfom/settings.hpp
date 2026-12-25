#pragma once
// User settings (R3, 2026-11-03; FoM's settings module, owner request: a settings window outside the
// game): `<user data>/settings.ini` holds the user-facing RFOM_* switches (keys without the prefix,
// `KEY=value`, `#` comments). At startup every key that is not already in the environment is put
// there, so the rest of the runtime keeps reading std::getenv; an explicit environment variable (a
// test script, another session's run) wins. F10 in the game window opens the settings overlay (since
// 2026-11-04 a game-style panel drawn with Direct2D in a layered window over the dimmed game window,
// owned by it, on the window thread; the game keeps running) that shows the effective values in four
// sections, saves the file and updates the environment, and has Exit to desktop. Keyboard, mouse
// and the controller drive it (the game gets neither meanwhile). Most switches are read once at
// startup, so changes apply at the next start (the overlay says so).
#include <string>

namespace rfom::settings {
void load(const std::string& user_root);
void show_dialog(void* owner_hwnd);  // HWND; returns when the window is closed
void show_controls(void* owner_hwnd);  // F1: the control map of the device in use, the same kind of window
bool dialog_open();                  // keyboard / mouse / controller input and the cursor are the window's meanwhile
// A system message of the game (cellMsgDialog) in the overlay's look over the game picture. Window thread;
// returns when answered or closed: 1 yes / ok, 2 no, 3 dismissed, 0 closed by the game. buttons: 0 none (stays
// until `closed` returns true), 1 YES / NO, 2 OK, 3 a notice the player dismisses. `closed` is polled every
// 15 ms on the window thread: true once the game has closed the message itself.
int show_message(void* owner_hwnd, const std::string& text, int buttons, bool (*closed)());
std::string file_path();
// rfom --launcher: the start window in the game's style (launcher_window.cpp): play, settings, controls. Returns
// true for PLAY. render_launcher_preview: its pages as launcher_*.png, without opening a window.
bool run_launcher();
void render_launcher_preview(const std::string& out_dir);
// rfom --settings-preview <dir> [--settings-preview-bg <png>]: the overlay in several states as
// settings_*.png over the picture (or grey), without opening a window (checks of its look)
void render_preview(const std::string& out_dir, const std::string& background);
}  // namespace rfom::settings

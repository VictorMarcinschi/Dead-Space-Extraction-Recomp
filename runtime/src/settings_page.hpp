// The settings panel and the control map as a page of the launcher window (launcher_window.cpp). The same panel as
// the F10 / F1 overlays: settings.cpp draws it and holds its logic.
#pragma once
#ifdef _WIN32
#include "ui_paint.hpp"
#include <memory>

namespace rfom::settings {
struct Ui;

// The controller's menu buttons as presses: edges, and held directions repeating.
struct PadRepeat {
    u32 prev = 0;
    u64 repeat_at = 0;
    u32 poll(u32* kind);
};

class Page {
public:
    explicit Page(bool controls);
    ~Page();
    static bool size(float& w, float& h);  // logical units; every coordinate below is in them
    void draw(ID2D1RenderTarget* rt);      // at the target's transform
    bool key(WPARAM w);
    bool character(WPARAM w);
    bool move(float x, float y);           // true: redraw
    void button_down(float x, float y);
    bool scroll(float x, float y, int delta);
    void pad(u32 pressed, u32 kind);
    void close();                          // asks first when changes are not saved
    bool closed = false;

private:
    void done(int act);
    std::unique_ptr<Ui> ui;
    bool swallow = false;
};

std::wstring shown_value(const char* key);
}  // namespace rfom::settings
#endif

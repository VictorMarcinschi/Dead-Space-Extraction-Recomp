// Drawing shared by the settings overlay, the control map (F1), the launcher window (settings.cpp) and the button
// prompts (ui_glyphs.cpp): Direct2D / DirectWrite factories, fonts, a small painter. The factories and the text
// formats are per thread: the prompts are drawn on the texture loader threads.
#pragma once
#ifdef _WIN32
#include <rfom/runtime.hpp>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite_1.h>
#include <wrl/client.h>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace rfom::ui {
using Microsoft::WRL::ComPtr;

// accent: the RIG's cyan, as on the start screen
constexpr u32 kAccent = 0x3FBBD0, kAccentHi = 0x6FE0F2, kText = 0xE6EEF0, kText2 = 0x9BA1A8, kText3 = 0x646A71, kDanger = 0xD9534F,
              kTrack = 0x2B3036;

inline thread_local ComPtr<ID2D1Factory> g_d2d;
inline thread_local ComPtr<IDWriteFactory> g_dw;
inline thread_local ComPtr<ID2D1StrokeStyle> g_round;
inline thread_local std::map<std::wstring, ComPtr<IDWriteTextFormat>> g_formats;

inline bool ensure_factories() {
    if (!g_d2d && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g_d2d.GetAddressOf()))) return false;
    if (!g_dw && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(g_dw.GetAddressOf()))))
        return false;
    if (!g_round)
        g_d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
                                 nullptr, 0, g_round.GetAddressOf());
    return true;
}

inline D2D1_COLOR_F col(u32 rgb, float a = 1.f) { return {float(rgb >> 16 & 255) / 255.f, float(rgb >> 8 & 255) / 255.f, float(rgb & 255) / 255.f, a}; }
inline bool inside(const D2D1_RECT_F& r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

inline std::wstring widen(const std::string& s) {
    std::wstring w(s.size(), L'\0');
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), int(w.size()));
    w.resize(size_t(std::max(n, 0)));
    return w;
}
inline std::string narrow(const std::wstring& w) {
    std::string s(w.size() * 3, '\0');
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), int(s.size()), nullptr, nullptr);
    s.resize(size_t(std::max(n, 0)));
    return s;
}

struct Font {
    const wchar_t* family;
    float size;
    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
    DWRITE_FONT_STYLE style = DWRITE_FONT_STYLE_NORMAL;
};
inline const Font kLabel{L"Segoe UI", 15}, kLabelSel{L"Segoe UI", 15, DWRITE_FONT_WEIGHT_SEMI_BOLD}, kSmall{L"Segoe UI", 13},
    kTiny{L"Segoe UI", 12}, kValue{L"Bahnschrift", 16, DWRITE_FONT_WEIGHT_SEMI_BOLD}, kCaps{L"Bahnschrift", 16, DWRITE_FONT_WEIGHT_SEMI_BOLD},
    kField{L"Segoe UI", 14}, kFieldEmpty{L"Segoe UI", 14, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_ITALIC},
    kKeycap{L"Segoe UI", 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD};

inline IDWriteTextFormat* format(const Font& f) {
    const std::wstring key = std::wstring(f.family) + L"|" + std::to_wstring(int(f.size * 100)) + L"|" + std::to_wstring(int(f.weight)) + L"|" +
                             std::to_wstring(int(f.style));
    auto& fmt = g_formats[key];
    if (!fmt) g_dw->CreateTextFormat(f.family, nullptr, f.weight, f.style, DWRITE_FONT_STRETCH_NORMAL, f.size, L"en-us", fmt.GetAddressOf());
    return fmt.Get();
}

inline ComPtr<IDWriteTextLayout> make_layout(const std::wstring& s, const Font& f, float w, float h, DWRITE_TEXT_ALIGNMENT a, float spacing, bool wrap) {
    ComPtr<IDWriteTextLayout> l;
    IDWriteTextFormat* fmt = format(f);
    if (!fmt || FAILED(g_dw->CreateTextLayout(s.c_str(), UINT32(s.size()), fmt, std::max(w, 1.f), std::max(h, 1.f), l.GetAddressOf()))) return nullptr;
    l->SetTextAlignment(a);
    l->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    l->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (spacing != 0) {
        ComPtr<IDWriteTextLayout1> l1;
        if (SUCCEEDED(l.As(&l1))) l1->SetCharacterSpacing(0, spacing, 0, {0, UINT32(s.size())});
    }
    if (!wrap) {  // too long: "..."
        DWRITE_TRIMMING t{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> sign;
        if (SUCCEEDED(g_dw->CreateEllipsisTrimmingSign(l.Get(), sign.GetAddressOf()))) l->SetTrimming(&t, sign.Get());
    }
    return l;
}

struct Painter {
    ID2D1RenderTarget* rt;
    ComPtr<ID2D1SolidColorBrush> br;
    ID2D1SolidColorBrush* b(D2D1_COLOR_F c) {
        br->SetColor(c);
        return br.Get();
    }
    void fill(D2D1_RECT_F r, D2D1_COLOR_F c, float rad = 0) {
        if (rad > 0) rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), b(c));
        else rt->FillRectangle(r, b(c));
    }
    void frame(D2D1_RECT_F r, D2D1_COLOR_F c, float rad, float w = 1) {
        const float k = w / 2;
        rt->DrawRoundedRectangle(D2D1::RoundedRect({r.left + k, r.top + k, r.right - k, r.bottom - k}, rad, rad), b(c), w);
    }
    void dot(float x, float y, float r, D2D1_COLOR_F c) { rt->FillEllipse(D2D1::Ellipse({x, y}, r, r), b(c)); }
    void ring(float x, float y, float r, D2D1_COLOR_F c, float w = 1) { rt->DrawEllipse(D2D1::Ellipse({x, y}, r, r), b(c), w); }
    void line(float x0, float y0, float x1, float y1, D2D1_COLOR_F c, float w = 1) { rt->DrawLine({x0, y0}, {x1, y1}, b(c), w, g_round.Get()); }
    void gradient(D2D1_RECT_F r, D2D1_POINT_2F p0, D2D1_POINT_2F p1, D2D1_COLOR_F c0, D2D1_COLOR_F c1, float rad = 0) {
        const D2D1_GRADIENT_STOP stops[2] = {{0, c0}, {1, c1}};
        ComPtr<ID2D1GradientStopCollection> sc;
        ComPtr<ID2D1LinearGradientBrush> g;
        if (FAILED(rt->CreateGradientStopCollection(stops, 2, sc.GetAddressOf())) ||
            FAILED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1), sc.Get(), g.GetAddressOf())))
            return;
        if (rad > 0) rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), g.Get());
        else rt->FillRectangle(r, g.Get());
    }
    // A closed polygon: filled (alpha 0: not) and outlined (w 0: not)
    void poly(const std::vector<D2D1_POINT_2F>& pt, D2D1_COLOR_F inside_c, D2D1_COLOR_F edge, float w) {
        ComPtr<ID2D1PathGeometry> g;
        ComPtr<ID2D1GeometrySink> s;
        if (pt.size() < 2 || FAILED(g_d2d->CreatePathGeometry(g.GetAddressOf())) || FAILED(g->Open(s.GetAddressOf()))) return;
        s->BeginFigure(pt[0], D2D1_FIGURE_BEGIN_FILLED);
        s->AddLines(pt.data() + 1, UINT32(pt.size() - 1));
        s->EndFigure(D2D1_FIGURE_END_CLOSED);
        s->Close();
        if (inside_c.a > 0) rt->FillGeometry(g.Get(), b(inside_c));
        if (w > 0) rt->DrawGeometry(g.Get(), b(edge), w, g_round.Get());
    }
    float text(const std::wstring& s, D2D1_RECT_F r, const Font& f, D2D1_COLOR_F c, DWRITE_TEXT_ALIGNMENT a = DWRITE_TEXT_ALIGNMENT_LEADING,
               float spacing = 0, bool wrap = false) {
        auto l = make_layout(s, f, r.right - r.left, r.bottom - r.top, a, spacing, wrap);
        if (!l) return 0;
        rt->DrawTextLayout({r.left, r.top}, l.Get(), b(c));
        DWRITE_TEXT_METRICS m{};
        l->GetMetrics(&m);
        return m.widthIncludingTrailingWhitespace;
    }
    float measure(const std::wstring& s, const Font& f, float spacing = 0) {
        auto l = make_layout(s, f, 10000, 100, DWRITE_TEXT_ALIGNMENT_LEADING, spacing, false);
        DWRITE_TEXT_METRICS m{};
        if (l) l->GetMetrics(&m);
        return m.widthIncludingTrailingWhitespace;
    }
    void chevron(float x, float y, int dir, D2D1_COLOR_F c) {
        line(x - dir * 3.5f, y - 6.5f, x + dir * 3.5f, y, c, 2.2f);
        line(x + dir * 3.5f, y, x - dir * 3.5f, y + 6.5f, c, 2.2f);
    }
};

// ---- control glyphs (ui_glyphs.cpp): our own drawings, nothing from the game ----
// A spec names one: key:<label>  mouse:<L|R|M|move|wheel>  quad:<up>|<left>|<down>|<right> (four keys)
// pair:<label>|<label> (two keys)  face:<A|B|X|Y>  psface:<cross|circle|square|triangle>  bumper:<label>
// trigger:<label>  stick:<label> (move it)  click:<label> (press it)  vstick:<label> (up / down)
// dpad:<all|up|down|left|right|lr>  menu:  view:  pill:<label>  shake:
// Drawn centred in `box`, as large as fits. Returns the width used.
float draw_glyph(Painter& p, const std::string& spec, D2D1_RECT_F box);
float glyph_width(const std::string& spec, float height);  // natural width at that height

// The controls of the device now in use: `device` as hle::pad0_active_device() (1 keyboard + mouse, 2 Xbox,
// 3 PlayStation, 4 other). Drawn into `r` (about 916 x 520 units).
void paint_control_map(Painter& p, u32 device, D2D1_RECT_F r);
const wchar_t* device_name(u32 device);

}  // namespace rfom::ui
#endif

namespace rfom::ui {
// Dead Space Extraction's button-prompt texture, redrawn for a device at `scale` times its size: `original` holds
// its 512 x 256 texels (straight alpha, A << 24 | R << 16 | G << 8 | B); icons that name no button are kept from it.
extern const char kPromptAtlas[];  // its texture-pack name
extern const char kPromptAction[];  // the large cross of the "press it now" moments (an enemy holds the player), 64x64
bool draw_prompt_icon(const char* button, unsigned device, unsigned size, std::vector<unsigned>& out);  // one button, size x size
bool draw_prompt_atlas(const std::vector<unsigned>& original, unsigned device, unsigned scale, std::vector<unsigned>& out);
}

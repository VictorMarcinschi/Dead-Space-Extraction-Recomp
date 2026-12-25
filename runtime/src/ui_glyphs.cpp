// Control glyphs for the button prompts, the control map (F1) and the launcher: keyboard keys, mouse, Xbox and
// PlayStation buttons, drawn with Direct2D from primitives. See ui_paint.hpp.
#include <rfom/runtime.hpp>
#include "modules.hpp"
#include "ui_paint.hpp"
#ifdef _WIN32
#include <cmath>
#include <wincodec.h>
#endif

namespace rfom::ui {
// (rsx_texpack.hpp: the name is a hash of the texels, no game data)
const char kPromptAtlas[] = "tex_512x256_85_910F4CA00B21D10C";
const char kPromptAction[] = "tex_64x64_85_99C355B0AE092751";

#ifdef _WIN32
namespace {

constexpr u32 kBody = 0x23282D, kBodyLo = 0x0F1214, kRim = 0x8E9AA0, kInk = 0xF2F6F7, kHot = 0x3FBBD0;

std::vector<std::string> parts(const std::string& s) {
    std::vector<std::string> v;
    for (size_t p = 0; p <= s.size();) {
        size_t q = s.find('|', p);
        if (q == std::string::npos) q = s.size();
        v.push_back(s.substr(p, q - p));
        p = q + 1;
    }
    return v;
}
float mid(float a, float b) { return (a + b) / 2; }
D2D1_RECT_F centred(D2D1_RECT_F b, float w, float h) {
    const float x = mid(b.left, b.right), y = mid(b.top, b.bottom);
    return {x - w / 2, y - h / 2, x + w / 2, y + h / 2};
}

// the largest bold label that fits
void label(Painter& p, const std::wstring& s, D2D1_RECT_F r, u32 colour, float fill) {
    const float w = r.right - r.left, h = r.bottom - r.top;
    float size = h * fill;
    Font f{L"Bahnschrift", 100, DWRITE_FONT_WEIGHT_BOLD};
    const float at100 = p.measure(s, f);
    if (at100 > 0) size = std::min(size, w * .92f / at100 * 100.f);
    f.size = std::max(1.f, std::round(size * 4) / 4);
    p.text(s, {r.left - w, r.top, r.right + w, r.bottom}, f, col(colour), DWRITE_TEXT_ALIGNMENT_CENTER);
}

void round_body(Painter& p, D2D1_RECT_F r, float rad) {
    const float h = r.bottom - r.top, w = std::max(.75f, h * .045f);
    p.gradient(r, {0, r.top}, {0, r.bottom}, col(kBody), col(kBodyLo), rad);
    p.frame(r, col(kRim), rad, w);
}
void disc(Painter& p, float x, float y, float r) { round_body(p, {x - r, y - r, x + r, y + r}, r); }

int arrow_dir(const std::string& l) { return l == "Up" ? 0 : l == "Right" ? 1 : l == "Down" ? 2 : l == "Left" ? 3 : -1; }
void arrow(Painter& p, float x, float y, float s, int dir, D2D1_COLOR_F c) {
    static const float dx[] = {0, 1, 0, -1}, dy[] = {-1, 0, 1, 0};
    const float ax = dx[dir], ay = dy[dir];
    p.poly({{x + ax * s, y + ay * s}, {x - ay * s - ax * s * .5f, y + ax * s - ay * s * .5f}, {x + ay * s - ax * s * .5f, y - ax * s - ay * s * .5f}}, c, c, 0);
}

std::wstring key_text(const std::string& l) {
    static const std::pair<const char*, const wchar_t*> shortened[] = {{"Backspace", L"Bksp"}, {"LShift", L"Shift"}, {"RShift", L"Shift"},
        {"LCtrl", L"Ctrl"}, {"RCtrl", L"Ctrl"}, {"LAlt", L"Alt"}, {"RAlt", L"Alt"}, {"CapsLock", L"Caps"}, {"Insert", L"Ins"}, {"Delete", L"Del"},
        {"PageUp", L"PgUp"}, {"PageDown", L"PgDn"}, {"Minus", L"-"}, {"Equals", L"="}, {"LBracket", L"["}, {"RBracket", L"]"}, {"Backslash", L"\\"},
        {"Semicolon", L";"}, {"Quote", L"'"}, {"Comma", L","}, {"Period", L"."}, {"Slash", L"/"}, {"Backquote", L"`"},
        {"Mouse4", L"M4"}, {"Mouse5", L"M5"}};
    for (const auto& [a, b] : shortened)
        if (l == a) return b;
    return widen(l);
}
float key_aspect(const std::string& l) {
    size_t n = arrow_dir(l) >= 0 ? 1 : 0;
    if (!n)
        for (const char c : key_text(l)) n += (u8(c) & 0xC0) != 0x80;  // (UTF-8 characters)
    return n <= 1 ? 1.f : n == 2 ? 1.2f : .62f + .33f * float(n);
}
void key_cap(Painter& p, const std::string& l, D2D1_RECT_F r) {
    const float h = r.bottom - r.top, rad = h * .18f;
    p.fill(r, col(0x07090A), rad);
    const D2D1_RECT_F top{r.left, r.top, r.right, r.bottom - h * .1f};
    p.gradient(top, {0, top.top}, {0, top.bottom}, col(0x3A434A), col(0x1D2226), rad);
    p.frame(top, col(0xB4C2C8), rad, std::max(.75f, h * .045f));
    const int d = arrow_dir(l);
    const float cx = mid(top.left, top.right), cy = mid(top.top, top.bottom);
    if (d >= 0) arrow(p, cx, cy, h * .2f, d, col(kInk));
    else if (l == "\xE2\x86\xB5") {  // the Enter sign
        p.line(cx + h * .24f, cy - h * .24f, cx + h * .24f, cy + h * .12f, col(kInk), h * .1f);
        p.line(cx + h * .29f, cy + h * .1f, cx - h * .1f, cy + h * .1f, col(kInk), h * .1f);
        p.poly({{cx - h * .32f, cy + h * .1f}, {cx - h * .08f, cy - h * .1f}, {cx - h * .08f, cy + h * .3f}}, col(kInk), col(kInk), h * .02f);
    } else if (l == "\xE2\x87\xA7") {  // the Shift sign
        p.poly({{cx, cy - h * .3f}, {cx + h * .28f, cy}, {cx + h * .13f, cy}, {cx + h * .13f, cy + h * .27f}, {cx - h * .13f, cy + h * .27f}, {cx - h * .13f, cy}, {cx - h * .28f, cy}},
               col(0, 0), col(kInk), h * .075f);
    }
    else label(p, key_text(l), {top.left + h * .1f, top.top, top.right - h * .1f, top.bottom}, kInk, .62f);
}

void mouse(Painter& p, D2D1_RECT_F b, const std::string& which) {
    const bool move = which == "move";
    const float H = (b.bottom - b.top) * (move ? .66f : 1.f), W = H * .68f;
    const D2D1_RECT_F r = centred(b, W, H);
    const float x = mid(r.left, r.right), split = r.top + H * .42f, lw = std::max(.75f, H * .05f);
    p.gradient(r, {0, r.top}, {0, r.bottom}, col(0x3A434A), col(0x1D2226), W * .48f);
    if (which == "L" || which == "R") {  // the button: the body's shape, clipped to its quarter
        p.rt->PushAxisAlignedClip(which == "L" ? D2D1_RECT_F{r.left, r.top, x, split} : D2D1_RECT_F{x, r.top, r.right, split}, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        p.fill(r, col(kHot), W * .48f);
        p.rt->PopAxisAlignedClip();
    }
    p.frame(r, col(0xB4C2C8), W * .48f, lw);
    p.line(r.left + lw, split, r.right - lw, split, col(0xB4C2C8), lw * .8f);
    p.line(x, r.top + lw, x, split, col(0xB4C2C8), lw * .8f);
    const bool hot = which == "M" || which == "wheel";
    const float ww = W * (hot ? .3f : .2f);
    const D2D1_RECT_F wheel{x - ww / 2, r.top + H * .1f, x + ww / 2, r.top + H * .34f};
    p.fill(wheel, col(hot ? kHot : 0x0C0F11), ww / 2);
    p.frame(wheel, col(0xB4C2C8), ww / 2, lw * .7f);
    if (which == "wheel") {
        arrow(p, x, split + H * .13f, H * .07f, 0, col(kInk));
        arrow(p, x, split + H * .33f, H * .07f, 2, col(kInk));
    }
    if (move) {
        const float cx = mid(b.left, b.right), cy = mid(b.top, b.bottom), h = b.bottom - b.top, o = h * .44f, s = h * .075f;
        arrow(p, cx, cy - o, s, 0, col(kHot)), arrow(p, cx + o, cy, s, 1, col(kHot)), arrow(p, cx, cy + o, s, 2, col(kHot)), arrow(p, cx - o, cy, s, 3, col(kHot));
    }
}

void dpad(Painter& p, D2D1_RECT_F b, const std::string& which) {
    const float h = b.bottom - b.top, x = mid(b.left, b.right), y = mid(b.top, b.bottom), a = h * .48f, t = h * .165f, lw = std::max(.75f, h * .04f);
    p.poly({{x - t, y - a}, {x + t, y - a}, {x + t, y - t}, {x + a, y - t}, {x + a, y + t}, {x + t, y + t}, {x + t, y + a}, {x - t, y + a},
            {x - t, y + t}, {x - a, y + t}, {x - a, y - t}, {x - t, y - t}}, col(0x1D2226), col(kRim), lw);
    const float o = h * .315f, s = h * .1f;
    auto on = [&](int d) { return which == "all" || (which == "up" && d == 0) || (which == "right" && d == 1) || (which == "down" && d == 2) ||
                                  (which == "left" && d == 3) || (which == "lr" && (d & 1)); };
    static const float dx[] = {0, 1, 0, -1}, dy[] = {-1, 0, 1, 0};
    for (int d = 0; d < 4; d++) arrow(p, x + dx[d] * o, y + dy[d] * o, s, d, on(d) ? col(which == "all" ? kInk : kHot) : col(0x59636A));
}

void face(Painter& p, float x, float y, float r, const std::string& l) {
    static const std::pair<char, u32> c[] = {{'A', 0x7BD257}, {'B', 0xF0565A}, {'X', 0x4FA0F8}, {'Y', 0xF7CD4B}};
    disc(p, x, y, r);
    for (auto [k, v] : c)
        if (l[0] == k) label(p, widen(l), {x - r, y - r, x + r, y + r}, v, .66f);
}
void psface(Painter& p, float x, float y, float r, const std::string& l) {
    disc(p, x, y, r);
    const float k = r * .42f, w = r * .15f;
    if (l == "cross") {
        const D2D1_COLOR_F c = col(0x86AEFF);
        p.line(x - k, y - k, x + k, y + k, c, w), p.line(x + k, y - k, x - k, y + k, c, w);
    } else if (l == "circle") p.ring(x, y, k * 1.12f, col(0xFF6A66), w);
    else if (l == "square") p.rt->DrawRectangle({x - k, y - k, x + k, y + k}, p.b(col(0xEE8CDC)), w, g_round.Get());
    else p.poly({{x, y - k * 1.2f}, {x + k * 1.16f, y + k * .8f}, {x - k * 1.16f, y + k * .8f}}, col(0, 0), col(0x4ADBB4), w);
}

}  // namespace

float glyph_width(const std::string& spec, float h) {
    const size_t c = spec.find(':');
    const std::string k = spec.substr(0, c), a = c == std::string::npos ? "" : spec.substr(c + 1);
    if (k == "key") return h * key_aspect(a);
    if (k == "pair") { const auto v = parts(a); return h * (key_aspect(v[0]) + (v.size() > 1 ? key_aspect(v[1]) : 0) + .08f); }
    if (k == "quad") return h * 1.5f;
    if (k == "mouse") return a == "move" ? h : h * .68f;
    if (k == "bumper") return h * 1.35f;
    if (k == "trigger") return h * 1.05f;
    if (k == "pill") return h * 1.9f;
    if (k == "shake") return h * 1.5f;
    return h;
}

float draw_glyph(Painter& p, const std::string& spec, D2D1_RECT_F box) {
    const size_t c = spec.find(':');
    const std::string k = spec.substr(0, c), a = c == std::string::npos ? "" : spec.substr(c + 1);
    const float aspect = glyph_width(spec, 1.f), h = std::min(box.bottom - box.top, (box.right - box.left) / aspect), w = h * aspect;
    const D2D1_RECT_F r = centred(box, w, h);
    const float x = mid(r.left, r.right), y = mid(r.top, r.bottom), rad = h / 2;
    if (k == "key") {
        key_cap(p, a, r);
    } else if (k == "pair") {
        const auto v = parts(a);
        const float w0 = h * key_aspect(v[0]);
        key_cap(p, v[0], {r.left, r.top, r.left + w0, r.bottom});
        if (v.size() > 1) key_cap(p, v[1], {r.left + w0 + h * .08f, r.top, r.right, r.bottom});
    } else if (k == "quad") {  // up over left down right
        const auto v = parts(a);
        const float u = h / 2, g = u * .05f;
        auto cell = [&](float cx, float cy) { return D2D1_RECT_F{cx + g, cy + g, cx + u - g, cy + u - g}; };
        if (v.size() == 4) {
            key_cap(p, v[0], cell(r.left + u, r.top));
            for (int i = 0; i < 3; i++) key_cap(p, v[size_t(i) + 1], cell(r.left + u * float(i), r.top + u));
        }
    } else if (k == "mouse") mouse(p, r, a);
    else if (k == "face") face(p, x, y, rad, a);
    else if (k == "psface") psface(p, x, y, rad, a);
    else if (k == "bumper") {
        const D2D1_RECT_F q = centred(r, w, h * .66f);
        round_body(p, q, h * .2f);
        label(p, widen(a), q, kInk, .72f);
    } else if (k == "trigger") {
        const float hw = w / 2, top = r.top + h * .04f, bot = r.bottom - h * .04f;
        std::vector<D2D1_POINT_2F> pt;  // rounded top, slightly narrower flat bottom
        for (int i = 0; i <= 16; i++) {
            const float t = 3.14159265f * float(i) / 16;
            pt.push_back({x - hw * std::cos(t), top + h * .42f * (1 - std::sin(t))});
        }
        pt.push_back({x + hw * .88f, bot});
        pt.push_back({x - hw * .88f, bot});
        p.poly(pt, col(0x1A1F23), col(kRim), std::max(.75f, h * .045f));
        label(p, widen(a), {r.left + w * .06f, r.top + h * .2f, r.right - w * .06f, r.bottom - h * .06f}, kInk, .66f);
    } else if (k == "stick" || k == "vstick" || k == "click") {
        const float q = k == "click" ? rad : rad * .68f;
        disc(p, x, y, q);
        p.ring(x, y, q * .74f, col(0x59636A), std::max(.5f, q * .05f));
        label(p, widen(a), {x - q * .7f, y - q, x + q * .7f, y + q}, kInk, .56f);
        const float o = rad * .87f, s = rad * .15f;
        if (k != "click") arrow(p, x, y - o, s, 0, col(kHot)), arrow(p, x, y + o, s, 2, col(kHot));
        if (k == "stick") arrow(p, x + o, y, s, 1, col(kHot)), arrow(p, x - o, y, s, 3, col(kHot));
        if (k == "click") p.ring(x, y, q * .9f, col(kHot), q * .12f);
    } else if (k == "dpad") dpad(p, r, a);
    else if (k == "menu" || k == "view") {
        disc(p, x, y, rad);
        const float s = rad * .4f, lw = rad * .13f;
        if (k == "menu") for (int i = -1; i <= 1; i++) p.line(x - s, y + float(i) * s * .75f, x + s, y + float(i) * s * .75f, col(kInk), lw);
        else {
            p.frame({x - s * 1.1f, y - s, x + s * .45f, y + s * .3f}, col(kInk), 0, lw);
            p.fill({x - s * .45f, y - s * .3f, x + s * 1.1f, y + s}, col(0x181C20));
            p.frame({x - s * .45f, y - s * .3f, x + s * 1.1f, y + s}, col(kInk), 0, lw);
        }
    } else if (k == "pill") {
        const D2D1_RECT_F q = centred(r, w, h * .56f);
        round_body(p, q, h * .28f);
        label(p, widen(a), {q.left + h * .12f, q.top, q.right - h * .12f, q.bottom}, kInk, .66f);
    } else if (k == "shake") {  // a pad between motion arcs
        const D2D1_RECT_F q = centred(r, h * .82f, h * .5f);
        round_body(p, q, h * .2f);
        p.dot(x - h * .2f, y, h * .07f, col(kInk)), p.dot(x + h * .2f, y, h * .07f, col(kInk));
        for (int s = -1; s <= 1; s += 2)
            for (int i = 0; i < 2; i++) {
                const float cx = x + float(s) * h * (.54f + .13f * float(i)), d = h * (.16f + .08f * float(i));
                p.line(cx, y - d, cx + float(s) * h * .05f, y, col(kHot), h * .05f), p.line(cx + float(s) * h * .05f, y, cx, y + d, col(kHot), h * .05f);
            }
    }
    return w;
}

const wchar_t* device_name(u32 d) { return d == 2 ? L"XBOX CONTROLLER" : d == 3 ? L"PLAYSTATION CONTROLLER" : d == 4 ? L"CONTROLLER" : L"KEYBOARD + MOUSE"; }

namespace {

// a row: the glyphs, then what they do
void map_row(Painter& p, const hle::ControlRow& c, float x0, float x1, float y, float h) {
    p.fill({x0, y, x1, y + h - 4}, col(0xFFFFFF, .035f), 4);
    float x = x0 + 10;
    const float gh = h - 14;
    for (const std::string& s : c.glyphs) {
        const float w = glyph_width(s, gh);
        draw_glyph(p, s, {x, y + 5, x + w, y + 5 + gh});
        x += w + 6;
    }
    p.text(widen(c.what), {std::max(x + 6, x0 + 132), y, x1 - 8, y + h - 4}, kLabel, col(kText));
}

// A gamepad from the front; `q` gets the anchor of each control for the callout lines.
struct Anchors { D2D1_POINT_2F lt, rt, lb, rb, ls, rs, dpad, a, b, x, y, view, menu; };
Anchors draw_pad(Painter& p, u32 device, float cx, float cy, float s) {
    auto X = [&](float v) { return cx + v * s; };
    auto Y = [&](float v) { return cy + v * s; };
    const D2D1_COLOR_F edge = col(kAccent, .85f), body = col(0x141A1E, .96f);
    // triggers and bumpers behind the body
    for (int m = -1; m <= 1; m += 2) {
        const float f = float(m);
        p.poly({{X(f * 62), Y(-88)}, {X(f * 70), Y(-112)}, {X(f * 92), Y(-116)}, {X(f * 108), Y(-104)}, {X(f * 112), Y(-82)}}, col(0x1D262B), edge, 1.4f);
        p.poly({{X(f * 44), Y(-74)}, {X(f * 56), Y(-88)}, {X(f * 104), Y(-86)}, {X(f * 122), Y(-70)}, {X(f * 116), Y(-60)}, {X(f * 48), Y(-62)}}, col(0x222C32), edge, 1.4f);
    }
    ComPtr<ID2D1PathGeometry> g;
    ComPtr<ID2D1GeometrySink> k;
    if (SUCCEEDED(g_d2d->CreatePathGeometry(g.GetAddressOf())) && SUCCEEDED(g->Open(k.GetAddressOf()))) {
        auto bez = [&](float a, float b, float c, float d, float e, float f) { k->AddBezier({{X(a), Y(b)}, {X(c), Y(d)}, {X(e), Y(f)}}); };
        k->BeginFigure({X(-40), Y(-66)}, D2D1_FIGURE_BEGIN_FILLED);
        k->AddLine({X(40), Y(-66)});
        bez(62, -76, 104, -78, 122, -56);
        bez(146, -20, 168, 60, 160, 96);
        bez(152, 124, 122, 118, 104, 88);
        bez(92, 66, 76, 56, 56, 56);
        k->AddLine({X(-56), Y(56)});
        bez(-76, 56, -92, 66, -104, 88);
        bez(-122, 118, -152, 124, -160, 96);
        bez(-168, 60, -146, -20, -122, -56);
        bez(-104, -78, -62, -76, -40, -66);
        k->EndFigure(D2D1_FIGURE_END_CLOSED);
        k->Close();
        p.rt->FillGeometry(g.Get(), p.b(body));
        p.rt->DrawGeometry(g.Get(), p.b(edge), 1.8f);
    }
    const bool ps = device == 3;
    Anchors q{};
    q.lt = {X(-92), Y(-108)}, q.rt = {X(92), Y(-108)}, q.lb = {X(-104), Y(-76)}, q.rb = {X(104), Y(-76)};
    // PlayStation: d-pad above left, both sticks low; Xbox: left stick above, d-pad low
    const D2D1_POINT_2F hi{X(-86), Y(-18)}, lo{X(-44), Y(26)};
    q.ls = ps ? lo : hi, q.dpad = ps ? hi : lo, q.rs = {X(44), Y(26)};
    const float fx = X(86), fy = Y(-18), o = 21 * s, r = 11.5f * s;
    q.a = {fx, fy + o}, q.b = {fx + o, fy}, q.x = {fx - o, fy}, q.y = {fx, fy - o};
    q.view = {X(ps ? -58 : -22), Y(ps ? -50 : -20)}, q.menu = {X(ps ? 58 : 22), Y(ps ? -50 : -20)};
    if (ps) p.frame({X(-40), Y(-56), X(40), Y(-10)}, col(0x59636A), 5 * s, 1.2f);  // the touchpad
    for (const auto& st : {q.ls, q.rs}) disc(p, st.x, st.y, 21 * s), p.ring(st.x, st.y, 14 * s, col(0x59636A), 1.2f);
    dpad(p, {q.dpad.x - 22 * s, q.dpad.y - 22 * s, q.dpad.x + 22 * s, q.dpad.y + 22 * s}, "all");
    if (ps) psface(p, q.a.x, q.a.y, r, "cross"), psface(p, q.b.x, q.b.y, r, "circle"), psface(p, q.x.x, q.x.y, r, "square"), psface(p, q.y.x, q.y.y, r, "triangle");
    else face(p, q.a.x, q.a.y, r, "A"), face(p, q.b.x, q.b.y, r, "B"), face(p, q.x.x, q.x.y, r, "X"), face(p, q.y.x, q.y.y, r, "Y");
    for (const auto& m : {q.view, q.menu}) p.fill({m.x - 7 * s, m.y - 3.5f * s, m.x + 7 * s, m.y + 3.5f * s}, col(kRim), 3.5f * s);
    return q;
}

}  // namespace

void paint_control_map(Painter& p, u32 device, D2D1_RECT_F r) {
    const auto rows = hle::control_map(device);
    const float w = r.right - r.left;
    if (device <= 1) {  // three columns of keys, by group
        static const char* const groups[] = {"COMBAT", "WEAPONS AND RIG", "MENUS AND PC"};
        const float gap = 16, cw = (w - gap) / 2;
        float y[2] = {r.top, r.top};
        for (int g = 0; g < 3; g++) {
            const int c = g == 2 ? 1 : 0;  // the first two groups share the left column
            const float x = r.left + float(c) * (cw + gap);
            p.text(widen(groups[g]), {x, y[c], x + cw, y[c] + 24}, kCaps, col(kAccentHi), DWRITE_TEXT_ALIGNMENT_LEADING, 1.5f);
            y[c] += 28;
            for (const auto& row : rows)
                if (row.group == g) map_row(p, row, x, x + cw, y[c], 38), y[c] += 38;
            y[c] += 10;
        }
        return;
    }
    // a controller: the pad in the middle, its controls left and right with lines to them
    const float cx = (r.left + r.right) / 2, s = 1.12f, cy = r.top + 196, side = 262;
    const Anchors q = draw_pad(p, device, cx, cy, s);
    auto at = [&](const std::string& a) -> D2D1_POINT_2F {
        static const std::pair<const char*, D2D1_POINT_2F Anchors::*> t[] = {{"LT", &Anchors::lt}, {"RT", &Anchors::rt}, {"LB", &Anchors::lb},
            {"RB", &Anchors::rb}, {"LS", &Anchors::ls}, {"RS", &Anchors::rs}, {"DPAD", &Anchors::dpad}, {"A", &Anchors::a}, {"B", &Anchors::b},
            {"X", &Anchors::x}, {"Y", &Anchors::y}, {"BACK", &Anchors::view}, {"START", &Anchors::menu}};
        for (auto& [n, m] : t)
            if (a == n) return q.*m;
        return {0, 0};
    };
    float yl = r.top, yr = r.top;
    for (const auto& row : rows) {
        D2D1_POINT_2F a = at(row.anchor);
        if (row.group == 2 || !a.x) continue;
        const bool left = row.group == 0;
        float& y = left ? yl : yr;
        const float h = 56, x0 = left ? r.left : r.right - side, x1 = x0 + side, my = y + (h - 6) / 2;
        const float ex = left ? x1 : x0, kx = left ? x1 + 22 : x0 - 22;
        // the line ends at the control's rim, not on its label
        const bool tiny = row.anchor == "START" || row.anchor == "BACK" || (row.anchor.size() == 2 && row.anchor[1] != 'S');
        const float reach = row.anchor.size() == 1 ? 14.f : tiny ? 0.f : 24.f, dx = kx - a.x, dy = my - a.y, len = std::sqrt(dx * dx + dy * dy);
        if (len > 1) a.x += dx / len * reach, a.y += dy / len * reach;
        p.line(ex, my, kx, my, col(kAccent, .55f), 1.1f);
        p.line(kx, my, a.x, a.y, col(kAccent, .55f), 1.1f);
        p.dot(a.x, a.y, 2.6f, col(kAccentHi));
        p.fill({x0, y, x1, y + h - 6}, col(0x10161A, .92f), 4);
        p.frame({x0, y, x1, y + h - 6}, col(kAccent, .28f), 4);
        const float gw = 44, gx = left ? x1 - gw - 8 : x0 + 8;
        draw_glyph(p, row.glyphs[0], {gx, y + 9, gx + gw, y + h - 15});
        const D2D1_RECT_F tr = left ? D2D1_RECT_F{x0 + 10, y, gx - 8, y + h - 6} : D2D1_RECT_F{gx + gw + 8, y, x1 - 8, y + h - 6};
        p.text(widen(row.what), tr, {L"Segoe UI", 14}, col(kText), left ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING, 0, true);
        y += h;
    }
    // what needs no line: combinations and the PC side, below the pad
    float y = std::max(yl, yr) + 10;
    int c = 0;
    for (const auto& row : rows) {
        if (row.group != 2) continue;
        const float cw = (w - 16) / 2, x = r.left + float(c) * (cw + 16);
        map_row(p, row, x, x + cw, y, 38);
        if (c) y += 38;
        c ^= 1;
    }
}

namespace {
// A picture to draw into, read back with straight alpha as the texture pack loader's.
struct Canvas {
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmap> bmp;
    ComPtr<ID2D1RenderTarget> rt;
    u32 w = 0, h = 0;
    bool open(u32 width, u32 height) {
        w = width, h = height;
        (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // (left initialised: a loader thread's)
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        return ensure_factories() && SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.GetAddressOf()))) &&
               SUCCEEDED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, bmp.GetAddressOf())) &&
               SUCCEEDED(g_d2d->CreateWicBitmapRenderTarget(bmp.Get(), &props, rt.GetAddressOf()));
    }
    bool read(std::vector<unsigned>& out) {
        out.resize(size_t(w) * h);
        if (FAILED(bmp->CopyPixels(nullptr, w * 4, UINT(out.size() * 4), reinterpret_cast<BYTE*>(out.data())))) return false;
        for (unsigned& v : out) {
            const u32 a = v >> 24;
            if (!a || a == 255) continue;
            auto un = [&](u32 c) { return std::min(255u, (c * 255 + a / 2) / a); };
            v = a << 24 | un(v >> 16 & 255) << 16 | un(v >> 8 & 255) << 8 | un(v & 255);
        }
        return true;
    }
};
}  // namespace

bool draw_prompt_icon(const char* button, unsigned device, unsigned size, std::vector<unsigned>& out) {
    Canvas c;
    const std::string spec = hle::control_glyph(device, button);
    if (spec.empty() || !c.open(size, size)) return false;
    Painter p{c.rt.Get()};
    if (FAILED(c.rt->CreateSolidColorBrush(col(0), p.br.GetAddressOf()))) return false;
    c.rt->BeginDraw();
    c.rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    c.rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    const float m = float(size) * .02f;
    draw_glyph(p, spec, {m, m, float(size) - m, float(size) - m});
    return SUCCEEDED(c.rt->EndDraw()) && c.read(out);
}

bool draw_prompt_atlas(const std::vector<unsigned>& original, unsigned device, unsigned scale, std::vector<unsigned>& out) {
    constexpr u32 W = 512, H = 256;
    Canvas c4;
    if (original.size() != W * H || !scale || !c4.open(W * scale, H * scale)) return false;
    ID2D1RenderTarget* const rt = c4.rt.Get();
    std::vector<u32> pm(original.begin(), original.end());
    for (u32& v : pm) {
        const u32 a = v >> 24;
        v = a << 24 | ((v >> 16 & 255) * a + 127) / 255 << 16 | ((v >> 8 & 255) * a + 127) / 255 << 8 | ((v & 255) * a + 127) / 255;
    }
    ComPtr<ID2D1Bitmap> src;
    if (FAILED(rt->CreateBitmap({W, H}, pm.data(), W * 4, D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), src.GetAddressOf()))) return false;
    Painter p{rt};
    if (FAILED(rt->CreateSolidColorBrush(col(0), p.br.GetAddressOf()))) return false;
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->SetTransform(D2D1::Matrix3x2F::Scale(float(scale), float(scale)));
    rt->DrawBitmap(src.Get(), {0, 0, float(W), float(H)}, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    // Each button's cell (the box its picture fills). The game names the DualShock 3 icons in its texts ("(D_L2)");
    // the motion controller's are only shown on the profile page without one, so two of them serve this port's own texts
    // (game_patches.cpp dse_prompt_texts): M_START = START in the front end, M_CROSS = the shake key.
    struct Cell { const char* button; float x, y, w, h; };
    static const Cell cells[] = {{"circle", 92, 8, 40, 40}, {"cross", 144, 8, 40, 40}, {"dpad", 196, 8, 40, 40}, {"l1", 251, 8, 82, 40},
                                 {"l2", 348, 8, 40, 40}, {"ls", 400, 8, 40, 40}, {"r1", 11, 60, 82, 40}, {"r2", 108, 60, 40, 40}, {"rs", 160, 60, 40, 40},
                                 {"select", 212, 60, 40, 40}, {"square", 264, 60, 40, 40}, {"start", 316, 60, 40, 40}, {"triangle", 368, 60, 40, 40},
                                 {"shake", 8, 112, 40, 40}, {"start_menu", 216, 112, 40, 40},
                                 // the motion controller's, too: "Press (M_TRIANGLE) to clear the selected profile."
                                 {"circle", 420, 60, 40, 40}, {"select", 112, 112, 40, 40}, {"square", 164, 112, 40, 40}, {"triangle", 268, 112, 40, 40}};
    for (const Cell& c : cells) {
        std::string spec = hle::control_glyph(device, c.button);
        if (spec.empty()) continue;
        // drawn about 25 pixels high in a 720p picture: signs where a word would be too small to read
        static const std::pair<const char*, const char*> signs[] = {{"key:Enter", "key:\xE2\x86\xB5"}, {"key:Shift", "key:\xE2\x87\xA7"}, {"key:LShift", "key:\xE2\x87\xA7"},
                                                                    {"key:RShift", "key:\xE2\x87\xA7"}, {"pill:OPTIONS", "menu:"}};
        for (const auto& [word, sign] : signs)
            if (spec == word) spec = sign;
        rt->PushAxisAlignedClip({c.x - 1, c.y - 1, c.x + c.w + 1, c.y + c.h + 1}, D2D1_ANTIALIAS_MODE_ALIASED);
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        rt->PopAxisAlignedClip();
        draw_glyph(p, spec, {c.x, c.y, c.x + c.w, c.y + c.h});
    }
    return SUCCEEDED(rt->EndDraw()) && c4.read(out);
}
#else
bool draw_prompt_icon(const char*, unsigned, unsigned, std::vector<unsigned>&) { return false; }
bool draw_prompt_atlas(const std::vector<unsigned>&, unsigned, unsigned, std::vector<unsigned>&) { return false; }
#endif

}  // namespace rfom::ui

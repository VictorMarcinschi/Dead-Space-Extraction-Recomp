// rfom --launcher: the start window, in the style of the game's menus (cut-corner panels, scan lines, the ring
// pointer with its cross lines; drawn here from primitives). PLAY, SETTINGS (the F10 panel), CONTROLS (the F1 map),
// EXIT; mouse, keyboard or controller. The key art and the logo are the player's own disc files, read at run time.
#include <rfom/settings.hpp>
#include <rfom/runtime.hpp>
#include "modules.hpp"
#include "settings_page.hpp"
#ifdef _WIN32
#include <windowsx.h>
#include <wincodec.h>
#include <cmath>
#include <filesystem>
#endif

namespace rfom::settings {
#ifdef _WIN32
using namespace ui;
namespace {

constexpr float kLw = 1280, kLh = 720;
constexpr u32 kEdge = 0x5E8794, kEdgeHi = 0xD8F0F4, kPanel = 0x2A4650, kRing = 0x6FB4E8;
enum Item { I_PLAY, I_SETTINGS, I_CONTROLS, I_EXIT, I_COUNT };
constexpr D2D1_RECT_F kItem[I_COUNT] = {{236, 112, 680, 566}, {728, 330, 1050, 392}, {728, 416, 1050, 478}, {728, 502, 1050, 564}};

struct Art {
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICFormatConverter> key, logo;
    bool load() {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.GetAddressOf())))) return false;
        key = open("PIC1.PNG"), logo = open("ICON0.PNG");
        return true;
    }
    ComPtr<IWICFormatConverter> open(const char* name) {
        const LaunchOptions& o = launch_options();
        const auto path = [](const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); };
        std::vector<std::filesystem::path> at{path(o.user_root) / "art" / name};
        if (!o.game_root.empty()) at.push_back(path(o.game_root) / "PS3_GAME" / name);
        if (!o.elf_path.empty()) at.push_back(path(o.elf_path).parent_path().parent_path() / name);
        for (const auto& p : at) {
            ComPtr<IWICBitmapDecoder> dec;
            ComPtr<IWICBitmapFrameDecode> fr;
            ComPtr<IWICFormatConverter> c;
            if (SUCCEEDED(wic->CreateDecoderFromFilename(p.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, dec.GetAddressOf())) &&
                SUCCEEDED(dec->GetFrame(0, fr.GetAddressOf())) && SUCCEEDED(wic->CreateFormatConverter(c.GetAddressOf())) &&
                SUCCEEDED(c->Initialize(fr.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
                return c;
        }
        return nullptr;
    }
};

struct View {
    int focus = I_PLAY;
    std::unique_ptr<Page> page;
    float mx = 960, my = 260;  // the pointer, in logical units
    bool pointer = true;       // drawn (the mouse is the input in use)
    bool playable = true;
    u32 pad_kind = 0;          // the connected controller (pad0_active_device() kind), 0 none
    ComPtr<ID2D1Bitmap> key, logo;
    float ps = 1, px = 0, py = 0;  // the page's scale and place
    void place_page() {
        float w, h;
        Page::size(w, h);
        ps = std::min(.97f * kLw / w, .96f * kLh / h);
        px = (kLw - w * ps) / 2, py = (kLh - h * ps) / 2;
    }
};

using Pts = std::vector<D2D1_POINT_2F>;

// The game's button: the top left and bottom right corners cut, a shallow step along an edge.
Pts button_shape(const D2D1_RECT_F& r) {
    const float h = r.bottom - r.top, c = h * .3f, n = h * .1f, w = r.right - r.left;
    return {{r.left + c, r.top}, {r.right, r.top}, {r.right, r.bottom - c}, {r.right - c, r.bottom}, {r.left + w * .42f, r.bottom},
            {r.left + w * .42f - n, r.bottom - n}, {r.left + w * .12f, r.bottom - n}, {r.left + w * .12f - n, r.bottom}, {r.left, r.bottom}, {r.left, r.top + c}};
}
// The large frame: cut corners, notches at the left side and the top.
Pts frame_shape(const D2D1_RECT_F& r) {
    return {{r.left + 14, r.top}, {r.left + 210, r.top}, {r.left + 222, r.top + 12}, {r.right - 130, r.top + 12}, {r.right - 64, r.top + 12}, {r.right, r.top + 76},
            {r.right, r.bottom - 22}, {r.right - 22, r.bottom}, {r.left + 22, r.bottom}, {r.left, r.bottom - 22}, {r.left, r.top + 370}, {r.left - 18, r.top + 352},
            {r.left - 18, r.top + 186}, {r.left, r.top + 168}, {r.left, r.top + 14}};
}

void scan_lines(Painter& p, const D2D1_RECT_F& r, float alpha) {
    for (float y = r.top + 1; y < r.bottom; y += 3) p.fill({r.left, y, r.right, y + 1}, col(0, alpha));
}

void menu_button(Painter& p, const D2D1_RECT_F& r, const wchar_t* label, bool focus) {
    const Pts s = button_shape(r);
    p.poly(s, col(focus ? 0x8FB4BC : kPanel, focus ? .72f : .62f), col(focus ? kEdgeHi : kEdge), focus ? 2.2f : 1.5f);
    p.text(label, r, {L"Bahnschrift", 24, DWRITE_FONT_WEIGHT_SEMI_BOLD}, col(focus ? 0xFFFFFF : 0xB9CDD2), DWRITE_TEXT_ALIGNMENT_CENTER, 1.2f);
}

void draw_main(Painter& p, View& v) {
    ID2D1RenderTarget* rt = p.rt;
    const D2D1_RECT_F frame{212, 34, 1090, 610}, strip{206, 604, 1090, 688};
    p.poly(frame_shape(frame), col(0x1B2F38, .55f), col(kEdge), 1.8f);
    p.poly({{strip.left, strip.top}, {strip.left + 34, strip.top + 18}, {strip.right - 34, strip.top + 18}, {strip.right, strip.top}, {strip.right, strip.bottom - 26},
            {strip.right - 26, strip.bottom}, {strip.left + 180, strip.bottom}, {strip.left + 166, strip.bottom - 12}, {strip.left + 34, strip.bottom - 12},
            {strip.left, strip.bottom - 40}}, col(0x1B2F38, .55f), col(kEdge), 1.8f);

    // PLAY: the large tile with the key art, as the game's Story Mode
    const D2D1_RECT_F t = kItem[I_PLAY];
    const bool on = v.focus == I_PLAY;
    const Pts tile = {{t.left, t.top}, {t.right - 40, t.top}, {t.right, t.top + 230}, {t.right - 34, t.bottom}, {t.left + 24, t.bottom}, {t.left, t.bottom - 24}};
    p.poly(tile, col(0x0A1216), col(0), 0);
    if (v.key) {
        ComPtr<ID2D1PathGeometry> g;
        ComPtr<ID2D1GeometrySink> s;
        ComPtr<ID2D1Layer> layer;
        if (SUCCEEDED(g_d2d->CreatePathGeometry(g.GetAddressOf())) && SUCCEEDED(g->Open(s.GetAddressOf())) && SUCCEEDED(rt->CreateLayer(nullptr, layer.GetAddressOf()))) {
            s->BeginFigure(tile[0], D2D1_FIGURE_BEGIN_FILLED);
            s->AddLines(tile.data() + 1, UINT32(tile.size() - 1));
            s->EndFigure(D2D1_FIGURE_END_CLOSED);
            s->Close();
            rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), g.Get()), layer.Get());
            const D2D1_SIZE_F z = v.key->GetSize();
            const float w = t.right - t.left, h = t.bottom - t.top, sw = z.height * w / h;
            rt->DrawBitmap(v.key.Get(), t, on ? 1.f : .62f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, {(z.width - sw) / 2, 0, (z.width + sw) / 2, z.height});
            rt->PopLayer();
        }
    }
    const D2D1_RECT_F head{t.left, t.top, t.right - 40, t.top + 48};
    p.poly({{head.left, head.top}, {head.right, head.top}, {head.right + 8, head.bottom}, {head.left, head.bottom}}, col(on ? 0x8FB4BC : kPanel, on ? .78f : .8f), col(0), 0);
    p.poly(tile, col(0, 0), col(on ? kEdgeHi : kEdge), on ? 2.4f : 1.6f);
    p.text(L"Play", head, {L"Bahnschrift", 28, DWRITE_FONT_WEIGHT_SEMI_BOLD}, col(on ? 0xFFFFFF : 0xB9CDD2), DWRITE_TEXT_ALIGNMENT_CENTER, 1.5f);

    // the logo
    if (v.logo) {
        const D2D1_SIZE_F z = v.logo->GetSize();
        const float w = 330, h = w * z.height / z.width, x = 724, y = 100;
        rt->DrawBitmap(v.logo.Get(), {x, y, x + w, y + h}, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else {
        p.text(L"DEAD SPACE", {700, 130, 1076, 200}, {L"Bahnschrift", 54, DWRITE_FONT_WEIGHT_BOLD}, col(kText), DWRITE_TEXT_ALIGNMENT_CENTER, 3.f);
        p.text(L"EXTRACTION", {700, 196, 1076, 236}, {L"Bahnschrift", 24, DWRITE_FONT_WEIGHT_SEMI_BOLD}, col(kAccentHi), DWRITE_TEXT_ALIGNMENT_CENTER, 10.f);
    }
    menu_button(p, kItem[I_SETTINGS], L"Settings", v.focus == I_SETTINGS);
    menu_button(p, kItem[I_CONTROLS], L"Controls", v.focus == I_CONTROLS);
    menu_button(p, kItem[I_EXIT], L"Exit", v.focus == I_EXIT);

    // the strip: how the game will start
    const D2D1_RECT_F l1{250, 624, 1050, 648}, l2{250, 648, 1050, 670};
    if (!v.playable) {
        p.text(L"The game's program (EBOOT.elf) was not found. Set the game up first.", l1, {L"Segoe UI", 16, DWRITE_FONT_WEIGHT_SEMI_BOLD}, col(0xF0A9A6), DWRITE_TEXT_ALIGNMENT_CENTER);
        return;
    }
    std::wstring res = shown_value("RES_SCALE");
    if (const size_t sp = res.rfind(L' '); sp != std::wstring::npos) res = res.substr(sp + 1);
    std::wstring s = res + L"     " + shown_value("DSE_FPS") + L"     Fullscreen " + shown_value("FULLSCREEN") + L"     Button prompts: " + shown_value("PROMPTS");
    p.text(s, l1, {L"Segoe UI", 15}, col(0xCFE2E6), DWRITE_TEXT_ALIGNMENT_CENTER);
    p.text(v.pad_kind == 2 ? L"Xbox controller connected" : v.pad_kind == 3 ? L"PlayStation controller connected" : v.pad_kind ? L"Controller connected" : L"No controller connected: keyboard and mouse",
           l2, kSmall, col(kText2), DWRITE_TEXT_ALIGNMENT_CENTER);
}

// The game's pointer: a broken ring, with lines across the picture.
void draw_pointer(Painter& p, float x, float y) {
    p.line(-2000, y, 4000, y, col(0x3E78B0, .42f), 1.4f);
    p.line(x, -2000, x, 4000, col(0x3E78B0, .42f), 1.4f);
    constexpr int kSeg = 40;
    for (int i = 0; i < kSeg; i++) {
        if (i % 20 < 3) continue;
        const float a = 6.2831853f * float(i) / kSeg + .5f, b = a + 6.2831853f / kSeg;
        p.line(x + 21 * std::cos(a), y + 21 * std::sin(a), x + 21 * std::cos(b), y + 21 * std::sin(b), col(kRing, .95f), 3.4f);
    }
}

void draw(ID2D1RenderTarget* rt, Art& art, View& v) {
    Painter p{rt};
    if (FAILED(rt->CreateSolidColorBrush(col(0), p.br.GetAddressOf()))) return;
    if (!v.key && art.key) rt->CreateBitmapFromWicBitmap(art.key.Get(), v.key.GetAddressOf());
    if (!v.logo && art.logo) rt->CreateBitmapFromWicBitmap(art.logo.Get(), v.logo.GetAddressOf());
    const D2D1_SIZE_F z = rt->GetSize();
    const float s = std::min(z.width / kLw, z.height / kLh), ox = (z.width - kLw * s) / 2, oy = (z.height - kLh * s) / 2;
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    const D2D1_RECT_F all{0, 0, z.width, z.height};
    p.gradient(all, {0, 0}, {0, z.height}, col(0x04080D), col(0x0B1016));
    const auto glow = [&](float cx, float cy, float r, u32 c, float a) {
        const D2D1_GRADIENT_STOP st[2] = {{0, col(c, a)}, {1, col(c, 0)}};
        ComPtr<ID2D1GradientStopCollection> sc;
        ComPtr<ID2D1RadialGradientBrush> b;
        if (SUCCEEDED(rt->CreateGradientStopCollection(st, 2, sc.GetAddressOf())) &&
            SUCCEEDED(rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({cx, cy}, {0, 0}, r, r), sc.Get(), b.GetAddressOf())))
            rt->FillRectangle(all, b.Get());
    };
    glow(z.width * .72f, z.height * .22f, z.height * .75f, 0x1E4F8A, .5f);
    glow(z.width * .22f, z.height * .95f, z.height * .6f, 0x5A1210, .42f);
    const auto view = D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(ox, oy);
    rt->SetTransform(view);
    if (v.page) {
        v.place_page();
        rt->SetTransform(D2D1::Matrix3x2F::Scale(v.ps, v.ps) * D2D1::Matrix3x2F::Translation(v.px, v.py) * view);
        v.page->draw(rt);
        rt->SetTransform(view);
        return;
    }
    draw_main(p, v);
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    scan_lines(p, all, .16f);
    rt->SetTransform(view);
    if (v.pointer) draw_pointer(p, v.mx, v.my);
}

struct Window {
    HWND wnd = nullptr;
    ComPtr<ID2D1HwndRenderTarget> rt;
    Art art;
    View v;
    PadRepeat pad;
    bool play = false;
};
Window* g_l = nullptr;

void to_logical(const Window& l, LPARAM lp, float& x, float& y) {
    RECT c;
    GetClientRect(l.wnd, &c);
    const float w = float(std::max(1L, c.right)), h = float(std::max(1L, c.bottom)), s = std::min(w / kLw, h / kLh);
    x = (float(GET_X_LPARAM(lp)) - (w - kLw * s) / 2) / s, y = (float(GET_Y_LPARAM(lp)) - (h - kLh * s) / 2) / s;
}

void redraw(Window& l) { InvalidateRect(l.wnd, nullptr, FALSE); }

void render(Window& l) {
    RECT c;
    GetClientRect(l.wnd, &c);
    if (c.right <= 0 || c.bottom <= 0) return;
    const D2D1_SIZE_U size{UINT32(c.right), UINT32(c.bottom)};
    if (!l.rt) {
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(), 96, 96);  // (pixels, not DIPs)
        if (FAILED(g_d2d->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(l.wnd, size), l.rt.GetAddressOf()))) return;
    }
    if (const D2D1_SIZE_U now = l.rt->GetPixelSize(); now.width != size.width || now.height != size.height) l.rt->Resize(size);
    l.rt->BeginDraw();
    draw(l.rt.Get(), l.art, l.v);
    if (l.rt->EndDraw() == D2DERR_RECREATE_TARGET) l.v.key.Reset(), l.v.logo.Reset(), l.rt.Reset(), redraw(l);
}

void activate(Window& l) {
    switch (l.v.focus) {
    case I_PLAY:
        if (!l.v.playable) break;
        l.play = true;
        DestroyWindow(l.wnd);
        return;
    case I_SETTINGS: l.v.page = std::make_unique<Page>(false); break;
    case I_CONTROLS: l.v.page = std::make_unique<Page>(true); break;
    case I_EXIT: DestroyWindow(l.wnd); return;
    }
    redraw(l);
}

void move_focus(View& v, int dx, int dy) {
    if (dx) v.focus = dx < 0 ? int(I_PLAY) : v.focus == I_PLAY ? int(I_SETTINGS) : v.focus;
    if (dy) v.focus = std::clamp(v.focus + dy, 0, I_COUNT - 1);
}

void after_page(Window& l) {
    if (l.v.page && l.v.page->closed) l.v.page.reset();
    redraw(l);
}

LRESULT CALLBACK launcher_proc(HWND h, UINT msg, WPARAM w, LPARAM lp) {
    Window* l = g_l;
    if (!l || h != l->wnd) return DefWindowProcW(h, msg, w, lp);
    View& v = l->v;
    float x = 0, y = 0;
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        render(*l);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: redraw(*l); return 0;
    case WM_GETMINMAXINFO: reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = {800, 480}; return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) != HTCLIENT) break;
        SetCursor(v.page || !v.pointer ? LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)) : nullptr);
        return TRUE;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (msg == WM_SYSKEYDOWN && w != VK_F10) break;
        if (v.page) {
            v.page->key(w);
            after_page(*l);
            return 0;
        }
        v.pointer = false;
        if (w == VK_UP || w == 'W') move_focus(v, 0, -1);
        else if (w == VK_DOWN || w == 'S') move_focus(v, 0, 1);
        else if (w == VK_LEFT || w == 'A') move_focus(v, -1, 0);
        else if (w == VK_RIGHT || w == 'D') move_focus(v, 1, 0);
        else if (w == VK_TAB) v.focus = (v.focus + (GetKeyState(VK_SHIFT) < 0 ? I_COUNT - 1 : 1)) % I_COUNT;
        else if (w == VK_F10) { v.focus = I_SETTINGS; activate(*l); return 0; }
        else if (w == VK_F1) { v.focus = I_CONTROLS; activate(*l); return 0; }
        else if ((w == VK_RETURN || w == VK_SPACE) && !(lp & (1 << 30))) { activate(*l); return 0; }
        else if (w == VK_ESCAPE && !(lp & (1 << 30))) { DestroyWindow(h); return 0; }
        redraw(*l);
        return 0;
    case WM_CHAR:
        if (v.page && v.page->character(w)) redraw(*l);
        return 0;
    case WM_MOUSEMOVE:
        to_logical(*l, lp, x, y);
        if (v.page) {
            if (v.page->move((x - v.px) / v.ps, (y - v.py) / v.ps)) redraw(*l);
            return 0;
        }
        if (x == v.mx && y == v.my) return 0;
        v.mx = x, v.my = y, v.pointer = true;
        for (int i = 0; i < I_COUNT; i++)
            if (inside(kItem[i], x, y)) v.focus = i;
        redraw(*l);
        return 0;
    case WM_LBUTTONDOWN:
        to_logical(*l, lp, x, y);
        if (v.page) {
            v.page->button_down((x - v.px) / v.ps, (y - v.py) / v.ps);
            after_page(*l);
            return 0;
        }
        for (int i = 0; i < I_COUNT; i++)
            if (inside(kItem[i], x, y)) { v.focus = i; activate(*l); return 0; }
        return 0;
    case WM_MOUSEWHEEL: {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(h, &pt);
        to_logical(*l, MAKELPARAM(pt.x, pt.y), x, y);
        if (v.page && v.page->scroll((x - v.px) / v.ps, (y - v.py) / v.ps, GET_WHEEL_DELTA_WPARAM(w))) redraw(*l);
        return 0;
    }
    case WM_TIMER: {  // the controller
        u32 kind = 0;
        const u32 pressed = l->pad.poll(&kind);
        if (kind != v.pad_kind) v.pad_kind = kind, redraw(*l);
        if (!pressed || GetForegroundWindow() != h) return 0;
        if (v.page) {
            v.page->pad(pressed, kind);
            after_page(*l);
            return 0;
        }
        v.pointer = false;
        if (pressed & hle::MENU_UP) move_focus(v, 0, -1);
        if (pressed & hle::MENU_DOWN) move_focus(v, 0, 1);
        if (pressed & hle::MENU_LEFT) move_focus(v, -1, 0);
        if (pressed & hle::MENU_RIGHT) move_focus(v, 1, 0);
        redraw(*l);
        if (pressed & (hle::MENU_A | hle::MENU_START)) activate(*l);
        return 0;
    }
    case WM_CLOSE:
        if (v.page) {  // (unsaved settings are asked about first)
            v.page->close();
            const bool asked = !v.page->closed;
            after_page(*l);
            if (asked) return 0;
        }
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, w, lp);
}

bool elf_there() {
    const std::string& e = launch_options().elf_path;
    std::error_code ec;
    return !e.empty() && std::filesystem::exists(std::filesystem::path(std::u8string(e.begin(), e.end())), ec);
}

}  // namespace

bool run_launcher() {
    using SetAwareness = BOOL(WINAPI*)(HANDLE);
    if (auto f = reinterpret_cast<SetAwareness>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext")))
        f(HANDLE(-4));  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Window l;
    if (!ensure_factories() || !l.art.load()) {
        log(Log::Warn, "launcher: Direct2D / DirectWrite / WIC not available: starting the game");
        return true;
    }
    l.v.playable = elf_there();
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = launcher_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = L"rfom_launcher";
    RegisterClassExW(&wc);
    g_l = &l;
    // On the monitor the pointer is on, 1280 x 720 at its DPI, at most 90 % of the work area.
    POINT at{};
    GetCursorPos(&at);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint(at, MONITOR_DEFAULTTOPRIMARY), &mi);
    const float ww = float(mi.rcWork.right - mi.rcWork.left), wh = float(mi.rcWork.bottom - mi.rcWork.top);
    l.wnd = CreateWindowExW(0, wc.lpszClassName, L"Dead Space Extraction", WS_OVERLAPPEDWINDOW, mi.rcWork.left, mi.rcWork.top, 1280, 720, nullptr, nullptr, wc.hInstance, nullptr);
    if (!l.wnd) return true;
    using GetDpiFn = UINT(WINAPI*)(HWND);
    auto dpi_fn = reinterpret_cast<GetDpiFn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    const float k = std::min({float(dpi_fn ? dpi_fn(l.wnd) : 96) / 96.f, .9f * ww / kLw, .88f * wh / kLh});
    RECT wr, cr;
    GetWindowRect(l.wnd, &wr);
    GetClientRect(l.wnd, &cr);
    const int w = int(kLw * k) + (wr.right - wr.left) - cr.right, h = int(kLh * k) + (wr.bottom - wr.top) - cr.bottom;
    SetWindowPos(l.wnd, nullptr, mi.rcWork.left + int(ww - float(w)) / 2, mi.rcWork.top + int(wh - float(h)) / 2, w, h, SWP_NOZORDER);
    hle::pad_host_start();
    l.pad.prev = ~0u;  // buttons held now do not count as presses
    if (!std::getenv("RFOM_LAUNCHER_HIDDEN")) {  // (set: tests post their input to a window nobody sees)
        ShowWindow(l.wnd, SW_SHOWNORMAL);
        SetForegroundWindow(l.wnd);
    }
    SetTimer(l.wnd, 1, 15, nullptr);
    log(Log::Info, "launcher: open, %d x %d", w, h);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    g_l = nullptr;
    hle::pad_host_stop();  // (the game opens the controller itself)
    log(Log::Info, "launcher: %s", l.play ? "play" : "closed");
    return l.play;
}

void render_launcher_preview(const std::string& out_dir) {
    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Art art;
    if (!ensure_factories() || !art.load()) return;
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    struct Shot { const char* name; int focus; int page; UINT w, h; bool keys, playable; };
    const Shot shots[] = {{"play", I_PLAY, 0, 1280, 720, false, true}, {"settings_focus", I_SETTINGS, 0, 1920, 1080, true, true}, {"tall", I_EXIT, 0, 900, 800, true, false},
                          {"settings", I_SETTINGS, 1, 1280, 720, true, true}, {"controls", I_CONTROLS, 2, 1920, 1080, true, true}};
    for (const Shot& sh : shots) {
        View v;
        v.focus = sh.focus, v.pointer = !sh.keys, v.playable = sh.playable, v.pad_kind = 2;
        v.mx = 470, v.my = 360;
        if (sh.page) v.page = std::make_unique<Page>(sh.page == 2);
        ComPtr<IWICBitmap> bmp;
        ComPtr<ID2D1RenderTarget> rt;
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        if (FAILED(art.wic->CreateBitmap(sh.w, sh.h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, bmp.GetAddressOf())) ||
            FAILED(g_d2d->CreateWicBitmapRenderTarget(bmp.Get(), &props, rt.GetAddressOf())))
            continue;
        rt->BeginDraw();
        draw(rt.Get(), art, v);
        rt->EndDraw();
        const std::filesystem::path path = std::filesystem::path(out_dir) / (std::string("launcher_") + sh.name + ".png");
        ComPtr<IWICStream> st;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> fe;
        WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
        const bool ok = SUCCEEDED(art.wic->CreateStream(st.GetAddressOf())) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
                        SUCCEEDED(art.wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf())) &&
                        SUCCEEDED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(fe.GetAddressOf(), nullptr)) &&
                        SUCCEEDED(fe->Initialize(nullptr)) && SUCCEEDED(fe->SetSize(sh.w, sh.h)) && SUCCEEDED(fe->SetPixelFormat(&pf)) &&
                        SUCCEEDED(fe->WriteSource(bmp.Get(), nullptr)) && SUCCEEDED(fe->Commit()) && SUCCEEDED(enc->Commit());
        std::printf("%s %s\n", ok ? "wrote" : "FAILED", path.string().c_str());
    }
}
#else
bool run_launcher() { return true; }
void render_launcher_preview(const std::string&) {}
#endif
}  // namespace rfom::settings

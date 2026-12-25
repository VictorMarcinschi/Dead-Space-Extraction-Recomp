// Display output: a window with a Direct3D 12 flip-model swap chain. On each RSX flip
// the display buffer (big-endian X8R8G8B8 in RSX local memory) is converted to
// B8G8R8A8 in an upload buffer and copied to the back buffer. Two frames in flight.
// The window has its own thread (message loop); closing it ends the process.
//
// A display buffer the renderer drew is presented from its GPU surface (present_texture);
// otherwise from guest memory (what the CPU wrote there).
#include "modules.hpp"
#include "rsx_core.hpp"
#include "rsx_d3d12.hpp"
#include "rsx_gpu.hpp"
#include "rsx_shader_compiler.hpp"
#include <rfom/settings.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <condition_variable>
#include <cstdlib>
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
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wincodec.h>
#endif

namespace rfom {
extern std::atomic<int> g_mouse_wheel;  // read by cellPad (cell_pad.cpp): wheel notches become R2 taps
extern std::atomic<int> g_mouse_raw_x, g_mouse_raw_y;  // raw mouse counts (WM_INPUT), read by cellPad's mouse look
extern std::atomic<bool> g_mouse_raw;                  // raw input registered for the game window
extern std::atomic<bool> g_mouse_detached;             // F2: the mouse is the desktop's, not the game's (cell_pad.cpp)
extern std::atomic<u32> g_rt_off;                      // F5 / F6 / F7: RTAO / RTSHADOW / RTREFLECT switched off live (rsx_d3d12.cpp)
}

namespace rfom::hle {

#ifdef _WIN32
namespace {

template <class T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

struct Presenter {
    bool ready = false;
    HWND hwnd = nullptr;
    u32 width = 0, height = 0;
    IDXGIFactory6* factory = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain3* swap = nullptr;
    ID3D12Resource* back[2] = {};
    ID3D12CommandAllocator* alloc[2] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Resource* upload[2] = {};
    u8* upload_ptr[2] = {};
    ID3D12Resource* readback = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE fence_event = nullptr;
    u64 fence_value = 0, slot_fence[2] = {};
    u32 slot = 0;
    bool tearing = false;  // the swap chain allows tearing (presents without V-sync tear)
    u32 upload_pitch = 0;
    std::mutex m;
    u64 frames = 0;
    // RFOM_HDR=1 (see init_hdr): an scRGB float swap chain; every frame goes through a full-screen
    // pass that expands the game's SDR highlights. CPU-written frames are staged in `staging`.
    bool hdr = false;
    float hdr_paper = 200.0f, hdr_peak = 1000.0f, hdr_knee = 0.6f;
    ID3D12RootSignature* hdr_root = nullptr;
    ID3D12PipelineState* hdr_pso = nullptr;
    ID3D12DescriptorHeap* hdr_rtv = nullptr;   // the back buffers
    ID3D12DescriptorHeap* hdr_srv = nullptr;   // shader visible, one slot per frame in flight
    u32 rtv_inc = 0, srv_inc = 0;
    ID3D12Resource* staging = nullptr;         // B8G8R8A8 copy of a CPU-written frame
    D3D12_RESOURCE_STATES staging_state = D3D12_RESOURCE_STATE_COPY_DEST;
    // On-screen label (F5-F7 "RT SHADOWS: OFF"...): drawn with GDI into `label_buf` (B8G8R8A8,
    // upload heap) when it changes and copied into the presented frame's top-left corner while
    // `label_until` lasts.
    std::mutex label_m;
    std::string label, label_drawn;
    std::chrono::steady_clock::time_point label_until{};
    ID3D12Resource* label_buf = nullptr;
    u8* label_ptr = nullptr;
    u32 label_w = 0, label_h = 0, label_pitch = 0, label_for_h = 0;
    std::atomic<bool> hidden{false};  // live control: the window is hidden, nothing is presented
} p;

// Live control (tools/autoplay's cockpit, "take control" / "yield control"): RFOM_PAD_LIVE's "window=show"
// gives a headless run its window (created on the first show, the swap chain on the renderer's device) and
// "window=hide" hides it again; the flip thread carries the request out (present_window_poll). Closing a window
// opened that way hides it (logged: the bot takes over again) instead of ending the run.
std::atomic<int> g_window_req{0};       // 1 show, 2 hide
std::atomic<bool> g_live_window{false};  // the window was opened by "window=show"

void show_label(const std::string& text) {
    std::lock_guard<std::mutex> lk(p.label_m);
    p.label = text;
    p.label_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
}

constexpr u32 kFrames = 2;

// F11 / Alt+Enter: borderless fullscreen on the window's monitor and back (the swap chain keeps
// its size; DXGI stretches it, so RFOM_RES_SCALE=3 on a 3840x2160 monitor is shown 1:1).
void toggle_fullscreen(HWND h) {
    static WINDOWPLACEMENT placement{sizeof placement};
    static bool full = false;
    RECT before{}, clip{};
    GetWindowRect(h, &before);
    GetClipCursor(&clip);
    const bool clipped = EqualRect(&before, &clip) != FALSE;  // the mouse look's cursor clip (cell_pad.cpp)
    const DWORD style = DWORD(GetWindowLongW(h, GWL_STYLE));
    if (!full) {
        MONITORINFO mi{sizeof mi};
        if (!GetWindowPlacement(h, &placement) || !GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) return;
        SetWindowLongW(h, GWL_STYLE, LONG(style & ~WS_OVERLAPPEDWINDOW));
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        full = true;
    } else {
        SetWindowLongW(h, GWL_STYLE, LONG(style | WS_OVERLAPPEDWINDOW));
        SetWindowPlacement(h, &placement);
        SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        full = false;
    }
    if (clipped) {
        RECT after{};
        GetWindowRect(h, &after);
        ClipCursor(&after);
    }
    log(Log::Info, "display: %s", full ? "fullscreen (borderless)" : "windowed");
}

constexpr UINT kMsgSystemDialog = WM_APP + 21;  // present_post_system_dialog(): a cellMsgDialog waits to be shown
constexpr UINT kMsgSettings = WM_APP + 22;      // present_post_settings(): Back + Start on the controller

constexpr UINT kMsgQuit = WM_APP + 23;          // present_post_quit_question(): the main menu's QUIT TO DESKTOP

LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == kMsgQuit) {
        static bool asking = false;  // (a second click arrives through the dialog's message loop)
        if (asking) return 0;
        asking = true;
        const int r = settings::show_message(h, "Quit to desktop?", 1, nullptr);
        asking = false;
        log(Log::Info, "main menu: quit to desktop %s", r == 1 ? "confirmed: exiting" : "not confirmed");
        if (r != 1) return 0;
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(0);
    }
    if (msg == kMsgSettings) {
        settings::show_dialog(h);
        return 0;
    }
    if (msg == kMsgSystemDialog) {  // (cell_sysutil.cpp: shows it over the picture and returns once answered / closed)
        system_dialog_on_window_thread(h);
        return 0;
    }
    if (msg == WM_KEYDOWN && w == VK_F12 && !(l & (1 << 30))) {  // F12 (not auto-repeat): capture the next frame
        rsx::capture_request();
        return 0;
    }
    if (((msg == WM_KEYDOWN && w == VK_F11) || (msg == WM_SYSKEYDOWN && w == VK_RETURN && (l & (1 << 29)))) && !(l & (1 << 30))) {
        toggle_fullscreen(h);
        return 0;
    }
    if (msg == WM_KEYDOWN && (w == VK_F5 || w == VK_F6 || w == VK_F7) && !(l & (1 << 30))) {  // the ray-traced features off / on again (A/B in play)
        static const char* names[3] = {"RFOM_RTAO", "RFOM_RTSHADOW", "RFOM_RTREFLECT"};
        const u32 bit = u32(w - VK_F5);
        const u32 now = g_rt_off.fetch_xor(1u << bit) ^ (1u << bit);
        log(Log::Info, "renderer: %s %s (F%u)", names[bit], (now >> bit & 1) ? "switched off" : "back on (if it was on at start)", 5 + bit);
        static const char* labels[3] = {"RT AO", "RT SHADOWS", "RT WATER"};
        const char* env = std::getenv(names[bit]);
        const bool started = env && *env && std::atof(env) > 0.0;  // (a feature off at start stays off)
        show_label(std::string(labels[bit]) + ((now >> bit & 1) || !started ? ": OFF" : ": ON"));
        return 0;
    }
    // F10: the settings window (settings.cpp; owner, 2026-11-03). F10 is a system key: it arrives as
    // WM_SYSKEYDOWN, and Windows' menu-bar activation (beep, lost keyboard focus) is kept out.
    if ((msg == WM_SYSKEYDOWN || msg == WM_KEYDOWN) && w == VK_F10) {
        if (!(l & (1 << 30))) settings::show_dialog(h);
        return 0;
    }
    if (msg == WM_KEYDOWN && w == VK_F1) {  // F1: the control map
        if (!(l & (1 << 30))) settings::show_controls(h);
        return 0;
    }
    if (msg == WM_KEYDOWN && w == VK_F2 && !(l & (1 << 30))) {  // F2 (not auto-repeat): detach / attach the mouse
        const bool d = !g_mouse_detached.load();
        g_mouse_detached.store(d);
        log(Log::Info, "pad: mouse %s (F2)", d ? "detached: cursor free, no mouse look / buttons" : "attached: mouse look on");
        return 0;
    }
    if (msg == WM_SETCURSOR && LOWORD(l) == HTCLIENT) {  // no mouse pointer over the game (owner request)
        if (g_mouse_detached.load()) return DefWindowProcW(h, msg, w, l);  // F2: the arrow is back
        SetCursor(nullptr);
        return TRUE;
    }
    if (msg == WM_MOUSEWHEEL) {
        const int d = GET_WHEEL_DELTA_WPARAM(w);
        g_mouse_wheel.fetch_add(d > 0 ? 1 : d < 0 ? -1 : 0);
        return 0;
    }
    if (msg == WM_INPUT) {  // relative mouse counts without the pointer acceleration
        RAWINPUT ri;
        UINT size = sizeof ri;
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != UINT(-1) &&
            ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
            g_mouse_raw_x.fetch_add(ri.data.mouse.lLastX);
            g_mouse_raw_y.fetch_add(ri.data.mouse.lLastY);
        }
        return DefWindowProcW(h, msg, w, l);
    }
    if (msg == WM_CLOSE && g_live_window.load()) {
        log(Log::Info, "display: window closed by the user: hidden (live control)");
        g_window_req = 2;
        return 0;
    }
    if (msg == WM_CLOSE) {
        log(Log::Info, "window closed: exiting");
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(0);
    }
    return DefWindowProcW(h, msg, w, l);
}

// Creates the window on its own thread and returns once it exists.
bool create_window(u32 w, u32 h) {
    std::mutex wm;
    std::condition_variable wcv;
    bool done = false;
    std::thread([&, w, h] {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = wndproc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = L"rfom";
        RegisterClassExW(&wc);
        // Per-monitor DPI aware (before the window exists): otherwise Windows takes the window for
        // 96 DPI and bitmap-stretches it (150 % on the owner's 3840x2160 monitor: a 4K image was
        // squeezed to 1280x720 and blown up again to 1920x1080). Sizes below are real pixels.
        using SetAwareness = BOOL(WINAPI*)(HANDLE);
        if (auto f = reinterpret_cast<SetAwareness>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext")))
            f(reinterpret_cast<HANDLE>(-4));  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
        using GetDpi = UINT(WINAPI*)();
        auto dpi_fn = reinterpret_cast<GetDpi>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForSystem"));
        const double dpi_scale = dpi_fn ? std::max(1.0, dpi_fn() / 96.0) : 1.0;
        // The window opens at the game's size times the display scaling (the size it had before
        // DPI awareness); with RFOM_RES_SCALE > 1 as large as the rendered image, shrunk (16:9
        // kept) to fit the work area of the primary monitor.
        LONG cw = LONG(w * dpi_scale), ch = LONG(h * dpi_scale);
        int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
        if (const u32 n = rsx::gpu::res_scale(); n > 1) {
            RECT work{}, frame{0, 0, 0, 0};
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
            AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
            const double room_w = double(work.right - work.left) - (frame.right - frame.left);
            const double room_h = double(work.bottom - work.top) - (frame.bottom - frame.top);
            const double f = std::min({double(n), room_w / w, room_h / h});
            if (f > dpi_scale) {
                cw = LONG(w * f);
                ch = LONG(h * f);
                x = work.left;  // top left of the work area: the whole window on screen
                y = work.top;
            }
        }
        RECT r{0, 0, cw, ch};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        HWND hwnd = CreateWindowExW(0, L"rfom", L"Dead Space Extraction", WS_OVERLAPPEDWINDOW, x, y,
                                    r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        if (hwnd) {
            log(Log::Info, "display: window %ldx%ld (display scaling %.0f %%; F11 / Alt+Enter: fullscreen)", cw, ch, dpi_scale * 100.0);
            ShowWindow(hwnd, SW_SHOWNORMAL);
            // RFOM_FULLSCREEN=1: start in borderless fullscreen
            if (const char* fs = std::getenv("RFOM_FULLSCREEN"); fs && *fs == '1') toggle_fullscreen(hwnd);
            const RAWINPUTDEVICE mouse{0x01, 0x02, 0, hwnd};  // generic desktop / mouse, while focused
            g_mouse_raw = RegisterRawInputDevices(&mouse, 1, sizeof mouse) != FALSE;
        }
        {
            std::lock_guard<std::mutex> lk(wm);
            p.hwnd = hwnd;
            done = true;
        }
        wcv.notify_all();
        if (!hwnd) return;
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }).detach();
    std::unique_lock<std::mutex> lk(wm);
    wcv.wait(lk, [&] { return done; });
    return p.hwnd != nullptr;
}

void wait_fence(u64 v) {
    if (p.fence->GetCompletedValue() >= v) return;
    p.fence->SetEventOnCompletion(v, p.fence_event);
    WaitForSingleObject(p.fence_event, INFINITE);
}

ID3D12Resource* make_buffer(D3D12_HEAP_TYPE type, u64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{type};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr;
    p.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
    return r;
}

bool fail(const char* what, HRESULT hr) {
    log(Log::Error, "display: %s failed (HRESULT %08lX); continuing without a window", what, (unsigned long)hr);
    return false;
}

// --- HDR output (RFOM_HDR=1) -------------------------------------------------------------------
// The game's final image is SDR (8-bit, sRGB-like). On an HDR display (Windows HDR on) it is
// shown through an scRGB swap chain (R16G16B16A16_FLOAT, linear Rec.709, 1.0 = 80 nits):
// linearised, kept as is up to a knee (RFOM_HDR_KNEE, linear luminance, 0.6) at the paper white
// (RFOM_HDR_PAPER nits, 200) and expanded smoothly above it so that full white reaches the peak
// (RFOM_HDR_PEAK nits; default the display's reported maximum, at most 1000). Hue is kept (the
// colour is scaled by the luminance gain). Fire, sky, lamps, muzzle flashes and bloom get the
// display's highlight range; the HUD's pure white gets it too (lower the peak if it is too bright).
const char* kHdrVs = "float4 main(uint id : SV_VertexID) : SV_Position\n"
                     "{ return float4(id == 1u ? 3.0 : -1.0, id == 2u ? -3.0 : 1.0, 0.0, 1.0); }\n";
const char* kHdrPs = R"(Texture2D<float4> src : register(t0);
cbuffer Hdr : register(b0) { float paper; float peak_ratio; float knee; float scene; };
float3 to_linear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float4 main(float4 pos : SV_Position) : SV_Target
{
    if (scene > 0.0) {
        // RFOM_HDR_SCENE: the frame holds the game's own values above white. Up to white: as in SDR, at the paper
        // white. Above: the light the game computed, rolled off towards the peak (slope 1 at white, hue kept).
        float3 c = to_linear(clamp(src.Load(int3(pos.xy, 0)).rgb, 0.0, 16.0));
        float m = max(c.r, max(c.g, c.b)), room = peak_ratio - 1.0;
        float to = m <= 1.0 || room <= 0.0 ? min(m, 1.0) : 1.0 + room * (1.0 - exp(-(m - 1.0) / room));
        return float4(c * (m > 1e-6 ? to / m : 1.0) * paper, 1.0);
    }
    float3 lin = to_linear(saturate(src.Load(int3(pos.xy, 0)).rgb));
    float l = dot(lin, float3(0.2126, 0.7152, 0.0722));
    float t = saturate((l - knee) / (1.0 - knee));
    float y = l + (peak_ratio - 1.0) * t * t * l;   // = l below the knee, = peak_ratio at l = 1, smooth
    float3 o = lin * (l > 1e-6 ? y / l : 1.0);
    return float4(o * paper, 1.0);
}
)";

float env_float(const char* name, float def, float lo, float hi) {
    const char* e = std::getenv(name);
    if (!e || !*e) return def;
    const float v = float(std::atof(e));
    return v >= lo && v <= hi ? v : def;
}

bool init_hdr_pipeline() {
    std::vector<u8> vs, ps;
    std::string err;
    if (!rsx::compile_hlsl(kHdrVs, "main", "vs_5_1", vs, err) || !rsx::compile_hlsl(kHdrPs, "main", "ps_5_1", ps, err)) {
        log(Log::Error, "display: HDR shaders: %s", err.c_str());
        return false;
    }
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 4};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &range};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob *blob = nullptr, *rerr = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &rerr)) ||
        FAILED(p.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&p.hdr_root)))) {
        log(Log::Error, "display: HDR root signature failed");
        if (blob) blob->Release();
        if (rerr) rerr->Release();
        return false;
    }
    blob->Release();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = p.hdr_root;
    pd.VS = {vs.data(), vs.size()};
    pd.PS = {ps.data(), ps.size()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = ~0u;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    pd.SampleDesc.Count = 1;
    if (FAILED(p.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&p.hdr_pso)))) { log(Log::Error, "display: HDR pipeline failed"); return false; }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kFrames, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC sd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kFrames, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(p.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&p.hdr_rtv))) || FAILED(p.device->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&p.hdr_srv)))) {
        log(Log::Error, "display: HDR descriptor heaps failed");
        return false;
    }
    p.rtv_inc = p.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    p.srv_inc = p.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = p.width;
    td.Height = p.height;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    if (FAILED(p.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&p.staging)))) {
        log(Log::Error, "display: HDR staging texture failed");
        return false;
    }
    p.staging_state = D3D12_RESOURCE_STATE_COPY_DEST;
    return true;
}

// Switches the swap chain to scRGB when Windows HDR is on for the window's display; false keeps
// the SDR swap chain.
bool init_hdr() {
    p.hdr_paper = env_float("RFOM_HDR_PAPER", 200.0f, 80.0f, 1000.0f);
    p.hdr_knee = env_float("RFOM_HDR_KNEE", 0.6f, 0.05f, 0.95f);
    IDXGIOutput* out = nullptr;
    IDXGIOutput6* out6 = nullptr;
    DXGI_OUTPUT_DESC1 od{};
    bool active = false;
    if (SUCCEEDED(p.swap->GetContainingOutput(&out)) && SUCCEEDED(out->QueryInterface(IID_PPV_ARGS(&out6))) && SUCCEEDED(out6->GetDesc1(&od)))
        active = od.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    release(out6);
    release(out);
    const float reported = od.MaxLuminance > 100.0f ? od.MaxLuminance : 1000.0f;
    p.hdr_peak = env_float("RFOM_HDR_PEAK", std::min(reported, 1000.0f), p.hdr_paper, 10000.0f);
    if (!active) {
        log(Log::Warn, "display: RFOM_HDR: Windows HDR is off for this display (turn it on in Settings > Display); staying SDR");
        return false;
    }
    if (FAILED(p.swap->ResizeBuffers(kFrames, p.width, p.height, DXGI_FORMAT_R16G16B16A16_FLOAT, p.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0))) {
        log(Log::Warn, "display: RFOM_HDR: float swap chain not available; staying SDR");
        return false;
    }
    UINT support = 0;
    if (FAILED(p.swap->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &support)) ||
        !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) || FAILED(p.swap->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709))) {
        log(Log::Warn, "display: RFOM_HDR: scRGB colour space not supported; staying SDR");
        p.swap->ResizeBuffers(kFrames, p.width, p.height, DXGI_FORMAT_B8G8R8A8_UNORM, p.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
        return false;
    }
    if (!init_hdr_pipeline()) {
        p.swap->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        p.swap->ResizeBuffers(kFrames, p.width, p.height, DXGI_FORMAT_B8G8R8A8_UNORM, p.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
        return false;
    }
    log(Log::Info, "display: HDR on (scRGB): paper white %.0f nits, peak %.0f nits (display reports %.0f), knee %.2f", p.hdr_paper, p.hdr_peak,
        od.MaxLuminance, p.hdr_knee);
    return true;
}

// Draws `src` (B8G8R8A8, shader-resource state) into back buffer `bi` through the HDR pass; the
// back buffer goes PRESENT -> RENDER_TARGET -> PRESENT. Slot `s` holds the SRV.
void hdr_draw(ID3D12Resource* src, u32 bi, u32 s) {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = p.hdr_rtv->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += size_t(bi) * p.rtv_inc;
    p.device->CreateRenderTargetView(p.back[bi], nullptr, rtv);
    D3D12_CPU_DESCRIPTOR_HANDLE srv = p.hdr_srv->GetCPUDescriptorHandleForHeapStart();
    srv.ptr += size_t(s) * p.srv_inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    const bool scene = src->GetDesc().Format == DXGI_FORMAT_R16G16B16A16_FLOAT;  // (RFOM_HDR_SCENE)
    sd.Format = scene ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    p.device->CreateShaderResourceView(src, &sd, srv);
    D3D12_GPU_DESCRIPTOR_HANDLE gsrv = p.hdr_srv->GetGPUDescriptorHandleForHeapStart();
    gsrv.ptr += u64(s) * p.srv_inc;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = p.back[bi];
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    p.list->ResourceBarrier(1, &b);
    ID3D12DescriptorHeap* heaps[] = {p.hdr_srv};
    p.list->SetDescriptorHeaps(1, heaps);
    p.list->SetGraphicsRootSignature(p.hdr_root);
    const float k[4] = {p.hdr_paper / 80.0f, p.hdr_peak / p.hdr_paper, p.hdr_knee, scene ? 1.0f : 0.0f};
    p.list->SetGraphicsRoot32BitConstants(0, 4, k, 0);
    p.list->SetGraphicsRootDescriptorTable(1, gsrv);
    p.list->SetPipelineState(p.hdr_pso);
    D3D12_VIEWPORT vp{0, 0, float(p.width), float(p.height), 0, 1};
    D3D12_RECT sc{0, 0, LONG(p.width), LONG(p.height)};
    p.list->RSSetViewports(1, &vp);
    p.list->RSSetScissorRects(1, &sc);
    p.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    p.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    p.list->DrawInstanced(3, 1, 0, 0);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    p.list->ResourceBarrier(1, &b);
}

// V-sync is read per frame (PC SETTINGS switches it live)
HRESULT present_swap() {
    const bool vsync = pc_vsync();
    return p.swap->Present(vsync ? 1 : 0, p.tearing && !vsync ? DXGI_PRESENT_ALLOW_TEARING : 0);
}

bool init_d3d(u32 w, u32 h) {
    HRESULT hr;
    // The renderer's device and queue: presented surfaces never leave the GPU.
    rsx::gpu::Context* g = rsx::gpu::get();
    if (!g) return fail("Direct3D 12 device", E_FAIL);
    p.factory = g->factory;
    p.device = g->device;
    p.queue = g->queue;
    BOOL allow_tearing = FALSE;
    p.factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow_tearing, sizeof allow_tearing);
    // RFOM_VSYNC=1 (or PC SETTINGS > V-SYNC, live: present_swap): present at vblank (no tearing).
    // Default: tearing allowed, so a frame presented mid-scan shows its lower part under the
    // previous one (with the wrong-camera frames of level 3-2 that was a dark band at the bottom of
    // the screen, owner 2026-10-25). The swap chain allows tearing whenever the system does, so
    // V-sync can be switched either way while running.
    p.tearing = allow_tearing != FALSE;
    if (pc_vsync()) log(Log::Info, "display: vsync on");
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = w;
    sd.Height = h;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kFrames;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sd.Flags = p.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    IDXGISwapChain1* sc1 = nullptr;
    if (FAILED(hr = p.factory->CreateSwapChainForHwnd(p.queue, p.hwnd, &sd, nullptr, nullptr, &sc1))) return fail("CreateSwapChainForHwnd", hr);
    p.factory->MakeWindowAssociation(p.hwnd, DXGI_MWA_NO_ALT_ENTER);
    sc1->QueryInterface(IID_PPV_ARGS(&p.swap));
    sc1->Release();
    p.width = w;
    p.height = h;
    if (const char* e = std::getenv("RFOM_HDR"); e && *e == '1') p.hdr = init_hdr();
    p.upload_pitch = (w * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    for (u32 i = 0; i < kFrames; i++) {
        if (FAILED(hr = p.swap->GetBuffer(i, IID_PPV_ARGS(&p.back[i])))) return fail("GetBuffer", hr);
        if (FAILED(hr = p.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&p.alloc[i])))) return fail("CreateCommandAllocator", hr);
        p.upload[i] = make_buffer(D3D12_HEAP_TYPE_UPLOAD, u64(p.upload_pitch) * h, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!p.upload[i]) return fail("upload buffer", E_OUTOFMEMORY);
        D3D12_RANGE none{0, 0};
        p.upload[i]->Map(0, &none, reinterpret_cast<void**>(&p.upload_ptr[i]));
    }
    p.readback = make_buffer(D3D12_HEAP_TYPE_READBACK, u64(p.upload_pitch) * h, D3D12_RESOURCE_STATE_COPY_DEST);
    if (FAILED(hr = p.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, p.alloc[0], nullptr, IID_PPV_ARGS(&p.list)))) return fail("CreateCommandList", hr);
    p.list->Close();
    if (FAILED(hr = p.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p.fence)))) return fail("CreateFence", hr);
    p.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    p.width = w;
    p.height = h;
    return true;
}

void barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    p.list->ResourceBarrier(1, &b);
}

} // namespace

bool present_init(u32 width, u32 height) {
    std::lock_guard<std::mutex> lk(p.m);
    if (p.ready) return true;
    const char* hl = std::getenv("RFOM_HEADLESS");
    if (launch_options().headless || (hl && *hl == '1')) {
        log(Log::Info, "display: headless (no window)");
        return false;
    }
    if (!create_window(width, height)) { log(Log::Error, "display: could not create the window; continuing without one"); return false; }
    // RFOM_RES_SCALE: the swap chain holds the rendered surfaces' full resolution; DXGI stretches
    // it to the window (DXGI_SCALING_STRETCH), which keeps the game's size until resized.
    const u32 n = rsx::gpu::res_scale();
    p.ready = init_d3d(width * n, height * n);
    if (p.ready) log(Log::Info, "display: %ux%u swap chain%s", width * n, height * n, p.tearing ? " (tearing allowed)" : "");
    return p.ready;
}

void present_window_request(bool show) {
    g_window_req = show ? 1 : 2;
}

bool present_live_window_shown() { return g_live_window.load() && p.hwnd && !p.hidden.load(); }
// A system dialog of the game is waiting (cell_sysutil.cpp): asks the window thread to show it. False without
// a visible window (headless runs: the caller answers the dialog itself).
bool present_post_system_dialog() {
    if (!p.hwnd || p.hidden.load() || !IsWindowVisible(p.hwnd)) return false;
    return PostMessageW(p.hwnd, kMsgSystemDialog, 0, 0) != 0;
}

bool present_post_quit_question() {
    if (!p.hwnd || p.hidden.load() || !IsWindowVisible(p.hwnd)) return false;
    return PostMessageW(p.hwnd, kMsgQuit, 0, 0) != 0;
}

void present_post_settings() {
    if (p.hwnd && !p.hidden.load() && IsWindowVisible(p.hwnd)) PostMessageW(p.hwnd, kMsgSettings, 0, 0);
}

void present_window_poll(u32 width, u32 height) {
    const int r = g_window_req.exchange(0);
    if (!r) return;
    if (r == 1) {
        if (!width || !height) {  // (no display buffer yet: on a later flip)
            g_window_req = 1;
            return;
        }
        if (!p.hwnd) {
            g_live_window = true;
            if (!create_window(width, height)) {
                g_live_window = false;
                log(Log::Warn, "display: live control: could not create the window");
                return;
            }
        }
        {
            std::lock_guard<std::mutex> lk(p.m);
            if (!p.ready) {
                const u32 n = rsx::gpu::res_scale();
                p.ready = init_d3d(width * n, height * n);
                if (!p.ready) log(Log::Warn, "display: live control: no swap chain");
            }
            p.hidden = false;
        }
        ShowWindow(p.hwnd, SW_SHOWNORMAL);
        // (a background process may not take the foreground: on top once, then a click on it gives it the keyboard)
        SetWindowPos(p.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetWindowPos(p.hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(p.hwnd);
        log(Log::Info, "display: window shown (live control)");
    } else if (p.hwnd) {
        {
            std::lock_guard<std::mutex> lk(p.m);
            p.hidden = true;
        }
        ShowWindow(p.hwnd, SW_HIDE);
        log(Log::Info, "display: window hidden (live control)");
    }
}

// present_frame (n = RFOM_RES_SCALE: guest memory pixels -> n x n swap chain pixels), and the
// precompile screen (bgra: little-endian B8G8R8A8 at the swap chain's own size, n = 1). p.m held.
static void present_pixels(const u8* src, u32 src_pitch, u32 width, u32 height, u32 n, bool bgra, std::vector<u32>* readback) {
    if (!p.ready || p.hidden) return;
    if (width * n != p.width || height * n != p.height) {
        static bool warned = false;
        if (!warned) { warned = true; log(Log::Warn, "display: display buffer %ux%u differs from the %ux%u swap chain (cropped)", width, height, p.width / n, p.height / n); }
    }
    u32 w = std::min(width * n, p.width), h = std::min(height * n, p.height);
    u32 s = p.slot;
    wait_fence(p.slot_fence[s]);
    // Big-endian X8R8G8B8 -> B8G8R8A8: reversing the bytes of each pixel; alpha forced opaque.
    for (u32 y = 0; y < h; y++) {
        const u8* in = src + size_t(y / n) * src_pitch;
        u32* out = reinterpret_cast<u32*>(p.upload_ptr[s] + size_t(y) * p.upload_pitch);
        if (bgra) {
            for (u32 x = 0; x < w; x++) out[x] = (u32(in[4 * x]) | u32(in[4 * x + 1]) << 8 | u32(in[4 * x + 2]) << 16) | 0xFF000000u;
        } else if (n == 1) {
            for (u32 x = 0; x < w; x++) out[x] = read_be32(in + 4 * x) | 0xFF000000u;
        } else {
            for (u32 x = 0; x < w; x++) out[x] = read_be32(in + 4 * (x / n)) | 0xFF000000u;
        }
    }
    u32 bi = p.swap->GetCurrentBackBufferIndex();
    p.alloc[s]->Reset();
    p.list->Reset(p.alloc[s], nullptr);
    if (p.hdr) {
        // HDR: the 8-bit frame goes into the staging texture, then through the HDR pass
        if (p.staging_state != D3D12_RESOURCE_STATE_COPY_DEST) barrier(p.staging, p.staging_state, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{p.staging, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION from{p.upload[s], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        from.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, w, h, 1, p.upload_pitch};
        D3D12_BOX box{0, 0, 0, w, h, 1};
        p.list->CopyTextureRegion(&dst, 0, 0, 0, &from, &box);
        if (readback) {
            barrier(p.staging, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION rb{p.readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            rb.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, p.width, p.height, 1, p.upload_pitch};
            D3D12_TEXTURE_COPY_LOCATION srcst{p.staging, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            p.list->CopyTextureRegion(&rb, 0, 0, 0, &srcst, nullptr);
            barrier(p.staging, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        } else {
            barrier(p.staging, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        p.staging_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        hdr_draw(p.staging, bi, s);
    } else {
    barrier(p.back[bi], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{p.back[bi], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION from{p.upload[s], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    from.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, w, h, 1, p.upload_pitch};
    D3D12_BOX box{0, 0, 0, w, h, 1};
    p.list->CopyTextureRegion(&dst, 0, 0, 0, &from, &box);
    if (readback) {
        barrier(p.back[bi], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION rb{p.readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        rb.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, p.width, p.height, 1, p.upload_pitch};
        D3D12_TEXTURE_COPY_LOCATION srcbb{p.back[bi], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        p.list->CopyTextureRegion(&rb, 0, 0, 0, &srcbb, nullptr);
        barrier(p.back[bi], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    } else {
        barrier(p.back[bi], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    }
    }
    p.list->Close();
    ID3D12CommandList* lists[] = {p.list};
    p.queue->ExecuteCommandLists(1, lists);
    HRESULT hr = present_swap();
    if (FAILED(hr)) {
        log(Log::Error, "display: Present failed (HRESULT %08lX, device removed reason %08lX); display stopped", (unsigned long)hr,
            (unsigned long)p.device->GetDeviceRemovedReason());
        rsx::gpu::log_device_removed();
        p.ready = false;
        return;
    }
    p.queue->Signal(p.fence, ++p.fence_value);
    p.slot_fence[s] = p.fence_value;
    p.slot = (s + 1) % kFrames;
    p.frames++;
    if (readback) {
        wait_fence(p.fence_value);
        readback->assign(size_t(p.width) * p.height, 0);
        u8* mapped = nullptr;
        D3D12_RANGE all{0, size_t(p.upload_pitch) * p.height};
        p.readback->Map(0, &all, reinterpret_cast<void**>(&mapped));
        for (u32 y = 0; y < p.height; y++) std::memcpy(&(*readback)[size_t(y) * p.width], mapped + size_t(y) * p.upload_pitch, p.width * 4);
        D3D12_RANGE none{0, 0};
        p.readback->Unmap(0, &none);
    }
}

void present_frame(const u8* src, u32 src_pitch, u32 width, u32 height, std::vector<u32>* readback) {
    std::lock_guard<std::mutex> lk(p.m);
    present_pixels(src, src_pitch, width, height, rsx::gpu::res_scale(), false, readback);
}

// --- The startup precompile's screen --------------------------------------------------------------
// Taken over from the earlier titles and restyled for Dead Space Extraction (2026-11-12): the key art and the
// emblem of the user's own copy (PS3_GAME\PIC1.PNG, ICON0.PNG), "PREPARING SHADERS" in letter-spaced
// Bahnschrift capitals between two tapered cyan rules ending in segment marks (the RIG's look), a cyan bar
// on a dark teal track, the count, the share and the time left; drawn with GDI at the swap chain's size
// (sharp at any RFOM_RES_SCALE). The art is read from <user>\art (the setup copies it there from the disc),
// else from the game folder's PS3_GAME; nothing of it is in the repository or the package. Without it the
// same screen on a dark background.
namespace screen {

struct Image { u32 w = 0, h = 0; std::vector<u32> px; };  // B8G8R8A8, premultiplied alpha

bool load_png(const std::filesystem::path& path, Image& out) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return false;
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // (RPC_E_CHANGED_MODE: already set up, fine)
    IWICImagingFactory* f = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
              SUCCEEDED(f->CreateDecoderFromFilename(path.wstring().c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
              SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(f->CreateFormatConverter(&conv)) &&
              SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom));
    UINT w = 0, h = 0;
    if (ok) ok = SUCCEEDED(conv->GetSize(&w, &h)) && w && h && w <= 8192 && h <= 8192;
    if (ok) {
        out.w = w;
        out.h = h;
        out.px.resize(size_t(w) * h);
        ok = SUCCEEDED(conv->CopyPixels(nullptr, w * 4, UINT(out.px.size() * 4), reinterpret_cast<BYTE*>(out.px.data())));
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    if (f) f->Release();
    if (co == S_OK || co == S_FALSE) CoUninitialize();
    return ok;
}

// The disc's art: <user>\art\<name> (copied by the setup), else <game folder>\PS3_GAME\<name> (development runs).
Image load_art(const char* name, const std::string& user_root, const std::string& game_root, const std::string& elf_path) {
    Image im;
    std::vector<std::filesystem::path> at{std::filesystem::path(user_root) / "art" / name};
    if (!game_root.empty()) at.push_back(std::filesystem::path(game_root) / "PS3_GAME" / name);
    if (!elf_path.empty()) at.push_back(std::filesystem::path(elf_path).parent_path().parent_path() / name);  // (PS3_GAME\USRDIR\EBOOT.elf)
    for (const auto& p : at)
        if (load_png(p, im)) break;
    return im;
}

// Resampled to ow x oh: a box average when shrinking (the emblem, 320 wide, at ~100 px), bilinear when growing.
Image resample(const Image& s, u32 ow, u32 oh) {
    Image o;
    o.w = ow;
    o.h = oh;
    o.px.resize(size_t(ow) * oh);
    if (!s.w || !ow || !oh) return o;
    const double sx = double(s.w) / ow, sy = double(s.h) / oh;
    auto ch = [](u32 p, int k) { return double((p >> (8 * k)) & 0xFF); };
    for (u32 y = 0; y < oh; y++)
        for (u32 x = 0; x < ow; x++) {
            double acc[4] = {0, 0, 0, 0}, wsum = 0;
            if (sx > 1.0 || sy > 1.0) {
                const u32 x0 = u32(x * sx), x1 = std::max(x0 + 1, std::min(s.w, u32((x + 1) * sx)));
                const u32 y0 = u32(y * sy), y1 = std::max(y0 + 1, std::min(s.h, u32((y + 1) * sy)));
                for (u32 yy = y0; yy < y1; yy++)
                    for (u32 xx = x0; xx < x1; xx++) {
                        const u32 p = s.px[size_t(yy) * s.w + xx];
                        for (int k = 0; k < 4; k++) acc[k] += ch(p, k);
                        wsum += 1;
                    }
            } else {
                const double fx = std::clamp((x + 0.5) * sx - 0.5, 0.0, double(s.w - 1)), fy = std::clamp((y + 0.5) * sy - 0.5, 0.0, double(s.h - 1));
                const u32 x0 = u32(fx), y0 = u32(fy), x1 = std::min(s.w - 1, x0 + 1), y1 = std::min(s.h - 1, y0 + 1);
                const double ax = fx - x0, ay = fy - y0;
                const std::pair<u32, double> taps[4] = {{y0 * s.w + x0, (1 - ax) * (1 - ay)}, {y0 * s.w + x1, ax * (1 - ay)},
                                                        {y1 * s.w + x0, (1 - ax) * ay}, {y1 * s.w + x1, ax * ay}};
                for (auto [i, wt] : taps)
                    for (int k = 0; k < 4; k++) acc[k] += ch(s.px[i], k) * wt;
                wsum = 1;
            }
            u32 v = 0;
            for (int k = 0; k < 4; k++) v |= u32(std::clamp(acc[k] / wsum + 0.5, 0.0, 255.0)) << (8 * k);
            o.px[size_t(y) * ow + x] = v;
        }
    return o;
}

struct Cache {
    bool loaded = false;
    Image art, logo;          // as on the disc
    u32 w = 0, h = 0;         // the composed background's size
    std::vector<u32> bg;      // key art (cover-fit, darkened towards the text) + emblem
    Image logo_scaled;
    int logo_x = 0, logo_y = 0;
};
Cache g_cache;

double smooth(double a, double b, double t) { t = std::clamp((t - a) / (b - a), 0.0, 1.0); return t * t * (3 - 2 * t); }

void compose(Cache& c, u32 W, u32 H) {
    c.w = W;
    c.h = H;
    c.bg.assign(size_t(W) * H, 0xFF0A0908u);
    if (c.art.w) {
        const double s = std::max(double(W) / c.art.w, double(H) / c.art.h);  // cover
        const u32 cw = std::max(W, u32(c.art.w * s + 0.5)), chh = std::max(H, u32(c.art.h * s + 0.5));
        const Image big = resample(c.art, cw, chh);
        const u32 ox = (cw - W) / 2, oy = (chh - H) / 2;
        for (u32 y = 0; y < H; y++) {
            // dim above, dark behind the text block (from 52 % of the height down)
            const double row = 0.60 - 0.50 * smooth(0.50, 0.80, double(y) / H);
            for (u32 x = 0; x < W; x++) {
                const double dx = (double(x) / W - 0.5) * 2.0, f = row * (1.0 - 0.30 * dx * dx);
                const u32 p = big.px[size_t(y + oy) * cw + x + ox];
                u32 v = 0xFF000000u;
                for (int k = 0; k < 3; k++) v |= u32(((p >> (8 * k)) & 0xFF) * f) << (8 * k);
                c.bg[size_t(y) * W + x] = v;
            }
        }
    }
    if (c.logo.w) {  // the emblem top left (premultiplied alpha over the background)
        // (R3's ICON0 is the RESISTANCE 3 wordmark: larger than R2's emblem, and no title text beside it)
        const u32 lh = std::max(16u, H / 6), lw = std::max(16u, u32(u64(c.logo.w) * lh / c.logo.h));
        c.logo_scaled = resample(c.logo, lw, lh);
        c.logo_x = int(H / 22);
        c.logo_y = int(H / 22);
        for (u32 y = 0; y < lh && c.logo_y + y < H; y++)
            for (u32 x = 0; x < lw && c.logo_x + x < W; x++) {
                const u32 s = c.logo_scaled.px[size_t(y) * lw + x], a = s >> 24;
                u32& d = c.bg[size_t(c.logo_y + y) * W + c.logo_x + x];
                u32 v = 0xFF000000u;
                for (int k = 0; k < 3; k++) v |= std::min(255u, ((s >> (8 * k)) & 0xFF) + ((d >> (8 * k)) & 0xFF) * (255 - a) / 255) << (8 * k);
                d = v;
            }
    } else {
        c.logo_scaled = {};
    }
}

std::wstring grouped(u32 v) {  // 12345 -> "12 345"
    std::wstring s = std::to_wstring(v);
    for (int i = int(s.size()) - 3; i > 0; i -= 3) s.insert(size_t(i), 1, L' ');
    return s;
}

// The screen at W x H as B8G8R8A8 (alpha 255). eta_s < 0: no time left shown.
void render(u32 W, u32 H, u32 done, u32 total, const char* phase, double eta_s, const std::string& user_root, const std::string& game_root,
            const std::string& elf_path, std::vector<u32>& out) {
    Cache& c = g_cache;
    if (!c.loaded) {
        c.loaded = true;
        c.art = load_art("PIC1.PNG", user_root, game_root, elf_path);
        c.logo = load_art("ICON0.PNG", user_root, game_root, elf_path);
        log(Log::Info, "precompile: screen art %s (key art %ux%u, emblem %ux%u)", c.art.w ? "from the disc" : "not found (plain screen)", c.art.w, c.art.h,
            c.logo.w, c.logo.h);
    }
    if (c.w != W || c.h != H) compose(c, W, H);
    out.assign(size_t(W) * H, 0);
    HDC dc = CreateCompatibleDC(nullptr);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), LONG(W), -LONG(H), 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bmp && bits) {
        HGDIOBJ old_bmp = SelectObject(dc, bmp);
        u32* px = static_cast<u32*>(bits);
        std::memcpy(px, c.bg.data(), c.bg.size() * 4);
        // the palette: the RIG's cyan on near-black (names from the earlier screen: cream = text, gold = accent)
        const COLORREF cream = RGB(222, 238, 242), muted = RGB(150, 180, 188), dim = RGB(96, 118, 126), gold = RGB(96, 214, 232),
                       deep_gold = RGB(36, 96, 108);
        auto put = [&](int x0, int y0, int x1, int y1, u32 bgr) {  // a rectangle of 0x00RRGGBB, straight into the DIB
            for (int y = std::max(0, y0); y < std::min(int(H), y1); y++)
                for (int x = std::max(0, x0); x < std::min(int(W), x1); x++) px[size_t(y) * W + x] = 0xFF000000u | bgr;
        };
        // the bar: a dark teal track in a deep-cyan frame, the done part cyan from deep to bright with a
        // lighter edge on top
        const int bw = int(W) * 44 / 100, bh = std::max(6, int(H) / 88), bx = (int(W) - bw) / 2, by = int(H) * 81 / 100;
        const int fr = std::max(1, int(H) / 720);
        put(bx - fr, by - fr, bx + bw + fr, by + bh + fr, 0x24606C);
        put(bx, by, bx + bw, by + bh, 0x0A1E24);
        const int fw = total ? int(s64(bw) * std::min(done, total) / total) : 0;
        for (int x = 0; x < fw; x++) {
            const double t = bw > 1 ? double(x) / (bw - 1) : 1.0;
            const u32 r = u32(30 + 66 * t), g = u32(132 + 82 * t), b = u32(150 + 82 * t);
            put(bx + x, by, bx + x + 1, by + bh, r << 16 | g << 8 | b);
            put(bx + x, by, bx + x + 1, by + std::max(1, bh / 4), std::min(255u, r + 40) << 16 | std::min(255u, g + 40) << 8 | std::min(255u, b + 40));
        }
        auto font = [&](int px_h, int weight, const wchar_t* face) {
            return CreateFontW(-px_h, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                               DEFAULT_PITCH | FF_SWISS, face);
        };
        // Bahnschrift (Windows' own narrow sans, close to the game's interface type) in capitals
        HFONT title = font(int(H) / 20, FW_BOLD, L"Bahnschrift"), head = font(int(H) / 26, FW_SEMIBOLD, L"Bahnschrift"),
              body = font(int(H) / 42, FW_NORMAL, L"Bahnschrift"), note = font(int(H) / 56, FW_NORMAL, L"Bahnschrift");
        SetBkMode(dc, TRANSPARENT);
        auto extent = [&](HFONT f, const std::wstring& s) {
            HGDIOBJ old = SelectObject(dc, f);
            SIZE e{};
            GetTextExtentPoint32W(dc, s.c_str(), int(s.size()), &e);
            SelectObject(dc, old);
            return e;
        };
        auto text = [&](HFONT f, int x, int y, COLORREF col, const std::wstring& s, UINT align) {  // align: TA_LEFT / TA_CENTER / TA_RIGHT
            HGDIOBJ old = SelectObject(dc, f);
            SetTextAlign(dc, align | TA_TOP);
            SetTextColor(dc, RGB(0, 0, 0));  // (a soft shadow keeps it readable over bright art)
            TextOutW(dc, x + std::max(1, int(H) / 540), y + std::max(1, int(H) / 540), s.c_str(), int(s.size()));
            SetTextColor(dc, col);
            TextOutW(dc, x, y, s.c_str(), int(s.size()));
            SelectObject(dc, old);
        };
        auto poly = [&](const POINT* pt, int n, COLORREF col) {
            HBRUSH b = CreateSolidBrush(col);
            HPEN pen = CreatePen(PS_SOLID, 1, col);
            HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, pen);
            SetPolyFillMode(dc, WINDING);
            Polygon(dc, pt, n);
            SelectObject(dc, ob);
            SelectObject(dc, op);
            DeleteObject(b);
            DeleteObject(pen);
        };
        // a segment mark at a rule's outer end: three short bars of falling height, like the segments of the
        // RIG's health spine; `dir` points outwards (-1 left, +1 right)
        auto blade = [&](int cx, int cy, int r, int dir) {
            for (int k = 0; k < 3; k++) {
                const int x = cx + dir * k * r * 3 / 2, hh = std::max(1, r * (3 - k) / 2), hw = std::max(1, r / 2);
                const POINT pt[4] = {{LONG(x - hw), LONG(cy - hh)}, {LONG(x + hw), LONG(cy - hh)}, {LONG(x + hw), LONG(cy + hh)}, {LONG(x - hw), LONG(cy + hh)}};
                poly(pt, 4, k == 0 ? gold : deep_gold);
            }
        };
        // a rule that tapers from `from` (full thickness t) to `to` (one pixel), x only
        auto taper = [&](int from, int to, int cy, int t, COLORREF col) {
            const int len = std::abs(to - from);
            for (int i = 0; i < len; i++) {
                const int x = from + (to > from ? i : -i), th = std::max(1, int(t * (1.0 - double(i) / len) + 0.5));
                put(x, cy - th / 2, x + 1, cy - th / 2 + th, (GetRValue(col) << 16) | (GetGValue(col) << 8) | GetBValue(col));
            }
        };
        GdiFlush();  // (direct pixel writes above, GDI from here on)
        // top left: the game's own emblem (composed into the background), else its name
        if (!c.logo_scaled.w) text(title, int(H) / 22, int(H) / 14 - int(extent(title, L"R").cy) / 2, cream, L"DEAD SPACE EXTRACTION", TA_LEFT);
        // the heading, letter-spaced capitals, between two tapered cyan rules that end in segment marks
        const std::wstring heading = L"PREPARING SHADERS";
        SetTextCharacterExtra(dc, std::max(2, int(H) / 150));
        const SIZE he = extent(head, heading);
        const int hy = int(H) * 69 / 100, mid = hy + he.cy / 2;
        text(head, int(W) / 2 + std::max(1, int(H) / 300), hy, cream, heading, TA_CENTER);  // (half the spacing: centred)
        SetTextCharacterExtra(dc, 0);
        {
            const int gap = int(H) / 30, reach = bw / 2 + int(H) / 40, t = std::max(2, int(H) / 400), r = std::max(3, int(H) / 130);
            const int l0 = int(W) / 2 - he.cx / 2 - gap, r0 = int(W) / 2 + he.cx / 2 + gap;
            GdiFlush();
            taper(l0, int(W) / 2 - reach + r * 2, mid, t, deep_gold);
            taper(r0, int(W) / 2 + reach - r * 2, mid, t, deep_gold);
            blade(int(W) / 2 - reach, mid, r, -1);
            blade(int(W) / 2 + reach, mid, r, +1);
        }
        std::string ph = phase ? phase : "";
        text(body, int(W) / 2, int(H) * 76 / 100, muted, std::wstring(ph.begin(), ph.end()), TA_CENTER);
        // under the bar: the count left, the share and the time left right
        const int sy = by + bh + int(H) / 70;
        text(body, bx, sy, muted, grouped(std::min(done, total)) + L" of " + grouped(total), TA_LEFT);
        std::wstring right = std::to_wstring(total ? u32(u64(std::min(done, total)) * 100 / total) : 0u) + L" %";
        if (eta_s >= 0 && done < total) {
            wchar_t b[48];
            if (eta_s < 90) std::swprintf(b, 48, L"about %d s left", std::max(5, int(std::ceil(eta_s / 5.0)) * 5));
            else std::swprintf(b, 48, L"about %d min left", int(std::lround(eta_s / 60.0)));
            right += L"   \x00B7   ";
            right += b;
        }
        text(body, bx + bw, sy, muted, right, TA_RIGHT);
        text(note, int(W) / 2, int(H) * 91 / 100, dim, L"Only after an update or a driver change. Nothing compiles during play.", TA_CENTER);
        GdiFlush();
        for (size_t i = 0; i < out.size(); i++) out[i] = px[i] | 0xFF000000u;
        SelectObject(dc, old_bmp);
        DeleteObject(title);
        DeleteObject(head);
        DeleteObject(body);
        DeleteObject(note);
    }
    if (bmp) DeleteObject(bmp);
    DeleteDC(dc);
}

} // namespace screen

void precompile_screen(u32 done, u32 total, const char* phase) {
    // the time left from the rate so far (shown after 3 s and 2 % done; a new total starts it again)
    static auto t0 = std::chrono::steady_clock::now();
    static u32 total0 = ~0u, done0 = 0;
    const auto now = std::chrono::steady_clock::now();
    if (total != total0 || done < done0) { total0 = total; done0 = done; t0 = now; }
    const double el = std::chrono::duration<double>(now - t0).count();
    const double eta = el > 3.0 && total && done > done0 && (done - done0) * 50 >= total ? el / (done - done0) * (total - done) : -1.0;
    std::lock_guard<std::mutex> lk(p.m);
    if (!p.ready) return;
    static std::vector<u32> px;
    const LaunchOptions& o = launch_options();
    screen::render(p.width, p.height, done, total, phase, eta, o.user_root, o.game_root, o.elf_path, px);
    present_pixels(reinterpret_cast<const u8*>(px.data()), p.width * 4, p.width, p.height, 1, true, nullptr);
}

// --precompile-preview (launcher): the screen to a PNG without a window or GPU, for checking its look.
bool precompile_screen_preview(const std::string& png, u32 w, u32 h, u32 done, u32 total, double eta_s, const std::string& user_root,
                               const std::string& game_root, const std::string& elf_path) {
    std::vector<u32> px;
    screen::render(w, h, done, total, "Building pipeline states", eta_s, user_root, game_root, elf_path, px);
    rsx::write_png(png, px, w, h);
    return true;
}

// Draws the label text (white on a dark box, height ~1/28 of the frame) into label_buf. The
// buffer is only rewritten after the GPU is idle (a key press, not every frame).
bool render_label(const std::string& text, u32 frame_h) {
    const int px = std::max(16, int(frame_h / 28));
    HDC dc = CreateCompatibleDC(nullptr);
    HFONT font = CreateFontW(-px, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    HGDIOBJ old_font = SelectObject(dc, font);
    std::wstring w(text.begin(), text.end());
    SIZE ext{};
    GetTextExtentPoint32W(dc, w.c_str(), int(w.size()), &ext);
    const u32 pad = u32(px / 2), lw = u32(ext.cx) + 2 * pad, lh = u32(ext.cy) + pad;
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), LONG(lw), -LONG(lh), 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bmp && bits) {
        HGDIOBJ old_bmp = SelectObject(dc, bmp);
        RECT r{0, 0, LONG(lw), LONG(lh)};
        HBRUSH bg = CreateSolidBrush(RGB(16, 16, 16));
        FillRect(dc, &r, bg);
        DeleteObject(bg);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(240, 240, 240));
        TextOutW(dc, int(pad), int(pad / 2), w.c_str(), int(w.size()));
        GdiFlush();
        const u32 pitch = (lw * 4 + 255) & ~255u;
        wait_fence(p.fence_value);  // the old buffer may still be read
        if (!p.label_buf || pitch * lh > p.label_pitch * p.label_h) {
            if (p.label_buf) { p.label_buf->Unmap(0, nullptr); release(p.label_buf); p.label_ptr = nullptr; }
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            d.Width = u64(pitch) * lh;
            d.Height = d.DepthOrArraySize = d.MipLevels = 1;
            d.SampleDesc.Count = 1;
            d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(p.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&p.label_buf))))
                p.label_buf->Map(0, nullptr, reinterpret_cast<void**>(&p.label_ptr));
        }
        if (p.label_ptr) {
            for (u32 y = 0; y < lh; y++) {
                const u8* s = static_cast<const u8*>(bits) + size_t(y) * lw * 4;
                u8* d = p.label_ptr + size_t(y) * pitch;
                for (u32 x = 0; x < lw; x++) { d[4 * x] = s[4 * x]; d[4 * x + 1] = s[4 * x + 1]; d[4 * x + 2] = s[4 * x + 2]; d[4 * x + 3] = 255; }
            }
            p.label_w = lw;
            p.label_h = lh;
            p.label_pitch = pitch;
            ok = true;
        }
        SelectObject(dc, old_bmp);
        DeleteObject(bmp);
    }
    SelectObject(dc, old_font);
    DeleteObject(font);
    DeleteDC(dc);
    return ok;
}

// The label, while it lasts, into the frame about to be presented (its top-left corner).
void label_copy(ID3D12Resource* tex, D3D12_RESOURCE_STATES& state, u32 w, u32 h) {
    std::string text;
    {
        std::lock_guard<std::mutex> lk(p.label_m);
        if (p.label.empty() || std::chrono::steady_clock::now() >= p.label_until) return;
        text = p.label;
    }
    const D3D12_RESOURCE_DESC td = tex->GetDesc();
    if (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM && td.Format != DXGI_FORMAT_B8G8R8A8_TYPELESS) return;
    if (text != p.label_drawn || p.label_for_h != h) {
        if (!render_label(text, h)) return;
        p.label_drawn = text;
        p.label_for_h = h;
    }
    const u32 m = std::max(8u, h / 40);
    if (m + p.label_w > w || m + p.label_h > h) return;
    if (state != D3D12_RESOURCE_STATE_COPY_DEST) barrier(tex, state, D3D12_RESOURCE_STATE_COPY_DEST);
    state = D3D12_RESOURCE_STATE_COPY_DEST;
    D3D12_TEXTURE_COPY_LOCATION dst{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION src{p.label_buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, p.label_w, p.label_h, 1, p.label_pitch};
    p.list->CopyTextureRegion(&dst, m, m, 0, &src, nullptr);
}

bool hdr_scene_on() {
    static const int mode = [] {
        const char* e = std::getenv("RFOM_HDR_SCENE");
        return !e ? 0 : std::strcmp(e, "force") == 0 ? 2 : *e == '1' ? 1 : 0;
    }();
    return mode == 2 || (mode == 1 && p.hdr);
}

bool present_texture(ID3D12Resource* tex, D3D12_RESOURCE_STATES& state, u32 width, u32 height) {
    std::lock_guard<std::mutex> lk(p.m);
    if (!p.ready || p.hidden) return false;
    if (!p.hdr && tex->GetDesc().Format == DXGI_FORMAT_R16G16B16A16_FLOAT) return false;  // (no copy into an 8-bit swap chain)
    u32 w = std::min(width, p.width), h = std::min(height, p.height);
    u32 s = p.slot;
    wait_fence(p.slot_fence[s]);
    u32 bi = p.swap->GetCurrentBackBufferIndex();
    p.alloc[s]->Reset();
    p.list->Reset(p.alloc[s], nullptr);
    label_copy(tex, state, w, h);
    if (p.hdr) {
        if (state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) barrier(tex, state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        hdr_draw(tex, bi, s);
    } else {
        if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) barrier(tex, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier(p.back[bi], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{p.back[bi], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION src{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_BOX box{0, 0, 0, w, h, 1};
        p.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        barrier(p.back[bi], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    }
    p.list->Close();
    ID3D12CommandList* lists[] = {p.list};
    p.queue->ExecuteCommandLists(1, lists);
    HRESULT hr = present_swap();
    if (FAILED(hr)) {
        log(Log::Error, "display: Present failed (HRESULT %08lX, device removed reason %08lX); display stopped", (unsigned long)hr,
            (unsigned long)p.device->GetDeviceRemovedReason());
        rsx::gpu::log_device_removed();
        p.ready = false;
        return false;
    }
    p.queue->Signal(p.fence, ++p.fence_value);
    p.slot_fence[s] = p.fence_value;
    p.slot = (s + 1) % kFrames;
    p.frames++;
    return true;
}

#else
bool present_init(u32, u32) { log(Log::Info, "display: not available on this platform"); return false; }
void present_frame(const u8*, u32, u32, u32, std::vector<u32>*) {}
void precompile_screen(u32, u32, const char*) {}
bool precompile_screen_preview(const std::string&, u32, u32, u32, u32, double, const std::string&, const std::string&, const std::string&) { return false; }
void present_window_request(bool) {}
bool present_live_window_shown() { return false; }
void present_window_poll(u32, u32) {}
bool present_post_quit_question() { return false; }
void present_post_settings() {}
#endif

} // namespace rfom::hle

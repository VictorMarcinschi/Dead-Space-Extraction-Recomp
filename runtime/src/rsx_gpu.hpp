// The Direct3D 12 device shared by the renderer (rsx_d3d12.cpp) and the display
// (rsx_present_d3d12.cpp): one device and one direct queue, so rendered surfaces can be
// presented without leaving the GPU. Created on first use on the high-performance adapter.
#pragma once
#include <rfom/runtime.hpp>
#include <cstdlib>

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

namespace rfom::rsx::gpu {

struct Context {
    IDXGIFactory6* factory = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Fence* fence = nullptr;  // signalled by signal(); wait() blocks on it
    u64 dedicated_vram = 0;        // the adapter's dedicated video memory (bytes)
};

Context* get();         // nullptr if no Direct3D 12 device can be created (logged once)
u64 signal();           // queue a fence signal after the work submitted so far; returns its value
void wait(u64 value);   // block until the GPU has reached `value`
bool completed(u64 value);
void log_device_removed();  // after a removed device: what the GPU was doing (RFOM_DRED=1), logged once
// RFOM_RES_SCALE=<1-4>: internal resolution factor of every render surface (the renderer) and of
// the swap chain (the display); 1 = the game's own resolution.
inline u32 res_scale() {
    static const u32 s = [] {
        const char* e = std::getenv("RFOM_RES_SCALE");
        u32 v = e ? u32(std::atoi(e)) : 1u;
        return v >= 1 && v <= 4 ? v : 1u;
    }();
    return s;
}

template <class T> void release(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

} // namespace rfom::rsx::gpu

namespace rfom::hle {
// Presents a B8G8R8A8 texture (the renderer's display surface) in the window; false without one.
bool present_texture(ID3D12Resource* tex, D3D12_RESOURCE_STATES& state, u32 width, u32 height);
// RFOM_HDR_SCENE: the renderer keeps screen-sized 8-bit colour surfaces in FP16, so light above white survives to
// the HDR pass. "1": while HDR output is active; "force": also without a window (replays, headless runs).
bool hdr_scene_on();
} // namespace rfom::hle
#endif

// Shared Direct3D 12 device (see rsx_gpu.hpp).
#include "rsx_gpu.hpp"
#include <cstdlib>
#include <mutex>

#ifdef _WIN32
namespace rfom::rsx::gpu {

namespace {
std::mutex g_mutex;
Context g_ctx;
bool g_tried = false, g_ok = false;
u64 g_fence_value = 0;
HANDLE g_event = nullptr;

bool create() {
    HRESULT hr;
    if (const char* dbg = std::getenv("RFOM_D3D12_DEBUG"); dbg && *dbg == '1') {
        ID3D12Debug* d = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&d)))) { d->EnableDebugLayer(); d->Release(); log(Log::Info, "gpu: D3D12 debug layer on"); }
        else log(Log::Warn, "gpu: D3D12 debug layer not available (install the Graphics Tools optional feature)");
    }
    if (FAILED(hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&g_ctx.factory)))) {
        log(Log::Error, "gpu: CreateDXGIFactory2 failed (HRESULT %08lX)", (unsigned long)hr);
        return false;
    }
    // The high-performance GPU (this machine also has an integrated GPU and a virtual monitor).
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; g_ctx.factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) !=
                     DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g_ctx.device)))) {
            char name[128];
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof name, nullptr, nullptr);
            g_ctx.dedicated_vram = desc.DedicatedVideoMemory;
            log(Log::Info, "gpu: Direct3D 12 on %s (%llu MB dedicated)", name, (unsigned long long)(desc.DedicatedVideoMemory >> 20));
            break;
        }
        release(adapter);
    }
    release(adapter);
    if (!g_ctx.device) { log(Log::Error, "gpu: no Direct3D 12 device"); return false; }
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (FAILED(hr = g_ctx.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_ctx.queue))) ||
        FAILED(hr = g_ctx.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_ctx.fence)))) {
        log(Log::Error, "gpu: queue / fence creation failed (HRESULT %08lX)", (unsigned long)hr);
        return false;
    }
    g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return true;
}
} // namespace

Context* get() {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_tried) { g_tried = true; g_ok = create(); }
    return g_ok ? &g_ctx : nullptr;
}

u64 signal() {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_ctx.queue->Signal(g_ctx.fence, ++g_fence_value);
    return g_fence_value;
}

bool completed(u64 value) { return g_ctx.fence->GetCompletedValue() >= value; }

void wait(u64 value) {
    if (completed(value)) return;
    std::lock_guard<std::mutex> lk(g_mutex);
    g_ctx.fence->SetEventOnCompletion(value, g_event);
    WaitForSingleObject(g_event, INFINITE);
}

} // namespace rfom::rsx::gpu
#endif

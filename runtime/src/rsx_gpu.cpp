// Shared Direct3D 12 device (see rsx_gpu.hpp).
#include "rsx_gpu.hpp"
#include <cstdlib>
#include <cstring>
#include <atomic>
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
    // RFOM_DRED=1: Direct3D records the GPU's progress and freed resources; log_device_removed() reports them.
    if (const char* e = std::getenv("RFOM_DRED"); e && *e == '1') {
        ID3D12DeviceRemovedExtendedDataSettings* s = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&s)))) {
            s->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            s->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            s->Release();
            log(Log::Info, "gpu: device removal data on (RFOM_DRED)");
        } else log(Log::Warn, "gpu: device removal data not available");
    }
    if (FAILED(hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&g_ctx.factory)))) {
        log(Log::Error, "gpu: CreateDXGIFactory2 failed (HRESULT %08lX)", (unsigned long)hr);
        return false;
    }
    // The high-performance GPU (this machine also has an integrated GPU and a virtual monitor).
    // RFOM_GPU=<part of a name>: that adapter instead (e.g. to test on the integrated GPU).
    const char* want = std::getenv("RFOM_GPU");
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; g_ctx.factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) !=
                     DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        char name[384] = "";
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof name, nullptr, nullptr);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && (!want || !*want || std::strstr(name, want)) &&
            SUCCEEDED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g_ctx.device)))) {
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

void log_device_removed() {
    static std::atomic<bool> done{false};
    if (!g_ctx.device || SUCCEEDED(g_ctx.device->GetDeviceRemovedReason()) || done.exchange(true)) return;
    log(Log::Error, "gpu: the graphics device was lost (reason %08lX)", (unsigned long)g_ctx.device->GetDeviceRemovedReason());
    ID3D12DeviceRemovedExtendedData* d = nullptr;
    if (FAILED(g_ctx.device->QueryInterface(IID_PPV_ARGS(&d)))) return;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bc{};
    if (SUCCEEDED(d->GetAutoBreadcrumbsOutput(&bc)))
        for (const D3D12_AUTO_BREADCRUMB_NODE* n = bc.pHeadAutoBreadcrumbNode; n; n = n->pNext) {
            const u32 at = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
            if (at && at < n->BreadcrumbCount)
                log(Log::Error, "gpu:   a command list stopped after operation %u of %u (next: type %d)", at, n->BreadcrumbCount, int(n->pCommandHistory[at]));
        }
    D3D12_DRED_PAGE_FAULT_OUTPUT pf{};
    if (SUCCEEDED(d->GetPageFaultAllocationOutput(&pf)) && pf.PageFaultVA) {
        u32 live = 0, freed = 0;
        for (auto* n = pf.pHeadExistingAllocationNode; n; n = n->pNext) live++;
        for (auto* n = pf.pHeadRecentFreedAllocationNode; n; n = n->pNext) freed++;
        log(Log::Error, "gpu:   page fault at GPU address %016llX: %u live and %u recently freed resources there", (unsigned long long)pf.PageFaultVA, live, freed);
    }
    d->Release();
}

} // namespace rfom::rsx::gpu
#endif

// Host audio output through WASAPI (see audio_out.hpp).
//
// Device choice and following (2026-10-26): the active render endpoints are listed at startup
// (`audio: devices: ...`, the default marked *); RFOM_AUDIO_DEVICE=<substring of a friendly name,
// case-insensitive> picks one, else the default console device is used. An IMMNotificationClient
// watches the endpoints: when the default changes (and no device was named, or the named one is
// gone), a device is added / removed / disabled, or the stream reports AUDCLNT_E_DEVICE_INVALIDATED,
// a helper thread opens the wanted device (the named one when it is active, else the default),
// primes it with queue_frames() of silence and hands the new client to the mixer thread, which
// swaps it in at its next block (queued_frames). The mixer thread itself never blocks on COM: the
// clock in cell_audio.cpp (trim to queue_frames() queued) and its dropout statistics are untouched;
// while no device is open queued_frames reports queue_frames() so the trim stays neutral.
#include "audio_out.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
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
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <functiondiscoverykeys_devpkey.h>
#endif

namespace rfom::hle::audio_out {

#ifdef _WIN32
namespace {

template <class T> void release(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

struct Stream {
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    UINT32 buffer_frames = 0;
    std::wstring id;    // endpoint id
    std::string name;   // friendly name (UTF-8)
};

Stream g_stream;                 // used by the mixer thread only
bool g_lost = false;             // the stream failed (device gone); a reopen is pending
bool g_opened_once = false;
std::wstring g_wanted;           // RFOM_AUDIO_DEVICE, lower-case
IMMDeviceEnumerator* g_enum = nullptr;

std::mutex g_swap_mutex;
Stream g_next;                   // built by the reopen thread, taken by the mixer thread
bool g_next_ready = false;
std::atomic<bool> g_reopen_pending{false}, g_reopen_running{false};
std::atomic<long long> g_reopen_due_ms{0};  // steady clock ms at which a pending reopen may run (debounce)

long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring widen(const char* s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(size_t(n > 0 ? n - 1 : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    return w;
}
std::wstring lower(std::wstring w) {
    for (wchar_t& c : w) c = wchar_t(towlower(c));
    return w;
}

std::wstring device_id(IMMDevice* dev) {
    LPWSTR id = nullptr;
    std::wstring r;
    if (dev && SUCCEEDED(dev->GetId(&id)) && id) { r = id; CoTaskMemFree(id); }
    return r;
}
std::wstring device_name(IMMDevice* dev) {
    IPropertyStore* props = nullptr;
    std::wstring r;
    if (dev && SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) r = v.pwszVal;
        PropVariantClear(&v);
        props->Release();
    }
    return r;
}

void close_stream(Stream& s) {
    if (s.client) s.client->Stop();
    release(s.render);
    release(s.client);
    s.buffer_frames = 0;
}

// Opens `dev` in shared mode (48 kHz stereo float, converted by Windows) and primes it with
// `prime` frames of silence. False (and nothing open) on any failure.
bool open_stream(IMMDevice* dev, Stream& s, u32 prime, bool quiet) {
    s = Stream{};
    s.id = device_id(dev);
    s.name = narrow(device_name(dev));
    HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&s.client));
    auto fail = [&](const char* what) {
        if (!quiet) log(Log::Warn, "audio: %s failed on \"%s\" (HRESULT %08lX)", what, s.name.c_str(), (unsigned long)hr);
        close_stream(s);
        return false;
    };
    if (FAILED(hr)) return fail("IAudioClient");
    WAVEFORMATEXTENSIBLE wf{};
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = 2;
    wf.Format.nSamplesPerSec = 48000;
    wf.Format.wBitsPerSample = 32;
    wf.Format.nBlockAlign = 8;
    wf.Format.nAvgBytesPerSec = 48000 * 8;
    wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf.Samples.wValidBitsPerSample = 32;
    wf.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    wf.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    // 100 ms buffer; Windows converts rate / format to the device mix format
    hr = s.client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                              1000000, 0, &wf.Format, nullptr);
    if (FAILED(hr)) return fail("IAudioClient::Initialize");
    s.client->GetBufferSize(&s.buffer_frames);
    hr = s.client->GetService(IID_PPV_ARGS(&s.render));
    if (FAILED(hr)) return fail("IAudioRenderClient");
    if (prime && prime <= s.buffer_frames) {
        BYTE* p = nullptr;
        if (SUCCEEDED(s.render->GetBuffer(prime, &p))) {
            std::memset(p, 0, size_t(prime) * 8);
            s.render->ReleaseBuffer(prime, 0);
        }
    }
    hr = s.client->Start();
    if (FAILED(hr)) return fail("IAudioClient::Start");
    return true;
}

// The wanted endpoint: the RFOM_AUDIO_DEVICE match when it is active, else the default console
// render device. Logs the device list once (startup) when `list`.
IMMDevice* wanted_device(IMMDeviceEnumerator* en, bool list) {
    IMMDevice* chosen = nullptr;
    IMMDevice* def = nullptr;
    en->GetDefaultAudioEndpoint(eRender, eConsole, &def);
    const std::wstring def_id = device_id(def);
    IMMDeviceCollection* coll = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll)) && coll) {
        UINT n = 0;
        coll->GetCount(&n);
        std::string line;
        for (UINT i = 0; i < n; i++) {
            IMMDevice* dev = nullptr;
            if (FAILED(coll->Item(i, &dev)) || !dev) continue;
            const std::wstring name = device_name(dev);
            const bool is_default = device_id(dev) == def_id;
            if (list) line += std::string(i ? ", " : "") + (is_default ? "*" : "") + narrow(name);
            if (!chosen && !g_wanted.empty() && lower(name).find(g_wanted) != std::wstring::npos) { chosen = dev; continue; }
            dev->Release();
        }
        coll->Release();
        if (list) log(Log::Info, "audio: devices: %s (* = default%s)", line.empty() ? "none" : line.c_str(),
                      g_wanted.empty() ? "" : "; RFOM_AUDIO_DEVICE picks the first name containing the given text");
    }
    if (!chosen && !g_wanted.empty() && list) log(Log::Warn, "audio: no active device matches RFOM_AUDIO_DEVICE; using the default");
    if (chosen) { if (def) def->Release(); return chosen; }
    return def;
}

// Endpoint notifications (COM thread): nothing but flags, the reopen runs elsewhere.
struct Notifier : IMMNotificationClient {
    std::atomic<ULONG> refs{1};
    void request(long long delay_ms) {
        g_reopen_due_ms = now_ms() + delay_ms;
        g_reopen_pending = true;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --refs; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) { *out = this; AddRef(); return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) request(300);  // Windows switches the roles one after the other
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { request(500); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { request(500); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { request(500); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};
Notifier* g_notifier = nullptr;

// Helper thread: opens the wanted device and leaves it in g_next (or nothing if it is the one
// already open and healthy).
void reopen_thread(std::wstring current_id, bool current_lost) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) && en) {
        if (IMMDevice* dev = wanted_device(en, false)) {
            const std::wstring id = device_id(dev);
            if (id != current_id || current_lost) {
                Stream s;
                if (open_stream(dev, s, queue_frames(), false)) {
                    std::lock_guard<std::mutex> lk(g_swap_mutex);
                    if (g_next_ready) close_stream(g_next);  // superseded before the mixer took it
                    g_next = s;
                    g_next_ready = true;
                }
            }
            dev->Release();
        } else if (current_lost) {
            log(Log::Warn, "audio: no render device; sound stops until one appears");
        }
        en->Release();
    }
    CoUninitialize();
    g_reopen_running = false;
}

// Mixer thread: starts a reopen when one is due, swaps in a finished one.
void service_reopen() {
    if (g_reopen_pending && !g_reopen_running && now_ms() >= g_reopen_due_ms) {
        g_reopen_pending = false;
        g_reopen_running = true;
        std::thread(reopen_thread, g_stream.id, g_lost).detach();
    }
    Stream next;
    {
        std::lock_guard<std::mutex> lk(g_swap_mutex);
        if (!g_next_ready) return;
        next = g_next;
        g_next = Stream{};
        g_next_ready = false;
    }
    const std::string old = g_stream.name;
    close_stream(g_stream);
    g_stream = next;
    g_lost = false;
    log(Log::Info, "audio: output now on \"%s\"%s%s (%u-frame buffer)", g_stream.name.c_str(), old.empty() ? "" : ", was \"",
        old.empty() ? "" : (old + "\"").c_str(), g_stream.buffer_frames);
}

} // namespace

u32 queue_frames() {
    static const u32 frames = [] {
        const char* e = std::getenv("RFOM_AUDIO_QUEUE_MS");
        const u32 ms = e && *e ? std::clamp(u32(std::atoi(e)), 10u, 200u) : 25u;
        return 48u * ms;
    }();
    return frames;
}

bool open() {
    const char* mute = std::getenv("RFOM_MUTE");
    const char* headless = std::getenv("RFOM_HEADLESS");
    // RFOM_MUTE=2: open, cellAudio writes silence — with it a headless run opens the device too
    // (queue / timing tests without a window)
    const bool silent_test = mute && *mute == '2';
    if ((mute && *mute == '1') || (!silent_test && (launch_options().headless || (headless && *headless == '1')))) {
        log(Log::Info, "audio: muted (headless or RFOM_MUTE=1)");
        return false;
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (const char* w = std::getenv("RFOM_AUDIO_DEVICE"); w && *w) g_wanted = lower(widen(w));
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&g_enum));
    if (FAILED(hr)) { log(Log::Warn, "audio: MMDeviceEnumerator failed (HRESULT %08lX); sound is muted", (unsigned long)hr); return false; }
    IMMDevice* dev = wanted_device(g_enum, true);
    if (!dev) { log(Log::Warn, "audio: no render device; sound is muted"); release(g_enum); return false; }
    const bool ok = open_stream(dev, g_stream, 0, false);  // cellAudio primes the first stream itself
    dev->Release();
    if (!ok) { release(g_enum); log(Log::Warn, "audio: sound is muted"); return false; }
    g_notifier = new Notifier;
    if (FAILED(g_enum->RegisterEndpointNotificationCallback(g_notifier))) {
        log(Log::Warn, "audio: endpoint notifications unavailable; the output will not follow device changes");
        g_notifier->Release();
        g_notifier = nullptr;
    }
    g_opened_once = true;
    // (what the sound trails the picture by on our side: the queue the clock keeps + the engine;
    // a Bluetooth headset adds its own link, typically 150-250 ms, that Windows does not report)
    REFERENCE_TIME lat = 0, period = 0;
    g_stream.client->GetStreamLatency(&lat);
    g_stream.client->GetDevicePeriod(&period, nullptr);
    log(Log::Info, "audio: WASAPI output 48 kHz stereo float on \"%s\" (%u-frame buffer)%s; queue %u ms (RFOM_AUDIO_QUEUE_MS), engine latency %.1f ms, period %.1f ms",
        g_stream.name.c_str(), g_stream.buffer_frames, g_wanted.empty() ? ", following the default device" : "", queue_frames() / 48,
        double(lat) / 10000.0, double(period) / 10000.0);
    return true;
}

u32 queued_frames() {
    if (!g_opened_once) return 0;
    // RFOM_AUDIO_REOPEN_TEST=<seconds>: pretend the device was lost then (exercises the reopen path)
    static const long long test_at = [] { const char* e = std::getenv("RFOM_AUDIO_REOPEN_TEST"); return e && *e ? now_ms() + (long long)(std::atof(e) * 1000) : 0; }();
    static bool tested = false;
    if (test_at && !tested && now_ms() >= test_at && g_stream.client) {
        tested = true;
        log(Log::Info, "audio: RFOM_AUDIO_REOPEN_TEST: treating \"%s\" as lost", g_stream.name.c_str());
        g_lost = true;
        g_reopen_due_ms = now_ms();
        g_reopen_pending = true;
    }
    service_reopen();
    if (!g_stream.client) return queue_frames();  // nothing open: keep the clock's trim neutral
    UINT32 pad = 0;
    HRESULT hr = g_stream.client->GetCurrentPadding(&pad);
    if (FAILED(hr)) {
        if (!g_lost) {
            g_lost = true;
            log(Log::Warn, "audio: device \"%s\" lost (HRESULT %08lX); reopening", g_stream.name.c_str(), (unsigned long)hr);
            g_reopen_due_ms = now_ms();
            g_reopen_pending = true;
        }
        return queue_frames();
    }
    return pad;
}

void write(const float* stereo, u32 frames) {
    if (!g_stream.render || g_lost) return;
    UINT32 pad = 0;
    if (FAILED(g_stream.client->GetCurrentPadding(&pad))) return;  // queued_frames reports the loss
    if (pad + frames > g_stream.buffer_frames) return;  // full: drop (the clock waits on padding, so rare)
    BYTE* p = nullptr;
    if (FAILED(g_stream.render->GetBuffer(frames, &p))) return;
    std::memcpy(p, stereo, size_t(frames) * 8);
    g_stream.render->ReleaseBuffer(frames, 0);
}

void close() {
    if (g_enum && g_notifier) g_enum->UnregisterEndpointNotificationCallback(g_notifier);
    if (g_notifier) { g_notifier->Release(); g_notifier = nullptr; }
    release(g_enum);
    close_stream(g_stream);
    std::lock_guard<std::mutex> lk(g_swap_mutex);
    if (g_next_ready) close_stream(g_next);
    g_next_ready = false;
    g_opened_once = false;
}
#else
bool open() { return false; }
u32 queued_frames() { return 0; }
void write(const float*, u32) {}
void close() {}
#endif

} // namespace rfom::hle::audio_out

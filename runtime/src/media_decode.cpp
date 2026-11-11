// H.264 decoding with the Media Foundation decoder that ships with Windows (a synchronous MFT
// driven with ProcessInput / ProcessOutput) and AC3 decoding with liba52 (see media_decode.hpp).
#include "media_decode.hpp"
#include <algorithm>
#include <cstring>
#include <mutex>

extern "C" {
#include <inttypes.h>
#include <a52.h>
}

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wmcodecdsp.h>
#endif

namespace rfom::media {

#ifdef _WIN32
namespace {

template <class T> void release(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

// COM on the calling thread (the decoder threads) and Media Foundation once per process.
bool startup() {
    static thread_local bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || true;
    (void)com;
    static bool mf = [] {
        HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
        if (FAILED(hr)) log(Log::Error, "media: MFStartup failed (HRESULT %08lX)", (unsigned long)hr);
        return SUCCEEDED(hr);
    }();
    return mf;
}

IMFSample* make_sample(const void* data, u32 size, s64 time) {
    IMFSample* s = nullptr;
    IMFMediaBuffer* b = nullptr;
    if (FAILED(MFCreateSample(&s)) || FAILED(MFCreateMemoryBuffer(size, &b))) { release(s); return nullptr; }
    BYTE* p = nullptr;
    b->Lock(&p, nullptr, nullptr);
    std::memcpy(p, data, size);
    b->Unlock();
    b->SetCurrentLength(size);
    s->AddBuffer(b);
    b->Release();
    s->SetSampleTime(time);
    return s;
}

// One ProcessOutput call: an output sample (caller releases), nullptr when the decoder wants
// input; `changed` on a format change (the caller picks a new output type and calls again).
IMFSample* pull(IMFTransform* t, bool& changed, bool& failed) {
    changed = failed = false;
    MFT_OUTPUT_STREAM_INFO info{};
    t->GetOutputStreamInfo(0, &info);
    MFT_OUTPUT_DATA_BUFFER ob{};
    IMFSample* own = nullptr;
    if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
        IMFMediaBuffer* b = nullptr;
        MFCreateSample(&own);
        MFCreateMemoryBuffer(std::max<DWORD>(info.cbSize, 1), &b);
        own->AddBuffer(b);
        b->Release();
        ob.pSample = own;
    }
    DWORD status = 0;
    HRESULT hr = t->ProcessOutput(0, 1, &ob, &status);
    if (ob.pEvents) ob.pEvents->Release();
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) { release(own); return nullptr; }
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) { release(own); changed = true; return nullptr; }
    if (FAILED(hr)) {
        release(own);
        failed = true;
        log(Log::Error, "media: ProcessOutput failed (HRESULT %08lX)", (unsigned long)hr);
        return nullptr;
    }
    return ob.pSample;
}

// --- H.264 ---------------------------------------------------------------------------------------

class MfH264 : public H264Decoder {
public:
    IMFTransform* t = nullptr;
    u32 width = 0, height = 0, coded_w = 0, coded_h = 0, stride = 0;
    u32 crop_x = 0, crop_y = 0;

    ~MfH264() override { release(t); }

    bool set_output() {
        for (DWORD i = 0;; i++) {
            IMFMediaType* mt = nullptr;
            if (FAILED(t->GetOutputAvailableType(0, i, &mt))) return false;
            GUID sub{};
            mt->GetGUID(MF_MT_SUBTYPE, &sub);
            if (sub == MFVideoFormat_NV12) {
                HRESULT hr = t->SetOutputType(0, mt, 0);
                UINT32 w = 0, h = 0;
                MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &w, &h);
                coded_w = w;
                coded_h = h;
                width = w;
                height = h;
                MFVideoArea area{};
                if (SUCCEEDED(mt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof area, nullptr))) {
                    crop_x = u32(area.OffsetX.value);
                    crop_y = u32(area.OffsetY.value);
                    width = u32(area.Area.cx);
                    height = u32(area.Area.cy);
                }
                UINT32 s = 0;
                stride = SUCCEEDED(mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &s)) ? s : coded_w;
                mt->Release();
                if (SUCCEEDED(hr)) log(Log::Info, "media: H.264 output NV12 %ux%u (coded %ux%u)", width, height, coded_w, coded_h);
                return SUCCEEDED(hr);
            }
            mt->Release();
        }
    }

    bool open() {
        if (!startup()) return false;
        HRESULT hr = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&t));
        if (FAILED(hr)) { log(Log::Error, "media: no H.264 decoder MFT (HRESULT %08lX)", (unsigned long)hr); return false; }
        ICodecAPI* api = nullptr;
        if (SUCCEEDED(t->QueryInterface(IID_PPV_ARGS(&api)))) {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = 1;
            api->SetValue(&CODECAPI_AVLowLatencyMode, &v);  // pictures as soon as they can be shown
            api->Release();
        }
        IMFMediaType* in = nullptr;
        MFCreateMediaType(&in);
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        hr = t->SetInputType(0, in, 0);
        in->Release();
        if (FAILED(hr) || !set_output()) { log(Log::Error, "media: H.264 decoder setup failed (HRESULT %08lX)", (unsigned long)hr); return false; }
        t->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        t->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    void collect(std::vector<Picture>& out) {
        for (;;) {
            bool changed, failed;
            IMFSample* s = pull(t, changed, failed);
            if (changed) { if (!set_output()) return; continue; }
            if (!s) return;
            Picture pic;
            pic.width = width;
            pic.height = height;
            pic.stride = width;
            s->GetSampleTime(&pic.time);
            IMFMediaBuffer* b = nullptr;
            s->ConvertToContiguousBuffer(&b);
            BYTE* p = nullptr;
            DWORD len = 0;
            LONG pitch = LONG(stride);
            IMF2DBuffer* b2 = nullptr;
            bool locked2d = SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(&b2))) && SUCCEEDED(b2->Lock2D(&p, &pitch));
            if (!locked2d) b->Lock(&p, nullptr, &len);
            // Y rows, then the interleaved UV rows below coded_h rows of Y
            pic.nv12.resize(size_t(width) * height * 3 / 2);
            for (u32 y = 0; y < height; y++) std::memcpy(&pic.nv12[size_t(y) * width], p + size_t(y + crop_y) * pitch + crop_x, width);
            const BYTE* uv = p + size_t(pitch) * coded_h;
            for (u32 y = 0; y < height / 2; y++)
                std::memcpy(&pic.nv12[size_t(width) * height + size_t(y) * width], uv + size_t(y + crop_y / 2) * pitch + (crop_x & ~1u), width);
            if (locked2d) { b2->Unlock2D(); b2->Release(); }
            else b->Unlock();
            if (b2 && !locked2d) b2->Release();
            b->Release();
            s->Release();
            out.push_back(std::move(pic));
        }
    }

    bool decode(const u8* data, u32 size, s64 time, std::vector<Picture>& out) override {
        IMFSample* s = make_sample(data, size, time);
        if (!s) return false;
        HRESULT hr = t->ProcessInput(0, s, 0);
        if (hr == MF_E_NOTACCEPTING) {
            collect(out);
            hr = t->ProcessInput(0, s, 0);
        }
        s->Release();
        if (FAILED(hr)) { log(Log::Error, "media: H.264 ProcessInput failed (HRESULT %08lX)", (unsigned long)hr); return false; }
        collect(out);
        return true;
    }

    void drain(std::vector<Picture>& out) override {
        t->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        collect(out);
        t->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    }
};

} // namespace

std::unique_ptr<H264Decoder> H264Decoder::create() {
    auto d = std::make_unique<MfH264>();
    if (!d->open()) return nullptr;
    return d;
}

#else
std::unique_ptr<H264Decoder> H264Decoder::create() { return nullptr; }
#endif

// --- AC3 (liba52, third_party/liba52) -----------------------------------------------------------
// (Windows' Dolby decoder MFT is not installed on every system; liba52 is.)
namespace {

class A52Ac3 : public Ac3Decoder {
public:
    a52_state_t* st = nullptr;
    u32 want = 2;
    std::vector<u8> pending;  // bytes of a frame that started in an earlier access unit

    ~A52Ac3() override { if (st) a52_free(st); }

    bool decode(const u8* data, u32 size, std::vector<float>& out) override {
        pending.insert(pending.end(), data, data + size);
        size_t pos = 0;
        while (pos + 7 <= pending.size()) {
            int flags = 0, rate = 0, bitrate = 0;
            int len = a52_syncinfo(&pending[pos], &flags, &rate, &bitrate);
            if (!len) { pos++; continue; }                 // not a sync frame header here
            if (pos + size_t(len) > pending.size()) break;  // the rest arrives with the next AU
            flags = want == 1 ? A52_MONO : A52_STEREO;      // liba52 downmixes
            sample_t level = 1.0f;
            if (a52_frame(st, &pending[pos], &flags, &level, 0.0f) == 0) {
                u32 got = (flags & A52_CHANNEL_MASK) == A52_MONO ? 1 : 2;
                for (int blk = 0; blk < 6; blk++) {
                    if (a52_block(st)) break;
                    const sample_t* smp = a52_samples(st);  // 256 samples per channel, channel after channel
                    for (int i = 0; i < 256; i++)
                        for (u32 c = 0; c < want; c++) out.push_back(c < got ? smp[c * 256 + i] : 0.0f);
                }
            }
            pos += size_t(len);
        }
        pending.erase(pending.begin(), pending.begin() + std::ptrdiff_t(pos));
        return true;
    }
};

} // namespace

std::unique_ptr<Ac3Decoder> Ac3Decoder::create(u32 channels, u32 rate) {
    (void)rate;  // taken from each frame header
    auto d = std::make_unique<A52Ac3>();
    d->want = channels;
    d->st = a52_init(0);
    if (!d->st) { log(Log::Error, "media: a52_init failed"); return nullptr; }
    if (channels > 2) log(Log::Warn, "media: AC3 output with %u channels: decoded as stereo, the rest silent", channels);
    return d;
}

} // namespace rfom::media

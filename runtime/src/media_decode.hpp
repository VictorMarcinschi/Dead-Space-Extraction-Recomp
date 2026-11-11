// Video / audio decoding for libvdec / cellAdec (cell_codec.cpp): H.264 with the Media
// Foundation decoder that ships with Windows (Annex B access units -> NV12 pictures), AC3 with
// liba52 (third_party/liba52; sync frames -> interleaved float PCM). Each decoder is used from one thread.
#pragma once
#include <rfom/runtime.hpp>
#include <memory>
#include <vector>

namespace rfom::media {

struct Picture {
    u32 width = 0, height = 0;  // display size (cropping applied)
    u32 stride = 0;             // bytes per row of the Y and the interleaved UV plane
    std::vector<u8> nv12;       // Y plane (stride x height), then UV (stride x height / 2)
    s64 time = 0;               // the input time of the access unit it came from (100 ns units)
};

class H264Decoder {
public:
    static std::unique_ptr<H264Decoder> create();  // nullptr if Windows has no H.264 decoder
    virtual ~H264Decoder() = default;
    // One access unit; pictures that became ready (display order) are appended.
    virtual bool decode(const u8* data, u32 size, s64 time, std::vector<Picture>& out) = 0;
    virtual void drain(std::vector<Picture>& out) = 0;  // end of sequence: the remaining pictures
};

class Ac3Decoder {
public:
    // channels: output channel count (the decoder downmixes); rate: the stream's sample rate
    static std::unique_ptr<Ac3Decoder> create(u32 channels, u32 rate);  // nullptr if unavailable
    virtual ~Ac3Decoder() = default;
    // AC3 sync frames; decoded samples (interleaved float) are appended.
    virtual bool decode(const u8* data, u32 size, std::vector<float>& out) = 0;
};

} // namespace rfom::media

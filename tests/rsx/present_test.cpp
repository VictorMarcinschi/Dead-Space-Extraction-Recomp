// Display path test: a 1280x720 big-endian X8R8G8B8 pattern (the RSX display-buffer
// format) is presented through the D3D12 swap chain; the back buffer is read back and
// every pixel must be the B8G8R8A8 equivalent (opaque). Opens a window briefly.
//   rfom-present-test
#include "modules.hpp"
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

using namespace rfom;

int main() {
    constexpr u32 w = 1280, h = 720, pitch = w * 4;
    if (!hle::present_init(w, h)) { std::printf("FAIL display could not be initialised\n"); return 1; }
    std::vector<u8> img(size_t(pitch) * h);
    auto pattern = [](u32 x, u32 y, u32 frame) {
        u32 r = (x * 255) / (w - 1), g = (y * 255) / (h - 1), b = ((x / 64 + y / 64 + frame) & 1) ? 0xFF : 0x20;
        return 0x5A000000u | r << 16 | g << 8 | b;  // X byte deliberately not 0xFF: output alpha must be forced
    };
    int failed = 0;
    for (u32 frame = 0; frame < 60; frame++) {
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++) write_be32(&img[size_t(y) * pitch + 4 * x], pattern(x, y, frame));
        bool check = frame == 0 || frame == 59;
        std::vector<u32> back;
        hle::present_frame(img.data(), pitch, w, h, check ? &back : nullptr);
        if (check) {
            u32 bad = 0, first_x = 0, first_y = 0, got = 0, want = 0;
            for (u32 y = 0; y < h; y++)
                for (u32 x = 0; x < w; x++) {
                    u32 e = (pattern(x, y, frame) & 0x00FFFFFF) | 0xFF000000u;
                    if (back.size() != size_t(w) * h || back[size_t(y) * w + x] != e) {
                        if (!bad++) { first_x = x; first_y = y; got = back.empty() ? 0 : back[size_t(y) * w + x]; want = e; }
                    }
                }
            if (bad) { failed++; std::printf("FAIL frame %u: %u pixels differ (first at %u,%u: %08X, want %08X)\n", frame, bad, first_x, first_y, got, want); }
            else std::printf("ok   frame %u: all %u pixels match after present + readback\n", frame, w * h);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    std::printf(failed ? "present test failed\n" : "present test passed\n");
    std::fflush(stdout);
    std::_Exit(failed ? 1 : 0);
}

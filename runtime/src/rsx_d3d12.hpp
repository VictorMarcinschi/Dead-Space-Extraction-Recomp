// Direct3D 12 renderer: the rsx::Backend used by the game's FIFO thread and the frame
// replay (docs/RSX_PLAN.md, phase 4+). Draws are recorded into one command list per frame
// and submitted at the flip; everything a draw reads from guest memory (vertices, indices,
// constants, textures) is copied when the draw is recorded.
#pragma once
#include "rsx_core.hpp"
#include <functional>
#include <string>
#include <vector>

namespace rfom::rsx {

class Renderer : public Backend {
public:
    // nullptr without a Direct3D 12 device. background_compiles: new shaders and pipeline states
    // are built on worker threads and draws needing them are skipped until they are ready (the
    // game; RFOM_SYNC_SHADERS=1 turns it off); false compiles inline, drawing everything (replay).
    static Renderer* create(bool background_compiles = true);
    // Before the game starts: every shader and pipeline state of the pipeline inventory (what earlier
    // runs drew with) and of the executable's program library (guest address ranges) built and
    // cached, progress(done, total, phase) as it goes (rsx_d3d12.cpp, "startup precompile").
    void precompile(const std::vector<std::pair<u32, u32>>& ranges, const std::function<void(u32, u32, const char*)>& progress);
    void draw(Core& c, const DrawCall& d) override;
    void clear(Core& c, u32 mask) override;
    bool blit(Core& c, const Blit& b) override;  // NV3089 from a GPU surface
    void memory_copied(Core& c, u32 src, u32 dst, u32 len, u32 lines, u32 pitch_in, u32 pitch_out) override;  // NV0039 moving GPU surfaces
    void before_memory_copy(Core& c, u32 src, u64 span) override;  // NV0039: pending write-backs of its source first
    void before_user_command(Core& c) override;  // main-memory render targets to guest memory (SPU readers)
    void occlusion_clear() override;             // occlusion queries (rsx_d3d12.cpp, "Occlusion queries")
    bool occlusion_report(u32 addr) override;
    void acquired_after_wait(Core& c) override;  // RFOM_ACQUIRE_POLL: textures written before the wait are seen now
    // At a flip: submits the frame and presents display buffer `buffer` from its GPU surface.
    // Returns false when the renderer has no surface there (the caller presents guest memory).
    // readback (optional, replay checks): the surface's pixels as B8G8R8A8, width x height.
    // async_readback (the live view, RFOM_FEED): the copy is queued without waiting for the GPU and
    // *readback stays empty; the pixels come from take_readback() at a later flip.
    bool flip(Core& c, u32 buffer, std::vector<u32>* readback = nullptr, u32* width = nullptr, u32* height = nullptr,
              bool async_readback = false);
    // The asynchronous readback queued by flip(), once the GPU has finished it (false until then).
    // Any thread (the live view reads it on its own); flip queues no new copy while it runs.
    bool take_readback(std::vector<u32>& px, u32& width, u32& height);
    struct Impl;
private:
    Impl* impl = nullptr;
};

// B8G8R8A8 pixels (as flip() reads them back) to an RGB PNG file (alpha: RGBA).
void write_png(const std::string& path, const std::vector<u32>& bgra, u32 width, u32 height, bool alpha = false);

} // namespace rfom::rsx

// RSX core: executes RSX methods (the FIFO's flow control is done by the caller) against
// guest memory, and keeps the state the RSX holds between methods. Used by the game's
// FIFO thread (cell_gcm_sys.cpp) and by the standalone frame replay (rfom-rsx-replay),
// so both run the same code. `State` is what a frame capture snapshots.
#pragma once
#include <rfom/runtime.hpp>
#include <functional>
#include <string>
#include <vector>

namespace rfom::rsx {

// Per-frame timing of the FIFO thread (frame pacing at 4K60, 2026-11-03): CPU cycles by what the
// thread was doing, summed between two flips and written as columns of RFOM_PACING_LOG. Only the
// FIFO thread (or the replay) adds to them; off (no clock reads) unless the pacing log is on.
// Draw contains Upload / Surface / Shader and part of SlotWait / Submit; Flip contains Present and
// the frame's last Submit; Copy contains GpuSync's write-back waits.
namespace ft {
enum Kind : u32 { Acquire, Draw, Upload, Surface, Shader, SlotWait, Submit, GpuSync, Clear, Blit, Copy, Flip, Present, Begin, Release, TexCreate, kKinds };
inline const char* const kNames[kKinds] = {"acquire", "draw", "upload", "surface", "shader", "slot_wait", "submit", "gpu_sync",
                                           "clear", "blit", "copy", "flip", "present", "begin", "release", "tex_create"};
extern bool g_on;
extern u64 g_tsc[kKinds];
extern u64 g_put_tsc;  // when the FIFO thread last saw PUT move
extern u64 g_acquire_wait_ns;  // how long the last NV406E semaphore acquire waited (0: the label already matched)
extern u64 g_textures, g_surfaces, g_upload_bytes;  // set by the renderer's flip: totals so far, this frame's upload bytes
extern double g_inline_pso_ms;                      // pipelines created on the FIFO thread this frame
u64 now();             // __rdtsc
u64 thread_cycles();   // the calling thread's cycle count (QueryThreadCycleTime)
struct Scope {
    u32 k;
    u64 t0;
    explicit Scope(u32 kind) : k(kind), t0(g_on ? now() : 0) {}
    ~Scope() { if (t0) g_tsc[k] += now() - t0; }
};
}  // namespace ft

constexpr u32 kLocalBase = 0xC0000000, kLocalSize = 0x0F900000;  // as reported by retail firmware
constexpr u32 kFlipMethod = 0xFEAC;  // private flip method (producer cellGcmSetFlip, consumer the core)

// NV4097 methods the core acts on
enum : u32 {
    NV406E_SET_REFERENCE = 0x0050,
    NV406E_SEMAPHORE_OFFSET = 0x0064,
    NV406E_SEMAPHORE_ACQUIRE = 0x0068,
    NV406E_SEMAPHORE_RELEASE = 0x006C,
    NV4097_SET_CONTEXT_DMA_REPORT = 0x01A8,
    NV4097_GET_REPORT = 0x1800,                    // type << 24 | offset: write a 16-byte report
    NV4097_SET_TRANSFORM_PROGRAM = 0x0B80,         // 32 words: microcode upload
    NV4097_SET_BEGIN_END = 0x1808,
    NV4097_DRAW_ARRAYS = 0x1814,                   // first | (count - 1) << 24
    NV4097_INLINE_ARRAY = 0x1818,
    NV4097_DRAW_INDEX_ARRAY = 0x1824,              // first | (count - 1) << 24
    NV4097_CLEAR_SURFACE = 0x1D94,
    NV4097_SET_SEMAPHORE_OFFSET = 0x1D6C,
    NV4097_BACK_END_WRITE_SEMAPHORE_RELEASE = 0x1D70,
    NV4097_TEXTURE_READ_SEMAPHORE_RELEASE = 0x1D74,
    NV4097_SET_TRANSFORM_PROGRAM_LOAD = 0x1E9C,
    NV4097_SET_TRANSFORM_CONSTANT_LOAD = 0x1EFC,
    NV4097_SET_TRANSFORM_CONSTANT = 0x1F00,        // 32 words: constant upload
};

struct DisplayBuffer {
    u32 offset = 0, pitch = 0, width = 0, height = 0;
};

// Where the RSX finds its structures in guest memory.
struct Config {
    u32 io_address = 0, io_size = 0;  // main memory mapped into the RSX IO space (the identity window)
    u32 control = 0;                  // CellGcmControl {put, get, ref}
    u32 labels = 0;                   // 256 labels, 16 bytes apart
    // The IO space's 256 pages of 1 MB: io_delta[page] = ea - offset for that page. 0 = the identity window
    // (io_address + offset), as every page is until a mapping lands elsewhere: Killzone 2's second
    // cellGcmMapMainMemory (0x40200000, 54 MB) is 255 MB above its window, past the 256 MB IO space, so the
    // library places it at the next free offset (2026-11-10).
    u32 io_delta[256] = {};
    // Guest address of IO offset `off` (the page from bits 20-27).
    u32 io_ea(u32 off) const {
        const u32 d = io_delta[(off >> 20) & 0xFF];
        return (d ? d : io_address) + off;
    }
    bool io_remapped() const {
        for (u32 d : io_delta) if (d) return true;
        return false;
    }
};

// Vertex program memory: 544 instruction slots (as NV40; RPCS3 uses 544 too). Level 1 uploads 527
// instructions in one go from slot 0; with 512 the last 15 wrapped onto slots 0-14 and replaced
// the start of the terrain program (mid-distance terrain vanished, trees and rocks floated).
constexpr u32 kVpSlots = 544;

// Everything the RSX keeps between methods (plain data: a capture writes it as bytes).
struct State {
    u32 regs[0x10000 / 4];        // last value written per method (subchannel in bits 15-13)
    u32 vp_mem[kVpSlots * 4];     // vertex program microcode
    u32 vp_load, vp_word;         // upload position (instruction, word)
    u32 constants[468 * 4];       // vertex program constants (468 float4)
    u32 const_load, const_word;
    u32 semaphore_offset;
    u32 s2d_dma_dst, s2d_format, s2d_pitch, s2d_offset_dst;  // NV3062 (subchannel 3)
    u32 ifc_point, ifc_size_out, ifc_size_in, ifc_index;      // NV308A (subchannel 5)
    DisplayBuffer display[8];
    u64 flips, draws;             // counts since the process (or capture) started
    float vertex_attr[16][4];     // current vertex attribute values (immediate mode / no array)
};

// One draw (BEGIN_END(prim) .. BEGIN_END(0)) as the backend receives it; the rest of the
// draw's state is in the register file.
struct DrawCall {
    u32 prim = 0;                                 // BEGIN_END primitive (1 points .. 10 polygon)
    std::vector<std::pair<u32, u32>> arrays;      // DRAW_ARRAYS (first vertex, count)
    std::vector<std::pair<u32, u32>> indexed;     // DRAW_INDEX_ARRAY (first index, count)
    std::vector<float> immediate;                 // VERTEX_DATA*_M vertices: 16 attributes x 4 floats each
    std::vector<u32> inline_data;                 // INLINE_ARRAY words: the enabled attributes packed per vertex
    u32 inline_words = 0;                         // = inline_data.size()
};

class Core;
// The renderer: receives draws and clears; recording into its own GPU command stream.
// NV3089 scaled-image blit (SCALED_IMAGE source -> NV3062 surface), triggered by IMAGE_IN.
struct Blit {
    u32 src_addr = 0, src_pitch = 0, src_format = 0;  // NV3089 colour format (3 = A8R8G8B8)
    u32 in_w = 0, in_h = 0;                          // IMAGE_IN_SIZE
    float in_x = 0, in_y = 0;                        // IMAGE_IN point (12.4 fixed)
    u32 origin = 0, interp = 0;                      // IMAGE_IN_FORMAT: 1 centre / 2 corner; 0 nearest / 1 bilinear
    double dsdx = 1, dtdy = 1;                       // source pixels per destination pixel
    s32 clip_x = 0, clip_y = 0, out_x = 0, out_y = 0;
    u32 clip_w = 0, clip_h = 0, out_w = 0, out_h = 0;
    u32 dst_addr = 0, dst_pitch = 0, dst_format = 0;  // NV3062 colour format (0xA = A8R8G8B8)
    bool swizzled = false;                           // destination is an NV309E swizzled surface
};

class Backend {
public:
    virtual ~Backend() = default;
    virtual void draw(Core& c, const DrawCall& d) = 0;
    virtual void clear(Core& c, u32 mask) = 0;     // CLEAR_SURFACE
    // Returns false when it cannot do the blit (the core then copies guest memory).
    virtual bool blit(Core&, const Blit&) { return false; }
    // Occlusion queries: CLEAR_REPORT_VALUE(1), and GET_REPORT type 1 at guest address addr (the core
    // has written the timestamp and a "visible" count there; the backend writes the real count over
    // it once known). The return value is not used.
    // After an NV0039 memory-to-memory copy (the core has copied guest memory): GPU-rendered
    // surfaces inside the source move along (their pixels are not in guest memory).
    virtual void memory_copied(Core&, u32 /*src*/, u32 /*dst*/, u32 /*len*/, u32 /*lines*/, u32 /*pitch_in*/, u32 /*pitch_out*/) {}
    // Before an NV0039 copy reads [src, src + span): pixels the backend holds only on the GPU for
    // that memory go there first, as the RSX would have written them.
    virtual void before_memory_copy(Core&, u32 /*src*/, u64 /*span*/) {}
    // At a user command (0xEB00), before the PPU's user interrupt sees it: render targets in main memory that
    // the CPU / SPUs may read now (Killzone 2's SPU post-processing) go to guest memory first.
    virtual void before_user_command(Core&) {}
    virtual void occlusion_clear() {}
    virtual bool occlusion_report(u32) { return false; }
    // After a SEMAPHORE_ACQUIRE that had to wait: the CPU / SPUs produced data the commands after it
    // read (the PS3's point of memory visibility).
    virtual void acquired_after_wait(Core&) {}
};

class Core {
public:
    Core();
    Config cfg;
    State st{};
    bool replay = false;  // standalone replay: semaphore acquires report a mismatch instead of waiting
    Backend* backend = nullptr;
    std::function<void(Core&, u32 buffer)> on_flip;  // after a flip method
    std::function<void(Core&, u32 cause)> on_user_command;  // GCM user command (0xEB00): PPU user interrupt
    // A method no handler knows (also called before the NV308A size fatal): the FIFO post-mortem
    // (where the packet came from) when the FIFO ran into data.
    std::function<void(Core&, u32 reg, u32 arg)> on_unhandled_method;
    void method(u32 reg, u32 arg);
    // State for a new process: current vertex attributes are (0, 0, 0, 1).
    static void reset(State& s);
    // Changes whenever vertex program constants may have changed (the renderer re-uploads them
    // only then); call constants_changed() after replacing `st` wholesale.
    u64 const_version() const { return const_version_; }
    void constants_changed() { const_version_++; vp_version_++; }
    // Likewise for vertex program microcode (TRANSFORM_PROGRAM uploads).
    u64 vp_version() const { return vp_version_; }
    // Counts methods of the 2D / transfer classes (they may write memory draws read).
    u64 transfer_version() const { return transfer_version_; }
    void memory_changed() { transfer_version_++; }  // memory written outside methods (replay)
    // Draws into a display buffer in the last complete frame (HUD / 2D overlay: ~75 in gameplay,
    // ~60 in menus, ~4 in in-engine cinematics, which hide the HUD; used by RFOM_FPS).
    u32 last_display_draws() const { return last_display_draws_; }
private:
    u32 display_draws_ = 0, last_display_draws_ = 0;
    u64 const_version_ = 1, vp_version_ = 1, transfer_version_ = 1;
    DrawCall draw_;
    bool in_draw_ = false;
    void vertex_data(u32 attr, u32 first, const float* v, u32 n, bool last_word, u32 width);
};

// --- Frame capture (rsx_capture.cpp) -------------------------------------------------------
// File (little-endian): "RFOMCAP1", u32 version, u32 sizeof(State), Config, u64 first flip,
// State at the start, then chunks {u32 kind, ...}: MEM {u32 addr, u32 size, bytes} (the
// baseline, then pages written during the frame, just before the draw that follows them),
// METHOD {u32 reg, u32 arg}, END {State at the end}. Captures contain game data: keep them
// under gamedata/.
enum : u32 { kChunkMem = 1, kChunkMethod = 2, kChunkEnd = 3,
             kChunkIoMap = 4 };  // (optional, right after the start state: u32 n, n x {u32 page, u32 delta}: Config::io_delta)
constexpr u32 kCaptureVersion = 3;  // 2: State has the current vertex attributes; 3: 544 VP slots (v2 still loads)
constexpr u32 kCaptureVpSlotsV2 = 512;

void capture_configure(const std::string& dir, const std::vector<u64>& at_flips);  // from the launcher options
// Capture the next frame(s) (F12): frames = 0 takes RFOM_CAPTURE_FRAMES (default 2); shot: the
// flip that ends the last captured frame is also saved as <capture>.png (capture_shot_path).
void capture_request(u32 frames = 0, bool shot = false);
bool capture_shot_path(std::string& path);  // on_flip: this flip ends a run that asked for a shot
bool capture_active();
void capture_on_method(Core& c, u32 reg, u32 arg);  // before the core executes a method
void capture_after_flip(Core& c);                   // after a flip method

} // namespace rfom::rsx

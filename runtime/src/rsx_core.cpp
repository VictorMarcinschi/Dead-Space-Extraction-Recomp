// RSX core: method execution shared by the game's FIFO thread and the frame replay.
// Rendering methods are only recorded in the register file for now; the core executes
// semaphores/labels, NV308A inline transfers into memory, the flip, and keeps the
// vertex program microcode and constants that later frames depend on.
#include "rsx_core.hpp"
#include "modules.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <set>
#include <thread>
#ifdef _WIN32
#include <intrin.h>
#else
#include <x86intrin.h>
#endif

namespace rfom::rsx {

namespace ft {
bool g_on = false;
u64 g_tsc[kKinds] = {};
u64 g_put_tsc = 0;
u64 g_acquire_wait_ns = 0;
u64 g_textures = 0, g_surfaces = 0, g_upload_bytes = 0;
double g_inline_pso_ms = 0.0;
u64 now() { return __rdtsc(); }
}  // namespace ft

namespace {

// libgcm's fixed subchannel binding (the game never issues SET_OBJECT):
// 3: NV3062 context surfaces 2D, 5: NV308A image from CPU, 6: NV3089 scaled image.
constexpr u32 kSub0039 = 1 << 13, kSub3062 = 3 << 13, kSub308A = 5 << 13, kSub3089 = 6 << 13;
constexpr u32 CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER = 0xFEED0000, CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER = 0xFEED0001;

u8* B() { return mem::base(); }

// Guest address of `offset` in a DMA context: local memory, or main memory through the IO page table.
u32 dma_addr(const Core& c, u32 handle, u32 offset, const char* what) {
    if (handle == CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER) return kLocalBase + offset;
    if (handle == CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER) return c.cfg.io_ea(offset);
    fatal("rsx: unknown DMA context %08X (%s, offset %08X)", handle, what, offset);
}

// NV308A COLOR word `index` of the current inline transfer: pixels of the NV3062 destination format.
void inline_image_word(Core& c, u32 arg) {
    State& s = c.st;
    u32 bpp;
    switch (s.s2d_format) {
    case 0xA: case 0xB: bpp = 4; break;  // A8R8G8B8, Y32
    default: fatal("rsx: NV308A inline transfer with NV3062 colour format %u (only 32-bit formats are implemented)", s.s2d_format);
    }
    u32 w = s.ifc_size_in & 0xFFFF, h = s.ifc_size_in >> 16;
    if (!w || s.ifc_index >= w * h) {
        // R2 sends data words past the declared size (seen once at the start of c00_start_fmv.bik,
        // with a 0x0 transfer): dropped with one warning instead of a fatal (the picture, if any, is lost).
        static std::atomic<u32> warned{0};
        if (warned.fetch_add(1) < 4) log(Log::Warn, "rsx: NV308A data word %u beyond the %ux%u transfer (dropped)", s.ifc_index, w, h);
        s.ifc_index++;
        return;
    }
    u32 x = (s.ifc_point & 0xFFFF) + s.ifc_index % w, y = (s.ifc_point >> 16) + s.ifc_index / w;
    u32 dst = dma_addr(c, s.s2d_dma_dst, s.s2d_offset_dst + y * (s.s2d_pitch >> 16) + x * bpp, "NV308A destination");
    if (!mem::is_committed(dst) || !mem::is_committed(dst + 3)) fatal("rsx: NV308A write to unmapped memory %08X", dst);
    write_be32(B() + dst, arg);
    s.ifc_index++;
}

// NV3089 scaled image -> NV3062 surface. The renderer does it on the GPU when the source is one
// of its surfaces (scene copies for heat haze / refraction); otherwise guest memory is copied
// (32-bit formats, nearest or bilinear).
void scaled_image(Core& c) {
    ft::Scope ft_scope(ft::Blit);
    const u32* r = c.st.regs;
    auto R = [&](u32 m) { return r[(kSub3089 | m) / 4]; };
    State& s = c.st;
    Blit b;
    u32 fmt_in = R(0x404);
    b.src_pitch = fmt_in & 0xFFFF;
    b.origin = (fmt_in >> 16) & 0xFF;
    b.interp = fmt_in >> 24;
    b.src_addr = dma_addr(c, R(0x184), R(0x408), "NV3089 source");
    b.src_format = R(0x300);
    b.in_w = R(0x400) & 0xFFFF;
    b.in_h = R(0x400) >> 16;
    u32 pt = R(0x40C);
    b.in_x = float(pt & 0xFFFF) / 16.0f;
    b.in_y = float(pt >> 16) / 16.0f;
    b.dsdx = double(s32(R(0x318))) / 1048576.0;
    b.dtdy = double(s32(R(0x31C))) / 1048576.0;
    b.clip_x = s16(R(0x308) & 0xFFFF); b.clip_y = s16(R(0x308) >> 16);
    b.clip_w = R(0x30C) & 0xFFFF;      b.clip_h = R(0x30C) >> 16;
    b.out_x = s16(R(0x310) & 0xFFFF);  b.out_y = s16(R(0x310) >> 16);
    b.out_w = R(0x314) & 0xFFFF;       b.out_h = R(0x314) >> 16;
    b.dst_addr = dma_addr(c, s.s2d_dma_dst, s.s2d_offset_dst, "NV3062 destination");
    b.dst_pitch = s.s2d_pitch >> 16;
    b.dst_format = s.s2d_format;
    b.swizzled = R(0x198) == 0x31337A73;  // CELL_GCM_CONTEXT_SWIZZLE2D
    static const bool debug = std::getenv("RFOM_RENDER_DEBUG") != nullptr;
    if (debug)
        log(Log::Info, "rsx debug: NV3089 blit %08X (pitch %X, format %u, %ux%u at %g,%g, ds/dx %g dt/dy %g) -> %08X (pitch %X, format %u) out %d,%d %ux%u clip %d,%d %ux%u%s%s",
            b.src_addr, b.src_pitch, b.src_format, b.in_w, b.in_h, b.in_x, b.in_y, b.dsdx, b.dtdy, b.dst_addr, b.dst_pitch, b.dst_format, b.out_x, b.out_y,
            b.out_w, b.out_h, b.clip_x, b.clip_y, b.clip_w, b.clip_h, b.interp ? ", bilinear" : "", b.swizzled ? ", swizzled" : "");
    if (c.backend && c.backend->blit(c, b)) return;
    // memory copy
    static std::set<u64> warned;
    auto unsupported = [&](const char* why) {
        if (warned.insert((u64(b.src_format) << 32) | b.dst_format | (b.swizzled ? 0x80000000u : 0)).second)
            log(Log::Warn, "rsx: NV3089 blit not executed (%s; source format %u, destination format %u%s)", why, b.src_format, b.dst_format,
                b.swizzled ? ", swizzled" : "");
    };
    if (b.swizzled) return unsupported("swizzled destination");
    if ((b.src_format != 3 && b.src_format != 4) || (b.dst_format != 0xA && b.dst_format != 0xB)) return unsupported("format");
    s32 x0 = std::max(b.out_x, b.clip_x), y0 = std::max(b.out_y, b.clip_y);
    s32 x1 = std::min(b.out_x + s32(b.out_w), b.clip_x + s32(b.clip_w)), y1 = std::min(b.out_y + s32(b.out_h), b.clip_y + s32(b.clip_h));
    for (s32 y = y0; y < y1; y++)
        for (s32 x = x0; x < x1; x++) {
            s32 sx = s32(std::floor(b.in_x + (double(x - b.out_x) + 0.5) * b.dsdx));
            s32 sy = s32(std::floor(b.in_y + (double(y - b.out_y) + 0.5) * b.dtdy));
            sx = std::clamp(sx, 0, s32(b.in_w) - 1);
            sy = std::clamp(sy, 0, s32(b.in_h) - 1);
            u32 src = b.src_addr + u32(sy) * b.src_pitch + u32(sx) * 4, dst = b.dst_addr + u32(y) * b.dst_pitch + u32(x) * 4;
            if (!mem::is_committed(src) || !mem::is_committed(dst)) return unsupported("unmapped memory");
            std::memcpy(B() + dst, B() + src, 4);
        }
}

// NV0039 memory-to-memory copy (subchannel 1; cellGcmSetTransferData): line_count lines of
// line_length bytes, from DMA_BUFFER_IN + OFFSET_IN (pitch PITCH_IN) to DMA_BUFFER_OUT +
// OFFSET_OUT (pitch PITCH_OUT); FORMAT holds the element sizes (bytes). Started by BUFFER_NOTIFY.
// R2 uses it for its texture streaming (main memory <-> local memory), so it is a plain guest
// memory copy; the renderer sees the written memory like any PPU write.
void memory_copy(Core& c) {
    ft::Scope ft_scope(ft::Copy);
    const u32* r = c.st.regs;
    auto R = [&](u32 m) { return r[(kSub0039 | m) / 4]; };
    const u32 src = dma_addr(c, R(0x184), R(0x30C), "NV0039 source"), dst = dma_addr(c, R(0x188), R(0x310), "NV0039 destination");
    const u32 pitch_in = R(0x314), pitch_out = R(0x318), len = R(0x31C), lines = R(0x320);
    static const bool debug = std::getenv("RFOM_RENDER_DEBUG") != nullptr;
    static std::atomic<u64> copies{0}, bytes{0};
    copies++;
    bytes += u64(len) * lines;
    if (debug || copies <= 8 || (copies & (copies - 1)) == 0)
        log(Log::Info, "rsx: NV0039 copy #%llu %08X -> %08X, %u x %u bytes (pitch in %u out %u, format %08X); %llu MB so far",
            (unsigned long long)copies.load(), src, dst, lines, len, pitch_in, pitch_out, R(0x324), (unsigned long long)(bytes.load() >> 20));
    if (!len || !lines) return;
    if (c.backend) c.backend->before_memory_copy(c, src, u64(pitch_in ? pitch_in : len) * (lines - 1) + len);
    for (u32 y = 0; y < lines; y++) {
        const u32 a = src + y * pitch_in, b = dst + y * pitch_out;
        if (!mem::is_committed(a) || !mem::is_committed(a + len - 1) || !mem::is_committed(b) || !mem::is_committed(b + len - 1)) {
            static std::atomic<u32> warned{0};
            if (warned.fetch_add(1) < 8) log(Log::Warn, "rsx: NV0039 copy %08X -> %08X (%u bytes) touches unmapped memory: skipped", a, b, len);
            return;
        }
        std::memmove(B() + b, B() + a, len);
    }
    if (c.backend) c.backend->memory_copied(c, src, dst, len, lines, pitch_in, pitch_out);
}

void method_2d(Core& c, u32 reg, u32 arg) {
    State& s = c.st;
    if ((reg & ~0x1FFFu) == kSub0039) {
        if (reg == (kSub0039 | 0x0328)) memory_copy(c);  // BUFFER_NOTIFY
        return;                                          // parameters (kept in regs)
    }
    switch (reg) {
    case kSub3062 | 0x0184: return;  // SET_CONTEXT_DMA_IMAGE_SOURCE (copies are NV3089's job)
    case kSub3062 | 0x0188: s.s2d_dma_dst = arg; return;
    case kSub3062 | 0x0300: s.s2d_format = arg; return;
    case kSub3062 | 0x0304: s.s2d_pitch = arg; return;  // dst << 16 | src
    case kSub3062 | 0x0308: return;  // SET_OFFSET_SOURCE
    case kSub3062 | 0x030C: s.s2d_offset_dst = arg; return;
    case kSub308A | 0x0304: s.ifc_point = arg; return;
    case kSub308A | 0x0308: s.ifc_size_out = arg; return;
    case kSub308A | 0x030C:
        s.ifc_size_in = arg;
        s.ifc_index = 0;
        if ((arg & 0xFFFF) != (s.ifc_size_out & 0xFFFF) || (arg >> 16) != (s.ifc_size_out >> 16)) {
            if (c.on_unhandled_method) c.on_unhandled_method(c, reg, arg);
            fatal("rsx: NV308A scaled inline transfer (in %08X, out %08X) is not implemented", arg, s.ifc_size_out);
        }
        return;
    }
    if ((reg & ~0x1FFFu) == kSub308A && (reg & 0x1FFF) >= 0x400) { inline_image_word(c, arg); return; }
    if (reg == (kSub3089 | 0x040C)) { scaled_image(c); return; }  // IMAGE_IN point: starts the blit
    if ((reg & ~0x1FFFu) == kSub3089) return;  // parameters (kept in regs)
    // libgcm's driver methods on subchannel 7: cellGcmSetUserCommand raises the user interrupt
    // (the handler set with cellGcmSetUserHandler runs on the PPU; the RSX does not wait). R3 kicks
    // SPU jobs from it.
    if (reg == ((7u << 13) | 0x0B00)) {
        strace::ev('W', nullptr, arg, 0);  // (W .. u: the write-back before the user interrupt)
        if (c.backend) c.backend->before_user_command(c);
        strace::ev('u', nullptr, arg, 0);
        if (c.on_user_command) c.on_user_command(c, arg);
        return;
    }
    // SET_OBJECT (method 0) on a subchannel: the bindings are libgcm's fixed ones here; libgcm binds 0xCAFEBABE on
    // subchannel 7 itself for cellGcmSetUserCommand (Killzone 2, 2026-11-10: it was reported as an unknown method).
    if ((reg & 0x1FFF) == 0) return;
    static std::set<u32> warned;
    if (warned.insert(reg).second) {
        log(Log::Warn, "rsx: unhandled method %04X on subchannel %u (arg %08X)", reg & 0x1FFF, reg >> 13, arg);
        if (c.on_unhandled_method) c.on_unhandled_method(c, reg, arg);
    }
}

u32 label_addr(const Core& c, u32 offset) { return c.cfg.labels + (offset & 0xFFF); }

// Semaphore target: the context DMA set with NV406E (0x0060) or NV4097 (0x01A4) SET_CONTEXT_DMA_SEMAPHORE.
// The semaphore handles (0x66606660 / 0x66616661) mean the label area; R3 also selects the host buffer
// and releases into main memory, the line an igPm SPU holds a reservation on (its job kick).
constexpr u32 kCtxSemaphore406E = 0x0060, kCtxSemaphore4097 = 0x01A4;
u32 semaphore_addr(const Core& c, u32 ctx_reg, u32 offset) {
    u32 h = c.st.regs[ctx_reg / 4];
    if (h != CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER && h != CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER) return label_addr(c, offset);
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
        log(Log::Info, "rsx: semaphores in %s memory (context %08X via method %04X, offset %08X)",
            h == CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER ? "main" : "local", h, ctx_reg, offset);
    return dma_addr(c, h, offset, "semaphore");
}

// GET_REPORT: CellGcmReportData {u64 timestamp (ns), u32 value, u32 pad}, big-endian. The CPU
// polls the timestamp for non-zero (the game waits up to 200 ms per frame for it), so it must
// be written when the method executes. Occlusion reports get a "visible" count now and the
// renderer writes the real count over it once its query has finished (a frame or two later): the
// game uses a fresh report slot per query, so an unfinished slot must not read as 0 (objects culled
// for a frame: owner run visible_06, flicker and popping). Without a renderer there are no real counts:
// occlusion queries (type 1, ZPASS_PIXEL_CNT) report "visible" so nothing gets culled, and
// the ZCULL statistics (types 2-5) report 0.
constexpr u32 kVisibleSamples = 0x10000;
void write_report(Core& c, u32 arg) {
    u32 type = arg >> 24, offset = arg & 0xFFFFFF;
    u32 addr = dma_addr(c, c.st.regs[NV4097_SET_CONTEXT_DMA_REPORT / 4], offset, "report");
    if (!mem::is_committed(addr) || !mem::is_committed(addr + 15)) fatal("rsx: report %u written to unmapped memory %08X", type, addr);
    using namespace std::chrono;
    static const auto t0 = steady_clock::now();
    u64 ns = u64(duration_cast<nanoseconds>(steady_clock::now() - t0).count()) + 1;
    // The reported clock runs at a quarter of real time (RFOM_RSX_TIME_SCALE=<0..1>; 1 = real time).
    // These timestamps are when the FIFO thread reaches the method, so the game's "GPU time" per
    // frame is the renderer thread's (CPU-bound, 17-24 ms in heavy R2 scenes); R2's load governor
    // (dynamic resolution 1280x704 <-> 1152x640, object detail) then sat at its threshold: low
    // resolution, and the detail level flipping several times a second with the camera still
    // (live run 121, captures 34888-93: the watchtower's windows, ~220 draws; the "distant" and
    // "near-object" flicker). At 0.25 (live run 122): 1280x704, full detail, no flicker.
    static const double scale = [] {
        const char* e = std::getenv("RFOM_RSX_TIME_SCALE");
        const double v = e ? std::atof(e) : 0.25;
        log(Log::Info, "rsx: report timestamps run at %g x real time (RFOM_RSX_TIME_SCALE)", v > 0.0 && v < 1.0 ? v : 1.0);
        return v > 0.0 && v < 1.0 ? v : 1.0;
    }();
    if (scale != 1.0) ns = u64(double(ns) * scale) + 1;
    u32 value = type == 1 ? kVisibleSamples : 0;
    if (type < 1 || type > 5) {
        static std::set<u32> warned;
        if (warned.insert(type).second) log(Log::Warn, "rsx: report type %u is not implemented (writing 0)", type);
    }
    u8* p = B() + addr;
    write_be32(p + 8, value);  // (occlusion: "visible" until the renderer writes the real count over it)
    write_be32(p + 12, 0);
    std::atomic_thread_fence(std::memory_order_release);  // timestamp last: the CPU polls it
    write_be32(p, u32(ns >> 32));
    write_be32(p + 4, u32(ns));
    // (after the timestamp: the renderer keeps it, and writes the real count only while the slot
    // still holds this report)
    if (type == 1 && c.backend) c.backend->occlusion_report(addr);
}

} // namespace

Core::Core() { reset(st); }

void Core::reset(State& s) {
    for (auto& a : s.vertex_attr) a[0] = a[1] = a[2] = 0.0f, a[3] = 1.0f;
    // The DMA objects the console binds when it sets a context up for cellGcmInit, before the game's
    // first command. Insomniac's, Ninja Theory's and Guerrilla's engines set every one they use; PSGL
    // (Dead Space Extraction, 2026-11-11: an NV308A upload with the NV3062 destination never written,
    // dse_boot01) relies on them. Local memory = 0xFEED0000, main memory (IO) = 0xFEED0001.
    constexpr u32 kLocal = CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER, kMain = CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER;
    auto set = [&](u32 reg, u32 v) { s.regs[reg / 4] = v; };
    set(0x0184, kLocal); set(0x0188, kMain);    // NV4097 DMA A / B (textures: local, main)
    set(0x018C, kLocal); set(0x0194, kLocal);   // colour B, colour A
    set(0x0198, kLocal);                        // zeta
    set(0x019C, kLocal); set(0x01A0, kMain);    // vertex A / B
    set(0x01B4, kLocal); set(0x01B8, kLocal);   // colour C / D
    set(kSub0039 | 0x0184, kMain); set(kSub0039 | 0x0188, kLocal);  // NV0039 buffer in (main) -> out (local)
    set(kSub3062 | 0x0184, kLocal); set(kSub3062 | 0x0188, kLocal); // NV3062 source / destination
    s.s2d_dma_dst = kLocal;
    set(kSub3089 | 0x0184, kLocal);             // NV3089 source image
    // Rasteriser state PSGL also leaves at the context's start values (2026-11-11: every culled draw of
    // Extraction had FRONT_FACE 0 and lost its front faces): cull face BACK, front face CCW.
    set(0x1830, 0x0405);
    set(0x1834, 0x0901);
}

// Immediate-mode vertex data: the values become the attribute's current value; completing
// attribute 0 (the position, written last by libgcm) emits a vertex with every current value.
// `width`: the component count of the method used (1F / 2F / 3F / 4F …). The hardware fills the
// components a narrower method does not write with (0, 0, 0, 1): R2's full-screen composite
// writes its quad with 2F after the HUD's 3D distance markers left z = 55 in the register; with
// the stale z the quad was clipped, the display buffer kept its previous image and the world
// flickered between two camera positions (owner's "jumps back and forth", 2026-10-26).
void Core::vertex_data(u32 attr, u32 first, const float* v, u32 n, bool last_word, u32 width) {
    for (u32 k = 0; k < n && first + k < 4; k++) st.vertex_attr[attr][first + k] = v[k];
    if (last_word)
        for (u32 k = width; k < 4; k++) st.vertex_attr[attr][k] = k == 3 ? 1.0f : 0.0f;
    if (attr == 0 && last_word && in_draw_) {
        const float* all = &st.vertex_attr[0][0];
        draw_.immediate.insert(draw_.immediate.end(), all, all + 64);
    }
}

void Core::method(u32 reg, u32 arg) {
    if (capture_active()) [[unlikely]] capture_on_method(*this, reg, arg);
    if (hle::rsx_survey_on()) [[unlikely]] {
        hle::rsx_survey_method(reg, arg);
        if (reg == kFlipMethod) hle::rsx_survey_flip();
    }
    if (reg < 0x10000) st.regs[reg / 4] = arg;
    if (reg >= 0x2000 && reg != kFlipMethod) { transfer_version_++; method_2d(*this, reg, arg); return; }
    if (reg >= NV4097_SET_TRANSFORM_PROGRAM && reg < NV4097_SET_TRANSFORM_PROGRAM + 0x80) {
        u32 i = (st.vp_load % kVpSlots) * 4 + st.vp_word;
        st.vp_mem[i] = arg;
        vp_version_++;
        if (++st.vp_word == 4) { st.vp_word = 0; st.vp_load++; }
        return;
    }
    if (reg >= NV4097_SET_TRANSFORM_CONSTANT && reg < NV4097_SET_TRANSFORM_CONSTANT + 0x80) {
        // Constants loaded between the draw commands of one BEGIN_END apply to the commands after
        // them: the ranges so far are drawn first (the game instances grass this way: 506 index
        // ranges with 23 constant uploads in one BEGIN_END; at END they were all drawn with the
        // last instance's constants).
        if (in_draw_ && (!draw_.arrays.empty() || !draw_.indexed.empty())) {
            if (backend) backend->draw(*this, draw_);
            draw_.arrays.clear();
            draw_.indexed.clear();
        }
        u32 slot = st.const_load + st.const_word / 4;
        if (slot < 468) st.constants[slot * 4 + st.const_word % 4] = arg;
        const_version_++;
        st.const_word++;
        return;
    }
    if (reg >= 0x1500 && reg < 0x1D00) {  // immediate-mode vertex data
        float f = std::bit_cast<float>(arg);
        if (reg >= 0x1880 && reg < 0x1900) { u32 i = (reg - 0x1880) / 4; vertex_data(i / 2, i % 2, &f, 1, i % 2 == 1, 2); return; }  // 2F
        if (reg >= 0x1C00) { u32 i = (reg - 0x1C00) / 4; vertex_data(i / 4, i % 4, &f, 1, i % 4 == 3, 4); return; }               // 4F
        if (reg >= 0x1940 && reg < 0x1980) {                                                                                         // 4UB
            float v[4] = {float(arg & 0xFF) / 255.0f, float((arg >> 8) & 0xFF) / 255.0f, float((arg >> 16) & 0xFF) / 255.0f,
                          float(arg >> 24) / 255.0f};
            vertex_data((reg - 0x1940) / 4, 0, v, 4, true, 4);
            return;
        }
        // 3F: 16 bytes per attribute (x, y, z, pad): R2's full-screen passes write attribute 1 at
        // 0x1510-0x1518, which /12 put into attributes 1-2 (texture coordinates shifted by one
        // component: the in-place AA resolve read garbage, level 1 came out as a garbled strip)
        if (reg < 0x1600) { u32 i = (reg - 0x1500) / 4; if (i % 4 < 3) vertex_data(i / 4, i % 4, &f, 1, i % 4 == 2, 3); return; }
        if (reg >= 0x1900 && reg < 0x1940) {  // 2S: x in the low half, y in the high half (unnormalized)
            float v[2] = {float(s16(arg & 0xFFFF)), float(s16(arg >> 16))};
            vertex_data((reg - 0x1900) / 4, 0, v, 2, true, 2);
            return;
        }
        if (reg >= 0x1980 && reg < 0x1A00) {  // 4S: two words (x, y) (z, w)
            u32 i = (reg - 0x1980) / 4;
            float v[2] = {float(s16(arg & 0xFFFF)), float(s16(arg >> 16))};
            vertex_data(i / 2, (i % 2) * 2, v, 2, i % 2 == 1, 4);
            return;
        }
    }
    if (reg >= 0x1E40 && reg < 0x1E80) { float f = std::bit_cast<float>(arg); vertex_data((reg - 0x1E40) / 4, 0, &f, 1, true, 1); return; }  // 1F
    switch (reg) {
    case NV4097_DRAW_ARRAYS: if (in_draw_) draw_.arrays.push_back({arg & 0xFFFFFF, (arg >> 24) + 1}); break;
    case NV4097_DRAW_INDEX_ARRAY: if (in_draw_) draw_.indexed.push_back({arg & 0xFFFFFF, (arg >> 24) + 1}); break;
    case NV4097_INLINE_ARRAY: if (in_draw_) { draw_.inline_data.push_back(arg); draw_.inline_words++; } break;
    case NV4097_CLEAR_SURFACE:
        strace::ev('C', nullptr, arg, st.regs[0x210 / 4]);
        if (backend) backend->clear(*this, arg);
        break;
    case NV4097_SET_TRANSFORM_PROGRAM_LOAD: st.vp_load = arg; st.vp_word = 0; break;
    case NV4097_SET_TRANSFORM_CONSTANT_LOAD: st.const_load = arg; st.const_word = 0; break;
    case NV4097_SET_BEGIN_END:
        if (arg) {
            st.draws++;
            for (const DisplayBuffer& d : st.display)
                if (d.width && st.regs[0x210 / 4] == d.offset) { display_draws_++; break; }  // SURFACE_COLOR_AOFFSET
            // cleared, not replaced: the vectors keep their capacity (no allocation per draw)
            draw_.arrays.clear();
            draw_.indexed.clear();
            draw_.immediate.clear();
            draw_.inline_data.clear();
            draw_.inline_words = 0;
            draw_.prim = arg;
            in_draw_ = true;
        } else if (in_draw_) {
            in_draw_ = false;
            strace::ev('D', nullptr, u32(st.draws), st.regs[0x210 / 4]);  // (RFOM_SYNC_TRACE: a draw, the colour target's offset)
            if (backend) backend->draw(*this, draw_);
        }
        break;
    case NV4097_GET_REPORT: write_report(*this, arg); break;
    case 0x17C8:  // NV4097_CLEAR_REPORT_VALUE: 1 = ZPASS_PIXEL_CNT (the occlusion count)
        if (arg == 1 && backend) backend->occlusion_clear();
        break;
    case NV406E_SET_REFERENCE: write_be32(B() + cfg.control + 8, arg); break;
    case NV406E_SEMAPHORE_OFFSET:
    case NV4097_SET_SEMAPHORE_OFFSET: st.semaphore_offset = arg; break;
    case NV406E_SEMAPHORE_ACQUIRE: {
        if (replay) {
            // The capture holds memory as the game saw it; a mismatch means the capture is incomplete.
            u32 v = read_be32(B() + semaphore_addr(*this, kCtxSemaphore406E, st.regs[NV406E_SEMAPHORE_OFFSET / 4]));
            if (v != arg) log(Log::Warn, "rsx replay: semaphore acquire at +0x%X wants %08X, label is %08X", st.semaphore_offset, arg, v);
            break;
        }
        ft::Scope ft_scope(ft::Acquire);
        auto start = std::chrono::steady_clock::now();
        bool warned = false, waited = false;
        while (read_be32(B() + semaphore_addr(*this, kCtxSemaphore406E, st.regs[NV406E_SEMAPHORE_OFFSET / 4])) != arg) {
            if (!waited) strace::ev('A', nullptr, st.semaphore_offset, arg);
            waited = true;
            if (!warned && std::chrono::steady_clock::now() - start > std::chrono::seconds(2)) {
                log(Log::Warn, "rsx: waiting for label at +0x%X to become %08X (is %08X)", st.semaphore_offset, arg,
                    read_be32(B() + semaphore_addr(*this, kCtxSemaphore406E, st.regs[NV406E_SEMAPHORE_OFFSET / 4])));
                warned = true;
            }
            std::this_thread::yield();
        }
        if (waited) strace::ev('a', nullptr, st.semaphore_offset, arg);
        ft::g_acquire_wait_ns = waited ? u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()) : 0;
        if (waited && backend) backend->acquired_after_wait(*this);
        break;
    }
    case NV406E_SEMAPHORE_RELEASE:
    case NV4097_TEXTURE_READ_SEMAPHORE_RELEASE:
        strace::ev('R', nullptr, st.semaphore_offset, arg);
        std::atomic_thread_fence(std::memory_order_release);
        if (reg == NV406E_SEMAPHORE_RELEASE)
            write_be32(B() + semaphore_addr(*this, kCtxSemaphore406E, st.regs[NV406E_SEMAPHORE_OFFSET / 4]), arg);
        else
            write_be32(B() + semaphore_addr(*this, kCtxSemaphore4097, st.regs[NV4097_SET_SEMAPHORE_OFFSET / 4]), arg);
        break;
    case NV4097_BACK_END_WRITE_SEMAPHORE_RELEASE:
        strace::ev('R', nullptr, st.semaphore_offset, arg);
        // The back end swaps the colour bytes of the value it writes.
        std::atomic_thread_fence(std::memory_order_release);
        write_be32(B() + semaphore_addr(*this, kCtxSemaphore4097, st.regs[NV4097_SET_SEMAPHORE_OFFSET / 4]),
                   (arg & 0xFF00FF00) | ((arg & 0xFF) << 16) | ((arg >> 16) & 0xFF));
        break;
    case kFlipMethod:
        st.flips++;
        last_display_draws_ = display_draws_;
        display_draws_ = 0;
        if (on_flip) on_flip(*this, arg & 7);
        capture_after_flip(*this);
        break;
    }
}

} // namespace rfom::rsx

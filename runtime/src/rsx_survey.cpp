// RSX survey (debugging aid for planning the Direct3D 12 backend). Enabled with
// RFOM_RSX_SURVEY=<dir>: the FIFO thread reports every method it executes, and this
// records how the game renders — method counts (all subchannels), the state each draw
// uses (primitive, surface, programs, textures, vertex formats), and every distinct
// vertex/fragment program binary (written to <dir> as vp_*.bin / fp_*.bin). A text
// report is rewritten to <dir>/report.txt every few seconds. The binaries are the
// game's own data: keep <dir> under gamedata/ (never committed).
#include "modules.hpp"
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace rfom::hle {

namespace {

namespace fs = std::filesystem;

constexpr u32 kVpSlots = 544;  // vertex program slots, as rsx::kVpSlots (rsx_core.hpp)

// NV4097 (3D) methods, subchannel 0
enum : u32 {
    SET_OBJECT = 0x0000,
    SURFACE_CLIP_H = 0x0200, SURFACE_CLIP_V = 0x0204, SURFACE_FORMAT = 0x0208, SURFACE_PITCH_A = 0x020C,
    SURFACE_COLOR_AOFFSET = 0x0210, SURFACE_ZETA_OFFSET = 0x0214, SURFACE_COLOR_TARGET = 0x0220,
    SHADER_PROGRAM = 0x08E4, TRANSFORM_PROGRAM = 0x0B80, VERTEX_DATA_ARRAY_OFFSET = 0x1680,
    VERTEX_DATA_ARRAY_FORMAT = 0x1740, BEGIN_END = 0x1808, DRAW_ARRAYS = 0x1814, INLINE_ARRAY = 0x1818,
    INDEX_ARRAY_DMA = 0x1820, DRAW_INDEX_ARRAY = 0x1824, TEXTURE_OFFSET = 0x1A00, TEXTURE_FORMAT = 0x1A04,
    TEXTURE_CONTROL0 = 0x1A0C, TEXTURE_IMAGE_RECT = 0x1A18, SHADER_CONTROL = 0x1D60, TRANSFORM_PROGRAM_LOAD = 0x1E9C,
    TRANSFORM_PROGRAM_START = 0x1EA0, VERTEX_ATTRIB_INPUT_MASK = 0x1FF0, VERTEX_ATTRIB_OUTPUT_MASK = 0x1FF4,
};

struct Survey {
    bool on = false;
    fs::path dir;
    u32 local_base = 0, io_base = 0;
    std::mutex m;
    std::vector<u32> regs = std::vector<u32>(0x10000 / 4);
    std::map<u32, u64> method_counts;
    std::map<u32, std::set<u32>> objects;           // subchannel -> SET_OBJECT handles
    std::vector<u32> vp_mem = std::vector<u32>(kVpSlots * 4);
    u32 vp_load = 0, vp_word = 0;
    std::map<std::string, u64> draw_states;         // state key -> draws
    std::map<u64, u64> fp_seen, vp_seen;            // program hash -> draws
    std::map<u32, u64> tex_formats, surf_formats, prims, vtx_formats, draw_kinds;
    std::map<std::string, u64> tile_calls;
    u64 draws = 0, flips = 0, methods = 0;
    u32 pending_kind = 0, begin_prim = 0;
    std::chrono::steady_clock::time_point last_report{};
} s;

using Clock = std::chrono::steady_clock;

u64 fnv(const u8* p, size_t n) {
    u64 h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

void write_file(const fs::path& p, const void* data, size_t n) {
    std::ofstream f(p, std::ios::binary);
    f.write(static_cast<const char*>(data), std::streamsize(n));
}

// Fragment program at (location, offset): 16-byte instructions with the 16-bit halves of
// each word swapped; bit 0 of (swapped) word 0 ends the program. An instruction reading
// an inline constant (any source of type 2) is followed by the 16-byte constant.
u64 capture_fp(u32 v) {
    u32 loc = v & 3, off = v & ~3u;
    u32 addr = (loc == 2 ? s.io_base : s.local_base) + off;
    std::vector<u8> code;
    for (u32 i = 0; i < 1024; i++) {
        u32 a = addr + u32(code.size());
        if (!mem::is_committed(a) || !mem::is_committed(a + 15)) break;
        const u8* p = mem::base() + a;
        code.insert(code.end(), p, p + 16);
        auto word = [&](int k) { u32 w = read_be32(p + 4 * k); return (w >> 16) | (w << 16); };
        bool constant = false;
        for (int k = 1; k <= 3; k++) if ((word(k) & 3) == 2) constant = true;
        if (constant) {
            if (!mem::is_committed(a + 31)) break;
            code.insert(code.end(), p + 16, p + 32);
        }
        if (word(0) & 1) break;
    }
    u64 h = fnv(code.data(), code.size());
    if (!s.fp_seen.count(h)) {
        char name[48];
        std::snprintf(name, sizeof name, "fp_%016llx.bin", (unsigned long long)h);
        write_file(s.dir / name, code.data(), code.size());
    }
    return h;
}

// Vertex program from TRANSFORM_PROGRAM_START: 4-word instructions, bit 0 of word 3 ends it.
u64 capture_vp(u32 start) {
    std::vector<u8> code;
    for (u32 slot = start; slot < kVpSlots; slot++) {
        for (int k = 0; k < 4; k++) {
            u32 w = s.vp_mem[slot * 4 + k];
            u8 b[4] = {u8(w >> 24), u8(w >> 16), u8(w >> 8), u8(w)};
            code.insert(code.end(), b, b + 4);
        }
        if (s.vp_mem[slot * 4 + 3] & 1) break;
    }
    u64 h = fnv(code.data(), code.size());
    if (!s.vp_seen.count(h)) {
        char name[48];
        std::snprintf(name, sizeof name, "vp_%016llx.bin", (unsigned long long)h);
        write_file(s.dir / name, code.data(), code.size());
    }
    return h;
}

void on_draw(u32 kind) {
    s.draws++;
    s.draw_kinds[kind]++;
    u32 prim = s.begin_prim;
    s.prims[prim]++;
    u32 surf = s.regs[SURFACE_FORMAT / 4];
    s.surf_formats[(surf & 0xFFFF) | (s.regs[SURFACE_COLOR_TARGET / 4] << 16)]++;
    u64 fp = capture_fp(s.regs[SHADER_PROGRAM / 4]);
    u64 vp = capture_vp(s.regs[TRANSFORM_PROGRAM_START / 4]);
    s.fp_seen[fp]++;
    s.vp_seen[vp]++;
    char key[512];
    int n = std::snprintf(key, sizeof key, "prim %u surf %08X targets %X | vp %016llx fp %016llx | tex", prim, surf,
                          s.regs[SURFACE_COLOR_TARGET / 4], (unsigned long long)vp, (unsigned long long)fp);
    for (u32 t = 0; t < 16; t++) {
        u32 ctl = s.regs[(TEXTURE_CONTROL0 + 0x20 * t) / 4], fmt = s.regs[(TEXTURE_FORMAT + 0x20 * t) / 4];
        if (!(ctl & 0x80000000)) continue;
        s.tex_formats[(fmt >> 8) & 0xFF]++;
        n += std::snprintf(key + n, sizeof key - n, " %u:%02X/%X", t, (fmt >> 8) & 0xFF, (fmt >> 4) & 0xF);
    }
    n += std::snprintf(key + n, sizeof key - n, " | attr");
    u32 inputs = s.regs[VERTEX_ATTRIB_INPUT_MASK / 4];
    for (u32 a = 0; a < 16; a++) {
        u32 f = s.regs[(VERTEX_DATA_ARRAY_FORMAT + 4 * a) / 4];
        if (!(inputs & (1u << a)) || !(f & 0xF0)) continue;
        s.vtx_formats[f & 0xFF]++;
        n += std::snprintf(key + n, sizeof key - n, " %u:%02X", a, f & 0xFF);
    }
    s.draw_states[key]++;
}

void report() {
    std::FILE* f = std::fopen((s.dir / "report.txt").string().c_str(), "w");
    if (!f) return;
    std::fprintf(f, "flips %llu, draws %llu, methods %llu\n\n", (unsigned long long)s.flips, (unsigned long long)s.draws,
                 (unsigned long long)s.methods);
    std::fprintf(f, "objects per subchannel:\n");
    for (auto& [sub, hs] : s.objects) {
        std::fprintf(f, "  %u:", sub);
        for (u32 h : hs) std::fprintf(f, " %08X", h);
        std::fprintf(f, "\n");
    }
    std::fprintf(f, "\nmethods (subchannel<<13 | method): count\n");
    for (auto& [r, c] : s.method_counts) std::fprintf(f, "  %04X %llu\n", r, (unsigned long long)c);
    auto dump = [&](const char* title, const std::map<u32, u64>& m) {
        std::fprintf(f, "\n%s:\n", title);
        for (auto& [k, c] : m) std::fprintf(f, "  %08X %llu\n", k, (unsigned long long)c);
    };
    dump("draw kinds (method)", s.draw_kinds);
    dump("primitives (BEGIN_END)", s.prims);
    dump("surface format | color target << 16", s.surf_formats);
    dump("texture formats (FORMAT bits 15-8)", s.tex_formats);
    dump("vertex array formats (FORMAT bits 7-0)", s.vtx_formats);
    std::fprintf(f, "\nprograms: %zu vertex, %zu fragment\n", s.vp_seen.size(), s.fp_seen.size());
    std::fprintf(f, "\ntile/zcull setup:\n");
    for (auto& [k, c] : s.tile_calls) std::fprintf(f, "  %s x%llu\n", k.c_str(), (unsigned long long)c);
    std::fprintf(f, "\ndraw states (%zu distinct):\n", s.draw_states.size());
    for (auto& [k, c] : s.draw_states) std::fprintf(f, "  %6llu  %s\n", (unsigned long long)c, k.c_str());
    std::fclose(f);
}

} // namespace

void rsx_survey_init(u32 local_base, u32 io_base) {
    const char* d = std::getenv("RFOM_RSX_SURVEY");
    if (!d || !*d) return;
    std::lock_guard<std::mutex> lk(s.m);
    s.dir = d;
    std::error_code ec;
    fs::create_directories(s.dir, ec);
    s.local_base = local_base;
    s.io_base = io_base;
    s.on = true;
    log(Log::Info, "RSX survey: writing to %s", d);
}

bool rsx_survey_on() { return s.on; }

void rsx_survey_method(u32 reg, u32 arg) {
    std::lock_guard<std::mutex> lk(s.m);
    s.methods++;
    s.method_counts[reg]++;
    if ((reg & 0x1FFF) == SET_OBJECT) s.objects[reg >> 13].insert(arg);
    if (reg >= 0x2000) return;  // other subchannels: counted only
    if (reg < 0x10000) s.regs[reg / 4] = arg;
    if (reg == TRANSFORM_PROGRAM_LOAD) { s.vp_load = arg; s.vp_word = 0; }
    if (reg >= TRANSFORM_PROGRAM && reg < TRANSFORM_PROGRAM + 0x80) {
        u32 idx = (s.vp_load % kVpSlots) * 4 + s.vp_word;
        if (idx < s.vp_mem.size()) s.vp_mem[idx] = arg;
        if (++s.vp_word == 4) { s.vp_word = 0; s.vp_load++; }
    }
    // The draw words between BEGIN_END(prim) and BEGIN_END(0) form one draw: arrays, indexed
    // arrays, inline arrays, array elements (0x1800/0x1804) or immediate vertex data
    // (0x1880-0x1CFF, reported as kind 0x1880).
    if (reg == DRAW_ARRAYS || reg == DRAW_INDEX_ARRAY || reg == INLINE_ARRAY || reg == 0x1800 || reg == 0x1804)
        s.pending_kind = reg;
    else if (reg >= 0x1880 && reg < 0x1D00 && s.begin_prim && !s.pending_kind)
        s.pending_kind = 0x1880;
    if (reg == BEGIN_END && arg == 0 && s.pending_kind) {
        u32 kind = s.pending_kind;
        s.pending_kind = 0;
        on_draw(kind);
    }
    if (reg == BEGIN_END) s.begin_prim = arg;
}

void rsx_survey_flip() {
    std::lock_guard<std::mutex> lk(s.m);
    s.flips++;
    auto now = Clock::now();
    if (now - s.last_report > std::chrono::seconds(5)) {
        s.last_report = now;
        report();
    }
}

void rsx_survey_note(const char* what) {
    std::lock_guard<std::mutex> lk(s.m);
    s.tile_calls[what]++;
}

} // namespace rfom::hle

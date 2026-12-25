// rfom-rsx-replay: replays an RSX frame capture (--rsx-capture) without the game. The
// method stream runs through the same RSX core as the game, with memory restored to what
// each draw saw; flips present the display buffer in a window. At the end the core's
// state is compared with the state the game had after the frame.
//   rfom-rsx-replay <frame.rfc> [--headless] [--loops N] [--hold seconds] [--draws] [--programs dir] [--png out.png] [--no-render]
#include "rsx_core.hpp"
#include "rsx_d3d12.hpp"
#include "rsx_gpu.hpp"
#include "modules.hpp"
#include "rsx_program.hpp"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <bit>
#include <memory>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace rfom;

namespace {

struct Reader {
    std::vector<u8> d;
    size_t pos = 0;
    bool need(size_t n) const { return pos + n <= d.size(); }
    u32 u32le() { u32 v = u32(d[pos]) | u32(d[pos + 1]) << 8 | u32(d[pos + 2]) << 16 | u32(d[pos + 3]) << 24; pos += 4; return v; }
    u64 u64le() { u64 lo = u32le(); return lo | u64(u32le()) << 32; }
};

// Which part of the state differs (for the report).
std::string state_diff(const rsx::State& a, const rsx::State& b) {
    std::string out;
    u32 regs = 0, first_reg = 0;
    for (u32 i = 0; i < 0x10000 / 4; i++)
        if (a.regs[i] != b.regs[i] && !regs++) first_reg = i * 4;
    if (regs) out += "regs (" + std::to_string(regs) + ", first " + std::to_string(first_reg) + ") ";
    if (std::memcmp(a.vp_mem, b.vp_mem, sizeof a.vp_mem)) out += "vertex program memory ";
    if (std::memcmp(a.constants, b.constants, sizeof a.constants)) out += "vertex constants ";
    if (std::memcmp(a.vertex_attr, b.vertex_attr, sizeof a.vertex_attr)) out += "current vertex attributes ";
    if (a.flips != b.flips || a.draws != b.draws) out += "counters ";
    if (out.empty() && std::memcmp(&a, &b, sizeof a)) out = "other fields ";
    return out;
}

// --draws: one line per draw / clear with the state it uses (register values as the core has them).
struct DrawLister {
    u32 prim = 0, n_arrays = 0, n_indexed = 0, first = ~0u, count = 0, index_count = 0, inline_words = 0;
    u64 draws = 0;
    std::map<u32, u32> inside;  // other methods between BEGIN_END(prim) and BEGIN_END(0)
    std::string program_dir;    // --programs: vp_/fp_<hash>.bin of every draw (game data: gamedata/ only)
    void dump_programs(const rsx::Core& c) {
        auto fnv = [](const u8* p, size_t n) { u64 h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; } return h; };
        auto save = [&](const char* kind, const std::vector<u8>& b) {
            char name[64];
            std::snprintf(name, sizeof name, "/%s_%016llx.bin", kind, (unsigned long long)fnv(b.data(), b.size()));
            std::ofstream(program_dir + name, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
            std::printf("    program %s\n", name + 1);
        };
        std::vector<u8> vp;
        for (u32 slot = c.st.regs[0x1EA0 / 4] % rsx::kVpSlots; slot < rsx::kVpSlots; slot++) {
            for (int k = 0; k < 4; k++) { u32 w = c.st.vp_mem[slot * 4 + k]; u8 b[4] = {u8(w >> 24), u8(w >> 16), u8(w >> 8), u8(w)}; vp.insert(vp.end(), b, b + 4); }
            if (c.st.vp_mem[slot * 4 + 3] & 1) break;
        }
        save("vp", vp);
        u32 v = c.st.regs[0x8E4 / 4], addr = (v & 3) == 2 ? c.cfg.io_ea(v & ~3u) : rsx::kLocalBase + (v & ~3u);
        rsx::FragmentProgram fp = rsx::decode_fp(mem::base() + addr, 0x10000);
        save("fp", std::vector<u8>(mem::base() + addr, mem::base() + addr + fp.size));
    }
    // RFOM_TRACE_REGS="374,1EA8,..." (hex method offsets): print every write to them, in order
    std::set<u32> traced = [] {
        std::set<u32> s;
        if (const char* e = std::getenv("RFOM_TRACE_REGS"))
            for (const char* p = e; *p;) { char* end; s.insert(u32(std::strtoul(p, &end, 16))); p = *end ? end + 1 : end; }
        return s;
    }();
    void method(const rsx::Core& c, u32 reg, u32 arg) {
        const u32* r = c.st.regs;
        auto R = [&](u32 m) { return r[m / 4]; };
        // RFOM_TRACE_ALL="a:b": every method between draws a and b (draw numbers as listed)
        static const auto all = [] {
            std::pair<u64, u64> r{1, 0};
            if (const char* e = std::getenv("RFOM_TRACE_ALL")) std::sscanf(e, "%llu:%llu", &r.first, &r.second);
            return r;
        }();
        if (traced.count(reg) || (draws + 1 >= all.first && draws + 1 <= all.second)) std::printf("  set %04X = %08X\n", reg, arg);
        if (reg == 0x1D94) std::printf("  clear %02X (color %08X, depth/stencil %08X) surface %04X color @%08X zeta @%08X\n", arg, R(0x1D90),
                                       R(0x1D8C), R(0x208) & 0xFFFF, R(0x210), R(0x214));
        if (reg == rsx::NV4097_SET_BEGIN_END) {
            if (arg) { prim = arg; n_arrays = n_indexed = count = index_count = inline_words = 0; first = ~0u; return; }
            draws++;
            std::printf("  draw %llu: prim %u", (unsigned long long)draws, prim);
            if (n_arrays) std::printf(" arrays x%u first %u count %u", n_arrays, first, count);
            if (n_indexed) std::printf(" indexed x%u count %u (index @%08X type %08X)", n_indexed, index_count, R(0x181C), R(0x1820));
            if (inline_words) std::printf(" inline %u words", inline_words);
            for (auto& [m, k] : inside) std::printf(" [%04X x%u]", m, k);
            inside.clear();
            if (!program_dir.empty()) dump_programs(c);
            // RFOM_DUMP_VPMEM=<n>: vertex program memory at draw n, one line per slot (END flags)
            static const u64 dump_vpmem = std::getenv("RFOM_DUMP_VPMEM") ? std::strtoull(std::getenv("RFOM_DUMP_VPMEM"), nullptr, 10) : 0;
            // RFOM_DUMP_VPCONST=<n>[,<n>...]: vertex program constants at draw n (as floats)
            static const std::set<u64> dump_vpconst = [] {
                std::set<u64> s;
                if (const char* e = std::getenv("RFOM_DUMP_VPCONST"))
                    for (const char* p = e; *p;) {
                        char* end;
                        s.insert(std::strtoull(p, &end, 10));
                        p = *end ? end + 1 : end;
                    }
                return s;
            }();
            if (dump_vpconst.count(draws))  // (this draw's own constants; draws + 1 printed the previous draw's)
                for (u32 s = 0; s < 468; s++)
                    std::printf("    c[%3u] %12g %12g %12g %12g  %08X%08X%08X%08X\n", s, std::bit_cast<float>(c.st.constants[s * 4]),
                                std::bit_cast<float>(c.st.constants[s * 4 + 1]), std::bit_cast<float>(c.st.constants[s * 4 + 2]),
                                std::bit_cast<float>(c.st.constants[s * 4 + 3]), c.st.constants[s * 4], c.st.constants[s * 4 + 1],
                                c.st.constants[s * 4 + 2], c.st.constants[s * 4 + 3]);
            if (draws + 1 == dump_vpmem)
                for (u32 s = 0; s < rsx::kVpSlots; s++)
                    std::printf("    vp[%3u] %08X %08X %08X %08X%s\n", s, c.st.vp_mem[s * 4], c.st.vp_mem[s * 4 + 1], c.st.vp_mem[s * 4 + 2],
                                c.st.vp_mem[s * 4 + 3], (c.st.vp_mem[s * 4 + 3] & 1) ? "  END" : "");
            std::printf("\n    surface %08X target %X color @%08X pitch %08X zeta @%08X clip %08X/%08X viewport %08X/%08X\n",
                        R(0x208), R(0x220), R(0x210), R(0x20C), R(0x214), R(0x200), R(0x204), R(0xA00), R(0xA04));
            std::printf("    vp start %u inputs %04X outputs %08X | fp %08X control %08X | blend %u %08X/%08X eq %08X | depth %u func %X write %u | cull %u face %X front %X\n",
                        R(0x1EA0), R(0x1FF0), R(0x1FF4), R(0x8E4), R(0x1D60), R(0x310), R(0x314), R(0x318), R(0x320), R(0xA74), R(0xA6C),
                        R(0xA70) & 1, R(0x183C), R(0x1830), R(0x1834));
            std::printf("    alpha test %u func %X ref %02X | aa control %08X | poly offset fill %u scale %g bias %g | branch bits %08X\n", R(0x304),
                        R(0x308), R(0x30C) & 0xFF, R(0x1D7C), R(0xA68), std::bit_cast<float>(R(0xA78)), std::bit_cast<float>(R(0xA7C)), R(0x1FF8));
            if (R(0x328) & 1)
                std::printf("    stencil func %X ref %02X mask %02X write %02X ops %X/%X/%X two-sided %u | depth write %u\n", R(0x330), R(0x334) & 0xFF,
                            R(0x338) & 0xFF, R(0x32C) & 0xFF, R(0x33C), R(0x340), R(0x344), R(0x348) & 1, R(0xA70) & 1);
            if ((R(0x328) & 1) && (R(0x348) & 1))  // (back face: func, ref, mask, write mask, fail / zfail / zpass)
                std::printf("    back stencil func %X ref %02X mask %02X write %02X ops %X/%X/%X\n", R(0x350), R(0x354) & 0xFF,
                            R(0x358) & 0xFF, R(0x34C) & 0xFF, R(0x35C), R(0x360), R(0x364));
            std::printf("    zminmax control %08X | clip min %g max %g | viewport scale z %g offset z %g\n", R(0x1D78), std::bit_cast<float>(R(0x394)),
                        std::bit_cast<float>(R(0x398)), std::bit_cast<float>(R(0xA38)), std::bit_cast<float>(R(0xA28)));
            std::printf("    shader window %08X (origin %s, height %u) | viewport scale x %g y %g offset x %g y %g\n", R(0x1D88),
                        ((R(0x1D88) >> 12) & 0xF) ? "bottom" : "top", R(0x1D88) & 0xFFF, std::bit_cast<float>(R(0xA30)),
                        std::bit_cast<float>(R(0xA34)), std::bit_cast<float>(R(0xA20)), std::bit_cast<float>(R(0xA24)));
            for (u32 t = 0; t < 16; t++) {
                u32 ctl0 = R(0x1A0C + 0x20 * t);
                if (!(ctl0 >> 31)) continue;  // texture unit disabled
                std::printf("    tex%u @%08X format %08X ctl0 %08X ctl1(remap) %08X filter %08X rect %08X addr %08X border %08X\n", t,
                            R(0x1A00 + 0x20 * t), R(0x1A04 + 0x20 * t), ctl0, R(0x1A10 + 0x20 * t), R(0x1A14 + 0x20 * t),
                            R(0x1A18 + 0x20 * t), R(0x1A08 + 0x20 * t), R(0x1A1C + 0x20 * t));
            }
            // RFOM_DUMP_DRAW=<n>: the first vertices (RFOM_DUMP_DRAW_N, default 6) of draw n's arrays (raw element values)
            static const u64 dump_draw = std::getenv("RFOM_DUMP_DRAW") ? std::strtoull(std::getenv("RFOM_DUMP_DRAW"), nullptr, 10) : 0;
            static const u32 dump_n = std::getenv("RFOM_DUMP_DRAW_N") ? u32(std::strtoul(std::getenv("RFOM_DUMP_DRAW_N"), nullptr, 10)) : 6;
            if (draws == dump_draw)
                for (u32 a = 0; a < 16; a++) {
                    u32 fmt = R(0x1740 + 4 * a), size = (fmt >> 4) & 0xF, type = fmt & 0xF, stride = (fmt >> 8) & 0xFF;
                    if (!size) continue;
                    u32 off = R(0x1680 + 4 * a), rel = (off & 0x7FFFFFFF) + R(0x1738);
                    if (!(off >> 31)) rel &= 0x0FFFFFFF;
                    u32 addr = (off >> 31) ? c.cfg.io_ea(rel) : rsx::kLocalBase + rel;
                    std::printf("    dump attr%u at %08X (type %u size %u stride %u):", a, addr, type, size, stride);
                    for (u32 v = 0; v < dump_n; v++) {
                        const u8* p = mem::base() + addr + v * stride;
                        std::printf(" [");
                        for (u32 k = 0; k < size; k++) {
                            if (type == 2) std::printf("%s%g", k ? " " : "", std::bit_cast<float>(read_be32(p + 4 * k)));
                            else if (type == 4 || type == 7) std::printf("%s%u", k ? " " : "", p[k]);
                            else std::printf("%s%d", k ? " " : "", int(s16(read_be16(p + 2 * k))));
                        }
                        std::printf("]");
                    }
                    std::printf("\n");
                }
            for (u32 a = 0; a < 16; a++) {
                u32 fmt = R(0x1740 + 4 * a);
                if (((fmt >> 4) & 0xF) == 0) continue;  // size 0: unused
                std::printf("    attr%u @%08X format %08X\n", a, R(0x1680 + 4 * a), fmt);
            }
            prim = 0;
            return;
        }
        if (!prim) return;
        if (reg != 0x1814 && reg != 0x1824 && reg != 0x1818) inside[reg]++;
        if (reg == 0x1814) { n_arrays++; first = std::min(first, arg & 0xFFFFFF); count += (arg >> 24) + 1; }
        else if (reg == 0x1824) { n_indexed++; index_count += (arg >> 24) + 1; }
        else if (reg == 0x1818) inline_words++;
    }
};

} // namespace

int main(int argc, char** argv) {
    std::string path;
    std::vector<std::string> more_paths;  // further captures replayed after `path` in the same process
    int loops = 1;
    bool gpu_wait = false;
    double hold = 0;
    bool list_draws = false, render = true;
    std::string png_path;  // --png: the last flip's display buffer as rendered
    std::string program_dir;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--headless") _putenv_s("RFOM_HEADLESS", "1");
        else if (a == "--sfo" && i + 1 < argc) rfom::hle::sfo_load(argv[++i]);  // the title's PARAM.SFO (button prompts are per title)
        else if (a == "--loops" && i + 1 < argc) loops = std::atoi(argv[++i]);
        else if (a == "--gpu") gpu_wait = true;  // wait for the GPU after each loop: loop time = CPU + GPU
        else if (a == "--hold" && i + 1 < argc) hold = std::atof(argv[++i]);
        else if (a == "--draws") list_draws = true;
        else if (a == "--png" && i + 1 < argc) png_path = argv[++i];
        else if (a == "--no-render") render = false;
        else if (a == "--programs" && i + 1 < argc) { list_draws = true; program_dir = argv[++i]; }
        else if (path.empty()) path = a;
        else if (a.size() > 4 && a.compare(a.size() - 4, 4, ".rfc") == 0) more_paths.push_back(a);  // replayed after `path`, same renderer
        else { std::fprintf(stderr, "unknown argument: %s\n", a.c_str()); return 2; }
    }
    if (path.empty()) { std::fprintf(stderr, "usage: rfom-rsx-replay <frame.rfc> [more.rfc ...] [--headless] [--loops N] [--hold seconds] [--draws]\n"); return 2; }
    // RFOM_PROFILE="start:seconds[:hz]" samples the replay thread as it does the game's FIFO
    // thread (renderer CPU cost of a captured frame; use --loops to fill the window)
    prof::init();
    prof::thread_begin("replay");
    // Several captures: each is replayed `loops` times in turn with the renderer's surfaces and
    // textures kept from the previous one (the live situation: a frame starts with the surfaces
    // the previous frame left; a single capture's replay starts from nothing).
    rsx::Renderer* renderer = nullptr;
    rsx::Core* shared_core = nullptr;
    int failed = 0;
    std::vector<u32> image;
    u32 image_w = 0, image_h = 0;
    std::vector<std::string> all_paths{path};
    all_paths.insert(all_paths.end(), more_paths.begin(), more_paths.end());
    for (size_t file_index = 0; file_index < all_paths.size(); file_index++) {
    path = all_paths[file_index];
    Reader r;
    {
        std::ifstream in(path, std::ios::binary);
        if (!in) { std::fprintf(stderr, "cannot open %s\n", path.c_str()); return 2; }
        r.d.assign(std::istreambuf_iterator<char>(in), {});
    }
    if (!r.need(8 + 4 * 6 + 8) || std::memcmp(r.d.data(), "RFOMCAP1", 8)) { std::fprintf(stderr, "not an RSX capture\n"); return 2; }
    r.pos = 8;
    u32 version = r.u32le(), state_size = r.u32le();
    // Version 2 = 512 vertex program slots: converted on load (vp_mem grows, the rest moves up).
    constexpr size_t kVpBytesV2 = rsx::kCaptureVpSlotsV2 * 16, kVpOffset = offsetof(rsx::State, vp_mem);
    const bool v2 = version == 2 && state_size == sizeof(rsx::State) - (rsx::kVpSlots - rsx::kCaptureVpSlotsV2) * 16;
    if (!v2 && (version != rsx::kCaptureVersion || state_size != sizeof(rsx::State))) {
        std::fprintf(stderr, "capture version %u / state size %u does not match this build (%u / %zu)\n", version, state_size,
                     rsx::kCaptureVersion, sizeof(rsx::State));
        return 2;
    }
    auto load_state = [&](const u8* p, rsx::State& s) {
        if (!v2) { std::memcpy(&s, p, sizeof s); return; }
        u8* d = reinterpret_cast<u8*>(&s);
        std::memset(d, 0, sizeof s);
        std::memcpy(d, p, kVpOffset + kVpBytesV2);
        std::memcpy(d + kVpOffset + rsx::kVpSlots * 16, p + kVpOffset + kVpBytesV2, state_size - kVpOffset - kVpBytesV2);
    };
    if (v2) std::fprintf(stderr, "capture format 2 (512 vertex program slots): converted; programs that wrapped there stay wrapped\n");
    if (!shared_core) shared_core = new rsx::Core;
    rsx::Core& core = *shared_core;
    const u32 io_address = r.u32le(), io_size = r.u32le(), control = r.u32le(), labels = r.u32le();
    if (file_index == 0) {
        core.cfg.io_address = io_address;
        core.cfg.io_size = io_size;
        core.cfg.control = control;
        core.cfg.labels = labels;
    } else if (io_address != core.cfg.io_address || io_size != core.cfg.io_size || control != core.cfg.control || labels != core.cfg.labels) {
        std::fprintf(stderr, "%s: a different GCM configuration than the first capture\n", path.c_str());
        return 2;
    }
    u64 first_flip = r.u64le();
    auto* start_state = new rsx::State;
    load_state(&r.d[r.pos], *start_state);
    r.pos += state_size;
    // IO pages mapped outside the identity window (optional chunk; older captures have none)
    if (r.need(8) && r.d[r.pos] == u8(rsx::kChunkIoMap) && r.d[r.pos + 1] == 0 && r.d[r.pos + 2] == 0 && r.d[r.pos + 3] == 0) {
        r.u32le();
        const u32 n = r.u32le();
        if (!r.need(size_t(n) * 8) || n > 256) { std::fprintf(stderr, "%s: bad IO map chunk\n", path.c_str()); return 2; }
        for (u32 k = 0; k < n; k++) {
            const u32 page = r.u32le(), delta = r.u32le();
            if (page < 256) core.cfg.io_delta[page] = delta;
        }
    }
    const size_t stream = r.pos;

    if (file_index == 0) {
    // write watching as in the game: textures re-upload only when their memory was written
    // (without it every texture re-uploads every frame, which made --loops timings mostly uploads)
    if (!mem::init(true)) { std::fprintf(stderr, "cannot reserve guest memory\n"); return 2; }
    mem::commit(rsx::kLocalBase, rsx::kLocalSize);
    mem::commit(core.cfg.io_address, core.cfg.io_size);
    for (u32 p = 0; p < 256; p++)
        if (core.cfg.io_delta[p]) mem::commit(core.cfg.io_delta[p] + (p << 20), 1u << 20);
    mem::commit(core.cfg.control & ~0xFFFu, 0x1000);
    mem::commit(core.cfg.labels & ~0xFFFu, 0x1000);
    core.replay = true;
    // RFOM_PROFILE works here too (renderer profiling on a capture, e.g. with --loops 200)
    prof::init();
    prof::thread_begin("replay");
    // inline compiles: every draw is drawn, so the image and the end state check stay deterministic
    renderer = render ? rsx::Renderer::create(false) : nullptr;
    core.backend = renderer;
    }
    core.on_flip = [&](rsx::Core& c, u32 buffer) {
        if (list_draws) std::printf("flip %llu (buffer %u)\n", (unsigned long long)c.st.flips, buffer);  // (frames of a sequence capture)
        const rsx::DisplayBuffer& d = c.st.display[buffer];
        static bool display_ok = d.width && hle::present_init(d.width, d.height);
        bool drawn = renderer && renderer->flip(c, buffer, png_path.empty() ? nullptr : &image, &image_w, &image_h);
        u32 addr = rsx::kLocalBase + d.offset;
        if (!drawn && display_ok && d.width) hle::present_frame(mem::base() + addr, d.pitch, d.width, d.height);
        if (!drawn && !png_path.empty() && d.width) {  // not rendered: what memory holds
            image_w = d.width;
            image_h = d.height;
            image.assign(size_t(image_w) * image_h, 0);
            for (u32 y = 0; y < image_h; y++)
                for (u32 x = 0; x < image_w; x++) image[size_t(y) * image_w + x] = read_be32(mem::base() + addr + y * d.pitch + 4 * x);
        }
        // "{flip}" in the --png path (a sequence capture, RFOM_CAPTURE_SEQUENCE): every flip to its own PNG
        if (const size_t at = png_path.find("{flip}"); at != std::string::npos && !image.empty()) {
            std::string p = png_path;
            p.replace(at, 6, std::to_string(c.st.flips));
            rsx::write_png(p, image, image_w, image_h);
        }
    };

    DrawLister lister;
    lister.program_dir = program_dir;
    std::vector<char> chunk_same;  // per memory chunk: unchanged in the second loop
    // RFOM_REPLAY_POKE=<addr>:<float>[,...] (debugging): those 32-bit guest words hold the float (big-endian)
    // at the start of each loop and after every memory chunk that covers them. Heavenly Sword's eye adaptation
    // reads the previous frame's 1x1 F_X32 target, which a single-frame replay only has as stale memory (about
    // 0, five times the exposure): poking the settled value shows the frame as the game draws it (2026-11-04).
    static const std::vector<std::pair<u32, float>> pokes = [] {
        std::vector<std::pair<u32, float>> v;
        if (const char* e = std::getenv("RFOM_REPLAY_POKE"))
            for (const char* p = e; *p;) {
                char* q = nullptr;
                const u32 a = u32(std::strtoul(p, &q, 16));
                if (!q || *q != ':') break;
                v.push_back({a, std::strtof(q + 1, &q)});
                p = *q == ',' ? q + 1 : q;
            }
        return v;
    }();
    for (int loop = 0; loop < loops; loop++) {
        for (auto [pa, pv] : pokes)
            if (mem::is_committed(pa)) write_be32(mem::base() + pa, std::bit_cast<u32>(pv));
        core.st = *start_state;
        core.constants_changed();
        r.pos = stream;
        u64 methods = 0, mem_chunks = 0, mem_bytes = 0;
        bool ended = false;
        double mem_ms = 0;  // restoring memory chunks (the rest is method execution + rendering)
        u64 copied_bytes = 0;
        auto t0 = std::chrono::steady_clock::now();
        while (r.need(4) && !ended) {
            u32 kind = r.u32le();
            if (kind == rsx::kChunkMem) {
                if (!r.need(8)) break;
                u32 addr = r.u32le(), size = r.u32le();
                if (!r.need(size) || !mem::is_committed(addr) || !mem::is_committed(addr + size - 1)) {
                    std::fprintf(stderr, "bad memory chunk %08X+%X\n", addr, size);
                    return 1;
                }
                auto m0 = std::chrono::steady_clock::now();
                // later loops leave memory that already holds these bytes untouched: a write would
                // mark the pages written and re-upload every texture, which the game does not do.
                // The replay is deterministic: from the third loop on, the chunks the second loop
                // found unchanged are skipped without comparing (profiles then show the renderer).
                const size_t ci = size_t(mem_chunks);
                if (loop == 0) {
                    std::memcpy(mem::base() + addr, &r.d[r.pos], size);
                } else if (loop == 1 || ci >= chunk_same.size() || !chunk_same[ci]) {
                    const bool same = std::memcmp(mem::base() + addr, &r.d[r.pos], size) == 0;
                    if (!same) { std::memcpy(mem::base() + addr, &r.d[r.pos], size); copied_bytes += size; }
                    if (loop == 1) {
                        if (chunk_same.size() <= ci) chunk_same.resize(ci + 1, 0);
                        chunk_same[ci] = same;
                    }
                }
                mem_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m0).count();
                for (auto [pa, pv] : pokes)  // (RFOM_REPLAY_POKE: again after a chunk that covers it)
                    if (pa >= addr && pa + 4 <= u64(addr) + size) write_be32(mem::base() + pa, std::bit_cast<u32>(pv));
                // the renderer reuses vertex uploads from local memory only: local changes drop them
                if (u64(addr) + size > rsx::kLocalBase && addr < u64(rsx::kLocalBase) + 0x10000000) core.memory_changed();
                // RFOM_REPLAY_CHUNKS=1 (debugging): every memory chunk with the draw count before it
                static const bool list_chunks = std::getenv("RFOM_REPLAY_CHUNKS") != nullptr;
                if (list_chunks) std::printf("    chunk %08X+%X before draw %llu\n", addr, size, (unsigned long long)(core.st.draws - start_state->draws + 1));
                r.pos += size;
                mem_chunks++;
                mem_bytes += size;
            } else if (kind == rsx::kChunkMethod) {
                if (!r.need(8)) break;
                u32 reg = r.u32le(), arg = r.u32le();
                if (list_draws && loop == 0) lister.method(core, reg, arg);
                core.method(reg, arg);
                methods++;
            } else if (kind == rsx::kChunkEnd) {
                if (!r.need(state_size)) break;
                if (gpu_wait) rsx::gpu::wait(rsx::gpu::signal());  // --gpu: the loop's time includes the GPU's
                auto end_state = std::make_unique<rsx::State>();
                load_state(&r.d[r.pos], *end_state);
                // a v2 capture's game wrapped program uploads at 512 slots: its program memory cannot match
                if (v2) std::memcpy(end_state->vp_mem, core.st.vp_mem, sizeof end_state->vp_mem);
                double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                std::string diff = state_diff(core.st, *end_state);
                std::printf("%s replay %d of frame %llu: %llu methods, %llu draws, %llu memory chunks (%.1f MB) in %.1f ms (%.1f ms memory restore, %.1f MB changed); "
                            "end state %s\n",
                            diff.empty() ? "ok  " : "FAIL", loop + 1, (unsigned long long)first_flip, (unsigned long long)methods,
                            (unsigned long long)(core.st.draws - start_state->draws), (unsigned long long)mem_chunks,
                            double(mem_bytes) / (1 << 20), ms, mem_ms, double(copied_bytes) / (1 << 20), diff.empty() ? "matches the game" : ("differs: " + diff).c_str());
                if (!diff.empty()) failed++;
                ended = true;
            } else {
                std::fprintf(stderr, "unknown chunk kind %u at offset %zu\n", kind, r.pos - 4);
                return 1;
            }
        }
        if (!ended) { std::printf("FAIL capture is truncated (no END chunk)\n"); return 1; }
    }
    }  // each capture
    // RFOM_REPLAY_PEEK="addr:len[,addr:len]" (hex): guest memory after the replay, as big-endian
    // words and floats (engine data the capture carries, e.g. g_renderSettings 102B2280:100)
    if (const char* e = std::getenv("RFOM_REPLAY_PEEK"))
        for (const char* p = e; *p;) {
            char* end;
            u32 a = u32(std::strtoul(p, &end, 16)), n = *end == ':' ? u32(std::strtoul(end + 1, &end, 16)) : 0x40;
            if (!mem::is_committed(a)) std::printf("  %08X: not in the capture\n", a);
            for (u32 o = 0; o < n && mem::is_committed(a + o + 3); o += 4) {
                const u8* b = mem::base() + a + o;
                u32 w = u32(b[0]) << 24 | u32(b[1]) << 16 | u32(b[2]) << 8 | b[3];
                std::printf("  %08X +%03X: %08X %g\n", a + o, o, w, std::bit_cast<float>(w));
            }
            p = *end ? end + 1 : end;
        }
    if (!png_path.empty() && png_path.find("{flip}") != std::string::npos) {
        std::printf("frames written to %s\n", png_path.c_str());
    } else if (!png_path.empty()) {
        if (image.empty()) std::printf("no flip: nothing written to %s\n", png_path.c_str());
        else { rsx::write_png(png_path, image, image_w, image_h); std::printf("%ux%u frame written to %s\n", image_w, image_h, png_path.c_str()); }
    }
    if (hold > 0) std::this_thread::sleep_for(std::chrono::duration<double>(hold));
    std::fflush(stdout);
    std::_Exit(failed ? 1 : 0);
}

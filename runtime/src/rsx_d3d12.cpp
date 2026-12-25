// Direct3D 12 renderer (see rsx_d3d12.hpp).
//
// Per draw: the colour (and depth) surface is looked up in the surface cache (GPU textures
// keyed by RSX address, created from guest memory on first use); the vertex and fragment
// programs are translated (rsx_hlsl.cpp) and compiled once per program (in the game on worker
// threads, see CompilePool); vertex arrays or
// immediate-mode vertices and the index list (quads / fans / strips converted to lists) are
// copied into this frame's upload memory; the vertex shader fetches and byte-swaps
// attributes itself (vertex pulling); textures are uploaded (or a cached surface is sampled);
// pipeline states are cached by their state.
// Not implemented yet (each logged once, the draw is skipped): MRT, AA surfaces, colour
// formats other than (A|X)8R8G8B8, texture formats other than A8R8G8B8 / DXT1/3/5, cube and
// 3D textures, inline arrays, frequency dividers, stencil.
#include "rsx_d3d12.hpp"
#include "modules.hpp"
#include "rsx_gpu.hpp"
#include "rsx_hlsl.hpp"
#include "rsx_program.hpp"
#include <rfom/spu.hpp>
#include "rsx_shader_compiler.hpp"
#include "rsx_texpack.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstdarg>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#ifdef _WIN32
#include <intrin.h>
#endif
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace rfom {
// F5 / F6 / F7 in the game window (rsx_present_d3d12.cpp): bit 0 RTAO, 1 RTSHADOW, 2 RTREFLECT
// switched off while playing (A/B checks; the vertex store keeps recording)
std::atomic<u32> g_rt_off{0};
}

namespace rfom::rsx {

#ifdef _WIN32
namespace {

using gpu::release;

// Frames in flight. 3 was tried for the bay overlook (play runs 4 / 5, ~7 900 draws, 36-37 fps,
// the FIFO thread 22 % in gpu::wait): no change (the FIFO thread's own work, 19.4 ms per frame in
// draw calls, is the limit there), so 2 (one frame less latency).
constexpr u32 kSlots = 2;
constexpr u64 kChunkSize = 64ull << 20;    // upload memory chunk
// kSrvRing: shader-visible descriptors, split between the frames in flight, 16 per draw. 131,072
// (4,096 draws per frame) was too few: level 1 has 4,100-5,000-draw frames, whose last draws (the
// final passes into the display buffer) were skipped, so the screen showed an older frame — the
// view "snapped back" in heavy spots. The D3D12 limit for any tier is 1,000,000.
constexpr u32 kSrvCpu = 65536, kSrvRing = 786432, kSamplers = 2048, kRtvs = 1024, kDsvs = 256;
// kSrvReserve: kept free per slot for the passes after the draws; a draw that would leave less
// splits the frame into another command list (draw())
constexpr u32 kSrvReserve = 4096;
// root parameters of the game draws (init): 0-2 constants, 3 vertex data, 4 textures, 5-20 the
// samplers s0-s15, 21 the RT vertex store
constexpr u32 kRootSampler0 = 5, kRootRtVerts = 21;

// --- registers ---------------------------------------------------------------------------
enum : u32 {
    ALPHA_TEST_ENABLE = 0x0304, ALPHA_FUNC = 0x0308, ALPHA_REF = 0x030C, ANTI_ALIASING_CONTROL = 0x1D7C,
    CONTEXT_DMA_COLOR_A = 0x0194, CONTEXT_DMA_ZETA = 0x0198,
    SURFACE_CLIP_H = 0x0200, SURFACE_CLIP_V = 0x0204, SURFACE_FORMAT = 0x0208, SURFACE_PITCH_A = 0x020C,
    SURFACE_COLOR_AOFFSET = 0x0210, SURFACE_ZETA_OFFSET = 0x0214, SURFACE_COLOR_TARGET = 0x0220, SURFACE_PITCH_Z = 0x022C,
    BLEND_ENABLE = 0x0310, BLEND_SFACTOR = 0x0314, BLEND_DFACTOR = 0x0318, BLEND_COLOR = 0x031C, BLEND_EQUATION = 0x0320,
    COLOR_MASK = 0x0324, COLOR_MASK_MRT = 0x0370,
    SCISSOR_H = 0x08C0, SCISSOR_V = 0x08C4, SHADER_PROGRAM = 0x08E4,
    VIEWPORT_H = 0x0A00, VIEWPORT_V = 0x0A04, VIEWPORT_OFFSET = 0x0A20, VIEWPORT_SCALE = 0x0A30,
    DEPTH_FUNC = 0x0A6C, DEPTH_MASK = 0x0A70, DEPTH_TEST_ENABLE = 0x0A74,
    STENCIL_TEST_ENABLE = 0x0328, STENCIL_MASK = 0x032C, STENCIL_FUNC = 0x0330, STENCIL_FUNC_REF = 0x0334, STENCIL_FUNC_MASK = 0x0338,
    STENCIL_OP_FAIL = 0x033C, STENCIL_OP_ZFAIL = 0x0340, STENCIL_OP_ZPASS = 0x0344, TWO_SIDED_STENCIL_TEST_ENABLE = 0x0348,
    BACK_STENCIL_FUNC = 0x0350, BACK_STENCIL_OP_FAIL = 0x035C, BACK_STENCIL_OP_ZFAIL = 0x0360, BACK_STENCIL_OP_ZPASS = 0x0364,
    // (0x1840-0x187F is TEXTURE_CONTROL3; the game writes the offsets right before its decals)
    POLY_OFFSET_FILL_ENABLE = 0x0A68, POLYGON_OFFSET_SCALE = 0x0A78, POLYGON_OFFSET_BIAS = 0x0A7C,
    VERTEX_DATA_BASE_OFFSET = 0x1738, VERTEX_DATA_BASE_INDEX = 0x173C, FREQUENCY_DIVIDER_OPERATION = 0x1FC0,
    VERTEX_ARRAY_OFFSET = 0x1680, VERTEX_ARRAY_FORMAT = 0x1740,
    INDEX_ARRAY_ADDRESS = 0x181C, INDEX_ARRAY_DMA = 0x1820,
    CULL_FACE = 0x1830, FRONT_FACE = 0x1834, CULL_FACE_ENABLE = 0x183C,
    TEXTURE_CONTROL3 = 0x1840,
    TEXTURE_OFFSET = 0x1A00, TEXTURE_FORMAT = 0x1A04, TEXTURE_ADDRESS = 0x1A08, TEXTURE_CONTROL0 = 0x1A0C,
    TEXTURE_CONTROL1 = 0x1A10, TEXTURE_FILTER = 0x1A14, TEXTURE_IMAGE_RECT = 0x1A18, TEXTURE_BORDER_COLOR = 0x1A1C,
    SHADER_CONTROL = 0x1D60, ZMINMAX_CONTROL = 0x1D78, SHADER_WINDOW = 0x1D88, ZSTENCIL_CLEAR_VALUE = 0x1D8C, COLOR_CLEAR_VALUE = 0x1D90,
    RESTART_INDEX_ENABLE = 0x1DAC, RESTART_INDEX = 0x1DB0,
    // TRANSFORM_BRANCH_BITS follows the attribute input / output masks (the game writes it before
    // its particle draws, e.g. 0x321)
    TRANSFORM_PROGRAM_START = 0x1EA0, TRANSFORM_BRANCH_BITS = 0x1FF8, VERTEX_ATTRIB_INPUT_MASK = 0x1FF0,
};

std::string fmt_text(const char* f, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

u32 bswap(u32 x) { return (x >> 24) | ((x >> 8) & 0xFF00) | ((x << 8) & 0xFF0000) | (x << 24); }
float as_float(u32 x) { return std::bit_cast<float>(x); }

u64 fnv(const void* data, size_t n, u64 h = 1469598103934665603ull) {
    auto* p = static_cast<const u8*>(data);
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}
template <class T> u64 fnv_of(const T& v, u64 h = 1469598103934665603ull) { return fnv(&v, sizeof v, h); }
// 8 bytes per step (in-memory keys only; fnv stays for anything kept on disk): ~8x fewer
// multiplies than fnv on the per-draw sampler and state keys
u64 hash_words(const void* data, size_t n, u64 h = 0x9E3779B97F4A7C15ull) {
    auto* p = static_cast<const u8*>(data);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        u64 w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 32;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h ^ (h >> 29);
}

// The static RSX program set (Killzone 2, 2026-11-10: native first). RFOM_RSX_STATIC=<file> lists the programs
// found on the disc before any run (tools/discovery/StaticScan.java --keys: "vp" / "vp-suffix" <hash_words of
// the vertex program's words from its start>, "fp" <fp.key>). Every program the renderer meets is checked once;
// one the list lacks is a gap: logged (first 64) and counted in the renderer's stats line. Without the variable
// nothing is checked.
namespace static_set {
struct State {
    std::mutex mx;
    bool on = false;
    std::unordered_set<u64> vp, fp, seen_vp, seen_fp;
    u64 met[2] = {}, gaps[2] = {};
};
State& st() {
    static State s;
    static const bool loaded = [] {
        const char* path = std::getenv("RFOM_RSX_STATIC");
        if (!path || !*path) return false;
        std::FILE* f = std::fopen(path, "r");
        if (!f) { log(Log::Warn, "renderer: RFOM_RSX_STATIC %s cannot be read; no gap check", path); return false; }
        // "kind key" lines; '#' lines are comments (the list starts with one: a plain fscanf loop
        // stopped there and loaded nothing, kz2_boot04)
        char line[256], kind[16];
        unsigned long long key;
        while (std::fgets(line, sizeof line, f))
            if (line[0] != '#' && std::sscanf(line, "%15s %llx", kind, &key) == 2)
                (kind[0] == 'f' ? s.fp : s.vp).insert(u64(key));
        std::fclose(f);
        s.on = true;
        log(Log::Info, "renderer: static program set %s: %zu vertex keys (with suffixes), %zu fragment programs", path, s.vp.size(), s.fp.size());
        return true;
    }();
    (void)loaded;
    return s;
}
void note_vp(const u32* words, u32 n, u32 start) {
    State& s = st();
    if (!s.on) return;
    const u64 k = hash_words(words, size_t(n) * 16);
    std::lock_guard<std::mutex> lk(s.mx);
    if (!s.seen_vp.insert(k).second) return;
    s.met[0]++;
    if (s.vp.count(k)) return;
    if (s.gaps[0]++ < 64) log(Log::Info, "renderer: static set gap: vertex program %016llx (%u instructions at slot %u) was not found on the disc", (unsigned long long)k, n, start);
}
void note_fp(u64 key, u32 address, u32 size) {
    State& s = st();
    if (!s.on) return;
    std::lock_guard<std::mutex> lk(s.mx);
    if (!s.seen_fp.insert(key).second) return;
    s.met[1]++;
    if (s.fp.count(key)) return;
    if (s.gaps[1]++ < 64) log(Log::Info, "renderer: static set gap: fragment program %016llx (%u bytes at %08X) was not found on the disc", (unsigned long long)key, size, address);
}
void report() {
    State& s = st();
    if (!s.on) return;
    std::lock_guard<std::mutex> lk(s.mx);
    log(Log::Info, "renderer: static set: %llu of %llu vertex programs met were found statically, %llu of %llu fragment programs (gaps %llu / %llu)",
        (unsigned long long)(s.met[0] - s.gaps[0]), (unsigned long long)s.met[0], (unsigned long long)(s.met[1] - s.gaps[1]),
        (unsigned long long)s.met[1], (unsigned long long)s.gaps[0], (unsigned long long)s.gaps[1]);
}
bool on() {
    static const bool v = st().on;
    return v;
}
}  // namespace static_set

// Guest address of an offset in local memory or (main) in the IO space, through the IO page table.
u32 loc_addr(const Core& c, bool main, u32 off) { return main ? c.cfg.io_ea(off) : kLocalBase + off; }

// Compiled shaders on disk (userdata/shadercache), keyed by the generated HLSL itself, so any
// change to the generator or wrappers makes new entries.
std::filesystem::path shader_cache_file(const std::string& src, const char* profile) {
    u64 h = fnv(src.data(), src.size(), fnv(profile, std::strlen(profile)));
    char name[64];
    std::snprintf(name, sizeof name, "%s_%016llx.dxbc", profile, (unsigned long long)h);
    return std::filesystem::path(launch_options().user_root) / "shadercache" / name;
}
bool load_cached_shader(const std::string& src, const char* profile, std::vector<u8>& code) {
    // RFOM_DUMP_HLSL=<dir>: every shader source the renderer builds, as <profile>_<cache name>.hlsl
    // (translated game programs: keep the directory under gamedata/)
    if (const char* dir = std::getenv("RFOM_DUMP_HLSL")) {
        std::filesystem::path p = std::filesystem::path(dir) / (std::string(profile) + "_" + shader_cache_file(src, profile).filename().string() + ".hlsl");
        if (!std::filesystem::exists(p))
            if (std::ofstream out{p}) out << src;
    }
    if (std::ifstream in{shader_cache_file(src, profile), std::ios::binary}) {
        code.assign(std::istreambuf_iterator<char>(in), {});
        if (!code.empty()) return true;
    }
    return false;
}
// FXC, then the file (written under a temporary name and renamed: two compile threads may
// produce the same source, and a reader must never see half a file). Any thread.
bool compile_and_store(const std::string& src, const char* profile, std::vector<u8>& code, std::string& err) {
    namespace fs = std::filesystem;
    if (!compile_hlsl(src, "main", profile, code, err)) return false;
    fs::path file = shader_cache_file(src, profile), tmp = file;
    tmp += fmt_text(".%lu.tmp", (unsigned long)GetCurrentThreadId());
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream(tmp, std::ios::binary).write(reinterpret_cast<const char*>(code.data()), std::streamsize(code.size()));
    fs::rename(tmp, file, ec);
    if (ec) fs::remove(tmp, ec);
    return true;
}
bool cached_compile(const std::string& src, const char* profile, std::vector<u8>& code, std::string& err, bool& from_disk) {
    from_disk = load_cached_shader(src, profile, code);
    return from_disk || compile_and_store(src, profile, code, err);
}

// Shader and pipeline state compiles. The game's renderer runs them on a few worker threads
// below normal priority (a new fragment program took FXC 0.3-1.4 s, often three at once: the
// FIFO thread froze for seconds); the draw that needs one queues it once and is skipped
// ("waiting for a shader compile") until a later draw picks the result up. Disk cache hits stay
// synchronous, and so do pipeline states up to a few ms per frame (Impl::kInlinePsoMs). The
// replay (and RFOM_SYNC_SHADERS=1) runs each job inline, so it draws everything.
// Workers touch only their job (FXC and ID3D12Device creation calls are free-threaded); the
// renderer's maps belong to the FIFO thread, which collects finished jobs at each draw.
struct CompileJob {
    enum Kind { VS, PS, PSO } kind = VS;
    u64 key = 0;
    std::string src, what;  // shaders: HLSL and the log name, e.g. "vertex program 0123... (12 instructions)"
    const char* profile = nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};  // PSO: shader pointers set from vs / ps when run
    std::vector<u8> vs, ps;
    // results
    std::vector<u8> code;
    std::string err;
    ID3D12PipelineState* pso = nullptr;
    double ms = 0;
    bool background = false;
    bool bounds = false;  // PSO: the RSX depth bounds test on (created from a pipeline stream, psolib::bounds_stream)
    // PSO: built ahead from the program pack (RFOM_RSX_PACK: a shader pair with a render state of the inventory), for
    // the driver's cache and the pipeline library, where it is stored by its description (psolib::state_key); nothing
    // draws with the object. 1 = the pair's first state, 2 = a further one (timed apart)
    u8 warm = 0;
};
constexpr const char* kCompiling = "waiting for a shader compile";

// Pipeline states on disk (userdata/shadercache/pso_library.bin, an ID3D12PipelineLibrary): a
// pipeline the game used before is loaded instead of created (creation took ~1 ms each, inline on
// the FIFO thread up to 4 ms per frame: hitches when entering new areas). Entries are named by the
// renderer's pipeline key; a stored desc that does not match exactly (new shaders) fails to load
// and is created again. The file is rewritten in the background when entries were added; a
// driver update invalidates it (then it starts over). RFOM_NO_PSO_LIBRARY=1 turns it off.
namespace psolib {
std::mutex g_m;
ID3D12PipelineLibrary* g_lib = nullptr;
std::vector<u8> g_blob;  // must outlive the library (it reads from it)
u64 g_added = 0, g_loaded = 0, g_created = 0;
double g_create_ms = 0;
bool g_saving = false;

// (pso_library2: entries named with the bytecode hash; pso_library3: and the root signature's —
// the per-sampler tables kept the names but not the descs: 9 of 2 954 pipelines loaded in live run
// 124, the rest created again (queued, their draws skipped: hitches and pop-in at every level
// start) and never stored, the names being taken)
std::filesystem::path file() { return std::filesystem::path(launch_options().user_root) / "shadercache" / "pso_library3.bin"; }
u64 g_root_hash = 0;  // the serialized root signature's hash (init), part of every entry name

void init(ID3D12Device* dev) {
    if (std::getenv("RFOM_NO_PSO_LIBRARY")) return;
    ID3D12Device1* d1 = nullptr;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&d1)))) return;
    if (std::ifstream in{file(), std::ios::binary}) g_blob.assign(std::istreambuf_iterator<char>(in), {});
    HRESULT hr = g_blob.empty() ? E_FAIL : d1->CreatePipelineLibrary(g_blob.data(), g_blob.size(), IID_PPV_ARGS(&g_lib));
    if (FAILED(hr)) {
        if (!g_blob.empty()) log(Log::Info, "renderer: pipeline library on disk not usable (hr %08lX, driver changed?): starting a new one", (unsigned long)hr);
        g_blob.clear();
        if (FAILED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&g_lib)))) g_lib = nullptr;
    } else {
        log(Log::Info, "renderer: pipeline library loaded (%zu KB)", g_blob.size() >> 10);
    }
    d1->Release();
}

// The entry name: the renderer's pipeline key with the shader bytecode folded in. Named by the
// key alone, a shader generator change left the old entries under the new pipelines' names: their
// desc no longer matched (load failed) and StorePipeline refused the name, so every run created
// ~600 pipelines again in the background and skipped their draws meanwhile (objects missing for
// a few frames: the owner's popping / flickering).
u64 entry_name(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& pd, u64 key) {
    u64 h = key ^ 0x9E3779B97F4A7C15ull ^ g_root_hash;
    auto mix = [&](const void* p, size_t n) {
        const u8* b = static_cast<const u8*>(p);
        for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull;
    };
    if (pd.VS.pShaderBytecode) mix(pd.VS.pShaderBytecode, pd.VS.BytecodeLength);
    if (pd.PS.pShaderBytecode) mix(pd.PS.pShaderBytecode, pd.PS.BytecodeLength);
    return h;
}

// A name from the description alone (no renderer key): the pipeline states the startup precompile builds from the
// program pack (RFOM_RSX_PACK: shader pairs x the render states of an inventory) are stored under it, in the pack's
// own library (below), before the game has drawn anything, and a new pipeline state of the game whose description
// is the same loads from there instead of being created (Impl::submit). entry_name folds the shaders in.
u64 state_key(D3D12_GRAPHICS_PIPELINE_STATE_DESC pd) {
    pd.pRootSignature = nullptr;
    pd.VS = pd.PS = {};
    pd.CachedPSO = {};
    return fnv(&pd, sizeof pd, 0x5354415445ull);
}

// The RSX depth bounds test (NV4097 0x0380-0x0388) as D3D12's: DepthBoundsTestEnable is only in
// D3D12_DEPTH_STENCIL_DESC1, so those pipelines are created from a stream holding the same state.
template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE T, typename V> struct alignas(void*) Sub {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = T;
    V v{};
};
struct BoundsStream {
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE> vs;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> mask;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rast;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, D3D12_DEPTH_STENCIL_DESC1> ds;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, D3D12_INPUT_LAYOUT_DESC> il;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topo;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> rtv;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> dsv;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> sd;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS, D3D12_PIPELINE_STATE_FLAGS> flags;
};
BoundsStream bounds_stream(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& pd) {
    BoundsStream s;
    s.root.v = pd.pRootSignature;
    s.vs.v = pd.VS;
    s.ps.v = pd.PS;
    s.blend.v = pd.BlendState;
    s.mask.v = pd.SampleMask;
    s.rast.v = pd.RasterizerState;
    const D3D12_DEPTH_STENCIL_DESC& d = pd.DepthStencilState;
    s.ds.v = {d.DepthEnable, d.DepthWriteMask, d.DepthFunc, d.StencilEnable, d.StencilReadMask, d.StencilWriteMask, d.FrontFace, d.BackFace, TRUE};
    s.il.v = pd.InputLayout;
    s.topo.v = pd.PrimitiveTopologyType;
    s.rtv.v.NumRenderTargets = pd.NumRenderTargets;
    for (u32 i = 0; i < 8; i++) s.rtv.v.RTFormats[i] = pd.RTVFormats[i];
    s.dsv.v = pd.DSVFormat;
    s.sd.v = pd.SampleDesc;
    s.flags.v = pd.Flags;
    return s;
}

// any thread: the stored pipeline, or nullptr
ID3D12PipelineState* load(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& pd, u64 key, bool bounds = false) {
    if (!g_lib) return nullptr;
    wchar_t name[24];
    std::swprintf(name, 24, L"%016llx", (unsigned long long)entry_name(pd, key));
    ID3D12PipelineState* pso = nullptr;
    std::lock_guard l(g_m);
    if (bounds) {
        ID3D12PipelineLibrary1* lib1 = nullptr;
        if (FAILED(g_lib->QueryInterface(IID_PPV_ARGS(&lib1)))) return nullptr;
        BoundsStream s = bounds_stream(pd);
        D3D12_PIPELINE_STATE_STREAM_DESC sd{sizeof s, &s};
        const HRESULT hr = lib1->LoadPipeline(name, &sd, IID_PPV_ARGS(&pso));
        lib1->Release();
        if (FAILED(hr)) return nullptr;
    } else if (FAILED(g_lib->LoadGraphicsPipeline(name, &pd, IID_PPV_ARGS(&pso)))) return nullptr;
    g_loaded++;
    return pso;
}

// a library from an earlier run exists: pipelines not in it are new to this machine (the driver
// compiles them cold, 1-20 ms), so the game queues them instead of creating them inline
bool warm() { return g_lib && !g_blob.empty(); }

// any thread
ID3D12PipelineState* create(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& pd, u64 key, bool bounds = false) {
    if (ID3D12PipelineState* pso = load(pd, key, bounds)) return pso;
    wchar_t name[24];
    std::swprintf(name, 24, L"%016llx", (unsigned long long)entry_name(pd, key));
    ID3D12PipelineState* pso = nullptr;
    auto t0 = std::chrono::steady_clock::now();
    if (bounds) {
        ID3D12Device2* dev2 = nullptr;
        if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dev2)))) return nullptr;
        BoundsStream s = bounds_stream(pd);
        D3D12_PIPELINE_STATE_STREAM_DESC sd{sizeof s, &s};
        const HRESULT hr = dev2->CreatePipelineState(&sd, IID_PPV_ARGS(&pso));
        dev2->Release();
        if (FAILED(hr)) return nullptr;
    } else if (FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)))) return nullptr;
    std::lock_guard l(g_m);
    g_created++;
    g_create_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (g_lib && SUCCEEDED(g_lib->StorePipeline(name, pso))) g_added++;
    return pso;
}

// The program pack's own library (userdata/shadercache/pack_pso_library.bin; RFOM_RSX_PACK): the pipeline states the
// startup precompile builds ahead from the pack's shader pairs, named by their description (state_key). Written once
// when they are built and only read afterwards: kept apart from the game's library, which is serialized again
// whenever play adds a pipeline state (thousands of entries here, ~47 KB each, would be rewritten every time).
ID3D12PipelineLibrary* g_pack_lib = nullptr;
std::vector<u8> g_pack_blob;  // must outlive the library
std::filesystem::path pack_file() { return std::filesystem::path(launch_options().user_root) / "shadercache" / "pack_pso_library.bin"; }

// (precompile) from_disk: the library an earlier start wrote (false when it does not load: driver or adapter
// changed); else a new, empty one
bool pack_init(ID3D12Device* dev, bool from_disk) {
    if (std::getenv("RFOM_NO_PSO_LIBRARY")) return false;
    std::lock_guard l(g_m);
    if (g_pack_lib) { g_pack_lib->Release(); g_pack_lib = nullptr; }
    g_pack_blob.clear();
    ID3D12Device1* d1 = nullptr;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&d1)))) return false;
    bool ok = false;
    if (from_disk) {
        if (std::ifstream in{pack_file(), std::ios::binary}) g_pack_blob.assign(std::istreambuf_iterator<char>(in), {});
        ok = !g_pack_blob.empty() && SUCCEEDED(d1->CreatePipelineLibrary(g_pack_blob.data(), g_pack_blob.size(), IID_PPV_ARGS(&g_pack_lib)));
        if (!ok) { g_pack_blob.clear(); g_pack_lib = nullptr; }
    } else {
        ok = SUCCEEDED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&g_pack_lib)));
        if (!ok) g_pack_lib = nullptr;
    }
    d1->Release();
    return ok;
}
// any thread: a pipeline state built ahead with this description (and these shaders), or nullptr
ID3D12PipelineState* pack_load(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& pd) {
    if (!g_pack_lib) return nullptr;
    wchar_t name[24];
    std::swprintf(name, 24, L"%016llx", (unsigned long long)entry_name(pd, state_key(pd)));
    ID3D12PipelineState* pso = nullptr;
    std::lock_guard l(g_m);
    if (!g_pack_lib || FAILED(g_pack_lib->LoadGraphicsPipeline(name, &pd, IID_PPV_ARGS(&pso)))) return nullptr;
    return pso;
}
// any thread (precompile): built and stored under the description's name
ID3D12PipelineState* pack_create(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& pd) {
    if (ID3D12PipelineState* pso = pack_load(pd)) return pso;
    ID3D12PipelineState* pso = nullptr;
    if (FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)))) return nullptr;
    wchar_t name[24];
    std::swprintf(name, 24, L"%016llx", (unsigned long long)entry_name(pd, state_key(pd)));
    std::lock_guard l(g_m);
    if (g_pack_lib) g_pack_lib->StorePipeline(name, pso);
    return pso;
}
// (precompile, once the pack's pipeline states are built) writes the file; its size, 0 when nothing was written
size_t pack_save() {
    namespace fs = std::filesystem;
    std::vector<u8> data;
    {
        std::lock_guard l(g_m);
        if (!g_pack_lib) return 0;
        data.resize(g_pack_lib->GetSerializedSize());
        if (FAILED(g_pack_lib->Serialize(data.data(), data.size()))) return 0;
    }
    fs::path f = pack_file(), tmp = f;
    tmp += ".tmp";
    std::error_code ec;
    fs::create_directories(f.parent_path(), ec);
    std::ofstream(tmp, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
    fs::rename(tmp, f, ec);
    if (ec) { fs::remove(tmp, ec); return 0; }
    return data.size();
}

// FIFO thread, now and then: writes the library when pipelines were added (background thread)
void save_if_needed() {
    std::lock_guard l(g_m);
    if (!g_lib || !g_added || g_saving) return;
    g_saving = true;
    g_added = 0;
    std::thread([] {
        namespace fs = std::filesystem;
        std::vector<u8> data;
        {
            std::lock_guard l(g_m);
            data.resize(g_lib->GetSerializedSize());
            if (FAILED(g_lib->Serialize(data.data(), data.size()))) data.clear();
        }
        if (!data.empty()) {
            fs::path f = file(), tmp = f;
            tmp += ".tmp";
            std::error_code ec;
            fs::create_directories(f.parent_path(), ec);
            std::ofstream(tmp, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
            fs::rename(tmp, f, ec);
            if (ec) fs::remove(tmp, ec);
        }
        std::lock_guard l(g_m);
        g_saving = false;
    }).detach();
}
} // namespace psolib

void run_job(CompileJob& j, ID3D12Device* dev) {
    auto t0 = std::chrono::steady_clock::now();
    if (j.kind == CompileJob::PSO) {
        j.pd.VS = {j.vs.data(), j.vs.size()};
        j.pd.PS = {j.ps.data(), j.ps.size()};
        j.pso = j.warm ? psolib::pack_create(dev, j.pd) : psolib::create(dev, j.pd, j.key, j.bounds);
    } else if (!compile_and_store(j.src, j.profile, j.code, j.err)) {
        j.err = "FXC: " + j.err;
    } else {
        j.err.clear();  // warnings
    }
    j.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

class CompilePool {
public:
    CompilePool(ID3D12Device* dev, u32 threads) : dev(dev) {
        for (u32 i = 0; i < threads; i++)
            std::thread([this] {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                SetThreadDescription(GetCurrentThread(), L"rsx shader compile");
                work();
            }).detach();  // the pool lives as long as the process (like the renderer)
    }
    void push(std::unique_ptr<CompileJob> j) {
        { std::lock_guard l(m); todo.push_back(std::move(j)); }
        cv.notify_one();
    }
    // finished jobs (cheap when there are none)
    std::vector<std::unique_ptr<CompileJob>> take_done() {
        std::vector<std::unique_ptr<CompileJob>> out;
        if (!done_count.load(std::memory_order_acquire)) return out;
        std::lock_guard l(m);
        out.swap(done);
        done_count.store(0, std::memory_order_relaxed);
        return out;
    }
private:
    void work() {
        for (;;) {
            std::unique_ptr<CompileJob> j;
            {
                std::unique_lock l(m);
                cv.wait(l, [&] { return !todo.empty(); });
                j = std::move(todo.front());
                todo.pop_front();
            }
            run_job(*j, dev);
            std::lock_guard l(m);
            done.push_back(std::move(j));
            done_count.store(u32(done.size()), std::memory_order_release);
        }
    }
    ID3D12Device* dev;
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::unique_ptr<CompileJob>> todo;
    std::vector<std::unique_ptr<CompileJob>> done;
    std::atomic<u32> done_count{0};
};

// "Not implemented" notes: logged once per distinct message; the draw is skipped.
std::set<std::string> g_noted;
bool note(const std::string& what) {
    if (g_noted.insert(what).second) log(Log::Warn, "renderer: %s (not implemented; draws using it are skipped)", what.c_str());
    return false;
}

struct Tracked {
    ID3D12Resource* res = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    u32 writes = 0;  // transitions into a state that writes it (barrier): a converted copy of it is current while this stands
};

struct Surface {
    u32 address = 0, width = 0, height = 0, pitch = 0, format = 0;
    bool depth = false;
    Tracked t;
    D3D12_CPU_DESCRIPTOR_HANDLE view{};  // RTV or DSV
    u32 srv = 0;                         // CPU SRV slot (colour surfaces)
    u32 slot = 0;                        // RTV / DSV heap slot
    u64 last_used = 0;                   // frame
    u64 last_target = 0;                 // frame it was last a render target (sampling does not count)
    u64 bound_seq = 0;                   // order of the last binding as a target, across colour and depth surfaces
    u32 mem_gen = 0;                    // guest-memory write generation then (overwritten_by_cpu)
    u32 ow_gen = ~0u, ow_mem = ~0u, ow_pages = 0;  // bind_texture's overwrite check, kept per write / draw generation
    u64 mem_hash = 0;                    // surfaces up to kSmallSurface bytes: hash of their own guest bytes when last a
                                         // target (the overwrite check looks at those bytes, not at whole pages)
    u64 draws_frame = ~0ull;             // depth surfaces: draws using them this frame (RFOM_SSAO / SSR: the scene's,
    u32 draws_in_frame = 0;              // not R2's light buffer, which also has a Z24 depth)
    DXGI_FORMAT dxgi = DXGI_FORMAT_UNKNOWN;  // RTV / DSV format
    bool wide = false;                   // RFOM_HDR_SCENE: an A8R8G8B8 surface kept in FP16 (dxgi), values above 1 stay
    DXGI_FORMAT rsx_dxgi() const { return wide ? DXGI_FORMAT_B8G8R8A8_UNORM : dxgi; }  // the format the game means
    u64 gen = 0;                         // depth surfaces: bumped by every clear / draw that may write it
    u32 scale = 1;                       // GPU pixels per logical pixel (RFOM_RES_SCALE, x RFOM_SHADOW_SCALE)
    u32 aa_x = 1;                        // RFOM_AA_NATIVE: memory columns per surface column (a 2x AA surface drawn at
                                         // its pixel size: width is the pixel width, textures see width * aa_x)
    u32 alloc_w = 0, alloc_h = 0;        // the backing texture (GPU pixels): >= width * scale, height * scale
                                         // (Z16 shadow maps are rounded up to size classes, see surface())
    u64 serial = 0;                      // unique per surface created (write-back results find their surface)
    u64 moved_frame = 0;                 // frame an NV0039 copy last moved it here (memory_copied; diagnostics)
    // RFOM_MSAA=<2|4|8>: a 2x2 AA surface drawn at its logical size as a multisampled target instead of the
    // game's double width and height. `view` is the multisampled RTV / DSV on `ms`; `t` (and `srv`) hold the
    // resolved colour, which every read, copy and readback uses (flush_ms resolves when it is unbound).
    u32 msaa = 0;
    Tracked ms;
    bool ms_dirty = false;
};

// R3's decal lightmap crops (16x16, 1 KB) share their 4 KB page with the decal's geometry and with
// neighbouring decal blocks, which the game rewrites and compacts (memory_copied): a page-granular
// overwrite check dropped crops whose own bytes were untouched. Surfaces up to this size compare
// their own bytes instead.
constexpr u32 kSmallSurface = 16384;
u64 surface_mem_hash(const Surface& s) {
    const u32 bytes = s.pitch * s.height;
    if (!bytes || bytes > kSmallSurface || !mem::is_committed(s.address) || !mem::is_committed(s.address + bytes - 1)) return 0;
    return hash_words(mem::base() + s.address, bytes) | 1;  // (0: no hash)
}

// A Z24S8 depth surface as the A8R8G8B8 texture the game reads at the same address (soft
// particles decode depth from it): the bytes the RSX would hold there, A = depth 23-16,
// R = 15-8, G = 7-0, B = stencil (0 here).
struct DepthCopy {
    Tracked t;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    u32 rtv_slot = 0, srv = 0, width = 0, height = 0;
    u32 aa_x = 1;     // the source surface's Surface::aa_x
    u64 gen = ~0ull;  // the depth surface's gen at the last conversion
};

struct Targets {
    Surface* color[4] = {};   // surfaces A-D (FP colour outputs 0-3)
    u32 count = 0;            // RTV slots bound (highest surface + 1)
    Surface* depth = nullptr;
    u32 width = 0, height = 0;  // surface clip size (pixels)
    u32 sx = 1, sy = 1;         // AA: samples per pixel horizontally / vertically
    u32 aa_x = 1;               // RFOM_AA_NATIVE: a 2x AA pass drawn at its pixel size (sx 1, Surface::aa_x 2)
    u32 scale = 1;              // GPU pixels per logical pixel of every surface bound (Surface::scale)
    u32 msaa = 0;               // RFOM_MSAA: the 2x2 AA surfaces bound as multisampled targets (sx = sy = 1 then)
};

struct Texture {
    Tracked t;
    u32 srv = 0, width = 0, height = 0, mips = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    u32 layout = 0;        // channel layout for the shader's remap
    u32 kind = 0;          // 0 2D, 1 cube, 2 3D
    bool by_content = false;  // keyed by its bytes (small main-memory textures): never re-uploaded, evicted early
    u64 uploaded = ~0ull;  // frame of the last upload
    u64 last_used = 0;     // frame of the last draw that bound it (evict_textures)
    u32 address = 0, bytes = 0, generation = 0;  // guest memory it came from, write generation then
    // Texture packs (rsx_texpack.hpp): the replacement sampled instead (its own format and mips,
    // the original's channel layout), its levels above the original's (log2 of the size ratio).
    // pack_name: the texture's name (empty: not named); when texpack::epoch() moves on, the
    // replacement is looked up again without re-uploading the original (rep_file = the pack file
    // version on the GPU, rep_id = its image). pack_dynamic: the content changed on 3 uploads in a
    // row at most 2 frames apart (movie frames, CPU-drawn textures): not named, dumped or replaced.
    Tracked rep;
    u32 rep_srv = 0, rep_w = 0, rep_h = 0, rep_faces = 0, rep_mips = 0, rep_dxgi = 0;
    float rep_lod = 0;
    u64 rep_id = 0, rep_file = 0, rep_used = 0, rep_bytes = 0;
    std::string pack_name;
    u32 pack_epoch = 0, pack_streak = 0;
    u64 pack_frame = 0;
    bool pack_dynamic = false;
};

struct Chunk {
    ID3D12Resource* buf = nullptr;
    u8* cpu = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    u64 size = 0, used = 0;
};

struct Slot {
    ID3D12CommandAllocator* alloc = nullptr;
    std::vector<Chunk> chunks;
    size_t chunk = 0;
    u64 fence = 0;
    std::vector<IUnknown*> garbage;  // released when this slot's fence passes
};

// Retired resources are released by a thread of their own (frame pacing at 4K60, 2026-11-03): the
// texture eviction every 30 frames retires up to hundreds of textures at once, and releasing them
// on the FIFO thread took 5-33 ms two frames later (36 of 6,210 late frames in the junkyard). The
// GPU is done with them when they get here (the slot's fence has passed). RFOM_ASYNC_RELEASE=0:
// released on the FIFO thread as before.
void release_later(std::vector<IUnknown*>& v) {
    static const bool async = [] { const char* e = std::getenv("RFOM_ASYNC_RELEASE"); return !e || *e != '0'; }();
    if (!async) {
        for (IUnknown* u : v) u->Release();
        v.clear();
        return;
    }
    static std::mutex m;
    static std::condition_variable cv;
    static std::vector<IUnknown*> queue;
    static const bool started = [] {
        std::thread([] {
            prof::thread_begin("rsx release");
            std::vector<IUnknown*> work;
            for (;;) {
                {
                    std::unique_lock l(m);
                    cv.wait(l, [] { return !queue.empty(); });
                    work.swap(queue);
                }
                for (IUnknown* u : work) u->Release();
                work.clear();
            }
        }).detach();
        return true;
    }();
    (void)started;
    {
        std::lock_guard l(m);
        queue.insert(queue.end(), v.begin(), v.end());
    }
    v.clear();
    cv.notify_one();
}

struct Upload {
    u8* cpu;
    D3D12_GPU_VIRTUAL_ADDRESS gpu;
    ID3D12Resource* res;
    u64 offset;
};

// What a fragment program reads from guest memory at a draw.
struct FpInfo {
    u32 address = 0, size = 0;
    u64 key = 0;                    // instructions only (inline constants are patched per draw)
    std::vector<float> constants;   // inline constants, in program order
    const u8* host = nullptr;       // the bytes elsewhere (precompile: inventory, executable), else guest memory at address
    const u8* bytes() const { return host ? host : mem::base() + address; }
};

// Draw state the pixel shader is generated for (part of its key).
struct PsVariant {
    u32 fp32_out = 0;     // SHADER_CONTROL 32-bit exports: R0/R2/R3/R4, else H0/H4/H6/H8
    u32 outputs = 1;      // colour outputs (render target slots)
    u32 depth_export = 0; // depth from R1.z
    u32 shadow = 0;       // units sampled with depth comparison
    u32 cube = 0, volume = 0;  // cube map / 3D units
    u32 glass = 0;        // bit 0: RFOM_GLASS_REFLECT (blended draw sampling a cube map, scaled reflection);
                          // bit 1: RFOM_SSR scene draw (second output = the cube map's contribution)
                          // bit 2: RFOM_SSR glass, bit 3: RFOM_SSR late opaque, bit 4: RFOM_WATER,
                          // bit 5: RFOM_WEAPON_FLOOR (the first-person weapon's colour pass),
                          // bit 6: RFOM_SRGB_OUT (SET_SHADER_PACKER on: RGB of the colour outputs encoded to sRGB),
                          // bit 7: RFOM_HDR_SCENE (the 8-bit target is kept in FP16: alpha clamped, light above white kept)
    u32 rts = 0;          // RFOM_RTSHADOW: 1 = coordinate run, 2 = traced run (bits 4-7: the unit carrying the visibility)
    u32 rtr = 0;          // RFOM_RTREFLECT: 1 = direction run, 2 = traced run (bits 4-7: the reflection unit, 8-11: the unit
                          // carrying the traced colour, its tex_scale = P00, P11, 1 / surface width, 1 / height; 12-15:
                          // another free unit, its tex_scale = the draw's stamp, 0, surface pixels per grid cell x / y;
                          // 16-20: the Fresnel table's unit + 1, 0 = none: RFOM_WATER_FRESNEL scales its look-up;
                          // 21-28: units 0-7 that are the water's ripple maps: RFOM_WATER_DETAIL adds to their slopes;
                          // 29: no trace (RFOM_RTREFLECT_TRACE=0): the game's reflection, the water look only)
};

// RFOM_RTSHADOW: a cut-out caster program (cutout_of): alpha = the look-up of `unit` at components
// cu / cv of texture input tk, times component cf of texture input fm (15: no factor); per output
// register (ok_full: R0, ok_half: H0)
struct Cutout {
    u8 ok_full = 0, ok_half = 0, unit = 0, tk = 0, cu = 0, cv = 1;
    u8 fm_full = 15, cf_full = 0, fm_half = 15, cf_half = 0;
};

// Pipeline inventory (userdata/shadercache/pipelines.bin): what the game drew with, as the
// renderer's inputs rather than its outputs — the vertex program words (+ load slot and branch
// bits), the fragment program bytes with the draw state its shader is generated for (PsVariant),
// and each pipeline state's desc without shaders. Recorded the first time each one is built;
// the startup precompile (Renderer::precompile) rebuilds them all with the current renderer, so
// a generator change, a new driver (the pipeline library no longer loads) or other settings
// cost a progress screen at start instead of shader compiles in play. Appended as new ones come
// up (flushed with the pipeline library); RFOM_INVENTORY=<file> elsewhere (replays record only
// with it), RFOM_INVENTORY=0 off. Game data (program microcode): user folder only.
namespace inventory {
constexpr char kMagic[8] = {'R', 'F', 'O', 'M', 'I', 'N', 'V', '1'};
enum : u8 { kVs = 'V', kPs = 'P', kPso = 'S' };
std::mutex g_m;
std::filesystem::path g_file;
bool g_on = false;
std::unordered_set<u64> g_have;  // keys recorded (all kinds: hashes of different inputs)
std::vector<u8> g_pending;       // records not written yet
struct VsRec { u64 key; u32 start; s64 bits; std::vector<u32> words; };
struct PsRec { u64 key, fp_key; std::vector<u8> code; PsVariant v; };
struct PsoRec { u64 key, vs_key, ps_key; D3D12_GRAPHICS_PIPELINE_STATE_DESC pd; };
std::vector<VsRec> g_vs;
std::vector<PsRec> g_ps;
std::vector<PsoRec> g_pso;

void put(std::vector<u8>& o, const void* p, size_t n) { o.insert(o.end(), static_cast<const u8*>(p), static_cast<const u8*>(p) + n); }
template <class T> void put(std::vector<u8>& o, const T& v) { put(o, &v, sizeof v); }
u32 header_check() { return u32(sizeof(PsVariant)) << 16 | u32(sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC)); }

// (renderer init) reads the file; one of another layout (struct sizes changed) is set aside
void init(bool game) {
    const char* e = std::getenv("RFOM_INVENTORY");
    if (e && *e == '0' && !e[1]) return;
    if (e && *e) g_file = e;
    else if (game) g_file = std::filesystem::path(launch_options().user_root) / "shadercache" / "pipelines.bin";
    else return;
    g_on = true;
    std::vector<u8> d;
    if (std::ifstream in{g_file, std::ios::binary}) d.assign(std::istreambuf_iterator<char>(in), {});
    u32 check = 0;
    if (d.size() >= 12) std::memcpy(&check, d.data() + 8, 4);
    if (d.size() < 12 || std::memcmp(d.data(), kMagic, 8) || check != header_check()) {
        std::error_code ec;
        if (!d.empty()) {
            log(Log::Info, "renderer: pipeline inventory %s has another layout: starting a new one", g_file.string().c_str());
            std::filesystem::rename(g_file, std::filesystem::path(g_file) += ".old", ec);
        }
        put(g_pending, kMagic, 8);
        put(g_pending, header_check());
        return;
    }
    size_t at = 12;
    auto get = [&](void* p, size_t n) { if (at + n > d.size()) return false; std::memcpy(p, d.data() + at, n); at += n; return true; };
    for (;;) {
        u8 kind = 0;
        u64 key = 0;
        u32 len = 0;
        if (!get(&kind, 1) || !get(&key, 8) || !get(&len, 4) || at + len > d.size()) break;
        const size_t end = at + len;
        bool ok = false;
        if (kind == kVs && len >= 12 && (len - 12) % 16 == 0) {
            VsRec r{key, 0, 0, std::vector<u32>((len - 12) / 4)};
            ok = get(&r.start, 4) && get(&r.bits, 8) && get(r.words.data(), r.words.size() * 4);
            if (ok) g_vs.push_back(std::move(r));
        } else if (kind == kPs && len > 8 + sizeof(PsVariant)) {
            PsRec r{key, 0, std::vector<u8>(len - 8 - sizeof(PsVariant)), {}};
            ok = get(&r.fp_key, 8) && get(&r.v, sizeof r.v) && get(r.code.data(), r.code.size());
            if (ok) g_ps.push_back(std::move(r));
        } else if (kind == kPso && len == 16 + sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC)) {
            PsoRec r{key, 0, 0, {}};
            ok = get(&r.vs_key, 8) && get(&r.ps_key, 8) && get(&r.pd, sizeof r.pd);
            if (ok) g_pso.push_back(r);
        }
        at = end;  // (unknown kinds: skipped)
        if (ok) g_have.insert(key);
    }
    log(Log::Info, "renderer: pipeline inventory: %zu vertex programs, %zu fragment program variants, %zu pipeline states", g_vs.size(), g_ps.size(), g_pso.size());
}

bool wanted(u64 key) {
    if (!g_on) return false;
    std::lock_guard l(g_m);
    return g_have.insert(key).second;
}
void record(u8 kind, u64 key, const std::vector<u8>& body) {
    std::lock_guard l(g_m);
    put(g_pending, kind);
    put(g_pending, key);
    put(g_pending, u32(body.size()));
    put(g_pending, body.data(), body.size());
}
void record_vs(u64 key, u32 start, s64 bits, const u32* words, u32 n) {
    if (!wanted(key)) return;
    std::vector<u8> b;
    put(b, start);
    put(b, bits);
    put(b, words, size_t(n) * 16);
    record(kVs, key, b);
}
void record_ps(u64 key, u64 fp_key, const u8* code, u32 size, const PsVariant& v) {
    if (!wanted(key)) return;
    std::vector<u8> b;
    put(b, fp_key);
    put(b, v);
    put(b, code, size);
    record(kPs, key, b);
}
void record_pso(u64 key, u64 vs_key, u64 ps_key, D3D12_GRAPHICS_PIPELINE_STATE_DESC pd) {
    if (!wanted(key)) return;
    pd.pRootSignature = nullptr;  // (set again from the renderer's when rebuilt)
    pd.VS = pd.PS = {};
    std::vector<u8> b;
    put(b, vs_key);
    put(b, ps_key);
    put(b, pd);
    record(kPso, key, b);
}
// with the pipeline library's save: appends what was recorded since
void flush() {
    std::vector<u8> out;
    {
        std::lock_guard l(g_m);
        if (g_pending.empty()) return;
        out.swap(g_pending);
    }
    std::error_code ec;
    std::filesystem::create_directories(g_file.parent_path(), ec);
    std::ofstream(g_file, std::ios::binary | std::ios::app).write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
}
} // namespace inventory

// The program pack (Killzone 2, 2026-11-10: native first; RFOM_RSX_PACK=<file>, opt-in). Every vertex / fragment
// program found on the disc before any run, with what a shader depends on besides the microcode, written by
// tools/discovery/StaticScan.java --pack from the user's own game files (game data: under gamedata\, never in the
// repository). The startup precompile builds their shaders, so a program met for the first time in play has its
// shader already (its draws were skipped while FXC compiled it). Without the variable nothing changes.
//   file  "RFOMPAK1", then records: u8 kind, u32 body length (little-endian), body
//   'V'   the microcode as on the disc (big-endian words, 16 bytes per instruction)
//   'F'   u32 SHADER_CONTROL, u32 (the SHO fragment header's second word), u16 n, n x { u32 sampler name hash,
//         u8 texture unit, u8 kind: 0 = 2D, 1 = cube, 2 = depth comparison, 3 = volume, 255 = not known }, microcode
namespace pack {
struct Sampler { u32 hash; u8 unit, kind; };
struct Fp { u32 control = 0, word1 = 0; std::vector<Sampler> samplers; const u8* code = nullptr; u32 size = 0; };
struct Vp { std::vector<u32> words; };  // host order, up to the instruction with the end bit
// 'S': a render state the game draws with (tools/rsx/states_<ID>.txt, from an inventory): the pipeline state
// description as inventory::record_pso keeps it (no shaders, no root signature), by the pixel shader's output count
struct State { u32 outputs, weight; D3D12_GRAPHICS_PIPELINE_STATE_DESC pd; };
struct Pack {
    std::vector<u8> data;  // (the fragment programs' code points into it)
    std::vector<Fp> fps;   // one per 'F' record (code == nullptr: a record that did not parse)
    std::vector<Vp> vps;   // one per 'V' record
    std::vector<std::pair<u32, u32>> pairs;  // 'L': indices into vps / fps (a lump record's vertex and fragment blob)
    std::vector<State> states;               // most used first
};

bool load(const char* path, Pack& p) {
    if (std::ifstream in{path, std::ios::binary}) p.data.assign(std::istreambuf_iterator<char>(in), {});
    const std::vector<u8>& d = p.data;
    if (d.size() < 8 || std::memcmp(d.data(), "RFOMPAK1", 8)) return false;
    auto u32_at = [&](size_t o) { u32 v; std::memcpy(&v, d.data() + o, 4); return v; };
    for (size_t at = 8; at + 5 <= d.size();) {
        const u8 kind = d[at];
        const u32 len = u32_at(at + 1);
        at += 5;
        if (len > d.size() - at) break;
        const size_t end = at + len;
        if (kind == 'V') {
            Vp v;
            for (size_t o = at; o + 16 <= end; o += 16) {
                for (int k = 0; k < 4; k++) v.words.push_back(read_be32(d.data() + o + 4 * k));
                if (v.words.back() & 1) break;
            }
            p.vps.push_back(std::move(v));
        } else if (kind == 'F') {
            Fp f;
            if (len >= 10 + 16) {
                f.control = u32_at(at);
                f.word1 = u32_at(at + 4);
                const u32 n = u32(d[at + 8]) | u32(d[at + 9]) << 8;
                size_t o = at + 10;
                if (o + size_t(6) * n + 16 <= end) {
                    for (u32 k = 0; k < n; k++, o += 6) f.samplers.push_back({u32_at(o), d[o + 4], d[o + 5]});
                    f.code = d.data() + o;
                    f.size = u32(end - o);
                }
            }
            p.fps.push_back(std::move(f));
        } else if (kind == 'L') {
            for (size_t o = at; o + 8 <= end; o += 8) p.pairs.emplace_back(u32_at(o), u32_at(o + 4));
        } else if (kind == 'S' && len == 8 + sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC)) {
            State s;
            s.outputs = u32_at(at);
            s.weight = u32_at(at + 4);
            std::memcpy(&s.pd, d.data() + at + 8, sizeof s.pd);
            // (a description from a file: nothing in it may point anywhere)
            s.pd.pRootSignature = nullptr;
            s.pd.VS = s.pd.PS = s.pd.DS = s.pd.HS = s.pd.GS = {};
            s.pd.StreamOutput = {};
            s.pd.InputLayout = {};
            s.pd.CachedPSO = {};
            if (s.pd.NumRenderTargets <= 8 && s.pd.SampleDesc.Count >= 1 && s.pd.SampleDesc.Count <= 8) p.states.push_back(s);
        }
        at = end;  // (unknown kinds: skipped)
    }
    std::erase_if(p.pairs, [&](const std::pair<u32, u32>& l) { return l.first >= p.vps.size() || l.second >= p.fps.size(); });
    return true;
}

// The pixel shader variants a pack program is built for (out[0 .. n - 1]): what of PsVariant the program itself
// tells. Measured against the first level's inventory (tools/rsx/PackStats.java, which applies the same rules:
// keep the two in step; numbers in docs/kz2/BOOT_BCES00081.md):
// - 32-bit exports and the depth export: the program's SHADER_CONTROL word;
// - outputs: a program that packs (PK2 / PK4 / PKB / PK16) writes the G-buffer, four targets; every other one is
//   drawn into one target (which output registers a program writes does not tell: H4 / H6 / H8 are scratch too);
// - the SET_SHADER_PACKER bit (RFOM_SRGB_OUT): a draw's state, both forms of the one-target programs;
// - cube / shadow / volume units: by the sampler's name (the kinds in the pack, tools/rsx/samplers_<ID>.txt), of
//   the units the program samples.
u32 variants(const Fp& f, const FragmentProgram& p, bool srgb_out, PsVariant out[2]) {
    PsVariant v;
    v.fp32_out = (f.control & 0x40) ? 1 : 0;
    v.depth_export = (f.control & 0xE) ? 1 : 0;
    u32 sampled = 0;
    bool packs = false;
    for (const FpInsn& in : p.insns) {
        if (in.op == fp::TEX || in.op == fp::TXP || in.op == fp::TXL || in.op == fp::TXB) sampled |= 1u << in.tex_num;
        if (in.op == fp::PK2 || in.op == fp::PK4 || in.op == fp::PKB || in.op == fp::PK16) packs = true;
    }
    for (const Sampler& s : f.samplers) {
        if (s.unit > 15 || !(sampled >> s.unit & 1)) continue;
        if (s.kind == 1) v.cube |= 1u << s.unit;
        else if (s.kind == 2) v.shadow |= 1u << s.unit;
        else if (s.kind == 3) v.volume |= 1u << s.unit;
    }
    v.outputs = packs ? 4 : 1;
    out[0] = v;
    if (packs || v.fp32_out || !srgb_out) return 1;
    out[1] = v;
    out[1].glass = 64;
    return 2;
}
} // namespace pack

const char* kVsPrologue = R"(
cbuffer VpConstants : register(b0) { float4 vc[468]; };
cbuffer DrawConstants : register(b1) {
    uint4 attr_layout[16];   // x: byte address of element 0 (signed), y: stride, z: type | size << 4 | 0x100 divider | 0x200 modulo,
                             // w: 1 = attr_value, frequency << 16
    float4 attr_value[16];
    float4 xform[3];         // RSX clip space -> D3D clip space (viewport transform and window origin)
    uint base_vertex, rsx_branch_bits, pad0, pad1;
    uint4 vtex[4];           // vertex texture units (TXL): x byte address of texel (0, 0) in vdata, y pitch (0: swizzled),
                             // z width | height << 16, w kind (0 none, 1 X32 float, 4 W32Z32Y32X32 float) | wrap s << 8 | wrap t << 12
                             // | log2 width << 16 | log2 height << 24
};
ByteAddressBuffer vdata : register(t0);
float4 rsx_vc(int i) { return (i >= 0 && i < 468) ? vc[i] : float4(0.0, 0.0, 0.0, 0.0); }
uint rsx_u8(uint a) { return (vdata.Load(a & ~3u) >> ((a & 3u) * 8u)) & 0xFFu; }
uint rsx_be16(uint a) { return (rsx_u8(a) << 8) | rsx_u8(a + 1u); }
uint rsx_be32(uint a) { return (rsx_u8(a) << 24) | (rsx_u8(a + 1u) << 16) | (rsx_u8(a + 2u) << 8) | rsx_u8(a + 3u); }
// Vertex texture fetch (NV40 TXL in a vertex program): point sampling of a 32-bit float texture, as the
// RSX's vertex texture units do (no filtering, X32 / W32Z32Y32X32 only), level 0. The texels are copied
// into vdata with the draw's vertex data (rsx_d3d12.cpp, "vertex textures").
uint rsx_vtex_wrap(int i, uint n, uint mode)
{
    if (mode == 1u) return uint(((i % int(n)) + int(n)) % int(n));                   // wrap
    if (mode == 2u) { int p = int(n) * 2; int m = ((i % p) + p) % p; return uint(m < int(n) ? m : p - 1 - m); }  // mirror
    return uint(clamp(i, 0, int(n) - 1));                                         // clamp variants
}
float4 rsx_vtex(uint u, float4 c)
{
    uint4 T = vtex[u & 3u];
    uint kind = T.w & 0xFFu;
    if (kind == 0u) return float4(0.0, 0.0, 0.0, 0.0);
    uint w = T.z & 0xFFFFu, h = T.z >> 16;
    uint x = rsx_vtex_wrap(int(floor(c.x * float(w))), w, (T.w >> 8) & 15u);
    uint y = rsx_vtex_wrap(int(floor(c.y * float(h))), h, (T.w >> 12) & 15u);
    uint idx;
    if (T.y != 0u) idx = y * T.y + x * kind * 4u;
    else {  // swizzled: x and y bits interleaved, x first (as swizzle_offset)
        uint lw = (T.w >> 16) & 0xFFu, lh = T.w >> 24, off = 0u, sh = 0u;
        [loop] while (lw != 0u || lh != 0u) {
            if (lw != 0u) { off |= (x & 1u) << sh; x >>= 1u; sh++; lw--; }
            if (lh != 0u) { off |= (y & 1u) << sh; y >>= 1u; sh++; lh--; }
        }
        idx = off * kind * 4u;
    }
    uint a = T.x + idx;
    float r = asfloat(rsx_be32(a));
    if (kind == 1u) return float4(r, r, r, r);
    return float4(r, asfloat(rsx_be32(a + 4u)), asfloat(rsx_be32(a + 8u)), asfloat(rsx_be32(a + 12u)));
}
float rsx_snorm16(uint b) { int v = int(b << 16) >> 16; return max(float(v) / 32767.0, -1.0); }
float4 rsx_fetch(uint a, uint vid)
{
    uint4 L = attr_layout[a];
    if ((L.w & 1u) != 0u) return attr_value[a];
    uint type = L.z & 15u, size = (L.z >> 4) & 15u;
    uint f = L.w >> 16, e = vid;
    if ((L.z & 0x100u) != 0u && f != 0u) e = (L.z & 0x200u) != 0u ? vid % f : vid / f;  // instanced data
    uint addr = uint(int(L.x) + int(e) * int(L.y));
    float4 v = float4(0.0, 0.0, 0.0, 1.0);
    if (type == 6u) {   // CMP: signed normalized 11:11:10
        uint w = rsx_be32(addr);
        v.x = max(float(int(w << 21) >> 21) / 1023.0, -1.0);
        v.y = max(float(int(w << 10) >> 21) / 1023.0, -1.0);
        v.z = max(float(int(w) >> 22) / 511.0, -1.0);
        return v;
    }
    float t[4] = {0.0, 0.0, 0.0, 1.0};  // indexable: a float4 component can't be written in a loop
    [loop] for (uint c = 0u; c < size; c++) {
        float x = 0.0;
        if (type == 2u) x = asfloat(rsx_be32(addr + 4u * c));
        else if (type == 3u) x = f16tof32(rsx_be16(addr + 2u * c));
        else if (type == 1u) x = rsx_snorm16(rsx_be16(addr + 2u * c));
        else if (type == 5u) x = float(int(rsx_be16(addr + 2u * c) << 16) >> 16);
        else if (type == 4u) x = float(rsx_u8(addr + c)) / 255.0;
        else if (type == 7u) x = float(rsx_u8(addr + c));
        t[c] = x;
    }
    return float4(t[0], t[1], t[2], t[3]);
}
struct RsxVertex {
    float4 pos : SV_Position;
    float4 col0 : COLOR0;
    float4 col1 : COLOR1;
    float4 bfc0 : COLOR2;
    float4 bfc1 : COLOR3;
    float4 fog : FOG;
    float4 tex[10] : TEXCOORD0;
};
)";

// main() of the vertex shader; "%FETCH%" becomes the fetches of the attributes the program reads.
const char* kVsMain = R"(
RsxVertex main(uint vid : SV_VertexID)
{
    float4 v[16];
    [unroll] for (uint a = 0u; a < 16u; a++) v[a] = float4(0.0, 0.0, 0.0, 1.0);
%FETCH%
    float4 o[16];
    rsx_vp(v, o);
    RsxVertex r;
    float4 p = o[0];
    r.pos = float4(dot(xform[0], p), dot(xform[1], p), dot(xform[2], p), p.w);
    r.col0 = o[1]; r.col1 = o[2]; r.bfc0 = o[3]; r.bfc1 = o[4]; r.fog = o[5];
    [unroll] for (uint t = 0u; t < 9u; t++) r.tex[t] = o[7u + t];
    r.tex[9] = float4(0.0, 0.0, 0.0, 0.0);
    return r;
}
)";

const char* kPsPrologue = R"(
cbuffer FpConstants : register(b2) {
    float4 tex_scale[16];    // xy: coordinate scale (1 / allocated size for unnormalized textures),
                             // zw: highest u / v (a render surface sampled as a smaller texture; 0 = none)
    uint4 tex_remap[16];     // x: CONTROL1 channel remap, y: channel layout, z: unsigned remap BIASED channels (A R G B bits 0-3) and gamma channels (bits 4-7)
    float4 alpha_test;       // x: GL compare function (0 = off), y: reference, z: 1 = fixed-point target (clamp + 8 bits),
                             // w: RFOM_ALPHA_MIP factor for this draw (0 = off)
    float4 wpos;             // f[WPOS].xy = SV_Position.xy * wpos.xy + wpos.zw
    float4 aa_grad;          // xy: AA samples per pixel (2x AA surfaces are drawn double-wide; derivatives are scaled
                             // back so mip selection matches the RSX's per-pixel LOD), 1 = plain target
    float4 fc[256];          // inline constants
};
float4 rsx_fc(uint slot) { return fc[slot]; }
// DDX / DDY: d/d(RSX window pixel) = GPU derivative / (RSX pixels per GPU pixel); wpos.y is negative for the window
// origin "bottom", where window y runs up while GPU rows run down.
#define rsx_ddx(v) (ddx(v) / wpos.x)
#define rsx_ddy(v) (ddy(v) / wpos.y)
// The texel as RSX channels A, R, G, B (layout: how the texture format's channels sit in the
// GPU format), expanded to [-1, 1] for the BIASED unsigned remap (TEXTURE_ADDRESS bits 12-15,
// e.g. normal maps), then the CONTROL1 remap: each output channel reads an input channel
// (bits 0-7) or 0 / 1 (bits 8-15).
float4 rsx_remap(uint r, uint layout, uint biased, float4 t)
{
    float4 argb = layout == 1u ? t.rrrr : layout == 2u ? float4(t.g, t.r, t.g, t.r) : layout == 3u ? float4(t.r, 1.0, t.r, 1.0)
                                        : float4(t.a, t.r, t.g, t.b);
    [unroll] for (uint g = 0u; g < 4u; g++)  // gamma (sRGB) channels, bits 4-7: decoded to linear first
        if ((biased >> (4u + g)) & 1u) argb[g] = argb[g] <= 0.04045 ? argb[g] / 12.92 : pow((argb[g] + 0.055) / 1.055, 2.4);
    [unroll] for (uint k = 0u; k < 4u; k++) if ((biased >> k) & 1u) argb[k] = argb[k] * 2.0 - 1.0;
    float4 o;
    [unroll] for (uint c = 0u; c < 4u; c++) {
        uint sel = (r >> (2u * c)) & 3u, ctl = (r >> (8u + 2u * c)) & 3u;
        o[c] = ctl == 2u ? argb[sel] : ctl == 1u ? 1.0 : 0.0;
    }
    return float4(o.y, o.z, o.w, o.x);
}
static float4 g_r0, g_r1, g_r2, g_r3, g_r4, g_h0, g_h4, g_h6, g_h8;
void rsx_out_full(uint k, float4 v) { if (k == 0u) g_r0 = v; else if (k == 1u) g_r1 = v; else if (k == 2u) g_r2 = v; else if (k == 3u) g_r3 = v; else if (k == 4u) g_r4 = v; }
void rsx_out_half(uint k, float4 v) { if (k == 0u) g_h0 = v; else if (k == 4u) g_h4 = v; else if (k == 6u) g_h6 = v; else if (k == 8u) g_h8 = v; }
#define RSX_OUT_FULL(k, v) rsx_out_full(k, v)
#define RSX_OUT_HALF(k, v) rsx_out_half(k, v)
void rsx_kill() { discard; }
struct RsxVertex {
    float4 pos : SV_Position;
    float4 col0 : COLOR0;
    float4 col1 : COLOR1;
    float4 bfc0 : COLOR2;
    float4 bfc1 : COLOR3;
    float4 fog : FOG;
    float4 tex[10] : TEXCOORD0;
};
)";

bool alpha_compare(u32 func) { return func >= 0x200 && func <= 0x207; }

// --- texture formats -----------------------------------------------------------------------
enum : u32 { TEX_B8 = 0x81, TEX_R5G6B5 = 0x84, TEX_A8R8G8B8 = 0x85, TEX_DXT1 = 0x86, TEX_DXT23 = 0x87, TEX_DXT45 = 0x88 };

u32 swizzle_offset(u32 x, u32 y, u32 lw, u32 lh) {
    u32 offset = 0, shift = 0;
    while (lw | lh) {
        if (lw) { offset |= (x & 1) << shift; x >>= 1; shift++; lw--; }
        if (lh) { offset |= (y & 1) << shift; y >>= 1; shift++; lh--; }
    }
    return offset;
}

// 3D swizzle: x, y and z bits interleaved (the 2D order when depth is 1)
u32 swizzle_offset3(u32 x, u32 y, u32 z, u32 lw, u32 lh, u32 ld) {
    u32 offset = 0, shift = 0;
    while (lw | lh | ld) {
        if (lw) { offset |= (x & 1) << shift; x >>= 1; shift++; lw--; }
        if (lh) { offset |= (y & 1) << shift; y >>= 1; shift++; lh--; }
        if (ld) { offset |= (z & 1) << shift; z >>= 1; shift++; ld--; }
    }
    return offset;
}

u32 ilog2(u32 v) { u32 r = 0; while ((1u << r) < v) r++; return r; }

} // namespace

struct Renderer::Impl {
    gpu::Context* g = nullptr;
    ID3D12Device* dev = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    // Dynamic depth bias (D3D12 options16, RSSetDepthBias): polygon offset set per draw instead
    // of baked into the pipeline state. The game gives decals (bullet cracks on glass, level 6-2)
    // a different integer bias almost every draw (e.g. -13228, -16511): baked in, each needed a
    // new pipeline, and with the pipeline library's background creation the decal was skipped
    // until it existed — cracks popped in and out. RFOM_NO_DYNAMIC_BIAS=1 (debugging): baked in.
    ID3D12GraphicsCommandList9* list9 = nullptr;
    ID3D12GraphicsCommandList1* list1 = nullptr;  // OMSetDepthBounds (the RSX depth bounds test; nullptr: not supported)
    ID3D12RootSignature* root = nullptr;
    ID3D12DescriptorHeap *srv_cpu = nullptr, *srv_gpu = nullptr, *sampler_gpu = nullptr, *rtv_heap = nullptr, *dsv_heap = nullptr;
    u32 srv_inc = 0, sampler_inc = 0, rtv_inc = 0, dsv_inc = 0;
    std::vector<u32> srv_free;
    u32 srv_next = 1;  // slot 0: null SRV
    u32 rtv_next = 1, dsv_next = 0;  // RTV slot 0: null view for MRT gaps
    u32 ring_pos = 0;  // shader-visible SRV ring
    // Samplers: one root table per sampler register (s0-s15, one descriptor each), pointing into a
    // heap-wide cache of single samplers that lasts across frames (descriptors are never rewritten
    // while it lasts); only when the shader-visible heap (2 048, the D3D12 maximum) holds that many
    // distinct samplers does a draw submit, wait for the GPU and start it over. Tables of a draw's
    // whole unit range made each combination of samplers its own table: heavy scenes overflowed
    // the heap (one 16-entry cache: ~1.4 times a frame; per-slot regions of draw-sized tables:
    // still once a frame at the tower), each time with CPU and GPU serialised.
    std::unordered_map<u64, u32> sampler_index;
    u32 sampler_used = 0, sampler_gen = 0;
    struct SamplerUnitCache { bool valid = false; u32 gen = 0; D3D12_SAMPLER_DESC desc{}; u32 slot = 0; } sampler_unit[16];
    // Per-draw caches (draw()): consecutive draws often bind the same textures and samplers and
    // the same pipeline / targets / viewport. The texture table is reused within one command list
    // while no SRV slot was (re)allocated; recorded state is skipped when unchanged since the last
    // draw in this list (other recorders — depth copy, blit, post-AA — invalidate it).
    u64 srv_epoch = 0;
    // RTV / DSV slots rewritten: OMSetRenderTargets copies the descriptors when it is recorded, so
    // a slot handed to a new surface (the game packs shadow maps at addresses and sizes that change
    // within a frame: a replaced surface's slot goes straight to its successor) needs a new bind
    // even though the handle is the same. Without this, shadow casters were drawn into the retired
    // depth buffer and shadows popped in and out (owner captures 56676-56813, 2026-10-25).
    u64 view_epoch = 0;
    struct SrvTableCache { bool valid = false; u64 serial = 0, epoch = 0; u32 srvs[16]; u32 table = 0; } srv_cache;
    struct StateCache {
        bool valid = false;
        u64 serial = 0;
        ID3D12PipelineState* pso = nullptr;
        u32 rt_count = ~0u;  // sentinels: nothing set yet in this list
        D3D12_CPU_DESCRIPTOR_HANDLE rtvs[5]{}, dsv{};  // (5: RFOM_SSR's extra target)
        bool has_dsv = false;
        u64 view_epoch = ~0ull;
        D3D12_VIEWPORT vp{};
        D3D12_RECT sc{};
        float bf[4]{-1.0f, -1.0f, -1.0f, -1.0f};
        float zbounds[2]{-1.0f, -1.0f};  // OMSetDepthBounds (draws with the depth bounds test only)
        u32 stencil_ref = ~0u;
        D3D_PRIMITIVE_TOPOLOGY topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        D3D12_GPU_VIRTUAL_ADDRESS vcb = 0;
        u64 srv_table = ~0ull;
        u32 sampler[16] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
        bool bias_set = false;
        float bias = 0, slope = 0;
    } state_cache;
    void invalidate_draw_state() { state_cache.valid = false; }
    // RFOM_NO_DRAW_CACHE=1 (debugging / A-B): every draw sets all state and copies its tables
    // (=s: only the texture tables, =t: only the recorded state)
    const char* no_draw_cache_env = std::getenv("RFOM_NO_DRAW_CACHE");
    const bool no_srv_cache = no_draw_cache_env && *no_draw_cache_env != 't';
    const bool no_draw_cache = no_draw_cache_env && *no_draw_cache_env != 's';
    Slot slots[kSlots];
    u32 slot = 0;
    bool open = false;      // command list recording
    u64 frame = 0;          // flips seen
    // RFOM_RES_SCALE (gpu::res_scale): internal resolution. Every render surface (colour, depth,
    // the AA double-width ones, blit destinations) gets res_scale times its pixels in each direction
    // on the GPU; its logical size (Surface::width / height, what guest memory and the game's
    // coordinates use) stays. Viewports, scissors, clear rects, blit and depth-copy texel positions
    // and f[WPOS] are scaled accordingly; texture coordinates are normalised by the logical size,
    // so they need nothing.
    const u32 res_scale = gpu::res_scale();
    // RFOM_AA_NATIVE=1: 2x AA passes (DIAGONAL_CENTERED, double-width surfaces) are drawn at their
    // pixel size instead: one sample per pixel. R3's scene (960x704 in a 1920x704 AA surface) was
    // 5760x2112 GPU pixels at RFOM_RES_SCALE=3, 8-12 ms of a 4K frame. The surface keeps its
    // memory layout for everything that reads it: textures address it as width x 2 (normalised or
    // texel coordinates both land on the narrow surface), NV3089 copies scale x by 1/2. With
    // RFOM_POSTAA the game's resolve output gets our edge AA instead.
    const bool aa_native = [] { const char* e = std::getenv("RFOM_AA_NATIVE"); return e && *e == '1'; }();
    // RFOM_SHADOW_SCALE=<1-4>: shadow maps (passes with a Z16 depth surface, 32x32 ... 640x800 in
    // the game) at this many times their pixels (at least RFOM_RES_SCALE); RFOM_SHADOW_PCF=1: shadow lookups average
    // a 3x3 grid of bilinear depth comparisons (soft edges) instead of one.
    const u32 shadow_scale = [] {
        const char* e = std::getenv("RFOM_SHADOW_SCALE");
        u32 s = e ? u32(std::atoi(e)) : 1u;
        return s >= 1 && s <= 4 ? s : 1u;
    }();
    const bool shadow_pcf = [] { const char* e = std::getenv("RFOM_SHADOW_PCF"); return e && *e == '1'; }();
    // RFOM_GLASS_REFLECT=<0-1>: cube-map samples of alpha-blended draws (the game's window glass) are
    // scaled by this. The glass shader multiplies its reflection by ~12-16 (its own constants), so
    // panes come out 2-2.5x over white, clip and bloom past their frames (level 3-2, capture 4929).
    // Unset / 1: the game's look.
    const float glass_reflect = [] {
        const char* e = std::getenv("RFOM_GLASS_REFLECT");
        float k = e ? float(std::atof(e)) : 1.0f;
        return k >= 0.0f && k < 1.0f ? k : 1.0f;
    }();
    std::unordered_set<u64> wpos_dither;  // pixel shader keys whose program uses f[WPOS] only for a dither (wpos_dither_only)
    // RFOM_ALPHA_MIP=<k> (0..1, e.g. 1): in draws with a GREATER / GEQUAL alpha test, each 2D texture
    // sample's alpha comes from a sharper mip (its level x (1 - k); k = 1 = level 0): thin
    // alpha-tested detail (wire mesh, foliage) averaged below the threshold in small mips and popped
    // in and out with distance (owner captures 1164-1418 and 171659, wire baskets). 0 / unset:
    // shaders unchanged.
    const float alpha_mip = [] { const char* e = std::getenv("RFOM_ALPHA_MIP"); return e ? std::max(0.0f, float(std::atof(e))) : 0.0f; }();
    // RFOM_ANISO=<2-16>: anisotropic filtering for every linearly filtered, mipmapped texture the
    // game samples without it (the game sets it on few textures); 0 / unset: the game's own setting.
    const u32 force_aniso = [] {
        const char* e = std::getenv("RFOM_ANISO");
        u32 a = e ? u32(std::atoi(e)) : 0u;
        return a >= 2 ? std::min(a, 16u) : 0u;
    }();
    // Surfaces by (address, size, format): the game switches sizes at one address (shadow maps).
    std::map<u64, Surface> color_surfaces, depth_surfaces;
    std::unordered_map<u32, Surface*> color_at, depth_at;     // last surface bound at an address
    // The colour surfaces at each address, in color_surfaces' (key) order: the per-address searches
    // (view coherence at every target bind, bind_texture's view choice) scanned every colour
    // surface held, at every draw / texture bind.
    using SurfaceViews = std::vector<std::pair<u64, Surface*>>;
    std::unordered_map<u32, SurfaceViews> color_views;
    const SurfaceViews& color_views_at(u32 address) const {
        static const SurfaceViews none;
        auto it = color_views.find(address);
        return it == color_views.end() ? none : it->second;
    }
    u64 bind_seq = 0;                                          // Surface::bound_seq counter
    std::unordered_map<const Surface*, DepthCopy> depth_copies;
    ID3D12PipelineState* depth_copy_pso = nullptr;
    bool depth_copy_failed = false;
    DepthCopy* depth_as_color(Surface& z, std::string& why);
    // An A8R8G8B8 colour surface read as a Y16_X16 texture (R2 packs its downsampled depth into
    // ARGB bytes and reads the pairs back as 16-bit values): the same bits in an R16G16 texture.
    std::unordered_map<const Surface*, DepthCopy> y16_copies[2];  // [1]: as Y16_X16_FLOAT (R16G16_FLOAT)
    ID3D12PipelineState* y16_copy_pso[2] = {};
    bool y16_copy_failed = false;
    u64 y16_copy_hits = 0, y16_copy_draws = 0;  // conversions reused / done
    static bool y16f_on() { static const bool v = [] { const char* e = std::getenv("RFOM_Y16F_SURFACE"); return !(e && *e == '0'); }(); return v; }
    DepthCopy* color_as_y16x16(Surface& s, std::string& why, bool fp = false);
    u64 surfaces_created = 0, textures_uploaded = 0, surface_syncs = 0, surfaces_moved = 0;  // (surface_syncs: view coherence copies, surface(); surfaces_moved: memory_copied)
    u64 sampler_resets = 0;  // sampler heap full: submitted and waited for the GPU to go idle (draw)
    u64 srv_ring_splits = 0;  // shader-visible descriptors low: frame submitted in two parts (draw)
    u32 write_gen = 0;      // mem::poll_writes generation at the last flip (0: no write watching)
    bool fresh_textures = false;  // RFOM_FRESH=textures: every texture uploaded again once per frame
    bool watching = false;
    std::vector<u32> rtv_free, dsv_free;
    std::unordered_map<u64, Texture> textures;
    std::unordered_map<u64, std::vector<u8>> vs_cache, ps_cache;
    std::unordered_map<u64, u32> vs_inputs;  // vertex attributes each vertex program reads
    std::unordered_map<u64, u32> vs_vtex;    // vertex texture units each vertex program fetches from (TXL)
    std::unordered_map<u64, u32> vs_consts;  // constants each vertex program reads: c[0 .. n - 1]
    // RFOM_WATER: first of the four VP constants the program's position comes from (DP4 o[0].x/y/w
    // with c[k], c[k+1], c[k+3]); -1 = some other form
    std::unordered_map<u64, s32> vs_hpos;
    std::set<u64> failed_shaders, failed_psos;
    std::unordered_map<u64, ID3D12PipelineState*> psos;
    // compiles (see CompilePool): pool == nullptr runs them inline
    CompilePool* pool = nullptr;
    std::unordered_set<u64> compiling;  // shader / PSO keys queued and not collected yet
    void finish(CompileJob& j);
    // Pipeline states take the driver ~1-20 ms: created inline up to this much per frame (no
    // draw is skipped in steady play), queued beyond it (hundreds at the start of a level).
    static constexpr double kInlinePsoMs = 4.0;
    double inline_pso_ms = 0;  // this frame
    // runs the job now (inline mode: then true) or queues it (false: the draw waits)
    bool submit(std::unique_ptr<CompileJob> j) {
        if (j->kind == CompileJob::PSO && pool) {
            // in the pipeline library: loaded now (fast); with a library from an earlier run,
            // pipelines not in it are queued (cold driver compiles stalled the FIFO thread)
            j->pd.VS = {j->vs.data(), j->vs.size()};
            j->pd.PS = {j->ps.data(), j->ps.size()};
            if (!j->warm && (j->pso = psolib::load(j->pd, j->key, j->bounds))) { finish(*j); return true; }
            // (RFOM_RSX_PACK: built ahead by the precompile, in the pack's library under its description's name)
            if ((pack_state_lookup || j->warm) && !j->bounds && (j->pso = psolib::pack_load(j->pd))) {
                if (!j->warm) pack_state_hits++;
                finish(*j);
                return true;
            }
            // Killzone 2 (owner run kz2_visible02, 2026-11-10): with a warm library every new state went to the
            // background and its draws were skipped until it was built, 200-600 draws per 150 frames: the
            // hangar ceiling missing for a frame (sequence 4274, frames 4274 / 4285 / 4294), "polygons that pop
            // in and out". New states took 0.4-1.6 ms each there, so they are built inline within the frame's
            // budget (kInlinePsoMs) like with a cold library, and queued beyond it. RFOM_PSO_INLINE=0: always queued.
            static const bool inline_warm = [] { const char* e = std::getenv("RFOM_PSO_INLINE"); return !(e && *e == '0'); }();
            if (psolib::warm() && !(inline_warm && !batch_compiles && inline_pso_ms < kInlinePsoMs)) {
                compiling.insert(j->key);
                j->background = true;
                pool->push(std::move(j));
                return false;
            }
        }
        bool now = !pool || (!batch_compiles && j->kind == CompileJob::PSO && inline_pso_ms < kInlinePsoMs);
        if (now) {
            run_job(*j, dev);
            if (j->kind == CompileJob::PSO) inline_pso_ms += j->ms;
            finish(*j);
            return true;
        }
        compiling.insert(j->key);
        j->background = true;
        pool->push(std::move(j));
        return false;
    }
    void collect() {
        if (!pool) return;
        for (auto& j : pool->take_done()) { compiling.erase(j->key); finish(*j); }
    }
    u64 drawn = 0, skipped = 0, drawn_total = 0;
    std::map<std::string, u64> skip_reasons;  // since the last 150-frame report
    // draws waiting on a compile, by kind (vertex program, fragment program, pipeline state), and of those the
    // compiles a draw queued itself (the rest waited on one already queued); with the skip report
    u64 wait_kind[3] = {}, wait_new[3] = {};
    u64 frame_draws = 0;
    static float weapon_floor() {  // RFOM_WEAPON_FLOOR=<ceiling>[:<gain, default 64>], 0 = off (see draw())
        static const float f = [] { const char* e = std::getenv("RFOM_WEAPON_FLOOR"); return e ? std::max(0.0f, float(std::atof(e))) : 0.0f; }();
        return f;
    }
    static float weapon_floor_gain() {
        static const float g = [] {
            const char* e = std::getenv("RFOM_WEAPON_FLOOR");
            const char* c = e ? std::strchr(e, ':') : nullptr;
            return c ? std::max(1.0f, float(std::atof(c + 1))) : 64.0f;
        }();
        return g;
    }
    // per-draw scratch, kept to avoid allocating per draw
    std::vector<u32> scratch_run, scratch_idx, scratch_line;
    struct VertexCopy { u32 src, offset, bytes; };
    std::vector<VertexCopy> scratch_copies;
    FpInfo scratch_fp;
    // Index conversion cache (Heavenly Sword at 4K + 60 fps, 2026-11-06): the FIFO thread spent a quarter
    // of its time turning every draw's indices into a D3D list (~10 M indices a frame, strips to triangles,
    // vertex range), and at 4K it was the frame's limit (battlefield cp2: ~85 % busy, 21 ms frames). The
    // converted list, its vertex range and topology are kept per index set (address, chunks, format, base,
    // restart, primitive) and reused while the write watch (as for textures) shows the index bytes
    // unchanged since the entry was made. Only with the write watch on (write_gen != 0: the game, not the
    // replay). RFOM_INDEX_CACHE=0 off, RFOM_INDEX_CACHE_MB=<n> the cap (default 1024; entries unused for
    // 300 frames go first, then the lot).
    struct IdxEntry {
        std::vector<u32> list;
        u32 vmin = 0, vmax = 0, addr = 0, bytes = 0, generation = 0;
        D3D12_PRIMITIVE_TOPOLOGY_TYPE topo = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        u64 last_frame = 0;
        D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;  // the list in an upload-heap page (idx_pages): the draw's index buffer, no upload per draw
    };
    std::unordered_map<u64, IdxEntry> idx_cache;
    // The lists' GPU copies: bump-allocated from 4 MB upload-heap pages, mapped for good; single evictions do not
    // reclaim page space (a level's lists are a few MB), the whole cache goes when it exceeds the cap.
    std::vector<ID3D12Resource*> idx_pages;
    u8* idx_page_cpu = nullptr;
    u64 idx_page_used = 0, idx_page_size = 0, idx_pages_bytes = 0;
    D3D12_GPU_VIRTUAL_ADDRESS idx_page_gpu = 0;
    D3D12_GPU_VIRTUAL_ADDRESS idx_alloc(const u32* data, u64 copy_bytes) {
        const u64 bytes = (copy_bytes + 255) & ~u64(255);  // (the slot; only copy_bytes are read from the list)
        if (!idx_page_cpu || idx_page_used + bytes > idx_page_size) {
            idx_page_size = std::max<u64>(bytes, u64(4) << 20);
            ID3D12Resource* r = buffer(D3D12_HEAP_TYPE_UPLOAD, idx_page_size, D3D12_RESOURCE_STATE_GENERIC_READ);
            void* p = nullptr;
            if (FAILED(r->Map(0, nullptr, &p))) fatal("renderer: cannot map an index cache page");
            idx_pages.push_back(r);
            idx_page_cpu = static_cast<u8*>(p);
            idx_page_gpu = r->GetGPUVirtualAddress();
            idx_page_used = 0;
            idx_pages_bytes += idx_page_size;
        }
        std::memcpy(idx_page_cpu + idx_page_used, data, copy_bytes);
        const D3D12_GPU_VIRTUAL_ADDRESS at = idx_page_gpu + idx_page_used;
        idx_page_used += bytes;
        return at;
    }
    void idx_clear() {  // (everything, rebuilt as the draws come; the pages go once the GPU is past them)
        idx_clears++;
        if (idx_clears <= 3 || idx_clears % 100 == 0)
            log(Log::Info, "renderer: index cache full (%llu MB in %zu pages, %zu lists): emptied (%llu so far)", (unsigned long long)(idx_pages_bytes >> 20),
                idx_pages.size(), idx_cache.size(), (unsigned long long)idx_clears);
        idx_evicted += idx_cache.size();
        idx_cache.clear();
        idx_cache_bytes = 0;
        for (ID3D12Resource* r : idx_pages) retire(r);
        idx_pages.clear();
        idx_page_cpu = nullptr;
        idx_page_used = idx_page_size = idx_pages_bytes = 0;
        idx_page_gpu = 0;
    }
    u64 idx_cache_bytes = 0, idx_hits = 0, idx_misses = 0, idx_stale = 0, idx_evicted = 0, idx_mismatches = 0, idx_clears = 0;
    const bool idx_cache_on = [] { const char* e = std::getenv("RFOM_INDEX_CACHE"); return !(e && *e == '0'); }();
    // RFOM_INDEX_CACHE=2 (verification runs): every hit is converted again and compared with the entry
    const bool idx_verify = [] { const char* e = std::getenv("RFOM_INDEX_CACHE"); return e && *e == '2'; }();
    const u64 idx_cache_cap = [] { const char* e = std::getenv("RFOM_INDEX_CACHE_MB"); const long long mb = e ? std::atoll(e) : 0; return u64(mb > 0 ? mb : 1024) << 20; }();
    void evict_index_cache() {
        if (idx_cache_bytes + idx_pages_bytes <= idx_cache_cap) return;
        for (auto it = idx_cache.begin(); it != idx_cache.end();) {
            if (it->second.last_frame + 300 < frame) {
                idx_cache_bytes -= it->second.list.capacity() * 4;
                idx_evicted++;
                it = idx_cache.erase(it);
            } else ++it;
        }
        if (idx_cache_bytes + idx_pages_bytes > idx_cache_cap) idx_clear();
    }
    // Vertex uploads reused by later draws of the same command list that read exactly the same
    // local-memory ranges (repeated meshes); cleared by a new list and by RSX transfer methods.
    std::unordered_map<u64, D3D12_GPU_VIRTUAL_ADDRESS> vb_reuse;
    u64 vb_reuse_serial = ~0ull, vb_reuse_transfers = ~0ull;
    // vertex program constants: re-uploaded only when Core::const_version changed or a new
    // command list began (7.5 KB per draw otherwise: ~26 MB per level 1 frame)
    u64 list_serial = 0, vcb_serial = ~0ull, vcb_version = ~0ull;
    u32 vcb_count = 0;  // constants in the current block
    D3D12_GPU_VIRTUAL_ADDRESS vcb_gpu = 0;
    // vertex program key of the previous draw (see vertex_shader)
    bool vs_memo_valid = false;
    u64 vs_memo_version = 0, vs_memo_key = 0;
    u32 vs_memo_start = 0, vs_memo_bits = 0;
    // aux: readbacks outside the frame
    ID3D12CommandAllocator* aux_alloc = nullptr;
    ID3D12GraphicsCommandList* aux_list = nullptr;
    ID3D12Resource* readback = nullptr;
    u64 readback_size = 0;
    // asynchronous readback (flip's async_readback): its own list and buffer, one in flight
    ID3D12CommandAllocator* async_alloc = nullptr;
    ID3D12GraphicsCommandList* async_list = nullptr;
    ID3D12Resource* async_rb = nullptr;
    u64 async_rb_size = 0, async_fence = 0;  // (0: none pending)
    std::mutex async_m;  // (take_readback runs on the live view's own thread; flip skips a copy while it reads)
    u32 async_w = 0, async_h = 0, async_pitch = 0;
    bool debug = std::getenv("RFOM_RENDER_DEBUG") != nullptr;  // per-draw log lines

    bool init();
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_srv(u32 i) const {
        D3D12_CPU_DESCRIPTOR_HANDLE h = srv_cpu->GetCPUDescriptorHandleForHeapStart();
        h.ptr += size_t(i) * srv_inc;
        return h;
    }
    u32 alloc_srv() {
        srv_epoch++;  // a slot may now describe another resource: cached descriptor tables are stale
        if (!srv_free.empty()) { u32 i = srv_free.back(); srv_free.pop_back(); return i; }
        if (srv_next >= kSrvCpu) fatal("renderer: out of CPU SRV descriptors");
        return srv_next++;
    }
    void barrier(Tracked& t, D3D12_RESOURCE_STATES to) {
        if (t.state == to) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t.res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = t.state;
        b.Transition.StateAfter = to;
        list->ResourceBarrier(1, &b);
        t.state = to;
        if (to & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                  D3D12_RESOURCE_STATE_DEPTH_WRITE))
            t.writes++;
    }
    ID3D12Resource* buffer(D3D12_HEAP_TYPE heap, u64 size, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES hp{heap};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = size;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r = nullptr;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)))) {
            gpu::log_device_removed();
            fatal("renderer: cannot allocate a %llu-byte buffer", (unsigned long long)size);
        }
        return r;
    }
    u64 upload_bytes = 0, vcb_uploads = 0, vertex_bytes = 0, index_bytes = 0;  // this frame (the frame log): allocated, copies
    Upload upload(u64 size, u64 align = 256) {
        upload_bytes += size;
        Slot& s = slots[slot];
        for (;;) {
            if (s.chunk < s.chunks.size()) {
                Chunk& c = s.chunks[s.chunk];
                u64 at = (c.used + align - 1) & ~(align - 1);
                if (at + size <= c.size) {
                    c.used = at + size;
                    return {c.cpu + at, c.gpu + at, c.buf, at};
                }
                s.chunk++;
                continue;
            }
            Chunk c;
            c.size = std::max(kChunkSize, (size + 0xFFFF) & ~0xFFFFull);
            c.buf = buffer(D3D12_HEAP_TYPE_UPLOAD, c.size, D3D12_RESOURCE_STATE_GENERIC_READ);
            D3D12_RANGE none{0, 0};
            c.buf->Map(0, &none, reinterpret_cast<void**>(&c.cpu));
            c.gpu = c.buf->GetGPUVirtualAddress();
            s.chunks.push_back(c);
        }
    }
    // GPU time per frame by section (timestamp queries; RFOM_GPU_TIMING=0 off): each mark starts a
    // section of its kind that runs to the next mark (kTsNames); draws mark their target's kind
    // when it changes (ts_section); flip() logs the averages every ~600 frames with the renderer's
    // CPU time.
    // RFOM_GPU_DRAW_TIMING=1 (debugging): instead of sections, a timestamp at the start of every
    // draw; each draw is charged the GPU time up to the next draw's start (its copies, transitions
    // and the draw itself), and the most expensive draws of a frame are logged (draw numbers as in
    // RFOM_DRAW_RANGE / RFOM_RENDER_DEBUG).
    static constexpr u32 kTsPerSlot = 4096;
    ID3D12QueryHeap* ts_heap = nullptr;
    ID3D12Resource* ts_read = nullptr;
    const u64* ts_data = nullptr;
    double ts_tick_ms = 0.0;
    bool ts_failed = false;
    struct TsSlot { u32 n = 0; u8 kind[kTsPerSlot]; u32 draw[kTsPerSlot]; } ts_slot[kSlots];
    static bool ts_per_draw() {
        static const bool on = [] { const char* e = std::getenv("RFOM_GPU_DRAW_TIMING"); return e && *e == '1'; }();
        return on;
    }
    u64 ts_draw_frames = 0;
    std::vector<std::string> ts_info[kSlots];  // RFOM_GPU_DRAW_TIMING: what each timestamped draw was
    void ts_draw_mark(u32 draw_no) {
        if (!ts_heap || !open) return;
        TsSlot& t = ts_slot[slot];
        if (t.n >= kTsPerSlot - 1) return;
        list->EndQuery(ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, slot * kTsPerSlot + t.n);
        t.kind[t.n] = 0;
        t.draw[t.n++] = draw_no;
    }
    void ts_report_draws(u32 s, const TsSlot& t, const u64* q) {
        if (t.n < 2 || !(ts_draw_frames++ < 4 || ts_draw_frames % 300 == 0)) return;
        std::vector<std::pair<double, u32>> cost;  // (ms, timestamp index)
        double total = 0;
        for (u32 i = 0; i + 1 < t.n; i++)
            if (q[i] && q[i + 1] >= q[i]) {
                const double ms = double(q[i + 1] - q[i]) * ts_tick_ms;
                cost.push_back({ms, i});
                total += ms;
            }
        std::sort(cost.begin(), cost.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        log(Log::Info, "renderer: GPU per draw: %.2f ms over %u draws; most expensive:", total, t.n - 1);
        const auto& info = ts_info[s];
        for (size_t k = 0; k < cost.size() && k < 8 && cost[k].first >= 0.5; k++) {
            const u32 i = cost[k].second;
            log(Log::Info, "renderer:   draw %u: %.2f ms  %s", t.draw[i], cost[k].first, i < info.size() ? info[i].c_str() : "");
        }
    }
    static constexpr u32 kTsKinds = 8;
    static constexpr const char* kTsNames[kTsKinds] = {"other", "RTAO", "RTSHADOW", "RTREFLECT", "shadow maps", "AA scene", "full-size", "small targets"};
    double gpu_ms[kTsKinds] = {}, cpu_draw_ms = 0.0;
    u64 cpu_draw_tsc = 0, cpu_tsc_mark = 0;  // (Renderer::draw: CPU cycles; flip converts them per log)
    std::chrono::steady_clock::time_point cpu_clock_mark{};
    u64 gpu_frames = 0;
    u8 ts_cur = 0;  // the kind of the draws being recorded (the ray-traced passes return to it)
    void ts_section(u8 kind) {
        if (kind == ts_cur || ts_per_draw()) return;
        ts_cur = kind;
        ts_mark(kind);
    }
    void ts_mark(u8 kind) {
        if (!ts_heap || !open) return;
        TsSlot& t = ts_slot[slot];
        if (t.n >= kTsPerSlot - 1) return;  // (the last one is the end mark)
        list->EndQuery(ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, slot * kTsPerSlot + t.n);
        t.draw[t.n] = 0;  // (not a draw: frame start, AO passes)
        t.kind[t.n++] = kind;
    }
    void ts_collect(u32 s) {  // (the slot's fence has passed)
        TsSlot& t = ts_slot[s];
        if (ts_data && t.n >= 2 && ts_per_draw()) ts_report_draws(s, t, ts_data + size_t(s) * kTsPerSlot);
        else if (ts_data && t.n >= 2) {
            const u64* q = ts_data + size_t(s) * kTsPerSlot;
            for (u32 i = 0; i + 1 < t.n; i++)
                if (q[i + 1] >= q[i] && t.kind[i] < kTsKinds) gpu_ms[t.kind[i]] += double(q[i + 1] - q[i]) * ts_tick_ms;
        }
        t.n = 0;
    }
    void ts_init() {
        static const bool off = [] { const char* e = std::getenv("RFOM_GPU_TIMING"); return e && *e == '0'; }();
        if (off || ts_heap || ts_failed) return;
        ts_failed = true;
        D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots * kTsPerSlot, 0};
        UINT64 freq = 0;
        if (FAILED(dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&ts_heap))) || FAILED(g->queue->GetTimestampFrequency(&freq)) || !freq) {
            release(ts_heap);
            return;
        }
        ts_read = buffer(D3D12_HEAP_TYPE_READBACK, u64(kSlots) * kTsPerSlot * 8, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_RANGE all{0, size_t(kSlots) * kTsPerSlot * 8};
        void* p = nullptr;
        if (!ts_read || FAILED(ts_read->Map(0, &all, &p))) {
            release(ts_heap);
            return;
        }
        ts_data = static_cast<const u64*>(p);
        ts_tick_ms = 1000.0 / double(freq);
        ts_failed = false;
    }
    // Occlusion queries (GET_REPORT type 1, ZPASS_PIXEL_CNT). The RSX counts the samples that pass
    // the depth / stencil tests; CLEAR_REPORT_VALUE(1) resets the count and GET_REPORT writes it.
    // Here one D3D12 occlusion query segment runs from a clear or a report to the next report (and
    // is split at command-list ends); a report is the sum of its segments since the last clear,
    // written into the report's value word in guest memory once the GPU has finished them (the
    // core writes the timestamp and a "visible" count at once, so a query the game reads too early
    // never hides anything: R3 uses a fresh report slot per query, and reading the slot's old value
    // culled visible objects for a frame (owner run visible_06: flicker, popping)). Draws skipped by the renderer
    // (a shader still compiling) make the open segment count as visible. ZPASS_PIXEL_COUNT_ENABLE
    // (0x1D84) is not looked at: R3 never sets it (the cellGcm start-up state is not replayed here)
    // yet relies on real counts; it brackets each query with a clear and a report.
    // Before 2026-10-30 every query reported 0x10000 "visible": R3's terraformer light flare showed
    // through walls (owner capture 16528/16529). Popping in visible_07 was late counts
    // landing on reused report slots (see occ_write_finished); with that guarded, no popping live
    // (owner, visible_08). RFOM_OCCLUSION=0: every query reports "visible" (the old behaviour).
    static constexpr u32 kOccPerSlot = 4096;
    static constexpr u64 kOccVisible = 0x10000;  // (what a skipped draw / an overflow counts)
    ID3D12QueryHeap* occ_heap = nullptr;
    ID3D12Resource* occ_read = nullptr;
    const u64* occ_data = nullptr;
    bool occ_failed = false;
    bool occ_counting = false;               // a clear has been seen: segments run
    u32 occ_open_index = ~0u;                // the query of the open segment (in the open list)
    bool occ_open_visible = false;           // a draw in the open segment was skipped
    std::vector<u64> occ_slot_ids[kSlots];   // global query id of each query index used in the slot's list
    u64 occ_next_id = 1;
    std::unordered_map<u64, u64> occ_samples;  // finished queries: id -> samples passed
    std::vector<u64> occ_since_clear;          // segments since the last CLEAR_REPORT_VALUE(1)
    bool occ_visible_since_clear = false;      // a skipped draw / an overflow since then
    struct OccReport { u32 addr; std::vector<u64> ids; bool visible; u64 stamp; };  // stamp: the slot's timestamp words then
    std::deque<OccReport> occ_pending;
    static bool occ_enabled() {
        static const bool on = [] { const char* e = std::getenv("RFOM_OCCLUSION"); return !(e && *e == '0'); }();
        return on;
    }
    void occ_init() {
        if (occ_heap || occ_failed) return;
        occ_failed = true;
        D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_OCCLUSION, kSlots * kOccPerSlot, 0};
        if (FAILED(dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&occ_heap)))) return;
        occ_read = buffer(D3D12_HEAP_TYPE_READBACK, u64(kSlots) * kOccPerSlot * 8, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_RANGE all{0, size_t(kSlots) * kOccPerSlot * 8};
        void* p = nullptr;
        if (!occ_read || FAILED(occ_read->Map(0, &all, &p))) { release(occ_heap); return; }
        occ_data = static_cast<const u64*>(p);
        occ_failed = false;
    }
    void occ_begin_segment() {  // (only with the list open; begin_frame starts one otherwise)
        if (!occ_counting || !open || occ_open_index != ~0u) return;
        occ_init();
        std::vector<u64>& ids = occ_slot_ids[slot];
        if (!occ_heap || ids.size() >= kOccPerSlot) { occ_visible_since_clear = true; return; }
        occ_open_index = slot * kOccPerSlot + u32(ids.size());
        occ_open_visible = false;
        ids.push_back(occ_next_id);
        occ_since_clear.push_back(occ_next_id++);
        list->BeginQuery(occ_heap, D3D12_QUERY_TYPE_OCCLUSION, occ_open_index);
    }
    void occ_end_segment() {
        if (occ_open_index == ~0u) return;
        list->EndQuery(occ_heap, D3D12_QUERY_TYPE_OCCLUSION, occ_open_index);
        occ_open_index = ~0u;
        if (occ_open_visible) occ_visible_since_clear = true;
    }
    void occ_skipped() {  // a draw the renderer did not draw
        if (occ_counting) occ_open_visible = occ_visible_since_clear = true;
    }
    void occ_resolve() {  // (end of the slot's command list)
        occ_end_segment();
        const auto& ids = occ_slot_ids[slot];
        if (occ_heap && !ids.empty())
            list->ResolveQueryData(occ_heap, D3D12_QUERY_TYPE_OCCLUSION, slot * kOccPerSlot, UINT(ids.size()), occ_read, u64(slot) * kOccPerSlot * 8);
    }
    void occ_collect(u32 s) {  // (the slot's fence has passed)
        auto& ids = occ_slot_ids[s];
        if (occ_data)
            for (size_t i = 0; i < ids.size(); i++) occ_samples[ids[i]] = occ_data[size_t(s) * kOccPerSlot + i];
        ids.clear();
        occ_write_finished();
        occ_prune();
    }
    void occ_write_finished() {
        while (!occ_pending.empty()) {
            OccReport& r = occ_pending.front();
            u64 n = r.visible ? kOccVisible : 0;
            bool ready = true;
            for (u64 id : r.ids) {
                auto it = occ_samples.find(id);
                if (it == occ_samples.end()) { ready = false; break; }
                n += it->second;
            }
            if (!ready) break;  // (reports finish in order: their queries do)
            // Only while the slot still holds this report: the game reuses its report slots, and a
            // count arriving after the slot was given to a newer query overwrote that query's
            // "visible" with an older object's count (often 0): objects popped (owner run visible_07).
            const bool same = mem::is_committed(r.addr + 15) && std::memcmp(mem::base() + r.addr, &r.stamp, 8) == 0;
            if (same) write_be32(mem::base() + r.addr + 8, u32(std::min<u64>(n, 0xFFFFFFFFu)));
            // RFOM_OCC_LOG=<n> (debugging): the first n reports with their counts
            static const u32 log_n = [] { const char* e = std::getenv("RFOM_OCC_LOG"); return e ? u32(std::atoi(e)) : 0u; }();
            static u32 logged = 0;
            if (logged < log_n && ++logged)
                log(Log::Info, "renderer: occlusion report %08X = %llu samples (%zu segments%s%s)", r.addr, (unsigned long long)n, r.ids.size(),
                    r.visible ? ", a skipped draw counted visible" : "", same ? "" : "; slot reused, not written");
            occ_pending.pop_front();
        }
    }
    // Forgets finished queries no report can name any more. Once per collected command list: run
    // after every report (scanning the pending reports and the whole map) it was 7 % of the FIFO
    // thread at ~7,000 draws and ~300 reports a frame (headless 4K run k4_b).
    void occ_prune() {
        u64 keep = occ_since_clear.empty() ? occ_next_id : occ_since_clear.front();
        if (!occ_pending.empty() && !occ_pending.front().ids.empty()) keep = std::min(keep, occ_pending.front().ids.front());
        for (auto it = occ_samples.begin(); it != occ_samples.end();) it = it->first < keep ? occ_samples.erase(it) : std::next(it);
    }
    void occ_clear() {
        if (!occ_enabled()) return;
        occ_end_segment();
        occ_counting = true;
        occ_since_clear.clear();
        occ_visible_since_clear = false;
        occ_begin_segment();
    }
    bool occ_report(u32 addr) {  // false: the core writes its "visible" placeholder
        if (!occ_enabled() || !occ_counting) return false;
        occ_end_segment();
        u64 stamp = 0;
        if (mem::is_committed(addr + 15)) std::memcpy(&stamp, mem::base() + addr, 8);
        occ_pending.push_back({addr, occ_since_clear, occ_visible_since_clear, stamp});
        occ_begin_segment();
        occ_write_finished();
        return true;
    }
    // Small colour surfaces written back to guest memory. The RSX renders into memory; the renderer
    // keeps surfaces on the GPU, so the memory under them held stale bytes. R3 renders two 16x16
    // lightmap crops per bullet / explosion mark into a heap that it compacts with NV0039 copies
    // (memory_copied) and also rewrites with CPU / SPU copies: a crop that existed only on the GPU
    // came back as stale bytes (purple / green / rainbow marks, owner run visible_10, captures
    // 5988 / 32184 / 38351). Every 8-bit colour surface of up to kSmallSurface bytes that was a
    // target in a command list is copied into a readback buffer at the list's end; once its fence
    // has passed, its pixels (averaged down from RFOM_RES_SCALE) go into guest memory unless the
    // game changed that memory in the meantime (its write wins). RFOM_SURFACE_WRITEBACK=0 off.
    static bool wb_enabled() {
        static const bool on = [] { const char* e = std::getenv("RFOM_SURFACE_WRITEBACK"); return !(e && *e == '0'); }();
        return on;
    }
    // RFOM_MAIN_TARGET_SYNC (default on, with the write-back): see before_user_command.
    static bool main_sync_enabled() {
        static const bool on = [] { const char* e = std::getenv("RFOM_MAIN_TARGET_SYNC"); return wb_enabled() && !(e && *e == '0'); }();
        return on;
    }
    static constexpr u32 kWbPerList = 512;
    struct WbItem { u32 address, width, height, pitch, scale; u64 serial, hash, offset; u32 row_pitch; u64 seq, frame, moved; bool force = false; };
    std::unordered_set<Surface*> wb_force;  // (before_user_command: written back whatever their size, no memory check)
    ID3D12Resource* wb_buf[kSlots] = {};
    const u8* wb_map[kSlots] = {};
    u64 wb_cap[kSlots] = {};
    std::vector<WbItem> wb_items[kSlots];
    std::unordered_set<Surface*> wb_dirty;     // targets since the last schedule
    std::unordered_map<u32, u64> wb_written;   // address -> hash of the bytes written back there last
    u64 surface_serial = 0, wb_count = 0, wb_skipped = 0;
    void wb_note(Surface& s) {  // (a colour surface becomes a target)
        // (render targets in main memory, whatever their size: written back at the next user command)
        if (main_sync_enabled() && !s.depth && s.t.res && (s.address < kLocalBase || s.address >= kLocalBase + kLocalSize))
            main_targets.insert(&s);
        if (!wb_enabled() || s.depth || !s.t.res || s.pitch < s.width * 4 || u64(s.pitch) * s.height > kSmallSurface) return;
        if (s.dxgi != DXGI_FORMAT_B8G8R8A8_UNORM && s.dxgi != DXGI_FORMAT_R8G8B8A8_UNORM) return;
        if (s.format != 4 && s.format != 5 && s.format != 8 && (s.format < 14 || s.format > 16)) return;  // (16-bit RGB is kept at 8 bits)
        wb_dirty.insert(&s);
    }
    void wb_schedule() {  // (the open list's end)
        if (wb_dirty.empty()) return;
        auto& items = wb_items[slot];
        std::vector<Surface*> todo;
        u64 total = 0;
        for (auto it = wb_dirty.begin(); it != wb_dirty.end() && todo.size() < kWbPerList;) {
            Surface* s = *it;
            it = wb_dirty.erase(it);
            // Only while its memory is what it was when the surface was last a target: otherwise the
            // game has put newer data there since (a later NV0039 copy of the same compaction moving
            // another block's vertices / indices over a crop that had just moved; its write-back then
            // replaced those indices with pixels: blood decals stretched across the screen, capture
            // 27678 draw 1683).
            // (a forced write-back, synchronous with the GPU work before it, skips the check: no newer game data can be there)
            const bool force = wb_force.erase(s) != 0;
            const u64 hash = force ? 1 : surface_mem_hash(*s);
            if (!force && (!hash || hash != s->mem_hash)) { if (hash) wb_skipped++; continue; }
            const u32 w = s->width * s->scale, h = s->height * s->scale, row = (w * 4 + 255) & ~255u;
            total = (total + 511) & ~u64(511);
            items.push_back({s->address, s->width, s->height, s->pitch, s->scale, s->serial, hash, total, row, s->bound_seq, frame, s->moved_frame, force});
            total += u64(row) * h;
            todo.push_back(s);
        }
        if (todo.empty()) return;
        if (total > wb_cap[slot]) {
            if (wb_buf[slot]) retire(wb_buf[slot]);  // (its last list has finished: this slot's fence)
            wb_map[slot] = nullptr;
            wb_cap[slot] = std::max<u64>(total * 2, 256 * 1024);
            wb_buf[slot] = buffer(D3D12_HEAP_TYPE_READBACK, wb_cap[slot], D3D12_RESOURCE_STATE_COPY_DEST);
            void* p = nullptr;
            D3D12_RANGE none{0, 0};
            if (!wb_buf[slot] || FAILED(wb_buf[slot]->Map(0, &none, &p))) {
                release(wb_buf[slot]);
                wb_cap[slot] = 0;
                items.clear();
                return;
            }
            wb_map[slot] = static_cast<const u8*>(p);
        }
        for (size_t i = 0; i < todo.size(); i++) {
            Surface* s = todo[i];
            const WbItem& it = items[items.size() - todo.size() + i];
            D3D12_TEXTURE_COPY_LOCATION to{wb_buf[slot], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{s->t.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            to.PlacedFootprint.Offset = it.offset;
            to.PlacedFootprint.Footprint = {s->t.res->GetDesc().Format, it.width * it.scale, it.height * it.scale, 1, it.row_pitch};
            D3D12_BOX box{0, 0, 0, it.width * it.scale, it.height * it.scale, 1};
            barrier(s->t, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
        }
        view_epoch++;  // (states changed: targets are set again)
    }
    void wb_collect(u32 s) {  // (the slot's fence has passed)
        auto& items = wb_items[s];
        // First which ones the game left alone, then the writes oldest binding first: overlapping
        // surfaces end up as the RSX's memory would, the newest on top.
        std::vector<const WbItem*> ok;
        for (const WbItem& it : items) {
            const u32 bytes = it.pitch * it.height;
            if (!wb_map[s] || !mem::is_committed(it.address) || !mem::is_committed(it.address + bytes - 1)) continue;
            const u64 now = it.force ? it.hash : hash_words(mem::base() + it.address, bytes) | 1;
            if (now != it.hash) {  // (unless only our own earlier write-back changed it)
                auto wr = wb_written.find(it.address);
                if (wr == wb_written.end() || wr->second != now) { wb_skipped++; continue; }
            }
            ok.push_back(&it);
        }
        std::sort(ok.begin(), ok.end(), [](const WbItem* a, const WbItem* b) { return a->seq < b->seq; });
        for (const WbItem* ip : ok) {
            const WbItem& it = *ip;
            const u32 bytes = it.pitch * it.height;
            u8* g = mem::base() + it.address;
            const u8* p = wb_map[s] + it.offset;
            const u32 n = it.scale, nn = n * n;
            for (u32 y = 0; y < it.height; y++)
                for (u32 x = 0; x < it.width; x++) {
                    u32 sum[4] = {};
                    for (u32 v = 0; v < n; v++)
                        for (u32 u = 0; u < n; u++) {
                            const u8* q = p + size_t(y * n + v) * it.row_pitch + size_t(x * n + u) * 4;
                            for (u32 c = 0; c < 4; c++) sum[c] += q[c];
                        }
                    // texel bytes in memory order (little-endian u32) -> the guest's big-endian word
                    const u32 texel = (sum[0] + nn / 2) / nn | ((sum[1] + nn / 2) / nn) << 8 | ((sum[2] + nn / 2) / nn) << 16 | ((sum[3] + nn / 2) / nn) << 24;
                    write_be32(g + size_t(y) * it.pitch + x * 4, texel);
                }
            // RFOM_WB_STATS=1 (diagnostics): min / max / mean of the first 32 forced write-backs, as floats (F_X32 targets) and
            // as their bytes' average (8-bit targets)
            static const bool wb_stats = [] { const char* e = std::getenv("RFOM_WB_STATS"); return e && *e == '1'; }();
            static std::atomic<u32> stats_n{0};
            if (RFOM_UNLIKELY(wb_stats) && it.force && stats_n.fetch_add(1) < 32) {
                float lo = 1e30f, hi = -1e30f;
                double sum = 0, bsum = 0;
                for (u32 y = 0; y < it.height; y++)
                    for (u32 x = 0; x < it.width; x++) {
                        const u32 wv = read_be32(g + size_t(y) * it.pitch + x * 4);
                        const float f = std::bit_cast<float>(wv);
                        if (std::isfinite(f)) { lo = std::min(lo, f); hi = std::max(hi, f); sum += f; }
                        bsum += double((wv >> 24) + ((wv >> 16) & 255) + ((wv >> 8) & 255) + (wv & 255)) / 4;
                    }
                const double n = double(it.width) * it.height;
                log(Log::Info, "renderer: forced write-back %08X %ux%u: as floats %g .. %g (mean %g); byte mean %.1f", it.address, it.width, it.height, lo, hi,
                    sum / n, bsum / n);
            }
            const u64 h = hash_words(g, bytes) | 1;
            wb_written[it.address] = h;
            // RFOM_WB_LOG=1 (diagnostics): every write-back, with the frame it was scheduled in and
            // the frame an NV0039 copy last moved the surface (0: drawn there)
            static const bool wb_log = [] { const char* e = std::getenv("RFOM_WB_LOG"); return e && *e == '1'; }();
            if (wb_log)
                log(Log::Info, "renderer: write-back %08X-%08X (%ux%u, serial %llu) scheduled frame %llu, moved frame %llu, now %llu", it.address,
                    it.address + bytes, it.width, it.height, (unsigned long long)it.serial, (unsigned long long)it.frame, (unsigned long long)it.moved,
                    (unsigned long long)frame);
            for (const auto& [k, vp] : color_views_at(it.address))  // (any view: the one written back need not be color_at's)
                if (vp->serial == it.serial) vp->mem_hash = h;
            wb_count++;
        }
        items.clear();
    }
    void begin_frame() {
        if (open) return;
        ft::Scope ft_begin(ft::Begin);
        Slot& s = slots[slot];
        { ft::Scope ft_scope(ft::SlotWait); gpu::wait(s.fence); }
        ts_init();
        ts_collect(slot);
        occ_collect(slot);
        wb_collect(slot);
        for (u32 o = 0; o < kSlots; o++)  // (counts as soon as the GPU has them, not when that slot is reused)
            if (o != slot && gpu::completed(slots[o].fence)) {
                if (!occ_slot_ids[o].empty()) occ_collect(o);
                if (!wb_items[o].empty()) wb_collect(o);
            }
        {
            ft::Scope ft_scope(ft::Release);
            release_later(s.garbage);
        }
        for (Chunk& c : s.chunks) c.used = 0;
        s.chunk = 0;
        list_serial++;  // uploads of earlier command lists are gone
        s.alloc->Reset();
        list->Reset(s.alloc, nullptr);
        ID3D12DescriptorHeap* heaps[] = {srv_gpu, sampler_gpu};
        list->SetDescriptorHeaps(2, heaps);
        list->SetGraphicsRootSignature(root);
        if (rt_on) list->SetGraphicsRootUnorderedAccessView(kRootRtVerts, rt_verts.res->GetGPUVirtualAddress());
        ring_pos = slot * (kSrvRing / kSlots);
        open = true;
        occ_begin_segment();  // (an occlusion count runs on across command lists)
        ts_mark(ts_cur);  // (a frame split by a mid-frame submit continues the kind it was in)
    }
    void end_frame() {
        if (!open) return;
        ft::Scope ft_scope(ft::Submit);
        if (ts_heap) {
            TsSlot& t = ts_slot[slot];
            list->EndQuery(ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, slot * kTsPerSlot + t.n);
            t.kind[t.n++] = 255;
            list->ResolveQueryData(ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, slot * kTsPerSlot, t.n, ts_read, u64(slot) * kTsPerSlot * 8);
        }
        occ_resolve();
        wb_schedule();
        list->Close();
        ID3D12CommandList* lists[] = {list};
        g->queue->ExecuteCommandLists(1, lists);
        slots[slot].fence = gpu::signal();
        slot = (slot + 1) % kSlots;
        open = false;
    }
    // Released once the GPU is past the newest command list that may use it: the open one, or between lists the
    // one submitted last (slot already names the next one then, whose fence is a list older: flip() dropped the
    // index cache's pages while the frame just submitted still drew from them, and a GPU slower than the CPU
    // lost the device, 2026-12-25).
    void retire(IUnknown* u) {
        if (u) slots[open ? slot : (slot + kSlots - 1) % kSlots].garbage.push_back(u);
    }

    // Resources of dropped surfaces, reused by new surfaces of the same size and format: the game
    // packs its per-light shadow maps at addresses and sizes that change every frame (~25 new
    // surfaces per frame in fights), and creating each one (x16 pixels at RFOM_SHADOW_SCALE=4)
    // cost frames. The GPU may still use a pooled resource in a frame in flight; that is fine,
    // its next use is recorded in a later command list of the same queue.
    struct Pooled { Tracked t; u64 bytes = 0; };
    std::deque<Pooled> surface_pool;  // oldest first
    u64 surface_pool_bytes = 0, surface_resources = 0;
    // RFOM_NO_SIZE_CLASSES=1 (A/B): shadow maps allocated at their exact size, as before
    const bool no_size_classes = std::getenv("RFOM_NO_SIZE_CLASSES") != nullptr;
    // RFOM_NO_SURFACE_ALIAS=1 (A/B): new colour surfaces always start from guest memory (surface())
    const bool no_surface_alias = std::getenv("RFOM_NO_SURFACE_ALIAS") != nullptr;
    // The cap: a quarter of the adapter's dedicated memory, at least 1 GB (the 1 GB cap evicted
    // 100-500 shadow maps per 150 frames in the level 5-1 fight at 4K with shadow scale 4, each
    // then re-created; owner run gfx26). RFOM_SURFACE_POOL_MB overrides it.
    const u64 kSurfacePoolBytes = [] {
        const char* e = std::getenv("RFOM_SURFACE_POOL_MB");
        const long long mb = e ? std::atoll(e) : 0;
        if (mb > 0) return u64(mb) << 20;
        const gpu::Context* g = gpu::get();
        const u64 vram = g ? g->dedicated_vram : 0;
        return std::max<u64>(u64(1024) << 20, vram / 4);
    }();
    void pool_put(Tracked t) {
        D3D12_RESOURCE_DESC d = t.res->GetDesc();
        Pooled p{t, dev->GetResourceAllocationInfo(0, 1, &d).SizeInBytes};
        surface_pool_bytes += p.bytes;
        surface_pool.push_back(p);
        while (surface_pool_bytes > kSurfacePoolBytes) {
            surface_pool_bytes -= surface_pool.front().bytes;
            retire(surface_pool.front().t.res);
            surface_pool.pop_front();
            pool_evictions++;
        }
    }
    u64 pool_hits = 0, pool_misses = 0, pool_evictions = 0;
    bool pool_take(const D3D12_RESOURCE_DESC& want, Tracked& out) {
        for (auto it = surface_pool.end(); it != surface_pool.begin();) {  // newest first
            --it;
            D3D12_RESOURCE_DESC d = it->t.res->GetDesc();
            if (d.Width != want.Width || d.Height != want.Height || d.Format != want.Format || d.Flags != want.Flags) continue;
            out = it->t;
            surface_pool_bytes -= it->bytes;
            surface_pool.erase(it);
            pool_hits++;
            return true;
        }
        pool_misses++;
        // RFOM_POOL_LOG=1 (debugging): every miss with the wanted size and the pool's contents by size
        static const bool pool_log = std::getenv("RFOM_POOL_LOG") != nullptr;
        if (pool_log && pool_misses % 50 == 1) {
            std::map<std::string, u32> by_size;
            for (const Pooled& p : surface_pool) {
                D3D12_RESOURCE_DESC d = p.t.res->GetDesc();
                by_size[fmt_text("%llux%llu/%u", (unsigned long long)d.Width, (unsigned long long)d.Height, u32(d.Format))]++;
            }
            std::string s;
            for (auto& [k, n] : by_size) s += fmt_text(" %s:%u", k.c_str(), n);
            log(Log::Info, "pool miss %llu (hits %llu, evictions %llu): want %llux%llu/%u; pool %zu entries %llu MB:%s",
                (unsigned long long)pool_misses, (unsigned long long)pool_hits, (unsigned long long)pool_evictions, (unsigned long long)want.Width,
                (unsigned long long)want.Height, u32(want.Format), surface_pool.size(), (unsigned long long)(surface_pool_bytes >> 20), s.c_str());
        }
        return false;
    }
    // Removes a surface (its resource goes to the pool). Its views are CPU descriptors read at
    // record time, so the slots can be reused at once.
    void drop(std::map<u64, Surface>& m, std::map<u64, Surface>::iterator at, bool color) {
        Surface& s = at->second;
        wb_dirty.erase(&s);
        main_targets.erase(&s);
        wb_force.erase(&s);
        pool_put(s.t);
        if (s.ms.res) retire(s.ms.res);  // (RFOM_MSAA: the multisampled target, not pooled)
        std::erase(ms_dirty_list, &s);
        (color ? rtv_free : dsv_free).push_back(s.slot);
        srv_free.push_back(s.srv);
        auto& index = color ? color_at : depth_at;
        if (auto it = index.find(s.address); it != index.end() && it->second == &s) index.erase(it);
        if (color)
            if (auto cv = color_views.find(s.address); cv != color_views.end()) {
                std::erase_if(cv->second, [&](const auto& e) { return e.second == &s; });
                if (cv->second.empty()) color_views.erase(cv);
            }
        if (auto dc = depth_copies.find(&s); dc != depth_copies.end()) {
            retire(dc->second.t.res);
            rtv_free.push_back(dc->second.rtv_slot);
            srv_free.push_back(dc->second.srv);
            depth_copies.erase(dc);
        }
        for (auto& copies : y16_copies)
            if (auto yc = copies.find(&s); yc != copies.end()) {
                retire(yc->second.t.res);
                rtv_free.push_back(yc->second.rtv_slot);
                srv_free.push_back(yc->second.srv);
                copies.erase(yc);
            }
        if (auto pc = post_aa_copies.find(&s); pc != post_aa_copies.end()) {
            retire(pc->second.t.res);
            srv_free.push_back(pc->second.srv);
            post_aa_copies.erase(pc);
        }
        m.erase(at);
    }
    // All RTV / DSV slots in use: drop the least recently used surface of that kind.
    void evict(std::map<u64, Surface>& m, bool color) {
        auto lru = m.end();
        for (auto it = m.begin(); it != m.end(); ++it)
            if (lru == m.end() || it->second.last_used < lru->second.last_used) lru = it;
        if (lru == m.end()) fatal("renderer: no %s surface to evict", color ? "colour" : "depth");
        drop(m, lru, color);
    }
    // After each frame: drop surfaces that another surface has replaced at their address (the
    // game's textures there read the newer one) and that were not bound for a few frames. Their
    // memory has been rendered over, so the content is stale on the RSX as well. Z16 depth
    // surfaces (shadow maps, re-rendered every frame) also go after 60 frames neither bound nor
    // sampled: their addresses move with the per-frame packing, so most are never replaced.
    void drop_replaced() {
        for (int k = 0; k < 2; k++) {
            auto& m = k ? depth_surfaces : color_surfaces;
            auto& index = k ? depth_at : color_at;
            for (auto it = m.begin(); it != m.end();) {
                Surface& s = it->second;
                auto cur = index.find(s.address);
                const bool replaced = cur == index.end() || cur->second != &s;
                if ((s.last_used + 3 < frame && replaced) || (k == 1 && s.format == 1 && s.last_used + 60 < frame)) {
                    auto next = std::next(it);
                    drop(m, it, k == 0);
                    it = next;
                } else {
                    ++it;
                }
            }
        }
    }
    Surface* surface(u32 address, u32 w, u32 h, u32 pitch, u32 format, bool depth, u32 scale, std::string& why, u32 msaa = 0, u32 aa_x = 1);
    // RFOM_MSAA: multisampled surfaces drawn since their last resolve. flush_ms resolves each one that `keep`
    // does not bind (into Surface::t, read by everything else); called before every draw, clear, blit, copy,
    // readback and flip, so a surface is resolved once when its pass ends.
    std::vector<Surface*> ms_dirty_list;
    void ms_target(Surface& s) {  // (bound as a target and about to be written)
        if (!s.msaa) return;
        if (!s.ms_dirty) ms_dirty_list.push_back(&s);
        s.ms_dirty = true;
    }
    void flush_ms(const Targets* keep) {
        for (size_t i = 0; i < ms_dirty_list.size();) {
            Surface& s = *ms_dirty_list[i];
            bool bound = false;
            if (keep) {
                for (Surface* c : keep->color) bound |= c == &s;
                bound |= keep->depth == &s;
            }
            if (bound) { i++; continue; }
            if (!s.depth) {
                barrier(s.ms, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
                barrier(s.t, D3D12_RESOURCE_STATE_RESOLVE_DEST);
                list->ResolveSubresource(s.t.res, 0, s.ms.res, 0, s.dxgi);
                ms_resolves++;
            }
            // (depth: not resolved; a read of it gets the single-sample surface, noted in bind_texture)
            s.ms_dirty = false;
            ms_dirty_list.erase(ms_dirty_list.begin() + i);
        }
    }
    u64 ms_resolves = 0;
    static u32 msaa_samples() {
        static const u32 n = [] {
            const char* e = std::getenv("RFOM_MSAA");
            const u32 v = e ? u32(std::atoi(e)) : 0;
            return v == 2 || v == 4 || v == 8 ? v : 0u;
        }();
        return n;
    }
    bool targets(Core& c, bool need_depth, bool color_writes, Targets& t, std::string& why);
    D3D12_RECT scissor(Core& c, const Targets& t, bool use_viewport);
    void watch(Core& c);
    D3D12_CPU_DESCRIPTOR_HANDLE null_rtv{};
    void init_surface_from_memory(Surface& s);
    bool fragment_info(Core& c, FpInfo& fp, std::string& why);
    const std::vector<u8>* vertex_shader(Core& c, u64& key, std::string& why);
    const std::vector<u8>* build_vs(const u32* words, u32 n, u32 start, s64 bits, u64 key, std::string& why);
    // startup: every recorded and every executable program and pipeline state built (see Renderer::precompile)
    bool precompile(const std::vector<std::pair<u32, u32>>& ranges, const std::function<void(u32, u32, const char*)>& progress);
    bool batch_compiles = false;  // (precompile) every compile not cached goes to the pool
    // RFOM_RSX_PACK: the shaders the precompile built from the program pack, by shader key, and what became of them
    // in play. A prebuilt shader the game draws with is counted, and recorded in the pipeline inventory, at its first
    // new pipeline state (pack_used: the inventory stays "what the game drew with", wherever the shader came from).
    struct PackPs { const pack::Fp* fp; u64 fp_key; u32 size; PsVariant v; bool used; };
    struct PackVs { const pack::Vp* vp; bool used; };
    std::unique_ptr<pack::Pack> program_pack;
    std::unordered_map<u64, PackPs> pack_ps;
    std::unordered_map<u64, PackVs> pack_vs;
    std::unordered_set<u64> pack_fp;  // the pack's fragment programs (fp.key)
    // drawn with: prebuilt [0] vertex / [1] pixel shaders; built at first use: [2] vertex programs, [3] variants of
    // pack programs the rules did not foresee, [4] fragment programs the pack does not hold
    u64 pack_stat[5] = {};
    // Pipeline states ahead of time: the pack's shader pairs x the first RFOM_RSX_PACK_PSO render states of their
    // output class (default 1, 0 = off), built by the precompile into the driver's cache and the pack's pipeline
    // library. The driver's cost is per shader pair (781 ms cold, 1.4 ms for each further state of a pair), so one
    // state per pair is what a first start needs; further states only add exact matches (and ~47 KB each on disk).
    // [0] the pairs' first state, [1] further states: jobs and their driver time; pack_state_hits: new pipeline
    // states of the game found in the pack's library by their description (submit).
    static u32 pack_pso_states() {
        static const u32 n = [] { const char* e = std::getenv("RFOM_RSX_PACK_PSO"); return e && *e ? u32(std::clamp(std::atoi(e), 0, 64)) : 1u; }();
        return n;
    }
    u64 pack_warm_n[2] = {}, pack_warm_failed = 0, pack_state_hits = 0;
    double pack_warm_ms[2] = {};
    bool pack_state_lookup = false;
    void pack_used(u64 vs_key, u64 ps_key);
    void pack_late_ps(const FpInfo& info, const PsVariant& v, u64 key);
    void pack_report();
    const std::vector<u8>* pixel_shader(const FpInfo& fp, const PsVariant& v, u64& key, u32& tex_units, std::string& why);
    u32 bound_surface = 0;  // the last bind_texture bound a render surface (1) or a depth copy (2), not texels from memory
    bool bind_texture(Core& c, u32 unit, const Targets& tg, bool shadow, u32& srv, float scale[4], u32& layout, D3D12_SAMPLER_DESC& sd,
                      std::string& why);
    Texture* upload_texture(Core& c, u32 unit, std::string& why);
    void set_replacement(Texture& t, std::shared_ptr<const texpack::Image> img, u32 w, u32 h);
    void resolve_replacement(Texture& t, u32 w, u32 h);
    void evict_replacements();
    void evict_textures();  // textures not bound for a while (the cache grew without bound: SRV slots ran out after 11 min of play)
    u64 textures_evicted = 0;
    // Resources of evicted textures, reused by new textures of the same shape (frame pacing at 4K60,
    // 2026-11-03): R3 streams textures in and out all the time (junkyard: ~10,000 evicted in two
    // minutes while ~4,000 were held), and creating each new one (CreateCommittedResource, ~0.15 ms)
    // was what made most of the remaining late frames, up to 26 ms in a frame of 140 new textures.
    // Oldest first; capped at RFOM_TEX_POOL_MB (default 512, 0 = off).
    struct TexPooled { u64 key; Tracked t; u64 bytes; };
    std::list<TexPooled> tex_pool;
    std::unordered_map<u64, std::vector<std::list<TexPooled>::iterator>> tex_pool_index;
    u64 tex_pool_bytes = 0, tex_pool_hits = 0, tex_pool_misses = 0;
    u64 tex_content_hits = 0;  // small main-memory textures found by their bytes (RFOM_TEX_SMALL_CONTENT)
    const u64 kTexPoolBytes = [] { const char* e = std::getenv("RFOM_TEX_POOL_MB"); return u64(e && *e ? std::atoll(e) : 512) << 20; }();
    static u64 tex_pool_key(const D3D12_RESOURCE_DESC& d) {
        const u32 words[] = {u32(d.Dimension), u32(d.Width), d.Height, d.DepthOrArraySize, d.MipLevels, u32(d.Format)};
        return hash_words(words, sizeof words);
    }
    void tex_pool_put(Tracked t) {
        const D3D12_RESOURCE_DESC d = t.res->GetDesc();
        const u64 bytes = dev->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
        if (bytes > kTexPoolBytes) { retire(t.res); return; }
        const u64 key = tex_pool_key(d);
        // (no cap per kind: releasing the surplus of Killzone 2's per-object 8x8 textures at a scene cut, thousands of
        // committed resources in one frame, stalled three frames for 1.3-2.7 s, kz2_perf18; the pool's byte cap releases
        // them one at a time as new ones come in)
        tex_pool_index[key].push_back(tex_pool.insert(tex_pool.end(), {key, t, bytes}));
        tex_pool_bytes += bytes;
        while (tex_pool_bytes > kTexPoolBytes) {
            const TexPooled& o = tex_pool.front();
            auto& v = tex_pool_index[o.key];
            v.erase(std::find(v.begin(), v.end(), tex_pool.begin()));
            if (v.empty()) tex_pool_index.erase(o.key);
            tex_pool_bytes -= o.bytes;
            retire(o.t.res);
            tex_pool.pop_front();
        }
    }
    bool tex_pool_take(const D3D12_RESOURCE_DESC& d, Tracked& t) {
        auto it = tex_pool_index.find(tex_pool_key(d));
        if (it == tex_pool_index.end()) { tex_pool_misses++; return false; }
        auto e = it->second.back();
        it->second.pop_back();
        if (it->second.empty()) tex_pool_index.erase(it);
        t = e->t;
        tex_pool_bytes -= e->bytes;
        tex_pool.erase(e);
        tex_pool_hits++;
        return true;
    }
    float last_depth_clear_fmt[2] = {1.0f, 1.0f};  // (clear) the last non-zero depth a depth clear used: Z16, Z24S8
    u64 rep_bytes_total = 0, rep_evictions = 0;  // texture-pack replacements in VRAM (RFOM_TEX_PACK_MB)
    void draw(Core& c, const DrawCall& d);
    void clear(Core& c, u32 mask);
    bool blit(Core& c, const Blit& b);
    void memory_copied(Core& c, u32 src, u32 dst, u32 len, u32 lines, u32 pitch_in, u32 pitch_out);
    void before_memory_copy(u32 src, u64 span);
    u64 wb_syncs = 0;  // NV0039 copies that waited for pending write-backs
    void before_user_command();
    std::unordered_set<Surface*> main_targets;  // colour targets in main memory since the last user command
    u64 main_syncs = 0, main_written = 0;      // user commands that wrote them back, and how many surfaces
    ID3D12PipelineState* blit_pso = nullptr;
    bool blit_failed = false;
    bool blit_depth(const Blit& b, Surface& src);  // Z24S8 source: a depth-to-depth copy
    ID3D12PipelineState* depth_blit_pso = nullptr;
    bool depth_blit_failed = false;
    // RFOM_POSTAA=1: edge anti-aliasing (FXAA-like, our own shader) on the game's AA resolve output
    // (the draw that samples a 2x / 4x AA colour surface into a plain one of the same logical size),
    // before bloom and HUD are drawn onto it.
    const bool post_aa = [] { const char* e = std::getenv("RFOM_POSTAA"); return e && *e == '1'; }();
    // RFOM_SHARPEN=<0..1>: contrast-adaptive sharpening (CAS manner) at the same point, after the
    // post AA; the value is the strength (0.5 if not a number).
    const float sharpen = [] {
        const char* e = std::getenv("RFOM_SHARPEN");
        if (!e || !*e || *e == '0' && !e[1]) return 0.0f;
        char* end = nullptr;
        float v = std::strtof(e, &end);
        return end == e ? 0.5f : std::clamp(v, 0.0f, 1.0f);
    }();
    ID3D12PipelineState* post_aa_pso = nullptr;
    ID3D12PipelineState* sharpen_pso = nullptr;
    bool post_aa_failed = false, sharpen_failed = false;
    struct PostAaCopy { Tracked t; u32 srv = 0; };
    std::unordered_map<const Surface*, PostAaCopy> post_aa_copies;  // a copy of the target to read from
    // RFOM_SSAO=<strength 0..1>: screen-space ambient occlusion of our own, once per frame right
    // before the first blended draw into a Z24 colour target (the scene: its opaque block is drawn,
    // smoke / glass / particles are not yet), from that depth buffer and the projection the game
    // keeps in VP constants c[12..15]. RFOM_SSAO_RADIUS = world radius (1.2 for R2; FoM used 0.6,
    // which on R2's scenes only darkened creases).
    const float ssao = [] {
        const char* e = std::getenv("RFOM_SSAO");
        return e ? std::clamp(float(std::atof(e)), 0.0f, 1.0f) : 0.0f;
    }();
    const float ssao_radius = [] { const char* e = std::getenv("RFOM_SSAO_RADIUS"); return e ? std::max(0.05f, float(std::atof(e))) : 1.2f; }();
    ID3D12PipelineState *ssao_ao_pso = nullptr, *ssao_blur_pso = nullptr, *ssao_apply_pso = nullptr;
    bool ssao_failed = false;
    struct SsaoTarget { Tracked t; u32 srv = 0, rtv_slot = 0; D3D12_CPU_DESCRIPTOR_HANDLE rtv{}; };
    SsaoTarget ssao_tex[2];
    u32 ssao_uav = 0;  // RFOM_RTAO: UAV of ssao_tex[0] (the ray-traced occlusion is written there)
    u32 ssao_w = 0, ssao_h = 0;
    u64 ssao_frame = ~0ull;
    void ssao_pass(Core& c, const Targets& tg, const float* proj = nullptr);
    bool scene_projection(Core& c, float P[16]);
    // RFOM_RTAO=<strength 0..1>: ray-traced ambient occlusion in place of SSAO's occlusion pass
    // (same point in the frame, same blur and apply). The opaque scene draws before that point
    // (depth test + write, no blending, no alpha test, Z24 depth, colour target >= 640 wide) store
    // their vertices' clip positions from the game's own vertex programs (skinning, morphs and all)
    // into `rt_verts` (a root UAV, register u0: DrawConstants.pad0 = the draw's first slot, ~0 =
    // none); at the AO point the draws on the scene's depth surface become one bottom-level
    // acceleration structure (a geometry per draw, built every frame), and a compute shader
    // (runtime/shaders/rtao_cs.hlsl, DXC at build time) traces RFOM_RTAO_RAYS cosine-weighted rays
    // of RFOM_RTAO_RADIUS world units per AO pixel against it. Only what the game drew this frame
    // can occlude (it culls what is off screen); alpha-tested draws (fences, foliage) are left out
    // (their cut-outs would occlude as solid). Needs DXR tier 1.1 and shader model 6.5; without
    // them RFOM_RTAO falls back to SSAO. Cost (capture 36762, RTX 5080): ~0.6 ms CPU + ~1 ms GPU.
    const float rtao = [] {
        const char* e = std::getenv("RFOM_RTAO");
        return e ? std::clamp(float(std::atof(e)), 0.0f, 1.0f) : 0.0f;
    }();
    const float rtao_radius = [] { const char* e = std::getenv("RFOM_RTAO_RADIUS"); return e ? std::max(0.05f, float(std::atof(e))) : 1.5f; }();
    const u32 rtao_rays = [] { const char* e = std::getenv("RFOM_RTAO_RAYS"); return e ? std::clamp(u32(std::atoi(e)), 1u, 64u) : 8u; }();
    // RFOM_RTAO_POWER: contrast (the unoccluded share raised to it)
    const float rtao_power = [] { const char* e = std::getenv("RFOM_RTAO_POWER"); return e ? std::clamp(float(std::atof(e)), 0.25f, 8.0f) : 2.0f; }();
    // RFOM_RTAO_TMIN: hits nearer than this (world units) do not count
    const float rtao_tmin = [] { const char* e = std::getenv("RFOM_RTAO_TMIN"); return e ? std::max(0.0f, float(std::atof(e))) : 0.05f; }();
    bool ao_on() const { return ssao > 0 || (rtao > 0 && !(g_rt_off.load(std::memory_order_relaxed) & 1)); }
    // R2 lights the scene in a light pre-pass: depth + normals (2x AA 0x880000, Z 0xF60000), a
    // screen-space shadow mask and a light buffer, then a material pass that draws the scene again
    // (depth test, no depth write; baked light maps x shadow mask + light buffer), blended layers
    // included. Its first opaque no-write draw on the scene's depth surface marks the frame here
    // (targets and projection kept); AO then runs before the first draw into another colour surface
    // (the downsampled copy the water refracts and the bloom reads), not at the first blended draw
    // (FoM's forward scene), which falls inside the material pass.
    u64 ao_material_frame = ~0ull;
    u64 aa_scene_frame = ~0ull;  // last frame with a draw into a 2x AA scene buffer (the AO miss count)
    Targets ao_scene_tg;
    float ao_P[16] = {};
    bool rt_on = false;  // RFOM_RTAO / RFOM_RTSHADOW and the device can trace rays
    ID3D12Device5* dev5 = nullptr;
    ID3D12GraphicsCommandList4* list4 = nullptr;
    ID3D12RootSignature* rt_root = nullptr;
    ID3D12PipelineState* rt_pso = nullptr;
    Tracked rt_verts;                 // clip positions (x, y, w), 12 bytes per vertex
    u32 rt_vert_cap = 0, rt_cursor = 0;
    u64 rt_frame = ~0ull;             // frame the recorded draws belong to
    // The recorded draws' indices (relative to their first slot): an upload buffer of its own with
    // a region per frame in flight, not the per-list upload chunks (a heavy frame spans several
    // command lists; the structure is built in a later one). Region f % kSlots is written again
    // kSlots frames on, when begin_frame has waited for a list at least as late as frame f's last.
    ID3D12Resource* rt_idx = nullptr;
    u8* rt_idx_cpu = nullptr;
    u32 rt_idx_cap = 0, rt_idx_used = 0;  // per region, in indices
    // (cut-out casters, RFOM_RTSHADOW: srv != 0, the alpha look-up's texture and remap, alpha test,
    // coordinate scale; their triangles go into the structure as non-opaque)
    struct RtCut { u32 srv = 0, remap = 0, layout = 0, biased = 0, func = 0, quant = 0; float ref = 0.0f, sx = 1.0f, sy = 1.0f; };
    static constexpr u32 kRtCutTextures = 64;  // cut-out textures per traced map (more: the rest count as opaque)
    struct RtGeom { const Surface* depth; u32 base, vertices, indices; D3D12_GPU_VIRTUAL_ADDRESS ib; u32 epoch, draw; RtCut cut; };
    std::vector<RtGeom> rt_geoms;
    std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> rt_descs;
    Tracked rt_blas, rt_tlas, rt_scratch;
    u64 rt_blas_size = 0, rt_tlas_size = 0, rt_scratch_size = 0;
    const Surface* rt_built = nullptr;  // what the structures hold now (depth surface, epoch)
    u32 rt_built_epoch = 0;
    u64 rt_built_frame = ~0ull;
    bool init_rt();
    Tracked rt_buffer(u64 size, D3D12_RESOURCE_STATES state);
    bool rt_build(const Surface* zs, u32 epoch, u32& geoms, u64& tris);
    bool rtao_trace(const Surface* zs, const float P[16], u32 aw, u32 ah, u32 dw, u32 dh);
    bool rtao_on() const { return rt_on && rtao > 0 && !(g_rt_off.load(std::memory_order_relaxed) & 1); }
    // RFOM_RTSHADOW=1: ray-traced dynamic shadows. R2 gathers its dynamic shadows in a screen-space
    // mask: per shadow-casting light a full-screen pass into the light buffer (0x019B0000, depth
    // 0x01640000) looks its pixels up in the light's shadow map (Z16, orthographic, 32-1024 texels;
    // a 4-tap PCF) and keeps the minimum in a channel that becomes the mask (0x01D24D80) the material
    // pass darkens the baked lighting with. With RFOM_RTSHADOW the draws into a shadow map store their
    // vertices in the map's texture space (u, v, depth: the vertex program's output after the
    // viewport transform; vertex store and structures shared with RFOM_RTAO), and each pass sampling
    // a map with recorded casters runs as (1) its program with the shadow look-ups returning 1 and
    // their coordinates averaged into `rts_coord` (the pixel's position in the map's space; colour
    // and stencil writes off), (2) a compute pass (runtime/shaders/rtshadow_cs.hlsl) tracing one ray
    // per pixel toward the light (-depth in that space) through the map's casters, (3) the pass
    // itself, its look-ups returning the traced visibility. Same casters as the game's map (what it
    // culled to the light stays culled), the light's own fade and combination untouched; only the
    // edges are exact instead of a 4-tap look-up of a 256-texel map. Alpha-tested casters (foliage,
    // fences, grates) are recorded when their program is a cut-out (cutout_of: alpha = one look-up's
    // alpha, optionally times an interpolated fade) and alpha-tested per hit; other alpha-tested
    // casters are left out (as solid they would shadow their holes).
    const bool rtshadow = [] { const char* e = std::getenv("RFOM_RTSHADOW"); return e && *e == '1'; }();
    // Hits nearer than the game's own polygon offset for the map (its casters' largest constant bias,
    // plus their slope factor x the receiver's depth slope per map texel) do not count:
    // RFOM_RTSHADOW_BIAS scales both (1)
    const float rts_bias = [] { const char* e = std::getenv("RFOM_RTSHADOW_BIAS"); return e ? std::max(0.0f, float(std::atof(e))) : 1.0f; }();
    // RFOM_RTSHADOW_SOFT: penumbra, the light's radius as seen from the receiver (rays spread by
    // this much u / v per unit of map depth), traced with RFOM_RTSHADOW_RAYS rays per pixel
    // Defaults 0.008 / 8 (owner 2026-10-29: one exact ray gave knife-edged shadows unlike the game's
    // soft maps — taken for "RT shadows off"; 0.05 and up spread the rays so far that most shadows
    // vanished, 0.005-0.01 keeps them with a penumbra). Two probe rays decide fully lit / shadowed
    // pixels first (rtshadow_cs.hlsl), so the 8 rays run only in the penumbra.
    const float rts_soft = [] { const char* e = std::getenv("RFOM_RTSHADOW_SOFT"); return e ? std::max(0.0f, float(std::atof(e))) : 0.008f; }();
    const u32 rts_rays = [] { const char* e = std::getenv("RFOM_RTSHADOW_RAYS"); return e ? std::clamp(u32(std::atoi(e)), 1u, 32u) : 8u; }();
    // this frame's shadow maps with recorded casters; a map drawn into again after a pass read it
    // starts a new set (epoch). bias / slope: the casters' polygon offset (map depth units / factor).
    struct RtsMap { u32 epoch = 0; bool consumed = false; float bias = 0.0f, slope = 0.0f; };
    std::unordered_map<const Surface*, RtsMap> rts_maps;
    SsaoTarget rts_coord, rts_vis;  // map coordinates (RGBA32F render target), visibility (R8G8, UAV)
    u32 rts_vis_uav = 0, rts_w = 0, rts_h = 0;
    struct RtsSet { SsaoTarget coord, vis; u32 vis_uav = 0, w = 0, h = 0; };
    std::vector<RtsSet> rts_spare;  // the other sizes' sets (rts_targets)
    ID3D12PipelineState* rts_pso = nullptr;
    bool rts_failed = false;
    u64 rts_passes = 0, rts_report = 0;
    // RFOM_RTSHADOW_NEAR: pixels nearer than this (world units) keep the game's look-up (the
    // first-person weapon and arms); the projection comes from the frame's first scene draw
    const float rts_near = [] { const char* e = std::getenv("RFOM_RTSHADOW_NEAR"); return e ? std::max(0.0f, float(std::atof(e))) : 1.0f; }();
    // RFOM_RTSHADOW_CONTACT: casters within this much map depth past the start offset are the
    // receiver's own neighbourhood (self-shadowing): the game's soft look-up there, not the
    // traced one (its exact shadow showed the facets of smooth low-polygon meshes, e.g. the main
    // menu's face). 0 = trace everything.
    const float rts_contact = [] { const char* e = std::getenv("RFOM_RTSHADOW_CONTACT"); return e ? std::max(0.0f, float(std::atof(e))) : 0.1f; }();
    float rts_P[16] = {};
    u64 rts_proj_frame = ~0ull;
    bool rts_targets(u32 w, u32 h);
    void rtshadow_trace(const Surface* map, Surface* zs, const Surface* colour, u32 w, u32 h, const float map_scale[4]);
    // RFOM_RTREFLECT=1: ray-traced water reflections. R2's water (opaque, drawn after the
    // transparents; capture 23278 draws 1309-1318) reflects a 64x32 blurred copy of the screen (60 %
    // the scene, 40 % a sky colour; draws 1304-1308), looked up projectively where its rippled
    // reflection vector, mirrored below the horizon, lands on screen: a smear of whatever is around
    // the pixel. With RFOM_RTREFLECT each water draw (a late opaque draw into the scene colour whose
    // program looks a render surface of at most 1/8 the screen's size up with TXP) runs as (1) its
    // program, the reflection look-up's coordinate turned back into the rippled reflection vector
    // (un-mirrored about the water plane, from screen derivatives) and written with the pixel's
    // view depth into `rtr_dir`, (2) a compute pass (runtime/shaders/rtreflect_cs.hlsl) tracing it
    // through the frame's scene geometry (the RFOM_RTAO structures) and fetching the hit's colour
    // from the frame where the hit is on screen and not hidden, (3) the draw itself, its look-up
    // returning that colour (misses, off-screen and hidden hits: the game's own look-up).
    // RFOM_RTREFLECT=<strength 0..1>: how much of the game's look-up a hit replaces (its own copy is
    // 60 % scene, 40 % sky colour). RFOM_RTREFLECT_DIST = longest ray (world units, 150).
    const float rtr_strength = [] {
        const char* e = std::getenv("RFOM_RTREFLECT");
        return e ? std::clamp(float(std::atof(e)), 0.0f, 1.0f) : 0.0f;
    }();
    const bool rtreflect = rtr_strength > 0.0f;
    const float rtr_dist = [] { const char* e = std::getenv("RFOM_RTREFLECT_DIST"); return e ? std::max(1.0f, float(std::atof(e))) : 150.0f; }();
    // RFOM_RTREFLECT_RIPPLE = how far the water's ripples turn the traced rays (0 = a flat mirror,
    // 1 = as the game's own reflection vector)
    const float rtr_ripple = [] { const char* e = std::getenv("RFOM_RTREFLECT_RIPPLE"); return e ? std::clamp(float(std::atof(e)), 0.0f, 2.0f) : 0.5f; }();
    // RFOM_RTREFLECT_RES = trace cells per game pixel along each axis (1: one ray per game pixel, as
    // the 2x AA scene's logical pixel; up to RFOM_RES_SCALE x the AA factor: one per screen pixel).
    // The blur is 9 taps a cell apart, so finer cells also give sharper reflections.
    const u32 rtr_res = [] { const char* e = std::getenv("RFOM_RTREFLECT_RES"); return e ? std::clamp(u32(std::atoi(e)), 1u, 6u) : 1u; }();
    u32 rtr_step(u32 pixels_per_game_pixel) const { return std::max(1u, pixels_per_game_pixel / rtr_res); }
    // RFOM_RTREFLECT_TRACE: off by default (owner, 2026-10-28: the trace heated the GPU in water
    // scenes) — the water look (clarity, Fresnel, shore, ripples, refraction) with the game's own
    // 64x32 reflection blur, no ray target, no trace; =1 traces the reflection
    const bool rtr_trace = [] { const char* e = std::getenv("RFOM_RTREFLECT_TRACE"); return e && *e == '1'; }();
    u64 water_refr_frame = ~0ull;  // RFOM_WATER_REFRACTION: the frame's full-size scene copy (draw), of this surface
    const void* water_refr_src = nullptr;
    // R2 water with RFOM_RTREFLECT (the traced water programs only):
    // RFOM_WATER_FRESNEL=<0..1> scales the look-up of R2's Fresnel table (a 256x1 texture; the
    // water's colour is lerp(below the surface, reflection, it)): below 1 the water shows more of
    // what is under it and less mirror. Default 0.4 (0.5 first; owner: more transparency): the table is near 1 over most of R2's water,
    // which with sharp traced reflections looked like mercury (owner, live run 125); the game's own
    // reflection there was a dim 64x32 blur.
    const float water_fresnel = [] {
        const char* e = std::getenv("RFOM_WATER_FRESNEL");
        return e ? std::clamp(float(std::atof(e)), 0.0f, 1.0f) : 0.4f;
    }();
    // RFOM_WATER_CLEAR=<0..1>: 0 = the game's absorption, 1 = none (the refraction shows through at
    // any depth); the absorption is scaled by 1 - clear. Default 0.97 (0.9 first; it is exponential in depth:
    // 0.6 still hid the pool's floor). (Not FoM's RFOM_WATER_CLARITY, a view distance.)
    // RFOM_WATER_SHORE=<optical depth> (default 0.5): the Fresnel term fades in from 0 at the water's
    // edge to full at that depth of the game's own absorption (exp2(-depth): 0.5 = 71 % transmitted
    // in the game's water). Shallow water reflects little; with clear water the reflection layer
    // otherwise ended at the water mesh's angular outline (owner, puddle in live run 128).
    const float water_shore = [] { const char* e = std::getenv("RFOM_WATER_SHORE"); return e ? std::clamp(float(std::atof(e)), 0.0f, 16.0f) : 0.5f; }();
    // RFOM_WATER_DETAIL=<strength> (default 0 = off): generated capillary ripples on the ripple
    // maps' slopes (rsx_wripple); RFOM_WATER_DETAIL_SCALE = a whole-number multiplier of the
    // wavelets' 6-11 cycles per ripple-map tile (1). Owner: "patterned smaller waves" at 0.6, "many
    // micro ripples" at 0.3 (clear water shows them as crinkled refraction). The ripple maps'
    // B-spline read does not depend on it.
    const float water_detail = [] { const char* e = std::getenv("RFOM_WATER_DETAIL"); return e ? std::clamp(float(std::atof(e)), 0.0f, 2.0f) : 0.0f; }();
    const float water_detail_scale = [] { const char* e = std::getenv("RFOM_WATER_DETAIL_SCALE"); return e ? std::clamp(float(std::atof(e)), 1.0f, 8.0f) : 1.0f; }();
    const float water_clarity_abs = [] {
        const char* e = std::getenv("RFOM_WATER_CLEAR");
        return 1.0f - (e ? std::clamp(float(std::atof(e)), 0.0f, 1.0f) : 0.97f);
    }();
    // reflection rays (RGBA32F render target), traced colour x weight + weight (RGBA16F, UAV), the
    // blur's intermediate
    // (rtr_dir at the water's surface size, never cleared: each water draw writes its stamp with its
    // rays; the rest per grid cell, one logical pixel at 1x: the trace's raw output, the blur's
    // intermediate and result)
    SsaoTarget rtr_dir, rtr_raw, rtr_tmp, rtr_col;
    u32 rtr_raw_uav = 0, rtr_tmp_uav = 0, rtr_col_uav = 0, rtr_w = 0, rtr_h = 0, rtr_gw = 0, rtr_gh = 0;
    // The set for the other scene size: R2 switches between 1280x704 and 1152x640 every 50-100
    // frames in busy levels (bay overlook, play3), and each switch reallocated all four targets.
    struct RtrSet {
        SsaoTarget dir, raw, tmp, col;
        u32 raw_uav = 0, tmp_uav = 0, col_uav = 0, w = 0, h = 0, gw = 0, gh = 0;
    } rtr_spare;
    void rtr_swap_spare() {
        std::swap(rtr_dir, rtr_spare.dir);
        std::swap(rtr_raw, rtr_spare.raw);
        std::swap(rtr_tmp, rtr_spare.tmp);
        std::swap(rtr_col, rtr_spare.col);
        std::swap(rtr_raw_uav, rtr_spare.raw_uav);
        std::swap(rtr_tmp_uav, rtr_spare.tmp_uav);
        std::swap(rtr_col_uav, rtr_spare.col_uav);
        std::swap(rtr_w, rtr_spare.w);
        std::swap(rtr_h, rtr_spare.h);
        std::swap(rtr_gw, rtr_spare.gw);
        std::swap(rtr_gh, rtr_spare.gh);
        view_epoch++;
    }
    u32 rtr_stamp = 0, rtr_first = 0;  // the last water draw's stamp, this frame's first
    u64 rtr_frame = ~0ull;
    ID3D12PipelineState* rtr_pso = nullptr;
    ID3D12PipelineState* rtr_blur_pso = nullptr;
    bool rtr_failed = false;
    u64 rtr_draws = 0, rtr_report = 0;
    std::unordered_map<u64, u32> ps_txp;  // per pixel-shader key: the units its program looks up projectively (TXP)
    std::unordered_map<u64, Cutout> ps_cutout;  // RFOM_RTSHADOW: per pixel-shader key, whether it is a cut-out caster
    std::unordered_set<u64> ps_kill;            // pixel-shader keys whose program discards (KIL): not solid for the rays
    bool rtr_targets(u32 w, u32 h, u32 gw, u32 gh);
    void rtreflect_trace(Surface* zs, Surface* colour, u32 w, u32 h, u32 step_x, u32 step_y, u32 stamp);
    // RFOM_SSR=<strength 0..1>: screen-space reflections replacing the environment cube's share.
    // Opaque scene draws before the pass write a second target (`ssr_mrt`, RGBA16F: what the cube
    // added, alpha = reflectivity); the pass runs where RFOM_SSAO does (after it), ray-marches the
    // depth buffer along the reflected view ray and swaps the cube's share for the scene colour it
    // hits. RFOM_SSR_DIST = longest ray in world units (25).
    const float ssr = [] {
        const char* e = std::getenv("RFOM_SSR");
        return e ? std::clamp(float(std::atof(e)), 0.0f, 1.0f) : 0.0f;
    }();
    const float ssr_dist = [] { const char* e = std::getenv("RFOM_SSR_DIST"); return e ? std::max(1.0f, float(std::atof(e))) : 25.0f; }();
    // RFOM_SSR_MIX=<0..1> (0.5): how much of an opaque material's cube share a hit replaces. The
    // 64x64 cube is ambient light for rough materials (wood, concrete): replacing all of it with a
    // mirror hit turned level 3-2's deck railings near-black (owner capture 4438, "dark bands").
    const float ssr_mix = [] { const char* e = std::getenv("RFOM_SSR_MIX"); return e ? std::clamp(float(std::atof(e)), 0.0f, 1.0f) : 0.5f; }();
    ID3D12PipelineState* ssr_pso = nullptr;
    bool ssr_failed = false;
    SsaoTarget ssr_mrt;
    u32 ssr_mrt_w = 0, ssr_mrt_h = 0;
    u64 ssr_frame = ~0ull, ssr_mrt_frame = ~0ull;
    // Glass (blended SRC_ALPHA / INV_SRC_ALPHA draws sampling a cube, drawn after the pass): the
    // pass leaves a snapshot — the scene colour copy and its linear depth (R32F) — that their
    // shaders march (`PsVariant::glass` bit 2; units 14 / 15 carry it, their tex_scale the
    // projection and sizes).
    SsaoTarget ssr_lin;
    u32 ssr_lin_w = 0, ssr_lin_h = 0;
    ID3D12PipelineState* ssr_lin_pso = nullptr;
    u64 ssr_snap_frame = ~0ull;
    const Surface* ssr_snap_surface = nullptr;
    u32 ssr_snap_colour = 0;  // SRV of the colour copy
    float ssr_proj[4] = {};
    // RFOM_WATER=<strength 0..1>: late opaque cube draws (level 3-2's sea) use the snapshot above:
    // reflection along the program's own reflection vector (rotated into view space with the
    // draw's position matrix), refraction + depth fade towards what lies under the surface.
    // RFOM_WATER_REFRACT = refraction offset (0.5), RFOM_WATER_CLARITY = view distance through the
    // water at which it is opaque (1.5 world units, 1 - 1/e at that depth).
    const float water = [] {
        const char* e = std::getenv("RFOM_WATER");
        return e ? std::clamp(float(std::atof(e)), 0.0f, 1.0f) : 0.0f;
    }();
    const float water_refract = [] { const char* e = std::getenv("RFOM_WATER_REFRACT"); return e ? std::max(0.0f, float(std::atof(e))) : 0.5f; }();
    const float water_clarity = [] { const char* e = std::getenv("RFOM_WATER_CLARITY"); return e ? std::max(0.0f, float(std::atof(e))) : 1.5f; }();
    // RFOM_WATER_DIST = longest reflection ray (100 world units: shores and piers further out than
    // RFOM_SSR_DIST's 25)
    const float water_dist = [] { const char* e = std::getenv("RFOM_WATER_DIST"); return e ? std::max(1.0f, float(std::atof(e))) : 100.0f; }();
    bool ssr_target(const Surface& colour);
    void ssr_pass(Core& c, const Targets& tg);
    ID3D12PipelineState* fs_pipeline(const char* ps, const char* what, DXGI_FORMAT format, bool multiply_rgb);
    bool fs_pass(ID3D12PipelineState* pso, D3D12_CPU_DESCRIPTOR_HANDLE rtv, u32 w, u32 h, const u32* srvs, u32 nsrv, const void* cb, u32 cb_size);
    ID3D12PipelineState* post_pipeline(const char* ps, const char* what);
    void post_pass(Surface& s, ID3D12PipelineState* pso, float param);
    PostAaCopy* copy_surface(Surface& s);
    void post_aa_pass(Surface& s);
    void sharpen_pass(Surface& s);
    bool is_aa_resolve(Core& c, const Targets& tg, u32 units);
};

bool Renderer::Impl::init() {
    g = gpu::get();
    if (!g) return false;
    dev = g->device;
    psolib::init(dev);
    HRESULT hr;
    for (Slot& s : slots)
        if (FAILED(hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.alloc)))) return false;
    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slots[0].alloc, nullptr, IID_PPV_ARGS(&list)))) return false;
    list->Close();
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS16 o16{};
        if (!std::getenv("RFOM_NO_DYNAMIC_BIAS") && SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &o16, sizeof o16)) &&
            o16.DynamicDepthBiasSupported && SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&list9))))
            log(Log::Info, "renderer: dynamic depth bias on (polygon offset set per draw)");
        else
            list9 = nullptr;
        // The RSX depth bounds test (Heavenly Sword's shadow cascades: each cascade's full-screen pass is limited
        // to its depth slice by it; ignored, every cascade covered the screen and a far one put hard-edged false
        // shadow on the near ground, 2026-11-04; with it the characters' own shadows appear in fort, temple and kingbattle).
        // RFOM_DEPTH_BOUNDS=0: ignored as before.
        D3D12_FEATURE_DATA_D3D12_OPTIONS2 o2{};
        const char* e = std::getenv("RFOM_DEPTH_BOUNDS");
        if (!(e && *e == '0') && SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &o2, sizeof o2)) && o2.DepthBoundsTestSupported &&
            SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&list1))))
            log(Log::Info, "renderer: depth bounds test on");
        else
            list1 = nullptr;
    }
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&aux_alloc));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, aux_alloc, nullptr, IID_PPV_ARGS(&aux_list));
    aux_list->Close();
    auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, u32 n, bool visible, ID3D12DescriptorHeap*& h) {
        D3D12_DESCRIPTOR_HEAP_DESC d{type, n, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
        return SUCCEEDED(dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h)));
    };
    if (!heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvCpu, false, srv_cpu) || !heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvRing, true, srv_gpu) ||
        !heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplers, true, sampler_gpu) || !heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvs, false, rtv_heap) ||
        !heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvs, false, dsv_heap))
        return false;
    srv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    sampler_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    rtv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    dsv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    // null texture for unused / disabled units (samples read 0)
    D3D12_SHADER_RESOURCE_VIEW_DESC nd{};
    nd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nd.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(nullptr, &nd, cpu_srv(0));
    D3D12_RENDER_TARGET_VIEW_DESC nr{DXGI_FORMAT_B8G8R8A8_UNORM, D3D12_RTV_DIMENSION_TEXTURE2D};
    null_rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateRenderTargetView(nullptr, &nr, null_rtv);
    // root signature: b0 vertex constants, b1 draw constants, b2 fragment constants, t0 vertex
    // data (all root descriptors), t1-t16 textures (a table), s0-s15 samplers (a table each).
    D3D12_DESCRIPTOR_RANGE ranges[17]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 16;
    ranges[0].BaseShaderRegister = 1;
    for (u32 u = 0; u < 16; u++) {
        ranges[1 + u].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        ranges[1 + u].NumDescriptors = 1;
        ranges[1 + u].BaseShaderRegister = u;
    }
    // (RFOM_RTAO / RFOM_RTSHADOW: + u0, the recorded draws' positions, a root UAV for the vertex shader)
    rt_on = (rtao > 0 || rtshadow || rtreflect) && init_rt();
    D3D12_ROOT_PARAMETER params[kRootRtVerts + 1]{};
    params[kRootRtVerts].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[kRootRtVerts].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    for (int i = 0; i < 3; i++) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[i].Descriptor.ShaderRegister = u32(i);
        params[i].ShaderVisibility = i < 2 ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL;
    }
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    for (u32 i = 0; i < 17; i++) {
        params[4 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[4 + i].DescriptorTable = {1, &ranges[i]};
        params[4 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    static_assert(kRootSampler0 == 5 && kRootRtVerts == 21);
    D3D12_ROOT_SIGNATURE_DESC rd{rt_on ? kRootRtVerts + 1 : kRootRtVerts, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob *blob = nullptr, *err = nullptr;
    if (FAILED(hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) {
        log(Log::Error, "renderer: root signature: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        return false;
    }
    hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    {
        u64 h = 1469598103934665603ull;
        const u8* b = static_cast<const u8*>(blob->GetBufferPointer());
        for (size_t i = 0; i < blob->GetBufferSize(); i++) h = (h ^ b[i]) * 1099511628211ull;
        psolib::g_root_hash = h;
    }
    blob->Release();
    if (FAILED(hr)) return false;
    log(Log::Info, "renderer: Direct3D 12 renderer ready");
    return true;
}

// --- surfaces ----------------------------------------------------------------------------------

void Renderer::Impl::init_surface_from_memory(Surface& s) {
    // The surface starts with what guest memory holds there (CPU-written or never rendered).
    D3D12_RESOURCE_DESC d = s.t.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_size, total;
    dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &row_size, &total);
    Upload u = upload(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    const u8* base = mem::base();
    const u32 n = s.scale;  // each guest pixel fills n x n surface pixels
    // (one converted line per guest row, copied to its n surface rows: a division and a memory
    // check per surface pixel made new surfaces at 4K a few ms each — level-start hitches)
    std::vector<u32>& line = scratch_line;
    line.resize(size_t(s.width) * n);
    const u32 step = 4 * s.aa_x;  // (RFOM_AA_NATIVE: one sample per pixel)
    for (u32 gy = 0; gy < s.height; gy++) {
        const u32 row = s.address + gy * s.pitch;
        if (mem::is_committed(row) && mem::is_committed(row + s.width * step - 1)) {
            const u8* p = base + row;
            if (n == 1)
                for (u32 x = 0; x < s.width; x++) line[x] = read_be32(p + step * x);
            else
                for (u32 x = 0; x < s.width; x++) {
                    const u32 v = read_be32(p + step * x);
                    for (u32 k = 0; k < n; k++) line[size_t(x) * n + k] = v;
                }
        } else {
            std::fill(line.begin(), line.end(), 0u);
        }
        for (u32 k = 0; k < n; k++) std::memcpy(u.cpu + fp.Footprint.RowPitch * (size_t(gy) * n + k), line.data(), line.size() * 4);
    }
    barrier(s.t, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{s.t.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION src{u.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint = fp;
    src.PlacedFootprint.Offset = u.offset;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
}

// Colour surface formats (SURFACE_FORMAT bits 0-4) as GPU textures. 32-bit ARGB/ABGR surfaces
// start from what guest memory holds; the others start cleared.
static bool color_format(u32 f, DXGI_FORMAT& dxgi, bool& from_memory) {
    from_memory = false;
    switch (f) {
    case 4: case 5: case 8: dxgi = DXGI_FORMAT_B8G8R8A8_UNORM; from_memory = true; return true;   // X8R8G8B8, A8R8G8B8
    case 14: case 15: case 16: dxgi = DXGI_FORMAT_R8G8B8A8_UNORM; from_memory = true; return true; // X8B8G8R8, A8B8G8R8
    case 1: case 2: case 3: dxgi = DXGI_FORMAT_B8G8R8A8_UNORM; return true;  // 16-bit RGB: kept at 8 bits per channel
    case 9: dxgi = DXGI_FORMAT_R8_UNORM; return true;                       // B8
    case 10: dxgi = DXGI_FORMAT_R8G8_UNORM; return true;                    // G8B8
    case 11: dxgi = DXGI_FORMAT_R16G16B16A16_FLOAT; return true;            // F_W16Z16Y16X16
    case 12: dxgi = DXGI_FORMAT_R32G32B32A32_FLOAT; return true;            // F_W32Z32Y32X32
    case 13: dxgi = DXGI_FORMAT_R32_FLOAT; return true;                     // F_X32
    default: return false;
    }
}
static bool surface_is_float(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R32G32B32A32_FLOAT || f == DXGI_FORMAT_R32_FLOAT;
}
// SET_SHADER_PACKER's sRGB output conversion (draw()) and the gamma decode of render surfaces it encoded
// (bind_texture's remap). Default on since 2026-11-04 (Heavenly Sword, owner); RFOM_SRGB_OUT=0 off.
static bool srgb_out_on() {
    static const bool on = [] { const char* e = std::getenv("RFOM_SRGB_OUT"); return !(e && *e == '0'); }();
    return on;
}

// A surface at `address` with physical size w x h (AA surfaces are wider / taller in memory),
// `scale` GPU pixels per pixel in each direction, `msaa` samples (RFOM_MSAA), `aa_x` memory columns per pixel
// (RFOM_AA_NATIVE).
Surface* Renderer::Impl::surface(u32 address, u32 w, u32 h, u32 pitch, u32 format, bool depth, u32 scale, std::string& why, u32 msaa, u32 aa_x) {
    ft::Scope ft_scope(ft::Surface);
    u64 key = fnv_of(address, fnv_of(w, fnv_of(h, fnv_of(pitch, fnv_of(format, fnv_of(depth))))));
    if (scale != 1) key = fnv_of(scale, key);  // (1: the keys of before, same cache order)
    if (msaa) key = fnv_of(msaa | 0x4D530000u, key);
    if (aa_x != 1) key = fnv_of(0x100 + aa_x, key);
    auto& map = depth ? depth_surfaces : color_surfaces;
    if (auto it = map.find(key); it != map.end()) {
        it->second.last_used = frame;
        it->second.last_target = frame;
        it->second.mem_gen = write_gen;  // (bound_seq: set by the callers that write it)
        it->second.mem_hash = surface_mem_hash(it->second);
        if (!depth) wb_note(it->second);
        // Views of the same memory (same address, pitch, format, scale) stay coherent: another
        // view written since this one was takes its pixels over the overlap first, as the RSX's
        // memory would (R2's pause frame blits the scene into the 2560x704 view of 0x880000 and
        // composites through its 1280x704 view: a flat yellow backdrop without this, play run 5).
        if (!depth && !no_surface_alias) {
            Surface& s = it->second;
            const Surface* newer = nullptr;
            for (const auto& [k, op] : color_views_at(address)) {
                const Surface& o = *op;
                if (&o != &s && o.address == address && o.pitch == pitch && o.dxgi == s.dxgi && o.scale == s.scale && o.aa_x == s.aa_x && o.t.res && o.bound_seq > s.bound_seq &&
                    (!newer || o.bound_seq > newer->bound_seq))
                    newer = &o;
            }
            if (newer) {
                const D3D12_RESOURCE_DESC od = newer->t.res->GetDesc(), sd = s.t.res->GetDesc();
                D3D12_BOX box{0, 0, 0, UINT(std::min(od.Width, sd.Width)), std::min(od.Height, sd.Height), 1};
                barrier(const_cast<Tracked&>(newer->t), D3D12_RESOURCE_STATE_COPY_SOURCE);
                barrier(s.t, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION dst{s.t.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, src{newer->t.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                s.bound_seq = newer->bound_seq;  // (now as new as its source; the caller bumps it when it writes)
                view_epoch++;                    // (the surface's state changed: targets are set again)
                surface_syncs++;
            }
        }
        (depth ? depth_at : color_at)[address] = &it->second;
        return &it->second;
    }
    if (depth ? (dsv_free.empty() && dsv_next >= kDsvs) : (rtv_free.empty() && rtv_next >= kRtvs)) evict(map, !depth);
    Surface s;
    s.last_used = frame;
    s.last_target = frame;
    s.bound_seq = ++bind_seq;
    s.mem_gen = write_gen;
    s.address = address;
    s.width = w;
    s.height = h;
    s.pitch = pitch;
    s.format = format;
    s.depth = depth;
    s.scale = scale;
    s.aa_x = aa_x;
    s.mem_hash = surface_mem_hash(s);
    bool from_memory = false;
    DXGI_FORMAT resource, view, srv_format;
    if (depth) {
        resource = format == 1 ? DXGI_FORMAT_R16_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;
        view = format == 1 ? DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_D24_UNORM_S8_UINT;
        srv_format = format == 1 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    } else {
        if (!color_format(format, resource, from_memory)) { why = "surface colour format " + std::to_string(format); return nullptr; }
        // RFOM_HDR_SCENE: the scene, its resolve and the display buffers (not the 1024x1024 projector maps or the glow
        // target) keep light above white
        if (resource == DXGI_FORMAT_B8G8R8A8_UNORM && from_memory && w >= 1280 && h >= 720 && w > h && hle::hdr_scene_on()) {
            resource = DXGI_FORMAT_R16G16B16A16_FLOAT;
            s.wide = true;
        }
        view = srv_format = resource;
    }
    s.dxgi = view;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = u64(w) * scale;
    d.Height = h * scale;
    // Z16 shadow maps come in sizes that follow each light's screen extent in steps of 32 (18-24
    // maps per frame in ~15 distinct sizes, at new addresses every frame): with exact-size pooling
    // the pool missed 13-36 % of them in fights (level 5-1, owner run gfx25: up to 2,700 new
    // surfaces per 150 frames, 11,500 live resources, 36-50 fps). Their backing texture is
    // therefore rounded up per axis to the next of 32, 64, 96, 128, 192, 256, 384, 512, 768, 1024
    // (x scale), so the pool holds a handful of shapes. The surface stays logical-sized: viewport,
    // scissor and clears use width x scale; sampling uses alloc_w / alloc_h (bind_texture).
    if (depth && format == 1 && !no_size_classes) {
        auto cls = [](u64 v) {
            static const u64 k[] = {32, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096};
            for (u64 c : k)
                if (v <= c) return c;
            return (v + 1023) & ~u64(1023);
        };
        d.Width = cls(d.Width / scale) * scale;
        d.Height = cls(d.Height / scale) * scale;
    }
    s.alloc_w = u32(d.Width);
    s.alloc_h = u32(d.Height);
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = resource;
    d.SampleDesc.Count = 1;
    d.Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{view};
    cv.DepthStencil = {1.0f, 0};
    D3D12_RESOURCE_STATES initial = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_COPY_DEST;
    if (!pool_take(d, s.t)) {
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initial, depth ? &cv : nullptr, IID_PPV_ARGS(&s.t.res)))) {
            why = "surface allocation failed";
            return nullptr;
        }
        s.t.state = initial;
        surface_resources++;
    }
    if (depth) barrier(s.t, D3D12_RESOURCE_STATE_DEPTH_WRITE);  // (a pooled one is in any state)
    if (msaa) {  // RFOM_MSAA: the multisampled target the draws go to (`t` keeps the resolved colour)
        D3D12_RESOURCE_DESC md = d;
        md.SampleDesc.Count = msaa;
        const D3D12_RESOURCE_STATES ms_initial = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
        D3D12_CLEAR_VALUE ccv{view};  // (colour: black, the clear the surface starts with)
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &md, ms_initial, depth ? &cv : &ccv, IID_PPV_ARGS(&s.ms.res)))) {
            pool_put(s.t);
            why = "multisampled surface allocation failed";
            return nullptr;
        }
        s.ms.state = ms_initial;
        s.msaa = msaa;
    }
    ID3D12Resource* target_res = msaa ? s.ms.res : s.t.res;
    std::vector<u32>& free_list = depth ? dsv_free : rtv_free;
    u32& next = depth ? dsv_next : rtv_next;
    s.slot = !free_list.empty() ? free_list.back() : next++;
    if (!free_list.empty()) free_list.pop_back();
    s.view = (depth ? dsv_heap : rtv_heap)->GetCPUDescriptorHandleForHeapStart();
    s.view.ptr += size_t(s.slot) * (depth ? dsv_inc : rtv_inc);
    if (depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dd{view, msaa ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D};
        dev->CreateDepthStencilView(target_res, &dd, s.view);
    } else if (msaa) {
        D3D12_RENDER_TARGET_VIEW_DESC rd{view, D3D12_RTV_DIMENSION_TEXTURE2DMS};
        dev->CreateRenderTargetView(target_res, &rd, s.view);
    } else {
        dev->CreateRenderTargetView(s.t.res, nullptr, s.view);
    }
    view_epoch++;  // the slot may be one a bound surface had: the bound targets must be set again
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = srv_format;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    s.srv = alloc_srv();
    dev->CreateShaderResourceView(s.t.res, &sd, cpu_srv(s.srv));
    // A new view of memory another colour surface already holds (same address, pitch, format and
    // scale: the same bytes per pixel): the overlap starts as that surface's pixels, as it would
    // on the RSX, not as guest memory (which never holds what the GPU drew). R2's pause menu reads
    // the last scene at 0x880000 as the 2560x704 AA view while the bay level had rendered it at
    // 2304x640 (1152x640 mode): the new 2560x704 surface came from guest memory — a flat yellow
    // backdrop (play run 3, capture 10041). Also the other resolution switches' views.
    const Surface* alias = nullptr;
    if (!depth && from_memory && !no_surface_alias)
        for (const auto& [k, op] : color_views_at(address)) {
            const Surface& o = *op;
            if (o.address == address && o.pitch == pitch && o.dxgi == view && o.scale == scale && o.aa_x == aa_x && o.t.res && (!alias || o.bound_seq > alias->bound_seq))
                alias = &o;
        }
    if (depth) list->ClearDepthStencilView(s.view, D3D12_CLEAR_FLAG_DEPTH | (format == 2 ? D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAGS(0)), 1.0f, 0, 0, nullptr);
    else if (alias) {
        if (!s.wide) init_surface_from_memory(s);  // (outside the overlap)
        const D3D12_RESOURCE_DESC od = alias->t.res->GetDesc();
        D3D12_BOX box{0, 0, 0, UINT(std::min<u64>(od.Width, u64(w) * scale)), std::min<UINT>(od.Height, h * scale), 1};
        barrier(const_cast<Tracked&>(alias->t), D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(s.t, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{s.t.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, src{alias->t.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        if (debug) log(Log::Info, "renderer: colour surface %ux%u at %08X starts as the %ux%u surface there (same pitch)", w, h, address, alias->width, alias->height);
    } else if (from_memory && !s.wide) init_surface_from_memory(s);
    else {
        barrier(msaa ? s.ms : s.t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        // RFOM_SURFACE_FILL=1 (debugging): new colour surfaces start magenta instead of black, so a
        // replay shows where a frame leaves a surface's old content (live: the previous frame's)
        static const bool fill = std::getenv("RFOM_SURFACE_FILL") != nullptr;
        const float zero[4] = {}, magenta[4] = {1.0f, 0.0f, 1.0f, 1.0f};
        list->ClearRenderTargetView(s.view, fill ? magenta : zero, 0, nullptr);
    }
    surfaces_created++;
    // (diagnostics: colour and depth surfaces sharing an address, see blit())
    if (auto& other = depth ? color_at : depth_at; other.count(address)) {
        static std::set<std::pair<u32, bool>> noted;
        if (noted.insert({address, depth}).second)
            log(Log::Info, "renderer: new %s surface %ux%u at %08X where a %s surface is (frame %llu, draw %llu)", depth ? "depth" : "colour", w, h, address,
                depth ? "colour" : "depth", (unsigned long long)frame, (unsigned long long)frame_draws);
    }
    if (debug) log(Log::Info, "renderer: %s surface %ux%u at %08X (format %u, pitch %u)", depth ? "depth" : "colour", w, h, address, format, pitch);
    s.serial = ++surface_serial;
    Surface* p = &(map[key] = s);
    (depth ? depth_at : color_at)[address] = p;
    if (!depth) {
        SurfaceViews& v = color_views[address];
        v.insert(std::upper_bound(v.begin(), v.end(), key, [](u64 k, const auto& e) { return k < e.first; }), {key, p});
        wb_note(*p);
    }
    return p;
}

// The colour view of a Z24S8 surface (see DepthCopy), converted again whenever the depth
// surface may have changed since the last conversion.
DepthCopy* Renderer::Impl::depth_as_color(Surface& z, std::string& why) {
    if (depth_copy_failed) { why = "depth-as-colour conversion unavailable"; return nullptr; }
    if (!depth_copy_pso) {
        static const char* kVs = "float4 main(uint id : SV_VertexID) : SV_Position\n"
                                 "{ return float4(id == 1u ? 3.0 : -1.0, id == 2u ? -3.0 : 1.0, 0.0, 1.0); }\n";
        static const char* kPs = "Texture2D<float> depth : register(t1);\n"
                                 "float4 main(float4 p : SV_Position) : SV_Target\n"
                                 "{\n"
                                 "    uint z = uint(round(saturate(depth.Load(int3(int2(p.xy), 0))) * 16777215.0));\n"
                                 "    return float4(float((z >> 8) & 255u), float(z & 255u), 0.0, float(z >> 16)) / 255.0;\n"
                                 "}\n";
        std::vector<u8> vs, ps;
        std::string err;
        bool disk = false;
        if (!cached_compile(kVs, "vs_5_1", vs, err, disk) || !cached_compile(kPs, "ps_5_1", ps, err, disk)) {
            log(Log::Error, "renderer: depth-as-colour shaders: %s", err.c_str());
            depth_copy_failed = true;
            return nullptr;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root;
        pd.VS = {vs.data(), vs.size()};
        pd.PS = {ps.data(), ps.size()};
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = ~0u;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.SampleDesc.Count = 1;
        if (FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&depth_copy_pso)))) {
            log(Log::Error, "renderer: depth-as-colour pipeline state creation failed");
            depth_copy_pso = nullptr;
            depth_copy_failed = true;
            return nullptr;
        }
    }
    DepthCopy& dc = depth_copies[&z];
    if (!dc.t.res) {
        if (rtv_free.empty() && rtv_next >= kRtvs) evict(color_surfaces, true);
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = u64(z.width) * z.scale;  // same pixels as the depth surface (width / height: logical)
        d.Height = z.height * z.scale;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&dc.t.res)))) {
            depth_copies.erase(&z);
            why = "depth-as-colour allocation failed";
            return nullptr;
        }
        dc.t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        dc.width = z.width;
        dc.height = z.height;
        dc.aa_x = z.aa_x;
        dc.rtv_slot = !rtv_free.empty() ? rtv_free.back() : rtv_next++;
        if (!rtv_free.empty()) rtv_free.pop_back();
        dc.rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        dc.rtv.ptr += size_t(dc.rtv_slot) * rtv_inc;
        dev->CreateRenderTargetView(dc.t.res, nullptr, dc.rtv);
        dc.srv = alloc_srv();
        dev->CreateShaderResourceView(dc.t.res, nullptr, cpu_srv(dc.srv));
    }
    if (dc.gen == z.gen) return &dc;
    // convert: full-surface triangle reading the depth SRV (t1 = the first slot of table 4)
    u32 table = ring_pos;
    if (table + 16 > (slot + 1) * (kSrvRing / kSlots)) { why = "shader-visible descriptor ring full"; return nullptr; }
    ring_pos += 16;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = srv_gpu->GetCPUDescriptorHandleForHeapStart();
    dst.ptr += size_t(table) * srv_inc;
    dev->CopyDescriptorsSimple(1, dst, cpu_srv(z.srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    barrier(z.t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(dc.t, D3D12_RESOURCE_STATE_RENDER_TARGET);
    invalidate_draw_state();
    list->SetPipelineState(depth_copy_pso);
    list->OMSetRenderTargets(1, &dc.rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(z.width * z.scale), float(z.height * z.scale), 0, 1};
    D3D12_RECT sc{0, 0, LONG(z.width * z.scale), LONG(z.height * z.scale)};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_GPU_DESCRIPTOR_HANDLE gt = srv_gpu->GetGPUDescriptorHandleForHeapStart();
    gt.ptr += u64(table) * srv_inc;
    list->SetGraphicsRootDescriptorTable(4, gt);
    list->DrawInstanced(3, 1, 0, 0);
    dc.gen = z.gen;
    return &dc;
}

// The bits of an A8R8G8B8 colour surface as a Y16_X16 texture: the guest word A<<24|R<<16|G<<8|B
// read as two big-endian 16-bit values is (A<<8|R, G<<8|B), which the memory upload path puts in
// R16G16 as (x = A<<8|R, y = G<<8|B). Re-done at every use (a few 640x352 passes per frame).
// fp: as Y16_X16_FLOAT, the two 16-bit values taken as half floats (Killzone 2 reads its A8R8G8B8 normals target
// 0x00F30000, 2560x720, that way in every lighting draw: through guest memory it was written back and uploaded
// again twice a frame, 7.4 MB each way). A copy is current while the surface has not been written since
// (Tracked::writes; RFOM_Y16_COPY_CACHE=0: converted at every use, as before 2026-11-10).
DepthCopy* Renderer::Impl::color_as_y16x16(Surface& s, std::string& why, bool fp) {
    if (y16_copy_failed) { why = "colour-as-Y16X16 conversion unavailable"; return nullptr; }
    if (!y16_copy_pso[fp]) {
        static const char* kVs = "float4 main(uint id : SV_VertexID) : SV_Position\n"
                                 "{ return float4(id == 1u ? 3.0 : -1.0, id == 2u ? -3.0 : 1.0, 0.0, 1.0); }\n";
        static const char* kPs = "Texture2D<float4> src : register(t1);\n"
                                 "float4 main(float4 p : SV_Position) : SV_Target\n"
                                 "{\n"
                                 "    float4 c = round(src.Load(int3(int2(p.xy), 0)) * 255.0);\n"
                                 "    return float4((c.a * 256.0 + c.r) / 65535.0, (c.g * 256.0 + c.b) / 65535.0, 0.0, 1.0);\n"
                                 "}\n";
        static const char* kPsF = "Texture2D<float4> src : register(t1);\n"
                                  "float4 main(float4 p : SV_Position) : SV_Target\n"
                                  "{\n"
                                  "    uint4 c = uint4(round(src.Load(int3(int2(p.xy), 0)) * 255.0));\n"
                                  "    return float4(f16tof32(c.a * 256u + c.r), f16tof32(c.g * 256u + c.b), 0.0, 1.0);\n"
                                  "}\n";
        std::vector<u8> vs, ps;
        std::string err;
        bool disk = false;
        if (!cached_compile(kVs, "vs_5_1", vs, err, disk) || !cached_compile(fp ? kPsF : kPs, "ps_5_1", ps, err, disk)) {
            log(Log::Error, "renderer: colour-as-Y16X16 shaders: %s", err.c_str());
            y16_copy_failed = true;
            return nullptr;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root;
        pd.VS = {vs.data(), vs.size()};
        pd.PS = {ps.data(), ps.size()};
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = ~0u;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = fp ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R16G16_UNORM;
        pd.SampleDesc.Count = 1;
        if (FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&y16_copy_pso[fp])))) {
            log(Log::Error, "renderer: colour-as-Y16X16 pipeline state creation failed");
            y16_copy_pso[fp] = nullptr;
            y16_copy_failed = true;
            return nullptr;
        }
    }
    DepthCopy& dc = y16_copies[fp][&s];
    const u32 pw = s.alloc_w, ph = s.alloc_h;
    // (dc.width / height are logical: compared with the backing size, every use at RFOM_RES_SCALE > 1
    // allocated a new target and retired the old one — 15 % of the renderer's CPU time at 4K in
    // capture 105915, most of it in the driver's allocation calls)
    if (dc.t.res && (dc.width != pw / s.scale || dc.height != ph / s.scale)) {
        retire(dc.t.res);
        rtv_free.push_back(dc.rtv_slot);
        srv_free.push_back(dc.srv);
        dc = DepthCopy{};
    }
    if (!dc.t.res) {
        if (rtv_free.empty() && rtv_next >= kRtvs) evict(color_surfaces, true);
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = pw;
        d.Height = ph;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = fp ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R16G16_UNORM;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&dc.t.res)))) {
            y16_copies[fp].erase(&s);
            why = "colour-as-Y16X16 allocation failed";
            return nullptr;
        }
        dc.t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        dc.width = pw / s.scale;  // logical pixels, like the surface path
        dc.height = ph / s.scale;
        dc.aa_x = s.aa_x;
        dc.rtv_slot = !rtv_free.empty() ? rtv_free.back() : rtv_next++;
        if (!rtv_free.empty()) rtv_free.pop_back();
        dc.rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        dc.rtv.ptr += size_t(dc.rtv_slot) * rtv_inc;
        dev->CreateRenderTargetView(dc.t.res, nullptr, dc.rtv);
        dc.srv = alloc_srv();
        dev->CreateShaderResourceView(dc.t.res, nullptr, cpu_srv(dc.srv));
    }
    static const bool cache = [] { const char* e = std::getenv("RFOM_Y16_COPY_CACHE"); return !(e && *e == '0'); }();
    if (cache && dc.gen == s.t.writes) { y16_copy_hits++; return &dc; }
    u32 table = ring_pos;
    if (table + 16 > (slot + 1) * (kSrvRing / kSlots)) { why = "shader-visible descriptor ring full"; return nullptr; }
    ring_pos += 16;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = srv_gpu->GetCPUDescriptorHandleForHeapStart();
    dst.ptr += size_t(table) * srv_inc;
    dev->CopyDescriptorsSimple(1, dst, cpu_srv(s.srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    barrier(s.t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(dc.t, D3D12_RESOURCE_STATE_RENDER_TARGET);
    invalidate_draw_state();
    list->SetPipelineState(y16_copy_pso[fp]);
    list->OMSetRenderTargets(1, &dc.rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(pw), float(ph), 0, 1};
    D3D12_RECT sc{0, 0, LONG(pw), LONG(ph)};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_GPU_DESCRIPTOR_HANDLE gt = srv_gpu->GetGPUDescriptorHandleForHeapStart();
    gt.ptr += u64(table) * srv_inc;
    list->SetGraphicsRootDescriptorTable(4, gt);
    list->DrawInstanced(3, 1, 0, 0);
    dc.gen = s.t.writes;  // (the barrier above took the surface out of its write state: the next write counts)
    y16_copy_draws++;
    return &dc;
}

// The draw's render targets: colour surfaces A-D per SURFACE_COLOR_TARGET, the depth surface
// when depth or stencil is used, AA scale (2x DIAGONAL_CENTERED: double width; 4x: double width
// and height — the memory layout the game's resolve reads).
bool Renderer::Impl::targets(Core& c, bool need_depth, bool color_writes, Targets& t, std::string& why) {
    const u32* r = c.st.regs;
    auto R = [&](u32 m) { return r[m / 4]; };
    u32 fmt = R(SURFACE_FORMAT), color = fmt & 0x1F, zf = (fmt >> 5) & 7, type = (fmt >> 8) & 0xF, aa = (fmt >> 12) & 0xF;
    t = Targets{};
    t.width = R(SURFACE_CLIP_H) >> 16;
    t.height = R(SURFACE_CLIP_V) >> 16;
    if (!t.width || !t.height) { why = "empty surface"; return false; }
    switch (aa) {
    case 0: break;
    case 3: (aa_native ? t.aa_x : t.sx) = 2; break;
    case 4: case 5:
        // RFOM_MSAA=<n> (Heavenly Sword's 4x AA scene, 2026-11-04): the surface at its logical size with n samples
        // per pixel instead of the game's 2x2 supersampling; reads of it get the resolve (bind_texture)
        if (msaa_samples()) t.msaa = msaa_samples();
        else t.sx = t.sy = 2;
        break;
    default: why = "AA mode " + std::to_string(aa); return false;
    }
    // swizzled render targets (type 2) are ordinary textures on the GPU; only memory layout differs
    u32 target = R(SURFACE_COLOR_TARGET), mask;
    switch (target) {
    case 0: mask = 0; break;
    case 1: mask = 1; break;
    case 2: mask = 2; break;
    case 0x13: mask = 3; break;
    case 0x17: mask = 7; break;
    case 0x1F: mask = 15; break;
    default: why = "colour target " + std::to_string(target); return false;
    }
    // Targets C and D: pitch at 0x0280 / 0x0284, offset at 0x0288 / 0x028C (NV4097_SET_SURFACE_PITCH_C / _D, _COLOR_COFFSET /
    // _DOFFSET). They were the other way round until 2026-11-10: Killzone 2's G-buffer (A 0x7B0000, B 0x1E30000, C 0xF30000
    // normals, D 0x16B0000 motion vectors, pitch 0x2800 each) bound C and D at "offset" 0x2800, so the lighting and the
    // post-processing sampled stale views at those addresses (the motion blur read a 640x360 glow buffer as velocities:
    // everything blurred, ghosts of earlier frames).
    static const u32 offs[4] = {SURFACE_COLOR_AOFFSET, 0x0218, 0x0288, 0x028C}, pitches[4] = {SURFACE_PITCH_A, 0x021C, 0x0280, 0x0284},
                     dmas[4] = {CONTEXT_DMA_COLOR_A, 0x018C, 0x01B4, 0x01B8};
    // Shadow-map passes are the ones with a Z16 depth format (the scene uses Z24S8): their surfaces
    // use RFOM_SHADOW_SCALE if that is larger than the resolution scale (decided by the format
    // register, so their clears match). Not the product: 4 x 3 made a 640x800 map 7680x9600 and
    // cost the owner's 4K run (rec44) much of its frame rate.
    t.scale = zf == 1 ? std::max(res_scale, shadow_scale) : res_scale;
    // Shadow-map passes draw with the colour mask 0: their (R5G6B5) colour surface is never
    // written, so draws / clears that write no colour bind none (it was 2/3 of the memory the
    // per-frame shadow-map surfaces allocated at RFOM_SHADOW_SCALE=4).
    if (zf == 1 && !color_writes) mask = 0;
    // A depth-only pass whose "colour target" is the depth buffer itself: R2 resolves its 2x AA
    // depth into a plain Z24S8 buffer (01640000) with a depth-exporting full-screen quad, colour
    // mask 0 and SURFACE_COLOR_AOFFSET == SURFACE_ZETA_OFFSET (frame 4600, draw 571; the clear
    // before it likewise). A colour surface there would shadow the depth surface for the game's
    // A8R8G8B8 reads of that buffer (fog / DoF) and for the NV3089 copies that make the half-res
    // particle depth buffers from it.
    if (!color_writes && need_depth && R(SURFACE_COLOR_AOFFSET) == R(SURFACE_ZETA_OFFSET)) mask = 0;
    // Surfaces in main memory (DMA context 0xFEED0001: the IO window) live in the surface cache like
    // local ones, keyed by their guest address; a texture at location 2 finds them there. R3 draws
    // its 960x704 FP16 light buffer at IO offset 0x30000 and the materials read it (tex6): skipping
    // those draws left every lit surface black.
    auto surface_addr = [&](u32 dma, u32 off, const char* what) -> s64 {
        if (dma == 0xFEED0000) return s64(kLocalBase + off);
        if (dma == 0xFEED0001) return s64(c.cfg.io_ea(off));
        why = fmt_text("%s surface in DMA context %08X", what, dma);
        return -1;
    };
    for (u32 i = 0; i < 4; i++) {
        if (!(mask >> i & 1)) continue;
        const s64 cb = surface_addr(R(dmas[i]), R(offs[i]), "colour");
        if (cb < 0) return false;
        t.color[i] = surface(u32(cb), t.width * t.sx, t.height * t.sy, R(pitches[i]), color, false, t.scale, why, t.msaa, t.aa_x);
        if (!t.color[i]) return false;
        t.color[i]->bound_seq = ++bind_seq;  // (bound only when colour is written: mask above)
        t.count = i + 1;
    }
    if (need_depth) {
        if (zf != 1 && zf != 2) { why = "depth format " + std::to_string(zf); return false; }
        const s64 zb = surface_addr(R(CONTEXT_DMA_ZETA), R(SURFACE_ZETA_OFFSET), "depth");
        if (zb < 0) return false;
        t.depth = surface(u32(zb), t.width * t.sx, t.height * t.sy, R(SURFACE_PITCH_Z), zf, true, t.scale, why, t.msaa, t.aa_x);
        if (!t.depth) return false;
        // newer than the colour at its address only when the depth / stencil is written (R2's pause
        // menu binds 0x880000 as colour and as a depth buffer it only tests against)
        if ((R(DEPTH_MASK) & 1) || ((R(STENCIL_TEST_ENABLE) & 1) && (R(STENCIL_MASK) & 0xFF))) t.depth->bound_seq = ++bind_seq;
    }
    return true;
}
// --- shaders ----------------------------------------------------------------------------------

bool Renderer::Impl::fragment_info(Core& c, FpInfo& fp, std::string& why) {
    u32 v = c.st.regs[SHADER_PROGRAM / 4];
    // Main-memory program offsets with bits above the 256 MB IO window: R3's boat level (MOTEL) sends
    // 0x83CCxxx2 for programs at IO 0x03CCxxx0, where valid programs are; read as io_address + offset
    // they wrapped into local memory and thousands of junk programs were compiled (4 s frames).
    // RFOM_FP_IO_MASK=0: the offset unmasked.
    static const bool io_mask = !(std::getenv("RFOM_FP_IO_MASK") && *std::getenv("RFOM_FP_IO_MASK") == '0');
    if (io_mask && (v & 3) == 2 && (v & ~0x0FFFFFFFu)) {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 4) log(Log::Info, "renderer: fragment program offset %08X (main memory) read as %08X", v, v & 0x0FFFFFFFu);
        v &= 0x0FFFFFFFu;
    }
    fp.address = loc_addr(c, (v & 3) == 2, v & ~3u);
    const u8* base = mem::base();
    u64 h = 1469598103934665603ull;
    for (u32 pos = 0;; pos += 16) {
        if (pos > 0x10000 || !mem::is_committed(fp.address + pos) || !mem::is_committed(fp.address + pos + 15)) {
            why = "fragment program outside memory";
            return false;
        }
        const u8* p = base + fp.address + pos;
        h = hash_words(p, 16, h);
        auto word = [&](int k) { u32 x = read_be32(p + 4 * k); return (x >> 16) | (x << 16); };
        bool constant = false;
        for (int k = 1; k <= 3; k++) if ((word(k) & 3) == 2) constant = true;
        if (constant) {
            for (int k = 0; k < 4; k++) {
                u32 x = read_be32(p + 16 + 4 * k);
                fp.constants.push_back(as_float((x >> 16) | (x << 16)));
            }
            pos += 16;
        }
        if (word(0) & 1) { fp.size = pos + 16; break; }
    }
    fp.key = h;
    return true;
}

const std::vector<u8>* Renderer::Impl::vertex_shader(Core& c, u64& key, std::string& why) {
    ft::Scope ft_scope(ft::Shader);
    u32 start = c.st.regs[TRANSFORM_PROGRAM_START / 4] % kVpSlots, end = start;
    // Same microcode, start and branch bits as the previous draw: same key (skips the scan + hash).
    const u32 bits_reg = c.st.regs[TRANSFORM_BRANCH_BITS / 4];
    if (vs_memo_valid && c.vp_version() == vs_memo_version && start == vs_memo_start && bits_reg == vs_memo_bits) {
        key = vs_memo_key;
        if (auto it = vs_cache.find(key); it != vs_cache.end()) return &it->second;
    }
    bool branches = false;
    for (; end < kVpSlots; end++) {
        u32 sca = (c.st.vp_mem[end * 4 + 1] >> 27) & 0x1F;
        if (sca >= vp::BRA && sca <= vp::CLB && sca != vp::LG2 && sca != vp::EX2 && sca != vp::SIN && sca != vp::COS) branches = true;
        if (c.st.vp_mem[end * 4 + 3] & 1) break;
    }
    if (end == kVpSlots) { why = "vertex program without an end"; return nullptr; }
    u32 n = end - start + 1;
    s64 bits = branches ? s64(c.st.regs[TRANSFORM_BRANCH_BITS / 4]) : -1;
    // The load slot only matters to branch targets: Killzone 2 loads the same programs at many slots (owner capture
    // 5824: 52 programs at 302 slots in 30 frames, none with branches), and keying by the slot made a new shader and new
    // pipeline states each time (10,592 states built in kz2_visible03, draws skipped meanwhile: flicker).
    key = hash_words(&c.st.vp_mem[start * 4], n * 16, fnv_of(branches ? start : ~0u, fnv_of(bits)));
    vs_memo_valid = true;
    vs_memo_version = c.vp_version();
    vs_memo_start = start;
    vs_memo_bits = bits_reg;
    vs_memo_key = key;
    if (auto it = vs_cache.find(key); it != vs_cache.end()) return &it->second;
    return build_vs(&c.st.vp_mem[start * 4], n, start, bits, key, why);
}
// The shader of a vertex program (n instructions loaded at slot start; bits: the branch bits, -1
// without branches) under key: the draw's program memory, or the precompile's inventory and
// executable
const std::vector<u8>* Renderer::Impl::build_vs(const u32* words, u32 n, u32 start, s64 bits, u64 key, std::string& why) {
    if (auto it = vs_cache.find(key); it != vs_cache.end()) return &it->second;
    if (failed_shaders.count(key)) { why = "vertex program failed to compile"; return nullptr; }
    if (compiling.count(key)) { why = kCompiling; wait_kind[0]++; return nullptr; }
    inventory::record_vs(key, start, bits, words, n);
    if (!batch_compiles) {  // (the precompile's programs are not "met": pack_used / vertex_shader note those the game draws with)
        static_set::note_vp(words, n, start);
        if (program_pack) pack_stat[2]++;
    }
    // RFOM_VS_KEY_LOG=1 (debugging): each new vertex shader key with its program words' hash, load slot and branch bits
    static const bool vs_key_log = [] { const char* e = std::getenv("RFOM_VS_KEY_LOG"); return e && *e == '1'; }();
    if (vs_key_log)
        log(Log::Info, "renderer: new vertex shader %016llx: words %016llx (%u instructions) at slot %u, branch bits %llx", (unsigned long long)key,
            (unsigned long long)hash_words(words, n * 16, 0), n, start, (unsigned long long)bits);
    VertexProgram p = decode_vp(words, n, start);
    std::string err;
    std::vector<u8> code;
    if (!p.error.empty()) err = "decode: " + p.error;
    else {
        u32 used = 0;
        for (const VpInsn& in : p.insns)
            for (const Operand& o : in.src)
                if (o.file == RegFile::Input) used |= 1u << (o.index & 15);
        std::string fetch, main = kVsMain;
        for (u32 a = 0; a < 16; a++)
            if (used >> a & 1) fetch += fmt_text("    v[%u] = rsx_fetch(%uu, vid);\n", a, a);
        main.replace(main.find("%FETCH%"), 7, fetch);
        // The RSX clamps the vertex program's colour outputs (COL0 / COL1 and the back-face pair) to
        // [0, 1] before interpolation. R3's heat haze over fire multiplies its scene copy by
        // COL0 = 2.4: unclamped, every burning car turned into a white glow (capture 23062/23063,
        // fp_259266041976a599). RFOM_VS_COLOR_CLAMP=0: unclamped as before (A/B).
        static const bool color_clamp = [] { const char* e = std::getenv("RFOM_VS_COLOR_CLAMP"); return !(e && e[0] == '0'); }();
        if (color_clamp) {
            const char* at = "r.col0 = o[1]; r.col1 = o[2]; r.bfc0 = o[3]; r.bfc1 = o[4];";
            main.replace(main.find(at), std::strlen(at), "r.col0 = saturate(o[1]); r.col1 = saturate(o[2]); r.bfc0 = saturate(o[3]); r.bfc1 = saturate(o[4]);");
        }
        vs_inputs[key] = used;
        u32 vtex_units = 0;
        for (const VpInsn& in : p.insns)
            if (in.vec_op == vp::TXL) vtex_units |= 1u << (in.tex_num & 3);
        vs_vtex[key] = vtex_units;
        u32 nconst = 0;  // the program reads c[0 .. nconst - 1] (indexed reads: all of them)
        for (const VpInsn& in : p.insns)
            for (const Operand& o : in.src)
                if (o.file == RegFile::Const) nconst = in.const_indexed ? u32(kVpConstants) : std::max(nconst, u32(in.const_index) + 1);
        vs_consts[key] = std::min(nconst, u32(kVpConstants));
        {  // RFOM_WATER: the position matrix's constants (straight-line DP4 rows only)
            s32 rows[4] = {-1, -1, -1, -1};
            bool other = p.has_branches;
            for (const VpInsn& in : p.insns) {
                if (in.out != 0) continue;  // (as hlsl_vp writes outputs)
                if (in.sca_op != vp::SNOP && in.sca_tmp == 0x3F && in.sca_mask) other = true;
                const u8 m = in.vec_mask;
                if (in.vec_op == vp::NOP || in.vec_op == vp::ARL || !in.vec_result || !m) continue;
                const bool cs = in.src[0].file == RegFile::Const || in.src[1].file == RegFile::Const;
                if (in.vec_op != vp::DP4 || !cs || in.const_indexed || in.cond_test || (m & (m - 1))) {
                    other = true;
                    continue;
                }
                rows[std::countr_zero(u32(m))] = s32(in.const_index);
            }
            vs_hpos[key] = !other && rows[0] >= 0 && rows[1] == rows[0] + 1 && rows[3] == rows[0] + 3 ? rows[0] : -1;
        }
        if (rt_on) {  // RFOM_RTAO: scene draws store their clip positions (x, y, w) at slot pad0 + vertex - base_vertex;
                      // RFOM_RTSHADOW (pad1 bit 0): shadow-map draws their position in the map's texture space
                      // (u, v, window depth; behind a perspective light: x = NaN, the triangle is left out);
                      // cut-out casters (bit 1) also their alpha look-up's coordinate and fade (u, v, f) in the
                      // second region: u / v = components (bits 8-9 / 10-11) of texture output k (bits 4-7),
                      // f = component (bits 16-17) of texture output m (bits 12-15; 15: none, 1)
            std::string sel = "o[15]";
            for (u32 k = 9; k-- > 0;) sel = fmt_text("%s == %uu ? o[%u] : ", "%c", k, 7 + k) + sel;
            auto pick = [&](const char* var) { std::string s = sel; for (size_t i; (i = s.find("%c")) != std::string::npos;) s.replace(i, 2, var); return s; };
            const char* at = "    RsxVertex r;\n";
            main.replace(main.find(at), std::strlen(at),
                         std::string(at) +
                             "    if (pad0 != 0xFFFFFFFFu) {\n"
                             "        float3 rp = float3(o[0].x, o[0].y, o[0].w);\n"
                             "        if (pad1 != 0u) {\n"  // (bit 1 only ever comes with bit 0)
                             "            float4 q = float4(dot(xform[0], o[0]), dot(xform[1], o[0]), dot(xform[2], o[0]), o[0].w);\n"
                             "            rp = q.w > 1e-7 ? float3(q.x / q.w * 0.5 + 0.5, 0.5 - q.y / q.w * 0.5, q.z / q.w) : float3(asfloat(0x7FC00000u), 0.0, 0.0);\n"
                             "        }\n"
                             "        rt_out.Store3((pad0 + vid - base_vertex) * 12u, asuint(rp));\n" +
                             (rtshadow ? std::string("        if ((pad1 & 2u) != 0u) {\n"
                                                     "            uint tk = (pad1 >> 4) & 15u, tm = (pad1 >> 12) & 15u;\n"
                                                     "            float4 t = ") + pick("tk") + ";\n"
                                         "            float4 fm = tm < 9u ? (" + pick("tm") + ") : float4(1.0, 1.0, 1.0, 1.0);\n"
                                         "            uint cu = (pad1 >> 8) & 3u, cv = (pad1 >> 10) & 3u, cf = (pad1 >> 16) & 3u;\n"
                                         "            float3 uvf = float3(cu == 0u ? t.x : cu == 1u ? t.y : cu == 2u ? t.z : t.w, cv == 0u ? t.x : cv == 1u ? t.y : cv == 2u ? t.z : t.w,\n"
                                         "                                cf == 0u ? fm.x : cf == 1u ? fm.y : cf == 2u ? fm.z : fm.w);\n" +
                                         fmt_text("            rt_out.Store3(%uu + (pad0 + vid - base_vertex) * 12u, asuint(uvf));\n", rt_vert_cap * 12u) +
                                         "        }\n"
                                       : std::string()) +
                             "    }\n");
        }
        std::string src = std::string(kVsPrologue) + (rt_on ? "RWByteAddressBuffer rt_out : register(u0);\n" : "") + hlsl_vp(p, bits) + main;
        if (!load_cached_shader(src, "vs_5_1", code)) {
            auto j = std::make_unique<CompileJob>();
            j->kind = CompileJob::VS;
            j->key = key;
            j->src = std::move(src);
            j->profile = "vs_5_1";
            j->what = fmt_text("vertex program %016llx (%u instructions)", (unsigned long long)key, n);
            if (!submit(std::move(j))) { why = kCompiling; wait_kind[0]++; wait_new[0]++; return nullptr; }
            if (auto it = vs_cache.find(key); it != vs_cache.end()) return &it->second;
            why = "vertex program failed to compile";
            return nullptr;
        }
    }
    if (!err.empty()) {
        failed_shaders.insert(key);
        log(Log::Error, "renderer: vertex program %016llx: %s", (unsigned long long)key, err.c_str());
        why = "vertex program failed to compile";
        return nullptr;
    }
    return &(vs_cache[key] = std::move(code));
}

// A KIL whose condition depends on a texture look-up (a cut-out: litter decals, grates). Kills
// on interpolants or constants alone (clip planes, fades) leave the object solid. Registers and
// condition codes carry a "from a texture" mark through the program (H<2k>/H<2k+1> share R<k>).
static bool kil_on_texture(const FragmentProgram& p) {
    bool reg[64] = {}, cc[2] = {};
    for (const FpInsn& in : p.insns) {
        bool t = in.op == fp::TEX || in.op == fp::TXP || in.op == fp::TXL || in.op == fp::TXB || in.op == fp::TXD;
        for (const Operand& o : in.src)
            if (o.file == RegFile::Temp) t |= reg[(o.half ? o.index / 2 : o.index) & 63];
        if (in.op == fp::KIL) {
            if (in.cond != kCondTrue && cc[in.cond_reg & 1]) return true;
            continue;
        }
        if (!in.no_dest) reg[(in.dst_half ? in.dst / 2 : in.dst) & 63] |= t;
        if (in.set_cond) cc[in.cond_mod_reg & 1] |= t;
    }
    return false;
}

// f[WPOS] used only for a screen-space dither: every read is a MOV into a register whose next
// read is an FRC of that register (the game's dithered 4-tap shadow lookups: frac(WPOS / 2) picks
// per-pixel sample offsets). With RFOM_RES_SCALE such programs get WPOS in surface pixels, so the
// pattern stays one screen pixel fine instead of growing to n x n blocks (owner's rec44 at 4K).
static bool wpos_dither_only(const FragmentProgram& p) {
    auto reads = [](const FpInsn& in, u8 reg, bool half) {
        for (const Operand& o : in.src)
            if (o.file == RegFile::Temp && o.index == reg && o.half == half) return true;
        return false;
    };
    bool any = false;
    for (size_t i = 0; i < p.insns.size(); i++) {
        const FpInsn& in = p.insns[i];
        for (const Operand& o : in.src) {
            if (o.file != RegFile::Input || o.index != fp::WPOS) continue;
            any = true;
            if (in.op != fp::MOV || in.no_dest) return false;
            bool ok = false;
            for (size_t j = i + 1; j < p.insns.size(); j++) {
                const FpInsn& n = p.insns[j];
                if (!reads(n, in.dst, in.dst_half)) continue;
                ok = n.op == fp::FRC && !n.no_dest && n.dst == in.dst && n.dst_half == in.dst_half;
                break;
            }
            if (!ok) return false;
        }
    }
    return any;
}

// RFOM_RTSHADOW cut-out casters: a program whose output alpha is one 2D look-up's alpha, its
// coordinate two components of an interpolated texture coordinate, optionally times one
// component of another (R2's foliage / fence casters: H0 = tex0(f[TEX0]); the faded ones
// H0.w *= f[TEX1].w). Straight-line programs only; anything else is not a cut-out here.
Cutout cutout_of(const FragmentProgram& p) {
    Cutout out;
    if (!p.error.empty() || p.alias_reads) return out;
    // symbols per register component: 0 unknown, 0x100 | c = the look-up's channel c,
    // 0x200 | attr << 2 | c = an input component, 0x400 | attr << 2 | c = look-up alpha x that input
    std::unordered_map<u32, u32> sym;  // (half << 8 | index) << 2 | component
    auto reg = [](bool half, u32 index, u32 c) { return ((half ? 1u : 0u) << 8 | index) << 2 | c; };
    bool tex_seen = false;
    for (const FpInsn& in : p.insns) {
        if (in.op >= fp::BRK || in.op == fp::KIL || (in.op == fp::TEX && tex_seen)) return out;
        if (in.op == fp::TXP || in.op == fp::TXL || in.op == fp::TXB || in.op == fp::TXD) return out;
        if (in.no_dest) continue;
        auto src = [&](const Operand& o, u32 c) -> u32 {
            if (o.neg || o.abs) return 0;
            const u32 comp = o.swizzle[c];
            if (o.file == RegFile::Input) return 0x200u | u32(o.index) << 2 | comp;
            if (o.file == RegFile::Temp) {
                auto it = sym.find(reg(o.half, o.index, comp));
                return it == sym.end() ? 0u : it->second;
            }
            return 0;
        };
        u32 res[4] = {};
        if (in.op == fp::TEX) {
            const Operand& s = in.src[0];
            if (in.bx2 || s.file != RegFile::Input || s.index < fp::TEX0 || s.index > fp::TEX0 + 8 || s.neg || s.abs) return out;
            tex_seen = true;
            out.unit = in.tex_num;
            out.tk = u8(s.index - fp::TEX0);
            out.cu = s.swizzle[0];
            out.cv = s.swizzle[1];
            for (u32 c = 0; c < 4; c++) res[c] = 0x100u | c;
        } else if (in.op == fp::MOV) {
            for (u32 c = 0; c < 4; c++) res[c] = src(in.src[0], c);
        } else if (in.op == fp::MUL) {
            for (u32 c = 0; c < 4; c++) {
                const u32 a = src(in.src[0], c), b = src(in.src[1], c);
                if (a == 0x103u && (b & 0x200u)) res[c] = 0x400u | (b & 0xFFu);
                else if (b == 0x103u && (a & 0x200u)) res[c] = 0x400u | (a & 0xFFu);
            }
        }
        const bool conditional = in.cond != kCondTrue || in.scale != 0;
        for (u32 c = 0; c < 4; c++)
            if (in.mask >> c & 1) sym[reg(in.dst_half, in.dst, c)] = conditional ? 0u : res[c];
    }
    if (!tex_seen) return out;
    for (u32 half = 0; half < 2; half++) {
        auto it = sym.find(reg(half != 0, 0, 3));
        const u32 s = it == sym.end() ? 0u : it->second;
        u8& ok = half ? out.ok_half : out.ok_full;
        u8& fm = half ? out.fm_half : out.fm_full;
        u8& cf = half ? out.cf_half : out.cf_full;
        if (s == 0x103u) { ok = 1; fm = 15; }
        else if ((s & 0x400u) && ((s >> 2) & 0x3F) >= fp::TEX0 && ((s >> 2) & 0x3F) <= fp::TEX0 + 8) {
            ok = 1;
            fm = u8(((s >> 2) & 0x3F) - fp::TEX0);
            cf = u8(s & 3);
        }
    }
    return out;
}

const std::vector<u8>* Renderer::Impl::pixel_shader(const FpInfo& info, const PsVariant& v_draw, u64& key, u32& tex_units, std::string& why) {
    ft::Scope ft_scope(ft::Shader);
    // The variant's unit masks (shadow / cube / volume) come from the draw's texture state and cover every enabled
    // unit; the shader only differs in the units the program samples. Killzone 2 keeps a cube map bound on unit 15
    // (often on 3 too) under programs that never read it: 344 variants of 260 programs in the first level's
    // inventory, 65 programs with several. The masks are cut to the sampled units (decoded once per program), so
    // such draws share one shader and its pipeline states, and a program's variant can be told from the program
    // (the static set's precompile). RFOM_PS_UNIT_MASK=0: the draw's masks as they are (before 2026-11-10).
    static const bool unit_mask = [] { const char* e = std::getenv("RFOM_PS_UNIT_MASK"); return !(e && *e == '0'); }();
    PsVariant v = v_draw;
    if (unit_mask && (v.shadow | v.cube | v.volume)) {
        static std::unordered_map<u64, u32> sampled;  // by info.key (the instructions)
        auto it = sampled.find(info.key);
        if (it == sampled.end()) {
            u32 units = 0;
            for (const FpInsn& in : decode_fp(info.bytes(), info.size).insns)
                if (in.op == fp::TEX || in.op == fp::TXP || in.op == fp::TXL || in.op == fp::TXB) units |= 1u << in.tex_num;
            it = sampled.emplace(info.key, units).first;
        }
        v.shadow &= it->second;
        v.cube &= it->second;
        v.volume &= it->second;
    }
    // info.key leaves the inline constants out (programs differing only in them share a shader, the
    // constants come per draw); under RFOM_HIGHLIGHT_FP each program gets its own, or a listed program
    // sharing its instructions with one compiled first was never highlighted (the weapon in New York).
    static const bool highlight_any = std::getenv("RFOM_HIGHLIGHT_FP") != nullptr;
    u64 prog_key = info.key;
    if (highlight_any) {
        prog_key = 1469598103934665603ull;
        for (u32 b = 0; b < info.size; b++) { prog_key ^= info.bytes()[b]; prog_key *= 1099511628211ull; }
    }
    key = fnv_of(v, prog_key);
    // texture units the program samples (decoded once per program)
    static std::unordered_map<u64, u32> units_of;
    if (auto it = ps_cache.find(key); it != ps_cache.end()) { tex_units = units_of[key]; return &it->second; }
    if (failed_shaders.count(key)) { why = "fragment program failed to compile"; return nullptr; }
    if (compiling.count(key)) { why = kCompiling; wait_kind[1]++; return nullptr; }
    inventory::record_ps(key, info.key, info.bytes(), info.size, v);
    if (!batch_compiles) {  // (the precompile's programs are not "met": pack_used notes those the game draws with)
        static_set::note_fp(info.key, info.address, info.size);
        if (program_pack) pack_late_ps(info, v, key);
    }
    FragmentProgram p = decode_fp(info.bytes(), info.size);
    std::string err;
    std::vector<u8> code;
    u32 units = 0, txp = 0;
    for (const FpInsn& in : p.insns) {
        if (in.op == fp::TEX || in.op == fp::TXP || in.op == fp::TXL || in.op == fp::TXB) units |= 1u << in.tex_num;
        if (in.op == fp::TXP) txp |= 1u << in.tex_num;
    }
    if (kil_on_texture(p)) ps_kill.insert(key);
    ps_txp[key] = txp;
    if (rtshadow) ps_cutout[key] = cutout_of(p);
    if (wpos_dither_only(p)) wpos_dither.insert(key);
    if (!p.error.empty()) err = "decode: " + p.error;
    else {
        std::string src = kPsPrologue;
        for (u32 u = 0; u < 16; u++) {
            if (!(units >> u & 1)) continue;
            if (v.shadow >> u & 1)
                src += fmt_text("Texture2D<float> rsx_t%u : register(t%u);\nSamplerComparisonState rsx_s%u : register(s%u);\n", u, u + 1, u, u);
            else src += fmt_text("%s rsx_t%u : register(t%u);\nSamplerState rsx_s%u : register(s%u);\n",
                                 (v.cube >> u & 1) ? "TextureCube" : (v.volume >> u & 1) ? "Texture3D" : "Texture2D", u, u + 1, u, u);
        }
        // RFOM_RTSHADOW: the shadow look-ups' coordinates summed (coordinate run) / the traced visibility
        const u32 rts_mode = v.rts & 3, rts_unit = (v.rts >> 4) & 15;
        if (rts_mode == 1) src += "static float4 g_rts_sum = float4(0.0, 0.0, 0.0, 0.0);\n";
        // (traced run: visibility, and y = 1 where the game's own look-up stays: the first-person weapon)
        if (rts_mode == 2) src += fmt_text("Texture2D<float2> rsx_rtvis : register(t%u);\nstatic float2 g_rts_pos = float2(0.0, 0.0);\n", rts_unit + 1);
        // RFOM_RTREFLECT: the reflection look-up's coordinate (direction run) / the traced colour, mixed
        // over the game's look-up by its weight (traced run)
        const u32 rtr_mode = v.rtr & 3, rtr_ru = (v.rtr >> 4) & 15, rtr_fu = (v.rtr >> 8) & 15, rtr_fu2 = (v.rtr >> 12) & 15;
        const u32 rtr_fresnel = (v.rtr >> 16) & 31;  // (unit + 1)
        const u32 rtr_ripples = (v.rtr >> 21) & 0xFF;
        const bool rtr_notrace = (v.rtr >> 29) & 1;
        // RFOM_WATER_DETAIL: generated capillary ripples added to the slopes the ripple maps return
        // (R2's are 128x128, magnified at 4K): eight animated wavelets with a domain warp, their
        // analytic slopes, faded out where a cycle gets smaller than a few pixels (no shimmer);
        // time in aa_grad.z, seconds
        // (periodic in the ripple map's own tile: whole numbers of cycles per tile for every wave
        // and for the domain warp. The game's water patches can sit whole tiles apart in that
        // coordinate — the ripple maps repeat, so they join — and a non-periodic detail broke at
        // every patch edge: the zigzag seams that followed the camera, owner live run 128)
        if (rtr_mode == 2 && rtr_ripples)
            src += "float2 rsx_wdetail(float2 uv, float t, float k)\n{\n"
                   "    static const float TAU = 6.2831853;\n"
                   "    uv += 0.03 * sin(TAU * (uv.yx * float2(2.0, 3.0) * k) + t * float2(0.23, 0.19));\n"
                   "    static const float2 w[8] = {float2(6.0, 1.0), float2(-3.0, 7.0), float2(5.0, -5.0), float2(-8.0, -3.0),\n"
                   "                                float2(2.0, 9.0), float2(-7.0, 6.0), float2(10.0, 4.0), float2(1.0, -11.0)};\n"
                   "    float2 g = float2(0.0, 0.0);\n"
                   "    [unroll] for (uint i = 0u; i < 8u; i++) {\n"
                   "        float2 kv = w[i] * k;\n        float f = length(kv);\n"
                   "        g += (kv / f) * (cos(TAU * dot(kv, uv) + t * sqrt(f) * 1.3) / sqrt(f));\n    }\n"
                   "    return g * 0.8;\n}\n";
        // (the ripple maps themselves: cubic B-spline filtered, four bilinear taps — 128x128 8-bit
        // maps magnified at 4K showed facets and contour steps under plain bilinear)
        if (rtr_mode == 2 && rtr_ripples)
            src += "float4 rsx_bspline(Texture2D t, SamplerState s, float2 uv)\n{\n    float w, h;\n    t.GetDimensions(w, h);\n"
                   "    float2 sz = float2(w, h), st = uv * sz - 0.5, i = floor(st), f = st - i;\n"
                   "    float2 w0 = (1.0 - f) * (1.0 - f) * (1.0 - f) / 6.0, w1 = (4.0 - 6.0 * f * f + 3.0 * f * f * f) / 6.0;\n"
                   "    float2 w2 = (1.0 + 3.0 * f + 3.0 * f * f - 3.0 * f * f * f) / 6.0, w3 = f * f * f / 6.0;\n"
                   "    float2 g0 = w0 + w1, g1 = w2 + w3;\n"
                   "    float2 h0 = (i - 0.5 + w1 / g0) / sz, h1 = (i + 1.5 + w3 / g1) / sz;\n"
                   "    return g0.y * (g0.x * t.SampleLevel(s, h0, 0.0) + g1.x * t.SampleLevel(s, float2(h1.x, h0.y), 0.0)) +\n"
                   "           g1.y * (g0.x * t.SampleLevel(s, float2(h0.x, h1.y), 0.0) + g1.x * t.SampleLevel(s, h1, 0.0));\n}\n";
        if (rtr_mode == 2 && rtr_ripples && water_detail > 0.0f)  // (the shortest wave: 1 / (11 k) of a tile; faded out from ~6 to ~2.5 px per wave)
            src += fmt_text("float4 rsx_wripple(float4 r, float2 uv)\n{\n    const float k = %.1f;\n"
                            "    float px = (1.0 / (11.05 * k)) / max(max(length(ddx(uv)), length(ddy(uv))), 1e-7);\n"
                            "    r.xy += rsx_wdetail(uv, aa_grad.z, k) * %.4f * saturate((px - 2.5) / 3.5);\n    return r;\n}\n",
                            std::max(1.0f, std::round(water_detail_scale)), water_detail);
        if (rtr_mode == 1) src += "static float4 g_rtr_c = float4(0.0, 0.0, 0.0, 0.0);\nstatic bool g_rtr_set = false;\n";
        // (traced run: the grid's colour, premultiplied, bilinear between cell centres; unknown cells,
        // weight < 0 = no water of this frame there yet, are left out of the bilinear weights)
        // (and the water's clarity, RFOM_WATER_CLEAR: R2's water programs fade the refraction into
        // the water colour by exp2(-depth x absorption) after the reflection look-up; exp2 calls
        // from then on have their argument scaled. The one before it is the ripple maps' own.)
        if (rtr_mode == 2)
            // (g_wdepth: the game's optical depth there, -x of that exp2: the shore fade of the
            // Fresnel term below)
            src += fmt_text("static float g_wabs = 1.0, g_wdepth = 1e9;\n"
                            "float rsx_wex2(float x) { if (g_wabs != 1.0) g_wdepth = abs(x); return exp2(x * g_wabs); }\n");
        if (rtr_mode == 2 && rtr_notrace)  // (RFOM_RTREFLECT_TRACE=0: the game's own look-up)
            src += "static float2 g_rtr_pos = float2(0.0, 0.0);\nfloat4 rsx_rtr_mix(float4 g) { return g; }\n";
        else if (rtr_mode == 2)
            src += fmt_text("Texture2D<float4> rsx_rtrefl : register(t%u);\nstatic float2 g_rtr_pos = float2(0.0, 0.0);\n"
                            "float4 rsx_rtr_at(int2 q)\n{\n    uint w, h;\n    rsx_rtrefl.GetDimensions(w, h);\n"
                            "    return rsx_rtrefl.Load(int3(clamp(q, int2(0, 0), int2(w, h) - 1), 0));\n}\n"
                            "float4 rsx_rtr_mix(float4 g)\n{\n    float2 p = g_rtr_pos / tex_scale[%u].zw - 0.5;\n    int2 i0 = int2(floor(p));\n"
                            "    float2 f = p - float2(i0);\n"
                            "    float4 c00 = rsx_rtr_at(i0), c10 = rsx_rtr_at(i0 + int2(1, 0)), c01 = rsx_rtr_at(i0 + int2(0, 1)), c11 = rsx_rtr_at(i0 + int2(1, 1));\n"
                            "    float4 wq = float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y) *\n"
                            "                float4(c00.a >= 0.0, c10.a >= 0.0, c01.a >= 0.0, c11.a >= 0.0);\n"
                            "    float ws = dot(wq, float4(1.0, 1.0, 1.0, 1.0));\n"
                            "    float4 rc = ws > 0.0 ? (c00 * wq.x + c10 * wq.y + c01 * wq.z + c11 * wq.w) / ws : float4(0.0, 0.0, 0.0, 0.0);\n"
                            "    return float4(g.rgb * (1.0 - saturate(rc.a)) + rc.rgb, g.a);\n}\n",  // (premultiplied)
                            rtr_fu + 1, rtr_fu2);
        if (shadow_pcf && v.shadow)  // RFOM_SHADOW_PCF: 3x3 bilinear comparisons, one shadow-map texel apart
            src += "float rsx_pcf(Texture2D<float> t, SamplerComparisonState s, float2 uv, float z)\n{\n"
                   "    float w, h;\n    t.GetDimensions(w, h);\n    float2 d = 1.0 / float2(w, h);\n    float a = 0.0;\n"
                   "    [unroll] for (int y = -1; y <= 1; y++)\n        [unroll] for (int x = -1; x <= 1; x++)\n"
                   "            a += t.SampleCmpLevelZero(s, uv + float2(x, y) * d, z);\n    return a / 9.0;\n}\n";
        const bool ssr_out = (v.glass & 2) != 0;  // RFOM_SSR
        // (Programs with aliased R/H reads qualify too: their registers are locals of rsx_fp, so the
        // second run starts as fresh as the first. R2's material programs alias; excluded, they gave
        // RFOM_SSR nothing to replace.)
        const bool ssr_twice = ssr_out && (v.cube & units);
        // RFOM_WATER (bit 4): late opaque cube draw; units 11-13 carry the view rotation, 14 / 15
        // the snapshot (the draw code checks the same)
        const bool water_v = (v.glass & 16) && (v.cube & units) && !(units & 0xF800u);
        // RFOM_SSR glass: march the snapshot (units 14 / 15) from this pixel, run the program again
        // without the cube, put a Fresnel-weighted hit into the alpha blend
        const bool ssr_glass = !water_v && (v.glass & 4) && (v.cube & units) && !(units & 0xC000u);
        // RFOM_SSR late opaque (bit 3): the same march, the cube's share swapped as in the pass
        const bool ssr_late = !water_v && (v.glass & 8) && (v.cube & units) && !(units & 0xC000u);
        if (ssr_twice || ssr_glass || ssr_late || water_v) src += "static bool g_nocube = false;\nstatic float4 g_cubelast = float4(0.0, 0.0, 0.0, 0.0);\n";
        if (water_v)
            src += R"(static float3 g_cubedir = float3(0.0, 0.0, 0.0);
Texture2D<float> rsx_ssr_z : register(t15);
Texture2D<float4> rsx_ssr_c : register(t16);
// RFOM_WATER, written for this project. The cube lookup's direction (g_cubedir, the program's own
// reflection vector, e.g. the sea's per-vertex wave normals) is rotated into view space with the
// draw's position matrix (rows in tex_scale[11..13].xyz) and marched through the snapshot; the
// wave normal (reflection - view ray) tilts a refracted look-up of what lies under the surface,
// which shows through over the view distance tex_scale[12].w (shorelines, pilings).
float2 rsx_water_uv(float3 sp, float4 P) { return float2(sp.x * P.x / sp.z * 0.5 + 0.5, 0.5 - sp.y * P.y / sp.z * 0.5); }
bool rsx_water(float4 pos, out float3 hit, out float w, out float3 behind, out float opacity)
{
    float4 P = tex_scale[14], Q = tex_scale[15];
    float2 sz = Q.zw;
    float2 uv = pos.xy / sz;
    float z = P.w / (pos.z - P.z);
    float3 p = float3(float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0) * z / P.xy, z);
    hit = float3(0.0, 0.0, 0.0);
    behind = float3(0.0, 0.0, 0.0);
    w = 0.0;
    opacity = 1.0;
    float3 rd = float3(dot(tex_scale[11].xyz, g_cubedir), dot(tex_scale[12].xyz, g_cubedir), dot(tex_scale[13].xyz, g_cubedir));
    if (!(z > 0.1) || dot(rd, rd) < 1e-12) return false;
    float3 v = normalize(p);
    rd = normalize(rd);
    float3 n = rd - v;
    if (dot(n, n) < 1e-8) return false;
    n = normalize(n);
    float3 up = float3(tex_scale[11].y, tex_scale[12].y, tex_scale[13].y);
    up = dot(up, up) > 1e-12 ? normalize(up) : -v;
    if (dot(up, v) > 0.0) up = -up;
    // reflection: 32 quadratic steps + 5 bisections (as the glass)
    float jitter = frac(52.9829189 * frac(dot(pos.xy, float2(0.06711056, 0.00583715))));
    float t0 = 0.0, t1 = 0.0;
    bool found = false;
    if (rd.z > 0.0) {
        [loop] for (int k = 1; k <= 32; k++) {
            float s = (float(k) - jitter * 0.5) / 32.0;
            t1 = Q.y * s * s;
            float3 sp = p + rd * t1;
            if (sp.z <= 0.1) break;
            float2 su = rsx_water_uv(sp, P);
            if (any(su < 0.0) || any(su > 1.0)) break;
            float dz = sp.z - rsx_ssr_z.Load(int3(int2(su * sz), 0));
            if (dz > 0.0 && dz < 0.15 + 0.04 * t1) { found = true; break; }
            t0 = t1;
        }
    }
    if (found) {
        [unroll] for (int b = 0; b < 5; b++) {
            float tm = 0.5 * (t0 + t1);
            float3 sp = p + rd * tm;
            float2 su = saturate(rsx_water_uv(sp, P));
            if (sp.z - rsx_ssr_z.Load(int3(min(int2(su * sz), int2(sz) - 1), 0)) > 0.0) t1 = tm; else t0 = tm;
        }
        float2 hu = saturate(rsx_water_uv(p + rd * t1, P));
        hit = rsx_ssr_c.Load(int3(min(int2(hu * sz), int2(sz) - 1), 0)).rgb;
        float2 e = min(hu, 1.0 - hu);
        w = saturate(min(e.x, e.y) * 10.0) * saturate(1.0 - t1 / Q.y) * saturate(rd.z * 4.0);
    }
    // refraction: the wave normal's tilt from the rest normal shifts the look-up below the surface,
    // more where the water is deeper; samples in front of the surface fall back to the straight one
    int2 q0 = min(int2(uv * sz), int2(sz) - 1);
    float zb0 = rsx_ssr_z.Load(int3(q0, 0));
    float3 tilt = n - up * dot(n, up);
    float2 duv = tilt.xy * P.xy * float2(0.5, -0.5) * tex_scale[11].w * saturate(zb0 - z) / z;
    int2 q = min(int2(saturate(uv + duv) * sz), int2(sz) - 1);
    float zb = rsx_ssr_z.Load(int3(q, 0));
    if (!(zb > z)) { q = q0; zb = zb0; }
    float through = max(zb - z, 0.0) / max(v.z, 0.05);  // length of the view ray in the water
    opacity = tex_scale[12].w > 0.0 ? 1.0 - exp(-through / tex_scale[12].w) : 1.0;
    behind = rsx_ssr_c.Load(int3(q, 0)).rgb;
    return true;
}
)";
        if (ssr_glass || ssr_late)
            src += fmt_text("static const float ssr_min_z = %s;\n", ssr_late ? "1.5" : "0.0") + R"(Texture2D<float> rsx_ssr_z : register(t15);
Texture2D<float4> rsx_ssr_c : register(t16);
void rsx_glass_ssr(float4 pos, out float3 hit, out float w, out float F)
{
    float4 P = tex_scale[14], Q = tex_scale[15];
    float2 sz = Q.zw;
    float2 uv = pos.xy / sz;
    float z = P.w / (pos.z - P.z);
    float3 p = float3(float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0) * z / P.xy, z);
    float3 n = cross(ddx(p), ddy(p));
    hit = float3(0.0, 0.0, 0.0);
    w = 0.0;
    F = 0.0;
    if (!(z > ssr_min_z) || dot(n, n) < 1e-20) return;  // (late opaque: not the first-person weapon)
    n = normalize(n);
    if (dot(n, p) > 0.0) n = -n;
    float3 v = normalize(p);
    float3 rd = reflect(v, n);
    F = 0.04 + 0.96 * pow(1.0 - saturate(dot(-v, n)), 5.0);
    float jitter = frac(52.9829189 * frac(dot(pos.xy, float2(0.06711056, 0.00583715))));
    float t0 = 0.0, t1 = 0.0;
    bool found = false;
    [loop] for (int k = 1; k <= 32; k++) {
        float s = (float(k) - jitter * 0.5) / 32.0;
        t1 = Q.y * s * s;
        float3 sp = p + rd * t1;
        if (sp.z <= 0.1) break;
        float2 su = float2(sp.x * P.x / sp.z * 0.5 + 0.5, 0.5 - sp.y * P.y / sp.z * 0.5);
        if (any(su < 0.0) || any(su > 1.0)) break;
        float dz = sp.z - rsx_ssr_z.Load(int3(int2(su * sz), 0));
        if (dz > 0.0 && dz < 0.15 + 0.04 * t1) { found = true; break; }
        t0 = t1;
    }
    if (!found) return;
    [unroll] for (int b = 0; b < 5; b++) {
        float tm = 0.5 * (t0 + t1);
        float3 sp = p + rd * tm;
        float2 su = saturate(float2(sp.x * P.x / sp.z * 0.5 + 0.5, 0.5 - sp.y * P.y / sp.z * 0.5));
        if (sp.z - rsx_ssr_z.Load(int3(min(int2(su * sz), int2(sz) - 1), 0)) > 0.0) t1 = tm; else t0 = tm;
    }
    float3 hp = p + rd * t1;
    float2 hu = saturate(float2(hp.x * P.x / hp.z * 0.5 + 0.5, 0.5 - hp.y * P.y / hp.z * 0.5));
    hit = rsx_ssr_c.Load(int3(min(int2(hu * sz), int2(sz) - 1), 0)).rgb;
    float2 e = min(hu, 1.0 - hu);
    w = Q.x * saturate(min(e.x, e.y) * 10.0) * saturate(1.0 - t1 / Q.y);
}
)";
        // RSX convolution filter: quincunx = the texel (1/2) and four neighbours (1/8 each) at
        // (+-1, 0) and (+-1, -1) texels, the 2x AA wide layout's own and adjacent corner samples;
        // gaussian = 3x3 [1 2 1; 2 4 2; 1 2 1] / 16.
        src += "float4 rsx_convolve(Texture2D<float4> t, SamplerState s, float2 uv, uint k)\n{\n"
               "    float w, h; t.GetDimensions(w, h); float2 d = float2(1.0 / w, 1.0 / h);\n"
               "    if (k == 2u) {\n"
               "        float4 r = 0.0;\n"
               "        [unroll] for (int y = -1; y <= 1; y++) [unroll] for (int x = -1; x <= 1; x++)\n"
               "            r += t.SampleLevel(s, uv + float2(x, y) * d, 0.0) * ((x == 0 ? 2.0 : 1.0) * (y == 0 ? 2.0 : 1.0) / 16.0);\n"
               "        return r;\n    }\n"
               "    return t.SampleLevel(s, uv, 0.0) * 0.5 + (t.SampleLevel(s, uv + float2(1.0, 0.0) * d, 0.0) + t.SampleLevel(s, uv + float2(-1.0, 0.0) * d, 0.0) +\n"
               "           t.SampleLevel(s, uv + float2(1.0, -1.0) * d, 0.0) + t.SampleLevel(s, uv + float2(-1.0, -1.0) * d, 0.0)) * 0.125;\n}\n";
        src += "float4 rsx_tex(uint unit, float4 c, float lod, uint mode)\n{\n";
        // RFOM_DEBUG_RAW contains 'z' (debugging): every texture fetch returns 1 (e.g. "far" depth)
        if (const char* e = std::getenv("RFOM_DEBUG_RAW"); e && std::strchr(e, 'z')) src += "    return float4(1.0, 1.0, 1.0, 1.0);\n";
        for (u32 u = 0; u < 16; u++) {
            if (!(units >> u & 1)) continue;
            if ((v.shadow >> u & 1) && rts_mode == 1)
                src += fmt_text("    if (unit == %uu) { g_rts_sum += float4(c.xyz, 1.0); return float4(1.0, 1.0, 1.0, 1.0); }\n", u);
            else if ((v.shadow >> u & 1) && rts_mode == 2)
                src += fmt_text("    if (unit == %uu) {\n        float2 rv = rsx_rtvis.Load(int3(int2(g_rts_pos), 0));\n"
                                "        return (rv.y > 0.5 ? rsx_t%u.SampleCmpLevelZero(rsx_s%u, c.xy * tex_scale[%u].xy, c.z) : rv.x).xxxx;\n    }\n",
                                u, u, u, u);
            else if ((v.shadow >> u & 1) && shadow_pcf)
                src += fmt_text("    if (unit == %uu) return rsx_pcf(rsx_t%u, rsx_s%u, c.xy * tex_scale[%u].xy, c.z).xxxx;\n", u, u, u, u);
            else if (v.shadow >> u & 1)  // depth comparison (shadow map): reference = r coordinate
                src += fmt_text("    if (unit == %uu) return rsx_t%u.SampleCmpLevelZero(rsx_s%u, c.xy * tex_scale[%u].xy, c.z).xxxx;\n", u, u, u, u);
            else if ((v.cube | v.volume) >> u & 1) {  // direction / 3D coordinates
                const bool glass = (v.glass & 1) && (v.cube >> u & 1);  // RFOM_GLASS_REFLECT
                // RFOM_SSR / RFOM_WATER: second run without it
                const bool ssr_cube = (ssr_twice || ssr_glass || ssr_late || water_v) && (v.cube >> u & 1);
                // Cube lookups mirrored in x: R3's sky cubes (level data) with the faces read y-first join seamlessly
                // either way round, and only the x-mirrored lookup gives the PS3's dark guns with soft highlights
                // (owner's footage, New York; unmirrored the guns' tops reflected the sky's brightest blobs as white
                // slabs). RFOM_CUBE_MIRROR="sx,sy,sz" scales the lookup per axis ("1,1,1": unmirrored).
                static const std::string cube_dir = [] {
                    float m[3] = {-1, 1, 1};
                    if (const char* e = std::getenv("RFOM_CUBE_MIRROR")) std::sscanf(e, "%f,%f,%f", &m[0], &m[1], &m[2]);
                    return m[0] == 1 && m[1] == 1 && m[2] == 1 ? std::string("c.xyz") : fmt_text("c.xyz * float3(%g, %g, %g)", m[0], m[1], m[2]);
                }();
                src += fmt_text("    if (unit == %uu) {\n%s        float3 uv = %s;\n"
                                "        float4 t = mode == 1u ? rsx_t%u.SampleLevel(rsx_s%u, uv, lod) : mode == 2u ? "
                                "rsx_t%u.SampleBias(rsx_s%u, uv, lod) : (aa_grad.x != 1.0 || aa_grad.y != 1.0) ? "
                                "rsx_t%u.SampleGrad(rsx_s%u, uv, ddx(uv) * aa_grad.x, ddy(uv) * aa_grad.y) : rsx_t%u.Sample(rsx_s%u, uv);\n"
                                "        t = rsx_remap(tex_remap[%u].x, tex_remap[%u].y, tex_remap[%u].z, t);\n"
                                "%s        return %s;\n    }\n",
                                u, ssr_cube ? "        if (g_nocube) return float4(0.0, 0.0, 0.0, 0.0);\n" : "",
                                (v.cube >> u & 1) ? cube_dir.c_str() : fmt_text("float3(c.xy * tex_scale[%u].xy, tex_scale[%u].z > 0.0 ? c.z * tex_scale[%u].z : c.z)", u, u, u).c_str(), u, u, u, u, u, u, u, u, u, u, u,
                                ssr_cube ? (water_v ? "        g_cubelast = t;\n        g_cubedir = uv;\n" : "        g_cubelast = t;\n") : "",
                                glass ? fmt_text("float4(t.rgb * %.6f, t.a)", glass_reflect).c_str() : "t");
            }
            else
                src += fmt_text("    if (unit == %uu) {\n%s        float2 uv = c.xy * tex_scale[%u].xy;\n"
                                "        if (tex_scale[%u].z > 0.0) uv.x = min(uv.x, tex_scale[%u].z);\n"
                                "        if (tex_scale[%u].w > 0.0) uv.y = min(uv.y, tex_scale[%u].w);\n"
                                "        float4 t = mode == 1u ? rsx_t%u.SampleLevel(rsx_s%u, uv, lod) : mode == 2u ? "
                                "rsx_t%u.SampleBias(rsx_s%u, uv, lod) : (aa_grad.x != 1.0 || aa_grad.y != 1.0) ? "
                                "rsx_t%u.SampleGrad(rsx_s%u, uv, ddx(uv) * aa_grad.x, ddy(uv) * aa_grad.y) : rsx_t%u.Sample(rsx_s%u, uv);\n"
                                "        if (tex_remap[%u].w != 0u && mode == 0u) t = rsx_convolve(rsx_t%u, rsx_s%u, uv, tex_remap[%u].w);\n"
                                "%s"
                                "        return %s;\n    }\n",
                                u, rtr_mode == 1 && u == rtr_ru ? "        g_rtr_c = c;\n        g_rtr_set = true;\n"
                                   : rtr_mode == 2 && u == rtr_ru ? fmt_text("        g_wabs = %.4f;\n", water_clarity_abs).c_str() : "",
                                u, u, u, u, u, u, u, u, u, u, u, u, u, u, u, u, u,
                                // RFOM_ALPHA_MIP: alpha-tested draws take their alpha from a sharper mip (the
                                // level the colour uses minus k x its level, so k = 1 means level 0 at any
                                // distance): thin alpha-tested detail keeps its shape instead of averaging
                                // below the threshold and popping (the wire basket at mip 1-1.5 at 4K; the
                                // earlier alpha x (1 + k x level) boost only made it noisier)
                                alpha_mip > 0 ? fmt_text("        if (alpha_test.w > 0.0 && mode == 0u) {\n"
                                                         "            float lv = max(0.0, rsx_t%u.CalculateLevelOfDetail(rsx_s%u, uv));\n"
                                                         "            t.a = rsx_t%u.SampleLevel(rsx_s%u, uv, max(0.0, lv - lv * alpha_test.w)).a;\n        }\n",
                                                         u, u, u, u).c_str()
                                              : "",
                                (rtr_mode == 2 && u == rtr_ru ? fmt_text("rsx_rtr_mix(rsx_remap(tex_remap[%u].x, tex_remap[%u].y, tex_remap[%u].z, t))", u, u, u)
                                 : rtr_mode == 2 && u + 1 == rtr_fresnel
                                     ? fmt_text("rsx_remap(tex_remap[%u].x, tex_remap[%u].y, tex_remap[%u].z, t) * (%.4f * saturate(g_wdepth / %.4f))", u, u, u, water_fresnel,
                                                std::max(water_shore, 1e-4f))
                                 : rtr_mode == 2 && u < 8 && (rtr_ripples >> u & 1)
                                     ? fmt_text(water_detail > 0.0f ? "rsx_wripple(rsx_remap(tex_remap[%u].x, tex_remap[%u].y, tex_remap[%u].z, rsx_bspline(rsx_t%u, rsx_s%u, uv)), uv)"
                                                                    : "rsx_remap(tex_remap[%u].x, tex_remap[%u].y, tex_remap[%u].z, rsx_bspline(rsx_t%u, rsx_s%u, uv))",
                                                u, u, u, u, u)
                                     : fmt_text("rsx_remap(tex_remap[%u].x, tex_remap[%u].y, tex_remap[%u].z, t)", u, u, u)).c_str());
        }
        src += "    return float4(0.0, 0.0, 0.0, 0.0);\n}\n";
        static const bool fp32_shading = [] { const char* e = std::getenv("RFOM_FP32_SHADING"); return e && *e == '1'; }();
        {
            std::string body = hlsl_fp(p, p.alias_reads > 0, fp32_shading);
            if (rtr_mode == 2 && water_clarity_abs != 1.0f)
                for (size_t at = 0; (at = body.find("exp2(s0.x).xxxx", at)) != std::string::npos; at += 8) body.replace(at, 4, "rsx_wex2");
            src += body;
        }
        src += "struct RsxOut {\n";
        for (u32 i = 0; i < v.outputs + (ssr_out ? 1u : 0u); i++) src += fmt_text("    float4 c%u : SV_Target%u;\n", i, i);
        if (v.depth_export) src += "    float depth : SV_Depth;\n";
        src += "};\n";
        src += "RsxOut main(RsxVertex i, bool front : SV_IsFrontFace)\n{\n"
               "    g_r0 = g_r1 = g_r2 = g_r3 = g_r4 = g_h0 = g_h4 = g_h6 = g_h8 = float4(0.0, 0.0, 0.0, 0.0);\n"
               "    float4 f[16];\n"
               "    f[0] = float4(i.pos.xy * wpos.xy + wpos.zw, i.pos.z, 1.0 / i.pos.w);  // RSX WPOS.w = 1/w; D3D's is w\n"
               "    f[1] = i.col0; f[2] = i.col1; f[3] = i.fog;\n"
               "    [unroll] for (uint t = 0u; t < 10u; t++) f[4u + t] = i.tex[t];\n"
               "    f[14] = front ? float4(1.0, 1.0, 1.0, 1.0) : float4(-1.0, -1.0, -1.0, -1.0);\n"
               "    f[15] = float4(0.0, 0.0, 0.0, 0.0);\n";
        if (ssr_glass || ssr_late) src += "    float3 ssr_hit;\n    float ssr_w, ssr_f;\n    rsx_glass_ssr(i.pos, ssr_hit, ssr_w, ssr_f);\n";
        if (rts_mode == 2) src += "    g_rts_pos = i.pos.xy;\n";
        if (rtr_mode == 2) src += "    g_rtr_pos = i.pos.xy;\n";
        src += "    rsx_fp(f);\n"
               "    RsxOut o;\n";
        // colour outputs 0-3: R0 R2 R3 R4 (32-bit exports) or H0 H4 H6 H8
        static const char* full[4] = {"g_r0", "g_r2", "g_r3", "g_r4"};
        static const char* half[4] = {"g_h0", "g_h4", "g_h6", "g_h8"};
        for (u32 k = 0; k < v.outputs; k++) src += fmt_text("    o.c%u = %s;\n", k, v.fp32_out ? full[k] : half[k]);
        // RFOM_SSR: the extra output = what the cube map added to colour output 0 (the program run
        // again with cube lookups returning 0), alpha = that contribution / the cube sample's
        // brightness (how strongly the material reflects); 0 for programs without a cube lookup.
        if (ssr_twice)
            src += fmt_text("    {\n        float4 with_cube = o.c0, cube = g_cubelast;\n"
                            "        g_r0 = g_r1 = g_r2 = g_r3 = g_r4 = g_h0 = g_h4 = g_h6 = g_h8 = float4(0.0, 0.0, 0.0, 0.0);\n"
                            "        g_nocube = true;\n        rsx_fp(f);\n"
                            "        float3 contrib = max(with_cube.rgb - %s.rgb, 0.0);\n"
                            "        float k = dot(contrib, 1.0 / 3.0) / max(dot(cube.rgb, 1.0 / 3.0), 1.0 / 64.0);\n"
                            "        o.c%u = float4(contrib, min(k, 4.0));\n    }\n",
                            v.fp32_out ? full[0] : half[0], v.outputs);
        else if (ssr_out)
            src += fmt_text("    o.c%u = float4(0.0, 0.0, 0.0, 0.0);\n", v.outputs);
        // RFOM_SSR glass (blended SRC_ALPHA / INV_SRC_ALPHA): without the cube the program gives the
        // pane's own colour / alpha a; the reflection R = F x hit is added as the blend allows:
        // alpha a' = a + F - aF (less light through), colour (rgb a + F hit) / a'. Faded in by the
        // march's confidence; misses keep the game's output (cube reflection).
        // The game's own glass reflection is the cube x 12-16 (panes clip white); a physically weighted
        // hit next to it showed as dark patches, so misses use the cube sample at the same Fresnel
        // weight (the whole pane is physical) unless RFOM_SSR_GLASS=game (misses keep the game's).
        static const bool glass_game = [] { const char* e = std::getenv("RFOM_SSR_GLASS"); return e && std::strcmp(e, "game") == 0; }();
        if (ssr_glass)
            src += fmt_text("    {\n        float4 with_cube = o.c0;\n        float3 cube = g_cubelast.rgb;\n"
                            "        g_r0 = g_r1 = g_r2 = g_r3 = g_r4 = g_h0 = g_h4 = g_h6 = g_h8 = float4(0.0, 0.0, 0.0, 0.0);\n"
                            "        g_nocube = true;\n        rsx_fp(f);\n"
                            "        float4 own = saturate(%s);\n"
                            "        float wr = saturate(ssr_w);\n"
                            "        float3 refl = %s;\n"
                            "        float a2 = own.a + ssr_f - own.a * ssr_f;\n"
                            "        float3 rgb2 = saturate((own.rgb * own.a + ssr_f * refl) / max(a2, 1e-4));\n"
                            "        o.c0 = %s;\n    }\n",
                            v.fp32_out ? full[0] : half[0], glass_game ? "ssr_hit" : "lerp(saturate(cube), ssr_hit, wr)",
                            glass_game ? "lerp(with_cube, float4(rgb2, a2), wr)" : "float4(rgb2, a2)");
        // late opaque: what the cube added (C) and the material's reflectivity k = C / cube give
        // colour + w x (k x hit - C), as the opaque pass does
        if (ssr_late)
            src += fmt_text("    {\n        float4 with_cube = o.c0;\n        float3 cube = g_cubelast.rgb;\n"
                            "        g_r0 = g_r1 = g_r2 = g_r3 = g_r4 = g_h0 = g_h4 = g_h6 = g_h8 = float4(0.0, 0.0, 0.0, 0.0);\n"
                            "        g_nocube = true;\n        rsx_fp(f);\n"
                            "        float3 contrib = max(with_cube.rgb - %s.rgb, 0.0);\n"
                            "        float k = min(4.0, dot(contrib, 1.0 / 3.0) / max(dot(cube, 1.0 / 3.0), 1.0 / 64.0));\n"
                            "        o.c0 = float4(with_cube.rgb + saturate(ssr_w) * %.4f * (k * ssr_hit - contrib), with_cube.a);\n    }\n",
                            v.fp32_out ? full[0] : half[0], ssr_mix);
        // RFOM_WATER: the cube's share (C, reflectivity k = C / cube) swapped for the hit as far as
        // the march trusts it (x strength tex_scale[15].x); the rest of the colour (the water body)
        // lets the refracted scene through where the water is shallow
        if (water_v)
            src += fmt_text("    {\n        float4 with_cube = o.c0;\n        float3 cube = g_cubelast.rgb;\n"
                            "        float3 whit, wbehind;\n        float ww, wop;\n"
                            "        bool wok = rsx_water(i.pos, whit, ww, wbehind, wop);\n"
                            "        g_r0 = g_r1 = g_r2 = g_r3 = g_r4 = g_h0 = g_h4 = g_h6 = g_h8 = float4(0.0, 0.0, 0.0, 0.0);\n"
                            "        g_nocube = true;\n        rsx_fp(f);\n"
                            "        float3 body = min(%s.rgb, with_cube.rgb);\n"
                            "        float3 contrib = with_cube.rgb - body;\n"
                            "        float k = min(4.0, dot(contrib, 1.0 / 3.0) / max(dot(cube, 1.0 / 3.0), 1.0 / 64.0));\n"
                            "        float3 refl = contrib + saturate(ww) * tex_scale[15].x * (k * whit - contrib);\n"
                            "        if (wok) o.c0 = float4(refl + lerp(wbehind, body, wop), with_cube.a);\n%s    }\n",
                            v.fp32_out ? full[0] : half[0],
                            // RFOM_WATER_DEBUG=1: red = see-through share, green = reflection hit weight, blue = k x 4
                            [] { const char* e = std::getenv("RFOM_WATER_DEBUG"); return e && *e == '1'; }()
                                ? "        o.c0 = float4(wok ? 1.0 - wop : 0.0, wok ? saturate(ww) : 0.0, saturate(k * 4.0), 1.0);\n"
                                : "");
        // RFOM_WEAPON_FLOOR (bit 5, see draw()): extra exposure for dark weapon pixels, fading out
        // toward the ceiling T: lum' = max(lum, lum x G / (1 + lum x G / T)), hue kept. Monotonic, so
        // the shading survives (lifting every dark pixel to one level made the weapon flat), and
        // pixels already brighter than the lift stay as the game draws them.
        if (v.glass & 32)
            src += fmt_text("    {  // RFOM_WEAPON_FLOOR\n        float lum = dot(o.c0.rgb, float3(0.2126, 0.7152, 0.0722));\n"
                            "        o.c0.rgb *= max(1.0, %.2f / (1.0 + lum * %.2f / %.5f));\n    }\n",
                            weapon_floor_gain(), weapon_floor_gain(), weapon_floor());
        // RFOM_SRGB_OUT (bit 6, see draw()): SET_SHADER_PACKER's sRGB output conversion, the RSX's
        // fragment epilogue: RGB of each colour output through the piecewise linear -> sRGB curve
        // before the surface's quantization and the blend (alpha unchanged; set only for half
        // exports into integer surfaces, RPCS3's rule)
        if (v.glass & 64)
            for (u32 k = 0; k < v.outputs; k++)
                src += fmt_text("    {  // RFOM_SRGB_OUT\n        float3 l = saturate(o.c%u.rgb);\n"
                                "        o.c%u.rgb = l <= 0.0031308 ? l * 12.92 : 1.055 * pow(l, 1.0 / 2.4) - 0.055;\n    }\n", k, k);
        // RFOM_HDR_SCENE (bit 7, see draw()): an 8-bit surface kept in FP16. The clamp to 0..1 the RSX does before the
        // blend stays for alpha and for negative values; light above white passes (NaN becomes 0).
        if (v.glass & 128)
            for (u32 k = 0; k < v.outputs; k++)
                src += fmt_text("    o.c%u = float4(min(max(o.c%u.rgb, 0.0), 8.0), saturate(o.c%u.a));  // RFOM_HDR_SCENE\n", k, k, k);
        // RFOM_HIGHLIGHT_FP="81e838176e1c82ad,..." (debugging): these fragment programs draw opaque
        // magenta. Hashes as rfom-rsx-replay --programs names them (fp_<FNV-1a 64 of the program bytes>).
        static const std::vector<u64> highlight = [] {
            std::vector<u64> h;
            if (const char* e = std::getenv("RFOM_HIGHLIGHT_FP"))
                for (const char* q = e; *q;) {
                    char* end;
                    if (u64 x = std::strtoull(q, &end, 16)) h.push_back(x);
                    q = *end ? end + 1 : end;
                }
            return h;
        }();
        if (!highlight.empty()) {
            u64 h = 1469598103934665603ull;
            for (u32 b = 0; b < info.size; b++) { h ^= info.bytes()[b]; h *= 1099511628211ull; }
            if (std::find(highlight.begin(), highlight.end(), h) != highlight.end()) {
                // RFOM_HIGHLIGHT_EXPR="<HLSL float4>" (debugging): output that instead of magenta, e.g.
                // "float4(o.c0.aaa, 1)" or "float4(g_r1.www, 1)" (registers after the program ran)
                if (const char* e = std::getenv("RFOM_HIGHLIGHT_EXPR")) src += fmt_text("    o.c0 = %s;  // RFOM_HIGHLIGHT_EXPR\n", e);
                else src += "    o.c0 = float4(1.0, 0.0, 1.0, 1.0);  // RFOM_HIGHLIGHT_FP\n";
                log(Log::Info, "renderer: highlighting fragment program fp_%016llx in magenta", (unsigned long long)h);
            }
        }
        // RFOM_RTREFLECT_DEBUG: the water shows the trace's output as it is
        if (rtr_mode == 2 && !rtr_notrace && std::getenv("RFOM_RTREFLECT_DEBUG"))
            src += fmt_text("    o.c0 = float4(rsx_rtr_at(int2(i.pos.xy / tex_scale[%u].zw)).rgb, 1.0);\n", rtr_fu2);
        if (v.depth_export) src += "    o.depth = g_r1.z;\n";
        src += "    uint af = uint(alpha_test.x);\n"
               "    if (af != 0u) {\n"
               "        float a = o.c0.a, r = alpha_test.y;\n"
               "        if (alpha_test.z != 0.0) a = round(saturate(a) * 255.0) / 255.0;\n"
               "        bool ok = af == 0x200u ? false : af == 0x201u ? a < r : af == 0x202u ? a == r : af == 0x203u ? a <= r :\n"
               "                  af == 0x204u ? a > r : af == 0x205u ? a != r : af == 0x206u ? a >= r : true;\n"
               "        if (!ok) discard;\n"
               "    }\n";
        if (rts_mode == 1) src += "    o.c0 = g_rts_sum.w > 0.0 ? float4(g_rts_sum.xyz / g_rts_sum.w, 1.0) : float4(0.0, 0.0, 0.0, 0.0);\n";
        // RFOM_RTREFLECT direction run: the look-up's coordinate is (u w, v w, w) of the program's
        // reflection vector mirrored below the horizon (R2's water projects it to sample its blurred
        // copy of the screen); as clip x / y / w (x = 2 u w - w, y = w - 2 v w) and view space (x / P00,
        // y / P11) it is reflected back about the water plane (its normal from the pixel's view
        // position's screen derivatives, facing the eye), then written (octahedral) with the draw's
        // stamp and the pixel's w
        if (rtr_mode == 1)
            src += fmt_text("    {\n        float4 S = tex_scale[%u];\n        float w = i.pos.w;\n"
                            "        float3 pv = float3(float2(i.pos.x * S.z * 2.0 - 1.0, 1.0 - i.pos.y * S.w * 2.0) * w / S.xy, w);\n"
                            "        float3 up = cross(ddx(pv), ddy(pv));\n"
                            "        o.c0 = float4(0.0, 0.0, tex_scale[%u].x, 0.0);\n"
                            "        if (g_rtr_set && g_rtr_c.w != 0.0 && dot(up, up) > 1e-30) {\n"
                            "            up = normalize(up);\n            if (dot(up, pv) > 0.0) up = -up;\n"
                            // (the camera rotation's column nearest the triangle's normal: the smooth plane)
                            "            float ps = tex_scale[%u].y;\n"
                            "            if (ps >= 0.0) {\n                uint pk = uint(ps);\n                float bd = 0.7;\n                float3 bu = up;\n"
                            "                [unroll] for (uint j = 0u; j < 3u; j++) {\n"
                            "                    float4 f = rsx_fc((pk >> (8u * j)) & 255u);\n"
                            "                    float3 cv = normalize(float3((2.0 * f.x - f.w) / S.x, (f.w - 2.0 * f.y) / S.y, f.w));\n"
                            "                    float d = dot(cv, up);\n"
                            "                    if (abs(d) > bd) { bd = abs(d); bu = d < 0.0 ? -cv : cv; }\n"
                            "                }\n                up = bu;\n            }\n"
                            "            float3 m = float3((2.0 * g_rtr_c.x - 1.0) * g_rtr_c.w / S.x, (1.0 - 2.0 * g_rtr_c.y) * g_rtr_c.w / S.y, g_rtr_c.w);\n"
                            "            float3 r = m - 2.0 * dot(m, up) * up;\n"
                            // the ripples' share (RFOM_RTREFLECT_RIPPLE) against the flat mirror's ray, and never
                            // into the water: R2's normals tilt far enough that grazing rays went under the
                            // surface and found the floor below it
                            "            float3 e = normalize(pv);\n"
                            "            float3 r0 = e - 2.0 * dot(e, up) * up;\n"
                            "            r = normalize(lerp(r0, normalize(r), %.4f));\n"
                            "            float ru = dot(r, up);\n"
                            "            if (ru < 0.03) r = normalize(r + (0.03 - ru) * up);\n"
                            "            float3 n = %s;\n            n /= abs(n.x) + abs(n.y) + abs(n.z);\n"
                            "            float2 oc = n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);\n"
                            "            o.c0 = float4(oc, o.c0.z, w);\n        }\n    }\n",
                            rtr_fu, rtr_fu2, rtr_fu2, rtr_ripple, [] {  // RFOM_RTREFLECT_DEBUG=4 / 5 (with the view of =2): the game's mirrored vector / the plane normal
                                const char* e = std::getenv("RFOM_RTREFLECT_DEBUG");
                                return e && *e == '4' ? "m" : e && *e == '5' ? "up" : "r";
                            }());
        src += "    return o;\n}\n";
        if (!load_cached_shader(src, "ps_5_1", code)) {
            auto j = std::make_unique<CompileJob>();
            j->kind = CompileJob::PS;
            j->key = key;
            j->src = std::move(src);
            j->profile = "ps_5_1";
            j->what = fmt_text("fragment program %016llx (%zu instructions%s)", (unsigned long long)key, p.insns.size(),
                               p.alias_reads ? ", aliased registers" : "");
            units_of[key] = units;
            tex_units = units;
            if (!submit(std::move(j))) { why = kCompiling; wait_kind[1]++; wait_new[1]++; return nullptr; }
            if (auto it = ps_cache.find(key); it != ps_cache.end()) return &it->second;
            why = "fragment program failed to compile";
            return nullptr;
        }
    }
    if (!err.empty()) {
        failed_shaders.insert(key);
        log(Log::Error, "renderer: fragment program %016llx: %s", (unsigned long long)key, err.c_str());
        why = "fragment program failed to compile";
        return nullptr;
    }
    units_of[key] = units;
    tex_units = units;
    return &(ps_cache[key] = std::move(code));
}

// A finished compile job's result into the caches (FIFO thread).
void Renderer::Impl::finish(CompileJob& j) {
    const char* mode = j.background ? " (background)" : "";
    if (j.kind == CompileJob::PSO) {
        if (j.warm) {  // built ahead for the driver's cache and the library: nothing draws with this object
            if (j.pso) j.pso->Release();
            else pack_warm_failed++;
            pack_warm_n[j.warm - 1]++;
            pack_warm_ms[j.warm - 1] += j.ms;
            return;
        }
        if (j.pso) psos[j.key] = j.pso;
        else failed_psos.insert(j.key);
        if (j.ms > 20) log(Log::Info, "renderer: pipeline state %016llx created in %.1f ms%s", (unsigned long long)j.key, j.ms, mode);
        if (!batch_compiles) event("pso_new", "\"key\":\"%016llx\",\"ms\":%.1f,\"ok\":%d", (unsigned long long)j.key, j.ms, j.pso ? 1 : 0);
        return;
    }
    if (!j.err.empty()) {
        failed_shaders.insert(j.key);
        log(Log::Error, "renderer: %s: %s", j.what.c_str(), j.err.c_str());
        return;
    }
    log(Log::Info, "renderer: %s compiled in %.1f ms%s", j.what.c_str(), j.ms, mode);
    (j.kind == CompileJob::VS ? vs_cache : ps_cache)[j.key] = std::move(j.code);
}
// --- textures ----------------------------------------------------------------------------------

// Texture formats (FORMAT bits 8-15 without LN / UN) as GPU formats: texel size or DXT block
// size, byte swapping of the big-endian data (unit size), and the channel layout the shader's
// remap expects (rsx_remap: 0 ARGB, 1 one channel everywhere, 2 two channels G8B8-style, 3 X16).
struct TexFormat {
    DXGI_FORMAT dxgi;
    u32 bpp, block, swap, layout;
    bool depth24;  // DEPTH24_D8 data: converted to a float depth
};
static bool tex_format(u32 f, TexFormat& t) {
    switch (f) {
    case 0x81: t = {DXGI_FORMAT_R8_UNORM, 1, 0, 0, 1, false}; return true;                 // B8
    case 0x82: t = {DXGI_FORMAT_B5G5R5A1_UNORM, 2, 0, 2, 0, false}; return true;           // A1R5G5B5
    case 0x83: t = {DXGI_FORMAT_B4G4R4A4_UNORM, 2, 0, 2, 0, false}; return true;           // A4R4G4B4
    case 0x84: t = {DXGI_FORMAT_B5G6R5_UNORM, 2, 0, 2, 0, false}; return true;             // R5G6B5
    // R5G5B5A1 (RRRRRGGG GGBBBBBA; Dead Space Extraction's first scene) and D1R5G5B5 (alpha reads 1): no such
    // D3D layout, so the texels are rewritten to A1R5G5B5 at upload (swap codes 97 / 98 below).
    case 0x97: t = {DXGI_FORMAT_B5G5R5A1_UNORM, 2, 0, 97, 0, false}; return true;          // R5G5B5A1
    case 0x9D: t = {DXGI_FORMAT_B5G5R5A1_UNORM, 2, 0, 98, 0, false}; return true;          // D1R5G5B5
    case 0x85: t = {DXGI_FORMAT_B8G8R8A8_UNORM, 4, 0, 4, 0, false}; return true;           // A8R8G8B8
    case 0x9E: t = {DXGI_FORMAT_B8G8R8X8_UNORM, 4, 0, 4, 0, false}; return true;           // D8R8G8B8 (R2's front end; alpha reads 1)
    case 0x86: t = {DXGI_FORMAT_BC1_UNORM, 0, 8, 0, 0, false}; return true;                // DXT1
    case 0x87: t = {DXGI_FORMAT_BC2_UNORM, 0, 16, 0, 0, false}; return true;               // DXT23
    case 0x88: t = {DXGI_FORMAT_BC3_UNORM, 0, 16, 0, 0, false}; return true;               // DXT45
    case 0x8B: t = {DXGI_FORMAT_R8G8_UNORM, 2, 0, 0, 2, false}; return true;               // G8B8
    case 0x90: case 0x91: t = {DXGI_FORMAT_R32_FLOAT, 4, 0, 4, 1, true}; return true;      // DEPTH24_D8 (data)
    case 0x92: case 0x93: t = {DXGI_FORMAT_R16_UNORM, 2, 0, 2, 1, false}; return true;     // DEPTH16 (data)
    case 0x94: t = {DXGI_FORMAT_R16_UNORM, 2, 0, 2, 3, false}; return true;                // X16
    case 0x95: t = {DXGI_FORMAT_R16G16_UNORM, 4, 0, 2, 2, false}; return true;             // Y16X16
    case 0x9A: t = {DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 0, 2, 0, false}; return true;       // W16Z16Y16X16 float
    case 0x9B: t = {DXGI_FORMAT_R32G32B32A32_FLOAT, 16, 0, 4, 0, false}; return true;      // W32Z32Y32X32 float
    case 0x9C: t = {DXGI_FORMAT_R32_FLOAT, 4, 0, 4, 1, false}; return true;                // X32 float
    case 0x9F: t = {DXGI_FORMAT_R16G16_FLOAT, 4, 0, 2, 2, false}; return true;             // Y16X16 float
    default: return false;
    }
}

Texture* Renderer::Impl::upload_texture(Core& c, u32 unit, std::string& why) {
    ft::Scope ft_scope(ft::Upload);
    const u32* r = c.st.regs;
    auto R = [&](u32 m) { return r[m / 4]; };
    u32 fmtw = R(TEXTURE_FORMAT + 0x20 * unit), offset = R(TEXTURE_OFFSET + 0x20 * unit), rect = R(TEXTURE_IMAGE_RECT + 0x20 * unit);
    u32 pitch = R(TEXTURE_CONTROL3 + 4 * unit) & 0xFFFFF;
    u32 loc = fmtw & 3, dim = (fmtw >> 4) & 0xF, format = (fmtw >> 8) & 0xFF, base_format = format & ~0x60u;
    u32 mips = std::max<u32>(1, fmtw >> 16), w = rect >> 16, h = rect & 0xFFFF;
    bool linear = format & 0x20;
    bool cube = fmtw & 4;
    u32 depth = dim == 3 ? std::max<u32>(1, R(TEXTURE_CONTROL3 + 4 * unit) >> 20) : 1;
    if (dim == 1) { dim = 2; h = 1; }  // 1-D (R2's foliage / lighting look-ups, 256x1): a one-row 2-D texture, v samples row 0
    if (dim != 2 && dim != 3) { why = "texture dimension " + std::to_string(dim); return nullptr; }
    if (cube && dim != 2) { why = "cube texture with dimension " + std::to_string(dim); return nullptr; }
    if (!w || !h) { why = "empty texture"; return nullptr; }
    TexFormat tf;
    if (!tex_format(base_format, tf)) {
        why = fmt_text("texture format %02X", base_format);
        return nullptr;
    }
    // Signed channels (TEXTURE_FILTER bits 28-31, A R G B): the texels are two's-complement
    // bytes. R2's water surface (scotia, capture 23278: draws 1309-1318) reads its 128x128 G8B8
    // ripple maps and 24x18x? G8B8 volumes signed; read as unsigned, every value just below zero
    // became ~1.0, so the smooth ripple field turned into the "noisy water". One- and two-channel
    // byte formats get the SNORM format (the GPU filters the signed values); the bits are part
    // of the cache key since the same bytes may be read unsigned elsewhere.
    const u32 signed_bits = R(TEXTURE_FILTER + 0x20 * unit) >> 28;
    if (signed_bits) {
        if (tf.dxgi == DXGI_FORMAT_R8_UNORM) tf.dxgi = DXGI_FORMAT_R8_SNORM;
        else if (tf.dxgi == DXGI_FORMAT_R8G8_UNORM) tf.dxgi = DXGI_FORMAT_R8G8_SNORM;
        else {
            static std::set<u32> warned;
            if (warned.insert(base_format).second) log(Log::Warn, "renderer: signed texture channels (%X) on format %02X not supported (read unsigned)", signed_bits, base_format);
        }
    }
    // RFOM_TEX_FORCE_LOCAL=1 (experiment): read "main memory" textures from local memory instead
    static const bool force_local = std::getenv("RFOM_TEX_FORCE_LOCAL") != nullptr;
    u32 address = loc_addr(c, loc == 2 && !force_local, offset);
    if (linear && !tf.block) mips = 1;
    u32 alloc_w = tf.block ? (w + 3) & ~3u : w, alloc_h = tf.block ? (h + 3) & ~3u : h;
    mips = std::min(mips, ilog2(std::max(std::max(alloc_w, alloc_h), depth)) + 1);
    u32 faces = cube ? 6 : 1;
    u64 key = fnv_of(address, fnv_of(fmtw, fnv_of(rect, fnv_of(pitch))));
    if (tf.dxgi == DXGI_FORMAT_R8_SNORM || tf.dxgi == DXGI_FORMAT_R8G8_SNORM) key = fnv_of(key, 0x5167EDu);
    // Small textures in main memory keyed by their bytes instead of their address (Killzone 2, 2026-11-10): the game
    // binds an 8x8 A8R8G8B8 texture on unit 14 for almost every object, each at a new address in a per-frame data
    // ring: ~130 new cache entries a frame (21,000 textures held 15 s into the level, each a resource creation, an
    // SRV and an upload; 24 % of the FIFO thread at 60 fps). By content, an object whose texels did not change
    // finds last frame's texture; entries nobody used for 20 frames return their resource to the pool
    // (evict_textures). Linear, one level, at most 1 KB. RFOM_TEX_SMALL_CONTENT=0: by address, as before.
    static const bool small_by_content = [] { const char* e = std::getenv("RFOM_TEX_SMALL_CONTENT"); return !(e && *e == '0'); }();
    bool by_content = false;
    if (small_by_content && loc == 2 && linear && !tf.block && !cube && depth == 1 && mips == 1 && pitch && pitch >= w * tf.bpp && pitch * h <= 1024 &&
        mem::is_committed(address) && mem::is_committed(address + pitch * h - 1)) {
        key = fnv_of(hash_words(mem::base() + address, (pitch * h) & ~3u), fnv_of(fmtw, fnv_of(rect, fnv_of(pitch, 0x5C07E47u))));
        by_content = true;
    }
    Texture& t = textures[key];
    t.last_used = frame;
    // Up to date: no page written since the upload (write watching), else once per frame.
    // (A named texture looks its texture-pack replacement up again when the packs changed.)
    t.by_content = by_content;
    if (by_content && t.t.res) { tex_content_hits++; return &t; }  // (the same bytes: nothing to upload)
    if (t.t.res && (write_gen && !fresh_textures ? !mem::written_since(t.address, t.bytes, t.generation) : t.uploaded == frame)) {
        if (!t.pack_name.empty() && t.pack_epoch != texpack::epoch()) resolve_replacement(t, w, h);
        return &t;
    }
    if (!t.t.res) {
        ft::Scope ft_create(ft::TexCreate);
        // RFOM_TEX_NEW_LOG=<lines>[:<from frame>] (Killzone 2, 2026-11-10: ~130 new cache entries a frame in the level):
        // each texture that enters the cache, with what keys it
        static const u32 new_log = [] { const char* e = std::getenv("RFOM_TEX_NEW_LOG"); return e ? u32(std::atoi(e)) : 0u; }();
        static const u64 new_from = [] { const char* e = std::getenv("RFOM_TEX_NEW_LOG"); const char* p = e ? std::strchr(e, ':') : nullptr; return p ? std::strtoull(p + 1, nullptr, 10) : 0ull; }();
        static u32 new_logged = 0;
        if (new_log && frame >= new_from && new_logged < new_log) {
            new_logged++;
            log(Log::Info, "renderer: new texture frame %llu unit %u: %08X (%s) format %02X %ux%u pitch %u mips %u%s, word %08X", (unsigned long long)frame, unit,
                address, loc == 2 ? "main" : "local", format, w, h, pitch, mips, cube ? " cube" : "", fmtw);
        }
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = depth > 1 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = alloc_w;
        d.Height = alloc_h;
        d.DepthOrArraySize = u16(depth > 1 ? depth : faces);
        d.MipLevels = u16(mips);
        d.Format = tf.dxgi;
        d.SampleDesc.Count = 1;
        if (!tex_pool_take(d, t.t)) {  // (a pooled resource keeps its state; the upload below moves it to COPY_DEST)
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&t.t.res)))) {
                textures.erase(key);
                why = "texture allocation failed";
                return nullptr;
            }
            t.t.state = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        t.width = alloc_w;
        t.height = alloc_h;
        t.mips = mips;
        t.format = tf.dxgi;
        t.layout = tf.layout;
        t.kind = cube ? 1 : depth > 1 ? 2 : 0;
        t.srv = alloc_srv();
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = tf.dxgi;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (cube) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; sd.TextureCube.MipLevels = mips; }
        else if (depth > 1) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; sd.Texture3D.MipLevels = mips; }
        else { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = mips; }
        dev->CreateShaderResourceView(t.t.res, &sd, cpu_srv(t.srv));
    }
    // upload every mip level
    D3D12_RESOURCE_DESC d = t.t.res->GetDesc();
    u32 subs = mips * faces;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fps[96];
    UINT rows[96];
    UINT64 row_sizes[96], total;
    dev->GetCopyableFootprints(&d, 0, subs, 0, fps, rows, row_sizes, &total);
    Upload u = upload(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    std::memset(u.cpu, 0, total);
    const u8* base = mem::base();
    u32 src = address;
    // cube maps: six faces, each a full mip chain starting on a 128-byte boundary
    for (u32 sub = 0; sub < subs; sub++) {
        u32 m = sub % mips;
        if (cube && m == 0 && sub) src = (src + 127) & ~127u;
        u32 mw = std::max<u32>(1, w >> m), mh = std::max<u32>(1, h >> m), md = std::max<u32>(1, depth >> m);
        u8* out = u.cpu + fps[sub].Offset;
        u32 out_pitch = fps[sub].Footprint.RowPitch;
        u32 out_slice = out_pitch * fps[sub].Footprint.Height;
        if (tf.block) {
            u32 bw = (mw + 3) / 4, bh = (mh + 3) / 4, src_pitch = (linear && pitch && m == 0) ? pitch : bw * tf.block;
            // Volume textures: a level holds all md slices (rows[sub] block rows each on the D3D side) in
            // NVIDIA's VTC layout: cells of 4x4 texels x up to 4 slices, each cell the DXT blocks of its
            // slices one after another; cells in x, then y, then groups of 4 slices. Only slice 0 was
            // copied (as if 2D), and the next level started one slice in: R3's molotov flames
            // (256x256x16 DXT5, 16 animation frames; new_york_approach, owner capture 126365/6 of run
            // sw_penn_prison_arena_24) sampled empty frames and garbage mips (a grid of red dots and a
            // patterned flame, owner 2026-11-01). RFOM_VTC=0: slices one after another (A/B).
            static const bool vtc = [] { const char* e = std::getenv("RFOM_VTC"); return !e || *e != '0'; }();
            const u32 out_bslice = out_pitch * rows[sub];
            if (!mem::is_committed(src) || !mem::is_committed(src + src_pitch * bh * md - 1)) { why = "texture outside memory"; return nullptr; }
            if (md == 1)
                for (u32 by = 0; by < bh; by++) std::memcpy(out + by * out_pitch, base + src + by * src_pitch, bw * tf.block);
            else
                for (u32 z = 0; z < md; z++) {
                    const u32 zg = z / 4, dz = vtc ? std::min(4u, md - zg * 4) : 1u, zz = vtc ? z % 4 : 0u;
                    const u32 cells = vtc ? zg * bh : z * bh;  // (block rows before this slice's group)
                    for (u32 by = 0; by < bh; by++)
                        for (u32 bx = 0; bx < bw; bx++)
                            std::memcpy(out + z * out_bslice + by * out_pitch + bx * tf.block,
                                        base + src + (((cells + by) * bw + bx) * dz + zz) * tf.block, tf.block);
                }
            // RFOM_DUMP_TEX (see below) for DXT1 / DXT3 / DXT5: level 0 decoded on the CPU
            static const std::pair<u32, std::string> dump_dxt = [] {
                std::pair<u32, std::string> d{0, {}};
                if (const char* e = std::getenv("RFOM_DUMP_TEX")) {
                    char* end;
                    d.first = u32(std::strtoul(e, &end, 16));
                    if (*end == ':') d.second = end + 1;
                }
                return d;
            }();
            if (m == 0 && offset == dump_dxt.first && !dump_dxt.second.empty()) {
                std::vector<u32> img(size_t(mw) * mh, 0xFF000000u);
                const bool dxt1 = tf.block == 8;
                // RFOM_DUMP_TEX_SWAP=2|4|8: decode with the block's 16- / 32- / 64-bit words byte-swapped (experiments)
                static const u32 swap = std::getenv("RFOM_DUMP_TEX_SWAP") ? u32(std::atoi(std::getenv("RFOM_DUMP_TEX_SWAP"))) : 0;
                // RFOM_DUMP_TEX_PITCH=<bytes>: decode with that block-row pitch (experiments)
                static const u32 dpitch = std::getenv("RFOM_DUMP_TEX_PITCH") ? u32(std::atoi(std::getenv("RFOM_DUMP_TEX_PITCH"))) : 0;
                const u32 dec_pitch = dpitch ? dpitch : src_pitch;
                // RFOM_DUMP_TEX_OFFSET=<bytes>: decode from that many bytes past the texture start (experiments)
                static const u32 doff = std::getenv("RFOM_DUMP_TEX_OFFSET") ? u32(std::strtoul(std::getenv("RFOM_DUMP_TEX_OFFSET"), nullptr, 0)) : 0;
                src += doff;
                log(Log::Info, "RFOM_DUMP_TEX: %ux%u blocks %ux%u block %u pitch %u (register pitch %u, linear %d, mips %u)", mw, mh, bw, bh, tf.block, dec_pitch, pitch, int(linear), mips);
                for (u32 by = 0; by < bh; by++)
                    for (u32 bx = 0; bx < bw; bx++) {
                        u8 tmp[16];
                        const u8* raw = base + src + by * dec_pitch + bx * tf.block;
                        if (swap == 200 || swap == 201) {  // planar: all 8-byte alpha blocks, then all colour blocks (201: the other way)
                            const u32 i = by * bw + bx, plane = bw * bh * 8;
                            const u8* a = base + src + (swap == 200 ? 0 : plane) + 8 * i;
                            const u8* cb = base + src + (swap == 200 ? plane : 0) + 8 * i;
                            std::memcpy(tmp, a, 8);
                            std::memcpy(tmp + 8, cb, 8);
                        } else
                        for (u32 k = 0; k < tf.block; k++)
                            tmp[k] = swap == 100 ? raw[(k + 8) % 16] : swap ? raw[(k / swap) * swap + (swap - 1 - k % swap)] : raw[k];
                        const u8* blk = tmp;
                        const u8* col = dxt1 ? blk : blk + 8;
                        u32 c0 = col[0] | col[1] << 8, c1 = col[2] | col[3] << 8, bits = col[4] | col[5] << 8 | col[6] << 16 | u32(col[7]) << 24;
                        auto expand = [](u32 c) { return u32((c >> 11) * 255 / 31) << 16 | u32(((c >> 5) & 63) * 255 / 63) << 8 | u32((c & 31) * 255 / 31); };
                        u32 pal[4] = {expand(c0), expand(c1), 0, 0};
                        auto mix = [](u32 a, u32 b, u32 wa, u32 wb) {
                            u32 r = 0;
                            for (u32 s = 0; s < 24; s += 8) r |= (((a >> s & 255) * wa + (b >> s & 255) * wb) / (wa + wb)) << s;
                            return r;
                        };
                        if (dxt1 && c0 <= c1) { pal[2] = mix(pal[0], pal[1], 1, 1); pal[3] = 0; }
                        else { pal[2] = mix(pal[0], pal[1], 2, 1); pal[3] = mix(pal[0], pal[1], 1, 2); }
                        u32 a0 = blk[0], a1 = blk[1];
                        u64 abits = 0;
                        for (u32 k = 0; k < 6; k++) abits |= u64(blk[2 + k]) << (8 * k);
                        for (u32 py = 0; py < 4; py++)
                            for (u32 px = 0; px < 4; px++) {
                                u32 x = bx * 4 + px, y = by * 4 + py;
                                if (x >= mw || y >= mh) continue;
                                u32 i = py * 4 + px, sel = (bits >> (2 * i)) & 3;
                                u32 a = 255;
                                if (tf.block == 16 && tf.dxgi == DXGI_FORMAT_BC3_UNORM) {
                                    u32 ai = u32(abits >> (3 * i)) & 7;
                                    a = ai == 0 ? a0 : ai == 1 ? a1 : a0 > a1 ? ((8 - ai) * a0 + (ai - 1) * a1) / 7
                                                                             : ai == 6 ? 0 : ai == 7 ? 255 : ((6 - ai) * a0 + (ai - 1) * a1) / 5;
                                } else if (tf.block == 16) {
                                    u32 ab = (blk[i / 2] >> (4 * (i & 1))) & 15;
                                    a = ab * 17;
                                }
                                img[size_t(y) * mw + x] = a << 24 | (pal[sel] & 0xFFFFFF);
                            }
                    }
                src -= doff;
                write_png(fmt_text("%s_f%u.png", dump_dxt.second.c_str(), sub / mips), img, mw, mh);
                // alpha as grey next to it
                for (u32& v : img) { u32 a = v >> 24; v = 0xFF000000u | a << 16 | a << 8 | a; }
                write_png(fmt_text("%s_f%u_alpha.png", dump_dxt.second.c_str(), sub / mips), img, mw, mh);
            }
            src += src_pitch * bh * md;
            continue;
        }
        // RFOM_TEX_LINEAR_AT=<hex offset> (debugging): decode that texture as linear even if swizzled
        static const u32 force_linear_at = [] { const char* e = std::getenv("RFOM_TEX_LINEAR_AT"); return e && *e ? u32(std::strtoul(e, nullptr, 16)) : ~0u; }();
        if (RFOM_UNLIKELY(offset == force_linear_at)) linear = true;
        u32 bpp = tf.bpp, src_pitch = linear ? (pitch ? pitch : mw * bpp) : mw * bpp;
        u32 slice = linear ? src_pitch * mh : mw * mh * bpp;
        u32 bytes = linear ? slice * (md - 1) + src_pitch * (mh - 1) + mw * bpp : mw * mh * md * bpp;
        if (!mem::is_committed(src) || !mem::is_committed(src + bytes - 1)) { why = "texture outside memory"; return nullptr; }
        u32 lw = ilog2(mw), lh = ilog2(mh), ld = ilog2(md);
        // Swizzled cube faces interleave y into the lowest bit (2D textures: x). R3's sky-light cube
        // (8x8 FP16, New York) joins all 144 edge texels to the neighbouring faces exactly that way
        // and none with x first; read x first, every face was transposed and reflections sampled the
        // wrong directions (the weapon blown out in bright, blocky patches). RFOM_CUBE_YX=0: old order.
        static const bool cube_yx = [] { const char* e = std::getenv("RFOM_CUBE_YX"); return !(e && *e == '0'); }();
        const bool yx = cube && cube_yx && !linear;
        for (u32 z = 0; z < md; z++)
        for (u32 y = 0; y < mh; y++) {
            u8* o = out + z * out_slice + y * out_pitch;
            for (u32 x = 0; x < mw; x++, o += bpp) {
                const u8* in = base + src + (linear ? z * slice + y * src_pitch + x * bpp
                                             : (yx ? swizzle_offset3(y, x, z, lh, lw, ld) : swizzle_offset3(x, y, z, lw, lh, ld)) * bpp);
                if (tf.depth24) {
                    float depth = float(read_be32(in) >> 8) / 16777215.0f;
                    std::memcpy(o, &depth, 4);
                } else if (tf.swap == 4) {
                    for (u32 k = 0; k < bpp; k += 4) { u32 v = read_be32(in + k); std::memcpy(o + k, &v, 4); }
                } else if (tf.swap == 97) {  // R5G5B5A1 -> A1R5G5B5
                    const u16 v = read_be16(in), a = u16((v >> 1) | ((v & 1) << 15));
                    std::memcpy(o, &a, 2);
                } else if (tf.swap == 98) {  // D1R5G5B5 -> A1R5G5B5 with alpha 1
                    const u16 a = u16(read_be16(in) | 0x8000);
                    std::memcpy(o, &a, 2);
                } else if (tf.swap == 2) {
                    for (u32 k = 0; k < bpp; k += 2) { o[k] = in[k + 1]; o[k + 1] = in[k]; }
                } else {
                    std::memcpy(o, in, bpp);
                }
            }
        }
        src += bytes;
        // RFOM_DUMP_TEX="<hex offset>:<path prefix>" (debugging): level 0 of each face / slice of the
        // texture at that TEXTURE_OFFSET (as the replay listing prints it, local or main memory) as
        // <prefix>_f<n>.png (uncompressed 16- and 32-bit formats). Game data: gamedata/ only.
        static const std::pair<u32, std::string> dump_tex = [] {
            std::pair<u32, std::string> d{0, {}};
            if (const char* e = std::getenv("RFOM_DUMP_TEX")) {
                char* end;
                d.first = u32(std::strtoul(e, &end, 16));
                if (*end == ':') d.second = end + 1;
            }
            return d;
        }();
        if (m == 0 && offset == dump_tex.first && !dump_tex.second.empty() && (bpp == 2 || bpp == 4 || (bpp == 8 && tf.dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT))) {
            std::vector<u32> img(size_t(mw) * mh);
            auto half = [](u16 h) {  // to float, then clamped to 8 bits
                const u32 s = h >> 15, e = (h >> 10) & 31, f = h & 1023;
                float v = e == 0 ? std::ldexp(float(f), -24) : e == 31 ? 65504.0f : std::ldexp(float(f | 1024), int(e) - 25);
                v = s ? -v : v;
                return u32(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
            };
            for (u32 y = 0; y < mh; y++)
                for (u32 x = 0; x < mw; x++) {
                    const u8* q = out + y * out_pitch + x * bpp;
                    u32 v;
                    if (bpp == 8) {
                        u16 c[4];
                        std::memcpy(c, q, 8);
                        v = half(c[0]) << 16 | half(c[1]) << 8 | half(c[2]);  // R G B (as the GPU reads them)
                    } else if (bpp == 4) std::memcpy(&v, q, 4);
                    else {
                        u32 p565 = u32(q[0]) | u32(q[1]) << 8;
                        v = 0xFF000000u | ((p565 >> 11) * 255 / 31) << 16 | (((p565 >> 5) & 63) * 255 / 63) << 8 | (p565 & 31) * 255 / 31;
                    }
                    img[size_t(y) * mw + x] = v | 0xFF000000u;
                }
            write_png(fmt_text("%s_f%u.png", dump_tex.second.c_str(), sub / mips), img, mw, mh);
        }
    }
    // Texture packs (RFOM_TEX_DUMP / RFOM_TEX_PACK / button prompts): name by level 0, dump, replace.
    // (3D block-compressed textures: their slices are not laid out per slice here, left out.)
    if (texpack::active() && !t.pack_dynamic && texpack::supported(base_format) && !(depth > 1 && tf.block)) {
        texpack::Level0 l0;
        l0.format = base_format;
        l0.width = w;
        l0.height = h;
        l0.depth = depth;
        l0.faces = faces;
        l0.mips = mips;
        l0.data = u.cpu + fps[0].Offset;
        l0.row_pitch = fps[0].Footprint.RowPitch;
        l0.slice_pitch = cube ? u32(fps[mips].Offset - fps[0].Offset) : fps[0].Footprint.RowPitch * fps[0].Footprint.Height;
        l0.address = address;
        // (no pack file of this shape and nothing dumped: not hashed — texpack::may_match)
        const bool named = texpack::may_match(l0);
        std::string name = named ? texpack::name(l0) : std::string();
        // new content on every upload a frame or two apart: a movie / CPU-drawn texture, no pack name
        if (named && name != t.pack_name) t.pack_streak = !t.pack_name.empty() && frame - t.pack_frame <= 2 ? t.pack_streak + 1 : 0;
        t.pack_frame = frame;
        if (!named) {
            if (t.rep_id) set_replacement(t, nullptr, w, h);
            t.pack_name.clear();
        } else if (t.pack_streak >= 3) {
            t.pack_dynamic = true;
            t.pack_name.clear();
            set_replacement(t, nullptr, w, h);
            static u32 noted = 0;
            if (noted++ < 8)
                log(Log::Info, "texpack: the %ux%u texture at %08X changes every frame (movie / CPU-drawn): not dumped or replaced", w, h, address);
        } else {
            if (texpack::dumping()) texpack::dump(name, l0, frame);
            texpack::keep_original(name, l0);
            t.pack_name = std::move(name);
            resolve_replacement(t, w, h);
        }
    } else if (t.rep_id) {
        set_replacement(t, nullptr, w, h);
    }
    barrier(t.t, D3D12_RESOURCE_STATE_COPY_DEST);
    for (u32 sub = 0; sub < subs; sub++) {
        D3D12_TEXTURE_COPY_LOCATION dst{t.t.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        dst.SubresourceIndex = (sub % mips) + (sub / mips) * mips;  // face-major, like D3D's mip + slice * mips
        D3D12_TEXTURE_COPY_LOCATION from{u.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        from.PlacedFootprint = fps[sub];
        from.PlacedFootprint.Offset += u.offset;
        list->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
    }
    // RFOM_TEX_UPLOAD_LOG=<lines> (debugging, frame pacing 2026-11-03): each upload of a texture
    // that was uploaded before, with whether its bytes changed since (a hash of the guest bytes)
    static const u32 upload_log = [] { const char* e = std::getenv("RFOM_TEX_UPLOAD_LOG"); return e ? u32(std::atoi(e)) : 0u; }();
    if (upload_log) {
        static std::unordered_map<u64, u64> last_hash;
        static u32 logged = 0;
        const u64 hv = hash_words(base + address, size_t(src - address) & ~size_t(3));
        auto [it, first] = last_hash.try_emplace(key, hv);
        if (!first && logged < upload_log) {
            logged++;
            log(Log::Info, "tex upload: frame %llu %08X %ux%u fmt %02X mips %u faces %u depth %u %u bytes %s (last upload frame %llu)",
                (unsigned long long)frame, address, w, h, base_format, mips, faces, depth, src - address, it->second == hv ? "SAME" : "changed",
                (unsigned long long)t.uploaded);
        }
        it->second = hv;
    }
    t.uploaded = frame;
    t.address = address;
    t.bytes = src - address;
    t.generation = write_gen;
    textures_uploaded++;
    return &t;
}

// The texture's replacement from a texture pack (nullptr: none, the original is sampled).
void Renderer::Impl::set_replacement(Texture& t, std::shared_ptr<const texpack::Image> img, u32 w, u32 h) {
    auto drop = [&] {
        retire(t.rep.res);
        rep_bytes_total -= t.rep_bytes;
        t.rep = {};
        if (t.rep_srv) srv_free.push_back(t.rep_srv);
        t.rep_srv = 0;
        t.rep_id = t.rep_file = t.rep_bytes = 0;
    };
    if (!img) {
        if (t.rep_id || t.rep.res) drop();
        return;
    }
    if (img->id == t.rep_id) return;
    const u32 mips = img->mips, faces = img->faces;
    if (!t.rep.res || t.rep_w != img->width || t.rep_h != img->height || t.rep_dxgi != img->dxgi || t.rep_mips != mips || t.rep_faces != faces) {
        drop();
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = img->width;
        d.Height = img->height;
        d.DepthOrArraySize = u16(faces);
        d.MipLevels = u16(mips);
        d.Format = DXGI_FORMAT(img->dxgi);
        d.SampleDesc.Count = 1;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&t.rep.res)))) {
            t.rep = {};
            static u32 noted = 0;
            if (noted++ < 8) log(Log::Warn, "texpack: cannot create a %ux%u replacement (DXGI format %u)", img->width, img->height, img->dxgi);
            return;
        }
        t.rep.state = D3D12_RESOURCE_STATE_COPY_DEST;
        t.rep_w = img->width;
        t.rep_h = img->height;
        t.rep_dxgi = img->dxgi;
        t.rep_mips = mips;
        t.rep_faces = faces;
        t.rep_bytes = dev->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
        rep_bytes_total += t.rep_bytes;
        t.rep_srv = alloc_srv();
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = d.Format;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (faces == 6) { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; sd.TextureCube.MipLevels = mips; }
        else { sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = mips; }
        dev->CreateShaderResourceView(t.rep.res, &sd, cpu_srv(t.rep_srv));
    }
    t.rep_id = img->id;
    t.rep_used = frame;
    // a replacement k times the original's size: original level n = replacement level n + log2 k
    t.rep_lod = 0.5f * (std::log2(float(img->width) / float(w)) + std::log2(float(img->height) / float(h)));
    D3D12_RESOURCE_DESC d = t.rep.res->GetDesc();
    const u32 subs = mips * faces;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fps(subs);
    std::vector<UINT> rows(subs);
    std::vector<UINT64> row_sizes(subs);
    UINT64 total;
    dev->GetCopyableFootprints(&d, 0, subs, 0, fps.data(), rows.data(), row_sizes.data(), &total);
    Upload u = upload(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    barrier(t.rep, D3D12_RESOURCE_STATE_COPY_DEST);
    for (u32 sub = 0; sub < subs; sub++) {
        const u32 f = sub / mips, m = sub % mips, rb = img->row_bytes(m);
        const u8* in = img->sub(f, m);
        for (u32 y = 0; y < img->rows(m); y++)
            std::memcpy(u.cpu + fps[sub].Offset + size_t(y) * fps[sub].Footprint.RowPitch, in + size_t(y) * rb, rb);
        D3D12_TEXTURE_COPY_LOCATION dst{t.rep.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        dst.SubresourceIndex = sub;  // face-major: mip + face * mips
        D3D12_TEXTURE_COPY_LOCATION from{u.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        from.PlacedFootprint = fps[sub];
        from.PlacedFootprint.Offset += u.offset;
        list->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
    }
}

// The named texture's replacement after an upload or a pack change (texpack::epoch): the file
// that replaces the name now; while a new file version loads, the old one stays on the GPU.
void Renderer::Impl::resolve_replacement(Texture& t, u32 w, u32 h) {
    t.pack_epoch = texpack::epoch();
    const u64 file = texpack::file_of(t.pack_name);
    if (!file) { set_replacement(t, nullptr, w, h); return; }
    if (file == t.rep_file && t.rep_id) return;
    auto img = texpack::find(t.pack_name);
    if (!img) return;  // loading (asked again at the next epoch), or unreadable (logged)
    if ((img->faces == 6) != (t.kind == 1)) {
        static u32 noted = 0;
        if (noted++ < 8) log(Log::Warn, "texpack: %s: a %s needs a %s replacement, ignored", t.pack_name.c_str(), t.kind == 1 ? "cube map" : "2D texture",
                             t.kind == 1 ? "cube" : "2D");
        t.rep_file = 0;
        return;
    }
    set_replacement(t, img, w, h);
    if (t.rep_id == img->id) t.rep_file = file;
}

// RFOM_TEX_PACK_MB: above the cap, replacements not drawn in the last two frames leave VRAM least
// recently used first (down to 90 % of the cap); such a texture loads its replacement again when
// it is drawn next (the original meanwhile).
void Renderer::Impl::evict_replacements() {
    const u64 cap = texpack::gpu_cap_bytes();
    if (rep_bytes_total <= cap) return;
    std::vector<Texture*> old;
    for (auto& [k, t] : textures)
        if (t.rep_id && t.rep_used + 2 < frame) old.push_back(&t);
    std::sort(old.begin(), old.end(), [](const Texture* a, const Texture* b) { return a->rep_used < b->rep_used; });
    u64 n = 0;
    for (Texture* t : old) {
        if (rep_bytes_total <= cap / 10 * 9) break;
        set_replacement(*t, nullptr, 0, 0);
        t->pack_epoch = ~0u;  // looked up again at its next use
        n++;
    }
    rep_evictions += n;
    if (n) log(Log::Info, "texpack: %llu replacement(s) left VRAM (%llu MB held, cap %llu MB; %llu so far)", (unsigned long long)n,
               (unsigned long long)(rep_bytes_total >> 20), (unsigned long long)(cap >> 20), (unsigned long long)rep_evictions);
}
// Textures not bound for RFOM_TEX_KEEP_FRAMES (default 1800 = 60 s at 30 fps) leave the cache
// (resource retired, SRV slot freed; their replacement with it); the pass also drops the least
// recently used ones while more than 50 000 are held, since the CPU SRV heap has 65 536 slots
// (owner's live run 101: 3 250 surface resources + ~13 000 textures after 11 minutes of play
// -> "out of CPU SRV descriptors" with the old 16 384; live run 104 then evicted 48 000 textures
// in 30 minutes at a 12 000 cap). A texture that comes back is uploaded again from memory.
void Renderer::Impl::evict_textures() {
    static const u64 keep = [] { const char* e = std::getenv("RFOM_TEX_KEEP_FRAMES"); return e && *e ? std::strtoull(e, nullptr, 10) : 1800ull; }();
    constexpr size_t kMaxHeld = 50000;
    if (frame % 10 != 0) return;
    std::vector<std::pair<u64, u64>> old;  // (last_used, key)
    for (auto& [k, t] : textures)
        if (t.last_used + (t.by_content ? 20 : keep) < frame) old.push_back({t.last_used, k});
    if (textures.size() - old.size() > kMaxHeld) {
        std::vector<std::pair<u64, u64>> all;
        for (auto& [k, t] : textures) all.push_back({t.last_used, k});
        std::sort(all.begin(), all.end());
        old.assign(all.begin(), all.begin() + (textures.size() - kMaxHeld));
    }
    for (auto& [used, k] : old) {
        auto it = textures.find(k);
        if (it == textures.end() || it->second.last_used + 2 >= frame) continue;
        Texture& t = it->second;
        if (t.rep.res || t.rep_id) set_replacement(t, nullptr, 0, 0);
        if (t.t.res) tex_pool_put(t.t);
        if (t.srv) srv_free.push_back(t.srv);
        textures.erase(it);
        textures_evicted++;
    }
}
static D3D12_COMPARISON_FUNC compare_func(u32 f);

static D3D12_TEXTURE_ADDRESS_MODE address_mode(u32 m) {
    switch (m) {
    case 1: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    case 2: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    case 4: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    case 6: case 7: case 8: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    default: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;  // 3 clamp to edge, 5 clamp
    }
}

bool Renderer::Impl::bind_texture(Core& c, u32 unit, const Targets& tg, bool shadow, u32& srv, float scale[4], u32& layout,
                                  D3D12_SAMPLER_DESC& sd, std::string& why) {
    bound_surface = 0;
    const u32* r = c.st.regs;
    auto R = [&](u32 m) { return r[m / 4]; };
    u32 ctl0 = R(TEXTURE_CONTROL0 + 0x20 * unit);
    sd = {};
    sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.MaxLOD = D3D12_FLOAT32_MAX;
    scale[0] = scale[1] = 1.0f;
    scale[2] = scale[3] = 0.0f;
    srv = 0;
    layout = 0;
    if (!(ctl0 >> 31)) return true;  // disabled: reads 0
    // RFOM_TEX_KILL=<unit mask, hex>[:<first draw>-<last draw>] (debugging): those units read 0
    static u32 tex_kill = 0;
    static u64 kill_a = 0, kill_b = ~0ull;
    static const bool kill_init = [] {
        if (const char* e = std::getenv("RFOM_TEX_KILL")) {
            char* end;
            tex_kill = u32(std::strtoul(e, &end, 16));
            if (*end == ':') std::sscanf(end + 1, "%llu-%llu", &kill_a, &kill_b);
        }
        return true;
    }();
    (void)kill_init;
    if (RFOM_UNLIKELY(tex_kill >> unit & 1) && frame_draws >= kill_a && frame_draws <= kill_b) return true;
    u32 fmtw = R(TEXTURE_FORMAT + 0x20 * unit), rect = R(TEXTURE_IMAGE_RECT + 0x20 * unit);
    u32 loc = fmtw & 3, format = (fmtw >> 8) & 0xFF, base_format = format & ~0x60u;
    u32 w = rect >> 16, h = rect & 0xFFFF;
    bool un = format & 0x40;
    bool depth_format = base_format >= 0x90 && base_format <= 0x93;
    static const bool force_local = std::getenv("RFOM_TEX_FORCE_LOCAL") != nullptr;
    u32 address = loc_addr(c, loc == 2 && !force_local, R(TEXTURE_OFFSET + 0x20 * unit));
    u32 alloc_w, alloc_h;
    float rep_lod = -1.0f;  // >= 0: a texture-pack replacement with this many extra levels
    bool snorm = false;     // uploaded with signed channels (R8 / R8G8 SNORM)
    u32 srv_mips = 1;       // mip levels the bound view has (render surfaces and copies: 1)
    // A surface the renderer drew at this address is sampled directly (render to texture,
    // shadow maps, the AA resolve).
    Surface* surf = nullptr;
    DepthCopy* zcopy = nullptr;
    u32 zcopy_layout = 0;  // the sampling layout of a converted copy (0: colour; 2: two 16-bit channels)
    bool flat = !(fmtw & 4) && ((fmtw >> 4) & 0xF) == 2;
    // An A8R8G8B8 read of a Z24S8 buffer that was bound after the colour surface at its address
    // reads the depth (depth_as_color below): R2's resolved depth 0x01640000 got a 1280x640 colour
    // surface after the pause menu (owner run 116), which then shadowed the depth for fog / DoF.
    bool depth_newer = false;
    if (flat && base_format == 0x85)
        if (auto d = depth_at.find(address), cl = color_at.find(address); d != depth_at.end() && cl != color_at.end() && d->second->format == 2 &&
                                                                             d->second->bound_seq > cl->second->bound_seq)
            depth_newer = true;
    if (depth_newer) {
        static std::set<u32> noted;
        if (noted.insert(address).second)
            log(Log::Info, "renderer: texture %08X (format 85, %ux%u) reads the depth surface there, bound after the %ux%u colour surface (frame %llu, draw %llu)",
                address, w, h, color_at[address]->width, color_at[address]->height, (unsigned long long)frame, (unsigned long long)frame_draws);
    }
    // An X16 read (format 0x94, one raw 16-bit channel) of a Z16 depth buffer reads its depth values: Killzone 2's
    // depth of field linearises the 4x AA 320x180 depth (0x02D30000, sampled as a 640x360 X16 texture) for the SPU
    // jobs; the lookup took only depth formats to depth surfaces and the read got guest memory (no depth there). Found
    // while chasing the owner's "everything is blurry" (kz2_visible01, 2026-11-10); it did not remove that blur
    // (kz2_boot28 / 31 look the same). A D16 surface sampled as R16_UNORM is the
    // RSX's X16 texel / 65535. Only when the depth surface is the newest one bound at that address.
    bool x16_depth = false;
    if (flat && base_format == 0x94)
        if (auto d = depth_at.find(address); d != depth_at.end() && d->second->format == 1) {
            auto cl = color_at.find(address);
            x16_depth = cl == color_at.end() || d->second->bound_seq > cl->second->bound_seq;
        }
    if (x16_depth) {
        static std::set<u32> noted;
        if (noted.insert(address).second)
            log(Log::Info, "renderer: texture %08X (X16, %ux%u) reads the Z16 depth surface there (frame %llu, draw %llu)", address, w, h,
                (unsigned long long)frame, (unsigned long long)frame_draws);
        depth_format = true;  // (sampled as the depth surface below; no shadow comparison: that is decided for real depth formats only)
    }
    if (!flat || depth_newer) {
    } else if (depth_format) {
        if (auto it = depth_at.find(address); it != depth_at.end()) surf = it->second;
    } else if (auto it = color_at.find(address); it != color_at.end()) {
        TexFormat tf;
        bool known = tex_format(base_format, tf);
        DXGI_FORMAT sf = it->second->rsx_dxgi();
        bool rgb8 = sf == DXGI_FORMAT_B8G8R8A8_UNORM && (base_format == 0x85 || base_format == 0x84 || base_format == 0x82 || base_format == 0x83);
        if (known && (rgb8 || tf.dxgi == sf)) {
            surf = it->second;
            // Several views of one buffer (R2: the 2x AA scene, 2560x704, and its resolved 1280x704
            // view share 0x880000): the texture names the view by its size. The most recently
            // bound one is not always it: a draw that samples the 2560-wide G-buffer after a pass
            // bound the 1280 view got the 1280 view — the previous frame's final image, since the
            // resolve has not run yet (live ghosting of the previous frame and horizontal banding;
            // a single-frame replay hid it because that view starts black there).
            // Only a width mismatch means another view (the AA case); a texture that is a sub-rect of
            // the surface (the bloom history 0x033F3100: 160x88 read of the 160x96 target) keeps it,
            // and the other view must have been used in the last frames: an old surface of the
            // texture's exact size would hand the game a long-stale image (live ghosting around
            // bright lights / the flashlight / heat haze, gone with RFOM_FRESH=surfaces).
            // A surface that contains the texture and was written after the exact-size view stays:
            // R2's pause menu blits the scene into 0x880000 (a 2560-wide surface from the pitch)
            // and then reads 1280x704 there — the exact-size 1280x704 view was drawn earlier in
            // that frame and is stale (the yellow pause backdrop, play run 3, capture 10041).
            if (surf->width * surf->aa_x != w && w && h)
                for (const auto& [k, sp] : color_views_at(address)) {
                    Surface& s = *sp;
                    if (&s != surf && s.address == address && s.width * s.aa_x == w && s.height == h && s.rsx_dxgi() == sf && s.last_target + 2 >= frame &&
                        !(surf->width * surf->aa_x >= w && surf->height >= h && surf->pitch == s.pitch && surf->bound_seq > s.bound_seq)) { surf = &s; break; }
                }
        } else if (known && (base_format == 0x95 || (base_format == 0x9F && y16f_on())) && sf == DXGI_FORMAT_B8G8R8A8_UNORM) {
            // the same bytes read as Y16_X16 (R2's downsampled depth for soft particles / DoF) or as Y16_X16_FLOAT
            // (Killzone 2's normals target; RFOM_Y16F_SURFACE=0: from guest memory, as before 2026-11-10)
            bool bound = false;
            for (Surface* s : tg.color) bound |= s == it->second;
            if (bound) { why = "sampling a bound render target as Y16X16"; return false; }
            it->second->last_used = frame;
            zcopy = color_as_y16x16(*it->second, why, base_format == 0x9F);
            if (!zcopy) return false;
            if (base_format == 0x9F) {
                static std::set<u32> noted;
                if (noted.insert(address).second)
                    log(Log::Info, "renderer: texture %08X (Y16_X16_FLOAT, %ux%u) reads the A8R8G8B8 surface there through a converted copy", address, w, h);
            }
            zcopy_layout = 2;
        } else if (known) {
            // The newest surface here has another format, but an older one at this address has the
            // texture's: that one is meant. R2 draws a 288x160 A8R8G8B8 buffer at the address of its
            // 1280x704 B8 shadow mask (0x01D24D80); a material pass reading the mask after it got the
            // guest memory — never what the GPU rendered here — candidate for the sunlight dropping
            // in and out live after a while (owner runs 110-114; single-frame replays have no such
            // buffer yet).
            const bool rgb8_tex = base_format == 0x85 || base_format == 0x84 || base_format == 0x82 || base_format == 0x83;
            Surface* best = nullptr;
            for (const auto& [k, sp] : color_views_at(address)) {
                Surface& s = *sp;
                if (s.address == address && (s.rsx_dxgi() == tf.dxgi || (rgb8_tex && s.rsx_dxgi() == DXGI_FORMAT_B8G8R8A8_UNORM)) && s.width >= w && s.height >= h &&
                    (!best || s.last_target > best->last_target))
                    best = &s;
            }
            static std::set<std::tuple<u32, u32, u32>> noted;
            if (best) {
                surf = best;
                if (noted.insert({address, base_format, 1u}).second)
                    log(Log::Info, "renderer: texture %08X (format %02X, %ux%u) reads the %ux%u surface there, not the newer %ux%u one in another format",
                        address, base_format, w, h, best->width, best->height, it->second->width, it->second->height);
            } else if (noted.insert({address, base_format, 0u}).second) {
                // (diagnostics: a read of guest memory where the GPU drew something else)
                std::string have;
                for (auto& [k, s] : color_surfaces)
                    if (s.address == address) have += fmt_text(" %ux%u/%u (used %llu frames ago)", s.width, s.height, s.format, (unsigned long long)(frame - s.last_used));
                log(Log::Warn, "renderer: texture %08X (format %02X, %ux%u) read from guest memory; surfaces there:%s", address, base_format, w, h, have.c_str());
            }
        }
    }    // A colour surface whose guest memory the game has since rewritten (texture data loaded or
    // DMAed where a render target used to be) is stale: guest memory never holds what the GPU drew,
    // so a substantial write there means the memory holds something else now. Surfaces at addresses
    // the game never draws into again are not dropped (only replaced ones are), and after enough
    // play the texture lookups found such old targets in place of new textures: missing sunlight,
    // invisible light cones and muzzle flares and a black world while sprinting, all at once
    // (owner runs 110-115; 202 colour surfaces held, a single-frame replay has none of them).
    // Writes in the frame the surface was drawn do not count (the RSX emulation's own copies).
    if (surf && !depth_format && write_gen && !fresh_textures) {
        const u32 bytes = surf->pitch * surf->height, pages = std::max(1u, (bytes + 4095) / 4096);
        // (the answer only changes when the writes are polled (once per flip) or the surface is
        // drawn again: kept per surface — a 2304x640 target is 1 600 pages, checked at every bind:
        // ~5 % of the renderer's CPU time in capture 105915)
        static const bool page_check = std::getenv("RFOM_SMALL_SURFACE_PAGES") != nullptr;  // old page-only check (A/B)
        if (surf->ow_gen != write_gen || surf->ow_mem != surf->mem_gen) {
            u32 n = 0;
            for (u32 p = 0; p < pages; p++)
                if (mem::written_since(surf->address + p * 4096, 1, surf->mem_gen + 1)) n++;
            // (small surfaces: only a change of their own bytes counts, see kSmallSurface)
            if (n && surf->mem_hash && !page_check && surface_mem_hash(*surf) == surf->mem_hash) n = 0;
            surf->ow_gen = write_gen;
            surf->ow_mem = surf->mem_gen;
            surf->ow_pages = n;
        }
        const u32 written = surf->ow_pages;
        if (written * 4 >= pages) {
            static std::set<std::pair<u32, u32>> noted;
            if (noted.insert({address, base_format}).second)
                log(Log::Info, "renderer: the %ux%u surface at %08X was overwritten in guest memory (%u of %u pages) since it was drawn (frame %llu, now %llu): texture (format %02X, %ux%u) read from memory%s",
                    surf->width, surf->height, surf->address, written, pages, (unsigned long long)surf->last_target, (unsigned long long)frame, base_format, w, h,
                    [&] {
                        auto wr = wb_written.find(surf->address);
                        return wr != wb_written.end() && wr->second == surface_mem_hash(*surf) ? " (it holds a write-back)" : "";
                    }());
            if (auto it = color_at.find(surf->address); it != color_at.end() && it->second == surf) color_at.erase(it);
            surf = nullptr;
        }
    }
    if (surf) surf->last_used = frame;  // sampled counts as used (drop_replaced ages shadow maps out)
    // (diagnostics, live-only faults after the game's resolution switches: a texture reading a
    // surface of another size than its own, once per address / sizes)
    if (surf && !depth_format && w && h && (surf->width * surf->aa_x != w || surf->height != h) && surf->width * surf->aa_x != 2 * w) {
        static std::set<std::tuple<u32, u32, u32, u32, u32>> noted;
        if (noted.insert({address, w, h, surf->width, surf->height}).second)
            log(Log::Info, "renderer: texture %08X (format %02X, %ux%u) reads a %ux%u surface (draw %llu)", address, base_format, w, h, surf->width, surf->height,
                (unsigned long long)frame_draws);
    }
    // A8R8G8B8 read of a Z24S8 depth surface (soft particles decode the scene depth from it)
    static const bool no_depth_copy = std::getenv("RFOM_NO_DEPTH_COPY") != nullptr;  // debugging: old behaviour
    if (flat && !surf && base_format == 0x85 && !no_depth_copy)
        if (auto it = depth_at.find(address); it != depth_at.end() && it->second->format == 2) {
            // The bound depth surface, with depth writes on (Dead Space Extraction's soft effects in levels:
            // a few draws a second were skipped, 2026-11-12). The draw reads the copy taken now, i.e. the depth
            // as it was before this draw: what the RSX's texture cache mostly returns for such a loop. Each
            // such draw costs one conversion (the copy is stale again after it).
            // RFOM_DEPTH_FEEDBACK_SKIP=1: skip these draws as before (A/B).
            static const bool feedback_skip = std::getenv("RFOM_DEPTH_FEEDBACK_SKIP") != nullptr;
            if (it->second == tg.depth && (R(DEPTH_MASK) & 1)) {
                if (feedback_skip) { why = "sampling the bound depth surface while writing it"; return false; }
                static bool noted = false;
                if (!noted && (noted = true))
                    log(Log::Info, "renderer: a draw samples the bound depth surface %08X while writing it: it reads a copy taken before the draw", address);
            }
            zcopy = depth_as_color(*it->second, why);
            if (!zcopy) return false;
        }
    // RFOM_MSAA: the game reads its 2x2 AA surface as a texture of twice the logical size (Heavenly Sword's
    // LogLuv decode, 2560x1440 at 1280x720 pixels: each lookup between four samples). The resolved surface
    // holds that average at the logical size: the texture is taken as that size.
    if (surf && surf->msaa && w == 2 * surf->width && h == 2 * surf->height) w = surf->width, h = surf->height;
    if (surf && surf->msaa && surf->depth) {
        static bool noted_ms_depth = false;
        if (!noted_ms_depth && (noted_ms_depth = true))
            log(Log::Warn, "renderer: RFOM_MSAA: multisampled depth surface %08X sampled (not resolved: reads a stale single-sample copy)", surf->address);
    }
    bound_surface = zcopy ? 2 : surf ? 1 : 0;  // (texture gamma: decoded for render surfaces only under RFOM_SRGB_OUT)
    if (zcopy) {
        barrier(zcopy->t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        srv = zcopy->srv;
        alloc_w = zcopy->width * zcopy->aa_x;
        alloc_h = zcopy->height;
        layout = zcopy_layout;
    } else if (surf) {
        bool bound = false;
        for (Surface* s : tg.color) bound |= s == surf;
        if (surf == tg.depth) {
            // The bound depth buffer read as a depth texture with depth writes off: R2's distance
            // blur (capture 54194, draw 296: depth test on, mask 0, unit 1 = 0x01640000 as
            // DEPTH24_D8, with the scene, its 640x352 copy and a 64x32 blur) — skipped before, so
            // far areas stayed sharp in replays and switched between sharp and blurred live (8-29
            // skips per 150 frames in owner runs 117 / 118). The draw reads a copy taken now; while
            // the draw writes depth it stays skipped (a feedback loop).
            // RFOM_NO_BOUND_DEPTH_COPY=1: skip such draws as before (A/B)
            static const bool no_zcopy = std::getenv("RFOM_NO_BOUND_DEPTH_COPY") != nullptr;
            if ((R(DEPTH_MASK) & 1) || !surf->depth || no_zcopy) { why = "sampling the bound depth surface"; return false; }
            PostAaCopy* cp = copy_surface(*surf);
            if (!cp) { why = "copy of the bound depth surface failed"; return false; }
            srv = cp->srv;
        } else if (bound) {
            // R2 resolves its 2x AA scene in place: the buffer is bound as a 1280-wide non-AA
            // target while the draw samples the same address as the 2560-wide AA image (frame 2036,
            // draw 3851). The texture's size tells the two apart: another surface at this address
            // with the texture's dimensions is the one meant (it is not the bound one).
            for (const auto& [k, sp] : color_views_at(address)) {
                Surface& s = *sp;
                if (&s == surf || s.address != address || s.width * s.aa_x != w || s.height != h || s.last_target + 2 < frame) continue;
                bool b = false;
                for (Surface* t : tg.color) b |= t == &s;
                if (b) continue;
                surf = &s;
                bound = false;
                break;
            }
        }
        if (surf == tg.depth) {
            // (the copy above)
        } else if (bound) {
            // A true in-place pass (tone mapping, the composite: a 1280x704 read of the 1280x704
            // target): sample a copy taken now (copy_surface leaves the surface bound).
            // RFOM_NO_BOUND_RT_COPY=1 skips such draws instead (the behaviour before 2026-10-26).
            static const bool no_copy = std::getenv("RFOM_NO_BOUND_RT_COPY") != nullptr;
            if (no_copy) { why = "sampling a bound render target"; return false; }
            PostAaCopy* cp = copy_surface(*surf);
            if (!cp) { why = "copy of a bound render target failed"; return false; }
            srv = cp->srv;
        } else {
            barrier(surf->t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            srv = surf->srv;
        }
        // the backing texture in logical pixels (shadow maps: rounded up to a size class)
        alloc_w = surf->alloc_w / surf->scale * surf->aa_x;
        alloc_h = surf->alloc_h / surf->scale;
        layout = surf->depth || surf->dxgi == DXGI_FORMAT_R8_UNORM || surf->dxgi == DXGI_FORMAT_R32_FLOAT ? 1 : 0;
    } else {
        if (shadow) { why = "shadow texture without a depth surface"; return false; }
        Texture* t = upload_texture(c, unit, why);
        if (!t) return false;
        // (RFOM_RTSHADOW: compute reads them too, the cut-out casters' alpha)
        const D3D12_RESOURCE_STATES read = rtshadow ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                                    : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (t->rep_id) {  // texture pack: coordinates are the original's, normalised by its size
            barrier(t->rep, read);
            srv = t->rep_srv;
            alloc_w = w;
            alloc_h = h;
            layout = t->layout;  // one- / two-channel originals read red (and green) of the replacement
            rep_lod = t->rep_lod;
            t->rep_used = frame;
        } else {
            barrier(t->t, read);
            srv = t->srv;
            alloc_w = t->width;
            alloc_h = t->height;
            layout = t->layout;
            snorm = t->format == DXGI_FORMAT_R8_SNORM || t->format == DXGI_FORMAT_R8G8_SNORM;
            srv_mips = std::max(1u, t->mips);
        }
    }
    scale[0] = un ? 1.0f / float(alloc_w) : float(w) / float(alloc_w);
    scale[1] = un ? 1.0f / float(alloc_h) : float(h) / float(alloc_h);
    // An unnormalized 3-D texture takes its r coordinate in texels (slices) too: R2's water
    // (capture 23278, draws 1309-1318) reads a 24x18x512 G8B8 atlas of wave tiles, the slice per
    // grid cell from small B8 index maps (floor(index x 255 + 0.5) - 0.5 = the slice's centre).
    // Taken as a normalized r, every slice past the first read the border or memory far past the
    // atlas, different in each water patch: the zigzag seams along the patches' triangle edges.
    // (The volume path reads scale[2] as the r scale; surfaces, which use z / w as clamp limits,
    // are never volumes.)
    if (un && !surf && !zcopy && ((fmtw >> 4) & 0xF) == 3)
        scale[2] = 1.0f / float(std::max<u32>(1, R(TEXTURE_CONTROL3 + 4 * unit) >> 20));
    // sampler
    u32 filter = R(TEXTURE_FILTER + 0x20 * unit), addr = R(TEXTURE_ADDRESS + 0x20 * unit);
    // A render surface sampled as a smaller texture (the bloom's 320x180 texture on its 320x192
    // surface): with clamp addressing the RSX clamps at the texture's edge, so lookups must not
    // reach the surface's rows / columns beyond it (they hold whatever memory had; at 4K the finer
    // pixels' taps reached them and the bloom blur spread that into stripes over the bottom of
    // the screen). zw = the highest coordinate, at the last texel's centre (0 = no limit).
    if ((surf || zcopy) && !shadow) {
        const float n = surf ? float(surf->scale) : 1.0f;
        auto clamped = [](u32 m) { return m == 3 || m == 5 || m == 0; };
        if (w < alloc_w && clamped(addr & 0xF)) scale[2] = (float(w) - 0.5f / n) / float(alloc_w);
        if (h < alloc_h && clamped((addr >> 8) & 0xF)) scale[3] = (float(h) - 0.5f / n) / float(alloc_h);
    }
    u32 minf = (filter >> 16) & 7, magf = (filter >> 24) & 7;
    bool min_lin = minf == 2 || minf == 4 || minf == 6 || minf == 7, mag_lin = magf != 1;
    bool mip_lin = minf == 5 || minf == 6;
    bool no_mip = minf == 1 || minf == 2 || minf == 7;
    // A larger replacement has its own mips: a linear minification uses them (else the original's
    // level 0 drawn from a 4x texture would alias) and the LOD range extends by the extra levels.
    const bool rep_no_mip = rep_lod != -1.0f && no_mip;
    if (rep_no_mip && min_lin) mip_lin = true, no_mip = false;
    u32 aniso = (ctl0 >> 4) & 7;
    auto lin = [](bool l) { return l ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT; };
    if (shadow) {
        const bool l = shadow_pcf;  // RFOM_SHADOW_PCF: always bilinear comparisons
        sd.Filter = D3D12_ENCODE_BASIC_FILTER(lin(min_lin || l), lin(mag_lin || l), D3D12_FILTER_TYPE_POINT, D3D12_FILTER_REDUCTION_TYPE_COMPARISON);
        // The RSX compares texel FUNC reference; D3D compares reference FUNC texel, so the ordered
        // functions swap (the game's GEQUAL = "stored depth >= point depth" = lit). Verified on
        // the level 1 character shadows: unswapped, nearly every lookup failed (striped ground).
        static const u32 swapped[8] = {0, 4, 2, 6, 1, 5, 3, 7};
        u32 zfunc = (addr >> 28) & 7;
        // RFOM_SHADOW_FUNC=<0-7> (debugging): force the comparison (RSX ZFUNC numbering)
        static const char* force_func = std::getenv("RFOM_SHADOW_FUNC");  // (getenv per texture cost ~20% of the FIFO thread)
        if (force_func) zfunc = u32(std::atoi(force_func)) & 7;
        sd.ComparisonFunc = compare_func(0x200 + swapped[zfunc]);
    } else if (aniso && min_lin) {
        sd.Filter = D3D12_FILTER_ANISOTROPIC;
        static const u32 levels[8] = {1, 2, 4, 6, 8, 10, 12, 16};
        sd.MaxAnisotropy = std::max(levels[aniso], force_aniso);
    } else if (force_aniso && min_lin && mag_lin && !no_mip && !surf && !zcopy) {
        sd.Filter = D3D12_FILTER_ANISOTROPIC;  // RFOM_ANISO: mipmapped, linearly filtered textures
        sd.MaxAnisotropy = force_aniso;
    } else {
        sd.Filter = D3D12_ENCODE_BASIC_FILTER(lin(min_lin), lin(mag_lin), lin(mip_lin), D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    }
    sd.AddressU = address_mode(addr & 0xF);
    sd.AddressV = address_mode((addr >> 8) & 0xF);
    sd.AddressW = address_mode((addr >> 16) & 0xF);
    s32 bias = s32(filter << 19) >> 19;  // signed 1.4.8
    sd.MipLODBias = float(bias) / 256.0f;
    sd.MinLOD = float((ctl0 >> 19) & 0xFFF) / 256.0f;
    sd.MaxLOD = no_mip ? sd.MinLOD : float((ctl0 >> 7) & 0xFFF) / 256.0f;
    if (rep_lod != -1.0f) sd.MaxLOD = std::max(sd.MinLOD, (rep_no_mip ? sd.MinLOD : sd.MaxLOD) + rep_lod);
    u32 bc = R(TEXTURE_BORDER_COLOR + 0x20 * unit);
    sd.BorderColor[0] = float((bc >> 16) & 0xFF) / 255.0f;
    sd.BorderColor[1] = float((bc >> 8) & 0xFF) / 255.0f;
    sd.BorderColor[2] = float(bc & 0xFF) / 255.0f;
    sd.BorderColor[3] = float(bc >> 24) / 255.0f;
    // Signed textures (uploaded SNORM, see upload_texture): the game gives the border as unsigned
    // bytes around 0x80 = zero. R2's water wave-tile atlas (above) uses border addressing with
    // 0x80808080 for its empty cells; read as +0.5 every empty cell tilted the surface normals
    // (bright / dark blocks, and with the old r coordinate whole patches: the zigzag seams).
    if (snorm)
        for (float& b : sd.BorderColor) b = std::max(-1.0f, (b * 255.0f - 128.0f) / 127.0f);
    // RFOM_SHADOW_BORDER=<depth> (debugging): border depth for comparison lookups
    static const char* force_border = std::getenv("RFOM_SHADOW_BORDER");
    if (force_border && shadow) sd.BorderColor[0] = float(std::atof(force_border));
    // Fields that cannot change the result are normalised, so textures share sampler states:
    // a maximum LOD at or past the view's last level is no limit, and the border colour only
    // matters with border addressing. The game's per-texture values (its mip counts) made nearly
    // every sampler unique, and the frames of heavy scenes overflowed the sampler heap (draw()).
    if (rep_lod == -1.0f && sd.MaxLOD >= float(srv_mips - 1) && sd.MinLOD <= sd.MaxLOD) sd.MaxLOD = D3D12_FLOAT32_MAX;
    if (sd.AddressU != D3D12_TEXTURE_ADDRESS_MODE_BORDER && sd.AddressV != D3D12_TEXTURE_ADDRESS_MODE_BORDER &&
        sd.AddressW != D3D12_TEXTURE_ADDRESS_MODE_BORDER)
        for (float& b : sd.BorderColor) b = 0.0f;
    return true;
}
// --- blend / depth state ------------------------------------------------------------------------

static D3D12_BLEND blend_factor(u32 f, bool alpha) {
    switch (f) {
    case 0: return D3D12_BLEND_ZERO;
    case 1: return D3D12_BLEND_ONE;
    case 0x300: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
    case 0x301: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
    case 0x302: return D3D12_BLEND_SRC_ALPHA;
    case 0x303: return D3D12_BLEND_INV_SRC_ALPHA;
    case 0x304: return D3D12_BLEND_DEST_ALPHA;
    case 0x305: return D3D12_BLEND_INV_DEST_ALPHA;
    case 0x306: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
    case 0x307: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
    case 0x308: return D3D12_BLEND_SRC_ALPHA_SAT;
    case 0x8001: case 0x8003: return D3D12_BLEND_BLEND_FACTOR;
    case 0x8002: case 0x8004: return D3D12_BLEND_INV_BLEND_FACTOR;
    default: return D3D12_BLEND_ONE;
    }
}
static D3D12_BLEND_OP blend_op(u32 e) {
    switch (e) {
    case 0x8007: return D3D12_BLEND_OP_MIN;
    case 0x8008: return D3D12_BLEND_OP_MAX;
    case 0x800A: return D3D12_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D12_BLEND_OP_REV_SUBTRACT;
    default: return D3D12_BLEND_OP_ADD;
    }
}
static D3D12_STENCIL_OP stencil_op(u32 op) {
    switch (op) {
    case 0: return D3D12_STENCIL_OP_ZERO;
    case 0x1E01: return D3D12_STENCIL_OP_REPLACE;
    case 0x1E02: return D3D12_STENCIL_OP_INCR_SAT;
    case 0x1E03: return D3D12_STENCIL_OP_DECR_SAT;
    case 0x150A: return D3D12_STENCIL_OP_INVERT;
    case 0x8507: return D3D12_STENCIL_OP_INCR;
    case 0x8508: return D3D12_STENCIL_OP_DECR;
    default: return D3D12_STENCIL_OP_KEEP;  // 0x1E00
    }
}

static D3D12_COMPARISON_FUNC compare_func(u32 f) {
    switch (f) {
    case 0x200: return D3D12_COMPARISON_FUNC_NEVER;
    case 0x201: return D3D12_COMPARISON_FUNC_LESS;
    case 0x202: return D3D12_COMPARISON_FUNC_EQUAL;
    case 0x203: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
    case 0x204: return D3D12_COMPARISON_FUNC_GREATER;
    case 0x205: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
    case 0x206: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    default: return D3D12_COMPARISON_FUNC_ALWAYS;
    }
}

// --- primitives -------------------------------------------------------------------------------

// Converts one run of RSX vertices into list primitives; returns the list topology class.
// The output grows once per run and is written directly: an insert per primitive (the generic range-insert path)
// was half of the FIFO thread in Heavenly Sword's kingbattle (~4,000 strip / quad draws a frame, kp run 2026-11-04).
static D3D12_PRIMITIVE_TOPOLOGY_TYPE convert(u32 prim, const std::vector<u32>& v, std::vector<u32>& out) {
    const size_t n = v.size(), at = out.size();
    const u32* s = v.data();
    auto grow = [&](size_t k) { out.resize(at + k); return out.data() + at; };
    switch (prim) {
    case 1: std::copy(s, s + n, grow(n)); return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    case 2: std::copy(s, s + n / 2 * 2, grow(n / 2 * 2)); return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    case 3: case 4: {
        if (n < 2) return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
        const bool loop = prim == 3 && n > 2;
        u32* o = grow(2 * (n - 1 + loop));
        for (size_t i = 0; i + 1 < n; i++, o += 2) o[0] = s[i], o[1] = s[i + 1];
        if (loop) o[0] = s[n - 1], o[1] = s[0];
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    }
    case 5: std::copy(s, s + n / 3 * 3, grow(n / 3 * 3)); break;
    case 6: {
        if (n < 3) break;
        u32* o = grow(3 * (n - 2));
        for (size_t i = 0; i + 2 < n; i++, o += 3) {
            o[0] = s[i + (i & 1)];
            o[1] = s[i + 1 - (i & 1)];
            o[2] = s[i + 2];
        }
        break;
    }
    case 7: case 10: {
        if (n < 3) break;
        u32* o = grow(3 * (n - 2));
        for (size_t i = 1; i + 1 < n; i++, o += 3) o[0] = s[0], o[1] = s[i], o[2] = s[i + 1];
        break;
    }
    case 8: {
        u32* o = grow(n / 4 * 6);
        for (size_t i = 0; i + 3 < n; i += 4, o += 6)
            o[0] = s[i], o[1] = s[i + 1], o[2] = s[i + 2], o[3] = s[i], o[4] = s[i + 2], o[5] = s[i + 3];
        break;
    }
    case 9: {
        if (n < 4) break;
        u32* o = grow((n - 2) / 2 * 6);
        for (size_t i = 0; i + 3 < n; i += 2, o += 6)
            o[0] = s[i], o[1] = s[i + 1], o[2] = s[i + 3], o[3] = s[i], o[4] = s[i + 3], o[5] = s[i + 2];
        break;
    }
    default: break;
    }
    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
}

// --- draws ---------------------------------------------------------------------------------------

// Scissor in physical render target pixels: the surface clip, the RSX viewport rectangle and
// the scissor (window coordinates = memory rows, whatever the SHADER_WINDOW origin), times the AA scale.
D3D12_RECT Renderer::Impl::scissor(Core& c, const Targets& t, bool use_viewport) {
    const u32* r = c.st.regs;
    auto R = [&](u32 m) { return r[m / 4]; };
    D3D12_RECT sc{0, 0, LONG(t.width), LONG(t.height)};
    auto clamp_rect = [&](u32 hr, u32 vr) {
        LONG x = LONG(hr & 0xFFFF), w = LONG(hr >> 16), y = LONG(vr & 0xFFFF), h = LONG(vr >> 16);
        sc.left = std::max(sc.left, x);
        sc.top = std::max(sc.top, y);
        sc.right = std::min(sc.right, x + w);
        sc.bottom = std::min(sc.bottom, y + h);
    };
    clamp_rect(R(SCISSOR_H), R(SCISSOR_V));
    if (use_viewport) clamp_rect(R(VIEWPORT_H), R(VIEWPORT_V));
    sc.left *= LONG(t.sx * t.scale);
    sc.right *= LONG(t.sx * t.scale);
    sc.top *= LONG(t.sy * t.scale);
    sc.bottom *= LONG(t.sy * t.scale);
    return sc;
}

void Renderer::Impl::watch(Core& c) {
    if (watching) return;
    watching = true;
    mem::watch_range(kLocalBase, kLocalSize);
    mem::watch_range(c.cfg.io_address, c.cfg.io_size);
    for (u32 p = 0; p < 256; p++)  // (IO pages mapped outside the identity window; later mappings watch themselves)
        if (c.cfg.io_delta[p]) mem::watch_range(c.cfg.io_delta[p] + (p << 20), 1u << 20);
    write_gen = mem::poll_writes();
}

void Renderer::Impl::clear(Core& c, u32 mask) {
    watch(c);
    begin_frame();
    std::string why;
    const u32* r = c.st.regs;
    auto R = [&](u32 m) { return r[m / 4]; };
    Targets t;
    if (!targets(c, (mask & 3) != 0, (mask & 0xF0) != 0, t, why)) { note("clear: " + why); return; }
    flush_ms(&t);  // (RFOM_MSAA: other multisampled surfaces whose pass ended)
    if ((mask & 3) && t.depth) t.depth->bound_seq = ++bind_seq;  // (a depth / stencil clear writes it)
    D3D12_RECT rect = scissor(c, t, false);
    if (rect.right <= rect.left || rect.bottom <= rect.top) return;
    if (mask & 0xF0) {
        if ((mask & 0xF0) != 0xF0) note("partial colour clear (mask " + std::to_string(mask) + ")");
        u32 v = R(COLOR_CLEAR_VALUE);
        float rgba[4] = {float((v >> 16) & 0xFF) / 255.0f, float((v >> 8) & 0xFF) / 255.0f, float(v & 0xFF) / 255.0f, float(v >> 24) / 255.0f};
        for (Surface* s : t.color) {
            if (!s) continue;
            barrier(s->msaa ? s->ms : s->t, D3D12_RESOURCE_STATE_RENDER_TARGET);
            ms_target(*s);
            list->ClearRenderTargetView(s->view, rgba, 1, &rect);
        }
    }
    if ((mask & 3) && t.depth) {
        Surface* z = t.depth;
        u32 v = R(ZSTENCIL_CLEAR_VALUE);
        float depth = z->format == 1 ? float(v & 0xFFFF) / 65535.0f : float(v >> 8) / 16777215.0f;
        // R2's main menu: the scene's colour + depth + stencil clear at frame start relies on the
        // ZSTENCIL clear value left by the previous frame, and the menu UI's stencil-only clears
        // leave 0 there: depth cleared to 0, every LEQUAL scene draw rejected, the flat red clear
        // colour instead of Hale and the animated backdrop (owner, 2026-10-27). The game never
        // clears depth to 0 on purpose (gameplay: 0xFFFFFF00); a depth clear whose depth part is 0
        // keeps the last non-zero depth a depth clear used. RFOM_STRICT_ZCLEAR=1: the literal value.
        // R3 (2026-10-29): its clears all use 0 once a UI stencil-only clear left 0 in the register
        // (target practice, owner captures 12544/12545); with no earlier non-zero clear (a replay, or
        // the first clears after start) the depth stayed 0 and everything after the clear failed
        // its LEQUAL test (flat yellow clear colour, a yellow first-person weapon). The value is kept
        // per depth format (a Z16 shadow-map clear of 0xFF00 = 0.996 is no stand-in for a Z24 far
        // plane) and starts at the far plane, 1.0.
        static const bool strict_z = std::getenv("RFOM_STRICT_ZCLEAR") != nullptr;
        if ((mask & 1) && !strict_z) {
            float& last = last_depth_clear_fmt[z->format == 1 ? 0 : 1];
            if (depth > 0.0f) last = depth;
            else {
                static bool logged = false;
                if (!logged) { logged = true; log(Log::Info, "renderer: depth clear with value 0 (left by a stencil-only clear): using the last depth clear value %g", last); }
                depth = last;
            }
        }
        static const char* force_z = std::getenv("RFOM_DEBUG_ZCLEAR");  // (debugging) depth clear value override
        if (force_z) depth = float(std::atof(force_z));
        D3D12_CLEAR_FLAGS f = D3D12_CLEAR_FLAGS(((mask & 1) ? D3D12_CLEAR_FLAG_DEPTH : 0) | ((mask & 2) && z->format == 2 ? D3D12_CLEAR_FLAG_STENCIL : 0));
        barrier(z->msaa ? z->ms : z->t, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        ms_target(*z);
        if (f) list->ClearDepthStencilView(z->view, f, depth, u8(v & 0xFF), 1, &rect);
        z->gen++;
    }
}

// NV3089 scaled image whose source lies in a colour surface the GPU rendered (the game copies the
// scene to quarter-size textures for heat haze / refraction): scaled on the GPU into a colour
// surface at the destination address, which texture lookups at that address then find.
// NV3089 copy of a Z24S8 depth surface (R2: the resolved scene depth at 01640000, nearest 2x / 4x
// down to the 640x352 and 320x176 depth buffers its half-res particles test against; the copy
// starts at the surface's first pixel). The destination becomes / stays a depth surface, written
// by a depth-exporting pass that loads the source depth (nearest; the stencil byte is not copied).
bool Renderer::Impl::blit_depth(const Blit& b, Surface& src) {
    if (depth_blit_failed) return false;
    if (!depth_blit_pso) {
        static const char* kVs = "float4 main(uint id : SV_VertexID) : SV_Position\n"
                                 "{ return float4(id == 1u ? 3.0 : -1.0, id == 2u ? -3.0 : 1.0, 0.0, 1.0); }\n";
        static const char* kPs =
            "Texture2D<float> src : register(t1);\n"
            "cbuffer Blit : register(b2) { float4 p0; float4 p1; float4 p2; float4 p3; };\n"
            "float main(float4 pos : SV_Position) : SV_Depth\n"
            "{\n"
            "    float2 s = (p0.xy + (pos.xy / p1.w - p1.xy) * p0.zw) * p3.xy;\n"
            "    return src.Load(int3(clamp(int2(floor(s)), int2(p2.xy * p3.xy), int2(p2.zw * p3.xy + p3.xy - 1.0)), 0));\n"
            "}\n";
        std::vector<u8> vs, ps;
        std::string err;
        bool disk = false;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        if (cached_compile(kVs, "vs_5_1", vs, err, disk) && cached_compile(kPs, "ps_5_1", ps, err, disk)) {
            pd.pRootSignature = root;
            pd.VS = {vs.data(), vs.size()};
            pd.PS = {ps.data(), ps.size()};
            pd.SampleMask = ~0u;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.DepthClipEnable = TRUE;
            pd.DepthStencilState.DepthEnable = TRUE;
            pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 0;
            pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
            pd.SampleDesc.Count = 1;
        }
        if (!pd.pRootSignature || FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&depth_blit_pso)))) {
            log(Log::Error, "renderer: NV3089 depth blit pipeline unavailable: %s", err.c_str());
            depth_blit_pso = nullptr;
            depth_blit_failed = true;
            return false;
        }
    }
    u32 w = std::max<u32>(u32(std::max(b.out_x + s32(b.out_w), b.clip_x + s32(b.clip_w))), b.dst_pitch / 4);
    u32 h = u32(std::max(b.out_y + s32(b.out_h), b.clip_y + s32(b.clip_h)));
    if (!w || !h || w > 4096 || h > 4096) return false;
    std::string why;
    Surface* dst = surface(b.dst_addr, w, h, b.dst_pitch, 2, true, res_scale, why);  // Z24S8
    if (!dst || dst == &src || dst->dxgi != DXGI_FORMAT_D24_UNORM_S8_UINT) return false;
    dst->bound_seq = ++bind_seq;
    struct { float p0[4], p1[4], p2[4], p3[4]; } cb = {
        {b.in_x, b.in_y, float(b.dsdx), float(b.dtdy)},
        {float(b.out_x), float(b.out_y), 0.0f, float(dst->scale)},
        {0.0f, 0.0f, std::min(float(b.in_w), float(src.width * src.aa_x)) - 1, std::min(float(b.in_h), float(src.height)) - 1},
        {float(src.scale) / float(src.aa_x), float(src.scale), 0.0f, 0.0f},
    };
    Upload cbu = upload(256, 256);
    std::memcpy(cbu.cpu, &cb, sizeof cb);
    u32 table = ring_pos;
    if (table + 16 > (slot + 1) * (kSrvRing / kSlots)) return false;
    ring_pos += 16;
    D3D12_CPU_DESCRIPTOR_HANDLE dsth = srv_gpu->GetCPUDescriptorHandleForHeapStart();
    dsth.ptr += size_t(table) * srv_inc;
    dev->CopyDescriptorsSimple(1, dsth, cpu_srv(src.srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    barrier(src.t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(dst->t, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    invalidate_draw_state();
    list->SetPipelineState(depth_blit_pso);
    list->OMSetRenderTargets(0, nullptr, FALSE, &dst->view);
    const LONG n = LONG(dst->scale);
    D3D12_VIEWPORT vp{0, 0, float(dst->width * n), float(dst->height * n), 0, 1};
    LONG l = std::max<LONG>({0, b.out_x, b.clip_x}), t = std::max<LONG>({0, b.out_y, b.clip_y});
    LONG rr = std::min<LONG>({LONG(dst->width), b.out_x + LONG(b.out_w), b.clip_x + LONG(b.clip_w)});
    LONG bb = std::min<LONG>({LONG(dst->height), b.out_y + LONG(b.out_h), b.clip_y + LONG(b.clip_h)});
    if (rr <= l || bb <= t) return true;
    D3D12_RECT sc{l * n, t * n, rr * n, bb * n};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->SetGraphicsRootConstantBufferView(2, cbu.gpu);
    D3D12_GPU_DESCRIPTOR_HANDLE gt = srv_gpu->GetGPUDescriptorHandleForHeapStart();
    gt.ptr += u64(table) * srv_inc;
    list->SetGraphicsRootDescriptorTable(4, gt);
    list->DrawInstanced(3, 1, 0, 0);
    dst->gen++;  // (depth_as_color converts it again)
    if (debug) log(Log::Info, "renderer debug: NV3089 depth blit %08X -> %08X %ux%u out %d,%d %ux%u scale %g,%g", src.address, b.dst_addr, w, h,
                   b.out_x, b.out_y, b.out_w, b.out_h, b.dsdx, b.dtdy);
    return true;
}

bool Renderer::Impl::blit(Core& c, const Blit& b) {
    if (blit_failed || b.swizzled || (b.src_format != 3 && b.src_format != 4) || b.dst_format != 0xA || !b.src_pitch || !b.dst_pitch) return false;
    flush_ms(nullptr);  // (RFOM_MSAA: the source may be a multisampled surface; blit destinations never are)
    // The source is the surface last bound there: a depth surface and colour surfaces can share an
    // address, and the one not bound since holds stale content. R2 copies its scene (0x880000) to
    // 0x01D24D80 for the sprint blur; once something had used 0x880000 as a Z24S8 buffer (after
    // the pause menu, owner run 116), that never-replaced depth surface took every later copy as a
    // depth blit, the colour texture there stayed the game's 288x160 buffer and the full-screen
    // read of it blacked the screen out (with the scene's other copies: lighting and glow faults).
    Surface* src = nullptr;
    for (auto& [addr, s] : color_at)
        if (s->dxgi == DXGI_FORMAT_B8G8R8A8_UNORM && s->pitch == b.src_pitch && b.src_addr >= s->address &&
            b.src_addr < s->address + s->pitch * s->height && (!src || s->bound_seq > src->bound_seq)) src = s;
    if (auto it = depth_at.find(b.src_addr); it != depth_at.end() && it->second->format == 2 && it->second->pitch == b.src_pitch) {
        if (!src || it->second->bound_seq > src->bound_seq) {
            watch(c);
            begin_frame();
            it->second->last_used = frame;
            return blit_depth(b, *it->second);
        }
        static std::set<u32> noted;
        if (noted.insert(b.src_addr).second)
            log(Log::Info, "renderer: NV3089 copy from %08X: the colour surface there (%ux%u) is newer than the depth surface (%ux%u, last bound %llu frames ago; frame %llu, draw %llu)",
                b.src_addr, src->width, src->height, it->second->width, it->second->height, (unsigned long long)(frame - it->second->last_target),
                (unsigned long long)frame, (unsigned long long)frame_draws);
    }
    if (!src) return false;  // not rendered on the GPU: the core copies memory
    watch(c);
    begin_frame();
    if (!blit_pso) {
        static const char* kVs = "float4 main(uint id : SV_VertexID) : SV_Position\n"
                                 "{ return float4(id == 1u ? 3.0 : -1.0, id == 2u ? -3.0 : 1.0, 0.0, 1.0); }\n";
        static const char* kPs =
            "Texture2D<float4> src : register(t1);\n"
            "cbuffer Blit : register(b2) { float4 p0; float4 p1; float4 p2; float4 p3; };\n"
            "// p0: source position of the out point (logical texels), ds/dx, dt/dy; p1: out point, bilinear,\n"
            "// destination scale (surface pixels per logical pixel); p2: source texel bounds (logical);\n"
            "// p3.xy: source scale (x: RFOM_AA_NATIVE halves it)\n"
            "float4 load(int2 t) { return src.Load(int3(clamp(t, int2(p2.xy * p3.xy), int2(p2.zw * p3.xy + p3.xy - 1.0)), 0)); }\n"
            "float4 main(float4 pos : SV_Position) : SV_Target\n"
            "{\n"
            "    float2 s = (p0.xy + (pos.xy / p1.w - p1.xy) * p0.zw) * p3.xy;  // source surface pixels\n"
            "    if (p1.z == 0.0) return load(int2(floor(s)));\n"
            "    float2 f = s - 0.5, w = f - floor(f);\n"
            "    int2 i = int2(floor(f));\n"
            "    return lerp(lerp(load(i), load(i + int2(1, 0)), w.x), lerp(load(i + int2(0, 1)), load(i + int2(1, 1)), w.x), w.y);\n"
            "}\n";
        std::vector<u8> vs, ps;
        std::string err;
        bool disk = false;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        if (cached_compile(kVs, "vs_5_1", vs, err, disk) && cached_compile(kPs, "ps_5_1", ps, err, disk)) {
            pd.pRootSignature = root;
            pd.VS = {vs.data(), vs.size()};
            pd.PS = {ps.data(), ps.size()};
            pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pd.SampleMask = ~0u;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.DepthClipEnable = TRUE;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1;
            pd.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
            pd.SampleDesc.Count = 1;
        }
        if (!pd.pRootSignature || FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&blit_pso)))) {
            log(Log::Error, "renderer: NV3089 blit pipeline unavailable: %s", err.c_str());
            blit_pso = nullptr;
            blit_failed = true;
            return false;
        }
    }
    // The surface spans the pitch: the game fills one image with several blits (left and right
    // halves of the scene copy), which must land in the same surface.
    u32 w = std::max<u32>(u32(std::max(b.out_x + s32(b.out_w), b.clip_x + s32(b.clip_w))), b.dst_pitch / 4);
    u32 h = u32(std::max(b.out_y + s32(b.out_h), b.clip_y + s32(b.clip_h)));
    if (!w || !h || w > 4096 || h > 4096) return false;
    std::string why;
    Surface* dst = surface(b.dst_addr, w, h, b.dst_pitch, 8, false, res_scale, why);  // A8R8G8B8
    if (!dst || dst == src) return false;
    dst->bound_seq = ++bind_seq;
    const u32 off = b.src_addr - src->address;
    const float x0 = float((off % src->pitch) / 4), y0 = float(off / src->pitch);
    struct { float p0[4], p1[4], p2[4], p3[4]; } cb = {
        {x0 + b.in_x, y0 + b.in_y, float(b.dsdx), float(b.dtdy)},
        {float(b.out_x), float(b.out_y), b.interp ? 1.0f : 0.0f, float(dst->scale)},
        {x0, y0, std::min(x0 + float(b.in_w) - 1, float(src->width * src->aa_x) - 1), std::min(y0 + float(b.in_h) - 1, float(src->height) - 1)},
        {float(src->scale) / float(src->aa_x), float(src->scale), 0.0f, 0.0f},
    };
    Upload cbu = upload(256, 256);
    std::memcpy(cbu.cpu, &cb, sizeof cb);
    u32 table = ring_pos;
    if (table + 16 > (slot + 1) * (kSrvRing / kSlots)) return false;
    ring_pos += 16;
    D3D12_CPU_DESCRIPTOR_HANDLE dsth = srv_gpu->GetCPUDescriptorHandleForHeapStart();
    dsth.ptr += size_t(table) * srv_inc;
    dev->CopyDescriptorsSimple(1, dsth, cpu_srv(src->srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    barrier(src->t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(dst->t, D3D12_RESOURCE_STATE_RENDER_TARGET);
    invalidate_draw_state();
    list->SetPipelineState(blit_pso);
    list->OMSetRenderTargets(1, &dst->view, FALSE, nullptr);
    const LONG n = LONG(dst->scale);
    D3D12_VIEWPORT vp{0, 0, float(dst->width * n), float(dst->height * n), 0, 1};
    LONG l = std::max<LONG>({0, b.out_x, b.clip_x}), t = std::max<LONG>({0, b.out_y, b.clip_y});
    LONG rr = std::min<LONG>({LONG(dst->width), b.out_x + LONG(b.out_w), b.clip_x + LONG(b.clip_w)});
    LONG bb = std::min<LONG>({LONG(dst->height), b.out_y + LONG(b.out_h), b.clip_y + LONG(b.clip_h)});
    if (rr <= l || bb <= t) return true;
    D3D12_RECT sc{l * n, t * n, rr * n, bb * n};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->SetGraphicsRootConstantBufferView(2, cbu.gpu);
    D3D12_GPU_DESCRIPTOR_HANDLE gt = srv_gpu->GetGPUDescriptorHandleForHeapStart();
    gt.ptr += u64(table) * srv_inc;
    list->SetGraphicsRootDescriptorTable(4, gt);
    list->DrawInstanced(3, 1, 0, 0);
    if (debug) log(Log::Info, "renderer debug: NV3089 blit %08X (%g,%g of surface %08X) -> %08X %ux%u out %d,%d %ux%u scale %g,%g", b.src_addr, x0, y0,
                   src->address, b.dst_addr, w, h, b.out_x, b.out_y, b.out_w, b.out_h, b.dsdx, b.dtdy);
    return true;
}

// NV0039 copies of memory that holds GPU-rendered colour surfaces: the surfaces move along. R3
// renders two 16x16 lightmap crops per bullet mark / decal into a block of local memory (followed
// by the decal's vertices and indices) and compacts that heap with NV0039 copies of whole blocks
// (2,176 bytes, ~10-30 per compaction); the core copied guest memory only, so every moved decal
// read stale bytes as its lightmap: purple / green / cyan bullet marks (capture 28795; ~10,000
// "overwritten" surfaces per owner run). Contiguous copies only (one line, or rows of the copy's
// own length); RFOM_NV0039_SURFACES=0 turns it off.
// NV0039 copies on the RSX read memory that already holds every pixel drawn before them. With
// the write-back on, a copy whose source holds pixels still only on the GPU (crops drawn in the
// last frames, not yet written back) waits for them: the open command list is submitted with
// their readback copies, the GPU finishes, and they go to guest memory before the core copies it.
// Then the bytes the game moves are the RSX's, and no surface needs to move along (moving them
// made stale crops look live; their write-backs then landed on decal indices: visible_11, run
// ap_diag2). The wait happens only when a compaction meets crops drawn in the last few frames.
void Renderer::Impl::before_memory_copy(u32 src, u64 span) {
    if (!wb_enabled()) return;
    auto overlaps = [&](u32 a, u64 bytes) { return a < u64(src) + span && u64(a) + bytes > src; };
    bool need = false;
    for (const Surface* s : wb_dirty)
        if (overlaps(s->address, u64(s->pitch) * s->height)) { need = true; break; }
    for (u32 o = 0; o < kSlots && !need; o++)
        for (const WbItem& it : wb_items[o])
            if (overlaps(it.address, u64(it.pitch) * it.height)) { need = true; break; }
    if (!need) return;
    if (!open && !wb_dirty.empty()) begin_frame();
    end_frame();  // (schedules the dirty surfaces' readbacks with the list)
    { ft::Scope ft_scope(ft::GpuSync); gpu::wait(gpu::signal()); }
    for (u32 o = 0; o < kSlots; o++)
        if (!wb_items[o].empty()) wb_collect(o);
    wb_syncs++;
}

// Render targets in main memory at a user command (Killzone 2, 2026-11-10). The game renders its post-processing
// inputs into main memory (IO offsets 0x0169C200 640x360 A8R8G8B8, 0x019E7E00 / 0x01977600 320x180 F_X32 /
// A8R8G8B8, tightly pitched), and cellGcmSetUserCommand's interrupt kicks SPU jobs that DMA them in and write
// their results next to them (0x0177D200, 0x01A2E300), which the final composite then samples. On a PS3 those
// targets are plain memory; here they stayed on the GPU, the SPUs filtered stale bytes and the screen showed
// horizontal streaks (capture kz2_level01 frame 7000: tex1 already streaky in guest memory; draw 1899). At each
// user command, before the PPU's interrupt sees it, every colour target in main memory drawn since the last one
// is copied back now (the write-back's readback, then a GPU wait). Formats the write-back converts byte-exactly
// only: 8-bit colour, and 32-bit float at resolution scale 1. RFOM_MAIN_TARGET_SYNC=0: off.
void Renderer::Impl::before_user_command() {
    if (main_targets.empty()) return;
    u32 n = 0;
    for (Surface* s : main_targets) {
        const bool rgba8 = s->dxgi == DXGI_FORMAT_B8G8R8A8_UNORM || s->dxgi == DXGI_FORMAT_R8G8B8A8_UNORM;
        const bool f32 = s->dxgi == DXGI_FORMAT_R32_FLOAT && s->scale == 1;
        if ((!rgba8 && !f32) || s->pitch < s->width * 4) {
            static std::set<u32> noted;
            if (noted.insert(s->address).second)
                log(Log::Info, "renderer: main-memory target %08X (%ux%u, format %u) is not written back at user commands (format / scale)", s->address,
                    s->width, s->height, s->format);
            continue;
        }
        wb_dirty.insert(s);
        wb_force.insert(s);
        n++;
    }
    main_targets.clear();
    if (!n) return;
    if (!open) begin_frame();
    end_frame();  // (schedules their readbacks with the list)
    { ft::Scope ft_scope(ft::GpuSync); gpu::wait(gpu::signal()); }
    for (u32 o = 0; o < kSlots; o++)
        if (!wb_items[o].empty()) wb_collect(o);
    main_syncs++;
    main_written += n;
    if ((main_syncs & (main_syncs - 1)) == 0)
        log(Log::Info, "renderer: user command %llu: %u main-memory render targets written back before the interrupt (%llu so far)",
            (unsigned long long)main_syncs, n, (unsigned long long)main_written);
}

void Renderer::Impl::memory_copied(Core& c, u32 src, u32 dst, u32 len, u32 lines, u32 pitch_in, u32 pitch_out) {
    if (open) flush_ms(nullptr);  // (RFOM_MSAA: a copy may read or move a multisampled surface)
    // (with the write-back the copied memory is right and nothing moves; RFOM_NV0039_SURFACES=1
    // moves surfaces anyway, =0 never)
    static const bool off = [] {
        const char* e = std::getenv("RFOM_NV0039_SURFACES");
        return e ? e[0] == '0' : wb_enabled();
    }();
    static const bool trace = [] { const char* e = std::getenv("RFOM_NV0039_LOG"); return e && e[0] == '1'; }();
    if (trace && src != dst && len && lines) {
        // (diagnostics) colour surfaces the copy cuts through or overwrites
        const u64 si = u64(pitch_in ? pitch_in : len) * (lines - 1) + len, so = u64(pitch_out ? pitch_out : len) * (lines - 1) + len;
        u32 in = 0, cut = 0, over = 0;
        std::string detail;
        for (auto& [addr, s] : color_at) {
            const u64 a = s->address, e = a + u64(s->pitch) * s->height;
            if (a >= src && e <= src + si) in++;
            else if (a < src + si && e > src) { cut++; detail += fmt_text(" cut %08X+%X", s->address, u32(e - a)); }
            if (a < dst + so && e > dst) { over++; if (!(a >= dst && e <= dst + so)) detail += fmt_text(" partly-over %08X+%X", s->address, u32(e - a)); }
        }
        if (in || cut || over)
            log(Log::Info, "renderer: NV0039 %08X -> %08X %u x %u (pitch %u / %u): %u surfaces inside, %u cut, %u at the destination%s", src, dst, lines, len,
                pitch_in, pitch_out, in, cut, over, detail.c_str());
    }
    if (off || src == dst || !len || !lines || (lines > 1 && (pitch_in != len || pitch_out != len))) return;
    const u64 span = u64(len) * lines;
    // Surfaces whose own bytes changed since they were last a target (or written back) are stale:
    // older positions of a decal block that later blocks were packed over. They do not move; moved
    // along they overlapped the live crops at the destination, and the write-back of either then
    // spoiled the other (a run of "overwritten" crops three frames after each compaction).
    // (Overlapping copies change the source themselves: everything inside moves then.)
    // Likewise a surface that a newer one (bound later) overlaps: in memory the newer one's bytes are
    // there, so only it moves (the GPU drew a new crop over an old position before any write-back
    // could change the old one's bytes).
    const bool overlap = std::max(src, dst) - std::min(src, dst) < span;
    std::vector<Surface*> nearby, moved;
    for (auto& [addr, s] : color_at)
        if (s->t.res && s->address < u64(src) + span && u64(s->address) + u64(s->pitch) * s->height > src) nearby.push_back(s);
    for (Surface* s : nearby) {
        const u64 a = s->address, e = a + u64(s->pitch) * s->height;
        if (a < src || e > u64(src) + span) continue;
        if (!overlap && s->mem_hash && surface_mem_hash(*s) != s->mem_hash) continue;
        bool covered = false;
        for (const Surface* o : nearby)
            if (o != s && o->bound_seq > s->bound_seq && o->address < e && u64(o->address) + u64(o->pitch) * o->height > a) { covered = true; break; }
        if (!covered) moved.push_back(s);
    }
    if (moved.empty()) return;
    // (overlapping copies upward: the highest surface first, so none is overwritten before it moves)
    std::sort(moved.begin(), moved.end(), [up = dst > src](const Surface* a, const Surface* b) { return up ? a->address > b->address : a->address < b->address; });
    for (Surface* s : moved) s->last_used = frame;  // (read now; also keeps evict() from taking a source)
    watch(c);
    begin_frame();
    for (Surface* s : moved) {
        std::string why;
        Surface* d = surface(dst + (s->address - src), s->width, s->height, s->pitch, s->format, false, s->scale, why, 0, s->aa_x);
        if (!d || d == s || !d->t.res) continue;
        d->moved_frame = frame;
        d->bound_seq = ++bind_seq;
        const D3D12_RESOURCE_DESC sd = s->t.res->GetDesc(), dd = d->t.res->GetDesc();
        D3D12_BOX box{0, 0, 0, UINT(std::min(sd.Width, dd.Width)), std::min(sd.Height, dd.Height), 1};
        barrier(s->t, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(d->t, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION to{d->t.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, from{s->t.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
        view_epoch++;  // (states changed: targets are set again)
        surfaces_moved++;
        if (debug) log(Log::Info, "renderer debug: NV0039 %08X -> %08X moves the %ux%u surface %08X to %08X", src, dst, s->width, s->height, s->address, d->address);
    }
}

// The game's AA resolve: one plain colour target (no AA) that samples an AA colour surface of
// the same logical size (2x: twice as wide, 4x: twice as wide and tall).
bool Renderer::Impl::is_aa_resolve(Core& c, const Targets& tg, u32 units) {
    if (tg.sx != 1 || tg.sy != 1 || tg.aa_x != 1 || tg.count != 1 || !tg.color[0] || tg.color[0]->rsx_dxgi() != DXGI_FORMAT_B8G8R8A8_UNORM) return false;
    const u32* r = c.st.regs;
    for (u32 u = 0; u < 16; u++) {
        if (!(units >> u & 1)) continue;
        u32 loc = r[(TEXTURE_FORMAT + 0x20 * u) / 4] & 3;
        u32 address = loc_addr(c, loc == 2, r[(TEXTURE_OFFSET + 0x20 * u) / 4]);
        auto it = color_at.find(address);
        if (it == color_at.end()) continue;
        const Surface* s = it->second;
        if (s->width * s->aa_x == tg.width * 2 && (s->height == tg.height || s->height == tg.height * 2)) return true;
        // R2 resolves in place: the plain target is the AA surface's own address (0x880000), so
        // the last surface bound there is the target; the double-width view is another entry
        if (s == tg.color[0] && tg.width >= 640)
            for (const auto& [k, vp] : color_views_at(address)) {
                const Surface& v = *vp;
                if (v.address == address && v.width * v.aa_x == tg.width * 2 && (v.height == tg.height || v.height == tg.height * 2) &&
                    v.last_used + 2 >= frame)
                    return true;
            }
    }
    return false;
}

// RFOM_POSTAA: edge anti-aliasing in the FXAA manner, written for this project: luma contrast
// finds edge pixels, the 3x3 neighbourhood decides horizontal or vertical, a search along the edge
// (up to 12 pixels each way, pairs of pixels across it) finds its ends, and the pixel is blended
// with its neighbour across the edge by its distance to the nearer end (plus a sub-pixel term).
void Renderer::Impl::post_aa_pass(Surface& s) {
    if (post_aa_failed) return;
    if (!post_aa_pso) {
        static const char* kPs = R"(Texture2D<float4> src : register(t1);
cbuffer PostAa : register(b2) { int4 size; float4 param; };
float4 at(int2 q) { return src.Load(int3(clamp(q, int2(0, 0), size.xy - 1), 0)); }
float luma(float4 c) { return dot(c.rgb, float3(0.299, 0.587, 0.114)); }
float4 main(float4 pos : SV_Position) : SV_Target
{
    int2 q = int2(pos.xy);
    float4 c = at(q);
    float m = luma(c), n = luma(at(q + int2(0, -1))), s = luma(at(q + int2(0, 1))), w = luma(at(q + int2(-1, 0))), e = luma(at(q + int2(1, 0)));
    float lo = min(m, min(min(n, s), min(w, e))), hi = max(m, max(max(n, s), max(w, e))), range = hi - lo;
    if (range < max(0.0312, hi * 0.125)) return c;
    float nw = luma(at(q + int2(-1, -1))), ne = luma(at(q + int2(1, -1))), sw = luma(at(q + int2(-1, 1))), se = luma(at(q + int2(1, 1)));
    float eh = abs(nw + ne - 2.0 * n) + 2.0 * abs(w + e - 2.0 * m) + abs(sw + se - 2.0 * s);
    float ev = abs(nw + sw - 2.0 * w) + 2.0 * abs(n + s - 2.0 * m) + abs(ne + se - 2.0 * e);
    bool horz = eh >= ev;  // the edge runs horizontally: blend with the pixel above or below
    float l1 = horz ? n : w, l2 = horz ? s : e;
    bool first = abs(l1 - m) >= abs(l2 - m);
    float side = first ? l1 : l2, grad = max(abs(l1 - m), abs(l2 - m)) * 0.25;
    int2 across = horz ? int2(0, first ? -1 : 1) : int2(first ? -1 : 1, 0);
    int2 along = horz ? int2(1, 0) : int2(0, 1);
    float avg = 0.5 * (m + side);
    float d1 = 12.0, d2 = 12.0, end1 = avg, end2 = avg;
    [loop] for (int k = 1; k <= 12; k++) {
        float a = 0.5 * (luma(at(q - along * k)) + luma(at(q - along * k + across)));
        if (abs(a - avg) >= grad) { d1 = float(k); end1 = a; break; }
    }
    [loop] for (int k2 = 1; k2 <= 12; k2++) {
        float a = 0.5 * (luma(at(q + along * k2)) + luma(at(q + along * k2 + across)));
        if (abs(a - avg) >= grad) { d2 = float(k2); end2 = a; break; }
    }
    bool near1 = d1 < d2;
    float dist = min(d1, d2), len = d1 + d2 - 1.0;
    float endl = near1 ? end1 : end2;
    float off = ((endl - avg < 0.0) != (m - avg < 0.0)) ? 0.5 - dist / max(len, 1.0) : 0.0;
    float sub = saturate(abs((2.0 * (n + s + w + e) + nw + ne + sw + se) / 12.0 - m) / range);
    sub = sub * sub * (3.0 - 2.0 * sub);
    float f = max(max(off, 0.0), sub * sub * 0.75);
    return lerp(c, at(q + across), f);
}
)";
        post_aa_pso = post_pipeline(kPs, "post-process AA (RFOM_POSTAA)");
        if (!post_aa_pso) {
            post_aa_failed = true;
            return;
        }
    }
    post_pass(s, post_aa_pso, 0.0f);
}

// RFOM_SHARPEN: contrast-adaptive sharpening after AMD's CAS idea, written for this project: the
// cross neighbours' min / max give the headroom left in each channel, which sets how far the pixel
// is pushed away from its neighbours (less where it is already near black / white, i.e. on hard
// edges, so they do not ring). param.x = strength 0..1.
void Renderer::Impl::sharpen_pass(Surface& s) {
    if (sharpen_failed) return;
    if (!sharpen_pso) {
        static const char* kPs = R"(Texture2D<float4> src : register(t1);
cbuffer PostAa : register(b2) { int4 size; float4 param; };
float3 at(int2 q) { return src.Load(int3(clamp(q, int2(0, 0), size.xy - 1), 0)).rgb; }
float4 main(float4 pos : SV_Position) : SV_Target
{
    int2 q = int2(pos.xy);
    float4 c4 = src.Load(int3(q, 0));
    float3 c = c4.rgb, n = at(q + int2(0, -1)), s = at(q + int2(0, 1)), w = at(q + int2(-1, 0)), e = at(q + int2(1, 0));
    float3 lo = min(c, min(min(n, s), min(w, e))), hi = max(c, max(max(n, s), max(w, e)));
    float3 amp = sqrt(saturate(min(lo, 1.0 - hi) / max(hi, 1.0 / 256.0)));
    float3 wt = -amp / lerp(8.0, 5.0, param.x);
    float3 r = (c + wt * (n + s + w + e)) / (1.0 + 4.0 * wt);
    return float4(any(c > 1.0) ? c : saturate(r), c4.a);  // (above white, RFOM_HDR_SCENE: left alone)
}
)";
        sharpen_pso = post_pipeline(kPs, "sharpening (RFOM_SHARPEN)");
        if (!sharpen_pso) {
            sharpen_failed = true;
            return;
        }
    }
    post_pass(s, sharpen_pso, sharpen);
}

// A full-screen pixel shader over a plain B8G8R8A8 target (FP16 under RFOM_HDR_SCENE; t1 = a copy of the
// target, b2 = size + param).
ID3D12PipelineState* Renderer::Impl::post_pipeline(const char* ps_src, const char* what) {
    return fs_pipeline(ps_src, what, hle::hdr_scene_on() ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM, false);
}

// A full-screen triangle with this pixel shader (t1.. = table 4, b2 = constants) into one target of
// `format`; multiply_rgb: the target's RGB is multiplied by the output (alpha kept).
ID3D12PipelineState* Renderer::Impl::fs_pipeline(const char* ps_src, const char* what, DXGI_FORMAT format, bool multiply_rgb) {
    static const char* kVs = "float4 main(uint id : SV_VertexID) : SV_Position\n"
                             "{ return float4(id == 1u ? 3.0 : -1.0, id == 2u ? -3.0 : 1.0, 0.0, 1.0); }\n";
    std::vector<u8> vs, ps;
    std::string err;
    bool disk = false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    if (cached_compile(kVs, "vs_5_1", vs, err, disk) && cached_compile(ps_src, "ps_5_1", ps, err, disk)) {
        pd.pRootSignature = root;
        pd.VS = {vs.data(), vs.size()};
        pd.PS = {ps.data(), ps.size()};
        D3D12_RENDER_TARGET_BLEND_DESC& b = pd.BlendState.RenderTarget[0];
        b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        if (multiply_rgb) {
            b.BlendEnable = TRUE;
            b.SrcBlend = D3D12_BLEND_ZERO;
            b.DestBlend = D3D12_BLEND_SRC_COLOR;
            b.BlendOp = D3D12_BLEND_OP_ADD;
            b.SrcBlendAlpha = D3D12_BLEND_ZERO;
            b.DestBlendAlpha = D3D12_BLEND_ONE;
            b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            b.LogicOp = D3D12_LOGIC_OP_NOOP;
            b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
        }
        pd.SampleMask = ~0u;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = format;
        pd.SampleDesc.Count = 1;
    }
    ID3D12PipelineState* pso = nullptr;
    if (!pd.pRootSignature || FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)))) {
        log(Log::Error, "renderer: %s pipeline unavailable: %s", what, err.c_str());
        return nullptr;
    }
    log(Log::Info, "renderer: %s on", what);
    return pso;
}

bool Renderer::Impl::fs_pass(ID3D12PipelineState* pso, D3D12_CPU_DESCRIPTOR_HANDLE rtv, u32 w, u32 h, const u32* srvs, u32 nsrv, const void* cb,
                             u32 cb_size) {
    u32 table = ring_pos;
    if (table + 16 > (slot + 1) * (kSrvRing / kSlots)) return false;
    ring_pos += 16;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = srv_gpu->GetCPUDescriptorHandleForHeapStart();
    dst.ptr += size_t(table) * srv_inc;
    for (u32 i = 0; i < nsrv; i++) {
        D3D12_CPU_DESCRIPTOR_HANDLE d1 = dst;
        d1.ptr += size_t(i) * srv_inc;
        dev->CopyDescriptorsSimple(1, d1, cpu_srv(srvs[i]), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    Upload cbu = upload(256, 256);
    std::memcpy(cbu.cpu, cb, cb_size);
    invalidate_draw_state();
    list->SetPipelineState(pso);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->SetGraphicsRootConstantBufferView(2, cbu.gpu);
    D3D12_GPU_DESCRIPTOR_HANDLE gt = srv_gpu->GetGPUDescriptorHandleForHeapStart();
    gt.ptr += u64(table) * srv_inc;
    list->SetGraphicsRootDescriptorTable(4, gt);
    list->DrawInstanced(3, 1, 0, 0);
    return true;
}

// The scene's projection: the game keeps it in VP constants c[12..15] while it draws the scene
// (c[12] = (P00 0 0 0), c[13] = (0 P11 0 0), c[14] = (0 0 P22 P23), c[15] = (0 0 1 0); view z =
// P23 / (depth - P22); level 1 / 4-1 / 6-2: P00 -1.150, P11 2.036, P22 1.00013, P23 -0.125016).
bool Renderer::Impl::scene_projection(Core& c, float P[16]) {
    for (u32 i = 0; i < 16; i++) P[i] = std::bit_cast<float>(c.st.constants[12 * 4 + i]);
    if (P[0] == 0.0f || P[5] == 0.0f || P[11] >= 0.0f || P[14] != 1.0f || P[1] != 0.0f || P[4] != 0.0f || P[8] != 0.0f || P[9] != 0.0f || P[12] != 0.0f ||
        P[13] != 0.0f || P[15] != 0.0f) {
        note("ssao / ssr: no projection matrix in c[12..15]");
        return false;
    }
    return true;
}

// RFOM_SSR: the cube-contribution target, the size of the scene colour surface, cleared at the
// frame's first use. False if it cannot be made (the draw then goes without).
bool Renderer::Impl::ssr_target(const Surface& colour) {
    if (ssr_failed) return false;
    const u32 w = colour.width * colour.scale, h = colour.height * colour.scale;
    if (ssr_mrt_w != w || ssr_mrt_h != h || !ssr_mrt.t.res) {
        if (ssr_mrt.t.res) {
            retire(ssr_mrt.t.res);
            rtv_free.push_back(ssr_mrt.rtv_slot);
            srv_free.push_back(ssr_mrt.srv);
            ssr_mrt = SsaoTarget{};
        }
        if (rtv_free.empty() && rtv_next >= kRtvs) evict(color_surfaces, true);
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&ssr_mrt.t.res)))) {
            log(Log::Error, "renderer: SSR target allocation failed");
            ssr_failed = true;
            return false;
        }
        ssr_mrt.t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ssr_mrt.rtv_slot = !rtv_free.empty() ? rtv_free.back() : rtv_next++;
        if (!rtv_free.empty()) rtv_free.pop_back();
        ssr_mrt.rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        ssr_mrt.rtv.ptr += size_t(ssr_mrt.rtv_slot) * rtv_inc;
        dev->CreateRenderTargetView(ssr_mrt.t.res, nullptr, ssr_mrt.rtv);
        ssr_mrt.srv = alloc_srv();
        dev->CreateShaderResourceView(ssr_mrt.t.res, nullptr, cpu_srv(ssr_mrt.srv));
        view_epoch++;
        ssr_mrt_w = w;
        ssr_mrt_h = h;
        ssr_mrt_frame = ~0ull;
    }
    if (ssr_mrt_frame != frame) {
        barrier(ssr_mrt.t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float zero[4] = {};
        list->ClearRenderTargetView(ssr_mrt.rtv, zero, 0, nullptr);
        ssr_mrt_frame = frame;
    }
    return true;
}

// RFOM_SSR pass, written for this project. Per pixel with a cube contribution: view position and
// normal from the depth buffer (as SSAO), the view ray reflected about the normal, marched in 32
// steps growing quadratically up to RFOM_SSR_DIST, a hit where the ray is behind the depth buffer
// by less than a thickness growing with distance, refined by 5 bisections; the hit's scene colour x
// the material's reflectivity replaces the cube's contribution, faded towards the screen edges, the
// end of the ray and rays turning towards the camera (misses keep the cube). Reads a copy of the
// scene colour; writes the scene colour.
void Renderer::Impl::ssr_pass(Core& c, const Targets& tg) {
    ssr_frame = frame;
    if (ssr_failed) return;
    Surface* zs = tg.depth;
    Surface* cs = tg.color[0];
    float P[16];
    if (!scene_projection(c, P)) return;
    const bool opaque = ssr_mrt_frame == frame && cs->width * cs->scale == ssr_mrt_w && cs->height * cs->scale == ssr_mrt_h;
    if (!ssr_lin_pso) {
        static const char* kLin = R"(Texture2D<float> depth : register(t1);
cbuffer Ssr : register(b2) { int4 size; float4 proj; float4 prm; int4 lsize; };
float main(float4 pos : SV_Position) : SV_Target
{
    return proj.w / (depth.Load(int3(int2(pos.xy), 0)) - proj.z);
}
)";
        ssr_lin_pso = fs_pipeline(kLin, "SSR linear depth", DXGI_FORMAT_R32_FLOAT, false);
        if (!ssr_lin_pso) {
            ssr_failed = true;
            return;
        }
    }
    if (!ssr_pso && ssr > 0) {  // (RFOM_WATER alone: snapshot only)
        static const char* kSsr =R"(Texture2D<float> depth : register(t1);
Texture2D<float4> scene : register(t2);
Texture2D<float4> refl : register(t3);
cbuffer Ssr : register(b2) { int4 size; float4 proj; float4 prm; int4 lsize; };
// size.xy = colour surface (GPU pixels), size.zw = depth surface; lsize.xy = one logical pixel's
// span in uv (AA surfaces are wider); prm: x -, y strength, z longest ray
float lin(float d) { return proj.w / (d - proj.z); }
float3 vpos(float2 uv)
{
    int2 q = clamp(int2(uv * float2(size.zw)), int2(0, 0), size.zw - 1);
    float z = lin(depth.Load(int3(q, 0)));
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return float3(ndc * z / proj.xy, z);
}
float2 to_uv(float3 p) { float2 ndc = p.xy * proj.xy / p.z; return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5); }
float scene_z(float2 uv) { return lin(depth.Load(int3(clamp(int2(uv * float2(size.zw)), int2(0, 0), size.zw - 1), 0))); }
float4 main(float4 pos : SV_Position) : SV_Target
{
    int2 q = int2(pos.xy);
    float4 c = scene.Load(int3(q, 0));
    float4 m = refl.Load(int3(q, 0));
    if (m.a <= 0.001 || dot(m.rgb, float3(1.0, 1.0, 1.0)) <= 0.001) return c;
    float2 uv = pos.xy / float2(size.xy);
    float2 px = 1.0 / float2(lsize.xy);
    float3 p = vpos(uv);
    if (!(p.z > 0.0) || p.z > 300.0) return c;
    float3 l = vpos(uv - float2(px.x, 0.0)), r = vpos(uv + float2(px.x, 0.0));
    float3 u = vpos(uv - float2(0.0, px.y)), b = vpos(uv + float2(0.0, px.y));
    float3 dx = abs(r.z - p.z) < abs(p.z - l.z) ? r - p : p - l;
    float3 dy = abs(b.z - p.z) < abs(p.z - u.z) ? b - p : p - u;
    float3 n = normalize(cross(dx, dy));
    if (dot(n, p) > 0.0) n = -n;
    float3 rd = reflect(normalize(p), n);
    if (rd.z < 0.02) return c;
    float jitter = frac(52.9829189 * frac(dot(pos.xy, float2(0.06711056, 0.00583715))));
    float t0 = 0.0, t1 = 0.0;
    bool hit = false;
    [loop] for (int i = 1; i <= 32; i++) {
        float s = (float(i) - jitter * 0.5) / 32.0;
        t1 = prm.z * s * s;
        float3 sp = p + rd * t1;
        float2 su = to_uv(sp);
        if (sp.z <= 0.05 || any(su < 0.0) || any(su > 1.0)) break;
        float dz = sp.z - scene_z(su);
        if (dz > 0.0 && dz < 0.15 + 0.04 * t1) { hit = true; break; }
        t0 = t1;
    }
    if (!hit) return c;
    [unroll] for (int k = 0; k < 5; k++) {
        float tm = 0.5 * (t0 + t1);
        float3 sp = p + rd * tm;
        if (sp.z - scene_z(to_uv(sp)) > 0.0) t1 = tm; else t0 = tm;
    }
    float2 hu = to_uv(p + rd * t1);
    // glossy: the hit colour averaged over a cross that widens with the ray length (the game's
    // 64x64 cube is soft; a mirror-sharp hit looked streaky on its rough materials)
    float2 br = px * min(12.0, 0.5 + t1 * 0.6);
    float3 hc = 0.0;
    [unroll] for (int j = 0; j < 9; j++) {
        float2 o = float2(j % 3 - 1, j / 3 - 1) * br;
        hc += scene.Load(int3(clamp(int2((hu + o) * float2(size.xy)), int2(0, 0), size.xy - 1), 0)).rgb;
    }
    hc /= 9.0;
    float2 e = min(hu, 1.0 - hu);
    float fade = saturate(min(e.x, e.y) * 10.0) * saturate(1.0 - t1 / prm.z) * saturate(rd.z * 4.0);
    // prm.w = RFOM_SSR_MIX: the hit replaces that share of the cube's contribution (m.rgb)
    float3 o = c.rgb + prm.y * fade * prm.w * (m.a * hc - m.rgb);
    return float4(saturate(o), c.a);
}
)";
        ssr_pso = post_pipeline(kSsr, "screen-space reflections (RFOM_SSR)");
        if (!ssr_pso) {
            ssr_failed = true;
            return;
        }
        log(Log::Info, "renderer: SSR strength %.2f, longest ray %.1f", ssr, ssr_dist);
    }
    const u32 cw = cs->width * cs->scale, ch = cs->height * cs->scale;
    const u32 lw = cs->width / std::max(1u, tg.sx) * cs->scale, lh = cs->height / std::max(1u, tg.sy) * cs->scale;
    PostAaCopy* cp = copy_surface(*cs);
    if (!cp) return;
    const u32 dw = zs->width * zs->scale, dh = zs->height * zs->scale;
    struct { s32 size[4]; float proj[4]; float prm[4]; s32 lsize[4]; } cb = {
        {s32(cw), s32(ch), s32(dw), s32(dh)}, {P[0], P[5], P[10], P[11]}, {0.0f, ssr, ssr_dist, ssr_mix}, {s32(lw), s32(lh), 0, 0}};
    barrier(zs->t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    // the snapshot for the glass drawn later: linear depth at the colour surface's size
    if (dw == cw && dh == ch) {
        if (ssr_lin_w != cw || ssr_lin_h != ch || !ssr_lin.t.res) {
            if (ssr_lin.t.res) {
                retire(ssr_lin.t.res);
                rtv_free.push_back(ssr_lin.rtv_slot);
                srv_free.push_back(ssr_lin.srv);
                ssr_lin = SsaoTarget{};
            }
            if (rtv_free.empty() && rtv_next >= kRtvs) evict(color_surfaces, true);
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = cw;
            d.Height = ch;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R32_FLOAT;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&ssr_lin.t.res)))) {
                log(Log::Error, "renderer: SSR depth snapshot allocation failed");
                ssr_failed = true;
                return;
            }
            ssr_lin.t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            ssr_lin.rtv_slot = !rtv_free.empty() ? rtv_free.back() : rtv_next++;
            if (!rtv_free.empty()) rtv_free.pop_back();
            ssr_lin.rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
            ssr_lin.rtv.ptr += size_t(ssr_lin.rtv_slot) * rtv_inc;
            dev->CreateRenderTargetView(ssr_lin.t.res, nullptr, ssr_lin.rtv);
            ssr_lin.srv = alloc_srv();
            dev->CreateShaderResourceView(ssr_lin.t.res, nullptr, cpu_srv(ssr_lin.srv));
            view_epoch++;
            ssr_lin_w = cw;
            ssr_lin_h = ch;
        }
        barrier(ssr_lin.t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (fs_pass(ssr_lin_pso, ssr_lin.rtv, cw, ch, &zs->srv, 1, &cb, sizeof cb)) {
            barrier(ssr_lin.t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            ssr_snap_frame = frame;
            ssr_snap_surface = cs;
            ssr_snap_colour = cp->srv;
            ssr_proj[0] = P[0];
            ssr_proj[1] = P[5];
            ssr_proj[2] = P[10];
            ssr_proj[3] = P[11];
        }
    }
    static u32 logs = 0;
    if (logs++ < 2)
        log(Log::Info, "renderer: SSR frame %llu: colour %ux%u depth %ux%u, contribution target %s (mrt frame %lld, %ux%u)", (unsigned long long)frame, cw, ch, dw,
            dh, opaque ? "written" : "missing", (long long)ssr_mrt_frame, ssr_mrt_w, ssr_mrt_h);
    if (!opaque) return;
    barrier(ssr_mrt.t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(cs->t, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const u32 srvs[3] = {zs->srv, cp->srv, ssr_mrt.srv};
    fs_pass(ssr_pso, cs->view, cw, ch, srvs, 3, &cb, sizeof cb);
}

#ifdef RFOM_HAVE_DXC
#include "rtao_cs.h"      // kRtaoCs: runtime/shaders/rtao_cs.hlsl, compiled by DXC at build time
#include "rtshadow_cs.h"  // kRtshadowCs: runtime/shaders/rtshadow_cs.hlsl
#include "rtreflect_cs.h" // kRtreflectCs: runtime/shaders/rtreflect_cs.hlsl
#include "rtreflect_blur_cs.h"  // kRtreflectBlurCs: runtime/shaders/rtreflect_blur_cs.hlsl
#endif

// RFOM_RTAO: device support, the compute pipeline and the vertex store (before the root signature:
// it decides whether the game's draws get the u0 parameter).
bool Renderer::Impl::init_rt() {
#ifndef RFOM_HAVE_DXC
    log(Log::Warn, "renderer: RFOM_RTAO / RFOM_RTSHADOW / RFOM_RTREFLECT: built without DXC (runtime/shaders not compiled); SSAO / the game's shadows");
    return false;
#else
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5{};
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_5};
    if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof o5)) || o5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1 ||
        FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm)) || sm.HighestShaderModel < D3D_SHADER_MODEL_6_5 ||
        FAILED(dev->QueryInterface(IID_PPV_ARGS(&dev5))) || FAILED(list->QueryInterface(IID_PPV_ARGS(&list4)))) {
        log(Log::Warn, "renderer: RFOM_RTAO / RFOM_RTSHADOW / RFOM_RTREFLECT: no DXR 1.1 / shader model 6.5 on this device; SSAO / the game's shadows");
        return false;
    }
    // compute root signature: b0 constants, t0 the acceleration structure (root SRV), table {t1 depth, u0 occlusion}
    // (RFOM_RTSHADOW: t1 the map coordinates, t2 the scene depth, u0 the visibility; RFOM_RTREFLECT: t1 the
    // rays, t2 the scene depth, t3 the scene colour, u0 the traced colour)
    // RFOM_RTSHADOW's cut-out casters, space 1: t0 per-geometry data, t1 the recorded indices, t2 the
    // vertex store (root SRVs); space 2: their textures (table), s0 a linear wrapping sampler
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 1, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3}};
    D3D12_DESCRIPTOR_RANGE tex_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kRtCutTextures, 0, 2, 0};
    D3D12_ROOT_PARAMETER p[7]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[2].DescriptorTable = {2, ranges};
    for (u32 k = 0; k < 3; k++) {
        p[3 + k].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[3 + k].Descriptor = {k, 1};
    }
    p[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[6].DescriptorTable = {1, &tex_range};
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd{7, p, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob *blob = nullptr, *err = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
        FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rt_root)))) {
        log(Log::Error, "renderer: RFOM_RTAO root signature: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        return false;
    }
    blob->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = rt_root;
    cd.CS = {kRtaoCs, sizeof kRtaoCs};
    if (FAILED(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&rt_pso)))) {
        log(Log::Error, "renderer: RFOM_RTAO compute pipeline failed");
        return false;
    }
    cd.CS = {kRtshadowCs, sizeof kRtshadowCs};
    if (FAILED(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&rts_pso)))) {
        log(Log::Error, "renderer: RFOM_RTSHADOW compute pipeline failed");
        return false;
    }
    cd.CS = {kRtreflectCs, sizeof kRtreflectCs};
    D3D12_COMPUTE_PIPELINE_STATE_DESC bd = cd;
    bd.CS = {kRtreflectBlurCs, sizeof kRtreflectBlurCs};
    if (FAILED(dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&rtr_pso))) || FAILED(dev->CreateComputePipelineState(&bd, IID_PPV_ARGS(&rtr_blur_pso)))) {
        log(Log::Error, "renderer: RFOM_RTREFLECT compute pipeline failed");
        return false;
    }
    // RFOM_RTAO_VERTICES: the vertex store's size (6 M: ~1.5 M on R2's heaviest frames seen so far)
    const char* e = std::getenv("RFOM_RTAO_VERTICES");
    rt_vert_cap = e && std::atoi(e) > 0 ? u32(std::atoi(e)) : 6u << 20;
    // (RFOM_RTSHADOW: a second region of 12 bytes per vertex for the cut-out casters' (u, v, fade))
    rt_verts = rt_buffer(u64(rt_vert_cap) * (rtshadow ? 24 : 12), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    rt_idx_cap = rt_vert_cap * 2;
    rt_idx = buffer(D3D12_HEAP_TYPE_UPLOAD, u64(rt_idx_cap) * 4 * kSlots, D3D12_RESOURCE_STATE_GENERIC_READ);
    D3D12_RANGE none{0, 0};
    rt_idx->Map(0, &none, reinterpret_cast<void**>(&rt_idx_cpu));
    log(Log::Info, "renderer: ray tracing on (%s%s%s; DXR tier %u.%u, vertex store %u vertices)", rtao > 0 ? "RFOM_RTAO " : "", rtshadow ? "RFOM_RTSHADOW " : "",
        rtreflect ? "RFOM_RTREFLECT" : "",
        u32(o5.RaytracingTier) / 10, u32(o5.RaytracingTier) % 10, rt_vert_cap);
    return true;
#endif
}

// A default-heap buffer with unordered access (vertex store, acceleration structures, scratch).
Tracked Renderer::Impl::rt_buffer(u64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Tracked t;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&t.res))))
        fatal("renderer: cannot allocate a %llu-byte ray-tracing buffer", (unsigned long long)size);
    t.state = state;
    return t;
}

// RFOM_RTAO / RFOM_RTSHADOW: this frame's recorded draws on one depth surface (the scene's, or a
// shadow map's set `epoch`) as one bottom-level structure, a geometry per draw, rebuilt every frame
// (fast build), and a top-level structure with it as the only instance. One set of structures:
// each build replaces the previous one (the passes that read it are recorded in between).
bool Renderer::Impl::rt_build(const Surface* zs, u32 epoch, u32& geoms, u64& tris) {
    rt_descs.clear();
    tris = 0;
    if (rt_frame != frame) return false;
    const D3D12_GPU_VIRTUAL_ADDRESS vb = rt_verts.res->GetGPUVirtualAddress();
    for (const RtGeom& g : rt_geoms) {
        if (g.depth != zs || g.epoch != epoch) continue;
        D3D12_RAYTRACING_GEOMETRY_DESC d{};
        d.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        d.Flags = g.cut.srv ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;  // (cut-outs: alpha-tested per hit)
        d.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
        d.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        d.Triangles.IndexCount = g.indices;
        d.Triangles.VertexCount = g.vertices;
        d.Triangles.IndexBuffer = g.ib;
        d.Triangles.VertexBuffer = {vb + u64(g.base) * 12, 12};
        rt_descs.push_back(d);
        tris += g.indices / 3;
    }
    geoms = u32(rt_descs.size());
    if (rt_descs.empty()) return false;
    if (rt_built == zs && rt_built_epoch == epoch && rt_built_frame == frame) return true;  // (two passes reading one map)
    if (rt_blas.res) {  // the previous build's readers come first
        D3D12_RESOURCE_BARRIER pb[2]{};
        pb[0].Type = pb[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        pb[0].UAV.pResource = rt_blas.res;
        pb[1].UAV.pResource = rt_tlas.res;
        list->ResourceBarrier(2, pb);
    }
    rt_built = zs;
    rt_built_epoch = epoch;
    rt_built_frame = frame;
    barrier(rt_verts, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bl{};
    bl.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    bl.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    bl.NumDescs = geoms;
    bl.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    bl.pGeometryDescs = rt_descs.data();
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bp{}, tp{};
    dev5->GetRaytracingAccelerationStructurePrebuildInfo(&bl, &bp);
    Upload inst = upload(sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_RAYTRACING_INSTANCE_DESCS_BYTE_ALIGNMENT);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tl{};
    tl.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    tl.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    tl.NumDescs = 1;
    tl.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    tl.InstanceDescs = inst.gpu;
    dev5->GetRaytracingAccelerationStructurePrebuildInfo(&tl, &tp);
    // grown with headroom; the old buffers go when the GPU is done with this frame's lists
    auto grow = [&](Tracked& t, u64& have, u64 need, D3D12_RESOURCE_STATES state) {
        if (have >= need && t.res) return;
        if (t.res) retire(t.res);
        have = (need + need / 4 + 0xFFFF) & ~0xFFFFull;
        t = rt_buffer(have, state);
    };
    grow(rt_blas, rt_blas_size, bp.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    grow(rt_tlas, rt_tlas_size, tp.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    grow(rt_scratch, rt_scratch_size, std::max(bp.ScratchDataSizeInBytes, tp.ScratchDataSizeInBytes), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd{};
    bd.DestAccelerationStructureData = rt_blas.res->GetGPUVirtualAddress();
    bd.Inputs = bl;
    bd.ScratchAccelerationStructureData = rt_scratch.res->GetGPUVirtualAddress();
    list4->BuildRaytracingAccelerationStructure(&bd, 0, nullptr);
    D3D12_RESOURCE_BARRIER ub[2]{};
    ub[0].Type = ub[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ub[0].UAV.pResource = rt_blas.res;
    ub[1].UAV.pResource = rt_scratch.res;  // (the top-level build reuses it)
    list->ResourceBarrier(2, ub);
    D3D12_RAYTRACING_INSTANCE_DESC id{};
    id.Transform[0][0] = id.Transform[1][1] = id.Transform[2][2] = 1.0f;
    id.InstanceMask = 0xFF;
    id.AccelerationStructure = rt_blas.res->GetGPUVirtualAddress();
    std::memcpy(inst.cpu, &id, sizeof id);
    bd.DestAccelerationStructureData = rt_tlas.res->GetGPUVirtualAddress();
    bd.Inputs = tl;
    list4->BuildRaytracingAccelerationStructure(&bd, 0, nullptr);
    ub[0].UAV.pResource = rt_tlas.res;
    list->ResourceBarrier(1, ub);
    return true;
}

// RFOM_RTAO: the occlusion term into ssao_tex[0] (as SSAO's occlusion pass writes it). False:
// nothing recorded / traced (the caller runs SSAO's pass instead).
bool Renderer::Impl::rtao_trace(const Surface* zs, const float P[16], u32 aw, u32 ah, u32 dw, u32 dh) {
    if (!ssao_uav) return false;
    u32 geoms = 0;
    u64 tris = 0;
    static u64 traced_frames = 0, fallback_frames = 0, report_frame = 0;
    if (!rt_build(zs, 0, geoms, tris)) {
        static u32 logs = 0;
        if (logs++ < 3) log(Log::Info, "renderer: RTAO frame %llu: no scene draws recorded (%zu in all); SSAO instead", (unsigned long long)frame, rt_geoms.size());
        fallback_frames++;
        return false;
    }
    traced_frames++;
    if (frame >= report_frame + 600) {  // every ~10 s at 60 fps
        report_frame = frame;
        log(Log::Info, "renderer: RTAO frame %llu: %u draws, %llu triangles, %u vertices; %llu frames traced, %llu without recorded draws", (unsigned long long)frame,
            geoms, (unsigned long long)tris, rt_cursor, (unsigned long long)traced_frames, (unsigned long long)fallback_frames);
    }
    u32 table = ring_pos;
    if (table + 16 > (slot + 1) * (kSrvRing / kSlots)) return false;
    ring_pos += 16;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = srv_gpu->GetCPUDescriptorHandleForHeapStart();
    dst.ptr += size_t(table) * srv_inc;
    dev->CopyDescriptorsSimple(1, dst, cpu_srv(zs->srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    dst.ptr += srv_inc;
    for (u32 k = 0; k < 2; k++) {  // (t2, t3: unused here)
        dev->CopyDescriptorsSimple(1, dst, cpu_srv(0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        dst.ptr += srv_inc;
    }
    dev->CopyDescriptorsSimple(1, dst, cpu_srv(ssao_uav), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    struct { s32 size[4]; float proj[4]; float prm[4]; u32 misc[4]; } cb = {
        {s32(aw), s32(ah), s32(dw), s32(dh)}, {P[0], P[5], P[10], P[11]}, {rtao_radius, rtao_power, 300.0f, rtao_tmin}, {rtao_rays, 0, 0, 0}};
    Upload cbu = upload(256, 256);
    std::memcpy(cbu.cpu, &cb, sizeof cb);
    Surface& z = const_cast<Surface&>(*zs);
    barrier(z.t, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(ssao_tex[0].t, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    invalidate_draw_state();
    list->SetComputeRootSignature(rt_root);
    list->SetPipelineState(rt_pso);
    list->SetComputeRootConstantBufferView(0, cbu.gpu);
    list->SetComputeRootShaderResourceView(1, rt_tlas.res->GetGPUVirtualAddress());
    D3D12_GPU_DESCRIPTOR_HANDLE gt = srv_gpu->GetGPUDescriptorHandleForHeapStart();
    gt.ptr += u64(table) * srv_inc;
    list->SetComputeRootDescriptorTable(2, gt);
    list->Dispatch((aw + 7) / 8, (ah + 7) / 8, 1);
    static u32 logs = 0;
    if (logs++ < 3)
        log(Log::Info, "renderer: RTAO frame %llu: %u draws, %llu triangles, %u vertices traced at %ux%u", (unsigned long long)frame, geoms,
            (unsigned long long)tris, rt_cursor, aw, ah);
    return true;
}

// RFOM_RTSHADOW: the coordinate target (RGBA32F, render target) and the visibility (R8G8, UAV),
// the size of the light pass's target. False if they cannot be made (the passes keep the game's
// look-up from then on). R2 traces passes of two sizes in a frame (the 1280-wide light buffer, the
// 2560-wide AA scene): each size keeps its own set (rts_spare), they used to be made again at every
// switch (thousands of times a run, 2 x 260 MB at 4K).
bool Renderer::Impl::rts_targets(u32 w, u32 h) {
    if (rts_failed) return false;
    if (rts_w == w && rts_h == h && rts_coord.t.res) return true;
    auto swap_current = [&](RtsSet& s) {
        std::swap(s.coord, rts_coord);
        std::swap(s.vis, rts_vis);
        std::swap(s.vis_uav, rts_vis_uav);
        std::swap(s.w, rts_w);
        std::swap(s.h, rts_h);
    };
    for (RtsSet& s : rts_spare)
        if (s.w == w && s.h == h) {
            swap_current(s);
            return true;
        }
    if (rts_coord.t.res) {  // the current set waits for its size to come back (at most 3 wait)
        if (rts_spare.size() >= 3) {
            RtsSet& old = rts_spare.front();
            for (SsaoTarget* t : {&old.coord, &old.vis}) {
                if (!t->t.res) continue;
                retire(t->t.res);
                if (t == &old.coord) rtv_free.push_back(t->rtv_slot);
                srv_free.push_back(t->srv);
            }
            srv_free.push_back(old.vis_uav);
            rts_spare.erase(rts_spare.begin());
        }
        rts_spare.emplace_back();
        swap_current(rts_spare.back());
    }
    rts_coord = rts_vis = SsaoTarget{};
    rts_vis_uav = 0;
    if (rtv_free.empty() && rtv_next >= kRtvs) evict(color_surfaces, true);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    bool ok = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rts_coord.t.res)));
    d.Format = DXGI_FORMAT_R8G8_UNORM;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ok = ok && SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&rts_vis.t.res)));
    if (!ok) {
        log(Log::Error, "renderer: RFOM_RTSHADOW target allocation failed");
        rts_failed = true;
        return false;
    }
    rts_coord.t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    rts_vis.t.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    rts_coord.rtv_slot = !rtv_free.empty() ? rtv_free.back() : rtv_next++;
    if (!rtv_free.empty()) rtv_free.pop_back();
    rts_coord.rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    rts_coord.rtv.ptr += size_t(rts_coord.rtv_slot) * rtv_inc;
    dev->CreateRenderTargetView(rts_coord.t.res, nullptr, rts_coord.rtv);
    rts_coord.srv = alloc_srv();
    dev->CreateShaderResourceView(rts_coord.t.res, nullptr, cpu_srv(rts_coord.srv));
    rts_vis.srv = alloc_srv();
    dev->CreateShaderResourceView(rts_vis.t.res, nullptr, cpu_srv(rts_vis.srv));
    rts_vis_uav = alloc_srv();
    dev->CreateUnorderedAccessView(rts_vis.t.res, nullptr, nullptr, cpu_srv(rts_vis_uav));
    view_epoch++;
    rts_w = w;
    rts_h = h;
    log(Log::Info, "renderer: RFOM_RTSHADOW on: shadow-map passes traced at %ux%u (%u rays, softness %g, bias x%g)", w, h, rts_rays, rts_soft, rts_bias);
    return true;
}

// RFOM_RTSHADOW: the visibility of each pixel of rts_coord toward the light of `map` (step 2 of a
// light pass; the caller recorded step 1 and restores its own state afterwards).
void Renderer::Impl::rtshadow_trace(const Surface* map, Surface* zs, const Surface* colour, u32 w, u32 h, const float map_scale[4]) {
    RtsMap& m = rts_maps[map];
    m.consumed = true;
    u32 geoms = 0;
    u64 tris = 0;
    const bool built = rt_build(map, m.epoch, geoms, tris);
    u32 table = ring_pos;
    if (table + 16 + kRtCutTextures > (slot + 1) * (kSrvRing / kSlots)) return;  // (the visibility keeps its last contents)
    ring_pos += 16 + kRtCutTextures;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = srv_gpu->GetCPUDescriptorHandleForHeapStart();
    // cut-out casters: per geometry (in the structure's order) where its vertices and indices are and
    // how its alpha is tested; their textures in the table after the first 16 descriptors
    struct Geo { u32 base, ib, tex, remap, layout, biased, func, quant; float ref, sx, sy, pad; };
    Upload gi = upload(sizeof(Geo) * std::max(1u, geoms), 256);
    u32 ntex = 0, cuts = 0;
    {
        std::unordered_map<u32, u32> slot_of;
        Geo* out = reinterpret_cast<Geo*>(gi.cpu);
        D3D12_CPU_DESCRIPTOR_HANDLE td = dst;
        td.ptr += size_t(table + 16) * srv_inc;
        for (const RtGeom& g : rt_geoms) {
            if (g.depth != map || g.epoch != m.epoch) continue;
            Geo e{g.base, u32(g.ib - rt_idx->GetGPUVirtualAddress()), ~0u, g.cut.remap, g.cut.layout, g.cut.biased, g.cut.func, g.cut.quant,
                  g.cut.ref, g.cut.sx, g.cut.sy, 0.0f};
            if (g.cut.srv) {
                cuts++;
                auto [it, fresh] = slot_of.try_emplace(g.cut.srv, ntex);
                if (fresh && ntex < kRtCutTextures) {
                    D3D12_CPU_DESCRIPTOR_HANDLE d1 = td;
                    d1.ptr += size_t(ntex) * srv_inc;
                    dev->CopyDescriptorsSimple(1, d1, cpu_srv(g.cut.srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    ntex++;
                }
                if (it->second < kRtCutTextures) e.tex = it->second;
            }
            *out++ = e;
        }
        for (u32 k = ntex; k < kRtCutTextures; k++) {  // (the rest of the table: null views)
            D3D12_CPU_DESCRIPTOR_HANDLE d1 = td;
            d1.ptr += size_t(k) * srv_inc;
            dev->CopyDescriptorsSimple(1, d1, cpu_srv(0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    }
    dst.ptr += size_t(table) * srv_inc;
    // RFOM_RTSHADOW_DEBUG=1/2/3 (debugging): the pass's look-ups return the map coordinate u / v / depth;
    // =4: shadowed pixels show which caster draw blocks the ray ((k + 1) / 32, the map's k-th draw; logged)
    static const s32 debug_view = [] { const char* e = std::getenv("RFOM_RTSHADOW_DEBUG"); return e ? std::clamp(std::atoi(e), 0, 4) : 0; }();
    if (debug_view == 4) {
        std::string s;
        for (const RtGeom& g : rt_geoms)
            if (g.depth == map && g.epoch == m.epoch) s += fmt_text(" %u", g.draw);
        log(Log::Info, "renderer: RTSHADOW map @%08X caster draws:%s", map->address, s.c_str());
    }
    // the first-person weapon (nearer than this) keeps the game's look-up: needs the pass's depth
    // (the scene's) and this frame's projection
    const bool near_ok = rts_near > 0.0f && rts_proj_frame == frame && zs && zs->format == 2 && zs->width == colour->width &&
                         zs->height == colour->height && zs->scale == colour->scale;
    dev->CopyDescriptorsSimple(1, dst, cpu_srv(rts_coord.srv), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    dst.ptr += srv_inc;
    dev->CopyDescriptorsSimple(1, dst, cpu_srv(near_ok ? zs->srv : 0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    dst.ptr += srv_inc;
    // (t3: the game's map itself: near its own occluders, self-shadowing, the pass keeps its look-up)
    Surface& mapw = const_cast<Surface&>(*map);
    const bool map_ok = rts_contact > 0.0f && map->srv;
    dev->CopyDescriptorsSimple(1, dst, cpu_srv(map_ok ? map->srv : 0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    dst.ptr += srv_inc;
    dev->CopyDescriptorsSimple(1, dst, cpu_srv(rts_vis_uav), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (map_ok) barrier(mapw.t, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (near_ok) barrier(zs->t, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    // (no casters: a bias past the far plane keeps every ray from starting, all lit)
    struct { s32 size[4]; float prm[4]; float proj[4]; float mapsc[4]; } cb = {
        {s32(w), s32(h), s32(rts_rays), debug_view},
        {built ? std::max(m.bias * rts_bias, 1e-5f) : 2.0f, m.slope * rts_bias, 1.0f / float(std::max(1u, map->width)), rts_soft},
        {rts_P[10], rts_P[11], near_ok ? rts_near : 0.0f, map_ok ? rts_contact : 0.0f},
        {map_scale[0], map_scale[1], 0.0f, 0.0f}};
    Upload cbu = upload(256, 256);
    std::memcpy(cbu.cpu, &cb, sizeof cb);
    barrier(rts_coord.t, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(rts_vis.t, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetComputeRootSignature(rt_root);
    list->SetPipelineState(rts_pso);
    list->SetComputeRootConstantBufferView(0, cbu.gpu);
    list->SetComputeRootShaderResourceView(1, rt_tlas.res ? rt_tlas.res->GetGPUVirtualAddress() : 0);
    D3D12_GPU_DESCRIPTOR_HANDLE gt = srv_gpu->GetGPUDescriptorHandleForHeapStart();
    gt.ptr += u64(table) * srv_inc;
    list->SetComputeRootDescriptorTable(2, gt);
    barrier(rt_verts, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    list->SetComputeRootShaderResourceView(3, gi.gpu);
    list->SetComputeRootShaderResourceView(4, rt_idx->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(5, rt_verts.res->GetGPUVirtualAddress() + u64(rt_vert_cap) * 12);
    D3D12_GPU_DESCRIPTOR_HANDLE tt = gt;
    tt.ptr += u64(16) * srv_inc;
    list->SetComputeRootDescriptorTable(6, tt);
    list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    state_cache.pso = nullptr;  // (the graphics pipeline is set again by the caller)
    rts_passes++;
    static u32 logs = 0;
    if (logs++ < 6 || frame >= rts_report + 600) {
        rts_report = frame;
        log(Log::Info, "renderer: RTSHADOW frame %llu draw %llu: map @%08X %ux%u, %u caster draws (%u cut-outs, %u textures), %llu triangles, bias %g + %g x slope (%llu passes traced)",
            (unsigned long long)frame, (unsigned long long)frame_draws, map->address, map->width, map->height, geoms, cuts, ntex, (unsigned long long)tris, m.bias, m.slope,
            (unsigned long long)rts_passes);
    }
}

// RFOM_RTREFLECT: the ray target (RGBA32F, render target, the size of the water's target; cleared
// once: stamp 0 is older than any frame's) and the grid's raw / intermediate / blurred colour
// (RGBA16F, UAV). False if they cannot be made (the water keeps the game's look-up).
bool Renderer::Impl::rtr_targets(u32 w, u32 h, u32 gw, u32 gh) {
    if (rtr_failed) return false;
    if (rtr_w == w && rtr_h == h && rtr_gw == gw && rtr_gh == gh && rtr_dir.t.res) return true;
    // the other size's set (kept from the last switch): swap it in; otherwise park the current set
    // as the spare (its old spare is released below) and allocate
    if (rtr_spare.w == w && rtr_spare.h == h && rtr_spare.gw == gw && rtr_spare.gh == gh && rtr_spare.dir.t.res) {
        rtr_swap_spare();
        return true;
    }
    if (rtr_dir.t.res) rtr_swap_spare();
    for (SsaoTarget* t : {&rtr_dir, &rtr_raw, &rtr_tmp, &rtr_col}) {
        if (!t->t.res) continue;
        retire(t->t.res);
        if (t == &rtr_dir) rtv_free.push_back(t->rtv_slot);
        srv_free.push_back(t->srv);
        *t = SsaoTarget{};
    }
    for (u32* u : {&rtr_raw_uav, &rtr_tmp_uav, &rtr_col_uav}) {
        if (*u) srv_free.push_back(*u);
        *u = 0;
    }
    if (rtv_free.empty() && rtv_next >= kRtvs) evict(color_surfaces, true);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    bool ok = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtr_dir.t.res)));
    d.Width = gw;
    d.Height = gh;
    d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    for (SsaoTarget* t : {&rtr_raw, &rtr_tmp, &rtr_col})
        ok = ok && SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&t->t.res)));
    if (!ok) {
        log(Log::Error, "renderer: RFOM_RTREFLECT target allocation failed");
        rtr_failed = true;
        return false;
    }
    rtr_dir.t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    rtr_raw.t.state = rtr_tmp.t.state = rtr_col.t.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    rtr_dir.rtv_slot = !rtv_free.empty() ? rtv_free.back() : rtv_next++;
    if (!rtv_free.empty()) rtv_free.pop_back();
    rtr_dir.rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    rtr_dir.rtv.ptr += size_t(rtr_dir.rtv_slot) * rtv_inc;
    dev->CreateRenderTargetView(rtr_dir.t.res, nullptr, rtr_dir.rtv);
    const float zero[4] = {};
    list->ClearRenderTargetView(rtr_dir.rtv, zero, 0, nullptr);
    rtr_dir.srv = alloc_srv();
    dev->CreateShaderResourceView(rtr_dir.t.res, nullptr, cpu_srv(rtr_dir.srv));
    for (auto [t, u] : {std::pair{&rtr_raw, &rtr_raw_uav}, std::pair{&rtr_tmp, &rtr_tmp_uav}, std::pair{&rtr_col, &rtr_col_uav}}) {
        t->srv = alloc_srv();
        dev->CreateShaderResourceView(t->t.res, nullptr, cpu_srv(t->srv));
        *u = alloc_srv();
        dev->CreateUnorderedAccessView(t->t.res, nullptr, nullptr, cpu_srv(*u));
    }
    view_epoch++;
    rtr_w = w;
    rtr_h = h;
    rtr_gw = gw;
    rtr_gh = gh;
    log(Log::Info, "renderer: RFOM_RTREFLECT on: water reflections traced on a %ux%u grid for %ux%u (strength %g, rays up to %g world units, ripples x%g)", gw, gh,
        w, h, rtr_strength, rtr_dist, rtr_ripple);
    return true;
}

// RFOM_RTREFLECT: the colour each new ray of rtr_dir hits, on the grid, then blurred (step 2 of a
// water draw; the caller recorded step 1 and restores its own state afterwards). `w` x `h`: the
// scene's surface pixels, `step_x` x `step_y` of them per grid cell; `stamp`: the draw's.
void Renderer::Impl::rtreflect_trace(Surface* zs, Surface* colour, u32 w, u32 h, u32 step_x, u32 step_y, u32 stamp) {
    u32 geoms = 0;
    u64 tris = 0;
    const bool built = rt_build(zs, 0, geoms, tris);
    u32 table = ring_pos;
    if (table + 16 > (slot + 1) * (kSrvRing / kSlots)) return;  // (the colour keeps its last contents)
    ring_pos += 16;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = srv_gpu->GetCPUDescriptorHandleForHeapStart();
    dst.ptr += size_t(table) * srv_inc;
    // three tables of four: the trace (into rtr_raw), the horizontal blur (into rtr_tmp), the vertical one (into rtr_col)
    for (u32 s : {rtr_dir.srv, zs->srv, colour->srv, rtr_raw_uav, 0u, rtr_raw.srv, 0u, rtr_tmp_uav, 0u, rtr_tmp.srv, 0u, rtr_col_uav}) {
        dev->CopyDescriptorsSimple(1, dst, cpu_srv(s), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        dst.ptr += srv_inc;
    }
    // RFOM_RTREFLECT_DEBUG=1 (debugging): the water shows what each ray found (green: the hit's colour
    // used, red: hidden on screen or facing away, blue: off screen / the weapon, black: nothing);
    // =2: the ray directions; =3: the hit's screen position (red, green) and distance / 20 (blue)
    static const s32 debug_view = [] {
        const char* e = std::getenv("RFOM_RTREFLECT_DEBUG");
        const s32 v = e ? std::clamp(std::atoi(e), 0, 5) : 0;
        return v >= 4 ? 2 : v;
    }();
    struct { s32 size[4]; float proj[4]; float prm[4]; float cam[4]; s32 misc[4]; } cb = {
        {s32(rtr_gw), s32(rtr_gh), s32(step_x), s32(step_y)},
        // (hits nearer than 1 m: the first-person weapon, drawn with its own projection, keep the game's look-up)
        {rts_P[10], rts_P[11], 0.02f, 1.0f},
        {rtr_dist, 0.02f, 0.03f, rtr_strength},
        {rts_P[0], rts_P[5], float(stamp), float(rtr_first)},
        {s32(w), s32(h), debug_view, built ? 1 : 0}};
    Upload cbu = upload(256, 256);
    std::memcpy(cbu.cpu, &cb, sizeof cb);
    barrier(rtr_dir.t, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(zs->t, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(colour->t, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(rtr_raw.t, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetComputeRootSignature(rt_root);
    list->SetPipelineState(rtr_pso);
    list->SetComputeRootConstantBufferView(0, cbu.gpu);
    list->SetComputeRootShaderResourceView(1, rt_tlas.res ? rt_tlas.res->GetGPUVirtualAddress() : 0);
    D3D12_GPU_DESCRIPTOR_HANDLE gt = srv_gpu->GetGPUDescriptorHandleForHeapStart();
    gt.ptr += u64(table) * srv_inc;
    list->SetComputeRootDescriptorTable(2, gt);
    list->Dispatch((rtr_gw + 7) / 8, (rtr_gh + 7) / 8, 1);
    // the blur: 9 taps a cell apart, horizontally then vertically (the debug views: none)
    list->SetPipelineState(rtr_blur_pso);
    for (u32 pass = 0; pass < 2; pass++) {
        Tracked& from = pass == 0 ? rtr_raw.t : rtr_tmp.t;
        Tracked& to = pass == 0 ? rtr_tmp.t : rtr_col.t;
        barrier(from, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(to, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const s32 bc[4] = {s32(rtr_gw), s32(rtr_gh), debug_view == 0 && pass == 0 ? 1 : 0, debug_view == 0 && pass == 1 ? 1 : 0};
        Upload bu = upload(256, 256);
        std::memcpy(bu.cpu, bc, sizeof bc);
        list->SetComputeRootConstantBufferView(0, bu.gpu);
        D3D12_GPU_DESCRIPTOR_HANDLE bt = gt;
        bt.ptr += u64(4 + 4 * pass) * srv_inc;
        list->SetComputeRootDescriptorTable(2, bt);
        list->Dispatch((rtr_gw + 7) / 8, (rtr_gh + 7) / 8, 1);
    }
    state_cache.pso = nullptr;  // (the graphics pipeline is set again by the caller)
    rtr_draws++;
    static u32 logs = 0;
    if (logs++ < 4 || frame >= rtr_report + 600) {
        rtr_report = frame;
        log(Log::Info, "renderer: RTREFLECT frame %llu draw %llu: %u scene draws, %llu triangles%s (%llu water draws traced)", (unsigned long long)frame,
            (unsigned long long)frame_draws, geoms, (unsigned long long)tris, built ? "" : " (none recorded: the game's reflection)",
            (unsigned long long)rtr_draws);
    }
}

// RFOM_SSAO, written for this project: (1) AO at half the GPU resolution (logical size at 1x):
// view-space positions from the depth buffer and the projection (z = P23 / (d - P22), x / y from
// P00 / P11), the normal from the nearer neighbours, 12 samples on a spiral inside a disc of
// RFOM_SSAO_RADIUS world units (rotated per pixel), each occluding by the cosine of its direction to
// the normal minus a bias, fading out with distance; (2) two depth-aware 9-tap blurs; (3) a
// depth-aware upsample that multiplies the scene's RGB (its alpha, which the bloom's bright pass
// reads, stays). Sky / far pixels (beyond 300 units) are left alone.
void Renderer::Impl::ssao_pass(Core& c, const Targets& tg, const float* proj) {
    ssao_frame = frame;
    if (ssao_failed) return;
    Surface* zs = tg.depth;
    Surface* cs = tg.color[0];
    float P[16];
    if (proj) std::memcpy(P, proj, sizeof P);
    else if (!scene_projection(c, P)) return;
    if (!ssao_ao_pso) {
        static const char* kCommon = R"(Texture2D<float> depth : register(t1);
cbuffer Ssao : register(b2) { int4 size; float4 proj; float4 prm; int4 dir; };
float lin(float d) { return proj.w / (d - proj.z); }
)";
        static const std::string kAo = std::string(kCommon) + R"(float3 vpos(float2 uv)
{
    int2 q = clamp(int2(uv * float2(size.zw)), int2(0, 0), size.zw - 1);
    float z = lin(depth.Load(int3(q, 0)));
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return float3(ndc * z / proj.xy, z);
}
float2 main(float4 pos : SV_Position) : SV_Target
{
    float2 px = 1.0 / float2(size.xy);
    float2 uv = pos.xy * px;
    float3 p = vpos(uv);
    if (!(p.z > 0.0) || p.z > prm.z) return float2(1.0, 1e6);
    float3 l = vpos(uv - float2(px.x, 0.0)), r = vpos(uv + float2(px.x, 0.0));
    float3 u = vpos(uv - float2(0.0, px.y)), b = vpos(uv + float2(0.0, px.y));
    float3 dx = abs(r.z - p.z) < abs(p.z - l.z) ? r - p : p - l;
    float3 dy = abs(b.z - p.z) < abs(p.z - u.z) ? b - p : p - u;
    float3 n = normalize(cross(dx, dy));
    if (dot(n, p) > 0.0) n = -n;
    float R = prm.x;
    float2 ruv = 0.5 * R / p.z * abs(proj.xy);
    if (ruv.y * float(size.y) < 2.0) return float2(1.0, p.z);
    ruv *= min(1.0, 0.05 / ruv.y);  // close surfaces: a disc larger than this showed the sample pattern as stripes
    float ang = 6.2831853 * frac(52.9829189 * frac(dot(pos.xy, float2(0.06711056, 0.00583715))));
    float occ = 0.0;
    [unroll] for (int i = 0; i < 12; i++) {
        float t = (float(i) + 0.5) / 12.0;
        float a = ang + float(i) * 2.3999632;
        float3 v = vpos(uv + float2(cos(a), sin(a)) * sqrt(t) * ruv) - p;
        float vv = dot(v, v);
        occ += saturate(1.0 - vv / (R * R)) * max(0.0, dot(v, n) * rsqrt(vv + 1e-6) - 0.1);
    }
    return float2(saturate(1.0 - occ * (2.0 / 12.0)), p.z);
}
)";
        static const char* kBlur = R"(Texture2D<float2> src : register(t1);
cbuffer Ssao : register(b2) { int4 size; float4 proj; float4 prm; int4 dir; };
float2 main(float4 pos : SV_Position) : SV_Target
{
    int2 q = int2(pos.xy);
    float2 c = src.Load(int3(q, 0));
    float s = c.x, w = 1.0;
    [unroll] for (int k = -8; k <= 8; k++) {
        if (k == 0) continue;
        float2 v = src.Load(int3(clamp(q + dir.xy * k, int2(0, 0), size.xy - 1), 0));
        float wk = exp(-float(k * k) / 32.0) * saturate(1.0 - abs(v.y - c.y) / (0.05 * c.y + 0.01));
        s += v.x * wk;
        w += wk;
    }
    return float2(s / w, c.y);
}
)";
        static const std::string kApply = std::string(kCommon) + R"(Texture2D<float2> aot : register(t2);
float4 main(float4 pos : SV_Position) : SV_Target
{
    float2 uv = pos.xy / float2(dir.zw);
    float z = lin(depth.Load(int3(clamp(int2(uv * float2(size.zw)), int2(0, 0), size.zw - 1), 0)));
    float2 f = uv * float2(size.xy) - 0.5;
    int2 i0 = int2(floor(f));
    float2 t = f - floor(f);
    float s = 0.0, w = 0.0;
    [unroll] for (int k = 0; k < 4; k++) {
        int2 o = int2(k & 1, k >> 1);
        float2 v = aot.Load(int3(clamp(i0 + o, int2(0, 0), size.xy - 1), 0));
        float wb = (o.x != 0 ? t.x : 1.0 - t.x) * (o.y != 0 ? t.y : 1.0 - t.y);
        float wz = 1.0 / (0.001 + abs(v.y - z) / max(z, 0.01));
        s += v.x * wb * wz;
        w += wb * wz;
    }
    float a = lerp(1.0, w > 0.0 ? s / w : 1.0, prm.y);
    // (no occlusion where anything above is not a number: a far plane at infinity makes the sky's
    // depth infinite, and one NaN multiplied the whole frame to black)
    if (!(a >= 0.0 && a <= 1.0)) a = 1.0;
    return float4(a, a, a, 1.0);
}
)";
        ssao_ao_pso = fs_pipeline(kAo.c_str(), "SSAO occlusion pass", DXGI_FORMAT_R16G16_FLOAT, false);
        ssao_blur_pso = ssao_ao_pso ? fs_pipeline(kBlur, "SSAO blur pass", DXGI_FORMAT_R16G16_FLOAT, false) : nullptr;
        // RFOM_SSAO_DEBUG=1 (debugging): the scene shows the occlusion term itself (grey); =2: unblurred
        static const bool debug_view = std::getenv("RFOM_SSAO_DEBUG") != nullptr;
        ssao_apply_pso = ssao_blur_pso ? fs_pipeline(kApply.c_str(), "SSAO (RFOM_SSAO)", DXGI_FORMAT_B8G8R8A8_UNORM, !debug_view) : nullptr;
        if (!ssao_apply_pso) {
            ssao_failed = true;
            return;
        }
        if (rtao_on()) log(Log::Info, "renderer: RTAO strength %.2f, %u rays of %.2f world units", rtao, rtao_rays, rtao_radius);
        else log(Log::Info, "renderer: SSAO strength %.2f, radius %.2f", rtao > 0 ? rtao : ssao, ssao_radius);
    }
    const u32 n = zs->scale, dw = zs->width * n, dh = zs->height * n;
    const u32 cw = cs->width * cs->scale, ch = cs->height * cs->scale;
    const u32 div = n;  // AO at the logical resolution: at scale 3 a half-resolution grid gave horizontal bands on floors (owner capture 7109)
    const u32 aw = zs->width / std::max(1u, tg.sx) * n / div, ah = zs->height / std::max(1u, tg.sy) * n / div;
    if (aw == 0 || ah == 0) return;
    if (ssao_w != aw || ssao_h != ah) {
        for (SsaoTarget& t : ssao_tex) {
            if (t.t.res) {
                retire(t.t.res);
                rtv_free.push_back(t.rtv_slot);
                srv_free.push_back(t.srv);
                t = SsaoTarget{};
            }
            if (rtv_free.empty() && rtv_next >= kRtvs) evict(color_surfaces, true);
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = aw;
            d.Height = ah;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R16G16_FLOAT;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | (rtao_on() ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&t.t.res)))) {
                log(Log::Error, "renderer: SSAO target allocation failed");
                ssao_failed = true;
                return;
            }
            t.t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            t.rtv_slot = !rtv_free.empty() ? rtv_free.back() : rtv_next++;
            if (!rtv_free.empty()) rtv_free.pop_back();
            t.rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
            t.rtv.ptr += size_t(t.rtv_slot) * rtv_inc;
            dev->CreateRenderTargetView(t.t.res, nullptr, t.rtv);
            t.srv = alloc_srv();
            dev->CreateShaderResourceView(t.t.res, nullptr, cpu_srv(t.srv));
        }
        if (rtao_on()) {
            if (ssao_uav) srv_free.push_back(ssao_uav);
            ssao_uav = alloc_srv();
            dev->CreateUnorderedAccessView(ssao_tex[0].t.res, nullptr, nullptr, cpu_srv(ssao_uav));
        }
        view_epoch++;
        ssao_w = aw;
        ssao_h = ah;
    }
    const float strength = rtao > 0 ? rtao : ssao;  // (RFOM_RTAO without ray tracing: SSAO at its strength)
    struct { s32 size[4]; float proj[4]; float prm[4]; s32 dir[4]; } cb = {
        {s32(aw), s32(ah), s32(dw), s32(dh)}, {P[0], P[5], P[10], P[11]}, {ssao_radius, strength, 300.0f, 0.0f}, {0, 0, s32(cw), s32(ch)}};
    ts_mark(1);
    const bool traced = rtao_on() && rtao_trace(zs, P, aw, ah, dw, dh);
    ts_mark(ts_cur);
    if (!traced) {
        barrier(zs->t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        barrier(ssao_tex[0].t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!fs_pass(ssao_ao_pso, ssao_tex[0].rtv, aw, ah, &zs->srv, 1, &cb, sizeof cb)) return;
    }
    barrier(zs->t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    static const bool no_blur = [] { const char* e = std::getenv("RFOM_SSAO_DEBUG"); return e && *e == '2'; }();
    for (int pass = 0; pass < (no_blur ? 0 : 2); pass++) {  // horizontal 0 -> 1, vertical 1 -> 0
        SsaoTarget& from = ssao_tex[pass];
        SsaoTarget& to = ssao_tex[1 - pass];
        cb.dir[0] = pass == 0 ? 1 : 0;
        cb.dir[1] = pass == 0 ? 0 : 1;
        barrier(from.t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        barrier(to.t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!fs_pass(ssao_blur_pso, to.rtv, aw, ah, &from.srv, 1, &cb, sizeof cb)) return;
    }
    barrier(ssao_tex[0].t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(cs->t, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const u32 srvs[2] = {zs->srv, ssao_tex[0].srv};
    const bool applied = fs_pass(ssao_apply_pso, cs->view, cw, ch, srvs, 2, &cb, sizeof cb);
    static u32 logs = 0;
    if (logs++ < 3)
        log(Log::Info, "renderer: %s frame %llu before draw %llu%s: depth %ux%u (format %u, x%u) -> AO %ux%u, colour %ux%u (fmt %u); P %g %g %g %g; applied %d",
            traced ? "RTAO" : "SSAO", (unsigned long long)frame, (unsigned long long)frame_draws, proj ? " (end of the material pass)" : "", dw, dh, zs->format, n, aw, ah, cw, ch, cs->format, P[0], P[5], P[10], P[11], int(applied));
}

void Renderer::Impl::post_pass(Surface& s, ID3D12PipelineState* pso, float param) {
    const u32 pw = s.width * s.scale, ph = s.height * s.scale;
    PostAaCopy* cp = copy_surface(s);
    if (!cp) return;
    struct { s32 size[4]; float param[4]; } cb = {{s32(pw), s32(ph), 0, 0}, {param, 0, 0, 0}};
    fs_pass(pso, s.view, pw, ph, &cp->srv, 1, &cb, sizeof cb);
}

// A copy of the colour surface as it is now (read by a pass that writes the surface itself); the
// surface is left as the render target.
Renderer::Impl::PostAaCopy* Renderer::Impl::copy_surface(Surface& s) {
    const D3D12_RESOURCE_DESC sd = s.t.res->GetDesc();  // CopyResource needs the backing texture's exact size
    const u32 pw = u32(sd.Width), ph = sd.Height;
    PostAaCopy& cp = post_aa_copies[&s];
    // CopyResource needs the same format (depth: the typeless resource format, read as depth)
    const DXGI_FORMAT fmt = s.depth ? sd.Format : s.dxgi != DXGI_FORMAT_UNKNOWN ? s.dxgi : DXGI_FORMAT_B8G8R8A8_UNORM;
    if (cp.t.res) {
        D3D12_RESOURCE_DESC have = cp.t.res->GetDesc();
        if (have.Width != pw || have.Height != ph || have.Format != fmt) {  // another surface now at this node: start over
            retire(cp.t.res);
            srv_free.push_back(cp.srv);
            cp = PostAaCopy{};
        }
    }
    if (!cp.t.res) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = pw;
        d.Height = ph;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = fmt;
        d.SampleDesc.Count = 1;
        if (s.depth) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;  // (same kind as the source for the copy)
        D3D12_CLEAR_VALUE cv{s.dxgi};
        cv.DepthStencil = {1.0f, 0};
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, s.depth ? &cv : nullptr, IID_PPV_ARGS(&cp.t.res)))) {
            post_aa_copies.erase(&s);
            return nullptr;
        }
        cp.t.state = D3D12_RESOURCE_STATE_COPY_DEST;
        cp.srv = alloc_srv();
        if (s.depth) {
            D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
            vd.Format = s.format == 1 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MipLevels = 1;
            dev->CreateShaderResourceView(cp.t.res, &vd, cpu_srv(cp.srv));
        } else
            dev->CreateShaderResourceView(cp.t.res, nullptr, cpu_srv(cp.srv));
    }
    barrier(s.t, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(cp.t, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(cp.t.res, s.t.res);
    barrier(cp.t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    barrier(s.t, s.depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET);
    return &cp;
}

void Renderer::Impl::draw(Core& c, const DrawCall& d) {
    watch(c);
    begin_frame();
    collect();
    // RFOM_DRAW_LIMIT=n (debugging): only the frame's first n draws
    static const u64 limit = std::getenv("RFOM_DRAW_LIMIT") ? std::strtoull(std::getenv("RFOM_DRAW_LIMIT"), nullptr, 0) : ~0ull;
    // RFOM_DRAW_LIMIT_FRAME=<renderer frame> (debugging): the limit applies to that frame only (a replay of a sequence: the frames
    // before it run whole, so passes late in the previous frame are there)
    static const u64 limit_frame = std::getenv("RFOM_DRAW_LIMIT_FRAME") ? std::strtoull(std::getenv("RFOM_DRAW_LIMIT_FRAME"), nullptr, 0) : ~0ull;
    // RFOM_DRAW_RANGE=a:b (debugging): only draws a..b of the frame (1-based)
    static u64 range_a = 0, range_b = ~0ull;
    static bool range_init = [] {
        if (const char* e = std::getenv("RFOM_DRAW_RANGE")) std::sscanf(e, "%llu:%llu", &range_a, &range_b);
        return true;
    }();
    (void)range_init;
    // RFOM_DRAW_SKIP=a:b (debugging): draws a..b of the frame are left out (bisecting what breaks a picture)
    static u64 skip_a = ~0ull, skip_b = 0;
    static bool skip_init = [] {
        if (const char* e = std::getenv("RFOM_DRAW_SKIP")) std::sscanf(e, "%llu:%llu", &skip_a, &skip_b);
        return true;
    }();
    (void)skip_init;
    if ((++frame_draws > limit && (limit_frame == ~0ull || frame == limit_frame)) || frame_draws < range_a || frame_draws > range_b) return;
    if (frame_draws >= skip_a && frame_draws <= skip_b) return;
    if (RFOM_UNLIKELY(ts_per_draw())) ts_draw_mark(u32(frame_draws));
    std::string why;
    auto skip = [&](const std::string& w) {
        skipped++;
        if (skip_reasons[w]++ == 0 && w != kCompiling && events_on()) {  // (a reason the first time)
            std::string q = w;
            for (char& ch : q) if (ch == '"' || ch == '\\') ch = '\'';
            event("render_skip", "\"reason\":\"%s\",\"draw\":%llu", q.c_str(), (unsigned long long)frame_draws);
            event_capture();
        }
        occ_skipped();  // (not drawn: the open occlusion segment counts as visible)
        if (w != kCompiling) note(w);
        if (debug) {
            std::string units;
            for (u32 u = 0; u < 16; u++)
                if (c.st.regs[(TEXTURE_CONTROL0 + 0x20 * u) / 4] >> 31)
                    units += fmt_text(" tex%u %08X format %08X", u, c.st.regs[(TEXTURE_OFFSET + 0x20 * u) / 4], c.st.regs[(TEXTURE_FORMAT + 0x20 * u) / 4]);
            log(Log::Info, "renderer debug: draw n %llu skipped: %s (fragment program at %08X, zeta %08X, depth test %u mask %u;%s)", (unsigned long long)frame_draws,
                w.c_str(), c.st.regs[SHADER_PROGRAM / 4], c.st.regs[SURFACE_ZETA_OFFSET / 4], c.st.regs[DEPTH_TEST_ENABLE / 4], c.st.regs[DEPTH_MASK / 4], units.c_str());
        }
    };
    const u32* r = c.st.regs;
    auto R = [&](u32 m) { return r[m / 4]; };
    bool depth_test = R(DEPTH_TEST_ENABLE) & 1, stencil = R(STENCIL_TEST_ENABLE) & 1;
    // DEPTH_BOUNDS_TEST_ENABLE (0x0380), min 0x0384, max 0x0388: the depth buffer's value must lie in [min, max]
    const bool bounds = list1 && (R(0x0380) & 1);
    Targets tg;
    if (!targets(c, depth_test || stencil || bounds, R(COLOR_MASK) != 0, tg, why)) return skip(why);
    flush_ms(&tg);  // (RFOM_MSAA: other multisampled surfaces whose pass ended, before this draw reads any)
    if (tg.msaa) {  // all bound surfaces must share the sample count (the game binds AA colour and depth together)
        for (Surface* s : tg.color)
            if (s && s->msaa != tg.msaa) return skip("RFOM_MSAA: a single-sample surface bound with a multisampled one");
        if (tg.depth && tg.depth->msaa != tg.msaa) return skip("RFOM_MSAA: a single-sample depth bound with a multisampled target");
    }
    if (stencil && tg.depth && tg.depth->format != 2) stencil = false;  // Z16 has no stencil
    Surface* zs = tg.depth;
    // (GPU timing: the kind of target this draw renders to)
    if (ts_heap) ts_section(zs && zs->format == 1 ? 4 : tg.sx >= 2 || tg.aa_x >= 2 ? 5 : tg.width >= 640 ? 6 : 7);
    // shaders
    FpInfo& fp = scratch_fp;  // reused: its constants vector keeps its capacity
    fp.address = fp.size = 0;
    fp.key = 0;
    fp.constants.clear();
    if (!fragment_info(c, fp, why)) return skip(why);
    PsVariant pv;
    u32 control = R(SHADER_CONTROL);
    pv.fp32_out = (control & 0x40) ? 1 : 0;
    pv.outputs = std::max<u32>(1, tg.count);
    pv.depth_export = (control & 0xE) ? 1 : 0;
    for (u32 u = 0; u < 16; u++) {
        u32 fmtw = R(TEXTURE_FORMAT + 0x20 * u), base_format = ((fmtw >> 8) & 0xFF) & ~0x60u;
        bool depth_format = base_format >= 0x90 && base_format <= 0x93;
        bool enabled = R(TEXTURE_CONTROL0 + 0x20 * u) >> 31;
        if (enabled && depth_format && ((R(TEXTURE_ADDRESS + 0x20 * u) >> 28) & 7)) pv.shadow |= 1u << u;
        if (enabled && (fmtw & 4)) pv.cube |= 1u << u;
        else if (enabled && ((fmtw >> 4) & 0xF) == 3) pv.volume |= 1u << u;
    }
    if (glass_reflect < 1.0f && pv.cube && (R(BLEND_ENABLE) & 1)) pv.glass |= 1;
    // RFOM_SSR: opaque scene draws before this frame's SSR pass write the cube contribution too
    const bool real_blend = (R(BLEND_ENABLE) & 1) && !((R(BLEND_SFACTOR) & 0xFFFF) == 1 && (R(BLEND_DFACTOR) & 0xFFFF) == 0);
    const bool ssr_draw = ssr > 0 && ssr_frame != frame && !real_blend && tg.count == 1 && tg.color[0] &&
                          tg.color[0]->dxgi == DXGI_FORMAT_B8G8R8A8_UNORM && zs && zs->format == 2 && tg.width >= 640 && ssr_target(*tg.color[0]);
    if (ssr_draw) pv.glass |= 2;
    // RFOM_SSR glass: SRC_ALPHA / INV_SRC_ALPHA draws sampling a cube into the snapshot's surface;
    // not decals (polygon offset: the bullet cracks on glass live off the cube's glint)
    if (ssr > 0 && ssr_snap_frame == frame && real_blend && (R(BLEND_SFACTOR) & 0xFFFF) == 0x302 && (R(BLEND_DFACTOR) & 0xFFFF) == 0x303 && pv.cube &&
        tg.count == 1 && tg.color[0] == ssr_snap_surface && !(R(POLY_OFFSET_FILL_ENABLE) & 1))
        pv.glass |= 4;
    // RFOM_SSR late opaque: opaque draws sampling a cube after the pass (level 3-2's sea, capture
    // 6625: drawn after the transparents) march the snapshot in their shader (bit 3)
    if (ssr > 0 && ssr_snap_frame == frame && !real_blend && pv.cube && tg.count == 1 && tg.color[0] == ssr_snap_surface &&
        !(R(POLY_OFFSET_FILL_ENABLE) & 1))
        pv.glass |= 8;
    // RFOM_RTSHADOW: a pass sampling a shadow map whose casters were recorded (the light passes).
    // Blended, depth-tested draws (lit transparent effects into the scene, one object per draw: 169
    // of 174 traced draws a frame by the puddle, live run 123, capture 8672; R2's light passes into
    // the light buffer run without depth test) keep the game's look-up: each traced draw clears and
    // traces the whole screen, and they made RTSHADOW 24 ms of a 43 ms frame.
    // RFOM_RTSHADOW_BLENDED=1 traces them too.
    static const bool rts_blended = std::getenv("RFOM_RTSHADOW_BLENDED") != nullptr;
    const Surface* rts_map = nullptr;
    u32 rts_map_unit = 0;
    if (rt_on && rtshadow && !(g_rt_off.load(std::memory_order_relaxed) & 2) && !rts_failed && rt_frame == frame && pv.shadow && tg.count == 1 &&
        tg.color[0] && tg.width >= 640 && !ssr_draw && (rts_blended || !((R(BLEND_ENABLE) & 1) && (R(DEPTH_TEST_ENABLE) & 1))))
        for (u32 u = 0; u < 16 && !rts_map; u++) {
            if (!(pv.shadow >> u & 1)) continue;
            const u32 loc = R(TEXTURE_FORMAT + 0x20 * u) & 3;
            auto it = depth_at.find(loc_addr(c, loc == 2, R(TEXTURE_OFFSET + 0x20 * u)));
            if (it != depth_at.end() && rts_maps.count(it->second)) {
                rts_map = it->second;
                rts_map_unit = u;
            }
        }
    u64 vs_key, ps_key;
    u32 units = 0;
    const std::vector<u8>* vs = vertex_shader(c, vs_key, why);
    // RFOM_WATER: opaque draws sampling a cube after the snapshot (as RFOM_SSR's late opaque ones)
    // whose position comes from four VP constant rows (bit 4; replaces bits 2 / 3)
    s32 water_row = -1;
    if (water > 0 && vs && ssr_snap_frame == frame && !real_blend && pv.cube && tg.count == 1 && tg.color[0] == ssr_snap_surface &&
        !(R(POLY_OFFSET_FILL_ENABLE) & 1)) {
        if (auto it = vs_hpos.find(vs_key); it != vs_hpos.end() && it->second >= 0 && it->second + 3 < s32(kVpConstants)) {
            water_row = it->second;
            pv.glass = (pv.glass & ~12u) | 16u;
        }
    }
    // RFOM_WEAPON_FLOOR=<ceiling>[:<gain>] (opt-in, a PC look, owner 2026-11-01): R3's first-person
    // weapon is lit only by lights whose volume holds the camera plus a dim per-object ambient cube,
    // so in dark places it is a black silhouette (the game's own lighting, boot log 2026-11-01). Its
    // colour pass (depth squeezed into [0, sz < 1] from 0, depth test EQUAL, no depth writes) gets
    // extra exposure x gain for dark pixels, fading out toward the ceiling (shader code below).
    if (weapon_floor() > 0.0f) {
        const float vsz = as_float(R(VIEWPORT_SCALE + 8)), voz = as_float(R(VIEWPORT_OFFSET + 8));
        if (vsz > 0.05f && vsz < 0.95f && std::fabs(voz) < 1e-6f && (R(DEPTH_TEST_ENABLE) & 1) && !(R(DEPTH_MASK) & 1) && R(DEPTH_FUNC) == 0x202 &&
            (R(COLOR_MASK) & 0x00FFFFFFu))
            pv.glass |= 32;
    }
    // RFOM_SRGB_OUT (default on, =0 off; R3 2026-11-03): SET_SHADER_PACKER (0x1FEC) nonzero = the RSX encodes the
    // colour outputs to sRGB (shader code above); R3 sets it for most of its frame (the light buffer,
    // material and post passes). Not for 32-bit exports or float surfaces, which bypass it. Surfaces
    // written so are decoded again where a texture bind marks gamma channels (bind_texture's remap).
    if (srgb_out_on() && R(0x1FEC) && !pv.fp32_out && tg.color[0] && !surface_is_float(tg.color[0]->dxgi)) pv.glass |= 64;
    if (tg.color[0] && tg.color[0]->wide) pv.glass |= 128;  // RFOM_HDR_SCENE
    std::string ps_why;  // both programs are looked up (and queued) before skipping
    const std::vector<u8>* ps = pixel_shader(fp, pv, ps_key, units, ps_why);
    if (!vs) return skip(why);
    if (!ps) return skip(ps_why);
    // RFOM_RSX_STATIC: programs whose shaders were there already (the startup precompile, an earlier draw) are met
    // when the game draws with them; once per shader key
    if (RFOM_UNLIKELY(static_set::on())) {
        static std::unordered_set<u64> met;
        if (met.insert(vs_key).second) {
            u32 start = R(TRANSFORM_PROGRAM_START) % kVpSlots, end = start;
            while (end < kVpSlots - 1 && !(c.st.vp_mem[end * 4 + 3] & 1)) end++;
            static_set::note_vp(&c.st.vp_mem[start * 4], end - start + 1, start);
        }
        if (met.insert(ps_key).second) static_set::note_fp(fp.key, fp.address, fp.size);
    }
    // RFOM_RTSHADOW: the coordinate run's and the traced run's programs (the visibility in the
    // highest unit the program leaves free); until both are compiled the pass keeps the game's look-up
    u64 rts_key_c = 0, game_ps_key = ps_key;
    const std::vector<u8>* rts_ps_c = nullptr;
    const std::vector<u8>* game_ps = ps;
    u32 rts_unit = 16;
    u32 pass_w = 0, pass_h = 0;  // (the target's backing texture: the coordinates' render target goes next to the game's depth)
    if (rts_map && !(units >> rts_map_unit & 1)) rts_map = nullptr;  // (the light volumes leave the map bound, unread)
    if (rts_map) {
        const D3D12_RESOURCE_DESC cd = tg.color[0]->t.res->GetDesc();
        pass_w = u32(cd.Width);
        pass_h = cd.Height;
        for (u32 u = 16; u-- > 0;)
            if (!(units >> u & 1) && !(pv.shadow >> u & 1)) { rts_unit = u; break; }
        PsVariant pv_c = pv, pv_t = pv;
        pv_c.rts = 1;
        pv_t.rts = 2 | rts_unit << 4;
        u64 key_t = 0;
        u32 units_c = 0, units_t = 0;
        std::string why_c, why_t;
        rts_ps_c = rts_unit < 16 ? pixel_shader(fp, pv_c, rts_key_c, units_c, why_c) : nullptr;
        const std::vector<u8>* ps_t = rts_ps_c ? pixel_shader(fp, pv_t, key_t, units_t, why_t) : nullptr;
        if (ps_t && rts_targets(pass_w, pass_h)) {
            ps = ps_t;
            ps_key = key_t;
            if (debug)
                log(Log::Info, "renderer debug: draw n %llu: RTSHADOW pass on map %08X (%ux%u) unit %u, program %016llx, target %08X %ux%u, blend %u, depth test %u",
                    (unsigned long long)frame_draws, rts_map->address, rts_map->width, rts_map->height, rts_map_unit, (unsigned long long)game_ps_key,
                    tg.color[0]->address, tg.width, tg.height, R(BLEND_ENABLE) & 1, R(DEPTH_TEST_ENABLE) & 1);
        } else {
            rts_map = nullptr;
        }
    }
    // RFOM_RTREFLECT: a water draw (late opaque draw into the scene colour whose program looks up,
    // with TXP, a render surface of at most 1/8 the screen's width and height: R2's blurred
    // reflection copy) after this frame's scene geometry was recorded; the smallest such surface is
    // the reflection, the traced colour goes in the highest unit the program leaves free
    u32 rtr_unit = 16, rtr_free = 16, rtr_free2 = 16, rtr_draw_stamp = 0;
    bool rtr_water = false;  // (traced or not: never part of the scene the rays see)
    u64 rtr_key_c = 0;
    const std::vector<u8>* rtr_ps_c = nullptr;
    if (rt_on && rtreflect && !(g_rt_off.load(std::memory_order_relaxed) & 4) && !rtr_failed && !rts_map && !ssr_draw && !pv.glass && rt_frame == frame &&
        rts_proj_frame == frame && !real_blend &&
        tg.count == 1 && tg.color[0] && tg.color[0]->dxgi == DXGI_FORMAT_B8G8R8A8_UNORM && tg.width >= 640 && zs && zs->format == 2 &&
        zs->width == tg.color[0]->width && zs->height == tg.color[0]->height && zs->scale == tg.color[0]->scale && (R(DEPTH_TEST_ENABLE) & 1)) {
        u32 cand = units & ~(pv.shadow | pv.cube | pv.volume);
        if (auto it = ps_txp.find(game_ps_key); it != ps_txp.end()) cand &= it->second;
        else cand = 0;
        u32 best = ~0u;
        for (u32 u = 0; u < 16; u++) {
            if (!(cand >> u & 1)) continue;
            const u32 loc = R(TEXTURE_FORMAT + 0x20 * u) & 3;
            auto it = color_at.find(loc_addr(c, loc == 2, R(TEXTURE_OFFSET + 0x20 * u)));
            if (it == color_at.end() || it->second->width * 8 > tg.width || it->second->height * 8 > tg.height) continue;
            if (it->second->width * it->second->height < best) {
                best = it->second->width * it->second->height;
                rtr_unit = u;
            }
        }
        rtr_water = rtr_unit < 16;
        for (u32 u = 16; rtr_unit < 16 && u-- > 0;)
            if (!(units >> u & 1)) {
                if (rtr_free == 16) rtr_free = u;
                else { rtr_free2 = u; break; }
            }
        if (rtr_unit < 16 && rtr_free2 < 16) {
            const D3D12_RESOURCE_DESC cd = tg.color[0]->t.res->GetDesc();
            const Surface& cs = *tg.color[0];
            const u32 stx = rtr_step(tg.sx * cs.scale), sty = rtr_step(tg.sy * cs.scale);
            const u32 gw = (cs.width * cs.scale + stx - 1) / stx, gh = (cs.height * cs.scale + sty - 1) / sty;
            PsVariant pv_c = pv, pv_t = pv;
            pv_c.rtr = 1 | rtr_unit << 4 | rtr_free << 8 | rtr_free2 << 12;
            pv_t.rtr = 2 | rtr_unit << 4 | rtr_free << 8 | rtr_free2 << 12;
            {  // (the ripple maps: 2D G8B8 squares of 64+ texels in units 0-7; B-spline read, detail added)
                for (u32 u = 0; u < 8; u++) {
                    const u32 tf = R(TEXTURE_FORMAT + 0x20 * u), rect = R(TEXTURE_IMAGE_RECT + 0x20 * u);
                    if ((units >> u & 1) && ((tf >> 8) & 0x9F) == 0x8B && ((tf >> 4) & 0xF) == 2 && (rect >> 16) == (rect & 0xFFFF) && (rect & 0xFFFF) >= 64)
                        pv_t.rtr |= 1u << (21 + u);
                }
            }
            if (water_fresnel != 1.0f)  // (the Fresnel table: the program's 256x1 texture)
                for (u32 u = 0; u < 16; u++)
                    if (u != rtr_unit && (units >> u & 1) && (R(TEXTURE_IMAGE_RECT + 0x20 * u) & 0xFFFF) == 1 && (R(TEXTURE_IMAGE_RECT + 0x20 * u) >> 16) >= 16) {
                        pv_t.rtr |= (u + 1) << 16;
                        break;
                    }
            if (!rtr_trace) pv_t.rtr |= 1u << 29;
            u64 key_t = 0;
            u32 units_c = 0, units_t = 0;
            std::string why_c, why_t;
            rtr_ps_c = rtr_trace ? pixel_shader(fp, pv_c, rtr_key_c, units_c, why_c) : nullptr;
            const std::vector<u8>* ps_t = rtr_ps_c || !rtr_trace ? pixel_shader(fp, pv_t, key_t, units_t, why_t) : nullptr;
            if (ps_t && (!rtr_trace || rtr_targets(u32(cd.Width), cd.Height, gw, gh))) {
                ps = ps_t;
                ps_key = key_t;
                static std::unordered_set<u64> logged;  // once per program, named as replay --programs does
                if (logged.insert(fp.key).second) {
                    u64 h = 1469598103934665603ull;
                    for (u32 b = 0; b < fp.size; b++) { h ^= mem::base()[fp.address + b]; h *= 1099511628211ull; }
                    log(Log::Info, "renderer: RFOM_RTREFLECT on fp_%016llx (reflection in unit %u, traced colour in unit %u)", (unsigned long long)h, rtr_unit, rtr_free);
                }
            } else {
                rtr_unit = 16;
            }
        } else {
            rtr_unit = 16;
        }
    }
    u32 vp_reads = vs_inputs[vs_key];
    if (fp.constants.size() > 256 * 4) return skip("more than 256 fragment program constants");
    // textures and samplers (first: a full sampler heap submits the frame so far)
    struct PsConstants {
        float tex_scale[16][4];
        u32 remap[16][4];
        float alpha[4];
        float wpos[4];
        float aa_grad[4];
    } pc{};
    // f[WPOS]: logical pixels (the game doubles x to address its 2x-wide AA depth surface) with y
    // counted from the bottom of the window for origin "bottom" (the game reads row 720 - y) and
    // from the top for origin "top" (y = the row). Pixel centre "integer" (1): no half-pixel offset.
    {
        const u32 win = R(SHADER_WINDOW);
        const bool origin_bottom = (win >> 12) & 0xF;
        const float half = ((win >> 16) & 0xF) == 1 ? -0.5f : 0.0f;
        // surface pixels -> logical (RFOM_RES_SCALE); dither-only programs keep surface pixels
        const u32 n = wpos_dither.count(ps_key) ? 1u : tg.scale;
        pc.wpos[0] = 1.0f / float(tg.sx * n);
        pc.wpos[1] = (origin_bottom ? -1.0f : 1.0f) / float(tg.sy * n);
        pc.wpos[2] = half;
        pc.wpos[3] = (origin_bottom ? float((win & 0xFFF) * (tg.scale / n)) : 0.0f) + half;
        // R2's scene and material passes draw into 2x AA surfaces, which are double-wide here: the
        // GPU's derivatives were per sample, half the RSX's per-pixel step, so every texture was
        // sampled one mip level too sharp horizontally and the ground / water sparkled (capture 2654;
        // a 2x-resolution render was clean). RFOM_AA_GRAD=0 restores the old sampling.
        static const bool aa_grad = [] { const char* e = std::getenv("RFOM_AA_GRAD"); return !(e && *e == '0'); }();
        pc.aa_grad[0] = aa_grad ? float(tg.sx) : 1.0f;
        pc.aa_grad[1] = aa_grad ? float(tg.sy) : 1.0f;
    }
    u32 srvs[16] = {};
    D3D12_SAMPLER_DESC samplers[16];
    for (u32 u = 0; u < 16; u++) {
        samplers[u] = {};
        samplers[u].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        samplers[u].AddressU = samplers[u].AddressV = samplers[u].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[u].MaxLOD = D3D12_FLOAT32_MAX;
        if (!(units >> u & 1)) continue;
        if (!bind_texture(c, u, tg, (pv.shadow >> u) & 1, srvs[u], pc.tex_scale[u], pc.remap[u][1], samplers[u], why)) return skip(why);
        pc.remap[u][0] = R(TEXTURE_CONTROL1 + 0x20 * u);
        // Unsigned remap BIASED (TEXTURE_ADDRESS bits 12-15 = 1): unsigned normalized texels
        // read as x * 2 - 1 (normal maps). Not for float and depth formats, and not for channels
        // marked gamma (bits 20-23: R G B A): R3's spot-light cookies set BIASED with gamma on
        // R, G and B (address 00731404); expanded, their dark colours became negative light and
        // the lit area of the lantern in Haven went pitch black (capture 11226, the cabinet).
        // Mask in ARGB order (bit 0 A, 1 R, 2 G, 3 B), as rsx_remap applies it.
        u32 base_format = (R(TEXTURE_FORMAT + 0x20 * u) >> 8) & 0x9F;
        bool unorm = !(base_format >= 0x90 && base_format <= 0x93) && !(base_format >= 0x9A && base_format <= 0x9F);
        const u32 taddr = R(TEXTURE_ADDRESS + 0x20 * u), gamma = (taddr >> 20) & 0xF;
        const u32 gamma_argb = (gamma >> 3 & 1) | (gamma & 7) << 1;
        pc.remap[u][2] = unorm && ((taddr >> 12) & 0xF) == 1 ? 0xFu & ~gamma_argb : 0u;
        // Gamma channels themselves: the RSX decodes them from sRGB to linear when sampling (R3
        // marks R, G, B on ~a quarter of its texture binds, e.g. 3,944 of ~16,300 in capture 57565).
        // Read raw they were far too bright in the mid-tones (0.5 instead of 0.21): the glowing
        // Chimera dropship. Decoded after filtering (in rsx_remap), for unsigned 8-bit formats.
        // Render surfaces are decoded only under RFOM_SRGB_OUT: the 2026-10-30 reasoning that nothing
        // encodes them (SET_SHADER_PACKER 0) read the wrong register (0x1FC4, see the debug line in
        // draw()); decoding surfaces written without the encode made the whole frame near black.
        // The game applies its own display gamma in its last pass (pow with a settings value after
        // a colour LUT, fp_23120272f19a527c). Heavenly Sword: default on with RFOM_SRGB_OUT since
        // 2026-11-04 (the pair matches PS3 footage, owner); RFOM_TEX_GAMMA=0 reads textures raw.
        static const bool tex_gamma = [] { const char* e = std::getenv("RFOM_TEX_GAMMA"); return !(e && *e == '0'); }();
        if (unorm && ((tex_gamma && !bound_surface) || (srgb_out_on() && bound_surface == 1))) pc.remap[u][2] |= gamma_argb << 4;
        if (debug && gamma_argb && bound_surface == 1)
            log(Log::Info, "renderer debug: draw n %llu unit %u reads surface %08X with gamma channels %X (packer %08X)", (unsigned long long)frame_draws, u,
                R(TEXTURE_OFFSET + 0x20 * u), gamma, R(0x1FEC));
        // Convolution filter (TEXTURE_FILTER min 7 / mag 4; kernel in bits 13-15: 1 quincunx, 2
        // gaussian, 3 quincunx alt): R2's lighting reads the 2x AA G-buffer with quincunx, which
        // blends each sample with its neighbours; as plain bilinear the pebble / water normal maps
        // went into the lighting unfiltered (the owner's noisy water). RFOM_NO_CONVOLUTION=1: old.
        static const bool no_conv = std::getenv("RFOM_NO_CONVOLUTION") != nullptr;
        const u32 filt = R(TEXTURE_FILTER + 0x20 * u);
        const bool conv = ((filt >> 16) & 7) == 7 || ((filt >> 24) & 7) == 4;
        pc.remap[u][3] = conv && !no_conv && !((pv.shadow >> u) & 1) ? std::max(1u, (filt >> 13) & 7) : 0u;
    }
    if (rts_map) srvs[rts_unit] = rts_vis.srv;  // RFOM_RTSHADOW
    // RFOM_RTREFLECT water: the refraction (R2: a TXP look-up of a 1/4-size A8R8G8B8 copy of the
    // scene, 320x176 — the floor under the water a blurred sheet, the "mercury" with sharp traced
    // reflections on top) reads a full-size copy of the scene instead, taken at the frame's first
    // water draw (the scene before the water, as the game's copy). RFOM_WATER_REFRACTION=0: off.
    static const bool water_refr = [] { const char* e = std::getenv("RFOM_WATER_REFRACTION"); return !(e && *e == '0'); }();
    if (rtr_unit < 16 && water_refr && tg.color[0])
        for (u32 u = 0; u < 16; u++) {
            if (u == rtr_unit || !(units >> u & 1)) continue;
            if (auto it = ps_txp.find(game_ps_key); it == ps_txp.end() || !(it->second >> u & 1)) continue;
            if (((R(TEXTURE_FORMAT + 0x20 * u) >> 8) & 0x9F) != 0x85) continue;
            const u32 loc = R(TEXTURE_FORMAT + 0x20 * u) & 3;
            auto ca = color_at.find(loc_addr(c, loc == 2, R(TEXTURE_OFFSET + 0x20 * u)));
            if (ca == color_at.end() || ca->second == tg.color[0] || ca->second->width * 2 > tg.width || ca->second->width * 8 < tg.width) continue;
            Surface& cs = *tg.color[0];
            PostAaCopy* cp = nullptr;
            if (water_refr_frame == frame && water_refr_src == &cs) {
                if (auto pc_it = post_aa_copies.find(&cs); pc_it != post_aa_copies.end() && pc_it->second.t.res) cp = &pc_it->second;
            }
            if (!cp) {
                cp = copy_surface(cs);
                water_refr_frame = frame;
                water_refr_src = &cs;
            }
            if (!cp) break;
            const D3D12_RESOURCE_DESC bd = cs.t.res->GetDesc();
            const float sx = float(cs.width * cs.scale) / float(bd.Width), sy = float(cs.height * cs.scale) / float(bd.Height);
            srvs[u] = cp->srv;
            pc.tex_scale[u][0] = sx;
            pc.tex_scale[u][1] = sy;
            pc.tex_scale[u][2] = sx < 1.0f ? sx : 0.0f;
            pc.tex_scale[u][3] = sy < 1.0f ? sy : 0.0f;
            break;
        }
    if (rtr_unit < 16) {  // RFOM_RTREFLECT: the traced colour, the projection, the surface's size, the stamp, the grid
        // (stamps stay exact as floats; at the wrap the ray target starts over)
        if (++rtr_stamp >= 1u << 23) {
            rtr_stamp = 1;
            if (rtr_dir.t.res) {  // (RFOM_RTREFLECT_TRACE=0 allocates no ray target)
                barrier(rtr_dir.t, D3D12_RESOURCE_STATE_RENDER_TARGET);
                const float zero[4] = {};
                list->ClearRenderTargetView(rtr_dir.rtv, zero, 0, nullptr);
            }
        }
        if (rtr_frame != frame) {
            rtr_frame = frame;
            rtr_first = rtr_stamp;
        }
        rtr_draw_stamp = rtr_stamp;
        srvs[rtr_free] = rtr_trace ? rtr_col.srv : 0u;  // (0: the null view)
        const Surface& cs = *tg.color[0];
        const float S[4] = {rts_P[0], rts_P[5], 1.0f / float(cs.width * cs.scale), 1.0f / float(cs.height * cs.scale)};
        std::memcpy(pc.tex_scale[rtr_free], S, sizeof S);
        // the water plane's normal: R2's water programs project the mirrored reflection vector with
        // the camera rotation, three inline constants used as (u w, v w, w) columns (.xyw); taken to
        // view space like the look-up's coordinate they are an orthonormal triple, one of them world
        // up. Their slots go to the shader (-1: not found), which picks the column nearest the
        // triangle's own normal: R2's water is wave-displaced, and each triangle mirrored at its own
        // tilt drew the polygons into the reflection.
        float plane_slots = -1.0f;
        {
            const u32 n = u32(std::min<size_t>(fp.constants.size() / 4, 256));
            float v[256][3];
            bool ok[256];
            for (u32 k = 0; k < n; k++) {
                const float* f = &fp.constants[4 * k];
                v[k][0] = (2.0f * f[0] - f[3]) / rts_P[0];
                v[k][1] = (f[3] - 2.0f * f[1]) / rts_P[5];
                v[k][2] = f[3];
                const float l = std::sqrt(v[k][0] * v[k][0] + v[k][1] * v[k][1] + v[k][2] * v[k][2]);
                ok[k] = l > 1e-6f && std::isfinite(l);
                if (ok[k]) for (float& x : v[k]) x /= l;
            }
            auto ortho = [&](u32 a, u32 b) { return std::abs(v[a][0] * v[b][0] + v[a][1] * v[b][1] + v[a][2] * v[b][2]) < 0.02f; };
            for (u32 a = 0; a < n && plane_slots < 0.0f; a++)
                for (u32 b = a + 1; ok[a] && b < n && plane_slots < 0.0f; b++)
                    for (u32 d = b + 1; ok[b] && ortho(a, b) && d < n; d++)
                        if (ok[d] && ortho(a, d) && ortho(b, d)) {
                            plane_slots = float(a | b << 8 | d << 16);
                            break;
                        }
            static std::unordered_set<u64> logged;
            if (logged.insert(fp.key).second)
                log(Log::Info, "renderer: RFOM_RTREFLECT program %016llx: %s", (unsigned long long)fp.key,
                    plane_slots < 0.0f ? "no camera rotation among its constants (the triangles' normals)" : "water plane from its camera rotation");
        }
        const float T[4] = {float(rtr_draw_stamp), plane_slots, float(rtr_step(tg.sx * cs.scale)), float(rtr_step(tg.sy * cs.scale))};
        {  // (RFOM_WATER_DETAIL's animation: seconds, wrapped every ~10 minutes to keep float precision)
            static const auto t0 = std::chrono::steady_clock::now();
            pc.aa_grad[2] = float(std::fmod(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), 600.0));
        }
        std::memcpy(pc.tex_scale[rtr_free2], T, sizeof T);
    }
    // RFOM_SSR glass: the snapshot in units 14 / 15 when the program leaves them free (the shader
    // generator checks the same), projection and sizes in their tex_scale
    if ((pv.glass & 12) && !(units & 0xC000u)) {
        srvs[14] = ssr_lin.srv;
        srvs[15] = ssr_snap_colour;
        std::memcpy(pc.tex_scale[14], ssr_proj, sizeof ssr_proj);
        pc.tex_scale[15][0] = ssr;
        pc.tex_scale[15][1] = ssr_dist;
        pc.tex_scale[15][2] = float(ssr_lin_w);
        pc.tex_scale[15][3] = float(ssr_lin_h);
    }
    // RFOM_WATER: the snapshot in 14 / 15 as above (strength = RFOM_WATER), units 11-13 = the
    // draw's model -> view rotation: clip x / P00, clip y / P11 and clip w (= view z) rows of its
    // position matrix (the snapshot's view space), w = refraction / clarity
    if ((pv.glass & 16) && water_row >= 0 && !(units & 0xF800u) && (pv.cube & units)) {
        static std::unordered_set<u64> logged;  // once per program, named as replay --programs does
        if (logged.insert(fp.key).second) {
            u64 h = 1469598103934665603ull;
            for (u32 b = 0; b < fp.size; b++) { h ^= mem::base()[fp.address + b]; h *= 1099511628211ull; }
            log(Log::Info, "renderer: RFOM_WATER on fp_%016llx (position rows c[%d..%d])", (unsigned long long)h, water_row, water_row + 3);
        }
        srvs[14] = ssr_lin.srv;
        srvs[15] = ssr_snap_colour;
        std::memcpy(pc.tex_scale[14], ssr_proj, sizeof ssr_proj);
        pc.tex_scale[15][0] = water;
        pc.tex_scale[15][1] = water_dist;
        pc.tex_scale[15][2] = float(ssr_lin_w);
        pc.tex_scale[15][3] = float(ssr_lin_h);
        const u32* m = &c.st.constants[u32(water_row) * 4];
        const float sc[3] = {1.0f / ssr_proj[0], 1.0f / ssr_proj[1], 1.0f};
        const u32 rowoff[3] = {0, 4, 12};
        for (u32 k = 0; k < 3; k++)
            for (u32 j = 0; j < 3; j++) pc.tex_scale[11 + k][j] = std::bit_cast<float>(m[rowoff[k] + j]) * sc[k];
        pc.tex_scale[11][3] = water_refract;
        pc.tex_scale[12][3] = water_clarity;
        pc.tex_scale[13][3] = 0.0f;
    }
    // RFOM_DEBUG_RAW=<letters> (debugging): d = no depth test, b = no blending, a = no alpha test
    static const std::string debug_raw = std::getenv("RFOM_DEBUG_RAW") ? std::getenv("RFOM_DEBUG_RAW") : "";
    if ((R(ALPHA_TEST_ENABLE) & 1) && debug_raw.find('a') == std::string::npos) {
        pc.alpha[0] = float(alpha_compare(R(ALPHA_FUNC)) ? R(ALPHA_FUNC) : 0x207);
        pc.alpha[1] = float(R(ALPHA_REF) & 0xFF) / 255.0f;
        // Fixed-point colour targets test the stored value: alpha clamped to [0, 1] and quantised to
        // 8 bits (float formats 11-13 do not clamp). The level 3 grass outputs threshold - texel alpha
        // and tests EQUAL 0, i.e. it keeps exactly the texels whose alpha clamps to 0.
        u32 cf = R(SURFACE_FORMAT) & 0x1F;
        pc.alpha[2] = (cf >= 11 && cf <= 13) ? 0.0f : 1.0f;
        // RFOM_ALPHA_MIP: only where more alpha = more coverage (GREATER / GEQUAL; the grass's
        // EQUAL 0 test on threshold - texel alpha must not see boosted alpha)
        const u32 af = R(ALPHA_FUNC);
        pc.alpha[3] = (af == 0x204 || af == 0x206) ? alpha_mip : 0.0f;
    } else {
        pc.alpha[3] = 0.0f;
    }
    // Shader-visible descriptors running low (a frame of more than ~24,000 draws; the autoplay bot
    // hit one in the Oklahoma fight, flip 6333, 21.9 M methods): submit what this frame has so far
    // and go on in the next slot's region (begin_frame waits for that slot's fence). Before this
    // draw has uploaded anything, as for the sampler heap below; the room left over is for the
    // passes after the draws (post AA, RT).
    if (ring_pos + kSrvReserve > (slot + 1) * (kSrvRing / kSlots)) {
        end_frame();
        begin_frame();
        srv_ring_splits++;
    }
    // samplers: each unit the program samples gets its sampler's slot in the heap-wide cache
    u32 sampler_slot[16];
    for (u32 u = 0; u < 16; u++) {
        if (!(units >> u & 1)) continue;
        SamplerUnitCache& uc = sampler_unit[u];
        if (!uc.valid || uc.gen != sampler_gen || std::memcmp(&uc.desc, &samplers[u], sizeof samplers[u]) != 0) {
            const u64 sk = hash_words(&samplers[u], sizeof samplers[u]);
            auto sit = sampler_index.find(sk);
            if (sit == sampler_index.end()) {
                if (sampler_used >= kSamplers) {
                    // every slot holds a distinct sampler: submit, wait for the GPU and start over
                    // (before this draw has uploaded anything: its memory would belong to the
                    // submitted list)
                    end_frame();
                    { ft::Scope ft_scope(ft::GpuSync); gpu::wait(gpu::signal()); }
                    sampler_resets++;
                    sampler_index.clear();
                    sampler_used = 0;
                    sampler_gen++;
                    begin_frame();
                    u = ~0u;  // (the units already looked up this draw: again)
                    continue;
                }
                sit = sampler_index.emplace(sk, sampler_used++).first;
                D3D12_CPU_DESCRIPTOR_HANDLE h = sampler_gpu->GetCPUDescriptorHandleForHeapStart();
                h.ptr += size_t(sit->second) * sampler_inc;
                dev->CreateSampler(&samplers[u], h);
            }
            uc = {true, sampler_gen, samplers[u], sit->second};
        }
        sampler_slot[u] = uc.slot;
    }

    // vertex indices: RSX vertex numbers per run (absolute), then list primitives
    std::vector<u32>& list_idx = scratch_idx;
    list_idx.clear();
    const std::vector<u32>* idx_src = &list_idx;  // (or a cached conversion: idx_cache)
    const IdxEntry* idx_entry = nullptr;          // (the cache entry in use: its GPU copy is the index buffer)
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topo = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    u32 vmin = ~0u, vmax = 0;
    bool immediate = !d.immediate.empty();
    // INLINE_ARRAY (R2's Scaleform UI): the enabled attributes, in attribute order, packed per vertex
    // and padded to 4-byte words; the vertex count follows from the stride.
    const bool inline_arr = !immediate && !d.inline_data.empty();
    u32 inline_stride = 0, inline_off[16] = {};
    if (inline_arr) {
        for (u32 a = 0; a < 16; a++) {
            u32 f = R(VERTEX_ARRAY_FORMAT + 4 * a), size = (f >> 4) & 0xF, type = f & 0xF;
            if (!(R(VERTEX_ATTRIB_INPUT_MASK) >> a & 1) || !size) continue;
            u32 elem = type == 2 ? 4 * size : type == 4 || type == 7 ? size : type == 6 ? 4 : 2 * size;
            inline_off[a] = inline_stride;
            inline_stride += (elem + 3) & ~3u;
        }
        if (!inline_stride) return skip("inline vertex array without attributes");
    }
    std::vector<u32>& run = scratch_run;
    run.clear();
    auto flush_run = [&] {
        for (u32 x : run) { vmin = std::min(vmin, x); vmax = std::max(vmax, x); }
        topo = convert(d.prim, run, list_idx);
        run.clear();
    };
    const u8* base = mem::base();
    if (immediate) {
        u32 n = u32(d.immediate.size() / 64);
        for (u32 i = 0; i < n; i++) run.push_back(i);
        flush_run();
    } else if (inline_arr) {
        u32 n = u32(d.inline_data.size() * 4 / inline_stride);
        for (u32 i = 0; i < n; i++) run.push_back(i);
        flush_run();
    } else if (!d.indexed.empty()) {
        u32 dma = R(INDEX_ARRAY_DMA), type = (dma >> 4) & 0xF;
        u32 ia = loc_addr(c, (dma & 0xF) == 1, R(INDEX_ARRAY_ADDRESS));
        u32 size = type ? 2 : 4, base_index = R(VERTEX_DATA_BASE_INDEX);
        bool restart = R(RESTART_INDEX_ENABLE) & 1;
        u32 restart_index = R(RESTART_INDEX);
        size_t total = 0;
        for (auto [first, count] : d.indexed) total += count;
        // the cache (idx_cache): the index set's key and byte range; a hit replaces the conversion below
        u64 ikey = 0;
        u32 iaddr_lo = ~0u, iaddr_hi = 0;
        bool ihit = false;
        IdxEntry* iverify = nullptr;  // (RFOM_INDEX_CACHE=2: the hit to compare with this draw's conversion)
        const bool icache = idx_cache_on && write_gen != 0;
        if (icache) {
            for (auto [first, count] : d.indexed) {
                iaddr_lo = std::min(iaddr_lo, ia + first * size);
                iaddr_hi = std::max(iaddr_hi, ia + (first + count) * size);
            }
            const u32 kw[] = {ia, size, base_index, restart ? 1u : 0u, restart ? restart_index : 0u, d.prim};
            ikey = hash_words(d.indexed.data(), d.indexed.size() * sizeof(d.indexed[0]), hash_words(kw, sizeof kw));
            if (auto it = idx_cache.find(ikey); it != idx_cache.end()) {
                IdxEntry& e = it->second;
                if (e.addr == iaddr_lo && e.bytes == iaddr_hi - iaddr_lo && !mem::written_since(e.addr, e.bytes, e.generation)) {
                    if (idx_verify) iverify = &e;
                    else {
                        idx_src = &e.list;
                        idx_entry = &e;
                        vmin = e.vmin;
                        vmax = e.vmax;
                        topo = e.topo;
                        e.last_frame = frame;
                        ihit = true;
                        idx_hits++;
                    }
                } else {
                    idx_cache_bytes -= e.list.capacity() * 4;
                    idx_cache.erase(it);
                    idx_stale++;
                }
            }
        }
        if (ihit) {
            // (converted earlier, the index bytes unchanged since)
        } else if (!restart && (d.prim == 5 || d.prim == 1)) {
            // triangle / point lists (nearly every draw): indices straight into the list
            list_idx.resize(total);
            u32* out = list_idx.data();
            for (auto [first, count] : d.indexed) {
                u32 a = ia + first * size;
                if (!mem::is_committed(a) || !mem::is_committed(a + count * size - 1)) return skip("index array outside memory");
                const u8* p = base + a;
                u32 lo = vmin, hi = vmax;  // locals: the loops vectorise
                if (size == 2) {
                    for (u32 i = 0; i < count; i++) {
                        u32 x = u32(p[2 * i] << 8 | p[2 * i + 1]) + base_index;
                        lo = std::min(lo, x);
                        hi = std::max(hi, x);
                        out[i] = x;
                    }
                } else {
                    for (u32 i = 0; i < count; i++) {
                        u32 x = read_be32(p + 4 * i) + base_index;
                        lo = std::min(lo, x);
                        hi = std::max(hi, x);
                        out[i] = x;
                    }
                }
                vmin = lo;
                vmax = hi;
                out += count;
            }
            if (d.prim == 5) list_idx.resize(total - total % 3);
            topo = d.prim == 5 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        } else if (d.prim == 6) {
            // triangle strips (with or without restart: Heavenly Sword's ~4,000 draws a frame in kingbattle): triangles
            // straight into the list in one pass, as convert() would build them per run (at most one per index)
            list_idx.resize(3 * total);
            u32* out = list_idx.data();
            u32 lo = vmin, hi = vmax, k = 0, a0 = 0, a1 = 0;  // k: vertices in the current strip, a0 / a1 its last two
            for (auto [first, count] : d.indexed) {
                u32 a = ia + first * size;
                if (!mem::is_committed(a) || !mem::is_committed(a + count * size - 1)) return skip("index array outside memory");
                const u8* p = base + a;
                for (u32 i = 0; i < count; i++) {
                    u32 x = size == 2 ? u32(p[2 * i] << 8 | p[2 * i + 1]) : read_be32(p + 4 * i);
                    if (restart && x == restart_index) { k = 0; continue; }
                    x += base_index;
                    lo = std::min(lo, x);
                    hi = std::max(hi, x);
                    if (k >= 2) {
                        out[0] = k & 1 ? a1 : a0;
                        out[1] = k & 1 ? a0 : a1;
                        out[2] = x;
                        out += 3;
                    }
                    a0 = a1;
                    a1 = x;
                    k++;
                }
            }
            vmin = lo;
            vmax = hi;
            list_idx.resize(size_t(out - list_idx.data()));
            topo = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        } else {
            run.reserve(total);
            for (auto [first, count] : d.indexed) {
                u32 a = ia + first * size;
                if (!mem::is_committed(a) || !mem::is_committed(a + count * size - 1)) return skip("index array outside memory");
                for (u32 i = 0; i < count; i++) {
                    u32 x = size == 2 ? u32(base[a + 2 * i] << 8 | base[a + 2 * i + 1]) : read_be32(base + a + 4 * i);
                    if (restart && x == restart_index) { flush_run(); continue; }
                    run.push_back(x + base_index);
                }
            }
            flush_run();
        }
        if (iverify) {  // (verification: the cached entry against this draw's own conversion)
            IdxEntry& e = *iverify;
            e.last_frame = frame;
            idx_hits++;
            if (e.list != list_idx || e.vmin != vmin || e.vmax != vmax || e.topo != topo) {
                idx_mismatches++;
                if (idx_mismatches <= 20)
                    log(Log::Warn, "renderer: index cache mismatch at frame %llu draw %llu: cached %zu indices %u..%u, converted %zu indices %u..%u (indices at %08X + %u bytes, generation %u, now %u)",
                        (unsigned long long)frame, (unsigned long long)frame_draws, e.list.size(), e.vmin, e.vmax, list_idx.size(), vmin, vmax, e.addr, e.bytes, e.generation, write_gen);
            }
        } else if (icache && !ihit && !list_idx.empty()) {  // keep this conversion for the next draw of the same indices
            IdxEntry e;
            e.list = list_idx;
            e.vmin = vmin;
            e.vmax = vmax;
            e.topo = topo;
            e.addr = iaddr_lo;
            e.bytes = iaddr_hi - iaddr_lo;
            e.generation = write_gen;
            e.last_frame = frame;
            e.gpu = idx_alloc(e.list.data(), e.list.size() * 4);
            idx_cache_bytes += e.list.capacity() * 4;
            idx_misses++;
            idx_entry = &idx_cache.insert_or_assign(ikey, std::move(e)).first->second;
            idx_src = &idx_entry->list;
        }
    } else {
        // libgcm splits long draws into chunks of at most 256: one continuous primitive stream
        size_t total = 0;
        for (auto [first, count] : d.arrays) total += count;
        run.resize(total);
        u32* out = run.data();
        for (auto [first, count] : d.arrays)
            for (u32 i = 0; i < count; i++) *out++ = first + i;
        flush_run();
    }
    const std::vector<u32>& idx = *idx_src;  // (every use below reads the list from here)
    if (idx.empty()) {  // nothing to draw (e.g. fewer vertices than a primitive)
        if (d.arrays.empty() && d.indexed.empty() && d.immediate.empty() && d.inline_data.empty()) note("draw without vertices (unknown vertex data methods?)");
        return;
    }

    // vertex data
    struct DrawConstants {
        u32 layout[16][4];
        float value[16][4];
        float xform[3][4];
        u32 base_vertex, branch_bits, pad0, pad1;
        u32 vtex[4][4];  // vertex texture units (kVsPrologue: rsx_vtex)
    } dc{};
    const u32 vtex_units = vs_vtex[vs_key];
    u32 inputs = R(VERTEX_ATTRIB_INPUT_MASK);
    std::vector<VertexCopy>& copies = scratch_copies;  // guest address, offset in the buffer, bytes
    copies.clear();
    u64 vbytes = 0;
    if (immediate) {
        vbytes = d.immediate.size() * 4;
        for (u32 a = 0; a < 16; a++) { dc.layout[a][0] = a * 16; dc.layout[a][1] = 256; dc.layout[a][2] = 2 | 4 << 4; }
        dc.base_vertex = 0;
    } else if (inline_arr) {
        vbytes = d.inline_data.size() * 4;
        for (u32 a = 0; a < 16; a++) {
            u32 f = R(VERTEX_ARRAY_FORMAT + 4 * a), size = (f >> 4) & 0xF, type = f & 0xF;
            if (!(inputs >> a & 1) || !size) {
                dc.layout[a][3] = 1;
                std::memcpy(dc.value[a], c.st.vertex_attr[a], 16);
                continue;
            }
            dc.layout[a][0] = inline_off[a];
            dc.layout[a][1] = inline_stride;
            dc.layout[a][2] = type | size << 4;
        }
        dc.base_vertex = 0;
    } else {
        dc.base_vertex = vmin;
        // (test runs) an indexed draw whose indices span far more vertices than it could use:
        // garbage in its index buffer (2026-10-30: crops written over decal indices drew
        // screen-covering triangles), logged once per frame
        if (RFOM_UNLIKELY(!d.indexed.empty() && vmax - vmin > 40000 && vmax != 0xFFFF && idx.size() < 8000 && events_on())) {
            static u64 noted_frame = ~0ull;
            if (noted_frame != frame) {
                noted_frame = frame;
                const u32 ia = loc_addr(c, (R(INDEX_ARRAY_DMA) & 0xF) == 1, R(INDEX_ARRAY_ADDRESS));
                event("bad_draw", "\"draw\":%llu,\"indices\":%zu,\"vmin\":%u,\"vmax\":%u,\"fp\":\"%08X\",\"index_at\":\"%08X\"", (unsigned long long)frame_draws,
                      idx.size(), vmin, vmax, R(SHADER_PROGRAM), ia);
                event_capture();
            }
        }
        u32 base_offset = R(VERTEX_DATA_BASE_OFFSET);
        struct AttrRange { u32 addr, attr, bytes; };
        AttrRange ranges[16];
        u32 nranges = 0;
        for (u32 a = 0; a < 16; a++) {
            u32 f = R(VERTEX_ARRAY_FORMAT + 4 * a), size = (f >> 4) & 0xF, type = f & 0xF, stride = (f >> 8) & 0xFF;
            if (!(inputs >> a & 1) || !size) {
                dc.layout[a][3] = 1;
                std::memcpy(dc.value[a], c.st.vertex_attr[a], 16);
                continue;
            }
            u32 freq = f >> 16;
            bool modulo = (R(FREQUENCY_DIVIDER_OPERATION) >> a) & 1;
            // elements this draw reads: vertices vmin..vmax, or with a frequency divider
            // vertex / freq (instancing) or vertex % freq
            u32 e0 = vmin, e1 = vmax;
            if (freq) {
                if (modulo) { e0 = 0; e1 = std::min(freq, vmax + 1) - 1; }
                else { e0 = vmin / freq; e1 = vmax / freq; }
            }
            u32 elem = type == 2 ? 4 * size : type == 4 || type == 7 ? size : type == 6 ? 4 : 2 * size;
            u32 off = R(VERTEX_ARRAY_OFFSET + 4 * a);
            // offset + VERTEX_DATA_BASE_OFFSET; local addresses wrap at 256 MB (the game stores local offsets
            // relative to a base meant for its main-memory attributes, e.g. 0x1E542D6A + 0x0475415E -> 0x02C96EC8)
            u32 rel = (off & 0x7FFFFFFF) + base_offset;
            if (!(off >> 31)) rel &= 0x0FFFFFFF;
            u32 addr = loc_addr(c, off >> 31, rel + e0 * stride);
            u32 bytes = stride * (e1 - e0) + elem;
            if (!mem::is_committed(addr) || !mem::is_committed(addr + bytes - 1)) {
                if (debug)
                    log(Log::Info, "renderer debug: attr %u offset reg %08X format %08X base offset %08X inputs %04X vp reads %04X vertices %u..%u (%s %zu ranges) -> %08X+%X",
                        a, off, f, base_offset, inputs, vp_reads, vmin, vmax, d.indexed.empty() ? "arrays" : "indexed", d.indexed.empty() ? d.arrays.size() : d.indexed.size(), addr, bytes);
                return skip("vertex array outside memory");
            }
            dc.layout[a][0] = e0 * stride;  // (made the byte address of element 0 below, when the ranges are placed)
            dc.layout[a][1] = stride;
            dc.layout[a][2] = type | size << 4 | (freq ? 0x100u : 0u) | (modulo ? 0x200u : 0u);
            dc.layout[a][3] = freq << 16;
            if (debug && a == 0)
                log(Log::Info, "renderer debug:   attr0 @%08X (offset reg %08X base %08X) stride %u type %u size %u, vertex %u: %08X %08X %08X %08X %08X | next: %08X %08X %08X %08X %08X",
                    addr, off, base_offset, stride, type, size, e0, read_be32(base + addr), read_be32(base + addr + 4), read_be32(base + addr + 8),
                    read_be32(base + addr + 12), read_be32(base + addr + 16), read_be32(base + addr + stride), read_be32(base + addr + stride + 4),
                    read_be32(base + addr + stride + 8), read_be32(base + addr + stride + 12), read_be32(base + addr + stride + 16));
            ranges[nranges++] = {addr, a, bytes};
        }
        // Interleaved attributes (one buffer, stride = the whole vertex) read overlapping ranges:
        // each merged range is copied once and its attributes point into it (the Bay Area overlook,
        // capture 105915: 170 MB of vertex copies a frame, mostly the same bytes once per attribute)
        std::sort(ranges, ranges + nranges, [](const AttrRange& x, const AttrRange& y) { return x.addr < y.addr; });
        for (u32 i = 0; i < nranges;) {
            const u32 src = ranges[i].addr & ~3u;
            u32 end = ranges[i].addr + ranges[i].bytes, j = i + 1;
            static const bool merge = [] { const char* e = std::getenv("RFOM_VERTEX_MERGE"); return !e || *e != '0'; }();  // =0: a copy per attribute (A/B)
            while (merge && j < nranges && ranges[j].addr <= end) { end = std::max(end, ranges[j].addr + ranges[j].bytes); j++; }
            for (u32 k = i; k < j; k++)  // element 0 (two's complement when it lies before the range)
                dc.layout[ranges[k].attr][0] = u32(vbytes) + (ranges[k].addr - src) - dc.layout[ranges[k].attr][0];
            copies.push_back({src, u32(vbytes), end - src});
            vbytes += (end - src + 3) & ~3u;
            i = j;
        }
        // Vertex textures (TXL in the vertex program; Heavenly Sword): the RSX's vertex texture units
        // (SET_VERTEX_TEXTURE_* at 0x900 + 0x20 * unit: offset, format, address, control0, control3,
        // filter, image rect, border) read 32-bit float textures unfiltered. Their texels go into the
        // vertex data like an attribute range (copied at record time), level 0 only; rsx_vtex samples them.
        for (u32 u = 0; u < 4; u++) {
            if (!(vtex_units >> u & 1)) continue;
            const u32 vb = 0x900 + 0x20 * u;
            const u32 off = R(vb), tf = R(vb + 4), taddr = R(vb + 8), ctl0 = R(vb + 0xC), ctl3 = R(vb + 0x10), rect = R(vb + 0x18);
            if (!(ctl0 >> 31)) continue;  // unit disabled: rsx_vtex returns 0
            const u32 base_fmt = (tf >> 8) & 0x9F, w = rect >> 16, h = rect & 0xFFFF;
            const u32 kind = base_fmt == 0x9C ? 1u : base_fmt == 0x9B ? 4u : 0u;
            if (!kind || !w || !h) {
                note(fmt_text("vertex texture unit %u: format %02X %ux%u not supported (reads 0)", u, base_fmt, w, h).c_str());
                continue;
            }
            const bool linear = (tf >> 8) & 0x20;
            const u32 bpp = kind * 4, pitch = linear ? (ctl3 & 0xFFFFF) : 0;
            if (!linear && ((w & (w - 1)) || (h & (h - 1)))) return skip("swizzled vertex texture with a size that is not a power of two");
            const u32 bytes = linear ? pitch * (h - 1) + w * bpp : w * h * bpp;
            const u32 addr = loc_addr(c, (tf & 3) == 2, off);
            if (!mem::is_committed(addr) || !mem::is_committed(addr + bytes - 1)) return skip("vertex texture outside memory");
            if (debug)
                log(Log::Info, "renderer debug:   vertex texture %u @%08X format %02X %ux%u pitch %u address %08X", u, addr, base_fmt, w, h, pitch, taddr);
            dc.vtex[u][0] = u32(vbytes);
            dc.vtex[u][1] = pitch;
            dc.vtex[u][2] = w | h << 16;
            dc.vtex[u][3] = kind | (taddr & 0xF) << 8 | ((taddr >> 8) & 0xF) << 12 | ilog2(w) << 16 | ilog2(h) << 24;
            copies.push_back({addr, u32(vbytes), bytes});
            vbytes += (u64(bytes) + 3) & ~u64(3);
        }
    }
    if (vtex_units && (immediate || inline_arr)) return skip("vertex texture fetch with immediate / inline vertex data");
    D3D12_GPU_VIRTUAL_ADDRESS vb_gpu = 0;
    if (immediate) {
        Upload vb = upload(std::max<u64>(vbytes, 16), 16);
        u32* out = reinterpret_cast<u32*>(vb.cpu);
        for (size_t i = 0; i < d.immediate.size(); i++) out[i] = bswap(std::bit_cast<u32>(d.immediate[i]));  // big-endian like guest data
        vb_gpu = vb.gpu;
    } else if (inline_arr) {
        Upload vb = upload(std::max<u64>(vbytes, 16), 16);
        u32* out = reinterpret_cast<u32*>(vb.cpu);
        for (size_t i = 0; i < d.inline_data.size(); i++) out[i] = bswap(d.inline_data[i]);  // the FIFO words are big-endian guest data
        vb_gpu = vb.gpu;
    } else {
        if (vb_reuse_serial != list_serial || vb_reuse_transfers != c.transfer_version()) {
            vb_reuse.clear();
            vb_reuse_serial = list_serial;
            vb_reuse_transfers = c.transfer_version();
        }
        bool local = !copies.empty();
        for (const VertexCopy& cp : copies) local = local && cp.src >= kLocalBase;
        u64 vkey = local ? hash_words(copies.data(), copies.size() * sizeof(VertexCopy)) : 0;
        if (auto it = local ? vb_reuse.find(vkey) : vb_reuse.end(); it != vb_reuse.end()) {
            vb_gpu = it->second;
        } else {
            Upload vb = upload(std::max<u64>(vbytes, 16), 16);
            for (const VertexCopy& cp : copies) std::memcpy(vb.cpu + cp.offset, base + cp.src, cp.bytes);
            vertex_bytes += vbytes;
            vb_gpu = vb.gpu;
            if (local) vb_reuse[vkey] = vb_gpu;
        }
    }
    D3D12_GPU_VIRTUAL_ADDRESS ib_gpu = idx_entry ? idx_entry->gpu : 0;  // (a cached list: its GPU copy)
    if (!ib_gpu) {
        Upload ib = upload(idx.size() * 4, 16);
        std::memcpy(ib.cpu, idx.data(), idx.size() * 4);
        index_bytes += idx.size() * 4;
        ib_gpu = ib.gpu;
    }

    // viewport transform: window = clip / w * scale + offset; D3D clip space from window coordinates
    float W = float(tg.width), H = float(tg.height);  // logical pixels; the AA scale is in the D3D viewport
    float sx = as_float(R(VIEWPORT_SCALE)), sy = as_float(R(VIEWPORT_SCALE + 4)), sz = as_float(R(VIEWPORT_SCALE + 8));
    float ox = as_float(R(VIEWPORT_OFFSET)), oy = as_float(R(VIEWPORT_OFFSET + 4)), oz = as_float(R(VIEWPORT_OFFSET + 8));
    // Window row y is memory row y whatever the SHADER_WINDOW origin: FoM's front end uses origin
    // "bottom" with a negative viewport y scale, R2's uses "top" with a positive one (2026-10-26:
    // its loading screen was upside down with the earlier "mirror image" guess for "top"), and
    // both are upright with the same transform. The origin bit only chooses the direction of the
    // fragment program's f[WPOS].y (below).
    float xf[3][4] = {{2 * sx / W, 0, 0, 2 * ox / W - 1}, {0, -2 * sy / H, 0, 1 - 2 * oy / H}, {0, 0, sz, oz}};
    std::memcpy(dc.xform, xf, sizeof xf);
    dc.branch_bits = R(TRANSFORM_BRANCH_BITS);
    // (only the constants the program reads: R2 changes them for nearly every draw and the whole
    // 468 were 27 MB of copies a frame at the Bay Area overlook, capture 105915; the block is
    // reused while the constants stay and it is large enough. RFOM_VCB_FULL=1: always all of them)
    static const bool vcb_full = std::getenv("RFOM_VCB_FULL") || std::getenv("RFOM_FIX_SCALED_PALETTE") || std::getenv("RFOM_PALETTE_COPY");
    u32 vcb_need = u32(kVpConstants);
    if (!vcb_full)
        if (auto it = vs_consts.find(vs_key); it != vs_consts.end()) vcb_need = std::max(it->second, 1u);
    if (vcb_serial != list_serial || vcb_version != c.const_version() || vcb_count < vcb_need) {
        Upload vcb = upload(sizeof(float) * 4 * vcb_need, 256);
        vcb_uploads++;
        std::memcpy(vcb.cpu, c.st.constants, sizeof(float) * 4 * vcb_need);
        vcb_count = vcb_need;
        // RFOM_FIX_SCALED_PALETTE="lo:hi" (debugging the stretched corpses): 3-row matrices from
        // constant lo to hi with a column longer than 1.5 lose their scale (Gram-Schmidt on the
        // columns of the 3x3 part, translation kept)
        static const std::pair<int, int> fix_range = [] {
            int lo = 0, hi = -1;
            if (const char* e = std::getenv("RFOM_FIX_SCALED_PALETTE")) std::sscanf(e, "%d:%d", &lo, &hi);
            return std::pair<int, int>{lo, std::min(hi, 467)};
        }();
        // RFOM_PALETTE_COPY="lo:hi:src": every 3-row matrix from constant lo to hi becomes a copy of
        // the one at src (bisecting which palette slot moves a skinned part)
        static const std::array<int, 3> copy_range = [] {
            std::array<int, 3> v{0, -1, 0};
            if (const char* e = std::getenv("RFOM_PALETTE_COPY")) std::sscanf(e, "%d:%d:%d", &v[0], &v[1], &v[2]);
            v[1] = std::min(v[1], 467);
            return v;
        }();
        if (RFOM_UNLIKELY(copy_range[1] >= 0 && copy_range[2] >= 0 && copy_range[2] + 2 <= 467)) {
            float* k = reinterpret_cast<float*>(vcb.cpu);
            const float* src = reinterpret_cast<const float*>(c.st.constants) + 4 * copy_range[2];
            for (int m = copy_range[0]; m + 2 <= copy_range[1]; m += 3) std::memcpy(k + 4 * m, src, 12 * sizeof(float));
        }
        if (RFOM_UNLIKELY(fix_range.second >= 0)) {
            float* k = reinterpret_cast<float*>(vcb.cpu);
            for (int m = fix_range.first; m + 2 <= fix_range.second; m += 3) {
                float* r = k + 4 * m;  // rows r[0..3], r[4..7], r[8..11]
                auto col = [&](int j) { return std::array<float, 3>{r[j], r[4 + j], r[8 + j]}; };
                auto len = [](const std::array<float, 3>& v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
                if (len(col(0)) <= 1.5f && len(col(1)) <= 1.5f && len(col(2)) <= 1.5f) continue;
                std::array<float, 3> a = col(0), b = col(1);
                float la = len(a);
                if (la < 1e-6f) continue;
                for (float& x : a) x /= la;
                float d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
                for (int i = 0; i < 3; i++) b[i] -= d * a[i];
                float lb = len(b);
                if (lb < 1e-6f) continue;
                for (float& x : b) x /= lb;
                std::array<float, 3> cc{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
                const std::array<float, 3> c2 = col(2);
                if (cc[0] * c2[0] + cc[1] * c2[1] + cc[2] * c2[2] < 0) for (float& x : cc) x = -x;
                for (int i = 0; i < 3; i++) { r[4 * i] = a[i]; r[4 * i + 1] = b[i]; r[4 * i + 2] = cc[i]; }
            }
        }
        vcb_gpu = vcb.gpu;
        vcb_serial = list_serial;
        vcb_version = c.const_version();
    }
    // RFOM_RTAO: an opaque scene draw before the AO point stores its vertices' clip positions;
    // RFOM_RTSHADOW: an opaque draw into a shadow map (Z16 depth) its map-space positions
    dc.pad0 = ~0u;
    u32 rt_slot = ~0u, rt_epoch = 0;
    const bool rt_solid = topo == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE && zs && !real_blend && (R(DEPTH_TEST_ENABLE) & 1) && (R(DEPTH_MASK) & 1) &&
                          !immediate && !inline_arr;
    const bool rt_opaque = rt_solid && !(R(ALPHA_TEST_ENABLE) & 1);
    // Programs that kill on a texture are cut-outs the AO / reflection rays cannot see (R2's litter
    // decals: paper and leaves on a card just above the floor; chain-link fences): traced as solid
    // cards they darkened the floor under a decal in a sharp rectangle (owner capture 110060) and
    // the buildings behind fences. 7-13 % of the scene draws. RFOM_RT_KIL=1: traced as before.
    static const bool rt_kil_solid = std::getenv("RFOM_RT_KIL") && *std::getenv("RFOM_RT_KIL") == '1';
    const bool rt_kil = !rt_kil_solid && ps_kill.count(game_ps_key);
    // RFOM_RTSHADOW cut-out casters: alpha-tested draws into a shadow map whose program is a
    // cut-out (cutout_of) on a 2D unit; their look-up's coordinate and fade go to the vertex store
    RtCut rt_cut;
    u32 rt_cut_bits = 0;
    // (RFOM_RTSHADOW_CUTOUTS=0: left out, as before; =solid (debugging): traced without their alpha test)
    static const char* cut_env = std::getenv("RFOM_RTSHADOW_CUTOUTS");
    static const bool rts_cutouts = !(cut_env && *cut_env == '0'), rts_cut_solid = cut_env && std::strcmp(cut_env, "solid") == 0;
    if (rt_on && rtshadow && rts_cutouts && rt_solid && !rt_opaque && zs->format == 1 && alpha_compare(R(ALPHA_FUNC)))
        if (auto it = ps_cutout.find(game_ps_key); it != ps_cutout.end()) {
            const Cutout& k = it->second;
            const bool ok = pv.fp32_out ? k.ok_full : k.ok_half;
            const u32 u = k.unit;
            if (ok && (units >> u & 1) && !((pv.shadow | pv.cube | pv.volume) >> u & 1) && srvs[u]) {
                const u32 fm = pv.fp32_out ? k.fm_full : k.fm_half, cf = pv.fp32_out ? k.cf_full : k.cf_half;
                rt_cut_bits = 2u | u32(k.tk) << 4 | u32(k.cu) << 8 | u32(k.cv) << 10 | fm << 12 | cf << 16;
                rt_cut = RtCut{srvs[u], pc.remap[u][0], pc.remap[u][1], pc.remap[u][2],
                               rts_cut_solid ? 0u : u32(pc.alpha[0]) /* (as the draw: RFOM_DEBUG_RAW 'a' = 0, none) */,
                               pc.alpha[2] != 0.0f ? 1u : 0u,
                               float(R(ALPHA_REF) & 0xFF) / 255.0f, pc.tex_scale[u][0], pc.tex_scale[u][1]};
            }
        }
    // (RFOM_RTREFLECT: the scene for the water's rays, the water itself left out)
    const bool rt_scene = (rtao_on() || (rt_on && rtreflect)) && rt_opaque && !rt_kil && ssao_frame != frame && zs->format == 2 && tg.color[0] && tg.width >= 640 &&
                          !rtr_water;
    const bool rt_caster = rt_on && rtshadow && (rt_opaque || rt_cut_bits) && zs->format == 1;
    // (RFOM_RTSHADOW / RFOM_RTREFLECT: the frame's scene projection, from its first opaque scene draw)
    if (rt_on && (rtshadow || rtreflect) && rts_proj_frame != frame && rt_opaque && zs->format == 2 && tg.color[0] && tg.width >= 640 &&
        scene_projection(c, rts_P))
        rts_proj_frame = frame;
    if (rt_scene || rt_caster) {
        if (rt_frame != frame) {
            rt_frame = frame;
            rt_cursor = rt_idx_used = 0;
            rt_geoms.clear();
            rts_maps.clear();
        }
        const u32 nv = vmax - vmin + 1;
        if (u64(rt_cursor) + nv <= rt_vert_cap && u64(rt_idx_used) + idx.size() <= rt_idx_cap) {
            rt_slot = rt_cursor;
            rt_cursor += nv;
            dc.pad0 = rt_slot;
            dc.pad1 = rt_caster ? 1u | rt_cut_bits : 0u;
            if (rt_caster) {
                RtsMap& m = rts_maps[zs];
                if (m.consumed) {  // drawn into again after a pass read it: a new set
                    m.epoch++;
                    m.consumed = false;
                }
                rt_epoch = m.epoch;
                if (R(POLY_OFFSET_FILL_ENABLE) & 1) {
                    m.bias = std::max(m.bias, as_float(R(POLYGON_OFFSET_BIAS)) / 65535.0f);
                    m.slope = std::max(m.slope, as_float(R(POLYGON_OFFSET_SCALE)));
                }
            }
            barrier(rt_verts, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
    }
    Upload dcb = upload(sizeof dc, 256);
    std::memcpy(dcb.cpu, &dc, sizeof dc);

    // fragment constants
    Upload pcb = upload(sizeof pc + 256 * 16, 256);  // the whole cbuffer the shader declares
    std::memcpy(pcb.cpu, &pc, sizeof pc);
    std::memcpy(pcb.cpu + sizeof pc, fp.constants.data(), fp.constants.size() * 4);
    // RFOM_DEBUG_FP_CONSTS=n (with RFOM_RENDER_DEBUG): the draw's first n fragment constants
    if (debug) {
        static const u32 nfc = std::getenv("RFOM_DEBUG_FP_CONSTS") ? u32(std::atoi(std::getenv("RFOM_DEBUG_FP_CONSTS"))) : 0;
        if (nfc) {
            std::string s;
            for (u32 k = 0; k < std::min<size_t>(nfc, fp.constants.size() / 4); k++)
                s += fmt_text(" fc%u=(%g %g %g %g)", k, fp.constants[4 * k], fp.constants[4 * k + 1], fp.constants[4 * k + 2], fp.constants[4 * k + 3]);
            log(Log::Info, "renderer debug:   fragment constants:%s", s.c_str());
        }
    }

    // pipeline state
    u32 blend_on = R(BLEND_ENABLE) & 1, sf = R(BLEND_SFACTOR), df = R(BLEND_DFACTOR), eq = R(BLEND_EQUATION), cm = R(COLOR_MASK);
    static const auto mrt_masks_on = [] { static const bool on = [] { const char* e = std::getenv("RFOM_MRT_MASK"); return !(e && *e == '0'); }(); return on; };
    const u32 mrt_mask = mrt_masks_on() ? R(COLOR_MASK_MRT) & 0xFFF0u : 0u;
    // RFOM_SSAO: once per frame, before the first draw that really blends (not ONE / ZERO) into a
    // Z24 colour target (the scene's opaque block is complete there)
    // RFOM_SSR: right after, same point
    // RFOM_WATER without RFOM_SSR: the pass only leaves its snapshot
    // (the depth surface must have had >= 300 draws this frame: R2 blends its lights additively into
    // a 1280x704 light buffer with a Z24 depth early in the frame, before the material pass)
    if (zs && (ao_on() || ssr > 0 || water > 0)) {
        if (zs->draws_frame != frame) { zs->draws_frame = frame; zs->draws_in_frame = 0; }
        zs->draws_in_frame++;
    }
    if ((tg.sx >= 2 || tg.aa_x >= 2) && tg.width >= 640) aa_scene_frame = frame;
    if (ao_on() && ssao_frame != frame) {
        // (R2's scene and material passes draw into the 2x AA buffer, its light buffer does not: in
        // sparse views the scene pass has fewer than 300 draws and the frame went without AO — RTAO
        // dropping out at fixed places / view angles and while sprinting, owner run 115)
        const bool scene = zs && zs->format == 2 && tg.color[0] && tg.color[0]->dxgi == DXGI_FORMAT_B8G8R8A8_UNORM && tg.width >= 640 &&
                           (zs->draws_in_frame >= 300 || tg.sx >= 2 || tg.aa_x >= 2);
        if (ao_material_frame == frame && tg.color[0] != ao_scene_tg.color[0]) {
            ssao_pass(c, ao_scene_tg, ao_P);  // the light pre-pass's material pass is complete
        } else if (ao_material_frame != frame && scene && (R(DEPTH_TEST_ENABLE) & 1) && !(R(DEPTH_MASK) & 1) && !real_blend &&
                   scene_projection(c, ao_P)) {
            ao_material_frame = frame;
            ao_scene_tg = tg;
        }
    }
    if (((ao_on() && ssao_frame != frame && ao_material_frame != frame) || ((ssr > 0 || water > 0) && ssr_frame != frame)) && real_blend && zs &&
        zs->format == 2 && tg.color[0] && tg.color[0]->dxgi == DXGI_FORMAT_B8G8R8A8_UNORM && tg.width >= 640 && zs->draws_in_frame >= 300) {
        if (ao_on() && ssao_frame != frame && ao_material_frame != frame) ssao_pass(c, tg);
        if ((ssr > 0 || water > 0) && ssr_frame != frame) ssr_pass(c, tg);
    }
    u32 cull_on = R(CULL_FACE_ENABLE) & 1, cull = R(CULL_FACE), front = R(FRONT_FACE);
    if (!front) front = 0x901;  // never written: the context's start value, CCW (see the pipeline's FrontCounterClockwise; also keeps old pipeline-library entries for "front 0" from being reused)
    if (cull_on && cull == 0x408) return skip("culling front and back faces");
    u32 depth_func = R(DEPTH_FUNC), depth_write = R(DEPTH_MASK) & 1;
    u32 rt_formats[4] = {};
    for (u32 i = 0; i < 4; i++) rt_formats[i] = tg.color[i] ? u32(tg.color[i]->dxgi) : 0u;
    bool two_sided = R(TWO_SIDED_STENCIL_TEST_ENABLE) & 1, offset_on = R(POLY_OFFSET_FILL_ENABLE) & 1;
    // ZMINMAX_CONTROL bit 0: cull primitives outside the near/far range (libgcm cullNearFarEnable).
    // Level 1 runs with it off: geometry beyond the far plane is drawn at the far depth, so with
    // D3D's depth clip on, mid-distance terrain vanished (trees and rocks left floating).
    u32 depth_clip = R(ZMINMAX_CONTROL) & 1;
    // Polygon offset is part of the D3D12 pipeline state. The game changes the slope factor a
    // little on nearly every shadow-map draw (2,854 distinct values in 3,000 new pipelines at level
    // 5-0: a new pipeline per draw, created inline up to 4 ms per frame). The key and the desc use
    // the bias as the integer D3D applies and the slope factor rounded to 6 mantissa bits (< 2 %).
    // With dynamic depth bias (list9) the offset is not in the pipeline at all: set per draw below.
    const bool dyn_bias = list9 != nullptr;
    const s32 offset_bias = offset_on ? s32(as_float(R(POLYGON_OFFSET_BIAS))) : 0;
    const u32 offset_scale_bits = offset_on ? (R(POLYGON_OFFSET_SCALE) + 0x10000u) & 0xFFFE0000u : 0u;
    const u32 key_offset_on = dyn_bias ? 0u : u32(offset_on), key_scale = dyn_bias ? 0u : offset_scale_bits, key_bias = dyn_bias ? 0u : u32(offset_bias);
    // (RFOM_RTSHADOW's coordinate run / RFOM_RTREFLECT's direction run, `coord`: one RGBA32F target, no
    // blending, no depth / stencil writes)
    auto pipeline = [&](u64 ps_key, const std::vector<u8>* ps, bool coord, std::string& why) -> ID3D12PipelineState* {
        ft::Scope ft_scope(ft::Shader);
        u64 pso_key = fnv_of(vs_key, fnv_of(ps_key, fnv_of(topo)));
        u32 state_words[] = {blend_on, sf, df, eq, cm, cull_on, cull, front, depth_test, depth_func, depth_write, zs ? zs->format : 0u, tg.msaa, depth_clip,
                             stencil, R(STENCIL_MASK) & 0xFF, R(STENCIL_FUNC), R(STENCIL_FUNC_MASK) & 0xFF, R(STENCIL_OP_FAIL), R(STENCIL_OP_ZFAIL),
                             R(STENCIL_OP_ZPASS), two_sided, two_sided ? R(BACK_STENCIL_FUNC) : 0u, two_sided ? R(BACK_STENCIL_OP_FAIL) : 0u,
                             two_sided ? R(BACK_STENCIL_OP_ZFAIL) : 0u, two_sided ? R(BACK_STENCIL_OP_ZPASS) : 0u, key_offset_on,
                             key_scale, key_bias, u32(dyn_bias) | (bounds && zs ? 2u : 0u),
                             tg.count, rt_formats[0], rt_formats[1], rt_formats[2], rt_formats[3], u32(coord)};
        pso_key = hash_words(state_words, sizeof state_words - (coord ? 0 : 4), pso_key);  // (unchanged keys for the game's pipelines)
        if (tg.count > 1) pso_key = fnv_of(mrt_mask | 0x10000u, pso_key);  // (SET_COLOR_MASK_MRT: single-target keys unchanged)
        auto pso_it = psos.find(pso_key);
        if (pso_it == psos.end()) {
            if (failed_psos.count(pso_key)) { why = "pipeline state creation failed"; return nullptr; }
            if (compiling.count(pso_key)) { why = kCompiling; wait_kind[2]++; return nullptr; }
            // RFOM_PSO_LOG=<n> (debugging): the state words of the first n new pipeline states
            static const int pso_log = std::getenv("RFOM_PSO_LOG") ? std::atoi(std::getenv("RFOM_PSO_LOG")) : 0;
            static int pso_logged = 0;
            if (pso_logged < pso_log) {
                pso_logged++;
                std::string w;
                for (u32 x : state_words) w += fmt_text(" %X", x);
                log(Log::Info, "renderer: new pipeline %016llx vs %016llx ps %016llx topo %u:%s", (unsigned long long)pso_key, (unsigned long long)vs_key,
                    (unsigned long long)ps_key, u32(topo), w.c_str());
            }
            auto job = std::make_unique<CompileJob>();
            job->kind = CompileJob::PSO;
            job->key = pso_key;
            job->bounds = bounds && zs && !coord;
            job->vs = *vs;
            job->ps = *ps;
            D3D12_GRAPHICS_PIPELINE_STATE_DESC& pd = job->pd;
            pd.pRootSignature = root;
            // float targets do not blend on the RSX (FP16 blending is not supported there either)
            pd.BlendState.IndependentBlendEnable = TRUE;
            for (u32 i = 0; i < 4; i++) {
                D3D12_RENDER_TARGET_BLEND_DESC& b = pd.BlendState.RenderTarget[i];
                bool fixed = !tg.color[i] || tg.color[i]->dxgi == DXGI_FORMAT_B8G8R8A8_UNORM || tg.color[i]->dxgi == DXGI_FORMAT_R8G8B8A8_UNORM ||
                             tg.color[i]->dxgi == DXGI_FORMAT_R8_UNORM || tg.color[i]->dxgi == DXGI_FORMAT_R8G8_UNORM ||
                             tg.color[i]->dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT;
                b.BlendEnable = blend_on && fixed && debug_raw.find('b') == std::string::npos;
                b.SrcBlend = blend_factor(sf & 0xFFFF, false);
                b.DestBlend = blend_factor(df & 0xFFFF, false);
                b.BlendOp = blend_op(eq & 0xFFFF);
                b.SrcBlendAlpha = blend_factor(sf >> 16, true);
                b.DestBlendAlpha = blend_factor(df >> 16, true);
                b.BlendOpAlpha = blend_op(eq >> 16);
                b.LogicOp = D3D12_LOGIC_OP_NOOP;
                b.RenderTargetWriteMask = u8(((cm >> 16) & 0xFF ? 1 : 0) | ((cm >> 8) & 0xFF ? 2 : 0) | (cm & 0xFF ? 4 : 0) | (cm >> 24 ? 8 : 0));
                // Targets 1-3 take their own mask from SET_COLOR_MASK_MRT (bits 4i..4i+3 = A, R, G, B), not the global one:
                // Killzone 2's G-buffer and light passes write colour without alpha (0xEEE0) or no second targets at all
                // (0), and the global mask had them overwrite alpha / whole targets the RSX leaves alone.
                // RFOM_MRT_MASK=0: the global mask for every target (before 2026-11-10).
                if (i > 0 && mrt_masks_on()) {
                    const u32 m4 = (mrt_mask >> (4 * i)) & 0xF;
                    b.RenderTargetWriteMask = u8((m4 & 2 ? 1 : 0) | (m4 & 4 ? 2 : 0) | (m4 & 8 ? 4 : 0) | (m4 & 1 ? 8 : 0));
                }
            }
            pd.SampleMask = ~0u;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = !cull_on ? D3D12_CULL_MODE_NONE : cull == 0x404 ? D3D12_CULL_MODE_FRONT : D3D12_CULL_MODE_BACK;
            // Winding as D3D sees the render target: no vertical flip in the transform, so unchanged
            // (the front end's full-screen quads, front CCW with back faces culled, are visible this way).
            // (front 0: FRONT_FACE never written. The console's context starts at CCW and PSGL never sets it: Dead
            // Space Extraction culled every front face, an asteroid without its lit side, a figure without a face.
            // rsx::Core::reset sets the default; captures taken before that still hold 0.)
            pd.RasterizerState.FrontCounterClockwise = (front == 0x901 || front == 0);
            pd.RasterizerState.DepthClipEnable = depth_clip ? TRUE : FALSE;  // off: depth clamped to the viewport range
            pd.DepthStencilState.DepthEnable = depth_test && debug_raw.find('d') == std::string::npos;
            pd.DepthStencilState.DepthWriteMask = depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
            pd.DepthStencilState.DepthFunc = compare_func(depth_func);
            if (stencil && debug_raw.find('s') == std::string::npos) {  // RFOM_DEBUG_RAW 's': no stencil test
                auto& ds = pd.DepthStencilState;
                ds.StencilEnable = TRUE;
                ds.StencilReadMask = u8(R(STENCIL_FUNC_MASK));
                ds.StencilWriteMask = u8(R(STENCIL_MASK));
                ds.FrontFace = {stencil_op(R(STENCIL_OP_FAIL)), stencil_op(R(STENCIL_OP_ZFAIL)), stencil_op(R(STENCIL_OP_ZPASS)), compare_func(R(STENCIL_FUNC))};
                ds.BackFace = two_sided ? D3D12_DEPTH_STENCILOP_DESC{stencil_op(R(BACK_STENCIL_OP_FAIL)), stencil_op(R(BACK_STENCIL_OP_ZFAIL)),
                                                                    stencil_op(R(BACK_STENCIL_OP_ZPASS)), compare_func(R(BACK_STENCIL_FUNC))}
                                        : ds.FrontFace;
                // the winding D3D calls front is the RSX front face (FrontCounterClockwise above)
            }
            if (dyn_bias) {
                pd.Flags |= D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS;
            } else if (offset_on) {
                // GL-style units: bias in steps of the depth format's resolution, scale per slope
                pd.RasterizerState.DepthBias = INT(offset_bias);
                pd.RasterizerState.SlopeScaledDepthBias = std::bit_cast<float>(offset_scale_bits);
            }
            pd.PrimitiveTopologyType = topo;
            pd.NumRenderTargets = tg.count;
            for (u32 i = 0; i < tg.count; i++) pd.RTVFormats[i] = tg.color[i] ? tg.color[i]->dxgi : DXGI_FORMAT_B8G8R8A8_UNORM;  // gaps: null RTVs
            if (ssr_draw) {  // RFOM_SSR: the cube-contribution target after the game's one
                pd.NumRenderTargets = tg.count + 1;
                pd.RTVFormats[tg.count] = DXGI_FORMAT_R16G16B16A16_FLOAT;
                D3D12_RENDER_TARGET_BLEND_DESC& b = pd.BlendState.RenderTarget[tg.count];
                b = D3D12_RENDER_TARGET_BLEND_DESC{};
                b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE;
                b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO;
                b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                b.LogicOp = D3D12_LOGIC_OP_NOOP;
                b.RenderTargetWriteMask = cm ? D3D12_COLOR_WRITE_ENABLE_ALL : 0;
            }
            pd.DSVFormat = zs ? (zs->format == 1 ? DXGI_FORMAT_D16_UNORM : DXGI_FORMAT_D24_UNORM_S8_UINT) : DXGI_FORMAT_UNKNOWN;
            pd.SampleDesc.Count = tg.msaa ? tg.msaa : 1;  // (RFOM_MSAA)
            if (coord) {
                pd.NumRenderTargets = 1;
                pd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
                pd.BlendState.RenderTarget[0].BlendEnable = FALSE;
                pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
                pd.DepthStencilState.StencilWriteMask = 0;
            }
            if (program_pack) pack_used(vs_key, ps_key);
            inventory::record_pso(pso_key, vs_key, ps_key, pd);
            if (!submit(std::move(job))) { why = kCompiling; wait_kind[2]++; wait_new[2]++; return nullptr; }
            pso_it = psos.find(pso_key);
            if (pso_it == psos.end()) { why = "pipeline state creation failed"; return nullptr; }
        }
        return pso_it->second;
    };
    // RFOM_RTSHADOW / RFOM_RTREFLECT: both runs' pipelines, else the game's look-up
    ID3D12PipelineState* pso_c = nullptr;
    ID3D12PipelineState* pso = nullptr;
    if (rts_map || rtr_unit < 16) {
        std::string why_c;
        const bool need_c = rts_map || rtr_trace;  // (RFOM_RTREFLECT_TRACE=0: no direction run)
        pso_c = !need_c ? nullptr : rts_map ? pipeline(rts_key_c, rts_ps_c, true, why_c) : pipeline(rtr_key_c, rtr_ps_c, true, why_c);
        pso = pso_c || !need_c ? pipeline(ps_key, ps, false, why_c) : nullptr;
        if (!pso) {
            rts_map = nullptr;
            rtr_unit = 16;
            pso_c = nullptr;
            ps = game_ps;
            ps_key = game_ps_key;
        }
    }
    if (!pso) pso = pipeline(ps_key, ps, false, why);
    if (!pso) return skip(why);

    // descriptors (the previous draw's table when it holds the same SRVs)
    u32 table;
    if (!no_srv_cache && srv_cache.valid && srv_cache.serial == list_serial && srv_cache.epoch == srv_epoch && std::memcmp(srvs, srv_cache.srvs, sizeof srvs) == 0) {
        table = srv_cache.table;
    } else {
        table = ring_pos;
        if (table + 16 > (slot + 1) * (kSrvRing / kSlots)) return skip("shader-visible descriptor ring full");
        ring_pos += 16;
        D3D12_CPU_DESCRIPTOR_HANDLE dst = srv_gpu->GetCPUDescriptorHandleForHeapStart();
        dst.ptr += size_t(table) * srv_inc;
        for (u32 u = 0; u < 16; u++) {
            D3D12_CPU_DESCRIPTOR_HANDLE d1 = dst;
            d1.ptr += size_t(u) * srv_inc;
            dev->CopyDescriptorsSimple(1, d1, cpu_srv(srvs[u]), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        srv_cache = {true, list_serial, srv_epoch, {}, table};
        std::memcpy(srv_cache.srvs, srvs, sizeof srvs);
    }

    // record
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[5];
    for (u32 i = 0; i < tg.count; i++) {
        if (tg.color[i]) {
            barrier(tg.color[i]->msaa ? tg.color[i]->ms : tg.color[i]->t, D3D12_RESOURCE_STATE_RENDER_TARGET);
            ms_target(*tg.color[i]);
            rtvs[i] = tg.color[i]->view;
        } else rtvs[i] = null_rtv;
    }
    const u32 rt_count = tg.count + (ssr_draw ? 1u : 0u);
    if (ssr_draw) {
        barrier(ssr_mrt.t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        rtvs[tg.count] = ssr_mrt.rtv;
    }
    if (zs) {
        barrier(zs->msaa ? zs->ms : zs->t, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if ((depth_test && depth_write) || stencil) ms_target(*zs);
    }
    if (zs && ((depth_test && depth_write) || stencil)) zs->gen++;
    // state set only when it differs from the previous draw of this command list
    StateCache& sc0 = state_cache;
    if (!sc0.valid || sc0.serial != list_serial || no_draw_cache) {
        sc0 = StateCache{};
        sc0.valid = true;
        sc0.serial = list_serial;
    }
    if (sc0.pso != pso) {
        list->SetPipelineState(pso);
        sc0.pso = pso;
        // a pipeline change resets the dynamic depth bias: set it again (skipping that after a
        // change made shadow-map draws use no offset, and shadows popped in and out with the
        // order of pipelines — owner captures 56676-56813, 61396-61536, 2026-10-25)
        sc0.bias_set = false;
    }
    if (dyn_bias) {
        // exact values (the integer bias D3D applied when it was baked in; the slope unrounded)
        // RFOM_POLY_BIAS_SCALE=<f> (debugging): multiplies the constant bias (units experiments)
        static const float bias_scale = std::getenv("RFOM_POLY_BIAS_SCALE") ? float(std::atof(std::getenv("RFOM_POLY_BIAS_SCALE"))) : 1.0f;
        const float bias = float(offset_bias) * bias_scale, slope = offset_on ? as_float(R(POLYGON_OFFSET_SCALE)) : 0.0f;
        if (!sc0.bias_set || sc0.bias != bias || sc0.slope != slope) {
            list9->RSSetDepthBias(bias, 0.0f, slope);
            sc0.bias_set = true;
            sc0.bias = bias;
            sc0.slope = slope;
        }
    }
    {
        bool same = sc0.view_epoch == view_epoch && sc0.rt_count == rt_count && sc0.has_dsv == (zs != nullptr) && (!zs || sc0.dsv.ptr == zs->view.ptr);
        for (u32 i = 0; same && i < rt_count; i++) same = sc0.rtvs[i].ptr == rtvs[i].ptr;
        if (!same) {
            list->OMSetRenderTargets(rt_count, rt_count ? rtvs : nullptr, FALSE, zs ? &zs->view : nullptr);
            sc0.rt_count = rt_count;
            for (u32 i = 0; i < rt_count; i++) sc0.rtvs[i] = rtvs[i];
            sc0.has_dsv = zs != nullptr;
            sc0.dsv = zs ? zs->view : D3D12_CPU_DESCRIPTOR_HANDLE{};
            sc0.view_epoch = view_epoch;
        }
    }
    D3D12_VIEWPORT vp{0, 0, W * float(tg.sx * tg.scale), H * float(tg.sy * tg.scale), 0, 1};
    if (std::memcmp(&vp, &sc0.vp, sizeof vp) != 0) { list->RSSetViewports(1, &vp); sc0.vp = vp; }
    D3D12_RECT sc = scissor(c, tg, true);
    if (sc.right <= sc.left || sc.bottom <= sc.top) return;
    if (std::memcmp(&sc, &sc0.sc, sizeof sc) != 0) { list->RSSetScissorRects(1, &sc); sc0.sc = sc; }
    u32 bcol = R(BLEND_COLOR);
    float bf[4] = {float((bcol >> 16) & 0xFF) / 255.0f, float((bcol >> 8) & 0xFF) / 255.0f, float(bcol & 0xFF) / 255.0f, float(bcol >> 24) / 255.0f};
    // CONSTANT_ALPHA (0x8003 / 0x8004) as a colour factor: D3D12 has only the whole blend factor,
    // so its RGB becomes the constant's alpha (the game adds its bloom with CONSTANT_ALPHA and
    // a blend colour of FF000000: with RGB 0 the bloom was never drawn)
    if (blend_on) {
        auto const_alpha = [](u32 f) { return f == 0x8003 || f == 0x8004; };
        auto const_color = [](u32 f) { return f == 0x8001 || f == 0x8002; };
        if (const_alpha(sf & 0xFFFF) || const_alpha(df & 0xFFFF)) {
            if (const_color(sf & 0xFFFF) || const_color(df & 0xFFFF)) note("blend: CONSTANT_COLOR and CONSTANT_ALPHA in one draw (alpha used)");
            bf[0] = bf[1] = bf[2] = bf[3];
        }
    }
    if (std::memcmp(bf, sc0.bf, sizeof bf) != 0) { list->OMSetBlendFactor(bf); std::memcpy(sc0.bf, bf, sizeof bf); }
    if (bounds && zs) {
        const float zb[2] = {std::clamp(as_float(R(0x0384)), 0.0f, 1.0f), std::clamp(as_float(R(0x0388)), 0.0f, 1.0f)};
        if (zb[0] != sc0.zbounds[0] || zb[1] != sc0.zbounds[1]) {
            list1->OMSetDepthBounds(zb[0], std::max(zb[0], zb[1]));
            sc0.zbounds[0] = zb[0];
            sc0.zbounds[1] = zb[1];
        }
    }
    if (stencil && sc0.stencil_ref != (R(STENCIL_FUNC_REF) & 0xFF)) {
        sc0.stencil_ref = R(STENCIL_FUNC_REF) & 0xFF;
        list->OMSetStencilRef(sc0.stencil_ref);
    }
    const D3D_PRIMITIVE_TOPOLOGY prim_topo = topo == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT  ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST
                                            : topo == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE ? D3D_PRIMITIVE_TOPOLOGY_LINELIST
                                                                                         : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    if (sc0.topo != prim_topo) { list->IASetPrimitiveTopology(prim_topo); sc0.topo = prim_topo; }
    if (sc0.vcb != vcb_gpu) { list->SetGraphicsRootConstantBufferView(0, vcb_gpu); sc0.vcb = vcb_gpu; }
    list->SetGraphicsRootConstantBufferView(1, dcb.gpu);
    list->SetGraphicsRootConstantBufferView(2, pcb.gpu);
    list->SetGraphicsRootShaderResourceView(3, vb_gpu);
    if (sc0.srv_table != table) {
        D3D12_GPU_DESCRIPTOR_HANDLE gt = srv_gpu->GetGPUDescriptorHandleForHeapStart();
        gt.ptr += u64(table) * srv_inc;
        list->SetGraphicsRootDescriptorTable(4, gt);
        sc0.srv_table = table;
    }
    for (u32 u = 0; u < 16; u++)
        if ((units >> u & 1) && sc0.sampler[u] != sampler_slot[u]) {
            D3D12_GPU_DESCRIPTOR_HANDLE gs = sampler_gpu->GetGPUDescriptorHandleForHeapStart();
            gs.ptr += u64(sampler_slot[u]) * sampler_inc;
            list->SetGraphicsRootDescriptorTable(kRootSampler0 + u, gs);
            sc0.sampler[u] = sampler_slot[u];
        }
    if (RFOM_UNLIKELY(ts_per_draw()) && ts_heap && open && ts_slot[slot].n) {
        u64 fp_hash = 1469598103934665603ull;
        for (u32 b = 0; b < fp.size; b++) { fp_hash ^= mem::base()[fp.address + b]; fp_hash *= 1099511628211ull; }
        auto& info = ts_info[slot];
        if (info.size() < kTsPerSlot) info.resize(kTsPerSlot);
        info[ts_slot[slot].n - 1] = fmt_text("prim %u, %zu indices (vertices %u..%u), rt %08X x%u %ux%u (AA %ux%u), zeta %08X, fp_%016llx, units %X",
            d.prim, idx.size(), vmin, vmax, tg.color[0] ? tg.color[0]->address : 0u, tg.count, tg.width, tg.height, tg.sx, tg.sy,
            R(SURFACE_ZETA_OFFSET), (unsigned long long)fp_hash, units);
    }
    if (debug) {
        // n = RFOM_DRAW_LIMIT / RFOM_DRAW_RANGE numbering (draw ranges, not the replay listing's
        // BEGIN_END count); fp_ = the program's name in rfom-rsx-replay --programs / RFOM_HIGHLIGHT_FP
        u64 fp_hash = 1469598103934665603ull;
        for (u32 b = 0; b < fp.size; b++) { fp_hash ^= mem::base()[fp.address + b]; fp_hash *= 1099511628211ull; }
        // vp_ = the vertex program's name in rfom-rsx-replay --programs (its words, big-endian, from the start slot)
        u64 vp_hash = 1469598103934665603ull;
        for (u32 slot = c.st.regs[TRANSFORM_PROGRAM_START / 4] % kVpSlots; slot < kVpSlots; slot++) {
            for (u32 k = 0; k < 4; k++)
                for (u32 sh = 24;; sh -= 8) { vp_hash ^= u8(c.st.vp_mem[slot * 4 + k] >> sh); vp_hash *= 1099511628211ull; if (!sh) break; }
            if (c.st.vp_mem[slot * 4 + 3] & 1) break;
        }
        // (SET_SHADER_PACKER is 0x1FEC: nonzero = sRGB output conversion; 0x1FC4 is SET_ATTRIB_COLOR,
        // which this line read before 2026-11-03 (RPCS3 gcm_enums.h, found through ps3recomp's notes);
        // SHADER_CONTROL 0x1D60. Logged at every change.)
        static u32 packer_last = ~0u;
        if (R(0x1FEC) != packer_last) {
            packer_last = R(0x1FEC);
            log(Log::Info, "renderer debug: shader packer (1FEC) %08X at draw %llu, shader control %08X", packer_last, (unsigned long long)frame_draws, R(0x1D60));
        }
        log(Log::Info, "renderer debug: draw n %llu prim %u -> %zu indices (vertices %u..%u%s) rt %08X x%u %ux%u (AA %ux%u) scissor %ld,%ld-%ld,%ld vs %016llx ps %016llx fp_%016llx vp_%016llx units %X",
            (unsigned long long)frame_draws, d.prim, idx.size(), vmin, vmax, immediate ? ", immediate" : inline_arr ? ", inline" : "", tg.color[0] ? tg.color[0]->address : 0u, tg.count, tg.width, tg.height,
            tg.sx, tg.sy, sc.left, sc.top, sc.right, sc.bottom, (unsigned long long)vs_key, (unsigned long long)ps_key, (unsigned long long)fp_hash, (unsigned long long)vp_hash, units);
        if (!d.indexed.empty()) {
            const u32 dma = R(INDEX_ARRAY_DMA);
            const u32 ia = loc_addr(c, (dma & 0xF) == 1, R(INDEX_ARRAY_ADDRESS));
            // RFOM_DEBUG_INDEX_DRAW=<n>: all of that draw's indices (else the first 12)
            static const u64 all_of = std::getenv("RFOM_DEBUG_INDEX_DRAW") ? std::strtoull(std::getenv("RFOM_DEBUG_INDEX_DRAW"), nullptr, 0) : 0;
            std::string first;
            for (size_t i = 0; i < std::min<size_t>(idx.size(), frame_draws == all_of ? idx.size() : 12); i++) first += fmt_text(" %u", idx[i]);
            for (auto [f, n] : d.indexed) first += fmt_text(" [%u+%u]", f, n);
            log(Log::Info, "renderer debug:   index array %08X + %u (%zu ranges, %u-bit, base %u):%s", ia, d.indexed[0].first, d.indexed.size(),
                (dma >> 4) & 0xF ? 16u : 32u, R(VERTEX_DATA_BASE_INDEX), first.c_str());
        }
        log(Log::Info, "renderer debug:   xform (%g %g %g %g) (%g %g %g %g) (%g %g %g %g) blend %u %08X/%08X mask %08X cull %u/%X/%X window %08X alpha test %u %X/%u zeta %08X format %u",
            xf[0][0], xf[0][1], xf[0][2], xf[0][3], xf[1][0], xf[1][1], xf[1][2], xf[1][3], xf[2][0], xf[2][1], xf[2][2], xf[2][3], blend_on, sf, df, cm,
            cull_on, cull, front, R(SHADER_WINDOW), R(ALPHA_TEST_ENABLE) & 1, R(ALPHA_FUNC), R(ALPHA_REF) & 0xFF, zs ? zs->address : 0u, zs ? zs->format : 0u);
        log(Log::Info, "renderer debug:   depth test %u func %X mask %u bounds %u (%08X %08X) stencil %u func %X ref %X mask %X ops %X/%X/%X write %X two-sided %u back func %X ops %X/%X/%X zminmax %X",
            R(DEPTH_TEST_ENABLE) & 1, R(DEPTH_FUNC), R(DEPTH_MASK) & 1, R(0x0380) & 1, R(0x0384), R(0x0388), R(STENCIL_TEST_ENABLE) & 1,
            R(STENCIL_FUNC), R(STENCIL_FUNC_REF), R(STENCIL_FUNC_MASK), R(STENCIL_OP_FAIL), R(STENCIL_OP_ZFAIL), R(STENCIL_OP_ZPASS), R(STENCIL_MASK),
            R(TWO_SIDED_STENCIL_TEST_ENABLE) & 1, R(BACK_STENCIL_FUNC), R(BACK_STENCIL_OP_FAIL), R(BACK_STENCIL_OP_ZFAIL), R(BACK_STENCIL_OP_ZPASS),
            R(ZMINMAX_CONTROL));
        // RFOM_DEBUG_CONSTS="0,17,32-35": those vertex program constants, per draw
        static const std::vector<u32> dbg_consts = [] {
            std::vector<u32> v;
            const char* e = std::getenv("RFOM_DEBUG_CONSTS");
            for (const char* p = e; p && *p;) {
                char* q;
                u32 a = u32(std::strtoul(p, &q, 10)), b = a;
                if (*q == '-') b = u32(std::strtoul(q + 1, &q, 10));
                for (u32 k = a; k <= b && k < 468; k++) v.push_back(k);
                p = *q == ',' ? q + 1 : (*q ? q : nullptr);
                if (p && p == q && *p) break;
            }
            return v;
        }();
        for (u32 k : dbg_consts) {
            const float* f = reinterpret_cast<const float*>(c.st.constants) + 4 * k;
            log(Log::Info, "renderer debug:   c[%u] = %g %g %g %g", k, f[0], f[1], f[2], f[3]);
        }
        if (immediate)
            for (size_t v = 0; v < d.immediate.size() / 64 && v < 4; v++)
                log(Log::Info, "renderer debug:   v%zu attr0 (%g %g %g %g) attr1 (%g %g %g %g)", v, d.immediate[v * 64], d.immediate[v * 64 + 1],
                    d.immediate[v * 64 + 2], d.immediate[v * 64 + 3], d.immediate[v * 64 + 4], d.immediate[v * 64 + 5], d.immediate[v * 64 + 6],
                    d.immediate[v * 64 + 7]);
        for (u32 u = 0; u < 16; u++)
            if (units >> u & 1)
                log(Log::Info, "renderer debug:   tex%u srv %u scale %g %g remap %08X offset %08X loc %u format %02X %ux%u (dim %u depth %u mips %u, filter %08X address %08X control0 %08X border %08X)", u, srvs[u], pc.tex_scale[u][0], pc.tex_scale[u][1],
                    pc.remap[u][0], R(TEXTURE_OFFSET + 0x20 * u), R(TEXTURE_FORMAT + 0x20 * u) & 3, (R(TEXTURE_FORMAT + 0x20 * u) >> 8) & 0xFF,
                    R(TEXTURE_IMAGE_RECT + 0x20 * u) >> 16, R(TEXTURE_IMAGE_RECT + 0x20 * u) & 0xFFFF, (R(TEXTURE_FORMAT + 0x20 * u) >> 4) & 0xF,
                    R(TEXTURE_CONTROL3 + 4 * u) >> 20, R(TEXTURE_FORMAT + 0x20 * u) >> 16, R(TEXTURE_FILTER + 0x20 * u), R(TEXTURE_ADDRESS + 0x20 * u),
                    R(TEXTURE_CONTROL0 + 0x20 * u), R(TEXTURE_BORDER_COLOR + 0x20 * u));
    }
    D3D12_INDEX_BUFFER_VIEW ibv{ib_gpu, UINT(idx.size() * 4), DXGI_FORMAT_R32_UINT};
    list->IASetIndexBuffer(&ibv);
    if (rts_map) {  // RFOM_RTSHADOW: (1) the map coordinates, (2) the trace; (3) the pass itself below
        barrier(rts_coord.t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float zero[4] = {};
        list->ClearRenderTargetView(rts_coord.rtv, zero, 0, nullptr);
        list->OMSetRenderTargets(1, &rts_coord.rtv, FALSE, zs ? &zs->view : nullptr);
        list->SetPipelineState(pso_c);
        list->DrawIndexedInstanced(UINT(idx.size()), 1, 0, 0, 0);
        ts_mark(2);
        rtshadow_trace(rts_map, zs, tg.color[0], pass_w, pass_h, pc.tex_scale[rts_map_unit]);
        ts_mark(ts_cur);
        barrier(rts_vis.t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (zs) barrier(zs->t, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        list->SetPipelineState(pso);
        list->OMSetRenderTargets(rt_count, rt_count ? rtvs : nullptr, FALSE, zs ? &zs->view : nullptr);
        if (dyn_bias && sc0.bias_set) list9->RSSetDepthBias(sc0.bias, 0.0f, sc0.slope);  // (reset by the pipeline change)
    }
    if (rtr_unit < 16 && rtr_trace) {  // RFOM_RTREFLECT: (1) the reflection rays, (2) the trace; (3) the water itself below
        barrier(rtr_dir.t, D3D12_RESOURCE_STATE_RENDER_TARGET);  // (not cleared: the stamps tell the draws apart)
        list->OMSetRenderTargets(1, &rtr_dir.rtv, FALSE, &zs->view);
        list->SetPipelineState(pso_c);
        list->DrawIndexedInstanced(UINT(idx.size()), 1, 0, 0, 0);
        Surface& cs = *tg.color[0];
        ts_mark(3);
        rtreflect_trace(zs, &cs, cs.width * cs.scale, cs.height * cs.scale, rtr_step(tg.sx * cs.scale), rtr_step(tg.sy * cs.scale), rtr_draw_stamp);
        ts_mark(ts_cur);
        barrier(rtr_col.t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        barrier(zs->t, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        barrier(cs.t, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->SetPipelineState(pso);
        list->OMSetRenderTargets(rt_count, rt_count ? rtvs : nullptr, FALSE, &zs->view);
        if (dyn_bias && sc0.bias_set) list9->RSSetDepthBias(sc0.bias, 0.0f, sc0.slope);
    }
    list->DrawIndexedInstanced(UINT(idx.size()), 1, 0, 0, 0);
    drawn++;
    if (rt_slot != ~0u) {  // RFOM_RTAO: the draw's triangles, indices relative to its first slot
        const u64 at = (u64(frame % kSlots) * rt_idx_cap + rt_idx_used) * 4;
        u32* out = reinterpret_cast<u32*>(rt_idx_cpu + at);
        for (size_t i = 0; i < idx.size(); i++) out[i] = idx[i] - vmin;
        rt_geoms.push_back({zs, rt_slot, vmax - vmin + 1, u32(idx.size()), rt_idx->GetGPUVirtualAddress() + at, rt_epoch, u32(frame_draws), rt_cut});
        rt_idx_used += u32(idx.size());
    }
    static u64 post_frame = ~0ull;  // once per frame (R2 samples its AA surface in several passes)
    if ((post_aa || sharpen > 0) && post_frame != frame && is_aa_resolve(c, tg, units)) {
        post_frame = frame;
        if (post_aa) post_aa_pass(*tg.color[0]);  // RFOM_POSTAA
        if (sharpen > 0) sharpen_pass(*tg.color[0]);  // RFOM_SHARPEN
    }
}

#endif // _WIN32

// Minimal PNG writer (stored deflate blocks): rendered frames for inspection.
void write_png(const std::string& path, const std::vector<u32>& bgra, u32 w, u32 h, bool alpha) {
    static u32 crc_table[256];
    if (!crc_table[1])
        for (u32 n = 0; n < 256; n++) {
            u32 c = n;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            crc_table[n] = c;
        }
    auto crc = [&](const u8* p, size_t n, u32 c = 0xFFFFFFFFu) { for (size_t i = 0; i < n; i++) c = crc_table[(c ^ p[i]) & 0xFF] ^ (c >> 8); return c; };
    std::vector<u8> raw;
    raw.reserve(size_t(w * (alpha ? 4 : 3) + 1) * h);
    for (u32 y = 0; y < h; y++) {
        raw.push_back(0);
        for (u32 x = 0; x < w; x++) {
            u32 p = bgra[size_t(y) * w + x];
            raw.push_back(u8(p >> 16));
            raw.push_back(u8(p >> 8));
            raw.push_back(u8(p));
            if (alpha) raw.push_back(u8(p >> 24));
        }
    }
    std::vector<u8> z = {0x78, 0x01};
    for (size_t pos = 0; pos < raw.size() || pos == 0;) {
        size_t n = std::min<size_t>(65535, raw.size() - pos);
        bool last = pos + n >= raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back(u8(n));
        z.push_back(u8(n >> 8));
        z.push_back(u8(~n));
        z.push_back(u8(~n >> 8));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
        if (last) break;
    }
    u32 a = 1, b = 0;
    for (u8 c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    u32 adler = b << 16 | a;
    for (int k = 3; k >= 0; k--) z.push_back(u8(adler >> (8 * k)));
    std::ofstream f(path, std::ios::binary);
    auto be32 = [&](u32 v) { u8 x[4] = {u8(v >> 24), u8(v >> 16), u8(v >> 8), u8(v)}; f.write(reinterpret_cast<char*>(x), 4); };
    auto chunk = [&](const char* type, const std::vector<u8>& data) {
        be32(u32(data.size()));
        std::vector<u8> td(type, type + 4);
        td.insert(td.end(), data.begin(), data.end());
        f.write(reinterpret_cast<const char*>(td.data()), std::streamsize(td.size()));
        be32(~crc(td.data(), td.size()));
    };
    f.write("\x89PNG\r\n\x1a\n", 8);
    std::vector<u8> ihdr = {u8(w >> 24), u8(w >> 16), u8(w >> 8), u8(w), u8(h >> 24), u8(h >> 16), u8(h >> 8), u8(h), 8, u8(alpha ? 6 : 2), 0, 0, 0};
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
}


// --- startup precompile ----------------------------------------------------------------------------

// R2's programs live in the executable (its data segment): fragment programs as records {ucode
// bytes, input mask, SHADER_CONTROL, 0, header bytes, n, 0x18 + 4n (offset of the n constant
// patch lists, none: 0), ...} followed by the ucode (390 in BCES00226), vertex programs as {count
// << 16, input mask, output mask, 0x0020FFFF, 0x20, 0, 0, 0} and count instructions (159). Every
// fragment / vertex program a capture or survey dumped is one of them (2026-10-29: 485 / 116).
namespace {
struct ExeFp { const u8* code; u32 size, control; };
struct ExeVp { std::vector<u32> words; };

// the fragment program at p: key (instructions only, as fragment_info) and size; false without an
// end within limit bytes
bool fp_extent(const u8* p, u32 limit, u64& key, u32& size) {
    u64 h = 1469598103934665603ull;
    for (u32 pos = 0; pos + 16 <= limit; pos += 16) {
        const u8* q = p + pos;
        h = hash_words(q, 16, h);
        auto word = [&](int k) { u32 x = read_be32(q + 4 * k); return (x >> 16) | (x << 16); };
        bool constant = false;
        for (int k = 1; k <= 3; k++) if ((word(k) & 3) == 2) constant = true;
        if (constant) pos += 16;
        if (word(0) & 1) {
            key = h;
            size = pos + 16;
            return size <= limit;
        }
    }
    return false;
}

void scan_executable(const std::vector<std::pair<u32, u32>>& ranges, std::vector<ExeFp>& fps, std::vector<ExeVp>& vps) {
    const u8* base = mem::base();
    for (auto [lo, hi] : ranges) {
        for (u32 a = (lo + 3) & ~3u; a + 32 <= hi; a += 4) {
            const u8* p = base + a;
            auto w = [&](int k) { return read_be32(p + 4 * k); };
            // fragment program record
            const u32 us = w(0), hs = w(4), nc = w(5);
            if (w(3) == 0 && us && us <= 0x10000 && !(us & 15) && hs >= 0x18 && hs <= 0x1000 && !(hs & 3) && nc <= 256 &&
                (nc == 0 || w(6) == 0x18 + 4 * nc) && !(w(1) >> 26) && (w(2) & 0x00FFFF00) == 0x8400 && a + hs + us <= hi) {
                u64 key;
                u32 size;
                if (fp_extent(p + hs, us, key, size) && size == us) {
                    fps.push_back({p + hs, us, w(2)});
                    a += hs + us - 4;
                    continue;
                }
            }
            // vertex program record
            const u32 cnt = w(0) >> 16;
            if (!(a & 15) && !(w(0) & 0xFFFF) && cnt && cnt <= 512 && !(w(1) >> 16) && w(4) == 0x20 && !w(5) && !w(6) && !w(7) &&
                a + 0x20 + cnt * 16 <= hi) {
                u32 end = 0;
                while (end < cnt && !(read_be32(p + 0x20 + end * 16 + 12) & 1)) end++;
                if (end == cnt - 1) {
                    ExeVp v;
                    v.words.resize(cnt * 4);
                    for (u32 i = 0; i < cnt * 4; i++) v.words[i] = read_be32(p + 0x20 + 4 * i);
                    vps.push_back(std::move(v));
                    a += 0x20 + cnt * 16 - 4;
                }
            }
        }
    }
}
} // namespace

// RFOM_RSX_PACK bookkeeping. pack_used: a new pipeline state's shaders (a draw's first use of this pair); those the
// precompile built from the pack are counted once and recorded in the inventory as drawn with. (A state the
// precompile rebuilt from the inventory never comes here: the counts are exact on a fresh user folder, low after.)
void Renderer::Impl::pack_used(u64 vs_key, u64 ps_key) {
    if (auto it = pack_vs.find(vs_key); it != pack_vs.end() && !it->second.used) {
        it->second.used = true;
        pack_stat[0]++;
        const std::vector<u32>& w = it->second.vp->words;
        inventory::record_vs(vs_key, 0, -1, w.data(), u32(w.size() / 4));
    }
    if (auto it = pack_ps.find(ps_key); it != pack_ps.end() && !it->second.used) {
        PackPs& p = it->second;
        p.used = true;
        pack_stat[1]++;
        inventory::record_ps(ps_key, p.fp_key, p.fp->code, p.size, p.v);
    }
}
// a pixel shader built at its first use although a pack was precompiled: a variant the rules did not foresee, or
// a program the pack does not hold (the first ones are logged: what to teach the rules / the scanner)
void Renderer::Impl::pack_late_ps(const FpInfo& info, const PsVariant& v, u64 key) {
    const bool known = pack_fp.count(info.key) != 0;
    pack_stat[known ? 3 : 4]++;
    static u32 logged = 0;
    if (logged++ < 48)
        log(Log::Info, "renderer: program pack: fragment program %016llx %s: shader %016llx built at first use (fp32 %u, outputs %u, depth %u, shadow %X, "
            "cube %X, volume %X, flags %X)", (unsigned long long)info.key, known ? "is drawn in a variant the rules did not give" : "is not in the pack",
            (unsigned long long)key, v.fp32_out, v.outputs, v.depth_export, v.shadow, v.cube, v.volume, v.glass);
}
void Renderer::Impl::pack_report() {
    log(Log::Info, "renderer: program pack: drawn with so far: %llu prebuilt vertex shaders, %llu prebuilt pixel shaders; built at first use: %llu vertex "
        "shaders, %llu pixel shader variants of the pack's programs, %llu of programs not in the pack; %llu new pipeline states found in the library "
        "by their description", (unsigned long long)pack_stat[0], (unsigned long long)pack_stat[1], (unsigned long long)pack_stat[2],
        (unsigned long long)pack_stat[3], (unsigned long long)pack_stat[4], (unsigned long long)pack_state_hits);
}

// Builds every shader and pipeline state of the inventory (what earlier runs drew with) and
// every program of the executable (ranges: its loaded segments), the latter with the draw state
// most of the game's draws have (one target, no shadow / cube / volume units): what is on disk
// already (FXC cache, pipeline library) only loads, the rest compiles on all cores. Runs before
// the game starts; afterwards the renderer's caches hold it all and the game's draws find
// everything there. progress(done, total, phase) between steps.
bool Renderer::Impl::precompile(const std::vector<std::pair<u32, u32>>& ranges, const std::function<void(u32, u32, const char*)>& progress) {
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    std::vector<ExeFp> exe_fp;
    std::vector<ExeVp> exe_vp;
    static const bool from_exe = [] { const char* e = std::getenv("RFOM_PRECOMPILE_EXE"); return !e || *e != '0'; }();
    if (from_exe) scan_executable(ranges, exe_fp, exe_vp);
    // RFOM_RSX_PACK=<file> (opt-in, Killzone 2): the program pack's vertex programs and the pixel shader variants
    // its rules give for each fragment program (pack::variants)
    struct PackCand { const pack::Fp* f; FpInfo fi; PsVariant v; };
    std::vector<PackCand> pack_cands;
    std::vector<u64> pack_fp_key, pack_vs_key;  // per 'F' / 'V' record: fp.key / the vertex shader's key (0: none built)
    if (const char* path = std::getenv("RFOM_RSX_PACK"); path && *path && !program_pack) {
        auto pk = std::make_unique<pack::Pack>();
        if (!pack::load(path, *pk)) {
            log(Log::Warn, "renderer: RFOM_RSX_PACK %s is not a program pack: nothing is precompiled from it", path);
        } else {
            program_pack = std::move(pk);
            pack_fp_key.assign(program_pack->fps.size(), 0);
            pack_vs_key.assign(program_pack->vps.size(), 0);
            std::unordered_set<u64> have;
            for (const pack::Fp& f : program_pack->fps) {
                FpInfo fi;
                fi.host = f.code;
                if (!f.code || !fp_extent(f.code, f.size, fi.key, fi.size)) continue;
                pack_fp_key[size_t(&f - program_pack->fps.data())] = fi.key;
                pack_fp.insert(fi.key);
                PsVariant pv[2];
                const u32 n = pack::variants(f, decode_fp(f.code, fi.size), srgb_out_on(), pv);
                for (u32 k = 0; k < n; k++)
                    if (have.insert(fnv_of(pv[k], fi.key)).second) pack_cands.push_back({&f, fi, pv[k]});
            }
            log(Log::Info, "renderer: program pack %s: %zu vertex programs, %zu fragment programs (%zu by key), %zu pixel shader variants by its rules; "
                "%zu shader pairs, %zu render states", path, program_pack->vps.size(), program_pack->fps.size(), pack_fp.size(), pack_cands.size(),
                program_pack->pairs.size(), program_pack->states.size());
        }
    }
    const size_t pack_total = program_pack ? program_pack->vps.size() + pack_cands.size() : 0;
    u32 total = u32(inventory::g_vs.size() + exe_vp.size() + inventory::g_ps.size() + exe_fp.size() + inventory::g_pso.size() + pack_total);
    u32 done = 0, queued_shaders = 0, queued_psos = 0, failed = 0;
    CompilePool* game_pool = pool;
    const u32 threads = std::max(2u, std::thread::hardware_concurrency() - 1);  // (the game is not running yet)
    pool = new CompilePool(dev, threads);  // (its threads idle once done; the game's pool takes over again)
    batch_compiles = true;
    const bool recording = inventory::g_on;
    inventory::g_on = false;  // (the executable's programs with guessed state are not what the game drew with)
    auto last = Clock::now();
    auto tick = [&](const char* phase, bool force = false) {
        collect();
        if (force || Clock::now() - last > std::chrono::milliseconds(50)) {
            last = Clock::now();
            progress(std::min(done + (queued_shaders + queued_psos - u32(compiling.size())), total), total, phase);
        }
    };
    const char* kShaders = "Compiling shaders";
    progress(0, total, kShaders);
    std::string why;
    auto count = [&](const std::vector<u8>* r) {
        if (r) done++;
        else if (why == kCompiling) queued_shaders++;
        else failed++;
        why.clear();
        tick(kShaders);
    };
    for (const auto& r : inventory::g_vs) count(build_vs(r.words.data(), u32(r.words.size() / 4), r.start, r.bits, r.key, why));
    for (const ExeVp& v : exe_vp) {
        const u32 n = u32(v.words.size() / 4), start = 0;
        bool branches = false;
        for (u32 i = 0; i < n; i++) {
            u32 sca = (v.words[i * 4 + 1] >> 27) & 0x1F;
            if (sca >= vp::BRA && sca <= vp::CLB && sca != vp::LG2 && sca != vp::EX2 && sca != vp::SIN && sca != vp::COS) branches = true;
        }
        // (a branching program's shader depends on its load slot: only the inventory has those)
        if (branches) { done++; continue; }
        const s64 bits = -1;
        const u64 key = hash_words(v.words.data(), n * 16, fnv_of(~0u, fnv_of(bits)));  // (vertex_shader's key: no load slot without branches)
        count(build_vs(v.words.data(), n, start, bits, key, why));
    }
    u64 key;
    u32 units;
    std::vector<std::pair<u64, u64>> inv_keys;  // pixel shader key (as built now), fragment program key
    for (const auto& r : inventory::g_ps) {
        FpInfo fi;
        fi.host = r.code.data();
        fi.size = u32(r.code.size());
        fi.key = r.fp_key;
        count(pixel_shader(fi, r.v, key, units, why));
        inv_keys.emplace_back(key, r.fp_key);
    }
    // (programs the inventory has are built with the states they were drawn with; for the others,
    // the guess. How often it is right, by the inventory's programs: logged)
    std::unordered_set<u64> inv_fp, inv_ps;
    for (const auto& r : inventory::g_ps) { inv_fp.insert(r.fp_key); inv_ps.insert(r.key); }
    u32 exe_drawn = 0, exe_guessed = 0;
    for (const ExeFp& f : exe_fp) {
        FpInfo fi;
        fi.host = f.code;
        if (!fp_extent(f.code, f.size, fi.key, fi.size)) { done++; continue; }
        PsVariant v;
        v.fp32_out = (f.control & 0x40) ? 1 : 0;
        v.depth_export = (f.control & 0xE) ? 1 : 0;
        if (inv_fp.count(fi.key)) {
            exe_drawn++;
            exe_guessed += inv_ps.count(fnv_of(v, fi.key)) ? 1 : 0;
            done++;
            continue;
        }
        count(pixel_shader(fi, v, key, units, why));
    }
    if (!inv_fp.empty())
        log(Log::Info, "renderer: precompile: %u of the executable's %zu fragment programs are in the inventory (%u of them also with the guessed draw state)",
            exe_drawn, exe_fp.size(), exe_guessed);
    // the program pack: vertex programs without branches (a branching program's shader depends on its load slot
    // and branch bits: only the inventory has those), and the fragment programs' candidate variants
    u32 pack_branching = 0;
    if (program_pack) {
        for (const pack::Vp& v : program_pack->vps) {
            const u32 n = u32(v.words.size() / 4);
            bool branches = false;
            for (u32 i = 0; i < n; i++) {
                u32 sca = (v.words[i * 4 + 1] >> 27) & 0x1F;
                if (sca >= vp::BRA && sca <= vp::CLB && sca != vp::LG2 && sca != vp::EX2 && sca != vp::SIN && sca != vp::COS) branches = true;
            }
            const s64 bits = -1;
            const u64 vkey = hash_words(v.words.data(), n * 16, fnv_of(~0u, fnv_of(bits)));
            if (!branches && n) pack_vs_key[size_t(&v - program_pack->vps.data())] = vkey;
            if (branches || !n || pack_vs.count(vkey)) { pack_branching += branches; done++; continue; }
            count(build_vs(v.words.data(), n, 0, bits, vkey, why));
            pack_vs.emplace(vkey, PackVs{&v, false});
        }
        for (const PackCand& cd : pack_cands) {
            count(pixel_shader(cd.fi, cd.v, key, units, why));
            pack_ps.emplace(key, PackPs{cd.f, cd.fi.key, cd.fi.size, cd.v, false});
        }
        // how the rules do on what earlier runs drew with: the inventory's variants of the pack's programs
        std::unordered_set<u64> seen;
        u32 in_pack = 0, hit = 0;
        for (const auto& [ps_key, fp_key] : inv_keys)
            if (seen.insert(ps_key).second && pack_fp.count(fp_key)) { in_pack++; hit += pack_ps.count(ps_key) ? 1 : 0; }
        if (!inv_keys.empty())
            log(Log::Info, "renderer: program pack: the inventory holds %zu pixel shader variants, %u of them of the pack's programs; the pack's rules give %u of those",
                seen.size(), in_pack, hit);
    }
    while (!compiling.empty()) {
        tick(kShaders);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const u32 shaders_done = done + queued_shaders;
    done = shaders_done;
    queued_shaders = 0;
    const char* kPsos = "Building pipeline states";
    u32 stale = 0;
    // The program pack's pipeline states ahead of time (RFOM_RSX_PACK_PSO=<states per output class>, 0 = off): each
    // shader pair of the pack (a lump record's vertex and fragment program: 205 of the 213 pairs the first level's
    // opening draws with) with the first render states of its pixel shader's output class (from an inventory:
    // tools/rsx/states_<ID>.txt; one state covers every four-target G-buffer draw). The driver compiles the pair here
    // instead of at its first draw (~1 s per pipeline state on a new install or exe path), and a pipeline state of the
    // game with the same description loads from the library (submit). Two passes, timed apart: every pair's first
    // state, then the further states. Done once per pack, exe path and pipeline library (a stamp file).
    double warm_s[2] = {};
    size_t warm_jobs[2] = {}, warm_bytes = 0;
    bool warm_stamped = false;
    if (program_pack && !program_pack->pairs.empty() && !program_pack->states.empty() && pack_pso_states() > 0) {
        pack_state_lookup = true;
        const std::vector<pack::State>& states = program_pack->states;
        std::unordered_map<u64, std::vector<std::pair<u64, u32>>> ps_by_fp;  // fp.key -> pixel shader key, outputs
        for (const auto& [ps_key, p] : pack_ps)
            if (ps_cache.count(ps_key)) ps_by_fp[p.fp_key].emplace_back(ps_key, p.v.outputs);
        struct Warm { u64 vs, ps; u32 state; };
        std::vector<Warm> passes[2];
        std::unordered_set<u64> seen;
        for (const auto& [vi, fi] : program_pack->pairs) {
            const u64 vk = pack_vs_key[vi];
            const auto it = ps_by_fp.find(pack_fp_key[fi]);
            if (!vk || !pack_fp_key[fi] || it == ps_by_fp.end() || !vs_cache.count(vk)) continue;
            for (const auto& [pk, outputs] : it->second) {
                u32 taken = 0;
                for (u32 s = 0; s < states.size() && taken < pack_pso_states(); s++) {
                    if (states[s].outputs != outputs) continue;
                    if (seen.insert(fnv_of(vk, fnv_of(pk, fnv_of(s)))).second) passes[taken ? 1 : 0].push_back({vk, pk, s});
                    taken++;
                }
            }
        }
        warm_jobs[0] = passes[0].size();
        warm_jobs[1] = passes[1].size();
        // the stamp: what the pipeline states were built from and for
        wchar_t exe[1024] = {};
        GetModuleFileNameW(nullptr, exe, 1023);
        u64 stamp = fnv(program_pack->data.data(), program_pack->data.size(), fnv_of(pack_pso_states(), fnv_of(psolib::g_root_hash)));
        stamp = fnv(exe, sizeof exe, fnv_of(warm_jobs[0], fnv_of(warm_jobs[1], stamp)));
        const std::string stamp_text = fmt_text("%016llx", (unsigned long long)stamp);
        const std::filesystem::path stamp_file = std::filesystem::path(launch_options().user_root) / "shadercache" / "pack_pso_stamp.txt";
        std::string had;
        if (std::ifstream in{stamp_file}) in >> had;
        warm_stamped = had == stamp_text && psolib::pack_init(dev, true);  // (a library the driver no longer takes: built again)
        if (!warm_stamped) {
            psolib::pack_init(dev, false);
            total += u32(warm_jobs[0] + warm_jobs[1]);
            for (u32 pass = 0; pass < 2; pass++) {
                const auto p0 = Clock::now();
                for (const Warm& w : passes[pass]) {
                    auto job = std::make_unique<CompileJob>();
                    job->kind = CompileJob::PSO;
                    job->warm = u8(pass + 1);
                    job->key = fnv_of(w.vs, fnv_of(w.ps, fnv_of(w.state, 0x5741524Dull)));
                    job->vs = vs_cache[w.vs];
                    job->ps = ps_cache[w.ps];
                    job->pd = states[w.state].pd;
                    job->pd.pRootSignature = root;
                    if (submit(std::move(job))) done++;
                    else queued_psos++;
                    while (compiling.size() > 256) {  // (a queued job holds copies of its two shaders)
                        tick(kPsos);
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }
                    tick(kPsos);
                }
                while (!compiling.empty()) {
                    tick(kPsos);
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                warm_s[pass] = std::chrono::duration<double>(Clock::now() - p0).count();
            }
            warm_bytes = psolib::pack_save();
            if (warm_bytes) std::ofstream(stamp_file) << stamp_text << "\n";  // (without a library on disk: built again at the next start)
        }
    }
    // the inventory's pipeline states (after the pack's: those its library holds by description load from it)
    for (const auto& r : inventory::g_pso) {
        auto vs = vs_cache.find(r.vs_key), ps = ps_cache.find(r.ps_key);
        if (psos.count(r.key)) { done++; continue; }
        if (vs == vs_cache.end() || ps == ps_cache.end()) { stale++; done++; continue; }
        auto job = std::make_unique<CompileJob>();
        job->kind = CompileJob::PSO;
        job->key = r.key;
        job->vs = vs->second;
        job->ps = ps->second;
        job->pd = r.pd;
        job->pd.pRootSignature = root;
        if (submit(std::move(job))) done++;
        else queued_psos++;
        tick(kPsos);
    }
    while (!compiling.empty()) {
        tick(kPsos);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    done += queued_psos;
    progress(total, total, kPsos);
    batch_compiles = false;
    inventory::g_on = recording;
    pool = game_pool;  // (the precompile's pool is empty: compiling is)
    psolib::save_if_needed();
    for (;;) {  // (written before the game starts)
        { std::lock_guard l(psolib::g_m); if (!psolib::g_saving) break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    inventory::flush();
    const double s = std::chrono::duration<double>(Clock::now() - t0).count();
    log(Log::Info, "renderer: precompile: %zu + %zu vertex programs, %zu + %zu fragment programs (inventory + executable), %zu pipeline states "
        "(%u without their shaders); %u shader failures; %.1f s on %u threads",
        inventory::g_vs.size(), exe_vp.size(), inventory::g_ps.size(), exe_fp.size(), inventory::g_pso.size(), stale, failed, s, threads);
    if (program_pack)
        log(Log::Info, "renderer: precompile: program pack: %zu vertex shaders (%u programs with branches left to their first use), %zu pixel shaders; "
            "%zu vertex / %zu pixel shaders held now", pack_vs.size(), pack_branching, pack_ps.size(), vs_cache.size(), ps_cache.size());
    if (warm_jobs[0] + warm_jobs[1]) {
        if (warm_stamped)
            log(Log::Info, "renderer: precompile: program pack: its %zu + %zu pipeline states were built by an earlier start (the pack's library loaded, %zu MB)",
                warm_jobs[0], warm_jobs[1], psolib::g_pack_blob.size() >> 20);
        else
            log(Log::Info, "renderer: precompile: program pack: pipeline states ahead of time: %llu first states of a shader pair in %.1f s (%.0f ms of "
                "driver time, %.1f ms each), %llu further states in %.1f s (%.0f ms, %.1f ms each); %llu failed; the pack's library: %zu MB",
                (unsigned long long)pack_warm_n[0], warm_s[0], pack_warm_ms[0], pack_warm_ms[0] / double(std::max<u64>(1, pack_warm_n[0])),
                (unsigned long long)pack_warm_n[1], warm_s[1], pack_warm_ms[1], pack_warm_ms[1] / double(std::max<u64>(1, pack_warm_n[1])),
                (unsigned long long)pack_warm_failed, warm_bytes >> 20);
    }
    for (u32 k = 0; k < 3; k++) wait_kind[k] = wait_new[k] = 0;  // (the batch's own queueing is not a draw's wait)
    {
        std::lock_guard l(psolib::g_m);
        log(Log::Info, "renderer: precompile: pipeline states %llu loaded from the library, %llu created (%.0f ms of driver time)",
            (unsigned long long)psolib::g_loaded, (unsigned long long)psolib::g_created, psolib::g_create_ms);
        // (with a pack the "so far" lines of the run count what play loads and creates, not the precompile's)
        if (program_pack) { psolib::g_loaded = psolib::g_created = 0; psolib::g_create_ms = 0; }
    }
    if (pack_state_hits) {
        log(Log::Info, "renderer: precompile: %llu of the inventory's pipeline states came from the pack's library, by their description",
            (unsigned long long)pack_state_hits);
        pack_state_hits = 0;
    }
    return true;
}

// --- public interface ------------------------------------------------------------------------------

Renderer* Renderer::create(bool background_compiles) {
#ifdef _WIN32
    auto* r = new Renderer;
    r->impl = new Impl;
    if (!r->impl->init()) {
        log(Log::Error, "renderer: Direct3D 12 renderer unavailable; nothing will be drawn");
        delete r->impl;
        delete r;
        return nullptr;
    }
    inventory::init(background_compiles);  // (the game records; replays only with RFOM_INVENTORY)
    if (const char* e = std::getenv("RFOM_SYNC_SHADERS"); e && *e && *e != '0') background_compiles = false;
    texpack::set_inline_loads(!background_compiles);  // replay: replacements load at their first draw
    if (background_compiles) {
        u32 threads = std::clamp(std::thread::hardware_concurrency() / 4, 1u, 3u);
        r->impl->pool = new CompilePool(r->impl->dev, threads);
        log(Log::Info, "renderer: %u shader compile thread(s)", threads);
    }
    return r;
#else
    return nullptr;
#endif
}

void Renderer::precompile(const std::vector<std::pair<u32, u32>>& ranges, const std::function<void(u32, u32, const char*)>& progress) {
#ifdef _WIN32
    impl->precompile(ranges, progress);
#endif
}

u64 ft::thread_cycles() {
#ifdef _WIN32
    ULONG64 cycles = 0;
    QueryThreadCycleTime(GetCurrentThread(), &cycles);
    return cycles;
#else
    return 0;
#endif
}

void Renderer::draw(Core& c, const DrawCall& d) {
#ifdef _WIN32
    // (CPU cycles, converted when logged: two clock reads per draw were ~2 % of the FIFO thread)
    const u64 t0 = __rdtsc();
    impl->draw(c, d);
    const u64 t1 = __rdtsc();
    impl->cpu_draw_tsc += t1 - t0;
    if (ft::g_on) ft::g_tsc[ft::Draw] += t1 - t0;
#endif
}

void Renderer::clear(Core& c, u32 mask) {
#ifdef _WIN32
    ft::Scope ft_scope(ft::Clear);
    impl->clear(c, mask);
#endif
}

bool Renderer::blit(Core& c, const Blit& b) {
#ifdef _WIN32
    return impl->blit(c, b);
#else
    return false;
#endif
}

void Renderer::before_memory_copy(Core&, u32 src, u64 span) {
#ifdef _WIN32
    impl->before_memory_copy(src, span);
#endif
}

void Renderer::before_user_command(Core&) {
#ifdef _WIN32
    impl->before_user_command();
#endif
}

void Renderer::memory_copied(Core& c, u32 src, u32 dst, u32 len, u32 lines, u32 pitch_in, u32 pitch_out) {
#ifdef _WIN32
    impl->memory_copied(c, src, dst, len, lines, pitch_in, pitch_out);
#endif
}

void Renderer::occlusion_clear() {
#ifdef _WIN32
    impl->occ_clear();
#endif
}

// RFOM_ACQUIRE_POLL=1 (opt-in): the renderer sees CPU / SPU writes to guest memory only when it polls
// the write watch, once per flip; a texture written after that poll but before the draw that reads it
// kept its previous upload for a frame. The train intro movie once showed new luma with the previous
// shot's chroma at a cut (INVESTIGATIONS item 7). Polling again after an acquire that had to wait (the
// game's own sync point) catches data produced up to it. Cost per poll not measured yet: opt-in.
void Renderer::acquired_after_wait(Core&) {
#ifdef _WIN32
    static const bool on = [] { const char* e = std::getenv("RFOM_ACQUIRE_POLL"); return e && *e == '1'; }();
    if (on && impl->watching) impl->write_gen = mem::poll_writes();
#endif
}

bool Renderer::occlusion_report(u32 addr) {
#ifdef _WIN32
    return impl->occ_report(addr);
#else
    return false;
#endif
}

bool Renderer::take_readback(std::vector<u32>& px, u32& width, u32& height) {
#ifdef _WIN32
    Impl& m = *impl;
    std::lock_guard l(m.async_m);
    if (!m.async_fence || !gpu::completed(m.async_fence)) return false;
    m.async_fence = 0;
    u8* p = nullptr;
    D3D12_RANGE all{0, size_t(m.async_rb_size)};
    if (FAILED(m.async_rb->Map(0, &all, reinterpret_cast<void**>(&p)))) return false;
    px.resize(size_t(m.async_w) * m.async_h);
    for (u32 y = 0; y < m.async_h; y++) std::memcpy(&px[size_t(y) * m.async_w], p + size_t(m.async_pitch) * y, size_t(m.async_w) * 4);
    D3D12_RANGE none{0, 0};
    m.async_rb->Unmap(0, &none);
    width = m.async_w;
    height = m.async_h;
    return true;
#else
    return false;
#endif
}

bool Renderer::flip(Core& c, u32 buffer, std::vector<u32>* readback, u32* width, u32* height, bool async_readback) {
#ifdef _WIN32
    Impl& m = *impl;
    if (m.open) m.flush_ms(nullptr);  // (RFOM_MSAA: the display or a readback may read a multisampled surface)
    if (RFOM_UNLIKELY(spu::jobtrace_on())) spu::jobtrace(4, buffer, 0, 0);  // (RFOM_HS_JOBTRACE: frame marks)
    ft::Scope ft_scope(ft::Flip);
    m.end_frame();
    if (ft::g_on) {  // (this frame's figures for the pacing log, before they are reset below)
        ft::g_textures = m.textures_uploaded;
        ft::g_surfaces = m.surfaces_created;
        ft::g_upload_bytes = m.upload_bytes;
        ft::g_inline_pso_ms = m.inline_pso_ms;
    }
    // GPU time by section and the renderer's CPU time (inside draw calls), averaged per frame
    // over ~600 frames (the GPU figures lag two frames: collected when a slot is reused)
    if (!m.cpu_tsc_mark) {
        m.cpu_tsc_mark = __rdtsc();
        m.cpu_clock_mark = std::chrono::steady_clock::now();
    }
    if (++m.gpu_frames >= 600) {
        const double n = double(m.gpu_frames);
        {  // cycles -> ms over the same ~600 frames
            const u64 tsc = __rdtsc();
            const auto now = std::chrono::steady_clock::now();
            if (m.cpu_tsc_mark && tsc > m.cpu_tsc_mark)
                m.cpu_draw_ms = double(m.cpu_draw_tsc) * std::chrono::duration<double, std::milli>(now - m.cpu_clock_mark).count() / double(tsc - m.cpu_tsc_mark);
            m.cpu_tsc_mark = tsc;
            m.cpu_clock_mark = now;
            m.cpu_draw_tsc = 0;
        }
        double total = 0.0;
        std::string parts;
        for (u32 k = 0; k < Impl::kTsKinds; k++) {
            total += m.gpu_ms[k];
            if (m.gpu_ms[k] > 0.0) parts += fmt_text("%s%s %.2f", parts.empty() ? "" : ", ", Impl::kTsNames[k], m.gpu_ms[k] / n);
        }
        if (m.ts_heap) log(Log::Info, "renderer: GPU %.2f ms/frame (%s); CPU in draw calls %.2f ms/frame", total / n, parts.c_str(), m.cpu_draw_ms / n);
        else log(Log::Info, "renderer: CPU in draw calls %.2f ms/frame", m.cpu_draw_ms / n);
        m.gpu_frames = 0;
        m.cpu_draw_ms = 0.0;
        for (double& v : m.gpu_ms) v = 0.0;
    }
    // (AO on: frames that ended without the AO pass, reported every ~10 s when there were any)
    if (m.ao_on() && m.aa_scene_frame == m.frame) {  // (a frame that drew the 2x AA scene: gameplay)
        static u64 ao_missed = 0, ao_report = 0;
        if (m.ssao_frame != m.frame) ao_missed++;
        if (m.frame >= ao_report + 600) {
            if (ao_missed) log(Log::Info, "renderer: %llu of the last ~600 frames went without AO", (unsigned long long)ao_missed);
            ao_missed = 0;
            ao_report = m.frame;
        }
    }
    m.frame++;
    m.drop_replaced();
    texpack::on_flip();  // finished replacement loads / pack changes; button prompts follow the input device
    m.evict_replacements();
    m.evict_textures();
    m.evict_index_cache();
    if (m.watching) m.write_gen = mem::poll_writes();
    m.drawn_total += m.drawn;
    if (m.frame % 150 == 1)
        log(Log::Info,
            "renderer: frame %llu: %llu draws drawn, %llu skipped; %llu surfaces created (%llu resources, %zu + %zu held, pool %llu MB, "
            "%llu hits / %llu misses / %llu evictions, %llu view syncs, %llu moved by NV0039, %llu written back / %llu left to the game / %llu NV0039 waits, %llu sampler heap resets, %llu descriptor ring splits),%llu texture uploads so far, %zu textures held (%llu evicted); this frame %.1f MB of uploads (vertices %.1f MB, indices %.1f MB, %llu vertex constant blocks); index cache %llu hits / %llu misses / %llu stale / %llu evicted / %llu mismatches, %llu MB",
            (unsigned long long)m.frame, (unsigned long long)m.drawn, (unsigned long long)m.skipped, (unsigned long long)m.surfaces_created,
            (unsigned long long)m.surface_resources, m.color_surfaces.size(), m.depth_surfaces.size(),
            (unsigned long long)(m.surface_pool_bytes >> 20), (unsigned long long)m.pool_hits, (unsigned long long)m.pool_misses,
            (unsigned long long)m.pool_evictions, (unsigned long long)m.surface_syncs, (unsigned long long)m.surfaces_moved, (unsigned long long)m.wb_count, (unsigned long long)m.wb_skipped, (unsigned long long)m.wb_syncs, (unsigned long long)m.sampler_resets, (unsigned long long)m.srv_ring_splits, (unsigned long long)m.textures_uploaded,
            m.textures.size(),
            (unsigned long long)m.textures_evicted, m.upload_bytes / 1048576.0, m.vertex_bytes / 1048576.0, m.index_bytes / 1048576.0, (unsigned long long)m.vcb_uploads,
            (unsigned long long)m.idx_hits, (unsigned long long)m.idx_misses, (unsigned long long)m.idx_stale, (unsigned long long)m.idx_evicted, (unsigned long long)m.idx_mismatches, (unsigned long long)(m.idx_cache_bytes >> 20));
    if (m.frame % 900 == 1 && m.tex_pool_hits + m.tex_pool_misses)
        log(Log::Info, "renderer: texture pool: %llu new textures from the pool, %llu created; %zu held (%llu MB); %llu small textures found by content; Y16 copies %llu converted, %llu reused", (unsigned long long)m.tex_pool_hits,
            (unsigned long long)m.tex_pool_misses, m.tex_pool.size(), (unsigned long long)(m.tex_pool_bytes >> 20), (unsigned long long)m.tex_content_hits,
            (unsigned long long)m.y16_copy_draws, (unsigned long long)m.y16_copy_hits);
    if (m.frame % 900 == 1) static_set::report();  // (RFOM_RSX_STATIC: programs met vs found on the disc)
    if (m.frame % 900 == 1 && m.program_pack) m.pack_report();
    if (m.frame % 150 == 1) {  // skipped draws of the last 150 frames, by reason
        for (auto& [w, n] : m.skip_reasons) log(Log::Info, "renderer:   skipped %llu x %s (last 150 frames)", (unsigned long long)n, w.c_str());
        if (m.wait_kind[0] + m.wait_kind[1] + m.wait_kind[2])
            log(Log::Info, "renderer:   compile waits: vertex %llu (%llu queued), fragment %llu (%llu queued), pipeline %llu (%llu queued)",
                (unsigned long long)m.wait_kind[0], (unsigned long long)m.wait_new[0], (unsigned long long)m.wait_kind[1], (unsigned long long)m.wait_new[1],
                (unsigned long long)m.wait_kind[2], (unsigned long long)m.wait_new[2]);
        for (u32 k = 0; k < 3; k++) m.wait_kind[k] = m.wait_new[k] = 0;
        m.skip_reasons.clear();
    }
    if (m.frame % 300 == 1) {
        {
            std::lock_guard l(psolib::g_m);
            if (psolib::g_loaded || psolib::g_created)
                log(Log::Info, "renderer: pipeline states so far: %llu loaded from the library, %llu created (%.0f ms)",
                    (unsigned long long)psolib::g_loaded, (unsigned long long)psolib::g_created, psolib::g_create_ms);
        }
        psolib::save_if_needed();
    }
    inventory::flush();  // (appends what this frame added: a run that ends abruptly loses nothing)
    m.inline_pso_ms = 0;
    m.upload_bytes = m.vcb_uploads = m.vertex_bytes = m.index_bytes = 0;
    m.frame_draws = 0;
    m.drawn = m.skipped = 0;
    const DisplayBuffer& db = c.st.display[buffer & 7];
    auto it = m.color_at.find(kLocalBase + db.offset);
    // RFOM_PNG_SURFACE=<address> (debugging): read back that surface instead of the display buffer
    // (<address>:<width> picks the surface of that width when several views share the address)
    if (const char* e = std::getenv("RFOM_PNG_SURFACE"); e && readback) {
        char* q = nullptr;
        const u32 a = u32(std::strtoul(e, &q, 16)), want_w = q && *q == ':' ? u32(std::strtoul(q + 1, nullptr, 10)) : 0;
        auto s2 = m.color_at.find(a);
        if (s2 != m.color_at.end()) it = s2;
        for (auto& [k, s] : m.color_surfaces)
            if (s.address == a) {
                log(Log::Info, "RFOM_PNG_SURFACE: surface at %08X: %ux%u pitch %X format %u alloc %ux%u last used frame %llu%s", a, s.width, s.height,
                    s.pitch, s.format, s.alloc_w, s.alloc_h, (unsigned long long)s.last_used, s2 != m.color_at.end() && s2->second == &s ? " (current)" : "");
                if (want_w && s.width == want_w) { m.color_at[a] = &s; it = m.color_at.find(a); }
            }
    }
    // RFOM_PNG_DEPTH=<address> (debugging): read back that depth surface as grey levels, stretched
    // to its value range (white = far)
    bool depth_png = false;
    if (const char* e = std::getenv("RFOM_PNG_DEPTH"); e && readback) {
        auto s2 = m.depth_at.find(u32(std::strtoul(e, nullptr, 16)));
        if (s2 != m.depth_at.end()) { it = s2; depth_png = true; }
    }
    if (m.debug) log(Log::Info, "renderer debug: flip buffer %u at %08X: %s", buffer, kLocalBase + db.offset, it == m.color_at.end() ? "no surface" : "surface");
    if (it == m.color_at.end() && !depth_png) return false;
    Surface& s = *it->second;
    u32 w = std::min(db.width ? db.width : s.width, s.width), h = std::min(db.height ? db.height : s.height, s.height);
    if (std::getenv("RFOM_PNG_SURFACE") || depth_png) w = s.width, h = s.height;
    w *= s.scale;  // surface pixels (RFOM_RES_SCALE); screenshots / --png at that size too
    h *= s.scale;
    if (std::getenv("RFOM_PNG_SURFACE")) w = s.alloc_w, h = s.alloc_h;  // the whole backing texture (AA: double width)
    // (RFOM_PNG_SURFACE of an F_X32 or FP16 surface: presenting it removed the device before the readback)
    const bool float_rt = s.dxgi == DXGI_FORMAT_R32_FLOAT || s.dxgi == DXGI_FORMAT_R32_TYPELESS || s.dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                          s.dxgi == DXGI_FORMAT_R16G16B16A16_TYPELESS;
    if (!depth_png && !(float_rt && std::getenv("RFOM_PNG_SURFACE"))) { ft::Scope ft_present(ft::Present); hle::present_texture(s.t.res, s.t.state, w, h); }
    // Asynchronous readback (the live view): the copy goes on its own list after the frame and
    // take_readback() maps it once the GPU is past it. The synchronous path below waited for the
    // whole queued frame inside the flip: at RFOM_FEED's 8 a second, a quarter of the flips came
    // 8-10 ms late and the next ones early (sweep p90 41-44 ms at a 33.4 median, 2026-10-31).
    // B8G8R8A8 display surfaces only; one in flight (a request while one is pending is dropped).
    if (readback && async_readback) {
        D3D12_RESOURCE_DESC d = s.t.res->GetDesc();
        const bool plain = !depth_png && !std::getenv("RFOM_PNG_SURFACE") && d.Format != DXGI_FORMAT_R8_UNORM &&
                           d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && d.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS;
        std::unique_lock async_lock(m.async_m, std::try_to_lock);  // (busy: the live view's thread is reading the last one)
        if (plain && !m.async_fence && async_lock.owns_lock()) {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
            UINT rows;
            UINT64 row_size, total;
            m.dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &row_size, &total);
            if (!m.async_list) {
                m.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m.async_alloc));
                m.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m.async_alloc, nullptr, IID_PPV_ARGS(&m.async_list));
                m.async_list->Close();
            }
            if (m.async_rb_size < total) {
                release(m.async_rb);
                m.async_rb = m.buffer(D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
                m.async_rb_size = total;
            }
            m.async_alloc->Reset();
            m.async_list->Reset(m.async_alloc, nullptr);
            ID3D12GraphicsCommandList* main_list = m.list;
            m.list = m.async_list;
            m.barrier(s.t, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst{m.async_rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            dst.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION src{s.t.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            m.async_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            m.list = main_list;
            m.async_list->Close();
            ID3D12CommandList* lists[] = {m.async_list};
            m.g->queue->ExecuteCommandLists(1, lists);
            m.async_fence = gpu::signal();
            m.async_w = w;
            m.async_h = h;
            m.async_pitch = fp.Footprint.RowPitch;
        }
        readback = nullptr;  // (nothing to return this flip)
    }
    if (readback) {
        // copy the surface out (replay checks): outside the frame, on the aux list
        D3D12_RESOURCE_DESC d = s.t.res->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
        UINT rows;
        UINT64 row_size, total;
        m.dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &row_size, &total);
        if (m.readback_size < total) {
            release(m.readback);
            m.readback = m.buffer(D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
            m.readback_size = total;
        }
        m.aux_alloc->Reset();
        m.aux_list->Reset(m.aux_alloc, nullptr);
        ID3D12GraphicsCommandList* main_list = m.list;
        m.list = m.aux_list;
        m.barrier(s.t, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{m.readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src{s.t.res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        m.aux_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        m.list = main_list;
        m.aux_list->Close();
        ID3D12CommandList* lists[] = {m.aux_list};
        m.g->queue->ExecuteCommandLists(1, lists);
        gpu::wait(gpu::signal());
        u8* p = nullptr;
        D3D12_RANGE all{0, size_t(total)};
        m.readback->Map(0, &all, reinterpret_cast<void**>(&p));
        readback->assign(size_t(w) * h, 0);
        if (depth_png) {
            const bool d16 = s.dxgi == DXGI_FORMAT_R16_TYPELESS || s.dxgi == DXGI_FORMAT_D16_UNORM || s.dxgi == DXGI_FORMAT_R16_UNORM;
            std::vector<float> z(size_t(w) * h);
            float lo = 1.0f, hi = 0.0f;
            for (u32 y = 0; y < h; y++)
                for (u32 x = 0; x < w; x++) {
                    const u8* q = p + fp.Footprint.RowPitch * y + x * (d16 ? 2 : 4);
                    float v = d16 ? float(u16(q[0] | q[1] << 8)) / 65535.0f : float((q[0] | q[1] << 8 | q[2] << 16)) / 16777215.0f;
                    z[size_t(y) * w + x] = v;
                    if (v < 1.0f) { lo = std::min(lo, v); hi = std::max(hi, v); }
                }
            log(Log::Info, "renderer: depth surface %ux%u, values %.6f..%.6f below 1.0", w, h, lo, hi);
            // (stacked square maps, e.g. Heavenly Sword's three 1024x1024 shadow cascades: each one's range and share at 1.0)
            if (h > w && h % w == 0)
                for (u32 k = 0; k < h / w; k++) {
                    float l = 1.0f, hh = 0.0f;
                    size_t ones = 0;
                    for (size_t i = size_t(k) * w * w; i < size_t(k + 1) * w * w; i++) {
                        if (z[i] >= 1.0f) ones++;
                        else l = std::min(l, z[i]), hh = std::max(hh, z[i]);
                    }
                    log(Log::Info, "renderer:   square %u: values %.6f..%.6f below 1.0, %.1f %% at 1.0", k, l, hh, 100.0 * double(ones) / (double(w) * w));
                }
            // RFOM_PNG_RAW=<file> (debugging): the values as raw little-endian floats (w x h, row by row)
            if (const char* raw = std::getenv("RFOM_PNG_RAW"))
                if (FILE* f = std::fopen(raw, "wb")) { std::fwrite(z.data(), 4, z.size(), f); std::fclose(f); }
            for (size_t k = 0; k < z.size(); k++) {
                float t = hi > lo ? std::clamp((z[k] - lo) / (hi - lo), 0.0f, 1.0f) : z[k];
                u32 g = z[k] >= 1.0f ? 255u : u32(t * 254.0f);
                (*readback)[k] = 0xFF000000u | g << 16 | g << 8 | g;
            }
        } else if (d.Format == DXGI_FORMAT_R8_UNORM) {  // one channel (e.g. R2's B8 shadow mask): grey
            for (u32 y = 0; y < h; y++)
                for (u32 x = 0; x < w; x++) {
                    const u32 g = p[fp.Footprint.RowPitch * y + x];
                    (*readback)[size_t(y) * w + x] = 0xFF000000u | g << 16 | g << 8 | g;
                }
        } else if (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || d.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
            // FP16 (light buffers, bloom): each channel clamped to 0..1 into RGBA8
            auto half = [](u16 v) {
                const u32 e = (v >> 10) & 0x1F, m = v & 0x3FF;
                const float f = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? 65504.0f : std::ldexp(float(m | 0x400), int(e) - 25);
                return v & 0x8000 ? -f : f;
            };
            float lo[4] = {65504.0f, 65504.0f, 65504.0f, 65504.0f}, hi[4] = {-65504.0f, -65504.0f, -65504.0f, -65504.0f};
            u32 special = 0;  // Inf / NaN
            for (u32 y = 0; y < h; y++)
                for (u32 x = 0; x < w; x++) {
                    const u8* q = p + fp.Footprint.RowPitch * y + x * 8;
                    u32 px = 0;
                    for (u32 k = 0; k < 4; k++) {
                        const u16 v = u16(q[2 * k] | q[2 * k + 1] << 8);
                        if ((v & 0x7C00) == 0x7C00) special++;
                        const float f = half(v);
                        lo[k] = std::min(lo[k], f), hi[k] = std::max(hi[k], f);
                        px |= u32(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f) << (8 * (s.wide && k < 3 ? 2 - k : k));  // (wide: BGRA, as the 8-bit one)
                    }
                    (*readback)[size_t(y) * w + x] = px;
                }
            log(Log::Info, "renderer: FP16 surface %ux%u, r %g..%g g %g..%g b %g..%g a %g..%g, %u Inf/NaN channels", w, h, lo[0], hi[0], lo[1], hi[1],
                lo[2], hi[2], lo[3], hi[3], special);
            if (const char* raw = std::getenv("RFOM_PNG_RAW"))  // (debugging: the half floats, w x h x 4)
                if (FILE* f = std::fopen(raw, "wb")) {
                    for (u32 y = 0; y < h; y++) std::fwrite(p + fp.Footprint.RowPitch * y, 8, w, f);
                    std::fclose(f);
                }
        } else if (d.Format == DXGI_FORMAT_R32_FLOAT || d.Format == DXGI_FORMAT_R32_TYPELESS) {
            // F_X32 (luminance chains): grey, stretched to the value range; the range and the first value are logged
            float lo = 3.4e38f, hi = -3.4e38f;
            double sum = 0;
            for (u32 y = 0; y < h; y++)
                for (u32 x = 0; x < w; x++) {
                    float f;
                    std::memcpy(&f, p + fp.Footprint.RowPitch * y + x * 4, 4);
                    lo = std::min(lo, f), hi = std::max(hi, f), sum += f;
                }
            float first;
            std::memcpy(&first, p, 4);
            log(Log::Info, "renderer: F_X32 surface %ux%u, values %g..%g, mean %g, first %g", w, h, lo, hi, sum / (double(w) * h), first);
            if (const char* raw = std::getenv("RFOM_PNG_RAW"))  // (debugging: the floats, w x h)
                if (FILE* f = std::fopen(raw, "wb")) {
                    for (u32 y = 0; y < h; y++) std::fwrite(p + fp.Footprint.RowPitch * y, 4, w, f);
                    std::fclose(f);
                }
            for (u32 y = 0; y < h; y++)
                for (u32 x = 0; x < w; x++) {
                    float f;
                    std::memcpy(&f, p + fp.Footprint.RowPitch * y + x * 4, 4);
                    const u32 g = u32(std::clamp(hi > lo ? (f - lo) / (hi - lo) : 0.0f, 0.0f, 1.0f) * 255.0f);
                    (*readback)[size_t(y) * w + x] = 0xFF000000u | g << 16 | g << 8 | g;
                }
        } else {
            for (u32 y = 0; y < h; y++) std::memcpy(&(*readback)[size_t(y) * w], p + fp.Footprint.RowPitch * y, w * 4);
            // RFOM_PNG_ALPHA=1 (debugging): the alpha channel as grey (its mean logged)
            if (const char* e = std::getenv("RFOM_PNG_ALPHA"); e && *e == '1') {
                double sum = 0;
                for (u32& px : *readback) { const u32 a = px >> 24; sum += a; px = 0xFF000000u | a * 0x010101u; }
                log(Log::Info, "renderer: surface alpha mean %.1f", sum / (double(w) * h));
            }
        }
        D3D12_RANGE none{0, 0};
        m.readback->Unmap(0, &none);
        if (width) *width = w;
        if (height) *height = h;
    }
    // RFOM_FRESH=surfaces|color|depth|textures|all (A/B of cross-frame renderer state): after each
    // flip every cached surface (or only the colour / depth ones) is dropped — the next frame
    // re-creates them, like a capture replay — and / or every texture is uploaded again from guest
    // memory once per frame. 2026-10-26: "surfaces" removed the owner's live banding and ghosting.
    // "color:880000,33F3100" drops only the colour surfaces at those local-memory offsets (hex,
    // as the replay listing prints them); "colorx:..." drops all colour surfaces except those.
    static std::vector<u32> fresh_list;
    static u32 fresh_width = 0;  // "color:880000/2560": only the surfaces of that width
    static bool fresh_except = false;
    static const int fresh = [] {
        const char* e = std::getenv("RFOM_FRESH");
        if (!e) return 0;
        std::string s(e);
        if (s.rfind("color:", 0) == 0 || s.rfind("colorx:", 0) == 0) {
            fresh_except = s[5] == 'x';
            for (const char* p = s.c_str() + (fresh_except ? 7 : 6); *p;) {
                char* end;
                fresh_list.push_back(kLocalBase + u32(std::strtoul(p, &end, 16)));
                if (*end == '/') fresh_width = u32(std::strtoul(end + 1, &end, 10));
                p = *end == ',' ? end + 1 : end;
            }
            return 8;
        }
        return s == "all" ? 7 : s == "surfaces" ? 5 : s == "color" ? 1 : s == "depth" ? 4 : s == "textures" ? 2 : 0;
    }();
    // RFOM_SURFACE_LOG=<hex local offset>: every 30 frames, the colour surfaces at that address
    static const u32 surface_log = std::getenv("RFOM_SURFACE_LOG") ? kLocalBase + u32(std::strtoul(std::getenv("RFOM_SURFACE_LOG"), nullptr, 16)) : 0;
    if (surface_log && m.frame % 30 == 0) {
        std::string s;
        for (auto& [k, sf] : m.color_surfaces)
            if (sf.address == surface_log) {
                auto cur = m.color_at.find(sf.address);
                s += fmt_text(" [%ux%u pitch %X fmt %u scale %u alloc %ux%u used %llu%s]", sf.width, sf.height, sf.pitch, sf.format, sf.scale, sf.alloc_w, sf.alloc_h,
                              (unsigned long long)(m.frame - sf.last_used), cur != m.color_at.end() && cur->second == &sf ? " current" : "");
            }
        log(Log::Info, "surfaces at %08X, frame %llu:%s", surface_log, (unsigned long long)m.frame, s.c_str());
    }
    if (fresh & 13) {
        gpu::wait(gpu::signal());  // the frame's command lists may still use the surfaces (device hung without this)
        if (fresh & 1) while (!m.color_surfaces.empty()) m.drop(m.color_surfaces, m.color_surfaces.begin(), true);
        if (fresh & 4) while (!m.depth_surfaces.empty()) m.drop(m.depth_surfaces, m.depth_surfaces.begin(), false);
        if (fresh & 8)
            for (auto it = m.color_surfaces.begin(); it != m.color_surfaces.end();) {
                const bool listed = std::find(fresh_list.begin(), fresh_list.end(), it->second.address) != fresh_list.end() &&
                                    (!fresh_width || it->second.width == fresh_width);
                if (listed != fresh_except) { auto next = std::next(it); m.drop(m.color_surfaces, it, true); it = next; }
                else ++it;
            }
    }
    if (fresh & 2) m.fresh_textures = true;
    return true;
#else
    return false;
#endif
}

} // namespace rfom::rsx

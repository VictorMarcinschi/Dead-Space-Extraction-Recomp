// SPU execution survey (env RFOM_SPU_SURVEY=<dir>): records every block the interpreter enters,
// keyed by (LS address, hash of the 32 bytes there), so code images can be matched against the
// executables and their hot spots measured. A "block" runs from a taken-branch target to the
// next taken branch. Each SPU thread writes its own file, so the hot path takes no lock.
#include <rfom/spu.hpp>
#include <rfom/spu_isa.hpp>
#include <rfom/runtime.hpp>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace rfom::spu {

struct Survey {
    struct Block {
        u32 pc = 0, end_pc = ~0u, hash = 0;
        u64 entries = 0, insns = 0, indirect_exits = 0;
        u8 bytes[32] = {};
    };
    std::unordered_map<u64, Block> blocks;
    // DMA into LS: (ea, lsa, size) -> count. Proxy DMA runs on PPU threads, hence the mutex.
    std::mutex dma_mutex;
    std::map<std::tuple<u32, u32, u32>, u64> dma;
    // The last DMA into each LS start address (lsa -> ea, size): capture_image's lookups. Scanning
    // `dma` instead (every distinct transfer of the run, data included) made each new block cost
    // milliseconds late in a run: interpreted job lists crawled and the game froze for seconds
    // (agent play runs 4-6 in the bay level).
    std::map<u32, std::pair<u32, u32>> dma_at;
    // Code images that are not in the executable (R2 streams its job code from the level
    // archives): the bytes of a DMA'd range are saved from the LS the first time a block in it
    // runs, as <dir>/img_<fnv1a32>.bin (game data, stays local), and listed as "img" lines.
    struct Img { u32 ea, lsa, size, hash; };
    std::vector<Img> imgs;
    Block* cur = nullptr;
    u64 cur_start = 0;
    u32 dump_gen = 0;
    std::string path;
    std::atomic<bool> writing{false};  // a background write of this file is running
};

namespace {

std::string g_dir;
std::atomic<u32> g_gen{0};
std::atomic<u32> g_serial{0};

bool init_once() {
    static const bool on = [] {
        const char* d = std::getenv("RFOM_SPU_SURVEY");
        if (!d || !*d) return false;
        g_dir = d;
        std::error_code ec;
        std::filesystem::create_directories(g_dir, ec);
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(20));
                g_gen.fetch_add(1, std::memory_order_relaxed);
            }
        }).detach();
        log(Log::Info, "spu survey: recording executed blocks to %s", g_dir.c_str());
        return true;
    }();
    return on;
}

u32 hash32(const u8* p, u32 n) {
    u32 h = 2166136261u;
    for (u32 k = 0; k < n; k++) h = (h ^ p[k]) * 16777619u;
    return h;
}

bool is_indirect(Op op) {
    return op == Op::bi || op == Op::bisl || op == Op::biz || op == Op::binz || op == Op::bihz || op == Op::bihnz ||
           op == Op::iret || op == Op::bisled;
}

// The SPU thread only copies its records; a background thread formats and writes them. Written
// on the SPU thread, the file (every block and every distinct DMA of the run, data included) took
// longer each time: ~1.5 s game freezes every 20 s late in a run (owner, live run 135). A write
// still running skips the next one.
void write_file(SPUContext& c, Survey& s) {
    if (s.writing.exchange(true)) return;
    struct Snapshot {
        std::string name, path;
        u32 id;
        u64 executed;
        std::vector<Survey::Block> blocks;
        std::vector<std::pair<std::tuple<u32, u32, u32>, u64>> dma;
        std::vector<Survey::Img> imgs;
    };
    auto snap = std::make_shared<Snapshot>();
    snap->name = c.name;
    snap->path = s.path;
    snap->id = c.id;
    snap->executed = c.executed;
    snap->blocks.reserve(s.blocks.size());
    for (auto& [k, b] : s.blocks) snap->blocks.push_back(b);
    {
        std::lock_guard<std::mutex> lk(s.dma_mutex);
        snap->dma.assign(s.dma.begin(), s.dma.end());
        snap->imgs = s.imgs;
    }
    std::thread([snap, &s] {
        auto& v = snap->blocks;
        u64 total = 0;
        for (auto& b : v) total += b.insns;
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.insns > b.insns; });
        const std::string tmp = snap->path + ".tmp";
        if (FILE* f = std::fopen(tmp.c_str(), "w")) {
            std::fprintf(f, "# spu %s id %08X executed %llu, in blocks %llu, %zu blocks\n", snap->name.c_str(), snap->id,
                         (unsigned long long)snap->executed, (unsigned long long)total, v.size());
            std::fprintf(f, "# pc hash entries insns end_pc indirect_exits bytes\n");
            for (auto& b : v) {
                std::fprintf(f, "%05X %08X %llu %llu %05X %llu ", b.pc, b.hash, (unsigned long long)b.entries,
                             (unsigned long long)b.insns, b.end_pc == ~0u ? 0xFFFFF : b.end_pc, (unsigned long long)b.indirect_exits);
                for (u8 x : b.bytes) std::fprintf(f, "%02X", x);
                std::fputc('\n', f);
            }
            std::fprintf(f, "# dma ea lsa size count (transfers into LS)\n");
            for (auto& [k, n] : snap->dma)
                std::fprintf(f, "dma %08X %05X %X %llu\n", std::get<0>(k), std::get<1>(k), std::get<2>(k), (unsigned long long)n);
            std::fprintf(f, "# img ea lsa size fnv1a32 (code images saved from the LS as img_<fnv1a32>.bin)\n");
            for (auto& i : snap->imgs) std::fprintf(f, "img %08X %05X %X %08X\n", i.ea, i.lsa, i.size, i.hash);
            std::fclose(f);
            std::error_code ec;
            std::filesystem::rename(tmp, snap->path, ec);
        }
        s.writing = false;
    }).detach();
}

// The DMA'd image containing LS `target`: the chunk holding it, extended through chunks that are
// contiguous in both EA and LS (job images arrive in 16 KB pieces). Saved once per (ea, lsa, size).
void capture_image(SPUContext& c, Survey& s, u32 target) {
    std::lock_guard<std::mutex> lk(s.dma_mutex);
    u32 ea = 0, lsa = 0, size = 0;
    // the chunk holding target: the nearest DMA starting at or below it (chunks are <= 16 KB, so a
    // few steps back at most)
    auto it = s.dma_at.upper_bound(target);
    for (int steps = 0; it != s.dma_at.begin() && steps < 64; steps++) {
        --it;
        const u32 l = it->first, z = it->second.second;
        if (target >= l && target < l + z) { ea = it->second.first; lsa = l; size = z; break; }
        if (target - l > 0x40000) break;
    }
    if (!size) return;
    // extend through chunks contiguous in both LS and EA
    for (int steps = 0; steps < 64; steps++) {
        auto n = s.dma_at.find(lsa + size);
        if (n == s.dma_at.end() || n->second.first != ea + size) break;
        size += n->second.second;
    }
    for (int steps = 0; steps < 64; steps++) {
        auto p = s.dma_at.lower_bound(lsa);
        if (p == s.dma_at.begin()) break;
        --p;
        if (p->first + p->second.second != lsa || p->second.first + p->second.second != ea) break;
        lsa = p->first;
        ea = p->second.first;
        size += p->second.second;
    }
    if (lsa + size > kLsSize) return;
    for (auto& i : s.imgs)
        if (i.ea == ea && i.lsa == lsa && i.size == size) return;
    const u32 h = hash32(c.ls + lsa, size);
    s.imgs.push_back({ea, lsa, size, h});
    char name[48];
    std::snprintf(name, sizeof name, "/img_%08X.bin", h);
    const std::string path = g_dir + name;
    if (std::filesystem::exists(path)) return;
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(c.ls + lsa, 1, size, f);
        std::fclose(f);
    }
}

} // namespace

bool survey_enabled() { return init_once(); }

void survey_dma(SPUContext& c, u32 ea, u32 lsa, u32 size) {
    if (!c.survey) {
        if (!survey_enabled()) return;
        static std::mutex attach_mutex;  // proxy DMA can come before the SPU first runs
        std::lock_guard<std::mutex> lk(attach_mutex);
        if (!c.survey) survey_attach(c);
    }
    std::lock_guard<std::mutex> lk(c.survey->dma_mutex);
    // "dma" lines only for sources inside the executable's image (rfom-spurecomp reads code from
    // the ELF there; streamed job code is saved as img_*.bin through dma_at): the heap transfers
    // (job data) grew the map without bound and every 20 s snapshot took longer (live run 136:
    // 300 -> 640 ms hitches)
    if (ea < 0x10000000u) c.survey->dma[{ea, lsa, size}]++;
    c.survey->dma_at[lsa] = {ea, size};
}

void survey_attach(SPUContext& c) {
    auto* s = new Survey;
    std::string n = c.name.empty() ? "spu" : c.name;
    for (char& ch : n)
        if (!std::isalnum(u8(ch))) ch = '_';
    char buf[64];
    std::snprintf(buf, sizeof buf, "_%u.txt", g_serial.fetch_add(1));
    s->path = g_dir + "/spu_" + n + buf;
    s->dump_gen = g_gen.load();
    c.survey = s;
}

void survey_enter(SPUContext& c, u32 target, u32 branch_pc, bool) {
    Survey& s = *c.survey;
    if (s.cur) {
        s.cur->insns += c.executed - s.cur_start;
        if (branch_pc != ~0u) {
            if (s.cur->end_pc == ~0u) s.cur->end_pc = branch_pc;
            if (is_indirect(decode(read_be32(c.ls + (branch_pc & 0x3FFFC))))) s.cur->indirect_exits++;
        }
    }
    target &= 0x3FFFC;
    u32 n = std::min<u32>(32, kLsSize - target);
    u32 h = hash32(c.ls + target, n);
    auto [it, fresh] = s.blocks.try_emplace((u64(target) << 32) | h);
    Survey::Block& b = it->second;
    if (fresh) {
        b.pc = target;
        b.hash = h;
        std::memcpy(b.bytes, c.ls + target, n);
        capture_image(c, s, target);
    }
    b.entries++;
    s.cur = &b;
    s.cur_start = c.executed;
    u32 g = g_gen.load(std::memory_order_relaxed);
    if (RFOM_UNLIKELY(g != s.dump_gen)) {
        s.dump_gen = g;
        write_file(c, s);
    }
}

} // namespace rfom::spu

// Offline timing of recompiled SPU code (2026-11-05). RFOM_SPU_FN_SNAP (spu_recomp.hpp) saves the state at entry of one
// compiled function during a game run; `rfom.exe --spu-bench <snapshot>... [--loops N]` re-runs every snapshot until the
// function returns, on the interpreter and on the compiled code, compares LS and registers after the return (the bench
// for helper / generator changes and native kernels), and times the compiled run.
#include <rfom/runtime.hpp>
#include <rfom/spu.hpp>
#include <rfom/spu_recomp.hpp>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace rfom::spu {

namespace {

constexpr u32 kSnapMagic = 0x4E534652;  // "RFSN"
struct SnapHeader {
    u32 magic, version, entry, reloc, start, gpr_bytes;
};

struct FnSnap {
    std::string dir;
    u32 count = 40, every = 50, nfns = 0;
    u32 start[16] = {};
    std::atomic<u32> seen[16] = {}, saved[16] = {};
};
FnSnap g_snap;

// RFOM_SPU_FN_SNAP="<start>[,<start>...]:<dir>[:<count>[:<every>]]"; each start is a function's compiled address
// (spu_<r>LLLLL_...)
const bool g_snap_init = [] {
    const char* e = std::getenv("RFOM_SPU_FN_SNAP");
    if (!e) return false;
    const std::string s = e;
    const size_t p1 = s.find(':');
    if (p1 == std::string::npos) return false;
    // (a drive letter's colon belongs to the directory: the directory ends at the next ':' followed by a digit)
    size_t p2 = s.find(':', p1 + 1);
    while (p2 != std::string::npos && p2 + 1 < s.size() && !std::isdigit(u8(s[p2 + 1]))) p2 = s.find(':', p2 + 1);
    g_snap.dir = s.substr(p1 + 1, p2 == std::string::npos ? std::string::npos : p2 - p1 - 1);
    if (p2 != std::string::npos) std::sscanf(s.c_str() + p2 + 1, "%u:%u", &g_snap.count, &g_snap.every);
    if (!g_snap.every) g_snap.every = 1;
    for (const char* p = s.c_str(); g_snap.nfns < 16 && p < s.c_str() + p1;) {
        char* end = nullptr;
        g_snap.start[g_snap.nfns++] = u32(std::strtoul(p, &end, 16));
        p = *end == ',' ? end + 1 : s.c_str() + p1;
    }
    rc::g_fn_watch = g_snap.nfns > 0;
    return true;
}();

struct BenchHost : SPUHost {
    bool on_stop(SPUContext& c, u32 code) override {
        if (code != 0x3FFF) std::fprintf(stderr, "stop 0x%X at %05X\n", code, c.pc - 4);
        return false;
    }
    void on_out_intr_mbox(SPUContext&, u32) override {}
};

struct Snapshot {
    SnapHeader h{};
    std::vector<u8> ls, gpr;
};

bool load(const char* path, Snapshot& s) {
    std::ifstream f(path, std::ios::binary);
    if (!f.read(reinterpret_cast<char*>(&s.h), sizeof s.h) || s.h.magic != kSnapMagic || s.h.gpr_bytes != sizeof(v128) * 128) return false;
    s.ls.resize(kLsSize);
    s.gpr.resize(s.h.gpr_bytes);
    return bool(f.read(reinterpret_cast<char*>(s.ls.data()), kLsSize)) && bool(f.read(reinterpret_cast<char*>(s.gpr.data()), s.gpr.size()));
}

// The snapshot's state in c, with "stop 0x3FFF" at the function's return address ($0).
u32 setup(SPUContext& c, const Snapshot& s) {
    std::memcpy(c.ls, s.ls.data(), kLsSize);
    std::memcpy(c.gpr, s.gpr.data(), s.gpr.size());
    const u32 ret = c.gpr[0].w[3] & 0x3FFFC;
    c.ls[ret] = 0; c.ls[ret + 1] = 0; c.ls[ret + 2] = 0x3F; c.ls[ret + 3] = 0xFF;
    c.pc = s.h.entry;
    c.dma_hold_until = 0;
    return ret;
}

}  // namespace

namespace rc {
bool g_fn_watch = false;

void fn_entry(SPUContext& c, u32 entry, u32 start) {
    u32 i = 0;
    while (i < g_snap.nfns && g_snap.start[i] != start) i++;
    if (i == g_snap.nfns || g_snap.seen[i].fetch_add(1, std::memory_order_relaxed) % g_snap.every) return;
    const u32 n = g_snap.saved[i].fetch_add(1);
    if (n >= g_snap.count) return;
    char path[512];
    std::snprintf(path, sizeof path, "%s/fn_%05X_%03u.bin", g_snap.dir.c_str(), start, n);
    if (FILE* f = std::fopen(path, "wb")) {
        const SnapHeader h{kSnapMagic, 1, entry & 0x3FFFC, c.reloc, start, u32(sizeof c.gpr)};
        std::fwrite(&h, sizeof h, 1, f);
        std::fwrite(c.ls, 1, kLsSize, f);
        std::fwrite(c.gpr, 1, sizeof c.gpr, f);
        std::fclose(f);
        if (n == 0) log(Log::Info, "spu: RFOM_SPU_FN_SNAP: state at entry of %05X (LS %05X, %s) -> %s", start, entry, c.name.c_str(), path);
    }
}
}  // namespace rc

int bench_main(int argc, char** argv) {
    u32 loops = 200;
    double seconds = 0;
    std::vector<const char*> files;
    for (int k = 0; k < argc; k++) {
        if (std::strcmp(argv[k], "--loops") == 0 && k + 1 < argc) loops = u32(std::strtoul(argv[++k], nullptr, 0));
        else if (std::strcmp(argv[k], "--seconds") == 0 && k + 1 < argc) seconds = std::atof(argv[++k]);
        else files.push_back(argv[k]);
    }
    BenchHost host;
    auto ci = std::make_unique<SPUContext>(), cc = std::make_unique<SPUContext>();
    ci->host = cc->host = &host;
    ci->name = "bench-interp";
    cc->name = "bench";
    // --seconds N: afterwards, the compiled runs of all snapshots again for N seconds, under RFOM_PROFILE when set
    // (e.g. RFOM_PROFILE=1:8, a build with -DRFOM_SPU_LINE_INFO=ON: hot lines of the generated code = SPU instructions)
    if (seconds > 0) {
        prof::init();
        prof::thread_begin("bench", &cc->pc, &cc->executed);
    }
    u32 bad = 0, ok = 0;
    double total_ns = 0, total_instr = 0;
    for (const char* path : files) {
        Snapshot s;
        if (!load(path, s)) { std::fprintf(stderr, "%s: not an RFOM_SPU_FN_SNAP file\n", path); bad++; continue; }
        const u32 ret = setup(*ci, s);
        ci->executed = 0;
        const Exit ei = run_interpreter(*ci);
        setup(*cc, s);
        cc->executed = cc->interpreted = 0;
        const u64 natives = cc->native_calls;
        const Exit ec = run(*cc);
        const bool native = cc->native_calls != natives;  // (compared at the ABI: $0, $1, $3, $80-$127, LS)
        if (ei != Exit::Stop || ec != Exit::Stop || ci->pc != ret + 4 || cc->pc != ret + 4) {
            std::printf("%s: did not return (interpreter exit %d at %05X, compiled exit %d at %05X)\n", path, int(ei), ci->pc, int(ec), cc->pc);
            bad++;
            continue;
        }
        const u64 instr = ci->executed, interp = cc->interpreted;
        std::string diff;
        if (cc->executed != instr) diff = "instruction count " + std::to_string(instr) + " vs " + std::to_string(cc->executed);
        for (u32 r = 0; r < 128 && diff.empty(); r++)
            if ((!native || r <= 1 || r == 3 || r >= 80) && std::memcmp(&ci->gpr[r], &cc->gpr[r], 16) != 0) {
                char t[160];
                std::snprintf(t, sizeof t, "$%u interpreter %08X.%08X.%08X.%08X, compiled %08X.%08X.%08X.%08X", r, ci->gpr[r].w[3], ci->gpr[r].w[2],
                              ci->gpr[r].w[1], ci->gpr[r].w[0], cc->gpr[r].w[3], cc->gpr[r].w[2], cc->gpr[r].w[1], cc->gpr[r].w[0]);
                diff = t;
            }
        if (diff.empty() && std::memcmp(ci->ls, cc->ls, kLsSize) != 0) {
            u32 a = 0;
            while (ci->ls[a] == cc->ls[a]) a++;
            a &= ~3u;
            char t[120];
            std::snprintf(t, sizeof t, "LS %05X interpreter %08X, compiled %08X", a, read_be32(ci->ls + a), read_be32(cc->ls + a));
            diff = t;
        }
        // timing: state restore + compiled run, minus the restore alone
        using clk = std::chrono::steady_clock;
        auto t0 = clk::now();
        for (u32 k = 0; k < loops; k++) { setup(*cc, s); run(*cc); }
        auto t1 = clk::now();
        for (u32 k = 0; k < loops; k++) setup(*cc, s);
        auto t2 = clk::now();
        const double ns = (std::chrono::duration<double, std::nano>(t1 - t0).count() - std::chrono::duration<double, std::nano>(t2 - t1).count()) / loops;
        std::printf("%s: %s%s; %llu SPU instructions (%llu interpreted), %.1f us per call, %.2f G SPU instructions/s\n", path,
                    diff.empty() ? "same" : ("DIFFERS: " + diff).c_str(), native ? " (native)" : "", (unsigned long long)instr, (unsigned long long)interp, ns / 1000.0,
                    double(instr) / ns);
        (diff.empty() ? ok : bad)++;
        total_ns += ns;
        total_instr += double(instr);
    }
    if (ok + bad > 1)
        std::printf("%u same, %u differ or failed; total %.1f us, %.2f G SPU instructions/s\n", ok, bad, total_ns / 1000.0, total_ns > 0 ? total_instr / total_ns : 0.0);
    if (seconds > 0) {
        std::vector<Snapshot> snaps(files.size());
        for (size_t k = 0; k < files.size(); k++) load(files[k], snaps[k]);
        const auto t_end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < t_end)
            for (const Snapshot& s : snaps)
                if (!s.ls.empty()) { setup(*cc, s); run(*cc); }
        prof::thread_end();
    }
    return bad ? 1 : 0;
}

}  // namespace rfom::spu

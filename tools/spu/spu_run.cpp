// rfom-spu-run: loads a standalone SPU ELF into a fresh local store and runs it
// on the SPU interpreter (test runner for the SPU core).
//
//   rfom-spu-run <program.elf> [--dump <ls_addr> <words> | --out <ls_addr>] [--mem <ea> <size>] [--disasm]
//   rfom-spu-run <raw.bin> --disasm-raw <ls_base>
//
// The program starts at its ELF entry with $1 = 0x3FFF0. "stop 0x3FFF" ends
// it; $3 (preferred slot) is printed as the result, followed by the optional
// LS dump as one hex word per line.
#include <rfom/runtime.hpp>
#include <rfom/spu.hpp>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>
#ifdef RFOM_HAVE_SPU_COMPILED  // rfom-spu-run-rc: the test programs recompiled
#include <rfom/spu_recomp.hpp>
extern const rfom::spu::CompiledSet rfom_spu_compiled;
#endif

using namespace rfom;

namespace {

struct TestHost : spu::SPUHost {
    bool on_stop(spu::SPUContext& c, u32 code) override {
        if (code != 0x3FFF) std::fprintf(stderr, "stop 0x%X at %05X\n", code, c.pc - 4);
        return false;
    }
    void on_out_intr_mbox(spu::SPUContext&, u32 v) override { std::fprintf(stderr, "out-intr-mbox %08X\n", v); }
};

bool load_elf(spu::SPUContext& c, const std::vector<u8>& f, u32& entry) {
    if (f.size() < 52 || f[0] != 0x7F || f[1] != 'E' || f[4] != 1 || f[5] != 2 || read_be16(&f[18]) != 0x17) return false;
    entry = read_be32(&f[24]);
    u32 phoff = read_be32(&f[28]);
    u16 phnum = read_be16(&f[44]), phentsize = read_be16(&f[42]);
    for (u32 k = 0; k < phnum; k++) {
        const u8* p = &f[phoff + k * phentsize];
        if (read_be32(p) != 1) continue;
        u32 off = read_be32(p + 4), va = read_be32(p + 8), fs = read_be32(p + 16), ms = read_be32(p + 20);
        if (va + ms > spu::kLsSize || off + fs > f.size()) return false;
        std::memcpy(c.ls + va, &f[off], fs);
        std::memset(c.ls + va + fs, 0, ms - fs);
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: rfom-spu-run <program.elf> [--dump <ls_addr> <words>] [--disasm]\n");
        return 2;
    }
    u32 dump_addr = 0, dump_words = 0, mem_addr = 0, mem_size = 0;
    bool disasm = false;
    for (int k = 2; k < argc; k++) {
        std::string a = argv[k];
        if (a == "--dump" && k + 2 < argc) { dump_addr = std::strtoul(argv[k + 1], 0, 0); dump_words = std::strtoul(argv[k + 2], 0, 0); k += 2; }
        else if (a == "--out" && k + 1 < argc) { dump_addr = std::strtoul(argv[++k], 0, 0); dump_words = ~0u; }
        else if (a == "--mem" && k + 2 < argc) { mem_addr = std::strtoul(argv[k + 1], 0, 0); mem_size = std::strtoul(argv[k + 2], 0, 0); k += 2; }
        else if (a == "--disasm") disasm = true;
    }
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<u8> f((std::istreambuf_iterator<char>(in)), {});
    // --disasm-raw <ls_base>: disassemble argv[1] as a raw SPU binary (decoder cross-checks).
    if (argc >= 4 && std::string(argv[2]) == "--disasm-raw") {
        u32 base = std::strtoul(argv[3], 0, 0);
        for (size_t o = 0; o + 4 <= f.size(); o += 4)
            std::printf("%05X: %08X  %s\n", u32(base + o), read_be32(&f[o]), spu::disassemble(read_be32(&f[o]), u32(base + o)).c_str());
        return 0;
    }
    if (!mem::init()) return 1;
    // --resume <pc> [--blocks N] [--watch <pc> <reg>...]: argv[1] is a stall / fault dump (256 KB
    // LS + 128 registers); runs it on from <pc> one block at a time on the interpreter and prints
    // the hottest block starts, the last blocks and, at each pass through the watched pc, the
    // listed registers (preferred slot first). For looping jobs (the loose-attachment stall).
    if (argc >= 4 && std::string(argv[2]) == "--resume") {
        if (f.size() < spu::kLsSize + 128 * 16) { std::fprintf(stderr, "%s: not an LS + register dump\n", argv[1]); return 1; }
        auto c = std::make_unique<spu::SPUContext>();
        std::memcpy(c->ls, f.data(), spu::kLsSize);
        std::memcpy(c->gpr, f.data() + spu::kLsSize, 128 * 16);
        TestHost host;
        c->host = &host;
        c->name = "resume";
        c->pc = std::strtoul(argv[3], 0, 16);
        u64 blocks = 2000000;
        u32 watch_pc = ~0u;
        std::vector<u32> regs;
        for (int k = 4; k < argc; k++) {
            std::string a = argv[k];
            if (a == "--blocks" && k + 1 < argc) blocks = std::strtoull(argv[++k], 0, 0);
            else if (a == "--mem-dma" && k + 1 < argc) {
                // <stem>_<spu>_dma.bin of the same dump: guest memory for the job's gets (u32 ea, u32 size, bytes)
                std::ifstream m(argv[++k], std::ios::binary);
                std::vector<u8> d((std::istreambuf_iterator<char>(m)), {});
                u32 n = 0;
                for (size_t o = 0; o + 8 <= d.size();) {
                    u32 ea, size;
                    std::memcpy(&ea, &d[o], 4);
                    std::memcpy(&size, &d[o + 4], 4);
                    o += 8;
                    if (o + size > d.size()) break;
                    const u32 lo = ea & ~0xFFFFu, hi = (ea + size + 0xFFFF) & ~0xFFFFu;
                    if (!mem::commit(lo, hi - lo)) { std::fprintf(stderr, "cannot commit %08X\n", lo); return 1; }
                    std::memcpy(mem::base() + ea, &d[o], size);
                    o += size;
                    n++;
                }
                std::fprintf(stderr, "%u memory ranges loaded\n", n);
            }
            else if (a == "--watch" && k + 1 < argc) {
                watch_pc = std::strtoul(argv[++k], 0, 16);
                while (k + 1 < argc && argv[k + 1][0] != '-') regs.push_back(std::strtoul(argv[++k], 0, 10));
            }
        }
        std::vector<u32> hist(spu::kLsSize / 4), last;
        u64 hits = 0;
        for (u64 b = 0; b < blocks; b++) {
            const u32 pc = c->pc & 0x3FFFC;
            hist[pc / 4]++;
            last.push_back(pc);
            if (last.size() > 64) last.erase(last.begin());
            if (pc == watch_pc && (hits < 40 || hits % 5000 == 0)) {
                std::printf("watch #%llu:", (unsigned long long)hits);
                for (u32 r : regs) std::printf(" $%u=%08X.%08X.%08X.%08X", r, c->gpr[r].w[3], c->gpr[r].w[2], c->gpr[r].w[1], c->gpr[r].w[0]);
                std::printf("\n");
            }
            if (pc == watch_pc) hits++;
            spu::Exit e = spu::run_interpreter(*c, true);
            if (e != spu::Exit::Block) { std::printf("left the loop after %llu blocks: exit %d at %05X (%s)\n", (unsigned long long)b, int(e), c->pc, c->fault.c_str()); break; }
        }
        std::vector<u32> idx;
        for (u32 w = 0; w < hist.size(); w++) if (hist[w]) idx.push_back(w);
        std::sort(idx.begin(), idx.end(), [&](u32 x, u32 y) { return hist[x] > hist[y]; });
        std::printf("%llu instructions; hottest block starts:", (unsigned long long)c->executed);
        for (size_t k = 0; k < idx.size() && k < 40; k++) std::printf(" %05X:%u", idx[k] * 4, hist[idx[k]]);
        std::printf("\nlast blocks:");
        for (u32 p : last) std::printf(" %05X", p);
        std::printf("\n");
        return 0;
    }
    // --mem <addr> <size>: guest main memory for DMA tests, filled with (ea * 7 + 3) & 0xFF
    if (mem_size) {
        if (!mem::commit(mem_addr, mem_size)) return 1;
        for (u32 k = 0; k < mem_size; k++) mem::base()[mem_addr + k] = u8((mem_addr + k) * 7 + 3);
    }
    auto c = std::make_unique<spu::SPUContext>();
    u32 entry = 0;
    if (!load_elf(*c, f, entry)) { std::fprintf(stderr, "%s: not a loadable SPU ELF\n", argv[1]); return 1; }
    if (disasm) {
        for (u32 a = entry; a < entry + 0x200; a += 4) std::printf("%05X: %08X  %s\n", a, spu::ls_read32(*c, a), spu::disassemble(spu::ls_read32(*c, a), a).c_str());
        return 0;
    }
    TestHost host;
    c->host = &host;
    c->name = "test";
    c->pc = entry;
    c->gpr[1].w[3] = 0x3FFF0;
#ifdef RFOM_HAVE_SPU_COMPILED
    spu::register_compiled(&rfom_spu_compiled, true);
#endif
    spu::Exit e = spu::run(*c);
    if (e != spu::Exit::Stop || c->exit_code != 0x3FFF) {
        std::fprintf(stderr, "SPU did not finish cleanly (exit %d, code 0x%X): %s\n", int(e), c->exit_code, c->fault.c_str());
        return 3;
    }
    std::printf("result %08X\n", c->gpr[3].w[3]);
    if (dump_words == ~0u) dump_words = std::min<u32>(c->gpr[3].w[3], 0x4000);  // --out: the reported count
    for (u32 k = 0; k < dump_words; k++) std::printf("%08X\n", spu::ls_read32(*c, dump_addr + 4 * k));
    std::fprintf(stderr, "%llu instructions\n", (unsigned long long)c->executed);
    if (c->interpreted) std::fprintf(stderr, "(%llu of them interpreted)\n", (unsigned long long)c->interpreted);
    return 0;
}

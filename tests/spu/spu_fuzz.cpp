// rfom-spu-fuzz: recompiled SPU code vs. the interpreter, one instruction at a time
// (docs/SPU_PLAN.md §7, F3).
//
//   rfom-spu-fuzz --gen <blob.bin> [--per-op N] [--seed S]
//       writes test code for LS 0x20000: "stop 0x3FFF; lnop", then for every non-control
//       instruction N random encodings, each "insn; bi $0" (8 bytes, rt != $0).
//   rfom-spurecomp --raw <blob.bin>@20000 --out <dir>   (then build rfom-spu-fuzz-rc on <dir>)
//   rfom-spu-fuzz-rc <blob.bin> [--states N] [--seed S] [--only <op>] [--max-report N]
//       runs every entry from N random register / LS states on the interpreter and on the
//       recompiled code (spu::run) and compares all 128 registers and the whole LS.
//   rfom-spurecomp --raw <blob.bin>@20000,reloc ... and rfom-spu-fuzz-rc <blob.bin> --base <hex>:
//       the same with the blob compiled as relocatable code and loaded at another LS address
//       (a multiple of 16 away), as the game's movable jobs are.
//
// Register values mix random bits, float / double specials (zeros, denormals, FLT_MAX, inf,
// NaN, 2^31 ...), small integers (shift counts) and LS addresses.
#include <rfom/runtime.hpp>
#include <rfom/spu.hpp>
#include <rfom/spu_isa.hpp>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <vector>
#ifdef RFOM_HAVE_SPU_COMPILED
#include <rfom/spu_recomp.hpp>
extern const rfom::spu::CompiledSet rfom_spu_compiled;
#endif

using namespace rfom;
using spu::Op;

namespace {

constexpr u32 kBase = 0x20000;
u32 g_base = kBase;  // where run() loads the blob (--base)
constexpr u32 kStop = 0x00003FFF, kLnop = 0x00200000, kBi0 = 0x35000000;  // bi $0

bool testable(Op op) {
    switch (op) {
    case Op::stop: case Op::stopd: case Op::rdch: case Op::rchcnt: case Op::wrch: case Op::invalid:
    case Op::br: case Op::bra: case Op::brsl: case Op::brasl: case Op::brz: case Op::brnz: case Op::brhz: case Op::brhnz:
    case Op::bi: case Op::bisl: case Op::iret: case Op::bisled: case Op::biz: case Op::binz: case Op::bihz: case Op::bihnz:
    case Op::heq: case Op::heqi: case Op::hgt: case Op::hgti: case Op::hlgt: case Op::hlgti:
        return false;
    default: return true;
    }
}

int gen(const std::string& path, u32 per_op, u32 seed) {
    std::mt19937 rng(seed);
    std::vector<u32> words = {kStop, kLnop};
    for (u32 k = 0; k < u32(Op::invalid); k++) {
        const Op op = Op(k);
        if (!testable(op)) continue;
        const spu::OpInfo& info = spu::kOpInfo[k];
        const u32 shift = 32 - info.bits;
        for (u32 n = 0; n < per_op;) {
            u32 w = (u32(info.code) << shift) | (rng() & ((1u << shift) - 1));
            if (spu::decode(w) != op) continue;  // a longer opcode inside this one's space
            // the target register must not be $0 (the return address of the test)
            if (info.form == spu::Form::RRR ? ((w >> 21) & 0x7F) == 0 : (w & 0x7F) == 0) continue;
            words.push_back(w);
            words.push_back(kBi0);
            n++;
        }
    }
    if (kBase + words.size() * 4 > spu::kLsSize) { std::fprintf(stderr, "too many cases for LS\n"); return 1; }
    std::ofstream o(path, std::ios::binary);
    for (u32 w : words) { u8 b[4] = {u8(w >> 24), u8(w >> 16), u8(w >> 8), u8(w)}; o.write(reinterpret_cast<const char*>(b), 4); }
    std::printf("%zu entries (%zu bytes) for LS %05X\n", words.size() / 2, words.size() * 4, kBase);
    return 0;
}

#ifdef RFOM_HAVE_SPU_COMPILED
struct Host : spu::SPUHost {
    bool on_stop(spu::SPUContext&, u32) override { return false; }
    void on_out_intr_mbox(spu::SPUContext&, u32) override {}
};

u32 rand_word(std::mt19937& rng) {
    static const u32 kSpecial[] = {0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x7F7FFFFF, 0xFF7FFFFF, 0x7F800000, 0xFF800000,
                                   0x7FC00000, 0x7F800001, 0xFFFFFFFF, 0x00000001, 0x007FFFFF, 0x00800000, 0x80800000, 0x4F000000,
                                   0x4F800000, 0xCF000000, 0x5F000000, 0x3F000000, 0x40000000, 0x7FFFFFFF, 0x80000001, 0x0000FFFF};
    switch (rng() % 8) {
    case 0: case 1: case 2: return rng();
    case 3: return kSpecial[rng() % (sizeof kSpecial / 4)];
    case 4: return rng() % 48;
    case 5: return u32(-s32(rng() % 48));
    case 6: return rng() & 0x3FFF0;                                       // LS address
    default: return (rng() & 0x807FFFFF) | ((120 + rng() % 16) << 23);  // floats near 1
    }
}

v128 rand_reg(std::mt19937& rng) {
    v128 r;
    if (rng() % 6 == 0) {  // double lanes
        static const u64 kD[] = {0, 0x8000000000000000ull, 0x3FF0000000000000ull, 0x7FEFFFFFFFFFFFFFull, 0x7FF0000000000000ull,
                                 0x7FF8000000000000ull, 0x7FF0000000000001ull, 0x0000000000000001ull, 0x000FFFFFFFFFFFFFull,
                                 0x0010000000000000ull, 0x3FE0000000000000ull, 0x47EFFFFFE0000000ull, 0x36A0000000000000ull};
        for (int k = 0; k < 2; k++) r.d[k] = rng() % 2 ? kD[rng() % (sizeof kD / 8)] : (u64(rng()) << 32 | rng());
    } else {
        for (int k = 0; k < 4; k++) r.w[k] = rand_word(rng);
    }
    return r;
}

int run(const std::string& path, u32 states, u32 seed, const std::string& only, u32 max_report) {
    std::ifstream in(path, std::ios::binary);
    std::vector<u8> blob((std::istreambuf_iterator<char>(in)), {});
    if (blob.size() < 16 || blob.size() % 8) { std::fprintf(stderr, "%s: not an rfom-spu-fuzz blob\n", path.c_str()); return 2; }
    if (!mem::init()) return 1;
    spu::register_compiled(&rfom_spu_compiled, true);
    auto c = std::make_unique<spu::SPUContext>();
    Host host;
    c->host = &host;
    c->name = "fuzz";
    std::mt19937 rng(seed);
    std::vector<u8> ls0(spu::kLsSize), ls_interp(spu::kLsSize);
    struct Stat { u32 run = 0, bad = 0, skipped = 0, reported = 0, nan_payload = 0; };
    std::map<std::string, Stat> stats;
    u32 total_bad = 0, not_compiled = 0;
    for (u32 s = 0; s < states; s++) {
        for (u32 k = 0; k < spu::kLsSize; k += 4) { u32 w = rand_word(rng); std::memcpy(&ls0[k], &w, 4); }
        std::memcpy(&ls0[g_base], blob.data(), blob.size());
        v128 regs[128];
        for (auto& r : regs) r = rand_reg(rng);
        regs[0] = v128{};
        regs[0].w[3] = g_base;  // bi $0 -> stop 0x3FFF
        for (u32 e = 8; e < blob.size(); e += 8) {
            const u32 pc = g_base + e, insn = read_be32(&blob[e]);
            const Op op = spu::decode(insn);
            const std::string name = spu::op_name(op);
            if (!only.empty() && name != only) continue;
            Stat& st = stats[name];
            // interpreter
            std::memcpy(c->ls, ls0.data(), spu::kLsSize);
            std::memcpy(c->gpr, regs, sizeof regs);
            c->pc = pc;
            c->interpreted = 0;
            spu::Exit ei;
            try { ei = spu::run_interpreter(*c); } catch (spu::Exit x) { ei = x; }
            const bool code_hit_i = std::memcmp(c->ls + g_base, blob.data(), blob.size()) != 0;
            v128 ri[128];
            std::memcpy(ri, c->gpr, sizeof ri);
            const u32 pci = c->pc;
            std::memcpy(ls_interp.data(), c->ls, spu::kLsSize);
            // recompiled
            std::memcpy(c->ls, ls0.data(), spu::kLsSize);
            spu::code_written(*c);
            std::memcpy(c->gpr, regs, sizeof regs);
            c->pc = pc;
            c->interpreted = 0;
            spu::Exit ec;
            try { ec = spu::run(*c); } catch (spu::Exit x) { ec = x; }
            const bool code_hit_c = std::memcmp(c->ls + g_base, blob.data(), blob.size()) != 0;
            if (code_hit_i || code_hit_c) { st.skipped++; continue; }  // a store into the test code itself
            if (c->interpreted) { not_compiled++; if (not_compiled <= 5) std::printf("not compiled: %05X %08X %s\n", pc, insn, spu::disassemble(insn, pc).c_str()); }
            st.run++;
            int bad_reg = -1;
            for (int r = 0; r < 128 && bad_reg < 0; r++)
                if (std::memcmp(&ri[r], &c->gpr[r], 16) != 0) bad_reg = r;
            const bool bad_ls = std::memcmp(ls_interp.data(), c->ls, spu::kLsSize) != 0;
            if (bad_reg < 0 && !bad_ls && ei == ec && pci == c->pc) continue;
            // Both results NaN in every differing lane: only the NaN payload differs (x86 FMA picks
            // the NaN operand by instruction form; the SPU has no single-precision NaNs at all).
            if (bad_reg >= 0 && !bad_ls && ei == ec && pci == c->pc) {
                auto nan_only = [&](int r) {
                    const v128 &x = ri[r], &y = c->gpr[r];
                    bool d_ok = true, f_ok = true;
                    for (int k = 0; k < 2; k++)
                        if (x.d[k] != y.d[k]) d_ok &= std::isnan(std::bit_cast<f64>(x.d[k])) && std::isnan(std::bit_cast<f64>(y.d[k]));
                    for (int k = 0; k < 4; k++)
                        if (x.w[k] != y.w[k]) f_ok &= std::isnan(x.f[k]) && std::isnan(y.f[k]);
                    return d_ok || f_ok;
                };
                bool only = true;
                for (int r = 0; r < 128 && only; r++)
                    if (std::memcmp(&ri[r], &c->gpr[r], 16) != 0) only = nan_only(r);
                if (only) { st.nan_payload++; continue; }
            }
            st.bad++;
            total_bad++;
            if (st.reported++ >= max_report) continue;
            std::printf("MISMATCH %05X %08X  %s\n", pc, insn, spu::disassemble(insn, pc).c_str());
            auto show = [](const char* what, const v128& v) { std::printf("    %-10s %08X %08X %08X %08X\n", what, v.w[3], v.w[2], v.w[1], v.w[0]); };
            const u32 ra = (insn >> 7) & 0x7F, rb = (insn >> 14) & 0x7F, rc = insn & 0x7F;
            show("in ra", regs[ra]);
            show("in rb", regs[rb]);
            show("in rc/rt", regs[rc]);
            if (bad_reg >= 0) {
                std::printf("    register $%d:\n", bad_reg);
                show("before", regs[bad_reg]);
                show("interp", ri[bad_reg]);
                show("compiled", c->gpr[bad_reg]);
            }
            if (bad_ls) {
                for (u32 a = 0; a < spu::kLsSize; a += 16)
                    if (std::memcmp(&ls_interp[a], c->ls + a, 16) != 0) {
                        std::printf("    LS %05X differs (interp %08X..., compiled %08X...)\n", a, read_be32(&ls_interp[a]), read_be32(c->ls + a));
                        break;
                    }
            }
            if (ei != ec || pci != c->pc) std::printf("    exit %d/%d pc %05X/%05X\n", int(ei), int(ec), pci, c->pc);
        }
    }
    std::printf("\n%-10s %8s %8s %8s %8s\n", "op", "runs", "bad", "skipped", "nan-pay");
    for (auto& [n, st] : stats)
        if (st.bad || st.skipped || st.nan_payload) std::printf("%-10s %8u %8u %8u %8u\n", n.c_str(), st.run, st.bad, st.skipped, st.nan_payload);
    u64 runs = 0;
    for (auto& [n, st] : stats) runs += st.run;
    std::printf("%zu ops, %llu runs, %u mismatches, %u not compiled\n", stats.size(), (unsigned long long)runs, total_bad, not_compiled);
    return total_bad || not_compiled ? 1 : 0;
}
#endif

} // namespace

int main(int argc, char** argv) {
    std::string gen_path, only;
    u32 per_op = 48, states = 16, seed = 1, max_report = 3;
    std::string blob;
    for (int k = 1; k < argc; k++) {
        std::string a = argv[k];
        auto val = [&]() -> std::string { return k + 1 < argc ? argv[++k] : ""; };
        if (a == "--gen") gen_path = val();
        else if (a == "--per-op") per_op = u32(std::stoul(val()));
        else if (a == "--states") states = u32(std::stoul(val()));
        else if (a == "--seed") seed = u32(std::stoul(val()));
        else if (a == "--only") only = val();
        else if (a == "--max-report") max_report = u32(std::stoul(val()));
        else if (a == "--base") g_base = u32(std::stoul(val(), nullptr, 16));
        else blob = a;
    }
    if (!gen_path.empty()) return gen(gen_path, per_op, seed);
#ifdef RFOM_HAVE_SPU_COMPILED
    if (!blob.empty()) return run(blob, states, seed, only, max_report);
#endif
    std::fprintf(stderr, "usage: rfom-spu-fuzz --gen <blob.bin> [--per-op N] [--seed S]\n"
                         "       rfom-spu-fuzz-rc <blob.bin> [--states N] [--seed S] [--only <op>] [--max-report N]\n");
    return 2;
}

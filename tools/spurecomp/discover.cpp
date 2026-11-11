// Function discovery: follows direct control flow from seeds and call targets.
#include "spurecomp.hpp"
#include <rfom/spu_isa.hpp>
#include <algorithm>
#include <deque>

namespace rfom::spurecomp {

using spu::Op;

u32 fnv1a(const u8* p, size_t n, u32 h) {
    for (size_t k = 0; k < n; k++) h = (h ^ p[k]) * 16777619u;
    return h;
}

namespace {

u32 rel_target(u32 pc, u32 i) { return (pc + (u32(spu::i16(i)) << 2)) & 0x3FFFC; }
u32 abs_target(u32 i) { return (u32(spu::i16(i)) << 2) & 0x3FFFC; }

Function build(const Image& img, u32 start) {
    Function f;
    f.start = start;
    f.image = &img;
    f.labels.insert(start);
    std::deque<u32> work{start};
    auto label = [&](u32 a, bool follow) {
        if (!img.contains(a)) return;
        f.labels.insert(a);
        if (follow) work.push_back(a);
    };
    while (!work.empty()) {
        u32 b = work.front();
        work.pop_front();
        if (f.body.count(b)) continue;
        for (u32 pc = b; img.contains(pc); pc += 4) {
            if (pc != b && f.body.count(pc)) break;  // joined code already walked
            f.body.insert(pc);
            const u32 i = img.word(pc);
            const Op op = spu::decode(i);
            bool end = false;
            switch (op) {
            // (absolute targets of a relocatable image are not image addresses: not followed)
            case Op::br: label(rel_target(pc, i), true); end = true; break;
            case Op::bra: if (!img.reloc) label(abs_target(i), true); end = true; break;
            case Op::brz: case Op::brnz: case Op::brhz: case Op::brhnz:
                label(rel_target(pc, i), true);
                label(pc + 4, false);
                break;
            case Op::brsl: case Op::brasl: {
                u32 t = op == Op::brsl ? rel_target(pc, i) : abs_target(i);
                if (t != pc + 4 && img.contains(t) && !(op == Op::brasl && img.reloc)) f.calls.insert(t);
                label(pc + 4, false);
                break;
            }
            case Op::bi: case Op::iret: end = true; break;
            case Op::bisl: case Op::bisled: case Op::biz: case Op::binz: case Op::bihz: case Op::bihnz:
            case Op::stop: case Op::stopd: case Op::rdch: case Op::wrch: case Op::rchcnt:
            case Op::heq: case Op::heqi: case Op::hgt: case Op::hgti: case Op::hlgt: case Op::hlgti:
                label(pc + 4, false);
                break;
            case Op::invalid: end = true; break;
            default: break;
            }
            if (end) break;
        }
    }
    return f;
}

} // namespace

std::vector<Function> discover(const Image& img, std::vector<u32>* kept_roots) {
    std::map<u32, Function> funcs;
    std::set<u32> covered;
    std::deque<u32> calls;
    auto add = [&](u32 s) {
        calls.push_back(s);
        while (!calls.empty()) {
            u32 a = calls.front();
            calls.pop_front();
            if (funcs.count(a)) continue;
            Function f = build(img, a);
            covered.insert(f.body.begin(), f.body.end());
            for (u32 t : f.calls) calls.push_back(t);
            funcs.emplace(a, std::move(f));
        }
    };
    std::vector<u32> seeds = img.seeds;
    std::sort(seeds.begin(), seeds.end());
    seeds.erase(std::unique(seeds.begin(), seeds.end()), seeds.end());
    std::vector<u32> covered_seeds;
    for (u32 s : seeds) {
        if (!img.contains(s)) continue;
        if (covered.count(s)) { covered_seeds.push_back(s); continue; }
        if (kept_roots) kept_roots->push_back(s);
        add(s);
    }
    // A seed inside another function's body is entered by an indirect jump (jump tables,
    // function pointers, returns): it must be an entry point of every function containing it.
    for (u32 s : covered_seeds) {
        bool label = false;
        for (auto& [a, f] : funcs)
            if (f.body.count(s)) { label |= f.labels.count(s) != 0; f.labels.insert(s); }
        if (!label && kept_roots) kept_roots->push_back(s);  // the list must keep it to reproduce this
    }
    if (kept_roots) std::sort(kept_roots->begin(), kept_roots->end());
    std::vector<Function> out;
    for (auto& [a, f] : funcs) out.push_back(std::move(f));
    return out;
}

} // namespace rfom::spurecomp

// Matches RFOM_SPU_SURVEY block files against a PPU ELF: which code images run, at which LS
// addresses, and how hot they are. Usage: spu_match <elf> <survey files...>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>
using u8 = uint8_t; using u32 = uint32_t; using u64 = uint64_t;

static u32 be32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }
static u64 be64(const u8* p) { return (u64(be32(p)) << 32) | be32(p + 4); }
static uint16_t be16(const u8* p) { return uint16_t((p[0] << 8) | p[1]); }

struct Seg { u64 off, vaddr, size; };

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: spu_match <elf> <survey files...>\n"); return 1; }
    std::ifstream f(argv[1], std::ios::binary);
    std::vector<u8> elf((std::istreambuf_iterator<char>(f)), {});
    std::vector<Seg> segs;
    u64 phoff = be64(&elf[0x20]);
    unsigned phnum = be16(&elf[0x38]), phent = be16(&elf[0x36]);
    for (unsigned k = 0; k < phnum; k++) {
        const u8* ph = &elf[phoff + k * phent];
        if (be32(ph) != 1) continue;
        segs.push_back({be64(ph + 8), be64(ph + 16), be64(ph + 32)});
    }
    auto vaddr_of = [&](u64 off) -> u64 {
        for (auto& s : segs) if (off >= s.off && off < s.off + s.size) return s.vaddr + (off - s.off);
        return ~0ull;
    };
    std::unordered_multimap<u64, u32> index;
    index.reserve(elf.size() / 4);
    for (size_t o = 0; o + 8 <= elf.size(); o += 4) {
        u64 k; std::memcpy(&k, &elf[o], 8);
        if (k == 0) continue;
        index.emplace(k, u32(o));
    }
    for (int a = 2; a < argc; a++) {
        std::ifstream in(argv[a]);
        std::string line, header;
        struct B { u32 pc; u64 entries, insns, indirect; u32 end; std::vector<u8> bytes; };
        std::vector<B> blocks;
        struct D { u32 ea, lsa, size; u64 count; };
        std::vector<D> dmas;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            if (line[0] == '#') { if (header.empty()) header = line; continue; }
            if (line.rfind("dma ", 0) == 0) {
                D d{}; unsigned long long n;
                if (std::sscanf(line.c_str() + 4, "%x %x %x %llu", &d.ea, &d.lsa, &d.size, &n) == 4) { d.count = n; dmas.push_back(d); }
                continue;
            }
            B b{}; char hex[80]; unsigned pc, hash, end; unsigned long long e, n, ind;
            if (std::sscanf(line.c_str(), "%x %x %llu %llu %x %llu %70s", &pc, &hash, &e, &n, &end, &ind, hex) != 7) continue;
            b.pc = pc; b.entries = e; b.insns = n; b.end = end; b.indirect = ind;
            for (int k = 0; hex[2 * k] && hex[2 * k + 1]; k++) { unsigned v; std::sscanf(hex + 2 * k, "%2x", &v); b.bytes.push_back(u8(v)); }
            blocks.push_back(std::move(b));
        }
        u64 total = 0, ind_total = 0, entries_total = 0;
        for (auto& b : blocks) { total += b.insns; ind_total += b.indirect; entries_total += b.entries; }
        std::printf("== %s\n%s\n", argv[a], header.c_str());
        std::printf("blocks %zu, insns %llu, block entries %llu (avg %.1f insns/block), indirect exits %.1f%%\n", blocks.size(),
                    (unsigned long long)total, (unsigned long long)entries_total, entries_total ? double(total) / entries_total : 0.0,
                    entries_total ? 100.0 * ind_total / entries_total : 0.0);
        // candidate biases (vaddr - pc) per block
        std::map<u64, u64> bias_votes;  // bias -> insns
        std::vector<std::vector<u64>> cands(blocks.size());
        for (size_t i = 0; i < blocks.size(); i++) {
            auto& b = blocks[i];
            if (b.bytes.size() < 8) continue;
            u64 k; std::memcpy(&k, b.bytes.data(), 8);
            auto [lo, hi] = index.equal_range(k);
            std::set<u64> seen;
            for (auto it = lo; it != hi; ++it) {
                u32 o = it->second;
                if (o + b.bytes.size() > elf.size() || std::memcmp(&elf[o], b.bytes.data(), b.bytes.size())) continue;
                u64 va = vaddr_of(o);
                if (va == ~0ull) continue;
                u64 bias = va - b.pc;
                if (seen.insert(bias).second) cands[i].push_back(bias);
            }
            for (u64 bias : cands[i]) bias_votes[bias] += b.insns;
        }
        // assign each block to its best-voted bias
        struct Img { u64 insns = 0, blocks = 0; u32 lo = ~0u, hi = 0; u64 ambiguous = 0; };
        std::map<u64, Img> imgs;
        u64 unmatched = 0, unmatched_blocks = 0;
        std::vector<const B*> top_unmatched;
        for (size_t i = 0; i < blocks.size(); i++) {
            auto& b = blocks[i];
            if (cands[i].empty()) { unmatched += b.insns; unmatched_blocks++; top_unmatched.push_back(&b); continue; }
            u64 best = cands[i][0];
            for (u64 c : cands[i]) if (bias_votes[c] > bias_votes[best]) best = c;
            Img& m = imgs[best];
            m.insns += b.insns; m.blocks++; m.lo = std::min(m.lo, b.pc); m.hi = std::max(m.hi, b.end == 0xFFFFF ? b.pc : b.end);
            if (cands[i].size() > 1) m.ambiguous += b.insns;
        }
        std::vector<std::pair<u64, Img>> v(imgs.begin(), imgs.end());
        std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second.insns > y.second.insns; });
        std::printf("  %-10s %-12s %8s %7s  %s\n", "LS0 at EA", "LS range", "insns%", "blocks", "ambiguous%");
        for (auto& [bias, m] : v) {
            if (100.0 * m.insns / std::max<u64>(total, 1) < 0.05 && m.blocks < 3) continue;
            std::printf("  %08llX   %05X-%05X %7.2f%% %7llu  %5.1f%%\n", (unsigned long long)bias, m.lo, m.hi,
                        100.0 * m.insns / std::max<u64>(total, 1), (unsigned long long)m.blocks, 100.0 * m.ambiguous / std::max<u64>(m.insns, 1));
        }
        std::printf("  unmatched: %.2f%% of insns in %llu blocks\n", 100.0 * unmatched / std::max<u64>(total, 1), (unsigned long long)unmatched_blocks);
        std::sort(top_unmatched.begin(), top_unmatched.end(), [](auto* x, auto* y) { return x->insns > y->insns; });
        for (size_t k = 0; k < top_unmatched.size() && k < 8; k++)
            std::printf("    %05X %6.2f%% entries %llu\n", top_unmatched[k]->pc, 100.0 * top_unmatched[k]->insns / std::max<u64>(total, 1),
                        (unsigned long long)top_unmatched[k]->entries);
        // DMA transfers that brought executed code into LS (the block's bytes equal the ELF's
        // bytes at the transfer's source): these define the images and their LS bases.
        {
            std::map<std::tuple<u32, u32, u32>, std::pair<u64, u64>> loads;  // (ea, lsa, size) -> (count, insns)
            for (auto& d : dmas) {
                u64 insns = 0;
                for (auto& b : blocks) {
                    if (b.pc < d.lsa || b.pc + 4 > d.lsa + d.size || b.bytes.size() < 8) continue;
                    u64 va = u64(d.ea) + (b.pc - d.lsa);
                    bool match = false;
                    for (auto& s : segs)
                        if (va >= s.vaddr && va + b.bytes.size() <= s.vaddr + s.size)
                            match = std::memcmp(&elf[s.off + (va - s.vaddr)], b.bytes.data(),
                                                std::min<size_t>(b.bytes.size(), d.lsa + d.size - b.pc)) == 0;
                    if (match) insns += b.insns;
                }
                if (insns) loads[{d.ea, d.lsa, d.size}] = {d.count, insns};
            }
            std::printf("  code loads (ea lsa size count insns%%):\n");
            for (auto& [k, v] : loads)
                std::printf("    %08X %05X %5X %8llu %6.2f%%\n", std::get<0>(k), std::get<1>(k), std::get<2>(k),
                            (unsigned long long)v.first, 100.0 * v.second / std::max<u64>(total, 1));
        }
        // hottest blocks
        std::vector<const B*> hot;
        for (auto& b : blocks) hot.push_back(&b);
        std::sort(hot.begin(), hot.end(), [](auto* x, auto* y) { return x->insns > y->insns; });
        std::printf("  hottest blocks:\n");
        u64 cum = 0;
        for (size_t k = 0; k < hot.size(); k++) {
            cum += hot[k]->insns;
            if (k < 12) std::printf("    %05X-%05X %6.2f%% (%llu entries, %.1f insns each)\n", hot[k]->pc, hot[k]->end,
                                    100.0 * hot[k]->insns / std::max<u64>(total, 1), (unsigned long long)hot[k]->entries,
                                    double(hot[k]->insns) / std::max<u64>(hot[k]->entries, 1));
            if (k == 49 || k == 199 || k == 999) std::printf("    top %zu blocks: %.1f%%\n", k + 1, 100.0 * cum / std::max<u64>(total, 1));
        }
    }
}

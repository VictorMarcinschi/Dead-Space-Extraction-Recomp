// Survey of SPU code embedded in a PS3 PPU ELF (throwaway analysis tool).
//   spu_survey <elf> [addr size]...   (no ranges: scan all non-exec PT_LOAD data)
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using u8 = uint8_t; using u32 = uint32_t; using u64 = uint64_t;
static std::vector<u8> F;
static u32 be32(size_t o) { return u32(F[o]) << 24 | u32(F[o + 1]) << 16 | u32(F[o + 2]) << 8 | F[o + 3]; }
static u64 be64(size_t o) { return u64(be32(o)) << 32 | be32(o + 4); }

struct Op { const char* name; int bits; u32 code; char cls; };  // cls: m=mem, b=branch, c=channel, f=float, d=double, i=int, s=shuffle/quad, h=hint, x=misc
static const Op kOps[] = {
    // RRR (4)
    {"selb",4,0x8,'s'},{"shufb",4,0xB,'s'},{"mpya",4,0xC,'i'},{"fnms",4,0xD,'f'},{"fma",4,0xE,'f'},{"fms",4,0xF,'f'},
    // RI18 (7)
    {"ila",7,0x21,'i'},{"hbra",7,0x08,'h'},{"hbrr",7,0x09,'h'},
    // RI10 (8)
    {"mpyi",8,0x74,'i'},{"mpyui",8,0x75,'i'},{"ai",8,0x1C,'i'},{"ahi",8,0x1D,'i'},{"sfi",8,0x0C,'i'},{"sfhi",8,0x0D,'i'},
    {"ori",8,0x04,'i'},{"orhi",8,0x05,'i'},{"orbi",8,0x06,'i'},{"andi",8,0x14,'i'},{"andhi",8,0x15,'i'},{"andbi",8,0x16,'i'},
    {"xori",8,0x44,'i'},{"xorhi",8,0x45,'i'},{"xorbi",8,0x46,'i'},{"cgti",8,0x4C,'i'},{"cgthi",8,0x4D,'i'},{"cgtbi",8,0x4E,'i'},
    {"hgti",8,0x4F,'x'},{"clgti",8,0x5C,'i'},{"clgthi",8,0x5D,'i'},{"clgtbi",8,0x5E,'i'},{"hlgti",8,0x5F,'x'},{"ceqi",8,0x7C,'i'},
    {"ceqhi",8,0x7D,'i'},{"ceqbi",8,0x7E,'i'},{"heqi",8,0x7F,'x'},{"lqd",8,0x34,'m'},{"stqd",8,0x24,'m'},
    // RI16 (9)
    {"br",9,0x064,'b'},{"bra",9,0x060,'b'},{"brsl",9,0x066,'b'},{"brasl",9,0x062,'b'},{"brnz",9,0x042,'b'},{"brz",9,0x040,'b'},
    {"brhnz",9,0x046,'b'},{"brhz",9,0x044,'b'},{"il",9,0x081,'i'},{"ilh",9,0x083,'i'},{"ilhu",9,0x082,'i'},{"iohl",9,0x0C1,'i'},
    {"fsmbi",9,0x065,'s'},{"lqa",9,0x061,'m'},{"lqr",9,0x067,'m'},{"stqa",9,0x041,'m'},{"stqr",9,0x047,'m'},
    // RI8 (10)
    {"cflts",10,0x1D8,'f'},{"cfltu",10,0x1D9,'f'},{"csflt",10,0x1DA,'f'},{"cuflt",10,0x1DB,'f'},
    // RR (11)
    {"stop",11,0x000,'x'},{"lnop",11,0x001,'x'},{"sync",11,0x002,'x'},{"dsync",11,0x003,'x'},{"mfspr",11,0x00C,'x'},
    {"rdch",11,0x00D,'c'},{"rchcnt",11,0x00F,'c'},{"sf",11,0x040,'i'},{"or",11,0x041,'i'},{"bg",11,0x042,'i'},{"sfh",11,0x048,'i'},
    {"nor",11,0x049,'i'},{"absdb",11,0x053,'i'},{"rot",11,0x058,'i'},{"rotm",11,0x059,'i'},{"rotma",11,0x05A,'i'},{"shl",11,0x05B,'i'},
    {"roth",11,0x05C,'i'},{"rothm",11,0x05D,'i'},{"rotmah",11,0x05E,'i'},{"shlh",11,0x05F,'i'},{"roti",11,0x078,'i'},{"rotmi",11,0x079,'i'},
    {"rotmai",11,0x07A,'i'},{"shli",11,0x07B,'i'},{"rothi",11,0x07C,'i'},{"rothmi",11,0x07D,'i'},{"rotmahi",11,0x07E,'i'},{"shlhi",11,0x07F,'i'},
    {"a",11,0x0C0,'i'},{"and",11,0x0C1,'i'},{"cg",11,0x0C2,'i'},{"ah",11,0x0C8,'i'},{"nand",11,0x0C9,'i'},{"avgb",11,0x0D3,'i'},
    {"mtspr",11,0x10C,'x'},{"wrch",11,0x10D,'c'},{"biz",11,0x128,'b'},{"binz",11,0x129,'b'},{"bihz",11,0x12A,'b'},{"bihnz",11,0x12B,'b'},
    {"stopd",11,0x140,'x'},{"stqx",11,0x144,'m'},{"bi",11,0x1A8,'b'},{"bisl",11,0x1A9,'b'},{"iret",11,0x1AA,'b'},{"bisled",11,0x1AB,'b'},
    {"hbr",11,0x1AC,'h'},{"gb",11,0x1B0,'s'},{"gbh",11,0x1B1,'s'},{"gbb",11,0x1B2,'s'},{"fsm",11,0x1B4,'s'},{"fsmh",11,0x1B5,'s'},
    {"fsmb",11,0x1B6,'s'},{"frest",11,0x1B8,'f'},{"frsqest",11,0x1B9,'f'},{"lqx",11,0x1C4,'m'},{"rotqbybi",11,0x1CC,'s'},
    {"rotqmbybi",11,0x1CD,'s'},{"shlqbybi",11,0x1CF,'s'},{"cbx",11,0x1D4,'s'},{"chx",11,0x1D5,'s'},{"cwx",11,0x1D6,'s'},{"cdx",11,0x1D7,'s'},
    {"rotqbi",11,0x1D8,'s'},{"rotqmbi",11,0x1D9,'s'},{"shlqbi",11,0x1DB,'s'},{"rotqby",11,0x1DC,'s'},{"rotqmby",11,0x1DD,'s'},
    {"shlqby",11,0x1DF,'s'},{"orx",11,0x1F0,'s'},{"cbd",11,0x1F4,'s'},{"chd",11,0x1F5,'s'},{"cwd",11,0x1F6,'s'},{"cdd",11,0x1F7,'s'},
    {"rotqbii",11,0x1F8,'s'},{"rotqmbii",11,0x1F9,'s'},{"shlqbii",11,0x1FB,'s'},{"rotqbyi",11,0x1FC,'s'},{"rotqmbyi",11,0x1FD,'s'},
    {"shlqbyi",11,0x1FF,'s'},{"nop",11,0x201,'x'},{"cgt",11,0x240,'i'},{"xor",11,0x241,'i'},{"cgth",11,0x248,'i'},{"eqv",11,0x249,'i'},
    {"cgtb",11,0x250,'i'},{"sumb",11,0x253,'i'},{"hgt",11,0x258,'x'},{"clz",11,0x2A5,'i'},{"xswd",11,0x2A6,'i'},{"xshw",11,0x2AE,'i'},
    {"cntb",11,0x2B4,'i'},{"xsbh",11,0x2B6,'i'},{"clgt",11,0x2C0,'i'},{"andc",11,0x2C1,'i'},{"fcgt",11,0x2C2,'f'},{"dfcgt",11,0x2C3,'d'},
    {"fa",11,0x2C4,'f'},{"fs",11,0x2C5,'f'},{"fm",11,0x2C6,'f'},{"clgth",11,0x2C8,'i'},{"orc",11,0x2C9,'i'},{"fcmgt",11,0x2CA,'f'},
    {"dfcmgt",11,0x2CB,'d'},{"dfa",11,0x2CC,'d'},{"dfs",11,0x2CD,'d'},{"dfm",11,0x2CE,'d'},{"clgtb",11,0x2D0,'i'},{"hlgt",11,0x2D8,'x'},
    {"dfma",11,0x35C,'d'},{"dfms",11,0x35D,'d'},{"dfnms",11,0x35E,'d'},{"dfnma",11,0x35F,'d'},{"ceq",11,0x3C0,'i'},{"mpyhhu",11,0x3CE,'i'},
    {"addx",11,0x340,'i'},{"sfx",11,0x341,'i'},{"cgx",11,0x342,'i'},{"bgx",11,0x343,'i'},{"mpyhha",11,0x346,'i'},{"mpyhhau",11,0x34E,'i'},
    {"fscrrd",11,0x398,'f'},{"fesd",11,0x3B8,'d'},{"frds",11,0x3B9,'d'},{"fscrwr",11,0x3BA,'f'},{"dftsv",11,0x3BF,'d'},{"fceq",11,0x3C2,'f'},
    {"dfceq",11,0x3C3,'d'},{"mpy",11,0x3C4,'i'},{"mpyh",11,0x3C5,'i'},{"mpyhh",11,0x3C6,'i'},{"mpys",11,0x3C7,'i'},{"ceqh",11,0x3C8,'i'},
    {"fcmeq",11,0x3CA,'f'},{"dfcmeq",11,0x3CB,'d'},{"mpyu",11,0x3CC,'i'},{"ceqb",11,0x3D0,'i'},{"fi",11,0x3D4,'f'},{"heq",11,0x3D8,'x'},
};

static const Op* decode(u32 w) {
    for (int bits : {4, 7, 8, 9, 10, 11})
        for (const Op& o : kOps)
            if (o.bits == bits && (w >> (32 - bits)) == o.code) return &o;
    return nullptr;
}

struct Seg { u64 off, va, fsz; };

int main(int argc, char** argv) {
    std::ifstream in(argv[1], std::ios::binary);
    F.assign(std::istreambuf_iterator<char>(in), {});
    std::vector<Seg> segs;
    u64 phoff = be64(32); int phnum = (F[56] << 8) | F[57];
    for (int i = 0; i < phnum; i++) {
        size_t p = phoff + 56 * i;
        u32 type = be32(p), flags = be32(p + 4);
        if (type == 1 && !(flags & 1) && be64(p + 32)) segs.push_back({be64(p + 8), be64(p + 16), be64(p + 32)});
    }
    std::map<std::string, u64> ops_total; std::map<char, u64> cls_total; std::map<u32, u64> ch_rd, ch_wr, ch_cnt;
    u64 modules = 0, words_total = 0, invalid_total = 0;
    for (auto& s : segs) {
        // marker positions
        std::vector<u64> marks;
        for (u64 o = 0; o + 4 <= s.fsz; o += 4) { u32 w = be32(s.off + o); if (w == 0x35000000 || w == 0x24004080) marks.push_back(o); }
        size_t i = 0;
        u64 covered = 0;
        while (i < marks.size()) {
            u64 a = marks[i], b = a; size_t n = 0;
            while (i < marks.size() && marks[i] - b <= 0x1000) { b = marks[i]; i++; n++; }
            if (n < 4 || b < covered) continue;
            // extend to the surrounding run of valid, non-zero words
            u64 lo = a & ~15ull, hi = (b + 16) & ~15ull;
            auto valid = [&](u64 o) { u32 w = be32(s.off + o); return w != 0 && decode(w) != nullptr; };
            while (lo >= 16 && lo - 16 >= covered && valid(lo - 16) && valid(lo - 12)) lo -= 16;
            while (hi + 16 <= s.fsz && (valid(hi) || be32(s.off + hi) == 0) && !(be32(s.off + hi) == 0 && be32(s.off + hi + 4) == 0 && be32(s.off + hi + 8) == 0 && be32(s.off + hi + 12) == 0)) hi += 16;
            covered = hi;
            u64 invalid = 0, words = (hi - lo) / 4, rets = 0, stops = 0;
            std::map<char, u64> cls;
            for (u64 o = lo; o < hi; o += 4) {
                u32 w = be32(s.off + o);
                const Op* op = decode(w);
                if (!op) { invalid++; continue; }
                cls[op->cls]++; cls_total[op->cls]++; ops_total[op->name]++;
                u32 ch = (w >> 7) & 0x7F;
                if (!strcmp(op->name, "rdch")) ch_rd[ch]++;
                if (!strcmp(op->name, "wrch")) ch_wr[ch]++;
                if (!strcmp(op->name, "rchcnt")) ch_cnt[ch]++;
                if (w == 0x35000000) rets++;
                if (!strcmp(op->name, "stop")) stops++;
            }
            words_total += words; invalid_total += invalid; modules++;
            std::printf("  %08llX..%08llX  0x%05llX bytes  %3llu returns  stop %llu  mem %llu%% float %llu%% dbl %llu  chan %llu  invalid %llu\n",
                        (unsigned long long)(s.va + lo), (unsigned long long)(s.va + hi), (unsigned long long)(hi - lo),
                        (unsigned long long)rets, (unsigned long long)stops, (unsigned long long)(100 * cls['m'] / std::max<u64>(1, words)),
                        (unsigned long long)(100 * cls['f'] / std::max<u64>(1, words)), (unsigned long long)cls['d'],
                        (unsigned long long)cls['c'], (unsigned long long)invalid);
        }
    }
    std::printf("\n%llu code regions, %llu words (%.1f KB), %llu undecodable\n", (unsigned long long)modules,
                (unsigned long long)words_total, words_total * 4 / 1024.0, (unsigned long long)invalid_total);
    std::printf("classes:"); for (auto& [c, n] : cls_total) std::printf(" %c=%llu", c, (unsigned long long)n); std::printf("\n");
    auto chs = [](const char* t, std::map<u32, u64>& m) { std::printf("%s:", t); for (auto& [c, n] : m) std::printf(" ch%u=%llu", c, (unsigned long long)n); std::printf("\n"); };
    chs("rdch", ch_rd); chs("wrch", ch_wr); chs("rchcnt", ch_cnt);
    std::vector<std::pair<u64, std::string>> top;
    for (auto& [n, c] : ops_total) top.push_back({c, n});
    std::sort(top.rbegin(), top.rend());
    std::printf("distinct opcodes used: %zu\ntop:", top.size());
    for (size_t k = 0; k < top.size() && k < 40; k++) std::printf(" %s=%llu", top[k].second.c_str(), (unsigned long long)top[k].first);
    std::printf("\nall used:"); for (auto& [n, c] : ops_total) std::printf(" %s", n.c_str()); std::printf("\n");
}

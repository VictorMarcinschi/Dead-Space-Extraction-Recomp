// Minimal SPU disassembler for survey work: prints immediates of loads,
// branches and channel ops for a raw SPU blob mapped at an LS base address.
//   spu_dis <elf> <vaddr> <size> <ls_base>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>
using u8 = uint8_t; using u32 = uint32_t; using s32 = int32_t; using u64 = uint64_t;
static std::vector<u8> F;
static u32 be32(size_t o) { return u32(F[o]) << 24 | u32(F[o + 1]) << 16 | u32(F[o + 2]) << 8 | F[o + 3]; }
static u64 be64(size_t o) { return u64(be32(o)) << 32 | be32(o + 4); }
static s32 sx(u32 v, int bits) { return s32(v << (32 - bits)) >> (32 - bits); }

int main(int argc, char** argv) {
    std::ifstream in(argv[1], std::ios::binary);
    F.assign(std::istreambuf_iterator<char>(in), {});
    u32 va = strtoul(argv[2], 0, 16), size = strtoul(argv[3], 0, 16), ls = strtoul(argv[4], 0, 16);
    size_t fo = 0;
    u64 phoff = be64(32);
    for (int i = 0; i < ((F[56] << 8) | F[57]); i++) {
        size_t p = phoff + 56 * i;
        u64 sva = be64(p + 16), sfs = be64(p + 32);
        if (be32(p) == 1 && va >= sva && va < sva + sfs) fo = size_t(be64(p + 8) + (va - sva));
    }
    for (u32 o = 0; o < size; o += 4) {
        u32 w = be32(fo + o), pc = ls + o;
        u32 rt = w & 0x7F, ra = (w >> 7) & 0x7F, rb = (w >> 14) & 0x7F;
        u32 op9 = w >> 23, op8 = w >> 24, op11 = w >> 21, op7 = w >> 25;
        char buf[96] = "";
        if (op7 == 0x21) std::snprintf(buf, sizeof buf, "ila   $%u, 0x%05X", rt, (w >> 7) & 0x3FFFF);
        else if (op9 == 0x081) std::snprintf(buf, sizeof buf, "il    $%u, %d", rt, sx((w >> 7) & 0xFFFF, 16));
        else if (op9 == 0x082) std::snprintf(buf, sizeof buf, "ilhu  $%u, 0x%04X", rt, (w >> 7) & 0xFFFF);
        else if (op9 == 0x0C1) std::snprintf(buf, sizeof buf, "iohl  $%u, 0x%04X", rt, (w >> 7) & 0xFFFF);
        else if (op9 == 0x066) std::snprintf(buf, sizeof buf, "brsl  $%u, %05X", rt, (pc + (sx((w >> 7) & 0xFFFF, 16) << 2)) & 0x3FFFF);
        else if (op9 == 0x062) std::snprintf(buf, sizeof buf, "brasl $%u, %05X", rt, (u32(sx((w >> 7) & 0xFFFF, 16)) << 2) & 0x3FFFF);
        else if (op9 == 0x064) std::snprintf(buf, sizeof buf, "br    %05X", (pc + (sx((w >> 7) & 0xFFFF, 16) << 2)) & 0x3FFFF);
        else if (op9 == 0x060) std::snprintf(buf, sizeof buf, "bra   %05X", (u32(sx((w >> 7) & 0xFFFF, 16)) << 2) & 0x3FFFF);
        else if (op9 == 0x061) std::snprintf(buf, sizeof buf, "lqa   $%u, %05X", rt, (u32(sx((w >> 7) & 0xFFFF, 16)) << 2) & 0x3FFFF);
        else if (op9 == 0x041) std::snprintf(buf, sizeof buf, "stqa  $%u, %05X", rt, (u32(sx((w >> 7) & 0xFFFF, 16)) << 2) & 0x3FFFF);
        else if (op11 == 0x00D) std::snprintf(buf, sizeof buf, "rdch  $%u, ch%u", rt, ra);
        else if (op11 == 0x10D) std::snprintf(buf, sizeof buf, "wrch  ch%u, $%u", ra, rt);
        else if (op11 == 0x1A8) std::snprintf(buf, sizeof buf, "bi    $%u", ra);
        else if (op11 == 0x1A9) std::snprintf(buf, sizeof buf, "bisl  $%u, $%u", rt, ra);
        else if (op11 == 0x000) std::snprintf(buf, sizeof buf, "stop  0x%04X", w & 0x3FFF);
        if (buf[0]) std::printf("%05X: %08X  %s\n", pc, w, buf);
    }
}

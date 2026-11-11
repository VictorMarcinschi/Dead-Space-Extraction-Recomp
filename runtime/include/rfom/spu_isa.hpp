// Cell SPU instruction set: encodings and decoding (shared by the
// interpreter, the disassembler and the SPU recompiler).
//
// Instruction words are big-endian, bit 0 = most significant. Forms:
//   RR   : op11 | rb7 | ra7 | rt7
//   RRR  : op4  | rt7 | rb7 | ra7 | rc7      (note: rt is the high field)
//   RI7  : op11 | i7  | ra7 | rt7
//   RI8  : op10 | i8  | ra7 | rt7
//   RI10 : op8  | i10 | ra7 | rt7
//   RI16 : op9  | i16 | rt7
//   RI18 : op7  | i18 | rt7
#pragma once
#include "types.hpp"
#include <array>

namespace rfom::spu {

enum class Form : u8 { RR, RRR, RI7, RI8, RI10, RI16, RI18 };

// X(name, form, opcode width in bits, opcode value)
#define RFOM_SPU_OPS(X) \
    X(stop, RR, 11, 0x000) X(lnop, RR, 11, 0x001) X(sync, RR, 11, 0x002) X(dsync, RR, 11, 0x003) \
    X(mfspr, RR, 11, 0x00C) X(rdch, RR, 11, 0x00D) X(rchcnt, RR, 11, 0x00F) X(sf, RR, 11, 0x040) \
    X(or_, RR, 11, 0x041) X(bg, RR, 11, 0x042) X(sfh, RR, 11, 0x048) X(nor, RR, 11, 0x049) \
    X(absdb, RR, 11, 0x053) X(rot, RR, 11, 0x058) X(rotm, RR, 11, 0x059) X(rotma, RR, 11, 0x05A) \
    X(shl, RR, 11, 0x05B) X(roth, RR, 11, 0x05C) X(rothm, RR, 11, 0x05D) X(rotmah, RR, 11, 0x05E) \
    X(shlh, RR, 11, 0x05F) X(roti, RI7, 11, 0x078) X(rotmi, RI7, 11, 0x079) X(rotmai, RI7, 11, 0x07A) \
    X(shli, RI7, 11, 0x07B) X(rothi, RI7, 11, 0x07C) X(rothmi, RI7, 11, 0x07D) X(rotmahi, RI7, 11, 0x07E) \
    X(shlhi, RI7, 11, 0x07F) X(a, RR, 11, 0x0C0) X(and_, RR, 11, 0x0C1) X(cg, RR, 11, 0x0C2) \
    X(ah, RR, 11, 0x0C8) X(nand, RR, 11, 0x0C9) X(avgb, RR, 11, 0x0D3) X(mtspr, RR, 11, 0x10C) \
    X(wrch, RR, 11, 0x10D) X(biz, RR, 11, 0x128) X(binz, RR, 11, 0x129) X(bihz, RR, 11, 0x12A) \
    X(bihnz, RR, 11, 0x12B) X(stopd, RR, 11, 0x140) X(stqx, RR, 11, 0x144) X(bi, RR, 11, 0x1A8) \
    X(bisl, RR, 11, 0x1A9) X(iret, RR, 11, 0x1AA) X(bisled, RR, 11, 0x1AB) X(hbr, RR, 11, 0x1AC) \
    X(gb, RR, 11, 0x1B0) X(gbh, RR, 11, 0x1B1) X(gbb, RR, 11, 0x1B2) X(fsm, RR, 11, 0x1B4) \
    X(fsmh, RR, 11, 0x1B5) X(fsmb, RR, 11, 0x1B6) X(frest, RR, 11, 0x1B8) X(frsqest, RR, 11, 0x1B9) \
    X(lqx, RR, 11, 0x1C4) X(rotqbybi, RR, 11, 0x1CC) X(rotqmbybi, RR, 11, 0x1CD) X(shlqbybi, RR, 11, 0x1CF) \
    X(cbx, RR, 11, 0x1D4) X(chx, RR, 11, 0x1D5) X(cwx, RR, 11, 0x1D6) X(cdx, RR, 11, 0x1D7) \
    X(rotqbi, RR, 11, 0x1D8) X(rotqmbi, RR, 11, 0x1D9) X(shlqbi, RR, 11, 0x1DB) X(rotqby, RR, 11, 0x1DC) \
    X(rotqmby, RR, 11, 0x1DD) X(shlqby, RR, 11, 0x1DF) X(orx, RR, 11, 0x1F0) X(cbd, RI7, 11, 0x1F4) \
    X(chd, RI7, 11, 0x1F5) X(cwd, RI7, 11, 0x1F6) X(cdd, RI7, 11, 0x1F7) X(rotqbii, RI7, 11, 0x1F8) \
    X(rotqmbii, RI7, 11, 0x1F9) X(shlqbii, RI7, 11, 0x1FB) X(rotqbyi, RI7, 11, 0x1FC) X(rotqmbyi, RI7, 11, 0x1FD) \
    X(shlqbyi, RI7, 11, 0x1FF) X(nop, RR, 11, 0x201) X(cgt, RR, 11, 0x240) X(xor_, RR, 11, 0x241) \
    X(cgth, RR, 11, 0x248) X(eqv, RR, 11, 0x249) X(cgtb, RR, 11, 0x250) X(sumb, RR, 11, 0x253) \
    X(hgt, RR, 11, 0x258) X(clz, RR, 11, 0x2A5) X(xswd, RR, 11, 0x2A6) X(xshw, RR, 11, 0x2AE) \
    X(cntb, RR, 11, 0x2B4) X(xsbh, RR, 11, 0x2B6) X(clgt, RR, 11, 0x2C0) X(andc, RR, 11, 0x2C1) \
    X(fcgt, RR, 11, 0x2C2) X(dfcgt, RR, 11, 0x2C3) X(fa, RR, 11, 0x2C4) X(fs, RR, 11, 0x2C5) \
    X(fm, RR, 11, 0x2C6) X(clgth, RR, 11, 0x2C8) X(orc, RR, 11, 0x2C9) X(fcmgt, RR, 11, 0x2CA) \
    X(dfcmgt, RR, 11, 0x2CB) X(dfa, RR, 11, 0x2CC) X(dfs, RR, 11, 0x2CD) X(dfm, RR, 11, 0x2CE) \
    X(clgtb, RR, 11, 0x2D0) X(hlgt, RR, 11, 0x2D8) X(dfma, RR, 11, 0x35C) X(dfms, RR, 11, 0x35D) \
    X(dfnms, RR, 11, 0x35E) X(dfnma, RR, 11, 0x35F) X(ceq, RR, 11, 0x3C0) X(mpyhhu, RR, 11, 0x3CE) \
    X(addx, RR, 11, 0x340) X(sfx, RR, 11, 0x341) X(cgx, RR, 11, 0x342) X(bgx, RR, 11, 0x343) \
    X(mpyhha, RR, 11, 0x346) X(mpyhhau, RR, 11, 0x34E) X(fscrrd, RR, 11, 0x398) X(fesd, RR, 11, 0x3B8) \
    X(frds, RR, 11, 0x3B9) X(fscrwr, RR, 11, 0x3BA) X(dftsv, RI7, 11, 0x3BF) X(fceq, RR, 11, 0x3C2) \
    X(dfceq, RR, 11, 0x3C3) X(mpy, RR, 11, 0x3C4) X(mpyh, RR, 11, 0x3C5) X(mpyhh, RR, 11, 0x3C6) \
    X(mpys, RR, 11, 0x3C7) X(ceqh, RR, 11, 0x3C8) X(fcmeq, RR, 11, 0x3CA) X(dfcmeq, RR, 11, 0x3CB) \
    X(mpyu, RR, 11, 0x3CC) X(ceqb, RR, 11, 0x3D0) X(fi, RR, 11, 0x3D4) X(heq, RR, 11, 0x3D8) \
    X(cflts, RI8, 10, 0x1D8) X(cfltu, RI8, 10, 0x1D9) X(csflt, RI8, 10, 0x1DA) X(cuflt, RI8, 10, 0x1DB) \
    X(brz, RI16, 9, 0x040) X(stqa, RI16, 9, 0x041) X(brnz, RI16, 9, 0x042) X(brhz, RI16, 9, 0x044) \
    X(brhnz, RI16, 9, 0x046) X(stqr, RI16, 9, 0x047) X(bra, RI16, 9, 0x060) X(lqa, RI16, 9, 0x061) \
    X(brasl, RI16, 9, 0x062) X(br, RI16, 9, 0x064) X(fsmbi, RI16, 9, 0x065) X(brsl, RI16, 9, 0x066) \
    X(lqr, RI16, 9, 0x067) X(il, RI16, 9, 0x081) X(ilhu, RI16, 9, 0x082) X(ilh, RI16, 9, 0x083) \
    X(iohl, RI16, 9, 0x0C1) \
    X(ori, RI10, 8, 0x04) X(orhi, RI10, 8, 0x05) X(orbi, RI10, 8, 0x06) X(sfi, RI10, 8, 0x0C) \
    X(sfhi, RI10, 8, 0x0D) X(andi, RI10, 8, 0x14) X(andhi, RI10, 8, 0x15) X(andbi, RI10, 8, 0x16) \
    X(ai, RI10, 8, 0x1C) X(ahi, RI10, 8, 0x1D) X(stqd, RI10, 8, 0x24) X(lqd, RI10, 8, 0x34) \
    X(xori, RI10, 8, 0x44) X(xorhi, RI10, 8, 0x45) X(xorbi, RI10, 8, 0x46) X(cgti, RI10, 8, 0x4C) \
    X(cgthi, RI10, 8, 0x4D) X(cgtbi, RI10, 8, 0x4E) X(hgti, RI10, 8, 0x4F) X(clgti, RI10, 8, 0x5C) \
    X(clgthi, RI10, 8, 0x5D) X(clgtbi, RI10, 8, 0x5E) X(hlgti, RI10, 8, 0x5F) X(mpyi, RI10, 8, 0x74) \
    X(mpyui, RI10, 8, 0x75) X(ceqi, RI10, 8, 0x7C) X(ceqhi, RI10, 8, 0x7D) X(ceqbi, RI10, 8, 0x7E) \
    X(heqi, RI10, 8, 0x7F) \
    X(hbra, RI18, 7, 0x08) X(hbrr, RI18, 7, 0x09) X(ila, RI18, 7, 0x21) \
    X(selb, RRR, 4, 0x8) X(shufb, RRR, 4, 0xB) X(mpya, RRR, 4, 0xC) X(fnms, RRR, 4, 0xD) \
    X(fma, RRR, 4, 0xE) X(fms, RRR, 4, 0xF)

enum class Op : u16 {
#define RFOM_SPU_ENUM(n, f, b, c) n,
    RFOM_SPU_OPS(RFOM_SPU_ENUM)
#undef RFOM_SPU_ENUM
    invalid,
    count
};

struct OpInfo {
    const char* name;
    Form form;
    u8 bits;
    u16 code;
};

inline constexpr OpInfo kOpInfo[] = {
#define RFOM_SPU_INFO(n, f, b, c) {#n, Form::f, b, c},
    RFOM_SPU_OPS(RFOM_SPU_INFO)
#undef RFOM_SPU_INFO
    {"(invalid)", Form::RR, 0, 0},
};

// Decode table indexed by the top 11 bits; the longest matching opcode wins.
inline const std::array<Op, 2048>& decode_table() {
    static const std::array<Op, 2048> table = [] {
        std::array<Op, 2048> t;
        std::array<u8, 2048> width{};
        t.fill(Op::invalid);
        for (u32 k = 0; k < u32(Op::invalid); k++) {
            const OpInfo& o = kOpInfo[k];
            u32 shift = 11 - o.bits;
            u32 first = u32(o.code) << shift, n = 1u << shift;
            for (u32 i = first; i < first + n; i++)
                if (o.bits > width[i]) { t[i] = Op(k); width[i] = o.bits; }
        }
        return t;
    }();
    return table;
}

inline Op decode(u32 insn) { return decode_table()[insn >> 21]; }
inline const char* op_name(Op op) {
    const char* n = kOpInfo[u32(op)].name;
    return n;
}

// Field extraction (bit 0 = MSB as in the ISA document).
inline u32 rt(u32 i) { return i & 0x7F; }
inline u32 ra(u32 i) { return (i >> 7) & 0x7F; }
inline u32 rb(u32 i) { return (i >> 14) & 0x7F; }
inline u32 rrr_rt(u32 i) { return (i >> 21) & 0x7F; }  // RRR target
inline u32 rrr_rc(u32 i) { return i & 0x7F; }          // RRR fourth operand
inline s32 i7(u32 i) { return s32((i >> 14) & 0x7F) << 25 >> 25; }
inline u32 u7(u32 i) { return (i >> 14) & 0x7F; }
inline u32 i8(u32 i) { return (i >> 14) & 0xFF; }
inline s32 i10(u32 i) { return s32((i >> 14) & 0x3FF) << 22 >> 22; }
inline s32 i16(u32 i) { return s32((i >> 7) & 0xFFFF) << 16 >> 16; }
inline u32 u16f(u32 i) { return (i >> 7) & 0xFFFF; }
inline u32 i18(u32 i) { return (i >> 7) & 0x3FFFF; }

} // namespace rfom::spu

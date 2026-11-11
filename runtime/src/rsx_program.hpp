// NV40 (RSX) vertex and fragment programs: decoding into a small IR shared by the CPU
// reference interpreter (rsx_program_interp.cpp) and the HLSL generator (rsx_hlsl.cpp).
//
// Vertex programs: 4 words per instruction as uploaded with TRANSFORM_PROGRAM (544 slots);
// a program starts at TRANSFORM_PROGRAM_START and ends at the instruction with the end bit.
// Each instruction has a vector and a scalar operation that run in parallel.
// Fragment programs: 16-byte instructions in memory with the 16-bit halves of every
// (big-endian) word swapped; an instruction with a constant source is followed by the
// 16-byte constant (same word order). Field layouts follow the public RPCS3 decoders.
#pragma once
#include <rfom/runtime.hpp>
#include <string>
#include <vector>

namespace rfom::rsx {

enum class RegFile : u8 { None, Temp, Input, Const };

struct Operand {
    RegFile file = RegFile::None;
    u16 index = 0;
    u8 swizzle[4] = {0, 1, 2, 3};  // 0 = x .. 3 = w
    bool neg = false, abs = false;
    bool half = false;              // fragment programs: fp16 register H<index>
    // Fragment programs: source precision modifier (0 none, 1 fp16, 2 fixed12 [-2,2],
    // 3 fixed9 [-1,1], 4 saturate [0,1]; 5 is emitted by the compiler and has no visible effect).
    u8 prec_mod = 0;
};

// Condition codes (both program types): bit 0 = less, bit 1 = equal, bit 2 = greater.
enum : u8 { kCondFalse = 0, kCondLT = 1, kCondEQ = 2, kCondGT = 4, kCondTrue = 7 };

// --- vertex programs -------------------------------------------------------------------
namespace vp {
enum Vec : u8 {
    NOP, MOV, MUL, ADD, MAD, DP3, DPH, DP4, DST, MIN, MAX, SLT, SGE, ARL, FRC, FLR, SEQ, SFL, SGT, SLE, SNE, STR, SSG,
    TXL = 25,
};
enum Sca : u8 {
    SNOP, SMOV, RCP, RCC, RSQ, EXP, LOG, LIT, BRA, BRI, CAL, CLI, RET, LG2, EX2, SIN, COS, BRB, CLB, PSH, POP,
};
} // namespace vp

struct VpInsn {
    u32 d[4];
    u8 vec_op = 0, sca_op = 0;
    Operand src[3];          // vector ops read src0/src1/src2 (ADD: src0 + src2); scalar ops read src2.x
    u16 const_index = 0;     // + a[addr_reg].<addr_swz> when const_indexed
    bool const_indexed = false, input_indexed = false;
    u8 addr_reg = 0, addr_swz = 0;
    u8 vec_tmp = 0x3F, sca_tmp = 0x3F;  // temp destinations (0x3F = none); ARL writes a<vec_tmp>
    u8 out = 0x1F;                       // output register (0x1F = none)
    bool vec_result = false;             // the vector result goes to `out` (else the scalar one)
    u8 vec_mask = 0, sca_mask = 0;       // bit 0 = x .. bit 3 = w
    bool saturate = false;
    bool cond_test = false;              // writes only where cc<cond_reg>.<cond_swz> passes `cond`
    u8 cond = kCondTrue, cond_reg = 0, cond_swz[4] = {0, 1, 2, 3};
    bool cond_update = false;            // the vector result also sets cc<cond_reg>
    u8 tex_num = 0;
    u16 target = 0;                      // branch / call target (absolute slot)
    u8 branch_bit = 0;                   // BRB: TRANSFORM_BRANCH_BITS bit
    bool branch_if_true = false;
    bool end = false;
};

struct VertexProgram {
    u32 start = 0;                 // slot of insns[0]
    std::vector<VpInsn> insns;
    bool has_branches = false;
    std::string error;             // unsupported encodings (empty = ok)
};

// `words` = the program's instructions (4 words each, upload order) beginning at slot `start`.
VertexProgram decode_vp(const u32* words, size_t insn_count, u32 start);
std::string disassemble(const VertexProgram& p);

// --- fragment programs -----------------------------------------------------------------
namespace fp {
enum Op : u8 {
    NOP, MOV, MUL, ADD, MAD, DP3, DP4, DST, MIN, MAX, SLT, SGE, SLE, SGT, SNE, SEQ, FRC, FLR, KIL, PK4, UP4, DDX, DDY, TEX,
    TXP, TXD, RCP, RSQ, EX2, LG2, LIT, LRP, STR, SFL, COS, SIN, PK2, UP2, POW, PKB, UPB, PK16, UP16, BEM, PKG, UPG, DP2A,
    TXL, TXB = 0x31, TEXBEM = 0x33, TXPBEM, BEMLUM, REFL, TIMESWTEX, DP2, NRM, DIV, DIVSQ, LIF, FENCT, FENCB,
    // with the branch flag (SRC1 bit 31)
    BRK = 0x40, CAL, IFE, LOOP, REP, RET,
};
// Input attributes (OPDEST src_attr_reg_num)
enum Attr : u8 { WPOS, COL0, COL1, FOGC, TEX0, TEX9 = TEX0 + 9, SSA };
} // namespace fp

struct FpInsn {
    u32 w[4];                       // halves swapped back
    u8 op = 0;
    Operand src[3];
    u8 dst = 0;
    bool dst_half = false, no_dest = false;
    u8 mask = 0;                    // bit 0 = x .. bit 3 = w
    bool saturate = false;
    u8 prec = 0;                    // 0 fp32, 1 fp16, 2 fixed12 [-2,2], 3 fixed9 [-1,1]
    u8 scale = 0;                   // result scale: 0 none, 1 x2, 2 x4, 3 x8, 5 /2, 6 /4, 7 /8
    bool set_cond = false;          // the result also sets cc<cond_mod_reg>
    u8 cond_mod_reg = 0;
    u8 cond = kCondTrue, cond_reg = 0, cond_swz[4] = {0, 1, 2, 3};
    u8 tex_num = 0;
    bool bx2 = false;               // texture result expanded: x * 2 - 1
    bool persp = false;
    u32 constant[4] = {};           // inline constant (when a source has RegFile::Const)
    u32 const_slot = 0;             // index of this constant in the program (0, 1, ...)
    bool end = false;
    u32 offset = 0;                 // byte offset of the instruction in the program
    // IFE (if / else): the condition fields as for conditional execution; the else and end
    // addresses (bytes from the program start; else == end: no else part)
    u32 else_off = 0, end_off = 0;
};

struct FragmentProgram {
    std::vector<FpInsn> insns;
    u32 constants = 0;              // inline constants used
    u32 size = 0;                   // bytes, including constants
    bool uses_half = false, uses_full = false;
    // H<2k>/H<2k+1> share storage with R<k>. Programs normally keep the views apart; reads of
    // a value written through the other view need byte-exact aliasing (count of such reads).
    u32 alias_reads = 0;
    std::string error;
};

// --- reference interpreter (rsx_program_interp.cpp) --------------------------------------
// The CPU definition of what a program computes; the HLSL generator implements the same
// semantics and the differential test (rfom-shader-test) compares the two.
constexpr u32 kVpConstants = 468;

struct VpRun {
    float in[16][4] = {};
    const float (*constants)[4] = nullptr;  // kVpConstants; indexed reads outside read 0
    u32 branch_bits = 0;                    // TRANSFORM_BRANCH_BITS
    float out[16][4] = {};
    u32 outputs_written = 0;                // bit k = o[k]
    bool nonfinite = false;                 // some result was NaN (GPUs differ in such corners)
};
std::string run_vp(const VertexProgram& p, VpRun& r);  // empty = ok

// Texture fetch: coordinates after the projective divide (TXP), lod/bias (TXL/TXB) or 0.
using TexSampleFn = void (*)(u32 unit, const float coord[4], float lod, float out[4]);

struct FpRun {
    float attr[16][4] = {};                 // fp::Attr order
    TexSampleFn sample = nullptr;
    bool alias = false;                     // byte-exact R/H aliasing (needed when alias_reads > 0)
    bool killed = false;
    bool nonfinite = false;                 // some result was NaN
    u64 full_written = 0, half_written = 0; // bit k = R<k> / H<k> was a destination
    float full[64][4] = {}, half[64][4] = {};  // final register views
};
std::string run_fp(const FragmentProgram& p, FpRun& r);

float to_half_precision(float x);           // round to the nearest fp16 value

// Lanes of source `src` an instruction uses (bit c = lane c of the swizzled operand, which
// reads register component swizzle[c]).
u8 fp_lanes_read(const FpInsn& in, int src);

// `code` = the program as it is in guest memory (big-endian, halves swapped).
FragmentProgram decode_fp(const u8* code, size_t size);
u32 fp_sources(u8 op);  // sources an opcode reads (bit k = src k)
std::string disassemble(const FragmentProgram& p);

} // namespace rfom::rsx

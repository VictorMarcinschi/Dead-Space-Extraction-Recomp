// NV40 program -> HLSL (see rsx_hlsl.hpp). Every expression mirrors the reference
// interpreter in rsx_program_interp.cpp; change both together.
#include "rsx_hlsl.hpp"
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <vector>

namespace rfom::rsx {

namespace {

const char kXyzw[] = "xyzw";

std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

std::string swz(const u8* s) {
    std::string r = ".";
    for (int k = 0; k < 4; k++) r += kXyzw[s[k]];
    return r;
}

std::string modifiers(std::string e, const Operand& o) {
    if (o.abs) e = "abs(" + e + ")";
    if (o.neg) e = "(-" + e + ")";
    return e;
}

// Condition `cond` on the value `x` (false for NaN, like the interpreter).
std::string cond_expr(const std::string& x, u8 cond) {
    switch (cond & 7) {
    case kCondFalse: return "(false)";
    case kCondLT: return "(" + x + " < 0.0)";
    case kCondEQ: return "(" + x + " == 0.0)";
    case kCondLT | kCondEQ: return "(" + x + " <= 0.0)";
    case kCondGT: return "(" + x + " > 0.0)";
    case kCondLT | kCondGT: return "(" + x + " < 0.0 || " + x + " > 0.0)";
    case kCondEQ | kCondGT: return "(" + x + " >= 0.0)";
    default: return "(true)";
    }
}

// Masked write of `val` (a float4 expression variable) into `dst`, component-wise when conditional.
void write_masked(std::string& out, const std::string& dst, const std::string& val, u8 mask, const std::string* conds) {
    if (!mask) return;
    if (!conds) {
        std::string m;
        for (int k = 0; k < 4; k++)
            if (mask >> k & 1) m += kXyzw[k];
        out += "    " + dst + "." + m + " = " + val + "." + m + ";\n";
        return;
    }
    for (int k = 0; k < 4; k++)
        if (mask >> k & 1) out += fmt("    if %s %s.%c = %s.%c;\n", conds[k].c_str(), dst.c_str(), kXyzw[k], val.c_str(), kXyzw[k]);
}

// fp16 rounding, round-to-nearest-even like the interpreter (f32tof16's rounding is not
// specified tightly enough: on the test GPU it rounds toward zero). Overflow clamps to +-65504
// (2026-11-02): R3's dropship gun light (a screen-rectangle light, capture 45740/45741) squares a
// sky pixel's distance in a half register; as infinity, DIVSQ made inf * rsqrt(inf) = NaN, the
// additive light buffer carried NaN over the light's whole rectangle and the dust sheet drawn over
// it came out as an opaque rectangle. Clamped, the distance stays large and the light falls to 0,
// as on the PS3. RFOM_FP16_INF=1: overflow to infinity as before.
const char* kHelpersClamp =
    "float rsx_half(float x)\n{\n"
    "    uint u = asuint(x);\n    float a = abs(x);\n"
    "    if (a != a) return x;\n"
    "    if (a >= 65504.0) return asfloat((u & 0x80000000u) | 0x477FE000u);\n"
    "    if (a < 6.103515625e-05) return round(x * 16777216.0) / 16777216.0;\n"
    "    return asfloat((u + 0x0FFFu + ((u >> 13) & 1u)) & 0xFFFFE000u);\n}\n"
    "float4 rsx_half4(float4 x) { return float4(rsx_half(x.x), rsx_half(x.y), rsx_half(x.z), rsx_half(x.w)); }\n"
    "uint rsx_f16_bits(float x) { return f32tof16(rsx_half(x)); }\n";
const char* kHelpersInf =
    "float rsx_half(float x)\n{\n"
    "    uint u = asuint(x);\n    float a = abs(x);\n"
    "    if (a != a) return x;\n"
    "    if (a >= 65520.0) return asfloat((u & 0x80000000u) | 0x7F800000u);\n"
    "    if (a < 6.103515625e-05) return round(x * 16777216.0) / 16777216.0;\n"
    "    return asfloat((u + 0x0FFFu + ((u >> 13) & 1u)) & 0xFFFFE000u);\n}\n"
    "float4 rsx_half4(float4 x) { return float4(rsx_half(x.x), rsx_half(x.y), rsx_half(x.z), rsx_half(x.w)); }\n"
    "uint rsx_f16_bits(float x) { return f32tof16(rsx_half(x)); }\n";
const char* const kHelpers = [] {
    const char* e = std::getenv("RFOM_FP16_INF");
    return e && *e == '1' ? kHelpersInf : kHelpersClamp;
}();

// RFOM_FP32_SHADING: half-precision registers and precision modifiers keep fp32 precision; only
// fp16's range is kept (values clamp at +-65504 instead of becoming infinity). Smoother lighting,
// specular and fog gradients; not used for programs that read packed halves (aliasing).
const char* kHelpersFp32 =
    "float rsx_half(float x)\n{\n"
    "    if (x != x) return x;\n"
    "    return clamp(x, -65504.0, 65504.0);\n}\n"
    "float4 rsx_half4(float4 x) { return float4(rsx_half(x.x), rsx_half(x.y), rsx_half(x.z), rsx_half(x.w)); }\n"
    "uint rsx_f16_bits(float x) { return f32tof16(rsx_half(x)); }\n";

// Pack / unpack opcodes (rsx_program_interp.cpp does the same): halves round to nearest even and
// clamp like rsx_half; bytes and shorts round to nearest after clamping (signed bytes to
// [-128/127, 1], scale 127). Word layout: x in the low bits.
const char* kPackHelpers =
    "float rsx_pk2(float4 s) { return asfloat(rsx_f16_bits(s.x) | (rsx_f16_bits(s.y) << 16)); }\n"
    "float rsx_pk16(float4 s) { uint2 b = uint2(round(saturate(s.xy) * 65535.0)); return asfloat(b.x | (b.y << 16)); }\n"
    "float rsx_pkb(float4 s) { uint4 b = uint4(round(saturate(s) * 255.0)); return asfloat(b.x | (b.y << 8) | (b.z << 16) | (b.w << 24)); }\n"
    "float rsx_pk4(float4 s)\n{\n"
    "    uint4 b = asuint(int4(round(clamp(s, -128.0 / 127.0, 1.0) * 127.0))) & 0xFFu;\n"
    "    return asfloat(b.x | (b.y << 8) | (b.z << 16) | (b.w << 24));\n}\n"
    "float4 rsx_up2(float4 s) { uint u = asuint(s.x); return float2(f16tof32(u), f16tof32(u >> 16)).xyxy; }\n"
    "float4 rsx_up16(float4 s) { uint u = asuint(s.x); return float2(u & 0xFFFFu, u >> 16).xyxy / 65535.0; }\n"
    "float4 rsx_upb(float4 s) { uint u = asuint(s.x); return float4(u & 0xFFu, (u >> 8) & 0xFFu, (u >> 16) & 0xFFu, u >> 24) / 255.0; }\n"
    "float4 rsx_up4(float4 s) { uint u = asuint(s.x); return float4(asint(uint4(u << 24, u << 16, u << 8, u)) >> 24) / 127.0; }\n";

bool fp_packs(const FragmentProgram& p) {
    for (const FpInsn& in : p.insns)
        if (in.op == fp::PK2 || in.op == fp::PK16 || in.op == fp::PK4 || in.op == fp::PKB || in.op == fp::UP2 ||
            in.op == fp::UP16 || in.op == fp::UP4 || in.op == fp::UPB)
            return true;
    return false;
}

// --- vertex programs -------------------------------------------------------------------

std::string vp_src(const VpInsn& in, int k) {
    const Operand& o = in.src[k];
    std::string base;
    switch (o.file) {
    case RegFile::Temp: base = fmt("r%u", o.index); break;
    case RegFile::Input: base = fmt("v[%u]", o.index & 15); break;
    case RegFile::Const:
        base = in.const_indexed ? fmt("rsx_vc(%u + a%u.%c)", in.const_index, in.addr_reg, kXyzw[in.addr_swz])
                                : fmt("rsx_vc(%u)", in.const_index);
        break;
    default: base = "float4(0.0, 0.0, 0.0, 0.0)"; break;
    }
    return modifiers(base + swz(o.swizzle), o);
}

std::string vp_vec_expr(u8 op) {
    switch (op) {
    case vp::MOV: case vp::ARL: return "s0";
    case vp::MUL: return "s0 * s1";
    case vp::ADD: return "s0 + s2";
    case vp::MAD: return "s0 * s1 + s2";
    case vp::DP3: return "dot(s0.xyz, s1.xyz).xxxx";
    case vp::DPH: return "(dot(s0.xyz, s1.xyz) + s1.w).xxxx";
    case vp::DP4: return "dot(s0, s1).xxxx";
    case vp::DST: return "float4(1.0, s0.y * s1.y, s0.z, s1.w)";
    case vp::MIN: return "min(s0, s1)";
    case vp::MAX: return "max(s0, s1)";
    case vp::SLT: return "float4(s0 < s1)";
    case vp::SGE: return "float4(s0 >= s1)";
    case vp::SEQ: return "float4(s0 == s1)";
    case vp::SGT: return "float4(s0 > s1)";
    case vp::SLE: return "float4(s0 <= s1)";
    case vp::SNE: return "float4(s0 != s1)";
    case vp::SFL: return "float4(0.0, 0.0, 0.0, 0.0)";
    case vp::STR: return "float4(1.0, 1.0, 1.0, 1.0)";
    case vp::FRC: return "(s0 - floor(s0))";
    case vp::FLR: return "floor(s0)";
    case vp::SSG: return "float4(sign(s0))";
    default: return "";
    }
}

std::string vp_sca_expr(u8 op) {
    switch (op) {
    case vp::SMOV: return "s2.xxxx";
    case vp::RCP: return "(1.0 / s2.x).xxxx";
    case vp::RSQ: return "rsqrt(abs(s2.x)).xxxx";
    case vp::EXP: return "float4(exp2(floor(s2.x)), s2.x - floor(s2.x), exp2(s2.x), 1.0)";
    case vp::LOG: return "float4(floor(log2(abs(s2.x))), abs(s2.x) / exp2(floor(log2(abs(s2.x)))), log2(abs(s2.x)), 1.0)";
    case vp::LIT:
        return "float4(1.0, max(s2.x, 0.0), (s2.x > 0.0 && s2.y > 0.0) ? exp2(clamp(s2.w, -127.9961, 127.9961) * "
               "log2(max(s2.y, 0.0))) : 0.0, 1.0)";
    case vp::LG2: return "log2(abs(s2.x)).xxxx";
    case vp::EX2: return "exp2(s2.x).xxxx";
    case vp::SIN: return "sin(s2.x).xxxx";
    case vp::COS: return "cos(s2.x).xxxx";
    default: return "";
    }
}

u32 vp_sources_of(const VpInsn& in) {
    u32 m = 0;
    switch (in.vec_op) {
    case vp::NOP: case vp::SFL: case vp::STR: break;
    case vp::MOV: case vp::ARL: case vp::FRC: case vp::FLR: case vp::SSG: case vp::TXL: m |= 1; break;
    case vp::ADD: m |= 5; break;
    case vp::MAD: m |= 7; break;
    default: m |= 3; break;
    }
    if (!vp_sca_expr(in.sca_op).empty()) m |= 4;
    return m;
}

// One instruction's body; `branching` programs set pc / done instead of falling through.
std::string vp_insn(const VertexProgram& p, size_t i, bool branching) {
    const VpInsn& in = p.insns[i];
    std::string out;
    u32 used = vp_sources_of(in);
    for (int k = 0; k < 3; k++)
        if (used >> k & 1) out += fmt("    float4 s%d = %s;\n", k, vp_src(in, k).c_str());
    std::string conds[4];
    for (int k = 0; k < 4; k++) conds[k] = cond_expr(fmt("cc%u.%c", in.cond_reg, kXyzw[in.cond_swz[k]]), in.cond);
    const std::string* cp = in.cond_test ? conds : nullptr;
    std::string vexpr = vp_vec_expr(in.vec_op), sexpr = vp_sca_expr(in.sca_op);
    // TXL: vertex texture fetch from unit tex_num at s0.xy, LOD s0.w (the host defines rsx_vtex: the
    // renderer's prologue point-samples the unit's texels, the test harness returns 0 like the interpreter)
    if (in.vec_op == vp::TXL) vexpr = fmt("rsx_vtex(%uu, s0)", in.tex_num & 3);
    if (!vexpr.empty()) out += "    float4 vv = " + std::string(in.saturate ? "saturate(" : "(") + vexpr + ");\n";
    if (!sexpr.empty()) out += "    float4 sv = " + std::string(in.saturate ? "saturate(" : "(") + sexpr + ");\n";
    if (!vexpr.empty()) {
        if (in.vec_op == vp::ARL) {
            if (in.vec_tmp != 0x3F)
                for (int k = 0; k < 4; k++)
                    if (in.vec_mask >> k & 1)
                        out += fmt("    if %s a%u.%c = (int)floor(vv.%c);\n", cp ? cp[k].c_str() : "(true)", in.vec_tmp & 1,
                                   kXyzw[k], kXyzw[k]);
        } else {
            if (in.vec_result && in.out != 0x1F) write_masked(out, fmt("o%u", in.out & 15), "vv", in.vec_mask, cp);
            if (in.vec_tmp != 0x3F) write_masked(out, fmt("r%u", in.vec_tmp), "vv", in.vec_mask, cp);
        }
        if (in.cond_update) write_masked(out, fmt("cc%u", in.cond_reg), "vv", in.vec_mask, cp);
    }
    if (!sexpr.empty()) {
        if (in.sca_tmp == 0x3F) {
            if (in.out != 0x1F) write_masked(out, fmt("o%u", in.out & 15), "sv", in.sca_mask, cp);
        } else write_masked(out, fmt("r%u", in.sca_tmp), "sv", in.sca_mask, cp);
        if (in.cond_update && vexpr.empty()) write_masked(out, fmt("cc%u", in.cond_reg), "sv", in.sca_mask, cp);
    }
    if (!branching) return out;
    // control flow
    u32 next = u32(i + 1), target = in.target - p.start;
    // branch / call / return condition: always tested (cond_test only gates writes); taken when any
    // of the four swizzled components passes (as RPCS3's vertex decompiler does)
    std::string c0 = (in.cond & 7) == 7 ? "(true)" : (in.cond & 7) == 0 ? "(false)"
                   : "(" + conds[0] + " || " + conds[1] + " || " + conds[2] + " || " + conds[3] + ")";
    std::string bit = fmt("(((rsx_branch_bits >> %uu) & 1u) == %uu)", in.branch_bit, in.branch_if_true ? 1 : 0);
    std::string fall = in.end ? "done = true;" : fmt("next = %uu;", next);
    switch (in.sca_op) {
    case vp::BRA: case vp::BRI: out += fmt("    if %s next = %uu; else { %s }\n", c0.c_str(), target, fall.c_str()); break;
    case vp::BRB: out += fmt("    if %s next = %uu; else { %s }\n", bit.c_str(), target, fall.c_str()); break;
    case vp::CAL: case vp::CLI: case vp::CLB:
        out += fmt("    if %s { stack[sp & 7u] = %uu; sp++; next = %uu; } else { %s }\n",
                   in.sca_op == vp::CLB ? bit.c_str() : c0.c_str(), next, target, fall.c_str());
        break;
    case vp::RET:
        out += fmt("    if %s { if (sp == 0u) done = true; else { sp--; next = stack[sp & 7u]; } } else { %s }\n", c0.c_str(), fall.c_str());
        break;
    default: out += "    " + fall + "\n"; break;
    }
    return out;
}

// --- fragment programs -------------------------------------------------------------------

struct FpGen {
    const FragmentProgram& p;
    bool alias;
    std::set<u32> full, half;  // referenced registers

    std::string reg_read(const Operand& o) const {
        if (!alias) return fmt("%c%u", o.half ? 'H' : 'R', o.index);
        if (o.half) return fmt("rsx_unpack_h(Rb%u, %uu)", o.index >> 1, o.index & 1);
        return fmt("asfloat(Rb%u)", o.index);
    }
    std::string src(const FpInsn& in, int k) const {
        const Operand& o = in.src[k];
        std::string base;
        switch (o.file) {
        case RegFile::Temp: base = reg_read(o); break;
        case RegFile::Input: base = fmt("f[%u]", o.index & 15); break;
        case RegFile::Const: base = fmt("rsx_fc(%uu)", in.const_slot); break;
        default: base = "float4(0.0, 0.0, 0.0, 0.0)"; break;
        }
        std::string e = modifiers("(" + base + ")" + swz(o.swizzle), o);
        switch (o.prec_mod) {
        case 1: return "rsx_half4(" + e + ")";
        case 2: return "clamp(" + e + ", -2.0, 2.0)";
        case 3: return "clamp(" + e + ", -1.0, 1.0)";
        case 4: return "saturate(" + e + ")";
        default: return e;
        }
    }
    // Component write of `val` (float expression) to the destination register.
    std::string write(const FpInsn& in, int k, const std::string& val) const {
        char c = kXyzw[k];
        if (!alias) return in.dst_half ? fmt("H%u.%c = rsx_half(%s);", in.dst, c, val.c_str()) : fmt("R%u.%c = %s;", in.dst, c, val.c_str());
        if (!in.dst_half) return fmt("Rb%u.%c = asuint(%s);", in.dst, c, val.c_str());
        char word = kXyzw[(in.dst & 1) * 2 + (k >> 1)];
        u32 shift = (k & 1) * 16;
        return fmt("Rb%u.%c = (Rb%u.%c & %uu) | (rsx_f16_bits(%s) << %uu);", in.dst >> 1, word, in.dst >> 1, word,
                   shift ? 0x0000FFFFu : 0xFFFF0000u, val.c_str(), shift);
    }
};

std::string fp_expr(const FpInsn& in) {
    using namespace fp;
    switch (in.op) {
    case MOV: return "s0";
    case MUL: return "s0 * s1";
    case ADD: return "s0 + s1";
    case MAD: return "s0 * s1 + s2";
    case DP3: return "dot(s0.xyz, s1.xyz).xxxx";
    case DP4: return "dot(s0, s1).xxxx";
    case DP2: return "dot(s0.xy, s1.xy).xxxx";
    case DP2A: return "(dot(s0.xy, s1.xy) + s2.x).xxxx";
    case DST: return "float4(1.0, s0.y * s1.y, s0.z, s1.w)";
    case MIN: return "min(s0, s1)";
    case MAX: return "max(s0, s1)";
    case SLT: return "float4(s0 < s1)";
    case SGE: return "float4(s0 >= s1)";
    case SLE: return "float4(s0 <= s1)";
    case SGT: return "float4(s0 > s1)";
    case SNE: return "float4(s0 != s1)";
    case SEQ: return "float4(s0 == s1)";
    case SFL: return "float4(0.0, 0.0, 0.0, 0.0)";
    case STR: return "float4(1.0, 1.0, 1.0, 1.0)";
    // DDX / DDY (Killzone 2, 2026-11-10): the RSX's derivative per RSX pixel of the window. The renderer defines
    // rsx_ddx / rsx_ddy as the GPU derivative over f[WPOS]'s scale (resolution scale, AA width and the window
    // origin's y direction); the compute harness of rfom-shader-test and the reference interpreter use 0.
    case DDX: return "rsx_ddx(s0)";
    case DDY: return "rsx_ddy(s0)";
    case FRC: return "(s0 - floor(s0))";
    case FLR: return "floor(s0)";
    case RCP: return "(1.0 / s0.x).xxxx";
    case RSQ: return "rsqrt(abs(s0.x)).xxxx";
    case EX2: return "exp2(s0.x).xxxx";
    case LG2: return "log2(abs(s0.x)).xxxx";
    case SIN: return "sin(s0.x).xxxx";
    case COS: return "cos(s0.x).xxxx";
    case POW: return "exp2(s1.x * log2(abs(s0.x))).xxxx";
    case LRP: return "(s0 * s1 + (1.0 - s0) * s2)";
    case NRM: return "(s0.xyz * rsqrt(abs(dot(s0.xyz, s0.xyz)))).xyzz";
    case DIV: return "(s0 / s1.x)";
    case DIVSQ: return "(s0 * rsqrt(abs(s1.x)))";
    case LIF: return "float4(1.0, s0.y, s0.y > 0.0 ? exp2(s0.w) : 0.0, 1.0)";  // (rsx_program_interp.cpp)
    // Pack / unpack (Killzone 2's G-buffer, 2026-11-10; NV_fragment_program's PK2H / PK2US / PK4B / PK4UB and
    // UP*): the packed word's bits in every component; unpacks read the bits of s0.x (kPackHelpers).
    case PK2: return "rsx_pk2(s0).xxxx";
    case PK16: return "rsx_pk16(s0).xxxx";
    case PK4: return "rsx_pk4(s0).xxxx";
    case PKB: return "rsx_pkb(s0).xxxx";
    case UP2: return "rsx_up2(s0)";
    case UP16: return "rsx_up16(s0)";
    case UP4: return "rsx_up4(s0)";
    case UPB: return "rsx_upb(s0)";
    case TEX: return fmt("rsx_tex(%uu, s0, 0.0, 0u)", in.tex_num);
    case TXP: return fmt("rsx_tex(%uu, float4(s0.xyz / s0.w, s0.w), 0.0, 0u)", in.tex_num);
    case TXL: return fmt("rsx_tex(%uu, s0, s1.x, 1u)", in.tex_num);
    case TXB: return fmt("rsx_tex(%uu, s0, s1.x, 2u)", in.tex_num);
    default: return "";
    }
}

} // namespace

// The instructions a program executes for the given TRANSFORM_BRANCH_BITS, when its control
// flow depends on nothing else (no branch, call or return tests a condition code).
bool uniform_path(const VertexProgram& p, u32 bits, std::vector<u32>& order) {
    std::vector<u32> calls;
    u32 pc = 0;
    while (order.size() < 4096) {
        if (pc >= p.insns.size()) return false;
        const VpInsn& in = p.insns[pc];
        order.push_back(pc);
        u32 next = pc + 1;
        bool stop = in.end;
        bool bit = ((bits >> in.branch_bit) & 1) == u32(in.branch_if_true);
        // Branches, calls and returns always test their condition field (7 = always, 0 = never);
        // the cond_test bit only enables conditional writes. A data-dependent condition has no
        // uniform path.
        const u8 cond = in.cond & 7;
        const bool taken = cond == 7;
        if ((in.sca_op == vp::BRA || in.sca_op == vp::BRI || in.sca_op == vp::CAL || in.sca_op == vp::CLI || in.sca_op == vp::RET) &&
            cond != 0 && cond != 7)
            return false;
        switch (in.sca_op) {
        case vp::BRA: case vp::BRI:
            if (taken) { next = in.target - p.start; stop = false; }
            break;
        case vp::BRB: if (bit) { next = in.target - p.start; stop = false; } break;
        case vp::CAL: case vp::CLI: case vp::CLB:
            if (in.sca_op == vp::CLB ? bit : taken) {
                if (calls.size() >= 8) return false;
                calls.push_back(pc + 1);
                next = in.target - p.start;
                stop = false;
            }
            break;
        case vp::RET:
            if (!taken) break;
            if (calls.empty()) stop = true;
            else { next = calls.back(); calls.pop_back(); stop = false; }
            break;
        default: break;
        }
        if (stop) return true;
        pc = next;
    }
    return false;
}

std::string hlsl_vp(const VertexProgram& p, s64 branch_bits) {
    std::vector<u32> path;
    bool straight = !p.has_branches || (branch_bits >= 0 && uniform_path(p, u32(branch_bits), path));
    if (!p.has_branches)
        for (u32 i = 0; i < p.insns.size(); i++) path.push_back(i);
    std::string body;
    std::set<u32> temps;
    for (const VpInsn& in : p.insns) {
        for (int k = 0; k < 3; k++)
            if (in.src[k].file == RegFile::Temp) temps.insert(in.src[k].index);
        if (in.vec_tmp != 0x3F && in.vec_op != vp::ARL) temps.insert(in.vec_tmp);
        if (in.sca_tmp != 0x3F) temps.insert(in.sca_tmp);
    }
    std::string out = kHelpers;
    out += "void rsx_vp(float4 v[16], out float4 o[16])\n{\n";
    // Outputs are locals copied to o[] at the end: writing the out array inside the
    // branching loop lost components (compiler bug seen with FXC + the NVIDIA driver).
    for (int i = 0; i < 16; i++) out += fmt("    float4 o%d = float4(0.0, 0.0, 0.0, 0.0);\n", i);
    for (u32 t : temps) out += fmt("    float4 r%u = float4(0.0, 0.0, 0.0, 0.0);\n", t);
    out += "    int4 a0 = int4(0, 0, 0, 0), a1 = int4(0, 0, 0, 0);\n";
    out += "    float4 cc0 = float4(0.0, 0.0, 0.0, 0.0), cc1 = float4(0.0, 0.0, 0.0, 0.0);\n";
    if (straight) {
        for (u32 i : path) out += "    {\n" + vp_insn(p, i, false) + "    }\n";
    } else {
        // Data-dependent control flow: one instruction per loop iteration. This form passes on
        // WARP but the NVIDIA driver miscompiled it (lost loop-carried components), so it is
        // only the fallback; programs whose branches depend on the branch bits alone are
        // specialised into straight-line code above.
        out += "    uint pc = 0u, sp = 0u;\n    uint stack[8];\n    bool done = false;\n";
        // (A switch on pc trips an FXC internal error, so the dispatch is a chain of
        // independent ifs: pc does not change within an iteration.)
        out += "    [loop] for (uint step = 0u; step < 100000u && !done; step++)\n    {\n";
        out += fmt("        uint next = pc;\n        if (pc >= %zuu) done = true;\n", p.insns.size());
        // One iteration runs a basic block (from a branch target or the instruction after a
        // control transfer / end up to the next one), not one instruction: R3's sand storm
        // particles (vp_3210004aca80471b, 545 instructions, a light loop) took ~300 iterations
        // through 545 ifs per vertex, 0.6-1.3 ms of GPU per draw whatever the vertex count
        // (mine_traversal_train CRACKED_EARTH / RPG at 12-17 fps). RFOM_VP_BLOCKS=0: an
        // instruction per iteration as before.
        static const bool per_insn = [] { const char* e = std::getenv("RFOM_VP_BLOCKS"); return e && *e == '0'; }();
        const size_t n = p.insns.size();
        std::vector<bool> leader(n + 1, false);
        leader[0] = true;
        if (per_insn)
            std::fill(leader.begin(), leader.end(), true);
        else
            for (size_t i = 0; i < n; i++) {
                const VpInsn& in = p.insns[i];
                const bool control = in.end || in.sca_op == vp::BRA || in.sca_op == vp::BRI || in.sca_op == vp::BRB || in.sca_op == vp::CAL ||
                                     in.sca_op == vp::CLI || in.sca_op == vp::CLB || in.sca_op == vp::RET;
                if (control) leader[i + 1] = true;
                if (in.sca_op == vp::BRA || in.sca_op == vp::BRI || in.sca_op == vp::BRB || in.sca_op == vp::CAL || in.sca_op == vp::CLI ||
                    in.sca_op == vp::CLB) {
                    const u32 t = in.target - p.start;
                    if (t < n) leader[t] = true;
                }
            }
        for (size_t i = 0; i < n;) {
            size_t j = i + 1;
            while (j < n && !leader[j]) j++;
            out += fmt("        [branch] if (pc == %zuu)\n        {\n", i);
            for (size_t k = i; k + 1 < j; k++) out += "        {\n" + vp_insn(p, k, false) + "        }\n";  // (own scope: s0 / vv / sv)
            out += "        {\n" + vp_insn(p, j - 1, true) + "        }\n        }\n";  // (the block's last instruction sets next / done)
            i = j;
        }
        out += "        pc = next;\n    }\n";
    }
    for (int i = 0; i < 16; i++) out += fmt("    o[%d] = o%d;\n", i, i);
    out += "}\n";
    return out;
}

std::string hlsl_fp(const FragmentProgram& p, bool alias, bool fp32) {
    FpGen g{p, alias, {}, {}};
    for (const FpInsn& in : p.insns) {
        u32 used = fp_sources(in.op);
        for (int k = 0; k < 3; k++)
            if ((used >> k & 1) && in.src[k].file == RegFile::Temp) (in.src[k].half ? g.half : g.full).insert(in.src[k].index);
        if (!in.no_dest && !fp_expr(in).empty()) (in.dst_half ? g.half : g.full).insert(in.dst);
    }
    // (packed halves need real fp16 rounding: no FP32 shading for programs that pack)
    const bool packs = fp_packs(p);
    std::string out = fp32 && !alias && !packs ? kHelpersFp32 : kHelpers;
    if (packs) out += kPackHelpers;
    if (alias)
        out += "float4 rsx_unpack_h(uint4 r, uint hi)\n{\n    uint2 w = hi != 0u ? r.zw : r.xy;\n"
               "    return float4(f16tof32(w.x), f16tof32(w.x >> 16), f16tof32(w.y), f16tof32(w.y >> 16));\n}\n";
    out += "void rsx_fp(float4 f[16])\n{\n";
    if (alias) {
        std::set<u32> words(g.full.begin(), g.full.end());
        for (u32 h : g.half) words.insert(h >> 1);
        for (u32 w : words) out += fmt("    uint4 Rb%u = uint4(0u, 0u, 0u, 0u);\n", w);
    } else {
        for (u32 r : g.full) out += fmt("    float4 R%u = float4(0.0, 0.0, 0.0, 0.0);\n", r);
        for (u32 h : g.half) out += fmt("    float4 H%u = float4(0.0, 0.0, 0.0, 0.0);\n", h);
    }
    out += "    float4 cc0 = float4(0.0, 0.0, 0.0, 0.0), cc1 = float4(0.0, 0.0, 0.0, 0.0);\n";
    static const char* scales[8] = {"", " * 2.0", " * 4.0", " * 8.0", "", " * 0.5", " * 0.25", " * 0.125"};
    // IFE blocks open at the IFE and close at their else / end addresses (structured, nested)
    struct IfBlock { u32 else_off, end_off; bool in_else; };
    std::vector<IfBlock> ifs;
    for (const FpInsn& in : p.insns) {
        while (!ifs.empty()) {
            IfBlock& b = ifs.back();
            if (!b.in_else && b.else_off != b.end_off && in.offset == b.else_off) { out += "    } else {\n"; b.in_else = true; continue; }
            if (in.offset == b.end_off) { out += "    }\n"; ifs.pop_back(); continue; }
            break;
        }
        if (in.op == fp::IFE) {
            std::string c[4];
            for (int k = 0; k < 4; k++) c[k] = cond_expr(fmt("cc%u.%c", in.cond_reg, kXyzw[in.cond_swz[k]]), in.cond);
            out += "    if (" + c[0] + " || " + c[1] + " || " + c[2] + " || " + c[3] + ") {\n";
            ifs.push_back({in.else_off, in.end_off, false});
            if (in.end) break;
            continue;
        }
        std::string blk;
        u32 used = fp_sources(in.op);
        for (int k = 0; k < 3; k++)
            if (used >> k & 1) blk += fmt("    float4 s%d = %s;\n", k, g.src(in, k).c_str());
        std::string conds[4];
        for (int k = 0; k < 4; k++)
            conds[k] = in.cond == kCondTrue ? "(true)" : cond_expr(fmt("cc%u.%c", in.cond_reg, kXyzw[in.cond_swz[k]]), in.cond);
        const Operand& m = in.src[0];
        bool raw_move = alias && in.op == fp::MOV && !in.no_dest && !in.dst_half && !in.saturate && in.prec == 0 &&
                        in.scale == 0 && !in.set_cond && m.file == RegFile::Temp && !m.half && !m.neg && !m.abs && !m.prec_mod;
        if (raw_move) {
            // fp32 moves of packed fp16 data must keep the bits: a float mov on the GPU
            // flushes words that look like denormals (a zero upper half), the RSX does not.
            blk = fmt("    uint4 bits = Rb%u%s;\n", m.index, swz(m.swizzle).c_str());
            for (int k = 0; k < 4; k++)
                if (in.mask >> k & 1) {
                    std::string st = fmt("Rb%u.%c = bits.%c;", in.dst, kXyzw[k], kXyzw[k]);
                    blk += in.cond == kCondTrue ? "    " + st + "\n" : "    if " + conds[k] + " { " + st + " }\n";
                }
        } else if (in.op == fp::KIL) {
            blk += "    if (" + conds[0] + " || " + conds[1] + " || " + conds[2] + " || " + conds[3] + ") { rsx_kill(); return; }\n";
        } else if (std::string e = fp_expr(in); !e.empty()) {
            std::string v = "(" + e + ")";
            if (in.op == fp::TEX || in.op == fp::TXP || in.op == fp::TXL || in.op == fp::TXB)
                if (in.bx2) v = "(" + v + " * 2.0 - 1.0)";
            v += scales[in.scale];
            if (in.saturate) v = "saturate(" + v + ")";
            else if (in.prec == 2) v = "clamp(" + v + ", -2.0, 2.0)";
            else if (in.prec == 3) v = "clamp(" + v + ", -1.0, 1.0)";
            if (in.prec == 1) v = "rsx_half4(" + v + ")";
            blk += "    float4 res = " + v + ";\n";
            for (int k = 0; k < 4; k++) {
                if (!(in.mask >> k & 1)) continue;
                std::string comp = fmt("res.%c", kXyzw[k]);
                std::string stmts;
                if (!in.no_dest) stmts += g.write(in, k, comp);
                if (in.set_cond)
                    stmts += fmt(" cc%u.%c = %s;", in.cond_mod_reg, kXyzw[k], in.dst_half ? ("rsx_half(" + comp + ")").c_str() : comp.c_str());
                if (stmts.empty()) continue;
                blk += in.cond == kCondTrue ? "    " + stmts + "\n" : "    if " + conds[k] + " { " + stmts + " }\n";
            }
        }
        out += "    {\n" + blk + "    }\n";
        if (in.end) break;
    }
    for (size_t k = 0; k < ifs.size(); k++) out += "    }\n";  // blocks ending at or past the last instruction
    // epilogue: final views of every destination register
    std::set<u32> full_dst, half_dst;
    for (const FpInsn& in : p.insns)
        if (!in.no_dest && !fp_expr(in).empty()) (in.dst_half ? half_dst : full_dst).insert(in.dst);
    for (u32 r : full_dst) out += fmt("    RSX_OUT_FULL(%u, %s);\n", r, alias ? fmt("asfloat(Rb%u)", r).c_str() : fmt("R%u", r).c_str());
    for (u32 h : half_dst)
        out += fmt("    RSX_OUT_HALF(%u, %s);\n", h, alias ? fmt("rsx_unpack_h(Rb%u, %uu)", h >> 1, h & 1).c_str() : fmt("H%u", h).c_str());
    out += "}\n";
    return out;
}

} // namespace rfom::rsx

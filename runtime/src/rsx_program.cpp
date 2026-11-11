// NV40 vertex / fragment program decoding and disassembly (see rsx_program.hpp).
#include "rsx_program.hpp"
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace rfom::rsx {

namespace {

const char* kSwz = "xyzw";

std::string fmt(const char* f, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

std::string swizzle_text(const u8* s) {
    if (s[0] == 0 && s[1] == 1 && s[2] == 2 && s[3] == 3) return "";
    std::string r = ".";
    for (int k = 0; k < 4; k++) r += kSwz[s[k]];
    if (r[1] == r[2] && r[2] == r[3] && r[3] == r[4]) r.resize(2);
    return r;
}

std::string mask_text(u8 m) {
    if (m == 0xF) return "";
    std::string r = ".";
    for (int k = 0; k < 4; k++)
        if (m & (1 << k)) r += kSwz[k];
    return r;
}

std::string cond_text(u8 cond, u8 reg, const u8* swz) {
    static const char* names[8] = {"FL", "LT", "EQ", "LE", "GT", "NE", "GE", "TR"};
    return fmt("(%s cc%u%s)", names[cond & 7], reg, swizzle_text(swz).c_str());
}

// --- vertex programs ---------------------------------------------------------------------

const char* kVecNames[32] = {"NOP", "MOV", "MUL", "ADD", "MAD", "DP3", "DPH", "DP4", "DST", "MIN", "MAX",
                             "SLT", "SGE", "ARL", "FRC", "FLR", "SEQ", "SFL", "SGT", "SLE", "SNE", "STR",
                             "SSG", "vec23", "vec24", "TXL", "vec26", "vec27", "vec28", "vec29", "vec30", "vec31"};
const char* kScaNames[32] = {"NOP", "MOV", "RCP", "RCC", "RSQ", "EXP", "LOG", "LIT", "BRA", "BRI", "CAL",
                             "CLI", "RET", "LG2", "EX2", "SIN", "COS", "BRB", "CLB", "PSH", "POP", "sca21",
                             "sca22", "sca23", "sca24", "sca25", "sca26", "sca27", "sca28", "sca29", "sca30", "sca31"};

// Sources a vector / scalar operation reads (bit k = src k).
u32 vec_sources(u8 op) {
    switch (op) {
    case vp::NOP: return 0;
    case vp::MOV: case vp::ARL: case vp::FRC: case vp::FLR: case vp::SSG: case vp::TXL: return 1;
    case vp::ADD: return 5;
    case vp::MAD: return 7;
    case vp::SFL: case vp::STR: return 0;
    default: return 3;
    }
}
u32 sca_sources(u8 op) {
    switch (op) {
    case vp::SMOV: case vp::RCP: case vp::RCC: case vp::RSQ: case vp::EXP: case vp::LOG: case vp::LIT: case vp::LG2:
    case vp::EX2: case vp::SIN: case vp::COS:
        return 4;
    default: return 0;
    }
}
bool vec_supported(u8 op) { return op <= vp::SSG || op == vp::TXL; }  // (TXL: vertex texture fetch, Heavenly Sword)
bool sca_supported(u8 op) { return op <= vp::CLB && op != vp::RCC; }

Operand vp_src(u32 raw, bool abs, const u32* d) {
    Operand o;
    static const RegFile files[4] = {RegFile::None, RegFile::Temp, RegFile::Input, RegFile::Const};
    o.file = files[raw & 3];
    o.swizzle[0] = (raw >> 14) & 3;
    o.swizzle[1] = (raw >> 12) & 3;
    o.swizzle[2] = (raw >> 10) & 3;
    o.swizzle[3] = (raw >> 8) & 3;
    o.neg = (raw >> 16) & 1;
    o.abs = abs;
    if (o.file == RegFile::Temp) o.index = (raw >> 2) & 0x3F;
    else if (o.file == RegFile::Input) o.index = (d[1] >> 8) & 0xF;
    else if (o.file == RegFile::Const) o.index = (d[1] >> 12) & 0x3FF;
    return o;
}

std::string vp_operand(const VpInsn& in, const Operand& o) {
    std::string r;
    switch (o.file) {
    case RegFile::Temp: r = fmt("r%u", o.index); break;
    case RegFile::Input: r = in.input_indexed ? fmt("v[a%u.%c + %u]", in.addr_reg, kSwz[in.addr_swz], o.index) : fmt("v%u", o.index); break;
    case RegFile::Const:
        r = in.const_indexed ? fmt("c[a%u.%c + %u]", in.addr_reg, kSwz[in.addr_swz], o.index) : fmt("c[%u]", o.index);
        break;
    default: r = "?"; break;
    }
    r += swizzle_text(o.swizzle);
    if (o.abs) r = "|" + r + "|";
    if (o.neg) r = "-" + r;
    return r;
}

// --- fragment programs -------------------------------------------------------------------

const char* fp_name(u8 op) {
    static const char* names[0x46] = {
        "NOP", "MOV", "MUL", "ADD", "MAD", "DP3", "DP4", "DST", "MIN", "MAX", "SLT", "SGE", "SLE", "SGT", "SNE", "SEQ",
        "FRC", "FLR", "KIL", "PK4", "UP4", "DDX", "DDY", "TEX", "TXP", "TXD", "RCP", "RSQ", "EX2", "LG2", "LIT", "LRP",
        "STR", "SFL", "COS", "SIN", "PK2", "UP2", "POW", "PKB", "UPB", "PK16", "UP16", "BEM", "PKG", "UPG", "DP2A", "TXL",
        "op30", "TXB", "op32", "TEXBEM", "TXPBEM", "BEMLUM", "REFL", "TIMESWTEX", "DP2", "NRM", "DIV", "DIVSQ", "LIF",
        "FENCT", "FENCB", "op3F", "BRK", "CAL", "IFE", "LOOP", "REP", "RET"};
    return op < 0x46 ? names[op] : "op?";
}

} // namespace

// Sources read by a fragment-program opcode (bit k = src k); used by the interpreter,
// the generator and the decoder's validation.
u32 fp_sources(u8 op) {
    using namespace fp;
    switch (op) {
    case NOP: case KIL: case FENCT: case FENCB: case STR: case SFL: return 0;
    case BRK: case CAL: case IFE: case LOOP: case REP: case RET: return 0;  // flow control: no operands
    case MOV: case FRC: case FLR: case DDX: case DDY: case TEX: case TXP: case RCP: case RSQ: case EX2: case LG2:
    case LIT: case COS: case SIN: case NRM: case PK4: case UP4: case PK2: case UP2: case PKB: case UPB: case PK16:
    case UP16: case PKG: case UPG: case LIF:
        return 1;
    case MAD: case LRP: case DP2A: case TXD: return 7;
    default: return 3;
    }
}

u8 fp_lanes_read(const FpInsn& in, int src) {
    using namespace fp;
    if (!(fp_sources(in.op) >> src & 1)) return 0;
    switch (in.op) {
    case DP4: return 0xF;
    // Coordinates of a 2D texture (the dimension is draw state; cube/3D also read z).
    case TEX: case TXL: case TXB: return src == 0 ? 3 : 1;
    case TXP: return 0xB;
    case DP3: case NRM: case REFL: return 7;
    case DP2: return 3;
    case DP2A: return src == 2 ? 1 : 3;
    case LIF: return 0xA;  // y and w
    case RCP: case RSQ: case EX2: case LG2: case SIN: case COS: case POW: return 1;
    case DIV: case DIVSQ: return src == 1 ? 1 : in.mask;
    case PK2: case PK16: return 3;                      // packs x, y
    case PK4: case PKB: return 0xF;                     // packs x, y, z, w
    case UP2: case UP16: case UP4: case UPB: return 1;  // unpacks the bits of x
    default: return in.mask;  // componentwise
    }
}

VertexProgram decode_vp(const u32* words, size_t insn_count, u32 start) {
    VertexProgram p;
    p.start = start;
    for (size_t i = 0; i < insn_count; i++) {
        VpInsn in;
        const u32* d = words + 4 * i;
        std::memcpy(in.d, d, sizeof in.d);
        in.vec_op = (d[1] >> 22) & 0x1F;
        in.sca_op = (d[1] >> 27) & 0x1F;
        u32 s0 = ((d[1] & 0xFF) << 9) | (d[2] >> 23), s1 = (d[2] >> 6) & 0x1FFFF, s2 = ((d[2] & 0x3F) << 11) | (d[3] >> 21);
        in.src[0] = vp_src(s0, (d[0] >> 21) & 1, d);
        in.src[1] = vp_src(s1, (d[0] >> 22) & 1, d);
        in.src[2] = vp_src(s2, (d[0] >> 23) & 1, d);
        in.const_index = (d[1] >> 12) & 0x3FF;
        in.const_indexed = (d[3] >> 1) & 1;
        in.input_indexed = (d[0] >> 27) & 1;
        in.addr_reg = (d[0] >> 24) & 1;
        in.addr_swz = d[0] & 3;
        in.cond_swz[0] = (d[0] >> 8) & 3;
        in.cond_swz[1] = (d[0] >> 6) & 3;
        in.cond_swz[2] = (d[0] >> 4) & 3;
        in.cond_swz[3] = (d[0] >> 2) & 3;
        in.cond = (d[0] >> 10) & 7;
        in.cond_test = (d[0] >> 13) & 1;
        in.cond_update = ((d[0] >> 14) & 1) && ((d[0] >> 29) & 1);
        in.cond_reg = (d[0] >> 25) & 1;
        in.vec_tmp = (d[0] >> 15) & 0x3F;
        in.saturate = (d[0] >> 26) & 1;
        in.vec_result = (d[0] >> 30) & 1;
        in.end = d[3] & 1;
        in.out = (d[3] >> 2) & 0x1F;
        in.sca_tmp = (d[3] >> 7) & 0x3F;
        in.vec_mask = u8(((d[3] >> 16) & 1) | ((d[3] >> 15) & 1) << 1 | ((d[3] >> 14) & 1) << 2 | ((d[3] >> 13) & 1) << 3);
        in.sca_mask = u8(((d[3] >> 20) & 1) | ((d[3] >> 19) & 1) << 1 | ((d[3] >> 18) & 1) << 2 | ((d[3] >> 17) & 1) << 3);
        in.tex_num = (d[2] >> 8) & 3;
        // 10-bit address (544 slots): bit 9 is d0 bit 23 (iaddrh2; src2_abs in other instructions).
        // Without it a branch to 514 went to 2 and looped there until the step limit (R3 level 1: 370 ms per draw).
        in.target = u16((((d[0] >> 23) & 1) << 9) | ((d[2] & 0x3F) << 3) | (d[3] >> 29));
        in.branch_bit = (d[3] >> 23) & 0x1F;
        in.branch_if_true = (d[3] >> 28) & 1;
        if (in.sca_op >= vp::BRA && in.sca_op <= vp::CLB && in.sca_op != vp::LG2 && in.sca_op != vp::EX2 &&
            in.sca_op != vp::SIN && in.sca_op != vp::COS)
            p.has_branches = true;
        if (p.error.empty()) {
            if (!vec_supported(in.vec_op)) p.error = fmt("slot %u: vector opcode %s", u32(start + i), kVecNames[in.vec_op]);
            else if (!sca_supported(in.sca_op)) p.error = fmt("slot %u: scalar opcode %s", u32(start + i), kScaNames[in.sca_op]);
            else if (in.input_indexed) p.error = fmt("slot %u: indexed input", u32(start + i));
            else if (in.out != 0x1F && in.out > 15) p.error = fmt("slot %u: output register %u (TEX9 and above)", u32(start + i), in.out);
            else
                for (int k = 0; k < 3; k++)
                    if (((vec_sources(in.vec_op) | sca_sources(in.sca_op)) >> k & 1) && in.src[k].file == RegFile::None)
                        p.error = fmt("slot %u: source %d has register type 0", u32(start + i), k);
        }
        p.insns.push_back(in);
        if (in.end) break;
    }
    if (p.error.empty() && (p.insns.empty() || !p.insns.back().end)) p.error = "no end bit";
    return p;
}

std::string disassemble(const VertexProgram& p) {
    std::string out;
    for (size_t i = 0; i < p.insns.size(); i++) {
        const VpInsn& in = p.insns[i];
        std::string line = fmt("%3u: ", u32(p.start + i));
        auto dests = [&](bool sca) {
            u8 tmp = sca ? in.sca_tmp : in.vec_tmp, mask = sca ? in.sca_mask : in.vec_mask;
            bool result = sca ? tmp == 0x3F : in.vec_result;
            std::string d;
            if (result && in.out != 0x1F) d = fmt("o[%u]", in.out) + mask_text(mask);
            if (tmp != 0x3F) d += (d.empty() ? "" : " = ") + fmt(!sca && in.vec_op == vp::ARL ? "a%u" : "r%u", tmp) + mask_text(mask);
            if (d.empty()) d = "_" + mask_text(mask);
            return d;
        };
        std::string cond = in.cond_test ? cond_text(in.cond, in.cond_reg, in.cond_swz) + " " : "";
        if (in.vec_op != vp::NOP) {
            line += cond + kVecNames[in.vec_op] + std::string(in.saturate ? "_sat" : "") + (in.cond_update ? fmt("C%u", in.cond_reg) : "") +
                    " " + dests(false);
            for (int k = 0; k < 3; k++)
                if (vec_sources(in.vec_op) >> k & 1) line += ", " + vp_operand(in, in.src[k]);
            if (in.vec_op == vp::TXL) line += fmt(", tex%u", in.tex_num);
        }
        if (in.sca_op != vp::SNOP) {
            if (in.vec_op != vp::NOP) line += "  |  ";
            // (branches, calls and returns always test their condition, cond_test or not)
            const std::string bcond = cond_text(in.cond, in.cond_reg, in.cond_swz) + " ";
            switch (in.sca_op) {
            case vp::BRA: case vp::BRI: case vp::CAL: case vp::CLI:
                line += bcond + kScaNames[in.sca_op] + fmt(" %u", in.target);
                break;
            case vp::BRB: case vp::CLB:
                line += std::string(kScaNames[in.sca_op]) + fmt(" %u if bit %u is %u", in.target, in.branch_bit, in.branch_if_true);
                break;
            case vp::RET: line += bcond + "RET"; break;
            default:
                line += cond + kScaNames[in.sca_op] + " " + dests(true) + ", " + vp_operand(in, in.src[2]);
                break;
            }
        }
        if (in.vec_op == vp::NOP && in.sca_op == vp::SNOP) line += "NOP";
        if (in.end) line += "  (end)";
        out += line + "\n";
    }
    if (!p.error.empty()) out += "error: " + p.error + "\n";
    return out;
}

FragmentProgram decode_fp(const u8* code, size_t size) {
    FragmentProgram p;
    auto word = [&](size_t off) { u32 v = read_be32(code + off); return (v >> 16) | (v << 16); };
    size_t pos = 0;
    while (pos + 16 <= size) {
        FpInsn in;
        for (int k = 0; k < 4; k++) in.w[k] = word(pos + 4 * k);
        const u32 w0 = in.w[0], w1 = in.w[1], w2 = in.w[2], w3 = in.w[3];
        in.end = w0 & 1;
        in.dst = (w0 >> 1) & 0x3F;
        in.dst_half = (w0 >> 7) & 1;
        in.set_cond = (w0 >> 8) & 1;
        in.mask = u8((w0 >> 9) & 0xF);
        u8 attr = (w0 >> 13) & 0xF;
        in.tex_num = (w0 >> 17) & 0xF;
        in.bx2 = (w0 >> 21) & 1;
        in.prec = (w0 >> 22) & 3;
        in.op = u8(((w0 >> 24) & 0x3F) | ((w2 >> 31) << 6));
        in.no_dest = (w0 >> 30) & 1;
        in.saturate = (w0 >> 31) & 1;
        in.cond = u8(((w1 >> 18) & 1) | ((w1 >> 19) & 1) << 1 | ((w1 >> 20) & 1) << 2);
        in.cond_swz[0] = (w1 >> 21) & 3;
        in.cond_swz[1] = (w1 >> 23) & 3;
        in.cond_swz[2] = (w1 >> 25) & 3;
        in.cond_swz[3] = (w1 >> 27) & 3;
        in.cond_mod_reg = (w1 >> 30) & 1;
        in.cond_reg = (w1 >> 31) & 1;
        in.scale = (w2 >> 28) & 7;
        in.persp = (w3 >> 31) & 1;
        in.offset = u32(pos);
        // IFE: words 2 and 3 are the else / end addresses in 4-byte units (bit 31 of word 2 is the
        // branch opcode bit), not operands (RPCS3's FragmentProgramDecompiler: else_offset /
        // end_offset << 2)
        const bool branch = in.op >= fp::BRK;
        if (in.op == fp::IFE) {
            in.else_off = (w2 & 0x7FFFFFFF) << 2;
            in.end_off = (w3 & 0x7FFFFFFF) << 2;
            in.no_dest = true;
        }
        bool constant = false;
        const u32 raw[3] = {w1, w2, w3};
        for (int k = 0; k < 3; k++) {
            Operand& o = in.src[k];
            u32 r = raw[k];
            static const RegFile files[4] = {RegFile::Temp, RegFile::Input, RegFile::Const, RegFile::None};
            o.file = files[r & 3];
            o.index = o.file == RegFile::Input ? attr : u16((r >> 2) & 0x3F);
            o.half = (r >> 8) & 1;
            for (int c = 0; c < 4; c++) o.swizzle[c] = (r >> (9 + 2 * c)) & 3;
            o.neg = (r >> 17) & 1;
            o.abs = k == 0 ? (r >> 29) & 1 : (r >> 18) & 1;
            o.prec_mod = (w2 >> (19 + 3 * k)) & 7;
            if (o.prec_mod == 5) o.prec_mod = 0;
            if (o.file == RegFile::Const && !branch) constant = true;
        }
        if (constant) {
            if (pos + 32 > size) { p.error = "constant beyond the end of the program"; break; }
            for (int k = 0; k < 4; k++) in.constant[k] = word(pos + 16 + 4 * k);
            in.const_slot = p.constants++;
        }
        u32 used = fp_sources(in.op);
        // pack / unpack (PK2 UP2 PK4 UP4 PKB UPB PK16 UP16) since Killzone 2 (2026-11-10); PKG / UPG / BEM not yet
        bool known = (in.op <= fp::TXL && in.op != fp::TXD && in.op != fp::LIT && in.op != fp::BEM && in.op != fp::PKG &&
                      in.op != fp::UPG) ||
                     in.op == fp::TXB || in.op == fp::DP2 || in.op == fp::NRM || in.op == fp::DIV || in.op == fp::DIVSQ ||
                     in.op == fp::FENCT || in.op == fp::FENCB || in.op == fp::IFE || in.op == fp::LIF;
        if (p.error.empty()) {
            if (!known) p.error = fmt("offset %zu: opcode %s", pos, fp_name(in.op));
            else if (in.scale == 4) p.error = fmt("offset %zu: result scale 4", pos);
            else if ((w3 >> 30) & 1) p.error = fmt("offset %zu: indexed input", pos);
            for (int k = 0; k < 3 && p.error.empty(); k++)
                if ((used >> k & 1) && in.src[k].file == RegFile::None) p.error = fmt("offset %zu: source %d has register type 3", pos, k);
        }
        for (int k = 0; k < 3; k++)
            if ((used >> k & 1) && in.src[k].file == RegFile::Temp) (in.src[k].half ? p.uses_half : p.uses_full) = true;
        if (!in.no_dest && in.op != fp::KIL && in.op != fp::NOP && in.op != fp::FENCT && in.op != fp::FENCB)
            (in.dst_half ? p.uses_half : p.uses_full) = true;
        pos += constant ? 32 : 16;
        p.insns.push_back(in);
        if (in.end) break;
    }
    p.size = u32(pos);
    if (p.error.empty() && (p.insns.empty() || !p.insns.back().end)) p.error = "no end bit";
    // Aliasing dataflow (fragment programs have no branches): which view last wrote each
    // 2-byte unit of the register file (0 = never, 1 = full, 2 = half).
    u8 view[64 * 8] = {};
    for (const FpInsn& in : p.insns) {
        for (int k = 0; k < 3; k++) {
            const Operand& o = in.src[k];
            if (o.file != RegFile::Temp) continue;
            u8 lanes = fp_lanes_read(in, k);
            for (int c = 0; c < 4; c++) {
                if (!(lanes >> c & 1)) continue;
                u32 comp = o.swizzle[c];
                if (o.half) { if (view[o.index * 4 + comp] == 1) p.alias_reads++; }
                else if (view[o.index * 8 + comp * 2] == 2 || view[o.index * 8 + comp * 2 + 1] == 2) p.alias_reads++;
            }
        }
        if (in.no_dest || in.op == fp::KIL || in.op == fp::NOP || in.op == fp::FENCT || in.op == fp::FENCB) continue;
        for (int c = 0; c < 4; c++) {
            if (!(in.mask >> c & 1)) continue;
            if (in.dst_half) view[in.dst * 4 + c] = 2;
            else view[in.dst * 8 + c * 2] = view[in.dst * 8 + c * 2 + 1] = 1;
        }
    }
    return p;
}

std::string disassemble(const FragmentProgram& p) {
    static const char* attr_names[16] = {"WPOS", "COL0", "COL1", "FOGC", "TEX0", "TEX1", "TEX2", "TEX3",
                                         "TEX4", "TEX5", "TEX6", "TEX7", "TEX8", "TEX9", "SSA", "attr15"};
    static const char* prec_names[4] = {"", "H", "X", "B"};
    static const char* scale_names[8] = {"", "_x2", "_x4", "_x8", "_?", "_d2", "_d4", "_d8"};
    std::string out;
    for (const FpInsn& in : p.insns) {
        std::string line = in.cond != kCondTrue ? cond_text(in.cond, in.cond_reg, in.cond_swz) + " " : "";
        line += std::string(fp_name(in.op)) + prec_names[in.prec] + scale_names[in.scale] + (in.saturate ? "_sat" : "") +
                (in.set_cond ? fmt("C%u", in.cond_mod_reg) : "");
        if (in.op != fp::KIL && in.op != fp::NOP && in.op != fp::FENCT && in.op != fp::FENCB)
            line += " " + (in.no_dest ? std::string("_") : fmt("%c%u", in.dst_half ? 'H' : 'R', in.dst)) + mask_text(in.mask);
        u32 used = fp_sources(in.op);
        for (int k = 0; k < 3; k++) {
            if (!(used >> k & 1)) continue;
            const Operand& o = in.src[k];
            std::string r;
            if (o.file == RegFile::Temp) r = fmt("%c%u", o.half ? 'H' : 'R', o.index);
            else if (o.file == RegFile::Input) r = fmt("f[%s]", attr_names[o.index]);
            else if (o.file == RegFile::Const) {
                float f[4];
                std::memcpy(f, in.constant, 16);
                r = fmt("{%g, %g, %g, %g}", f[0], f[1], f[2], f[3]);
            } else r = "?";
            r += swizzle_text(o.swizzle);
            if (o.abs) r = "|" + r + "|";
            if (o.neg) r = "-" + r;
            if (o.prec_mod) r += fmt("{%s}", o.prec_mod == 1 ? "H" : o.prec_mod == 2 ? "X" : o.prec_mod == 3 ? "B" : "sat");
            line += ", " + r;
        }
        if (in.op == fp::TEX || in.op == fp::TXP || in.op == fp::TXL || in.op == fp::TXB)
            line += fmt(", tex%u%s", in.tex_num, in.bx2 ? " (bx2)" : "");
        if (in.end) line += "  (end)";
        out += line + "\n";
    }
    if (!p.error.empty()) out += "error: " + p.error + "\n";
    return out;
}

} // namespace rfom::rsx

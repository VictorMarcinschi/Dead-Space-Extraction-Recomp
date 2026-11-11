// Reference interpreter for NV40 vertex / fragment programs (see rsx_program.hpp). Plain
// fp32 arithmetic; fp16 results are rounded to the nearest half. MIN/MAX return the non-NaN
// operand (IEEE minNum, as D3D defines min/max). The HLSL generator
// (rsx_hlsl.cpp) must implement exactly these semantics.
#include "rsx_program.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <cstdlib>

namespace rfom::rsx {

namespace {

u16 f32_to_f16(float f) {
    u32 x = std::bit_cast<u32>(f);
    u32 sign = (x >> 16) & 0x8000, mant = x & 0x7FFFFF;
    int exp = int((x >> 23) & 0xFF);
    if (exp == 255) return mant ? u16(0x7FFF) : u16(sign | 0x7C00);  // NaN: 0x7FFF, like f32tof16 on the GPU
    int e = exp - 127 + 15;
    if (e >= 31) return u16(sign | 0x7C00);
    if (e <= 0) {
        if (e < -10) return u16(sign);
        mant |= 0x800000;
        u32 shift = u32(14 - e);
        u32 h = mant >> shift, rem = mant & ((1u << shift) - 1), mid = 1u << (shift - 1);
        if (rem > mid || (rem == mid && (h & 1))) h++;
        return u16(sign | h);
    }
    u32 h = (u32(e) << 10) | (mant >> 13), rem = mant & 0x1FFF;
    if (rem > 0x1000 || (rem == 0x1000 && (h & 1))) h++;
    return u16(sign | h);
}

float f16_to_f32(u16 h) {
    u32 sign = u32(h & 0x8000) << 16, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    if (e == 31) return std::bit_cast<float>(sign | 0x7F800000 | (m << 13));
    if (e == 0) {
        float v = std::ldexp(float(m), -24);
        return sign ? -v : v;
    }
    return std::bit_cast<float>(sign | ((e + 112) << 23) | (m << 13));
}

using V4 = std::array<float, 4>;

V4 swz(const float* v, const u8* s) { return {v[s[0]], v[s[1]], v[s[2]], v[s[3]]}; }

bool cond_passes(float v, u8 cond) {
    if (v != v) return false;  // NaN compares false
    return (v < 0 && (cond & kCondLT)) || (v == 0 && (cond & kCondEQ)) || (v > 0 && (cond & kCondGT));
}

float dot(const V4& a, const V4& b, int n) {
    float s = 0;
    for (int k = 0; k < n; k++) s += a[k] * b[k];
    return s;
}
V4 splat(float x) { return {x, x, x, x}; }
float rsq(float x) { return 1.0f / std::sqrt(std::fabs(x)); }
float lg2(float x) { return std::log2(std::fabs(x)); }

// --- vertex programs -----------------------------------------------------------------

struct VpState {
    float r[64][4] = {};
    s32 a[2][4] = {};
    float cc[2][4] = {};
};

V4 vp_read(const VpInsn& in, const Operand& o, const VpState& s, const VpRun& run) {
    static const float zero[4] = {};
    const float* src = zero;
    switch (o.file) {
    case RegFile::Temp: src = s.r[o.index]; break;
    case RegFile::Input: src = run.in[o.index & 15]; break;
    case RegFile::Const: {
        s32 i = s32(in.const_index) + (in.const_indexed ? s.a[in.addr_reg][in.addr_swz] : 0);
        if (i >= 0 && i < s32(kVpConstants)) src = run.constants[i];
        break;
    }
    default: break;
    }
    V4 v = swz(src, o.swizzle);
    for (float& x : v) {
        if (o.abs) x = std::fabs(x);
        if (o.neg) x = -x;
    }
    return v;
}

} // namespace

// Half-precision overflow clamps to +-65504 (as the HLSL rsx_half; RFOM_FP16_INF=1: infinity).
float clamp_half_range(float x) {
    static const bool inf = [] { const char* e = std::getenv("RFOM_FP16_INF"); return e && *e == '1'; }();
    return inf || x != x ? x : std::clamp(x, -65504.0f, 65504.0f);
}
float to_half_precision(float x) { return f16_to_f32(f32_to_f16(clamp_half_range(x))); }

// PK16 / PKB: saturate (NaN -> 0, as HLSL's saturate), scale, round to nearest even.
// PK4: clamp to [-128/127, 1] (NaN -> -128/127, as HLSL's max / min), scale by 127, round.
static bool bit_container(const FpInsn& in) {
    using namespace fp;
    if (in.op == PK2 || in.op == PK16 || in.op == PKB || in.op == PK4) return true;
    const Operand& o = in.src[0];
    return in.op == MOV && !o.abs && !o.neg && !o.prec_mod && !in.saturate && in.prec == 0 && in.scale == 0;
}

// RFOM_FP_INTERP_FMA=1 (rfom-shader-test experiments): MAD fused, as NVIDIA GPUs run DXBC mad.
static float mad(float a, float b, float c) {
    static const bool fused = [] { const char* e = std::getenv("RFOM_FP_INTERP_FMA"); return e && *e == '1'; }();
    return fused ? std::fma(a, b, c) : a * b + c;
}

static u32 pack_unorm(float x, float scale) {
    x = x != x ? 0.0f : std::clamp(x, 0.0f, 1.0f);
    return u32(std::nearbyint(x * scale));
}
static u32 pack_snorm8(float x) {
    x = x != x ? -128.0f / 127.0f : std::clamp(x, -128.0f / 127.0f, 1.0f);
    return u32(s32(std::nearbyint(x * 127.0f))) & 0xFF;
}

std::string run_vp(const VertexProgram& p, VpRun& run) {
    VpState s;
    std::vector<u32> calls;
    u32 pc = 0;
    for (u32 steps = 0;; steps++) {
        if (pc >= p.insns.size()) return "ran past the end of the program";
        if (steps > 100000) return "did not end (100,000 instructions)";
        const VpInsn& in = p.insns[pc];
        V4 a = vp_read(in, in.src[0], s, run), b = vp_read(in, in.src[1], s, run), c = vp_read(in, in.src[2], s, run);
        auto passes = [&](int k) { return !in.cond_test || cond_passes(s.cc[in.cond_reg][in.cond_swz[k]], in.cond); };
        // branch / call / return: the condition field is always tested (cond_test only gates
        // writes); taken when any swizzled component passes (the HLSL does the same)
        auto branch_passes = [&] {
            if ((in.cond & 7) == 7) return true;  // always (also when the cc is NaN)
            if ((in.cond & 7) == 0) return false;
            for (int k = 0; k < 4; k++)
                if (cond_passes(s.cc[in.cond_reg][in.cond_swz[k]], in.cond)) return true;
            return false;
        };
        // vector operation
        V4 v{};
        switch (in.vec_op) {
        case vp::MOV: case vp::ARL: v = a; break;
        case vp::MUL: for (int k = 0; k < 4; k++) v[k] = a[k] * b[k]; break;
        case vp::ADD: for (int k = 0; k < 4; k++) v[k] = a[k] + c[k]; break;
        case vp::MAD: for (int k = 0; k < 4; k++) v[k] = a[k] * b[k] + c[k]; break;
        case vp::DP3: v = splat(dot(a, b, 3)); break;
        case vp::DPH: v = splat(dot(a, b, 3) + b[3]); break;
        case vp::DP4: v = splat(dot(a, b, 4)); break;
        case vp::DST: v = {1.0f, a[1] * b[1], a[2], b[3]}; break;
        case vp::MIN: for (int k = 0; k < 4; k++) v[k] = std::fmin(a[k], b[k]); break;
        case vp::MAX: for (int k = 0; k < 4; k++) v[k] = std::fmax(a[k], b[k]); break;
        case vp::SLT: for (int k = 0; k < 4; k++) v[k] = a[k] < b[k] ? 1.0f : 0.0f; break;
        case vp::SGE: for (int k = 0; k < 4; k++) v[k] = a[k] >= b[k] ? 1.0f : 0.0f; break;
        case vp::SEQ: for (int k = 0; k < 4; k++) v[k] = a[k] == b[k] ? 1.0f : 0.0f; break;
        case vp::SGT: for (int k = 0; k < 4; k++) v[k] = a[k] > b[k] ? 1.0f : 0.0f; break;
        case vp::SLE: for (int k = 0; k < 4; k++) v[k] = a[k] <= b[k] ? 1.0f : 0.0f; break;
        case vp::SNE: for (int k = 0; k < 4; k++) v[k] = a[k] != b[k] ? 1.0f : 0.0f; break;
        case vp::SFL: v = splat(0); break;
        case vp::STR: v = splat(1); break;
        case vp::FRC: for (int k = 0; k < 4; k++) v[k] = a[k] - std::floor(a[k]); break;
        case vp::FLR: for (int k = 0; k < 4; k++) v[k] = std::floor(a[k]); break;
        case vp::SSG: for (int k = 0; k < 4; k++) v[k] = a[k] > 0 ? 1.0f : a[k] < 0 ? -1.0f : 0.0f; break;
        case vp::TXL: v = splat(0); break;  // vertex texture fetch: no texels here (the test harness's rsx_vtex returns 0 too)
        default: break;
        }
        // scalar operation (reads src2.x)
        float x = c[0];
        V4 sv{};
        bool sca_value = true;
        u32 next = pc + 1;
        bool stop = in.end;
        switch (in.sca_op) {
        case vp::SMOV: sv = splat(x); break;
        case vp::RCP: sv = splat(1.0f / x); break;
        case vp::RSQ: sv = splat(rsq(x)); break;
        case vp::EXP: { float f = std::floor(x); sv = {std::exp2(f), x - f, std::exp2(x), 1.0f}; break; }
        case vp::LOG: {
            float l = lg2(x), f = std::floor(l);
            sv = {f, std::fabs(x) / std::exp2(f), l, 1.0f};
            break;
        }
        case vp::LIT: {
            // LIT reads src2: x = N.L, y = N.H, w = exponent
            float d = std::max(c[0], 0.0f), e = std::clamp(c[3], -127.9961f, 127.9961f);
            sv = {1.0f, d, c[0] > 0 ? std::exp2(e * std::log2(std::max(c[1], 0.0f))) : 0.0f, 1.0f};
            if (c[0] > 0 && c[1] <= 0) sv[2] = 0;
            break;
        }
        case vp::LG2: sv = splat(lg2(x)); break;
        case vp::EX2: sv = splat(std::exp2(x)); break;
        case vp::SIN: sv = splat(std::sin(x)); break;
        case vp::COS: sv = splat(std::cos(x)); break;
        case vp::BRA: case vp::BRI: sca_value = false; if (branch_passes()) { next = in.target - p.start; stop = false; } break;
        case vp::BRB: sca_value = false; if (((run.branch_bits >> in.branch_bit) & 1) == u32(in.branch_if_true)) { next = in.target - p.start; stop = false; } break;
        case vp::CAL: case vp::CLI: case vp::CLB: {
            sca_value = false;
            bool take = in.sca_op == vp::CLB ? ((run.branch_bits >> in.branch_bit) & 1) == u32(in.branch_if_true) : branch_passes();
            if (take) {
                if (calls.size() >= 8) return "call stack overflow";
                calls.push_back(pc + 1);
                next = in.target - p.start;
                stop = false;
            }
            break;
        }
        case vp::RET:
            sca_value = false;
            if (branch_passes()) {
                if (calls.empty()) stop = true;
                else { next = calls.back(); calls.pop_back(); stop = false; }
            }
            break;
        default: sca_value = false; break;
        }
        if (in.saturate) {
            for (float& f : v) f = std::clamp(f, 0.0f, 1.0f);
            for (float& f : sv) f = std::clamp(f, 0.0f, 1.0f);
        }
        // writes: vector first, then scalar (they normally use different masks)
        auto write = [&](float* dst, const V4& val, u8 mask) {
            for (int k = 0; k < 4; k++)
                if ((mask >> k & 1) && passes(k)) {
                    dst[k] = val[k];
                    if (std::isnan(val[k])) run.nonfinite = true;
                }
        };
        if (in.vec_op != vp::NOP) {
            if (in.vec_op == vp::ARL) {
                if (in.vec_tmp != 0x3F)
                    for (int k = 0; k < 4; k++)
                        if ((in.vec_mask >> k & 1) && passes(k)) s.a[in.vec_tmp & 1][k] = s32(std::floor(v[k]));
            } else {
                if (in.vec_result && in.out != 0x1F) { write(run.out[in.out & 15], v, in.vec_mask); run.outputs_written |= 1u << (in.out & 15); }
                if (in.vec_tmp != 0x3F) write(s.r[in.vec_tmp], v, in.vec_mask);
            }
            if (in.cond_update) write(s.cc[in.cond_reg], v, in.vec_mask);
        }
        if (sca_value && in.sca_op != vp::SNOP) {
            if (in.sca_tmp == 0x3F) {
                if (in.out != 0x1F) { write(run.out[in.out & 15], sv, in.sca_mask); run.outputs_written |= 1u << (in.out & 15); }
            } else write(s.r[in.sca_tmp], sv, in.sca_mask);
            if (in.cond_update && in.vec_op == vp::NOP) write(s.cc[in.cond_reg], sv, in.sca_mask);
        }
        if (stop) return "";
        pc = next;
    }
}

// --- fragment programs -------------------------------------------------------------------

namespace {

struct FpState {
    bool alias;
    u8 bytes[64 * 16] = {};            // aliased storage (R<k> = bytes 16k.., H<j> = bytes 8j..)
    float r[64][4] = {}, h[64][4] = {};  // separate views
    float cc[2][4] = {};

    V4 read(const Operand& o) const {
        V4 v{};
        for (int k = 0; k < 4; k++) v[k] = component(o.index, o.half, k);
        return v;
    }
    float component(u32 index, bool half, int k) const {
        if (!alias) return half ? h[index][k] : r[index][k];
        if (half) {
            u16 x;
            std::memcpy(&x, bytes + 8 * index + 2 * k, 2);
            return f16_to_f32(x);
        }
        float f;
        std::memcpy(&f, bytes + 16 * index + 4 * k, 4);
        return f;
    }
    void write(u32 index, bool half, int k, float v) {
        if (!alias) { (half ? h : r)[index][k] = half ? to_half_precision(v) : v; return; }
        if (half) {
            u16 x = f32_to_f16(clamp_half_range(v));
            std::memcpy(bytes + 8 * index + 2 * k, &x, 2);
        } else std::memcpy(bytes + 16 * index + 4 * k, &v, 4);
    }
};

float clamp_prec(float x, u8 mod) {
    switch (mod) {
    case 1: return to_half_precision(x);
    case 2: return std::clamp(x, -2.0f, 2.0f);
    case 3: return std::clamp(x, -1.0f, 1.0f);
    case 4: return std::clamp(x, 0.0f, 1.0f);
    default: return x;
    }
}

} // namespace

std::string run_fp(const FragmentProgram& p, FpRun& run) {
    FpState s;
    s.alias = run.alias;
    // IFE blocks (the HLSL emits the same structure): a false condition goes to the else part (or
    // the end), a true branch that reaches its else address goes on at the end
    struct IfBlock { u32 else_off, end_off; bool in_true; };
    std::vector<IfBlock> ifs;
    auto index_at = [&](u32 off) {
        for (size_t j = 0; j < p.insns.size(); j++)
            if (p.insns[j].offset == off) return j;
        return p.insns.size();
    };
    for (size_t i = 0; i < p.insns.size(); i++) {
        const FpInsn& in = p.insns[i];
        while (!ifs.empty() && in.offset == ifs.back().end_off) ifs.pop_back();
        if (!ifs.empty() && ifs.back().in_true && ifs.back().else_off != ifs.back().end_off && in.offset == ifs.back().else_off) {
            i = index_at(ifs.back().end_off) - 1;  // (the loop's increment lands on the end)
            ifs.pop_back();
            continue;
        }
        if (in.op == fp::IFE) {
            bool taken = false;
            for (int k = 0; k < 4; k++) taken |= in.cond == kCondTrue || cond_passes(s.cc[in.cond_reg][in.cond_swz[k]], in.cond);
            if (taken) ifs.push_back({in.else_off, in.end_off, true});
            else if (in.else_off != in.end_off) { ifs.push_back({in.else_off, in.end_off, false}); i = index_at(in.else_off) - 1; }
            else i = index_at(in.end_off) - 1;
            if (in.end) break;
            continue;
        }
        auto cond_ok = [&](int k) { return in.cond == kCondTrue || cond_passes(s.cc[in.cond_reg][in.cond_swz[k]], in.cond); };
        const Operand& m = in.src[0];
        if (s.alias && in.op == fp::MOV && !in.no_dest && !in.dst_half && !in.saturate && in.prec == 0 && in.scale == 0 &&
            !in.set_cond && m.file == RegFile::Temp && !m.half && !m.neg && !m.abs && !m.prec_mod) {
            // fp32 move of possibly packed fp16 data: the bits are copied (rsx_hlsl.cpp does the same)
            u8 bits[16];
            for (int k = 0; k < 4; k++) std::memcpy(bits + 4 * k, s.bytes + 16 * m.index + 4 * m.swizzle[k], 4);
            for (int k = 0; k < 4; k++)
                if ((in.mask >> k & 1) && cond_ok(k)) std::memcpy(s.bytes + 16 * in.dst + 4 * k, bits + 4 * k, 4);
            run.full_written |= 1ull << in.dst;
            if (in.end) break;
            continue;
        }
        V4 src[3];
        u32 used = fp_sources(in.op);
        for (int k = 0; k < 3; k++) {
            if (!(used >> k & 1)) continue;
            const Operand& o = in.src[k];
            V4 raw{};
            if (o.file == RegFile::Temp) raw = s.read(o);
            else if (o.file == RegFile::Input) std::memcpy(raw.data(), run.attr[o.index & 15], 16);
            else if (o.file == RegFile::Const) std::memcpy(raw.data(), in.constant, 16);
            V4 v = swz(raw.data(), o.swizzle);
            for (float& x : v) {
                if (o.abs) x = std::fabs(x);
                if (o.neg) x = -x;
                x = clamp_prec(x, o.prec_mod);
            }
            src[k] = v;
        }
        const V4 &a = src[0], &b = src[1], &c = src[2];
        V4 v{};
        bool has_result = true;
        switch (in.op) {
        case fp::NOP: case fp::FENCT: case fp::FENCB: has_result = false; break;
        case fp::MOV: v = a; break;
        case fp::MUL: for (int k = 0; k < 4; k++) v[k] = a[k] * b[k]; break;
        case fp::ADD: for (int k = 0; k < 4; k++) v[k] = a[k] + b[k]; break;
        case fp::MAD: for (int k = 0; k < 4; k++) v[k] = mad(a[k], b[k], c[k]); break;
        case fp::DP3: v = splat(dot(a, b, 3)); break;
        case fp::DP4: v = splat(dot(a, b, 4)); break;
        case fp::DP2: v = splat(dot(a, b, 2)); break;
        case fp::DP2A: v = splat(dot(a, b, 2) + c[0]); break;
        case fp::DST: v = {1.0f, a[1] * b[1], a[2], b[3]}; break;
        case fp::MIN: for (int k = 0; k < 4; k++) v[k] = std::fmin(a[k], b[k]); break;
        case fp::MAX: for (int k = 0; k < 4; k++) v[k] = std::fmax(a[k], b[k]); break;
        case fp::SLT: for (int k = 0; k < 4; k++) v[k] = a[k] < b[k] ? 1.0f : 0.0f; break;
        case fp::SGE: for (int k = 0; k < 4; k++) v[k] = a[k] >= b[k] ? 1.0f : 0.0f; break;
        case fp::SLE: for (int k = 0; k < 4; k++) v[k] = a[k] <= b[k] ? 1.0f : 0.0f; break;
        case fp::SGT: for (int k = 0; k < 4; k++) v[k] = a[k] > b[k] ? 1.0f : 0.0f; break;
        case fp::SNE: for (int k = 0; k < 4; k++) v[k] = a[k] != b[k] ? 1.0f : 0.0f; break;
        case fp::SEQ: for (int k = 0; k < 4; k++) v[k] = a[k] == b[k] ? 1.0f : 0.0f; break;
        case fp::SFL: v = splat(0); break;
        case fp::STR: v = splat(1); break;
        case fp::DDX: case fp::DDY: v = splat(0); break;  // (one pixel: no neighbours; rsx_hlsl.cpp)
        case fp::FRC: for (int k = 0; k < 4; k++) v[k] = a[k] - std::floor(a[k]); break;
        case fp::FLR: for (int k = 0; k < 4; k++) v[k] = std::floor(a[k]); break;
        case fp::RCP: v = splat(1.0f / a[0]); break;
        case fp::RSQ: v = splat(rsq(a[0])); break;
        case fp::EX2: v = splat(std::exp2(a[0])); break;
        case fp::LG2: v = splat(lg2(a[0])); break;
        case fp::SIN: v = splat(std::sin(a[0])); break;
        case fp::COS: v = splat(std::cos(a[0])); break;
        case fp::POW: v = splat(std::exp2(b[0] * lg2(a[0]))); break;
        case fp::LRP: for (int k = 0; k < 4; k++) v[k] = a[k] * b[k] + (1.0f - a[k]) * c[k]; break;
        case fp::NRM: {
            float l = rsq(dot(a, a, 3));
            v = {a[0] * l, a[1] * l, a[2] * l, a[2] * l};
            break;
        }
        case fp::DIV: for (int k = 0; k < 4; k++) v[k] = a[k] / b[0]; break;
        case fp::DIVSQ: for (int k = 0; k < 4; k++) v[k] = a[k] * rsq(b[0]); break;
        // LIF (Heavenly Sword): lighting coefficients, (1, s.y, s.y > 0 ? 2^s.w : 0, 1) (RPCS3's decompiler)
        case fp::LIF: v = {1.0f, a[1], a[1] > 0.0f ? std::exp2(a[3]) : 0.0f, 1.0f}; break;
        // Pack / unpack (Killzone 2; rsx_hlsl.cpp kPackHelpers): x in the low bits, the word in every component
        case fp::PK2: v = splat(std::bit_cast<float>(u32(f32_to_f16(clamp_half_range(a[0]))) | u32(f32_to_f16(clamp_half_range(a[1]))) << 16)); break;
        case fp::PK16: v = splat(std::bit_cast<float>(pack_unorm(a[0], 65535.0f) | pack_unorm(a[1], 65535.0f) << 16)); break;
        case fp::PKB: v = splat(std::bit_cast<float>(pack_unorm(a[0], 255.0f) | pack_unorm(a[1], 255.0f) << 8 |
                                                     pack_unorm(a[2], 255.0f) << 16 | pack_unorm(a[3], 255.0f) << 24)); break;
        case fp::PK4: v = splat(std::bit_cast<float>(pack_snorm8(a[0]) | pack_snorm8(a[1]) << 8 | pack_snorm8(a[2]) << 16 |
                                                     pack_snorm8(a[3]) << 24)); break;
        case fp::UP2: {
            u32 u = std::bit_cast<u32>(a[0]);
            float x = f16_to_f32(u16(u)), y = f16_to_f32(u16(u >> 16));
            v = {x, y, x, y};
            break;
        }
        case fp::UP16: {
            u32 u = std::bit_cast<u32>(a[0]);
            float x = float(u & 0xFFFF) / 65535.0f, y = float(u >> 16) / 65535.0f;
            v = {x, y, x, y};
            break;
        }
        case fp::UPB: {
            u32 u = std::bit_cast<u32>(a[0]);
            for (int k = 0; k < 4; k++) v[k] = float((u >> (8 * k)) & 0xFF) / 255.0f;
            break;
        }
        case fp::UP4: {
            u32 u = std::bit_cast<u32>(a[0]);
            for (int k = 0; k < 4; k++) v[k] = float(s8(u8(u >> (8 * k)))) / 127.0f;
            break;
        }
        case fp::TEX: case fp::TXP: case fp::TXL: case fp::TXB: {
            if (!run.sample) return "texture fetch without a sampler";
            float coord[4] = {a[0], a[1], a[2], a[3]};
            if (in.op == fp::TXP)
                for (int k = 0; k < 3; k++) coord[k] /= a[3];
            run.sample(in.tex_num, coord, in.op == fp::TXL || in.op == fp::TXB ? b[0] : 0.0f, v.data());
            if (in.bx2)
                for (float& f : v) f = f * 2.0f - 1.0f;
            break;
        }
        case fp::KIL: {
            has_result = false;
            bool kill = false;
            for (int k = 0; k < 4; k++) kill |= cond_ok(k);
            if (kill) { run.killed = true; return ""; }
            break;
        }
        default: return "unsupported opcode in the interpreter";
        }
        if (has_result) {
            static const float scales[8] = {1, 2, 4, 8, 1, 0.5f, 0.25f, 0.125f};
            for (float& f : v) {
                f *= scales[in.scale];
                if (in.saturate) f = std::clamp(f, 0.0f, 1.0f);
                else if (in.prec == 2) f = std::clamp(f, -2.0f, 2.0f);
                else if (in.prec == 3) f = std::clamp(f, -1.0f, 1.0f);
                if (in.prec == 1) f = to_half_precision(f);
            }
            for (int k = 0; k < 4; k++) {
                if (!(in.mask >> k & 1) || !cond_ok(k)) continue;
                // (a packed word, or a plain move of one, is a bit container: NaN patterns there are data)
                if (std::isnan(v[k]) && !bit_container(in)) run.nonfinite = true;
                if (!in.no_dest) s.write(in.dst, in.dst_half, k, v[k]);
                if (in.set_cond) s.cc[in.cond_mod_reg][k] = in.dst_half ? to_half_precision(v[k]) : v[k];
            }
            if (!in.no_dest) (in.dst_half ? run.half_written : run.full_written) |= 1ull << in.dst;
        }
        if (in.end) break;
    }
    for (u32 i = 0; i < 64; i++)
        for (int k = 0; k < 4; k++) {
            run.full[i][k] = s.component(i, false, k);
            run.half[i][k] = s.component(i, true, k);
        }
    return "";
}

} // namespace rfom::rsx

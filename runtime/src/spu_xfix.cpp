// Out-of-line extended-range fix-ups of the recompiled SPU float helpers (spu_recomp.hpp, 2026-11-05): the lanes whose
// host result (or input) has exponent 255, redone with the SPU's semantics (spu_xfloat.hpp). The same code the helpers
// inlined before, shared by every call site; compiled with strict FP like the generated code (CMakeLists.txt).
#include <rfom/spu_recomp.hpp>
#include <cfloat>

namespace rfom::spu::rc {

extern "C" RFOM_XF_COLD m128 rfom_spu_xf_fix(m128 h, const v128& x, const v128& y, const v128& z, int op) {
    v128 r = V(h);
    for (int k = 0; k < 4; k++) {
        if (!xf::special(r.w[k])) continue;
        switch (op) {
        case kXfAdd: r.w[k] = xf::add(x.w[k], y.w[k]); break;
        case kXfSub: r.w[k] = xf::sub(x.w[k], y.w[k]); break;
        case kXfMul: r.w[k] = xf::mul(x.w[k], y.w[k]); break;
        case kXfMadd: r.w[k] = xf::madd(x.w[k], y.w[k], z.w[k]); break;
        case kXfMsub: r.w[k] = xf::msub(x.w[k], y.w[k], z.w[k]); break;
        default: r.w[k] = xf::nmsub(x.w[k], y.w[k], z.w[k]); break;
        }
    }
    return F(r);
}

extern "C" RFOM_XF_COLD m128 rfom_spu_frest_special(const v128& x) {
    v128 r;
    for (int k = 0; k < 4; k++)
        r.w[k] = xf::special(x.w[k]) ? xf::recip(x.w[k]) : std::bit_cast<u32>(x.f[k] == 0.0f ? std::copysign(FLT_MAX, x.f[k]) : 1.0f / x.f[k]);
    return F(r);
}

extern "C" RFOM_XF_COLD m128 rfom_spu_frsqest_special(const v128& x) {
    v128 r;
    for (int k = 0; k < 4; k++) {
        const f32 a = std::fabs(x.f[k]);
        r.w[k] = xf::special(x.w[k]) ? xf::rsqrt(x.w[k]) : std::bit_cast<u32>(a == 0.0f ? FLT_MAX : 1.0f / std::sqrt(a));
    }
    return F(r);
}

}  // namespace rfom::spu::rc

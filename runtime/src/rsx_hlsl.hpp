// HLSL generation for decoded NV40 programs (semantics: rsx_program_interp.cpp). The output
// is a function plus the helpers it needs; the caller supplies the environment:
//   vertex:   float4 rsx_vc(int index)  (vertex constants; 0 outside 0..467),
//             uint rsx_branch_bits;     generates  void rsx_vp(float4 v[16], out float4 o[16])
//   fragment: float4 rsx_fc(uint slot)  (inline constants, in program order),
//             float4 rsx_tex(uint unit, float4 coord, float lod, uint mode)  (mode 0 TEX/TXP, 1 TXL, 2 TXB),
//             void rsx_kill()           (discard; the function returns after it),
//             RSX_OUT_FULL(k, value) / RSX_OUT_HALF(k, value)  (epilogue: final registers)
//             generates  void rsx_fp(float4 f[16])
// Plain SM 5.1 HLSL without FXC-only constructs, so DXC / SM 6 can compile it too.
#pragma once
#include "rsx_program.hpp"
#include <string>

namespace rfom::rsx {

// branch_bits: TRANSFORM_BRANCH_BITS of the draw (part of the shader key for programs with
// branches; they are compiled for that path when no branch tests a condition code), or -1.
std::string hlsl_vp(const VertexProgram& p, s64 branch_bits = -1);
// alias: byte-exact R/H aliasing (FragmentProgram::alias_reads > 0)
// fp32: half precision computed in fp32 (RFOM_FP32_SHADING; ignored with alias)
std::string hlsl_fp(const FragmentProgram& p, bool alias, bool fp32 = false);

} // namespace rfom::rsx

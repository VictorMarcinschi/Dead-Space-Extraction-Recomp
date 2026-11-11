// RFOM_RTREFLECT: one direction of the separable blur of the traced reflection grid (compiled by
// DXC at build time with the other ray-tracing shaders: same root signature, t0 / t1 unused). The
// input is premultiplied (rgb x weight, weight), so traced and untraced cells (the game's look-up)
// blend smoothly instead of alternating, and the rippled hits lose their per-pixel noise. Unknown
// cells (weight < 0: no water of this frame yet) are left out and the taps renormalised; a cell
// with no known tap stays unknown.
Texture2D<float4> src : register(t2);
RWTexture2D<float4> dst : register(u0);
cbuffer Blur : register(b0) {
    int4 size;  // xy: cells, zw: the step between taps (cells)
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    int2 q = int2(id.xy);
    if (any(q >= size.xy)) return;
    static const float k[5] = {0.2270270, 0.1945946, 0.1216216, 0.0540541, 0.0162162};  // (9-tap Gaussian)
    float4 t = src.Load(int3(q, 0));
    float4 a = t.a >= 0.0 ? t * k[0] : float4(0.0, 0.0, 0.0, 0.0);
    float n = t.a >= 0.0 ? k[0] : 0.0;
    [unroll] for (int i = 1; i < 5; i++) {
        int2 o = size.zw * i;
        float4 u = src.Load(int3(clamp(q + o, int2(0, 0), size.xy - 1), 0));
        float4 v = src.Load(int3(clamp(q - o, int2(0, 0), size.xy - 1), 0));
        if (u.a >= 0.0) { a += u * k[i]; n += k[i]; }
        if (v.a >= 0.0) { a += v * k[i]; n += k[i]; }
    }
    dst[q] = n > 0.0 ? a / n : float4(0.0, 0.0, 0.0, -1.0);
}

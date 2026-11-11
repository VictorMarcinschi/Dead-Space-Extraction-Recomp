// RFOM_RTAO: ray-traced ambient occlusion (compiled by DXC at build time: cs_6_5, inline ray
// queries). The scene is the frame's opaque scene geometry as the game's own vertex programs
// placed it (rsx_d3d12.cpp: each scene draw's vertex shader stores its clip position), in the
// space (clip x, clip y, clip w) = (P00 x, P11 y, z) of view space: a linear map of view space,
// so rays are traced there with origin and direction mapped the same way (t is unchanged).
// Output as the SSAO occlusion pass: (occlusion term, view z) per pixel of the AO grid, blurred
// and applied by the SSAO passes.
RaytracingAccelerationStructure scene : register(t0);
Texture2D<float> depth : register(t1);
RWTexture2D<float2> ao_out : register(u0);
cbuffer Rtao : register(b0) {
    int4 size;    // xy: AO grid, zw: depth surface (GPU pixels)
    float4 proj;  // P00, P11, P22, P23 (view z = P23 / (depth - P22))
    float4 prm;   // x: ray length (world units), y: contrast exponent, z: farthest pixel shaded, w: nearest hit counted
    uint4 misc;   // x: rays per pixel
};

float lin(float d) { return proj.w / (d - proj.z); }
// The first-person weapon and arms are drawn with their own projection: in this space they sit
// where they show on screen, not in the world, so pixels nearer than this keep no occlusion and
// rays pass through anything that near the eye (R2: the gun darkened the floor beside it).
static const float kNearest = 1.0;
float3 vpos(float2 uv)
{
    int2 q = clamp(int2(uv * float2(size.zw)), int2(0, 0), size.zw - 1);
    float z = lin(depth.Load(int3(q, 0)));
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return float3(ndc * z / proj.xy, z);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(size.xy))) return;
    float2 px = 1.0 / float2(size.xy);
    float2 uv = (float2(id.xy) + 0.5) * px;
    float3 p = vpos(uv);
    if (!(p.z > 0.0) || p.z > prm.z || !all(abs(p) < 1e30)) { ao_out[id.xy] = float2(1.0, 1e6); return; }
    if (p.z < kNearest) { ao_out[id.xy] = float2(1.0, p.z); return; }
    // normal from the nearer neighbours (as SSAO)
    float3 l = vpos(uv - float2(px.x, 0.0)), r = vpos(uv + float2(px.x, 0.0));
    float3 u = vpos(uv - float2(0.0, px.y)), b = vpos(uv + float2(0.0, px.y));
    float3 dx = abs(r.z - p.z) < abs(p.z - l.z) ? r - p : p - l;
    float3 dy = abs(b.z - p.z) < abs(p.z - u.z) ? b - p : p - u;
    float3 n = normalize(cross(dx, dy));
    if (dot(n, p) > 0.0) n = -n;
    float3 t = normalize(abs(n.z) < 0.9 ? cross(n, float3(0.0, 0.0, 1.0)) : cross(n, float3(1.0, 0.0, 0.0)));
    float3 bt = cross(n, t);
    // per-pixel rotation of a stratified cosine-weighted set (fixed per pixel: the blur averages it)
    float g = frac(52.9829189 * frac(dot(float2(id.xy), float2(0.06711056, 0.00583715))));
    float h = frac(52.9829189 * frac(dot(float2(id.yx) + 17.0, float2(0.06711056, 0.00583715))));
    const float3 S = float3(proj.x, proj.y, 1.0);
    // start just off the surface: the depth sample and the triangle differ by up to a pixel's span
    float3 o = (p + n * (0.002 * p.z + 0.005)) * S;
    float R = prm.x;
    uint N = max(misc.x, 1u);
    float occ = 0.0;
    [loop] for (uint i = 0u; i < N; i++) {
        float u1 = (float(i) + g) / float(N);
        float a = 6.2831853 * frac(h + float(i) * 0.618034);
        float s = sqrt(u1);
        float3 d = t * (s * cos(a)) + bt * (s * sin(a)) + n * sqrt(max(0.0, 1.0 - u1));
        RayDesc ray;
        ray.Origin = o;
        ray.Direction = d * S;
        // (not the first few centimetres: overlays and road slabs a hair above the ground turned
        // their edges into black lines)
        ray.TMin = prm.w;
        ray.TMax = R;
        RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
        q.TraceRayInline(scene, RAY_FLAG_NONE, 0xFF, ray);
        while (q.Proceed())  // (every hit a candidate: those nearer than kNearest to the eye do not count)
            if ((ray.Origin + ray.Direction * q.CandidateTriangleRayT()).z >= kNearest) q.CommitNonOpaqueTriangleHit();
        if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
            float f = q.CommittedRayT() / R;
            occ += 1.0 - f * f;
        }
    }
    ao_out[id.xy] = float2(pow(saturate(1.0 - occ / float(N)), prm.y), p.z);
}

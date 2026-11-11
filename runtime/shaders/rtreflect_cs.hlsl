// RFOM_RTREFLECT: ray-traced water reflections (compiled by DXC at build time: cs_6_5, inline ray
// queries). The scene is the frame's opaque scene geometry in the space (clip x, clip y, clip w) of
// view space, as for RFOM_RTAO (rtao_cs.hlsl). `rays` holds, per pixel of the water, the reflection
// vector in view space (octahedral, xy; the water program's own rippled reflection, rsx_d3d12.cpp),
// the stamp of the water draw that wrote it (z) and the pixel's clip w (0: no reflection); the
// pixel's position follows from its screen position. One thread per cell of a grid (one logical
// pixel at 1x: AA samples and RFOM_RES_SCALE pixels share a ray, the result is blurred anyway)
// traces the cell's first pixel if the current draw wrote it, marks cells written in an earlier
// frame unknown (weight -1: water patches drawn later this frame, or no water; the blur and the
// look-up leave them out, else every patch's reflection faded towards its edges and the patch
// borders showed as seams) and leaves the earlier draws' of this frame. A hit that is on screen, faces the eye and is
// not hidden takes its colour from the frame (the scene before the water); the rest (misses: sky or
// culled geometry, hits off screen, behind something or nearer than the first-person weapon) keep
// the game's look-up (weight 0).
RaytracingAccelerationStructure scene : register(t0);
Texture2D<float4> rays : register(t1);
Texture2D<float> depth : register(t2);    // the scene's depth
Texture2D<float4> colour : register(t3);  // the scene's colour
RWTexture2D<float4> refl : register(u0);  // per cell: rgb = the hit's colour x a, a = its weight
cbuffer Rtr : register(b0) {
    int4 size;    // xy: cells, zw: surface pixels per cell
    float4 proj;  // x: P22, y: P23 (view z = P23 / (depth - P22)), z: depth tolerance (share of the distance), w: nearest hit (view z)
    float4 prm;   // x: longest ray (world units), y: nearest hit along the ray, z: screen-edge fade (share of the screen),
                  // w: strength (the most a hit replaces of the game's look-up)
    float4 cam;   // x: P00, y: P11, z: this draw's stamp, w: the frame's first stamp
    int4 misc;    // xy: surface pixels, z: debug view, w: 1 = structures built
};

float lin(float d) { return proj.y / (d - proj.x); }
// the scene's position at a pixel, in the tracing space
float3 at(int2 p)
{
    p = clamp(p, int2(0, 0), misc.xy - 1);
    float z = lin(depth.Load(int3(p, 0)));
    float2 ndc = float2((float(p.x) + 0.5) / float(misc.x) * 2.0 - 1.0, 1.0 - (float(p.y) + 0.5) / float(misc.y) * 2.0);
    return float3(ndc * z, z);
}
// the neighbour step on the same surface: the nearer of the two in depth
float3 step_of(float3 c, float3 a, float3 b) { return abs(b.z - c.z) < abs(c.z - a.z) ? b - c : c - a; }
float3 unoct(float2 e)
{
    float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0) n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return normalize(n);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    int2 c = int2(id.xy);
    if (any(c >= size.xy)) return;
    int2 q = min(c * size.zw, misc.xy - 1);
    float4 r = rays.Load(int3(q, 0));
    if (r.z != cam.z) {  // another draw's: this frame's stays, an older frame's goes
        if (r.z < cam.w) refl[c] = float4(0.0, 0.0, 0.0, -1.0);
        return;
    }
    if (!(r.w > 0.0) || misc.w == 0) { refl[c] = float4(0.0, 0.0, 0.0, 0.0); return; }
    float3 d = unoct(r.xy) * float3(cam.xy, 1.0);  // view space -> the tracing space
    if (misc.z == 2) { refl[c] = float4(normalize(d) * 0.5 + 0.5, 1.0); return; }  // RFOM_RTREFLECT_DEBUG=2: the ray
    float2 ndc = float2((float(q.x) + 0.5) / float(misc.x) * 2.0 - 1.0, 1.0 - (float(q.y) + 0.5) / float(misc.y) * 2.0);
    RayDesc ray;
    ray.Origin = float3(ndc * r.w, r.w);
    ray.Direction = d;
    ray.TMin = prm.y;
    ray.TMax = prm.x;
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> rq;
    rq.TraceRayInline(scene, RAY_FLAG_NONE, 0xFF, ray);
    while (rq.Proceed())  // (the first-person weapon, nearer than proj.w to the eye, does not block)
        if ((ray.Origin + ray.Direction * rq.CandidateTriangleRayT()).z >= proj.w) rq.CommitNonOpaqueTriangleHit();
    // RFOM_RTREFLECT_DEBUG=1: green = the hit's colour used, red = hidden on screen or facing away,
    // blue = off screen, behind the eye or the weapon, black = no hit
    const bool dbg = misc.z == 1;
    if (rq.CommittedStatus() != COMMITTED_TRIANGLE_HIT) { refl[c] = dbg ? float4(0.0, 0.0, 0.0, 1.0) : float4(0.0, 0.0, 0.0, 0.0); return; }
    float3 h = ray.Origin + ray.Direction * rq.CommittedRayT();
    float2 uv = float2(h.x / h.z * 0.5 + 0.5, 0.5 - h.y / h.z * 0.5);
    if (misc.z == 3) { refl[c] = float4(saturate(uv), saturate(rq.CommittedRayT() / 20.0), 1.0); return; }  // =3: where it lands, distance / 20
    if (!(h.z > proj.w) || any(uv < 0.0) || any(uv > 1.0)) { refl[c] = dbg ? float4(0.0, 0.0, 1.0, 1.0) : float4(0.0, 0.0, 0.0, 0.0); return; }
    int2 hq = min(int2(uv * float2(misc.xy)), misc.xy - 1);
    float z = lin(depth.Load(int3(hq, 0)));
    bool shown = abs(z - h.z) <= proj.z * h.z + 0.05;
    // the screen shows the side of a surface that faces the eye: a ray reaching it from behind (the
    // underside of a walkway seen from above) found a point whose colour the frame does not have
    // (sign tests survive the linear map from view space: its determinant is positive)
    if (shown) {
        float3 c0 = at(hq);
        float3 n = cross(step_of(c0, at(hq - int2(1, 0)), at(hq + int2(1, 0))), step_of(c0, at(hq - int2(0, 1)), at(hq + int2(0, 1))));
        if (dot(n, c0) > 0.0) n = -n;
        shown = dot(n, ray.Direction) < 0.0;
    }
    if (!shown) { refl[c] = dbg ? float4(1.0, 0.0, 0.0, 1.0) : float4(0.0, 0.0, 0.0, 0.0); return; }
    float3 col = colour.Load(int3(hq, 0)).rgb;
    if (dbg) { refl[c] = float4(col.r * 0.25, 0.5 + col.g * 0.5, col.b * 0.25, 1.0); return; }
    float2 e = min(uv, 1.0 - uv);
    float wt = saturate(min(e.x, e.y) / max(prm.z, 1e-4)) * prm.w;
    refl[c] = float4(col * wt, wt);  // (premultiplied: the blur passes average both)
}

// RFOM_RTSHADOW: ray-traced dynamic shadows (compiled by DXC at build time: cs_6_5, inline ray
// queries). The casters are the draws the game rendered into one shadow map, stored by their vertex
// shaders in the map's texture space (u, v, depth: rsx_d3d12.cpp; cut-outs also their alpha
// look-up's coordinate, tested per candidate hit: cut_passes); `coord` holds each pixel's
// position in that space as the light pass's own program computes it (its shadow look-ups' average
// coordinate, w = 1; w = 0: the pass did not reach the pixel). The light lies toward depth 0 along
// -depth in this space (orthographic maps: a direction; perspective ones: the centre of projection,
// which this space puts at depth -infinity along every ray), so one ray per pixel along -depth from
// the pixel to the map's near plane finds whether a caster is in between. The space is an affine
// (orthographic) or projective map of the world: straight lines and triangles stay what they are.
// Output: (visibility, 1 = the pass keeps the game's own look-up here). The first-person weapon
// and arms (nearer than `near`) keep it: their depth comes from the viewmodel's own projection, so
// their position in the map is only roughly right, and an exact ray finds the arm's own geometry
// in front of the hand (the game's soft look-up and bias show a gradient there).
RaytracingAccelerationStructure casters : register(t0);
Texture2D<float4> coord : register(t1);
Texture2D<float> depth : register(t2);  // the pass's depth surface (the scene's)
RWTexture2D<unorm float2> vis : register(u0);
cbuffer Rts : register(b0) {
    int4 size;    // xy: the pass's pixels, z: rays per pixel, w: debug view
    float4 prm;   // x: constant bias (depth units), y: slope factor (per map texel), z: 1 / map width,
                  // w: softness (rays spread by this much u / v per unit of depth)
    float4 proj;  // x: P22, y: P23 (view z = P23 / (depth - P22)), z: nearest view z traced (0: all),
                  // w: contact range (casters nearer than this past the start offset: the game's look-up)
    float4 mapsc; // xy: map coordinate -> the map texture's (its size class)
};
Texture2D<float> smap : register(t3);  // the game's map itself

// Cut-out casters (alpha-tested draws into the map: foliage, fences, grates) are non-opaque
// geometries: a candidate hit interpolates the caster's alpha look-up coordinate and fade from the
// vertex store's second region, samples its texture (level 0) and runs the draw's alpha test.
struct Geo {
    uint base;    // the draw's first vertex slot
    uint ib;      // byte offset of its indices (relative to that slot)
    uint tex;     // its texture in `cut_tex` (~0: none, counts as solid)
    uint remap;   // TEXTURE_CONTROL1 (the alpha channel's source)
    uint layout;  // texel channels -> RSX A R G B, as rsx_remap
    uint biased;  // x * 2 - 1 on these channels (bits 0-3: A R G B)
    uint func;    // alpha test (GL compare function)
    uint quant;   // 1: the stored alpha (clamped, 8 bits)
    float ref;
    float sx, sy; // coordinate scale (unnormalized textures)
    float pad;
};
StructuredBuffer<Geo> geo : register(t0, space1);
ByteAddressBuffer indices : register(t1, space1);
ByteAddressBuffer cut_uv : register(t2, space1);  // (u, v, fade) per vertex slot
Texture2D<float4> cut_tex[64] : register(t0, space2);
SamplerState cut_smp : register(s0);

bool cut_passes(uint g, uint prim, float2 b)
{
    Geo e = geo[g];
    if (e.tex == 0xFFFFFFFFu) return true;
    uint3 i = indices.Load3(e.ib + prim * 12u);
    float3 a0 = asfloat(cut_uv.Load3((e.base + i.x) * 12u)), a1 = asfloat(cut_uv.Load3((e.base + i.y) * 12u)),
           a2 = asfloat(cut_uv.Load3((e.base + i.z) * 12u));
    float3 t = a0 * (1.0 - b.x - b.y) + a1 * b.x + a2 * b.y;
    float4 c = cut_tex[NonUniformResourceIndex(e.tex)].SampleLevel(cut_smp, t.xy * float2(e.sx, e.sy), 0.0);
    float4 argb = e.layout == 1u ? c.rrrr : e.layout == 2u ? float4(c.g, c.r, c.g, c.r) : e.layout == 3u ? float4(c.r, 1.0, c.r, 1.0) : float4(c.a, c.r, c.g, c.b);
    [unroll] for (uint k = 0u; k < 4u; k++) if ((e.biased >> k) & 1u) argb[k] = argb[k] * 2.0 - 1.0;
    uint sel = e.remap & 3u, ctl = (e.remap >> 8) & 3u;
    float al = (ctl == 2u ? argb[sel] : ctl == 1u ? 1.0 : 0.0) * t.z;
    if (e.quant != 0u) al = round(saturate(al) * 255.0) / 255.0;
    uint f = e.func;
    float r = e.ref;
    return f == 0x200u ? false : f == 0x201u ? al < r : f == 0x202u ? al == r : f == 0x203u ? al <= r :
           f == 0x204u ? al > r : f == 0x205u ? al != r : f == 0x206u ? al >= r : true;
}

float4 at(int2 q) { return coord.Load(int3(clamp(q, int2(0, 0), size.xy - 1), 0)); }

// one ray toward the light: true when no caster is in between
bool ray_lit(float3 o, float3 dir, float tmin, float tmax)
{
    RayDesc ray;
    ray.Origin = o;
    ray.Direction = dir;
    ray.TMin = tmin;
    ray.TMax = tmax;
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> rq;
    rq.TraceRayInline(casters, RAY_FLAG_NONE, 0xFF, ray);
    while (rq.Proceed())
        if (rq.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            cut_passes(rq.CandidateGeometryIndex(), rq.CandidatePrimitiveIndex(), rq.CandidateTriangleBarycentrics()))
            rq.CommitNonOpaqueTriangleHit();
    return rq.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
}

// the neighbour step on the same surface: the nearer of the two in depth (as the normals of RTAO)
float3 step_of(float4 c, float4 a, float4 b)
{
    bool ua = a.w > 0.0, ub = b.w > 0.0;
    if (!ua && !ub) return float3(0.0, 0.0, 0.0);
    if (ub && (!ua || abs(b.z - c.z) < abs(c.z - a.z))) return b.xyz - c.xyz;
    return c.xyz - a.xyz;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    int2 q = int2(id.xy);
    if (any(q >= size.xy)) return;
    float4 c = at(q);
    if (!(c.w > 0.0)) { vis[q] = float2(1.0, 0.0); return; }
    if (proj.z > 0.0) {
        float z = proj.y / (depth.Load(int3(q, 0)) - proj.x);
        if (z > 0.0 && z < proj.z) { vis[q] = float2(1.0, 1.0); return; }
    }
    if (size.w > 0 && size.w < 4) { vis[q] = float2(saturate(c[size.w - 1]), 0.0); return; }  // RFOM_RTSHADOW_DEBUG: u / v / depth
    // the surface's depth slope in the map: a sloped receiver needs a larger start offset (its
    // depth from the screen and the caster triangles differ by up to a pixel's span, more where
    // the caster mesh is coarser), as the game's slope-scaled polygon offset does for its map
    float3 dx = step_of(c, at(q - int2(1, 0)), at(q + int2(1, 0)));
    float3 dy = step_of(c, at(q - int2(0, 1)), at(q + int2(0, 1)));
    float3 n = cross(dx, dy);
    float slope = abs(n.z) > 1e-20 ? min(length(n.xy) / abs(n.z), 1e3) : 1e3;
    float tmin = prm.x + prm.y * prm.z * slope;
    if (c.z <= tmin) { vis[q] = float2(1.0, 0.0); return; }
    // A caster this near (proj.w, map depth units) is the receiver's own neighbourhood: on smooth
    // low-polygon meshes rays leaving one flat triangle near the terminator hit the next ones, so
    // the exact shadow showed the facets (the main menu's face). There the game's own soft,
    // biased look-up stays; casters further away are traced as before.
    // (the range grows with the receiver's slope to the light: faces toward the light, e.g. the
    // floor under the storeroom's slats, keep their exact contact shadows; grazing ones, where
    // the facets showed, get the full range)
    const float contact = proj.w * saturate((slope - 0.25) * 1.0);
    if (contact > 0.0) {
        // the game's map: its nearest caster this little in front of the receiver (beyond the
        // constant bias: not the receiver itself) is the same object's own surface
        uint mw, mh;
        smap.GetDimensions(mw, mh);
        float dm = smap.Load(int3(clamp(int2(c.xy * mapsc.xy * float2(mw, mh)), int2(0, 0), int2(mw, mh) - 1), 0));
        float occ = c.z - dm;
        if (occ > prm.x && occ < contact) { vis[q] = float2(1.0, 1.0); return; }
        RayDesc near_ray;
        near_ray.Origin = c.xyz;
        near_ray.Direction = float3(0.0, 0.0, -1.0);
        near_ray.TMin = tmin;
        near_ray.TMax = min(c.z, tmin + contact);
        RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> nq;
        nq.TraceRayInline(casters, RAY_FLAG_NONE, 0xFF, near_ray);
        while (nq.Proceed())
            if (nq.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
                cut_passes(nq.CandidateGeometryIndex(), nq.CandidatePrimitiveIndex(), nq.CandidateTriangleBarycentrics()))
                nq.CommitNonOpaqueTriangleHit();
        if (nq.CommittedStatus() == COMMITTED_TRIANGLE_HIT) { vis[q] = float2(1.0, 1.0); return; }
    }
    // rays toward points of the light's disc (a per-pixel rotated spiral; one ray: its centre),
    // each running until it reaches depth 0 (t counts depth: the direction's z is -1)
    uint rays = uint(max(size.z, 1));
    float rot = 6.2831853 * frac(52.9829189 * frac(dot(float2(q), float2(0.06711056, 0.00583715))));
    // soft shadows: two probe rays from opposite edges of the disc first; when they agree the pixel
    // is fully lit or fully shadowed (most of the screen) and the other rays are skipped, so only
    // the penumbra pays for all of them
    if (rays > 2u && prm.w > 0.0 && size.w != 4) {
        float r = 0.85 * prm.w;
        bool a = ray_lit(c.xyz, float3(cos(rot) * r, sin(rot) * r, -1.0), tmin, c.z);
        bool b = ray_lit(c.xyz, float3(-cos(rot) * r, -sin(rot) * r, -1.0), tmin, c.z);
        if (a == b) { vis[q] = float2(a ? 1.0 : 0.0, 0.0); return; }
    }
    float lit = 0.0;
    [loop] for (uint i = 0u; i < rays; i++) {
        float r = rays > 1u ? sqrt((float(i) + 0.5) / float(rays)) * prm.w : 0.0;
        float a = rot + float(i) * 2.3999632;
        RayDesc ray;
        ray.Origin = c.xyz;
        ray.Direction = float3(cos(a) * r, sin(a) * r, -1.0);
        ray.TMin = tmin;
        ray.TMax = c.z;
        RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> rq;
        rq.TraceRayInline(casters, RAY_FLAG_NONE, 0xFF, ray);
        while (rq.Proceed())
            if (rq.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
                cut_passes(rq.CandidateGeometryIndex(), rq.CandidatePrimitiveIndex(), rq.CandidateTriangleBarycentrics()))
                rq.CommitNonOpaqueTriangleHit();
        if (rq.CommittedStatus() != COMMITTED_TRIANGLE_HIT) lit += 1.0;
        else if (size.w == 4 && i == 0u) { vis[q] = float2(float(rq.CommittedGeometryIndex() + 1u) / 32.0, 0.0); return; }  // debug: which caster draw
    }
    vis[q] = float2(lit / float(rays), 0.0);
}

/*
* The software ray tracing kernel: one ray against the scene's top level (cluster LOD's cells and the moving
* instances' BVHs, see ClusterBVH_D3D12.cpp and SoftwareRT_D3D12.cpp), and a hit's shading inputs from the
* attributes baked per cluster triangle (ClusterBakeRGS.hlsl).
*
* It is written for Direct3D 11 class hardware: shader model 5.0 constructs only, four buffers and no textures.
* It declares no resources itself. The including file binds them and says how they are read:
*
*   SWK_TOP4(i)          float4: the i'th float4 of the top level buffer
*   SWK_NODE4(i)         float4: the i'th float4 of the BVH arena's nodes (5 per CWBVH8 node)
*   SWK_TRI4(i)          float4: the i'th float4 of the BVH arena's triangles (3 per triangle)
*   SWK_ATTR4(a)         uint4:  4 words of the baked attributes from byte address a
*   SWK_ATTR2(a)         uint2:  2 words from byte address a
*   SWK_DITHER(tri)      float:  a threshold in [0, 1) for a stochastic alpha test, new for every call
*   SWK_ALPHA_MODE       alpha tested triangles: 1 the baked coverage as the probability of a hit (dithered),
*                        2 a hit where the baked coverage is a half or more, 3 always a hit,
*                        0 the including file's own test: SWK_ALPHA_TEXTURED(instance, geometry, tri, bary), bool
*
* Top level buffer: float4 0 is a header (x: unused here, y: the root node or ~0u, z: the first record's float4,
* w: the first live word's float4); then 2 float4s per node (min, first child or first record; max, record
* count: 0 for an interior node, whose children are first and first + 1); then 4 per record: 3 world to BVH
* space rows, and (build id, instance, flags, BVH root node). Flags: 1 mirrored, 2 culled, 4 the triangles carry
* their own instance and mirroring (a cell: several instances' triangles in one BVH). Then the live words, one
* per scene instance: the id of the cell build that holds the instance as it is now. The cells are a cache that
* lags the scene: a cell's triangle counts only if its instance's live word is the cell's build id, so an instance
* that has started to move, has gone, or rests somewhere new leaves the rays' scene the frame it happens. Flag 8
* marks the cells that hold such an instance this frame: only their triangles are checked.
*
* Triangles: (v2 - v0, instance), (v1 - v0, primitive | flags), (v0, cluster triangle).
*/

#ifndef SW_KERNEL_HLSL
#define SW_KERNEL_HLSL

#ifndef SWK_ALPHA_MODE
#define SWK_ALPHA_MODE 1
#endif

#ifndef SWK_STACK_SIZE
#define SWK_STACK_SIZE       48 // a CWBVH8's node groups; a full stack drops the push (those nodes go unvisited)
#endif
#ifndef SWK_STATS
#define SWK_STATS 0 // 1: count the work of the traces since the counters were last cleared (the debug view's)
#endif
#if SWK_STATS
static uint g_SWKStatNodes = 0, g_SWKStatTris = 0, g_SWKStatEntries = 0, g_SWKStatTop = 0, g_SWKStatTraces = 0;
#endif
#ifndef SWK_TOP_STACK_SIZE
#define SWK_TOP_STACK_SIZE   32
#endif
#define SWK_TRI_OPAQUE       0x80000000u
#define SWK_TRI_MIRRORED     0x40000000u
#define SWK_TRI_PRIMITIVE    0x3FFFFFFFu
#define SWK_RECORD_MIRRORED  1u
#define SWK_RECORD_CULLED    2u
#define SWK_RECORD_CELL      4u
#define SWK_RECORD_STALE    8u // a cell: an instance in it is no longer as the cell holds it (check the live words)
#define SWK_ATTR_BYTES       32u

struct SWKHit
{
    bool   found;
    bool   front;      // the ray met the triangle's front face
    float  t;
    float2 bary;
    uint   tri;        // the cluster triangle: its baked attributes' index
    uint   instance;
    uint   geometry;   // the triangle's primitive | flags word
    float3 normal;     // geometric, world space, unnormalized, on the triangle's front side
};

float4 SWKUnpackQ8x4(const uint w)
{
    const uint m = 0x007F8000u, b = 0x3F800000u; // mantissa slot 22..15, exponent 0
    return asfloat((uint4(w << 15, w << 7, w >> 1, w >> 9) & m) | b);
}

// Slab test of 4 of the 8 children of a node; returns their bits in the hit mask
uint SWKChildHits(const uint meta4, const uint octinv4,
    const float4 lox4, const float4 hix4, const float4 loy4, const float4 hiy4, const float4 loz4, const float4 hiz4,
    const float3 idir, const float3 orig, const float tmin, const float tmax)
{
    const uint is_inner4 = (meta4 & (meta4 << 1)) & 0x10101010u;
    const uint inner_mask4 = (is_inner4 << 4) - (is_inner4 >> 4);
    const uint bit_index4 = (meta4 ^ (octinv4 & inner_mask4)) & 0x1F1F1F1Fu;
    const uint child_bits4 = (meta4 >> 5) & 0x07070707u;
    const float4 tmin4 = max(max(max(lox4 * idir.x + orig.x, loy4 * idir.y + orig.y), loz4 * idir.z + orig.z), tmin);
    const float4 tmax4 = min(min(min(hix4 * idir.x + orig.x, hiy4 * idir.y + orig.y), hiz4 * idir.z + orig.z), tmax);
    uint hitmask = 0;
    [unroll] for (uint i = 0; i < 4; i++) if (tmin4[i] <= tmax4[i])
        hitmask |= ((child_bits4 >> (i * 8)) & 255u) << ((bit_index4 >> (i * 8)) & 31u);
    return hitmask;
}

// Whether a ray is stopped by an alpha tested triangle
bool SWKAlphaPass(uint instance, uint geometry, uint tri, float2 bary)
{
#if SWK_ALPHA_MODE == 0
    return SWK_ALPHA_TEXTURED(instance, geometry, tri, bary);
#elif SWK_ALPHA_MODE == 3
    return true;
#else
    const uint4 corners = SWK_ATTR4(tri * SWK_ATTR_BYTES);
    const float coverage = (float(corners.x >> 24) * (1.f - bary.x - bary.y) + float(corners.y >> 24) * bary.x + float(corners.z >> 24) * bary.y) * (1.f / 255.f);
#if SWK_ALPHA_MODE == 1
    return SWK_DITHER(tri) < coverage;
#else
    return coverage >= 0.5f;
#endif
#endif
}

// One CWBVH8 of the arena (after TinyBVH's traverse_cwbvh.cl), in its own space: O, D the ray there (same t).
// perTriangle: its triangles carry their instance and mirroring; else they are the record's.
void SWKTraceBVH(uint root, bool perTriangle, uint recordInstance, bool recordMirrored, uint buildId, uint liveBase, float3 O, float3 D, float tmin, bool acceptFirst,
    float3 row0, float3 row1, float3 row2, inout SWKHit hit)
{
    const float3 rD = clamp(rcp(D), -1e27f, 1e27f);
    uint2 stack[SWK_STACK_SIZE]; // a node group: its children's base index, and (to visit bits << 24) | inner mask
    uint stackPtr = 0;
    const uint octinv4 = (7 - ((D.x < 0 ? 4 : 0) | (D.y < 0 ? 2 : 0) | (D.z < 0 ? 1 : 0))) * 0x1010101u;
    const float3 rDs = rD * 256.0f;
    uint2 ngroup = uint2(root, 0x80000000u), tgroup = uint2(0, 0);
    bool done = false;
    [loop] while (!done)
    {
        const uint imask = ngroup.y;
        const uint child_bit_index = firstbithigh(ngroup.y);
        const uint child_node_base_index = ngroup.x;
        ngroup.y &= ~(1u << child_bit_index);
        if (ngroup.y > 0x00FFFFFFu && stackPtr < SWK_STACK_SIZE) stack[stackPtr++] = ngroup;
        {
            const uint slot_index = (child_bit_index - 24) ^ (octinv4 & 255);
            const uint relative_index = countbits(imask & ~(0xFFFFFFFFu << slot_index));
            const uint nodeIndex = child_node_base_index + relative_index;
            const uint a = nodeIndex * 5;
        #if SWK_STATS
            g_SWKStatNodes++;
        #endif
            const float4 n0 = SWK_NODE4(a), n1 = SWK_NODE4(a + 1), n2 = SWK_NODE4(a + 2), n3 = SWK_NODE4(a + 3), n4 = SWK_NODE4(a + 4);
            const uint e4 = asuint(n0.w);
            ngroup.x = asuint(n1.x);
            tgroup = uint2(asuint(n1.y), 0);
            const float3 idir = float3(asfloat((e4 & 255) << 23) * rDs.x, asfloat(((e4 >> 8) & 255) << 23) * rDs.y, asfloat(((e4 >> 16) & 255) << 23) * rDs.z);
            const float3 orig = (n0.xyz - O) * rD - idir;
            uint hitmask = SWKChildHits(asuint(n1.z), octinv4,
                SWKUnpackQ8x4(asuint(rD.x < 0 ? n3.z : n2.x)), SWKUnpackQ8x4(asuint(rD.x < 0 ? n2.x : n3.z)),
                SWKUnpackQ8x4(asuint(rD.y < 0 ? n4.x : n2.z)), SWKUnpackQ8x4(asuint(rD.y < 0 ? n2.z : n4.x)),
                SWKUnpackQ8x4(asuint(rD.z < 0 ? n4.z : n3.x)), SWKUnpackQ8x4(asuint(rD.z < 0 ? n3.x : n4.z)),
                idir, orig, tmin, hit.t);
            hitmask |= SWKChildHits(asuint(n1.w), octinv4,
                SWKUnpackQ8x4(asuint(rD.x < 0 ? n3.w : n2.y)), SWKUnpackQ8x4(asuint(rD.x < 0 ? n2.y : n3.w)),
                SWKUnpackQ8x4(asuint(rD.y < 0 ? n4.y : n2.w)), SWKUnpackQ8x4(asuint(rD.y < 0 ? n2.w : n4.y)),
                SWKUnpackQ8x4(asuint(rD.z < 0 ? n4.w : n3.y)), SWKUnpackQ8x4(asuint(rD.z < 0 ? n3.y : n4.w)),
                idir, orig, tmin, hit.t);
            ngroup.y = (hitmask & 0xFF000000u) | (e4 >> 24);
            tgroup.y = hitmask & 0x00FFFFFFu;
        }
        [loop] while (tgroup.y != 0 && !done)
        {
            const uint triangleIndex = firstbithigh(tgroup.y);
            const uint triAddr = tgroup.x + triangleIndex * 3;
            tgroup.y -= 1u << triangleIndex;
        #if SWK_STATS
            g_SWKStatTris++;
        #endif
            const float4 t0 = SWK_TRI4(triAddr), t1 = SWK_TRI4(triAddr + 1), t2 = SWK_TRI4(triAddr + 2);
            const float3 e1 = t0.xyz, e2 = t1.xyz;
            const float3 r = cross(D, e1);
            const float det = dot(e2, r);
            const float f = 1 / det;
            const float3 s = O - t2.xyz;
            const float u = f * dot(s, r);
            const float3 q = cross(s, e2);
            const float v = f * dot(D, q);
            if (u >= 0 && v >= 0 && u + v <= 1)
            {
                const float d = f * dot(e1, q);
                if (d >= tmin && d < hit.t)
                {
                    const uint geometry = asuint(t1.w), tri = asuint(t2.w);
                    const uint instance = perTriangle ? asuint(t0.w) : recordInstance;
                    bool accepted = true;
                    if (buildId != 0u) accepted = asuint(SWK_TOP4(liveBase + (instance >> 2)))[instance & 3u] == buildId; // the cell still holds it as it is
                    if (accepted && (geometry & SWK_TRI_OPAQUE) == 0) accepted = SWKAlphaPass(instance, geometry, tri, float2(u, v));
                    if (accepted)
                    {
                        const bool mirrored = perTriangle ? ((geometry & SWK_TRI_MIRRORED) != 0) : recordMirrored;
                        hit.found = true;
                        hit.t = d;
                        hit.bary = float2(u, v);
                        hit.tri = tri;
                        hit.instance = instance;
                        hit.geometry = geometry;
                        hit.front = (det > 0) != mirrored;
                        const float3 n = cross(e2, e1) * (mirrored ? -1.f : 1.f);
                        hit.normal = n.x * row0 + n.y * row1 + n.z * row2; // by the inverse transpose
                        if (acceptFirst) done = true;
                    }
                }
            }
        }
        if (!done && ngroup.y <= 0x00FFFFFFu)
        {
            if (stackPtr == 0) done = true;
            else
            {
                ngroup = stack[--stackPtr];
            }
        }
    }
}

static bool g_SWKSkipCells = false;  // (the voxel clipmap's hybrid: rays that trace the static scene as voxels pass over its cells)

// A top level leaf's records [first, first + count): each entered in its own space
void SWKTopLeaf(uint first, uint count, uint4 header, float3 O, float3 D, float tmin, bool acceptFirst, inout SWKHit hit, inout bool done)
{
    for (uint k = first; k < first + count && !done; k++)
    {
        const uint base = header.z + k * 4;
        const uint4 info = asuint(SWK_TOP4(base + 3));
        if ((info.z & SWK_RECORD_CULLED) != 0 || info.w == 0xFFFFFFFFu) continue;
        if (g_SWKSkipCells && (info.z & SWK_RECORD_CELL) != 0) continue;
    #if SWK_STATS
        g_SWKStatEntries++;
    #endif
        const float4 r0 = SWK_TOP4(base), r1 = SWK_TOP4(base + 1), r2 = SWK_TOP4(base + 2);
        const float3 Oo = float3(dot(r0.xyz, O) + r0.w, dot(r1.xyz, O) + r1.w, dot(r2.xyz, O) + r2.w);
        const float3 Do = float3(dot(r0.xyz, D), dot(r1.xyz, D), dot(r2.xyz, D));
        SWKTraceBVH(info.w, (info.z & SWK_RECORD_CELL) != 0, info.y, (info.z & SWK_RECORD_MIRRORED) != 0, (info.z & SWK_RECORD_STALE) != 0 ? info.x : 0u, header.w, Oo, Do, tmin, acceptFirst, r0.xyz, r1.xyz, r2.xyz, hit);
        if (acceptFirst && hit.found) done = true;
    }
}

// The nearest hit in (tmin, tmax) along a ray, or with acceptFirst any hit (for shadow rays)
SWKHit SWKTrace(float3 O, float3 D, float tmin, float tmax, bool acceptFirst)
{
    SWKHit hit;
    hit.found = false; hit.front = true; hit.t = tmax; hit.bary = float2(0.f, 0.f);
    hit.tri = 0; hit.instance = 0; hit.geometry = 0; hit.normal = float3(0.f, 1.f, 0.f);

#if SWK_STATS
    g_SWKStatTraces++;
#endif
    const uint4 header = asuint(SWK_TOP4(0));
    if (header.y == 0xFFFFFFFFu) return hit;
    const float3 rD = clamp(rcp(D), -1e27f, 1e27f);
    uint stack[SWK_TOP_STACK_SIZE];
    uint stackPtr = 0;
    stack[stackPtr++] = header.y;
    bool done = false;
    [loop] while (stackPtr > 0 && !done)
    {
        uint node = stack[--stackPtr];
        float4 lo = SWK_TOP4(1 + node * 2), hi = SWK_TOP4(2 + node * 2);
        {
            const float3 ta = (lo.xyz - O) * rD, tb = (hi.xyz - O) * rD;
            const float3 tn3 = min(ta, tb), tf3 = max(ta, tb);
            if (max(max(max(tn3.x, tn3.y), tn3.z), tmin) > min(min(min(tf3.x, tf3.y), tf3.z), hit.t)) continue;
        }
        // Down to a leaf: the nearer child first, the other kept if the ray enters it
        bool leaf = true;
        [loop] while (asuint(hi.w) == 0)
        {
            const uint left = asuint(lo.w);
        #if SWK_STATS
            g_SWKStatTop++;
        #endif
            const float4 lo0 = SWK_TOP4(1 + left * 2), hi0 = SWK_TOP4(2 + left * 2), lo1 = SWK_TOP4(3 + left * 2), hi1 = SWK_TOP4(4 + left * 2);
            const float3 ta0 = (lo0.xyz - O) * rD, tb0 = (hi0.xyz - O) * rD, ta1 = (lo1.xyz - O) * rD, tb1 = (hi1.xyz - O) * rD;
            const float3 n0 = min(ta0, tb0), f0 = max(ta0, tb0), n1 = min(ta1, tb1), f1 = max(ta1, tb1);
            const float tn0 = max(max(max(n0.x, n0.y), n0.z), tmin), tn1 = max(max(max(n1.x, n1.y), n1.z), tmin);
            const bool in0 = tn0 <= min(min(min(f0.x, f0.y), f0.z), hit.t), in1 = tn1 <= min(min(min(f1.x, f1.y), f1.z), hit.t);
            if (!in0 && !in1) { leaf = false; break; }
            const bool first1 = in1 && (!in0 || tn1 < tn0);
            if (in0 && in1 && stackPtr < SWK_TOP_STACK_SIZE) stack[stackPtr++] = first1 ? left : left + 1;
            if (first1) { lo = lo1; hi = hi1; } else { lo = lo0; hi = hi0; }
        }
        if (!leaf) continue;
        SWKTopLeaf(asuint(lo.w), asuint(hi.w), header, O, D, tmin, acceptFirst, hit, done);
    }
    return hit;
}

// ---[ A hit's surface, from its triangle's baked attributes ]---

float3 SWKOctDecode(uint q)
{
    const float2 f = float2(q & 255u, (q >> 8) & 255u) * (2.f / 255.f) - 1.f;
    float3 n = float3(f.x, f.y, 1.f - abs(f.x) - abs(f.y));
    const float t = saturate(-n.z);
    n.xy += float2(n.x >= 0.f ? -t : t, n.y >= 0.f ? -t : t);
    return normalize(n);
}

// 9 bits a channel over a shared 5 bit exponent
float3 SWKUnpackEmissive(uint w)
{
    return float3(w & 511u, (w >> 9) & 511u, (w >> 18) & 511u) * (exp2(float(w >> 27) - 15.f) / 511.f);
}

struct SWKSurface
{
    float3 albedo;
    float3 emissive;
    float3 normal;   // the interpolated vertex normal in the triangle's object space, unnormalized
};

SWKSurface SWKShade(SWKHit hit)
{
    const uint a = hit.tri * SWK_ATTR_BYTES;
    // Per vertex (ClusterBakeRGS.hlsl): albedo and coverage at the three corners, their emissive, their normals
    const uint4 w0 = SWK_ATTR4(a);
    const uint4 w1 = SWK_ATTR4(a + 16u);
    const float3 b = float3(1.f - hit.bary.x - hit.bary.y, hit.bary.x, hit.bary.y);
    // The albedo is stored square root encoded; it is blended linear, as vertex colours are
    const float3 r0 = float3(w0.x & 255u, (w0.x >> 8) & 255u, (w0.x >> 16) & 255u) * (1.f / 255.f);
    const float3 r1 = float3(w0.y & 255u, (w0.y >> 8) & 255u, (w0.y >> 16) & 255u) * (1.f / 255.f);
    const float3 r2 = float3(w0.z & 255u, (w0.z >> 8) & 255u, (w0.z >> 16) & 255u) * (1.f / 255.f);
    SWKSurface surface;
    surface.albedo = r0 * r0 * b.x + r1 * r1 * b.y + r2 * r2 * b.z;
    surface.emissive = SWKUnpackEmissive(w0.w) * b.x + SWKUnpackEmissive(w1.x) * b.y + SWKUnpackEmissive(w1.y) * b.z;
    surface.normal = SWKOctDecode(w1.z & 0xFFFFu) * b.x + SWKOctDecode(w1.z >> 16) * b.y + SWKOctDecode(w1.w & 0xFFFFu) * b.z;
    return surface;
}

#endif // SW_KERNEL_HLSL

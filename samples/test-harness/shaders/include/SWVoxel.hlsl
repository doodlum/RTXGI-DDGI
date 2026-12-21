/*
* Voxel clipmap tracing for probe rays (prototype, docs/GameIntegration.md 12): the static scene as nested voxel
* grids around the camera, one per DDGI cascade, each SWV_N voxels a side and twice as coarse as the one inside it
* (voxel size: the cascade's probe spacing / 8). A cascade's probe rays start at the cascade's own level and step
* out to coarser levels as they leave each one: the clipmap is the level of detail (no cluster LOD for the static
* scene). Moving instances are traced as triangles beside it (SWKernel.hlsl).
*
* Written for Direct3D 11 class hardware: one ByteAddressBuffer, shader model 5.0 constructs only. The including
* file says how it is read:
*
*   SWV_LOAD(a), SWV_LOAD2(a), SWV_LOAD4(a)   1, 2 or 4 words from byte address a
*
* The buffer (written by shaders/VoxelizeRGS.hlsl in the harness; a game would rasterize its voxels):
*   header, SWV_HEADER_BYTES: per level (up to 8) 16 bytes: int3 its window's first voxel (world voxel units, a multiple
*   of 4), float its voxel size; then at byte 128 the level count; from byte 160, per level 12 bytes: the bricks'
*   rows that hold anything, a bit per x, y and z by storage row (written by the resolve: the occupied box rays are
*   clipped to); from byte 256, per level 16 bytes: int3 the window before its last move (the voxeliser's: what is
*   outside it is new)
*   A level is a ring buffer: world voxel w is stored at w mod SWV_N (bricks at their world brick mod SWV_B), so a
*   window that moves keeps what it still covers and only the slabs it moved into are voxelized again; the world
*   can be any size, the memory is the levels'
*   from byte 384, per level a word: which part of its sun visibility the voxeliser's VoxelInject brings up to date
*   this frame (0xFFFFFFFF: all of it; 0-7: that eighth; 0xFFFFFFFE: none)
*   from byte 416, per level 32 bytes: int3 and a pad, twice: a box (world voxels, first and one past the last, a
*   multiple of 4) voxelized again this frame though the window had it before (the scene changed there: cluster
*   LOD's cells rebuilt, RTXGI_SW_VOXEL_CELLS); empty when the first is not below the second
*   from byte 640, per level 8 bytes: how many of cluster LOD's cells the voxeliser's VoxelBuildCells reads, their triangles; the
*   levels' lists of cells (SWV_CELLS_OFFSET, VoxelizeRGS.hlsl) after the voxeliser's accumulators
*   per level, from SWV_HEADER_BYTES + level * SWV_LEVEL_BYTES:
*     bricks: (SWV_N / 4)^3 of 8 bytes, the 64 voxels of a 4 x 4 x 4 brick as bits (x + 4y + 16z)
*     voxels: SWV_N^3 of 8 bytes (SWVShade): albedo, normal and emissive, averaged over the surfaces in the voxel
*/

#ifndef SW_VOXEL_HLSL
#define SW_VOXEL_HLSL

#define SWV_N              128u
#define SWV_B              32u     // bricks a side
#define SWV_MAX_LEVELS     8u
#define SWV_HEADER_BYTES   1024u   // (bytes 256 on: the voxeliser's, see above)
#define SWV_BRICK_BYTES    (SWV_B * SWV_B * SWV_B * 8u)
#define SWV_VOXEL_BYTES    (SWV_N * SWV_N * SWV_N * 8u)
#define SWV_DIST_OFFSET    (SWV_BRICK_BYTES + SWV_VOXEL_BYTES)    // per brick its distance to the nearest
#define SWV_DIST_BYTES     (SWV_B * SWV_B * SWV_B * 4u)           // occupied one (bricks), then the voxeliser's scratch
#define SWV_VIS_OFFSET     (SWV_DIST_OFFSET + 2u * SWV_DIST_BYTES) // per voxel a byte: its sun visibility (0-255), from
                                                                   // the voxeliser's VoxelInject (4 to a word, along x)
#define SWV_SPLAT_OFFSET   (SWV_VIS_OFFSET + SWV_N * SWV_N * SWV_N) // per voxel a word: its surface as a splat in its plane
                                                                   // (SWVSplat; written by the resolve, read with SW_VOXEL_SPLAT)
#define SWV_BGAUSS_OFFSET  (SWV_SPLAT_OFFSET + SWV_N * SWV_N * SWV_N * 4u) // per brick 16 bytes: its surfaces as one 3D
                                                                   // Gaussian (SWVBrickGauss; the voxeliser's VoxelBrickGauss)
#define SWV_OCC_OFFSET     (SWV_BGAUSS_OFFSET + SWV_B * SWV_B * SWV_B * 128u) // per voxel 4 bytes: its 26 neighbours' occupancy
                                                                   // (bits 0-25), its occlusion (26-31; the voxeliser's VoxelNeighbours)
#define SWV_LEVEL_BYTES    (SWV_OCC_OFFSET + SWV_N * SWV_N * SWV_N * 4u)
// The levels' voxels by slice, per axis (the sweep's, ProbeTraceRGS.hlsl's ProbeSweep; built by the voxeliser's
// VoxelList*): after the levels, the voxeliser's accumulators and its cell lists. Per level: per axis 128 counts, 128
// starts, 128 cursors; then per axis SWV_LIST_MAX entries, each a voxel's other two storage coordinates (7 + 7 bits).
#define SWV_LIST_MAX        (1u << 19)
#define SWV_LIST_LEVEL_BYTES (8192u + 3u * SWV_LIST_MAX * 4u)
#define SWV_LIST_BASE       (SWV_HEADER_BYTES + 6u * SWV_LEVEL_BYTES + SWV_N * SWV_N * SWV_N * 96u + 6u * 32768u * 64u)
#ifndef SW_VOXEL_SKIP
#define SW_VOXEL_SKIP 0  // 1: rays jump across empty space by the bricks' distances
#endif
// SW_VOXEL_PLANES 1: a voxel with a normal is its surface's plane (the average one), a slab SW_VOXEL_PLANE_HALF voxels
// thick each side of it,
// not the whole cube; 0: solid cubes
#ifndef SW_VOXEL_CONE_K
#define SW_VOXEL_CONE_K 0.f       // (SWVTrace; 0: a level to the edge of its window)
#endif
#ifndef SW_VOXEL_CONE_ANGLE
#define SW_VOXEL_CONE_ANGLE 0.22f // (radians: 256 rays a probe, sqrt(4 pi / 256))
#endif
#ifndef SW_VOXEL_PLANES
#define SW_VOXEL_PLANES 0
#endif
#ifndef SW_VOXEL_PLANE_DEPTH
#define SW_VOXEL_PLANE_DEPTH 0    // 1: a hit's distance at its voxel's plane (SWVTraceLevel; measured worse)
#endif
#ifndef SW_VOXEL_SKIP_ORIGIN
#define SW_VOXEL_SKIP_ORIGIN 2    // the voxel a ray starts in: 2 hit only crossing its plane from in front, 1 passed over (SWVTraceLevel)
#endif
#ifndef SW_VOXEL_PLANE_HALF
#define SW_VOXEL_PLANE_HALF 0.25f
#endif

struct SWVHit
{
    bool   found;
    float  t;        // where the ray enters the voxel
    uint   level;
    uint   voxel;    // its index in the level's voxels
    float  size;     // the level's voxel size
    bool   inside;   // the ray started in the voxel (a probe inside a wall: a back face)
    float  originSide; // the ray's origin from the voxel's plane, in voxels (+: in front; no normal: 1e30)
};

struct SWVSurface
{
    float3 albedo;
    float3 normal;   // unit, or zero where the voxel's surfaces face every way (a thin two sided wall)
    float3 emissive;
};

float3 SWVOctDecode8(uint x, uint y)
{
    const float2 f = float2(x, y) * (2.f / 255.f) - 1.f;
    float3 n = float3(f.x, f.y, 1.f - abs(f.x) - abs(f.y));
    const float t = saturate(-n.z);
    n.xy += float2(n.x >= 0.f ? -t : t, n.y >= 0.f ? -t : t);
    return normalize(n);
}

// 6 bits a channel over a shared 5 bit exponent (23 bits)
float3 SWVUnpackEmissive(uint m)
{
    return float3(m & 63u, (m >> 6) & 63u, (m >> 12) & 63u) * (exp2(float((m >> 18) & 31u) - 15.f) / 63.f);
}

// A voxel's surface: word x albedo rgb 5:6:5 (square root encoded), the normal's octahedral x (8 bits) and its
// plane's offset (8 bits, SWVPlaneOffset); word y the normal's octahedral y (8 bits), bit 8 set where there is no
// normal, the emissive in bits 9 to 31
SWVSurface SWVShade(SWVHit hit)
{
    const uint2 w = SWV_LOAD2(SWV_HEADER_BYTES + hit.level * SWV_LEVEL_BYTES + SWV_BRICK_BYTES + hit.voxel * 8u);
    SWVSurface s;
    const float3 r = float3(w.x & 31u, (w.x >> 5) & 63u, (w.x >> 11) & 31u) * float3(1.f / 31.f, 1.f / 63.f, 1.f / 31.f);
    s.albedo = r * r;
    s.normal = ((w.y & 256u) != 0u) ? float3(0.f, 0.f, 0.f) : SWVOctDecode8((w.x >> 16) & 255u, w.y & 255u);
    s.emissive = SWVUnpackEmissive(w.y >> 9);
    return s;
}

// The plane's offset from the voxel's centre along its normal, in voxels (8 bits over [-0.875, 0.875])
#define SWV_PLANE_RANGE 0.875f
float SWVPlaneOffset(uint wx) { return (float(wx >> 24) * (2.f / 255.f) - 1.f) * SWV_PLANE_RANGE; }

int4 SWVLevelHeader(uint level) { return asint(SWV_LOAD4(level * 16u)); }

// Rows a bit each by storage (row i holds the window's bricks that are i mod SWV_B) to the window's (row j its j-th
// from its first brick, stored at r): bit j is storage bit (j + r) mod 32
uint3 SWVRotateRows(uint3 rows, uint3 r)
{
    const uint3 turned = (rows >> r) | (rows << ((32u - r) & 31u));  // (r 0: the shift by 0 leaves rows)
    return turned;
}

// ---[ A voxel's surface as a splat (SW_VOXEL_SPLAT) ]---
// The resolve (VoxelizeRGS.hlsl) measures how much of each voxel its surfaces cover and how that area spreads in the
// voxel's plane: a word, bits 0-3 the area in the voxel (0 to 1.75 voxels squared), 4-8 and 9-13 the area's centre in
// the plane (u, v over [-1, 1] voxels, SWVSplatBasis), 14-18 and 19-23 its spread along its two axes (standard
// deviations, 0 to 0.62 voxels), 24-28 the first axis' angle from u (0 to pi).
// SW_VOXEL_SPLAT: 0 a voxel is a solid cube; 1 a cube hit with its area as the probability (opacity); 2 an oriented
// rectangle in its plane (half sides sqrt(3) deviations: a uniform area's), hit with the area over the rectangle's as
// the probability; 3 a 2D Gaussian in its plane, its peak the area over the Gaussian's (2 pi s1 s2). A voxel with no
// normal (surfaces facing every way) is a cube with its opacity, 1's.
#ifndef SW_VOXEL_SPLAT
#define SW_VOXEL_SPLAT 0
#endif
#ifndef SW_VOXEL_SPLAT_EDGES
#define SW_VOXEL_SPLAT_EDGES 0 // 1: a splat inside a surface that goes on (bit 29, the voxeliser's VoxelSplatEdges) opaque across its voxel
#endif
#define SWV_SPLAT_AREA_MAX  1.75f
#define SWV_SPLAT_SIGMA_MAX 0.62f

struct SWVSplat
{
    float area;
    float2 centre;
    float s1, s2;
    float c, s;       // the first axis' cos, sin from u
};

// The plane's axes: u, v from its normal (the same in the build and the trace)
void SWVSplatBasis(float3 n, out float3 u, out float3 v)
{
    u = normalize(abs(n.x) > 0.9f ? cross(n, float3(0.f, 1.f, 0.f)) : cross(n, float3(1.f, 0.f, 0.f)));
    v = cross(n, u);
}

SWVSplat SWVSplatUnpack(uint w)
{
    SWVSplat s;
    s.area = float(w & 15u) * (SWV_SPLAT_AREA_MAX / 15.f);
    s.centre = float2((w >> 4) & 31u, (w >> 9) & 31u) * (2.f / 31.f) - 1.f;
    s.s1 = max(float((w >> 14) & 31u) * (SWV_SPLAT_SIGMA_MAX / 31.f), 0.03f);
    s.s2 = max(float((w >> 19) & 31u) * (SWV_SPLAT_SIGMA_MAX / 31.f), 0.03f);
    const float angle = float((w >> 24) & 31u) * (3.14159265f / 32.f);
    s.c = cos(angle); s.s = sin(angle);
    return s;
}

uint SWVSplatPack(float area, float2 centre, float s1, float s2, float angle)
{
    const uint a = (uint)round(saturate(area / SWV_SPLAT_AREA_MAX) * 15.f);
    const uint2 c = (uint2)round(saturate(centre * 0.5f + 0.5f) * 31.f);
    const uint q1 = (uint)round(saturate(s1 / SWV_SPLAT_SIGMA_MAX) * 31.f), q2 = (uint)round(saturate(s2 / SWV_SPLAT_SIGMA_MAX) * 31.f);
    const uint qa = (uint)round(frac(angle / 3.14159265f) * 32.f) & 31u;
    return a | (c.x << 4) | (c.y << 9) | (q1 << 14) | (q2 << 19) | (qa << 24);
}

// A threshold in [0, 1) for a ray at a voxel (stochastic opacity: the probe's many rays average it)
float SWVSplatDither(float3 O, float3 D, uint voxel)
{
    uint h = voxel * 0x9E3779B9u ^ asuint(D.x) * 0x85EBCA6Bu ^ asuint(D.y) * 0xC2B2AE35u ^ asuint(D.z) * 0x27D4EB2Fu ^ asuint(O.x + O.y + O.z);
    h ^= h >> 16; h *= 0x7FEB352Du; h ^= h >> 15; h *= 0x846CA68Bu; h ^= h >> 16;
    return float(h >> 8) * (1.f / 16777216.f);
}

// ---[ A brick's surfaces as one 3D Gaussian (SW_VOXEL_BRICK_GAUSS) ]---
// SW_VOXEL_BRICK_GAUSS = L + 1: from level L out, a ray meets an occupied brick's surfaces as one ellipsoid (fitted by
// the voxeliser's VoxelBrickGauss: their area weighted mean and covariance), not voxel by voxel: one test a brick.
// SW_VOXEL_BRICK_GAUSS_MODE 1: a box in its axes, sqrt(3) deviations a side (a uniform spread's), hit with its opacity
// (the area over the box's face); 2: a Gaussian, hit with its peak opacity times its falloff at the ray's nearest
// point. 16 bytes a brick: the mean in the brick (3 x 10 bits over [0, 4] voxels); the deviations (3 x 10 bits over
// [0, 4]); the axes as a quaternion (4 x 8 bits); the opacity (8 bits), the voxel with the most area (6 bits, its
// surface the hit's), 1 where there is a Gaussian (bit 14).
#ifndef SW_VOXEL_BRICK_GAUSS
#define SW_VOXEL_BRICK_GAUSS 0
#endif
#ifndef SW_VOXEL_BRICK_GAUSS_SUB
#define SW_VOXEL_BRICK_GAUSS_SUB 4 // a Gaussian's block of voxels a side: 4 the brick, 2 its eighths (each brick 8; room for 8 kept)
#endif
#define SWV_BG_SIDE  (4u / SW_VOXEL_BRICK_GAUSS_SUB)
#define SWV_BG_COUNT (SWV_BG_SIDE * SWV_BG_SIDE * SWV_BG_SIDE)
#ifndef SW_VOXEL_BRICK_GAUSS_MODE
#define SW_VOXEL_BRICK_GAUSS_MODE 1
#endif

float3x3 SWVQuatToMatrix(float4 q)  // (its columns the axes)
{
    q = normalize(q);
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    return float3x3(1.f - 2.f * (y * y + z * z), 2.f * (x * y - z * w), 2.f * (x * z + y * w),
                    2.f * (x * y + z * w), 1.f - 2.f * (x * x + z * z), 2.f * (y * z - x * w),
                    2.f * (x * z - y * w), 2.f * (y * z + x * w), 1.f - 2.f * (x * x + y * y));
}

// One level's part of the ray: [t0, t1) inside its window. Returns whether it hit, in hit.
bool SWVTraceLevel(uint level, float3 O, float3 D, float t0, float t1, inout SWVHit hit)
{
    const int4 header = SWVLevelHeader(level);
    const float size = asfloat(header.w);
    const float inv = 1.f / size;
    // The ray in the level's voxel units, from its window's first voxel
    // (the window's corner taken off in world units first: far from the world's origin O * inv would keep too few
    // bits of a voxel)
    const float3 P = (O - float3(header.xyz) * size) * inv;
    const float3 V = D * inv;
    const float3 rV = clamp(rcp(V), -1e27f, 1e27f);
    // Its window [0, N): where the ray is in it
    {
        // (and to the box of its bricks that hold anything: open space, the sky above, is skipped)
        // (stored by storage row: turned to the window's, whose first brick is stored at its origin mod SWV_B)
        const uint3 rows = SWVRotateRows(SWV_LOAD4(160u + level * 12u).xyz, uint3(header.xyz >> 2) & (SWV_B - 1u));
        if ((rows.x | rows.y | rows.z) == 0u) return false;
        const float3 lo = float3(firstbitlow(rows)) * 4.f, hi = float3(firstbithigh(rows) + 1u) * 4.f;
        const float3 ta = (lo - P) * rV, tb = (hi - P) * rV;
        t0 = max(t0, max(max(min(ta.x, tb.x), min(ta.y, tb.y)), min(ta.z, tb.z)));
        t1 = min(t1, min(min(max(ta.x, tb.x), max(ta.y, tb.y)), max(ta.z, tb.z)));
        if (t0 >= t1) return false;
    }
    const uint base = SWV_HEADER_BYTES + level * SWV_LEVEL_BYTES;
    const int3 originB = header.xyz >> 2;
    // (SW_VOXEL_SKIP_ORIGIN: the voxel the ray's origin is in is passed over. A probe or shading point a little way off
    // a surface is in that surface's voxel, and every ray from it would hit it at once as a back face: the probe black,
    // and its relocation, every back face at distance 0, with no way out. Inside a solid, the surfaces around are
    // still met from behind.)
    const int3 originVoxel = (SW_VOXEL_SKIP_ORIGIN != 0) ? int3(floor(P)) : int3(-(1 << 20), 0, 0);
    // (the step's sign from the reciprocal's: a direction of -0, as a sun's reverse can be, steps down, as its
    // reciprocal -inf says; from V >= 0 it stepped up, sideways into the next column of bricks)
    const int3 stepDir = int3(rV.x >= 0.f ? 1 : -1, rV.y >= 0.f ? 1 : -1, rV.z >= 0.f ? 1 : -1);
    const float3 aV = abs(rV);
    // The brick the ray starts in (a little way in, a ten thousandth of a voxel: the window's face is a brick's)
    const float eps = 1e-4f / max(max(abs(V.x), abs(V.y)), max(abs(V.z), 1e-20f));
    const float3 start = P + V * (t0 + min(eps, 0.5f * (t1 - t0)));
    int3 brick = clamp(int3(floor(start * 0.25f)), 0, int(SWV_B) - 1);
    float3 tNextB = (float3(brick + max(stepDir, 0)) * 4.f - P) * rV;
    const float3 tDeltaB = 4.f * aV;
    float t = t0;
    [loop] for (uint guard = 0; guard < 3u * SWV_B + 3u; guard++)
    {
        const float tExitB = min(min(tNextB.x, tNextB.y), min(tNextB.z, t1));
        const uint3 sb = uint3(brick + originB) & (SWV_B - 1u);  // (its storage: the window wraps around)
        const uint brickIndex = sb.x + SWV_B * (sb.y + SWV_B * sb.z);
        const uint2 mask = SWV_LOAD2(base + brickIndex * 8u);
    #if SW_VOXEL_SKIP
        if ((mask.x | mask.y) == 0u)
        {
            // Empty, and so is every brick within distance - 1 of it: on from where the ray leaves that cube
            const int dist = int(SWV_LOAD(base + SWV_DIST_OFFSET + brickIndex * 4u));
            if (dist >= 2)
            {
                const float3 face = float3(brick + stepDir * (dist - 1) + max(stepDir, 0)) * 4.f;
                const float3 tf = (face - P) * rV;
                const float tJump = min(min(tf.x, tf.y), tf.z);
                if (tJump >= t1) break;
                t = tJump;
                const float3 at = P + V * (t + eps);
                brick = int3(floor(at * 0.25f));
                if (any(brick < 0) || any(brick >= int(SWV_B))) break;
                tNextB = (float3(brick + max(stepDir, 0)) * 4.f - P) * rV;
                continue;
            }
        }
    #endif
    #if SW_VOXEL_BRICK_GAUSS > 0
        if ((mask.x | mask.y) != 0u && level + 1u >= SW_VOXEL_BRICK_GAUSS)
        {
        #if SW_VOXEL_BRICK_GAUSS_SUB == 2
            // (blocks of 2 x 2 x 2: those the ray crosses, in order, each only if it holds a voxel; a block's Gaussian
            // taken inside the block, so the first that takes the ray is the hit)
            if (!(SW_VOXEL_SKIP_ORIGIN != 0 && all((originVoxel >> 2) == brick)))
            {
                const int3 lo = brick * 4;
                const float3 at = P + V * (t + min(eps, 0.5f * (tExitB - t)));
                int3 c = clamp(int3(floor((at - float3(lo)) * 0.5f)), 0, 1);
                float3 tNextC = (float3(lo + (c + max(stepDir, 0)) * 2) - P) * rV;
                const float3 tDeltaC = 2.f * aV;
                float tb = t;
                [loop] for (uint s = 0; s < 4u; s++)
                {
                    const float bout = min(min(min(tNextC.x, tNextC.y), tNextC.z), tExitB);
                    const uint bitBase = uint(c.x * 2 + c.y * 8 + c.z * 32);
                    const uint occupied = (bitBase < 32u) ? (mask.x & (0x00330033u << bitBase)) : (mask.y & (0x00330033u << (bitBase - 32u)));
                    if (occupied != 0u)
                    {
                        const uint sub = uint(c.x + 2 * c.y + 4 * c.z);
                        const uint4 g = SWV_LOAD4(base + SWV_BGAUSS_OFFSET + (brickIndex * SWV_BG_COUNT + sub) * 16u);
                        if (((g.w >> 14) & 1u) != 0u)
                        {
                            const float3 mean = float3(brick * 4) + float3(g.x & 1023u, (g.x >> 10) & 1023u, (g.x >> 20) & 1023u) * (4.f / 1023.f);
                            const float3 sig = max(float3(g.y & 1023u, (g.y >> 10) & 1023u, (g.y >> 20) & 1023u) * (4.f / 1023.f), 0.05f);
                            const float3x3 R = SWVQuatToMatrix((float4(g.z & 255u, (g.z >> 8) & 255u, (g.z >> 16) & 255u, g.z >> 24) - 128.f) / 127.f);
                            const float3 o = mul(P - mean, R) / sig, d = mul(V, R) / sig;
                            const float opacity = float(g.w & 255u) / 255.f;
                            float alpha = 0.f, tg = -1.f;
                        #if SW_VOXEL_BRICK_GAUSS_MODE == 1
                            const float3 rd = clamp(rcp(d), -1e27f, 1e27f);
                            const float3 ga = (-1.7320508f - o) * rd, gb = (1.7320508f - o) * rd;
                            const float gin = max(max(min(ga.x, gb.x), min(ga.y, gb.y)), min(ga.z, gb.z));
                            const float gout = min(min(max(ga.x, gb.x), max(ga.y, gb.y)), max(ga.z, gb.z));
                            if (gin <= gout && gout >= tb && gin <= bout) { tg = max(gin, tb); alpha = opacity; }
                        #else
                            const float dd = dot(d, d);
                            const float tc = (dd > 1e-12f) ? -dot(o, d) / dd : tb;
                            tg = clamp(tc, tb, bout);
                            const float3 cp = o + d * tg;
                            alpha = opacity * exp(-0.5f * dot(cp, cp));
                        #endif
                            if (alpha > 0.f && SWVSplatDither(O, D, (brickIndex * 8u + sub) ^ 0x5bd1e995u) < alpha)
                            {
                                const uint lv = (g.w >> 8) & 63u;
                                const int3 v = brick * 4 + int3(lv & 3u, (lv >> 2) & 3u, lv >> 4);
                                const uint3 sv = uint3(v + header.xyz) & (SWV_N - 1u);
                                const uint voxel = sv.x + SWV_N * (sv.y + SWV_N * sv.z);
                                hit.found = true; hit.t = tg; hit.level = level; hit.voxel = voxel; hit.size = size;
                                const uint2 w = SWV_LOAD2(base + SWV_BRICK_BYTES + voxel * 8u);
                                hit.originSide = 1e30f;
                                if ((w.y & 256u) == 0u)
                                {
                                    const float3 n = SWVOctDecode8((w.x >> 16) & 255u, w.y & 255u);
                                    hit.originSide = dot(n, P - (float3(v) + 0.5f)) - SWVPlaneOffset(w.x);
                                }
                                return true;
                            }
                        }
                    }
                    if (bout >= tExitB) break;
                    tb = bout;
                    if (tNextC.x <= tNextC.y && tNextC.x <= tNextC.z) { c.x += stepDir.x; tNextC.x += tDeltaC.x; }
                    else if (tNextC.y <= tNextC.z) { c.y += stepDir.y; tNextC.y += tDeltaC.y; }
                    else { c.z += stepDir.z; tNextC.z += tDeltaC.z; }
                    if (any(c < 0) || any(c > 1)) break;
                }
            }
        #else
            // The brick's surfaces as 3D Gaussians (SWV_BGAUSS_OFFSET; SWV_BG_COUNT a brick, each a block of it): the
            // ray in each one's axes, in deviations; the nearest that takes it
            const bool originHere = SW_VOXEL_SKIP_ORIGIN != 0 && all((originVoxel >> 2) == brick);
            float bestT = 1e30f;
            uint4 bestG = uint4(0u, 0u, 0u, 0u);
            [loop] for (uint sub = 0; sub < SWV_BG_COUNT; sub++)
            {
                const uint4 g = SWV_LOAD4(base + SWV_BGAUSS_OFFSET + (brickIndex * SWV_BG_COUNT + sub) * 16u);
                if (((g.w >> 14) & 1u) == 0u || originHere) continue;
                const float3 mean = float3(brick * 4) + float3(g.x & 1023u, (g.x >> 10) & 1023u, (g.x >> 20) & 1023u) * (4.f / 1023.f);
                const float3 sig = max(float3(g.y & 1023u, (g.y >> 10) & 1023u, (g.y >> 20) & 1023u) * (4.f / 1023.f), 0.05f);
                const float3x3 R = SWVQuatToMatrix((float4(g.z & 255u, (g.z >> 8) & 255u, (g.z >> 16) & 255u, g.z >> 24) - 128.f) / 127.f);
                const float3 o = mul(P - mean, R) / sig, d = mul(V, R) / sig;  // (row vector times R: R's transpose applied)
                const float opacity = float(g.w & 255u) / 255.f;
                float alpha = 0.f, tg = -1.f;
            #if SW_VOXEL_BRICK_GAUSS_MODE == 1
                const float3 rd = clamp(rcp(d), -1e27f, 1e27f);
                const float3 ga = (-1.7320508f - o) * rd, gb = (1.7320508f - o) * rd;
                const float gin = max(max(min(ga.x, gb.x), min(ga.y, gb.y)), min(ga.z, gb.z));
                const float gout = min(min(max(ga.x, gb.x), max(ga.y, gb.y)), max(ga.z, gb.z));
                if (gin <= gout && gout >= t && gin <= tExitB) { tg = max(gin, t); alpha = opacity; }
            #else
                const float dd = dot(d, d);
                const float tc = (dd > 1e-12f) ? -dot(o, d) / dd : t;
                const float3 cp = o + d * clamp(tc, t, tExitB);
                tg = clamp(tc, t, tExitB);
                alpha = opacity * exp(-0.5f * dot(cp, cp));
            #endif
                if (alpha > 0.f && tg < bestT && SWVSplatDither(O, D, (brickIndex * 8u + sub) ^ 0x5bd1e995u) < alpha) { bestT = tg; bestG = g; }
            }
            if (bestT < 1e30f)
            {
                // The hit's surface: the block's voxel with the most area
                const uint lv = (bestG.w >> 8) & 63u;
                const int3 v = brick * 4 + int3(lv & 3u, (lv >> 2) & 3u, lv >> 4);
                const uint3 sv = uint3(v + header.xyz) & (SWV_N - 1u);
                const uint voxel = sv.x + SWV_N * (sv.y + SWV_N * sv.z);
                hit.found = true; hit.t = bestT; hit.level = level; hit.voxel = voxel; hit.size = size;
                const uint2 w = SWV_LOAD2(base + SWV_BRICK_BYTES + voxel * 8u);
                hit.originSide = 1e30f;
                if ((w.y & 256u) == 0u)
                {
                    const float3 n = SWVOctDecode8((w.x >> 16) & 255u, w.y & 255u);
                    hit.originSide = dot(n, P - (float3(v) + 0.5f)) - SWVPlaneOffset(w.x);
                }
                return true;
            }
        #endif
        }
        else
    #endif
        if ((mask.x | mask.y) != 0u)
        {
            // The voxels of the brick the ray crosses, in order
            const int3 lo = brick * 4;
            const float3 at = P + V * (t + min(eps, 0.5f * (tExitB - t)));
            int3 v = clamp(int3(floor(at)), lo, lo + 3);
            float3 tNextV = (float3(v + max(stepDir, 0)) - P) * rV;
            float tv = t;
            [loop] for (uint k = 0; k < 10u && tv < tExitB; k++)
            {
                const uint3 l = uint3(v - lo);
                const uint bit = l.x + 4u * l.y + 16u * l.z;
                const uint word = (bit < 32u) ? mask.x : mask.y;
                if ((word >> (bit & 31u)) & 1u)
                {
                    const uint3 sv = uint3(v + header.xyz) & (SWV_N - 1u);
                    const uint voxel = sv.x + SWV_N * (sv.y + SWV_N * sv.z);
                    float tHit = tv;
                #if SW_VOXEL_SKIP_ORIGIN == 2
                    // (2: in the origin's voxel, the ray hits its plane where it crosses it from in front, inside the
                    // voxel; otherwise, leaving the surface or along it, it goes on)
                    if (all(v == originVoxel))
                    {
                        tHit = -1.f;
                        const uint2 w = SWV_LOAD2(base + SWV_BRICK_BYTES + voxel * 8u);
                        if ((w.y & 256u) == 0u)
                        {
                            const float3 n = SWVOctDecode8((w.x >> 16) & 255u, w.y & 255u);
                            const float s = dot(n, P - (float3(v) + 0.5f)) - SWVPlaneOffset(w.x), r = dot(n, V);
                            const float tOut = min(min(tNextV.x, tNextV.y), min(tNextV.z, tExitB));
                            if (s >= 0.f && r < -1e-8f && -s / r < tOut) tHit = max(-s / r, tv);
                        }
                    }
                #elif SW_VOXEL_SKIP_ORIGIN == 1
                    if (all(v == originVoxel)) tHit = -1.f;
                #endif
                #if SW_VOXEL_PLANES > 0
                    if (tHit >= 0.f)
                    {
                        // The voxel's surface as its plane, a slab SW_VOXEL_PLANES thick each side: hit where the ray is
                        // in the slab inside the voxel ([tv, the voxel's exit))
                        const uint2 w = SWV_LOAD2(base + SWV_BRICK_BYTES + voxel * 8u);
                        if ((w.y & 256u) == 0u)
                        {
                            const float3 n = SWVOctDecode8((w.x >> 16) & 255u, w.y & 255u);
                            const float d = SWVPlaneOffset(w.x);
                            const float s = dot(n, P - (float3(v) + 0.5f)) - d, r = dot(n, V);
                            const float tOut = min(min(tNextV.x, tNextV.y), min(tNextV.z, tExitB));
                            float a = -1e30f, b = 1e30f;
                            if (abs(r) > 1e-8f)
                            {
                                const float ta = (-SW_VOXEL_PLANE_HALF - s) / r, tb = (SW_VOXEL_PLANE_HALF - s) / r;
                                a = min(ta, tb); b = max(ta, tb);
                            }
                            else if (abs(s + r * tv) > SW_VOXEL_PLANE_HALF) a = 1e30f;
                            tHit = max(a, tHit);
                            if (tHit > min(b, tOut)) tHit = -1.f;  // (missed: on to the next voxel)
                        }
                    }
                #endif
                #if SW_VOXEL_SPLAT > 0
                    if (tHit >= 0.f)
                    {
                        // The voxel's surface as a splat (SWVSplat): where the ray crosses its plane in the voxel, hit
                        // with the splat's opacity there
                        const SWVSplat sp = SWVSplatUnpack(SWV_LOAD(base + SWV_SPLAT_OFFSET + voxel * 4u));
                        float alpha = saturate(sp.area);
                        bool crossed = false;  // (the ray through its plane inside the voxel)
                    #if SW_VOXEL_SPLAT >= 2
                        const uint2 w = SWV_LOAD2(base + SWV_BRICK_BYTES + voxel * 8u);
                        if ((w.y & 256u) == 0u)
                        {
                            const float3 n = SWVOctDecode8((w.x >> 16) & 255u, w.y & 255u);
                            const float3 c = float3(v) + 0.5f;
                            const float s = dot(n, P - c) - SWVPlaneOffset(w.x), r = dot(n, V);
                            const float tOut = min(min(tNextV.x, tNextV.y), min(tNextV.z, tExitB));
                            const float tp = (abs(r) > 1e-8f) ? -s / r : -1.f;
                            if (tp < tHit || tp > tOut) alpha = 0.f;
                            else
                            {
                                float3 bu, bv;
                                SWVSplatBasis(n, bu, bv);
                                crossed = true;
                                const float3 h = P + V * tp - c;
                                const float du = dot(h, bu) - sp.centre.x, dv = dot(h, bv) - sp.centre.y;
                                const float x = du * sp.c + dv * sp.s, y = dv * sp.c - du * sp.s;
                            #if SW_VOXEL_SPLAT == 2
                                const float hx = 1.7320508f * sp.s1, hy = 1.7320508f * sp.s2;
                                alpha = (abs(x) <= hx && abs(y) <= hy) ? saturate(sp.area / (4.f * hx * hy)) : 0.f;
                            #else
                                const float peak = saturate(sp.area / (6.2831853f * sp.s1 * sp.s2));
                                alpha = peak * exp(-0.5f * (x * x / (sp.s1 * sp.s1) + y * y / (sp.s2 * sp.s2)));
                            #endif
                                tHit = tp;
                            }
                        }
                    #endif
                    #if SW_VOXEL_SPLAT_EDGES && SW_VOXEL_SPLAT >= 2
                        // (SW_VOXEL_SPLAT_EDGES: inside a surface that goes on, its neighbours all there: opaque where the
                        // ray crosses the plane in the voxel, so neighbouring splats leave no seams)
                        if (crossed && (SWV_LOAD(base + SWV_SPLAT_OFFSET + voxel * 4u) & (1u << 29)) != 0u) alpha = 1.f;
                    #endif
                        if (alpha <= 0.f || SWVSplatDither(O, D, voxel) >= alpha) tHit = -1.f;
                    }
                #endif
                    if (tHit >= 0.f)
                {
                    hit.found = true;
                    hit.t = tHit;
                    hit.level = level;
                    hit.voxel = voxel;
                    hit.size = size;
                    // Which side of the voxel's plane the ray's origin is on (voxels, + in front): a ray from in front
                    // of a surface meets its front face whichever way the voxel is entered (a probe just over a floor,
                    // its level rays into the floor's voxels from the side)
                    {
                        const uint2 w = SWV_LOAD2(base + SWV_BRICK_BYTES + voxel * 8u);
                        if ((w.y & 256u) == 0u)
                        {
                            const float3 n = SWVOctDecode8((w.x >> 16) & 255u, w.y & 255u);
                            const float s = dot(n, P - (float3(v) + 0.5f)) - SWVPlaneOffset(w.x);
                            hit.originSide = s;
                        #if SW_VOXEL_PLANE_DEPTH && SW_VOXEL_PLANES == 0
                            // (SW_VOXEL_PLANE_DEPTH: the hit's distance where the ray crosses the plane inside the voxel,
                            // not where it enters the voxel, up to a voxel short (its probe's distances then say the
                            // surfaces it sees are nearer than they are, and its visibility test takes them for hidden))
                            const float r = dot(n, V);
                            if (abs(r) > 1e-8f)
                            {
                                const float tOut = min(min(tNextV.x, tNextV.y), min(tNextV.z, tExitB));
                                hit.t = clamp(-s / r, tHit, tOut);
                            }
                        #endif
                        }
                        else hit.originSide = 1e30f;
                    }
                    return true;
                }
                }
                if (tNextV.x <= tNextV.y && tNextV.x <= tNextV.z) { tv = tNextV.x; v.x += stepDir.x; tNextV.x += aV.x; if (v.x < lo.x || v.x > lo.x + 3) break; }
                else if (tNextV.y <= tNextV.z) { tv = tNextV.y; v.y += stepDir.y; tNextV.y += aV.y; if (v.y < lo.y || v.y > lo.y + 3) break; }
                else { tv = tNextV.z; v.z += stepDir.z; tNextV.z += aV.z; if (v.z < lo.z || v.z > lo.z + 3) break; }
            }
        }
        if (tExitB >= t1) break;
        if (tNextB.x <= tNextB.y && tNextB.x <= tNextB.z) { t = tNextB.x; brick.x += stepDir.x; tNextB.x += tDeltaB.x; if (brick.x < 0 || brick.x >= int(SWV_B)) break; }
        else if (tNextB.y <= tNextB.z) { t = tNextB.y; brick.y += stepDir.y; tNextB.y += tDeltaB.y; if (brick.y < 0 || brick.y >= int(SWV_B)) break; }
        else { t = tNextB.z; brick.z += stepDir.z; tNextB.z += tDeltaB.z; if (brick.z < 0 || brick.z >= int(SWV_B)) break; }
    }
    return false;
}

// The first voxel along a ray in [tmin, tmax), from level firstLevel out: each level takes the part of the ray
// from where the finer ones left it to where it leaves the level's own window
// The distance along a ray (P, V in a level's voxels) to where it enters voxel v; a ray that passes by it (the sweep's
// lines are digital, up to a voxel off the true ray, ProbeTraceRGS.hlsl's ProbeSweep): where it reaches the voxel's
// slice across axis a
float SWVSweepVoxelDistance(float3 P, float3 V, int3 v, uint a)
{
    const float3 rV = clamp(rcp(V), -1e27f, 1e27f);
    const float3 ta = (float3(v) - P) * rV, tb = (float3(v) + 1.f - P) * rV;
    const float tin = max(max(min(ta.x, tb.x), min(ta.y, tb.y)), min(ta.z, tb.z));
    const float tout = min(min(max(ta.x, tb.x), max(ta.y, tb.y)), max(ta.z, tb.z));
    if (tin <= tout) return tin;
    return ((float(v[a]) + (V[a] > 0.f ? 0.f : 1.f)) - P[a]) * rV[a];
}

// A probe ray's hit as the sweep found it (key: ProbeTraceRGS.hlsl's ProbeSweep; 0xFFFFFFFF none)
SWVHit SWVSweepHit(float3 O, float3 D, float tmax, uint key, uint firstLevel)
{
    SWVHit hit;
    hit.found = false; hit.t = tmax; hit.level = 0; hit.voxel = 0; hit.size = 0.f; hit.inside = false; hit.originSide = 1e30f;
    if (key == 0xFFFFFFFFu) return hit;
    const uint level = firstLevel + ((key >> 21) & 3u);
    const uint voxel = key & 0x1FFFFFu;
    const int4 header = SWVLevelHeader(level);
    const float size = asfloat(header.w);
    const float3 P = (O - float3(header.xyz) * size) / size, V = D / size;
    const int3 sv = int3(voxel % SWV_N, (voxel / SWV_N) % SWV_N, voxel / (SWV_N * SWV_N));
    const int3 v = (sv - header.xyz) & int(SWV_N - 1u);
    const float3 aD = abs(D);
    const uint a = (aD.x >= aD.y && aD.x >= aD.z) ? 0u : (aD.y >= aD.z ? 1u : 2u);
    const float t = max(SWVSweepVoxelDistance(P, V, v, a), 0.f);
    if (t > tmax) return hit;
    hit.found = true; hit.t = t; hit.level = level; hit.voxel = voxel; hit.size = size;
    const uint2 w = SWV_LOAD2(SWV_HEADER_BYTES + level * SWV_LEVEL_BYTES + SWV_BRICK_BYTES + voxel * 8u);
    if ((w.y & 256u) == 0u)
    {
        const float3 n = SWVOctDecode8((w.x >> 16) & 255u, w.y & 255u);
        hit.originSide = dot(n, P - (float3(v) + 0.5f)) - SWVPlaneOffset(w.x);
    }
    return hit;
}

SWVHit SWVTrace(float3 O, float3 D, float tmin, float tmax, uint firstLevel)
{
    SWVHit hit;
    hit.found = false; hit.t = tmax; hit.level = 0; hit.voxel = 0; hit.size = 0.f; hit.inside = false; hit.originSide = 1e30f;
    const uint numLevels = min(SWV_LOAD(128u), SWV_MAX_LEVELS);
    const float3 rD = clamp(rcp(D), -1e27f, 1e27f);
    float t = tmin;
    [loop] for (uint level = firstLevel; level < numLevels; level++)
    {
        const int4 header = SWVLevelHeader(level);
        const float size = asfloat(header.w);
        // SW_VOXEL_CONE_K > 0: the ray leaves the level where its cone (SW_VOXEL_CONE_ANGLE wide, a probe ray's share of
        // the sphere) is SW_VOXEL_CONE_K of its voxels wide, as the coarser level's voxels suit it from there
        // (the last level to the end)
        const float tLimit = (SW_VOXEL_CONE_K > 0.f && level + 1u < numLevels) ? max(t, SW_VOXEL_CONE_K * size / SW_VOXEL_CONE_ANGLE) : tmax;
        if (SWVTraceLevel(level, O, D, t, min(tmax, tLimit), hit)) { hit.inside = hit.t <= tmin; return hit; }
        // Where the ray leaves this level's window: the next level goes on from there
        const float3 lo = float3(header.xyz) * size, hi = lo + float(SWV_N) * size;
        const float3 ta = (lo - O) * rD, tb = (hi - O) * rD;
        const float tEnter = max(max(min(ta.x, tb.x), min(ta.y, tb.y)), min(ta.z, tb.z));
        const float tExit = min(min(max(ta.x, tb.x), max(ta.y, tb.y)), max(ta.z, tb.z));
        // (a ray that starts outside the window and never enters it: on from where it was)
        if (tEnter <= tExit && tExit > t && tEnter <= t) t = min(tExit, tLimit);
        if (t >= tmax) break;
    }
    return hit;
}

#endif // SW_VOXEL_HLSL

/*
* Voxelizes the static scene into one level of the probe rays' voxel clipmap (include/SWVoxel.hlsl; prototype,
* docs/GameIntegration.md 12). Run as software ray generation shaders (SoftwareRayGen.hlsl) for their bindings: the
* full TinyBVH's world space triangles (SW_NODES + 1), the materials and textures. SW_LEVEL is the level.
*
*   VoxelBuild    a thread per triangle: every voxel the level's window moved into (new: outside the window before
*                 its move; the level is a ring buffer, include/SWVoxel.hlsl) the triangle overlaps (a conservative
*                 test) adds the surface there to its accumulator: albedo at the mip whose texels match the voxel
*                 (an alpha tested one's coverage there decides, per voxel, whether it is solid), front side
*                 normal, emissive; and every voxel of the changed box (header byte 416: the scene changed there)
*   VoxelBuildCells the same over the whole world's instances at rest as cluster LOD's cells hold them (RTXGI_SW_VOXEL_CELLS:
*                 the cut's detail, the attributes baked at the cluster triangles' corners)
*   VoxelResolve  a thread per brick of 4 x 4 x 4 voxels: a new (or changed) one's occupancy bits and each voxel's averages, the
*                 accumulators cleared for the next build
*
* A game would rasterize the voxels (a projection per dominant axis, conservative rasterization); the buffer's
* layout is the trace's contract, not how it is filled.
*/

#include "include/HitAlbedo.hlsl"

RWByteAddressBuffer VoxelRW : register(u0, space3);
#define SWV_LOAD(a)  VoxelRW.Load(a)
#define SWV_LOAD2(a) VoxelRW.Load2(a)
#define SWV_LOAD4(a) VoxelRW.Load4(a)
#include "include/SWVoxel.hlsl"

#define SWV_ALLOC_LEVELS 6u
#ifndef SW_VOXEL_SPLAT_BUILD
#define SW_VOXEL_SPLAT_BUILD 0 // 1: each voxel's covered area and its spread measured (the trace's splats, include/SWVoxel.hlsl)
#endif
#ifndef SW_VOXEL_THIN
#define SW_VOXEL_THIN 0  // 1: a voxel per column of a triangle's dominant axis (VoxelBuild), not every voxel it touches (measured: slightly closer to hardware RT, but probe trace 15% and moving camera p99 45% slower)
#endif
#define SWV_ACC_BASE     (SWV_HEADER_BYTES + SWV_ALLOC_LEVELS * SWV_LEVEL_BYTES)
#define SWV_ACC_BYTES    96u // albedo rgb (8 bits a sample), count; normal xyz (x 127, signed), the covered area (x 256);
                             // emissive rgb (x 64), its points' x sum; the surface's points from the voxel's centre (x 256,
                             // signed), y sum; then (SW_VOXEL_SPLAT_BUILD) z sum (x 256), xx yy zz, xy xz yz (x 1024), samples

uint VoxelHash(uint3 v)
{
    uint h = v.x * 0x9E3779B9u ^ v.y * 0x85EBCA6Bu ^ v.z * 0xC2B2AE35u;
    h ^= h >> 16; h *= 0x7FEB352Du; h ^= h >> 15; h *= 0x846CA68Bu; h ^= h >> 16;
    return h;
}

// Whether a triangle (in voxel units) overlaps the unit box at b: its plane, then its three edges in each axis'
// projection (Schwarz and Seidel's conservative test)
bool VoxelTriOverlap(float3 p0, float3 p1, float3 p2, float3 n, float3 b)
{
    const float3 c = float3(n.x > 0.f ? 1.f : 0.f, n.y > 0.f ? 1.f : 0.f, n.z > 0.f ? 1.f : 0.f);
    const float d1 = dot(n, c - p0), d2 = dot(n, (1.f - c) - p0);
    const float nb = dot(n, b);
    if ((nb + d1) * (nb + d2) > 0.f) return false;
    const float3 e[3] = { p1 - p0, p2 - p1, p0 - p2 };
    const float3 p[3] = { p0, p1, p2 };
    const float sz = n.z >= 0.f ? 1.f : -1.f, sx = n.x >= 0.f ? 1.f : -1.f, sy = n.y >= 0.f ? 1.f : -1.f;
    [unroll] for (uint i = 0; i < 3; i++)
    {
        const float2 nxy = float2(-e[i].y, e[i].x) * sz;
        if (dot(nxy, b.xy) - dot(nxy, p[i].xy) + max(0.f, nxy.x) + max(0.f, nxy.y) < 0.f) return false;
        const float2 nyz = float2(-e[i].z, e[i].y) * sx;
        if (dot(nyz, b.yz) - dot(nyz, p[i].yz) + max(0.f, nyz.x) + max(0.f, nyz.y) < 0.f) return false;
        const float2 nzx = float2(-e[i].x, e[i].z) * sy;
        if (dot(nzx, b.zx) - dot(nzx, p[i].zx) + max(0.f, nzx.x) + max(0.f, nzx.y) < 0.f) return false;
    }
    return true;
}

// The current hit's triangle's surface (hit state macros), filtered to the voxel's size: what is the same for all its
// voxels, read once (VoxelSurfaceSetup), then per voxel a texture sample (VoxelAlbedoCoverage)
struct VoxelSurface
{
    float3 albedo;     // the material's
    float  opacity;
    int    texIdx;     // its albedo texture (< 0: none)
    float  mip;        // the texture's mip whose texels match a voxel
    float2 uv0, uv1, uv2;
    float3 emissive;   // the material's
    int    emissiveTexIdx;
    float  emissiveMip;
};

VoxelSurface VoxelSurfaceSetup(float footprint)
{
    VoxelSurface s = (VoxelSurface)0;
    GeometryData geometry;
    GetGeometryData(InstanceID(), GeometryIndex(), geometry);
    const Material material = GetMaterial(geometry);
    s.albedo = material.albedo;
    s.opacity = material.opacity;
    s.texIdx = material.albedoTexIdx;
    s.emissive = material.emissiveColor;
    s.emissiveTexIdx = any(s.emissive > 0.f) ? material.emissiveTexIdx : -1;
    if (s.texIdx < 0 && s.emissiveTexIdx < 0) return s;
    Vertex vertices[3];
    LoadVerticesPosUV0(InstanceID(), PrimitiveIndex(), geometry, vertices);
    s.uv0 = vertices[0].uv0; s.uv1 = vertices[1].uv0; s.uv2 = vertices[2].uv0;
    if (s.emissiveTexIdx >= 0)
    {
        uint ew, eh, en;
        GetTex2D(s.emissiveTexIdx).GetDimensions(0, ew, eh, en);
        s.emissiveMip = en / 2.f;  // (as HitEmissive)
    }
    if (s.texIdx < 0) return s;
    const float3x4 o2w = ObjectToWorld3x4();
    const float3 p0 = mul(o2w, float4(vertices[0].position, 1.f));
    const float3 p1 = mul(o2w, float4(vertices[1].position, 1.f));
    const float3 p2 = mul(o2w, float4(vertices[2].position, 1.f));
    const float worldArea = length(cross(p1 - p0, p2 - p0));
    const float2 e1 = s.uv1 - s.uv0, e2 = s.uv2 - s.uv0;
    const float uvArea = abs(e1.x * e2.y - e2.x * e1.y);
    uint width, height, numLevels;
    GetTex2D(s.texIdx).GetDimensions(0, width, height, numLevels);
    const float texels = footprint * sqrt(uvArea / max(worldArea, 1e-12f)) * sqrt(float(width) * float(height));
    s.mip = clamp(log2(max(texels, 1.f)), 0.f, float(numLevels - 1));
    return s;
}

// Albedo at barycentrics bary, and the coverage of an alpha tested surface there
float4 VoxelAlbedoCoverage(VoxelSurface s, float2 bary, bool opaque)
{
    if (s.texIdx < 0) return float4(s.albedo, opaque ? 1.f : s.opacity);
    const float2 uv = s.uv0 * (1.f - bary.x - bary.y) + s.uv1 * bary.x + s.uv2 * bary.y;
    const float4 texel = GetTex2D(s.texIdx).SampleLevel(GetBilinearWrapSampler(), uv, s.mip);
    return float4(s.albedo * texel.rgb, opaque ? 1.f : saturate(s.opacity * texel.a));
}

// Emissive at barycentrics bary (as HitEmissive)
float3 VoxelEmissive(VoxelSurface s, float2 bary)
{
    if (s.emissiveTexIdx < 0) return s.emissive;
    const float2 uv = s.uv0 * (1.f - bary.x - bary.y) + s.uv1 * bary.x + s.uv2 * bary.y;
    return s.emissive * GetTex2D(s.emissiveTexIdx).SampleLevel(GetBilinearWrapSampler(), uv, s.emissiveMip).rgb;
}

// ---[ A triangle's voxels ]---
// A triangle in the level's voxel units (from its window's first voxel), and the window's voxels the build writes:
// those outside the window before its move, and those in the level's changed box (header byte 416: the scene
// changed there)
struct VoxelTri
{
    float3 p0, p1, p2, n;
    float  area2, size;
    int3   lo, hi;              // its voxels' box, in the window
    int3   before;              // the window before its move, in the window's voxels
    int3   dirtyLo, dirtyHi;    // the changed box, in the window's voxels
    float3 origin;
};

bool VoxelIsNew(VoxelTri t, int3 cell)
{
    return !(all(cell >= t.before) && all(cell < t.before + int(SWV_N))) || (all(cell >= t.dirtyLo) && all(cell < t.dirtyHi));
}

// false: none of its voxels is the build's
bool VoxelTriSetup(float3 w0, float3 w1, float3 w2, out VoxelTri t)
{
    t = (VoxelTri)0;
    const int4 header = SWVLevelHeader(SW_LEVEL);
    t.size = asfloat(header.w);
    const float inv = 1.f / t.size;
    t.origin = float3(header.xyz);
    t.p0 = w0 * inv - t.origin; t.p1 = w1 * inv - t.origin; t.p2 = w2 * inv - t.origin;
    t.n = cross(t.p1 - t.p0, t.p2 - t.p0);
    t.area2 = dot(t.n, t.n);
    if (!(t.area2 > 1e-20f)) return false;
    t.lo = max(int3(floor(min(t.p0, min(t.p1, t.p2)))), 0);
    t.hi = min(int3(floor(max(t.p0, max(t.p1, t.p2)))), int(SWV_N) - 1);
    if (any(t.lo > t.hi)) return false;
    t.before = asint(SWV_LOAD4(256u + SW_LEVEL * 16u).xyz) - header.xyz;
    t.dirtyLo = asint(SWV_LOAD4(416u + SW_LEVEL * 32u).xyz) - header.xyz;
    t.dirtyHi = asint(SWV_LOAD4(432u + SW_LEVEL * 32u).xyz) - header.xyz;
    // Only the voxels the window moved into (outside the window before the move) or the changed box holds are new
    const bool inBefore = all(t.lo >= t.before) && all(t.hi < t.before + int(SWV_N));
    const bool touchesDirty = all(t.hi >= t.dirtyLo) && all(t.lo < t.dirtyHi);
    return !inBefore || touchesDirty;
}

// Where its surface comes from: the scene's material and textures (VoxelBuild), or cluster LOD's attributes baked
// at the cluster triangle's corners (VoxelBuildCells; ClusterBakeRGS.hlsl, as SWKernel.hlsl's SWKShade reads them)
struct VoxelSource
{
    bool baked;
    uint attr;       // the baked attributes' byte address
    VoxelSurface surf;
};

#define VOXEL_ATTR(a) ByteAddrBuffer[SW_PROXY_ROOT + SW_CLUSTER_SLOT + 4u].Load4(a)

float3 VoxelUnpackEmissive(uint w)
{
    return float3(w & 511u, (w >> 9) & 511u, (w >> 18) & 511u) * (exp2(float(w >> 27) - 15.f) / 511.f);
}

float4 VoxelSourceAlbedo(VoxelSource src, float2 bary, bool opaque)
{
    if (!src.baked) return VoxelAlbedoCoverage(src.surf, bary, opaque);
    const uint4 w0 = VOXEL_ATTR(src.attr);
    const float3 b = float3(1.f - bary.x - bary.y, bary.x, bary.y);
    const float3 r0 = float3(w0.x & 255u, (w0.x >> 8) & 255u, (w0.x >> 16) & 255u) * (1.f / 255.f);
    const float3 r1 = float3(w0.y & 255u, (w0.y >> 8) & 255u, (w0.y >> 16) & 255u) * (1.f / 255.f);
    const float3 r2 = float3(w0.z & 255u, (w0.z >> 8) & 255u, (w0.z >> 16) & 255u) * (1.f / 255.f);
    const float coverage = (float(w0.x >> 24) * b.x + float(w0.y >> 24) * b.y + float(w0.z >> 24) * b.z) * (1.f / 255.f);
    return float4(r0 * r0 * b.x + r1 * r1 * b.y + r2 * r2 * b.z, opaque ? 1.f : coverage);
}

float3 VoxelSourceEmissive(VoxelSource src, float2 bary)
{
    if (!src.baked) return VoxelEmissive(src.surf, bary);
    const uint4 w0 = VOXEL_ATTR(src.attr), w1 = VOXEL_ATTR(src.attr + 16u);
    return VoxelUnpackEmissive(w0.w) * (1.f - bary.x - bary.y) + VoxelUnpackEmissive(w1.x) * bary.x + VoxelUnpackEmissive(w1.y) * bary.y;
}

void VoxelWriteTri(VoxelTri t, VoxelSource src, bool mirrored, bool opaque)
{
    const float3 p0 = t.p0, p1 = t.p1, p2 = t.p2, n = t.n, origin = t.origin;
    const float area2 = t.area2;
    const int3 lo = t.lo, hi = t.hi;
    const float3 frontNormal = normalize(n) * (mirrored ? -1.f : 1.f);

    // Over the columns of its dominant axis' projection, the voxels the plane passes through in each
    const float3 an = abs(n);
    const uint axis = (an.x >= an.y && an.x >= an.z) ? 0u : (an.y >= an.z ? 1u : 2u);
    const uint ua = (axis + 1u) % 3u, va = (axis + 2u) % 3u;
    const float d = dot(n, p0);
    for (int u = lo[ua]; u <= hi[ua]; u++)
    {
        for (int v = lo[va]; v <= hi[va]; v++)
        {
            // The plane's depth over the column's square: its range at the corners
            float zmin = 1e30f, zmax = -1e30f;
            [unroll] for (uint k = 0; k < 4; k++)
            {
                const float cu = float(u + int(k & 1u)), cv = float(v + int(k >> 1));
                const float z = (d - n[ua] * cu - n[va] * cv) / n[axis];
                zmin = min(zmin, z); zmax = max(zmax, z);
            }
            const int z0 = max(int(floor(zmin)), lo[axis]), z1 = min(int(floor(zmax)), hi[axis]);
        #if SW_VOXEL_THIN
            // SW_VOXEL_THIN: one voxel a column, where the plane crosses the column's middle (or the nearest of the
            // column's voxels the triangle overlaps): a surface one voxel thick along its dominant axis, which still
            // stops every ray (the trace steps an axis at a time, so it meets each column's voxel), not the two or
            // three of every voxel it touches (the conservative test's: floors a voxel high, every occluder fatter)
            int zPick = 1 << 30;
            {
                const float zc = (d - n[ua] * (float(u) + 0.5f) - n[va] * (float(v) + 0.5f)) / n[axis];
                const int zm = int(floor(zc));
                for (int z = z0; z <= z1; z++)
                {
                    int3 cell;
                    cell[axis] = z; cell[ua] = u; cell[va] = v;
                    if (abs(z - zm) < abs(zPick - zm) && VoxelTriOverlap(p0, p1, p2, n, float3(cell))) zPick = z;
                }
            }
            if (zPick == (1 << 30)) continue;
            for (int z = zPick; z <= zPick; z++)
        #else
            for (int z = z0; z <= z1; z++)
        #endif
            {
                int3 cell;
                cell[axis] = z; cell[ua] = u; cell[va] = v;
                if (!VoxelIsNew(t, cell)) continue;
            #if !SW_VOXEL_THIN
                if (!VoxelTriOverlap(p0, p1, p2, n, float3(cell))) continue;
            #endif
                // The surface at the voxel's centre, projected onto the triangle (barycentrics clamped)
                const float3 q = float3(cell) + 0.5f;
                const float3 qp = q - n * (dot(n, q - p0) / area2);
                float b1 = dot(cross(qp - p0, p2 - p0), n) / area2;
                float b2 = dot(cross(p1 - p0, qp - p0), n) / area2;
                b1 = saturate(b1); b2 = saturate(b2);
                if (b1 + b2 > 1.f) { const float s = 1.f / (b1 + b2); b1 *= s; b2 *= s; }
                const float4 ac = VoxelSourceAlbedo(src, float2(b1, b2), opaque);
                if (!opaque)
                {
                    // An alpha tested surface: solid in the voxel by its coverage there
                    const uint3 world = uint3(int3(origin) + cell);
                    if (float(VoxelHash(world) >> 8) * (1.f / 16777216.f) >= ac.w) continue;
                }
                const float3 emissive = VoxelSourceEmissive(src, float2(b1, b2));
                const uint3 sc = uint3(int3(origin) + cell) & (SWV_N - 1u);  // (stored where the ring buffer puts it)
                const uint a = SWV_ACC_BASE + (sc.x + SWV_N * (sc.y + SWV_N * sc.z)) * SWV_ACC_BYTES;
                const uint3 alb = (uint3)(saturate(ac.rgb) * 255.f + 0.5f);
                const int3 nq = int3(round(frontNormal * 127.f));
                const uint3 em = (uint3)(min(max(emissive, 0.f) * 64.f, 65535.f) + 0.5f);
                uint previous;
                VoxelRW.InterlockedAdd(a + 0u, alb.x, previous);
                VoxelRW.InterlockedAdd(a + 4u, alb.y, previous);
                VoxelRW.InterlockedAdd(a + 8u, alb.z, previous);
                VoxelRW.InterlockedAdd(a + 12u, 1u, previous);
                VoxelRW.InterlockedAdd(a + 16u, asuint(nq.x), previous);
                VoxelRW.InterlockedAdd(a + 20u, asuint(nq.y), previous);
                VoxelRW.InterlockedAdd(a + 24u, asuint(nq.z), previous);
                VoxelRW.InterlockedAdd(a + 32u, em.x, previous);
                VoxelRW.InterlockedAdd(a + 36u, em.y, previous);
                VoxelRW.InterlockedAdd(a + 40u, em.z, previous);
                // The surface's point there, from the voxel's centre (x 256, signed): the plane's offset
                const int3 off = int3(round(clamp(p0 + b1 * (p1 - p0) + b2 * (p2 - p0) - q, -2.f, 2.f) * 256.f));
                VoxelRW.InterlockedAdd(a + 48u, asuint(off.x), previous);
                VoxelRW.InterlockedAdd(a + 52u, asuint(off.y), previous);
                VoxelRW.InterlockedAdd(a + 56u, asuint(off.z), previous);
            #if SW_VOXEL_SPLAT_BUILD
                {
                    // How much of the voxel the triangle covers, and where: 4 x 4 samples over the voxel's square across
                    // the dominant axis, each where the plane is there, counted if in the voxel and the triangle
                    uint count = 0u;
                    float3 sum = 0.f, sq = 0.f, cr = 0.f;
                    [unroll] for (uint i = 0; i < 16u; i++)
                    {
                        const float cu = float(u) + (float(i & 3u) + 0.5f) * 0.25f, cv = float(v) + (float(i >> 2) + 0.5f) * 0.25f;
                        const float z = (d - n[ua] * cu - n[va] * cv) / n[axis];
                        if (floor(z) != float(cell[axis])) continue;
                        float3 pt;
                        pt[axis] = z; pt[ua] = cu; pt[va] = cv;
                        const float c1 = dot(cross(pt - p0, p2 - p0), n) / area2, c2 = dot(cross(p1 - p0, pt - p0), n) / area2;
                        if (c1 < 0.f || c2 < 0.f || c1 + c2 > 1.f) continue;
                        const float3 rel = pt - q;
                        count++; sum += rel; sq += rel * rel; cr += float3(rel.x * rel.y, rel.x * rel.z, rel.y * rel.z);
                    }
                    if (count > 0u)
                    {
                        // (the area in the plane: the square's samples over the plane's slope to it)
                        const float areaIn = float(count) / 16.f / max(abs(normalize(n)[axis]), 0.5f);
                        VoxelRW.InterlockedAdd(a + 28u, (uint)round(areaIn * 256.f), previous);
                        const int3 s = int3(round(sum * 256.f)), q2 = int3(round(sq * 1024.f)), c2i = int3(round(cr * 1024.f));
                        VoxelRW.InterlockedAdd(a + 44u, asuint(s.x), previous);
                        VoxelRW.InterlockedAdd(a + 60u, asuint(s.y), previous);
                        VoxelRW.InterlockedAdd(a + 64u, asuint(s.z), previous);
                        VoxelRW.InterlockedAdd(a + 68u, asuint(q2.x), previous);
                        VoxelRW.InterlockedAdd(a + 72u, asuint(q2.y), previous);
                        VoxelRW.InterlockedAdd(a + 76u, asuint(q2.z), previous);
                        VoxelRW.InterlockedAdd(a + 80u, asuint(c2i.x), previous);
                        VoxelRW.InterlockedAdd(a + 84u, asuint(c2i.y), previous);
                        VoxelRW.InterlockedAdd(a + 88u, asuint(c2i.z), previous);
                        VoxelRW.InterlockedAdd(a + 92u, count, previous);
                    }
                }
            #endif
            }
        }
    }
}

void VoxelBuild()
{
    const uint tri = DispatchRaysIndex().x;
    // (the level's occupied rows, cleared for the resolve to set: no one else writes them during the build)
    if (tri == 0u) VoxelRW.Store3(160u + SW_LEVEL * 12u, uint3(0u, 0u, 0u));
    if (tri >= DispatchRaysDimensions().x) return;
    const float4 t0 = SWTri(tri * 3), t1 = SWTri(tri * 3 + 1), t2 = SWTri(tri * 3 + 2);
    const uint instance = asuint(t0.w), geometry = asuint(t1.w), primitive = asuint(t2.w);
    VoxelTri t;
    if (!VoxelTriSetup(t2.xyz, t2.xyz + t1.xyz, t2.xyz + t0.xyz, t)) return;
    SWSetHitFull(instance, geometry, primitive, 0.f, true);
    VoxelSource src;
    src.baked = false; src.attr = 0u;
    src.surf = VoxelSurfaceSetup(t.size);
    VoxelWriteTri(t, src, (geometry & SW_GEOMETRY_MIRRORED) != 0, (geometry & SW_GEOMETRY_OPAQUE) != 0);
}

// ---[ The scene as cluster LOD's cells hold it (RTXGI_SW_VOXEL_CELLS) ]---
// Every instance at rest, the whole world's, at the cut's detail (ClusterBVH_D3D12.cpp): the cells' triangles in its
// arena, a thread each. The level's list of cells (those that reach its new voxels; per level, after the accumulators): per cell 64 bytes, (its first triangle float4 in the
// arena, its triangles, its first thread, 0) and the 3 rows of its space to world (an instance's own cell: object
// space; the others world space). At header byte 640 + level * 8 the count, then the threads.
#define SWV_CELLS_OFFSET (SWV_ACC_BASE + SWV_N * SWV_N * SWV_N * SWV_ACC_BYTES)
#define SWV_CELL_LIST_BYTES (32768u * 64u) // (SW_CELL_MAX cells: a level's list)
#define VOXEL_ARENA_TRI(i) asfloat(ByteAddrBuffer[SW_PROXY_ROOT + 37u].Load4((i) * 16u))

void VoxelBuildCells()
{
    const uint thread = DispatchRaysIndex().x;
    if (thread == 0u) VoxelRW.Store3(160u + SW_LEVEL * 12u, uint3(0u, 0u, 0u));
    const uint2 counts = VoxelRW.Load2(640u + SW_LEVEL * 8u);
    const uint listBase = SWV_CELLS_OFFSET + SW_LEVEL * SWV_CELL_LIST_BYTES;
    if (thread >= counts.y || counts.x == 0u) return;
    // Its cell: the last whose first thread is at most this one
    uint a = 0u, b = counts.x - 1u;
    while (a < b)
    {
        const uint m = (a + b + 1u) >> 1;
        if (VoxelRW.Load(listBase + m * 64u + 8u) <= thread) a = m; else b = m - 1u;
    }
    const uint4 cell = VoxelRW.Load4(listBase + a * 64u);
    const uint local = thread - cell.z;
    if (local >= cell.y) return;
    const float4 r0 = asfloat(VoxelRW.Load4(listBase + a * 64u + 16u));
    const float4 r1 = asfloat(VoxelRW.Load4(listBase + a * 64u + 32u));
    const float4 r2 = asfloat(VoxelRW.Load4(listBase + a * 64u + 48u));
    const uint i = cell.x + local * 3u;
    // (SWKernel.hlsl's triangles: (v2 - v0, instance), (v1 - v0, primitive | flags), (v0, cluster triangle))
    const float4 t0 = VOXEL_ARENA_TRI(i), t1 = VOXEL_ARENA_TRI(i + 1u), t2 = VOXEL_ARENA_TRI(i + 2u);
    const float3 o0 = t2.xyz, o1 = t2.xyz + t1.xyz, o2 = t2.xyz + t0.xyz;
    const float3 w0 = float3(dot(r0, float4(o0, 1.f)), dot(r1, float4(o0, 1.f)), dot(r2, float4(o0, 1.f)));
    const float3 w1 = float3(dot(r0, float4(o1, 1.f)), dot(r1, float4(o1, 1.f)), dot(r2, float4(o1, 1.f)));
    const float3 w2 = float3(dot(r0, float4(o2, 1.f)), dot(r1, float4(o2, 1.f)), dot(r2, float4(o2, 1.f)));
    VoxelTri t;
    if (!VoxelTriSetup(w0, w1, w2, t)) return;
    const uint flags = asuint(t1.w);
    // (mirrored: the triangle's own flag, and a space to world that turns it inside out)
    const bool flip = dot(cross(r0.xyz, r1.xyz), r2.xyz) < 0.f;
    VoxelSource src = (VoxelSource)0;
    src.baked = true;
    src.attr = asuint(t2.w) * 32u; // (SWK_ATTR_BYTES)
    VoxelWriteTri(t, src, ((flags & 0x40000000u) != 0u) != flip, (flags & 0x80000000u) != 0u);
}

uint VoxelOctEncode8(float3 n, out uint y)
{
    n /= (abs(n.x) + abs(n.y) + abs(n.z));
    float2 f = n.xy;
    if (n.z < 0.f) f = (1.f - abs(n.yx)) * float2(n.x >= 0.f ? 1.f : -1.f, n.y >= 0.f ? 1.f : -1.f);
    const uint2 q = (uint2)round(saturate(f * 0.5f + 0.5f) * 255.f);
    y = q.y;
    return q.x;
}

uint VoxelPackEmissive(float3 e)
{
    const float m = max(e.r, max(e.g, e.b));
    if (!(m > 1e-4f)) return 0u;
    const int ex = clamp(int(floor(log2(m))) + 1 + 15, 0, 31);
    const float scale = 63.f / exp2(float(ex) - 15.f);
    const uint3 q = (uint3)min(round(e * scale), 63.f);
    return q.r | (q.g << 6) | (q.b << 12) | (uint(ex) << 18);
}

void VoxelResolve()
{
    // A thread per stored brick: the window's brick it holds (the one in the window that is it mod SWV_B)
    const uint brick = DispatchRaysIndex().x;
    if (brick >= SWV_B * SWV_B * SWV_B) return;
    const uint3 sb = uint3(brick % SWV_B, (brick / SWV_B) % SWV_B, brick / (SWV_B * SWV_B));
    const uint base = SWV_HEADER_BYTES + SW_LEVEL * SWV_LEVEL_BYTES;
    const int3 originB = SWVLevelHeader(SW_LEVEL).xyz >> 2;
    const int3 wb = originB + int3((int3(sb) - originB) & int(SWV_B - 1u));
    const int3 beforeB = asint(SWV_LOAD4(256u + SW_LEVEL * 16u).xyz) >> 2;
    // (the changed box: in world voxels, a multiple of a brick)
    const int3 dirtyLoB = asint(SWV_LOAD4(416u + SW_LEVEL * 32u).xyz) >> 2, dirtyHiB = asint(SWV_LOAD4(432u + SW_LEVEL * 32u).xyz) >> 2;
    const bool changed = all(wb >= dirtyLoB) && all(wb < dirtyHiB);
    uint2 mask;
    if (all(wb >= beforeB) && all(wb < beforeB + int(SWV_B)) && !changed)
    {
        // Kept from before the move: only its rows (counted again, the rows were cleared by the build)
        mask = VoxelRW.Load2(base + brick * 8u);
    }
    else
    {
        mask = uint2(0u, 0u);
        for (uint bit = 0; bit < 64u; bit++)
        {
            const uint3 v = sb * 4u + uint3(bit & 3u, (bit >> 2) & 3u, bit >> 4);
            const uint index = v.x + SWV_N * (v.y + SWV_N * v.z);
            const uint a = SWV_ACC_BASE + index * SWV_ACC_BYTES;
            const uint4 acc0 = VoxelRW.Load4(a);
            if (acc0.w == 0u) continue;
            const uint4 acc1 = VoxelRW.Load4(a + 16u), acc2 = VoxelRW.Load4(a + 32u), acc3 = VoxelRW.Load4(a + 48u);
            VoxelRW.Store4(a, uint4(0u, 0u, 0u, 0u));
            VoxelRW.Store4(a + 16u, uint4(0u, 0u, 0u, 0u));
            VoxelRW.Store4(a + 32u, uint4(0u, 0u, 0u, 0u));
            VoxelRW.Store4(a + 48u, uint4(0u, 0u, 0u, 0u));
            if (bit < 32u) mask.x |= 1u << bit; else mask.y |= 1u << (bit - 32u);
            const float count = float(acc0.w);
            const float3 albedo = float3(acc0.xyz) / (255.f * count);
            const uint3 r = (uint3)round(sqrt(saturate(albedo)) * float3(31.f, 63.f, 31.f));
            const float3 nsum = float3(asint(acc1.xyz)) / (127.f * count);
            // Surfaces facing every way (a thin wall's two sides, a corner's many): no normal, a front face from anywhere
            uint ox = 0u, oy = 0u, noNormal = 0u;
            float3 nUnit = float3(0.f, 0.f, 1.f);
            if (length(nsum) > 0.3f) { nUnit = normalize(nsum); ox = VoxelOctEncode8(nUnit, oy); } else noNormal = 1u;
            // The plane: the average normal through the surface's average point (SWVPlaneOffset)
            const float planeOffset = dot(nUnit, float3(asint(acc3.xyz)) / (256.f * count));
            const uint po = (uint)round(saturate(planeOffset / (2.f * SWV_PLANE_RANGE) + 0.5f) * 255.f);
            const float3 emissive = float3(acc2.xyz) / (64.f * count);
            VoxelRW.Store2(base + SWV_BRICK_BYTES + index * 8u, uint2(r.x | (r.y << 5) | (r.z << 11) | (ox << 16) | (po << 24), oy | (noNormal << 8) | (VoxelPackEmissive(emissive) << 9)));
        #if SW_VOXEL_SPLAT_BUILD
            {
                // Its splat (include/SWVoxel.hlsl, SWVSplat): the area covered, and the covered points' mean and spread
                // in the plane (their covariance's axes)
                const uint4 acc4 = VoxelRW.Load4(a + 64u), acc5 = VoxelRW.Load4(a + 80u);
                VoxelRW.Store4(a + 64u, uint4(0u, 0u, 0u, 0u));
                VoxelRW.Store4(a + 80u, uint4(0u, 0u, 0u, 0u));
                const float area = float(acc1.w) / 256.f;
                const float samples = float(acc5.w);
                uint splat = 0u;
                if (samples > 0.f)
                {
                    const float3 m = float3(asint(acc2.w), asint(acc3.w), asint(acc4.x)) / (256.f * samples);
                    const float3 e2 = float3(asint(acc4.y), asint(acc4.z), asint(acc4.w)) / (1024.f * samples);
                    const float3 ex = float3(asint(acc5.x), asint(acc5.y), asint(acc5.z)) / (1024.f * samples);
                    const float3x3 C = float3x3(e2.x - m.x * m.x, ex.x - m.x * m.y, ex.y - m.x * m.z,
                                                ex.x - m.x * m.y, e2.y - m.y * m.y, ex.z - m.y * m.z,
                                                ex.y - m.x * m.z, ex.z - m.y * m.z, e2.z - m.z * m.z);
                    float3 bu, bv;
                    SWVSplatBasis(nUnit, bu, bv);
                    const float cuu = dot(bu, mul(C, bu)), cvv = dot(bv, mul(C, bv)), cuv = dot(bu, mul(C, bv));
                    const float half = 0.5f * (cuu - cvv), root = sqrt(half * half + cuv * cuv);
                    const float l1 = 0.5f * (cuu + cvv) + root, l2 = 0.5f * (cuu + cvv) - root;
                    // (a sample's own extent, a quarter voxel square: its variance 1/192 added so one sample is no point)
                    const float s1 = sqrt(max(l1, 0.f) + 1.f / 192.f), s2 = sqrt(max(l2, 0.f) + 1.f / 192.f);
                    const float angle = 0.5f * atan2(2.f * cuv, cuu - cvv);
                    splat = SWVSplatPack(area, float2(dot(m, bu), dot(m, bv)), s1, s2, angle < 0.f ? angle + 3.14159265f : angle);
                }
                VoxelRW.Store(base + SWV_SPLAT_OFFSET + index * 4u, splat);
            }
        #endif
        }
        VoxelRW.Store2(base + brick * 8u, mask);
    }
    if ((mask.x | mask.y) != 0u)
    {
        // (by storage row: the trace turns them to the window's)
        uint previous;
        VoxelRW.InterlockedOr(160u + SW_LEVEL * 12u, 1u << sb.x, previous);
        VoxelRW.InterlockedOr(164u + SW_LEVEL * 12u, 1u << sb.y, previous);
        VoxelRW.InterlockedOr(168u + SW_LEVEL * 12u, 1u << sb.z, previous);
    }
}

// ---[ Empty space: each brick's distance to the nearest brick that holds anything ]---
// Chebyshev distance in bricks within the window (outside it: empty), by three passes of a thread per brick, one axis
// each (a separable distance transform over the 32 bricks of a row): x from the masks into the level's distances (by
// the window's brick), y from those into its scratch, z from the scratch into the distances by storage brick, which
// the trace reads (SWVTraceLevel: an empty brick at distance d lets the ray jump out of the empty cube around it).
#define SWV_DIST_INF 255u

uint3 VoxelLocalBrick(uint i) { return uint3(i % SWV_B, (i / SWV_B) % SWV_B, i / (SWV_B * SWV_B)); }
uint  VoxelBrickIndex(uint3 b) { return b.x + SWV_B * (b.y + SWV_B * b.z); }

void VoxelDistX()
{
    const uint i = DispatchRaysIndex().x;
    if (i >= SWV_B * SWV_B * SWV_B) return;
    const uint3 lb = VoxelLocalBrick(i);
    const uint base = SWV_HEADER_BYTES + SW_LEVEL * SWV_LEVEL_BYTES;
    const uint3 originB = uint3(SWVLevelHeader(SW_LEVEL).xyz >> 2);
    uint d = SWV_DIST_INF;
    for (uint x = 0; x < SWV_B; x++)
    {
        const uint3 sb = (uint3(x, lb.y, lb.z) + originB) & (SWV_B - 1u);
        const uint2 mask = VoxelRW.Load2(base + VoxelBrickIndex(sb) * 8u);
        if ((mask.x | mask.y) != 0u) d = min(d, uint(abs(int(x) - int(lb.x))));
    }
    VoxelRW.Store(base + SWV_DIST_OFFSET + i * 4u, d);
}

void VoxelDistY()
{
    const uint i = DispatchRaysIndex().x;
    if (i >= SWV_B * SWV_B * SWV_B) return;
    const uint3 lb = VoxelLocalBrick(i);
    const uint base = SWV_HEADER_BYTES + SW_LEVEL * SWV_LEVEL_BYTES;
    uint d = SWV_DIST_INF;
    for (uint y = 0; y < SWV_B; y++)
        d = min(d, max(uint(abs(int(y) - int(lb.y))), VoxelRW.Load(base + SWV_DIST_OFFSET + VoxelBrickIndex(uint3(lb.x, y, lb.z)) * 4u)));
    VoxelRW.Store(base + SWV_DIST_OFFSET + SWV_DIST_BYTES + i * 4u, d);
}

void VoxelDistZ()
{
    const uint i = DispatchRaysIndex().x;
    if (i >= SWV_B * SWV_B * SWV_B) return;
    const uint3 lb = VoxelLocalBrick(i);
    const uint base = SWV_HEADER_BYTES + SW_LEVEL * SWV_LEVEL_BYTES;
    const uint3 originB = uint3(SWVLevelHeader(SW_LEVEL).xyz >> 2);
    uint d = SWV_DIST_INF;
    for (uint z = 0; z < SWV_B; z++)
        d = min(d, max(uint(abs(int(z) - int(lb.z))), VoxelRW.Load(base + SWV_DIST_OFFSET + SWV_DIST_BYTES + VoxelBrickIndex(uint3(lb.x, lb.y, z)) * 4u)));
    // (by storage brick, as the trace finds it)
    VoxelRW.Store(base + SWV_DIST_OFFSET + VoxelBrickIndex((lb + originB) & (SWV_B - 1u)) * 4u, d);
}

// ---[ Sun visibility: a byte per voxel, so a probe ray's voxel hit needs no shadow ray ]---
// A thread per word (4 voxels along x) of the level's part the header's word at 384 + level * 4 names (all of it,
// or an eighth: the round robin that keeps it up to date as the sun moves, include/SWVoxel.hlsl): each occupied
// voxel's shadow ray, from its surface's point (the plane's) 1.5 voxels out, through the voxels from its own level
// out. Only the static scene: moving instances are still traced at the hit (SoftwareRayGen.hlsl's SWTraceRay).
void VoxelInject()
{
    const uint mode = VoxelRW.Load(384u + SW_LEVEL * 4u);
    if (mode == 0xFFFFFFFEu) return;
    const uint words = SWV_N * SWV_N * SWV_N / 4u;
    const uint count = (mode == 0xFFFFFFFFu) ? words : words / 8u;
    uint q = DispatchRaysIndex().x;
    if (q >= count) return;
    if (mode != 0xFFFFFFFFu) q += (mode & 7u) * count;
    const uint base = SWV_HEADER_BYTES + SW_LEVEL * SWV_LEVEL_BYTES;
    const int4 header = SWVLevelHeader(SW_LEVEL);
    const float size = asfloat(header.w);
    const bool sun = HasDirectionalLight() != 0u;
    const float3 toSun = sun ? -normalize(GetLights()[0].direction) : float3(0.f, 1.f, 0.f);
    uint packed = 0u;
    [loop] for (uint k = 0; k < 4u; k++)
    {
        const uint idx = q * 4u + k;
        const uint3 sv = uint3(idx % SWV_N, (idx / SWV_N) % SWV_N, idx / (SWV_N * SWV_N));
        const uint2 mask = VoxelRW.Load2(base + VoxelBrickIndex(sv >> 2) * 8u);
        const uint bit = (sv.x & 3u) + 4u * (sv.y & 3u) + 16u * (sv.z & 3u);
        if ((((bit < 32u) ? mask.x : mask.y) >> (bit & 31u) & 1u) == 0u || !sun) continue;
        // The window's voxel stored there, in world voxels
        const int3 w = header.xyz + ((int3(sv) - header.xyz) & int(SWV_N - 1u));
        const uint2 data = VoxelRW.Load2(base + SWV_BRICK_BYTES + idx * 8u);
        float3 p = (float3(w) + 0.5f) * size;
        if ((data.y & 256u) == 0u)
        {
            const float3 n = SWVOctDecode8((data.x >> 16) & 255u, data.y & 255u);
            if (dot(n, toSun) <= 0.f) continue;  // (facing away: unlit whatever is in the way)
            p += n * ((SWVPlaneOffset(data.x) + 1.5f) * size);
        }
        else p += toSun * (1.5f * size);
        const SWVHit h = SWVTrace(p, toSun, 0.f, 1e27f, SW_LEVEL);
        if (!h.found) packed |= 255u << (8u * k);
    }
    VoxelRW.Store(base + SWV_VIS_OFFSET + q * 4u, packed);
}

// ---[ A brick's surfaces as one 3D Gaussian (include/SWVoxel.hlsl, SW_VOXEL_BRICK_GAUSS) ]---
// A thread per brick of a level just voxelized: its voxels' surfaces, each a patch of its plane (its splat's area,
// centre and spread with SW_VOXEL_SPLAT_BUILD; a whole voxel's square without), weighted by area into a mean and a
// covariance, whose axes (Jacobi) and deviations are the Gaussian's
void VoxelJacobi(inout float3x3 A, out float3x3 E)
{
    E = float3x3(1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f);
    [unroll] for (uint sweep = 0; sweep < 6u; sweep++)
    {
        [unroll] for (uint k = 0; k < 3u; k++)
        {
            const uint p = (k == 2u) ? 1u : 0u, q = (k == 0u) ? 1u : 2u;
            const float apq = A[p][q];
            if (abs(apq) < 1e-9f) continue;
            const float theta = 0.5f * atan2(2.f * apq, A[q][q] - A[p][p]);
            const float c = cos(theta), s = sin(theta);
            float3x3 J = float3x3(1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f);
            J[p][p] = c; J[q][q] = c; J[p][q] = s; J[q][p] = -s;
            A = mul(transpose(J), mul(A, J));
            E = mul(E, J);
        }
    }
}

float4 VoxelMatrixToQuat(float3x3 m)  // (m's columns the axes)
{
    const float tr = m[0][0] + m[1][1] + m[2][2];
    float4 q;
    if (tr > 0.f) { const float s = sqrt(tr + 1.f) * 2.f; q = float4((m[2][1] - m[1][2]) / s, (m[0][2] - m[2][0]) / s, (m[1][0] - m[0][1]) / s, 0.25f * s); }
    else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) { const float s = sqrt(1.f + m[0][0] - m[1][1] - m[2][2]) * 2.f; q = float4(0.25f * s, (m[0][1] + m[1][0]) / s, (m[0][2] + m[2][0]) / s, (m[2][1] - m[1][2]) / s); }
    else if (m[1][1] > m[2][2]) { const float s = sqrt(1.f + m[1][1] - m[0][0] - m[2][2]) * 2.f; q = float4((m[0][1] + m[1][0]) / s, 0.25f * s, (m[1][2] + m[2][1]) / s, (m[0][2] - m[2][0]) / s); }
    else { const float s = sqrt(1.f + m[2][2] - m[0][0] - m[1][1]) * 2.f; q = float4((m[0][2] + m[2][0]) / s, (m[1][2] + m[2][1]) / s, 0.25f * s, (m[1][0] - m[0][1]) / s); }
    return normalize(q);
}

void VoxelBrickGauss()
{
    const uint brick = DispatchRaysIndex().x;
    if (brick >= SWV_B * SWV_B * SWV_B) return;
    const uint base = SWV_HEADER_BYTES + SW_LEVEL * SWV_LEVEL_BYTES;
    const uint2 mask = VoxelRW.Load2(base + brick * 8u);
    for (uint sub = 0; sub < SWV_BG_COUNT; sub++)
    {
    // (SW_VOXEL_BRICK_GAUSS_SUB 2: one of its 8 blocks of 2 x 2 x 2 voxels; 4: the whole brick)
    const uint3 subCell = uint3(sub % SWV_BG_SIDE, (sub / SWV_BG_SIDE) % SWV_BG_SIDE, sub / (SWV_BG_SIDE * SWV_BG_SIDE));
    uint4 out4 = uint4(0u, 0u, 0u, 0u);
    if ((mask.x | mask.y) != 0u)
    {
        // (in the brick's voxels: the stored brick's voxels are the window brick's, mod SWV_N alike)
        const uint3 sb = uint3(brick % SWV_B, (brick / SWV_B) % SWV_B, brick / (SWV_B * SWV_B));
        float wsum = 0.f, best = -1.f;
        uint bestBit = 0u;
        float3 msum = 0.f;
        float3x3 csum = (float3x3)0;
        for (uint bit = 0; bit < 64u; bit++)
        {
            if (((((bit < 32u) ? mask.x : mask.y) >> (bit & 31u)) & 1u) == 0u) continue;
            const uint3 l = uint3(bit & 3u, (bit >> 2) & 3u, bit >> 4);
            if (any(l / SW_VOXEL_BRICK_GAUSS_SUB != subCell)) continue;
            const uint3 sv = sb * 4u + l;
            const uint index = sv.x + SWV_N * (sv.y + SWV_N * sv.z);
            const uint2 w = VoxelRW.Load2(base + SWV_BRICK_BYTES + index * 8u);
            float3 p = float3(l) + 0.5f;
            float area = 1.f;
            float3x3 spread = float3x3(1.f / 12.f, 0.f, 0.f, 0.f, 1.f / 12.f, 0.f, 0.f, 0.f, 1.f / 12.f);
            if ((w.y & 256u) == 0u)
            {
                const float3 n = SWVOctDecode8((w.x >> 16) & 255u, w.y & 255u);
                float3 bu, bv;
                SWVSplatBasis(n, bu, bv);
                p += n * SWVPlaneOffset(w.x);
                float su = 1.f / 12.f, svv = 1.f / 12.f;
            #if SW_VOXEL_SPLAT_BUILD
                const SWVSplat s = SWVSplatUnpack(VoxelRW.Load(base + SWV_SPLAT_OFFSET + index * 4u));
                area = s.area;
                p += bu * s.centre.x + bv * s.centre.y;
                // (its axes in u, v: the first at its angle)
                const float3 a1 = bu * s.c + bv * s.s, a2 = bv * s.c - bu * s.s;
                spread = float3x3(a1.x * a1, a1.y * a1, a1.z * a1) * (s.s1 * s.s1) + float3x3(a2.x * a2, a2.y * a2, a2.z * a2) * (s.s2 * s.s2);
            #else
                spread = float3x3(bu.x * bu, bu.y * bu, bu.z * bu) * su + float3x3(bv.x * bv, bv.y * bv, bv.z * bv) * svv;
            #endif
            }
            if (area <= 0.f) continue;
            if (area > best) { best = area; bestBit = bit; }
            wsum += area;
            msum += area * p;
            csum += area * (float3x3(p.x * p, p.y * p, p.z * p) + spread);
        }
        if (wsum > 0.f)
        {
            const float3 m = msum / wsum;
            float3x3 C = csum / wsum - float3x3(m.x * m, m.y * m, m.z * m);
            float3x3 E;
            VoxelJacobi(C, E);
            float3 lambda = float3(C[0][0], C[1][1], C[2][2]);
            // (a right handed frame for the quaternion)
            if (dot(cross(float3(E[0][0], E[1][0], E[2][0]), float3(E[0][1], E[1][1], E[2][1])), float3(E[0][2], E[1][2], E[2][2])) < 0.f)
            { E[0][2] = -E[0][2]; E[1][2] = -E[1][2]; E[2][2] = -E[2][2]; }
            // (a thin surface keeps a little thickness: a tenth of a voxel)
            const float3 sig = sqrt(max(lambda, 0.01f));
            // Its opacity: the area over its box's face (its two widest axes), or its Gaussian's
            const float w1 = max(sig.x, max(sig.y, sig.z)), w3 = min(sig.x, min(sig.y, sig.z));
            const float w2 = sig.x + sig.y + sig.z - w1 - w3;
        #if SW_VOXEL_BRICK_GAUSS_MODE == 1
            const float opacity = saturate(wsum / (12.f * w1 * w2));
        #else
            const float opacity = saturate(wsum / (6.2831853f * w1 * w2));
        #endif
            const uint3 mq = (uint3)round(saturate(m / 4.f) * 1023.f);
            const uint3 sq = (uint3)round(saturate(sig / 4.f) * 1023.f);
            const uint4 qq = (uint4)round(saturate(VoxelMatrixToQuat(E) * 0.5f + 0.5f) * 254.f + 1.f);
            out4 = uint4(mq.x | (mq.y << 10) | (mq.z << 20), sq.x | (sq.y << 10) | (sq.z << 20),
                         qq.x | (qq.y << 8) | (qq.z << 16) | (qq.w << 24),
                         (uint)round(opacity * 255.f) | (bestBit << 8) | (1u << 14));
        }
    }
    VoxelRW.Store4(base + SWV_BGAUSS_OFFSET + (brick * SWV_BG_COUNT + sub) * 16u, out4);
    }
}

// ---[ A voxel's neighbours: where a surface goes on (SW_VOXEL_SPLAT_EDGES), its occlusion (SW_VOXEL_OCC) ]---
// A thread per brick of a level just voxelized: each of its voxels with a normal whose four neighbours across the
// plane's dominant axis (each a voxel up or down allowed, for a slope) all hold something is inside a surface that
// goes on, and blocks across the whole voxel where the ray crosses its plane (its splat's bit 29: the trace takes it as
// opaque); one with a neighbour missing is at an edge (or a curve, a gap) and stays its splat
bool VoxelOccupied(uint base, int3 header, int3 wv)   // (wv: in the window's voxels)
{
    if (any(wv < 0) || any(wv >= int(SWV_N))) return false;
    const uint3 sv = uint3(wv + header) & (SWV_N - 1u);
    const uint2 mask = VoxelRW.Load2(base + VoxelBrickIndex(sv >> 2) * 8u);
    const uint bit = (sv.x & 3u) + 4u * (sv.y & 3u) + 16u * (sv.z & 3u);
    return ((((bit < 32u) ? mask.x : mask.y) >> (bit & 31u)) & 1u) != 0u;
}

void VoxelNeighbours()
{
    const uint brick = DispatchRaysIndex().x;
    if (brick >= SWV_B * SWV_B * SWV_B) return;
    const uint base = SWV_HEADER_BYTES + SW_LEVEL * SWV_LEVEL_BYTES;
    const uint2 mask = VoxelRW.Load2(base + brick * 8u);
    if ((mask.x | mask.y) == 0u) return;
    const int3 header = SWVLevelHeader(SW_LEVEL).xyz;
    const uint3 sb = uint3(brick % SWV_B, (brick / SWV_B) % SWV_B, brick / (SWV_B * SWV_B));
    for (uint bit = 0; bit < 64u; bit++)
    {
        if (((((bit < 32u) ? mask.x : mask.y) >> (bit & 31u)) & 1u) == 0u) continue;
        const uint3 sv = sb * 4u + uint3(bit & 3u, (bit >> 2) & 3u, bit >> 4);
        const uint index = sv.x + SWV_N * (sv.y + SWV_N * sv.z);
        const uint2 w = VoxelRW.Load2(base + SWV_BRICK_BYTES + index * 8u);
        const uint splatAddr = base + SWV_SPLAT_OFFSET + index * 4u;
        uint splat = VoxelRW.Load(splatAddr) & ~(1u << 29);
        // Its 26 neighbours (SWV_OCC_OFFSET: which hold something, and over the normal's side, cosine weighted, how much
        // of the way out they close: the hit's ambient occlusion and its sun's micro shadow, include/SWVoxel.hlsl)
        const int3 wv0 = (int3(sv) - header) & int(SWV_N - 1u);
        uint around = 0u;
        [unroll] for (uint k = 0; k < 27u; k++)
        {
            if (k == 13u) continue;
            const int3 dk = int3(int(k % 3u) - 1, int((k / 3u) % 3u) - 1, int(k / 9u) - 1);
            if (VoxelOccupied(base, header, wv0 + dk)) around |= 1u << (k < 13u ? k : k - 1u);
        }
        float closed = 0.f;
        if ((w.y & 256u) == 0u)
        {
            const float3 nn = SWVOctDecode8((w.x >> 16) & 255u, w.y & 255u);
            float wsum = 0.f;
            [unroll] for (uint k = 0; k < 27u; k++)
            {
                if (k == 13u) continue;
                const float c = dot(nn, normalize(float3(int(k % 3u) - 1, int((k / 3u) % 3u) - 1, int(k / 9u) - 1)));
                if (c <= 0.2f) continue;
                wsum += c;
                if ((around >> (k < 13u ? k : k - 1u)) & 1u) closed += c;
            }
            closed = (wsum > 0.f) ? closed / wsum : 0.f;
        }
        VoxelRW.Store(base + SWV_OCC_OFFSET + index * 4u, around | ((uint)round(saturate(closed) * 63.f) << 26));
        if ((w.y & 256u) == 0u)
        {
            const float3 n = SWVOctDecode8((w.x >> 16) & 255u, w.y & 255u);
            const float3 an = abs(n);
            const uint axis = (an.x >= an.y && an.x >= an.z) ? 0u : (an.y >= an.z ? 1u : 2u);
            // (the window's voxel stored here)
            const int3 wv = (int3(sv) - header) & int(SWV_N - 1u);
            bool inside = true;
            [unroll] for (uint k = 0; k < 4u; k++)
            {
                int3 step = int3(0, 0, 0);
                step[(axis + 1u + (k >> 1)) % 3u] = (k & 1u) ? 1 : -1;
                int3 up = int3(0, 0, 0);
                up[axis] = 1;
                if (!VoxelOccupied(base, header, wv + step) && !VoxelOccupied(base, header, wv + step + up) && !VoxelOccupied(base, header, wv + step - up)) inside = false;
            }
            if (inside) splat |= 1u << 29;
        }
        VoxelRW.Store(splatAddr, splat);
    }
}

// ---[ The level's voxels by slice, per axis (SWV_LIST_BASE, include/SWVoxel.hlsl: the sparse sweep's) ]---
// A counting sort: the counts cleared, each voxel counted in its slice of each axis, the counts' running sums, then
// each voxel put in its place (its other two storage coordinates)
#define SWV_LIST_HEADER (SWV_LIST_BASE + SW_LEVEL * SWV_LIST_LEVEL_BYTES)

void VoxelListClear()
{
    const uint i = DispatchRaysIndex().x;
    if (i < 2048u) VoxelRW.Store(SWV_LIST_HEADER + i * 4u, 0u);
}

void VoxelListVisit(bool scatter)
{
    const uint brick = DispatchRaysIndex().x;
    if (brick >= SWV_B * SWV_B * SWV_B) return;
    const uint base = SWV_HEADER_BYTES + SW_LEVEL * SWV_LEVEL_BYTES;
    uint2 mask = VoxelRW.Load2(base + brick * 8u);
    const uint3 sb = uint3(brick % SWV_B, (brick / SWV_B) % SWV_B, brick / (SWV_B * SWV_B));
    while ((mask.x | mask.y) != 0u)
    {
        uint bit;
        if (mask.x != 0u) { bit = firstbitlow(mask.x); mask.x &= mask.x - 1u; }
        else { bit = 32u + firstbitlow(mask.y); mask.y &= mask.y - 1u; }
        const uint3 sv = sb * 4u + uint3(bit & 3u, (bit >> 2) & 3u, bit >> 4);
        const uint3 slice = sv;                                  // (per axis: its slice)
        const uint3 other = uint3(sv.y | (sv.z << 7), sv.z | (sv.x << 7), sv.x | (sv.y << 7)); // (axis a: a + 1, a + 2)
        [unroll] for (uint a = 0; a < 3u; a++)
        {
            uint previous;
            if (!scatter) VoxelRW.InterlockedAdd(SWV_LIST_HEADER + (a * 128u + slice[a]) * 4u, 1u, previous);
            else
            {
                VoxelRW.InterlockedAdd(SWV_LIST_HEADER + 3072u + (a * 128u + slice[a]) * 4u, 1u, previous);
                if (previous < SWV_LIST_MAX) VoxelRW.Store(SWV_LIST_HEADER + 8192u + (a * SWV_LIST_MAX + previous) * 4u, other[a]);
            }
        }
    }
}

void VoxelListCount() { VoxelListVisit(false); }
void VoxelListScatter() { VoxelListVisit(true); }

void VoxelListPrefix()
{
    const uint a = DispatchRaysIndex().x;
    if (a >= 3u) return;
    uint sum = 0u;
    for (uint z = 0; z < 128u; z++)
    {
        VoxelRW.Store(SWV_LIST_HEADER + 1536u + (a * 128u + z) * 4u, sum);
        VoxelRW.Store(SWV_LIST_HEADER + 3072u + (a * 128u + z) * 4u, sum);
        sum += VoxelRW.Load(SWV_LIST_HEADER + (a * 128u + z) * 4u);
    }
}

// ---[ Sun visibility by line sweep (RTXGI_SW_VOXEL_SUN_SWEEP; VoxelInject's marched shadow rays otherwise) ]---
// The sun's one direction cuts the level's window into lines (the digital lines of the probe sweep, ProbeTraceRGS.hlsl's
// ProbeSweep): a thread per line walks it from the sun's side, so every voxel on it learns whether one lies sunward of
// it in one pass. Each line's start comes from the coarser level (swept first): the step of its first occupied
// voxel, kept per line here, says whether the point where this level's line enters is shadowed.
// (A voxel's own surface: occupied voxels within 2 slices sunward don't shadow it, as VoxelInject's 1.5 voxel start)
#define SWV_SUN_LINES_BASE  (SWV_LIST_BASE + SWV_ALLOC_LEVELS * SWV_LIST_LEVEL_BYTES)
#define SWV_SUN_LINES_BYTES (256u * 256u * 4u)

int SunShift(float m, int z) { return int(floor(m * float(z) + 0.5f)); }

struct SunAxes { uint a, au, av; float mu, mv; bool fromHigh; int3 ea, eu, ev; int ou, ov; };

SunAxes SunGetAxes(float3 toSun)
{
    SunAxes s;
    const float3 aD = abs(toSun);
    s.a = (aD.x >= aD.y && aD.x >= aD.z) ? 0u : (aD.y >= aD.z ? 1u : 2u);
    s.au = (s.a + 1u) % 3u; s.av = (s.a + 2u) % 3u;
    s.ea = int3(s.a == 0u, s.a == 1u, s.a == 2u); s.eu = int3(s.au == 0u, s.au == 1u, s.au == 2u); s.ev = int3(s.av == 0u, s.av == 1u, s.av == 2u);
    const float da = dot(toSun, float3(s.ea)), du = dot(toSun, float3(s.eu)), dv = dot(toSun, float3(s.ev));
    s.mu = du / da; s.mv = dv / da;
    s.fromHigh = da > 0.f;                     // (the sun beyond the window's high slices: the walk starts there)
    s.ou = (s.mu >= 0.f) ? -128 : 0; s.ov = (s.mv >= 0.f) ? -128 : 0; // (a line's index from its offset)
    return s;
}

void VoxelSunClear()
{
    const uint i = DispatchRaysIndex().x;
    if (i < SWV_N * SWV_N * SWV_N / 4u) VoxelRW.Store(SWV_HEADER_BYTES + SW_LEVEL * SWV_LEVEL_BYTES + SWV_VIS_OFFSET + i * 4u, 0u);
}

void VoxelSunSweep()
{
    const uint id = DispatchRaysIndex().x;
    if (id >= 65536u) return;
    const uint linesAt = SWV_SUN_LINES_BASE + SW_LEVEL * SWV_SUN_LINES_BYTES;
    if (HasDirectionalLight() == 0u) { VoxelRW.Store(linesAt + id * 4u, asuint(-1000)); return; }
    const float3 toSun = -normalize(GetLights()[0].direction);
    const SunAxes s = SunGetAxes(toSun);
    const uint numLevels = min(VoxelRW.Load(128u), SWV_MAX_LEVELS);
    const uint base = SWV_HEADER_BYTES + SW_LEVEL * SWV_LEVEL_BYTES;
    const int4 header = SWVLevelHeader(SW_LEVEL);
    const float size = asfloat(header.w);
    const int cu = int(id & 255u) + s.ou, cv = int(id >> 8) + s.ov;
    int firstOcc = 100000;
    bool entered = false;
    [loop] for (int st = 0; st < 128; st++)
    {
        const int z = s.fromHigh ? 127 - st : st;
        const int u = cu + SunShift(s.mu, z), v = cv + SunShift(s.mv, z);
        if (u < 0 || u > 127 || v < 0 || v > 127) { if (entered) break; continue; }
        const int3 w = s.ea * z + s.eu * u + s.ev * v;
        if (!entered)
        {
            entered = true;
            // (where it enters: shadowed if the coarser level's line there met a voxel 2 of its slices or more sunward)
            if (SW_LEVEL + 1u < numLevels)
            {
                const int4 hc = SWVLevelHeader(SW_LEVEL + 1u);
                const float sc = asfloat(hc.w);
                const int3 wc = int3(floor((float3(header.xyz + w) + 0.5f) * (size / sc))) - hc.xyz;
                if (all(wc >= 0) && all(wc < 128))
                {
                    const int zc = dot(wc, s.ea);
                    const int stc = s.fromHigh ? 127 - zc : zc;
                    const int iu = dot(wc, s.eu) - SunShift(s.mu, zc) - s.ou, iv = dot(wc, s.ev) - SunShift(s.mv, zc) - s.ov;
                    if (iu >= 0 && iu < 256 && iv >= 0 && iv < 256)
                    {
                        const int fc = asint(VoxelRW.Load(SWV_SUN_LINES_BASE + (SW_LEVEL + 1u) * SWV_SUN_LINES_BYTES + uint(iv * 256 + iu) * 4u));
                        if (fc <= stc - 2) firstOcc = -1000;
                    }
                }
            }
        }
        const uint3 sv = uint3(w + header.xyz) & (SWV_N - 1u);
        const uint2 mask = VoxelRW.Load2(base + VoxelBrickIndex(sv >> 2) * 8u);
        const uint bit = (sv.x & 3u) + 4u * (sv.y & 3u) + 16u * (sv.z & 3u);
        if (((((bit < 32u) ? mask.x : mask.y) >> (bit & 31u)) & 1u) == 0u) continue;
        const bool blocked = firstOcc <= st - 3;
        firstOcc = min(firstOcc, st);
        if (blocked) continue;
        const uint idx = sv.x + SWV_N * (sv.y + SWV_N * sv.z);
        const uint2 data = VoxelRW.Load2(base + SWV_BRICK_BYTES + idx * 8u);
        if ((data.y & 256u) == 0u && dot(SWVOctDecode8((data.x >> 16) & 255u, data.y & 255u), toSun) <= 0.f) continue; // (facing away)
        uint previous;
        VoxelRW.InterlockedOr(base + SWV_VIS_OFFSET + (idx & ~3u), 255u << (8u * (idx & 3u)), previous);
    }
    VoxelRW.Store(linesAt + id * 4u, asuint(firstOcc));
}

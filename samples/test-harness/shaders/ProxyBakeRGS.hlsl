/*
* Bakes the ray tracing proxy's albedo into its vertices (SoftwareRT_D3D12.cpp, BakeSoftwareProxy): a group of 64
* threads per proxy triangle (which has three vertices of its own), splitting its grid of points. Run as a software ray generation shader
* (SoftwareRayGen.hlsl) on the full TinyBVH, with the probe rays' hit shaders (CHS_GI, AHS_GI).
*
* An opaque triangle is projected onto the scene's own surface: from an N x N grid of points on it, a short ray
* along its normal finds the full detail surface there, and its albedo is read from the texture at the mip that
* matches the grid's spacing on that surface (HitAlbedoFootprint): each sample is the texture's average over its
* cell, not one texel of a fixed blurry mip. N grows with the triangle (8 to 32) so the spacing stays near a
* quarter of the level's error.
* The corners' albedos are the least squares linear fit of those samples over the barycentrics (a tri-point
* filter), so the albedo interpolated across the triangle follows the surface's, and UV seams do not matter.
*
* An alpha tested triangle (not simplified, so its UVs hold) samples the same grid in its texture: its albedo is
* the average of the samples that pass the alpha test, its coverage the share that pass (the opaque
* approximation: the triangle is then scaled by sqrt(coverage) and traced as opaque).
*
* Then each shared point gets one colour (ProxyWeldClear, ProxyWeld, ProxyWeldApply, a thread per vertex): the corners
* of the triangles around it (the copies of the point: same position and material, ProxyVertex::first their first)
* averaged, weighted by their angles, and written to every copy, so neighbouring triangles agree where they meet.
*
* Dispatched per level (SW_LEVEL). SW_PROXY_BAKE_REACH: how far from the proxy the surface can be (a few times
* the level's simplification error: SW_PROXY_ERROR at level 0, doubling per level).
*/

#include "include/Proxy.hlsl"
#include "include/HitAlbedo.hlsl"

#ifndef SW_PROXY_ERROR
#define SW_PROXY_ERROR 0.05f
#endif
#ifndef SW_BAKE_FOOTPRINT
#define SW_BAKE_FOOTPRINT 1
#endif
#define SW_PROXY_BAKE_REACH (2.f * SW_PROXY_ERROR * (float)(1u << SW_LEVEL) + 0.01f)

RWByteAddressBuffer ProxyVerticesRW : register(u0, space3);

ProxyVertex ProxyLoadVertexRW(uint index)
{
    const uint a = index * PROXY_VERTEX_BYTES;
    return ProxyUnpackVertex(ProxyVerticesRW.Load4(a), ProxyVerticesRW.Load4(a + 16), ProxyVerticesRW.Load4(a + 32), ProxyVerticesRW.Load4(a + 48));
}

void ProxyStore(uint index, float3 albedo, float coverage, float3 emissive)
{
    const uint a = index * PROXY_VERTEX_BYTES;
    ProxyVerticesRW.Store3(a, asuint(albedo));
    ProxyVerticesRW.Store(a + 44, asuint(coverage));
    ProxyVerticesRW.Store(a + 60, ProxyPackEmissive(emissive));
}

// A material's emissive over a triangle with its own UVs, at a middle mip
float3 ProxyMaterialEmissive(Material material, float2 uv)
{
    float3 emissive = material.emissiveColor;
    if (material.emissiveTexIdx > -1 && any(emissive > 0.f))
    {
        uint width, height, numLevels;
        GetTex2D(material.emissiveTexIdx).GetDimensions(0, width, height, numLevels);
        emissive *= GetTex2D(material.emissiveTexIdx).SampleLevel(GetBilinearWrapSampler(), uv, numLevels / 2.f).rgb;
    }
    return emissive;
}

// The grid point (i, j) of n x n on a triangle, as barycentrics (the square folded onto the triangle)
float3 ProxyGridPoint(uint i, uint j, uint n = 8)
{
    float u = (i + 0.5f) / float(n), v = (j + 0.5f) / float(n);
    if (u + v > 1.f) { u = 1.f - u; v = 1.f - v; }
    return float3(1.f - u - v, u, v);
}

// A group of PROXY_BAKE_LANES threads per triangle (the PSO's group is 64 x 1): each lane takes every
// PROXY_BAKE_LANES-th grid point, and the sums meet in groupshared memory. A thread per triangle made one large
// triangle (32 x 32 points, two rays each, in a row) the whole dispatch's time: chunks of 3 to 52 ms of GPU at load.
#define PROXY_BAKE_LANES 64u
#define PROXY_BAKE_SUMS 25u // M (9), R (9), sum (3), emissive (3), hits
groupshared float g_ProxyBakeSums[PROXY_BAKE_LANES][PROXY_BAKE_SUMS];

void ProxyBake()
{
    // (the dispatch is 1 deep: its constants' depth is the first row + 1, so a level is baked a chunk a frame; its
    // width is PROXY_BAKE_LANES threads a triangle, so a whole group has one triangle and returns or not together)
    const uint lane = DispatchRaysIndex().x % PROXY_BAKE_LANES;
    const uint tri = (DispatchRaysIndex().y + DispatchRaysDimensions().z - 1u) * (DispatchRaysDimensions().x / PROXY_BAKE_LANES) + DispatchRaysIndex().x / PROXY_BAKE_LANES;
    uint bytes;
    ByteAddrBuffer[PROXY_LEVEL_BUFFERS(SW_LEVEL) + 1].GetDimensions(bytes);
    if (tri >= bytes / 12) return;

    const uint3 idx = ProxyLoadIndices(SW_LEVEL, tri);
    const ProxyVertex v0 = ProxyLoadVertexRW(idx.x), v1 = ProxyLoadVertexRW(idx.y), v2 = ProxyLoadVertexRW(idx.z);
    const Material material = ProxyMaterial(v0.material);

    if ((v0.material & PROXY_ALPHA) != 0)
    {
        if (lane != 0u) return; // (64 texture samples: one lane)
        // Opaque approximation: the albedo and coverage of the part that passes the alpha test
        float3 albedo = material.albedo;
        float coverage = 1.f;
        if (material.albedoTexIdx > -1)
        {
            Texture2D<float4> tex = GetTex2D(material.albedoTexIdx);
            uint width, height, numLevels;
            tex.GetDimensions(0, width, height, numLevels);
            const float uvArea = 0.5f * abs((v1.uv.x - v0.uv.x) * (v2.uv.y - v0.uv.y) - (v2.uv.x - v0.uv.x) * (v1.uv.y - v0.uv.y));
            const float mip = clamp(log2(max(sqrt(uvArea / 64.f) * max(width, height), 1.f)), 0.f, (float)(numLevels - 1));
            float3 sum = 0.f, all = 0.f;
            uint passed = 0;
            for (uint i = 0; i < 8; i++)
            {
                for (uint j = 0; j < 8; j++)
                {
                    const float3 b = ProxyGridPoint(i, j);
                    const float4 texel = tex.SampleLevel(GetBilinearWrapSampler(), v0.uv * b.x + v1.uv * b.y + v2.uv * b.z, mip);
                    all += texel.rgb;
                    if (material.opacity * texel.a >= material.alphaCutoff) { sum += texel.rgb; passed++; }
                }
            }
            albedo *= (passed > 0) ? sum / passed : all / 64.f;
            coverage = passed / 64.f;
        }
        const float3 emissive = ProxyMaterialEmissive(material, (v0.uv + v1.uv + v2.uv) / 3.f) * coverage;
        ProxyStore(idx.x, albedo, coverage, emissive);
        ProxyStore(idx.y, albedo, coverage, emissive);
        ProxyStore(idx.z, albedo, coverage, emissive);
        return;
    }

    // Project the grid onto the full detail surface along the triangle's normal
    float3 normal = cross(v1.position - v0.position, v2.position - v0.position);
    normal = (dot(normal, normal) > 1e-20f) ? normalize(normal) : normalize(v0.normal);
    RaytracingAccelerationStructure SceneTLAS = GetAccelerationStructure(SCENE_TLAS_INDEX);

    // The grid: N x N points, N from the triangle's size, so their spacing is near a quarter of the level's error
    const float edge = sqrt(length(cross(v1.position - v0.position, v2.position - v0.position))); // sqrt(2 x area)
    const float target = 0.25f * SW_PROXY_ERROR * (float)(1u << SW_LEVEL);
#if SW_BAKE_FOOTPRINT
    const uint N = clamp((uint)ceil(edge / target), 8u, 32u);
#else
    const uint N = 8u; // the old bake: 8 x 8, the probe rays' albedo
#endif
    const float footprint = edge / float(N);

    float3x3 M = 0.f;       // sum of b b^T
    float3 R[3] = { 0.f.xxx, 0.f.xxx, 0.f.xxx }; // sum of b_k * albedo
    float3 sum = 0.f;
    float3 emissiveSum = 0.f; // the full detail surface's emissive: its mean over the triangle, not fitted
    uint hits = 0;
    [loop] for (uint k = lane; k < N * N; k += PROXY_BAKE_LANES) // (this lane's share of the grid)
    {
        {
            const uint i = k / N, j = k % N;
            const float3 b = ProxyGridPoint(i, j, N);
            const float3 p = v0.position * b.x + v1.position * b.y + v2.position * b.z;
            float3 albedo = 0.f, emissive = 0.f;
            bool hit = false;
            float nearest = 1e30f;
            // From in front of the proxy down through it, and from behind up through it: the surface nearest the
            // point along the normal (the first hit either way can be a neighbouring fold, or what is behind)
            [unroll] for (uint side = 0; side < 2; side++)
            {
                const float s = (side == 0) ? 1.f : -1.f;
                RayDesc ray;
                ray.Origin = p + normal * (s * SW_PROXY_BAKE_REACH);
                ray.Direction = -normal * s;
                ray.TMin = 0.f;
                ray.TMax = 2.f * SW_PROXY_BAKE_REACH;
                PackedPayload packedPayload = (PackedPayload)0;
                TraceRay(SceneTLAS, RAY_FLAG_SKIP_CLOSEST_HIT_SHADER, 0xFF, 0, 0, 0, ray, packedPayload);
                if (packedPayload.hitT < 0.f) continue; // missed
                const float distance = abs(g_SWHit.t - SW_PROXY_BAKE_REACH);
                if (distance < nearest)
                {
                    nearest = distance;
                #if SW_BAKE_FOOTPRINT
                    albedo = HitAlbedoFootprint(g_SWBary, footprint);
                    emissive = HitEmissive(g_SWBary);
                #else
                    BuiltInTriangleIntersectionAttributes attrib;
                    attrib.barycentrics = g_SWBary;
                    PackedPayload shaded = (PackedPayload)0;
                    SW_CHS(shaded, attrib);
                    albedo = UnpackPayload(shaded).albedo;
                    emissive = UnpackPayload(shaded).emissive;
                #endif
                    hit = true;
                }
            }
            if (!hit) continue;
            M += float3x3(b.x * b, b.y * b, b.z * b);
            R[0] += b.x * albedo;
            R[1] += b.y * albedo;
            R[2] += b.z * albedo;
            sum += albedo;
            emissiveSum += emissive;
            hits++;
        }
    }

    // The lanes' sums to lane 0, which fits the corners
    [unroll] for (uint m = 0; m < 3; m++)
    {
        [unroll] for (uint c = 0; c < 3; c++) { g_ProxyBakeSums[lane][m * 3 + c] = M[m][c]; g_ProxyBakeSums[lane][9 + m * 3 + c] = R[m][c]; }
        g_ProxyBakeSums[lane][18 + m] = sum[m];
        g_ProxyBakeSums[lane][21 + m] = emissiveSum[m];
    }
    g_ProxyBakeSums[lane][24] = (float)hits;
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0u) return;
    M = 0.f; R[0] = R[1] = R[2] = 0.f; sum = 0.f; emissiveSum = 0.f;
    float hitSum = 0.f;
    [loop] for (uint l = 0; l < PROXY_BAKE_LANES; l++)
    {
        [unroll] for (uint m2 = 0; m2 < 3; m2++)
        {
            [unroll] for (uint c2 = 0; c2 < 3; c2++) { M[m2][c2] += g_ProxyBakeSums[l][m2 * 3 + c2]; R[m2][c2] += g_ProxyBakeSums[l][9 + m2 * 3 + c2]; }
            sum[m2] += g_ProxyBakeSums[l][18 + m2];
            emissiveSum[m2] += g_ProxyBakeSums[l][21 + m2];
        }
        hitSum += g_ProxyBakeSums[l][24];
    }
    hits = (uint)(hitSum + 0.5f);

    float3 corner[3];
    if (hits == 0)
    {
        // Nothing found: the material's albedo, at its centre texel
        float3 albedo = material.albedo;
        if (material.albedoTexIdx > -1)
        {
            uint width, height, numLevels;
            GetTex2D(material.albedoTexIdx).GetDimensions(0, width, height, numLevels);
            albedo *= GetTex2D(material.albedoTexIdx).SampleLevel(GetBilinearWrapSampler(), (v0.uv + v1.uv + v2.uv) / 3.f, numLevels / 2.f).rgb;
        }
        corner[0] = corner[1] = corner[2] = albedo;
    }
    else
    {
        const float3 mean = sum / hits;
        corner[0] = corner[1] = corner[2] = mean;
        // Ridge regularised toward the mean, so long thin or sparsely hit triangles do not swing away from their
        // neighbours: (M + lambda I) c = R + lambda mean
    #if SW_BAKE_FOOTPRINT
        const float lambda = 0.002f * hits; // weak: the samples are filtered, so the fit can follow them
    #else
        const float lambda = 0.02f * hits;
    #endif
        M[0][0] += lambda; M[1][1] += lambda; M[2][2] += lambda;
        R[0] += lambda * mean; R[1] += lambda * mean; R[2] += lambda * mean;
        const float det = determinant(M);
        if (hits >= 12 && det > 1e-9f * hits * hits * hits)
        {
            // The inverse of M (symmetric), by cofactors
            float3x3 inv;
            inv[0] = cross(M[1], M[2]);
            inv[1] = cross(M[2], M[0]);
            inv[2] = cross(M[0], M[1]);
            inv /= det;
            [unroll] for (uint k = 0; k < 3; k++)
                corner[k] = saturate(inv[k][0] * R[0] + inv[k][1] * R[1] + inv[k][2] * R[2]);
        }
    }
    const float3 triEmissive = (hits > 0) ? emissiveSum / hits : ProxyMaterialEmissive(material, (v0.uv + v1.uv + v2.uv) / 3.f);
    ProxyStore(idx.x, corner[0], 1.f, triEmissive);
    ProxyStore(idx.y, corner[1], 1.f, triEmissive);
    ProxyStore(idx.z, corner[2], 1.f, triEmissive);
}

// ---[ One colour per shared point ]---
// The vertex buffer holds the vertices, then an accumulator per vertex (16 bytes: fixed point red, green, blue, weight)
// for the points whose first copy it is. No loops over the copies (a loop whose next address comes from a UAV stalls
// the pipeline's Metal conversion under GPTK): each copy adds its corner to its point's accumulator, atomically.
#define PROXY_WELD_SCALE 4096.f

uint ProxyVertexCount()
{
    uint bytes;
    ByteAddrBuffer[PROXY_LEVEL_BUFFERS(SW_LEVEL)].GetDimensions(bytes);
    return bytes / (PROXY_VERTEX_BYTES + 16u);
}

uint ProxyWeldIndex() { return DispatchRaysIndex().y * DispatchRaysDimensions().x + DispatchRaysIndex().x; }

// The corner's angle in its triangle (its weight: the share of the point's surroundings it covers)
float ProxyCornerAngle(uint index, ProxyVertex v)
{
    const uint3 idx = ProxyLoadIndices(SW_LEVEL, v.tri);
    uint a = idx.y, b = idx.z;
    if (idx.y == index) { a = idx.z; b = idx.x; }
    else if (idx.z == index) { a = idx.x; b = idx.y; }
    const float3 e1 = ProxyLoadVertexRW(a).position - v.position, e2 = ProxyLoadVertexRW(b).position - v.position;
    const float l = sqrt(max(dot(e1, e1) * dot(e2, e2), 1e-30f));
    return acos(clamp(dot(e1, e2) / l, -1.f, 1.f));
}

// Pass 1: clear the accumulators
void ProxyWeldClear()
{
    const uint index = ProxyWeldIndex(), count = ProxyVertexCount();
    if (index >= count) return;
    ProxyVerticesRW.Store4(count * PROXY_VERTEX_BYTES + index * 16u, uint4(0u, 0u, 0u, 0u));
}

// Pass 2: each corner into its point's accumulator, weighted by its angle
void ProxyWeld()
{
    const uint index = ProxyWeldIndex(), count = ProxyVertexCount();
    if (index >= count) return;
    const ProxyVertex v = ProxyLoadVertexRW(index);
    if ((v.material & PROXY_ALPHA) != 0) return;
    const uint first = min(ProxyVerticesRW.Load(index * PROXY_VERTEX_BYTES + 12), count - 1u);
    const float w = clamp(ProxyCornerAngle(index, v), 1e-3f, 3.1416f);
    const uint at = count * PROXY_VERTEX_BYTES + first * 16u;
    const uint3 c = (uint3)(saturate(v.albedo) * w * PROXY_WELD_SCALE + 0.5f);
    uint previous;
    ProxyVerticesRW.InterlockedAdd(at, c.x, previous);
    ProxyVerticesRW.InterlockedAdd(at + 4u, c.y, previous);
    ProxyVerticesRW.InterlockedAdd(at + 8u, c.z, previous);
    ProxyVerticesRW.InterlockedAdd(at + 12u, (uint)(w * PROXY_WELD_SCALE + 0.5f), previous);
}

// Pass 3: the point's average, written to the copy
void ProxyWeldApply()
{
    const uint index = ProxyWeldIndex(), count = ProxyVertexCount();
    if (index >= count) return;
    if ((ProxyVerticesRW.Load(index * PROXY_VERTEX_BYTES + 28) & PROXY_ALPHA) != 0) return;
    const uint first = min(ProxyVerticesRW.Load(index * PROXY_VERTEX_BYTES + 12), count - 1u);
    const uint4 a = ProxyVerticesRW.Load4(count * PROXY_VERTEX_BYTES + first * 16u);
    if (a.w == 0u) return;
    ProxyVerticesRW.Store3(index * PROXY_VERTEX_BYTES, asuint(saturate(float3(a.xyz) / float(a.w))));
}

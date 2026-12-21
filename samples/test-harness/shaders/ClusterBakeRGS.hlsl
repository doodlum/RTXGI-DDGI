/*
* Cluster LOD's baked triangle attributes (ClusterBVH_D3D12.cpp, the buffer at SW_CLUSTER_SLOT + 4): what a hit on a
* cluster triangle needs to be shaded and alpha tested without its material's textures or its mesh's vertices, so
* that tracing binds nothing per material (a renderer without bindless textures bakes each mesh once, when it loads,
* with its textures bound the ordinary way).
*
* 32 bytes per cluster triangle, as SWKernel.hlsl reads them:
*    0, 4, 8   its three corners: albedo (rgb, square root encoded) and coverage (a: the share of the surface around
*              the vertex that passes its material's alpha test; 255 for opaque materials)
*   12, 16, 20 its three corners' emissive (ProxyPackEmissive)
*   24, 28     the corners' normals, object space, octahedral 16 bit each (the mesh's vertex normals, written by the CPU)
*
* The values are per shared vertex, as vertex colours are: every corner at the same position of the
* same material primitive at the same LOD level holds the same value, so the surface blends across triangle edges
* with no step. Each is the texture's projection onto the vertex's hat function (the barycentric that is 1 at the
* vertex and 0 at the far edge of each triangle around it), integrated over all its triangles by area:
*      value(v) = sum over its triangles of the integral of b_v * value  /  the same of b_v
* which is the area-weighted average of the surface around the vertex, nearer texels counting more.
* Albedo averages only the texels that pass the alpha test (cut-out texels' colour never bleeds in); coverage is the
* share that passes, as the same hat-weighted integral.
*
* ClusterAttrBake: a group of 64 threads per shared vertex, splitting the grids. After the 32 byte records the CPU leaves: the vertex count; each
* triangle's mesh, primitive and object space area; per vertex, the range of its corners in a list of corners
* (triangle * 3 + k). The thread samples each of its triangles on an n x n grid of barycentric points, n chosen so
* that the grid is as dense as the texture's texels over the triangle (alpha is tested at mip 0, as the renderer
* tests it) up to 32 x 32, and the colour is read at the mip whose texels match the grid's spacing: every texel the
* triangle covers counts. Its first lane writes the value into the vertex's own corners only, so no two groups write
* the same word.
*/

#include "include/Proxy.hlsl"

RWByteAddressBuffer ClusterAttrRW : register(u0, space3);

#define CLUSTER_ATTR_BYTES 32u

// The grid point (i, j) of n x n on a triangle, as barycentrics (the square folded onto the triangle)
float3 ClusterGridPoint(uint i, uint j, uint n)
{
    float u = (i + 0.5f) / float(n), v = (j + 0.5f) / float(n);
    if (u + v > 1.f) { u = 1.f - u; v = 1.f - v; }
    return float3(1.f - u - v, u, v);
}

uint ClusterPackCorner(float3 albedo, float coverage)
{
    const uint3 c = (uint3)(sqrt(saturate(albedo)) * 255.f + 0.5f);
    return c.r | (c.g << 8) | (c.b << 16) | ((uint)(saturate(coverage) * 255.f + 0.5f) << 24);
}

// A group of CLUSTER_BAKE_LANES threads per vertex (the PSO's group is 64 x 1): each lane takes every
// CLUSTER_BAKE_LANES-th grid point of each triangle, and the sums meet in groupshared memory. A thread per vertex
// made a vertex with many large textured triangles the whole dispatch's time (an eighth of Sponza's: 80 ms).
#define CLUSTER_BAKE_LANES 64u
groupshared float g_ClusterBakeSums[CLUSTER_BAKE_LANES][11]; // pass colour, all colour, emissive, pass weight, all weight

void ClusterAttrBake()
{
    // (the dispatch is 1 deep: its constants' depth is the first row + 1, so the vertices are baked a few rows a
    // frame; its width is CLUSTER_BAKE_LANES threads a vertex, so a whole group has one vertex)
    const uint lane = DispatchRaysIndex().x % CLUSTER_BAKE_LANES;
    const uint vertex = (DispatchRaysIndex().y + DispatchRaysDimensions().z - 1u) * (DispatchRaysDimensions().x / CLUSTER_BAKE_LANES) + DispatchRaysIndex().x / CLUSTER_BAKE_LANES;
    uint bytes;
    ByteAddrBuffer[SW_PROXY_ROOT + SW_CLUSTER_SLOT + 2u].GetDimensions(bytes); // the cluster triangles' indices
    const uint numTris = bytes / 12u;
    const uint inputs = numTris * CLUSTER_ATTR_BYTES;
    const uint numVerts = ClusterAttrRW.Load(inputs);
    if (vertex >= numVerts) return;
    const uint keys = inputs + 16u;                     // per triangle: mesh, primitive, area
    const uint starts = keys + numTris * 12u;           // per vertex: the range of its corners
    const uint corners = starts + (numVerts + 1u) * 4u; // the corners
    const uint2 range = ClusterAttrRW.Load2(starts + vertex * 4u);

    // Integrals over the vertex's triangles, by area: of b * albedo over the texels that pass the alpha test, of b over
    // them, of b * albedo over all, of b over all, of b * emissive
    float3 passColour = 0.f, allColour = 0.f, emissive = 0.f;
    float passWeight = 0.f, allWeight = 0.f;
    for (uint c = range.x; c < range.y; c++)
    {
        const uint corner = ClusterAttrRW.Load(corners + c * 4u);
        const uint tri = corner / 3u, k = corner - tri * 3u;
        const uint3 key = ClusterAttrRW.Load3(keys + tri * 12u); // mesh, primitive, area
        const float area = asfloat(key.z);
        GeometryData geometry;
        GetGeometryData(key.x, key.y, geometry);
        const Material material = GetMaterial(geometry);
        const uint3 indices = ByteAddrBuffer[SW_PROXY_ROOT + SW_CLUSTER_SLOT + 2u].Load3(tri * 12u);
        float2 uv[3];
        [unroll] for (uint q = 0; q < 3; q++) uv[q] = asfloat(GetVertexBuffer(key.x).Load2(geometry.vertexByteAddress + indices[q] * 48u + 40u));
        const float uvArea = 0.5f * abs((uv[1].x - uv[0].x) * (uv[2].y - uv[0].y) - (uv[2].x - uv[0].x) * (uv[1].y - uv[0].y));

        const bool albedoTex = material.albedoTexIdx > -1;
        const bool emissiveTex = material.emissiveTexIdx > -1 && any(material.emissiveColor > 0.f);
        if (!albedoTex && !emissiveTex)
        {
            // Constant over the triangle: the integral of b is a third of its area
            if (lane != 0u) continue; // (once, not once a lane)
            const float w = area / 3.f;
            passColour += w * material.albedo; passWeight += w;
            allColour += w * material.albedo; allWeight += w;
            emissive += w * material.emissiveColor;
            continue;
        }

        // The grid as dense as the densest texture's texels over the triangle (between 4 x 4 and 32 x 32)
        uint aw = 1, ah = 1, aLevels = 1, ew = 1, eh = 1, eLevels = 1;
        Texture2D<float4> albedoMap = GetTex2D(max(material.albedoTexIdx, 0));
        Texture2D<float4> emissiveMap = GetTex2D(max(material.emissiveTexIdx, 0));
        if (albedoTex) albedoMap.GetDimensions(0, aw, ah, aLevels);
        if (emissiveTex) emissiveMap.GetDimensions(0, ew, eh, eLevels);
        const float texels = uvArea * float(max(aw * ah, ew * eh));
        const uint n = (uint)clamp(ceil(sqrt(2.f * texels)), 4.f, 32.f);
        const float spacing = sqrt(uvArea / float(n * n)); // in UV, between the grid's points
        const float aMip = clamp(log2(max(spacing * max(aw, ah), 1.f)), 0.f, float(aLevels - 1));
        const float eMip = clamp(log2(max(spacing * max(ew, eh), 1.f)), 0.f, float(eLevels - 1));

        // Means over the grid of b, b * pass, b * colour..., times the area: the integrals over this triangle
        float3 tPass = 0.f, tAll = 0.f, tEmissive = 0.f;
        float tPassW = 0.f, tAllW = 0.f;
        for (uint g = lane; g < n * n; g += CLUSTER_BAKE_LANES) // (this lane's share of the grid)
        {
            {
                const uint i = g / n, j = g % n;
                const float3 b = ClusterGridPoint(i, j, n);
                const float w = b[k];
                if (w <= 0.f) continue;
                const float2 p = uv[0] * b.x + uv[1] * b.y + uv[2] * b.z;
                float3 colour = material.albedo;
                bool pass = true;
                if (albedoTex)
                {
                    colour *= albedoMap.SampleLevel(GetBilinearWrapSampler(), p, aMip).rgb;
                    pass = material.alphaMode == 0 || material.opacity * albedoMap.SampleLevel(GetBilinearWrapSampler(), p, 0).a >= material.alphaCutoff;
                }
                tAll += w * colour; tAllW += w;
                if (pass) { tPass += w * colour; tPassW += w; }
                tEmissive += w * (emissiveTex ? material.emissiveColor * emissiveMap.SampleLevel(GetBilinearWrapSampler(), p, eMip).rgb : material.emissiveColor);
            }
        }
        // The grid's points are uniform over the triangle: a mean over all n * n of them, times the area, is the integral
        const float scale = area / float(n * n);
        passColour += tPass * scale; passWeight += tPassW * scale;
        allColour += tAll * scale; allWeight += tAllW * scale;
        emissive += tEmissive * scale;
    }

    // The lanes' sums to lane 0, which writes the corners
    [unroll] for (uint a = 0; a < 3; a++) { g_ClusterBakeSums[lane][a] = passColour[a]; g_ClusterBakeSums[lane][3 + a] = allColour[a]; g_ClusterBakeSums[lane][6 + a] = emissive[a]; }
    g_ClusterBakeSums[lane][9] = passWeight; g_ClusterBakeSums[lane][10] = allWeight;
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0u) return;
    passColour = 0.f; allColour = 0.f; emissive = 0.f; passWeight = 0.f; allWeight = 0.f;
    [loop] for (uint l = 0; l < CLUSTER_BAKE_LANES; l++)
    {
        [unroll] for (uint a2 = 0; a2 < 3; a2++) { passColour[a2] += g_ClusterBakeSums[l][a2]; allColour[a2] += g_ClusterBakeSums[l][3 + a2]; emissive[a2] += g_ClusterBakeSums[l][6 + a2]; }
        passWeight += g_ClusterBakeSums[l][9]; allWeight += g_ClusterBakeSums[l][10];
    }

    const float3 albedo = passWeight > 0.f ? passColour / passWeight : allColour / max(allWeight, 1e-30f);
    const float coverage = passWeight / max(allWeight, 1e-30f);
    const uint albedoWord = ClusterPackCorner(albedo, coverage);
    const uint emissiveWord = ProxyPackEmissive(emissive / max(allWeight, 1e-30f));
    for (uint c2 = range.x; c2 < range.y; c2++)
    {
        const uint corner = ClusterAttrRW.Load(corners + c2 * 4u);
        const uint tri = corner / 3u, k = corner - tri * 3u;
        ClusterAttrRW.Store(tri * CLUSTER_ATTR_BYTES + k * 4u, albedoWord);
        ClusterAttrRW.Store(tri * CLUSTER_ATTR_BYTES + 12u + k * 4u, emissiveWord);
    }
}

/*
* Cluster LOD's baked triangle attributes (ClusterBVH_D3D12.cpp, the buffer at SW_CLUSTER_SLOT + 4): what a hit on a
* cluster triangle needs to be shaded and alpha tested without its material's textures or its mesh's vertices, so
* that tracing binds nothing per material (a renderer without bindless textures bakes each mesh once, when it loads,
* with its textures bound the ordinary way).
*
* 24 bytes per cluster triangle:
*    0, 4, 8   its three corners: albedo (rgb, square root encoded) and coverage (a: the share of the triangle
*              around the corner that passes its material's alpha test; 255 for opaque materials)
*   12         emissive (ProxyPackEmissive), one for the triangle
*   16, 20     the corners' normals, object space, octahedral 16 bit each (written by the CPU)
*
* ClusterAttrBake: a thread per cluster triangle. The CPU leaves the triangle's mesh and primitive in its first two
* words; the bake reads its corners' UVs, samples the albedo texture over an 8 x 8 grid on the triangle at the mip
* whose texels match the grid's spacing (alpha at mip 0), and writes each corner the average of the samples weighted
* by that corner's barycentric: colours meet smoothly across a triangle, and a simplified triangle carries the
* average of the texture it spans.
*/

#include "include/Proxy.hlsl"

RWByteAddressBuffer ClusterAttrRW : register(u0, space3);

#define CLUSTER_ATTR_BYTES 24u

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

void ClusterAttrBake()
{
    const uint tri = DispatchRaysIndex().y * DispatchRaysDimensions().x + DispatchRaysIndex().x;
    uint bytes;
    ByteAddrBuffer[SW_PROXY_ROOT + SW_CLUSTER_SLOT + 2u].GetDimensions(bytes); // the cluster triangles' indices
    if (tri >= bytes / 12u) return;

    const uint2 key = ClusterAttrRW.Load2(tri * CLUSTER_ATTR_BYTES); // mesh, primitive
    GeometryData geometry;
    GetGeometryData(key.x, key.y, geometry);
    const Material material = GetMaterial(geometry);
    const uint3 indices = ByteAddrBuffer[SW_PROXY_ROOT + SW_CLUSTER_SLOT + 2u].Load3(tri * 12u);
    float2 uv[3];
    [unroll] for (uint k = 0; k < 3; k++) uv[k] = asfloat(GetVertexBuffer(key.x).Load2(geometry.vertexByteAddress + indices[k] * 48u + 40u));

    float3 corner[3] = { material.albedo, material.albedo, material.albedo };
    float coverage[3] = { 1.f, 1.f, 1.f };
    if (material.albedoTexIdx > -1)
    {
        Texture2D<float4> tex = GetTex2D(material.albedoTexIdx);
        uint width, height, numLevels;
        tex.GetDimensions(0, width, height, numLevels);
        const uint N = 8;
        const float uvArea = 0.5f * abs((uv[1].x - uv[0].x) * (uv[2].y - uv[0].y) - (uv[2].x - uv[0].x) * (uv[1].y - uv[0].y));
        const float mip = clamp(log2(max(sqrt(uvArea / float(N * N)) * max(width, height), 1.f)), 0.f, (float)(numLevels - 1));
        float3 passed[3] = { float3(0.f, 0.f, 0.f), float3(0.f, 0.f, 0.f), float3(0.f, 0.f, 0.f) };
        float3 all = 0.f;
        float passWeight[3] = { 0.f, 0.f, 0.f }, allWeight[3] = { 0.f, 0.f, 0.f };
        for (uint i = 0; i < N; i++)
        {
            for (uint j = 0; j < N; j++)
            {
                const float3 b = ClusterGridPoint(i, j, N);
                const float2 p = uv[0] * b.x + uv[1] * b.y + uv[2] * b.z;
                const float3 colour = tex.SampleLevel(GetBilinearWrapSampler(), p, mip).rgb;
                const bool pass = material.alphaMode == 0 || material.opacity * tex.SampleLevel(GetBilinearWrapSampler(), p, 0).a >= material.alphaCutoff;
                all += colour;
                [unroll] for (uint c = 0; c < 3; c++)
                {
                    allWeight[c] += b[c];
                    if (pass) { passWeight[c] += b[c]; passed[c] += b[c] * colour; }
                }
            }
        }
        [unroll] for (uint c = 0; c < 3; c++)
        {
            coverage[c] = passWeight[c] / max(allWeight[c], 1e-6f);
            corner[c] = material.albedo * (passWeight[c] > 0.f ? passed[c] / passWeight[c] : all / float(N * N));
        }
    }

    float3 emissive = material.emissiveColor;
    if (material.emissiveTexIdx > -1 && any(emissive > 0.f))
    {
        Texture2D<float4> tex = GetTex2D(material.emissiveTexIdx);
        uint width, height, numLevels;
        tex.GetDimensions(0, width, height, numLevels);
        float3 sum = 0.f;
        for (uint i = 0; i < 4; i++)
            for (uint j = 0; j < 4; j++)
            {
                const float3 b = ClusterGridPoint(i, j, 4);
                sum += tex.SampleLevel(GetBilinearWrapSampler(), uv[0] * b.x + uv[1] * b.y + uv[2] * b.z, numLevels / 2.f).rgb;
            }
        emissive *= sum / 16.f;
    }

    ClusterAttrRW.Store4(tri * CLUSTER_ATTR_BYTES, uint4(ClusterPackCorner(corner[0], coverage[0]), ClusterPackCorner(corner[1], coverage[1]),
        ClusterPackCorner(corner[2], coverage[2]), ProxyPackEmissive(emissive)));
}

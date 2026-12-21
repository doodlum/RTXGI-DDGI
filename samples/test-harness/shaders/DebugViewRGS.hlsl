/*
* Ray tracing debug view (GBuffer_D3D12.cpp): camera rays through the software ray tracer, shown in place of the
* lit image. With the full TinyBVH the hit is shaded by the probe rays' closest hit shader (CHS_GI), so it shows
* the albedo probe rays see; with SW_PROXY it is the simplified proxy and its baked vertex albedo.
* DispatchRaysDimensions().z: 1: albedo, 2: a colour per triangle, 5: sun visibility, 6: the reference albedo: the
* texture at the pixel's footprint (HitAlbedoFootprint), the full detail surface's albedo that the proxy's vertex
* albedo approximates.
* With SW_CLUSTER_FLAT (the cluster LOD cut's BVH): 7: the hit cluster's LOD level (red the original
* triangles, then yellow, green, cyan, blue, purple, pink, white as they coarsen), 8: a colour per cluster.
*/

#include "include/Common.hlsl"
#include "include/HitAlbedo.hlsl"

float3 DebugHashColor(uint h)
{
    h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15; h *= 0x846ca68bu; h ^= h >> 16;
    return float3(h & 255, (h >> 8) & 255, (h >> 16) & 255) / 255.f * 0.8f + 0.2f;
}

void DebugView()
{
    const uint2 pixel = DispatchRaysIndex().xy;
    RayDesc ray = SWCameraRay(float2(pixel) + 0.5f, float2(DispatchRaysDimensions().xy));
    RaytracingAccelerationStructure SceneTLAS = GetAccelerationStructure(SCENE_TLAS_INDEX);
    PackedPayload packedPayload = (PackedPayload)0;
    TraceRay(SceneTLAS, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, packedPayload);

    float3 color = float3(0.25f, 0.3f, 0.4f);
    if (packedPayload.hitT >= 0.f)
    {
        const Payload payload = UnpackPayload(packedPayload);
        // dims.z: the mode
        const uint mode = DispatchRaysDimensions().z & 0xFFu;
        float3 albedo = payload.albedo;
        if (mode == 2) albedo = DebugHashColor(InstanceIndex() * 7919u + GeometryIndex() * 104729u + PrimitiveIndex());
    #if SW_CLUSTER_FLAT
        if ((mode == 7 || mode == 8) && g_SWHitCluster != 0xFFFFFFFFu) // moving instances have their own BVHs, no cluster
        {
            const uint cluster = g_SWHitCluster;
            const uint level = ByteAddrBuffer[SW_PROXY_ROOT + SW_CLUSTER_SLOT + 3u].Load(cluster * 96u + 76u);
            const float3 tints[8] = { float3(1.f, 0.25f, 0.25f), float3(1.f, 0.8f, 0.2f), float3(0.3f, 1.f, 0.3f), float3(0.2f, 0.8f, 1.f),
                                      float3(0.35f, 0.4f, 1.f), float3(0.7f, 0.35f, 1.f), float3(1.f, 0.45f, 0.8f), float3(1.f, 1.f, 1.f) };
            const float3 levelTint = tints[min(level, 7u)];
            albedo = (mode == 7) ? levelTint : lerp(DebugHashColor(cluster), levelTint, 0.25f);
        }
    #endif
    #if !SW_PROXY
        if (mode == 6) albedo = HitAlbedoFootprint(g_SWBary, payload.hitT * 2.f * GetCamera().tanHalfFovY / float(DispatchRaysDimensions().y));
    #endif
        if (mode == 5)
        {
            // Sun visibility: a shadow ray toward the config's sun (scene.lights.0, (0, -1, 0.3)), as the hit shading traces it
            RayDesc shadow;
            shadow.Origin = payload.worldPosition + normalize(payload.normal) * 0.02f * (dot(payload.normal, ray.Direction) > 0.f ? -1.f : 1.f);
            shadow.Direction = normalize(float3(0.f, 1.f, -0.3f));
            shadow.TMin = 0.f;
            shadow.TMax = 1e27f;
            PackedPayload shadowPayload = (PackedPayload)0;
            TraceRay(SceneTLAS, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER, 0xFF, 0, 0, 0, shadow, shadowPayload);
            albedo = (shadowPayload.hitT < 0.f) ? float3(1.f, 0.9f, 0.5f) : float3(0.1f, 0.1f, 0.3f);
        }
    #if SW_VOXELS
        if (mode == 10u)
        {
            // A voxel hit: grey its neighbours' AO (white open), red where the sun's neighbour closes it (micro shadow)
            if (g_SWVoxelHitSize <= 0.f) albedo = float3(0.2f, 0.4f, 0.2f);
            else
            {
                const float open = 1.f - float(g_SWVoxelOcc >> 26) / 63.f;
                const float3 sd = normalize(float3(0.f, 1.f, -0.3f)), ad = abs(sd);
                const float big = max(ad.x, max(ad.y, ad.z));
                const int3 k = int3(sign(sd)) * int3(ad >= 0.5f * big);
                const uint idx = uint((k.x + 1) + 3 * (k.y + 1) + 9 * (k.z + 1));
                const bool shut = dot(normalize(float3(k)), g_SWVoxelHitNormal) > 0.25f && ((g_SWVoxelOcc >> (idx < 13u ? idx : idx - 1u)) & 1u) != 0u;
                albedo = shut ? float3(0.9f, 0.2f, 0.15f) * open : open.xxx;
            }
            color = albedo;
            GetRWTex2D(GBUFFERA_INDEX)[pixel] = float4(color, COMPOSITE_FLAG_IGNORE_PIXEL);
            return;
        }
    #endif
        const float facing = abs(dot(normalize(payload.normal), normalize(ray.Direction)));
        color = albedo * (0.3f + 0.7f * facing);
    }
#if SW_CLUSTER_FLAT && SWK_STATS
    // 9: the trace's work: red the BVH nodes visited (of 128), green the triangles tested (of 64), blue the BVHs entered (of 32)
    if ((DispatchRaysDimensions().z & 0xFFu) == 9u) color = saturate(float3(g_SWKStatNodes / 128.f, g_SWKStatTris / 64.f, g_SWKStatEntries / 32.f));
#endif
    GetRWTex2D(GBUFFERA_INDEX)[pixel] = float4(color, COMPOSITE_FLAG_IGNORE_PIXEL);
}

/*
* Copyright (c) 2019-2023, NVIDIA CORPORATION.  All rights reserved.
*
* NVIDIA CORPORATION and its licensors retain all intellectual property
* and proprietary rights in and to this software, related documentation
* and any modifications thereto.  Any use, reproduction, disclosure or
* distribution of this software and related documentation without an express
* license agreement from NVIDIA CORPORATION is strictly prohibited.
*/

#include "../include/Descriptors.hlsl"
#include "../include/Lighting.hlsl"
#include "../include/RayTracing.hlsl"

#include "../../../../rtxgi-sdk/shaders/ddgi/include/DDGIRootConstants.hlsl"
#include "../../../../rtxgi-sdk/shaders/ddgi/Irradiance.hlsl"


// ---[ Per-probe scheduling (ProbeSchedule_D3D12.cpp, ddgi.acProbeUpdates) ]---
// A traced probe keeps its rays' hits: hit 0 (world position, hit distance: negative a backface, below -1e29 a miss),
// hit 1 (albedo and emissive as halves, the normal octahedral 16:16), for its lighting only updates

uint ProbeHitPackHalf2(float a, float b) { return f32tof16(a) | (f32tof16(b) << 16); }
float2 ProbeHitUnpackHalf2(uint u) { return float2(f16tof32(u & 0xFFFF), f16tof32(u >> 16)); }

void ProbeHitStore(DDGIVolumeResourceIndices resourceIndices, uint3 coords, float3 position, float hitT, float3 albedo, float3 emissive, float3 normal)
{
    if (resourceIndices.rayHitCacheUAVIndex == 0xFFFFFFFF) return;
    RWTexture2DArray<float4> Hit0 = GetRWTex2DArray(resourceIndices.rayHitCacheUAVIndex);
    RWTexture2DArray<float4> Hit1 = GetRWTex2DArray(resourceIndices.rayHitCacheUAVIndex + 1);
    Hit0[coords] = float4(position, hitT);
    const uint2 oct = (uint2)round(saturate(DDGIGetOctahedralCoordinates(normalize(normal)) * 0.5f + 0.5f) * 65535.f);
    Hit1[coords] = asfloat(uint4(ProbeHitPackHalf2(albedo.r, albedo.g), ProbeHitPackHalf2(albedo.b, emissive.r), ProbeHitPackHalf2(emissive.g, emissive.b), oct.x | (oct.y << 16)));
}

#ifndef DDGI_CASCADES
#define DDGI_CASCADES 0
#endif
#ifndef RTXGI_DDGI_NUM_VOLUMES
#define RTXGI_DDGI_NUM_VOLUMES 1
#endif

/**
 * Irradiance at a point, for the light a probe ray's hit reflects.
 * Cascades (as IndirectCS.hlsl): from the first one given, finest first, each takes what its blend weight allows
 * of what the finer ones left. A hit outside the ray's own cascade is lit by the coarser ones.
 * Otherwise: the ray's own volume.
 */
float3 ProbeTraceIrradiance(float3 position, float3 normal, float3 rayDirection, uint ownVolume, uint firstVolume,
    StructuredBuffer<DDGIVolumeDescGPUPacked> volumes, StructuredBuffer<DDGIVolumeResourceIndices> volumeResources)
{
    float3 irradiance = 0.f;
    float remaining = 1.f;
#if DDGI_CASCADES
    for (uint v = firstVolume; v < RTXGI_DDGI_NUM_VOLUMES; v++)
#else
    const uint v = ownVolume;
#endif
    {
        const DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(volumes[v]);
        const float weight = DDGIGetVolumeBlendWeight(position, volume);
        if (weight > 0.f)
        {
            const DDGIVolumeResourceIndices indices = volumeResources[v];
            DDGIVolumeResources resources;
            resources.probeIrradiance = GetTex2DArray(indices.probeIrradianceSRVIndex);
            resources.probeDistance = GetTex2DArray(indices.probeDistanceSRVIndex);
            resources.probeData = GetTex2DArray(indices.probeDataSRVIndex);
            resources.bilinearSampler = GetBilinearWrapSampler();
            irradiance += (remaining * weight) * DDGIGetVolumeIrradiance(position, DDGIGetSurfaceBias(normal, rayDirection, volume), normal, volume, resources);
            remaining *= (1.f - weight);
        }
    #if DDGI_CASCADES
        if (remaining <= 0.f) break;
    #endif
    }
    return irradiance;
}

/**
 * What a probe ray that ended without a hit brings back.
 * A cascade's rays end at the cascade's width. What lies beyond is the coarser cascades': their irradiance at the
 * ray's end, for a surface facing back along the ray (light arriving from further on), as radiance; and the sky
 * for what no coarser cascade covers. The coarsest cascade's rays, and those of volumes that are not cascades, end in the sky.
 */
float3 ProbeTraceMissRadiance(float3 origin, float3 rayDirection, float rayLength, uint ownVolume,
    StructuredBuffer<DDGIVolumeDescGPUPacked> volumes, StructuredBuffer<DDGIVolumeResourceIndices> volumeResources)
{
    const float3 sky = GetGlobalConst(app, skyRadiance);
#if DDGI_CASCADES && !(defined(SW_PROFILE) && (SW_PROFILE & 2))
    const float3 end = origin + rayDirection * rayLength;
    float3 radiance = 0.f;
    float remaining = 1.f;
    for (uint v = ownVolume + 1; v < RTXGI_DDGI_NUM_VOLUMES; v++)
    {
        const DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(volumes[v]);
        const float weight = DDGIGetVolumeBlendWeight(end, volume);
        if (weight <= 0.f) continue;
        const DDGIVolumeResourceIndices indices = volumeResources[v];
        DDGIVolumeResources resources;
        resources.probeIrradiance = GetTex2DArray(indices.probeIrradianceSRVIndex);
        resources.probeDistance = GetTex2DArray(indices.probeDistanceSRVIndex);
        resources.probeData = GetTex2DArray(indices.probeDataSRVIndex);
        resources.bilinearSampler = GetBilinearWrapSampler();
        // Only as far as the probes around the point have light to give: where they are all inactive (open space
        // with nothing near), the next cascade, and in the end the sky, has it. (No surface there: no bias.)
        const float covered = weight * DDGIGetVolumeActiveWeight(end, volume, resources);
        if (covered > 0.f)
        {
            radiance += (remaining * covered / PI) * DDGIGetVolumeIrradiance(end, float3(0.f, 0.f, 0.f), rayDirection, volume, resources);
            remaining *= (1.f - covered);
        }
        if (remaining <= 0.f) break;
    }
    // (the ray data's radiance is 10 bits a channel of 0 to 1, stored without a clamp)
    return saturate(radiance + remaining * sky);
#else
    return saturate(sky);
#endif
}

// PROBE_LIGHTS_ALL (testing): a shadow ray to every light at a probe ray's hit, in place of one for the spot and
// point lights together (DirectDiffuseLightingStochastic)
#ifndef PROBE_LIGHTS_ALL
#define PROBE_LIGHTS_ALL 0
#endif
#if PROBE_LIGHTS_ALL
#define ProbeDirectLighting(payload, bvh, lights, u) DirectDiffuseLighting(payload, GetGlobalConst(pt, rayNormalBias), GetGlobalConst(pt, rayViewBias), bvh, lights)
#else
#define ProbeDirectLighting(payload, bvh, lights, u) DirectDiffuseLightingStochastic(payload, GetGlobalConst(pt, rayNormalBias), GetGlobalConst(pt, rayViewBias), bvh, lights, u)
#endif

// A random number in [0, 1) per probe ray and frame (which of the local lights its hit's shadow ray goes to)
float ProbeTraceRandom(uint3 launch, uint volumeIndex)
{
    uint h = launch.x * 0x9E3779B9u ^ launch.y * 0x85EBCA6Bu ^ (launch.z + 131u * volumeIndex) * 0xC2B2AE35u ^ GetGlobalConst(app, frameNumber) * 0x27D4EB2Fu;
    h ^= h >> 16; h *= 0x7FEB352Du; h ^= h >> 15; h *= 0x846CA68Bu; h ^= h >> 16;
    return float(h >> 8) * (1.f / 16777216.f);
}

// ---[ Ray Generation Shader ]---

[shader("raygeneration")]
void RayGen()
{
    // Get the DDGIVolume's index (from root/push constants)
#if SW_MERGED_VOLUMES
    uint volumeIndex = GetDDGIVolumeIndex() + g_SWVolumeOffset;
#else
    uint volumeIndex = GetDDGIVolumeIndex();
#endif

    // Get the DDGIVolume structured buffers
    StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes = GetDDGIVolumeConstants(GetDDGIVolumeConstantsIndex());
    StructuredBuffer<DDGIVolumeResourceIndices> DDGIVolumeBindless = GetDDGIVolumeResourceIndices(GetDDGIVolumeResourceIndicesIndex());

    // Get the DDGIVolume's bindless resource indices
    DDGIVolumeResourceIndices resourceIndices = DDGIVolumeBindless[volumeIndex];

    // Get the DDGIVolume's constants from the structured buffer
    DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(DDGIVolumes[volumeIndex]);

    // Compute the probe index for this thread
    int rayIndex = DispatchRaysIndex().x;                    // index of the ray to trace for this probe
    int probePlaneIndex = DispatchRaysIndex().y;             // index of this probe within the plane of probes
    int planeIndex = DispatchRaysIndex().z;                  // index of the plane this probe is part of
    int probesPerPlane = DDGIGetProbesPerPlane(volume.probeCounts);

    int probeIndex = (planeIndex * probesPerPlane) + probePlaneIndex;

    // Get the probe's grid coordinates
    float3 probeCoords = DDGIGetProbeCoords(probeIndex, volume);

    // Adjust the probe index for the scroll offsets
    probeIndex = DDGIGetScrollingProbeIndex(probeCoords, volume);

    // Per-probe scheduling: what this probe does this frame, and its own ray rotation
    uint scheduleMode = RTXGI_DDGI_PROBE_SCHEDULE_TRACE;
    float4 rayRotation = volume.probeRayRotation;
    if (resourceIndices.probeScheduleUAVIndex != 0xFFFFFFFF)
    {
        RWTexture2DArray<float4> ProbeSchedule = GetRWTex2DArray(resourceIndices.probeScheduleUAVIndex);
        const uint2 schedule = asuint(ProbeSchedule[DDGIGetProbeTexelCoords(probeIndex, volume)].xy);
        scheduleMode = schedule.x;
        if (scheduleMode == RTXGI_DDGI_PROBE_SCHEDULE_SKIP) return;
        rayRotation = DDGIGetScheduledRayRotation(probeIndex, schedule.y);
    }

    // Get the probe data texture array
    Texture2DArray<float4> ProbeData = GetTex2DArray(resourceIndices.probeDataSRVIndex);

    // Get the probe's state
    float probeState = DDGILoadProbeState(probeIndex, ProbeData, volume);

    // Early out: do not shoot rays when the probe is inactive *unless* it is one of the "fixed" rays used by probe classification
    if (probeState == RTXGI_DDGI_PROBE_STATE_INACTIVE && rayIndex >= RTXGI_DDGI_NUM_FIXED_RAYS)
    {
        // Its hit cache holds nothing of this ray now: a lighting only update after the probe wakes traces it instead
        if (scheduleMode != RTXGI_DDGI_PROBE_SCHEDULE_RELIGHT)
        {
            ProbeHitStore(resourceIndices, DDGIGetRayDataTexelCoords(rayIndex, probeIndex, volume), 0.f, -3e30f, 0.f, 0.f, float3(0.f, 1.f, 0.f));
        }
        return;
    }

    // Get the probe's world position
    // Note: world positions are computed from probe coordinates *not* adjusted for infinite scrolling
    float3 probeWorldPosition = DDGIGetProbeWorldPosition(probeCoords, volume, ProbeData);

    // Get a random normalized ray direction to use for a probe ray
    float3 probeRayDirection = DDGIGetProbeRayDirection(rayIndex, volume, rayRotation);

    // Get the coordinates for the probe ray in the RayData texture array
    // Note: probe index is the scroll adjusted index (if scrolling is enabled)
    uint3 outputCoords = DDGIGetRayDataTexelCoords(rayIndex, probeIndex, volume);

    // A NaN or infinite probe position (relocation) or direction must not reach the traversal: it can hang the GPU
    if (any(!isfinite(probeWorldPosition)) || any(!isfinite(probeRayDirection)))
    {
        DDGIStoreProbeRayMiss(GetRWTex2DArray(resourceIndices.rayDataUAVIndex), outputCoords, volume, saturate(GetGlobalConst(app, skyRadiance)));
        // (nothing cached: a lighting only update traces the ray)
        if (scheduleMode != RTXGI_DDGI_PROBE_SCHEDULE_RELIGHT) ProbeHitStore(resourceIndices, outputCoords, 0.f, -3e30f, 0.f, 0.f, float3(0.f, 1.f, 0.f));
        return;
    }

    const float lightRandom = ProbeTraceRandom(DispatchRaysIndex().xyz, volumeIndex);

    // A lighting only update: the hit its ray found when traced, lit again (its shadow rays and the volumes'
    // irradiance now). Its fixed rays (relocation and classification) keep their distances.
    if (scheduleMode == RTXGI_DDGI_PROBE_SCHEDULE_RELIGHT)
    {
        if ((volume.probeRelocationEnabled || volume.probeClassificationEnabled) && rayIndex < RTXGI_DDGI_NUM_FIXED_RAYS) return;
        RWTexture2DArray<float4> RelightRayData = GetRWTex2DArray(resourceIndices.rayDataUAVIndex);
        const float4 hit0 = GetRWTex2DArray(resourceIndices.rayHitCacheUAVIndex)[outputCoords];
        // (below -2e30: nothing cached, the ray is traced below)
        if (hit0.w > -2e30f && all(isfinite(hit0)))
        {
        if (hit0.w < -1e29f)
        {
            DDGIStoreProbeRayMiss(RelightRayData, outputCoords, volume, ProbeTraceMissRadiance(probeWorldPosition, probeRayDirection, volume.probeMaxRayDistance, volumeIndex, DDGIVolumes, DDGIVolumeBindless));
            return;
        }
        if (hit0.w < 0.f)
        {
            DDGIStoreProbeRayBackfaceHit(RelightRayData, outputCoords, volume, -hit0.w);
            return;
        }
        const uint4 hit1 = asuint(GetRWTex2DArray(resourceIndices.rayHitCacheUAVIndex + 1)[outputCoords]);
        Payload cached = (Payload)0;
        cached.worldPosition = hit0.xyz;
        cached.hitT = hit0.w;
        const float2 ag = ProbeHitUnpackHalf2(hit1.x), be = ProbeHitUnpackHalf2(hit1.y), gb = ProbeHitUnpackHalf2(hit1.z);
        cached.albedo = float3(ag, be.x);
        cached.emissive = float3(be.y, gb);
        cached.normal = DDGIGetOctahedralDirection(float2(hit1.w & 0xFFFF, hit1.w >> 16) / 65535.f * 2.f - 1.f);
        cached.shadingNormal = cached.normal;
        StructuredBuffer<Light> RelightLights = GetLights();
        RaytracingAccelerationStructure RelightTLAS = GetAccelerationStructure(SCENE_TLAS_INDEX);
        float3 relitDiffuse;
        relitDiffuse = ProbeDirectLighting(cached, RelightTLAS, RelightLights, lightRandom);
        const float3 relitIrradiance = ProbeTraceIrradiance(cached.worldPosition, cached.normal, probeRayDirection, volumeIndex, 0, DDGIVolumes, DDGIVolumeBindless);
        const float3 relitRadiance = relitDiffuse + ((min(cached.albedo, float3(0.9f, 0.9f, 0.9f)) / PI) * relitIrradiance) + cached.emissive;
        if (all(isfinite(relitRadiance)))
        {
            DDGIStoreProbeRayFrontfaceHit(RelightRayData, outputCoords, volume, saturate(relitRadiance), cached.hitT);
            return;
        }
        }
    }

    // Setup the probe ray
    RayDesc ray;
    ray.Origin = probeWorldPosition;
    ray.Direction = probeRayDirection;
    ray.TMin = 0.f;
    ray.TMax = volume.probeMaxRayDistance;

    // Setup the ray payload
    PackedPayload packedPayload = (PackedPayload)0;

    // If classification is enabled, pass the probe's state to hit shaders through the payload
    if(volume.probeClassificationEnabled) packedPayload.packed0.x = probeState;

    // Get the acceleration structure
    RaytracingAccelerationStructure SceneTLAS = GetAccelerationStructure(SCENE_TLAS_INDEX);

#if GFX_NVAPI
    if (GetPTShaderExecutionReordering())
    {
        NvHitObject hit;
        NvTraceRayHitObject(
            SceneTLAS,
            RAY_FLAG_CULL_BACK_FACING_TRIANGLES,
            0xFF,
            0,
            0,
            0,
            ray,
            packedPayload,
            hit);
        NvReorderThread(hit, 0, 0);
        NvInvokeHitObject(SceneTLAS, hit, packedPayload);
    }
    else
    {
        TraceRay(
            SceneTLAS,
            RAY_FLAG_CULL_BACK_FACING_TRIANGLES,
            0xFF,
            0,
            0,
            0,
            ray,
            packedPayload);
    }
#else
    // Trace the Probe Ray
    TraceRay(
        SceneTLAS,
        RAY_FLAG_NONE,
        0xFF,
        0,
        0,
        0,
        ray,
        packedPayload);
#endif

    // Get the ray data texture array
    RWTexture2DArray<float4> RayData = GetRWTex2DArray(resourceIndices.rayDataUAVIndex);

    // The ray missed. Store the miss radiance, set the hit distance to a large value, and exit early.
    if (packedPayload.hitT < 0.f)
    {
        // Store the ray miss. A fixed ray's radiance is never blended (and an inactive probe traces no others): it
        // does not pay for the light past its end.
        float3 missRadiance = saturate(GetGlobalConst(app, skyRadiance));
        if (!((volume.probeRelocationEnabled || volume.probeClassificationEnabled) && rayIndex < RTXGI_DDGI_NUM_FIXED_RAYS))
            missRadiance = ProbeTraceMissRadiance(ray.Origin, ray.Direction, ray.TMax, volumeIndex, DDGIVolumes, DDGIVolumeBindless);
        DDGIStoreProbeRayMiss(RayData, outputCoords, volume, missRadiance);
        ProbeHitStore(resourceIndices, outputCoords, 0.f, -1e30f, 0.f, 0.f, float3(0.f, 1.f, 0.f));
        return;
    }

    // Unpack the payload
    Payload payload = UnpackPayload(packedPayload);

    // The ray hit a surface backface
    if (payload.hitKind == HIT_KIND_TRIANGLE_BACK_FACE)
    {
        // Store the ray backface hit
        DDGIStoreProbeRayBackfaceHit(RayData, outputCoords, volume, payload.hitT);
        ProbeHitStore(resourceIndices, outputCoords, 0.f, -max(payload.hitT, 1e-6f), 0.f, 0.f, float3(0.f, 1.f, 0.f));
        return;
    }

    // Early out: a "fixed" ray hit a front facing surface. Fixed rays are not blended since their direction
    // is not random and they would bias the irradiance estimate. Don't perform lighting for these rays.
    if((volume.probeRelocationEnabled || volume.probeClassificationEnabled) && rayIndex < RTXGI_DDGI_NUM_FIXED_RAYS)
    {
        // Store the ray front face hit distance (only)
        DDGIStoreProbeRayFrontfaceHit(RayData, outputCoords, volume, payload.hitT);
        return;
    }

    // Get the (dynamic) lights
    StructuredBuffer<Light> Lights = GetLights();

    // Direct Lighting and Shadowing
#if defined(SW_PROFILE) && (SW_PROFILE & 1)
    float3 diffuse = 0.f; // (timing only: no direct lighting, so no shadow rays)
#else
    float3 diffuse = ProbeDirectLighting(payload, SceneTLAS, Lights, lightRandom);
#endif

    // Indirect Lighting (recursive): the volumes' irradiance at the hit
    float3 irradiance = 0.f;
#if !(defined(SW_PROFILE) && (SW_PROFILE & 2)) // (timing only: no irradiance from the probes)
    irradiance = ProbeTraceIrradiance(payload.worldPosition, payload.normal, ray.Direction, volumeIndex, 0, DDGIVolumes, DDGIVolumeBindless);
#endif

    // Perfectly diffuse reflectors don't exist in the real world.
    // Limit the BRDF albedo to a maximum value to account for the energy loss at each bounce.
    float maxAlbedo = 0.9f;

    // Store the final ray radiance and hit distance
    float3 radiance = diffuse + ((min(payload.albedo, float3(maxAlbedo, maxAlbedo, maxAlbedo)) / PI) * irradiance);
    // Emitted light (the ray data's radiance format holds [0, 1], as for reflected light)
    radiance += payload.emissive;
    DDGIStoreProbeRayFrontfaceHit(RayData, outputCoords, volume, saturate(radiance), payload.hitT);
    ProbeHitStore(resourceIndices, outputCoords, payload.worldPosition, payload.hitT, payload.albedo, payload.emissive, payload.shadingNormal);
}

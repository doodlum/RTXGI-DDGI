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
#if defined(SW_PROBE_NO_BOUNCE) && SW_PROBE_NO_BOUNCE
    return irradiance; // (timing only: the bounce lookup's share)
#endif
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

// ---[ Change driven blend (ddgi.ac.rpfBlendThreshold: RPF_CHANGE_THRESHOLD) ]---
// With rays per frame a probe the scheduler marks trace only (RTXGI_DDGI_PROBE_SCHEDULE_TRACE_ONLY) is blended only when
// one of its traced rays changed: by more than the threshold in radiance (the ray data's [0, 1]), or by more than 5%
// of the probe spacing in distance. The ray's value before the trace kept here, the trace's compared after it (every
// exit of the trace's at once), and the probe's schedule set to trace (blended) when it changed.
#ifndef RPF_CHANGE
#define RPF_CHANGE 0
#endif
#ifndef RPF_CHANGE_THRESHOLD
#define RPF_CHANGE_THRESHOLD 0.01f
#endif
static bool  g_RpfCheck = false;
static uint3 g_RpfCoords = uint3(0, 0, 0);
static uint3 g_RpfScheduleTexel = uint3(0, 0, 0);
static float4 g_RpfOld = float4(0.f, 0.f, 0.f, 0.f);
static float g_RpfDistanceTolerance = 0.f;
static uint2 g_RpfUAVs = uint2(0, 0);   // the ray data's, the schedule's
static DDGIVolumeDescGPU g_RpfVolume;

void RayGenTrace();

// ---[ Incremental blend (ProbeBlendingCS.hlsl's RTXGI_DDGI_BLEND_INCREMENTAL) ]---
// A traced ray's value before this trace, kept until the blend has added the ray's change to its probe's sums (the
// distance blend clears it, w all ones). Only the oldest is kept: a second trace before the blend leaves it. Fixed rays
// only (rays per frame): a turned ray's change is not a change of the same ray.
static uint g_BlendPrevUAV = 0xFFFFFFFFu;
void BlendPrevStore(uint3 coords, float3 radiance, float distance)
{
    if (g_BlendPrevUAV == 0xFFFFFFFFu) return;
    RWTexture2DArray<float4> Prev = GetRWTex2DArray(g_BlendPrevUAV);
    if (asuint(Prev[coords].w) == 0xFFFFFFFFu) Prev[coords] = float4(radiance, distance);
}
uint BlendPrevUAV(DDGIVolumeResourceIndices resourceIndices, bool fixedRays)
{
    return (fixedRays && resourceIndices.rayHitCacheUAVIndex != 0xFFFFFFFFu) ? resourceIndices.rayHitCacheUAVIndex + 2u : 0xFFFFFFFFu;
}
#if defined(SW_HAS_LINES) && RTXGI_DDGI_LATTICE_RAYS
void ProbeLineGen();
void ProbeSegmentTrace();
void ProbeSegmentResolve();
#endif

[shader("raygeneration")]
void RayGen()
{
#if defined(SW_HAS_LINES) && RTXGI_DDGI_LATTICE_RAYS
    if (g_SWLineMode) { ProbeLineGen(); return; }
    if (g_SWSegmentPass == 1u) { ProbeSegmentTrace(); return; }
    if (g_SWSegmentPass == 2u) { ProbeSegmentResolve(); return; }
#endif
    RayGenTrace();
#if RPF_CHANGE
    if (g_RpfCheck)
    {
        const DDGIVolumeDescGPU volume = g_RpfVolume;
        RWTexture2DArray<float4> RayData = GetRWTex2DArray(g_RpfUAVs.x);
        const float3 radiance = DDGILoadProbeRayRadiance(RayData, g_RpfCoords, volume);
        const float distance = DDGILoadProbeRayDistance(RayData, g_RpfCoords, volume);
        const bool changed = RTXGIMaxComponent(abs(radiance - g_RpfOld.rgb)) > RPF_CHANGE_THRESHOLD
            || abs(min(abs(distance), 1e4f) - min(abs(g_RpfOld.w), 1e4f)) > g_RpfDistanceTolerance || (sign(distance) != sign(g_RpfOld.w));
        if (changed)
        {
            RWTexture2DArray<float4> ProbeSchedule = GetRWTex2DArray(g_RpfUAVs.y);
            float4 texel = ProbeSchedule[g_RpfScheduleTexel];
            texel.x = asfloat(uint(RTXGI_DDGI_PROBE_SCHEDULE_TRACE));
            ProbeSchedule[g_RpfScheduleTexel] = texel;
        }
    }
#endif
}

void RayGenTrace()
{
    // Get the DDGIVolume's index (from root/push constants)
#if SW_MERGED_VOLUMES
    uint volumeIndex = GetDDGIVolumeIndex() + g_SWVolumeOffset;
#else
    uint volumeIndex = GetDDGIVolumeIndex();
#endif
#if defined(SW_VOXELS) && SW_VOXELS && SW_VOXEL_OWN_LEVEL
    // The voxel clipmap (SoftwareRayGen.hlsl): the probe's rays, and its hits' shadow rays, from its cascade's level out
    g_SWVoxelFirstLevel = volumeIndex;
#endif

    // Get the DDGIVolume structured buffers
    StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes = GetDDGIVolumeConstants(GetDDGIVolumeConstantsIndex());
    StructuredBuffer<DDGIVolumeResourceIndices> DDGIVolumeBindless = GetDDGIVolumeResourceIndices(GetDDGIVolumeResourceIndicesIndex());

    // Get the DDGIVolume's bindless resource indices
    DDGIVolumeResourceIndices resourceIndices = DDGIVolumeBindless[volumeIndex];

    // Get the DDGIVolume's constants from the structured buffer
    DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(DDGIVolumes[volumeIndex]);

    // Compute the probe index for this thread
#ifdef SW_RAY_ORDER
    // Software tracing: the lanes of a wave take neighbouring directions (SoftwareRayGen.hlsl)
    int rayIndex = SWProbeRayOrder(DispatchRaysIndex().x, volume.probeNumRays, volume.probeRelocationEnabled || volume.probeClassificationEnabled);
#else
    int rayIndex = DispatchRaysIndex().x;                    // index of the ray to trace for this probe
#endif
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
    bool fixedRays = false;
    bool traceAsleep = false;  // (rays per frame: the schedule's z, bit 28)
    if (resourceIndices.probeScheduleUAVIndex != 0xFFFFFFFF)
    {
        RWTexture2DArray<float4> ProbeSchedule = GetRWTex2DArray(resourceIndices.probeScheduleUAVIndex);
        const float4 scheduleTexel = ProbeSchedule[DDGIGetProbeTexelCoords(probeIndex, volume)];
        const uint2 schedule = asuint(scheduleTexel.xy);
        scheduleMode = schedule.x;
        if (scheduleMode == RTXGI_DDGI_PROBE_SCHEDULE_SKIP) return;
        // (ddgi.ac.raysPerFrame: generation ~0, a slice of the probe's rays traced a frame, each turned at its trace)
        rayRotation = schedule.y == 0xFFFFFFFFu ? DDGIGetCycleRayRotation(uint(probeIndex), uint(rayIndex), scheduleTexel, 0u) : DDGIGetScheduledRayRotation(probeIndex, schedule.y);
        fixedRays = schedule.y == 0xFFFFFFFFu;
        traceAsleep = fixedRays && ((asuint(scheduleTexel.z) >> 28) & 1u) != 0u;
    }

    // Get the probe data texture array
    Texture2DArray<float4> ProbeData = GetTex2DArray(resourceIndices.probeDataSRVIndex);

    // Get the probe's state
    float probeState = DDGILoadProbeState(probeIndex, ProbeData, volume);

    // Early out: do not shoot rays when the probe is inactive *unless* it is one of the "fixed" rays used by probe classification
    // (rays per frame: an inactive probe traces its slice too. Its incremental sums follow only the rays traced, and
    // when it wakes it is lit from them at once: rays it skipped while asleep would be stale (the probe before's, after
    // a scroll) until their slice came round again.)
// (RPF_TRACE_INACTIVE: 1, only in a volume that scrolled lately (the stale rays are a scroll's); 2, always; 0, never)
#ifndef RPF_TRACE_INACTIVE
#define RPF_TRACE_INACTIVE 1
#endif
    const bool asleepTraced = fixedRays && (RPF_TRACE_INACTIVE == 2 || (RPF_TRACE_INACTIVE == 1 && traceAsleep) || scheduleMode == RTXGI_DDGI_PROBE_SCHEDULE_NEW);
    if (probeState == RTXGI_DDGI_PROBE_STATE_INACTIVE && rayIndex >= RTXGI_DDGI_NUM_FIXED_RAYS && !asleepTraced)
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

    // (the incremental blend: the ray's value before this trace)
    g_BlendPrevUAV = BlendPrevUAV(resourceIndices, fixedRays);
    if (g_BlendPrevUAV != 0xFFFFFFFFu)
    {
        RWTexture2DArray<float4> RayDataPrev = GetRWTex2DArray(resourceIndices.rayDataUAVIndex);
        BlendPrevStore(outputCoords, DDGILoadProbeRayRadiance(RayDataPrev, outputCoords, volume), DDGILoadProbeRayDistance(RayDataPrev, outputCoords, volume));
    }

#if RPF_CHANGE
    // (the change driven blend: the ray's value before the trace, RayGen above)
    if (scheduleMode == RTXGI_DDGI_PROBE_SCHEDULE_TRACE_ONLY)
    {
        RWTexture2DArray<float4> RayDataOld = GetRWTex2DArray(resourceIndices.rayDataUAVIndex);
        g_RpfCheck = true;
        g_RpfCoords = outputCoords;
        g_RpfScheduleTexel = DDGIGetProbeTexelCoords(probeIndex, volume);
        g_RpfOld = float4(DDGILoadProbeRayRadiance(RayDataOld, outputCoords, volume), DDGILoadProbeRayDistance(RayDataOld, outputCoords, volume));
        g_RpfDistanceTolerance = 0.05f * min(volume.probeSpacing.x, min(volume.probeSpacing.y, volume.probeSpacing.z));
        g_RpfUAVs = uint2(resourceIndices.rayDataUAVIndex, resourceIndices.probeScheduleUAVIndex);
        g_RpfVolume = volume;
    }
#endif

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
    #if defined(SW_VOXELS) && SW_VOXELS
        // (a cached hit is not the last voxel hit: its shadow rays traced in full, SoftwareRayGen.hlsl's SWTraceRay)
        g_SWVoxelHitSize = 0.f;
    #endif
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
#if defined(SW_VOXELS) && SW_VOXELS && SW_VOXEL_SWEEP
    // (the sweep's hit for this probe and ray: ProbeSweep, below; the launch's probe index, before scrolling)
    g_SWSweepRay = true;
    g_SWSweepKey = SWV_SWEEP_LOAD(((volumeIndex * 256u + uint(rayIndex)) * 2048u + uint(planeIndex * probesPerPlane + probePlaneIndex)) * 4u);
#endif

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
#if defined(SW_VOXELS) && SW_VOXELS && (SW_VOXEL_OCC & 1)
    // (a voxel hit: the probes' irradiance there closed off by the voxel's neighbours, VoxelizeRGS.hlsl's VoxelNeighbours)
    if (g_SWVoxelHitSize > 0.f) irradiance *= 1.f - SW_VOXEL_OCC_STRENGTH * float(g_SWVoxelOcc >> 26) / 63.f;
#endif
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

#if SW_SWEEP_PASS
// ---[ Sparse line sweep (RTXGI_SW_VOXEL_SWEEP; after Alexander's sparse sweep for sparse radiance cascades) ]---
// Every probe of a volume shares the frame's ray rotation, so its ray k points one way for all of them: for each
// direction, the first occupied voxel along it from every probe at once, with no ray marched. A thread group a
// (ray, level): the level's 128 slices across the direction's dominant axis walked against the direction, carrying a
// "front" of 128 x 128 lines (a byte each: the last slice where the line held a voxel, the nearest ahead of where the
// walk is). The lines are one digital line's translates, sheared with the direction; the front indexed by a line's
// place in the slice mod 128, so lines leaving the window give their cell to those entering, nothing moved. A probe
// reads its line's cell at its own slice (the slices ahead already written): a value from another line (one that had
// the cell before its own came in) is told apart by where that line would be at the stored slice, outside the window.
// Levels c, c + 1 and c + 2 of a volume (cascade) c: a coarser level's voxels inside the finer level's window left
// out (the finer level's sweep covers them), so the levels cover separate space and the nearest of their hits is the
// ray's. Out: per (volume, ray, probe) a key, the hit's distance (8 bits of the ray's length), its level, its voxel;
// the smallest kept (InterlockedMin). The probe trace takes it in place of the ray's voxel march.
RWByteAddressBuffer SWSweepRW : register(u0, space3);
#define SWEEP_GROUP 256u
#define SWEEP_PMAX  2048u            // probes a volume (SWEEP_PMAX / SWEEP_GROUP each thread)
#define SWEEP_PER_THREAD (SWEEP_PMAX / SWEEP_GROUP)
#define SWEEP_LEVELS 3u
#ifndef SW_SWEEP_PROFILE
#define SW_SWEEP_PROFILE 0 // (timing: bit 0 no writes, 1 no queries, 2 no mask loads)
#endif
#ifndef SW_SWEEP_THICK
#define SW_SWEEP_THICK 0 // 1: a voxel stops the lines through any of its slice (measured: darker, 6.81 vs 6.04)
#endif
#ifndef SW_SWEEP_BATCH
#define SW_SWEEP_BATCH 4u // slices a walk step (the probes test their own line in the batch's slices before theirs)
#endif
#ifndef SW_SWEEP_LISTS
#define SW_SWEEP_LISTS 1 // 1: each slice's voxels from the voxeliser's lists (VoxelizeRGS.hlsl's VoxelList*), 0: its bricks' masks
#endif
groupshared uint gsFront[SWEEP_PMAX];        // per front cell a probe reads (its rank among them): the last step that wrote it + 1 (0 none)
groupshared uint gsRank[128u * 128u / 32u]; // the cells read before each word of gsLines
groupshared uint gsQueries[SWEEP_PMAX];   // probe (11 bits), its line's u, v at its slice (7 + 7), its slice (7)
groupshared uint gsHit[SWEEP_PMAX / 4u];  // per probe the hit's slice (a byte, 0xFF none)
groupshared uint gsCount[130];
groupshared uint gsStart[130];
groupshared uint gsLines[128u * 128u / 32u]; // the front's cells some probe reads (no other line's voxels written)

int SweepShift(float m, int z) { return int(floor(m * float(z) + 0.5f)); }

uint SweepSlot(uint cell) { return gsRank[cell >> 5] + countbits(gsLines[cell >> 5] & ((1u << (cell & 31u)) - 1u)); }
groupshared uint gsLast;                  // the last step any probe reads at (the walk stops there)
groupshared uint2 gsWaveSum[32];

// The sum of x over the group's threads before this one (every thread calls it: two barriers)
uint2 SweepGroupExclusiveSum(uint2 x, uint tid)
{
    const uint lanes = WaveGetLaneCount(), w = tid / lanes;
    const uint2 pre = uint2(WavePrefixSum(x.x), WavePrefixSum(x.y));
    if (WaveGetLaneIndex() == lanes - 1u) gsWaveSum[w] = pre + x;
    GroupMemoryBarrierWithGroupSync();
    uint2 off = uint2(0u, 0u);
    for (uint i = 0; i < w; i++) off += gsWaveSum[i];
    GroupMemoryBarrierWithGroupSync();
    return off + pre;
}


struct SweepQuery
{
    bool valid;
    float3 P;      // the probe in the level's voxels (from its window's first)
    int zq, uq, vq;
    uint bucket;   // the walk's step to read at
};

// A probe's query: where its ray is in the level's window, its line, the step it reads at
SweepQuery SweepMakeQuery(float3 world, float3 Vl, int4 header, float size, uint a, uint au, uint av, float mu, float mv)
{
    SweepQuery q;
    q.valid = false; q.zq = 0; q.uq = 0; q.vq = 0; q.bucket = 0;
    q.P = (world - float3(header.xyz) * size) / size;
    const bool forward = Vl[a] > 0.f;
    float3 p = q.P;
    bool inclusive = false;
    if (any(p < 0.f) || any(p >= 128.f))
    {
        // (outside the window: from where the ray comes in, that voxel tested too)
        const float3 rV = clamp(rcp(Vl), -1e27f, 1e27f);
        const float3 ta = (0.f - q.P) * rV, tb = (128.f - q.P) * rV;
        const float tEnter = max(max(min(ta.x, tb.x), min(ta.y, tb.y)), min(ta.z, tb.z));
        const float tExit = min(min(max(ta.x, tb.x), max(ta.y, tb.y)), max(ta.z, tb.z));
        if (!(tEnter <= tExit && tEnter > 0.f)) return q;
        p = q.P + Vl * tEnter;
        inclusive = true;
    }
    q.zq = clamp(int(floor(p[a])), 0, 127);
    const float zc = float(q.zq) + 0.5f;
    q.uq = clamp(int(floor(q.P[au] + mu * (zc - q.P[a]))), 0, 127);
    q.vq = clamp(int(floor(q.P[av] + mv * (zc - q.P[a]))), 0, 127);
    const uint st = forward ? uint(127 - q.zq) : uint(q.zq);
    q.bucket = st + (inclusive ? 1u : 0u);
    q.valid = true;
    return q;
}

void ProbeSweep()
{
    const uint tid = DispatchRaysIndex().x % SWEEP_GROUP;
    const uint group = DispatchRaysIndex().x / SWEEP_GROUP;
    const uint volumeIndex = GetDDGIVolumeIndex();
    StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes = GetDDGIVolumeConstants(GetDDGIVolumeConstantsIndex());
    StructuredBuffer<DDGIVolumeResourceIndices> DDGIVolumeBindless = GetDDGIVolumeResourceIndices(GetDDGIVolumeResourceIndicesIndex());
    const DDGIVolumeResourceIndices resourceIndices = DDGIVolumeBindless[volumeIndex];
    const DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(DDGIVolumes[volumeIndex]);
    const uint numRays = uint(volume.probeNumRays);
    const uint rayIndex = group % numRays;
    const uint level = volumeIndex + group / numRays;
    const uint numLevels = min(SWV_LOAD(128u), SWV_MAX_LEVELS);
    const uint numProbes = uint(volume.probeCounts.x * volume.probeCounts.y * volume.probeCounts.z);
    // (uniform over the group: all its threads leave together)
    if (level >= numLevels || numProbes > SWEEP_PMAX) return;

    const float3 D = DDGIGetProbeRayDirection(int(rayIndex), volume, volume.probeRayRotation);
    const int4 header = SWVLevelHeader(level);
    const float size = asfloat(header.w);
    const float3 Vl = D / size;
    const float3 aD = abs(D);
    const uint a = (aD.x >= aD.y && aD.x >= aD.z) ? 0u : (aD.y >= aD.z ? 1u : 2u);
    const uint au = (a + 1u) % 3u, av = (a + 2u) % 3u;
    const float mu = D[au] / D[a], mv = D[av] / D[a];
    const bool forward = D[a] > 0.f;
    const uint base = SWV_HEADER_BYTES + level * SWV_LEVEL_BYTES;
    // The finer level's window in this level's voxels (left out: its own sweep covers it)
    int3 innerLo = int3(1 << 20, 1 << 20, 1 << 20), innerHi = int3(-(1 << 20), 0, 0);
    if (level > volumeIndex)
    {
        const int4 h1 = SWVLevelHeader(level - 1u);
        const float s1 = asfloat(h1.w);
        const float3 lo = float3(h1.xyz) * (s1 / size) - float3(header.xyz);
        innerLo = int3(ceil(lo));
        innerHi = int3(floor(lo + 128.f * (s1 / size)));
    }

    const int3 ea = int3(a == 0u, a == 1u, a == 2u), eu = int3(au == 0u, au == 1u, au == 2u), ev = int3(av == 0u, av == 1u, av == 2u);
    const int3 innerLoP = int3(dot(innerLo, ea), dot(innerLo, eu), dot(innerLo, ev)), innerHiP = int3(dot(innerHi, ea), dot(innerHi, eu), dot(innerHi, ev));
    Texture2DArray<float4> ProbeData = GetTex2DArray(resourceIndices.probeDataSRVIndex);

    // The probes' queries, sorted by the st they read at (a count per st, its start, then each in its place)
    for (uint i = tid; i < 130u; i += SWEEP_GROUP) gsCount[i] = 0u;
    if (tid == 0u) gsLast = 0u;
    for (uint i = tid; i < SWEEP_PMAX; i += SWEEP_GROUP) gsFront[i] = 0u;
    for (uint i = tid; i < SWEEP_PMAX / 4u; i += SWEEP_GROUP) gsHit[i] = 0xFFFFFFFFu;
    for (uint i = tid; i < 512u; i += SWEEP_GROUP) gsLines[i] = 0u;
    GroupMemoryBarrierWithGroupSync();
    uint myQuery[SWEEP_PER_THREAD], myBucket[SWEEP_PER_THREAD], mySlot[SWEEP_PER_THREAD];
    [unroll] for (uint j = 0; j < SWEEP_PER_THREAD; j++)
    {
        const uint probe = tid + j * SWEEP_GROUP;
        myBucket[j] = 0xFFFFFFFFu; myQuery[j] = 0u; mySlot[j] = 0u;
        if (probe >= numProbes || (SW_SWEEP_PROFILE & 16)) continue;
        const float3 coords = DDGIGetProbeCoords(int(probe), volume);
        const float3 world = DDGIGetProbeWorldPosition(coords, volume, ProbeData);
        const SweepQuery q = SweepMakeQuery(world, Vl, header, size, a, au, av, mu, mv);
        if (!q.valid) continue;
        myBucket[j] = q.bucket;
        myQuery[j] = probe | (uint(q.uq) << 11) | (uint(q.vq) << 18) | (uint(q.zq) << 25);
        InterlockedAdd(gsCount[q.bucket], 1u, mySlot[j]);
        InterlockedMax(gsLast, q.bucket);
        {
            const uint lineCell = uint((q.vq - SweepShift(mv, q.zq)) & 127) * 128u + uint((q.uq - SweepShift(mu, q.zq)) & 127);
            InterlockedOr(gsLines[lineCell >> 5], 1u << (lineCell & 31u));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    // (the queries' starts and the read cells' ranks: running sums over the group, a wave's then the waves before it)
    {
        const uint c = (tid < 130u) ? gsCount[tid] : 0u;
        const uint l0 = countbits(gsLines[2u * tid]), l1 = countbits(gsLines[2u * tid + 1u]);
        const uint2 pre = SweepGroupExclusiveSum(uint2(c, l0 + l1), tid);
        if (tid < 130u) gsStart[tid] = pre.x;
        gsRank[2u * tid] = pre.y;
        gsRank[2u * tid + 1u] = pre.y + l0;
    }
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint j2 = 0; j2 < SWEEP_PER_THREAD; j2++)
        if (myBucket[j2] != 0xFFFFFFFFu) gsQueries[gsStart[myBucket[j2]] + mySlot[j2]] = myQuery[j2];
    GroupMemoryBarrierWithGroupSync();

    // The walk: the slices against the direction
    uint2 masks[4] = { uint2(0u, 0u), uint2(0u, 0u), uint2(0u, 0u), uint2(0u, 0u) };
    [loop] for (uint st0 = 0; st0 <= 128u; st0 += SW_SWEEP_BATCH)
    {
        // Queries reading at a step of this batch: the front holds the batches ahead; the batch's own slices before
        // their step, the probe's own line tested in them (nearest first)
        const uint stEnd = min(st0 + SW_SWEEP_BATCH, 129u);
        const uint qStart = gsStart[st0], qCount = gsStart[stEnd] - qStart;
        for (uint qi = tid; qi < ((SW_SWEEP_PROFILE & 2) ? 0u : qCount); qi += SWEEP_GROUP)
        {
            const uint qw = gsQueries[qStart + qi];
            uint bucket = st0;
            [unroll] for (uint b = 1; b < SW_SWEEP_BATCH; b++) if (st0 + b < stEnd && qStart + qi >= gsStart[st0 + b]) bucket = st0 + b;
            const uint probe = qw & 2047u;
            const int uq = int((qw >> 11) & 127u), vq = int((qw >> 18) & 127u), zq = int(qw >> 25);
            const int cu = uq - SweepShift(mu, zq), cv = vq - SweepShift(mv, zq);
            uint zw = 255u;
            for (uint s2 = bucket; s2 > st0 && zw == 255u; s2--)
            {
                const int z2 = forward ? 127 - int(s2 - 1u) : int(s2 - 1u);
                const int u2 = cu + SweepShift(mu, z2), v2 = cv + SweepShift(mv, z2);
                if (u2 < 0 || u2 > 127 || v2 < 0 || v2 > 127) continue;
                if (z2 >= innerLoP.x && z2 < innerHiP.x && u2 >= innerLoP.y && u2 < innerHiP.y && v2 >= innerLoP.z && v2 < innerHiP.z) continue;
                const uint3 svx = uint3(ea * z2 + eu * u2 + ev * v2 + header.xyz) & 127u;
                const uint2 m = SWV_LOAD2(base + ((svx.x >> 2) + SWV_B * ((svx.y >> 2) + SWV_B * (svx.z >> 2))) * 8u);
                const uint bit = (svx.x & 3u) + 4u * (svx.y & 3u) + 16u * (svx.z & 3u);
                if (((((bit < 32u) ? m.x : m.y) >> (bit & 31u)) & 1u) != 0u) zw = uint(z2);
            }
            if (zw == 255u)
            {
                const uint cell = uint(cv & 127) * 128u + uint(cu & 127);
                const uint written = gsFront[SweepSlot(cell)];
                if (written == 0u) continue;
                zw = forward ? 127u - (written - 1u) : (written - 1u);
                // (the line that wrote it: this one only if this one is in the window at that slice)
                const int u = cu + SweepShift(mu, int(zw)), v = cv + SweepShift(mv, int(zw));
                if (u < 0 || u > 127 || v < 0 || v > 127) continue;
            }
            uint previous;
            InterlockedXor(gsHit[probe >> 2], (0xFFu ^ zw) << ((probe & 3u) * 8u), previous);
        }
        if (gsLast < st0 + SW_SWEEP_BATCH) break;
        GroupMemoryBarrierWithGroupSync();
        // The batch's slices' voxels into the front (the step each wrote at: the front keeps the latest)
        [loop] for (uint st = st0; st < min(st0 + SW_SWEEP_BATCH, 128u); st++)
        {
        const int z = forward ? 127 - int(st) : int(st);
#if !SW_SWEEP_LISTS
        if (!(SW_SWEEP_PROFILE & 4) && (st == 0u || (z & 3) == (forward ? 3 : 0)))
        {
            [unroll] for (uint k = 0; k < 4u; k++)
            {
                const int3 wb = ea * (z >> 2) + eu * int(tid & 31u) + ev * int((tid >> 5) + 8u * k);
                const uint3 sb = uint3(wb + (header.xyz >> 2)) & (SWV_B - 1u);
                masks[k] = SWV_LOAD2(base + (sb.x + SWV_B * (sb.y + SWV_B * sb.z)) * 8u);
            }
        }
#endif
        const int su = SweepShift(mu, z), sv = SweepShift(mv, z);
        const bool zInner = z >= innerLoP.x && z < innerHiP.x;
        const float zf = float(z);
        const int su1 = (SweepShift(mu, z) != int(floor(mu * (zf - 0.5f) + 0.5f))) ? int(floor(mu * (zf - 0.5f) + 0.5f)) : int(floor(mu * (zf + 0.5f) + 0.5f));
        const int sv1 = (SweepShift(mv, z) != int(floor(mv * (zf - 0.5f) + 0.5f))) ? int(floor(mv * (zf - 0.5f) + 0.5f)) : int(floor(mv * (zf + 0.5f) + 0.5f));
#if !SW_SWEEP_LISTS
        // (each brick's voxels in this slice: its mask's bits there, visited one set bit at a time)
        const uint lz = uint(z & 3);
        uint2 sliceBits;
        if (a == 0u) sliceBits = uint2(0x11111111u, 0x11111111u) << lz;
        else if (a == 1u) sliceBits = uint2(0x000F000Fu, 0x000F000Fu) << (4u * lz);
        else sliceBits = (lz < 2u) ? uint2(0xFFFFu << (16u * lz), 0u) : uint2(0u, 0xFFFFu << (16u * (lz - 2u)));
        [unroll] for (uint k2 = 0; k2 < 4u; k2++)
        {
            uint2 bits = (SW_SWEEP_PROFILE & 1) ? uint2(0u, 0u) : masks[k2] & sliceBits;
            const int bu4 = int(tid & 31u) * 4, bv4 = int((tid >> 5) + 8u * k2) * 4;
            [loop] while ((bits.x | bits.y) != 0u)
            {
                uint bit;
                if (bits.x != 0u) { bit = firstbitlow(bits.x); bits.x &= bits.x - 1u; }
                else { bit = 32u + firstbitlow(bits.y); bits.y &= bits.y - 1u; }
                // (no component picked by a variable: the axes as unit vectors, so nothing goes to local memory)
                const int3 l = int3(bit & 3u, (bit >> 2) & 3u, bit >> 4);
                const int vu = bu4 + dot(l, eu), vv = bv4 + dot(l, ev);
                if (zInner && vu >= innerLoP.y && vu < innerHiP.y && vv >= innerLoP.z && vv < innerHiP.z) continue;
                const uint cell = uint((vv - sv) & 127) * 128u + uint((vu - su) & 127);
                if (((gsLines[cell >> 5] >> (cell & 31u)) & 1u) == 0u) continue;
                uint previous;
                InterlockedMax(gsFront[SweepSlot(cell)], st + 1u, previous);
            }
        }
#else
        // (this slice's voxels from the level's list for the axis, spread evenly over the group's threads)
        {
            const uint zs = uint(z + dot(header.xyz, ea)) & 127u;
            const uint lbase = SWV_LIST_BASE + level * SWV_LIST_LEVEL_BYTES;
            const uint cnt = (SW_SWEEP_PROFILE & 1) ? 0u : min(SWV_LOAD(lbase + (a * 128u + zs) * 4u), SWV_LIST_MAX);
            const uint start = SWV_LOAD(lbase + 1536u + (a * 128u + zs) * 4u);
            const int hu = dot(header.xyz, eu), hv = dot(header.xyz, ev);
            for (uint i = tid; i < cnt; i += SWEEP_GROUP)
            {
                const uint e = SWV_LOAD(lbase + 8192u + (a * SWV_LIST_MAX + min(start + i, SWV_LIST_MAX - 1u)) * 4u);
                const int vu = (int(e & 127u) - hu) & 127, vv = (int(e >> 7) - hv) & 127;
                if (zInner && vu >= innerLoP.y && vu < innerHiP.y && vv >= innerLoP.z && vv < innerHiP.z) continue;
                // (SW_SWEEP_THICK: the lines through the voxel anywhere in its slice, not only at its middle: the shift
                // at the slice's two faces, so a line stepping diagonally past it is still stopped)
                [unroll] for (uint c = 0; c < (SW_SWEEP_THICK ? 4u : 1u); c++)
                {
                    const int ou = (c & 1u) ? su1 : su, ov = (c & 2u) ? sv1 : sv;
                    if (c != 0u && (((c & 1u) != 0u && ou == su) || ((c & 2u) != 0u && ov == sv))) continue;
                    const uint cell = uint((vv - ov) & 127) * 128u + uint((vu - ou) & 127);
                    if (((gsLines[cell >> 5] >> (cell & 31u)) & 1u) == 0u) continue;
                    uint previous;
                    InterlockedMax(gsFront[SweepSlot(cell)], st + 1u, previous);
                }
            }
        }
#endif
        }
        GroupMemoryBarrierWithGroupSync();
    }
    GroupMemoryBarrierWithGroupSync();

    // Each probe's hit: its distance along the true ray to the voxel, the key out
    const uint outBase = (volumeIndex * 256u + rayIndex) * SWEEP_PMAX * 4u;
    [unroll] for (uint j3 = 0; j3 < SWEEP_PER_THREAD; j3++)
    {
        const uint probe = tid + j3 * SWEEP_GROUP;
        if (probe >= numProbes || (SW_SWEEP_PROFILE & 16)) continue;
        const uint zh = (gsHit[probe >> 2] >> ((probe & 3u) * 8u)) & 255u;
        if (zh == 255u || (SW_SWEEP_PROFILE & 8)) continue;
        const float3 coords = DDGIGetProbeCoords(int(probe), volume);
        const float3 world = DDGIGetProbeWorldPosition(coords, volume, ProbeData);
        const SweepQuery q = SweepMakeQuery(world, Vl, header, size, a, au, av, mu, mv);
        int3 v;
        v[a] = int(zh);
        v[au] = q.uq + SweepShift(mu, int(zh)) - SweepShift(mu, q.zq);
        v[av] = q.vq + SweepShift(mv, int(zh)) - SweepShift(mv, q.zq);
        const float t = SWVSweepVoxelDistance(q.P, Vl, v, a);
        const uint tq = min(uint(max(t, 0.f) / volume.probeMaxRayDistance * 255.f), 255u);
        const uint3 sv = uint3(v + header.xyz) & (SWV_N - 1u);
        const uint key = (tq << 24) | ((level - volumeIndex) << 21) | (sv.x + SWV_N * (sv.y + SWV_N * sv.z));
        uint previous;
        SWSweepRW.InterlockedMin(outBase + probe * 4u, key, previous);
    }
}

// The results cleared for this frame's sweeps (a uint4 a thread)
void ProbeSweepClear()
{
    SWSweepRW.Store4(DispatchRaysIndex().x * 16u, uint4(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu));
}

// ---[ Cascade 0 test (RTXGI_SW_C0_TEST): screen-placed probes, shared directions, line sweep vs march ]---
// A test of the sweep where its queries outnumber the voxels (radiance cascades' cascade 0, as Split Radiance Cascades
// places it): a probe per 4 x 4 pixel tile at the GBuffer's surface (1.5 voxels out along its normal), C0_DIRS
// directions shared by every probe this frame. Each probe's ray, in its own level (the finest whose window holds it)
// and the 2 coarser, to 128 of its level's voxels: C0Sweep by sweep (a group per direction, level and kind: probes of
// this level, or of finer levels, which leave out the finer level's window), C0March by SWVTrace; C0Compare counts
// how often they agree. All in the root UAV's buffer (C0_* offsets).
#define C0_DIRS          16u
#define C0_TILE          4u
#define C0_PMAX          129600u                                 // (1920 x 1080 / 16)
#define C0_SEGS          (C0_DIRS * 6u * 2u)                     // (direction, level, kind)
#define C0_COUNT_OFF     0u
#define C0_START_OFF     (C0_COUNT_OFF + C0_SEGS * 130u * 4u)
#define C0_CURSOR_OFF    (C0_START_OFF + C0_SEGS * 130u * 4u)
#define C0_STATS_OFF     (C0_CURSOR_OFF + C0_SEGS * 130u * 4u)
#define C0_PROBE_OFF     (C0_STATS_OFF + 256u)
#define C0_SWEEP_OFF     (C0_PROBE_OFF + C0_PMAX * 16u)
#define C0_MARCH_OFF     (C0_SWEEP_OFF + C0_PMAX * C0_DIRS * 4u)
#define C0_LIST_OFF      (C0_MARCH_OFF + C0_PMAX * C0_DIRS * 4u)
#define C0_LIST_MAX      (C0_PMAX * C0_DIRS * 3u)
#define C0_TRUTH_OFF     (C0_LIST_OFF + C0_LIST_MAX * 8u)   // (per ray the triangles' hit, C0Truth)
#define C0_BYTES         (C0_TRUTH_OFF + C0_PMAX * C0_DIRS * 4u)
#define C0_TQ_MAX        16777215u
#ifndef C0_TRUTH
#define C0_TRUTH 0
#endif

float3 C0Direction(uint d)
{
    // (a Fibonacci sphere, turned by the first volume's ray rotation this frame)
    const float y = 1.f - (float(d) + 0.5f) * (2.f / float(C0_DIRS));
    const float r = sqrt(saturate(1.f - y * y));
    const float phi = float(d) * 2.39996323f;
    StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes = GetDDGIVolumeConstants(GetDDGIVolumeConstantsIndex());
    const DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(DDGIVolumes[0]);
    return normalize(RTXGIQuaternionRotate(float3(r * cos(phi), y, r * sin(phi)), volume.probeRayRotation));
}

struct C0Axes { uint a, au, av; float mu, mv; bool forward; float3 D; };
C0Axes C0GetAxes(uint d)
{
    C0Axes x;
    x.D = C0Direction(d);
    const float3 aD = abs(x.D);
    x.a = (aD.x >= aD.y && aD.x >= aD.z) ? 0u : (aD.y >= aD.z ? 1u : 2u);
    x.au = (x.a + 1u) % 3u; x.av = (x.a + 2u) % 3u;
    x.mu = x.D[x.au] / x.D[x.a]; x.mv = x.D[x.av] / x.D[x.a];
    x.forward = x.D[x.a] > 0.f;
    return x;
}

uint C0Seg(uint d, uint level, uint kind) { return (d * 6u + level) * 2u + kind; }

// The tile's probe: its position and its level (0xFFFFFFFF: none)
float4 C0MakeProbe(uint p)
{
    RWTexture2D<float4> GBufferB = GetRWTex2D(GBUFFERB_INDEX);
    RWTexture2D<float4> GBufferC = GetRWTex2D(GBUFFERC_INDEX);
    uint w, h;
    GBufferB.GetDimensions(w, h);
    const uint tw = w / C0_TILE, th = h / C0_TILE;
    if (p >= min(tw * th, C0_PMAX)) return float4(0.f, 0.f, 0.f, asfloat(0xFFFFFFFFu));
    const uint2 px = uint2(p % tw, p / tw) * C0_TILE + C0_TILE / 2u;
    const float4 wp = GBufferB.Load(px);
    if (wp.w < 0.f) return float4(0.f, 0.f, 0.f, asfloat(0xFFFFFFFFu));
    const float3 n = GBufferC.Load(px).xyz;
    const uint numLevels = min(SWV_LOAD(128u), SWV_MAX_LEVELS);
    for (uint level = 0; level < min(numLevels, 6u); level++)
    {
        const int4 header = SWVLevelHeader(level);
        const float size = asfloat(header.w);
        const float3 pos = wp.xyz + n * (1.5f * size);
        const float3 v = pos / size - float3(header.xyz);
        if (all(v >= 2.f) && all(v < 126.f)) return float4(pos, asfloat(level));
    }
    return float4(0.f, 0.f, 0.f, asfloat(0xFFFFFFFFu));
}

void C0Clear()
{
    const uint i = DispatchRaysIndex().x;
    const uint at = i * 4u;
    if (at < C0_PROBE_OFF) SWSweepRW.Store(at, 0u);
    else if (at >= C0_SWEEP_OFF && at < C0_LIST_OFF) SWSweepRW.Store(at, 0xFFFFFFFFu);
}

groupshared uint gsC0Hist[6u * 2u * 130u];  // a direction's (level, kind, bucket) counts in this group, then their global starts

// Each probe's queries (a direction at a time): counted in the group first, so a bucket costs the group one global
// atomic (neighbouring tiles' probes mostly share buckets); the scatter then places each in its bucket's range
void C0Queries(bool scatter)
{
    const uint p = DispatchRaysIndex().x;
    const uint tid = p % SWEEP_GROUP;
    float4 probe = float4(0.f, 0.f, 0.f, asfloat(0xFFFFFFFFu));
    if (p < C0_PMAX)
    {
        if (!scatter) { probe = C0MakeProbe(p); SWSweepRW.Store4(C0_PROBE_OFF + p * 16u, asuint(probe)); }
        else probe = asfloat(SWSweepRW.Load4(C0_PROBE_OFF + p * 16u));
    }
    const uint base = asuint(probe.w);
    const uint numLevels = min(min(SWV_LOAD(128u), SWV_MAX_LEVELS), 6u);
    for (uint d = 0; d < C0_DIRS; d++)
    {
        for (uint i = tid; i < 6u * 2u * 130u; i += SWEEP_GROUP) gsC0Hist[i] = 0u;
        GroupMemoryBarrierWithGroupSync();
        const C0Axes x = C0GetAxes(d);
        uint bins[3], slots[3], words[3];
        [unroll] for (uint k = 0; k < 3u; k++)
        {
            bins[k] = 0xFFFFFFFFu; slots[k] = 0u; words[k] = 0u;
            const uint level = base + k;
            if (base == 0xFFFFFFFFu || level >= numLevels) continue;
            const int4 header = SWVLevelHeader(level);
            const float size = asfloat(header.w);
            const SweepQuery q = SweepMakeQuery(probe.xyz, x.D / size, header, size, x.a, x.au, x.av, x.mu, x.mv);
            if (!q.valid) continue;
            bins[k] = (level * 2u + (k == 0u ? 0u : 1u)) * 130u + q.bucket;
            words[k] = uint(q.uq) | (uint(q.vq) << 7) | (uint(q.zq) << 14);
            InterlockedAdd(gsC0Hist[bins[k]], 1u, slots[k]);
        }
        GroupMemoryBarrierWithGroupSync();
        for (uint i = tid; i < 6u * 2u * 130u; i += SWEEP_GROUP)
        {
            const uint n = gsC0Hist[i];
            if (n == 0u) continue;
            uint at;
            SWSweepRW.InterlockedAdd((scatter ? C0_CURSOR_OFF : C0_COUNT_OFF) + (d * 6u * 2u * 130u + i) * 4u, n, at);
            gsC0Hist[i] = at;
        }
        GroupMemoryBarrierWithGroupSync();
        if (scatter)
            [unroll] for (uint k2 = 0; k2 < 3u; k2++)
            {
                if (bins[k2] == 0xFFFFFFFFu) continue;
                const uint slot = gsC0Hist[bins[k2]] + slots[k2];
                if (slot < C0_LIST_MAX) SWSweepRW.Store2(C0_LIST_OFF + slot * 8u, uint2(p, words[k2]));
            }
        GroupMemoryBarrierWithGroupSync();
    }
}
void C0Count() { C0Queries(false); }
void C0Scatter() { C0Queries(true); }

// The segments' starts in the list (one group: a thread per segment's 130 counts, then the group's running sum)
void C0Prefix()
{
    const uint tid = DispatchRaysIndex().x;
    uint total = 0u;
    if (tid < C0_SEGS) for (uint b = 0; b < 130u; b++) total += SWSweepRW.Load(C0_COUNT_OFF + (tid * 130u + b) * 4u);
    uint sum = SweepGroupExclusiveSum(uint2(total, 0u), tid).x;
    if (tid >= C0_SEGS) return;
    for (uint b = 0; b < 130u; b++)
    {
        SWSweepRW.Store(C0_START_OFF + (tid * 130u + b) * 4u, sum);
        SWSweepRW.Store(C0_CURSOR_OFF + (tid * 130u + b) * 4u, sum);
        sum += SWSweepRW.Load(C0_COUNT_OFF + (tid * 130u + b) * 4u);
    }
}

groupshared uint gsC0Front[4096];  // per front cell a byte: the step that last wrote it (0xFF none)

uint C0Key(uint levelOff, float t, float tmax) { return (levelOff << 24) | min(uint(t / tmax * float(C0_TQ_MAX)), C0_TQ_MAX); }

#ifndef C0_GROUP
#define C0_GROUP 1024u
#endif
void C0Sweep()
{
    const uint tid = DispatchRaysIndex().x % C0_GROUP;
    const uint seg = DispatchRaysIndex().x / C0_GROUP;
    const uint kind = seg & 1u, level = (seg >> 1) % 6u, d = seg / 12u;
    const uint numLevels = min(SWV_LOAD(128u), SWV_MAX_LEVELS);
    if (level >= numLevels || (kind == 1u && level == 0u)) return;
    const C0Axes x = C0GetAxes(d);
    const uint a = x.a, au = x.au, av = x.av;
    const float mu = x.mu, mv = x.mv;
    const bool forward = x.forward;
    const int4 header = SWVLevelHeader(level);
    const float size = asfloat(header.w);
    const float3 Vl = x.D / size;
    const int3 ea = int3(a == 0u, a == 1u, a == 2u), eu = int3(au == 0u, au == 1u, au == 2u), ev = int3(av == 0u, av == 1u, av == 2u);
    int3 innerLo = int3(1 << 20, 1 << 20, 1 << 20), innerHi = int3(-(1 << 20), 0, 0);
    if (kind == 1u)
    {
        const int4 h1 = SWVLevelHeader(level - 1u);
        const float s1 = asfloat(h1.w);
        const float3 lo = float3(h1.xyz) * (s1 / size) - float3(header.xyz);
        innerLo = int3(ceil(lo));
        innerHi = int3(floor(lo + 128.f * (s1 / size)));
    }
    const int3 innerLoP = int3(dot(innerLo, ea), dot(innerLo, eu), dot(innerLo, ev)), innerHiP = int3(dot(innerHi, ea), dot(innerHi, eu), dot(innerHi, ev));
    for (uint i = tid; i < 4096u; i += C0_GROUP) gsC0Front[i] = 0xFFFFFFFFu;
    GroupMemoryBarrierWithGroupSync();
    const uint lbase = SWV_LIST_BASE + level * SWV_LIST_LEVEL_BYTES;
    const int hu = dot(header.xyz, eu), hv = dot(header.xyz, ev);
    [loop] for (uint st = 0; st <= 128u; st++)
    {
        // Queries reading at this step: the front holds the slices ahead
        const uint qStart = SWSweepRW.Load(C0_START_OFF + (seg * 130u + st) * 4u), qCount = SWSweepRW.Load(C0_COUNT_OFF + (seg * 130u + st) * 4u);
        for (uint qi = tid; qi < qCount; qi += C0_GROUP)
        {
            const uint2 qw = SWSweepRW.Load2(C0_LIST_OFF + min(qStart + qi, C0_LIST_MAX - 1u) * 8u);
            const int uq = int(qw.y & 127u), vq = int((qw.y >> 7) & 127u), zq = int(qw.y >> 14);
            const int cu = uq - SweepShift(mu, zq), cv = vq - SweepShift(mv, zq);
            const uint cell = uint(cv & 127) * 128u + uint(cu & 127);
            const uint stw = (gsC0Front[cell >> 2] >> ((cell & 3u) * 8u)) & 255u;
            if (stw == 255u) continue;
            const int zw = forward ? 127 - int(stw) : int(stw);
            const int u = cu + SweepShift(mu, zw), v = cv + SweepShift(mv, zw);
            if (u < 0 || u > 127 || v < 0 || v > 127) continue;
            const float4 probe = asfloat(SWSweepRW.Load4(C0_PROBE_OFF + qw.x * 16u));
            const uint base = asuint(probe.w);
            const float3 P = probe.xyz / size - float3(header.xyz);
            const float t = SWVSweepVoxelDistance(P, Vl, ea * zw + eu * u + ev * v, a);
            const float tmax = 128.f * asfloat(SWVLevelHeader(base).w);
            if (t > tmax) continue;
            uint previous;
            SWSweepRW.InterlockedMin(C0_SWEEP_OFF + (qw.x * C0_DIRS + d) * 4u, C0Key(level - base, max(t, 0.f), tmax), previous);
        }
        if (st == 128u) break;
        GroupMemoryBarrierWithGroupSync();
        // This slice's voxels into the front
        const int z = forward ? 127 - int(st) : int(st);
        const int su = SweepShift(mu, z), sv = SweepShift(mv, z);
        const bool zInner = z >= innerLoP.x && z < innerHiP.x;
        const uint zs = uint(z + dot(header.xyz, ea)) & 127u;
        const uint cnt = min(SWV_LOAD(lbase + (a * 128u + zs) * 4u), SWV_LIST_MAX);
        const uint start = SWV_LOAD(lbase + 1536u + (a * 128u + zs) * 4u);
        for (uint i2 = tid; i2 < cnt; i2 += C0_GROUP)
        {
            const uint e = SWV_LOAD(lbase + 8192u + (a * SWV_LIST_MAX + min(start + i2, SWV_LIST_MAX - 1u)) * 4u);
            const int vu = (int(e & 127u) - hu) & 127, vv = (int(e >> 7) - hv) & 127;
            if (zInner && vu >= innerLoP.y && vu < innerHiP.y && vv >= innerLoP.z && vv < innerHiP.z) continue;
            const uint cell = uint((vv - sv) & 127) * 128u + uint((vu - su) & 127);
            const uint shift = (cell & 3u) * 8u;
            const uint old = (gsC0Front[cell >> 2] >> shift) & 255u;
            uint previous;
            InterlockedXor(gsC0Front[cell >> 2], (old ^ st) << shift, previous);
        }
        GroupMemoryBarrierWithGroupSync();
    }
}

void C0March()
{
    const uint i = DispatchRaysIndex().x;
    if (i >= C0_PMAX * C0_DIRS) return;
    const uint p = i / C0_DIRS, d = i % C0_DIRS;
    const float4 probe = asfloat(SWSweepRW.Load4(C0_PROBE_OFF + p * 16u));
    const uint base = asuint(probe.w);
    if (base == 0xFFFFFFFFu) return;
    const float tmax = 128.f * asfloat(SWVLevelHeader(base).w);
    const SWVHit h = SWVTrace(probe.xyz, C0Direction(d), 0.f, tmax, base);
    if (h.found) SWSweepRW.Store(C0_MARCH_OFF + i * 4u, C0Key(h.level - base, h.t, tmax));
}

// The same rays against the scene's triangles (cluster LOD's cells: RTXGI_SW_VOXEL_HYBRID keeps them in the top level),
// the reference the sweep and the march are both scored against
void C0Truth()
{
    const uint i = DispatchRaysIndex().x;
    if (i >= C0_PMAX * C0_DIRS) return;
    const uint p = i / C0_DIRS, d = i % C0_DIRS;
    const float4 probe = asfloat(SWSweepRW.Load4(C0_PROBE_OFF + p * 16u));
    const uint base = asuint(probe.w);
    if (base == 0xFFFFFFFFu) return;
    const float tmax = 128.f * asfloat(SWVLevelHeader(base).w);
    g_SWKSkipCells = false;
    const SWKHit h = SWKTrace(probe.xyz, C0Direction(d), 0.f, tmax, false);
    SWSweepRW.Store(C0_TRUTH_OFF + i * 4u, h.found ? C0Key(0u, h.t, tmax) : 0xFFFFFFFFu);
}

// Agreement, per ray (stats words): [0] rays, [1] both missed, [2] both hit within 2 of the hit level's voxels, [3] sweep
// only, [4] march only, [5] sweep nearer, [6] sweep farther. Against the triangles (C0_TEST bit 4): [8] rays the
// triangles hit, [9] / [10] sweep's / march's distance off them (quarter voxels of the ray's level, at most 64 voxels),
// [11] / [12] of the rays apart ([5], [6]) the sweep's / the march's the nearer the triangles, [13] / [14] a hit where the
// triangles have none (sweep / march), [15] / [16] none where they have one, [17] / [18] within a voxel of them
float C0KeyT(uint key, float tmax) { return float(key & C0_TQ_MAX) / float(C0_TQ_MAX) * tmax; }

void C0Compare()
{
    const uint i = DispatchRaysIndex().x;
    if (i >= C0_PMAX * C0_DIRS) return;
    const float4 probe = asfloat(SWSweepRW.Load4(C0_PROBE_OFF + (i / C0_DIRS) * 16u));
    const uint base = asuint(probe.w);
    if (base == 0xFFFFFFFFu) return;
    const uint s = SWSweepRW.Load(C0_SWEEP_OFF + i * 4u), m = SWSweepRW.Load(C0_MARCH_OFF + i * 4u);
    const float size = asfloat(SWVLevelHeader(base).w), tmax = 128.f * size;
    const float ts = C0KeyT(s, tmax), tm = C0KeyT(m, tmax);
    uint bin;
    if (s == 0xFFFFFFFFu && m == 0xFFFFFFFFu) bin = 1u;
    else if (m == 0xFFFFFFFFu) bin = 3u;
    else if (s == 0xFFFFFFFFu) bin = 4u;
    else
    {
        const float tol = 2.f * size * float(1u << max(s >> 24, m >> 24));
        bin = (abs(ts - tm) <= tol) ? 2u : (ts < tm ? 5u : 6u);
    }
    uint previous;
    SWSweepRW.InterlockedAdd(C0_STATS_OFF, 1u, previous);
    SWSweepRW.InterlockedAdd(C0_STATS_OFF + bin * 4u, 1u, previous);
#if C0_TRUTH
    const uint r = SWSweepRW.Load(C0_TRUTH_OFF + i * 4u);
    if (r == 0xFFFFFFFFu)
    {
        if (s != 0xFFFFFFFFu) SWSweepRW.InterlockedAdd(C0_STATS_OFF + 13u * 4u, 1u, previous);
        if (m != 0xFFFFFFFFu) SWSweepRW.InterlockedAdd(C0_STATS_OFF + 14u * 4u, 1u, previous);
        return;
    }
    const float tr = C0KeyT(r, tmax);
    SWSweepRW.InterlockedAdd(C0_STATS_OFF + 8u * 4u, 1u, previous);
    if (s == 0xFFFFFFFFu) SWSweepRW.InterlockedAdd(C0_STATS_OFF + 15u * 4u, 1u, previous);
    if (m == 0xFFFFFFFFu) SWSweepRW.InterlockedAdd(C0_STATS_OFF + 16u * 4u, 1u, previous);
    // (a miss scored as the ray's end)
    const float es = abs((s == 0xFFFFFFFFu ? tmax : ts) - tr), em = abs((m == 0xFFFFFFFFu ? tmax : tm) - tr);
    SWSweepRW.InterlockedAdd(C0_STATS_OFF + 9u * 4u, uint(min(es / size, 64.f) * 4.f), previous);
    SWSweepRW.InterlockedAdd(C0_STATS_OFF + 10u * 4u, uint(min(em / size, 64.f) * 4.f), previous);
    if (es <= size) SWSweepRW.InterlockedAdd(C0_STATS_OFF + 17u * 4u, 1u, previous);
    if (em <= size) SWSweepRW.InterlockedAdd(C0_STATS_OFF + 18u * 4u, 1u, previous);
    if (bin == 5u || bin == 6u) SWSweepRW.InterlockedAdd(C0_STATS_OFF + (es < em ? 11u : 12u) * 4u, 1u, previous);
#endif
}
#include "SplitRC.hlsl"
#endif

#if defined(SW_HAS_LINES) && RTXGI_DDGI_LATTICE_RAYS
// ---[ Line tracing (RTXGI_SW_LINES; lattice rays) ]---
// A thread a line of probes along one of the lattice's directions d (list mode 3, SoftwareRayGen.hlsl): every probe on
// the line has rays along +d and -d, and each of them is a piece of the one line. Per side, a march from the first probe
// still without its ray: every probe on the line before the hit takes the hit (its own distance), lit once; the next
// march from the first probe past the hit. A miss, when the rays reach across the scene (probeMaxRayDistance 1000 or
// more): every later probe misses too (their rays pieces of this one); else only the marching probe. The probes on the
// line in the grid's coordinates of the launch (as the trace: before scrolling), the grid's spacing even.

#define SW_LINE_MAX 128

// One probe's ray: stored as the trace stores it, and for the change driven blend compared with what it held
void LineStore(RWTexture2DArray<float4> RayData, uint3 coords, DDGIVolumeDescGPU volume, uint kind, float3 radiance, float hitT,
    bool check, uint scheduleUAV, uint3 scheduleTexel)
{
    float4 old = float4(0.f, 0.f, 0.f, 0.f);
    if (check || g_BlendPrevUAV != 0xFFFFFFFFu) old = float4(DDGILoadProbeRayRadiance(RayData, coords, volume), DDGILoadProbeRayDistance(RayData, coords, volume));
    BlendPrevStore(coords, old.rgb, old.w);
    if (kind == 0u) DDGIStoreProbeRayMiss(RayData, coords, volume, radiance);
    else if (kind == 1u) DDGIStoreProbeRayBackfaceHit(RayData, coords, volume, hitT);
    else if (kind == 2u) DDGIStoreProbeRayFrontfaceHit(RayData, coords, volume, saturate(radiance), hitT);
    else DDGIStoreProbeRayFrontfaceHit(RayData, coords, volume, hitT);
#if RPF_CHANGE
    if (check)
    {
        const float3 nowRadiance = DDGILoadProbeRayRadiance(RayData, coords, volume);
        const float nowDistance = DDGILoadProbeRayDistance(RayData, coords, volume);
        const float tolerance = 0.05f * min(volume.probeSpacing.x, min(volume.probeSpacing.y, volume.probeSpacing.z));
        const bool changed = RTXGIMaxComponent(abs(nowRadiance - old.rgb)) > RPF_CHANGE_THRESHOLD
            || abs(min(abs(nowDistance), 1e4f) - min(abs(old.w), 1e4f)) > tolerance || (sign(nowDistance) != sign(old.w));
        if (changed)
        {
            RWTexture2DArray<float4> ProbeSchedule = GetRWTex2DArray(scheduleUAV);
            float4 texel = ProbeSchedule[scheduleTexel];
            texel.x = asfloat(uint(RTXGI_DDGI_PROBE_SCHEDULE_TRACE));
            ProbeSchedule[scheduleTexel] = texel;
        }
    }
#endif
}

void ProbeLineGen()
{
    const uint volumeIndex = GetDDGIVolumeIndex();
#if defined(SW_VOXELS) && SW_VOXELS && SW_VOXEL_OWN_LEVEL
    g_SWVoxelFirstLevel = volumeIndex;
#endif
    StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes = GetDDGIVolumeConstants(GetDDGIVolumeConstantsIndex());
    StructuredBuffer<DDGIVolumeResourceIndices> DDGIVolumeBindless = GetDDGIVolumeResourceIndices(GetDDGIVolumeResourceIndicesIndex());
    const DDGIVolumeResourceIndices resourceIndices = DDGIVolumeBindless[volumeIndex];
    const DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(DDGIVolumes[volumeIndex]);
    Texture2DArray<float4> ProbeData = GetTex2DArray(resourceIndices.probeDataSRVIndex);
    RWTexture2DArray<float4> RayData = GetRWTex2DArray(resourceIndices.rayDataUAVIndex);
    const bool scheduled = resourceIndices.probeScheduleUAVIndex != 0xFFFFFFFF;
    g_BlendPrevUAV = BlendPrevUAV(resourceIndices, scheduled);  // (lines: the lattice's fixed rays)
    RaytracingAccelerationStructure SceneTLAS = GetAccelerationStructure(SCENE_TLAS_INDEX);
    StructuredBuffer<Light> Lights = GetLights();

    const uint lineIndex = DispatchRaysIndex().x & 127u;
    const int probesPerPlane = DDGIGetProbesPerPlane(volume.probeCounts);
    const int3 start = int3(DDGIGetProbeCoords(int(DispatchRaysIndex().z) * probesPerPlane + int(DispatchRaysIndex().y), volume));
    const int3 d = c_DDGILatticeLine256[lineIndex];
    const int3 counts = volume.probeCounts;
    int n = 0;
    for (int3 c = start; all(c >= 0) && all(c < counts) && n < SW_LINE_MAX; c += d) n++;
    const float stepLength = length(float3(d)) * volume.probeSpacing.x;
    const bool fixedRays = volume.probeRelocationEnabled || volume.probeClassificationEnabled;
    const bool farRays = volume.probeMaxRayDistance >= 1000.f;
    const float lightRandom = ProbeTraceRandom(DispatchRaysIndex().xyz, volumeIndex);

    [loop] for (uint side = 0u; side < 2u; side++)
    {
        // (+d: the probes in line order, a ray passing the later ones; -d: backwards)
        const int rayIndex = int(lineIndex) + (side == 0u ? 0 : 128);
        const float3 direction = DDGIGetProbeRayDirection(rayIndex, volume);
        const bool fixedRay = fixedRays && rayIndex < RTXGI_DDGI_NUM_FIXED_RAYS;
        int i = 0;
        [loop] while (i < n)
        {
            const int3 ci = start + d * (side == 0u ? i : (n - 1 - i));
            const int probeIndexI = DDGIGetScrollingProbeIndex(float3(ci), volume);
            RayDesc ray;
            ray.Origin = DDGIGetProbeWorldPosition(float3(ci), volume, ProbeData);
            ray.Direction = direction;
            ray.TMin = 0.f;
            ray.TMax = volume.probeMaxRayDistance;
            PackedPayload packedPayload = (PackedPayload)0;
            if (volume.probeClassificationEnabled) packedPayload.packed0.x = DDGILoadProbeState(probeIndexI, ProbeData, volume);
            TraceRay(SceneTLAS, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0xFF, 0, 0, 0, ray, packedPayload);

            const bool miss = packedPayload.hitT < 0.f;
            Payload payload = (Payload)0;
            uint kind = 0u;
            float3 radiance = 0.f;
            if (!miss)
            {
                payload = UnpackPayload(packedPayload);
                if (payload.hitKind == HIT_KIND_TRIANGLE_BACK_FACE) kind = 1u;
                else if (fixedRay) kind = 3u;
                else
                {
                    kind = 2u;
                    // (lit once, for every probe that shares the hit)
                    const float3 diffuse = ProbeDirectLighting(payload, SceneTLAS, Lights, lightRandom);
                    float3 irradiance = ProbeTraceIrradiance(payload.worldPosition, payload.normal, direction, volumeIndex, 0, DDGIVolumes, DDGIVolumeBindless);
                #if defined(SW_VOXELS) && SW_VOXELS && (SW_VOXEL_OCC & 1)
                    if (g_SWVoxelHitSize > 0.f) irradiance *= 1.f - SW_VOXEL_OCC_STRENGTH * float(g_SWVoxelOcc >> 26) / 63.f;
                #endif
                    radiance = diffuse + (min(payload.albedo, float3(0.9f, 0.9f, 0.9f)) / PI) * irradiance + payload.emissive;
                }
            }

            // The probes that take this march's result: i, and while a probe lies before the hit (or, on a far miss, all)
            int j = i;
            [loop] while (j < n)
            {
                const float offset = float(j - i) * stepLength;
                if (j > i && !(miss ? farRays : offset < payload.hitT - 1e-3f)) break;
                const int3 cj = start + d * (side == 0u ? j : (n - 1 - j));
                const int probeIndexJ = DDGIGetScrollingProbeIndex(float3(cj), volume);
                const float stateJ = DDGILoadProbeState(probeIndexJ, ProbeData, volume);
                if (!(stateJ == RTXGI_DDGI_PROBE_STATE_INACTIVE && !fixedRay))
                {
                    uint mode = RTXGI_DDGI_PROBE_SCHEDULE_TRACE;
                    uint3 scheduleTexel = DDGIGetProbeTexelCoords(probeIndexJ, volume);
                    if (scheduled) mode = asuint(GetRWTex2DArray(resourceIndices.probeScheduleUAVIndex)[scheduleTexel].x);
                    const uint3 coords = DDGIGetRayDataTexelCoords(rayIndex, probeIndexJ, volume);
                    float3 r = radiance;
                    if (miss)
                    {
                        r = saturate(GetGlobalConst(app, skyRadiance));
                        if (!fixedRay) r = ProbeTraceMissRadiance(DDGIGetProbeWorldPosition(float3(cj), volume, ProbeData), direction, ray.TMax, volumeIndex, DDGIVolumes, DDGIVolumeBindless);
                    }
                    LineStore(RayData, coords, volume, kind, r, miss ? 0.f : payload.hitT - offset,
                        scheduled && mode == RTXGI_DDGI_PROBE_SCHEDULE_TRACE_ONLY, resourceIndices.probeScheduleUAVIndex, scheduleTexel);
                }
                j++;
            }
            i = j;
        }
    }
}
#endif

#if defined(SW_HAS_LINES) && RTXGI_DDGI_LATTICE_RAYS
// ---[ Segment tracing (RTXGI_SW_SEGMENTS; lattice rays, rays per frame) ]---
// A probe's lattice ray d passes the next probe on its line (the probe + d) after |d| spacings: the ray is the probe's
// segment to there, then that probe's ray. Pass 1: a thread a probe ray, its segment only (marched to the next probe,
// or in full past the grid's last), the result in the ray hit cache (unused with rays per frame): radiance and distance,
// -1e30 a miss, -2e30 clear to the next probe, under 0 a backface. A hit is lit once, for every probe whose ray reaches
// it. Pass 2: a thread a probe ray, the first segment ahead along the line that ended, its distance plus the steps,
// stored as the trace stores (and, for the change driven blend, compared).

struct SegmentLaunch
{
    DDGIVolumeDescGPU volume;
    DDGIVolumeResourceIndices resourceIndices;
    uint volumeIndex;
    int rayIndex;
    int3 coords;      // the probe, in the launch's grid (before scrolling)
    int3 d;
    float stepLength;
};

SegmentLaunch SegmentSetup()
{
    SegmentLaunch s;
    s.volumeIndex = GetDDGIVolumeIndex();
    StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes = GetDDGIVolumeConstants(GetDDGIVolumeConstantsIndex());
    StructuredBuffer<DDGIVolumeResourceIndices> DDGIVolumeBindless = GetDDGIVolumeResourceIndices(GetDDGIVolumeResourceIndicesIndex());
    s.resourceIndices = DDGIVolumeBindless[s.volumeIndex];
    s.volume = UnpackDDGIVolumeDescGPU(DDGIVolumes[s.volumeIndex]);
    s.rayIndex = int(DispatchRaysIndex().x);
    const int probesPerPlane = DDGIGetProbesPerPlane(s.volume.probeCounts);
    s.coords = int3(DDGIGetProbeCoords(int(DispatchRaysIndex().z) * probesPerPlane + int(DispatchRaysIndex().y), s.volume));
    s.d = DDGIGetLatticeRayStep(s.rayIndex);
    s.stepLength = length(float3(s.d)) * s.volume.probeSpacing.x;
    return s;
}

bool SegmentInside(int3 c, DDGIVolumeDescGPU volume) { return all(c >= 0) && all(c < volume.probeCounts); }

void ProbeSegmentTrace()
{
    const SegmentLaunch s = SegmentSetup();
#if defined(SW_VOXELS) && SW_VOXELS && SW_VOXEL_OWN_LEVEL
    g_SWVoxelFirstLevel = s.volumeIndex;
#endif
    StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes = GetDDGIVolumeConstants(GetDDGIVolumeConstantsIndex());
    StructuredBuffer<DDGIVolumeResourceIndices> DDGIVolumeBindless = GetDDGIVolumeResourceIndices(GetDDGIVolumeResourceIndicesIndex());
    Texture2DArray<float4> ProbeData = GetTex2DArray(s.resourceIndices.probeDataSRVIndex);
    RWTexture2DArray<float4> Hit0 = GetRWTex2DArray(s.resourceIndices.rayHitCacheUAVIndex);
    const int probeIndex = DDGIGetScrollingProbeIndex(float3(s.coords), s.volume);
    const uint3 coords = DDGIGetRayDataTexelCoords(s.rayIndex, probeIndex, s.volume);
    const bool next = SegmentInside(s.coords + s.d, s.volume) && s.stepLength < s.volume.probeMaxRayDistance;

    RayDesc ray;
    ray.Origin = DDGIGetProbeWorldPosition(float3(s.coords), s.volume, ProbeData);
    ray.Direction = DDGIGetProbeRayDirection(s.rayIndex, s.volume);
    ray.TMin = 0.f;
    ray.TMax = next ? s.stepLength : s.volume.probeMaxRayDistance;
    PackedPayload packedPayload = (PackedPayload)0;
    if (s.volume.probeClassificationEnabled) packedPayload.packed0.x = DDGILoadProbeState(probeIndex, ProbeData, s.volume);
    RaytracingAccelerationStructure SceneTLAS = GetAccelerationStructure(SCENE_TLAS_INDEX);
    TraceRay(SceneTLAS, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0xFF, 0, 0, 0, ray, packedPayload);

    if (packedPayload.hitT < 0.f) { Hit0[coords] = float4(0.f, 0.f, 0.f, next ? -2e30f : -1e30f); return; }
    Payload payload = UnpackPayload(packedPayload);
    if (payload.hitKind == HIT_KIND_TRIANGLE_BACK_FACE) { Hit0[coords] = float4(0.f, 0.f, 0.f, -max(payload.hitT, 1e-6f)); return; }
    float3 radiance = 0.f;
    if (!((s.volume.probeRelocationEnabled || s.volume.probeClassificationEnabled) && s.rayIndex < RTXGI_DDGI_NUM_FIXED_RAYS))
    {
        StructuredBuffer<Light> Lights = GetLights();
        const float3 diffuse = ProbeDirectLighting(payload, SceneTLAS, Lights, ProbeTraceRandom(DispatchRaysIndex().xyz, s.volumeIndex));
        float3 irradiance = ProbeTraceIrradiance(payload.worldPosition, payload.normal, ray.Direction, s.volumeIndex, 0, DDGIVolumes, DDGIVolumeBindless);
    #if defined(SW_VOXELS) && SW_VOXELS && (SW_VOXEL_OCC & 1)
        if (g_SWVoxelHitSize > 0.f) irradiance *= 1.f - SW_VOXEL_OCC_STRENGTH * float(g_SWVoxelOcc >> 26) / 63.f;
    #endif
        radiance = diffuse + (min(payload.albedo, float3(0.9f, 0.9f, 0.9f)) / PI) * irradiance + payload.emissive;
    }
    Hit0[coords] = float4(radiance, payload.hitT);
}

void ProbeSegmentResolve()
{
    const SegmentLaunch s = SegmentSetup();
    StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes = GetDDGIVolumeConstants(GetDDGIVolumeConstantsIndex());
    StructuredBuffer<DDGIVolumeResourceIndices> DDGIVolumeBindless = GetDDGIVolumeResourceIndices(GetDDGIVolumeResourceIndicesIndex());
    Texture2DArray<float4> ProbeData = GetTex2DArray(s.resourceIndices.probeDataSRVIndex);
    RWTexture2DArray<float4> Hit0 = GetRWTex2DArray(s.resourceIndices.rayHitCacheUAVIndex);
    RWTexture2DArray<float4> RayData = GetRWTex2DArray(s.resourceIndices.rayDataUAVIndex);
    const int probeIndex = DDGIGetScrollingProbeIndex(float3(s.coords), s.volume);
    const bool fixedRay = (s.volume.probeRelocationEnabled || s.volume.probeClassificationEnabled) && s.rayIndex < RTXGI_DDGI_NUM_FIXED_RAYS;
    if (!fixedRay && DDGILoadProbeState(probeIndex, ProbeData, s.volume) == RTXGI_DDGI_PROBE_STATE_INACTIVE) return;

    // The first segment ahead that ended (a hit, or the ray's end)
    float offset = 0.f;
    int3 c = s.coords;
    float4 v = float4(0.f, 0.f, 0.f, -1e30f);
    [loop] for (int k = 0; k < 64; k++)
    {
        v = Hit0[DDGIGetRayDataTexelCoords(s.rayIndex, DDGIGetScrollingProbeIndex(float3(c), s.volume), s.volume)];
        if (v.w != -2e30f) break;
        offset += s.stepLength;
        c += s.d;
        if (offset >= s.volume.probeMaxRayDistance || !SegmentInside(c, s.volume)) { v.w = -1e30f; break; }
    }
    uint kind;
    float hitT = 0.f;
    if (v.w <= -1e29f) kind = 0u;
    else if (v.w < 0.f) { kind = 1u; hitT = -v.w + offset; }
    else { kind = fixedRay ? 3u : 2u; hitT = v.w + offset; }
    if (kind != 0u && hitT > s.volume.probeMaxRayDistance) kind = 0u;
    float3 radiance = v.rgb;
    const float3 direction = DDGIGetProbeRayDirection(s.rayIndex, s.volume);
    if (kind == 0u)
    {
        radiance = saturate(GetGlobalConst(app, skyRadiance));
        if (!fixedRay) radiance = ProbeTraceMissRadiance(DDGIGetProbeWorldPosition(float3(s.coords), s.volume, ProbeData), direction, s.volume.probeMaxRayDistance, s.volumeIndex, DDGIVolumes, DDGIVolumeBindless);
    }
    const bool scheduled = s.resourceIndices.probeScheduleUAVIndex != 0xFFFFFFFF;
    g_BlendPrevUAV = BlendPrevUAV(s.resourceIndices, scheduled);  // (segments: the lattice's fixed rays)
    const uint3 scheduleTexel = DDGIGetProbeTexelCoords(probeIndex, s.volume);
    uint mode = RTXGI_DDGI_PROBE_SCHEDULE_TRACE;
    if (scheduled) mode = asuint(GetRWTex2DArray(s.resourceIndices.probeScheduleUAVIndex)[scheduleTexel].x);
    LineStore(RayData, DDGIGetRayDataTexelCoords(s.rayIndex, probeIndex, s.volume), s.volume, kind, radiance, hitT,
        scheduled && mode == RTXGI_DDGI_PROBE_SCHEDULE_TRACE_ONLY, s.resourceIndices.probeScheduleUAVIndex, scheduleTexel);
}
#endif

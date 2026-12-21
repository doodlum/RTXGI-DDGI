/*
* Copyright (c) 2019-2023, NVIDIA CORPORATION.  All rights reserved.
*
* NVIDIA CORPORATION and its licensors retain all intellectual property
* and proprietary rights in and to this software, related documentation
* and any modifications thereto.  Any use, reproduction, disclosure or
* distribution of this software and related documentation without an express
* license agreement from NVIDIA CORPORATION is strictly prohibited.
*/

#ifndef RTXGI_DDGI_PROBE_RAY_COMMON_HLSL
#define RTXGI_DDGI_PROBE_RAY_COMMON_HLSL

#include "Common.hlsl"

//------------------------------------------------------------------------
// Probe Ray Data Texture Write Helpers
//------------------------------------------------------------------------

void DDGIStoreProbeRayMiss(RWTexture2DArray<float4> RayData, uint3 coords, DDGIVolumeDescGPU volume, float3 radiance)
{
    if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x4)
    {
        RayData[coords] = float4(radiance, 1e27f);
    }
    else if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x2)
    {
        RayData[coords] = float4(asfloat(RTXGIFloat3ToUint(radiance)), 1e27f, 0.f, 0.f);
    }
}

void DDGIStoreProbeRayFrontfaceHit(RWTexture2DArray<float4> RayData, uint3 coords, DDGIVolumeDescGPU volume, float3 radiance, float hitT)
{
    if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x4)
    {
        // Store color components and hit distance as 32-bit float values.
        RayData[coords] = float4(radiance, hitT);
    }
    else if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x2)
    {
        // Use R32G32_FLOAT format (don't use R32G32_UINT since hit distance needs to be negative sometimes).
        // Pack color as R10G10B10 in R32 and store hit distance in G32.
        static const float c_threshold = 1.f / 255.f;
        if (RTXGIMaxComponent(radiance.rgb) <= c_threshold) radiance.rgb = float3(0.f, 0.f, 0.f);
        RayData[coords] = float4(asfloat(RTXGIFloat3ToUint(radiance.rgb)), hitT, 0.f, 0.f);
    }
}

void DDGIStoreProbeRayFrontfaceHit(RWTexture2DArray<float4> RayData, uint3 coords, DDGIVolumeDescGPU volume, float hitT)
{
    if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x4)
    {
    #if defined(RTXGI_DDGI_SM50) && RTXGI_DDGI_SM50
        // Shader Model 5.0 cannot write part of a texel (it would have to read a multi-channel typed UAV): the
        // radiance of a ray stored this way is not used, so the whole texel is written
        RayData[coords] = float4(0.f, 0.f, 0.f, hitT);
    #else
        RayData[coords].w = hitT;
    #endif
    }
    else if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x2)
    {
    #if defined(RTXGI_DDGI_SM50) && RTXGI_DDGI_SM50
        // Shader Model 5.0 cannot write part of a texel (it would have to read a multi-channel typed UAV): the
        // radiance of a ray stored this way is not used, so the whole texel is written
        RayData[coords] = float4(0.f, hitT, 0.f, 0.f);
    #else
        RayData[coords].g = hitT;
    #endif
    }
}

void DDGIStoreProbeRayBackfaceHit(RWTexture2DArray<float4> RayData, uint3 coords, DDGIVolumeDescGPU volume, float hitT)
{
    // Make the hit distance negative to mark a backface hit for blending, probe relocation, and probe classification.
    // Shorten the hit distance on a backface hit by 80% to decrease the influence of the probe during irradiance sampling.
    if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x4)
    {
    #if defined(RTXGI_DDGI_SM50) && RTXGI_DDGI_SM50
        // Shader Model 5.0 cannot write part of a texel (it would have to read a multi-channel typed UAV): the
        // radiance of a ray stored this way is not used, so the whole texel is written
        RayData[coords] = float4(0.f, 0.f, 0.f, -hitT * 0.2f);
    #else
        RayData[coords].w = -hitT * 0.2f;
    #endif
    }
    else if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x2)
    {
    #if defined(RTXGI_DDGI_SM50) && RTXGI_DDGI_SM50
        // Shader Model 5.0 cannot write part of a texel (it would have to read a multi-channel typed UAV): the
        // radiance of a ray stored this way is not used, so the whole texel is written
        RayData[coords] = float4(0.f, -hitT * 0.2f, 0.f, 0.f);
    #else
        RayData[coords].g = -hitT * 0.2f;
    #endif
    }
}

//------------------------------------------------------------------------
// Probe Ray Data Texture Read Helpers
//------------------------------------------------------------------------

#if !RTXGI_DDGI_SM50_FIXED // (a load from a typed UAV of a format Direct3D 11.0 cannot load: not compiled where it must not be used)
float3 DDGILoadProbeRayRadiance(RWTexture2DArray<float4> RayData, uint3 coords, DDGIVolumeDescGPU volume)
{
    if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x4)
    {
        return RayData[coords].rgb;
    }
    else if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x2)
    {
        return RTXGIUintToFloat3(asuint(RayData[coords].r));
    }
    return float3(0.f, 0.f, 0.f);
}
#endif

float3 DDGILoadProbeRayRadiance(Texture2DArray<float4> RayData, uint3 coords, DDGIVolumeDescGPU volume)
{
    if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x4)
    {
        return RayData[coords].rgb;
    }
    else if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x2)
    {
        return RTXGIUintToFloat3(asuint(RayData[coords].r));
    }
    return float3(0.f, 0.f, 0.f);
}

#if !RTXGI_DDGI_SM50_FIXED // (a load from a typed UAV of a format Direct3D 11.0 cannot load: not compiled where it must not be used)
float DDGILoadProbeRayDistance(RWTexture2DArray<float4> RayData, uint3 coords, DDGIVolumeDescGPU volume)
{
    if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x4)
    {
        return RayData[coords].a;
    }
    else if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x2)
    {
        return RayData[coords].g;
    }
    return 0.f;
}
#endif

float DDGILoadProbeRayDistance(Texture2DArray<float4> RayData, uint3 coords, DDGIVolumeDescGPU volume)
{
    if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x4)
    {
        return RayData[coords].a;
    }
    else if (volume.probeRayDataFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x2)
    {
        return RayData[coords].g;
    }
    return 0.f;
}

//------------------------------------------------------------------------
// Probe Ray Direction
//------------------------------------------------------------------------

//------------------------------------------------------------------------
// Per-probe scheduling (DDGIVolumeResourceIndices::probeScheduleUAVIndex)
//------------------------------------------------------------------------

#define RTXGI_DDGI_PROBE_SCHEDULE_SKIP   0  // not updated this frame: blending, relocation and classification leave it
#define RTXGI_DDGI_PROBE_SCHEDULE_TRACE  1  // its rays traced (a full update, its hits cached)
#define RTXGI_DDGI_PROBE_SCHEDULE_RELIGHT 2 // its cached hits lit again (lighting only), its rays as when they were traced
#define RTXGI_DDGI_PROBE_SCHEDULE_NEW    3  // traced: it came in with a scroll, or has no hits cached yet
#define RTXGI_DDGI_PROBE_SCHEDULE_TRACE_ONLY 4 // traced (rays per frame: its slice), not blended this frame

uint DDGIScheduleHash(uint x)
{
    x ^= x >> 16; x *= 0x7feb352dU;
    x ^= x >> 15; x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

/**
 * A probe's own random ray rotation (a unit quaternion, uniform: Shoemake), from its index and generation: its rays
 * keep their directions from its trace to its next, so a lighting only update lights the hits they found.
 */
float4 DDGIGetScheduledRayRotation(uint probeIndex, uint generation)
{
    uint h0 = DDGIScheduleHash(probeIndex * 0x9E3779B9U ^ DDGIScheduleHash(generation + 0x632BE5ABU));
    uint h1 = DDGIScheduleHash(h0 ^ 0x85EBCA6BU);
    uint h2 = DDGIScheduleHash(h1 ^ 0xC2B2AE35U);
    float u1 = float(h0 >> 8) / 16777216.f;
    float u2 = float(h1 >> 8) / 16777216.f * 6.28318530718f;
    float u3 = float(h2 >> 8) / 16777216.f * 6.28318530718f;
    float a = sqrt(1.f - u1), b = sqrt(u1);
    return float4(a * sin(u2), a * cos(u2), b * sin(u3), b * cos(u3));
}

/**
 * Rays per frame (generation ~0): a probe's rays keep their directions, a slice traced a frame. Each probe its own
 * rotation, fixed (RTXGI_DDGI_FIXED_RAY_ROTATION, default 1): with one set of directions for every probe (0, the
 * identity) the sampling's error is the same in all of them and adds up, the image darker, not averaged away.
 */
#ifndef RTXGI_DDGI_FIXED_RAY_ROTATION
#define RTXGI_DDGI_FIXED_RAY_ROTATION 1
#endif
float4 DDGIGetFixedRayRotation(uint probeIndex)
{
#if RTXGI_DDGI_FIXED_RAY_ROTATION
    return DDGIGetScheduledRayRotation(probeIndex, 0x5BD1E995u);
#else
    return float4(0.f, 0.f, 0.f, 1.f);
#endif
}

/**
 * Rays per frame, a slice of a probe's rays traced a frame (the schedule texel's z, bit 31: the stride in bits 9-17,
 * this frame's slice 18-26; w, its bits above the first: the frame's cycle, frame / stride): each ray turned again at
 * each of its traces (RTXGI_DDGI_CYCLE_RAY_ROTATION, default 1), its rotation from the probe, its slice and the cycle
 * of its last trace (previous 1: the one before), so its directions vary over time as the original's, and the blend
 * finds the direction of its value now and of the one it replaced. Fixed (per probe) where the rays are not sliced.
 */
#ifndef RTXGI_DDGI_CYCLE_RAY_ROTATION
#define RTXGI_DDGI_CYCLE_RAY_ROTATION 1
#endif
float4 DDGIGetCycleRayRotation(uint probeIndex, uint rayIndex, float4 scheduleTexel, uint previous)
{
#if RTXGI_DDGI_CYCLE_RAY_ROTATION
    const uint rays = asuint(scheduleTexel.z);
    const uint stride = (rays >> 9) & 511u;
    if ((rays >> 31) == 0u || ((rays >> 27) & 1u) != 0u || stride == 0u) return DDGIGetFixedRayRotation(probeIndex);
    const uint current = (rays >> 18) & 511u;
    const uint cycle = uint(scheduleTexel.w) >> 1;
    const uint gen = ((rayIndex % stride) <= current ? cycle : cycle - 1u) - previous;
    return DDGIGetScheduledRayRotation(probeIndex * 512u + (rayIndex % stride), gen ^ 0x5BD1E995u);
#else
    return DDGIGetFixedRayRotation(probeIndex);
#endif
}

/**
 * Computes a spherically distributed, normalized ray direction for the given ray index in a set of ray samples.
 * Applies the given random probe ray rotation to "non-fixed" ray direction samples.
 */
#ifndef RTXGI_DDGI_LATTICE_RAYS
#define RTXGI_DDGI_LATTICE_RAYS 0
#endif
#if RTXGI_DDGI_LATTICE_RAYS
// (lattice rays: the probe grid's own directions, fixed, not rotated: DDGILatticeRays.hlsl; 256 rays a probe, the grid's
// spacing the same on every axis)
#include "DDGILatticeRays.hlsl"
int3 DDGIGetLatticeRayStep(int rayIndex)
{
    const int3 d = c_DDGILatticeLine256[rayIndex & 127];
    return rayIndex < 128 ? d : -d;
}
#endif

// A ray's weight in the blend: its share of the sphere (lattice rays), else 1
float DDGIGetProbeRayWeight(int rayIndex)
{
#if RTXGI_DDGI_LATTICE_RAYS
    return c_DDGILatticeWeight256[rayIndex & 255];
#else
    return 1.f;
#endif
}

float3 DDGIGetProbeRayDirection(int rayIndex, DDGIVolumeDescGPU volume, float4 rotation)
{
#if RTXGI_DDGI_LATTICE_RAYS
    return normalize(float3(DDGIGetLatticeRayStep(rayIndex)));
#endif
    bool isFixedRay = false;
    int sampleIndex = rayIndex;
    int numRays = volume.probeNumRays;

    if (volume.probeRelocationEnabled || volume.probeClassificationEnabled)
    {
        isFixedRay = (rayIndex < RTXGI_DDGI_NUM_FIXED_RAYS);
        sampleIndex = isFixedRay ? rayIndex : (rayIndex - RTXGI_DDGI_NUM_FIXED_RAYS);
        numRays = isFixedRay ? RTXGI_DDGI_NUM_FIXED_RAYS : (numRays - RTXGI_DDGI_NUM_FIXED_RAYS);
    }

    float3 direction = RTXGISphericalFibonacci(sampleIndex, numRays);
    if (isFixedRay) return normalize(direction);
    return normalize(RTXGIQuaternionRotate(direction, RTXGIQuaternionConjugate(rotation)));
}

/**
 * Computes a spherically distributed, normalized ray direction for the given ray index in a set of ray samples.
 * Applies the volume's random probe ray rotation transformation to "non-fixed" ray direction samples.
 */
float3 DDGIGetProbeRayDirection(int rayIndex, DDGIVolumeDescGPU volume)
{
#if RTXGI_DDGI_LATTICE_RAYS
    return normalize(float3(DDGIGetLatticeRayStep(rayIndex)));
#endif
    bool isFixedRay = false;
    int sampleIndex = rayIndex;
    int numRays = volume.probeNumRays;

    if (volume.probeRelocationEnabled || volume.probeClassificationEnabled)
    {
        isFixedRay = (rayIndex < RTXGI_DDGI_NUM_FIXED_RAYS);
        sampleIndex = isFixedRay ? rayIndex : (rayIndex - RTXGI_DDGI_NUM_FIXED_RAYS);
        numRays = isFixedRay ? RTXGI_DDGI_NUM_FIXED_RAYS : (numRays - RTXGI_DDGI_NUM_FIXED_RAYS);
    }

    // Get a ray direction on the sphere
    float3 direction = RTXGISphericalFibonacci(sampleIndex, numRays);

    // Don't rotate fixed rays so relocation/classification are temporally stable
    if (isFixedRay) return normalize(direction);

    // Apply a random rotation and normalize the direction
    return normalize(RTXGIQuaternionRotate(direction, RTXGIQuaternionConjugate(volume.probeRayRotation)));
}


#endif // RTXGI_DDGI_PROBE_RAY_COMMON_HLSL

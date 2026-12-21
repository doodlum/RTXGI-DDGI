/*
* Copyright (c) 2019-2023, NVIDIA CORPORATION.  All rights reserved.
*
* NVIDIA CORPORATION and its licensors retain all intellectual property
* and proprietary rights in and to this software, related documentation
* and any modifications thereto.  Any use, reproduction, disclosure or
* distribution of this software and related documentation without an express
* license agreement from NVIDIA CORPORATION is strictly prohibited.
*/

// -------- CONFIGURATION DEFINES -----------------------------------------------------------------

// RTXGI_DDGI_NUM_VOLUMES must be passed in as a define at shader compilation time.
// This define specifies the number of DDGIVolumes in the scene.
// Ex: RTXGI_DDGI_NUM_VOLUMES 6
#ifndef RTXGI_DDGI_NUM_VOLUMES
    #error Required define RTXGI_DDGI_NUM_VOLUMES is not defined for IndirectCS.hlsl!
#endif

// THGP_DIM_X must be passed in as a define at shader compilation time.
// This define specifies the number of threads in the thread group in the X dimension.
// Ex: THGP_DIM_X 8
#ifndef THGP_DIM_X
    #error Required define THGP_DIM_X is not defined for IndirectCS.hlsl!
#endif

// THGP_DIM_Y must be passed in as a define at shader compilation time.
// This define specifies the number of threads in the thread group in the X dimension.
// Ex: THGP_DIM_Y 4
#ifndef THGP_DIM_Y
    #error Required define THGP_DIM_Y is not defined for IndirectCS.hlsl!
#endif

// -------------------------------------------------------------------------------------------

#include "include/Common.hlsl"
#include "include/Descriptors.hlsl"

#include "../../../rtxgi-sdk/shaders/ddgi/include/DDGIRootConstants.hlsl"
#include "../../../rtxgi-sdk/shaders/ddgi/Irradiance.hlsl"

// ---[ Compute Shader ]---

#ifndef GATHER_SPARSE
#define GATHER_SPARSE 0
#endif
#ifndef GATHER_TEST
#define GATHER_TEST 0 // (timing only: 1 no fallback gathers, 2 no gathers at all)
#endif

// The cascades' irradiance at a surface point (finest first, each taking what its weight allows of what finer ones left)
float3 GatherIrradiance(float3 worldPos, float3 normal)
{
#if GATHER_TEST == 2
    return 0.1f;
#endif
    float3 irradiance = 0.f;
    float cascadeRemaining = 1.f;
    StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes = GetDDGIVolumeConstants(GetDDGIVolumeConstantsIndex());
    StructuredBuffer<DDGIVolumeResourceIndices> DDGIVolumeBindless = GetDDGIVolumeResourceIndices(GetDDGIVolumeResourceIndicesIndex());
    const float3 cameraDirection = normalize(worldPos - GetCamera().position);
    for (int volumeIndex = 0; volumeIndex < RTXGI_DDGI_NUM_VOLUMES; volumeIndex++)
    {
        DDGIVolumeResourceIndices resourceIndices = DDGIVolumeBindless[volumeIndex];
        DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(DDGIVolumes[volumeIndex]);
        const float blendWeight = DDGIGetVolumeBlendWeight(worldPos, volume);
        if (blendWeight <= 0.f) continue;
        const float3 surfaceBias = DDGIGetSurfaceBias(normal, cameraDirection, volume);
        DDGIVolumeResources resources;
        resources.probeIrradiance = GetTex2DArray(resourceIndices.probeIrradianceSRVIndex);
        resources.probeDistance = GetTex2DArray(resourceIndices.probeDistanceSRVIndex);
        resources.probeData = GetTex2DArray(resourceIndices.probeDataSRVIndex);
        resources.bilinearSampler = GetBilinearWrapSampler();
    #if DDGI_CASCADES
        irradiance += cascadeRemaining * blendWeight * DDGIGetVolumeIrradiance(worldPos, surfaceBias, normal, volume, resources);
        cascadeRemaining *= (1.f - blendWeight);
        if (cascadeRemaining <= 0.f) break;
    #else
        irradiance += DDGIGetVolumeIrradiance(worldPos, surfaceBias, normal, volume, resources);
        irradiance *= blendWeight;
    #endif
    }
    return irradiance;
}

#ifndef GATHER_BLOCK
#define GATHER_BLOCK 0
#endif
#ifndef GATHER_BLOCK_SIZE
#define GATHER_BLOCK_SIZE 4 // (pixels: a block's side, 2, 4 or 8; the UI's Upscale Block)
#endif
#ifndef GATHER_BLOCK_TENT
#define GATHER_BLOCK_TENT (1.5f * GATHER_BLOCK_SIZE) // (pixels: a block's weight falls to 0 this far from where it was lit)
#endif
#define GATHER_RING (16 / GATHER_BLOCK_SIZE + 2) // (a 16 x 16 pixel group's blocks and the ring around them, a side)

#if GATHER_BLOCK
// RTXGI_GATHER_BLOCK: the indirect light gathered once per 4 x 4 pixel block, then upscaled (after the min / max depth
// block upscale of screen space radiance cascades): two passes.
// 1: a thread a block: the block lit at its nearest or its farthest surface pixel, alternately (a checkerboard of blocks,
//    so that next to an edge both sides have a lit block close by). The irradiance and which pixel (alpha: 1 + its
//    index in the block, 0: no surface) kept in rows below the image (the output is that much taller: DDGI_D3D12.cpp).
// 2: a thread a pixel: the 3 x 3 blocks around it, each weighted by a tent on the distance to its lit pixel, how near
//    that pixel's surface is to this one's plane (exp(-plane / (0.01 depth + 0.001))) and how alike their normals are
//    (cos^8); a pixel none of them matches (an edge) gathers its own.
#if GATHER_BLOCK == 2
// (the group's 4 x 4 blocks and the ring around them: each block's lit irradiance (alpha 0: none), its lit pixel's
// place, position and normal, loaded once)
groupshared float4 gsBlockIrr[GATHER_RING * GATHER_RING];
groupshared float3 gsBlockPos[GATHER_RING * GATHER_RING];
groupshared uint gsBlockPx[GATHER_RING * GATHER_RING];      // the lit pixel: x | y << 16
groupshared float3 gsBlockNrm[GATHER_RING * GATHER_RING];
[numthreads(16, 16, 1)]
#else
// (pass 1: 256 threads, 8 x 8 blocks: the pixels shared out, each block's nearest or farthest pixel found with
// atomics on (depth's bits, the low 6 the pixel's index in its block); then a thread a block gathers)
// (2 x 2: a thread a block, its 4 pixels in a loop: cheaper there)
groupshared uint gsBlockKey[64];
#if GATHER_BLOCK_SIZE == 2
[numthreads(8, 8, 1)]
#else
[numthreads(16, 16, 1)]
#endif
#endif
void CS(uint3 DispatchThreadID : SV_DispatchThreadID, uint3 GroupID : SV_GroupID, uint GroupIndex : SV_GroupIndex, uint3 GroupThreadID : SV_GroupThreadID)
{
    RWTexture2D<float4> GBufferA = GetRWTex2D(GBUFFERA_INDEX);
    RWTexture2D<float4> GBufferB = GetRWTex2D(GBUFFERB_INDEX);
    RWTexture2D<float4> GBufferC = GetRWTex2D(GBUFFERC_INDEX);
    RWTexture2D<float4> DDGIOutput = GetRWTex2D(DDGI_OUTPUT_INDEX);
    uint2 size;
    GBufferA.GetDimensions(size.x, size.y);
    const float3 cameraPosition = GetCamera().position;
#if GATHER_BLOCK == 1
#if GATHER_BLOCK_SIZE == 2
    const uint2 block = DispatchThreadID.xy;
    const uint2 base = block * 2u;
    if (any(base >= size)) return;
    const bool nearest = ((block.x + block.y) & 1u) == 0u;
    int best = -1;
    float bestDepth = nearest ? 1e30f : -1.f;
    [unroll] for (uint i = 0u; i < 4u; i++)
    {
        const uint2 q = base + uint2(i & 1u, i >> 1);
        if (any(q >= size) || GBufferA.Load(q).a <= 0.f) continue;
        const float depth = length(GBufferB.Load(q).xyz - cameraPosition);
        if (nearest ? depth < bestDepth : depth > bestDepth) { bestDepth = depth; best = int(i); }
    }
    float4 result = float4(0.f, 0.f, 0.f, 0.f);
    if (best >= 0)
    {
        const uint2 q = base + uint2(uint(best) & 1u, uint(best) >> 1);
        result = float4(GatherIrradiance(GBufferB.Load(q).xyz, GBufferC.Load(q).xyz), 1.f + float(best));
    }
#else
    const uint S = uint(GATHER_BLOCK_SIZE);
    const uint tile = 8u * S;  // (the group's pixels, a side)
    const uint2 firstBlock = GroupID.xy * 8u;
    if (GroupIndex < 64u)
    {
        const uint2 b = firstBlock + uint2(GroupIndex % 8u, GroupIndex / 8u);
        gsBlockKey[GroupIndex] = (((b.x + b.y) & 1u) == 0u) ? 0xFFFFFFFFu : 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint i = GroupIndex; i < tile * tile; i += 256u)
    {
        const uint2 local = uint2(i % tile, i / tile);
        const uint2 q = GroupID.xy * tile + local;
        if (any(q >= size) || GBufferA.Load(q).a <= 0.f) continue;
        const uint2 lb = local / S;
        const uint2 block = firstBlock + lb;
        const float depth = length(GBufferB.Load(q).xyz - cameraPosition);
        const uint key = (asuint(depth) & ~63u) | ((local.x % S) + (local.y % S) * S);
        if (((block.x + block.y) & 1u) == 0u) InterlockedMin(gsBlockKey[lb.x + lb.y * 8u], key);
        else InterlockedMax(gsBlockKey[lb.x + lb.y * 8u], key);
    }
    GroupMemoryBarrierWithGroupSync();
    if (GroupIndex >= 64u) return;
    const uint2 block = firstBlock + uint2(GroupIndex % 8u, GroupIndex / 8u);
    const uint2 base = block * S;
    if (any(base >= size)) return;
    const uint key = gsBlockKey[GroupIndex];
    const bool nearest = ((block.x + block.y) & 1u) == 0u;
    float4 result = float4(0.f, 0.f, 0.f, 0.f);
    if (nearest ? key != 0xFFFFFFFFu : key != 0u)
    {
        const uint best = key & 63u;
        const uint2 q = base + uint2(best % S, best / S);
        result = float4(GatherIrradiance(GBufferB.Load(q).xyz, GBufferC.Load(q).xyz), 1.f + float(best));
    }
#endif
    DDGIOutput[uint2(block.x, size.y + block.y)] = result;
#else
    const int2 blocks = int2((size + uint(GATHER_BLOCK_SIZE - 1)) / uint(GATHER_BLOCK_SIZE));
    const int2 groupBlock = int2(GroupID.xy) * (16 / GATHER_BLOCK_SIZE) - 1;  // (the ring's first block)
    if (GroupIndex < uint(GATHER_RING * GATHER_RING))
    {
        const int2 b = groupBlock + int2(GroupIndex % uint(GATHER_RING), GroupIndex / uint(GATHER_RING));
        float4 lit = float4(0.f, 0.f, 0.f, 0.f);
        float3 posB = float3(0.f, 0.f, 0.f);
        uint px = 0u;
        float3 nrmB = float3(0.f, 0.f, 0.f);
        if (all(b >= 0) && all(b < blocks))
        {
            lit = DDGIOutput[uint2(b.x, int(size.y) + b.y)];
            if (lit.a > 0.f)
            {
                const uint index = uint(lit.a + 0.5f) - 1u;
                const uint2 r = uint2(b) * uint(GATHER_BLOCK_SIZE) + uint2(index % uint(GATHER_BLOCK_SIZE), index / uint(GATHER_BLOCK_SIZE));
                posB = GBufferB.Load(r).xyz;
                px = r.x | (r.y << 16);
                nrmB = GBufferC.Load(r).xyz;
            }
        }
        gsBlockIrr[GroupIndex] = lit;
        gsBlockPos[GroupIndex] = posB;
        gsBlockPx[GroupIndex] = px;
        gsBlockNrm[GroupIndex] = nrmB;
    }
    GroupMemoryBarrierWithGroupSync();
    const uint2 q = DispatchThreadID.xy;
    if (any(q >= size)) return;
    float4 albedo = GBufferA.Load(q);
    float3 color = 0.f;
    if (albedo.a > 0.f)
    {
        albedo.rgb = SRGBToLinear(albedo.rgb);
        const float3 pos = GBufferB.Load(q).xyz;
        const float3 nrm = GBufferC.Load(q).xyz;
        const float tol = 0.01f * length(pos - cameraPosition) + 0.001f;
        const int2 local = int2(q / uint(GATHER_BLOCK_SIZE)) - groupBlock;  // (this pixel's block in the group's ring)
        float3 sum = 0.f;
        float wsum = 0.f;
        [unroll] for (int k = 0; k < 9; k++)
        {
            const int2 l = local + int2(k % 3 - 1, k / 3 - 1);
            const uint s = uint(l.x + l.y * GATHER_RING);
            const float4 lit = gsBlockIrr[s];
            if (lit.a <= 0.f) continue;
            const uint packed = gsBlockPx[s];
            const float2 d = abs(float2(packed & 65535u, packed >> 16) - float2(q));
            const float tent = saturate(1.f - d.x / GATHER_BLOCK_TENT) * saturate(1.f - d.y / GATHER_BLOCK_TENT);
            const float plane = abs(dot(nrm, gsBlockPos[s] - pos));
            const float cosN = saturate(dot(nrm, gsBlockNrm[s]));
            const float cos2 = cosN * cosN, cos4 = cos2 * cos2;
            const float w = tent * exp(-plane / tol) * cos4 * cos4;
            sum += w * lit.rgb;
            wsum += w;
        }
        const float3 irradiance = (wsum > 0.02f || GATHER_TEST == 1) ? sum / max(wsum, 1e-6f) : GatherIrradiance(pos, nrm);
        color = (albedo.rgb / PI) * irradiance;
    }
    DDGIOutput[q] = float4(color, 1.f);
#endif
}
#elif GATHER_SPARSE
// RTXGI_GATHER_SPARSE: the indirect light gathered at a quarter of the pixels, in three passes over the output.
// 1: the even pixels (both coordinates even) gather, their irradiance stored in place (alpha 1: a surface);
// 2: each 2 x 2 block's other three pixels take the even neighbours' irradiance, weighted by how near their surfaces are
//    to their own (plane, normal) and bilinearly; a pixel none of them matches (an edge) gathers its own;
// 3: the even pixels' irradiance to light (by their albedo).
[numthreads(8, 4, 1)]
void CS(uint3 DispatchThreadID : SV_DispatchThreadID)
{
    RWTexture2D<float4> GBufferA = GetRWTex2D(GBUFFERA_INDEX);
    RWTexture2D<float4> GBufferB = GetRWTex2D(GBUFFERB_INDEX);
    RWTexture2D<float4> GBufferC = GetRWTex2D(GBUFFERC_INDEX);
    RWTexture2D<float4> DDGIOutput = GetRWTex2D(DDGI_OUTPUT_INDEX);
    uint2 size;
    DDGIOutput.GetDimensions(size.x, size.y);
    const uint2 base = DispatchThreadID.xy * 2u;
    if (any(base >= size)) return;
#if GATHER_SPARSE == 1
    const float4 a = GBufferA.Load(base);
    float4 irr = float4(0.f, 0.f, 0.f, 0.f);
    if (a.a > 0.f) irr = float4(GatherIrradiance(GBufferB.Load(base).xyz, GBufferC.Load(base).xyz), 1.f);
    DDGIOutput[base] = irr;
#elif GATHER_SPARSE == 2
    [unroll] for (uint k = 1u; k < 4u; k++)
    {
        const uint2 o = uint2(k & 1u, k >> 1);
        const uint2 q = base + o;
        if (any(q >= size)) continue;
        float3 color = 0.f;
        float4 albedo = GBufferA.Load(q);
        if (albedo.a > 0.f)
        {
            albedo.rgb = SRGBToLinear(albedo.rgb);
            const float3 pos = GBufferB.Load(q).xyz;
            const float3 nrm = GBufferC.Load(q).xyz;
            const float tol = 0.01f * length(pos - GetCamera().position) + 0.005f;
            float3 sum = 0.f;
            float wsum = 0.f;
            // (the even pixels around it: base, and base + 2 along each odd axis)
            [unroll] for (uint m = 0u; m < 4u; m++)
            {
                const uint2 d = uint2(m & 1u, m >> 1);
                if (any(d > o)) continue;
                const uint2 s = base + d * 2u;
                if (any(s >= size)) continue;
                const float4 irr = DDGIOutput[s];
                if (irr.a <= 0.f) continue;
                const float plane = abs(dot(nrm, GBufferB.Load(s).xyz - pos)) / tol;
                const float wn = saturate(dot(nrm, GBufferC.Load(s).xyz));
                const float w = saturate(1.f - plane) * wn * wn * wn * wn;
                sum += w * irr.rgb;
                wsum += w;
            }
            const float3 irradiance = (wsum > 0.05f || GATHER_TEST == 1) ? sum / max(wsum, 1e-6f) : GatherIrradiance(pos, nrm);
            color = (albedo.rgb / PI) * irradiance;
        }
        DDGIOutput[q] = float4(color, 1.f);
    }
#else
    float4 albedo = GBufferA.Load(base);
    float3 color = 0.f;
    if (albedo.a > 0.f) color = (SRGBToLinear(albedo.rgb) / PI) * DDGIOutput[base].rgb;
    DDGIOutput[base] = float4(color, 1.f);
#endif
}
#else
[numthreads(THGP_DIM_X, THGP_DIM_Y, 1)]
void CS(uint3 DispatchThreadID : SV_DispatchThreadID)
{
    RWTexture2D<float4> GBufferA = GetRWTex2D(GBUFFERA_INDEX);
    RWTexture2D<float4> GBufferB = GetRWTex2D(GBUFFERB_INDEX);
    RWTexture2D<float4> GBufferC = GetRWTex2D(GBUFFERC_INDEX);
    RWTexture2D<float4> DDGIOutput = GetRWTex2D(DDGI_OUTPUT_INDEX);
    float3 color = float3(0.f, 0.f, 0.f);
    float4 albedo = GBufferA.Load(DispatchThreadID.xy);
    if (albedo.a > 0.f)
    {
        albedo.rgb = SRGBToLinear(albedo.rgb);
        const float4 worldPosHitT = GBufferB.Load(DispatchThreadID.xy);
        const float3 normal = GBufferC.Load(DispatchThreadID.xy).xyz;
        color = (albedo.rgb / PI) * GatherIrradiance(worldPosHitT.xyz, normal);
    }
    DDGIOutput[DispatchThreadID.xy] = float4(color, 1.f);
}
#endif
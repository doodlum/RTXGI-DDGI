/*
* Copyright (c) 2019-2023, NVIDIA CORPORATION.  All rights reserved.
*
* NVIDIA CORPORATION and its licensors retain all intellectual property
* and proprietary rights in and to this software, related documentation
* and any modifications thereto.  Any use, reproduction, disclosure or
* distribution of this software and related documentation without an express
* license agreement from NVIDIA CORPORATION is strictly prohibited.
*/

// For example usage, see DDGI_[D3D12|VK].cpp::CompileDDGIVolumeShaders() function.

// -------- CONFIG FILE ---------------------------------------------------------------------------

#if RTXGI_DDGI_USE_SHADER_CONFIG_FILE
#include <DDGIShaderConfig.h>
#endif

// -------- DEFINE VALIDATION ---------------------------------------------------------------------

#include "include/validation/ProbeBlendingDefines.hlsl"

// -------- REGISTER DECLARATIONS -----------------------------------------------------------------

#if RTXGI_DDGI_SHADER_REFLECTION || defined(__spirv__)

    // Don't declare registers when using reflection or cross-compiling to SPIRV
    #define VOLUME_CONSTS_REG_DECL 
    #if RTXGI_DDGI_BINDLESS_RESOURCES
        #define VOLUME_RESOURCES_REG_DECL 
        #define RWTEX2DARRAY_REG_DECL 
    #else
        #define RAY_DATA_REG_DECL 
        #define OUTPUT_REG_DECL 
        #define PROBE_DATA_REG_DECL
        #if RTXGI_DDGI_BLEND_RADIANCE
        #define PROBE_VARIABILITY_REG_DECL
        #endif
    #endif

#else

    // Declare registers and spaces when using D3D without reflection
    #define VOLUME_CONSTS_REG_DECL : register(VOLUME_CONSTS_REGISTER, VOLUME_CONSTS_SPACE)
    #if RTXGI_DDGI_BINDLESS_RESOURCES
        #if RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_RESOURCE_ARRAYS
            #define VOLUME_RESOURCES_REG_DECL : register(VOLUME_RESOURCES_REGISTER, VOLUME_RESOURCES_SPACE)
            #define RWTEX2DARRAY_REG_DECL : register(RWTEX2DARRAY_REGISTER, RWTEX2DARRAY_SPACE)
        #endif
    #else
        #define RAY_DATA_REG_DECL : register(RAY_DATA_REGISTER, RAY_DATA_SPACE)
        #define OUTPUT_REG_DECL : register(OUTPUT_REGISTER, OUTPUT_SPACE)
        #define PROBE_DATA_REG_DECL : register(PROBE_DATA_REGISTER, PROBE_DATA_SPACE)
        #if RTXGI_DDGI_BLEND_RADIANCE
        #define PROBE_VARIABILITY_REG_DECL : register(PROBE_VARIABILITY_REGISTER, PROBE_VARIABILITY_SPACE)
        #endif
    #endif // RTXGI_DDGI_BINDLESS_RESOURCES

#endif // RTXGI_DDGI_SHADER_REFLECTION || SPIRV

// -------- ROOT / PUSH CONSTANT DECLARATIONS -----------------------------------------------------

#include "include/ProbeCommon.hlsl"
#include "include/DDGIRootConstants.hlsl"

// -------- RESOURCE DECLARATIONS -----------------------------------------------------------------

#if RTXGI_DDGI_BINDLESS_RESOURCES

    #if RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_RESOURCE_ARRAYS

        // DDGIVolume constants structured buffer
        RTXGI_VK_BINDING(VOLUME_CONSTS_REGISTER, VOLUME_CONSTS_SPACE)
        StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes VOLUME_CONSTS_REG_DECL;

        // DDGIVolume resource indices structured buffer
        RTXGI_VK_BINDING(VOLUME_RESOURCES_REGISTER, VOLUME_RESOURCES_SPACE)
        StructuredBuffer<DDGIVolumeResourceIndices> DDGIVolumeBindless VOLUME_RESOURCES_REG_DECL;

        // DDGIVolume ray data, probe irradiance, probe distance, and probe data
        RTXGI_VK_BINDING(RWTEX2DARRAY_REGISTER, RWTEX2DARRAY_SPACE)
        RWTexture2DArray<float4> RWTex2DArray[] RWTEX2DARRAY_REG_DECL;

    #endif

#elif RTXGI_DDGI_SM50_FIXED

    // Shader Model 5.0: fixed registers. OutputRead is a copy of Output made before the pass.
    StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes : register(t0);
    Texture2DArray<float4> RayData : register(t1);
    Texture2DArray<float4> ProbeData : register(t2);
    Texture2DArray<float4> OutputRead : register(t3);
    #if RTXGI_DDGI_SM50_SCHEDULE
    // The per-probe schedule (DDGIVolumeResourceIndices::probeScheduleUAVIndex's texture)
    Texture2DArray<uint4> ProbeSchedule : register(t4); // (a UINT format: its mode and generation are integers)
    #endif
    RWTexture2DArray<float4> Output : register(u0);
#if RTXGI_DDGI_BLEND_RADIANCE
    RWTexture2DArray<float4> ProbeVariability : register(u1);
#endif

#else

    // DDGIVolume constants structured buffer
    RTXGI_VK_BINDING(VOLUME_CONSTS_REGISTER, VOLUME_CONSTS_SPACE)
    StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes VOLUME_CONSTS_REG_DECL;

    // DDGIVolume ray data (radiance and hit distances)
    RTXGI_VK_BINDING(RAY_DATA_REGISTER, RAY_DATA_SPACE)
    RWTexture2DArray<float4> RayData RAY_DATA_REG_DECL;

    // DDGIVolume probe irradiance or distance arrays
    RTXGI_VK_BINDING(OUTPUT_REGISTER, OUTPUT_SPACE)
    RWTexture2DArray<float4> Output OUTPUT_REG_DECL;

    // Probe data (world-space offsets and classification states)
    RTXGI_VK_BINDING(PROBE_DATA_REGISTER, PROBE_DATA_SPACE)
    RWTexture2DArray<float4> ProbeData PROBE_DATA_REG_DECL;

#if RTXGI_DDGI_BLEND_RADIANCE
    // Probe variability
    RTXGI_VK_BINDING(PROBE_VARIABILITY_REGISTER, PROBE_VARIABILITY_SPACE)
    RWTexture2DArray<float4> ProbeVariability PROBE_VARIABILITY_REG_DECL;
#endif

#endif // RTXGI_DDGI_BINDLESS_RESOURCES

#if !RTXGI_DDGI_SM50_FIXED
// What the pass reads of the texture it writes: the texture itself (a typed UAV load)
#define OutputRead Output
#endif

#if RTXGI_DDGI_SM50
// The scroll cache syncs inside a conditional: not under these rules. (The ray cache's sync is reached by every
// thread: LoadSharedMemory.)
#undef RTXGI_DDGI_BLEND_SCROLL_SHARED_MEMORY
#define RTXGI_DDGI_BLEND_SCROLL_SHARED_MEMORY 0
// The probe's texels as the group's threads leave them, for its border texels to copy
groupshared float4 DDGIBlendTexels[RTXGI_DDGI_PROBE_NUM_TEXELS * RTXGI_DDGI_PROBE_NUM_TEXELS];
#endif

// -------- SHARED MEMORY DECLARATIONS ------------------------------------------------------------

#if RTXGI_DDGI_BLEND_SHARED_MEMORY
// Shared Memory (example with default settings):
// Radiance (float3) x 256 rays/probe = 768 floats (3 KB)
// Distance (float) x 256 rays/probe = 256 floats (~1 KB)
// Ray Directions (float3 x 256 rays/probe) = 768 floats (~3 KB)
//
// Shared Memory Use = 7 KB (3 KB radiance + 1 KB distance + ~3 KB directions)

// Example usage:
// Irradiance thread groups as 8 x 8 = 64 threads
//     Group threads load 256 ray radiance & distance values / 64 threads = 4 ray radiance & distance values / thread
//     Group threads compute 256 ray directions / 64 threads = 4 directions / thread
// Distance thread groups are 16 x 16 = 256 threads
//     Group threads load 256 ray distances / 256 threads = ~1 ray distance value / thread
//     Group threads compute 256 ray directions / 256 threads = ~1 ray direction / thread

#if RTXGI_DDGI_BLEND_RADIANCE
    groupshared float3 RayRadiance[RTXGI_DDGI_BLEND_RAYS_PER_PROBE];
#endif
    groupshared float  RayDistance[RTXGI_DDGI_BLEND_RAYS_PER_PROBE];
    groupshared float3 RayDirection[RTXGI_DDGI_BLEND_RAYS_PER_PROBE];
#endif // RTXGI_DDGI_BLEND_SHARED_MEMORY

#if RTXGI_DDGI_BLEND_SCROLL_SHARED_MEMORY
    groupshared bool scrollClear;
#endif // RTXGI_DDGI_BLEND_SCROLL_SHARED_MEMORY

// -------- VISUALIZATION FUNCTIONS ---------------------------------------------------------------

#if RTXGI_DDGI_BLEND_RADIANCE && RTXGI_DDGI_DEBUG_PROBE_INDEXING
    void DebugProbeIndexing(int probeIndex, int3 outputCoords, RWTexture2DArray<float4> Output, DDGIVolumeDescGPU volume)
    {
        if(volume.probeIrradianceFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x4)
        {
            Output[outputCoords] = float4(probeIndex, 0, 0, 1);
        }
    }
#endif // RTXGI_DDGI_BLEND_RADIANCE && RTXGI_DDGI_DEBUG_PROBE_INDEXING

#if RTXGI_DDGI_BLEND_RADIANCE && RTXGI_DDGI_DEBUG_OCTAHEDRAL_INDEXING
    void DebugOctahedralIndexing(int2 threadCoords, int3 outputCoords, RWTexture2DArray<float4> Output, DDGIVolumeDescGPU volume)
    {
        if(volume.probeIrradianceFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x4)
        {
            float4 result = 0;
            float2 probeOctantUV = DDGIGetNormalizedOctahedralCoordinates(threadCoords, RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS);
            if (all(abs(probeOctantUV) <= 1.f))
            {
                float3 probeDirection = DDGIGetOctahedralDirection(probeOctantUV);
                probeDirection = (abs(probeDirection) >= 0.001f) * sign(probeDirection);    // Robustness for when the octant size is not a power of 2.
                result = float4((probeDirection * 0.5f) + 0.5f, 1.f);
            }
            Output[outputCoords] = result;
            return;
        }
    }
#endif // RTXGI_DDGI_BLEND_RADIANCE && RTXGI_DDGI_DEBUG_OCTAHEDRAL_INDEXING

// -------- HELPER FUNCTIONS ----------------------------------------------------------------------

// The probe's ray rotation: the volume's, or with per-probe scheduling the probe's own
static float4 g_DDGIBlendRayRotation = float4(0.f, 0.f, 0.f, 1.f);
static float4 g_DDGIBlendSchedule = float4(0.f, 0.f, 0.f, 0.f);
static uint g_DDGIBlendProbe = 0;
static bool g_DDGIBlendRaysFixed = false; // (rays per frame: the probe's rays keep their directions)
// A ray's direction in the blend: rays per frame, turned at each trace (DDGIGetCycleRayRotation; previous 1: the
// direction of the value its trace replaced), else the probe's rotation
float3 DDGIBlendRayDirection(int rayIndex, DDGIVolumeDescGPU volume, uint previous)
{
    const float4 rotation = g_DDGIBlendRaysFixed ? DDGIGetCycleRayRotation(g_DDGIBlendProbe, uint(rayIndex), g_DDGIBlendSchedule, previous) : g_DDGIBlendRayRotation;
    return DDGIGetProbeRayDirection(rayIndex, volume, rotation);
}

// -------- INCREMENTAL BLEND ---------------------------------------------------------------------
// The original sums every ray of the probe into every texel each update, however few of its rays were traced. With
// fixed rays (the application's rays per frame: the schedule's y ~0) a texel instead keeps its sums over the probe's
// rays (the application's texture, the ray hit cache's index + 3 for irradiance, + 4 for distance), and a traced ray's
// change (its value before the trace: the ray hit cache's index + 2, written by the trace) is added to them: the cost
// follows the rays traced. The sums are then the original's, to rounding (the schedule's w 1: summed again in full,
// a new probe, and every probe now and then), and the rest of the blend (hysteresis, the large change and brightness
// rules, the smallest step) is the original's, unchanged. A probe's backface count is in its sums' first border texel.
#ifndef RTXGI_DDGI_BLEND_INCREMENTAL
#define RTXGI_DDGI_BLEND_INCREMENTAL 0
#endif
#if RTXGI_DDGI_BLEND_INCREMENTAL && RTXGI_DDGI_BINDLESS_RESOURCES && RTXGI_DDGI_SM50 && RTXGI_DDGI_BLEND_SHARED_MEMORY
#define DDGI_BLEND_INC 1
groupshared uint   gsIncCount;
groupshared int    gsIncBackfaces;
groupshared int    gsIncBackfacesTotal;
groupshared uint   gsIncSettled;   // (the probe's texels stood still at its last blend)
groupshared uint   gsIncMoving;    // (a texel moved this blend)
groupshared uint   gsIncRay[RTXGI_DDGI_BLEND_RAYS_PER_PROBE];
groupshared float4 gsIncOld[RTXGI_DDGI_BLEND_RAYS_PER_PROBE];
groupshared float4 gsIncNew[RTXGI_DDGI_BLEND_RAYS_PER_PROBE];
groupshared float3 gsIncDir[RTXGI_DDGI_BLEND_RAYS_PER_PROBE];
groupshared float3 gsIncDirOld[RTXGI_DDGI_BLEND_RAYS_PER_PROBE];
static bool   g_IncUse = false;
static float4 g_IncSum = float4(0.f, 0.f, 0.f, 0.f);
static int    g_IncBackfaces = 0;

RWTexture2DArray<float4> DDGIIncTexture(uint index)
{
#if RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_DESCRIPTOR_HEAP
    return ResourceDescriptorHeap[index];
#else
    return RWTex2DArray[index];
#endif
}

// A ray's part of a texel's sums (direction: the texel's; value: radiance, distance)
float4 DDGIIncContribution(float3 texelDirection, float3 rayDirection, int rayIndex, float4 value, DDGIVolumeDescGPU volume)
{
    float weight = max(0.f, dot(texelDirection, rayDirection));
#if RTXGI_DDGI_BLEND_RADIANCE
    if (value.w < 0.f) return float4(0.f, 0.f, 0.f, 0.f);  // (a backface: not blended)
    weight *= DDGIGetProbeRayWeight(rayIndex);
    return float4(value.rgb * weight, weight);
#else
    const float probeMaxRayDistance = length(volume.probeSpacing) * 1.5f;
    weight = pow(weight, volume.probeDistanceExponent) * DDGIGetProbeRayWeight(rayIndex);
    const float d = min(abs(value.w), probeMaxRayDistance);
    return float4(d * weight, d * d * weight, 0.f, weight);
#endif
}
#else
#define DDGI_BLEND_INC 0
#endif

#if RTXGI_DDGI_BLEND_SHARED_MEMORY
    // Cooperatively load the ray radiance and hit distance values into shared memory
    // Cooperatively compute probe ray directions
    // load: false for a thread group whose probe is not blended (RTXGI_DDGI_SM50: it still reaches the sync)
    void LoadSharedMemory(int probeIndex, uint GroupIndex, RTXGI_DDGI_TEX_RO RayData, DDGIVolumeDescGPU volume, bool load)
    {
        int totalIterations = int(ceil(float(RTXGI_DDGI_BLEND_RAYS_PER_PROBE) / float(RTXGI_DDGI_PROBE_NUM_TEXELS * RTXGI_DDGI_PROBE_NUM_TEXELS)));
        for (int iteration = 0; iteration < totalIterations; iteration++)
        {
            const int rayIndex = (GroupIndex * totalIterations) + iteration;
            if (!load || rayIndex >= RTXGI_DDGI_BLEND_RAYS_PER_PROBE) break;

            // Get the coordinates for the probe ray in the RayData texture array
            uint3 rayDataTexCoords = DDGIGetRayDataTexelCoords(rayIndex, probeIndex, volume);

        #if RTXGI_DDGI_BLEND_RADIANCE
            // Load the ray radiance and store it in shared memory
            RayRadiance[rayIndex] = DDGILoadProbeRayRadiance(RayData, rayDataTexCoords, volume);
        #endif

            // Load the ray hit distance and store it in shared memory
            RayDistance[rayIndex] = DDGILoadProbeRayDistance(RayData, rayDataTexCoords, volume);

            // Get a random normalized probe ray direction and store it in shared memory
            RayDirection[rayIndex] = DDGIBlendRayDirection(rayIndex, volume, 0u);
        }

        // Wait for all threads in the group to finish their shared memory operations
        GroupMemoryBarrierWithGroupSync();
    }
#endif // RTXGI_DDGI_BLEND_SHARED_MEMORY

#if RTXGI_DDGI_BLEND_SCROLL_SHARED_MEMORY
    // The first thread in a thread group determines if the probe has been scrolled
    // If scrolled, the texels of the probe should be cleared and blending can be skipped
    void LoadScrollSharedMemory(int probeIndex, uint3 outputCoords, uint3 GroupThreadID, RWTexture2DArray<float4> Output, DDGIVolumeDescGPU volume)
    {
        // Initialize the groupshared variable to not clear the probe texels (no scroll has occured)
        scrollClear = false;

        // Check if probe scrolling should clear this probe's texels
        uint groupThreadIdx = (GroupThreadID.x + GroupThreadID.y);
        if(groupThreadIdx == 0 && IsVolumeMovementScrolling(volume))
        {
            // Get the probe's grid coordinates
            int3 probeCoords = DDGIGetProbeCoords(probeIndex, volume);

            // Clear texels for probes that have been scrolled
            scrollClear |= DDGIClearScrolledPlane(probeCoords, 0, volume);
            scrollClear |= DDGIClearScrolledPlane(probeCoords, 1, volume);
            scrollClear |= DDGIClearScrolledPlane(probeCoords, 2, volume);
        }

        // Wait for all threads in the group to finish their shared memory operations
        GroupMemoryBarrierWithGroupSync();
    }
#endif // RTXGI_DDGI_BLEND_SCROLL_SHARED_MEMORY

// The interior texel (within the probe's texels) a border texel copies
uint2 DDGIGetBorderSourceTexel(uint3 GroupThreadID)
{
    bool isCornerTexel = (GroupThreadID.x == 0 || GroupThreadID.x == (RTXGI_DDGI_PROBE_NUM_TEXELS - 1)) && (GroupThreadID.y == 0 || GroupThreadID.y == (RTXGI_DDGI_PROBE_NUM_TEXELS - 1));
    bool isRowTexel = (GroupThreadID.x > 0 && GroupThreadID.x < (RTXGI_DDGI_PROBE_NUM_TEXELS - 1));

    uint2 source = uint2(0, 0);
    if(isCornerTexel)
    {
        source.x = GroupThreadID.x > 0 ? 1 : RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS;
        source.y = GroupThreadID.y > 0 ? 1 : RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS;
    }
    else if(isRowTexel)
    {
        source.x = (RTXGI_DDGI_PROBE_NUM_TEXELS - 1) - GroupThreadID.x;
        source.y = GroupThreadID.y + ((GroupThreadID.y > 0) ? -1 : 1);
    }
    else // Column Texel
    {
        source.x = GroupThreadID.x + ((GroupThreadID.x > 0) ? -1 : 1);
        source.y = (RTXGI_DDGI_PROBE_NUM_TEXELS - 1) - GroupThreadID.y;
    }
    return source;
}

#if !RTXGI_DDGI_SM50 // (it loads the output texture: under RTXGI_DDGI_SM50 a border texel copies from group shared memory)
// When the thread maps to a border texel, update it with the latest blended information for later use in bilinear filtering
void UpdateBorderTexel(uint3 DispatchThreadID, uint3 GroupThreadID, uint3 GroupID, RWTexture2DArray<float4> Output, DDGIVolumeDescGPU volume)
{
    uint3 copyCoordinates = uint3(GroupID.x * RTXGI_DDGI_PROBE_NUM_TEXELS, GroupID.y * RTXGI_DDGI_PROBE_NUM_TEXELS, DispatchThreadID.z);
    copyCoordinates.xy += DDGIGetBorderSourceTexel(GroupThreadID);

    // Visualize border copy indexing and exit early
#if RTXGI_DDGI_BLEND_RADIANCE && RTXGI_DDGI_DEBUG_BORDER_COPY_INDEXING
    if(volume.probeIrradianceFormat == RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x4)
    {
        Output[DispatchThreadID] = float4(DispatchThreadID.xy, copyCoordinates.xy);
    }
    return;
#endif

    Output[DispatchThreadID] = Output[copyCoordinates];
}
#endif

// -------- THE BLEND OF AN INTERIOR TEXEL --------------------------------------------------------

// Blends the probe's rays into one of its interior texels. previous: the texel's value before the pass.
// Returns whether the texel is to be written, with result.
bool DDGIBlendInteriorTexel(uint3 DispatchThreadID, uint3 GroupThreadID, uint3 GroupID, int probeIndex, DDGIVolumeDescGPU volume,
    RTXGI_DDGI_TEX_RO RayData, RTXGI_DDGI_TEX_RO ProbeData, RWTexture2DArray<float4> Output,
#if RTXGI_DDGI_BLEND_RADIANCE
    RWTexture2DArray<float4> ProbeVariability,
#endif
    float4 previous, out float4 result)
{
    result = previous;
    {
        // Remap thread coordinates to not include the border texels
        int3 threadCoords = int3(GroupID.x * RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS, GroupID.y * RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS, DispatchThreadID.z) + GroupThreadID - int3(1, 1, 0);

        // Visualize the probe's octahedral indexing
    #if RTXGI_DDGI_BLEND_RADIANCE && RTXGI_DDGI_DEBUG_OCTAHEDRAL_INDEXING
        DebugOctahedralIndexing(int2(threadCoords.xy), DispatchThreadID, Output, volume);
        return false;
    #endif

        // Determine if a scrolled probe should be cleared
        // Using shared memory may or may not be worth it depending on the target HW
    #if RTXGI_DDGI_BLEND_SCROLL_SHARED_MEMORY
        LoadScrollSharedMemory(probeIndex, DispatchThreadID, GroupThreadID, Output, volume);
        if(scrollClear)
        {
            result = float4(0.f, 0.f, 0.f, 1.f);
            return true; // Early out: this probe has been scrolled and cleared, don't blend
        }
    #else
        if (IsVolumeMovementScrolling(volume))
        {
            // Get the probe's grid coordinates
            int3 probeCoords = DDGIGetProbeCoords(probeIndex, volume);

            // Clear texels for probes that have been scrolled
            // (Each plane tested on its own: FXC has no |= on bool)
            const bool clear0 = DDGIClearScrolledPlane(probeCoords, 0, volume);
            const bool clear1 = DDGIClearScrolledPlane(probeCoords, 1, volume);
            const bool clear2 = DDGIClearScrolledPlane(probeCoords, 2, volume);
            const bool scrollClear = clear0 || clear1 || clear2;
            if(scrollClear)
            {
                result = float4(0.f, 0.f, 0.f, 1.f);
                return true; // Early out: this probe has been scrolled and cleared, don't blend
            }
        }
    #endif // RTXGI_DDGI_BLEND_SCROLL_SHARED_MEMORY

        // Early out: don't blend rays for probes that are inactive
        int probeState = DDGILoadProbeState(probeIndex, ProbeData, volume);
        if (probeState == RTXGI_DDGI_PROBE_STATE_INACTIVE)
        {
        #if RTXGI_DDGI_BLEND_RADIANCE
            #if RTXGI_DDGI_SM50
            ProbeVariability[DispatchThreadID] = float4(0.f, 0.f, 0.f, 0.f);
            #else
            ProbeVariability[DispatchThreadID].r = 0.f;
            #endif
        #endif
            return false;
        }

        // Get the probe ray direction associated with this thread
        float2 probeOctantUV = DDGIGetNormalizedOctahedralCoordinates(int2(threadCoords.xy), RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS);
        float3 probeRayDirection = DDGIGetOctahedralDirection(probeOctantUV);

        // If relocation or classification are enabled, don't blend the fixed rays since they will bias the result
        int rayIndex = 0;
        if(volume.probeRelocationEnabled || volume.probeClassificationEnabled)
        {
            rayIndex = RTXGI_DDGI_NUM_FIXED_RAYS;
        }

    #if RTXGI_DDGI_BLEND_RADIANCE
        // Backface hits are ignored when blending radiance
        // If more than the backface threshold of the rays hit backfaces, the probe is probably inside geometry
        // In this case, don't blend anything into the probe
        uint backfaces = 0;
        // (rays per frame: the same rays every time, so a probe over the threshold would never blend, black while
        // classification, by its own threshold, keeps it active; it takes classification's, the larger)
        const float backfaceThreshold = g_DDGIBlendRaysFixed ? max(volume.probeRandomRayBackfaceThreshold, volume.probeFixedRayBackfaceThreshold) : volume.probeRandomRayBackfaceThreshold;
        uint maxBackfaces = uint((volume.probeNumRays - rayIndex) * backfaceThreshold);
    #endif

        // Blend each ray's radiance or distance values to compute irradiance or fitered distance
        result = float4(0.f, 0.f, 0.f, 0.f);
    #if DDGI_BLEND_INC
        // (the incremental blend: the texel's sums, kept, and the probe's backfaces)
        if (g_IncUse)
        {
            result = g_IncSum;
        #if RTXGI_DDGI_BLEND_RADIANCE
            if (g_IncBackfaces > 0 && uint(g_IncBackfaces) >= maxBackfaces) return false;
        #endif
        }
        else
    #endif
        for ( ; rayIndex < volume.probeNumRays; rayIndex++)
        {

            // Get the direction for this probe ray
        #if RTXGI_DDGI_BLEND_SHARED_MEMORY
            float3 rayDirection = RayDirection[rayIndex];
        #else
            float3 rayDirection = DDGIBlendRayDirection(rayIndex, volume, 0u);
        #endif

            // Find the weight of the contribution for this ray
            // Weight is based on the cosine of the angle between the ray direction and the direction of the probe octant's texel
            float weight = max(0.f, dot(probeRayDirection, rayDirection));
            const float rayWeight = DDGIGetProbeRayWeight(rayIndex);  // (lattice rays: its share of the sphere)

            // Get the coordinates for the probe ray in the RayData texture array
            uint3 rayDataTexCoords = DDGIGetRayDataTexelCoords(rayIndex, probeIndex, volume);

        #if RTXGI_DDGI_BLEND_RADIANCE
            // Load the ray traced radiance and hit distance
            float3 probeRayRadiance = 0.f;
            float  probeRayDistance = 0.f;

            #if RTXGI_DDGI_BLEND_SHARED_MEMORY
                probeRayRadiance = RayRadiance[rayIndex];
                probeRayDistance = RayDistance[rayIndex];
            #else
                probeRayRadiance = DDGILoadProbeRayRadiance(RayData, rayDataTexCoords, volume);
                probeRayDistance = DDGILoadProbeRayDistance(RayData, rayDataTexCoords, volume);
            #endif // RTXGI_DDGI_BLEND_SHARED_MEMORY

            // Backface hit, don't blend this sample
            if (probeRayDistance < 0.f)
            {
                backfaces++;

                // Early out: only blend ray radiance into the probe if the backface threshold hasn't been exceeded
                if (backfaces >= maxBackfaces) return false;

                continue;
            }

            // Blend the ray's radiance
            weight *= rayWeight;
            result += float4(probeRayRadiance * weight, weight);

        #else // RTXGI_DDGI_BLEND_RADIANCE == 0

            // Initialize the max probe hit distance to 50% larger the maximum distance between probe grid cells
            float probeMaxRayDistance = length(volume.probeSpacing) * 1.5f;

            // Increase or decrease the filtered distance value's "sharpness"
            weight = pow(weight, volume.probeDistanceExponent) * rayWeight;

            // Load the ray traced distance
            // Hit distance is negative on backface hits (for probe relocation), so take the absolute value of the loaded data
            float probeRayDistance = 0.f;
        #if RTXGI_DDGI_BLEND_SHARED_MEMORY
            probeRayDistance = min(abs(RayDistance[rayIndex]), probeMaxRayDistance);
        #else
            probeRayDistance = min(abs(DDGILoadProbeRayDistance(RayData, rayDataTexCoords, volume)), probeMaxRayDistance);
        #endif // RTXGI_DDGI_BLEND_SHARED_MEMORY

            // Filter the ray hit distance
            result += float4(probeRayDistance * weight, (probeRayDistance * probeRayDistance) * weight, 0.f, weight);

        #endif // RTXGI_DDGI_BLEND_RADIANCE
        }

        float epsilon = float(volume.probeNumRays);
        if (volume.probeRelocationEnabled || volume.probeClassificationEnabled)
        {
            // If relocation or classification are enabled, fixed rays aren't blended since they will bias the result
            epsilon -= RTXGI_DDGI_NUM_FIXED_RAYS;
        }
        epsilon *= 1e-9f;

        // Normalize the blended irradiance (or filtered distance), if the combined weight is not close to zero.
        // To match the Monte Carlo Estimator of Irradiance, we should divide by N (the number of radiance samples).
        // Instead, we are dividing by sum(cos(theta)) (i.e. the sum of cosine weights) to reduce variance. To account
        // for this, we must multiply in a factor of 1/2. See the Math Guide in the documentation for more information.
        // For distance, note that we are *not* dividing by the sum of the cosine weights, but to avoid branching here
        // we are still dividing by 2. This means distance values sampled from texture need to be multiplied by 2 (see
        // Irradiance.hlsl line 138).
        result.rgb *= 1.f / (2.f * max(result.a, epsilon));
        result.a = 1.f;

        // Get the irradiance mean stored in the probe
        float3 probeIrradianceMean = previous.rgb;

        // Get the history weight (hysteresis) to use for the probe texel's previous value
        // If the probe was previously cleared to completely black, set the hysteresis to zero
        float  hysteresis = volume.probeHysteresis;
        if (dot(probeIrradianceMean, probeIrradianceMean) == 0) hysteresis = 0.f;

    #if RTXGI_DDGI_BLEND_RADIANCE
        // Tone-mapping gamma adjustment
        result.rgb = pow(result.rgb, (1.f / volume.probeIrradianceEncodingGamma));

        // Get the difference between the current irradiance and the irradiance mean stored in the probe
        float3 delta = (result.rgb - probeIrradianceMean.rgb);

        // Store the current irradiance (before interpolation) for use in probe variability
        float3 irradianceSample = result.rgb;

        if (RTXGIMaxComponent(probeIrradianceMean.rgb - result.rgb) > volume.probeIrradianceThreshold)
        {
            // Lower the hysteresis when a large lighting change is detected
            hysteresis = max(0.f, hysteresis - 0.75f);
        }

        if (RTXGILinearRGBToLuminance(delta) > volume.probeBrightnessThreshold)
        {
            // Clamp the maximum per-update change in irradiance when a large brightness change is detected
            delta *= 0.25f;
        }

        // Interpolate the new blended irradiance with the existing irradiance in the probe.
        // A high hysteresis value emphasizes the existing probe irradiance.
        //
        // When using lower bit depth formats for irradiance, the difference between lerped values
        // may be smaller than what the texture format can represent. This can stop progress towards
        // the target value when going from high to low values. When darkening, step at least the minimum
        // value the texture format can represent to ensure the target value is reached. The threshold value
        // for 10-bit/channel formats is always used (even for 32-bit/channel formats) to speed up light to
        // dark convergence.
        static const float c_threshold = 1.f / 1024.f;
        float3 lerpDelta = (1.f - hysteresis) * delta;
        if (RTXGIMaxComponent(result.rgb) < RTXGIMaxComponent(probeIrradianceMean.rgb))
        {
            lerpDelta = min(max(c_threshold, abs(lerpDelta)), abs(delta)) * sign(lerpDelta);
        }
        result = float4(probeIrradianceMean.rgb + lerpDelta, 1.f);

        if (volume.probeVariabilityEnabled)
        {
            // Compute the coefficient of variation
            float3 irradianceMean = result.rgb;
            float3 irradianceSigma2 = (irradianceSample - probeIrradianceMean) * (irradianceSample - irradianceMean);
            float  luminanceSigma2 = RTXGILinearRGBToLuminance(irradianceSigma2);
            float  luminanceMean = RTXGILinearRGBToLuminance(irradianceMean);
            float  coefficientOfVariation = (luminanceMean <= c_threshold) ? 0.f : sqrt(luminanceSigma2) / luminanceMean;

        #if RTXGI_DDGI_SM50
            ProbeVariability[threadCoords] = float4(coefficientOfVariation, 0.f, 0.f, 0.f);
        #else
            ProbeVariability[threadCoords].r = coefficientOfVariation;
        #endif
        }
    #else

        // Interpolate the new filtered distance with the existing filtered distance in the probe.
        // A high hysteresis value emphasizes the existing probe filtered distance.
        result = float4(lerp(result.rg, probeIrradianceMean.rg, hysteresis), 0.f, 1.f);
    #endif

        return true;
    }
}

// -------- ENTRY POINT ---------------------------------------------------------------------------

[numthreads(RTXGI_DDGI_PROBE_NUM_TEXELS, RTXGI_DDGI_PROBE_NUM_TEXELS, 1)]
void DDGIProbeBlendingCS(
    uint3 DispatchThreadID : SV_DispatchThreadID,
    uint3 GroupThreadID    : SV_GroupThreadID,
    uint3 GroupID          : SV_GroupID,
    uint  GroupIndex       : SV_GroupIndex)
{
    // Determine if this thread maps to a probe border texel
    bool isBorderTexel = (GroupThreadID.x == 0 || GroupThreadID.x == (RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS + 1)); // Border Columns
    isBorderTexel = isBorderTexel || (GroupThreadID.y == 0 || GroupThreadID.y == (RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS + 1));     // Border Rows

    // Get the volume's index
    uint volumeIndex = GetDDGIVolumeIndex();

#if RTXGI_DDGI_BINDLESS_RESOURCES
    #if RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_DESCRIPTOR_HEAP
        // Get the DDGIVolume constants structured buffer from the descriptor heap (SM6.6+ only)
        StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes = ResourceDescriptorHeap[GetDDGIVolumeConstantsIndex()];
    #endif
#endif

    // Get the volume's constants
    DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(DDGIVolumes[volumeIndex]);

    // Get the volume's resources
#if RTXGI_DDGI_BINDLESS_RESOURCES
    #if RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_DESCRIPTOR_HEAP

        // Get the volume's resource indices from the descriptor heap (SM6.6+ only)
        StructuredBuffer<DDGIVolumeResourceIndices> DDGIVolumeBindless = ResourceDescriptorHeap[GetDDGIVolumeResourceIndicesIndex()];
        DDGIVolumeResourceIndices resourceIndices = DDGIVolumeBindless[volumeIndex];

        // Get the volume's texture array UAVs from the descriptor heap (SM6.6+ only)
        RWTexture2DArray<float4> RayData = ResourceDescriptorHeap[resourceIndices.rayDataUAVIndex];
        #if RTXGI_DDGI_BLEND_RADIANCE
            RWTexture2DArray<float4> Output = ResourceDescriptorHeap[resourceIndices.probeIrradianceUAVIndex];
            RWTexture2DArray<float4> ProbeVariability = ResourceDescriptorHeap[resourceIndices.probeVariabilityUAVIndex];
        #else
            RWTexture2DArray<float4> Output = ResourceDescriptorHeap[resourceIndices.probeDistanceUAVIndex];
        #endif
        RWTexture2DArray<float4> ProbeData = ResourceDescriptorHeap[resourceIndices.probeDataUAVIndex];

    #elif RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_RESOURCE_ARRAYS

        // Get the volume's resource indices
        DDGIVolumeResourceIndices resourceIndices = DDGIVolumeBindless[volumeIndex];

        // Get the volume's texture array UAVs
        RWTexture2DArray<float4> RayData = RWTex2DArray[resourceIndices.rayDataUAVIndex];
        #if RTXGI_DDGI_BLEND_RADIANCE
            RWTexture2DArray<float4> Output = RWTex2DArray[resourceIndices.probeIrradianceUAVIndex];
            RWTexture2DArray<float4> ProbeVariability = RWTex2DArray[resourceIndices.probeVariabilityUAVIndex];
        #else
            RWTexture2DArray<float4> Output = RWTex2DArray[resourceIndices.probeDistanceUAVIndex];
        #endif
        RWTexture2DArray<float4> ProbeData = RWTex2DArray[resourceIndices.probeDataUAVIndex];

    #endif
#endif

    // Find the probe index for this thread
    int probeIndex = DDGIGetProbeIndex(DispatchThreadID, RTXGI_DDGI_PROBE_NUM_TEXELS, volume);

    // Visualize the probe's index
#if RTXGI_DDGI_BLEND_RADIANCE && RTXGI_DDGI_DEBUG_PROBE_INDEXING
    DebugProbeIndexing(probeIndex, DispatchThreadID, Output, volume);
    return;
#endif

    // Get the number of probes
    uint numProbes = (volume.probeCounts.x * volume.probeCounts.y * volume.probeCounts.z);

    // No probe maps to this thread: nothing is blended (RTXGI_DDGI_SM50: without an early return, see the entry
    // point's end)
    bool blend = !(probeIndex >= numProbes || probeIndex < 0);
#if !RTXGI_DDGI_SM50
    if (!blend) return;
#endif

    // Per-probe scheduling: a probe not updated this frame keeps its texels (unless a scroll clears it), and an
    // updated one blends its rays with its own rotation. The whole thread group is the probe: it leaves together.
    g_DDGIBlendRayRotation = volume.probeRayRotation;
    bool scheduled = false;
    float4 scheduleTexel = float4(0.f, 0.f, 0.f, 0.f);
#if RTXGI_DDGI_BINDLESS_RESOURCES
    if (blend && resourceIndices.probeScheduleUAVIndex != 0xFFFFFFFF)
    {
    #if RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_DESCRIPTOR_HEAP
        RWTexture2DArray<float4> ProbeSchedule = ResourceDescriptorHeap[resourceIndices.probeScheduleUAVIndex];
    #else
        RWTexture2DArray<float4> ProbeSchedule = RWTex2DArray[resourceIndices.probeScheduleUAVIndex];
    #endif
        scheduleTexel = ProbeSchedule[DDGIGetProbeTexelCoords(probeIndex, volume)];
        scheduled = true;
    }
#elif RTXGI_DDGI_SM50_FIXED && RTXGI_DDGI_SM50_SCHEDULE
    if (blend)
    {
        scheduleTexel = asfloat(ProbeSchedule[DDGIGetProbeTexelCoords(probeIndex, volume)]);
        scheduled = true;
    }
#endif
    if (scheduled)
    {
        uint2 schedule = asuint(scheduleTexel.xy);
        if (schedule.x == RTXGI_DDGI_PROBE_SCHEDULE_SKIP || schedule.x == RTXGI_DDGI_PROBE_SCHEDULE_TRACE_ONLY)
        {
            bool scrolled = false;
            if (IsVolumeMovementScrolling(volume))
            {
                int3 probeCoords = DDGIGetProbeCoords(probeIndex, volume);
                scrolled = DDGIClearScrolledPlane(probeCoords, 0, volume) || DDGIClearScrolledPlane(probeCoords, 1, volume) || DDGIClearScrolledPlane(probeCoords, 2, volume);
            }
            if (!scrolled) blend = false;
        }
        g_DDGIBlendRaysFixed = schedule.y == 0xFFFFFFFFu;
        g_DDGIBlendSchedule = scheduleTexel;
        g_DDGIBlendProbe = uint(probeIndex);
        g_DDGIBlendRayRotation = schedule.y == 0xFFFFFFFFu ? DDGIGetFixedRayRotation(probeIndex) : DDGIGetScheduledRayRotation(probeIndex, schedule.y); // (~0: fixed rays)
    }
#if !RTXGI_DDGI_SM50
    if (!blend) return;
#endif

#if DDGI_BLEND_INC
    // The incremental blend (fixed rays, the application's textures there): the schedule's w 1, summed in full
    bool inc = false, incFull = false;
    if (blend && scheduled && asuint(scheduleTexel.y) == 0xFFFFFFFFu && resourceIndices.rayHitCacheUAVIndex != 0xFFFFFFFFu)
    {
        inc = true;
        incFull = (uint(scheduleTexel.w) & 1u) != 0u;
    }
#endif

#if RTXGI_DDGI_BLEND_SHARED_MEMORY
    // Cooperatively load the ray radiance and hit distance values into shared memory and cooperatively compute probe ray directions
#if DDGI_BLEND_INC
    LoadSharedMemory(probeIndex, GroupIndex, RayData, volume, blend && (!inc || incFull));
#else
    LoadSharedMemory(probeIndex, GroupIndex, RayData, volume, blend);
#endif
#endif // RTXGI_DDGI_BLEND_SHARED_MEMORY

#if DDGI_BLEND_INC
    {
        const int firstRay = (volume.probeRelocationEnabled || volume.probeClassificationEnabled) ? RTXGI_DDGI_NUM_FIXED_RAYS : 0;
        const uint incBase = inc ? resourceIndices.rayHitCacheUAVIndex : 0u;
        RWTexture2DArray<float4> IncPrev = DDGIIncTexture(incBase + 2u);
        RWTexture2DArray<float4> IncSum = DDGIIncTexture(incBase + (RTXGI_DDGI_BLEND_RADIANCE ? 3u : 4u));
        if (GroupIndex == 0) { gsIncCount = 0; gsIncBackfaces = 0; gsIncBackfacesTotal = 0; gsIncSettled = 0; gsIncMoving = 0; }
        GroupMemoryBarrierWithGroupSync();

        // The probe's traced rays: their values before and now (the distance blend, the last, clears them). The
        // schedule's z, bit 31: only this frame's (k of them, ray j * stride + slice; bit 27, lines: rays l and l + 128
        // of line l = j * stride + slice); else every ray looked at.
        if (inc)
        {
            const uint rays = asuint(scheduleTexel.z);
            const bool sliced = (rays >> 31) != 0u && !incFull;
            const bool lines = ((rays >> 27) & 1u) != 0u;
            const uint k = rays & 511u, stride = (rays >> 9) & 511u, slice = (rays >> 18) & 511u;
            const uint count = sliced ? (lines ? 2u * k : k) : uint(volume.probeNumRays);
            for (uint t = GroupIndex; t < count; t += RTXGI_DDGI_PROBE_NUM_TEXELS * RTXGI_DDGI_PROBE_NUM_TEXELS)
            {
                uint r = t;
                if (sliced) r = lines ? (((t >> 1) * stride + slice) + (t & 1u) * 128u) : (t * stride + slice);
                if (r >= uint(volume.probeNumRays)) continue;
                const uint3 c = DDGIGetRayDataTexelCoords(int(r), probeIndex, volume);
                if (incFull)
                {
                #if RTXGI_DDGI_BLEND_RADIANCE
                    if (int(r) >= firstRay && RayDistance[r] < 0.f) InterlockedAdd(gsIncBackfaces, 1);
                #else
                    IncPrev[c] = asfloat(uint4(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu));
                #endif
                    continue;
                }
                const float4 prev = IncPrev[c];
                if (asuint(prev.w) == 0xFFFFFFFFu) continue;
            #if !RTXGI_DDGI_BLEND_RADIANCE
                IncPrev[c] = asfloat(uint4(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu));
            #endif
                if (int(r) < firstRay) continue;
                const float4 now = float4(DDGILoadProbeRayRadiance(RayData, c, volume), DDGILoadProbeRayDistance(RayData, c, volume));
                uint slot;
                InterlockedAdd(gsIncCount, 1u, slot);
                gsIncRay[slot] = r;
                gsIncOld[slot] = prev;
                gsIncNew[slot] = now;
                gsIncDir[slot] = DDGIBlendRayDirection(int(r), volume, 0u);
                gsIncDirOld[slot] = DDGIBlendRayDirection(int(r), volume, 1u);
            #if RTXGI_DDGI_BLEND_RADIANCE
                InterlockedAdd(gsIncBackfaces, int(now.w < 0.f) - int(prev.w < 0.f));
            #endif
            }
        }
        GroupMemoryBarrierWithGroupSync();

        // The probe's backface count (its sums' first border texel: x; y, its texels stood still at its last blend)
        if (inc && GroupIndex == 0)
        {
            const uint3 b = uint3(GroupID.x * RTXGI_DDGI_PROBE_NUM_TEXELS, GroupID.y * RTXGI_DDGI_PROBE_NUM_TEXELS, DispatchThreadID.z);
            const float4 kept = IncSum[b];
            const int total = incFull ? gsIncBackfaces : (int(kept.x) + gsIncBackfaces);
            gsIncBackfacesTotal = total;
            gsIncSettled = (!incFull && kept.y > 0.5f) ? 1u : 0u;
        }
        GroupMemoryBarrierWithGroupSync();

        // No ray changed and the texels stand still: the blend would leave them (to the smallest step): skipped
        if (inc && gsIncCount == 0u && gsIncBackfaces == 0 && gsIncSettled != 0u) { inc = false; blend = false; }

        // The texel's sums: in full, or with the rays' changes
        if (inc && !isBorderTexel)
        {
            const int2 interior = int2(GroupThreadID.xy) - int2(1, 1);
            const float3 texelDirection = DDGIGetOctahedralDirection(DDGIGetNormalizedOctahedralCoordinates(interior, RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS));
            float4 sum = float4(0.f, 0.f, 0.f, 0.f);
            if (incFull)
            {
                for (int r = firstRay; r < volume.probeNumRays; r++)
                {
                #if RTXGI_DDGI_BLEND_RADIANCE
                    const float4 value = float4(RayRadiance[r], RayDistance[r]);
                #else
                    const float4 value = float4(0.f, 0.f, 0.f, RayDistance[r]);
                #endif
                    sum += DDGIIncContribution(texelDirection, RayDirection[r], r, value, volume);
                }
            }
            else
            {
                sum = IncSum[DispatchThreadID];
                for (uint i = 0; i < gsIncCount; i++)
                {
                    sum += DDGIIncContribution(texelDirection, gsIncDir[i], int(gsIncRay[i]), gsIncNew[i], volume)
                         - DDGIIncContribution(texelDirection, gsIncDirOld[i], int(gsIncRay[i]), gsIncOld[i], volume);
                }
            }
            IncSum[DispatchThreadID] = sum;
            g_IncUse = true;
            g_IncSum = sum;
            g_IncBackfaces = gsIncBackfacesTotal;
        }
    }
#endif

#if RTXGI_DDGI_SM50
    // Every thread reaches the sync: the texel as this thread leaves it goes to shared memory, and after the
    // sync a border texel takes its interior texel from there (not from the texture the pass writes)
    float4 texel = OutputRead[DispatchThreadID];
    const float4 texelBefore = texel;
    bool write = false;
    if (blend && !isBorderTexel)
    {
        float4 result;
        write = DDGIBlendInteriorTexel(DispatchThreadID, GroupThreadID, GroupID, probeIndex, volume, RayData, ProbeData, Output,
#if RTXGI_DDGI_BLEND_RADIANCE
            ProbeVariability,
#endif
            texel, result);
        if (write) texel = result;
    }
    DDGIBlendTexels[GroupIndex] = texel;
    if (write) Output[DispatchThreadID] = texel;
#if DDGI_BLEND_INC
    // (the incremental blend: did a texel move more than a trace of the smallest step)
    if (inc && write && RTXGIMaxComponent(abs(texel.rgb - texelBefore.rgb)) > 1e-4f) InterlockedOr(gsIncMoving, 1u);
#endif

    GroupMemoryBarrierWithGroupSync();

#if DDGI_BLEND_INC
    if (inc && GroupIndex == 0)
    {
        RWTexture2DArray<float4> IncSumOut = DDGIIncTexture(resourceIndices.rayHitCacheUAVIndex + (RTXGI_DDGI_BLEND_RADIANCE ? 3u : 4u));
        const uint3 b = uint3(GroupID.x * RTXGI_DDGI_PROBE_NUM_TEXELS, GroupID.y * RTXGI_DDGI_PROBE_NUM_TEXELS, DispatchThreadID.z);
        IncSumOut[b] = float4(float(gsIncBackfacesTotal), gsIncMoving == 0u ? 1.f : 0.f, 0.f, 0.f);
    }
#endif

    if (blend && isBorderTexel)
    {
        const uint2 source = DDGIGetBorderSourceTexel(GroupThreadID);
        Output[DispatchThreadID] = DDGIBlendTexels[source.y * RTXGI_DDGI_PROBE_NUM_TEXELS + source.x];
    }
#else
    if(!isBorderTexel)
    {
        float4 result;
        if (DDGIBlendInteriorTexel(DispatchThreadID, GroupThreadID, GroupID, probeIndex, volume, RayData, ProbeData, Output,
#if RTXGI_DDGI_BLEND_RADIANCE
            ProbeVariability,
#endif
            OutputRead[DispatchThreadID], result))
        {
            Output[DispatchThreadID] = result;
        }
        return;
    }

    // Wait for all threads in the group to finish all memory operations
    AllMemoryBarrierWithGroupSync();

    // Update the texel with the latest blended data
    UpdateBorderTexel(DispatchThreadID, GroupThreadID, GroupID, Output, volume);
#endif
}

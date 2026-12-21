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

// The history blended without a bias to dark (DDGIVolumeDesc::probeBlendingUnbiased): in linear space, and the
// large change, brightness clamp and smallest step rules applied either way
#ifndef RTXGI_DDGI_BLEND_UNBIASED
#define RTXGI_DDGI_BLEND_UNBIASED 0
#endif

// The probe's ray rotation: the volume's, or with per-probe scheduling the probe's own
static float4 g_DDGIBlendRayRotation = float4(0.f, 0.f, 0.f, 1.f);
// and its history's weight: the volume's hysteresis, per frame since the probe's last update
static float g_DDGIBlendHysteresisFrames = 1.f;
// or, when not negative, the scheduler's own (a new probe's traces averaged evenly)
static float g_DDGIBlendHysteresisOverride = -1.f;
// Rays per frame (the schedule's z, bit 31 set): this frame's slice of the probe's fixed rays, k of them, ray j at
// j * stride + slice; only they are blended, into a running mean: their weight in the texel against a full set's,
// times the window (the schedule's w). x 0: off (every ray blended).
static uint3 g_DDGIBlendRpf = uint3(0, 1, 0);

// The blend's i-th ray (with rays per frame: of this frame's slice)
int DDGIBlendRayIndex(int i)
{
    return g_DDGIBlendRpf.x != 0 ? int(uint(i) * g_DDGIBlendRpf.y + g_DDGIBlendRpf.z) : i;
}

// The rays the blend reads
int DDGIBlendRayCount(DDGIVolumeDescGPU volume)
{
    return g_DDGIBlendRpf.x != 0 ? int(g_DDGIBlendRpf.x) : volume.probeNumRays;
}

#if RTXGI_DDGI_BLEND_SHARED_MEMORY
    // Cooperatively load the ray radiance and hit distance values into shared memory
    // Cooperatively compute probe ray directions
    // load: false for a thread group whose probe is not blended (RTXGI_DDGI_SM50: it still reaches the sync)
    void LoadSharedMemory(int probeIndex, uint GroupIndex, RTXGI_DDGI_TEX_RO RayData, DDGIVolumeDescGPU volume, bool load)
    {
        int totalIterations = int(ceil(float(RTXGI_DDGI_BLEND_RAYS_PER_PROBE) / float(RTXGI_DDGI_PROBE_NUM_TEXELS * RTXGI_DDGI_PROBE_NUM_TEXELS)));
        const int rayCount = min(DDGIBlendRayCount(volume), RTXGI_DDGI_BLEND_RAYS_PER_PROBE);
        for (int iteration = 0; iteration < totalIterations; iteration++)
        {
            // (slot i of the shared arrays: the blend's i-th ray)
            const int slot = (GroupIndex * totalIterations) + iteration;
            if (!load || slot >= rayCount) break;
            const int rayIndex = DDGIBlendRayIndex(slot);

            // Get the coordinates for the probe ray in the RayData texture array
            uint3 rayDataTexCoords = DDGIGetRayDataTexelCoords(rayIndex, probeIndex, volume);

        #if RTXGI_DDGI_BLEND_RADIANCE
            // Load the ray radiance and store it in shared memory
            RayRadiance[slot] = DDGILoadProbeRayRadiance(RayData, rayDataTexCoords, volume);
        #endif

            // Load the ray hit distance and store it in shared memory
            RayDistance[slot] = DDGILoadProbeRayDistance(RayData, rayDataTexCoords, volume);

            // Get a random normalized probe ray direction and store it in shared memory
            RayDirection[slot] = DDGIGetProbeRayDirection(rayIndex, volume, g_DDGIBlendRayRotation);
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
        const bool skipFixed = volume.probeRelocationEnabled || volume.probeClassificationEnabled;
        const bool rpf = g_DDGIBlendRpf.x != 0;
        const int rayCount = DDGIBlendRayCount(volume);
        int i = (!rpf && skipFixed) ? RTXGI_DDGI_NUM_FIXED_RAYS : 0;

    #if RTXGI_DDGI_BLEND_RADIANCE
        // Backface hits are ignored when blending radiance
        // If more than the backface threshold of the rays hit backfaces, the probe is probably inside geometry
        // In this case, don't blend anything into the probe
        uint backfaces = 0;
        uint maxBackfaces = max(1u, uint((rayCount - i) * volume.probeRandomRayBackfaceThreshold));
    #endif

        // Blend each ray's radiance or distance values to compute irradiance or fitered distance
        result = float4(0.f, 0.f, 0.f, 0.f);
        for ( ; i < rayCount; i++)
        {
            const int rayIndex = DDGIBlendRayIndex(i);
            if (rpf && skipFixed && rayIndex < RTXGI_DDGI_NUM_FIXED_RAYS) continue;

            // Get the direction for this probe ray
        #if RTXGI_DDGI_BLEND_SHARED_MEMORY
            float3 rayDirection = RayDirection[i];
        #else
            float3 rayDirection = DDGIGetProbeRayDirection(rayIndex, volume, g_DDGIBlendRayRotation);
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
                probeRayRadiance = RayRadiance[i];
                probeRayDistance = RayDistance[i];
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
            probeRayDistance = min(abs(RayDistance[i]), probeMaxRayDistance);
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
        // (rays per frame: no ray of this frame's slice in the texel's lobe, the texel kept)
        const float sliceWeight = result.a;
        if (rpf && sliceWeight <= 0.f) return false;
        result.rgb *= 1.f / (2.f * max(result.a, epsilon));
        result.a = 1.f;

        // Get the irradiance mean stored in the probe
        float3 probeIrradianceMean = previous.rgb;

        // Get the history weight (hysteresis) to use for the probe texel's previous value
        // If the probe was previously cleared to completely black, set the hysteresis to zero
        float  hysteresis = (g_DDGIBlendHysteresisOverride >= 0.f) ? g_DDGIBlendHysteresisOverride : pow(volume.probeHysteresis, g_DDGIBlendHysteresisFrames);
        if (rpf)
        {
            // (rays per frame: the slice's weight in the texel against a full set's, the mean weight of a ray (a cosine
            // lobe's: 1/4; the distance's, the cosine to its exponent: 1/(2 (exponent + 1))) times the rays, times the
            // window (the schedule's w): a running mean over about window full sets)
        #if RTXGI_DDGI_BLEND_RADIANCE
            const float meanWeight = 0.25f;
        #else
            const float meanWeight = 1.f / (2.f * (volume.probeDistanceExponent + 1.f));
        #endif
            const float full = meanWeight * float(volume.probeNumRays - (skipFixed ? RTXGI_DDGI_NUM_FIXED_RAYS : 0)) * max(g_DDGIBlendHysteresisOverride, 0.f);
            hysteresis = full / (full + sliceWeight);
        }
        if (dot(probeIrradianceMean, probeIrradianceMean) == 0) hysteresis = 0.f;

    #if RTXGI_DDGI_BLEND_RADIANCE
        // Tone-mapping gamma adjustment
        result.rgb = pow(result.rgb, (1.f / volume.probeIrradianceEncodingGamma));

        // Get the difference between the current irradiance and the irradiance mean stored in the probe
        float3 delta = (result.rgb - probeIrradianceMean.rgb);

        // Store the current irradiance (before interpolation) for use in probe variability
        float3 irradianceSample = result.rgb;

    #if RTXGI_DDGI_BLEND_UNBIASED
        // A large change either way (the original: only darker), so noise can't pull the history down. On a ramp
        // (2026-12-20), not a cliff: the hysteresis falls by up to 0.75 as the change goes from the threshold to 4 times
        // it. With the cliff, a texel whose change sat near the threshold kept 97% of its history one frame and 22% the
        // next: next to the moving green cube, a probe that had kept its light while the cube passed over it
        // (ProbeClassificationCS.hlsl) snapped to its first fresh trace in one frame (docs/GameIntegration.md 8.1).
        {
            const float change = RTXGIMaxComponent(abs(probeIrradianceMean.rgb - result.rgb));
            if (!rpf) hysteresis = max(0.f, hysteresis - 0.75f * saturate((change - volume.probeIrradianceThreshold) / (3.f * volume.probeIrradianceThreshold)));
        }
        if (false)
    #else
        if (!rpf && RTXGIMaxComponent(probeIrradianceMean.rgb - result.rgb) > volume.probeIrradianceThreshold)
    #endif
        {
            // Lower the hysteresis when a large lighting change is detected
            hysteresis = max(0.f, hysteresis - 0.75f);
        }

        float deltaScale = 1.f;
    #if RTXGI_DDGI_BLEND_UNBIASED
        if (!rpf && abs(RTXGILinearRGBToLuminance(delta)) > volume.probeBrightnessThreshold)
    #else
        if (!rpf && RTXGILinearRGBToLuminance(delta) > volume.probeBrightnessThreshold)
    #endif
        {
            // Clamp the maximum per-update change in irradiance when a large brightness change is detected
            delta *= 0.25f;
            deltaScale = 0.25f;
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
    #if RTXGI_DDGI_BLEND_UNBIASED
        // The history blended in linear space (the encoding's gamma only for storage): a lerp of gamma encoded values
        // averages x^(1/gamma), and E[x^(1/gamma)]^gamma < E[x], so a long history (a high hysteresis) of noisy
        // samples settles darker than the irradiance it estimates (Jensen's inequality)
        {
            const float3 meanLinear = pow(max(probeIrradianceMean.rgb, 0.f), volume.probeIrradianceEncodingGamma);
            const float3 sampleLinear = pow(max(irradianceSample, 0.f), volume.probeIrradianceEncodingGamma);
            const float3 blended = meanLinear + (1.f - hysteresis) * deltaScale * (sampleLinear - meanLinear);
            lerpDelta = pow(max(blended, 0.f), 1.f / volume.probeIrradianceEncodingGamma) - probeIrradianceMean.rgb;
        }
    #endif
    #if RTXGI_DDGI_BLEND_UNBIASED
        // The format's smallest step either way (the original: only when darkening; rays per frame: none, the mean is
        // of a slice)
        if (!rpf) lerpDelta = min(max(c_threshold, abs(lerpDelta)), abs(delta)) * sign(lerpDelta);
    #else
        if (!rpf && RTXGIMaxComponent(result.rgb) < RTXGIMaxComponent(probeIrradianceMean.rgb))
        {
            lerpDelta = min(max(c_threshold, abs(lerpDelta)), abs(delta)) * sign(lerpDelta);
        }
    #endif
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
        g_DDGIBlendHysteresisFrames = max(1.f, scheduleTexel.z);
        g_DDGIBlendHysteresisOverride = scheduleTexel.w;
        // (z with bit 31: rays per frame, k in bits 0-8, the stride in 9-17, this frame's slice in 18-26)
        const uint rpfBits = asuint(scheduleTexel.z);
        if (rpfBits >> 31)
        {
            g_DDGIBlendRpf = uint3(rpfBits & 511u, (rpfBits >> 9) & 511u, (rpfBits >> 18) & 511u);
            g_DDGIBlendHysteresisFrames = 1.f;
        }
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
        g_DDGIBlendRayRotation = schedule.y == 0xFFFFFFFFu ? float4(0.f, 0.f, 0.f, 1.f) : DDGIGetScheduledRayRotation(probeIndex, schedule.y); // (~0: fixed rays)
    }
#if !RTXGI_DDGI_SM50
    if (!blend) return;
#endif

#if RTXGI_DDGI_BLEND_SHARED_MEMORY
    // Cooperatively load the ray radiance and hit distance values into shared memory and cooperatively compute probe ray directions
    LoadSharedMemory(probeIndex, GroupIndex, RayData, volume, blend);
#endif // RTXGI_DDGI_BLEND_SHARED_MEMORY

#if RTXGI_DDGI_SM50
    // Every thread reaches the sync: the texel as this thread leaves it goes to shared memory, and after the
    // sync a border texel takes its interior texel from there (not from the texture the pass writes)
    float4 texel = OutputRead[DispatchThreadID];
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

    GroupMemoryBarrierWithGroupSync();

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

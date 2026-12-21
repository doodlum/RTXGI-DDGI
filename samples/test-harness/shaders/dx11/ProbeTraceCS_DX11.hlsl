/*
* DDGI probe ray tracing as a Direct3D 11 compute shader (cs_5_0): the reference for a game integration.
*
* One dispatch per DDGI volume (cascade), a thread per ray: Dispatch(ceil(raysPerProbe / 32), probes per plane,
* planes). It traces the scene with the software ray tracing kernel (include/SWKernel.hlsl, the same file the
* test harness's Direct3D 12 path runs), shades the hit from the attributes baked per cluster triangle, lights
* it with shadow rays through the same kernel, adds the cascades' irradiance for further bounces, and writes the
* volume's ray data texture for the RTXGI SDK's blending, relocation and classification shaders.
*
* Everything is bound at a fixed register. Nothing is indexed dynamically; no textures are read at a hit.
* SW_NUM_VOLUMES (1 to 6, default 5) is the number of cascades, finest first.
*
*   t0  ByteAddressBuffer   top level (rewritten every frame)
*   t1  ByteAddressBuffer   BVH arena: nodes
*   t2  ByteAddressBuffer   BVH arena: triangles
*   t3  ByteAddressBuffer   baked attributes, 32 bytes per cluster triangle
*   t4  Texture2D           blue noise, 256 x 256
*   t5  StructuredBuffer    instance object to world transforms (3 rows)
*   t6  StructuredBuffer    lights (directional ones first)
*   t7  StructuredBuffer    the cascades' constants (DDGIVolumeDescGPUPacked), SW_NUM_VOLUMES elements
*   t8  Texture2DArray      the traced cascade's probe data (relocation offsets, classification states)
*   t9  Texture2DArray      passes 1 and 2: the traced cascade's probe schedule
*   t10 Texture2DArray      pass 2: hit cache 0        t11 Texture2DArray<uint4>  pass 2: hit cache 1
*   t12 Texture2DArray[SW_NUM_VOLUMES]   the cascades' probe irradiance
*   t18 Texture2DArray[SW_NUM_VOLUMES]   the cascades' probe distance
*   t24 Texture2DArray[SW_NUM_VOLUMES]   the cascades' probe data
*   u0  RWTexture2DArray    the traced cascade's ray data
*   u1  RWTexture2DArray    pass 1: hit cache 0        u2  RWTexture2DArray<uint4> pass 1: hit cache 1
*   u3  RWByteAddressBuffer SW_PERSISTENT=1: the ray counter (zeroed by the game before each dispatch), see CS
*   s0  SamplerState        bilinear, wrap
*   b0  constants           below
*
* SW_TRACE_PASS selects what the dispatch does:
*   0  every probe of the volume is traced (no schedule)
*   1  the prioritised schedule's traced probes (and its new ones): each ray is traced and its hit stored in the
*      hit cache
*   2  the schedule's lighting only probes: each ray's cached hit is lit again (shadow rays, the cascades'
*      irradiance) without tracing the probe ray. A ray with nothing cached is traced, and stays uncached until
*      its probe's next turn in pass 1: this pass cannot write the cache.
* Passes 1 and 2 are two dispatches over the same grid because Direct3D 11 cannot bind the hit cache as SRV and
* UAV at once (the harness's Direct3D 12 shader does both in one).
*
* Differences from the harness's shader (shaders/ddgi/ProbeTraceRGS.hlsl with include/Lighting.hlsl), by design:
* the schedule and hit cache 1 are read as unsigned integers (use UINT formats: a float format's loads need not
* keep the bits of a denormal or NaN pattern); one normal, the baked one, is shaded with and cached.
*
* Compile: fxc /T cs_5_0 /E CS /I <rtxgi-sdk>/shaders with the SDK's defines (RTXGI_COORDINATE_SYSTEM, ...).
* tools/check-sm50.sh compiles the three passes with vkd3d-compiler. None has been run.
*/

#ifndef HLSL
#define HLSL
#endif
#ifndef RTXGI_DDGI_RESOURCE_MANAGEMENT
#define RTXGI_DDGI_RESOURCE_MANAGEMENT 0
#endif
#ifndef RTXGI_DDGI_BINDLESS_RESOURCES
#define RTXGI_DDGI_BINDLESS_RESOURCES 0
#endif
#ifndef RTXGI_DDGI_SHADER_REFLECTION
#define RTXGI_DDGI_SHADER_REFLECTION 0
#endif
#ifndef RTXGI_DDGI_SM50
#define RTXGI_DDGI_SM50 1 // the SDK's ray stores write whole texels
#endif
#ifndef RTXGI_COORDINATE_SYSTEM
#define RTXGI_COORDINATE_SYSTEM 2 // right handed, Y up
#endif
#ifndef SW_NUM_VOLUMES
#define SW_NUM_VOLUMES 5
#endif
#ifndef SW_TRACE_PASS
#define SW_TRACE_PASS 0
#endif

// The cascades' probe textures, and the SDK's irradiance fetches from the one being read (a texture of an array
// is named by a literal in Shader Model 5.0: the fetches choose, and one copy of the irradiance function serves all)
Texture2DArray<float4> g_CascadeIrradiance[SW_NUM_VOLUMES] : register(t12);
Texture2DArray<float4> g_CascadeDistance[SW_NUM_VOLUMES]   : register(t18);
Texture2DArray<float4> g_CascadeProbeData[SW_NUM_VOLUMES]  : register(t24);
SamplerState           g_Bilinear                          : register(s0);
static uint g_Cascade = 0;

// One function per texture kind: the unrolled loop names each cascade's texture by a literal, as Shader Model 5.0
// needs. (Not a macro taking a macro's name: FXC's preprocessor cannot expand that.)
float4 SWFetchIrradiance(float3 uv)
{
    [unroll] for (uint i = 0; i < SW_NUM_VOLUMES; i++) if (g_Cascade == i) return g_CascadeIrradiance[i].SampleLevel(g_Bilinear, uv, 0);
    return float4(0.f, 0.f, 0.f, 0.f);
}
float4 SWFetchDistance(float3 uv)
{
    [unroll] for (uint i = 0; i < SW_NUM_VOLUMES; i++) if (g_Cascade == i) return g_CascadeDistance[i].SampleLevel(g_Bilinear, uv, 0);
    return float4(0.f, 0.f, 0.f, 0.f);
}
float4 SWFetchProbeData(uint3 coords)
{
    [unroll] for (uint i = 0; i < SW_NUM_VOLUMES; i++) if (g_Cascade == i) return g_CascadeProbeData[i].Load(int4(coords, 0));
    return float4(0.f, 0.f, 0.f, 0.f);
}
#define RTXGI_DDGI_FETCH_PROBE_IRRADIANCE(resources, uv)  SWFetchIrradiance(uv)
#define RTXGI_DDGI_FETCH_PROBE_DISTANCE(resources, uv)    SWFetchDistance(uv)
#define RTXGI_DDGI_FETCH_PROBE_DATA(resources, coords)    SWFetchProbeData(coords)

#include "../../../../rtxgi-sdk/shaders/ddgi/Irradiance.hlsl"
#include "../../../../rtxgi-sdk/shaders/ddgi/include/ProbeRayCommon.hlsl"

struct SWLight
{
    float3 position;      // point and spot lights
    uint   type;          // 0 directional, 1 spot, 2 point
    float3 direction;     // directional and spot lights: the way the light travels
    float  radius;        // point and spot lights: where the light ends
    float3 color;         // times power
    float  umbraAngle;    // spot lights
    float  penumbraAngle; // spot lights
    float3 pad;
};

struct SWInstanceTransform { float4 row0, row1, row2; }; // object to world

cbuffer SWTraceConstants : register(b0)
{
    float3 g_SkyRadiance;
    uint   g_FrameNumber;
    uint   g_NumLights;
    float  g_NormalBias;   // shadow rays start this far off the surface along its normal
    float  g_ViewBias;     // and end this far short of a spot or point light
    uint   g_VolumeIndex;  // the cascade this dispatch traces
};

ByteAddressBuffer                         g_Top        : register(t0);
ByteAddressBuffer                         g_Nodes      : register(t1);
ByteAddressBuffer                         g_Tris       : register(t2);
ByteAddressBuffer                         g_Attr       : register(t3);
Texture2D<float4>                         g_BlueNoise  : register(t4);
StructuredBuffer<SWInstanceTransform>     g_Instances  : register(t5);
StructuredBuffer<SWLight>                 g_Lights     : register(t6);
StructuredBuffer<DDGIVolumeDescGPUPacked> g_Volumes    : register(t7);
Texture2DArray<float4>                    g_ProbeData  : register(t8);
#if SW_TRACE_PASS != 0
Texture2DArray<uint4>                     g_Schedule   : register(t9);
#endif
#if SW_TRACE_PASS == 1
RWTexture2DArray<float4>                  g_Hit0       : register(u1);
RWTexture2DArray<uint4>                   g_Hit1       : register(u2);
#elif SW_TRACE_PASS == 2
Texture2DArray<float4>                    g_Hit0       : register(t10);
Texture2DArray<uint4>                     g_Hit1       : register(t11);
#endif
RWTexture2DArray<float4>                  g_RayData    : register(u0);

// The hit cache: hit 0 is the hit's position and distance (negative: a back face; -1e30: a miss; -3e30: nothing
// cached), hit 1 its albedo and emissive as halves and its normal as an octahedral 2 x 16 bits
uint  HitPackHalf2(float a, float b) { return f32tof16(a) | (f32tof16(b) << 16); }
float2 HitUnpackHalf2(uint u) { return float2(f16tof32(u & 0xFFFFu), f16tof32(u >> 16)); }

void HitStore(uint3 coords, float3 position, float hitT, float3 albedo, float3 emissive, float3 normal)
{
#if SW_TRACE_PASS == 1
    g_Hit0[coords] = float4(position, hitT);
    const uint2 oct = (uint2)round(saturate(DDGIGetOctahedralCoordinates(normalize(normal)) * 0.5f + 0.5f) * 65535.f);
    g_Hit1[coords] = uint4(HitPackHalf2(albedo.r, albedo.g), HitPackHalf2(albedo.b, emissive.r), HitPackHalf2(emissive.g, emissive.b), oct.x | (oct.y << 16));
#endif
}

// The kernel's bindings
static uint3 g_Launch;
static uint  g_DitherRay = 0; // the thread's rays so far
static uint  g_DitherHit = 0; // the ray's alpha tests so far

// Blue noise per ray, stepped along an R2 sequence per frame and per alpha test on the ray
float SWDither()
{
    const uint2 tile = uint2(g_Launch.x + 97u * g_DitherRay, g_Launch.y + 61u * (g_Launch.z + 7u * g_VolumeIndex));
    const float noise = g_BlueNoise.Load(int3(tile % 256u, 0)).r;
    return frac(noise + 0.7548776662f * float(g_FrameNumber & 1023u) + 0.5698402910f * float(g_DitherHit++));
}

#define SWK_TOP4(i)     asfloat(g_Top.Load4((i) * 16u))
#define SWK_NODE4(i)    asfloat(g_Nodes.Load4((i) * 16u))
#define SWK_TRI4(i)     asfloat(g_Tris.Load4((i) * 16u))
#define SWK_ATTR4(a)    g_Attr.Load4(a)
#define SWK_ATTR2(a)    g_Attr.Load2(a)
#define SWK_DITHER(tri) SWDither()
#ifndef SWK_ALPHA_MODE
#define SWK_ALPHA_MODE 1
#endif
#include "../include/SWKernel.hlsl"

SWKHit Trace(float3 origin, float3 direction, float tmin, float tmax, bool anyHit)
{
    g_DitherRay++;
    g_DitherHit = 0;
    return SWKTrace(origin, direction, tmin, tmax, anyHit);
}

static const float SW_PI = 3.14159265f;

// Finite, by the exponent's bits: FXC removes isfinite and isnan unless it compiles with /Gis
bool SWFinite(float3 v) { return all((asuint(v) & 0x7F800000u) != 0x7F800000u); }
bool SWFinite(float4 v) { return all((asuint(v) & 0x7F800000u) != 0x7F800000u); }

// A random number in [0, 1) per probe ray and frame
float SWRandom()
{
    uint h = g_Launch.x * 0x9E3779B9u ^ g_Launch.y * 0x85EBCA6Bu ^ (g_Launch.z + 131u * g_VolumeIndex) * 0xC2B2AE35u ^ g_FrameNumber * 0x27D4EB2Fu;
    h ^= h >> 16; h *= 0x7FEB352Du; h ^= h >> 15; h *= 0x846CA68Bu; h ^= h >> 16;
    return float(h >> 8) * (1.f / 16777216.f);
}

// What a spot or point light gives the surface with nothing in the way (the harness's include/Lighting.hlsl)
float3 LocalLightUnshadowed(SWLight light, float3 position, float3 normal, out float3 toLight, out float distance)
{
    toLight = light.position - position;
    distance = length(toLight);
    if (distance > light.radius) return float3(0.f, 0.f, 0.f);
    const float3 L = toLight / max(distance, 1e-6f);
    const float nol = max(dot(normal, L), 0.f);
    float attenuation = 1.f;
    if (light.type == 1)
    {
        const float cosTheta = saturate(dot(normalize(light.direction), -L));
        const float t = saturate((cosTheta - cos(light.umbraAngle)) / (cos(light.penumbraAngle) - cos(light.umbraAngle)));
        attenuation = t * t;
    }
    const float falloff = 1.f / pow(max(distance, 1.f), 2.f);
    const float window = pow(saturate(1.f - pow(distance / light.radius, 4.f)), 2.f);
    return light.color * (nol * attenuation * falloff * window);
}

// Direct diffuse light at a surface point, at a cost that does not grow with the number of lights: a shadow ray
// per directional light, and one for the spot and point lights together, to a light chosen in proportion to what
// each gives unshadowed, its part scaled by the inverse of its chance (an unbiased estimate: the probe's rays
// and history average its noise). u is a random number in [0, 1).
float3 DirectDiffuse(float3 position, float3 normal, float3 albedo, float u)
{
    const float3 origin = position + normal * g_NormalBias;
    float3 sum = 0.f;
    float total = 0.f, chosenWeight = 0.f;
    uint chosen = 0xFFFFFFFFu;
    for (uint i = 0; i < g_NumLights; i++)
    {
        const SWLight light = g_Lights[i];
        if (light.type == 0)
        {
            const float3 L = -normalize(light.direction);
            const float nol = dot(normal, L);
            if (nol > 0.f && !Trace(origin, L, 0.f, 1e27f, true).found) sum += light.color * nol;
            continue;
        }
        float3 toLight;
        float distance;
        const float3 unshadowed = LocalLightUnshadowed(light, position, normal, toLight, distance);
        const float weight = max(unshadowed.r, max(unshadowed.g, unshadowed.b));
        if (weight <= 0.f) continue;
        total += weight;
        const float chance = weight / total;
        if (u < chance) { chosen = i; chosenWeight = weight; u = u / chance; }
        else u = (u - chance) / max(1.f - chance, 1e-6f);
    }
    if (chosen != 0xFFFFFFFFu)
    {
        const SWLight light = g_Lights[chosen];
        float3 toLight;
        float distance;
        const float3 unshadowed = LocalLightUnshadowed(light, position, normal, toLight, distance);
        if (!Trace(origin, toLight / max(distance, 1e-6f), 0.f, distance - g_ViewBias, true).found) sum += unshadowed * (total / chosenWeight);
    }
    return sum * albedo / SW_PI;
}

// Irradiance at a point from the cascades, from the first one given, finest first: each takes what its blend
// weight allows of what finer ones left
float3 CascadesIrradiance(float3 position, float3 normal, float3 rayDirection, uint first, bool surface, out float remaining)
{
    float3 sum = 0.f;
    remaining = 1.f;
    // (the SDK's function reads its textures through the fetches above: the structure's are not used)
    DDGIVolumeResources resources;
    resources.probeIrradiance = g_CascadeIrradiance[0];
    resources.probeDistance = g_CascadeDistance[0];
    resources.probeData = g_CascadeProbeData[0];
    resources.bilinearSampler = g_Bilinear;
    [loop] for (uint cascade = first; cascade < SW_NUM_VOLUMES; cascade++)
    {
        const DDGIVolumeDescGPUPacked packedVolume = g_Volumes[cascade];
        const DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(packedVolume);
        float weight = (remaining > 0.f) ? DDGIGetVolumeBlendWeight(position, volume) : 0.f;
        g_Cascade = cascade;
        // A point in open space (a ray's end): only as far as the probes around it have light to give. Where they
        // are all inactive, the next cascade, and in the end the sky, has it.
        if (weight > 0.f && !surface) weight *= DDGIGetVolumeActiveWeight(position, volume, resources);
        if (weight > 0.f)
        {
            float3 bias = float3(0.f, 0.f, 0.f);
            if (surface) bias = DDGIGetSurfaceBias(normal, rayDirection, volume);
            sum += (remaining * weight) * DDGIGetVolumeIrradiance(position, bias, normal, volume, resources);
            remaining *= (1.f - weight);
        }
    }
    return sum;
}

// A front face hit's radiance toward the probe: emissive, direct light, and the cascades' irradiance for further
// bounces (a hit outside the ray's own cascade is lit by the coarser ones)
float3 HitRadiance(float3 position, float3 normal, float3 albedo, float3 emissive, float3 rayDirection, float u)
{
    float remaining;
    const float3 irradiance = CascadesIrradiance(position, normal, rayDirection, 0, true, remaining);
    return emissive + DirectDiffuse(position, normal, albedo, u) + (min(albedo, float3(0.9f, 0.9f, 0.9f)) / SW_PI) * irradiance;
}

// What a ray that ended without a hit brings back: a cascade's rays end at its width, and what lies beyond is the
// coarser cascades' (their irradiance at the ray's end for a surface facing back along the ray, as radiance),
// then the sky
float3 MissRadiance(float3 origin, float3 rayDirection, float rayLength)
{
    float remaining;
    const float3 irradiance = CascadesIrradiance(origin + rayDirection * rayLength, rayDirection, rayDirection, g_VolumeIndex + 1u, false, remaining);
    // (the ray data's radiance is 10 bits a channel of 0 to 1, stored without a clamp)
    return saturate(irradiance / SW_PI + remaining * g_SkyRadiance);
}

// One probe ray: launch is (ray, probe in its plane, plane), as a thread of the thread-per-ray dispatch
void TraceProbeRay(uint3 launch)
{
    g_Launch = launch;
    const DDGIVolumeDescGPUPacked packedVolume = g_Volumes[g_VolumeIndex];
    const DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(packedVolume);

    const int rayIndex = launch.x;
    if (rayIndex >= volume.probeNumRays) return;
    const int probesPerPlane = DDGIGetProbesPerPlane(volume.probeCounts);
    int probeIndex = (int(launch.z) * probesPerPlane) + int(launch.y);
    const float3 probeCoords = DDGIGetProbeCoords(probeIndex, volume);
    probeIndex = DDGIGetScrollingProbeIndex(probeCoords, volume);
    const uint3 outputCoords = DDGIGetRayDataTexelCoords(rayIndex, probeIndex, volume);

    // What the schedule has this probe do this frame, and its own ray rotation
    float4 rayRotation = volume.probeRayRotation;
#if SW_TRACE_PASS != 0
    {
        const uint2 schedule = g_Schedule[DDGIGetProbeTexelCoords(probeIndex, volume)].xy;
    #if SW_TRACE_PASS == 1
        if (schedule.x != RTXGI_DDGI_PROBE_SCHEDULE_TRACE && schedule.x != RTXGI_DDGI_PROBE_SCHEDULE_NEW) return;
    #else
        if (schedule.x != RTXGI_DDGI_PROBE_SCHEDULE_RELIGHT) return;
    #endif
        rayRotation = DDGIGetScheduledRayRotation(probeIndex, schedule.y);
    }
#endif

    // An inactive probe only traces its fixed rays (those that classify and relocate it)
    const float probeState = DDGILoadProbeState(probeIndex, g_ProbeData, volume);
    if (probeState == RTXGI_DDGI_PROBE_STATE_INACTIVE && rayIndex >= RTXGI_DDGI_NUM_FIXED_RAYS)
    {
        HitStore(outputCoords, 0.f, -3e30f, 0.f, 0.f, float3(0.f, 1.f, 0.f)); // nothing cached: a relight after it wakes traces the ray
        return;
    }

    const float3 origin = DDGIGetProbeWorldPosition(probeCoords, volume, g_ProbeData);
    const float3 direction = DDGIGetProbeRayDirection(rayIndex, volume, rayRotation);

    // A NaN or infinite probe position (relocation) or direction must not reach the traversal: its loop may not end
    if (!SWFinite(origin) || !SWFinite(direction))
    {
        DDGIStoreProbeRayMiss(g_RayData, outputCoords, volume, saturate(g_SkyRadiance));
        HitStore(outputCoords, 0.f, -3e30f, 0.f, 0.f, float3(0.f, 1.f, 0.f));
        return;
    }

    const bool fixedRay = (volume.probeRelocationEnabled || volume.probeClassificationEnabled) && rayIndex < RTXGI_DDGI_NUM_FIXED_RAYS;
    const float lightRandom = SWRandom();

#if SW_TRACE_PASS == 2
    // Lighting only: the hit the ray found when it was traced, lit again. The fixed rays keep their texels.
    if (fixedRay) return;
    {
        const float4 hit0 = g_Hit0[outputCoords];
        if (hit0.w > -2e30f && SWFinite(hit0))
        {
            if (hit0.w < -1e29f)
            {
                DDGIStoreProbeRayMiss(g_RayData, outputCoords, volume, MissRadiance(origin, direction, volume.probeMaxRayDistance));
                return;
            }
            if (hit0.w < 0.f)
            {
                DDGIStoreProbeRayBackfaceHit(g_RayData, outputCoords, volume, -hit0.w);
                return;
            }
            const uint4 hit1 = g_Hit1[outputCoords];
            const float2 ag = HitUnpackHalf2(hit1.x), be = HitUnpackHalf2(hit1.y), gb = HitUnpackHalf2(hit1.z);
            const float3 cachedNormal = DDGIGetOctahedralDirection(float2(hit1.w & 0xFFFFu, hit1.w >> 16) / 65535.f * 2.f - 1.f);
            const float3 relit = HitRadiance(hit0.xyz, cachedNormal, float3(ag, be.x), float3(be.y, gb), direction, lightRandom);
            if (SWFinite(relit))
            {
                DDGIStoreProbeRayFrontfaceHit(g_RayData, outputCoords, volume, saturate(relit), hit0.w);
                return;
            }
        }
    }
#endif

    const SWKHit hit = Trace(origin, direction, 0.f, volume.probeMaxRayDistance, false);
    if (!hit.found)
    {
        // (a fixed ray's radiance is never blended, and an inactive probe traces no others: it does not pay for the
        // light past its end)
        float3 missRadiance = saturate(g_SkyRadiance);
        if (!fixedRay) missRadiance = MissRadiance(origin, direction, volume.probeMaxRayDistance);
        DDGIStoreProbeRayMiss(g_RayData, outputCoords, volume, missRadiance);
        HitStore(outputCoords, 0.f, -1e30f, 0.f, 0.f, float3(0.f, 1.f, 0.f));
        return;
    }
    if (!hit.front)
    {
        DDGIStoreProbeRayBackfaceHit(g_RayData, outputCoords, volume, hit.t);
        HitStore(outputCoords, 0.f, -max(hit.t, 1e-6f), 0.f, 0.f, float3(0.f, 1.f, 0.f));
        return;
    }
    if (fixedRay)
    {
        DDGIStoreProbeRayFrontfaceHit(g_RayData, outputCoords, volume, hit.t);
        return;
    }

    // The surface, from the triangle's baked attributes
    const SWKSurface surface = SWKShade(hit);
    const SWInstanceTransform transform = g_Instances[hit.instance];
    float3 normal = float3(dot(transform.row0.xyz, surface.normal), dot(transform.row1.xyz, surface.normal), dot(transform.row2.xyz, surface.normal));
    normal = (dot(normal, normal) > 1e-12f) ? normalize(normal) : normalize(hit.normal);
    const float3 position = origin + direction * hit.t;

    const float3 radiance = HitRadiance(position, normal, surface.albedo, surface.emissive, direction, lightRandom);
    DDGIStoreProbeRayFrontfaceHit(g_RayData, outputCoords, volume, saturate(radiance), hit.t);
    HitStore(outputCoords, position, hit.t, surface.albedo, surface.emissive, normal);
}

#ifndef SW_PERSISTENT
#define SW_PERSISTENT 0
#endif

#if SW_PERSISTENT
// Persistent threads (docs/GameIntegration.md 11.1: 1 to 12% of the trace in the harness, the same images). Each
// thread takes its next ray from the counter until the volume's rays are gone. The game zeroes the counter (its
// first word) before each dispatch, and dispatches only enough groups to fill the GPU (for example
// min(ceil(rays / 32), 4096)). A plain atomic: no wave operations, legal in cs_5_0.
RWByteAddressBuffer g_RayCounter : register(u3);

[numthreads(32, 1, 1)]
void CS(uint3 unused : SV_DispatchThreadID)
{
    const DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(g_Volumes[g_VolumeIndex]);
    const uint numRays = uint(volume.probeNumRays);
    const uint probesPerPlane = uint(DDGIGetProbesPerPlane(volume.probeCounts));
    const uint total = numRays * uint(volume.probeCounts.x * volume.probeCounts.y * volume.probeCounts.z);
    [loop] for (uint taken = 0; taken < 0x100000u; taken++) // (bounded: FXC aborts on an endless loop here)
    {
        uint ray;
        g_RayCounter.InterlockedAdd(0, 1, ray);
        if (ray >= total) return;
        const uint probe = ray / numRays;
        g_DitherRay = 0; g_DitherHit = 0;
        TraceProbeRay(uint3(ray % numRays, probe % probesPerPlane, probe / probesPerPlane));
    }
}
#else
// A thread per ray: Dispatch(ceil(raysPerProbe / 32), probes per plane, planes)
[numthreads(32, 1, 1)]
void CS(uint3 launch : SV_DispatchThreadID)
{
    TraceProbeRay(launch);
}
#endif

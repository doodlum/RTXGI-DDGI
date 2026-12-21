/*
* Software ray tracing: runs one of the sample's DXR ray generation shaders as a compute shader.
*
* TraceRay walks a TinyBVH CWBVH8 built on the CPU over every scene tri in world space
* (see Direct3D12.cpp, CreateSoftwareRT) and calls the pass's any hit, closest hit and miss
* shaders as functions. The ray tracing intrinsics they use become macros over static state.
*
* Compiled as cs_6_6 with these defines:
*   SW_RGS_FILE   the ray generation shader file, as a quoted path relative to this file
*   SW_RAYGEN     its entry point
*   SW_CHS        closest hit entry point (from CHS.hlsl)
*   SW_AHS        any hit entry point (from AHS.hlsl)
*   SW_MISS       miss entry point (from Miss.hlsl)
*   SW_GROUP_X/Y  thread group size
*/

#define RTXGI_SOFTWARE_RT 1

#ifndef SW_GROUP_X
#define SW_GROUP_X 8
#endif
#ifndef SW_GROUP_Y
#define SW_GROUP_Y 8
#endif

// ---[ Software ray tracing state ]---

struct SWConstants
{
    uint3 dims;         // DispatchRaysDimensions()
    uint  nodesIndex;   // ByteAddrBuffer[] index of the CWBVH8 nodes; the triangles are the next one
};
ConstantBuffer<SWConstants> SWConst : register(b0, space2);

// SWConst.nodesIndex: the CWBVH8's ByteAddrBuffer[] index in its low 24 bits; a ray tracing proxy level in bits
// 24-27 (for its bakes), the proxy's (or the cluster cut's) second BVH set in bit 30.
#define SW_NODES  (SWConst.nodesIndex & 0xFFFFFFu)
#define SW_LEVEL  ((SWConst.nodesIndex >> 24) & 0xFu)
#define SW_SETB   ((SWConst.nodesIndex >> 30) & 1u)
// The proxy's buffers start SW_PROXY_OFFSET slots after the full TinyBVH's (SoftwareRT_D3D12.cpp): its two BVH
// sets (nodes, triangles each), then per level 3 slots: vertices, indices, one unused
// Dithered alpha (SWProxyDitherAHS): blue noise thresholds; 0 for the hashed white noise ones
#ifndef SW_DITHER_BLUE_NOISE
#define SW_DITHER_BLUE_NOISE 1
#endif
#define SW_PROXY_OFFSET 21u
#if SW_PROXY
#define SW_PROXY_ROOT (SW_NODES - 2u * SW_SETB)
#elif SW_CLUSTER_FLAT
// Cluster LOD's one BVH over the cut (ClusterBVH_D3D12.cpp, UpdateClusterSingleBVH): its 2 sets from slot 36
#define SW_PROXY_ROOT (SW_NODES - 36u - 2u * SW_SETB)
#else
#define SW_PROXY_ROOT (SW_NODES + SW_PROXY_OFFSET)
#endif

struct SWHitState
{
    uint     instanceIndex;
    uint     instanceID;
    uint     geometryIndex;
    uint     primitiveIndex;
    uint     hitKind;
    float    t;
    float3x4 objectToWorld;
};

static uint3      g_SWLaunch;
// (RTXGI_SW_LINES, list mode 3: the launch is a line of probes along a lattice ray (x: the line, ProbeTraceRGS.hlsl's
// ProbeLineGen), not a probe's ray)
static bool       g_SWLineMode = false;
// (RTXGI_SW_SEGMENTS: the slot header's word 6, the pass of the segment trace: 1 a probe ray's segment to the next probe on
// its lattice line, 2 the ray's result from the segments ahead; 0 the plain trace)
static uint       g_SWSegmentPass = 0u;
#define SW_HAS_LINES 1
static uint       g_SWVolumeOffset = 0; // SW_MERGED_VOLUMES: the volume of this thread, past the root constants' one
static RayDesc    g_SWRay;
static SWHitState g_SWHit;
static bool       g_SWIgnore;
static bool       g_SWEndSearch;
static float2     g_SWBary;     // the last hit's barycentrics
static float3     g_SWNormal;   // the last hit's geometric normal, on its front face side (world space)
static uint       g_SWDitherRay = 0; // the thread's rays so far, so its rays' dithered alpha tests draw apart
static uint       g_SWDitherHit = 0; // the ray's any hit invocations so far
static bool       g_SWHitInstance = false; // the last trace hit a moving instance (not in the static caches)
static uint       g_SWHitCluster = 0xFFFFFFFFu; // cluster LOD: the last hit's cluster (its record's index)

#define DispatchRaysIndex()       g_SWLaunch
#define DispatchRaysDimensions()  SWConst.dims
#define InstanceIndex()           g_SWHit.instanceIndex
#define InstanceID()              g_SWHit.instanceID
#define GeometryIndex()           g_SWHit.geometryIndex
#define PrimitiveIndex()          g_SWHit.primitiveIndex
#define HitKind()                 g_SWHit.hitKind
#define RayTCurrent()             g_SWHit.t
#define WorldRayOrigin()          g_SWRay.Origin
#define WorldRayDirection()       g_SWRay.Direction
#define ObjectToWorld3x4()        g_SWHit.objectToWorld
#define IgnoreHit()               { g_SWIgnore = true; return; }
#define AcceptHitAndEndSearch()   { g_SWEndSearch = true; return; }

// ---[ Hit and miss shaders, as functions ]---

#include "include/Descriptors.hlsl"
#include "include/RayTracing.hlsl"
#include "CHS.hlsl"
#include "AHS.hlsl"
#include "Miss.hlsl"

// SW_DX11: cluster LOD's rays read the scene through these fixed registers only, as Direct3D 11 binds resources
// (second views of the same buffers, Direct3D12.cpp); otherwise through the bindless arrays
#ifndef SW_DX11
#define SW_DX11 0
#endif
#if SW_DX11
ByteAddressBuffer SWFixedTop   : register(t0, space5);
ByteAddressBuffer SWFixedNodes : register(t1, space5);
ByteAddressBuffer SWFixedTris  : register(t2, space5);
ByteAddressBuffer SWFixedAttr  : register(t3, space5);
Texture2D<float4> SWFixedNoise : register(t4, space5);
#define SW_BLUE_NOISE SWFixedNoise
#else
#define SW_BLUE_NOISE GetTex2D(BLUE_NOISE_INDEX)
#endif

void SWNoAnyHit(inout PackedPayload payload, BuiltInTriangleIntersectionAttributes attrib) {}

#include "include/Proxy.hlsl"

// A threshold in [0, 1) for a stochastic alpha test: a new one for every any hit invocation on a ray
float SWDitherThreshold(uint level, uint tri)
{
#if SW_DITHER_BLUE_NOISE
    // Blue noise per ray (its launch, volume and ray count offset the 256 x 256 tile), stepped along an R2 sequence
    // per frame and per any hit invocation on the ray: neighbouring rays' thresholds spread evenly over [0, 1)
    const uint2 tile = uint2(g_SWLaunch.x + 97u * g_SWDitherRay, g_SWLaunch.y + 61u * (g_SWLaunch.z + 7u * g_SWVolumeOffset));
    const float noise = SW_BLUE_NOISE.Load(int3(tile % 256u, 0)).r;
    return frac(noise + 0.7548776662f * float(GetGlobalConst(app, frameNumber) & 1023u) + 0.5698402910f * float(g_SWDitherHit++));
#else
    uint h = g_SWLaunch.x * 0x9E3779B9u ^ g_SWLaunch.y * 0x85EBCA6Bu ^ (g_SWLaunch.z + 131u * g_SWVolumeOffset) * 0xC2B2AE35u;
    h ^= GetGlobalConst(app, frameNumber) * 0x27D4EB2Fu ^ (g_SWDitherRay * 0x165667B1u) ^ (tri * 0x2545F491u + level);
    h ^= h >> 16; h *= 0x7FEB352Du; h ^= h >> 15; h *= 0x846CA68Bu; h ^= h >> 16;
    return float(h >> 8) * (1.f / 16777216.f);
#endif
}

#if SW_PROXY
// ---[ The ray tracing proxy (SoftwareRT_D3D12.cpp): SWConst.nodesIndex is its CWBVH8 ]---
// Its triangles are all opaque. A hit's InstanceIndex() is the proxy tri, GeometryIndex() its material.

// Dithered alpha testing (app.proxyAlphaDither): an alpha tested proxy tri keeps its full size and is hit
// with its baked coverage (the share of it that passes the alpha test) as probability, from a hash of the ray, the
// tri and the frame. Across a probe's rays and frames, foliage then blocks light by its average opacity.
// Opaque triangles never come here.
void SWProxyDitherAHS(inout PackedPayload packedPayload, BuiltInTriangleIntersectionAttributes attrib)
{
    const uint level = PrimitiveIndex(), tri = InstanceIndex();
    const uint3 idx = ProxyLoadIndices(level, tri);
    const float coverage = asfloat(ByteAddrBuffer[NonUniformResourceIndex(PROXY_LEVEL_BUFFERS(level))].Load(idx.x * PROXY_VERTEX_BYTES + 44));
    if (SWDitherThreshold(level, tri) >= coverage) IgnoreHit();
}

// Closest hit: the baked vertex albedo and the vertex normals, interpolated
void SWProxyCHS(inout PackedPayload packedPayload, BuiltInTriangleIntersectionAttributes attrib)
{
    // The proxy's BVH holds each level's triangles in its clipmap shell: InstanceIndex() is the tri in its
    // level, PrimitiveIndex() the level
    const uint level = PrimitiveIndex();
    const uint3 idx = ProxyLoadIndices(level, InstanceIndex());
    const ProxyVertex v0 = ProxyLoadVertex(level, idx.x), v1 = ProxyLoadVertex(level, idx.y), v2 = ProxyLoadVertex(level, idx.z);
    const float3 b = float3(1.f - attrib.barycentrics.x - attrib.barycentrics.y, attrib.barycentrics.x, attrib.barycentrics.y);

    Payload payload = (Payload)0;
    payload.hitT = RayTCurrent();
    payload.hitKind = HitKind();
    payload.worldPosition = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
    float3 normal = v0.normal * b.x + v1.normal * b.y + v2.normal * b.z;
    payload.normal = (dot(normal, normal) > 1e-12f) ? normalize(normal) : g_SWNormal;
    payload.shadingNormal = payload.normal;
    payload.albedo = v0.albedo * b.x + v1.albedo * b.y + v2.albedo * b.z;
    payload.emissive = v0.emissive * b.x + v1.emissive * b.y + v2.emissive * b.z; // baked into the vertices too
    payload.opacity = 1.f;
    payload.roughness = 1.f;
    packedPayload = PackPayload(payload);
}

// Closest hit on a moving instance (its own object space BLAS): the mesh's vertex normals and its material's
// albedo and emissive (vertex albedo for moving meshes is their material's; textured ones would need a bake)
void SWInstanceCHS(inout PackedPayload packedPayload, BuiltInTriangleIntersectionAttributes attrib)
{
    GeometryData geometry;
    GetGeometryData(InstanceID(), GeometryIndex(), geometry);
    Vertex vertices[3];
    LoadVertices(InstanceID(), PrimitiveIndex(), geometry, vertices);
    const Vertex v = InterpolateVertex(vertices, float3(1.f - attrib.barycentrics.x - attrib.barycentrics.y, attrib.barycentrics.x, attrib.barycentrics.y));

    Payload payload = (Payload)0;
    payload.hitT = RayTCurrent();
    payload.hitKind = HitKind();
    payload.worldPosition = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
    const float3 normal = mul(ObjectToWorld3x4(), float4(v.normal, 0.f)).xyz;
    payload.normal = (dot(normal, normal) > 1e-12f) ? normalize(normal) : g_SWNormal;
    payload.shadingNormal = payload.normal;
    const Material material = GetMaterial(geometry);
    payload.albedo = material.albedo;
    payload.emissive = material.emissiveColor;
    payload.opacity = 1.f;
    payload.roughness = 1.f;
    packedPayload = PackPayload(payload);
}
#define SW_INSTANCE_CHS SWInstanceCHS
#else
#define SW_INSTANCE_CHS SW_CHS // the full detail passes' hit shaders take instances as the hardware path does
#endif

// ---[ CWBVH8 traversal ]---
// After TinyBVH's traverse_cwbvh.cl and Capsaicin GI-1's tiny_traversal.hlsl.
// A tri is three float4: (v2 - v0, instance index), (v1 - v0, geometry index and flags), (v0, primitive index).

#define SW_STACK_SIZE 48
#define SW_GEOMETRY_OPAQUE   0x80000000u
#define SW_GEOMETRY_MIRRORED 0x40000000u
#define SW_GEOMETRY_INDEX    0x3FFFFFFFu

float4 SWNode(uint i) { return asfloat(ByteAddrBuffer[SW_NODES].Load4(i * 16)); }
float4 SWTri(uint i) { return asfloat(ByteAddrBuffer[SW_NODES + 1].Load4(i * 16)); }

float4 SWUnpackQ8x4(const uint w)
{
    const uint m = 0x007F8000u, b = 0x3F800000u; // mantissa slot 22..15, exponent 0
    return asfloat((uint4(w << 15, w << 7, w >> 1, w >> 9) & m) | b);
}

// Slab test of 4 of the 8 children of a node; returns their bits in the hit mask.
uint SWChildHits(const uint meta4, const uint octinv4,
    const float4 lox4, const float4 hix4, const float4 loy4, const float4 hiy4, const float4 loz4, const float4 hiz4,
    const float3 idir, const float3 orig, const float tmin, const float tmax)
{
    const uint is_inner4 = (meta4 & (meta4 << 1)) & 0x10101010u;
    const uint inner_mask4 = (is_inner4 << 4) - (is_inner4 >> 4);
    const uint bit_index4 = (meta4 ^ (octinv4 & inner_mask4)) & 0x1F1F1F1Fu;
    const uint child_bits4 = (meta4 >> 5) & 0x07070707u;
    const float4 tmin4 = max(max(max(mad(lox4, idir.x, orig.x), mad(loy4, idir.y, orig.y)), mad(loz4, idir.z, orig.z)), tmin);
    const float4 tmax4 = min(min(min(mad(hix4, idir.x, orig.x), mad(hiy4, idir.y, orig.y)), mad(hiz4, idir.z, orig.z)), tmax);
    uint hitmask = 0;
    [unroll] for (uint i = 0; i < 4; i++) if (tmin4[i] <= tmax4[i])
        hitmask |= ((child_bits4 >> (i * 8)) & 255u) << ((bit_index4 >> (i * 8)) & 31u);
    return hitmask;
}

// A hit on the scene's own triangles (the full TinyBVH, and the rasterized visibility)
void SWSetHitFull(uint instanceIndex, uint geometry, uint primitiveIndex, float t, bool frontFace)
{
    TLASInstance instance = TLASInstances[instanceIndex];
    g_SWHit.instanceIndex = instanceIndex;
    g_SWHit.instanceID = instance.instanceID24_Mask8 & 0xFFFFFF;
    g_SWHit.objectToWorld = instance.transform;
    g_SWHit.geometryIndex = geometry & SW_GEOMETRY_INDEX;
    g_SWHit.primitiveIndex = primitiveIndex;
    g_SWHit.hitKind = frontFace ? HIT_KIND_TRIANGLE_FRONT_FACE : HIT_KIND_TRIANGLE_BACK_FACE;
    g_SWHit.t = t;
}

// A hit found by traversal: with SW_PROXY on the proxy, which is in world space and has no instances
void SWSetHit(uint instanceIndex, uint geometry, uint primitiveIndex, float t, bool frontFace)
{
#if SW_PROXY
    g_SWHit.instanceIndex = instanceIndex;
    g_SWHit.instanceID = 0;
    g_SWHit.objectToWorld = float3x4(1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f);
    g_SWHit.geometryIndex = geometry & SW_GEOMETRY_INDEX;
    g_SWHit.primitiveIndex = primitiveIndex;
    g_SWHit.hitKind = frontFace ? HIT_KIND_TRIANGLE_FRONT_FACE : HIT_KIND_TRIANGLE_BACK_FACE;
    g_SWHit.t = t;
#else
    SWSetHitFull(instanceIndex, geometry, primitiveIndex, t, frontFace);
#endif
}

// ---[ Moving instances (SoftwareRT_D3D12.cpp, CreateSoftwareInstances) ]---
// Their buffers follow the proxy's: BLAS nodes, BLAS triangles (CWBVH8s in object space, sharing the two), and the
// top level, rewritten every frame: a header (node count, instance count), 2 float4s per node (min, first child or
// instance; max, instance count: 0 for an interior node, whose children are first and first + 1), then 4 per
// instance (world to object rows; BLAS root node, instance index, mirrored).
#define SW_INSTANCE_SLOT      27u
float4 SWTop(uint i) { return asfloat(ByteAddrBuffer[SW_PROXY_ROOT + SW_INSTANCE_SLOT + 2u].Load4(i * 16)); }
float4 SWInstNode(uint i) { return asfloat(ByteAddrBuffer[SW_PROXY_ROOT + SW_INSTANCE_SLOT].Load4(i * 16)); }
float4 SWInstTri(uint i) { return asfloat(ByteAddrBuffer[SW_PROXY_ROOT + SW_INSTANCE_SLOT + 1u].Load4(i * 16)); }

#define SW_CLUSTER_SLOT       30u
float4 SWBufferLoad4(uint buffer, uint i) { return asfloat(ByteAddrBuffer[buffer].Load4(i * 16)); }

struct SWInstanceHit
{
    bool   found;
    uint   extra;          // the triangle's first w (a cluster's index)
    uint   instanceIndex;
    uint   geometry;
    uint   primitive;
    float2 bary;
    bool   front;
    float3 normal;  // world space, unnormalized
};

// An instance's BLAS, walked in its object space (O, D: the ray there, same t). Its triangles are taken as opaque.
// Returns whether it hit.
bool SWClusterAlphaPass(uint meshIndex, uint geometry, uint tri, float2 bary);

// cell: a cluster LOD cell's BVH (ClusterBVH_D3D12.cpp), in world space: each triangle has its own instance (its
// first w) and mirroring, and is alpha tested as that instance's mesh.
bool SWTraceBLAS(uint nodesBuffer, uint trisBuffer, uint meshForAlpha, uint root, uint instanceIndex, bool mirrored, float3 O, float3 D, float tmin, inout float tmax, bool acceptFirst, float3x3 w2o, inout SWInstanceHit hit, bool cell = false)
{
    const float3 rD = clamp(rcp(D), -1e27f, 1e27f);
    bool found = false;
    uint stack[SW_STACK_SIZE];
    uint stackPtr = 0;
    const uint octinv4 = (7 - ((D.x < 0 ? 4 : 0) | (D.y < 0 ? 2 : 0) | (D.z < 0 ? 1 : 0))) * 0x1010101u;
    const float3 rDs = rD * 256.0f;
    uint2 ngroup = uint2(root, 0x80000000u), tgroup = uint2(0, 0);
    uint parentNode = root;
    [loop] while (true)
    {
        const uint imask = ngroup.y;
        const uint child_bit_index = firstbithigh(ngroup.y);
        const uint child_node_base_index = ngroup.x;
        ngroup.y &= ~(1u << child_bit_index);
        if (ngroup.y > 0x00FFFFFFu && stackPtr < SW_STACK_SIZE) stack[stackPtr++] = (parentNode << 8) | (ngroup.y >> 24);
        {
            const uint slot_index = (child_bit_index - 24) ^ (octinv4 & 255);
            const uint relative_index = countbits(imask & ~(0xFFFFFFFFu << slot_index));
            const uint nodeIndex = child_node_base_index + relative_index;
            const uint child_node_index = nodeIndex * 5;
            const float4 n0 = SWBufferLoad4(nodesBuffer, child_node_index + 0), n1 = SWBufferLoad4(nodesBuffer, child_node_index + 1);
            const float4 n2 = SWBufferLoad4(nodesBuffer, child_node_index + 2), n3 = SWBufferLoad4(nodesBuffer, child_node_index + 3);
            const float4 n4 = SWBufferLoad4(nodesBuffer, child_node_index + 4);
            const uint e4 = asuint(n0.w);
            parentNode = nodeIndex;
            ngroup.x = asuint(n1.x);
            tgroup = uint2(asuint(n1.y), 0);
            const float3 idir = float3(asfloat((e4 & 255) << 23) * rDs.x,
                asfloat(((e4 >> 8) & 255) << 23) * rDs.y, asfloat(((e4 >> 16) & 255) << 23) * rDs.z);
            const float3 orig = (n0.xyz - O) * rD - idir;
            uint hitmask = SWChildHits(asuint(n1.z), octinv4,
                SWUnpackQ8x4(asuint(rD.x < 0 ? n3.z : n2.x)), SWUnpackQ8x4(asuint(rD.x < 0 ? n2.x : n3.z)),
                SWUnpackQ8x4(asuint(rD.y < 0 ? n4.x : n2.z)), SWUnpackQ8x4(asuint(rD.y < 0 ? n2.z : n4.x)),
                SWUnpackQ8x4(asuint(rD.z < 0 ? n4.z : n3.x)), SWUnpackQ8x4(asuint(rD.z < 0 ? n3.x : n4.z)),
                idir, orig, tmin, tmax);
            hitmask |= SWChildHits(asuint(n1.w), octinv4,
                SWUnpackQ8x4(asuint(rD.x < 0 ? n3.w : n2.y)), SWUnpackQ8x4(asuint(rD.x < 0 ? n2.y : n3.w)),
                SWUnpackQ8x4(asuint(rD.y < 0 ? n4.y : n2.w)), SWUnpackQ8x4(asuint(rD.y < 0 ? n2.w : n4.y)),
                SWUnpackQ8x4(asuint(rD.z < 0 ? n4.w : n3.y)), SWUnpackQ8x4(asuint(rD.z < 0 ? n3.y : n4.w)),
                idir, orig, tmin, tmax);
            ngroup.y = (hitmask & 0xFF000000u) | (e4 >> 24);
            tgroup.y = hitmask & 0x00FFFFFFu;
        }
        while (tgroup.y != 0)
        {
            const uint triangleIndex = firstbithigh(tgroup.y);
            const uint triAddr = tgroup.x + triangleIndex * 3;
            tgroup.y -= 1u << triangleIndex;
            const float4 t0 = SWBufferLoad4(trisBuffer, triAddr), t1 = SWBufferLoad4(trisBuffer, triAddr + 1), t2 = SWBufferLoad4(trisBuffer, triAddr + 2);
            const float3 e1 = t0.xyz, e2 = t1.xyz;
            const float3 r = cross(D, e1);
            const float a = dot(e2, r);
            const float f = 1 / a;
            const float3 s = O - t2.xyz;
            const float u = f * dot(s, r);
            const float3 q = cross(s, e2);
            const float v = f * dot(D, q);
            if (!(u >= 0 && v >= 0 && u + v <= 1)) continue;
            const float d = f * dot(e1, q);
            if (!(d >= tmin && d < tmax)) continue;
            if (cell)
            {
                if ((asuint(t1.w) & SW_GEOMETRY_OPAQUE) == 0 && !SWClusterAlphaPass(TLASInstances[asuint(t0.w)].instanceID24_Mask8 & 0xFFFFFF, asuint(t1.w) & SW_GEOMETRY_INDEX, asuint(t2.w), float2(u, v))) continue;
                mirrored = (asuint(t1.w) & SW_GEOMETRY_MIRRORED) != 0;
            }
            else if (meshForAlpha != 0xFFFFFFFFu && (asuint(t1.w) & SW_GEOMETRY_OPAQUE) == 0 && !SWClusterAlphaPass(meshForAlpha, asuint(t1.w) & SW_GEOMETRY_INDEX, asuint(t2.w), float2(u, v))) continue;
            found = true;
            tmax = d;
            hit.found = true;
            hit.instanceIndex = cell ? asuint(t0.w) : instanceIndex;
            hit.extra = asuint(t0.w); // a cell's: looked up from the cluster tri by the caller
            hit.geometry = asuint(t1.w);
            hit.primitive = asuint(t2.w);
            hit.bary = float2(u, v);
            hit.front = (a > 0) != mirrored;
            const float3 n = cross(e2, e1) * (mirrored ? -1.f : 1.f);
            hit.normal = n.x * w2o[0] + n.y * w2o[1] + n.z * w2o[2]; // the inverse transpose
            if (acceptFirst) break;
        }
        if (found && acceptFirst) break;
        if (ngroup.y <= 0x00FFFFFFu)
        {
            if (stackPtr == 0) break;
            const uint entry = stack[--stackPtr];
            parentNode = entry >> 8;
            const uint parentAddr = parentNode * 5;
            ngroup.x = asuint(SWBufferLoad4(nodesBuffer, parentAddr + 1).x);
            ngroup.y = ((entry & 255) << 24) | (asuint(SWBufferLoad4(nodesBuffer, parentAddr).w) >> 24);
        }
    }
    return found;
}

// The moving instances: the top level, then each instance whose bounds the ray enters, in its object space
void SWTraceInstances(float3 O, float3 D, float tmin, inout float tmax, bool acceptFirst, inout SWInstanceHit hit)
{
    // The header: the root of the instances that stay put, the root of those that move (~0u: none), the first record
    const uint4 header = asuint(SWTop(0));
    const float3 rD = clamp(rcp(D), -1e27f, 1e27f);
    uint stack[32];
    uint stackPtr = 0;
    // The second root's tree also holds cluster LOD's cells: the cut, which its rays trace in place of the instances
    // that stay put (the first root's)
    if (header.y != 0xFFFFFFFFu) stack[stackPtr++] = header.y;
#if !SW_CLUSTER_FLAT
    if (header.x != 0xFFFFFFFFu) stack[stackPtr++] = header.x;
#endif
    [loop] while (stackPtr > 0)
    {
        uint node = stack[--stackPtr];
        float4 lo = SWTop(1 + node * 2), hi = SWTop(2 + node * 2);
        {
            const float3 ta = (lo.xyz - O) * rD, tb = (hi.xyz - O) * rD;
            const float3 tn3 = min(ta, tb), tf3 = max(ta, tb);
            if (max(max(max(tn3.x, tn3.y), tn3.z), tmin) > min(min(min(tf3.x, tf3.y), tf3.z), tmax)) continue;
        }
        // Down to a leaf: the nearer child first, the other kept if the ray enters it
        [loop] while (asuint(hi.w) == 0)
        {
            const uint left = asuint(lo.w);
            const float4 lo0 = SWTop(1 + left * 2), hi0 = SWTop(2 + left * 2), lo1 = SWTop(3 + left * 2), hi1 = SWTop(4 + left * 2);
            const float3 ta0 = (lo0.xyz - O) * rD, tb0 = (hi0.xyz - O) * rD, ta1 = (lo1.xyz - O) * rD, tb1 = (hi1.xyz - O) * rD;
            const float3 n0 = min(ta0, tb0), f0 = max(ta0, tb0), n1 = min(ta1, tb1), f1 = max(ta1, tb1);
            const float tn0 = max(max(max(n0.x, n0.y), n0.z), tmin), tn1 = max(max(max(n1.x, n1.y), n1.z), tmin);
            const bool in0 = tn0 <= min(min(min(f0.x, f0.y), f0.z), tmax), in1 = tn1 <= min(min(min(f1.x, f1.y), f1.z), tmax);
            if (!in0 && !in1) { node = 0xFFFFFFFFu; break; }
            const bool first1 = in1 && (!in0 || tn1 < tn0);
            if (in0 && in1 && stackPtr < 32) stack[stackPtr++] = first1 ? left : left + 1;
            node = first1 ? left + 1 : left;
            lo = first1 ? lo1 : lo0; hi = first1 ? hi1 : hi0;
        }
        if (node == 0xFFFFFFFFu) continue;
        {
            const uint first = asuint(lo.w), count = asuint(hi.w);
            for (uint k = first; k < first + count; k++)
            {
                const uint base = header.z + k * 4;
                const uint4 info = asuint(SWTop(base + 3));
                if (info.z & 2u) continue; // culled: too small from the camera (UpdateSoftwareInstances)
            #if !SW_CLUSTER_FLAT
                if (info.z & 4u) continue; // a cell: cluster LOD's rays only
            #else
                if (info.z & 4u)
                {
                    // A cell of the cut, in the arena: in world space (its rows the identity), or a large instance's own
                    // in its object space
                    const float4 c0 = SWTop(base), c1 = SWTop(base + 1), c2 = SWTop(base + 2);
                    const float3 Oc = float3(dot(c0.xyz, O) + c0.w, dot(c1.xyz, O) + c1.w, dot(c2.xyz, O) + c2.w);
                    const float3 Dc = float3(dot(c0.xyz, D), dot(c1.xyz, D), dot(c2.xyz, D));
                    if (SWTraceBLAS(SW_PROXY_ROOT + 36u, SW_PROXY_ROOT + 37u, 0xFFFFFFFFu, info.w, 0, false, Oc, Dc, tmin, tmax, acceptFirst,
                        float3x3(c0.xyz, c1.xyz, c2.xyz), hit, true))
                    {
                        hit.extra = ByteAddrBuffer[SW_PROXY_ROOT + 40u].Load(hit.primitive * 4u); // the cluster tri's cluster
                        if (acceptFirst) return;
                    }
                    continue;
                }
            #endif
                const float4 r0 = SWTop(base), r1 = SWTop(base + 1), r2 = SWTop(base + 2);
                const float3 Oo = float3(dot(r0.xyz, O) + r0.w, dot(r1.xyz, O) + r1.w, dot(r2.xyz, O) + r2.w);
                const float3 Do = float3(dot(r0.xyz, D), dot(r1.xyz, D), dot(r2.xyz, D));
            #if SW_CLUSTER_FLAT
                // Cluster LOD: the instance's BLAS for its distance (info.w, in the arena with the cells), its
                // triangles cluster triangles, alpha tested as the cut's
                if (info.w != 0xFFFFFFFFu)
                {
                    if (SWTraceBLAS(SW_PROXY_ROOT + 36u, SW_PROXY_ROOT + 37u, TLASInstances[info.y].instanceID24_Mask8 & 0xFFFFFF,
                        info.w, info.y, (info.z & 1u) != 0, Oo, Do, tmin, tmax, acceptFirst, float3x3(r0.xyz, r1.xyz, r2.xyz), hit) && acceptFirst) return;
                    continue;
                }
            #endif
                if (SWTraceBLAS(SW_PROXY_ROOT + SW_INSTANCE_SLOT, SW_PROXY_ROOT + SW_INSTANCE_SLOT + 1u, 0xFFFFFFFFu, info.x, info.y, (info.z & 1u) != 0, Oo, Do, tmin, tmax, acceptFirst, float3x3(r0.xyz, r1.xyz, r2.xyz), hit) && acceptFirst) return;
            }
        }
    }
}

// ---[ Cluster LOD (ClusterBVH_D3D12.cpp) ]---
// A cluster triangle's three vertex indices (into its primitive's vertices), its vertices, and its alpha test
uint3 SWClusterIndices(uint tri) { return ByteAddrBuffer[SW_PROXY_ROOT + SW_CLUSTER_SLOT + 2u].Load3(tri * 12u); }

void SWClusterVertices(uint meshIndex, GeometryData geometry, uint tri, out Vertex vertices[3])
{
    const uint3 indices = SWClusterIndices(tri);
    [unroll] for (uint i = 0; i < 3; i++)
    {
        uint address = geometry.vertexByteAddress + indices[i] * 48u;
        vertices[i] = (Vertex)0;
        vertices[i].position = asfloat(GetVertexBuffer(meshIndex).Load3(address));
        vertices[i].normal = asfloat(GetVertexBuffer(meshIndex).Load3(address + 12u));
        vertices[i].uv0 = asfloat(GetVertexBuffer(meshIndex).Load2(address + 40u));
    }
}

// A cluster triangle's baked attributes (ClusterBakeRGS.hlsl): corners (albedo rgb, coverage a), emissive, normals
#ifndef SW_CLUSTER_BAKED
#define SW_CLUSTER_BAKED 0
#endif
#ifndef SW_CLUSTER_ALPHA
#define SW_CLUSTER_ALPHA 0
#endif
float3 SWOctDecode(uint q)
{
    const float2 f = float2(q & 255u, (q >> 8) & 255u) * (2.f / 255.f) - 1.f;
    float3 n = float3(f.x, f.y, 1.f - abs(f.x) - abs(f.y));
    const float t = saturate(-n.z);
    n.xy += float2(n.x >= 0.f ? -t : t, n.y >= 0.f ? -t : t);
    return normalize(n);
}

bool SWClusterAlphaPass(uint meshIndex, uint geometryIndex, uint tri, float2 bary)
{
#if SW_CLUSTER_ALPHA == 3
    return true; // measurement: every triangle opaque
#elif SW_CLUSTER_ALPHA != 0
    // The coverage baked at its corners: as a probability (dithered), or opaque from a half up
    const uint3 corners = ByteAddrBuffer[SW_PROXY_ROOT + SW_CLUSTER_SLOT + 4u].Load3(tri * 32u); // (SWK_ATTR_BYTES)
    const float coverage = (float(corners.x >> 24) * (1.f - bary.x - bary.y) + float(corners.y >> 24) * bary.x + float(corners.z >> 24) * bary.y) * (1.f / 255.f);
#if SW_CLUSTER_ALPHA == 1
    return SWDitherThreshold(0u, tri) < coverage;
#else
    return coverage >= 0.5f;
#endif
#else
    GeometryData geometry;
    GetGeometryData(meshIndex, geometryIndex, geometry);
    const Material material = GetMaterial(geometry);
    if (material.albedoTexIdx < 0) return true;
    Vertex vertices[3];
    SWClusterVertices(meshIndex, geometry, tri, vertices);
    const float2 uv = vertices[0].uv0 * (1.f - bary.x - bary.y) + vertices[1].uv0 * bary.x + vertices[2].uv0 * bary.y;
    const float alpha = GetTex2D(material.albedoTexIdx).SampleLevel(GetBilinearWrapSampler(), uv, 0).a;
    return material.opacity * alpha >= material.alphaCutoff;
#endif
}

// The kernel that traces cluster LOD's rays (SWKernel.hlsl), over the fixed registers or the bindless arrays
#if SW_CLUSTER_FLAT
#if SW_DX11
#define SWK_TOP4(i)  asfloat(SWFixedTop.Load4((i) * 16u))
#define SWK_NODE4(i) asfloat(SWFixedNodes.Load4((i) * 16u))
#define SWK_TRI4(i)  asfloat(SWFixedTris.Load4((i) * 16u))
#define SWK_ATTR4(a) SWFixedAttr.Load4(a)
#define SWK_ATTR2(a) SWFixedAttr.Load2(a)
#else
#define SWK_TOP4(i)  asfloat(ByteAddrBuffer[SW_PROXY_ROOT + SW_INSTANCE_SLOT + 2u].Load4((i) * 16u))
#define SWK_NODE4(i) asfloat(ByteAddrBuffer[SW_PROXY_ROOT + 36u].Load4((i) * 16u))
#define SWK_TRI4(i)  asfloat(ByteAddrBuffer[SW_PROXY_ROOT + 37u].Load4((i) * 16u))
#define SWK_ATTR4(a) ByteAddrBuffer[SW_PROXY_ROOT + SW_CLUSTER_SLOT + 4u].Load4(a)
#define SWK_ATTR2(a) ByteAddrBuffer[SW_PROXY_ROOT + SW_CLUSTER_SLOT + 4u].Load2(a)
#endif
#define SWK_DITHER(tri) SWDitherThreshold(0u, tri)
#define SWK_ALPHA_MODE SW_CLUSTER_ALPHA
#define SWK_ALPHA_TEXTURED(instance, geometry, tri, bary) SWClusterAlphaPass(TLASInstances[instance].instanceID24_Mask8 & 0xFFFFFF, (geometry) & SW_GEOMETRY_INDEX, tri, bary)
#include "include/SWKernel.hlsl"
static SWKHit g_SWKHit; // the last trace's
#endif

// The voxel clipmap (prototype, include/SWVoxel.hlsl): the static scene for cluster LOD's probe rays
#ifndef SW_VOXELS
#define SW_VOXELS 0
#endif
static uint g_SWVoxelFirstLevel = 0; // the clipmap level a ray starts at (a probe ray's: its cascade's, ProbeTraceRGS.hlsl)
static float g_SWVoxelHitSize = 0.f;  // the last voxel hit's voxel size (its shadow rays start SW_VOXEL_SHADOW_SKIP of them out)
static uint g_SWVoxelSunVis = 255u;   // the last voxel hit's sun visibility (SWV_VIS_OFFSET: VoxelizeRGS.hlsl's VoxelInject)
static uint g_SWVoxelOcc = 0u;        // the last voxel hit's neighbours and occlusion (SWV_OCC_OFFSET: VoxelizeRGS.hlsl's VoxelNeighbours)
static float3 g_SWVoxelHitNormal = 0.f;
#ifndef SW_VOXEL_OCC
#define SW_VOXEL_OCC 0 // bit 0: a voxel hit's irradiance times its neighbours' ambient occlusion; bit 1: its sun shadow ray
                       // first asks the neighbour towards the sun (a micro shadow, inside the shadow ray's skip)
#endif
#ifndef SW_VOXEL_OCC_STRENGTH
#define SW_VOXEL_OCC_STRENGTH 1.f
#endif
#ifndef SW_VOXEL_SUN_BAKED
#define SW_VOXEL_SUN_BAKED 0 // a voxel hit's shadow ray to the sun: its voxel's stored visibility, then only the moving instances traced (1: measured darker, no faster)
#endif
#ifndef SW_VOXEL_SHADOW_SKIP
#define SW_VOXEL_SHADOW_SKIP 2.f // a voxel hit's shadow rays: the first this many of its voxels passed over (the surface's own voxels, at a low sun)
#endif
#ifndef SW_VOXEL_NORMAL_OFFSET
#define SW_VOXEL_NORMAL_OFFSET 1.f // a voxel hit's shading point off its surface, in voxels
#endif
#ifndef SW_VOXEL_OWN_LEVEL
#define SW_VOXEL_OWN_LEVEL 1 // a probe ray starts at its cascade's level (0: at the finest)
#endif
#ifndef SW_VOXEL_BACK_COS
#define SW_VOXEL_BACK_COS 0.f // a voxel hit is a back face where its normal faces away by more than this (cosine)
#endif
#ifndef SW_VOXEL_BACK_MODE
#define SW_VOXEL_BACK_MODE 1 // 1: a back face by the side of the voxel's plane the ray's origin is on; 0: by the ray's direction
#endif
#ifndef SW_VOXEL_BEHIND
#define SW_VOXEL_BEHIND 1.5f // (mode 1: how far behind the plane, in voxels, the origin is before it is a back face)
#endif
#ifndef SW_VOXEL_CELLS
#define SW_VOXEL_CELLS 0 // the voxels built from cluster LOD's cells (the whole world's instances at rest), which the top level then holds too: voxel rays pass over them
#endif
#ifndef SW_VOXEL_HYBRID
#define SW_VOXEL_HYBRID 0 // the finest N cascades' probe rays trace the static scene as triangles (cluster LOD's cells), the rest as voxels
#endif
#ifndef SW_VOXEL_TRI_SHADOW
#define SW_VOXEL_TRI_SHADOW 0
#endif
#if SW_VOXELS
#if SW_DX11
ByteAddressBuffer SWFixedVoxels : register(t5, space5);
#define SWV_LOAD(a)  SWFixedVoxels.Load(a)
#define SWV_LOAD2(a) SWFixedVoxels.Load2(a)
#define SWV_LOAD4(a) SWFixedVoxels.Load4(a)
#else
#define SWV_LOAD(a)  ByteAddrBuffer[SW_PROXY_ROOT + 22u].Load(a)
#define SWV_LOAD2(a) ByteAddrBuffer[SW_PROXY_ROOT + 22u].Load2(a)
#define SWV_LOAD4(a) ByteAddrBuffer[SW_PROXY_ROOT + 22u].Load4(a)
#endif
#include "include/SWVoxel.hlsl"
#ifndef SW_VOXEL_SWEEP
#define SW_VOXEL_SWEEP 0 // the probe rays' voxel hits from the sparse line sweep (ProbeTraceRGS.hlsl's ProbeSweep), not marched
#endif
#if SW_VOXEL_SWEEP
#if SW_DX11
ByteAddressBuffer SWSweepHits : register(t6, space5);
#define SWV_SWEEP_LOAD(a) SWSweepHits.Load(a)
#else
#define SWV_SWEEP_LOAD(a) ByteAddrBuffer[SW_PROXY_ROOT + 23u].Load(a)
#endif
static bool g_SWSweepRay = false;  // the next trace is a probe ray whose voxel hit the sweep found
static uint g_SWSweepKey = 0xFFFFFFFFu;
#endif

// A voxel hit as the probe rays' closest hit leaves it. Its position: just short of where the ray entered the voxel
// (in the empty voxel before it), and a voxel off the surface along the normal, so its shadow rays start clear of
// the voxels of its own surface. A voxel whose surfaces face every way is a front face from any side, its normal
// the ray's reverse.
PackedPayload SWVoxelPayload(SWVHit hit, float3 origin, float3 direction)
{
    const SWVSurface surface = SWVShade(hit);
    const bool hasNormal = dot(surface.normal, surface.normal) > 0.5f;
    const float3 normal = hasNormal ? surface.normal : -direction;
    // (a back face only where the averaged normal clearly faces away, SW_VOXEL_BACK_COS: at ledges and corners it
    // leans, and a back face's ray is dropped from the probe's blend rather than counted dark)
#if SW_VOXEL_BACK_MODE >= 1
    // (SW_VOXEL_BACK_MODE 1: a back face where the ray's origin is behind the voxel's plane by more than
    // SW_VOXEL_BEHIND voxels: from inside a solid, its surfaces' planes face away; from in front, whichever way the
    // voxel is entered, it is the surface's front, shaded with its normal)
    const bool front = (SW_VOXEL_BACK_MODE == 2) || (!hit.inside && hit.originSide >= -SW_VOXEL_BEHIND);  // (2: never a back face)
    const float3 n = (!hasNormal || front) ? normal : -normal;
#else
    const bool front = !hit.inside && dot(normal, direction) <= SW_VOXEL_BACK_COS;
    // (towards the ray: a front face whose normal leans away by up to SW_VOXEL_BACK_COS is shaded on the ray's side)
    const float3 n = (front && dot(normal, direction) <= 0.f) ? normal : -normal;
#endif
    Payload p = (Payload)0;
    p.hitT = hit.t;
    p.hitKind = front ? HIT_KIND_TRIANGLE_FRONT_FACE : HIT_KIND_TRIANGLE_BACK_FACE;
    p.worldPosition = origin + direction * (hit.t - 0.01f * hit.size) + n * (SW_VOXEL_NORMAL_OFFSET * hit.size);
    p.normal = n;
    p.shadingNormal = n;
    p.albedo = surface.albedo;
    p.emissive = surface.emissive;
    p.opacity = 1.f;
    p.roughness = 1.f;
    return PackPayload(p);
}
#endif

// Closest hit on a cluster tri (the hit state's InstanceID: the mesh, GeometryIndex: the primitive,
// PrimitiveIndex: the cluster tri): as the probe rays' CHS_GI shades it, at the texture's middle mip
void SWClusterCHS(inout PackedPayload packedPayload, BuiltInTriangleIntersectionAttributes attrib)
{
#if SW_CLUSTER_BAKED
    // From the triangle's baked attributes alone: no material, texture or vertex is read
    const SWKSurface surface = SWKShade(g_SWKHit);
    const float3 bakedNormal = mul(ObjectToWorld3x4(), float4(surface.normal, 0.f)).xyz;
    Payload baked = (Payload)0;
    baked.hitT = RayTCurrent();
    baked.hitKind = HitKind();
    baked.worldPosition = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
    baked.normal = (dot(bakedNormal, bakedNormal) > 1e-12f) ? normalize(bakedNormal) : g_SWNormal;
    baked.shadingNormal = baked.normal;
    baked.albedo = surface.albedo;
    baked.emissive = surface.emissive;
    baked.opacity = 1.f;
    baked.roughness = 1.f;
    packedPayload = PackPayload(baked);
#else
    GeometryData geometry;
    GetGeometryData(InstanceID(), GeometryIndex(), geometry);
    Vertex vertices[3];
    SWClusterVertices(InstanceID(), geometry, PrimitiveIndex(), vertices);
    const float3 b = float3(1.f - attrib.barycentrics.x - attrib.barycentrics.y, attrib.barycentrics.x, attrib.barycentrics.y);
    const float3 normal = mul(ObjectToWorld3x4(), float4(vertices[0].normal * b.x + vertices[1].normal * b.y + vertices[2].normal * b.z, 0.f)).xyz;
    const float2 uv = vertices[0].uv0 * b.x + vertices[1].uv0 * b.y + vertices[2].uv0 * b.z;

    Payload payload = (Payload)0;
    payload.hitT = RayTCurrent();
    payload.hitKind = HitKind();
    payload.worldPosition = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
    payload.normal = (dot(normal, normal) > 1e-12f) ? normalize(normal) : g_SWNormal;
    payload.shadingNormal = payload.normal;
    const Material material = GetMaterial(geometry);
    payload.albedo = material.albedo;
    if (material.albedoTexIdx > -1)
    {
        uint width, height, numLevels;
        GetTex2D(material.albedoTexIdx).GetDimensions(0, width, height, numLevels);
        payload.albedo *= GetTex2D(material.albedoTexIdx).SampleLevel(GetBilinearWrapSampler(), uv, numLevels / 2.f).rgb;
    }
    payload.emissive = material.emissiveColor;
    if (material.emissiveTexIdx > -1)
    {
        uint width, height, numLevels;
        GetTex2D(material.emissiveTexIdx).GetDimensions(0, width, height, numLevels);
        payload.emissive *= GetTex2D(material.emissiveTexIdx).SampleLevel(GetBilinearWrapSampler(), uv, numLevels / 2.f).rgb;
    }
    payload.opacity = 1.f;
    payload.roughness = 1.f;
    packedPayload = PackPayload(payload);
#endif
}

// Any hit on a cluster tri (the cut's one BVH): its material's alpha test
void SWClusterAHS(inout PackedPayload packedPayload, BuiltInTriangleIntersectionAttributes attrib)
{
    if (!SWClusterAlphaPass(InstanceID(), GeometryIndex(), PrimitiveIndex(), attrib.barycentrics)) g_SWIgnore = true;
}

// After a tracer's own search of the static scene: the moving instances, closer than tmax (the static hit's t, or
// the ray's end). Returns whether one was hit; its hit state is then set and, unless skipped, its closest hit run.
bool SWResolveInstances(uint flags, float tmax, inout PackedPayload payload)
{
    g_SWHitInstance = false;
    SWInstanceHit instanceHit = (SWInstanceHit)0;
    SWTraceInstances(g_SWRay.Origin, g_SWRay.Direction, g_SWRay.TMin, tmax, (flags & RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH) != 0, instanceHit);
    if (!instanceHit.found) return false;
    g_SWHitInstance = true;
    SWSetHitFull(instanceHit.instanceIndex, instanceHit.geometry, instanceHit.primitive, tmax, instanceHit.front);
#if SW_CLUSTER_FLAT
    g_SWHitCluster = instanceHit.extra;
#endif
    g_SWBary = instanceHit.bary;
    g_SWNormal = normalize(instanceHit.normal);
    payload.hitT = tmax;
    if (flags & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER) return true;
    BuiltInTriangleIntersectionAttributes attrib;
    attrib.barycentrics = instanceHit.bary;
    SW_INSTANCE_CHS(payload, attrib);
    return true;
}

// Every scene instance has TRIANGLE_CULL_DISABLE, so the cull flags never apply. The instance mask is always 0xFF.
void SWTraceRay(uint flags, RayDesc ray, inout PackedPayload payload)
{
    g_SWRay = ray;
    g_SWDitherRay++;
    g_SWDitherHit = 0;
#if SW_CLUSTER_FLAT
    // Cluster LOD: everything is in the top level (the cut's cells, the instances that move)
    g_SWEndSearch = false;
#if SW_VOXELS
    // The voxel clipmap (prototype): the static scene's voxels, from the ray's own level out; then the moving
    // instances' triangles (the top level holds only them) up to the voxel's hit
#if SW_VOXEL_TRI_SHADOW
    // (an experiment: shadow rays on the cells' triangles, which the top level then holds)
    SWVHit voxelHit = (SWVHit)0;
    if ((flags & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER) == 0) voxelHit = SWVTrace(ray.Origin, ray.Direction, ray.TMin, ray.TMax, g_SWVoxelFirstLevel);
#else
    const bool triRay = SW_VOXEL_HYBRID != 0 && g_SWVoxelFirstLevel < SW_VOXEL_HYBRID;
    g_SWKSkipCells = (SW_VOXEL_HYBRID != 0 || SW_VOXEL_CELLS != 0) && !triRay;
    const float voxelTMin = ((flags & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER) != 0) ? max(ray.TMin, SW_VOXEL_SHADOW_SKIP * g_SWVoxelHitSize) : ray.TMin;
    // (SW_VOXEL_SUN_BAKED: the sun's shadow ray, a directional light's (TMax 1e27, Lighting.hlsl), from a voxel hit:
    // occluded by the static scene where its voxel says so; otherwise only the moving instances are traced)
    const bool bakedSun = !triRay && SW_VOXEL_SUN_BAKED && (flags & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER) != 0 && ray.TMax >= 1e26f && g_SWVoxelHitSize > 0.f;
    if (bakedSun && g_SWVoxelSunVis < 128u) { g_SWHitInstance = false; payload.hitT = 1.f; return; }
#if SW_VOXEL_OCC & 2
    if (!triRay && (flags & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER) != 0 && ray.TMax >= 1e26f && g_SWVoxelHitSize > 0.f)
    {
        // (the neighbour the sun is through: each axis a step where it is at least half the largest)
        const float3 ad = abs(ray.Direction);
        const float big = max(ad.x, max(ad.y, ad.z));
        const int3 k = int3(sign(ray.Direction)) * int3(ad >= 0.5f * big);
        const uint idx = uint((k.x + 1) + 3 * (k.y + 1) + 9 * (k.z + 1));
        if (idx != 13u && dot(normalize(float3(k)), g_SWVoxelHitNormal) > 0.25f && ((g_SWVoxelOcc >> (idx < 13u ? idx : idx - 1u)) & 1u) != 0u)
        { g_SWHitInstance = false; payload.hitT = 1.f; return; }
    }
#endif
    SWVHit voxelHit = (SWVHit)0;
#if SW_VOXEL_SWEEP
    if (g_SWSweepRay && (flags & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER) == 0) { voxelHit = SWVSweepHit(ray.Origin, ray.Direction, ray.TMax, g_SWSweepKey, g_SWVoxelFirstLevel); g_SWSweepRay = false; }
    else
#endif
    if (!bakedSun && !triRay) voxelHit = SWVTrace(ray.Origin, ray.Direction, voxelTMin, ray.TMax, g_SWVoxelFirstLevel);
#endif
    if (voxelHit.found && (flags & RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH) != 0 && (flags & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER) != 0)
    {
        g_SWHitInstance = false;
        payload.hitT = voxelHit.t;
        return;
    }
    g_SWKHit = SWKTrace(ray.Origin, ray.Direction, ray.TMin, voxelHit.found ? voxelHit.t : ray.TMax, (flags & RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH) != 0);
    if (!g_SWKHit.found && voxelHit.found)
    {
        g_SWHitInstance = false;
        payload.hitT = voxelHit.t;
        if (flags & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER) return;
        payload = SWVoxelPayload(voxelHit, ray.Origin, ray.Direction);
        g_SWVoxelHitSize = voxelHit.size;
        {
            const uint visWord = SWV_LOAD(SWV_HEADER_BYTES + voxelHit.level * SWV_LEVEL_BYTES + SWV_VIS_OFFSET + (voxelHit.voxel & ~3u));
            g_SWVoxelSunVis = (visWord >> (8u * (voxelHit.voxel & 3u))) & 255u;
            g_SWVoxelOcc = SWV_LOAD(SWV_HEADER_BYTES + voxelHit.level * SWV_LEVEL_BYTES + SWV_OCC_OFFSET + voxelHit.voxel * 4u);
            {
                const uint2 vw = SWV_LOAD2(SWV_HEADER_BYTES + voxelHit.level * SWV_LEVEL_BYTES + SWV_BRICK_BYTES + voxelHit.voxel * 8u);
                const float3 vn = ((vw.y & 256u) == 0u) ? SWVOctDecode8((vw.x >> 16) & 255u, vw.y & 255u) : -ray.Direction;
                g_SWVoxelHitNormal = (dot(vn, ray.Direction) <= 0.f) ? vn : -vn;  // (the side the ray came from)
            }
        }
        return;
    }
#else
    g_SWKHit = SWKTrace(ray.Origin, ray.Direction, ray.TMin, ray.TMax, (flags & RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH) != 0);
#endif
    g_SWHitInstance = g_SWKHit.found;
#if SW_VOXELS
    if ((flags & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER) == 0) g_SWVoxelHitSize = 0.f;  // (a triangle's shadow rays: from its surface)
#endif
    if (!g_SWKHit.found) { SW_MISS(payload); return; }
    SWSetHitFull(g_SWKHit.instance, g_SWKHit.geometry, g_SWKHit.tri, g_SWKHit.t, g_SWKHit.front);
#if !SW_DX11
    g_SWHitCluster = ByteAddrBuffer[SW_PROXY_ROOT + 40u].Load(g_SWKHit.tri * 4u); // the cluster tri's cluster (the debug views')
#endif
    g_SWBary = g_SWKHit.bary;
    g_SWNormal = normalize(g_SWKHit.normal);
    payload.hitT = g_SWKHit.t;
    if (flags & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER) return;
    BuiltInTriangleIntersectionAttributes clusterAttrib;
    clusterAttrib.barycentrics = g_SWKHit.bary;
    SW_CHS(payload, clusterAttrib);
    return;
#else
    const float3 O = ray.Origin, D = ray.Direction, rD = clamp(rcp(D), -1e27f, 1e27f);
    const bool acceptFirst = (flags & RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH) != 0;
    const bool forceOpaque = (flags & RAY_FLAG_FORCE_OPAQUE) != 0;

    bool found = false;
    uint bestInstance = 0, bestGeometry = 0, bestPrimitive = 0;
    float2 bestBary = 0;
    bool bestFront = true;
    float3 bestNormal = 0;
    float tmax = ray.TMax;
    g_SWEndSearch = false;

    uint stack[SW_STACK_SIZE];
    uint stackPtr = 0;
    const uint octinv4 = (7 - ((D.x < 0 ? 4 : 0) | (D.y < 0 ? 2 : 0) | (D.z < 0 ? 1 : 0))) * 0x1010101u;
    const float3 rDs = rD * 256.0f;
    uint2 ngroup = uint2(0, 0x80000000u), tgroup = uint2(0, 0);
    uint parentNode = 0;
    [loop] while (true)
    {
        const uint imask = ngroup.y;
        const uint child_bit_index = firstbithigh(ngroup.y);
        const uint child_node_base_index = ngroup.x;
        ngroup.y &= ~(1u << child_bit_index);
        // a stack entry is the parent node and the hit bits left: the node gives back the rest
        if (ngroup.y > 0x00FFFFFFu && stackPtr < SW_STACK_SIZE) stack[stackPtr++] = (parentNode << 8) | (ngroup.y >> 24);
        {
            const uint slot_index = (child_bit_index - 24) ^ (octinv4 & 255);
            const uint relative_index = countbits(imask & ~(0xFFFFFFFFu << slot_index));
            const uint nodeIndex = child_node_base_index + relative_index;
            const uint child_node_index = nodeIndex * 5;
            const float4 n0 = SWNode(child_node_index + 0), n1 = SWNode(child_node_index + 1);
            const float4 n2 = SWNode(child_node_index + 2), n3 = SWNode(child_node_index + 3);
            const float4 n4 = SWNode(child_node_index + 4);
            const uint e4 = asuint(n0.w);
            parentNode = nodeIndex;
            ngroup.x = asuint(n1.x);
            tgroup = uint2(asuint(n1.y), 0);
            const float3 idir = float3(asfloat((e4 & 255) << 23) * rDs.x,
                asfloat(((e4 >> 8) & 255) << 23) * rDs.y, asfloat(((e4 >> 16) & 255) << 23) * rDs.z);
            const float3 orig = (n0.xyz - O) * rD - idir;
            uint hitmask = SWChildHits(asuint(n1.z), octinv4,
                SWUnpackQ8x4(asuint(rD.x < 0 ? n3.z : n2.x)), SWUnpackQ8x4(asuint(rD.x < 0 ? n2.x : n3.z)),
                SWUnpackQ8x4(asuint(rD.y < 0 ? n4.x : n2.z)), SWUnpackQ8x4(asuint(rD.y < 0 ? n2.z : n4.x)),
                SWUnpackQ8x4(asuint(rD.z < 0 ? n4.z : n3.x)), SWUnpackQ8x4(asuint(rD.z < 0 ? n3.x : n4.z)),
                idir, orig, ray.TMin, tmax);
            hitmask |= SWChildHits(asuint(n1.w), octinv4,
                SWUnpackQ8x4(asuint(rD.x < 0 ? n3.w : n2.y)), SWUnpackQ8x4(asuint(rD.x < 0 ? n2.y : n3.w)),
                SWUnpackQ8x4(asuint(rD.y < 0 ? n4.y : n2.w)), SWUnpackQ8x4(asuint(rD.y < 0 ? n2.w : n4.y)),
                SWUnpackQ8x4(asuint(rD.z < 0 ? n4.w : n3.y)), SWUnpackQ8x4(asuint(rD.z < 0 ? n3.y : n4.w)),
                idir, orig, ray.TMin, tmax);
            ngroup.y = (hitmask & 0xFF000000u) | (e4 >> 24);
            tgroup.y = hitmask & 0x00FFFFFFu;
        }
        // the triangles of the current tri group
        while (tgroup.y != 0)
        {
            const uint triangleIndex = firstbithigh(tgroup.y);
            const uint triAddr = tgroup.x + triangleIndex * 3;
            tgroup.y -= 1u << triangleIndex;

            // Moeller-Trumbore. u and v are the weights of v1 and v2, as DXR's barycentrics.
            const float4 t0 = SWTri(triAddr), t1 = SWTri(triAddr + 1), t2 = SWTri(triAddr + 2);
            const float3 e1 = t0.xyz, e2 = t1.xyz;
            const float3 r = cross(D, e1);
            const float a = dot(e2, r);
            const float f = 1 / a;
            const float3 s = O - t2.xyz;
            const float u = f * dot(s, r);
            const float3 q = cross(s, e2);
            const float v = f * dot(D, q);
            if (!(u >= 0 && v >= 0 && u + v <= 1)) continue;
            const float d = f * dot(e1, q);
            if (!(d >= ray.TMin && d < tmax)) continue;

            // a = -dot(D, cross(v1 - v0, v2 - v0)): a > 0 is clockwise seen from the ray origin, DXR's front face
            const uint geometry = asuint(t1.w);
            const bool front = (a > 0) != ((geometry & SW_GEOMETRY_MIRRORED) != 0);
            if (!forceOpaque && (geometry & SW_GEOMETRY_OPAQUE) == 0)
            {
                SWSetHit(asuint(t0.w), geometry, asuint(t2.w), d, front);
                BuiltInTriangleIntersectionAttributes attrib;
                attrib.barycentrics = float2(u, v);
                g_SWIgnore = false;
                SW_AHS(payload, attrib);
                if (g_SWIgnore) continue;
            }
            found = true;
            tmax = d;
            bestInstance = asuint(t0.w);
            bestGeometry = geometry;
            bestPrimitive = asuint(t2.w);
            bestBary = float2(u, v);
            bestFront = front;
            bestNormal = cross(e2, e1) * (((geometry & SW_GEOMETRY_MIRRORED) != 0) ? -1.f : 1.f);
            if (acceptFirst || g_SWEndSearch) break;
        }
        if (found && (acceptFirst || g_SWEndSearch)) break;
        if (ngroup.y <= 0x00FFFFFFu)
        {
            if (stackPtr == 0) break;
            const uint entry = stack[--stackPtr];
            parentNode = entry >> 8;
            const uint parentAddr = parentNode * 5;
            ngroup.x = asuint(SWNode(parentAddr + 1).x);
            ngroup.y = ((entry & 255) << 24) | (asuint(SWNode(parentAddr).w) >> 24);
        }
    }

    // The moving instances, closer than the static hit
    g_SWHitInstance = false;
    if (!(found && acceptFirst) && SWResolveInstances(flags, tmax, payload)) return;

    if (!found)
    {
        SW_MISS(payload);
        return;
    }
    // Also kept for callers that skip the closest hit shader and shade the hit themselves
    SWSetHit(bestInstance, bestGeometry, bestPrimitive, tmax, bestFront);
#if SW_CLUSTER_FLAT
    g_SWHitCluster = ByteAddrBuffer[SW_PROXY_ROOT + 40u].Load(bestPrimitive * 4u); // the cluster tri's cluster
#endif
    g_SWBary = bestBary;
    g_SWNormal = normalize(bestNormal);
    if (flags & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER) return;
    BuiltInTriangleIntersectionAttributes attrib;
    attrib.barycentrics = bestBary;
    SW_CHS(payload, attrib);
#endif
}

// ---[ Rasterized primary visibility ]---
// SWRasterVS/PS draw every tri of the software ray tracer's buffer, unchanged, into a visibility target:
// the triangle's slot + 1 (0: nothing), as a float. SWVisibilityTrace then stands in for a primary ray: it
// intersects the pixel's camera ray with that one tri and runs the same hit shaders as SWTraceRay.

// The camera ray through a pixel centre, as GBufferRGS makes it
RayDesc SWCameraRay(float2 pixelCentre, float2 dims)
{
    const float px = (pixelCentre.x / dims.x) * 2.f - 1.f;
    const float py = (pixelCentre.y / dims.y) * -2.f + 1.f;
    RayDesc ray;
    ray.Origin = GetCamera().position;
    ray.Direction = (px * GetCamera().aspect * GetCamera().tanHalfFovY * GetCamera().right) + (py * GetCamera().tanHalfFovY * GetCamera().up) + GetCamera().forward;
    ray.TMin = 0.f;
    ray.TMax = 1e27f;
    return ray;
}

// The scene's own triangles, as the raster pass draws them. With SW_PROXY, SWConst.nodesIndex is the proxy's,
// whose buffers are SW_PROXY_OFFSET slots after the full TinyBVH's (SoftwareRT_D3D12.cpp).
#if SW_PROXY
float4 SWVisTri(uint i) { return asfloat(ByteAddrBuffer[SW_PROXY_ROOT - SW_PROXY_OFFSET + 1].Load4(i * 16)); }
#else
float4 SWVisTri(uint i) { return SWTri(i); }
#endif

// The closest hit shader for primary hits: the pass's own, also when its other rays trace the proxy
#ifndef SW_PRIMARY_CHS
#define SW_PRIMARY_CHS SW_CHS
#endif

// Intersects a ray with tri slot 'slot' of the scene's own triangles and sets the hit state; the barycentrics
// are clamped onto the tri, since a rasterized pixel centre can sit a hair outside it.
BuiltInTriangleIntersectionAttributes SWHitTriangle(uint slot, RayDesc ray)
{
    const float4 t0 = SWVisTri(slot * 3), t1 = SWVisTri(slot * 3 + 1), t2 = SWVisTri(slot * 3 + 2);
    const float3 e1 = t0.xyz, e2 = t1.xyz, D = ray.Direction;
    const float3 r = cross(D, e1);
    const float a = dot(e2, r);
    const float f = 1 / a;
    const float3 sv = ray.Origin - t2.xyz;
    float u = saturate(f * dot(sv, r));
    const float3 q = cross(sv, e2);
    float v = saturate(f * dot(D, q));
    if (u + v > 1.f) { const float n = u + v; u /= n; v /= n; }
    const float d = max(f * dot(e1, q), 0.f);
    const uint geometry = asuint(t1.w);
    const bool front = (a > 0) != ((geometry & SW_GEOMETRY_MIRRORED) != 0);
    g_SWRay = ray;
    SWSetHitFull(asuint(t0.w), geometry, asuint(t2.w), d, front);
    g_SWBary = float2(u, v);
    g_SWNormal = normalize(cross(e2, e1) * (((geometry & SW_GEOMETRY_MIRRORED) != 0) ? -1.f : 1.f));
    BuiltInTriangleIntersectionAttributes attrib;
    attrib.barycentrics = float2(u, v);
    return attrib;
}

// A moving instance's tri 'tri' of primitive 'geometryIndex' (rasterized by SWRasterInstanceVS): the ray's hit
// on it, in world space with the instance's current transform, and the hit state
BuiltInTriangleIntersectionAttributes SWHitInstanceTriangle(uint instanceIndex, uint geometryIndex, uint tri, RayDesc ray)
{
    const TLASInstance instance = TLASInstances[instanceIndex];
    const uint meshIndex = instance.instanceID24_Mask8 & 0xFFFFFF;
    GeometryData geometry;
    GetGeometryData(meshIndex, geometryIndex, geometry);
    Vertex vertices[3];
    LoadVerticesPosUV0(meshIndex, tri, geometry, vertices);
    const float3 p0 = mul(instance.transform, float4(vertices[0].position, 1.f));
    const float3 p1 = mul(instance.transform, float4(vertices[1].position, 1.f));
    const float3 p2 = mul(instance.transform, float4(vertices[2].position, 1.f));
    const float3 edge1 = p1 - p0, edge2 = p2 - p0, D = ray.Direction;
    const float3 pv = cross(D, edge2);
    const float f = 1.f / dot(edge1, pv);
    const float3 tv = ray.Origin - p0;
    float u = saturate(f * dot(tv, pv));
    const float3 qv = cross(tv, edge1);
    float v = saturate(f * dot(D, qv));
    if (u + v > 1.f) { const float n = u + v; u /= n; v /= n; }
    const float d = max(f * dot(edge2, qv), 0.f);
    const float3 normal = cross(edge1, edge2);
    g_SWRay = ray;
    SWSetHitFull(instanceIndex, geometryIndex, tri, d, dot(D, normal) < 0.f);
    g_SWBary = float2(u, v);
    g_SWNormal = normalize(normal);
    BuiltInTriangleIntersectionAttributes attrib;
    attrib.barycentrics = float2(u, v);
    return attrib;
}

#if SW_RASTER

struct SWRasterOut
{
    float4 position : SV_Position;
};

// The camera rays' projection of a world space point: a pixel's ray direction is px * right' + py * up' + forward
SWRasterOut SWRasterProject(float3 p)
{
    const float3 rel = p - GetCamera().position;
    const float vx = dot(rel, GetCamera().right), vy = dot(rel, GetCamera().up), vz = dot(rel, GetCamera().forward);
    SWRasterOut o;
    // Reversed infinite depth: depth = near / view z (cleared to 0, nearer is greater)
    o.position = float4(vx / (GetCamera().aspect * GetCamera().tanHalfFovY), vy / GetCamera().tanHalfFovY, SW_RASTER_NEAR, vz);
    return o;
}

SWRasterOut SWRasterVS(uint vertexID : SV_VertexID)
{
    // A tri is (v2 - v0), (v1 - v0), v0: see the traversal above
    const uint slot = vertexID / 3, corner = vertexID % 3;
    float3 p = SWTri(slot * 3 + 2).xyz;
    if (corner == 1) p += SWTri(slot * 3 + 1).xyz;
    else if (corner == 2) p += SWTri(slot * 3).xyz;

    return SWRasterProject(p);
}


float4 SWRasterPS(SWRasterOut i, uint slot : SV_PrimitiveID) : SV_Target
{
    // Alpha testing: the any hit shader of the ray traced pass, on the pixel centre's ray
    const uint geometry = asuint(SWTri(slot * 3 + 1).w);
    if ((geometry & SW_GEOMETRY_OPAQUE) == 0)
    {
        const RayDesc ray = SWCameraRay(i.position.xy, float2(GetCamera().resolution));
        BuiltInTriangleIntersectionAttributes attrib = SWHitTriangle(slot, ray);
        PackedPayload payload = (PackedPayload)0;
        g_SWIgnore = false;
        SW_AHS(payload, attrib);
        if (g_SWIgnore) discard;
    }
    return float4(float(slot + 1), 0.f, 0.f, 0.f);
}

// Moving instances: one draw per primitive, SWConst.dims.x its instance and .y its primitive (geometry index),
// with the instance's current transform. The visibility is then (tri + 1, instance + 1, primitive).
SWRasterOut SWRasterInstanceVS(uint vertexID : SV_VertexID)
{
    const TLASInstance instance = TLASInstances[SWConst.dims.x];
    const uint meshIndex = instance.instanceID24_Mask8 & 0xFFFFFF;
    GeometryData geometry;
    GetGeometryData(meshIndex, SWConst.dims.y, geometry);
    Vertex vertices[3];
    LoadVerticesPosUV0(meshIndex, vertexID / 3, geometry, vertices);
    const uint corner = vertexID % 3;
    const float3 p = (corner == 0) ? vertices[0].position : (corner == 1) ? vertices[1].position : vertices[2].position;
    return SWRasterProject(mul(instance.transform, float4(p, 1.f)));
}

float4 SWRasterInstancePS(SWRasterOut i, uint tri : SV_PrimitiveID) : SV_Target
{
    return float4(float(tri + 1), float(SWConst.dims.x + 1), float(SWConst.dims.y), 0.f);
}

#else

// The primary ray, from the visibility target (GBufferD, which the pass overwrites afterwards)
void SWVisibilityTrace(RayDesc ray, inout PackedPayload payload)
{
    g_SWRay = ray;
    const float4 visibility = GetRWTex2D(GBUFFERD_INDEX)[g_SWLaunch.xy];
    const uint id = (uint)visibility.x;
    if (id == 0)
    {
        SW_MISS(payload);
        return;
    }
    BuiltInTriangleIntersectionAttributes attrib;
    if (visibility.y > 0.5f) attrib = SWHitInstanceTriangle((uint)visibility.y - 1, (uint)visibility.z, id - 1, ray); // a moving instance's
    else attrib = SWHitTriangle(id - 1, ray);
    SW_PRIMARY_CHS(payload, attrib);
}

#define TraceRay(tlas, flags, mask, hitGroupOffset, geometryMultiplier, missIndex, ray, payload) SWTraceRay(flags, ray, payload)

// ---[ The ray generation shader ]---

#ifdef SW_RAY_ORDER
// Probe rays in coherent order (SWRayOrderTable, DDGI_D3D12.cpp): lane -> the SDK's ray index, so that a wave of 32
// traces a compact cap of neighbouring directions. Only the order changes: each ray is still stored under its own
// index. SW_RAY_ORDER is the ray count the tables are for; any other count keeps the SDK's order.
static const uint g_SWRayOrderAll[SW_RAY_ORDER] = SW_RAY_ORDER_ALL;
static const uint g_SWRayOrderFree[SW_RAY_ORDER - 32] = SW_RAY_ORDER_FREE; // the rays after the 32 fixed ones
int SWProbeRayOrder(int lane, int numRays, bool fixedRays)
{
    if (numRays != SW_RAY_ORDER || lane >= SW_RAY_ORDER) return lane;
    if (!fixedRays) return int(g_SWRayOrderAll[lane]);
    return lane < 32 ? lane : 32 + int(g_SWRayOrderFree[lane - 32]); // (the fixed rays are a set of their own)
}
#endif

#include SW_RGS_FILE

#if SW_RAY_STATS
// RTXGI_SW_STATS: the traversal's work this frame, summed per wave (DDGI_D3D12.cpp clears and reads it back)
RWByteAddressBuffer SWRayStatsRW : register(u0, space3);
#define SW_RAY_STATS_SLOTS 32u // per counter (DDGI_D3D12.cpp's SW_RAY_STATS_SLOTS)
#endif

#if SW_PERSISTENT
// RTXGI_SW_PERSISTENT: this launch's ray counter (DDGI_D3D12.cpp zeroes a slot per launch). Persistent threads: each
// takes its next ray from the counter until the launch's rays are gone, so a long ray holds only its own thread's
// next work, and the GPU is not left with partial groups at the end. A plain atomic, no wave operations: legal in
// cs_5_0. tools/cudatrace measured it as fast as a wave taking 32 rays at a time (10 to 15% of the trace, RTX 4080).
RWByteAddressBuffer SWPersistentCounter : register(u0, space3);

[numthreads(SW_GROUP_X, SW_GROUP_Y, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    const uint3 dims = SWConst.dims;
    // (RTXGI_SW_PROBE_LIST: the slot's header, words 1 to 3: the list's offset from the slot, its probes, its mode (0
    // none: every probe of the launch; 1 a probe's rays side by side; 2 32 probes' same ray side by side))
    const uint3 listHeader = SWPersistentCounter.Load3(4);
    const uint listed = listHeader.y;
    // (words 4, 5: ddgi.ac.raysPerFrame, an entry's rays (0: all) and their stride: ray j * stride + the entry's slice)
    const uint2 listRays = SWPersistentCounter.Load2(16);
    g_SWSegmentPass = SWPersistentCounter.Load(24);
    const uint perEntry = listRays.x != 0u ? listRays.x : dims.x;
    const uint total = listHeader.z == 0u ? dims.x * dims.y * dims.z
                     : (listHeader.z == 3u ? listed : (listHeader.z == 1u ? perEntry * listed : ((listed + 31u) / 32u) * 32u * perEntry));
    for (;;)
    {
        uint ray;
        SWPersistentCounter.InterlockedAdd(0, 1, ray);
        if (ray >= total) return;
        if (listHeader.z != 0u)
        {
            uint e, r;
            g_SWLineMode = listHeader.z == 3u;
            if (listHeader.z == 3u) { e = ray; r = 0u; }
            else if (listHeader.z == 1u) { e = ray / perEntry; r = ray % perEntry; }
            else { const uint chunk = ray / 32u; r = chunk % perEntry; e = (chunk / perEntry) * 32u + (ray % 32u); }
            if (e >= listed) continue;
            const uint entry = SWPersistentCounter.Load(listHeader.x + e * 4u);
            if (listHeader.z == 3u) r = entry >> 24;  // (a line: its lattice line)
            else if (listRays.x != 0u) r = r * listRays.y + (entry >> 24);
            g_SWLaunch = uint3(r, entry & 0xFFFFu, (entry >> 16) & 0xFFu);
        }
        else
        // The launch index of a thread-per-ray dispatch, x fastest (a probe's rays side by side, as before)
        g_SWLaunch = uint3(ray % dims.x, (ray / dims.x) % dims.y, ray / (dims.x * dims.y));
        g_SWDitherRay = 0; g_SWDitherHit = 0; g_SWHitInstance = false; g_SWHitCluster = 0xFFFFFFFFu;
        SW_RAYGEN();
    }
}
#else
[numthreads(SW_GROUP_X, SW_GROUP_Y, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
#if SW_MERGED_VOLUMES
    // Several DDGIVolumes of the same ray dispatch size in one launch, their planes stacked in z
    g_SWVolumeOffset = id.z / SWConst.dims.z;
    id.z -= g_SWVolumeOffset * SWConst.dims.z;
#endif
    if (any(id >= SWConst.dims)) return;
    g_SWLaunch = id;
    SW_RAYGEN();
#if SW_RAY_STATS
#if SWK_STATS
    const uint4 sums = uint4(WaveActiveSum(g_SWKStatTraces), WaveActiveSum(g_SWKStatNodes), WaveActiveSum(g_SWKStatTris), WaveActiveSum(g_SWKStatEntries));
    const uint2 more = uint2(WaveActiveSum(g_SWKStatTop), WaveActiveCountBits(g_SWKStatTraces > 0u));
#else
    const uint4 sums = uint4(WaveActiveCountBits(true), 0u, 0u, 0u); // (the threads, as traces)
    const uint2 more = uint2(0u, sums.x);
#endif
    // Each counter spread over SW_RAY_STATS_SLOTS words, a wave adding to one picked by its group: the waves of a
    // launch all adding to one word hung the GPU (DXGI_ERROR_DEVICE_HUNG, the pile scenes on an RTX 4080), spread
    // they do not. DDGI_D3D12.cpp sums the slots.
    if (WaveIsFirstLane() && sums.x > 0u)
    {
        const uint slot = (id.x / 32u + id.y * 7u + id.z * 13u) & (SW_RAY_STATS_SLOTS - 1u);
        SWRayStatsRW.InterlockedAdd((0u * SW_RAY_STATS_SLOTS + slot) * 4u, sums.x);
        SWRayStatsRW.InterlockedAdd((1u * SW_RAY_STATS_SLOTS + slot) * 4u, sums.y);
        SWRayStatsRW.InterlockedAdd((2u * SW_RAY_STATS_SLOTS + slot) * 4u, sums.z);
        SWRayStatsRW.InterlockedAdd((3u * SW_RAY_STATS_SLOTS + slot) * 4u, sums.w);
        SWRayStatsRW.InterlockedAdd((4u * SW_RAY_STATS_SLOTS + slot) * 4u, more.x);
        SWRayStatsRW.InterlockedAdd((5u * SW_RAY_STATS_SLOTS + slot) * 4u, more.y);
    }
#endif
}
#endif // SW_PERSISTENT

#endif // SW_RASTER

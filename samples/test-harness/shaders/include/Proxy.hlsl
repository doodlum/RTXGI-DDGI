/*
* The ray tracing proxy's levels' vertices and indices (see SoftwareRT_D3D12.cpp, CreateSoftwareProxy), in the
* bindless ByteAddressBuffer array from SW_PROXY_ROOT (SoftwareRayGen.hlsl): its two BVH sets (4 slots), then
* per level PROXY_LEVEL_BUFFERS(level) + 0: vertices, + 1: indices (three per triangle), + 2: unused.
* Every triangle has three vertices of its own, so each corner has its own albedo.
*/

#ifndef PROXY_HLSL
#define PROXY_HLSL

#define PROXY_ALPHA        0x80000000u   // ProxyVertex::material: one of an alpha tested triangle's own three
#define PROXY_VERTEX_BYTES 64
#define PROXY_MAX_LEVELS   6u
#define PROXY_LEVEL_SLOTS  3u
#define PROXY_LEVEL_BUFFERS(level) (SW_PROXY_ROOT + 4u + (level) * PROXY_LEVEL_SLOTS)

struct ProxyVertex
{
    float3 albedo;      // baked
    float3 normal;
    uint   material;    // | PROXY_ALPHA
    float2 uv;
    uint   tri;         // its triangle
    float  coverage;    // alpha tested: baked, the share of the triangle that passes the alpha test
    float3 position;    // world space
    float3 emissive;    // baked: the full detail surface's, averaged over the triangle
};

// Emissive in a vertex's last word: 9 bits a channel over a shared 5 bit exponent (values up to 65536)
uint ProxyPackEmissive(float3 c)
{
    c = clamp(c, 0.f, 65536.f);
    const float m = max(c.r, max(c.g, c.b));
    if (m <= 0.f) return 0u;
    const int e = clamp((int)ceil(log2(m)) + 15, 0, 31);
    const uint3 q = min((uint3)(c / exp2(float(e - 15)) * 511.f + 0.5f), 511u);
    return q.r | (q.g << 9) | (q.b << 18) | ((uint)e << 27);
}

float3 ProxyUnpackEmissive(uint w)
{
    return float3(w & 511u, (w >> 9) & 511u, (w >> 18) & 511u) * (exp2(float(w >> 27) - 15.f) / 511.f);
}

ProxyVertex ProxyUnpackVertex(uint4 a, uint4 b, uint4 c, uint4 d)
{
    ProxyVertex v;
    v.albedo = asfloat(a.xyz);
    v.normal = asfloat(b.xyz);
    v.material = b.w;
    v.uv = asfloat(c.xy);
    v.tri = c.z;
    v.coverage = asfloat(c.w);
    v.position = asfloat(d.xyz);
    v.emissive = ProxyUnpackEmissive(d.w);
    return v;
}

ProxyVertex ProxyLoadVertex(uint level, uint index)
{
    ByteAddressBuffer buffer = ByteAddrBuffer[NonUniformResourceIndex(PROXY_LEVEL_BUFFERS(level))];
    const uint address = index * PROXY_VERTEX_BYTES;
    return ProxyUnpackVertex(buffer.Load4(address), buffer.Load4(address + 16), buffer.Load4(address + 32), buffer.Load4(address + 48));
}

uint3 ProxyLoadIndices(uint level, uint tri)
{
    return ByteAddrBuffer[NonUniformResourceIndex(PROXY_LEVEL_BUFFERS(level) + 1)].Load3(tri * 12);
}

Material ProxyMaterial(uint material)
{
    GeometryData geometry = (GeometryData)0;
    geometry.materialIndex = material & ~PROXY_ALPHA;
    return GetMaterial(geometry);
}

#endif // PROXY_HLSL

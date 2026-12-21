// The HLSL kernel (shaders/include/SWKernel.hlsl), trace only: the reference SWTrace.cu is timed against.
// Rays and hits are laid out as in SWTrace.cu. Compiled by cudatrace.exe with dxc, cs_6_6, as the harness does.

#define SWK_ALPHA_MODE 2
#ifndef GROUP
#define GROUP 64
#endif

ByteAddressBuffer   Top   : register(t0);
ByteAddressBuffer   Nodes : register(t1);
ByteAddressBuffer   Tris  : register(t2);
ByteAddressBuffer   Attr  : register(t3);
ByteAddressBuffer   Rays  : register(t4);
RWByteAddressBuffer Hits  : register(u0);
RWByteAddressBuffer Counter : register(u1); // PERSISTENT: the next ray to take (zeroed before)
cbuffer Consts : register(b0) { uint rayCount; uint anyHit; uint groupsX; uint pad; };

#define SWK_TOP4(i)  asfloat(Top.Load4((i) * 16u))
#define SWK_NODE4(i) asfloat(Nodes.Load4((i) * 16u))
#define SWK_TRI4(i)  asfloat(Tris.Load4((i) * 16u))
#define SWK_ATTR4(a) Attr.Load4(a)
#define SWK_ATTR2(a) Attr.Load2(a)
#define SWK_DITHER(tri) 0.5f
#include "SWKernel.hlsl"

void TraceOne(uint i)
{
    const float4 a = asfloat(Rays.Load4(i * 32u)), b = asfloat(Rays.Load4(i * 32u + 16u));
    const SWKHit h = SWKTrace(a.xyz, b.xyz, a.w, b.w, anyHit != 0);
    Hits.Store4(i * 16u, uint4(h.found ? asuint(h.t) : 0xFFFFFFFFu, h.tri, h.instance, (h.found ? 1u : 0u) | (h.front ? 2u : 0u)));
}

[numthreads(GROUP, 1, 1)]
void CS(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
#if PERSISTENT == 2
    // Persistent threads with no wave operations (Direct3D 11, cs_5_0): each thread takes its next ray alone
    for (;;)
    {
        uint i;
        Counter.InterlockedAdd(0, 1, i);
        if (i >= rayCount) return;
        TraceOne(i);
    }
#elif PERSISTENT
    // Persistent waves, as SWTracePersistent: each wave takes its lane count of rays at a time
    for (;;)
    {
        uint base = 0;
        if (WaveIsFirstLane()) Counter.InterlockedAdd(0, WaveGetLaneCount(), base);
        base = WaveReadLaneFirst(base);
        if (base >= rayCount) return;
        const uint i = base + WaveGetLaneIndex();
        if (i < rayCount) TraceOne(i);
    }
#else
    const uint i = (gid.y * groupsX + gid.x) * GROUP + gtid.x;
    if (i < rayCount) TraceOne(i);
#endif
}

/*
* The albedo of the software trace's last hit (g_SWHit, on the full detail scene), filtered to a footprint: the
* texture's mip is the one whose texels match 'footprint' world units on the hit triangle (its UV density), so
* samples spread 'footprint' apart average the texture between them instead of aliasing it. Used by the vertex
* albedo bake (ProxyBakeRGS.hlsl, footprint = its sample spacing) and the reference albedo debug view
* (DebugViewRGS.hlsl, footprint = the pixel's).
*/

#ifndef HIT_ALBEDO_HLSL
#define HIT_ALBEDO_HLSL

// The emissive at the current hit (hit state macros), its texture at a middle mip: for bakes
float3 HitEmissive(float2 barycentrics)
{
    GeometryData geometry;
    GetGeometryData(InstanceID(), GeometryIndex(), geometry);
    const Material material = GetMaterial(geometry);
    float3 emissive = material.emissiveColor;
    if (material.emissiveTexIdx < 0 || !any(emissive > 0.f)) return emissive;
    Vertex vertices[3];
    LoadVerticesPosUV0(InstanceID(), PrimitiveIndex(), geometry, vertices);
    const float3 b = float3(1.f - barycentrics.x - barycentrics.y, barycentrics.x, barycentrics.y);
    const float2 uv = vertices[0].uv0 * b.x + vertices[1].uv0 * b.y + vertices[2].uv0 * b.z;
    uint width, height, numLevels;
    GetTex2D(material.emissiveTexIdx).GetDimensions(0, width, height, numLevels);
    return emissive * GetTex2D(material.emissiveTexIdx).SampleLevel(GetBilinearWrapSampler(), uv, numLevels / 2.f).rgb;
}

float3 HitAlbedoFootprint(float2 barycentrics, float footprint)
{
    GeometryData geometry;
    GetGeometryData(InstanceID(), GeometryIndex(), geometry);
    const Material material = GetMaterial(geometry);
    float3 albedo = material.albedo;
    if (material.albedoTexIdx < 0) return albedo;

    Vertex vertices[3];
    LoadVerticesPosUV0(InstanceID(), PrimitiveIndex(), geometry, vertices);
    const float3 b = float3(1.f - barycentrics.x - barycentrics.y, barycentrics.x, barycentrics.y);
    const float2 uv = vertices[0].uv0 * b.x + vertices[1].uv0 * b.y + vertices[2].uv0 * b.z;

    // The triangle's UV area per world area (its texel density, before the texture's size)
    const float3x4 o2w = ObjectToWorld3x4();
    const float3 p0 = mul(o2w, float4(vertices[0].position, 1.f));
    const float3 p1 = mul(o2w, float4(vertices[1].position, 1.f));
    const float3 p2 = mul(o2w, float4(vertices[2].position, 1.f));
    const float worldArea = length(cross(p1 - p0, p2 - p0));
    const float2 e1 = vertices[1].uv0 - vertices[0].uv0, e2 = vertices[2].uv0 - vertices[0].uv0;
    const float uvArea = abs(e1.x * e2.y - e2.x * e1.y);

    Texture2D<float4> tex = GetTex2D(material.albedoTexIdx);
    uint width, height, numLevels;
    tex.GetDimensions(0, width, height, numLevels);
    // Texels across the footprint: footprint * sqrt(uv per world area) * texture size
    const float texels = footprint * sqrt(uvArea / max(worldArea, 1e-12f)) * sqrt(float(width) * float(height));
    const float mip = clamp(log2(max(texels, 1.f)), 0.f, float(numLevels - 1));
    return albedo * tex.SampleLevel(GetBilinearWrapSampler(), uv, mip).rgb;
}

#endif // HIT_ALBEDO_HLSL

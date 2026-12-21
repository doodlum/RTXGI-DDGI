/*
* Copyright (c) 2019-2023, NVIDIA CORPORATION.  All rights reserved.
*
* NVIDIA CORPORATION and its licensors retain all intellectual property
* and proprietary rights in and to this software, related documentation
* and any modifications thereto.  Any use, reproduction, disclosure or
* distribution of this software and related documentation without an express
* license agreement from NVIDIA CORPORATION is strictly prohibited.
*/

#ifndef LIGHTING_HLSL
#define LIGHTING_HLSL

#include "Common.hlsl"
#include "Descriptors.hlsl"

float SpotAttenuation(float3 spotDirection, float3 lightDirection, float umbra, float penumbra)
{
    // Spot attenuation function from Frostbite, pg 115 in RTR4
    float cosTheta = saturate(dot(spotDirection, lightDirection));
    float t = saturate((cosTheta - cos(umbra)) / (cos(penumbra) - cos(umbra)));
    return t * t;
}

float LightWindowing(float distanceToLight, float maxDistance)
{
    return pow(saturate(1.f - pow((distanceToLight / maxDistance), 4)), 2);
}

float LightFalloff(float distanceToLight)
{
    return 1.f / pow(max(distanceToLight, 1.f), 2);
}

/**
 * Computes the visibility factor for a given vector to a light.
 */
float LightVisibility(
    Payload payload,
    float3 lightVector,
    float tmax,
    float normalBias,
    float viewBias,
    RaytracingAccelerationStructure bvh)
{
#if defined(SW_PROBE_NO_SHADOW) && SW_PROBE_NO_SHADOW
    return 1.f; // (timing only: the shadow rays' share of the probe trace)
#endif
    RayDesc ray;
    ray.Origin = payload.worldPosition + (payload.normal * normalBias); // TODO: not using viewBias!
    ray.Direction = normalize(lightVector);
    ray.TMin = 0.f;
    ray.TMax = tmax;

    // Trace a visibility ray
    // Skip the CHS to avoid evaluating materials
    PackedPayload packedPayload = (PackedPayload)0;
    TraceRay(
        bvh,
        RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER,
        0xFF,
        0,
        0,
        0,
        ray,
        packedPayload);

    return (packedPayload.hitT < 0.f);
}

/**
 * Evaluate direct lighting and showing for the current surface and the spot light.
 */
float3 EvaluateSpotLight(
    Payload payload,
    float normalBias,
    float viewBias,
    RaytracingAccelerationStructure bvh,
    StructuredBuffer<Light> lights)
{
    float3 color = 0;
    for (uint lightIndex = 0; lightIndex < GetNumSpotLights(); lightIndex++)
    {
        // Get the index of the light
        uint index = (HasDirectionalLight() + lightIndex);

        // Load the spot light
        Light spotLight = lights[index];

        float3 lightVector = (spotLight.position - payload.worldPosition);
        float  lightDistance = length(lightVector);

        // Early out, light energy doesn't reach the surface
        if (lightDistance > spotLight.radius) continue;

        float tmax = (lightDistance - viewBias);
        float visibility = LightVisibility(payload, lightVector, tmax, normalBias, viewBias, bvh);

        // Early out, this light isn't visible from the surface
        if (visibility <= 0.f) continue;

        // Compute lighting
        float3 lightDirection = normalize(lightVector);
        float  nol = max(dot(payload.normal, lightDirection), 0.f);
        float3 spotDirection = normalize(spotLight.direction);
        float  attenuation = SpotAttenuation(spotDirection, -lightDirection, spotLight.umbraAngle, spotLight.penumbraAngle);
        float  falloff = LightFalloff(lightDistance);
        float  window = LightWindowing(lightDistance, spotLight.radius);

        color += spotLight.power * spotLight.color * nol * attenuation * falloff * window * visibility;
    }
    return color;
}

/**
 * Evaluate direct lighting for the current surface and all influential point lights.
 */
float3 EvaluatePointLight(
    Payload payload,
    float normalBias,
    float viewBias,
    RaytracingAccelerationStructure bvh,
    StructuredBuffer<Light> lights)
{
    float3 color = 0;
    for (uint lightIndex = 0; lightIndex < GetNumPointLights(); lightIndex++)
    {
        // Get the index of the point light
        uint index = HasDirectionalLight() + GetNumSpotLights() + lightIndex;

        // Load the point light
        Light pointLight = lights[index];

        float3 lightVector = (pointLight.position - payload.worldPosition);
        float  lightDistance = length(lightVector);

        // Early out, light energy doesn't reach the surface
        if (lightDistance > pointLight.radius) continue;

        float tmax = (lightDistance - viewBias);
        float visibility = LightVisibility(payload, lightVector, tmax, normalBias, viewBias, bvh);

        // Early out, this light isn't visible from the surface
        if (visibility <= 0.f) continue;

        // Compute lighting
        float3 lightDirection = normalize(lightVector);
        float  nol = max(dot(payload.normal, lightDirection), 0.f);
        float  falloff = LightFalloff(lightDistance);
        float  window = LightWindowing(lightDistance, pointLight.radius);

        color += pointLight.power * pointLight.color * nol * falloff * window * visibility;
    }
    return color;
}

/**
 * Evaluate direct lighting for the current surface and the directional light.
 */
float3 EvaluateDirectionalLight(
    Payload payload,
    float normalBias,
    float viewBias,
    RaytracingAccelerationStructure bvh,
    StructuredBuffer<Light> lights)
{
    // Load the directional light data (directional light is always the first light)
    Light directionalLight = lights[0];

    float visibility = LightVisibility(payload, -directionalLight.direction, 1e27f, normalBias, viewBias, bvh);

    // Early out, the light isn't visible from the surface
    if (visibility <= 0.f) return float3(0.f, 0.f, 0.f);

    // Compute lighting
    float3 lightDirection = -normalize(directionalLight.direction);
    float  nol = max(dot(payload.shadingNormal, lightDirection), 0.f);

    return directionalLight.power * directionalLight.color * nol * visibility;
}

/**
 * Computes the diffuse reflection of light off the given surface (direct lighting).
 */
float3 DirectDiffuseLighting(
    Payload payload,
    float normalBias,
    float viewBias,
    RaytracingAccelerationStructure bvh,
    StructuredBuffer<Light> lights)
{
    float3 brdf = (payload.albedo / PI);
    float3 lighting = 0.f;

    if (HasDirectionalLight())
    {
        lighting += EvaluateDirectionalLight(payload, normalBias, viewBias, bvh, lights);
    }

    if (GetNumSpotLights() > 0)
    {
        lighting += EvaluateSpotLight(payload, normalBias, viewBias, bvh, lights);
    }

    if (GetNumPointLights() > 0)
    {
        lighting += EvaluatePointLight(payload, normalBias, viewBias, bvh, lights);
    }

    return (brdf * lighting);
}

/**
 * What a spot or point light gives the surface with nothing in the way.
 */
float3 LocalLightUnshadowed(Payload payload, Light light, bool spot, out float3 lightVector, out float lightDistance)
{
    lightVector = (light.position - payload.worldPosition);
    lightDistance = length(lightVector);
    if (lightDistance > light.radius) return float3(0.f, 0.f, 0.f);
    const float3 lightDirection = lightVector / max(lightDistance, 1e-6f);
    const float nol = max(dot(payload.normal, lightDirection), 0.f);
    float attenuation = 1.f;
    if (spot) attenuation = SpotAttenuation(normalize(light.direction), -lightDirection, light.umbraAngle, light.penumbraAngle);
    return light.power * light.color * (nol * attenuation * LightFalloff(lightDistance) * LightWindowing(lightDistance, light.radius));
}

/**
 * Direct lighting for a probe ray's hit, at a cost that does not grow with the number of lights: a shadow ray
 * for the directional light, and one for the spot and point lights together. That one goes to a light chosen
 * in proportion to what each gives unshadowed (one pass over the lights, no ray), and the light's part is
 * scaled by the inverse of its chance. The estimate is unbiased; a probe's rays and its history average the
 * noise. With one spot or point light it is the same as DirectDiffuseLighting.
 * u is a random number in [0, 1), new for every hit and frame.
 */
float3 DirectDiffuseLightingStochastic(
    Payload payload,
    float normalBias,
    float viewBias,
    RaytracingAccelerationStructure bvh,
    StructuredBuffer<Light> lights,
    float u)
{
    float3 lighting = 0.f;
    if (HasDirectionalLight()) lighting += EvaluateDirectionalLight(payload, normalBias, viewBias, bvh, lights);

    const uint first = HasDirectionalLight(), numSpot = GetNumSpotLights(), count = numSpot + GetNumPointLights();
    float total = 0.f, chosenWeight = 0.f;
    uint chosen = 0xFFFFFFFF;
    for (uint lightIndex = 0; lightIndex < count; lightIndex++)
    {
        float3 lightVector;
        float lightDistance;
        const float3 unshadowed = LocalLightUnshadowed(payload, lights[first + lightIndex], lightIndex < numSpot, lightVector, lightDistance);
        const float weight = max(unshadowed.r, max(unshadowed.g, unshadowed.b));
        if (weight <= 0.f) continue;
        // (a weighted reservoir of one, drawn with the one random number)
        total += weight;
        const float chance = weight / total;
        if (u < chance) { chosen = lightIndex; chosenWeight = weight; u = u / chance; }
        else u = (u - chance) / max(1.f - chance, 1e-6f);
    }
    if (chosen != 0xFFFFFFFF)
    {
        float3 lightVector;
        float lightDistance;
        const float3 unshadowed = LocalLightUnshadowed(payload, lights[first + chosen], chosen < numSpot, lightVector, lightDistance);
        const float visibility = LightVisibility(payload, lightVector, (lightDistance - viewBias), normalBias, viewBias, bvh);
        lighting += unshadowed * (visibility * total / chosenWeight);
    }
    return ((payload.albedo / PI) * lighting);
}

#endif // LIGHTING_HLSL

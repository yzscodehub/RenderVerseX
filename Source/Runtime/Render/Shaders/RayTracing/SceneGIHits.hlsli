#ifndef RVX_SCENE_GI_HITS_HLSLI
#define RVX_SCENE_GI_HITS_HLSLI

#include "SceneGIMask.hlsli"

// Scene GI uses one recursion level. All segments, including the second
// interface of a dielectric and lighting visibility, originate in raygen.
GIPayload GITraceSceneSegment(float3 position, float3 direction, float nearT,
                              uint seed, uint mode, uint expectedInstance)
{
    GIPayload p = (GIPayload)0;
    p.valid = 1u;
    p.sceneSeed = seed;
    p.sceneMode = mode;
    p.instance = expectedInstance;
    RayDesc ray;
    ray.Origin = position;
    ray.Direction = direction;
    ray.TMin = nearT;
    ray.TMax = GICameraAndDistance.w;
    TraceRay(GIScene, RAY_FLAG_NONE, 255, 0, 1, 0, ray, p);
    return p;
}

[shader("miss")]
void DiffuseGIMiss(inout GIPayload payload)
{
    payload.hit = GI_MISS;
}

[shader("anyhit")]
void DiffuseGIAnyHit(inout GIPayload payload, BuiltInTriangleIntersectionAttributes hit)
{
    // Each candidate's decision is independent of traversal order. A
    // shadow query must also respect non-casters marked opaque in the BLAS.
    const uint id = InstanceID();
    uint count, stride;
    GIMaterials.GetDimensions(count, stride);
    if (id >= count) { GIInvalid(1u); payload.valid = 0; return; }
    const RayTracingInstanceMaterialMetadata m = GIMaterials[id];
    if (payload.sceneMode == RVX_SCENE_VISIBILITY && (m.Flags & RT_MATERIAL_SHADOW_CASTER) == 0u)
    {
        IgnoreHit();
        return;
    }
    const bool masked = (m.Flags & RT_MATERIAL_ALPHA_TEST) != 0u;
    const bool coverage = m.ShadingModel == 0u && (m.Flags & RT_MATERIAL_TRANSPARENT) != 0u;
    if (!masked && !coverage)
        return;
    float alpha;
    if (!GISceneCandidateAlpha(hit, m, masked, alpha))
    {
        payload.valid = 0;
        return;
    }
    if (masked && alpha < m.MaterialFactors.z)
    {
        if ((GISceneLimits.y & GI_SCENE_AUDIT_MASKS) != 0u)
        {
            if (!GISceneCountMask(GI_SCENE_MASK_IGNORED))
            {
                payload.valid = 0u;
                return;
            }
        }
        IgnoreHit();
        return;
    }
    if (coverage)
    {
        // Monte Carlo coverage for straight-alpha surfaces. Retained hits
        // shade at full weight. Do not apply opacity again in closest hit.
        uint key = GIHash(payload.sceneSeed ^ GIHash(id) ^ GIHash(PrimitiveIndex() + 0xd1b54a35u));
        float sampleCoverage = float(key >> 8u) * (1.0 / 16777216.0);
        if (sampleCoverage >= saturate(alpha))
            IgnoreHit();
    }
}

[shader("closesthit")]
void DiffuseGIClosestHit(inout GIPayload payload, BuiltInTriangleIntersectionAttributes hit)
{
    if (payload.valid == 0u)
        return;
    GIResolvedSurface surface;
    float alpha;
#if RVX_SCENE_GI_SURFACE_CACHE
    const bool shading = payload.sceneMode == RVX_SCENE_SHADE || payload.sceneMode == RVX_SCENE_RADIANCE;
    if (!GISceneResolve(hit, surface, alpha, shading)) { payload.valid = 0u; return; }
#else
    if (!GISceneResolve(hit, surface, alpha)) { payload.valid = 0u; return; }
#endif
    const bool solid = (surface.material.parameters.header.y & RVX_MATERIAL_TRANSPORT_SOLID) != 0u;
    if (payload.sceneMode == RVX_SCENE_EXIT &&
        (!solid || InstanceID() != payload.instance || HitKind() != HIT_KIND_TRIANGLE_BACK_FACE))
    {
        // Nonmatching intersections are real blockers, never a fabricated
        // exit. No further radiance may be collected along this segment.
        payload.hit = GI_DIFFUSE;
        return;
    }
    payload.instance = InstanceID();
    payload.position = surface.position;
    payload.normal = surface.normal;
    const bool shade = payload.sceneMode == RVX_SCENE_SHADE;
    const bool lights = RVXSceneCanEvaluateLights(shade, surface.unlit, any(GISceneLightCounts() != 0u));
    const RVXSceneTransportChoice choice = RVXSceneChooseTransport(
        surface.diffuse, surface.transmission, shade || payload.sceneMode == RVX_SCENE_RADIANCE,
        lights, GIHash(payload.sceneSeed ^ 0x439bf169u) >> 8u);
    payload.transport = (choice.transmit ? surface.transmission : surface.diffuse) * choice.weight;
    payload.emission = surface.emission;
    payload.hit = choice.transmit ? GI_TRANSMISSION : GI_DIFFUSE;
    if (solid)
    {
        payload.sceneFlags = RVX_SCENE_SOLID_HIT;
        if (HitKind() == HIT_KIND_TRIANGLE_FRONT_FACE)
            payload.sceneFlags |= RVX_SCENE_SOLID_ENTRY;
        payload.volume = float4(surface.material.attenuationColor, surface.material.ior);
        payload.attenuationDistance = surface.material.attenuationDistance;
    }
#if RVX_SCENE_GI_RADIANCE_CACHE
    // Visibility and transmission always trace the original scene. The
    // radiance cache can replace only a subsequent diffuse continuation.
    if (shade && !surface.unlit && !solid && !choice.transmit &&
        (surface.materialFlags & (RT_MATERIAL_ALPHA_TEST | RT_MATERIAL_TRANSPARENT)) == 0u)
    {
        payload.sceneFlags |= RVX_SCENE_CACHEABLE;
        if (HitKind() == HIT_KIND_TRIANGLE_FRONT_FACE) payload.sceneFlags |= RVX_SCENE_FRONT;
        payload.primitive = PrimitiveIndex();
    }
#endif
#if RVX_SCENE_GI_ADAPTIVE
    // A coverage hit can elect a diffuse lobe. Signed distance alone
    // therefore cannot establish that this path is safe for another pixel.
    if (solid || choice.transmit || (surface.materialFlags &
                                   (RT_MATERIAL_ALPHA_TEST | RT_MATERIAL_TRANSPARENT)) != 0u)
        payload.sceneFlags |= RVX_ADAPTIVE_BOUNDARY;
#endif
    if (lights && !choice.transmit)
    {
        GISelectSceneLights(surface, -WorldRayDirection(), payload);
        payload.direct *= choice.weight;
        payload.selected *= choice.weight;
    }
}

// A regular segment entering a solid uses the actual next intersection,
// along the refracted ray. A miss, an obstruction, a degenerate crossing
// or total internal reflection never licenses the sky behind the solid.
bool GITraverseSceneVolume(GIPayload entry, inout float3 position, inout float3 direction,
                           inout float3 throughput, inout uint rays, inout uint hits,
                           inout uint transmission, inout bool valid
#if RVX_SCENE_GI_RADIANCE_CACHE
                           , inout float3 tailWeight
#endif
                           )
{
    if ((entry.sceneFlags & RVX_SCENE_SOLID_ENTRY) == 0u || entry.volume.w < 1.0)
        return false;
    float3 inside;
    float enterPower;
    if (!RVXSolidInterface(direction, entry.normal, rcp(entry.volume.w), inside, enterPower))
        return false;
    const float originScale = max(1.0, RVXTransportPeak(abs(entry.position)));
    const float nearT = max(1.0e-5, 4.76837158e-7 * originScale);
    GIPayload leaving = GITraceSceneSegment(entry.position, inside, nearT,
        GIHash(entry.sceneSeed ^ 0xcd89ef21u), RVX_SCENE_EXIT, entry.instance);
    ++rays;
    if (leaving.hit != GI_MISS)
        ++hits;
    if (leaving.valid == 0u) { valid = false; return false; }
    if (leaving.hit != GI_TRANSMISSION || (leaving.sceneFlags & RVX_SCENE_SOLID_HIT) == 0u ||
        leaving.instance != entry.instance)
        return false;
    const float pathLength = dot(leaving.position - entry.position, inside);
    float3 outside;
    float exitPower;
    if (!isfinite(pathLength) || pathLength < nearT ||
        !RVXSolidInterface(inside, leaving.normal, entry.volume.w, outside, exitPower))
        return false;
#if RVX_SCENE_GI_RADIANCE_CACHE
    const float3 factor = entry.transport * (enterPower * exitPower) *
                          RVXVolumeTransmittance(entry.volume.rgb, entry.attenuationDistance, pathLength);
    throughput *= factor;
    tailWeight *= factor;
#else
    throughput *= entry.transport * (enterPower * exitPower) *
                  RVXVolumeTransmittance(entry.volume.rgb, entry.attenuationDistance, pathLength);
#endif
    position = leaving.position + outside * nearT;
    direction = outside;
    transmission += 2u;
    return true;
}

#endif

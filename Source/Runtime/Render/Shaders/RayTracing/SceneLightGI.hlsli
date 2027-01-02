#ifndef RVX_SCENE_LIGHT_GI_HLSLI
#define RVX_SCENE_LIGHT_GI_HLSLI

// LightManager::LightConstants, 2176 bytes in a 2304-byte binding.
// The raster shadow atlas is not a source of ray visibility or shadow intent.
cbuffer GISceneLightConstants : register(b14)
{
    float4 GISceneSunDirectionLux;
    uint4 GISceneSunColorAndShadowBits;
    float4x4 GISceneSunLightSpace;
    uint GIScenePointCount;
    uint GISceneSpotCount;
    float2 GISceneLightPadding;
    float4x4 GISceneLocalShadowMatrices[32];
    uint GISceneLocalShadowPages;
    float GISceneLocalShadowInvResolution;
    float GISceneLocalShadowDepthBias;
    float GISceneLocalShadowNormalBias;
};
StructuredBuffer<PointLight> GIScenePointLights : register(t15);
StructuredBuffer<SpotLight> GISceneSpotLights : register(t16);

static const uint GI_POINT_LIGHT_MAGIC = 0x53474c31u;
static const uint GI_POINT_LIGHT_INVALID = 0x80000u;
static const uint GI_POINT_HEADER_OFFSET = 48u;
static const uint GI_POINT_SHADOW_RAYS_OFFSET = 60u;
static const uint GI_POINT_VISIBLE_OFFSET = 64u;
static const uint GI_POINT_EXHAUSTED_OFFSET = 68u;
static const uint GI_POINT_DIAGNOSTIC_BYTES = 128u;
static const uint GI_SCENE_OPACITY_ONLY = 1u;
static const uint GI_SCENE_SHARE_RECEIVERS = 2u;
static const uint GI_SCENE_AUDIT_MASKS = 4u;
static const uint GI_SCENE_COMPARE_OPACITY = 8u;
#if RVX_SCENE_GI_SCREEN
static const uint GI_SCENE_SCREEN_TRACE = 16u;
static const uint GI_SCENE_SCREEN_VERIFY = 32u;
static const uint GI_SCENE_SCREEN_TAG = 0x53434e32u;
#endif
// Each primary path may add only one visibility connection. The
// host bounds both loops using the actual extent, lobes and samples.

struct GIPointLightSamples
{
    uint shadowRays;
    uint visible;
    uint exhausted;
    uint evaluations;
    uint maxPath;
    uint maxShadow;
    uint endpointStops;
#if RVX_SCENE_GI_ADAPTIVE
    uint boundaries;
#endif
#if RVX_SCENE_GI_SCREEN
    uint screenResult;
#endif
};

uint3 GISceneLightCounts()
{
    return uint3(GIPointLightHeader.w & 1u, GIScenePointCount, GISceneSpotCount);
}

bool GISceneMaskFits(uint mask, uint start, uint count)
{
    if (count <= start)
        return mask == 0u;
    if (count >= start + 32u)
        return true;
    return (mask >> (count - start)) == 0u;
}

bool GIValidatePointLights()
{
    uint bytes, points, pointStride, spots, spotStride;
    GIDiagnostics.GetDimensions(bytes);
    GIScenePointLights.GetDimensions(points, pointStride);
    GISceneSpotLights.GetDimensions(spots, spotStride);
    const uint flags = GIPointLightHeader.w;
    const uint sampling = GISceneLimits.y;
    const uint comparison = GI_SCENE_OPACITY_ONLY | GI_SCENE_AUDIT_MASKS;
#if RVX_SCENE_GI_GATHER
#if RVX_SCENE_GI_ADAPTIVE
    const uint supported = 576u | GI_SCENE_OPACITY_ONLY;
    const uint2 tiles = (GIExtentSamplesSeed.xy + 7u) >> 3u;
    const uint2 current = GIPointLightHeader.yz;
    const uint2 prior = GIAdaptiveControl.zw;
    const uint2 predecessor = uint2(current.x - 1u, current.y - (current.x == 0u ? 1u : 0u));
    if ((sampling & 576u) != 576u || GISceneLimits.w != RVX_PROBE_GRID_TAG ||
        GIAdaptiveControl.x != RVX_ADAPTIVE_TAG ||
        (GIAdaptiveControl.y != RVX_ADAPTIVE_OBSERVE && GIAdaptiveControl.y != RVX_ADAPTIVE_REUSE) ||
        (any(prior != 0u) && any(prior != predecessor)) ||
        (bytes != RVX_ADAPTIVE_HEADER && bytes != RVX_ADAPTIVE_HEADER + tiles.x * tiles.y * RVX_ADAPTIVE_TILE_BYTES))
        return false;
#elif RVX_SCENE_GI_RADIANCE_CACHE
    const uint supported = 320u | GI_SCENE_OPACITY_ONLY;
    if (bytes != 192u || (sampling & 320u) != 320u ||
        GISceneLimits.w != RVX_PROBE_GRID_TAG || !RVXRadianceReady()) return false;
#elif RVX_SCENE_GI_SURFACE_CACHE
    const uint supported = 192u | GI_SCENE_OPACITY_ONLY;
    if (bytes != 192u || (sampling & 192u) != 192u ||
        GISceneLimits.w != RVX_PROBE_GRID_TAG || !RVXSurfaceReady()) return false;
#else
    const uint supported = 64u | GI_SCENE_OPACITY_ONLY;
    if ((bytes != 192u && bytes != 232u) || (sampling & 64u) == 0u || GISceneLimits.w != RVX_PROBE_GRID_TAG)
        return false;
#endif
#elif RVX_SCENE_GI_SCREEN
    const uint supported = GI_SCENE_OPACITY_ONLY | GI_SCENE_SHARE_RECEIVERS |
                           GI_SCENE_SCREEN_TRACE | GI_SCENE_SCREEN_VERIFY;
    uint2 baseExtent, emissionExtent, slotExtent;
    uint slotCount, slotStride;
    GIScreenSlots.GetDimensions(slotCount, slotStride);
    GIScreenBase.GetDimensions(baseExtent.x, baseExtent.y);
    GIScreenEmission.GetDimensions(emissionExtent.x, emissionExtent.y);
    GIScreenIdentity.GetDimensions(slotExtent.x, slotExtent.y);
    if (bytes != 192u || (sampling & GI_SCENE_SCREEN_TRACE) == 0u || GISceneLimits.w != GI_SCENE_SCREEN_TAG ||
        slotCount == 0u || slotStride != 16u || any(baseExtent != GIExtentSamplesSeed.xy) ||
        any(emissionExtent != baseExtent) || any(slotExtent != baseExtent))
        return false;
    const uint4 header = GIScreenSlots[0];
    if (header.x != GI_SCENE_SCREEN_TAG || header.w > slotCount || header.y >= header.w ||
        header.z > 1u || (header.z != 0u && (header.y != 0u || header.w != slotCount)) ||
        (slotCount - header.w) > 512u || ((slotCount - header.w) & 1u) != 0u)
        return false;
#else
    const uint supported = comparison | GI_SCENE_SHARE_RECEIVERS | GI_SCENE_COMPARE_OPACITY;
#endif
    if (GISceneLimits.x < 32u || GISceneLimits.x > 64u ||
        (sampling & ~supported) != 0u ||
#if RVX_SCENE_GI_ADAPTIVE
        GISceneLimits.z != 5u ||
#elif RVX_SCENE_GI_RADIANCE_CACHE
        GISceneLimits.z != 4u ||
#elif RVX_SCENE_GI_SURFACE_CACHE
        GISceneLimits.z != 3u ||
#elif RVX_SCENE_GI_GATHER
        GISceneLimits.z != 2u ||
#else
        GISceneLimits.z != (sampling != 0u ? 1u : 0u) ||
#endif
#if defined(RVX_SCENE_GI_BANDS)
        (GISceneLimits.w != 0u && !GIHasTraceBand()) ||
#elif !RVX_SCENE_GI_SCREEN && !RVX_SCENE_GI_GATHER
        GISceneLimits.w != 0u ||
#endif
        ((sampling & GI_SCENE_COMPARE_OPACITY) != 0u && (sampling & comparison) != comparison) ||
        (sampling != 0u && (GIExtentSamplesSeed.z != 1u || GIEnvironmentAndBias.w != 0.0)) ||
        GIPointLightHeader.x != GI_POINT_LIGHT_MAGIC ||
        (GIPointLightHeader.y | GIPointLightHeader.z) == 0u ||
        (flags & ~3u) != 0u || flags == 2u || bytes < GI_POINT_DIAGNOSTIC_BYTES ||
        pointStride != 48u || spotStride != 64u ||
        GIScenePointCount > 256u || GISceneSpotCount > 128u ||
        GIScenePointCount > points || GISceneSpotCount > spots)
        return false;

    [unroll] for (uint word = 0u; word < 4u; ++word)
    {
        if (!GISceneMaskFits(GIScenePointMask[0][word], word * 32u, GIScenePointCount) ||
            !GISceneMaskFits(GIScenePointMask[1][word], 128u + word * 32u, GIScenePointCount) ||
            !GISceneMaskFits(GISceneSpotMask[word], word * 32u, GISceneSpotCount))
            return false;
    }
    if ((flags & 1u) != 0u)
    {
        const float3 d = GISceneSunDirectionLux.xyz;
        if (!all(isfinite(GISceneSunDirectionLux)) || GISceneSunDirectionLux.w < 0.0 ||
            !isfinite(dot(d, d)) || dot(d, d) <= 1.0e-12 ||
            !RVX_IsDiffuseGIRadiance(asfloat(GISceneSunColorAndShadowBits.xyz)))
            return false;
    }
    return true;
}

// Stable IDs internal to this payload. Zero means there is no shadow ray.
static const uint GI_SCENE_SUN = 1u;
static const uint GI_SCENE_POINT_BASE = 2u;
static const uint GI_SCENE_SPOT_BASE = GI_SCENE_POINT_BASE + 256u;

// In closest hit, accumulate unshadowed terms exactly. Use the largest
// channel of each *shaded* contribution as its scalar sampling weight.
// This includes every nonzero color and requires no visibility query here.
bool GISceneOffer(float3 contribution, uint id, bool castsShadow,
                  inout float totalWeight, inout GIPayload payload)
{
    if (!RVX_IsDiffuseGIRadiance(contribution))
        return false;
    if (!castsShadow)
    {
        payload.direct += contribution;
        return RVX_IsDiffuseGIRadiance(payload.direct);
    }
    const float weight = RVXTransportPeak(contribution);
    if (weight == 0.0)
        return true;
    totalWeight += weight;
    if (!isfinite(totalWeight))
        return false;
    const uint randomBits = GIHash(payload.sceneSeed ^ (id * 0x9e3779b9u));
    const float u = float(randomBits >> 8u) * (1.0 / 16777216.0);
    if (payload.lightIndex == 0u || u * totalWeight < weight)
    {
        payload.lightIndex = id;
        payload.selected = contribution;
    }
    return true;
}

// Called only for the first eligible secondary surface in SHADE mode.
// All quantities here are scene-linear; pre-exposure belongs to composition.
void GISelectSceneLights(GIResolvedSurface surface, float3 V, inout GIPayload payload
#if RVX_SCENE_GI_SCREEN
                         , bool reportInvalid = true
#endif
                         )
{
    payload.direct = 0.0;
    payload.selected = 0.0;
    payload.lightIndex = 0u;
    if (!RVXSceneCanEvaluateLights(payload.sceneMode == RVX_SCENE_SHADE, surface.unlit,
                                   any(GISceneLightCounts() != 0u)) || payload.valid == 0u)
        return;
    payload.sceneFlags |= RVX_SCENE_EVALUATED_LIGHTS;

    float totalWeight = 0.0;
    bool ok = true;
    if ((GIPointLightHeader.w & 1u) != 0u && GISceneSunDirectionLux.w > 0.0)
    {
        const float3 L = -RVXTransportUnit(GISceneSunDirectionLux.xyz);
        const float3 sun = asfloat(GISceneSunColorAndShadowBits.xyz) * GISceneSunDirectionLux.w;
        const float3 value = RVXDirectSum(RVXEvaluateTransport(surface.material, V, L)) * sun;
        ok = GISceneOffer(value, GI_SCENE_SUN,
                          RVXSceneRequiresShadow(surface.materialFlags, (GIPointLightHeader.w & 2u) != 0u),
                          totalWeight, payload);
    }
    // The two dense arrays retain the selected order within their own kind.
    // Their intensities are already in candela and cone angles are cosines.
    [loop] for (uint ordinal = 0u; ok && ordinal < GIScenePointCount + GISceneSpotCount; ++ordinal)
    {
        float3 position, color;
        float radius, intensity;
        uint id;
        bool castsShadow;
        const bool isSpot = ordinal >= GIScenePointCount;
        SpotLight spot = (SpotLight)0;
        if (isSpot)
        {
            const uint i = ordinal - GIScenePointCount;
            spot = GISceneSpotLights[i];
            position = spot.position;
            color = spot.color;
            radius = spot.range;
            intensity = spot.intensity;
            castsShadow = (GISceneSpotMask[i >> 5u] & (1u << (i & 31u))) != 0u;
            id = GI_SCENE_SPOT_BASE + i;
        }
        else
        {
            const PointLight source = GIScenePointLights[ordinal];
            position = source.position;
            color = source.color;
            radius = source.range;
            intensity = source.intensity;
            const uint mask = GIScenePointMask[ordinal >> 7u][(ordinal >> 5u) & 3u];
            castsShadow = (mask & (1u << (ordinal & 31u))) != 0u;
            id = GI_SCENE_POINT_BASE + ordinal;
        }

        const float3 delta = position - surface.position;
        const float distanceToLight = length(delta);
        if (!isfinite(distanceToLight) || !isfinite(radius) || radius <= 0.0 ||
            !isfinite(intensity) || intensity < 0.0 || !RVX_IsDiffuseGIRadiance(color))
        {
            ok = false;
            break;
        }
        if (intensity == 0.0 || !any(color > 0.0) || distanceToLight <= 0.0 ||
            distanceToLight >= radius)
            continue;
        const float3 L = delta / distanceToLight;
        float falloff = AttenuatePoint(distanceToLight, radius);
        if (isSpot)
        {
            const float d2 = dot(spot.direction, spot.direction);
            if (!isfinite(d2) || d2 <= 1.0e-12 || !isfinite(spot.innerConeAngle) ||
                !isfinite(spot.outerConeAngle) || spot.innerConeAngle > 1.0 ||
                spot.outerConeAngle < -1.0 || spot.innerConeAngle < spot.outerConeAngle)
            {
                ok = false;
                break;
            }
            falloff *= AttenuateSpot(-L, normalize(spot.direction),
                                     spot.innerConeAngle, spot.outerConeAngle);
        }
        if (falloff <= 0.0)
            continue;
        // RVXEvaluateTransport already contains each lobe's projected cosine.
        const float3 value = RVXDirectSum(RVXEvaluateTransport(surface.material, V, L)) *
                             color * (intensity * falloff);
        ok = GISceneOffer(value, id, RVXSceneRequiresShadow(surface.materialFlags, castsShadow),
                          totalWeight, payload);
    }
    if (ok && payload.lightIndex != 0u)
    {
        // P(selected) = weight / totalWeight. Divide first to keep the
        // chromaticity bounded even when the winning light is very dim.
        payload.selected = (payload.selected / RVXTransportPeak(payload.selected)) * totalWeight;
        ok = RVX_IsDiffuseGIRadiance(payload.selected);
    }
    if (!ok)
    {
        payload.valid = 0u;
#if RVX_SCENE_GI_SCREEN
        if (!reportInvalid) return;
#endif
        GIInvalid(GI_POINT_LIGHT_INVALID);
    }
}

// Raygen only. Keep the ray origin and endpoint fixed for every thin layer.
// For a directional light the visibility interval is the scene trace range.
float3 GISceneVisibility(GIPayload hit, inout GIPointLightSamples samples, inout bool valid,
                         inout uint rayCount, inout uint hitCount, inout uint transmissionCount)
{
    const uint id = hit.lightIndex;
    const bool sun = id == GI_SCENE_SUN;
    float3 endpoint = 0.0;
    if (sun)
    {
        if ((GIPointLightHeader.w & 3u) != 3u)
        {
            valid = GIInvalid(GI_POINT_LIGHT_INVALID);
            return 0.0;
        }
    }
    else if (id >= GI_SCENE_POINT_BASE && id < GI_SCENE_POINT_BASE + GIScenePointCount)
        endpoint = GIScenePointLights[id - GI_SCENE_POINT_BASE].position;
    else if (id >= GI_SCENE_SPOT_BASE && id < GI_SCENE_SPOT_BASE + GISceneSpotCount)
        endpoint = GISceneSpotLights[id - GI_SCENE_SPOT_BASE].position;
    else
    {
        valid = GIInvalid(GI_POINT_LIGHT_INVALID);
        return 0.0;
    }

    const float3 target = sun ? -GISceneSunDirectionLux.xyz : endpoint - hit.position;
    const float3 normal = dot(hit.normal, target) < 0.0 ? -hit.normal : hit.normal;
    const float bias = sun ? GIEnvironmentAndBias.y : min(GIEnvironmentAndBias.y, 0.25 * length(target));
    const float minDistance = GIEnvironmentAndBias.z;
    RayDesc ray;
    ray.Origin = hit.position + normal * bias;
    const float3 segment = sun ? target : endpoint - ray.Origin;
    const float segmentLength = length(segment);
    const float2 bounds = sun ? float2(minDistance, GICameraAndDistance.w)
                              : RVXSceneLocalShadowInterval(segmentLength, minDistance);
    ray.TMin = bounds.x;
    ray.TMax = bounds.y;
    if (!all(isfinite(ray.Origin)) || !isfinite(segmentLength) || segmentLength <= 0.0 ||
        !isfinite(ray.TMin) || ray.TMin < 0.0 || !isfinite(ray.TMax) || ray.TMax <= ray.TMin)
    {
        valid = GIInvalid(GI_POINT_LIGHT_INVALID);
        return 0.0;
    }
#if RVX_SCENE_GI_ORDERED_MATH
    // A uniform sun vector must not move the visibility ray when the
    // compiler reassociates a dot product. Preserve local endpoint math.
    if (sun)
    {
        precise float zz = segment.z * segment.z;
        precise float yz = mad(segment.y, segment.y, zz);
        precise float square = mad(segment.x, segment.x, yz);
        precise float3 toSun = segment * rsqrt(square);
        ray.Direction = toSun;
    }
    else
#endif
    {
        ray.Direction = segment / segmentLength;
    }
    float3 visibility = 1.0;
    [loop] for (uint layer = 0u; layer < GISceneLimits.x; ++layer)
    {
        GIPayload blocker = (GIPayload)0;
        blocker.valid = 1u;
        blocker.sceneMode = RVX_SCENE_VISIBILITY;
        blocker.sceneSeed = GIHash(hit.sceneSeed ^ GIHash(hit.lightIndex + 0xa5b37d11u));
        TraceRay(GIScene, RAY_FLAG_FORCE_NON_OPAQUE, 255, 0, 1, 0, ray, blocker);
        ++samples.shadowRays;
        samples.maxShadow = max(samples.maxShadow, layer + 1u);
        ++rayCount;
        if (blocker.hit != GI_MISS)
            ++hitCount;
        if (blocker.valid == 0u)
        {
            valid = GIInvalid(GI_POINT_LIGHT_INVALID);
            return 0.0;
        }
        if (blocker.hit == GI_MISS)
        {
            ++samples.visible;
            return visibility;
        }
#if RVX_SCENE_GI_ADAPTIVE
        // Coverage and solid blockers may terminate before the thin-sheet
        // transmission counter. They still make this a private path.
        if ((blocker.sceneFlags & RVX_ADAPTIVE_BOUNDARY) != 0u) ++samples.boundaries;
#endif
        // A solid is blocked, not a thin-sheet visibility event.
        if ((blocker.sceneFlags & RVX_SCENE_SOLID_HIT) != 0u || blocker.hit != GI_TRANSMISSION)
            return 0.0;
        if (!RVX_IsDiffuseGIReflectance(blocker.transport))
        {
            valid = GIInvalid(GI_POINT_LIGHT_INVALID);
            return 0.0;
        }
        ++transmissionCount;
        visibility *= blocker.transport;
        if (!any(visibility > 0.0))
            return 0.0;
        const float distanceAlongRay = dot(blocker.position - ray.Origin, ray.Direction);
        const float nextT = distanceAlongRay + max(minDistance, 4.76837158e-7 * abs(distanceAlongRay));
        if (!isfinite(nextT) || nextT <= ray.TMin)
        {
            valid = GIInvalid(GI_POINT_LIGHT_INVALID);
            return 0.0;
        }
        if (nextT >= ray.TMax)
        {
            ++samples.endpointStops;
            break;
        }
        ray.TMin = nextT;
    }
    ++samples.exhausted;
    return 0.0;
}

float3 GIEvaluatePointLights(GIPayload hit, inout GIPointLightSamples samples, inout bool valid,
                             inout uint rayCount, inout uint hitCount, inout uint transmissionCount)
{
    if (!valid || hit.valid == 0u)
    {
        valid = false;
        return 0.0;
    }
    if ((hit.sceneFlags & RVX_SCENE_EVALUATED_LIGHTS) != 0u)
        ++samples.evaluations;
    float3 result = hit.direct;
    if (hit.lightIndex != 0u)
    {
        result += hit.selected * GISceneVisibility(
            hit, samples, valid, rayCount, hitCount, transmissionCount);
    }
    if (!valid)
        return 0.0;
    if (!RVX_IsDiffuseGIRadiance(result))
    {
        valid = GIInvalid(GI_POINT_LIGHT_INVALID);
        return 0.0;
    }
    return result;
}

#endif

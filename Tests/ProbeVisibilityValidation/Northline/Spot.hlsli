#ifndef RVX_BAY_SPOT_HLSLI
#define RVX_BAY_SPOT_HLSLI

#include "../Include/Lighting.hlsli"

static const uint RVX_BAY_INVALID_SPOT_TRANSPORT = 0x02000000u;

struct BayStats
{
    uint primary;
    uint shadow;
    uint blocked;
    uint unsupported;
    uint lit;
    uint missed;
    uint coat;
    uint transmission;
};

// Evaluate the spot at the unshifted bounce point. Bias only the
// visibility query and aim that segment at the original lamp position.
float3 BayIncident(float3 position, float3 normal, float3 diffuse, float power,
    inout BayStats stats, inout bool valid)
{
    if (!valid)
        return 0.0;
    if (!isfinite(power) || power < 0.0 ||
        !all(isfinite(position)) || !all(isfinite(normal)) ||
        !RVX_IsDiffuseGIReflectance(diffuse))
    {
        valid = GIInvalid(RVX_BAY_INVALID_SPOT_TRANSPORT);
        return 0.0;
    }
    if (power == 0.0 || !any(diffuse > 0.0))
        return 0.0;

    const float3 delta = BayPositionRange.xyz - position;
    const float distanceToLamp = length(delta);
    if (!isfinite(distanceToLamp) || distanceToLamp <= 0.0)
    {
        valid = GIInvalid(RVX_BAY_INVALID_SPOT_TRANSPORT);
        return 0.0;
    }
    if (distanceToLamp >= BayPositionRange.w)
        return 0.0;

    const float3 directionToLight = delta / distanceToLamp;
    const float cosine = dot(normal, directionToLight);
    const float cone = AttenuateSpot(-directionToLight, BayAxisInner.xyz,
        BayAxisInner.w, BayCenterOuter.w);
    if (cosine <= 0.0 || cone <= 0.0)
        return 0.0;

    RayDesc ray;
    ray.Origin = position + normal * GIEnvironmentAndBias.y;
    const float3 segment = BayPositionRange.xyz - ray.Origin;
    const float segmentLength = length(segment);
    ray.TMin = GIEnvironmentAndBias.z;
    ray.TMax = segmentLength - GIEnvironmentAndBias.z;
    if (!isfinite(segmentLength) || ray.TMax <= ray.TMin)
    {
        valid = GIInvalid(RVX_BAY_INVALID_SPOT_TRANSPORT);
        return 0.0;
    }
    ray.Direction = segment / segmentLength;
    GIPayload blocker = (GIPayload)0;
    blocker.valid = 1;
    TraceRay(GIScene, RAY_FLAG_NONE, 255, 0, 1, 0, ray, blocker);
    ++stats.shadow;
    if (!blocker.valid)
    {
        valid = GIInvalid(RVX_BAY_INVALID_SPOT_TRANSPORT);
        return 0.0;
    }
    if (blocker.hit == GI_TRANSMISSION)
    {
        // A transmissive path needs its own transport model. Its zero
        // contribution here is missing support, not opaque occlusion.
        ++stats.unsupported;
        ++stats.transmission;
        return 0.0;
    }
    if (blocker.hit == GI_DIFFUSE || blocker.hit == GI_UNSUPPORTED)
    {
        // An opaque surface with an unsupported BRDF still blocks.
        ++stats.blocked;
        return 0.0;
    }
    if (blocker.hit != GI_MISS)
    {
        valid = GIInvalid(RVX_BAY_INVALID_SPOT_TRANSPORT);
        return 0.0;
    }

    const float attenuation = AttenuatePoint(distanceToLamp, BayPositionRange.w);
    const float3 radiance = diffuse * BayColorPower.rgb *
        (power * attenuation * cone * cosine / RVX_DIFFUSE_GI_PI);
    if (!RVX_IsDiffuseGIRadiance(radiance))
    {
        valid = GIInvalid(RVX_BAY_INVALID_SPOT_TRANSPORT);
        return 0.0;
    }
    stats.lit += uint(any(radiance > 0.0));
    return radiance;
}

// One primary ray from the receiver, then at most one ray to the lamp.
// This returns incoming radiance at the receiver. For directions sampled
// with pdf = cos(theta)/pi, multiply its mean by the receiver's diffuse
// response to get outgoing radiance. Keep exposure out of both estimates.
float3 BaySample(float3 position, float3 normal, float3 direction, float power,
    inout BayStats stats, inout bool valid)
{
    if (!valid)
        return 0.0;
    if (!isfinite(power) || power < 0.0 ||
        !all(isfinite(position)) || !all(isfinite(normal)) ||
        !all(isfinite(direction)) || abs(dot(direction, direction) - 1.0) > 0.002 ||
        dot(normal, direction) <= 0.0)
    {
        valid = GIInvalid(RVX_BAY_INVALID_SPOT_TRANSPORT);
        return 0.0;
    }
    if (power == 0.0)
        return 0.0;

    const GIPayload hit = GITrace(position + normal * GIEnvironmentAndBias.y, direction);
    ++stats.primary;
    if (!hit.valid)
    {
        valid = GIInvalid(RVX_BAY_INVALID_SPOT_TRANSPORT);
        return 0.0;
    }
    if (hit.hit == GI_MISS)
    {
        ++stats.missed;
        return 0.0;
    }
    if (hit.hit == GI_TRANSMISSION || hit.hit == GI_UNSUPPORTED)
    {
        ++stats.unsupported;
        if (hit.hit == GI_UNSUPPORTED)
            ++stats.coat;
        else
            ++stats.transmission;
        return 0.0;
    }
    if (hit.hit != GI_DIFFUSE)
    {
        valid = GIInvalid(RVX_BAY_INVALID_SPOT_TRANSPORT);
        return 0.0;
    }
    return BayIncident(hit.position, hit.normal, hit.transport, power, stats, valid);
}

#endif

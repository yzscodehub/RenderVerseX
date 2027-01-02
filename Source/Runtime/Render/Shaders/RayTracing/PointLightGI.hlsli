#include "../Include/Lighting.hlsli"

static const uint GI_POINT_LIGHT_MAGIC = 0x314c4950u;
static const uint GI_POINT_LIGHT_INVALID = 0x80000u;
static const uint GI_POINT_LIGHT_LIMIT = 2u;
static const uint GI_POINT_VISIBILITY_LIMIT = 4u;
static const uint GI_POINT_HEADER_OFFSET = 44u;
static const uint GI_POINT_SHADOW_RAYS_OFFSET = 60u;
static const uint GI_POINT_VISIBLE_OFFSET = 64u;
static const uint GI_POINT_EXHAUSTED_OFFSET = 68u;
static const uint GI_POINT_DIAGNOSTIC_BYTES = GI_POINT_EXHAUSTED_OFFSET + 4u;

struct GIPointLightSamples
{
    uint shadowRays;
    uint visible;
    uint exhausted;
#if RVX_GI_SEPARATE_POINT
    float3 incident;
#endif
};

bool GIValidatePointLights()
{
    uint bytes;
    GIDiagnostics.GetDimensions(bytes);
    if (GIPointLightHeader.x != GI_POINT_LIGHT_MAGIC ||
        GIPointLightHeader.w > GI_POINT_LIGHT_LIMIT ||
        GIEnvironmentAndBias.w != 0.0 ||
        bytes < GI_POINT_DIAGNOSTIC_BYTES)
    {
        return false;
    }
    for (uint i = 0; i < GIPointLightHeader.w; ++i)
    {
        const float4 positionRange = GIPointLightPositionsAndRanges[i];
        const float4 colorCandela = GIPointLightColorsAndCandela[i];
        if (!all(isfinite(positionRange)) || positionRange.w <= 1.0e-4 ||
            !all(isfinite(colorCandela)) || any(colorCandela < 0.0))
        {
            return false;
        }
    }
    return true;
}

float3 GITracePointVisibility(float3 position, float3 normal, float3 lightPosition,
    inout GIPointLightSamples samples, inout bool valid,
    inout uint rayCount, inout uint hitCount, inout uint transmissionCount)
{
    // Keep the biased origin and lamp endpoint fixed so advancing through
    // thin surfaces cannot move the tested segment sideways or beyond the lamp.
    RayDesc ray;
    ray.Origin = position + normal * GIEnvironmentAndBias.y;
    const float3 segment = lightPosition - ray.Origin;
    const float segmentLength = length(segment);
    const float minDistance = GIEnvironmentAndBias.z;
    ray.TMin = minDistance;
    ray.TMax = segmentLength - minDistance;
    if (!isfinite(segmentLength))
    {
        valid = GIInvalid(GI_POINT_LIGHT_INVALID);
        return 0;
    }
    if (ray.TMax <= ray.TMin)
        return 0;
    ray.Direction = segment / segmentLength;

    float3 transmittance = 1.0;
    for (uint step = 0; step < GI_POINT_VISIBILITY_LIMIT; ++step)
    {
        GIPayload blocker = (GIPayload)0;
        blocker.valid = 1u;
        // The regular hit groups retain alpha tests and thin-material data.
        TraceRay(GIScene, RAY_FLAG_NONE, 255, 0, 1, 0, ray, blocker);
        ++samples.shadowRays;
        ++rayCount;
        if (blocker.hit != GI_MISS)
            ++hitCount;
        if (blocker.valid == 0u)
        {
            valid = GIInvalid(GI_POINT_LIGHT_INVALID);
            return 0;
        }
        if (blocker.hit == GI_MISS)
        {
            ++samples.visible;
            return transmittance;
        }
        if (blocker.hit != GI_TRANSMISSION)
            return 0;

        ++transmissionCount;
        transmittance *= blocker.transport;
        const float nextT = dot(blocker.position - ray.Origin, ray.Direction) +
            max(GIEnvironmentAndBias.y, minDistance);
        if (!isfinite(nextT) || nextT <= ray.TMin)
        {
            valid = GIInvalid(GI_POINT_LIGHT_INVALID);
            return 0;
        }
        // A layer at the endpoint still exhausts the clear-segment proof.
        if (nextT >= ray.TMax)
        {
            ++samples.exhausted;
            return 0;
        }
        ray.TMin = nextT;
    }
    ++samples.exhausted;
    return 0;
}

float3 GIEvaluatePointLights(GIPayload hit, inout GIPointLightSamples samples,
    inout bool valid, inout uint rayCount, inout uint hitCount, inout uint transmissionCount)
{
    float3 result = 0.0;
    for (uint i = 0; valid && i < GIPointLightHeader.w; ++i)
    {
        const float4 positionRange = GIPointLightPositionsAndRanges[i];
        const float4 colorCandela = GIPointLightColorsAndCandela[i];
        if (colorCandela.w == 0.0 || !any(colorCandela.rgb > 0.0))
            continue;
        const float3 delta = positionRange.xyz - hit.position;
        const float distanceToLight = length(delta);
        if (!isfinite(distanceToLight))
        {
            valid = GIInvalid(GI_POINT_LIGHT_INVALID);
            break;
        }
        if (distanceToLight == 0.0 || distanceToLight >= positionRange.w)
            continue;
        const float cosine = saturate(dot(hit.normal, delta / distanceToLight));
        if (cosine <= 0.0)
            continue;
        const float3 visibility = GITracePointVisibility(
            hit.position, hit.normal, positionRange.xyz,
            samples, valid, rayCount, hitCount, transmissionCount);
        if (!valid)
            break;
        const float scale = AttenuatePoint(distanceToLight, positionRange.w) *
            cosine / RVX_DIFFUSE_GI_PI;
        result += visibility * hit.transport * colorCandela.rgb * scale * colorCandela.w;
        if (!RVX_IsDiffuseGIRadiance(result))
        {
            valid = GIInvalid(GI_POINT_LIGHT_INVALID);
            break;
        }
    }
    return result;
}

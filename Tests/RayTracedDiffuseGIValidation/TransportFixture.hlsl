// Hardware transport proof, NOT the runtime scene GI implementation.
// Two actual triangle instances form an open receiver fixture or enclosure.
// Materials are already-resolved Lambert parameters; texture/PBR admission,
// raster composition and temporal histories must be implemented separately.
#include "../../Source/Runtime/Render/Shaders/RayTracing/DiffuseGITransport.hlsli"
#include "../../Source/Runtime/Render/Shaders/RayTracing/DiffuseGIComposite.hlsli"

RaytracingAccelerationStructure Scene : register(t0);
struct Result { float4 irradiance; uint4 counters; };
RWStructuredBuffer<Result> Output : register(u1);
cbuffer FixtureConstants : register(b2)
{
    float4 EnvironmentRadiance;
    float4 ReflectanceOpacity[2];
    float4 EmissionCutoff[2];
    uint4 Options; // samples, seed, mask, bit0 alpha-test / bit1 composite
    float4 CompositeScene; // rgb: pre-exposed scene, a: pre-exposure
    float4 CompositeBaseline;
    float4 CompositeReflectance;
    float4 PointPosition[2];
    float4 RadiantIntensity[2];
};
// A scalar element stride keeps the packed XYZ geometry portable between DXIL
// and SPIR-V storage buffers. The acceleration structure consumes 12-byte vertices.
StructuredBuffer<float> VertexComponents : register(t3);

float3 LoadPosition(uint vertexIndex)
{
    const uint first = 3u * vertexIndex;
    return float3(VertexComponents[first], VertexComponents[first + 1u], VertexComponents[first + 2u]);
}

struct Payload
{
    float3 position;
    float3 normal;
    float3 reflectance;
    float3 emission;
    uint hit;
    uint valid;
};

Payload Trace(float3 origin, float3 direction, float maximumDistance = 100.0)
{
    Payload payload = (Payload)0;
    payload.valid = 1u;
    RayDesc ray;
    ray.Origin = origin; ray.Direction = direction; ray.TMin = 0.001; ray.TMax = maximumDistance;
    TraceRay(Scene, RAY_FLAG_NONE, Options.z, 0, 1, 0, ray, payload);
    return payload;
}

// One first hit feeds both independent light segments. The receiver ray and
// the finite segments all originate in ray generation (recursion depth one).
Result TracePointBounce()
{
    Result result = (Result)0;
    if (Options.x == 0u || Options.x > 1024u ||
        !all(isfinite(PointPosition[0].xyz)) || !RVX_IsDiffuseGIRadiance(RadiantIntensity[0].rgb) ||
        !all(isfinite(PointPosition[1].xyz)) || !RVX_IsDiffuseGIRadiance(RadiantIntensity[1].rgb))
    {
        result.counters.z = 1;
        return result;
    }

    float3 sum = 0;
    for (uint i = 0; i < Options.x; ++i)
    {
        // Stratify radial area, retaining the transport sampler for azimuth.
        float2 u = RVX_ProgressiveTransportSample(i, Options.y);
        u.x = (i + 0.5) / Options.x;
        const float3 direction = RVX_SampleCosineGI(float3(0, 0, 1), u);
        const Payload first = Trace(float3(0, 0, 0), direction);
        if (first.valid == 0 || first.hit == 0)
        {
            result.counters.z = 1;
            return result;
        }
        ++result.counters.x;

        [unroll]
        for (uint light = 0; light < 2u; ++light)
        {
            const float3 delta = PointPosition[light].xyz - first.position;
            const float distance2 = dot(delta, delta);
            if (distance2 <= 1.0e-6 || !isfinite(distance2))
            {
                result.counters.z = 1;
                return result;
            }
            const float cosine = saturate(dot(first.normal, delta * rsqrt(distance2)));
            if (cosine <= 0 || !any(RadiantIntensity[light].rgb > 0))
                continue;

            const float3 start = first.position + first.normal * 0.002;
            const float3 segment = PointPosition[light].xyz - start;
            const float distanceToLight = length(segment);
            if (distanceToLight <= 0.002)
            {
                result.counters.z = 1;
                return result;
            }
            const Payload blocker = Trace(start, segment / distanceToLight, distanceToLight - 0.001);
            ++result.counters.y;
            if (blocker.valid == 0)
            {
                result.counters.z = 1;
                return result;
            }
            if (blocker.hit != 0)
            {
                ++result.counters.w;
                continue;
            }

            // The point light is sampled explicitly. Its irradiance at the
            // diffuse hit is I*cos/r^2, multiplied by the Lambert BRDF here.
            const float3 radiance = first.reflectance * RadiantIntensity[light].rgb *
                (cosine / (RVX_DIFFUSE_GI_PI * distance2));
            float3 sampleValue;
            if (!RVX_TryDiffuseGIIrradianceSample(radiance, sampleValue))
            {
                result.counters.z = 1;
                return result;
            }
            sum += sampleValue;
            if (!RVX_IsDiffuseGIRadiance(sum))
            {
                result.counters.z = 1;
                return result;
            }
        }
    }
    result.irradiance = float4(sum / Options.x, 1);
    return result;
}

[shader("raygeneration")]
void DiffuseGIRayGen()
{
    Result result = (Result)0;
    if ((Options.w & 32u) != 0u)
    {
        Output[0] = TracePointBounce();
        return;
    }
    if ((Options.w & 16u) != 0u)
    {
        const float4 guide = Options.z == 2u ? 0.0 : float4(24, 1, 8, 1);
        const uint samples = 8192u;
        float sum = 0.0;
        for (uint i = 0; i < samples; ++i)
        {
            float weight;
            float2 u = RVX_ProgressiveTransportSample(i, Options.y);
            u.y = RVX_MixGIEnvironmentAzimuth(u.y, guide, weight);
            const float3 direction = RVX_SampleCosineGI(float3(0, 1, 0), u);
            // Tangent is -X, bitangent +Z, so the first sector is -X/+Z.
            const bool inBrightSector = direction.x < 0 && direction.z >= 0;
            result.counters.x += inBrightSector ? 1u : 0u;
            const float radiance = Options.z == 1u ? (inBrightSector ? 16.0 : 0.0) : 1.0;
            sum += weight * radiance;
            if (!isfinite(weight) || weight < 0 || weight > 1.334)
                ++result.counters.z;
        }
        result.irradiance = float4((sum * RVX_DIFFUSE_GI_PI / samples).xxx, 1.0);
        Output[0] = result;
        return;
    }
    if (Options.x == 0u || Options.x > 64u || !RVX_IsDiffuseGIRadiance(EnvironmentRadiance.rgb))
    { result.counters.z = 1u; Output[0] = result; return; }
    float3 sum = 0.0;
    float weightSum = 0;
    bool valid = true;
    for (uint i = 0; i < Options.x; ++i)
    {
        float3 direction;
        valid = RVX_TrySampleDiffuseGIHemisphere(float3(0, 0, 1), i, Options.x, Options.y, direction);
        if (!valid) break;
        float weight=1;
        if ((Options.w & 4u)!=0u)
        {
            direction=RVX_SampleReflectionPrefilter(float3(0,0,1),0.3872983,i,Options.y,weight);
            if(weight<=0) continue;
        }
        const Payload first = Trace(float3(0, 0, 0), direction);
        valid = first.valid != 0u;
        if (!valid) break;
        float3 incoming = EnvironmentRadiance.rgb;
        if (first.hit != 0u)
        {
            ++result.counters.x;
            float3 secondaryDirection;
            valid = RVX_TrySampleDiffuseGIHemisphere(first.normal, i, Options.x,
                Options.y ^ 0x9e3779b9u, secondaryDirection);
            if (!valid) break;
            const Payload second = Trace(first.position + first.normal * 0.002, secondaryDirection);
            ++result.counters.y;
            valid = second.valid != 0u;
            if (!valid) break;
            // A second surface can contribute emission, but there is no
            // second diffuse bounce in this one-bounce estimator.
            const float3 incident = second.hit != 0u ? second.emission : EnvironmentRadiance.rgb;
            valid = RVX_TryDiffuseGIBounce(first.reflectance, incident, first.emission, incoming);
            if (!valid) break;
        }
        else ++result.counters.w;
        float3 irradianceSample;
        valid = RVX_TryDiffuseGIIrradianceSample(incoming, irradianceSample);
        if (!valid) break;
        sum += ((Options.w & 4u)!=0u ? incoming : irradianceSample)*weight;
        weightSum+=weight;
        if (!RVX_IsDiffuseGIRadiance(sum)) { valid = false; break; }
    }
    float3 value = sum / max(weightSum,1.0e-8);
    if (valid && (Options.w & 2u) != 0u)
    {
        float3 composed;
        valid = RVX_TryReplaceIndirectDiffuse(CompositeScene.rgb, CompositeBaseline.rgb,
            CompositeReflectance.rgb, value, CompositeScene.a, composed);
        value = composed;
    }
    if (valid && (Options.w & 8u)!=0u)
    {
        float3 composed;
        valid=RVX_TryReplaceMaterializedIndirect(CompositeScene.rgb,CompositeBaseline.rgb,
            CompositeReflectance.rgb,value,composed);
        value=composed;
    }
    if (valid) result.irradiance = float4(value, 1.0);
    else result.counters.z = 1u;
    Output[0] = result;
}

[shader("miss")]
void DiffuseGIMiss(inout Payload payload) { payload.hit = 0u; }

[shader("anyhit")]
void DiffuseGIAnyHit(inout Payload payload, BuiltInTriangleIntersectionAttributes attributes)
{
    const uint id = InstanceID();
    if (id >= 2u) { payload.valid = 0u; return; }
    if ((Options.w & 1u) != 0u && ReflectanceOpacity[id].a < EmissionCutoff[id].a) IgnoreHit();
}

[shader("closesthit")]
void DiffuseGIClosestHit(inout Payload payload, BuiltInTriangleIntersectionAttributes attributes)
{
    const uint id = InstanceID();
    if (payload.valid == 0u || id >= 2u) { payload.valid = 0u; return; }
    payload.hit = 1u;
    payload.position = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
    const float3 objectNormal = normalize(cross(LoadPosition(1) - LoadPosition(0), LoadPosition(2) - LoadPosition(0)));
    payload.normal = normalize(mul(objectNormal, (float3x3)WorldToObject3x4()));
    if (dot(payload.normal, WorldRayDirection()) > 0.0) payload.normal = -payload.normal;
    payload.reflectance = ReflectanceOpacity[id].rgb;
    payload.emission = EmissionCutoff[id].rgb;
    payload.valid = RVX_IsDiffuseGIReflectance(payload.reflectance) &&
        RVX_IsDiffuseGIRadiance(payload.emission) && all(isfinite(payload.normal)) ? 1u : 0u;
}

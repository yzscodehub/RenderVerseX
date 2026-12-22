// Diagnostic-only DXR variant. No additional payload fields, shader groups
// or recursion. All light segments originate in the ray generation shader.
#include "../Include/Lighting.hlsli"

// Both 58-word variants must remain inert with the legacy 50-word host.
#if RVX_GI_POINT_BOUNCE_REFERENCE == 1
static const uint GI_POINT_MAGIC = 0x33425047u;
#elif RVX_GI_POINT_BOUNCE_REFERENCE == 2
static const uint GI_POINT_MAGIC = 0x32425047u;
#else
#error Unknown point bounce sampler
#endif
static const uint GI_POINT_INVALID = 0x10000u;
static const uint GI_POINT_SCALE = 32768u;

struct GIPointSamples
{
    float3 incoming;
    uint emitted;
    uint blocked;
    uint unsupported;
    uint outsideRight;
    uint coneRays;
    uint reusedRays;
    uint zeroSamples;
    uint diffuseFirstHits;
};

// Words 0..11 remain owned by the regular transport and composite passes.
void GIWritePointHeader()
{
    GIDiagnostics.Store4(12u * 4u, uint4(GI_POINT_MAGIC, GIPointHeader.yz, GIExtentSamplesSeed.z));
    GIDiagnostics.Store4(36u * 4u, asuint(GIPointPositionRange));
    GIDiagnostics.Store4(40u * 4u, asuint(GIPointColorCandela));
    GIDiagnostics.Store4(44u * 4u, GIExtentSamplesSeed);
    GIDiagnostics.Store(49u * 4u, asuint(dot(GIPointRightPlane, float4(GIPointPositionRange.xyz, 1))));
}

// Start with unbiased surface geometry for shading. Only the visibility test
// uses the shifted origin, and its endpoint must still be the actual lamp.
float3 GIVisiblePointRadiance(float3 position, float3 normal, float3 response,
    inout GIPointSamples samples, inout bool valid)
{
    const float3 delta = GIPointPositionRange.xyz - position;
    const float distanceToLamp = length(delta);
    if (!isfinite(distanceToLamp) || distanceToLamp <= 0)
    {
        valid = GIInvalid(GI_POINT_INVALID);
        return 0;
    }
    const float cosine = dot(normal, delta / distanceToLamp);
    if (distanceToLamp >= GIPointPositionRange.w || cosine <= 0)
        return 0;

    RayDesc ray;
    ray.Origin = position + normal * GIEnvironmentAndBias.y;
    const float3 segment = GIPointPositionRange.xyz - ray.Origin;
    const float segmentLength = length(segment);
    ray.TMin = GIEnvironmentAndBias.z;
    ray.TMax = segmentLength - 0.001;
    if (!isfinite(segmentLength) || ray.TMax <= ray.TMin)
    {
        valid = GIInvalid(GI_POINT_INVALID);
        return 0;
    }
    ray.Direction = segment / segmentLength;
    GIPayload blocker = (GIPayload)0;
    blocker.valid = 1;
    // Keep alpha any-hit and the nearest surface classification. Even a black
    // reflector or an unpowered lamp must execute this same visibility query.
    TraceRay(GIScene, RAY_FLAG_NONE, 255, 0, 1, 0, ray, blocker);
    ++samples.emitted;
    if (dot(GIPointRightPlane, float4(position, 1)) > 0)
        ++samples.outsideRight;
    if (blocker.valid == 0)
    {
        valid = GIInvalid(GI_POINT_INVALID);
        return 0;
    }
    if (blocker.hit == GI_TRANSMISSION)
    {
        ++samples.unsupported;
        return 0;
    }
    if (blocker.hit != GI_MISS)
    {
        ++samples.blocked;
        return 0;
    }
    const float attenuation = AttenuatePoint(distanceToLamp, GIPointPositionRange.w);
    const float3 radiance = response * GIPointColorCandela.rgb * GIPointColorCandela.w *
        (attenuation * cosine / RVX_DIFFUSE_GI_PI);
    if (!RVX_IsDiffuseGIRadiance(radiance))
    {
        valid = GIInvalid(GI_POINT_INVALID);
        return 0;
    }
    return radiance;
}

#if RVX_GI_POINT_BOUNCE_REFERENCE == 2
struct GIPointCone
{
    float3 axis;
    float k;
    bool reuse;
};

// A zero-initialized cone excludes the entire light. Decide the proposal
// once per receiver, before seeing any of its cosine or cone samples.
GIPointCone GIMakePointCone(float3 origin, float3 normal, inout bool valid)
{
    GIPointCone cone = (GIPointCone)0;
    const float3 delta = GIPointPositionRange.xyz - origin;
    const float d = length(delta);
    const float r = GIPointPositionRange.w + max(0.0001, GIPointPositionRange.w * 0.0001);
    const float height = dot(normal, delta);
    if (!isfinite(d) || !isfinite(r) || !isfinite(height))
    {
        valid = GIInvalid(GI_POINT_INVALID);
        return cone;
    }
    if (height <= -r)
        return cone;
    if (d <= r)
    {
        cone.reuse = true;
        return cone;
    }
    const float ratio = r / d;
    const float u = ratio * ratio;
    cone.k = u / (1.0 + sqrt(max(0.0, 1.0 - u)));
    cone.axis = delta / d;
    cone.reuse = cone.k >= 0.5;
    if (!isfinite(cone.k) || cone.k <= 0 || !all(isfinite(cone.axis)))
        valid = GIInvalid(GI_POINT_INVALID);
    return cone;
}

// Separate primary ray for the point term only. Neither the environment
// sequence nor its bounce, transmission and hit counters are consumed here.
void GITracePointCone(GIPointCone cone, float3 origin, float3 normal, uint sequenceIndex,
    uint seed, inout GIPointSamples samples, inout bool valid)
{
    if (cone.k == 0)
    {
        ++samples.zeroSamples;
        return;
    }
    const float2 xi = RVX_DiffuseGIPathSample(sequenceIndex, GIHash(seed ^ 0xd1b54a35u), 0u);
    const float q = cone.k * xi.x;
    const float phi = 2.0 * RVX_DIFFUSE_GI_PI * xi.y;
    const float3 a = cone.axis;
    const float3 t = normalize(cross(abs(a.z) < 0.999 ? float3(0,0,1) : float3(0,1,0), a));
    const float3 b = cross(a, t);
    const float3 direction = a * (1.0 - q) + sqrt(q * (2.0 - q)) * (t * cos(phi) + b * sin(phi));
    const float cosine = dot(normal, direction);
    if (!all(isfinite(direction)) || !isfinite(cosine))
    {
        valid = GIInvalid(GI_POINT_INVALID);
        return;
    }
    if (cosine <= 0)
    {
        ++samples.zeroSamples;
        return;
    }
    // Trace from the same biased receiver, including any foreground occluder.
    const GIPayload hit = GITrace(origin, direction);
    ++samples.coneRays;
    if (hit.valid == 0)
    {
        valid = GIInvalid(GI_POINT_INVALID);
        return;
    }
    if (hit.hit != GI_DIFFUSE)
        return;
    ++samples.diffuseFirstHits;
    const float3 incident = GIVisiblePointRadiance(
        hit.position, hit.normal, hit.transport, samples, valid);
    // The shared irradiance sum already applies pi / spp. Omega = 2*pi*k.
    samples.incoming += incident * (2.0 * cone.k * cosine);
}
#endif

void GIAddPointWord(uint word, uint value, inout bool valid)
{
    uint previous;
    GIDiagnostics.InterlockedAdd(word * 4u, value, previous);
    if (previous > 0xffffffffu - value)
        valid = GIInvalid(GI_POINT_INVALID);
}

bool GIEncodePointRGB(float3 value, out uint3 encoded)
{
    encoded = 0;
    const float3 scaled = round(value * float(GI_POINT_SCALE));
    // 2^32 is exactly representable in float, UINT_MAX is not.
    if (!RVX_IsDiffuseGIRadiance(value) || !all(isfinite(scaled)) || any(scaled >= 4294967296.0))
        return false;
    encoded = uint3(scaled);
    return true;
}

void GIRecordPointSamples(float3 position, float3 normal, float3 response,
    float3 irradiance, GIPointSamples samples, inout bool valid)
{
    // Both proposals accumulate irradiance divided by pi. The normal
    // output remains irradiance and gets its response in the composite.
    const float3 indirect = response * (samples.incoming / float(GIExtentSamplesSeed.z));
    const float3 total = response * irradiance / RVX_DIFFUSE_GI_PI;
    const bool receiver = all(abs(position - GIPointReceiverCenter.xyz) <= GIPointReceiverHalfExtent.xyz)
        && dot(normal, GIPointReceiverNormalCos.xyz) > GIPointReceiverNormalCos.w;
    if (!RVX_IsDiffuseGIReflectance(response) || !RVX_IsDiffuseGIRadiance(indirect) ||
        !RVX_IsDiffuseGIRadiance(total))
        valid = GIInvalid(GI_POINT_INVALID);

    GIPointSamples direct = (GIPointSamples)0;
    if (valid && receiver)
    {
        const float3 directRadiance = GIVisiblePointRadiance(position, normal, response, direct, valid);
        uint3 bounceRGB, directRGB, totalRGB;
        const bool bounceOK = GIEncodePointRGB(indirect, bounceRGB);
        const bool directOK = GIEncodePointRGB(directRadiance, directRGB);
        const bool totalOK = GIEncodePointRGB(total, totalRGB);
        if (!bounceOK || !directOK || !totalOK || direct.unsupported != 0)
            valid = GIInvalid(GI_POINT_INVALID);
        if (valid)
        {
            GIAddPointWord(16, 1, valid);
            GIAddPointWord(17, GIExtentSamplesSeed.z, valid);
            GIAddPointWord(18, samples.emitted, valid);
            GIAddPointWord(19, samples.blocked, valid);
            GIAddPointWord(20, samples.unsupported, valid);
            [unroll]
            for (uint channel = 0; channel < 3; ++channel)
            {
                GIAddPointWord(21 + channel, bounceRGB[channel], valid);
                GIAddPointWord(24 + channel, directRGB[channel], valid);
                GIAddPointWord(32 + channel, totalRGB[channel], valid);
            }
            GIAddPointWord(27, direct.emitted, valid);
            GIAddPointWord(35, any(indirect > 0) ? 1u : 0u, valid);
            GIAddPointWord(48, samples.outsideRight, valid);
            GIAddPointWord(50, samples.coneRays, valid);
            GIAddPointWord(51, samples.reusedRays, valid);
            GIAddPointWord(52, samples.zeroSamples, valid);
            GIAddPointWord(53, samples.diffuseFirstHits, valid);
        }
    }
    // These totals deliberately exclude the independent receiver-to-light
    // check above. Wave sums are bounded by the 16-sample transport limit.
    const uint emitted = WaveActiveSum(samples.emitted);
    const uint blocked = WaveActiveSum(samples.blocked);
    const uint unsupported = WaveActiveSum(samples.unsupported);
    const uint lit = WaveActiveCountBits(any(indirect > 0));
    const uint4 counts = WaveActiveSum(uint4(samples.coneRays, samples.reusedRays,
        samples.zeroSamples, samples.diffuseFirstHits));
    if (WaveIsFirstLane())
    {
        GIAddPointWord(28, emitted, valid);
        GIAddPointWord(29, blocked, valid);
        GIAddPointWord(30, unsupported, valid);
        GIAddPointWord(31, lit, valid);
        [unroll]
        for (uint i = 0; i < 4; ++i)
            GIAddPointWord(54 + i, counts[i], valid);
    }
}

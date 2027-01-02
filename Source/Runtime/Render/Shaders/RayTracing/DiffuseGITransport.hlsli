#ifndef RVX_DIFFUSE_GI_TRANSPORT_HLSLI
#define RVX_DIFFUSE_GI_TRANSPORT_HLSLI

// Only the SPIR-V SceneGI path needs the explicit evaluation order.
// Keep the previously matched DXIL Gather and Observe operations identical.
#if defined(__spirv__) && defined(RVX_SCENE_GI) && RVX_SCENE_GI
#define RVX_SCENE_GI_ORDERED_MATH 1
#else
#define RVX_SCENE_GI_ORDERED_MATH 0
#endif

// Physical scene-linear transport only. No exposure, ambient floor, screen
// color reuse, tone mapping or AO belongs in these estimators. The caller
// must supply actually evaluated incident radiance and visibility.
static const float RVX_DIFFUSE_GI_PI = 3.14159265358979323846;

bool RVX_IsDiffuseGIReflectance(float3 value)
{
    return all(isfinite(value)) && all(value >= 0.0) && all(value <= 1.0);
}

bool RVX_IsDiffuseGIRadiance(float3 value)
{
    return all(isfinite(value)) && all(value >= 0.0);
}

// Lambert f=rho/pi and cosine-hemisphere pdf=cos(theta)/pi cancel exactly.
// Reflectance is NOT radiance: without an incident source this returns zero.
bool RVX_TryDiffuseGIBounce(float3 reflectance, float3 incidentRadiance,
                           float3 emission, out float3 outgoingRadiance)
{
    outgoingRadiance = 0.0;
    if (!RVX_IsDiffuseGIReflectance(reflectance) ||
        !RVX_IsDiffuseGIRadiance(incidentRadiance) || !RVX_IsDiffuseGIRadiance(emission))
        return false;
    const float3 result = emission + reflectance * incidentRadiance;
    if (!RVX_IsDiffuseGIRadiance(result)) return false;
    outgoingRadiance = result;
    return true;
}

// Irradiance estimator for one cosine-weighted primary hemisphere sample.
// The primary material's diffuse BRDF is applied later, exactly once.
bool RVX_TryDiffuseGIIrradianceSample(float3 incomingRadiance, out float3 irradiance)
{
    irradiance = 0.0;
    if (!RVX_IsDiffuseGIRadiance(incomingRadiance)) return false;
    const float3 result = RVX_DIFFUSE_GI_PI * incomingRadiance;
    if (!RVX_IsDiffuseGIRadiance(result)) return false;
    irradiance = result;
    return true;
}

uint RVX_GISequenceHash(uint value)
{
    value ^= value >> 16; value *= 0x7feb352du;
    value ^= value >> 15; value *= 0x846ca68bu;
    return value ^ (value >> 16);
}

float2 RVX_ProgressiveTransportSample(uint sequenceIndex, uint scramble)
{
    uint second = 0u, directionNumber = 0x80000000u;
    for (uint bits = sequenceIndex; bits != 0u; bits >>= 1u)
    {
        if ((bits & 1u) != 0u) second ^= directionNumber;
        directionNumber ^= directionNumber >> 1u;
    }
    uint2 bits2 = uint2(reversebits(sequenceIndex) ^ RVX_GISequenceHash(scramble),
        second ^ RVX_GISequenceHash(scramble ^ 0xa511e9b3u));
    // 23 bits keep bin centers representable and strictly inside (0,1).
    return (float2(bits2 >> 9u) + 0.5) / 8388608.0;
}

float2 RVX_DiffuseGIPathSample(uint sequenceIndex, uint pixelSeed, uint bounce)
{
    // Independently permute later path dimensions; digital shifts alone
    // do not remove correlations between successive bounces.
    if (bounce != 0u)
        sequenceIndex = RVX_GISequenceHash(sequenceIndex ^ RVX_GISequenceHash(0x9e3779b9u * bounce));
    const uint scramble = bounce == 0u ? pixelSeed :
        RVX_GISequenceHash(pixelSeed ^ (0x9e3779b9u * bounce));
    return RVX_ProgressiveTransportSample(sequenceIndex, scramble);
}

float3 RVX_SampleCosineGI(float3 normal, float2 u)
{
    float3 axis = abs(normal.z) < 0.999 ? float3(0,0,1) : float3(0,1,0);
    float3 tangent = normalize(cross(axis, normal));
    float angle = 2.0 * RVX_DIFFUSE_GI_PI * u.y;
#if RVX_SCENE_GI_ORDERED_MATH
    // Preserve the cosine distribution and the exact sample phase. Keep the
    // basis expansion in one order on primary, continuation and gather paths.
    precise float radial = sqrt(u.x);
    precise float3 z = normal * sqrt(1.0 - u.x);
    precise float3 y = mad(cross(normal, tangent), radial * sin(angle), z);
    precise float3 direction = mad(tangent, radial * cos(angle), y);
    return direction;
#else
    return tangent * (sqrt(u.x) * cos(angle)) + cross(normal, tangent) *
        (sqrt(u.x) * sin(angle)) + normal * sqrt(1.0 - u.x);
#endif
}

float3 RVX_ProgressiveDiffuseGIDirection(float3 normal, uint sequenceIndex,
    uint pixelSeed, uint bounce)
{
    return RVX_SampleCosineGI(normal, RVX_DiffuseGIPathSample(sequenceIndex, pixelSeed, bounce));
}

// The environment proposal reweights four azimuth sectors of the BSDF
// sampler. Sampling the mixture CDF directly keeps the other sample
// coordinate (radial distance or GGX elevation) on its original sequence.
// The BSDF proposal's Jacobian appears in both solid-angle PDFs and cancels.
float RVX_MixGIEnvironmentAzimuth(float u, float4 guide, out float weight)
{
    const float total = dot(guide, float4(1, 1, 1, 1));
    weight = 1.0;
    if (!isfinite(total) || total <= 0.0)
        return u;

    const float environmentProbability = 0.25;
    const float4 mass = ((1.0 - environmentProbability) / 4.0) +
        environmentProbability * guide / total;
    const float3 prefix = float3(mass.x, mass.x + mass.y, mass.x + mass.y + mass.z);
    const uint sector = uint(u >= prefix.x) + uint(u >= prefix.y) + uint(u >= prefix.z);
    const float begin = sector == 0u ? 0.0 : prefix[sector - 1u];
    weight = 0.25 / mass[sector];
    return (float(sector) + saturate((u - begin) / mass[sector])) * 0.25;
}

// Split-sum prefilter kernel, matching the environment prefilter convention:
// N=V=reflection direction, GGX half-vector sampling, cosine-weighted radiance.
// Visibility and incident radiance must come from traced scene paths, not albedo.
// This is not a full view-dependent microfacet path estimator.
float3 RVX_SampleReflectionPrefilter(float3 reflection, float roughness,
    uint index, uint seed, out float weight)
{
    float2 u=RVX_ProgressiveTransportSample(index,seed);
    float alpha=roughness*roughness;
    float cosine=sqrt((1-u.y)/(1+(alpha*alpha-1)*u.y));
    float sine=sqrt(max(0.0,1-cosine*cosine));
    float3 axis=abs(reflection.z)<0.999 ? float3(0,0,1) : float3(0,1,0);
    float3 t=normalize(cross(axis,reflection));
    float phi=2*RVX_DIFFUSE_GI_PI*u.x;
    float3 h=t*(sine*cos(phi))+cross(reflection,t)*(sine*sin(phi))+reflection*cosine;
    float3 direction=normalize(2*dot(reflection,h)*h-reflection);
    weight=max(dot(reflection,direction),0.0);
    return direction;
}

bool RVX_TrySampleDiffuseGIHemisphere(float3 normal, uint sampleIndex,
    uint sampleCount, uint seed, out float3 direction)
{
    direction = 0.0;
    const float lengthSquared = dot(normal, normal);
    if (!all(isfinite(normal)) || !isfinite(lengthSquared) || lengthSquared < 1.0e-10 ||
        sampleCount == 0u || sampleCount > 4096u || sampleIndex >= sampleCount)
        return false;
    normal *= rsqrt(lengthSquared);
    const float u = (float(sampleIndex) + 0.5) / float(sampleCount);
    const float v = frac(float(reversebits(sampleIndex) ^ seed) * 2.3283064365386963e-10);
    const float radius = sqrt(u);
    const float phi = 2.0 * RVX_DIFFUSE_GI_PI * v;
    const float3 up = abs(normal.z) < 0.999 ? float3(0, 0, 1) : float3(0, 1, 0);
    const float3 tangent = normalize(cross(up, normal));
    direction = tangent * (radius * cos(phi)) + cross(normal, tangent) *
        (radius * sin(phi)) + normal * sqrt(1.0 - u);
    return all(isfinite(direction)) && dot(direction, normal) > 0.0;
}

#endif

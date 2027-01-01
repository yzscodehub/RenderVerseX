#if RVX_GI_COAT_HIT_DISTANCE != 1 || RVX_GI_SEPARATE_POINT || RVX_GI_POINT_BOUNCE_REFERENCE
#error Expected the independent environment-only coat ray generator
#endif
#if !defined(RVX_COAT_DIAGNOSTICS) || (RVX_COAT_DIAGNOSTICS != 0 && RVX_COAT_DIAGNOSTICS != 1)
#error Select the diagnostic or timing permutation explicitly
#endif
#include "../Reflection/HybridCoatRoute.hlsli"
#include "ClearcoatTransport.hlsli"

float3 RVX_FilteredCoatNormal(float2 encoded)
{
    const float2 p = encoded * 2.0 - 1.0;
    float3 n = float3(p, 1.0 - abs(p.x) - abs(p.y));
    if (n.z < 0.0)
        n.xy = (1.0 - abs(p.yx)) * float2(p.x >= 0 ? 1 : -1, p.y >= 0 ? 1 : -1);
    return normalize(n);
}

// Estimate whether the reconstruction kernel will have useful neighbors.
// Use only deterministic, current-frame inputs: choosing the sample count
// after seeing this pixel's first random ray would bias the estimator.
bool RVX_CoatCanReduce(uint2 pixel, float4 guide, float tag, float3 normal, float3 view,
                       float inverseW, float residual)
{
    const float grazing = 1.0 - saturate(dot(normal,view));
    const float fresnel = 0.04 + 0.96 * grazing*grazing*grazing*grazing*grazing;
    if (guide.z < 0.30 || residual * (-tag) * fresnel >= 0.40 ||
        any(pixel < 2u) || any(pixel+2u >= GIExtentSamplesSeed.xy))
        return false;

    const int2 offsets[4] = {int2(-2,0),int2(2,0),int2(0,-2),int2(0,2)};
    [unroll] for (uint k=0; k<4; ++k)
    {
        const int3 at = int3(int2(pixel)+offsets[k],0);
        const float4 neighbor = GIReflectionGuide.Load(at);
        const float otherTag = GISpecularResponse.Load(at).a;
        const float2 uv = (float2(at.xy)+0.5)/float2(GIExtentSamplesSeed.xy);
        const float iw = mul(GIInverseViewProjection,
            float4(uv.x*2-1,1-uv.y*2,GIDepth.Load(at),1)).w;
        if (neighbor.w != 2.0 || otherTag != tag || abs(neighbor.z-guide.z) > 0.055 ||
            dot(normal,RVX_FilteredCoatNormal(neighbor.xy)) < 0.98 ||
            !(iw > 0 && abs(iw-inverseW) <= 0.018*iw))
            return false;
    }
    return true;
}

void RVX_FilteredClearcoat(uint2 pixel)
{
    if (any(pixel >= GIExtentSamplesSeed.xy)) return;
    const int3 texel = int3(pixel, 0);
    const float4 guide = GIReflectionGuide.Load(texel);
    const float tag = GISpecularResponse.Load(texel).a;
    const float route = GIReceiverResponse.Load(texel).r;
    float w;
    const bool encoded = RVX_DecodeCoatFallback(route, w);
    const bool selected = RVX_IsSelectedCoat(guide.w, tag);
    const bool eligible = selected && encoded;
    const bool scheduled = eligible && w > 0.0;
    const uint budget = GIExtentSamplesSeed.z;
    const uint policy = GIPointLightHeader.z;
    bool valid = GIEnvironmentAndBias.w == 2.0 && GIPointLightHeader.x == 0u && policy <= 1u &&
        budget >= 1u && budget <= 16u && (budget & (budget - 1u)) == 0u &&
        all(isfinite(guide)) && isfinite(tag) && isfinite(route) && route >= 0.0 && route <= 1.0 &&
        (!encoded || selected);
    // An untraced pixel must not contribute an artificial black observation.
    float4 raw = 0;
    uint rays = 0, hits = 0, through = 0;
#if RVX_COAT_DIAGNOSTICS
    uint proposals = 0, rejected = 0, opaque = 0, thin = 0, sky = 0;
#endif
    [branch] if (valid && scheduled)
    {
        const float depth = GIDepth.Load(texel);
        const float2 uv = (float2(pixel) + 0.5) / float2(GIExtentSamplesSeed.xy);
        const float4 h = mul(GIInverseViewProjection, float4(uv.x * 2 - 1, 1 - uv.y * 2, depth, 1));
        const float3 n = RVX_FilteredCoatNormal(GINormal.Load(texel).xy);
        const float3 coat = RVX_FilteredCoatNormal(guide.xy);
        const float3 position = h.xyz / h.w;
        const float3 origin = position + n * GIEnvironmentAndBias.y;
        const float3 view = normalize(GICameraAndDistance.xyz - position);
        const float roughness = clamp(guide.z, 0.04, 1.0);
        valid = depth >= 0.0 && depth < 1.0 && all(isfinite(origin)) && all(isfinite(view)) &&
            all(isfinite(coat)) && RVXExposureStateIsValid(GIExposure[0]);

        uint samples = budget;
        [branch] if (policy == 1u && budget > 1u)
        {
            if (RVX_CoatCanReduce(pixel,guide,tag,coat,view,h.w,w))
                samples = budget / 2u;
        }
        const uint seed = GIHash(pixel.x + pixel.y * GIExtentSamplesSeed.x) ^ 0x51633e2du;
        // The low four index bits become the highest four Sobol bits.
        // A fixed prefix would permanently omit polar strata at reduced
        // budgets. Rotate the nested sub-blocks over time and per pixel.
        const uint rotation = reversebits(GIExtentSamplesSeed.w ^ GIHash(seed)) >> 28u;
        GIPointLightSamples unused = (GIPointLightSamples)0;
        float3 sum = 0;
        // 0 = unscheduled, -65504 = all proposals rejected, +65504 = sky only.
        // The closest physical surface wins. Negative meters mark a thin sheet.
        float nearest = -65504.0;
#if RVX_COAT_DIAGNOSTICS
        proposals = samples;
#endif
        for (uint i = 0; valid && i < samples; ++i)
        {
            // Keep the original sixteen-sample sequence even for shorter prefixes.
            const uint stratum = samples == 16u ? i : (i ^ rotation);
            const uint index = GIExtentSamplesSeed.w * 16u + stratum;
            float weight;
            const float3 wi = RVX_SampleClearcoatTransport(coat, view, roughness,
                RVX_ProgressiveTransportSample(index, seed), weight);
            if (weight <= 0.0 || dot(wi, n) <= 0.0)
            {
#if RVX_COAT_DIAGNOSTICS
                ++rejected;
#endif
                continue;
            }
            float first;
            sum += weight * GITraceIncident(origin, wi, index, seed, false, unused, valid,
                                            rays, hits, through, first);
            valid = valid && (first == 65504.0 || (abs(first) > 0.0 && abs(first) < 65504.0));
            if (nearest == -65504.0 || abs(first) < abs(nearest))
                nearest = first;
#if RVX_COAT_DIAGNOSTICS
            if (first == 65504.0) ++sky;
            else if (first < 0.0) ++thin;
            else ++opaque;
#endif
        }
        // Include rejected directions in the divisor. The current pixel's
        // route weight and baseline are applied only after reconstruction.
        const float3 color = sum * ((-tag) * RVXExposureProducerScale(GIExposure[0]) / float(samples));
        valid = valid && RVX_IsDiffuseGIRadiance(color) && all(color <= 65504.0);
        raw = float4(color, nearest);
    }
    if (!valid)
    {
        GIInvalid(0x800000u);
        GIDiagnostics.InterlockedAdd(4u, 1u);
    }
    GIOutput[pixel] = valid ? raw : 0.0;

#if RVX_COAT_DIAGNOSTICS
    // Preserve the actual proposal count across the ray/compute barrier.
    // This is private diagnostic storage, not a channel in the rendered scene.
    uint bytes;
    GIDiagnostics.GetDimensions(bytes);
    if (policy == 1u && bytes == 256u + 640u*360u*112u &&
        all(GIExtentSamplesSeed.xy == uint2(2560,1440)) && all((pixel&3u)==2u))
    {
        const uint record = 256u+((pixel.y>>2u)*640u+(pixel.x>>2u))*112u;
        GIDiagnostics.Store(record+36u,proposals);
    }
    // Word 3 is reserved. GIInvalid owns 4..7 and reconstruction owns 24..63.
    const uint2 a = WaveActiveSum(uint2(1u, eligible));
    const uint4 b = WaveActiveSum(uint4(rays, hits, through, selected && !encoded));
    const uint4 c = WaveActiveSum(uint4(eligible && w == 0, eligible && w == 1,
                                        eligible && w > 0 && w < 1, scheduled));
    const uint4 d = WaveActiveSum(uint4(proposals, rejected, opaque, thin));
    const uint3 e = WaveActiveSum(uint3(sky, raw.a == 65504.0, raw.a == -65504.0));
    if (WaveIsFirstLane())
    {
        GIDiagnostics.InterlockedAdd(0u, a.x);
        GIDiagnostics.InterlockedAdd(8u, a.y);
        GIDiagnostics.InterlockedAdd(32u, b.x);
        GIDiagnostics.InterlockedAdd(36u, b.y);
        GIDiagnostics.InterlockedAdd(40u, b.z);
        GIDiagnostics.InterlockedAdd(44u, b.w);
        GIDiagnostics.InterlockedAdd(48u, c.x);
        GIDiagnostics.InterlockedAdd(52u, c.y);
        GIDiagnostics.InterlockedAdd(56u, c.z);
        GIDiagnostics.InterlockedAdd(60u, c.w);
        GIDiagnostics.InterlockedAdd(68u, d.x);
        GIDiagnostics.InterlockedAdd(72u, d.y);
        GIDiagnostics.InterlockedAdd(76u, d.z);
        GIDiagnostics.InterlockedAdd(80u, d.w);
        GIDiagnostics.InterlockedAdd(84u, e.x);
        GIDiagnostics.InterlockedAdd(88u, e.y);
        GIDiagnostics.InterlockedAdd(92u, e.z);
    }
    if (all(pixel == 0u)) GIDiagnostics.Store(64u, 0x434f4154u);
#endif
}

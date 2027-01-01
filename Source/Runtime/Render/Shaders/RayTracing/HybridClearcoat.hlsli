// Compiled only in the paired, single-layer secondary ray generator.
// The main diffuse GI pipeline retains its own history, counters and output.
// 0 = SSR control, 1 = residual GGX, 2 = all selected GGX, 3 = omit selected coat.
#if !defined(RVX_HYBRID_MODE) || RVX_HYBRID_MODE < 0 || RVX_HYBRID_MODE > 3 || RVX_GI_SEPARATE_POINT || RVX_GI_POINT_BOUNCE_REFERENCE
#error Expected one non-layered hybrid reference mode
#endif
#include "../Reflection/HybridCoatRoute.hlsli"
#include "ClearcoatTransport.hlsli"

float3 RVX_CoatNormal(float2 encoded)
{
    const float2 p = encoded * 2.0 - 1.0;
    float3 n = float3(p, 1.0 - abs(p.x) - abs(p.y));
    if (n.z < 0.0)
        n.xy = (1.0 - abs(p.yx)) * float2(p.x >= 0 ? 1 : -1, p.y >= 0 ? 1 : -1);
    return normalize(n);
}

float3 RVX_TraceCoat(uint2 pixel, float depth, float4 guide, float strength,
                     inout uint rays, inout uint hits, inout uint through, inout bool valid)
{
    const float2 uv = (float2(pixel) + 0.5) / float2(GIExtentSamplesSeed.xy);
    const float4 h = mul(GIInverseViewProjection, float4(uv.x * 2 - 1, 1 - uv.y * 2, depth, 1));
    const float3 n = RVX_CoatNormal(GINormal.Load(int3(pixel,0)).xy);
    const float3 coat = RVX_CoatNormal(guide.xy);
    const float3 position = h.xyz / h.w;
    const float3 origin = position + n * GIEnvironmentAndBias.y;
    const float3 view = normalize(GICameraAndDistance.xyz - position);
    const float roughness = clamp(guide.z, 0.04, 1.0);
    valid = valid && all(isfinite(origin)) && all(isfinite(view)) && all(isfinite(coat)) &&
        depth >= 0.0 && depth < 1.0 && RVXExposureStateIsValid(GIExposure[0]);
    if (!valid) return 0;

    // A fresh stratified block every frame. Never carry a reflected surface
    // forward with the motion of its receiver. Both trace arms use identical
    // proposals, including rejected directions in the Monte Carlo divisor.
    const uint samples = 16u;
    const uint seed = GIHash(pixel.x + pixel.y * GIExtentSamplesSeed.x) ^ 0x51633e2du;
    GIPointLightSamples unused = (GIPointLightSamples)0;
    float3 sum = 0;
    for (uint i = 0; valid && i < samples; ++i)
    {
        const uint index = GIExtentSamplesSeed.w * samples + i;
        float weight;
        const float3 wi = RVX_SampleClearcoatTransport(coat, view, roughness,
            RVX_ProgressiveTransportSample(index, seed), weight);
        if (weight <= 0.0 || dot(wi,n) <= 0.0) continue;
        sum += weight * GITraceIncident(origin, wi, index, seed, false, unused, valid, rays, hits, through);
    }
    return sum * (strength * RVXExposureProducerScale(GIExposure[0]) / float(samples));
}

uint2 RVX_CoatPack(float4 value)
{
    const uint4 halves = f32tof16(value);
    return halves.xz | (halves.yw << 16u);
}

void RVX_HybridClearcoat(uint2 pixel)
{
    if (any(pixel >= GIExtentSamplesSeed.xy)) return;
    const int3 texel = int3(pixel, 0);
    const float4 scene = GITextures[254].Load(texel);
    const float4 guide = GIReflectionGuide.Load(texel);
    const float tag = GISpecularResponse.Load(texel).a;
    const float route = GIReceiverResponse.Load(texel).r;
    const float depth = GIDepth.Load(texel);
    float w;
    const bool encoded = RVX_DecodeCoatFallback(route, w);
    const bool selected = RVX_IsSelectedCoat(guide.w, tag);
    const bool eligible = selected && encoded;
    bool valid = all(isfinite(scene)) && all(isfinite(guide)) && isfinite(tag) &&
                 isfinite(route) && isfinite(depth) && (!encoded || selected);
    const float3 baseline = GITextures[255].Load(texel).rgb;
    const float3 before = GITextures[253].Load(texel).rgb;
    float3 traced = 0;
    float3 color = scene.rgb;
    uint rays = 0, hits = 0, through = 0;
    [branch] if (eligible)
    {
        valid = valid && all(isfinite(baseline)) && all(baseline >= 0) && all(isfinite(before));
#if RVX_HYBRID_MODE == 1 || RVX_HYBRID_MODE == 2
        [branch] if (RVX_HYBRID_MODE == 2 || w > 0.0)
            traced = RVX_TraceCoat(pixel, depth, guide, -tag, rays, hits, through, valid);
#endif
#if RVX_HYBRID_MODE == 1
        // PSResolve has already subtracted the selected baseline and put back
        // w * baseline. Screen and local radiance are already pre-exposed.
        color = scene.rgb + w * (traced - baseline);
#elif RVX_HYBRID_MODE == 2 || RVX_HYBRID_MODE == 3
        color = before - baseline + traced;
#endif
    }
    valid = valid && all(isfinite(color)) && all(color <= 65504.0) &&
            all(isfinite(traced)) && all(traced >= 0.0) && all(traced <= 65504.0);
    const float4 output = eligible && valid ? float4(max(color,0.0), scene.a) : scene;
    GIOutput[pixel] = output;

    // Private StageProof capture. Four independent 64-bit half records plus
    // receiver and camera evidence. Normal frames have a counters-only UAV.
    uint bytes;
    GIDiagnostics.GetDimensions(bytes);
    const bool capture = bytes == 256u + 640u * 360u * 64u;
    valid = valid && (bytes == 256u || capture);
    const bool record = capture && all(GIExtentSamplesSeed.xy == uint2(2560,1440)) &&
                        all((pixel & 3u) == 2u);
    if (record)
    {
        uint offset = 256u + ((pixel.y >> 2u) * 640u + (pixel.x >> 2u)) * 64u;
        GIDiagnostics.Store4(offset, uint4(asuint(depth), asuint(tag), asuint(w), asuint(route)));
        GIDiagnostics.Store2(offset + 16u, RVX_CoatPack(guide));
        GIDiagnostics.Store2(offset + 24u, RVX_CoatPack(float4(before, eligible ? 1.0 : 0.0)));
        GIDiagnostics.Store2(offset + 32u, RVX_CoatPack(float4(baseline, 0)));
        GIDiagnostics.Store2(offset + 40u, RVX_CoatPack(scene));
        GIDiagnostics.Store2(offset + 48u, RVX_CoatPack(float4(traced, 0)));
        GIDiagnostics.Store2(offset + 56u, RVX_CoatPack(output));
    }
    const uint4 a = WaveActiveSum(uint4(1u, valid ? 0u : 1u, eligible, record));
    const uint4 b = WaveActiveSum(uint4(rays, hits, through, selected && !encoded));
    const uint4 c = WaveActiveSum(uint4(eligible && w == 0, eligible && w == 1,
                                        eligible && w > 0 && w < 1, eligible && any(color < 0)));
    if (WaveIsFirstLane())
    {
        GIDiagnostics.InterlockedAdd(0u, a.x);
        GIDiagnostics.InterlockedAdd(4u, a.y);
        GIDiagnostics.InterlockedAdd(8u, a.z);
        GIDiagnostics.InterlockedAdd(12u, a.w);
        // Bytes 16..31 belong to GIInvalid and hit error details.
        GIDiagnostics.InterlockedAdd(32u, b.x);
        GIDiagnostics.InterlockedAdd(36u, b.y);
        GIDiagnostics.InterlockedAdd(40u, b.z);
        GIDiagnostics.InterlockedAdd(44u, b.w);
        GIDiagnostics.InterlockedAdd(48u, c.x);
        GIDiagnostics.InterlockedAdd(52u, c.y);
        GIDiagnostics.InterlockedAdd(56u, c.z);
        GIDiagnostics.InterlockedAdd(60u, c.w);
    }
    if (all(pixel == 0)) GIDiagnostics.Store(64u, 0x48594230u + RVX_HYBRID_MODE);
}

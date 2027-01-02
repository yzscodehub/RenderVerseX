#ifndef RVX_SCENE_GI_ADAPTIVE_GROUPS_HLSLI
#define RVX_SCENE_GI_ADAPTIVE_GROUPS_HLSLI

#include "SceneGIAdaptive.hlsli"

Texture2D<uint4> AdaptivePrevious : register(t9);
[[vk::image_format("rgba32ui")]]
RWTexture2D<uint4> AdaptiveCurrent : register(u10);

// Preserve the original 8x8 candidate selection, including its more
// restrictive mask-interior rule. Only the leftover mask is considered.
groupshared RVXGridSurface AdaptiveSurfaces[64];
groupshared uint AdaptiveReasons[16];
groupshared float AdaptiveDistances[16];

uint RVXAdaptiveMaterial(uint slot)
{
    uint count, stride;
    ProbeMaterials.GetDimensions(count, stride);
    if (!slot || slot >= count) return 0u;
    const MaterialParameterData m = ProbeMaterials[slot];
    if (m.MaterialTableIndex != slot || m.ShadingModel != MATERIAL_SHADING_MODEL_STANDARD_LIT ||
        m.Workflow != MATERIAL_WORKFLOW_METALLIC_ROUGHNESS || m.ThinTransmissionParams.x != 0.0)
        return 0u;
    if (m.AlphaMode == MATERIAL_ALPHA_OPAQUE && m.BlendMode == MATERIAL_BLEND_OPAQUE) return 1u;
    return m.AlphaMode == MATERIAL_ALPHA_MASK && m.BlendMode == MATERIAL_BLEND_MASKED &&
           (m.TextureFlags & MATERIAL_TEXTURE_BASE_COLOR) != 0u ? 2u : 0u;
}

uint RVXGuideNormal(float3 n)
{
    const uint3 bits = uint3(round(saturate(n * 0.5 + 0.5) * 1023.0));
    return bits.x | (bits.y << 10u) | (bits.z << 20u);
}

bool RVXAdaptiveFootprint(uint2 p, RVXGridSurface s)
{
    const float4 prior = mul(ProbePrevious, float4(ProbeCamera.xyz + s.position, 1.0));
    if (any((asuint(prior) & 0x7fffffffu) >= 0x7f800000u) || prior.w <= 1.e-6 ||
        prior.z <= 0.0 || prior.z >= prior.w) return false;
    // The guide stores *raster* coverage. Do not remove the previous jitter
    // a second time. Four source taps must all agree, even at a silhouette.
    const float2 at = (prior.xy / prior.w * float2(0.5, -0.5) + 0.5) * float2(ProbeExtent.xy) - 0.5;
    if (any(at < 0.0) || any(at + 1.0 >= float2(ProbeExtent.xy)) ||
        dot(at - float2(p), at - float2(p)) > 256.0) return false;
    const uint2 first = uint2(floor(at));
    const float tolerance = clamp(0.0025 * prior.w, 0.001, 0.015);
    [unroll] for (uint i = 0; i < 4u; ++i)
    {
        const uint2 tap = (first + uint2(i & 1u, i >> 1u)) >> 1u;
        const uint4 stored = AdaptivePrevious.Load(int3(tap, 0));
        const float2 z = asfloat(stored.yz);
        const uint3 bits = (stored.w >> uint3(0u, 10u, 20u)) & 1023u;
        const float3 n = float3(bits) * (2.0 / 1023.0) - 1.0;
        if (stored.x != s.material || (stored.w >> 30u) != 0u ||
            any(stored.yz >= 0x7f800000u) || z.x <= 0.0 || z.y < z.x ||
            prior.w < z.x - tolerance || prior.w > z.y + tolerance ||
            abs(dot(n,n) - 1.0) > 0.005 || dot(n, s.normal) < 0.965)
            return false;
    }
    return true;
}

uint RVXClassifyAdaptive(uint2 tile, uint q, bool full, out uint4 guide, out float threshold)
{
    guide = 0u;
    threshold = 0.05;
    const uint start = RVXAdaptiveBase(q);
    const uint2 base = RVXCellPixel(tile, start);
    // RVXGridRead returns an invalid zero surface at grazing angles.
    // Keep the actual material class in the diagnostic even on rejection.
    const uint slot = ProbeIdentity.Load(int3(base, 0));
    const bool same = ProbeIdentity.Load(int3(base + uint2(1,0), 0)) == slot &&
                      ProbeIdentity.Load(int3(base + uint2(0,1), 0)) == slot &&
                      ProbeIdentity.Load(int3(base + uint2(1,1), 0)) == slot;
    const uint kind = same ? RVXAdaptiveMaterial(slot) : 0u;
    const uint masked = kind == 2u ? 0x10u : 0u;
    RVXGridSurface local[4];
    float3 normal = 0;
    float nearZ = 1.e30, farZ = 0.0;
    [unroll] for (uint i = 0; i < 4u; ++i)
    {
        const uint index = start + (i & 1u) + ((i >> 1u) * 8u);
        local[i] = AdaptiveSurfaces[index];
        if (!(local[i].radius > 0.0)) return 1u | masked;
        if (local[i].material != slot) return 2u;
        normal += local[i].normal;
    }
    if (!kind) return 2u;
    [unroll] for (uint j = 0u; j < 4u; ++j)
    {
        const uint2 p = base + uint2(j & 1u, j >> 1u);
        const float raw = ProbeDepth.Load(int3(p, 0));
        const float2 ndc = (float2(p) + 0.5) / float2(ProbeExtent.xy) * float2(2,-2) + float2(-1,1);
        const float depth = rcp(RVXGridRow(ProbeInverse[3], float4(ndc, raw, 1.0)));
        if (asuint(depth) >= 0x7f800000u || depth <= 0.0) return 1u | masked;
        nearZ = min(nearZ, depth);
        farZ = max(farZ, depth);
        const RVXGridSurface a = local[j];
        [unroll] for (uint k = 0u; k < j; ++k)
        {
            const RVXGridSurface b = local[k];
            const float scale = min(a.radius, b.radius);
            const float3 d = a.position - b.position;
            const float span = min(0.18, 0.008 * scale);
            const float plane = min(0.01, 0.001 * scale);
            if (dot(a.normal, b.normal) < 0.965 || dot(d, d) > span * span ||
                max(abs(dot(d, a.normal)), abs(dot(d, b.normal))) >= plane) return 1u | masked;
            threshold = max(threshold, 6.0 * length(d));
        }
        const float2 measured = ProbeVelocity.Load(int3(p, 0));
        if (any((asuint(measured) & 0x7fffffffu) >= 0x7f800000u) ||
            !RVXGridStaticMotion(p, a.position)) return 3u | masked;
    }
    // Update the geometry witness even on cold or probe-supported quads.
    // It carries no accumulated radiance and cannot feed itself.
    guide = uint4(local[0].material, asuint(nearZ), asuint(farZ), RVXGuideNormal(normalize(normal)));
    if (!full || !ProbePreviousValid.x || all(ProbePreviousValid.zw == 0u)) return 4u | masked;
    [unroll] for (uint t = 0; t < 4u; ++t)
        if (!RVXAdaptiveFootprint(base + uint2(t & 1u, t >> 1u), local[t])) return 4u | masked;
    return (kind == 2u ? 6u : 5u) | masked;
}

void RVXWriteAdaptivePlan(uint2 tile, uint lane, uint bytes)
{
    const uint2 extent = ProbeExtent.xy;
    const uint2 grid = (extent + 7u) >> 3u;
    const uint tileId = RVXCellIndex(tile, extent);
    const bool complete = all(tile * 8u + 7u < extent);
    if (lane < 16u)
    {
        const uint start = RVXAdaptiveBase(lane);
        const uint2 q = RVXCellPixel(tile, start) >> 1u;
        const uint bits = 0x303u << (start & 31u);
        const bool full = complete && (Observed.fallback[start >> 5u] & bits) == bits;
        uint4 guide = 0u;
        float threshold = 0.05;
        uint decision = 0u;
        if (complete) decision = RVXClassifyAdaptive(tile, lane, full, guide, threshold);
        if (all(q < (extent + 1u) / 2u)) AdaptiveCurrent[q] = guide;
        AdaptiveReasons[lane] = full ? decision : 0u;
        AdaptiveDistances[lane] = threshold;
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0u) return;

    uint2 codes = 0u;
    uint candidates = 0u, masked = 0u, orientation = 0u;
    float nearLimit = 0.05;
    uint4 rejected = 0u;
    [unroll] for (uint i = 0u; i < 16u; ++i)
    {
        const uint reason = AdaptiveReasons[i] & 15u;
        codes[i >> 3u] |= reason << ((i & 7u) * 4u);
        if ((AdaptiveReasons[i] & 16u) != 0u) masked |= 1u << i;
        if (reason >= 5u)
        {
            candidates |= 1u << i;
            orientation |= RVXAdaptiveOrientation(tileId, i, ProbeExtent.w) << i;
            nearLimit = max(nearLimit, AdaptiveDistances[i]);
        }
        rejected += uint4(reason == 1u, reason == 2u, reason == 3u, reason == 4u);
    }
    const uint count = countbits(candidates);
    const uint maskedReady = candidates & masked;
    const uint4 packed = RVXPackCell(tile, extent, ProbeExtent.w, Observed);
    const uint3 fields = uint3(candidates, maskedReady, asuint(nearLimit));
    ProbePlan[tile + uint2(0, grid.y)] = uint4(fields, RVXAdaptiveTag(packed, tile, extent, ProbeExtent.w, fields));
    ProbeCounters.InterlockedAdd(208u, count + rejected.x + rejected.y + rejected.z + rejected.w);
    [unroll] for (uint j = 0; j < 4u; ++j)
        if (rejected[j]) ProbeCounters.InterlockedAdd(212u + j * 4u, rejected[j]);
    if (count) ProbeCounters.InterlockedAdd(228u, count);
    if (maskedReady) ProbeCounters.InterlockedAdd(232u, countbits(maskedReady));
    if (bytes == RVX_ADAPTIVE_HEADER + grid.x * grid.y * RVX_ADAPTIVE_TILE_BYTES)
    {
        const uint offset = RVX_ADAPTIVE_HEADER + tileId * RVX_ADAPTIVE_TILE_BYTES;
        ProbeCounters.Store4(offset, packed);
        ProbeCounters.Store4(offset + 16u, uint4(codes, 0u, masked | (orientation << 16u)));
    }
}
#endif

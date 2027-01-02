#ifndef RVX_SCENE_GI_ADAPTIVE_HLSLI
#define RVX_SCENE_GI_ADAPTIVE_HLSLI

// The first plane is always v2's exact tile. A second, equally sized
// plane names complete 2x2 fallback groups, never probe or background bits.
static const uint RVX_ADAPTIVE_TAG = 0x41445031u;
static const uint RVX_ADAPTIVE_HEADER = 320u;
static const uint RVX_ADAPTIVE_TILE_BYTES = 32u;
static const uint RVX_ADAPTIVE_OBSERVE = 1u;
static const uint RVX_ADAPTIVE_REUSE = 2u;

uint RVXAdaptiveBase(uint q)
{
    return (q >> 2u) * 16u + (q & 3u) * 2u;
}

uint RVXAdaptiveQuad(uint lane)
{
    return (lane >> 4u) * 4u + ((lane & 7u) >> 1u);
}

uint RVXAdaptiveMix(uint value)
{
    value ^= value >> 16u;
    value *= 0x7feb352du;
    value ^= value >> 15u;
    value *= 0x846ca68bu;
    return value ^ (value >> 16u);
}

uint RVXAdaptiveOrientation(uint tileId, uint q, uint phase)
{
    // Alternate within each adjacent pair of phases. Changing the chosen
    // parity every eight phases avoids fixing a donor to one Sobol stratum.
    const uint salt = RVXAdaptiveMix((tileId * 16u + q) ^ ((phase >> 6u) * 0x9e3779b9u));
    return (phase ^ (phase >> 3u) ^ salt) & 1u;
}

uint RVXAdaptiveLane(uint q, uint diagonal, uint index)
{
    const uint start = diagonal ^ (index >> 1u);
    return RVXAdaptiveBase(q) + ((index & 1u) == 0u ? start : 9u - start);
}

uint RVXAdaptiveTag(uint4 packed, uint2 tile, uint2 extent, uint phase, uint3 fields)
{
    uint h = RVXAdaptiveMix(RVX_ADAPTIVE_TAG ^ phase ^ (extent.x | (extent.y << 16u)));
    h = RVXAdaptiveMix(h ^ tile.x ^ (tile.y << 16u));
    [unroll] for (uint i = 0; i < 4; ++i) h = RVXAdaptiveMix(h ^ packed[i]);
    h = RVXAdaptiveMix(h ^ (fields.x | (fields.y << 16u)));
    return RVXAdaptiveMix(h ^ fields.z);
}

bool RVXAdaptivePlanValid(uint4 packed, uint4 extra, uint2 tile, uint2 extent, uint phase)
{
    if (any(tile >= ((extent + 7u) >> 3u)) || (extra.x & 0xffff0000u) ||
        (extra.y & ~extra.x) || (extra.x && any(tile * 8u + 7u >= extent)) ||
        extra.z < asuint(0.05) || extra.z > asuint(2.0) ||
        extra.w != RVXAdaptiveTag(packed, tile, extent, phase, extra.xyz))
        return false;
    uint groups = extra.x;
    [loop] while (groups)
    {
        const uint start = RVXAdaptiveBase(firstbitlow(groups));
        const uint mask = 0x303u << (start & 31u);
        if ((packed[start >> 5u] & mask) != mask) return false;
        groups &= groups - 1u;
    }
    return true;
}

uint RVXAdaptiveDecision(float4 a, float4 b, bool unsafePath, float nearLimit)
{
    // The distances are unrounded signed metres, with 65504 reserved
    // for a confirmed sky miss. A mixed visibility pair cannot lend light.
    if (unsafePath || any((asuint(a) & 0x7fffffffu) >= 0x7f800000u) ||
        any((asuint(b) & 0x7fffffffu) >= 0x7f800000u) || any(a.rgb < 0.0) || any(b.rgb < 0.0) ||
        asuint(nearLimit) < asuint(0.05) || asuint(nearLimit) > asuint(2.0) ||
        min(a.w, b.w) <= nearLimit || (a.w == 65504.0) != (b.w == 65504.0) ||
        max(a.w, b.w) > 1.35 * min(a.w, b.w)) return 1u;

    // Coincident black samples carry no evidence of uniform lighting.
    // The independent held-out directions can still reach bright emitters.
    // Keep the geometric and path guards above authoritative.
    if (!any(a.rgb > 0.0) || !any(b.rgb > 0.0)) return 2u;

    // For two independent directions, the population standard deviation
    // per channel is |a-b|/2. Limit it relative to that channel's mean.
    const float3 spread = abs(a.rgb - b.rgb);
    if (any(spread > max(1.0e-5, 0.30 * (a.rgb + b.rgb)))) return 2u;
    return 3u;
}

float4 RVXAdaptiveEstimate(float4 a, float4 b)
{
    return float4(0.5 * (a.rgb + b.rgb), 1.0);
}

#endif

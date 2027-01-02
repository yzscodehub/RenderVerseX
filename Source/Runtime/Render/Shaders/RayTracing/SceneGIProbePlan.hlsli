#ifndef RVX_SCENE_GI_PROBE_PLAN_HLSLI
#define RVX_SCENE_GI_PROBE_PLAN_HLSLI

// Mix the low three direction bits with the next three before choosing
// either role. Each aligned eight-tick block visits every self-trace slot.
// Across 64 ticks each slot sees every low-bit direction stratum once.
uint2 RVXSceneGIProbeSchedule(uint2 tile, uint2 extent, uint seed)
{
    const uint tileId = tile.x + ((extent.x + 3u) >> 2u) * tile.y;
    uint h = tileId ^ ((seed >> 6u) * 0x9e3779b9u);
    h ^= h >> 16u; h *= 0x7feb352du;
    h ^= h >> 15u; h *= 0x846ca68bu;
    h ^= h >> 16u;
    const uint stratum = seed ^ (seed >> 3u);
    return uint2((stratum ^ h) & 3u, (stratum ^ (h >> 8u)) & 7u);
}

uint RVXSceneGIProbePhase(uint2 tile, uint2 extent, uint seed)
{
    return RVXSceneGIProbeSchedule(tile, extent, seed).x;
}

uint2 RVXSceneGIProbeAnchor(uint2 tile, uint phase)
{
    return tile * 4u + 1u + uint2(phase & 1u, phase >> 1u);
}

uint RVXSceneGIProbeBit(uint2 pixel)
{
    return 1u << ((pixel.x & 3u) + 4u * (pixel.y & 3u));
}

// This mask depends on the cell, never on the calling lane. No cell may
// write its own anchor, cover a screen edge or skip the periodic self trace.
uint RVXSceneGIProbeAllowed(uint2 tile, uint2 extent, uint2 anchor, uint seed)
{
    const uint2 last = tile * 4u + 3u;
    if (any(last >= extent)) return 0u;
    const uint selfTrace = RVXSceneGIProbeSchedule(tile, extent, seed).y;
    uint excluded = RVXSceneGIProbeBit(anchor) | (0x0101u << selfTrace);
    if (tile.x == 0u) excluded |= 0x1111u;
    if (tile.y == 0u) excluded |= 0x000fu;
    if (last.x + 1u == extent.x) excluded |= 0x8888u;
    if (last.y + 1u == extent.y) excluded |= 0xf000u;
    return 0xffffu & ~excluded;
}

// One RGBA16F texel per 4x4 cell. Every field is an exactly representable
// integer. The checksum is nonzero even for an empty mask and seed zero.
float4 RVXEncodeSceneGIProbePlan(uint mask, uint phase, uint seed)
{
    return float4(mask & 255u, mask >> 8u, phase, 1024u + (seed & 1023u));
}

bool RVXDecodeSceneGIProbePlan(float4 packed, uint2 tile, uint2 extent, uint seed,
                               out uint mask, out uint2 anchor)
{
    mask = 0u;
    const uint phase = RVXSceneGIProbePhase(tile, extent, seed);
    anchor = RVXSceneGIProbeAnchor(tile, phase);
    if (any(tile >= ((extent + 3u) >> 2u)) ||
        any((asuint(packed) & 0x7fffffffu) >= 0x7f800000u) ||
        any(packed.xy < 0.0) || any(packed.xy > 255.0) ||
        any(packed.xy != floor(packed.xy)) || packed.z != float(phase) ||
        packed.w != float(1024u + (seed & 1023u)))
        return false;
    const uint bits = uint(packed.x) | (uint(packed.y) << 8u);
    if ((bits & ~RVXSceneGIProbeAllowed(tile, extent, anchor, seed)) != 0u)
        return false;
    mask = bits;
    return true;
}

#endif

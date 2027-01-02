#ifndef RVX_SCENE_GI_PROBE_GRID_HLSLI
#define RVX_SCENE_GI_PROBE_GRID_HLSLI

// One texel per 8x8 cell. The mask names only real receiver pixels requiring
// their own path. Background pixels belong to neither the mask nor the probe.
static const uint RVX_PROBE_GRID_TAG = 0x47415432u;
static const uint RVX_PROBE_INVALID_SLOT = 0xffffffffu;
static const uint RVX_PROBE_DIRECTIONS = 4u;

struct RVXProbeCell
{
    uint2 fallback;
    uint anchor;
    uint support;
    uint receivers;
    uint material;
};

uint RVXGridHash(uint x)
{
    x ^= x >> 16u;
    x *= 0x7feb352du;
    x ^= x >> 15u;
    x *= 0x846ca68bu;
    return x ^ (x >> 16u);
}

uint RVXCellIndex(uint2 tile, uint2 size)
{
    return tile.x + ((size.x + 7u) >> 3u) * tile.y;
}

uint RVXCellLane(uint2 pixel)
{
    return (pixel.x & 7u) + ((pixel.y & 7u) << 3u);
}

uint2 RVXCellPixel(uint2 tile, uint lane)
{
    return tile * 8u + uint2(lane & 7u, lane >> 3u);
}

bool RVXCellContains(uint2 bits, uint lane)
{
    return (bits[lane >> 5u] & (1u << (lane & 31u))) != 0u;
}

uint RVXCellCount(uint2 bits)
{
    return countbits(bits.x) + countbits(bits.y);
}

uint2 RVXProbeTexel(uint2 tile, uint2 extent, uint direction)
{
    const uint linearId = RVXCellIndex(tile, extent) * RVX_PROBE_DIRECTIONS + direction;
    return uint2(linearId % extent.x, extent.y + linearId / extent.x);
}

uint2 RVXProbeAtlasExtent(uint2 extent)
{
    const uint2 tiles = (extent + 7u) / 8u;
    const uint probes = tiles.x * tiles.y * RVX_PROBE_DIRECTIONS;
    return uint2(extent.x, extent.y + (probes + extent.x - 1u) / extent.x);
}

uint RVXCellTag(uint2 tile, uint2 size, uint seed, uint2 mask, uint info, uint material)
{
    uint h = RVXGridHash(RVXCellIndex(tile, size) ^ seed) ^ RVXGridHash(size.x ^ (size.y << 16u));
    h = RVXGridHash(h ^ mask.x);
    h = RVXGridHash(h ^ mask.y);
    h = RVXGridHash(h ^ info);
    return 0x80000000u | (RVXGridHash(h ^ material) & 0x7ff00000u);
}

uint4 RVXPackCell(uint2 tile, uint2 size, uint seed, RVXProbeCell cell)
{
    const uint info = cell.anchor | (cell.support << 6u) | (cell.receivers << 13u);
    const uint check = RVXCellTag(tile, size, seed, cell.fallback, info, cell.material);
    return uint4(cell.fallback, info | check, cell.material);
}

uint RVXRowMask(uint rows)
{
    if (rows == 0u) return 0u;
    return 0xffffffffu >> (8u * (4u - min(rows, 4u)));
}

bool RVXUnpackCell(uint4 packed, uint2 tile, uint2 size, uint seed, out RVXProbeCell cell)
{
    cell.fallback = packed.xy;
    cell.anchor = packed.z & 63u;
    cell.support = (packed.z >> 6u) & 127u;
    cell.receivers = (packed.z >> 13u) & 127u;
    cell.material = packed.w;
    const uint info = packed.z & 0xfffffu;
    if (any(tile >= (size + 7u) / 8u) ||
        (packed.z & 0xfff00000u) != RVXCellTag(tile, size, seed, packed.xy, info, packed.w))
        return false;
    const uint2 active = min(size - tile * 8u, 8u);
    if (cell.receivers > active.x * active.y ||
        cell.support + RVXCellCount(cell.fallback) != cell.receivers)
        return false;
    if (any(active < 8u))
    {
        const uint columns = ((1u << active.x) - 1u) * 0x01010101u;
        const uint2 valid = columns & uint2(RVXRowMask(active.y), RVXRowMask(max(4u, active.y)-4u));
        if (cell.support != 0u || any((cell.fallback & ~valid) != 0u)) return false;
    }
    if (!cell.support)
        return cell.material == RVX_PROBE_INVALID_SLOT && cell.anchor == 0u;
    return cell.support >= RVX_PROBE_DIRECTIONS && cell.material != RVX_PROBE_INVALID_SLOT &&
           cell.material != 0u && !RVXCellContains(cell.fallback, cell.anchor);
}
#endif

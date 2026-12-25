// Mode 5 emits a 32x32 tile grid for each receiver. Return one readback
// record per receiver and preserve exact logical ray and invalid tile counts.
StructuredBuffer<float4> Tiles : register(t0);
RWStructuredBuffer<float4> Receivers : register(u1);

static const uint RVX_TILES_PER_RECEIVER = 1024;
static const uint RVX_LANES = 128;
static const float RVX_MAX_TILE_RAYS = 560.0;

groupshared float s_radiance[RVX_LANES];
groupshared uint2 s_counts[RVX_LANES];

bool IsFinite(float value)
{
    return (asuint(value) & 0x7F800000u) != 0x7F800000u;
}

[numthreads(128, 1, 1)]
void ReduceProbeTiles(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    const uint first = group.x * RVX_TILES_PER_RECEIVER;
    float radiance = 0.0;
    uint rays = 0;
    uint invalid = 0;
    for (uint i = lane; i < RVX_TILES_PER_RECEIVER; i += RVX_LANES)
    {
        const float2 tile = Tiles[first + i].xy;
        const bool validRays = IsFinite(tile.y) && tile.y >= 0.0 &&
                               tile.y <= RVX_MAX_TILE_RAYS && tile.y == floor(tile.y);
        const bool validRadiance = IsFinite(tile.x) && tile.x >= 0.0;
        if (validRadiance)
            radiance += tile.x;
        if (validRays)
            rays += uint(tile.y);
        if (!validRadiance || !validRays)
            ++invalid;
    }

    s_radiance[lane] = radiance;
    s_counts[lane] = uint2(rays, invalid);
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = RVX_LANES / 2; stride > 0; stride /= 2)
    {
        if (lane < stride)
        {
            s_radiance[lane] += s_radiance[lane + stride];
            s_counts[lane] += s_counts[lane + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (lane == 0)
        Receivers[group.x] = float4(s_radiance[0], s_counts[0], RVX_TILES_PER_RECEIVER);
}

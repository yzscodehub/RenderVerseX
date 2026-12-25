// The compute passes share a descriptor layout. Each pass interprets
// its bindings locally. Resident results are indexed in canonical X-major order.
StructuredBuffer<float4> Primary : register(t0);
StructuredBuffer<float4> Secondary : register(t1);
RWStructuredBuffer<float4> Output : register(u2);
cbuffer ProbeConstants : register(b3)
{
    uint4 Settings;
};

static const uint RVX_SIDE = 17;
static const uint RVX_SITES = RVX_SIDE * RVX_SIDE;
static const uint RVX_ANCHORS = 41;
static const uint RVX_REFINEMENTS = RVX_SITES - RVX_ANCHORS;
static const uint RVX_CLASSIFY_LANES = 256;
static const uint RVX_CELL_STEP = 4;
static const uint RVX_TILES_PER_SITE = 1024;
static const uint RVX_REDUCTION_LANES = 128;
static const float RVX_MAX_TILE_RAYS = 560.0;
static const float RVX_TRACE = -1.0;
static const float RVX_INVALID = -2.0;
static const float4 RVX_PENDING_RESULT = float4(0.0, 0.0, 0.0, -1.0);

bool Finite(float value)
{
    return (asuint(value) & 0x7f800000u) != 0x7f800000u;
}

bool ValidRayCount(float rays, float maximum)
{
    return Finite(rays) && rays >= 0.0 && rays <= maximum && rays == floor(rays);
}

bool ValidSite(float4 result)
{
    return Finite(result.x) && result.x >= 0.0 &&
           ValidRayCount(result.y, RVX_MAX_TILE_RAYS * RVX_TILES_PER_SITE) &&
           result.z == 0.0 && result.w == RVX_TILES_PER_SITE;
}

float Blend(float a, float b, float t)
{
    // Match the endpoint behavior of the CPU fixture.
    precise float result = a + t * (b - a);
    return t == 1.0 ? b : result;
}

float PlanSite(uint canonical)
{
    const uint x = canonical / RVX_SIDE;
    const uint z = canonical % RVX_SIDE;
    const uint x0 = min(x - x % RVX_CELL_STEP, RVX_SIDE - 1 - RVX_CELL_STEP);
    const uint z0 = min(z - z % RVX_CELL_STEP, RVX_SIDE - 1 - RVX_CELL_STEP);
    const uint first = x0 * RVX_SIDE + z0;
    const uint row = RVX_CELL_STEP * RVX_SIDE;
    const float4 a = Secondary[first];
    const float4 b = Secondary[first + row];
    const float4 c = Secondary[first + RVX_CELL_STEP];
    const float4 d = Secondary[first + row + RVX_CELL_STEP];
    const float4 center = Secondary[first + row / 2 + RVX_CELL_STEP / 2];
    if (!ValidSite(a) || !ValidSite(b) || !ValidSite(c) || !ValidSite(d) || !ValidSite(center))
        return RVX_INVALID;

    const float low = min(min(a.x, b.x), min(c.x, d.x));
    const float high = max(max(a.x, b.x), max(c.x, d.x));
    precise float predicted = (a.x + b.x + c.x + d.x) * 0.25;
    const float contrastLimit = low * 1.25;
    const float residual = abs(predicted - center.x);
    if (!Finite(contrastLimit) || !Finite(predicted) || !Finite(residual))
        return RVX_INVALID;
    if (high > contrastLimit || residual > 0.015 * center.x)
        return RVX_TRACE;

    const float u = float(x - x0) / RVX_CELL_STEP;
    const float v = float(z - z0) / RVX_CELL_STEP;
    const float interpolated = Blend(Blend(a.x, b.x, u), Blend(c.x, d.x, u), v);
    return Finite(interpolated) && interpolated >= 0.0 ? interpolated : RVX_INVALID;
}

uint PackedIndex(uint order)
{
    return 1 + order - RVX_ANCHORS;
}

uint CanonicalIndex(uint order)
{
    const uint index = Settings.z != 0 ? PackedIndex(order) : 1 + order;
    return uint(Secondary[index].w);
}

// Primary holds lamp plus ordered positions. Secondary holds the compacted
// list, the completed anchors, or a dummy input during the anchor slices.
[numthreads(32, 1, 1)]
void PlanProbeSites(uint lane : SV_GroupIndex)
{
    if (lane == 0)
        Output[0] = Primary[0];
    if (lane >= Settings.y)
        return;
    const uint order = Settings.x + lane;
    if (Settings.w != 0 && Secondary[0].x <= float(Settings.y))
    {
        // A short or empty list belongs to the ordinary final batch.
        // Mode 6 interprets zero as an interpolant and traces no rays.
        Output[1 + lane] = 0.0;
        return;
    }
    if (Settings.z != 0)
    {
        const float4 job = Secondary[PackedIndex(order)];
        Output[1 + lane] = float4(Primary[1 + uint(job.x)].xyz, job.y);
        return;
    }
    const float4 site = Primary[1 + order];
    const float decision = order < RVX_ANCHORS ? RVX_TRACE : PlanSite(uint(site.w));
    Output[1 + lane] = float4(site.xyz, decision);
}

groupshared uint s_prefix[RVX_CLASSIFY_LANES];
groupshared uint s_traceCount;

// Primary holds ordered positions. Secondary holds the completed anchors.
// Reserve entry zero for the count. Preserve site order within both classes.
[numthreads(RVX_CLASSIFY_LANES, 1, 1)]
void CompactProbeSites(uint lane : SV_GroupIndex)
{
    const uint order = RVX_ANCHORS + lane;
    uint canonical = 0;
    float decision = RVX_INVALID;
    if (lane < RVX_REFINEMENTS)
    {
        canonical = uint(Primary[1 + order].w);
        decision = PlanSite(canonical);
    }
    const bool needsTrace = decision == RVX_TRACE;
    s_prefix[lane] = needsTrace ? 1u : 0u;
    GroupMemoryBarrierWithGroupSync();

    // Exclusive scan gives the trace rank. Subtract it from the source
    // index to obtain the rank among interpolated and invalid entries.
    for (uint stride = 1; stride < RVX_CLASSIFY_LANES; stride *= 2)
    {
        const uint right = (lane + 1) * (2 * stride) - 1;
        if (right < RVX_CLASSIFY_LANES)
            s_prefix[right] += s_prefix[right - stride];
        GroupMemoryBarrierWithGroupSync();
    }
    if (lane == 0)
    {
        s_traceCount = s_prefix[RVX_CLASSIFY_LANES - 1];
        s_prefix[RVX_CLASSIFY_LANES - 1] = 0;
        Output[0] = float4(s_traceCount, 0, 0, 0);
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = RVX_CLASSIFY_LANES / 2; stride > 0; stride /= 2)
    {
        const uint right = (lane + 1) * (2 * stride) - 1;
        if (right < RVX_CLASSIFY_LANES)
        {
            const uint leftPrefix = s_prefix[right - stride];
            s_prefix[right - stride] = s_prefix[right];
            s_prefix[right] += leftPrefix;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (lane < RVX_REFINEMENTS)
    {
        const uint prefix = s_prefix[lane];
        const uint index = needsTrace ? prefix : s_traceCount + lane - prefix;
        Output[1 + index] = float4(order, decision, 0, canonical);
    }
}

// The compacted list contains every refinement site exactly once. Commit
// interpolants immediately; mark unresolved and invalid sites separately.
[numthreads(RVX_CLASSIFY_LANES, 1, 1)]
void ScatterProbeSites(uint lane : SV_GroupIndex)
{
    if (lane >= RVX_REFINEMENTS)
        return;
    const float4 job = Primary[1 + lane];
    const float decision = job.y;
    float4 result = float4(0.0, 0.0, 1.0, RVX_TILES_PER_SITE);
    if (decision == RVX_TRACE)
        result = RVX_PENDING_RESULT;
    else if (Finite(decision) && decision >= 0.0)
        result = float4(decision, 0.0, 0.0, RVX_TILES_PER_SITE);
    Output[uint(job.w)] = result;
}

groupshared float s_radiance[RVX_REDUCTION_LANES];
groupshared uint2 s_counts[RVX_REDUCTION_LANES];

// Primary holds the current slice's tiles. Secondary maps ordered or
// compacted positions to canonical indices. Preserve entries outside this slice.
[numthreads(128, 1, 1)]
void ReduceProbeSites(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    // Uniform across the group. Preserve every cell on a short list.
    if (Settings.w != 0 && Secondary[0].x <= float(Settings.y))
        return;
    const uint first = group.x * RVX_TILES_PER_SITE;
    float radiance = 0.0;
    uint rays = 0;
    uint invalid = 0;
    for (uint i = lane; i < RVX_TILES_PER_SITE; i += RVX_REDUCTION_LANES)
    {
        const float2 tile = Primary[first + i].xy;
        const bool validRays = ValidRayCount(tile.y, RVX_MAX_TILE_RAYS);
        const bool validRadiance = Finite(tile.x) && tile.x >= 0.0;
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
    for (uint stride = RVX_REDUCTION_LANES / 2; stride > 0; stride /= 2)
    {
        if (lane < stride)
        {
            s_radiance[lane] += s_radiance[lane + stride];
            s_counts[lane] += s_counts[lane + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (lane == 0)
    {
        const uint canonical = CanonicalIndex(Settings.x + group.x);
        Output[canonical] = float4(s_radiance[0], s_counts[0], RVX_TILES_PER_SITE);
    }
}

groupshared uint s_invalid;
groupshared uint s_pending;

// Primary holds the qualified patch, or a dummy when unavailable. One
// thread group validates the whole patch before any site can be consumed.
[numthreads(512, 1, 1)]
void ResolveProbeSites(uint lane : SV_GroupIndex)
{
    if (lane == 0)
    {
        s_invalid = 0;
        s_pending = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    float4 result = float4(asfloat(Settings.y), 0.0, 1.0, 0.0);
    if (Settings.z != 0 && lane < RVX_SITES)
    {
        const float scale = asfloat(Settings.x);
        result = Primary[lane];
        const float scaled = result.x * scale;
        if (Settings.z == 3 && all(result == RVX_PENDING_RESULT))
            InterlockedAdd(s_pending, 1u);
        else if (!ValidSite(result) || !Finite(scale) || scale < 0.0 || !Finite(scaled))
            InterlockedOr(s_invalid, 1u);
        result.x = scaled;
    }
    GroupMemoryBarrierWithGroupSync();
    // Validation-only resolve on the last slice. Return the previous
    // fallback to consumers and emit only a scalar acceptance flag.
    if (lane == 0 && Settings.z == 2)
        Output[RVX_SITES] = float4(s_invalid == 0 ? 1.0 : 0.0, 0, 0, 0);
    if (lane == 0 && Settings.z == 3)
    {
        const float traceCount = Secondary[0].x;
        const bool countMatches = s_pending <= RVX_REFINEMENTS && traceCount == float(s_pending);
        Output[RVX_SITES] = float4(s_invalid == 0 && countMatches ? 1.0 + traceCount : 0.0, 0, 0, 0);
    }
    if (lane < RVX_SITES)
    {
        if (Settings.z != 1 || s_invalid != 0)
            result = float4(asfloat(Settings.y), 0.0, 1.0, 0.0);
        Output[lane] = result;
    }
}

// Fault-injection PSO for a real completed dispatch with unusable data.
[numthreads(1, 1, 1)]
void RejectProbeSites(uint3 group : SV_GroupID)
{
    const uint canonical = CanonicalIndex(Settings.x + group.x);
    Output[canonical] = float4(0.0, 0.0, 1.0, 1024.0);
}

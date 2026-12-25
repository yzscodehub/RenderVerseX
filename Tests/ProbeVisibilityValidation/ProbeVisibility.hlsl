// A fixed-room transport reference for the hardware-only probe qualification.
// No analytic divider, CPU visibility bits or reference lighting enter this shader.
RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<float4> Output : register(u1);
cbuffer ProbeConstants : register(b2)
{
    uint Mode;
    uint Columns;
    uint Rows;
    uint ReceiverOffset;
};
StructuredBuffer<float4> Input : register(t3);

struct Hit
{
    float distance;
};

[shader("miss")]
void ProbeMiss(inout Hit hit)
{
    hit.distance = -1.0;
}

[shader("closesthit")]
void ProbeClosestHit(inout Hit hit, BuiltInTriangleIntersectionAttributes attributes)
{
    hit.distance = RayTCurrent();
}

// Distances are in metres. Exclude only the two end surfaces of this segment.
float Segment(float3 start, float3 end)
{
    const float3 delta = end - start;
    const float span = length(delta);
    if (span <= 0.00002)
        return -1.0;
    RayDesc ray;
    ray.Origin = start;
    ray.Direction = delta / span;
    ray.TMin = 0.00001;
    ray.TMax = span - 0.00001;
    Hit hit;
    hit.distance = -1.0;
    TraceRay(Scene, RAY_FLAG_FORCE_OPAQUE, 255, 0, 1, 0, ray, hit);
    return hit.distance;
}

// Integrate an unclipped wall strip. DXR, not the reference quadrature,
// determines occlusion on both legs. The CPU reduces the columns per probe.
float4 IntegrateStrip(uint index)
{
    const float4 source = Input[0]; // xyz position, w intensity (cd)
    const float3 probe = Input[1 + index / Columns].xyz;
    const float stepX = 0.576 / Columns;
    const float stepY = 0.576 / Rows;
    const float wallZ = -3.63279891;
    const float x = source.x - 0.288 + (index % Columns + 0.5) * stepX;
    const float gap = source.z - wallZ;
    float4 sum = 0.0;
    for (uint i = 0; i < Rows; ++i)
    {
        const float y = source.y - 0.288 + (i + 0.5) * stepY;
        const float3 site = float3(x, y, wallZ);
        const float3 light = source.xyz - site;
        const float d2 = dot(light, light);
        const float fade = 1.0 - d2 / (0.34 * 0.34);
        if (fade <= 0.0)
            continue;
        sum.y += 1.0;
        if (Segment(source.xyz, site) >= 0.0)
            continue;
        sum.z += 1.0;
        if (Segment(probe, site) >= 0.0)
            continue;
        sum.w += 1.0;
        const float3 v = probe - site;
        const float r2 = dot(v, v);
        const float incident = source.w * fade * fade * gap * rsqrt(d2) / d2;
        const float transfer = max(v.y, 0.0) * max(v.z, 0.0) / (r2 * r2);
        // Wall response and downward ceiling response, applied once each.
        sum.x += incident * transfer * (0.1 * 0.578596 / (3.14159265 * 3.14159265))
            * stepX * stepY;
    }
    return sum;
}


// Compare directional distance moments to exact segment tests. Map a full
// sphere into equal-area bins (azimuth, vertical component). Rows is the
// number of substrata per axis, so the update uses 64 or 256 primary rays.
static const float RVX_TWO_PI = 6.28318530718;
static const float RVX_MOMENT_RANGE = 0.5;

float4 TraceBin(uint index)
{
    const float4 light = Input[0];
    const float3 site = Input[1 + index / 64].xyz;
    const uint2 cell = uint2(index % 8, (index / 8) % 8);
    float4 sums = 0.0;
    for (uint y = 0; y < Rows; ++y)
    {
        for (uint x = 0; x < Rows; ++x)
        {
            const float2 uv = (cell + (float2(x, y) + 0.5) / Rows) / 8.0;
            const float vertical = uv.y * 2.0 - 1.0;
            const float r = sqrt(saturate(1.0 - vertical * vertical));
            const float azimuth = RVX_TWO_PI * uv.x;
            const float3 direction = float3(cos(azimuth) * r, vertical, sin(azimuth) * r);
            const float t = Segment(site, site + direction * 8.0);
            const float distance = t < 0 ? 1.0 : saturate(t / RVX_MOMENT_RANGE);
            sums.xy += float2(distance, distance * distance);
            if (t < 0)
                continue;
            const float3 hit = site + direction * t;
            // Only the calibrated back wall reflects in this reference.
            if (abs(hit.z + 3.63279891) > 0.00001)
                continue;
            const float3 delta = light.xyz - hit;
            const float d2 = dot(delta, delta);
            const float fade = saturate(1.0 - d2 / (0.34 * 0.34));
            if (fade <= 0.0 || delta.z <= 0.0)
                continue;
            sums.w += 1.0;
            if (Segment(light.xyz, hit) < 0.0)
            {
                const float incoming = light.w * fade * fade * delta.z * rsqrt(d2) / d2;
                // Directional contribution to the downward cosine integral.
                sums.z += incoming * (0.1 / 3.14159265) * saturate(-vertical) * (2 * RVX_TWO_PI / 64);
            }
        }
    }
    return float4(sums.xyz / (Rows * Rows), sums.w);
}

bool Visible(float3 receiver, uint index)
{
    const float4 site = Input[index];
    if (site.w < 0.0)
        return false;
    if (Mode != 4)
        return Segment(receiver, site.xyz) < 0.0;
    const float3 v = receiver - site.xyz;
    const float d = length(v);
    if (d <= 0.00002)
        return true;
    if (d >= RVX_MOMENT_RANGE)
        return false;
    const float u = frac(atan2(v.z, v.x) / RVX_TWO_PI);
    const uint2 cell = min(uint2(float2(u, 0.5 * (1.0 + v.y / d)) * 8), 7u);
    const float2 moments = Input[Columns + 64 * index + cell.y * 8 + cell.x].xy;
    const float excess = d / RVX_MOMENT_RANGE - moments.x;
    // Chebyshev upper bound >= 0.5 is the deliberately simple candidate.
    const float variance = max(0.0, moments.y - moments.x * moments.x);
    return excess <= 0.0 || variance >= excess * excess;
}

float Interpolate(float x, float4 a, float4 b)
{
    return lerp(a.w, b.w, saturate((x - a.x) / (b.x - a.x)));
}

// A row contains two ordinary endpoints and up to two inset sites generated
// from the first hits observed when tracing the edge in each direction.
float3 GatherRow(float3 receiver, uint row, uint col, out uint mask)
{
    const uint first = 3 * row + col;
    const float4 a = Input[first];
    const float4 b = Input[first + 1];
    const bool left = Visible(receiver, first);
    const bool right = Visible(receiver, first + 1);
    mask = (left ? 1u : 0u) | (right ? 2u : 0u);
    float3 result = Interpolate(receiver.x, a, b).xxx;
    if (left && right)
        return result;
    if (!left && !right)
    {
        result.yz = -1.0;
        return result;
    }
    const float4 retained = left ? a : b;
    result.yz = retained.ww;
    const uint nearIndex = 9 + 2 * (2 * row + col) + (left ? 0 : 1);
    const float4 added = Input[nearIndex];
    if (added.w >= 0.0 && abs(added.x - retained.x) > 0.00001 &&
        Visible(receiver, nearIndex))
    {
        result.z = Interpolate(receiver.x, retained, added);
        mask |= 4u;
    }
    return result;
}


// Receiver-space control for discontinuities. The fixture supplies no
// blocker orientation, projected edge coordinate or analytic visibility.
static const float RVX_WALL_Z = -3.63279891;

bool OpenPath(float3 lamp, float3 receiver, float2 uv, inout uint rays)
{
    const float3 site = float3(uv, RVX_WALL_Z);
    ++rays;
    if (Segment(lamp, site) >= 0)
        return false;
    ++rays;
    return Segment(receiver, site) < 0;
}

float2 SplitInterval(float3 lamp, float3 receiver, float2 start, float2 axis, bool lowOpen, inout uint rays)
{
    float lo = 0;
    float hi = 1;
    for (uint step = 0; step < 14; ++step)
    {
        const float mid = 0.5 * (lo + hi);
        precise float2 endpoint = start + mid * axis;
        if (OpenPath(lamp, receiver, endpoint, rays) == lowOpen)
            lo = mid;
        else
            hi = mid;
    }
    const float cut = 0.5 * (lo + hi);
    return lowOpen ? float2(0, cut) : float2(cut, 1);
}

float4 IntegrateTile(uint index)
{
    const float4 lamp = Input[0];
    const float3 receiver = Input[1 + index / (Columns * Columns)].xyz;
    const float step = 0.576 / Columns;
    const uint2 cell = uint2(index % Columns, (index / Columns) % Columns);
    // The same tile is reached via several launch shapes. Preserve the
    // construction of visibility endpoints across contraction choices.
    precise float2 uv = lamp.xy - 0.288 + step * cell;
    precise float2 size = step.xx;
    const float gap = lamp.z - RVX_WALL_Z;
    const float radius2 = 0.34 * 0.34 - gap * gap;
    const float2 closest = max(abs(uv + 0.5 * size - lamp.xy) - 0.5 * size, 0);
    if (dot(closest, closest) >= radius2)
        return 0;

    uint rays = 0;
    const bool a = OpenPath(lamp.xyz, receiver, uv, rays);
    const bool b = OpenPath(lamp.xyz, receiver, uv + float2(step, 0), rays);
    const bool c = OpenPath(lamp.xyz, receiver, uv + float2(0, step), rays);
    const bool d = OpenPath(lamp.xyz, receiver, uv + size, rays);
    const bool mixed = a != b || a != c || a != d;
    if (!mixed && !a)
    {
        if (!OpenPath(lamp.xyz, receiver, uv + 0.5 * size, rays))
            return float4(0, rays, 0, 0);
    }
    // Axis-aligned cuts of the wall footprint can be located with a
    // one-dimensional search. Still check actual visibility at every sample.
    if (a == c && b == d && a != b)
    {
        const float2 interval = SplitInterval(lamp.xyz, receiver, uv + float2(0, step * 0.5),
                                               float2(step, 0), a, rays);
        uv.x += step * interval.x;
        size.x *= interval.y - interval.x;
    }
    else if (a == b && c == d && a != c)
    {
        const float2 interval = SplitInterval(lamp.xyz, receiver, uv + float2(step * 0.5, 0),
                                               float2(0, step), a, rays);
        uv.y += step * interval.x;
        size.y *= interval.y - interval.x;
    }
    const float2 farthest = abs(uv + size * 0.5 - lamp.xy) + size * 0.5;
    const bool rim = dot(farthest, farthest) >= radius2;
    const uint count = rim ? Rows : (mixed ? 4 : 2);
    float sum = 0;
    for (uint j = 0; j < count; ++j)
    {
        for (uint i = 0; i < count; ++i)
        {
            precise float2 q = uv + size * ((float2(i, j) + 0.5) / count);
            const float3 site = float3(q, RVX_WALL_Z);
            const float3 delta = lamp.xyz - site;
            const float d2 = dot(delta, delta);
            const float fade = 1 - d2 / (0.34 * 0.34);
            if (fade <= 0)
                continue;
            if (!OpenPath(lamp.xyz, receiver, q, rays))
                continue;
            const float3 v = receiver - site;
            const float r2 = dot(v, v);
            sum += lamp.w * fade * fade * gap * rsqrt(d2) / d2 * v.y * v.z / (r2 * r2);
        }
    }
    return float4(sum * size.x * size.y / (count * count) * (0.1 * 0.578596 / (3.14159265 * 3.14159265)),
                  rays, mixed ? 1.0 : 0.0, count * count);
}

[shader("raygeneration")]
void ProbeRayGen()
{
    const uint i = DispatchRaysIndex().x;
    if (Mode == 0)
    {
        const float3 a = Input[2*i].xyz;
        const float3 b = Input[2*i+1].xyz;
        const float distance = Segment(a, b);
        Output[i] = float4(distance, a + normalize(b - a) * distance);
    }
    else if (Mode == 1)
    {
        Output[i] = IntegrateStrip(i);
    }
    else if (Mode == 5)
    {
        Output[i] = IntegrateTile(i);
    }
    else if (Mode == 6)
    {
        const uint tilesPerSite = Columns * Columns;
        const float decision = Input[1 + i / tilesPerSite].w;
        if (decision == -1.0)
        {
            Output[i] = IntegrateTile(i);
        }
        else
        {
            // The reduction sees the interpolated result exactly once.
            // A negative radiance in tile zero poisons the entire site.
            const float value = decision >= 0.0 ? decision : -1.0;
            Output[i] = float4(i % tilesPerSite == 0 ? value : 0.0, 0.0, 0.0, 0.0);
        }
    }
    else if (Mode == 3)
    {
        Output[i] = TraceBin(i);
    }
    else
    {
        const float3 receiver = Input[ReceiverOffset + i].xyz;
        const uint col = receiver.x >= Input[1].x ? 1u : 0u;
        const uint row = receiver.z >= Input[3].z ? 1u : 0u;
        uint lo, hi;
        const float3 a = GatherRow(receiver, row, col, lo);
        const float3 b = GatherRow(receiver, row + 1, col, hi);
        const float z0 = Input[row * 3].z;
        const float z1 = Input[(row + 1) * 3].z;
        float3 value = lerp(a, b, saturate((receiver.z - z0) / (z1 - z0)));
        if (a.y < 0.0 || b.y < 0.0)
            value.yz = -1.0; // no cross-wall substitution when support is incomplete
        Output[i] = float4(value, float(lo | (hi << 3)));
    }
}

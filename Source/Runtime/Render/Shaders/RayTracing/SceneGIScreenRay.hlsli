#ifndef RVX_SCENE_GI_SCREEN_RAY_HLSLI
#define RVX_SCENE_GI_SCREEN_RAY_HLSLI

// The screen is a bounded proposal domain. Leaving it, seeing background,
// or running out of cells must continue with the original hardware ray.
static const uint RVX_SCREEN_MAX_CELLS = 24u;
static const float RVX_SCREEN_FAR = 1.5;
static const float RVX_SCREEN_SELF = 0.025;

struct RVXScreenHit
{
    uint2 pixel;
    float2 offset;
    float3 geometric;
    uint slot;
    uint materialRow;
    float t;
    float3 normal;
    float3 position;
};

float RVXScreenExit(float x, float dx, float w, float dw, float edge, int step)
{
    if (step == 0) return RVX_SCREEN_FAR;
    precise float denominator = dx - edge * dw;
    if (denominator * float(step) <= 0.0) return RVX_SCREEN_FAR;
    precise float t = (edge * w - x) / denominator;
    return min(t, RVX_SCREEN_FAR);
}

bool RVXScreenSurface(int2 p, out float4 world)
{
    world = 0.0;
    if (any(p < 0) || any(p >= int2(GIExtentSamplesSeed.xy))) return false;
    const float depth = GIDepth.Load(int3(p, 0));
    if (!(depth > 0.0 && depth < 1.0)) return false;
    const float2 uv = (float2(p) + 0.5) / float2(GIExtentSamplesSeed.xy);
    precise float4 v = mul(GIInverseViewProjection,
                           float4(uv * float2(2, -2) + float2(-1, 1), depth, 1.0));
    if (!all(isfinite(v)) || !(v.w > 1.e-6)) return false;
    world = float4(v.xyz, 1.0) / v.w;
    return all(isfinite(world));
}

float3 RVXScreenNormal(int2 pixel)
{
    const float2 a = GINormal.Load(int3(pixel, 0)).xy * 2.0 - 1.0;
    float3 n = float3(a, 1.0 - abs(a.x) - abs(a.y));
    if (n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) * float2(a.x >= 0.0 ? 1.0 : -1.0, a.y >= 0.0 ? 1.0 : -1.0);
    return normalize(n);
}

// Fit the intersection plane to the actual depth samples. A normal map
// may tilt shading by many degrees without changing geometric visibility.
bool RVXScreenPatch(int2 pixel, uint slot, float4 center, float3 shading, out float3 geometric,
                    out float residual, out float footprint)
{
    geometric = 0.0;
    residual = 0.0;
    footprint = 0.0;
    const int2 taps[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    float3 offsets[4];
    [unroll] for (uint i = 0; i < 4u; ++i)
    {
        const int2 q = pixel + taps[i];
        float4 adjacent;
        if (!RVXScreenSurface(q, adjacent)) return false;
        if (GIScreenIdentity.Load(int3(q, 0)) != slot ||
            GIReceiverResponse.Load(int3(q, 0)).a != 1.0 ||
            dot(shading, RVXScreenNormal(q)) < 0.98 ||
            abs(adjacent.w - center.w) > 0.006 * center.w)
            return false;
        offsets[i] = adjacent.xyz - center.xyz;
    }
    const float3 plane = cross(offsets[1] - offsets[0], offsets[3] - offsets[2]);
    const float length2 = dot(plane, plane);
    if (!isfinite(length2) || length2 <= 1.e-16) return false;
    const float3 eye = GICameraAndDistance.xyz - center.xyz;
    geometric = plane * (dot(plane, eye) < 0.0 ? -rsqrt(length2) : rsqrt(length2));
    const float gap = min(0.003, max(0.00025, 0.0001 * center.w));
    if (dot(geometric, shading) < 0.9 || dot(geometric, eye) < 0.2 * length(eye)) return false;
    [unroll] for (uint j = 0; j < 4u; ++j)
    {
        residual = max(residual, abs(dot(offsets[j], geometric)));
        footprint = max(footprint, length(offsets[j]));
    }
    return residual <= gap && isfinite(footprint);
}

// Rows after the material prefix are pairs of world-space AABB corners.
// Test the bounded camera-visible segment only. An uncertain interval or
// malformed row conservatively keeps the hardware query.
bool RVXScreenSegmentClear(float3 origin, float3 end, uint slotCount, uint rows)
{
    const float3 delta = end - origin;
    if (!all(isfinite(delta)) || rows < slotCount || ((rows - slotCount) & 1u) ||
        (rows - slotCount) > 512u) return false;
    [loop] for (uint k = slotCount; k < rows; k += 2u)
    {
        const uint4 a = GIScreenSlots[k], b = GIScreenSlots[k + 1u];
        const float3 lo = asfloat(a.xyz), hi = asfloat(b.xyz);
        if (!all(isfinite(lo)) || !all(isfinite(hi)) || any(lo > hi) || (a.w | b.w) != 0u) return false;
        float first = 0.0, last = 1.0;
        [unroll] for (uint axis = 0; axis < 3u; ++axis)
        {
            if (abs(delta[axis]) < 1.e-7)
            {
                // Outside at both ends on the same side also covers a
                // parallel segment. The exact face is part of the box.
                if (max(origin[axis], end[axis]) < lo[axis] ||
                    min(origin[axis], end[axis]) > hi[axis])
                    first = 2.0;
            }
            else
            {
                const float t0 = (lo[axis] - origin[axis]) / delta[axis];
                const float t1 = (hi[axis] - origin[axis]) / delta[axis];
                if (!isfinite(t0) || !isfinite(t1)) return false;
                first = max(first, min(t0, t1));
                last = min(last, max(t0, t1));
            }
        }
        if (first <= last) return false;
    }
    return true;
}

// A centre-depth test alone can skip the near side of a tilted surface.
// Use a conservative envelope of the neighbouring depth samples before
// advancing without a plane fit. Missing support is not a clear interval.
bool RVXScreenClearInterval(int2 p, float farDepth)
{
    const int2 taps[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    [unroll] for (uint i = 0; i < 4u; ++i)
    {
        float4 adjacent;
        if (!RVXScreenSurface(p + taps[i], adjacent) || adjacent.w <= farDepth) return false;
    }
    return true;
}

bool RVXTraceScreenFirst(float3 origin, float3 direction, out RVXScreenHit result)
{
    result = (RVXScreenHit)0;
    uint rows, stride;
    GIScreenSlots.GetDimensions(rows, stride);
    if (rows == 0u || stride != 16u) return false;
    const uint4 header = GIScreenSlots[0];
    if (header.x != 0x53434e32u || header.y == 0u || header.z != 0u ||
        header.w <= header.y || header.w > rows) return false;
    // Perspective projection has a view-dependent clip w. Use the same
    // jittered matrix pair as the primary ray under either depth convention.
    if (dot(GIScreenViewProjection[3].xyz, GIScreenViewProjection[3].xyz) < 1.e-6) return false;
    precise float4 ray = mul(GIScreenViewProjection, float4(origin, 1.0));
    precise float4 slope = mul(GIScreenViewProjection, float4(direction, 0.0));
    float entry = GIEnvironmentAndBias.z;
    precise float4 start = ray + slope * entry;
    if (!all(isfinite(start)) || !all(isfinite(slope)) || !(start.w > 0.0) ||
        !(start.z > 0.0 && start.z < start.w)) return false;
    const float2 size = float2(GIExtentSamplesSeed.xy);
    precise float2 firstUV = (start.xy / start.w) * float2(0.5, -0.5) + 0.5;
    if (any(firstUV <= 0.0) || any(firstUV >= 1.0)) return false;
    precise float2 derivative = (ray.xy * -slope.w + slope.xy * ray.w) * float2(1, -1);
    const int2 step = int2(sign(derivative));
    if (all(step == 0)) return false;
    int2 p = int2(firstUV * size);
    bool clearInterval = false;
    [loop] for (uint i = 0; i < RVX_SCREEN_MAX_CELLS; ++i)
    {
        float4 surface;
        if (!RVXScreenSurface(p, surface)) return false;
        const int2 face = p + int2(step.x > 0 ? 1 : 0, step.y > 0 ? 1 : 0);
        precise float2 edge = (float2(face) / size) * float2(2, -2) + float2(-1, 1);
        const float tx = RVXScreenExit(ray.x, slope.x, ray.w, slope.w, edge.x, step.x);
        const float ty = RVXScreenExit(ray.y, slope.y, ray.w, slope.w, edge.y, -step.y);
        const float exitT = min(tx, ty);
        if (!(exitT > entry)) return false;
        precise float4 end = ray + slope * exitT;
        if (!all(isfinite(end)) || !(end.w > 0.0 && end.z > 0.0 && end.z < end.w)) return false;
        const float z0 = ray.w + slope.w * entry;
        const float gap = max(0.0005, 0.00015 * surface.w);
        const float farDepth = max(z0, end.w) + gap;
        bool separated = false;
        if (farDepth < surface.w)
            separated = RVXScreenClearInterval(p, farDepth);
        if (separated)
            clearInterval = true;
        else
        {
            // Near the depth boundary a tilted plane can stay in front of
            // the segment for the entire cell. Continue only if all support
            // samples agree and both segment endpoints are on the clear side.
            if (GIReceiverResponse.Load(int3(p, 0)).a != 1.0) return false;
            const uint slot = GIScreenIdentity.Load(int3(p, 0));
            if (slot == 0u || slot >= header.w) return false;
            const uint4 mapping = GIScreenSlots[slot];
            if (mapping.x == 0xffffffffu || mapping.y != slot || mapping.w != 1u) return false;
            const float3 normal = RVXScreenNormal(p);
            float3 geometric;
            float residual, footprint;
            if (!RVXScreenPatch(p, slot, surface, normal, geometric, residual, footprint)) return false;
            precise float approach = -dot(direction, geometric);
            precise float distance = dot(origin - surface.xyz, geometric);
            precise float entering = distance - entry * approach;
            precise float leaving = distance - exitT * approach;
            const float slack = residual + max(0.0001, 0.00002 * surface.w);
            if (entering > slack && leaving > slack)
                clearInterval = true;
            else
            {
                if (!clearInterval || !(entering > 0.0 && leaving < 0.0) ||
                    !(approach >= 0.25 && dot(direction, normal) < -0.1)) return false;
                precise float t = distance / approach;
                // Stay at least four 2 mm origin biases away. At distance
                // keep up to three neighbouring sample spacings as support.
                const float self = clamp(3.0 * footprint, 0.008, RVX_SCREEN_SELF);
                if (!(t >= max(entry, self) && t < exitT)) return false;
                precise float3 position = origin + t * direction;
                if (!all(isfinite(position)) || length(position - surface.xyz) > min(0.02, 0.003 * surface.w) ||
                    !RVXScreenSegmentClear(origin, position, header.w, rows)) return false;
                precise float4 clip = ray + t * slope;
                precise float2 uv = (clip.xy / clip.w) * float2(0.5, -0.5) + 0.5;
                precise float2 fraction = uv * size - (float2(p) + 0.5);
                if (!all(isfinite(fraction)) || any(abs(fraction) > 0.5)) return false;
                result.pixel = uint2(p);
                result.offset = fraction;
                result.slot = slot;
                result.materialRow = mapping.x;
                result.t = t;
                result.normal = normal;
                result.geometric = geometric;
                result.position = position;
                return true;
            }
        }
        if (exitT >= RVX_SCREEN_FAR) return false;
        if (tx <= ty) p.x += step.x;
        if (ty <= tx) p.y += step.y;
        entry = exitT;
    }
    return false;
}

#endif

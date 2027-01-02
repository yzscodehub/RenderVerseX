#ifndef RVX_SCENE_GI_PROBE_SELECTION_HLSLI
#define RVX_SCENE_GI_PROBE_SELECTION_HLSLI

#include "SceneGIProbePlan.hlsli"

// The eligibility test is intentionally in homogeneous camera-relative
// coordinates. Its comparisons are squared, so adjacent lanes need neither a
// normalized normal nor a perspective reciprocal. Keep the order explicit at
// matrix cancellations and at the plane threshold.
struct RVXSceneGIProbeSurface
{
    float3 eye;
    float w;
    float3 normal;
    float normalSquared;
    float eyeSquared;
    uint material;
};

float RVXProbeDot(float3 a, float3 b)
{
    precise float2 xy = a.xy * b.xy;
    precise float sum = (xy.x + xy.y) + a.z * b.z;
    return sum;
}

float RVXProbeProjectRow(float4 row, float4 ndc)
{
    precise float projected = RVXProbeDot(row.xyz, ndc.xyz) + row.w * ndc.w;
    return projected;
}

float3 RVXProbePlaneNormal(float2 encoded)
{
    precise float2 xy = encoded * 2.0 - 1.0;
    precise float z = (1.0 - abs(xy.x)) - abs(xy.y);
    if (z < 0.0)
        xy = (1.0 - abs(xy.yx)) * float2(xy.x >= 0.0 ? 1.0 : -1.0, xy.y >= 0.0 ? 1.0 : -1.0);
    return float3(xy, z);
}

// The 8x8 group owns four complete cells plus a read-only one-pixel halo.
// Each input is unprojected once per group, including support for both
// participants' four-neighbour tests. A zero homogeneous weight denotes missing support.
groupshared RVXSceneGIProbeSurface RVXProbeSurfaces[100];
groupshared uint RVXProbeMasks[4];

RVXSceneGIProbeSurface RVXLoadSceneGIProbeSurface(int2 p)
{
    RVXSceneGIProbeSurface result = (RVXSceneGIProbeSurface)0;
    if (any(p < 0) || any(p >= int2(ExtentAndStep.xy))) return result;
    const int3 address = int3(p, 0);
    const float z = Depth.Load(address);
    const float4 response = Irradiance.Load(address); // t0 is the receiver in plan mode.
    const float2 encoded = Normal.Load(address).xy;
    const uint material = MaterialIdentity.Load(address);
    if (!(z > 0.0 && z < 1.0) || material == 0xffffffffu ||
        !all(isfinite(response)) || response.a != 1.0 ||
        any(response.rgb < 0.0) || any(response.rgb > 1.0) ||
        !all(isfinite(encoded)) || any(encoded < 0.0) || any(encoded > 1.0))
        return result;
    // Multiply the homogeneous coordinate by W*H instead of computing
    // two rounded pixel-center reciprocals. The common power of two keeps
    // the intermediate fourth powers well-scaled at the supported extents.
    const float2 size = float2(ExtentAndStep.xy);
    precise float2 center = (float2(p) * 2.0 + 1.0) - size;
    precise float area = size.x * size.y;
    precise float4 ndc = float4(center.x * size.y, -center.y * size.x, z * area, area) * (1.0 / 65536.0);
    // Subtract in the inverse matrix before projecting the pixel. A small
    // point separation can disappear if two large absolute positions are
    // rounded before subtraction. Use the same positive w as the original.
    const float4 wRow = ProbeInverseViewProjection[3];
    precise float w = RVXProbeProjectRow(wRow, ndc);
    if (!isfinite(w) || w <= 1.e-6 * ndc.w) return result;
    precise float4 rowX = ProbeCameraPosition.x * wRow - ProbeInverseViewProjection[0];
    precise float4 rowY = ProbeCameraPosition.y * wRow - ProbeInverseViewProjection[1];
    precise float4 rowZ = ProbeCameraPosition.z * wRow - ProbeInverseViewProjection[2];
    precise float3 eye = float3(RVXProbeProjectRow(rowX, ndc), RVXProbeProjectRow(rowY, ndc),
                                RVXProbeProjectRow(rowZ, ndc));
    const float3 normal = RVXProbePlaneNormal(encoded);
    const float eye2 = RVXProbeDot(eye, eye);
    const float normal2 = RVXProbeDot(normal, normal);
    const float facing = RVXProbeDot(normal, eye);
    precise float lhs = facing * facing;
    precise float rhs = (0.2 * 0.2 * normal2) * eye2;
    if (!isfinite(eye2) || !(eye2 > 0.0 && facing > 0.0 && lhs > rhs) || !isfinite(lhs))
        return result;
    result.eye = eye;
    result.w = w;
    result.normal = normal;
    result.eyeSquared = eye2;
    result.normalSquared = normal2;
    result.material = material;
    return result;
}

bool RVXCompatibleSceneGIProbe(RVXSceneGIProbeSurface receiver, uint index)
{
    const RVXSceneGIProbeSurface other = RVXProbeSurfaces[index];
    if (other.w <= 0.0 || other.material != receiver.material)
        return false;
    const float alignment = RVXProbeDot(receiver.normal, other.normal);
    precise float threshold = (0.98 * 0.98 * receiver.normalSquared) * other.normalSquared;
    precise float agreement = alignment * alignment;
    if (alignment <= 0.0 || agreement < threshold) return false;

    // Express both squared distances and squared displacement over the
    // same positive denominator (w1*w2)^2, without ever dividing by it.
    precise float a = receiver.w * receiver.w;
    precise float b = other.w * other.w;
    precise float denominator = a * b;
    precise float d1 = receiver.eyeSquared * b;
    precise float d2 = other.eyeSquared * a;
    if (!isfinite(denominator) || !isfinite(d1) || !isfinite(d2) || denominator <= 0.0)
        return false;
    const float scale2 = min(d1, d2);
    precise float farLimit = (1.005 * 1.005) * scale2;
    precise float span2 = min((0.40 * 0.40) * denominator, (0.005 * 0.005) * scale2);
    precise float plane2 = min((0.035 * 0.035) * denominator, (0.0006 * 0.0006) * scale2);
    precise float3 delta = receiver.eye * other.w - other.eye * receiver.w;
    const float p = RVXProbeDot(delta, receiver.normal);
    const float q = RVXProbeDot(delta, other.normal);
    precise float p2 = p * p;
    precise float q2 = q * q;
    precise float bound1 = plane2 * receiver.normalSquared;
    precise float bound2 = plane2 * other.normalSquared;
    return max(d1, d2) < farLimit && RVXProbeDot(delta, delta) < span2 &&
           p2 < bound1 && q2 < bound2;
}

uint RVXSceneGIProbeSurfaceIndex(uint2 p)
{
    return 11u + (p.x & 7u) + 10u * (p.y & 7u);
}

bool RVXCanShareSceneGIProbe(uint2 pixel, uint2 anchor)
{
    const uint center = RVXSceneGIProbeSurfaceIndex(pixel);
    const uint source = RVXSceneGIProbeSurfaceIndex(anchor);
    const RVXSceneGIProbeSurface receiver = RVXProbeSurfaces[center];
    if (receiver.w <= 0.0 || !RVXCompatibleSceneGIProbe(receiver, source))
        return false;
    // Material slots alone do not identify coplanar instances. Reject
    // discontinuous support around either side of the proposed reuse.
    const int steps[4] = {-1, 1, -10, 10};
    [loop] for (uint i = 0; i < 4u; ++i)
    {
        if (!RVXCompatibleSceneGIProbe(receiver, uint(int(center) + steps[i])) ||
            !RVXCompatibleSceneGIProbe(receiver, uint(int(source) + steps[i])))
            return false;
    }
    return true;
}

void RVXBuildSceneGIProbePlan(uint2 pixel)
{
    const uint2 local = pixel & 7u;
    const uint lane = local.x + 8u * local.y;
    const uint cell = (local.x >> 2u) + 2u * (local.y >> 2u);
    if (lane < 4u) RVXProbeMasks[lane] = 0u;
    for (uint i = lane; i < 100u; i += 64u)
    {
        const int2 p = int2(pixel - local) + int2(i % 10u, i / 10u) - 1;
        RVXProbeSurfaces[i] = RVXLoadSceneGIProbeSurface(p);
    }
    GroupMemoryBarrierWithGroupSync();
    const uint2 tile = pixel >> 2u;
    const uint seed = ExtentAndStep.z;
    const uint phase = RVXSceneGIProbePhase(tile, ExtentAndStep.xy, seed);
    const uint2 anchor = RVXSceneGIProbeAnchor(tile, phase);
    const uint bit = RVXSceneGIProbeBit(pixel);
    if ((RVXSceneGIProbeAllowed(tile, ExtentAndStep.xy, anchor, seed) & bit) != 0u &&
        RVXCanShareSceneGIProbe(pixel, anchor))
        InterlockedOr(RVXProbeMasks[cell], bit);
    GroupMemoryBarrierWithGroupSync();
    if (all((pixel & 3u) == 0u) && all(pixel < ExtentAndStep.xy))
        Output[tile] = RVXEncodeSceneGIProbePlan(RVXProbeMasks[cell], phase, seed);
}

#endif

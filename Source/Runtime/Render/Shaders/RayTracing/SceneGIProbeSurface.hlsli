#ifndef RVX_SCENE_PROBE_SURFACE_HLSLI
#define RVX_SCENE_PROBE_SURFACE_HLSLI

#include "SceneGIProbeGrid.hlsli"

Texture2D<float> ProbeDepth : register(t1);
Texture2D<float4> ProbeNormal : register(t2);
Texture2D<uint> ProbeIdentity : register(t3);
cbuffer ProbeConstants : register(b6)
{
    float4x4 ProbeInverse;
    float4 ProbeCamera;
    uint4 ProbeExtent; // width, height, directions, logical sample phase
    float4 ProbeJitter;
    float4x4 ProbePrevious;
    uint4 ProbePreviousValid;
};
RWByteAddressBuffer ProbeCounters : register(u8);

struct RVXGridSurface
{
    float3 position; // Relative to the current eye.
    float radius;
    float3 normal;
    uint material;
};

float RVXGridRow(float4 row, float4 v)
{
    precise float4 p = row * v;
    precise float sum = ((p.x + p.y) + p.z) + p.w;
    return sum;
}

float RVXGridOrderedDot(float3 a, float3 b)
{
    precise float3 v = a * b;
    precise float value = (v.x + v.y) + v.z;
    return value;
}

// The same grazing cutoff is applied in both kernels. Evaluate it before
// perspective division and normalization to avoid comparing two separately
// rounded square roots at a shared/non-shared decision boundary.
bool RVXGridFront(float3 projected, float3 normal)
{
    const float facing = RVXGridOrderedDot(-projected, normal);
    precise float lhs = facing * facing;
    precise float rhs = (0.12 * 0.12 * RVXGridOrderedDot(normal, normal)) *
                        RVXGridOrderedDot(projected, projected);
    return facing > 0.0 && isfinite(lhs) && isfinite(rhs) && lhs > rhs;
}

RVXGridSurface RVXGridRead(uint2 p)
{
    RVXGridSurface invalid = (RVXGridSurface)0;
    if (any(p >= ProbeExtent.xy)) return invalid;
    const int3 address = int3(p, 0);
    const float z = ProbeDepth.Load(address);
    precise float2 oct = ProbeNormal.Load(address).xy * 2 - 1;
    const uint slot = ProbeIdentity.Load(address);
    if (!(z > 0.0 && z < 1.0) || !all(isfinite(oct)) || any(abs(oct)>1.0) ||
        slot == 0u || slot == RVX_PROBE_INVALID_SLOT) return invalid;
    precise float2 center = float2(p) * 2.0 + 1.0 - float2(ProbeExtent.xy);
    precise float area = float(ProbeExtent.x) * float(ProbeExtent.y);
    precise float4 ndc = float4(center.x * ProbeExtent.y, -center.y * ProbeExtent.x,
                                z * area, area) * (1.0 / 65536.0);
    precise float w = RVXGridRow(ProbeInverse[3], ndc);
    if (!(w > 1.e-6 * ndc.w) || !isfinite(w)) return invalid;
    precise float3 projected;
    [unroll] for (uint i = 0; i < 3u; ++i)
    {
        precise float4 relative = ProbeInverse[i] - ProbeCamera[i] * ProbeInverse[3];
        projected[i] = RVXGridRow(relative, ndc);
    }
    precise float3 v = projected / w;
    precise float3 n = float3(oct, (1.0 - abs(oct.x)) - abs(oct.y));
    if (n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    RVXGridSurface result;
    result.material = slot;
    result.position = v;
    result.normal = normalize(n);
    result.radius = length(v);
    if (!(result.radius > 0.0) || !isfinite(result.radius) || !all(isfinite(result.normal)) ||
        !RVXGridFront(projected, n)) return invalid;
    return result;
}

bool RVXGridCompatible(RVXGridSurface a, RVXGridSurface b)
{
    if (!(a.radius > 0 && b.radius > 0) || a.material != b.material ||
        dot(a.normal, b.normal) < 0.85) return false;
    const float scale = min(a.radius, b.radius);
    const float3 d = a.position - b.position;
    const float span = min(0.55, 0.018 * scale);
    const float plane = min(0.045, 0.003 * scale);
    return dot(d,d) <= span * span &&
           max(abs(dot(d, a.normal)), abs(dot(d, b.normal))) < plane;
}
#endif

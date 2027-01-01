#include "SceneGIProbeSurface.hlsli"
#define RVX_SCENE_GI 1
#include "DiffuseGITransport.hlsli"
#include "SceneGIStorage.hlsli"

Texture2D<float4> ProbeAtlas : register(t0);
Texture2D<float4> ProbeResponse : register(t4);
Texture2D<uint4> ProbePlan : register(t5);
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> Resolved : register(u7);

// A group consumes the centre cell and at most eight adjacent probes.
// Cache the four actual directions once per probe, not once per receiver.
groupshared RVXGridSurface Anchors[9];
groupshared float4 Radiance[36];
groupshared float4 Directions[36];
groupshared uint2 Origins[9];
groupshared RVXProbeCell Primary;
groupshared uint PrimaryValid;
groupshared uint2 NeighbourMask[9];
groupshared uint Edges;

// A probe only represents its four-connected support set. Require a real
// bridge across a common edge before using any sample from another tile.
// A diagonal is never inferred from endpoints on opposite sides of a gap.
void RVXLinkEdge(uint2 tile, uint lane)
{
    const uint edge = lane >> 3u;
    const uint offset = lane & 7u;
    const uint neighbour = edge == 0u ? 1u : edge == 1u ? 3u : edge == 2u ? 5u : 7u;
    if (PrimaryValid == 0u || Primary.support == 0u || Anchors[neighbour].radius <= 0.0 ||
        Anchors[neighbour].material != Primary.material) return;
    const uint local = edge == 0u ? offset : edge == 1u ? offset * 8u :
                       edge == 2u ? offset * 8u + 7u : 56u + offset;
    const uint distant = local ^ ((edge == 0u || edge == 3u) ? 56u : 7u);
    if (RVXCellContains(Primary.fallback, local) ||
        RVXCellContains(NeighbourMask[neighbour], distant)) return;
    const uint2 p = RVXCellPixel(tile, local);
    const uint2 q = RVXCellPixel(Origins[neighbour] / 8u, distant);
    if (ProbeResponse.Load(int3(p, 0)).a != 1.0 || ProbeResponse.Load(int3(q, 0)).a != 1.0) return;
    const RVXGridSurface a = RVXGridRead(p);
    const RVXGridSurface b = RVXGridRead(q);
    if (a.material == Primary.material && RVXGridCompatible(a, b))
        InterlockedOr(Edges, 1u << neighbour);
}

bool RVXReadProbe(uint2 tile, RVXProbeCell cell, uint index)
{
    const uint2 anchor = RVXCellPixel(tile, cell.anchor);
    const RVXGridSurface surface = RVXGridRead(anchor);
    if (!(surface.radius > 0.0) || surface.material != cell.material ||
        ProbeResponse.Load(int3(anchor, 0)).a != 1.0) return false;
    const uint key = RVXGridHash(anchor.x + anchor.y * ProbeExtent.x);
    [unroll] for (uint k = 0; k < RVX_PROBE_DIRECTIONS; ++k)
    {
        const uint2 texel = RVXProbeTexel(tile, ProbeExtent.xy, k);
        const float4 value = ProbeAtlas.Load(int3(texel, 0));
        if (!all(isfinite(value)) || any(value.rgb < 0.0) || value.a == 0.0) return false;
        const float3 direction = RVX_ProgressiveDiffuseGIDirection(
            surface.normal, ProbeExtent.w * RVX_PROBE_DIRECTIONS + k, key, 0u);
        const float cosine = max(dot(surface.normal, direction), 0.10);
        Radiance[index * 4u + k] = value;
        Directions[index * 4u + k] = float4(direction, rcp(cosine));
    }
    Origins[index] = anchor;
    Anchors[index] = surface;
    return true;
}

void RVXRejectGather(uint2 p, uint reason)
{
    ProbeCounters.InterlockedAdd(188u, 1u);
    // First gather failure has its own word. The material error mask and
    // ray dispatch coordinate remain exclusively owned by the RT stage.
    const uint failure = ((reason + 1u) << 28u) | ((p.y * ProbeExtent.x + p.x) & 0x0fffffffu);
    uint prior;
    ProbeCounters.InterlockedCompareExchange(44u, 0u, failure, prior);
    Resolved[p] = float4(0, 0, 0, -1);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    const uint2 p = id.xy;
    const uint2 extent = ProbeExtent.xy;
    if (lane == 0u) Edges = 1u << 4u;
    if (lane < 9u && (lane == 4u || (lane & 1u) != 0u))
    {
        const int2 q = int2(group.xy) + int2(lane % 3u, lane / 3u) - 1;
        Anchors[lane] = (RVXGridSurface)0;
        if (all(q >= 0) && all(q < int2((extent + 7u) / 8u)))
        {
            RVXProbeCell cell;
            bool valid = RVXUnpackCell(ProbePlan.Load(int3(q, 0)), uint2(q), extent, ProbeExtent.w, cell);
            if (valid && cell.support > 0u)
            {
                valid = RVXReadProbe(uint2(q), cell, lane);
                NeighbourMask[lane] = cell.fallback;
            }
            if (lane == 4u)
            {
                Primary = cell;
                PrimaryValid = valid ? 1u : 0u;
                if (!valid) ProbeCounters.InterlockedAdd(188u, 1u);
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane < 32u) RVXLinkEdge(group.xy, lane);
    GroupMemoryBarrierWithGroupSync();
    if (any(p >= extent)) return;
    const float alpha = ProbeResponse.Load(int3(p, 0)).a;
    if (alpha == 0.0)
    {
        Resolved[p] = 0.0;
        return;
    }
    if (alpha != 1.0 || PrimaryValid != 1u)
    {
        RVXRejectGather(p, 0u);
        return;
    }
    const bool fallback = RVXCellContains(Primary.fallback, lane);
    const uint direct = WaveActiveCountBits(fallback);
    const uint gathered = WaveActiveCountBits(!fallback);
    if (WaveIsFirstLane())
    {
        ProbeCounters.InterlockedAdd(164u, gathered);
        ProbeCounters.InterlockedAdd(168u, direct);
    }
    if (fallback)
    {
        const float4 exact = ProbeAtlas.Load(int3(p, 0));
        if (exact.a != 1.0 || !all(isfinite(exact)) || any(exact.rgb < 0.0))
            RVXRejectGather(p, 1u);
        else
            Resolved[p] = exact;
        return;
    }
    const RVXGridSurface receiver = RVXGridRead(p);
    if (Primary.support == 0u || receiver.material != Primary.material ||
        !(receiver.radius > 0.0 && Anchors[4].radius > 0.0))
    {
        RVXRejectGather(p, receiver.radius <= 0.0 ? 2u :
                        (receiver.material != Primary.material ? 3u : 4u));
        return;
    }
    float3 incoming = 0.0;
    float weightSum = 0.0;
    [loop] for (uint i = 0; i < 9u; ++i)
    {
        if ((Edges & (1u << i)) == 0u) continue;
        const RVXGridSurface source = Anchors[i];
        if (i != 4u && !RVXGridCompatible(receiver, source)) continue;
        // Fallback was settled before ray generation. Hit distance may
        // attenuate a neighbour, but never remove the last source.
        const float2 pixelDelta = float2(p) - float2(Origins[i]);
        const float spread = length(receiver.position - source.position);
        const float agreement = saturate(dot(source.normal, receiver.normal));
        const float spatial = exp2(-dot(pixelDelta, pixelDelta) * (1.0 / 40.0)) *
                              pow(agreement, 8.0);
        [unroll] for (uint k = 0; k < RVX_PROBE_DIRECTIONS; ++k)
        {
            const float4 light = Radiance[4u*i + k];
            const float4 dir = Directions[4u*i + k];
            if (i != 4u && light.a < 0.0) continue;
            const float cosine = agreement >= 0.999999 ? 1.0 :
                                 clamp(dot(dir.xyz, receiver.normal) * dir.w, 0.0, 2.0);
            const float visibility = saturate(1.0 - spread / max(0.001, abs(light.a)));
            const float weight = i == 4u ? max(0.10, spatial * cosine * max(0.4, visibility))
                                          : spatial * cosine * visibility;
            incoming += light.rgb * weight;
            weightSum += weight;
        }
    }
    const float3 estimate = incoming / max(weightSum, 1.e-8);
    if (!(weightSum > 0.0) || !all(isfinite(estimate)) || any(estimate < 0.0) || any(estimate > 65504.0))
        RVXRejectGather(p, 5u);
    else
        Resolved[p] = float4(RVXRoundSceneGIStorage(estimate), 1.0);
}

#include "../Include/SurfaceMaterial.hlsli"
#include "SceneGIProbeSurface.hlsli"

Texture2D<float4> ProbeResponse : register(t0);
Texture2D<float2> ProbeVelocity : register(t4);
StructuredBuffer<MaterialParameterData> ProbeMaterials : register(t5);
[[vk::image_format("rgba32ui")]]
RWTexture2D<uint4> ProbePlan : register(u7);

groupshared RVXGridSurface Surfaces[64];
groupshared uint Masks[10]; // receiver bits, then four candidate components
groupshared uint2 Regions[4];
groupshared RVXProbeCell Observed;

bool RVXGridStaticMotion(uint2 p, float3 position)
{
    const float2 velocity = ProbeVelocity.Load(int3(p, 0));
    if (!all(isfinite(velocity))) return false;
    const float2 size = float2(ProbeExtent.xy);
    const float2 measured = velocity * float2(0.5, -0.5) * size;
    float2 prediction = (ProbeJitter.xy - ProbeJitter.zw) * float2(-1, 1);
    if (ProbePreviousValid.x != 0u)
    {
        const float4 previous = mul(ProbePrevious, float4(position + ProbeCamera.xyz, 1.0));
        if (!all(isfinite(previous)) || previous.w <= 1.e-6) return false;
        const float2 uv = previous.xy / previous.w * float2(0.5, -0.5) + 0.5;
        if (any(uv <= 0) || any(uv >= 1)) return false;
        // Both values include the raster jitter. Comparing the two motion
        // vectors directly cancels it without rejecting a translating camera.
        prediction = float2(p) + 0.5 - uv * size;
    }
    return all(abs(prediction - measured) < 0.75);
}

#if RVX_SCENE_GI_ADAPTIVE
#include "SceneGIAdaptiveGroups.hlsli"
#endif

// A tested cutout can participate only in a locally filled patch. The
// four real neighbours are required even across the tile boundary. Unknown
// coverage or local deformation keeps the receiver on its own ray.
bool RVXGridMaskedInterior(uint2 p, RVXGridSurface center)
{
    if (any(p == 0u) || any(p + 1u >= ProbeExtent.xy)) return false;
    const int2 taps[4] = {int2(-1, 0),int2(1, 0),int2(0,-1),int2(0,1)};
    [loop] for (uint i = 0; i < 4u; ++i)
    {
        const uint2 q = uint2(int2(p) + taps[i]);
        if (ProbeResponse.Load(int3(q, 0)).a != 1.0) return false;
        const RVXGridSurface neighbour = RVXGridRead(q);
        if (!RVXGridCompatible(center, neighbour) ||
            dot(center.normal, neighbour.normal) < 0.965 ||
            !RVXGridStaticMotion(q, neighbour.position)) return false;
        const float3 d = neighbour.position - center.position;
        const float plane = min(0.015, 0.001 * min(center.radius, neighbour.radius));
        if (max(abs(dot(d, center.normal)), abs(dot(d, neighbour.normal))) >= plane)
            return false;
    }
    return true;
}

uint RVXGridMaterialReason(uint2 p, RVXGridSurface surface)
{
    const uint slot = surface.material;
    uint count, stride;
    ProbeMaterials.GetDimensions(count, stride);
    if (slot == 0u || slot >= count) return 3u;
    const MaterialParameterData m = ProbeMaterials[slot];
    if (m.MaterialTableIndex != slot) return 3u;
    if (m.AlphaMode == MATERIAL_ALPHA_MASK || m.BlendMode == MATERIAL_BLEND_MASKED)
    {
        if (m.AlphaMode != MATERIAL_ALPHA_MASK || m.BlendMode != MATERIAL_BLEND_MASKED ||
            !(m.TextureFlags & MATERIAL_TEXTURE_BASE_COLOR) ||
            m.ShadingModel != MATERIAL_SHADING_MODEL_STANDARD_LIT ||
            m.Workflow != MATERIAL_WORKFLOW_METALLIC_ROUGHNESS || m.ThinTransmissionParams.x != 0.0)
            return 2u;
        return RVXGridMaskedInterior(p, surface) ? 9u : 2u;
    }
    const bool ordinary = m.AlphaMode == MATERIAL_ALPHA_OPAQUE && m.BlendMode == MATERIAL_BLEND_OPAQUE &&
        m.ShadingModel == MATERIAL_SHADING_MODEL_STANDARD_LIT &&
        m.Workflow == MATERIAL_WORKFLOW_METALLIC_ROUGHNESS && m.ThinTransmissionParams.x == 0.0;
    return ordinary ? 9u : 3u;
}

// Grow along the four cardinal directions only. A winding patch that is
// not reached within this budget keeps its own path.
uint2 RVXGridConnected(uint2 allowed, uint anchor)
{
    uint2 live = 0;
    live[anchor >> 5u] = 1u << (anchor & 31u);
    live &= allowed;
    [loop] for (uint i = 0; i < 14u; ++i)
    {
        uint2 next = live | ((live & 0xfefefefeu) >> 1u) | ((live & 0x7f7f7f7fu) << 1u);
        next |= (live >> 8u) | (live << 8u) | uint2(live.y << 24u, live.x >> 24u);
        next &= allowed;
        if (all(next == live)) break;
        live = next;
    }
    return live;
}

uint RVXGridCandidate(uint rotation, uint candidate)
{
    // Four spatial strata, permuted before tie breaking. Across each
    // aligned 64-frame block every lane gets a turn as first candidate.
    return rotation ^ ((candidate & 1u) * 4u) ^ ((candidate & 2u) * 16u);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    const uint2 tile = group.xy;
    const uint2 p = id.xy;
    const uint2 size = ProbeExtent.xy;
    const uint word = lane >> 5u;
    const uint bit = 1u << (lane & 31u);
    if (lane < 10u) Masks[lane] = 0u;
    RVXGridSurface surface = (RVXGridSurface)0;
    bool receiver = false;
    uint reason = 0u;
    uint bytes;
    ProbeCounters.GetDimensions(bytes);
#if RVX_SCENE_GI_ADAPTIVE
    uint2 previousSize, nextSize, planSize;
    AdaptivePrevious.GetDimensions(previousSize.x, previousSize.y);
    AdaptiveCurrent.GetDimensions(nextSize.x, nextSize.y);
    ProbePlan.GetDimensions(planSize.x, planSize.y);
    const uint2 tiles = (size + 7u) >> 3u;
    if (any(previousSize != (size + 1u) / 2u) || any(nextSize != previousSize) ||
        any(planSize != tiles * uint2(1,2)) ||
        (bytes != RVX_ADAPTIVE_HEADER && bytes != RVX_ADAPTIVE_HEADER + tiles.x * tiles.y * RVX_ADAPTIVE_TILE_BYTES) ||
        (ProbePreviousValid.y != RVX_ADAPTIVE_OBSERVE && ProbePreviousValid.y != RVX_ADAPTIVE_REUSE))
    {
        if (lane == 0u && bytes >= 192u) ProbeCounters.InterlockedAdd(188u, 1u);
        return;
    }
    AdaptiveSurfaces[lane] = (RVXGridSurface)0;
#else
    const bool observing = bytes == 232u;
#endif
    if (all(p < size))
    {
        const float4 response = ProbeResponse.Load(int3(p, 0));
        receiver = response.a == 1.0;
        if (!all(isfinite(response)) || (response.a != 0.0 && !receiver) ||
            any(response.rgb < 0.0) || any(response.rgb > 1.0))
            ProbeCounters.InterlockedAdd(188u, 1u);
        if (receiver && all(tile * 8u + 7u < size))
        {
            surface = RVXGridRead(p);
#if RVX_SCENE_GI_ADAPTIVE
            AdaptiveSurfaces[lane] = surface;
#endif
            reason = 1u;
            if (surface.radius > 0.0)
            {
                reason = RVXGridMaterialReason(p, surface);
                if (reason == 9u && !RVXGridStaticMotion(p, surface.position)) reason = 4u;
                if (reason != 9u) surface.radius = 0.0;
            }
        }
    }
    Surfaces[lane] = surface;
    GroupMemoryBarrierWithGroupSync();
    const uint tileId = RVXCellIndex(tile, size);
    const uint rotation = (ProbeExtent.w ^ RVXGridHash(tileId ^ ((ProbeExtent.w >> 6u) * 0x9e3779b9u))) & 63u;
    if (receiver) InterlockedOr(Masks[word], bit);
    if (surface.radius > 0.0)
    {
        [unroll] for (uint c = 0; c < 4u; ++c)
        {
            const uint candidate = RVXGridCandidate(rotation, c);
            if (RVXGridCompatible(surface, Surfaces[candidate]))
                InterlockedOr(Masks[2u + 2u*c + word], bit);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane < 4u)
        Regions[lane] = RVXGridConnected(uint2(Masks[2u + lane*2u], Masks[3u + lane*2u]),
                                         RVXGridCandidate(rotation, lane));
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0u)
    {
        RVXProbeCell cell = (RVXProbeCell)0;
        cell.fallback = uint2(Masks[0], Masks[1]);
        cell.receivers = RVXCellCount(cell.fallback);
        cell.material = RVX_PROBE_INVALID_SLOT;
        uint2 supported = 0u;
        [unroll] for (uint c = 0; c < 4u; ++c)
        {
            const uint score = RVXCellCount(Regions[c]);
            if (score >= RVX_PROBE_DIRECTIONS && score > cell.support)
            {
                cell.support = score;
                cell.anchor = RVXGridCandidate(rotation, c);
                cell.material = Surfaces[cell.anchor].material;
                supported = Regions[c];
            }
        }
        cell.fallback &= ~supported;
        ProbePlan[tile] = RVXPackCell(tile, size, ProbeExtent.w, cell);
        ProbeCounters.InterlockedAdd(160u, RVXCellCount(cell.fallback));
        ProbeCounters.InterlockedAdd(180u, cell.support != 0u ? 1u : 0u);
        ProbeCounters.InterlockedAdd(184u, cell.receivers);
#if RVX_SCENE_GI_ADAPTIVE
        Observed = cell;
#else
        if (observing)
        {
            Observed = cell;
            if (all(tile == 0u)) ProbeCounters.Store(228u, 0x47524a31u);
        }
#endif
    }
#if RVX_SCENE_GI_ADAPTIVE
    GroupMemoryBarrierWithGroupSync();
    RVXWriteAdaptivePlan(tile, lane, bytes);
#else
    // Only explicit colour observations have these extra ten words. The
    // trace and timed plan still publish the same 192-byte core evidence.
    if (observing)
    {
        GroupMemoryBarrierWithGroupSync();
        if (receiver && RVXCellContains(Observed.fallback, lane))
        {
            if (reason == 9u)
            {
                if (!Observed.support) reason = 5u;
                else if (surface.material != Observed.material) reason = 6u;
                else if (!RVXGridCompatible(surface, Surfaces[Observed.anchor])) reason = 7u;
                else reason = 8u;
            }
            ProbeCounters.InterlockedAdd(192u + 4u * reason, 1u);
        }
    }
#endif
}

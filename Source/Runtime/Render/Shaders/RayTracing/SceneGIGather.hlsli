#ifndef RVX_SCENE_GI_GATHER_HLSLI
#define RVX_SCENE_GI_GATHER_HLSLI

// Opt-in for isolated schedule studies. The default catalog retains
// the measured baseline until the variant improves both APIs.
#ifndef RVX_SCENE_GI_PARALLEL_FALLBACK
#define RVX_SCENE_GI_PARALLEL_FALLBACK 0
#endif
#if RVX_SCENE_GI_PARALLEL_FALLBACK
#include "SceneGIFallback.hlsli"
#endif

struct RVXProbeWork
{
    uint rays;
    uint hits;
    uint transmission;
    uint invalid;
    uint backfaces;
    GIPointLightSamples lights;
};

// The same ray, material, light selection, visibility, volume and exposure
// rules as the original scene program. Only the source receiver and the
// number of cosine directions launched from it change.
float4 RVXTraceProbeDirection(uint2 pixel, uint sequence, bool directional,
                              inout RVXProbeWork work)
{
    const int3 address = int3(pixel, 0);
    const float depth = GIDepth.Load(address);
    float2 oct = GINormal.Load(address).xy * 2.0 - 1.0;
    float3 n = float3(oct, 1.0 - abs(oct.x) - abs(oct.y));
    if (n.z < 0) n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0 ? 1 : -1, n.y >= 0 ? 1 : -1);
    n = normalize(n);
#if RVX_SCENE_GI_ORDERED_MATH
    precise float2 uv = (float2(pixel) + 0.5) / float2(GIExtentSamplesSeed.xy);
    const float4 world = GISceneUnproject(uv, depth);
#else
    const float2 uv = (float2(pixel) + 0.5) / float2(GIExtentSamplesSeed.xy);
    const float4 world = mul(GIInverseViewProjection, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
#endif
    const float3 position = world.xyz / world.w;
    const float3 origin = position + n * GIEnvironmentAndBias.y;
    if (!all(isfinite(origin)) || !all(isfinite(n)) || GIReceiverResponse.Load(address).a != 1.0)
    {
        ++work.invalid;
        GIInvalid(GI_INVALID_PROBE_PLAN);
        return float4(0, 0, 0, -1);
    }
    if (dot(n, GICameraAndDistance.xyz - position) < 0.0) ++work.backfaces;
    const uint key = GIHash(pixel.x + pixel.y * GIExtentSamplesSeed.x);
    const float3 dir = RVX_ProgressiveDiffuseGIDirection(n, sequence, key, 0u);
    bool valid = true;
    float firstDistance;
    const float3 incoming = GITraceIncident(origin, dir, sequence, key, true, work.lights, valid,
                                            work.rays, work.hits, work.transmission, firstDistance);
    float3 irradiance = incoming * RVX_DIFFUSE_GI_PI * RVXExposureProducerScale(GIExposure[0]);
    const float peak = RVXTransportPeak(irradiance);
    if (isfinite(peak) && peak > 65504.0) GIDiagnostics.InterlockedMax(104u, asuint(peak));
    irradiance *= RVX_SCENE_GI_STORAGE_SCALE;
    if (!valid || !RVX_IsDiffuseGIRadiance(irradiance) || any(irradiance > 65504.0) ||
        (directional && (!isfinite(firstDistance) || firstDistance == 0.0)))
    {
        ++work.invalid;
        GIInvalid(128u);
        return float4(0, 0, 0, -1);
    }
    return float4(RVXRoundSceneGIStorage(irradiance), directional ? firstDistance : 1.0);
}

void RVXProbeAdd(uint offset, uint value)
{
    const uint total = WaveActiveSum(value);
    if (WaveIsFirstLane() && total != 0u) GIDiagnostics.InterlockedAdd(offset, total);
}

void RVXProbeMax(uint offset, uint value)
{
    const uint peak = WaveActiveMax(value);
    if (WaveIsFirstLane()) GIDiagnostics.InterlockedMax(offset, peak);
}

void RVXTraceProbeCell()
{
    const uint2 dispatch = DispatchRaysDimensions().xy;
    const uint2 id = DispatchRaysIndex().xy;
    const uint2 extent = GIExtentSamplesSeed.xy;
    const uint2 grid = (extent + 7u) >> 3u;
    const uint2 tile = uint2(id.x >> 2u, id.y);
    const uint lane = id.x & 3u;
    const uint seed = GIExtentSamplesSeed.w;
    uint2 actual, materialSize, outputSize;
    GIProbePlan.GetDimensions(actual.x, actual.y);
    GIProbeIdentity.GetDimensions(materialSize.x, materialSize.y);
    GIOutput.GetDimensions(outputSize.x, outputSize.y);
#if RVX_SCENE_GI_ADAPTIVE
    if (any(extent == 0u) || any(dispatch != grid * uint2(4, 1)) || any(actual != grid * uint2(1, 2)) ||
#else
    if (any(extent == 0u) || any(dispatch != grid * uint2(4, 1)) || any(actual != grid) ||
#endif
        any(materialSize != extent) || any(outputSize != RVXProbeAtlasExtent(extent)) ||
        !GIValidatePointLights() || !RVXExposureStateIsValid(GIExposure[0]))
    {
        if (all(id == 0u))
        {
            GIInvalid(GI_INVALID_PROBE_PLAN);
            GIDiagnostics.InterlockedAdd(4u, 1u);
        }
        return;
    }
    if (all(id == 0u))
    {
        GIDiagnostics.Store3(GI_POINT_HEADER_OFFSET, GIPointLightHeader.xyz);
        GIDiagnostics.Store3(72u, GISceneLightCounts());
#if RVX_SCENE_GI_ADAPTIVE
        GIDiagnostics.Store(100u, GISceneLimits.x | (GISceneLimits.y << 8u) | (GISceneLimits.z << 24u));
        GIDiagnostics.Store4(192u, GIAdaptiveControl);
#elif RVX_SCENE_GI_RADIANCE_CACHE
        GIDiagnostics.Store(100u, GISceneLimits.x | (GISceneLimits.y << 8u) | (GISceneLimits.z << 24u));
        RVXRadianceBegin();
#else
        GIDiagnostics.Store(100u, GISceneLimits.x | (GISceneLimits.y << 8u) | (GISceneLimits.z << 16u));
#endif
#if RVX_SCENE_GI_SURFACE_CACHE
        RVXSurfaceBegin();
#endif
        GIDiagnostics.Store(128u, RVX_PROBE_GRID_TAG);
        GIDiagnostics.Store4(132u, uint4(extent, dispatch));
    }
    RVXProbeCell cell;
    if (!RVXUnpackCell(GIProbePlan.Load(int3(tile, 0)), tile, extent, seed, cell))
    {
        if (lane == 0u) GIDiagnostics.InterlockedAdd(188u, 1u);
        return;
    }
#if RVX_SCENE_GI_ADAPTIVE
    const uint tileId = RVXCellIndex(tile, extent);
    uint4 adaptive = GIProbePlan.Load(int3(tile + uint2(0, grid.y), 0));
    if (!RVXAdaptivePlanValid(GIProbePlan.Load(int3(tile, 0)), adaptive, tile, extent, seed) ||
        (adaptive.x != 0u && all(GIAdaptiveControl.zw == 0u)))
    {
        if (lane == 0u)
        {
            GIDiagnostics.InterlockedAdd(264u, 1u);
            GIDiagnostics.InterlockedAdd(188u, 1u);
        }
        // The original plane is still valid. Populate every referenced
        // texel so the downstream gather never reads an unwritten atlas.
        adaptive.xy = 0u;
    }
    uint counterBytes;
    GIDiagnostics.GetDimensions(counterBytes);
    uint omitted = 0u;
    uint contacts = 0u, variance = 0u, safe = 0u, safeMasked = 0u;
#endif
    RVXProbeWork work = (RVXProbeWork)0;
    const bool activeProbe = cell.support != 0u;
    if (activeProbe)
    {
        const uint2 source = RVXCellPixel(tile, cell.anchor);
        if (GIProbeIdentity.Load(int3(source, 0)) != cell.material)
        {
            GIDiagnostics.InterlockedAdd(188u, 1u);
            return;
        }
        const uint2 dst = RVXProbeTexel(tile, extent, lane);
        GIOutput[dst] = RVXTraceProbeDirection(source, seed * RVX_PROBE_DIRECTIONS + lane, true, work);
    }
    const uint probeRays = work.rays;

#if RVX_SCENE_GI_PARALLEL_FALLBACK
    // Each lane visits only its own ranks in the same order as before.
    // A full tile takes 16 loop iterations per lane, with no idle ranks.
    uint2 pending = RVXFallbackLane(cell.fallback, lane);
#else
    // Each set bit has exactly one writer: rank modulo four. No ray reads
    // the atlas within this dispatch. The following gather owns all reads.
    uint2 pending = cell.fallback;
    uint rank = 0u;
#endif
    uint fallback = 0u;
    [loop] while (any(pending != 0u))
    {
#if RVX_SCENE_GI_PARALLEL_FALLBACK
        const uint2 target = RVXCellPixel(tile, RVXTakeFallback(pending));
#else
        const uint word = pending.x != 0u ? 0u : 1u;
        const uint local = firstbitlow(pending[word]) + word * 32u;
        pending[word] &= pending[word] - 1u;
        if (((rank++) & 3u) != lane) continue;
        const uint2 target = RVXCellPixel(tile, local);
#endif
#if RVX_SCENE_GI_ADAPTIVE
        // A full fallback group has a single writer. Non-members keep
        // their own original source, order and seed. No UAV read is needed.
        const uint index = RVXCellLane(target);
        const uint q = RVXAdaptiveQuad(index);
        const bool grouped = (adaptive.x & (1u << q)) != 0u;
        if (grouped && index != RVXAdaptiveBase(q)) continue;
        const uint diagonal = RVXAdaptiveOrientation(tileId, q, seed);
        const uint before = work.transmission + work.lights.boundaries;
        const uint invalidBefore = work.invalid;
        float4 first = 0.0;
        [loop] for (uint j = 0u; j < (grouped ? 4u : 1u); ++j)
        {
            const uint2 p = grouped ? RVXCellPixel(tile, RVXAdaptiveLane(q, diagonal, j)) : target;
            const float4 measured = RVXTraceProbeDirection(p, seed, grouped && j < 2u, work);
            ++fallback;
            GIOutput[p] = float4(measured.rgb, work.invalid == invalidBefore ? 1.0 : -1.0);
            if (j == 0u) first = measured;
            if (j != 1u) continue;
            const bool blocked = work.invalid != invalidBefore ||
                                 work.transmission + work.lights.boundaries != before;
            const uint decision = RVXAdaptiveDecision(first, measured, blocked, asfloat(adaptive.z));
            if (counterBytes > RVX_ADAPTIVE_HEADER)
                GIDiagnostics.InterlockedOr(RVX_ADAPTIVE_HEADER + tileId * RVX_ADAPTIVE_TILE_BYTES + 24u,
                                            decision << (2u * q));
            contacts += decision == 1u ? 1u : 0u;
            variance += decision == 2u ? 1u : 0u;
            if (decision != 3u) continue;
            ++safe;
            safeMasked += (adaptive.y >> q) & 1u;
            if (GIAdaptiveControl.y == RVX_ADAPTIVE_REUSE)
            {
                const float4 estimate = float4(RVXRoundSceneGIStorage(
                    RVXAdaptiveEstimate(first, measured).rgb), 1.0);
                GIOutput[RVXCellPixel(tile, RVXAdaptiveLane(q, diagonal, 2u))] = estimate;
                GIOutput[RVXCellPixel(tile, RVXAdaptiveLane(q, diagonal, 3u))] = estimate;
                omitted += 2u;
                break;
            }
        }
#else
        GIOutput[target] = RVXTraceProbeDirection(target, seed, false, work);
        ++fallback;
#endif
    }
    const uint anchorCount = (lane == 0u && activeProbe) ? 1u : 0u;
    RVXProbeAdd(0u, work.rays);
    RVXProbeAdd(4u, work.invalid);
    RVXProbeAdd(8u, work.hits);
    RVXProbeAdd(12u, work.transmission);
#if RVX_SCENE_GI_ADAPTIVE
    RVXProbeAdd(236u, contacts + variance + safe);
    RVXProbeAdd(240u, contacts);
    RVXProbeAdd(244u, variance);
    RVXProbeAdd(248u, safe);
    RVXProbeAdd(252u, safeMasked);
    RVXProbeAdd(256u, omitted / 2u);
    RVXProbeAdd(260u, fallback);
    RVXProbeAdd(32u, fallback + omitted + (lane == 0u ? cell.support : 0u));
#else
    RVXProbeAdd(32u, fallback + (lane == 0u ? cell.support : 0u));
#endif
    RVXProbeAdd(36u, work.backfaces);
    RVXProbeAdd(GI_POINT_SHADOW_RAYS_OFFSET, work.lights.shadowRays);
    RVXProbeAdd(GI_POINT_VISIBLE_OFFSET, work.lights.visible);
    RVXProbeAdd(GI_POINT_EXHAUSTED_OFFSET, work.lights.exhausted);
    RVXProbeAdd(84u, work.lights.evaluations);
    RVXProbeMax(88u, work.lights.maxPath);
    RVXProbeMax(92u, work.lights.maxShadow);
    RVXProbeAdd(96u, work.lights.endpointStops);
    RVXProbeAdd(108u, fallback + anchorCount);
#if RVX_SCENE_GI_ADAPTIVE
    RVXProbeAdd(112u, omitted + (lane == 0u ? cell.support - anchorCount : 0u));
#else
    RVXProbeAdd(112u, lane == 0u ? cell.support - anchorCount : 0u);
#endif
    RVXProbeAdd(148u, anchorCount);
    RVXProbeAdd(152u, activeProbe ? 1u : 0u);
#if RVX_SCENE_GI_ADAPTIVE
    RVXProbeAdd(156u, fallback + omitted);
#else
    RVXProbeAdd(156u, fallback);
#endif
    RVXProbeAdd(172u, probeRays);
    RVXProbeAdd(176u, work.rays - probeRays);
}
#endif

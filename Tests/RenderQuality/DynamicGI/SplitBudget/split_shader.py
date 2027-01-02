"""Layered GI only: trace all point connections, thin the environment continuation."""
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent/"EdgeBudget"))
import edge_shader

RAY, TAA, LAYER = edge_shader.RAY, edge_shader.TAA, edge_shader.LAYER
replace = edge_shader.budget.replace


def shader(name, original_text):
    text = edge_shader.shader(name, original_text, alternate_tiles=False)
    if name == TAA:
        return text
    text = replace(text, """bool GIInvalid(uint category)
{
    GIDiagnostics.InterlockedOr(16,category);""", """bool GIInvalid(uint category)
{
#if RVX_GI_SEPARATE_POINT
    uint diagnosticBytes;
    GIDiagnostics.GetDimensions(diagnosticBytes);
    if (diagnosticBytes < 24u) return false;
#endif
    GIDiagnostics.InterlockedOr(16,category);""")
    text = replace(text, """    GIPointOutput[pixel]=0;
    if (all(pixel == 0u))
    {
        GIDiagnostics.Store(80, GIExtentSamplesSeed.z);
        GIDiagnostics.Store(84, 0x45444731u);
    }""", """    GIPointOutput[pixel]=0;
    uint splitBytes;
    GIDiagnostics.GetDimensions(splitBytes);
    uint environmentBudget = 0u;
    uint prefixMode = 2u;
    // Legacy SplitBudget hosts have no policy word and always run disabled.
    [branch] if (splitBytes == 112u)
        prefixMode = 0u;
    else if (splitBytes == 128u)
        prefixMode = GIDiagnostics.Load(112);
    [branch] if (prefixMode <= 1u)
        environmentBudget = GIDiagnostics.Load(88);
    if (prefixMode > 1u || (environmentBudget != 1u && environmentBudget != 4u) ||
        (GIExtentSamplesSeed.z != 1u && GIExtentSamplesSeed.z != 4u) ||
        environmentBudget > GIExtentSamplesSeed.z)
    {
        if (all(pixel == 0u))
        {
            GIInvalid(0x200000u);
            if (splitBytes >= 8u) GIDiagnostics.InterlockedAdd(4, 1u);
        }
        GIOutput[pixel] = float4(0, 0, 0, -1);
        return;
    }
    if (all(pixel == 0u))
    {
        GIDiagnostics.Store(80, GIExtentSamplesSeed.z);
        GIDiagnostics.Store(84, 0x45444733u);
        GIDiagnostics.Store(92, environmentBudget);
        if (splitBytes == 128u) GIDiagnostics.Store(116, prefixMode);
    }""")

    # Pass control through raygen locals only. TraceRay's payload and every
    # ordinary GI call stay unchanged. Reflections never use the early exit.
    for anchor, args in (
        ("float3 GITraceIncident(float3 position, float3 direction, uint sequenceIndex, uint seed,",
         "    bool traceEnvironment, inout uint savedContinuations, bool reusePrefix, out float3 prefixValue,"),
        ("GITraceIncident(origin,direction,sequenceIndex,seed,",
         "            traceEnvironment, savedContinuations, reusePrefix, prefixValue,"),
        ("GITraceIncident(origin, direction, sequenceIndex, seed,",
         "            traceEnvironment, savedContinuations, reusePrefix, prefixValue,"),
        ("GITraceIncident(origin,direction,index,seed,", "                    true, savedContinuations, false, prefixValue,"),
    ):
        text = replace(text, anchor, anchor+"\n#if RVX_GI_SEPARATE_POINT\n"+args+"\n#endif")
    anchor = "    float3 radiance=0, throughput=1;"
    text = replace(text, anchor, anchor+"""
#if RVX_GI_SEPARATE_POINT
    prefixValue = 0.0;
#endif""")
    # A miss before the first diffuse surface includes the entire straight-
    # through chain. Later misses already belong to the continuation.
    anchor = "            radiance+=throughput*GIEnvironment.SampleLevel(GIEnvironmentSampler,direction,0).rgb*GIEnvironmentAndBias.x;"
    text = replace(text, anchor, anchor+"""
#if RVX_GI_SEPARATE_POINT
            if (reusePrefix && diffuseBounces == 0u)
            {
                prefixValue = radiance;
                radiance = 0.0;
            }
#endif""")
    # Split before both point visibility and zero-throughput termination.
    # Preserve throughput itself so later emission/sky remains path-weighted.
    anchor = "        if (pointLightsEnabled && diffuseBounces == 0u && any(throughput * hit.transport > 0.0))"
    text = replace(text, anchor, """#if RVX_GI_SEPARATE_POINT
        if (reusePrefix && diffuseBounces == 0u)
        {
            prefixValue = radiance;
            radiance = 0.0;
        }
#endif
""" + anchor)
    anchor = "    valid=valid && terminated && RVX_IsDiffuseGIRadiance(radiance);"
    text = replace(text, anchor, anchor+"""
#if RVX_GI_SEPARATE_POINT
    if (reusePrefix && (!RVX_IsDiffuseGIRadiance(prefixValue) ||
                        !RVX_IsDiffuseGIRadiance(prefixValue + radiance)))
        valid = GIInvalid(64);
#endif""")
    anchor = """                hit, pointLightSamples, valid, rayCount, hitCount, transmissionCount);
            if (!valid) break;"""
    text = replace(text, anchor, anchor+"""
#if RVX_GI_SEPARATE_POINT
            // This branch already requires a first diffuse hit with positive
            // transport. Do not hide exhaustion of the 32-segment path budget.
            if (!traceEnvironment && segment + 1u < 32u)
            {
                ++savedContinuations;
                terminated = true;
                break;
            }
#endif""")
    text = replace(text, """    uint localSamples = GIExtentSamplesSeed.z;
#if RVX_GI_SEPARATE_POINT
    [branch] if (localSamples == 1u && valid)
        localSamples = EdgeReceiverBoundary(pixel, world.w, n) ? 2u : 1u;
    uint initialDirections = 0u;""", """    uint localSamples = GIExtentSamplesSeed.z;
    uint environmentSamples = localSamples;
#if RVX_GI_SEPARATE_POINT
    environmentSamples = environmentBudget;
    [branch] if (environmentBudget == 1u && valid)
        environmentSamples = EdgeReceiverBoundary(pixel, world.w, n) ? 2u : 1u;
    if (localSamples == 1u) localSamples = environmentSamples;
    uint initialDirections = 0u;
    uint environmentDirections = 0u;
    uint savedContinuations = 0u;
    const bool reusePrefix = prefixMode == 1u && environmentBudget < GIExtentSamplesSeed.z;
    float3 prefixSum = 0.0;
    float3 prefixValue = 0.0;
    uint prefixContributors = 0u;""")
    anchor = "        const uint sequenceIndex = block * 4u + lane;"
    text = replace(text, anchor, anchor+"""
#if RVX_GI_SEPARATE_POINT
        // Four point samples always visit 0,1,2,3 in their original order.
        // Pick the same unordered subset as the adaptive permutation prefix.
        const uint firstLane = scramble & 3u;
        const uint secondLane = (firstLane + 1u + 2u * ((scramble >> 2u) & 1u)) & 3u;
        const bool traceEnvironment = environmentBudget == GIExtentSamplesSeed.z ||
            lane == firstLane || (environmentSamples == 2u && lane == secondLane);
        environmentDirections += traceEnvironment ? 1u : 0u;
#endif""")
    # In reuse mode the return value contains only the weighted suffix.
    # Otherwise it retains the original unsplit transport estimate.
    text = replace(text, "        sum += radiance * weight;", """#if RVX_GI_SEPARATE_POINT
        if (traceEnvironment)
#endif
            sum += radiance * weight;""")
    text = replace(text, "        sum += GITraceIncident(origin, direction, sequenceIndex, seed,",
                   "        const float3 incidentSample = GITraceIncident(origin, direction, sequenceIndex, seed,")
    anchor = "            valid, rayCount, hitCount, transmissionCount);"
    text = replace(text, anchor, anchor+"""
#if RVX_GI_SEPARATE_POINT
        if (traceEnvironment)
#endif
            sum += incidentSample;""")
    anchor = """#endif
#endif
    }
#if RVX_GI_POINT_BOUNCE_REFERENCE
    if (pointEnabled) sum += pointSamples.incoming;"""
    text = replace(text, anchor, """#endif
#endif
#if RVX_GI_SEPARATE_POINT
        if (reusePrefix)
        {
#if RVX_GI_ENVIRONMENT_MIS
            prefixValue *= weight;
#endif
            prefixSum += prefixValue;
            // Count only positive terms the split control actually discarded.
            prefixContributors += (!traceEnvironment && any(prefixValue > 0.0)) ? 1u : 0u;
        }
#endif
    }
#if RVX_GI_POINT_BOUNCE_REFERENCE
    if (pointEnabled) sum += pointSamples.incoming;""")
    text = replace(text, "RVX_DIFFUSE_GI_PI/max(1u,localSamples)",
                   "RVX_DIFFUSE_GI_PI/max(1u,environmentSamples)")
    anchor = "    float3 irradiance=sum*(RVX_DIFFUSE_GI_PI/max(1u,environmentSamples));"
    text = replace(text, anchor, anchor+"""
#if RVX_GI_SEPARATE_POINT
    if (reusePrefix)
        irradiance += prefixSum * (RVX_DIFFUSE_GI_PI / max(1u, localSamples));
#endif""")
    text = replace(text, "GIOutput[pixel]=float4(irradiance, float(localSamples));",
                   "GIOutput[pixel]=float4(irradiance, float(environmentSamples));")
    anchor = "    const uint initialTotal = WaveActiveSum(initialDirections);"
    text = replace(text, anchor, "    const uint contributorTotal = WaveActiveSum(prefixContributors);\n"+anchor)
    anchor = "    const uint edgeTotal = WaveActiveSum(localSamples == 2u ? 1u : 0u);"
    text = replace(text, anchor, anchor+"""
    const uint environmentTotal = WaveActiveSum(environmentDirections);
    const uint environmentEdgeTotal = WaveActiveSum(environmentSamples == 2u ? 1u : 0u);
    const uint savedTotal = WaveActiveSum(savedContinuations);""")
    anchor = "        GIDiagnostics.InterlockedAdd(76, edgeTotal);"
    return replace(text, anchor, anchor+"""
        GIDiagnostics.InterlockedAdd(96, environmentTotal);
        GIDiagnostics.InterlockedAdd(100, environmentEdgeTotal);
        GIDiagnostics.InterlockedAdd(104, initialTotal - environmentTotal);
        GIDiagnostics.InterlockedAdd(108, savedTotal);
        if (reusePrefix)
        {
            GIDiagnostics.InterlockedAdd(120, initialTotal);
            GIDiagnostics.InterlockedAdd(124, contributorTotal);
        }""")

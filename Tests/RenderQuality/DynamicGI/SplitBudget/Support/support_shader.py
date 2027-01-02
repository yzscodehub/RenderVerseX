"""Private point-only support test with a full-trace witness arm."""
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import split_shader

RAY, TAA, LAYER = split_shader.RAY, split_shader.TAA, split_shader.LAYER
replace = split_shader.replace

SUPPORT = """
#if RVX_GI_SEPARATE_POINT
struct RaySupportStats
{
    uint candidates;
    uint skipped;
    uint witnessRays;
    uint witnessHits;
    uint witnessTerminated;
    uint violations;
};

// Before the first diffuse surface every thin layer advances along the
// unchanged direction. Test the entire forward half-line, not just TMax.
bool OutsidePointSupport(float3 origin, float3 direction)
{
    if (!all(isfinite(origin)) || any(abs(origin) > 256.0) ||
        !all(isfinite(direction)) || !all(isfinite(GIEnvironmentAndBias)) ||
        GIEnvironmentAndBias.y < 0.0 || GIEnvironmentAndBias.y > 0.1 ||
        GIEnvironmentAndBias.z < 0.0 || !isfinite(GICameraAndDistance.w) ||
        GICameraAndDistance.w <= GIEnvironmentAndBias.z || GICameraAndDistance.w > 1024.0 ||
        GIPointLightHeader.w == 0u || GIPointLightHeader.w > GI_POINT_LIGHT_LIMIT)
        return false;
    const float norm2 = dot(direction, direction);
    if (!isfinite(norm2) || norm2 < 0.25 || norm2 > 4.0) return false;
    for (uint i = 0u; i < GIPointLightHeader.w; ++i)
    {
        const float4 sphere = GIPointLightPositionsAndRanges[i];
        if (!all(isfinite(sphere)) || any(abs(sphere.xyz) > 256.0) ||
            sphere.w <= 1.0e-4 || sphere.w > 256.0)
            return false;
        const float3 delta = sphere.xyz - origin;
        const float projected = dot(delta, direction) / norm2;
        const float3 separation = delta - max(0.0, projected) * direction;
        const float distance2 = dot(separation, separation);
        // Keep near tangencies. This room-scale guard covers cancellation
        // in the projection and position roundoff across 32 transmissions.
        // Use the absolute world scale, even for two nearby large positions.
        const float scale = length(origin) + length(sphere.xyz) + sphere.w;
        const float padded = sphere.w + 0.01 + scale * (1.0 / 4096.0);
        if (!isfinite(projected) || !isfinite(distance2) || !(distance2 > padded * padded))
            return false;
    }
    return true;
}

// Independent witness at the actual traced position, including zero-BRDF
// surfaces where a missing shadow test alone would not catch a bad skip.
bool InsidePointSupport(float3 hitPosition)
{
    if (!all(isfinite(hitPosition))) return true;
    for (uint i = 0u; i < GIPointLightHeader.w; ++i)
    {
        const float4 sphere = GIPointLightPositionsAndRanges[i];
        const float distanceToLight = length(sphere.xyz - hitPosition);
        if (!isfinite(distanceToLight) || distanceToLight <= sphere.w) return true;
    }
    return false;
}
#endif
"""


def shader(asset, original_text):
    text = split_shader.shader(asset, original_text)
    if asset == TAA:
        return text
    text = replace(text, """    // Legacy SplitBudget hosts have no policy word and always run disabled.
    [branch] if (splitBytes == 112u)
        prefixMode = 0u;
    else if (splitBytes == 128u)
        prefixMode = GIDiagnostics.Load(112);
    [branch] if (prefixMode <= 1u)
        environmentBudget = GIDiagnostics.Load(88);
    if (prefixMode > 1u ||""", """    uint supportMode = 3u;
    [branch] if (splitBytes == 160u)
    {
        prefixMode = GIDiagnostics.Load(112);
        environmentBudget = GIDiagnostics.Load(88);
        supportMode = GIDiagnostics.Load(128);
    }
    if (supportMode > 2u || prefixMode != 0u ||""")
    text = replace(text, "        if (splitBytes == 128u) GIDiagnostics.Store(116, prefixMode);",
                   """        GIDiagnostics.Store(116, prefixMode);
        GIDiagnostics.Store(132, supportMode);""")
    anchor = "float3 GITraceIncident(float3 position, float3 direction, uint sequenceIndex, uint seed,"
    text = replace(text, anchor, SUPPORT + anchor)
    anchor = "    bool traceEnvironment, inout uint savedContinuations, bool reusePrefix, out float3 prefixValue,"
    text = replace(text, anchor, anchor+"\n    uint supportMode, inout RaySupportStats supportStats,")
    for call in ("origin,direction,sequenceIndex,seed", "origin, direction, sequenceIndex, seed",
                 "origin,direction,index,seed"):
        reflection = call == "origin,direction,index,seed"
        args = ("                    true, savedContinuations, false, prefixValue," if reflection else
                "            traceEnvironment, savedContinuations, reusePrefix, prefixValue,")
        anchor = f"GITraceIncident({call},\n#if RVX_GI_SEPARATE_POINT\n{args}"
        text = replace(text, anchor, anchor+"\n            supportMode, supportStats,")
    anchor = "    uint savedContinuations = 0u;"
    text = replace(text, anchor, anchor+"\n    RaySupportStats supportStats = (RaySupportStats)0;")
    anchor = "    prefixValue = 0.0;"
    text = replace(text, anchor, anchor+"""
    bool candidate = false;
    [branch] if (supportMode != 0u && !traceEnvironment && pointLightsEnabled && valid)
        candidate = OutsidePointSupport(position, direction);
    if (candidate)
    {
        ++supportStats.candidates;
        [branch] if (supportMode == 2u)
        {
            ++supportStats.skipped;
            return 0.0;
        }
    }
    const uint beforeRays = rayCount;
    const uint beforeHits = hitCount;
    const uint beforeShadow = pointLightSamples.shadowRays;
    const uint beforeTerminated = savedContinuations;
    bool touchedSupport = false;""")
    anchor = "        if (pointLightsEnabled && diffuseBounces == 0u && any(throughput * hit.transport > 0.0))"
    text = replace(text, anchor, """#if RVX_GI_SEPARATE_POINT
        if (candidate && diffuseBounces == 0u)
            touchedSupport = InsidePointSupport(hit.position);
#endif
""" + anchor)
    anchor = "    if(valid && !terminated) GIInvalid(32);"
    text = replace(text, anchor, """#if RVX_GI_SEPARATE_POINT
    if (candidate)
    {
        supportStats.witnessRays += rayCount - beforeRays;
        supportStats.witnessHits += hitCount - beforeHits;
        supportStats.witnessTerminated += savedContinuations - beforeTerminated;
        if (touchedSupport || pointLightSamples.shadowRays != beforeShadow ||
            any(pointLightSamples.incident != 0.0))
        {
            ++supportStats.violations;
            valid = GIInvalid(0x400000u);
        }
    }
#endif
""" + anchor)
    anchor = "    const uint savedTotal = WaveActiveSum(savedContinuations);"
    text = replace(text, anchor, anchor+"""
    const uint candidateTotal = WaveActiveSum(supportStats.candidates);
    const uint skipTotal = WaveActiveSum(supportStats.skipped);
    const uint witnessRayTotal = WaveActiveSum(supportStats.witnessRays);
    const uint witnessHitTotal = WaveActiveSum(supportStats.witnessHits);
    const uint witnessEndTotal = WaveActiveSum(supportStats.witnessTerminated);
    const uint violationTotal = WaveActiveSum(supportStats.violations);""")
    anchor = "        GIDiagnostics.InterlockedAdd(108, savedTotal);"
    return replace(text, anchor, anchor+"""
        GIDiagnostics.InterlockedAdd(136, candidateTotal);
        GIDiagnostics.InterlockedAdd(140, skipTotal);
        GIDiagnostics.InterlockedAdd(144, witnessRayTotal);
        GIDiagnostics.InterlockedAdd(148, witnessHitTotal);
        GIDiagnostics.InterlockedAdd(152, witnessEndTotal);
        GIDiagnostics.InterlockedAdd(156, violationTotal);""")

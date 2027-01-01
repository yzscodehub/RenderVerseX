"""Private layered raygen and GI resolve edits on top of Adaptive's exact policy."""
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent/"Adaptive"))
import budget

RAY, TAA, LAYER = budget.RAY, budget.TAA, budget.LAYER
MASK = HERE/"EdgeMask.hlsli"


def shader(name, original_text, *, alternate_tiles=False):
    text = budget.shader(name, original_text)
    replace = budget.replace
    if name == TAA:
        # Keep coverage in the reconstructed footprint. A 2-spp receiver with
        # 50% coverage must not qualify as a fully covered moving receiver.
        text = replace(text, "    float reactiveMaximum;", """    float reactiveMaximum;
    float centerMass;""")
        text = replace(text, "    neighborhood.reactiveMaximum = 0.0;", """    neighborhood.reactiveMaximum = 0.0;
    neighborhood.centerMass = 0.0;""")
        text = replace(text, "            reconstructed += float4(sampleRGB, SanitizeScalar(rawSample.a)) * weight;",
                       """            const float rawAlpha = SanitizeScalar(rawSample.a);
            const float coverage = ResolvePolicy.z > 0.5 ? min(1.0, rawAlpha) : rawAlpha;
            reconstructed += float4(sampleRGB, coverage) * weight;""")
        text = replace(text, "                rawCenter = sampleRGB;", """                rawCenter = sampleRGB;
                neighborhood.centerMass = rawAlpha;""")
        text = replace(text, "    float stochasticCount = max(1.0, ResolvePolicy.z);",
                       """    // The spatial pass preserves the center's exact ray count.
    // Use zero mass for nonreceivers in the local 1/2-spp policy. The
    // fixed four-sample arm retains Adaptive's original acceptance rules.
    const float localMass = ResolvePolicy.z == 1.0
        ? ((neighborhood.centerMass == 1.0 || neighborhood.centerMass == 2.0)
            ? neighborhood.centerMass : 0.0)
        : max(1.0, ResolvePolicy.z);
    float stochasticCount = localMass;""")
        text = replace(text, "            const bool accepted = stationaryReceiverMatches || movingFootprintMatches;",
                       """            const bool accepted = localMass > 0.0 &&
                (stationaryReceiverMatches || movingFootprintMatches);""")
        text = replace(text, "            const float n = ResolvePolicy.z;", "            const float n = localMass;")
        return replace(text, "            historyWeight = oldMass / stochasticCount;",
                       "            historyWeight = oldMass / max(1.0, stochasticCount);")

    budget.check(name == RAY, "Unexpected EdgeBudget shader")
    mask = MASK.read_text(encoding="utf8")
    budget.check("#include" not in mask and "register(" not in mask, "Edge mask added a shader dependency")
    anchor = '[shader("raygeneration")]'
    text = replace(text, anchor, mask+"\n"+anchor)
    text = replace(text, "    GIPointOutput[pixel]=0;", """    GIPointOutput[pixel]=0;
    if (all(pixel == 0u))
    {
        GIDiagnostics.Store(80, GIExtentSamplesSeed.z);
        GIDiagnostics.Store(84, 0x45444731u);
    }""")
    anchor = """    for(uint sampleIndex=0;valid && sampleIndex<GIExtentSamplesSeed.z;++sampleIndex)
    {
        uint seed=GIHash(pixel.x+pixel.y*GIExtentSamplesSeed.x);"""
    text = replace(text, anchor, """    uint localSamples = GIExtentSamplesSeed.z;
#if RVX_GI_SEPARATE_POINT
    [branch] if (localSamples == 1u && valid)
        localSamples = EdgeReceiverBoundary(pixel, world.w, n) ? 2u : 1u;
    uint initialDirections = 0u;
#endif
    for(uint sampleIndex=0;valid && sampleIndex<localSamples;++sampleIndex)
    {
#if RVX_GI_SEPARATE_POINT
        ++initialDirections;
#endif
        uint seed=GIHash(pixel.x+pixel.y*GIExtentSamplesSeed.x);""")
    if alternate_tiles:
        # Reverse tile parity on the very next occurrence of each of the
        # eight jitter phases. The frame seed XOR only moves the origin.
        text = replace(text, "    [branch] if (localSamples == 1u && valid)", """    const uint phaseClock = GIExtentSamplesSeed.w;
    const uint tilePair = (pixel.x >> 3u) ^ (pixel.y >> 3u);
    const bool refreshEdge = ((tilePair ^ phaseClock ^ (phaseClock >> 3u)) & 1u) == 0u;
    [branch] if (localSamples == 1u && valid && refreshEdge)""")
    text = replace(text, "RVX_DIFFUSE_GI_PI/max(1u,GIExtentSamplesSeed.z)",
                   "RVX_DIFFUSE_GI_PI/max(1u,localSamples)")
    text = replace(text, "RVX_DIFFUSE_GI_PI / max(1u, GIExtentSamplesSeed.z)",
                   "RVX_DIFFUSE_GI_PI / max(1u, localSamples)")
    anchor = "    uint reflectedRays=WaveActiveSum(reflectionRays);"
    text = replace(text, anchor, anchor+"""
#if RVX_GI_SEPARATE_POINT
    const uint initialTotal = WaveActiveSum(initialDirections);
    const uint edgeTotal = WaveActiveSum(localSamples == 2u ? 1u : 0u);
#endif""")
    anchor = "        GIDiagnostics.InterlockedAdd(40,reflectedRays);"
    text = replace(text, anchor, anchor+"""
#if RVX_GI_SEPARATE_POINT
        GIDiagnostics.InterlockedAdd(72, initialTotal);
        GIDiagnostics.InterlockedAdd(76, edgeTotal);
#endif""")
    return replace(text, """    GIOutput[pixel]=float4(irradiance,1);
#if RVX_GI_SEPARATE_POINT
    GIPointOutput[pixel]=float4(pointIrradiance,1);
#endif""", """#if RVX_GI_SEPARATE_POINT
    GIOutput[pixel]=float4(irradiance, float(localSamples));
    GIPointOutput[pixel]=float4(pointIrradiance, float(localSamples));
#else
    GIOutput[pixel]=float4(irradiance,1);
#endif""")

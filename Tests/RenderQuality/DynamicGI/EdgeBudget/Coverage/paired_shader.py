"""Both edge policies use the same compiled ray library and resolve shader."""
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import edge_shader

RAY, TAA = edge_shader.RAY, edge_shader.TAA
replace = edge_shader.budget.replace


def shader(name, original_text, *, alternate_tiles=True):
    # Keep the staging API but never specialize coverage at shader-cook time.
    text = edge_shader.shader(name, original_text, alternate_tiles=True)
    if name == TAA:
        return text

    text = replace(text, """bool GIInvalid(uint category)
{
    GIDiagnostics.InterlockedOr(16,category);""", """bool GIInvalid(uint category)
{
#if RVX_GI_SEPARATE_POINT
    // Even a truncated diagnostics binding must fail without writing past it.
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
    uint coverageBytes;
    GIDiagnostics.GetDimensions(coverageBytes);
    uint coveragePolicy = 2u;
    [branch] if (coverageBytes == 112u)
        coveragePolicy = GIDiagnostics.Load(108);
    if (coveragePolicy > 1u)
    {
        if (all(pixel == 0u))
        {
            GIInvalid(0x200000u);
            if (coverageBytes >= 8u) GIDiagnostics.InterlockedAdd(4, 1u);
        }
        GIOutput[pixel] = float4(0, 0, 0, -1);
        return;
    }
    if (all(pixel == 0u))
    {
        GIDiagnostics.Store(80, GIExtentSamplesSeed.z);
        GIDiagnostics.Store(84, 0x45444732u);
    }""")
    text = replace(text, """    [branch] if (localSamples == 1u && valid && refreshEdge)
        localSamples = EdgeReceiverBoundary(pixel, world.w, n) ? 2u : 1u;""",
                   """    bool edgeEligible = false;
    [branch] if (localSamples == 1u && valid)
        edgeEligible = EdgeReceiverBoundary(pixel, world.w, n);
    const bool edgeSelected = edgeEligible && (coveragePolicy == 0u || refreshEdge);
    if (edgeSelected) localSamples = 2u;""")
    text = replace(text, "    const uint edgeTotal = WaveActiveSum(localSamples == 2u ? 1u : 0u);",
                   """    const uint edgeTotal = WaveActiveSum(edgeSelected ? 1u : 0u);
    const uint eligibleTotal = WaveActiveSum(edgeEligible ? 1u : 0u);
    // Both signatures deliberately omit seed, phase and policy. The same
    // raster pixel contributes the same value on each repeated jitter phase.
    const uint linearPixel = pixel.x + pixel.y * GIExtentSamplesSeed.x;
    const uint addSignature = GIHash(linearPixel + 0x9e3779b9u);
    const uint xorSignature = GIHash(linearPixel + 0x85ebca6bu);
    const uint eligibleSum = WaveActiveSum(edgeEligible ? addSignature : 0u);
    const uint selectedSum = WaveActiveSum(edgeSelected ? addSignature : 0u);
    const uint eligibleXor = WaveActiveBitXor(edgeEligible ? xorSignature : 0u);
    const uint selectedXor = WaveActiveBitXor(edgeSelected ? xorSignature : 0u);""")
    anchor = "        GIDiagnostics.InterlockedAdd(76, edgeTotal);"
    return replace(text, anchor, anchor+"""
        GIDiagnostics.InterlockedAdd(88, eligibleTotal);
        GIDiagnostics.InterlockedAdd(92, eligibleSum);
        GIDiagnostics.InterlockedAdd(96, selectedSum);
        GIDiagnostics.InterlockedXor(100, eligibleXor);
        GIDiagnostics.InterlockedXor(104, selectedXor);""")

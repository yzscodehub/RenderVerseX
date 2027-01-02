"""Offline controls for the private edge budget, without cooking or drawing."""
from pathlib import Path
import re
import unittest

import edge_shader as edge


SHADERS = Path(__file__).resolve().parents[4]/"Source/Runtime/Render/Shaders"
RAY = (SHADERS/edge.RAY).read_text(encoding="utf-8-sig")
TAA = (SHADERS/edge.TAA).read_text(encoding="utf-8-sig")
SPATIAL = (SHADERS/"RayTracing/DiffuseGISpatial.hlsl").read_text(encoding="utf-8-sig")
RAY_OUT = edge.shader(edge.RAY, RAY)
TAA_OUT = edge.shader(edge.TAA, TAA)


def sample_count(n, center_w, neighbors):
    depth = abs(1/center_w)
    for w, cosine in neighbors:
        if n == 1 and (abs(abs(1/w)-depth) > max(.002, depth*.01) or cosine < .9):
            return 2
    return n


def resolve(n, taps, previous_mass, matches):
    coverage = sum((min(1, alpha) if n else alpha)*weight for alpha, weight in taps)
    if not n:
        return coverage, coverage
    center = taps[0][0]
    mass = (center if center in (1, 2) else 0) if n == 1 else n
    old = min(previous_mass, 1024-mass) if matches and mass else 0
    return coverage, old+mass


class EdgeTests(unittest.TestCase):
    def test_strict_transform_and_resource_identity(self):
        for name, src, out in ((edge.RAY, RAY, RAY_OUT), (edge.TAA, TAA, TAA_OUT)):
            for pattern in (r"register\([^)]+\)", r'#include "[^"]+"', r'\[shader\("\w+"\)\]'):
                self.assertEqual(re.findall(pattern, src), re.findall(pattern, out))
            for broken in (src+src, out):
                with self.assertRaises(ValueError):
                    edge.shader(name, broken)
        with self.assertRaises(ValueError):
            edge.shader(edge.RAY, RAY.replace("    GIPointOutput[pixel]=0;", ""))
        with self.assertRaises(ValueError):
            edge.shader(edge.TAA, TAA.replace("                rawCenter = sampleRGB;", ""))
        with self.assertRaises(ValueError):
            edge.shader(edge.LAYER, RAY)

    def test_edge_mask_depth_normal_and_full_budget(self):
        for anchor in ("i < 4", "any(q < 0)", "any(q >= int2(GIExtentSamplesSeed.xy))",
                       "GIDepth.Load(int3(q, 0))", "GINormal.Load(int3(q, 0))",
                       "max(0.002, centerDepth * 0.01)", "dot(centerNormal, normalize(n)) < 0.9",
                       "if (localSamples == 1u && valid)"):
            self.assertIn(anchor, RAY_OUT)
        for n in (1, 4):
            quiet = [(1/10.09, .9)]*4
            self.assertEqual(sample_count(n, .1, quiet), n)
            self.assertEqual(sample_count(n, 10, [(1/.1019, 1)]), n)
            for q in ((1/10.11, 1), (.1, .899)):
                for i in range(4):
                    neighbors = quiet.copy()
                    neighbors[i] = q
                    self.assertEqual(sample_count(n, .1, neighbors), 2 if n == 1 else 4)

    def test_original_permutation_and_both_layer_normalizations(self):
        adaptive = edge.budget.shader(edge.RAY, RAY)
        first = adaptive.index("const uint block =")
        last = adaptive.index("block * 4u + lane;")+len("block * 4u + lane;")
        self.assertIn(adaptive[first:last], RAY_OUT)
        for scramble in range(8):
            lanes = [(i*(1+2*((scramble >> 2) & 1)) + (scramble & 3)) & 3 for i in range(2)]
            self.assertEqual(len(set(lanes)), 2)
        self.assertEqual(RAY_OUT.count("sampleIndex<localSamples"), 1)
        self.assertEqual(RAY_OUT.count("sampleIndex<GIExtentSamplesSeed.z"), 1)  # reflection
        self.assertEqual(len(re.findall(r"RVX_DIFFUSE_GI_PI\s*/\s*max\(1u,\s*localSamples\)", RAY_OUT)), 2)
        self.assertIn("GIOutput[pixel]=float4(irradiance, float(localSamples))", RAY_OUT)
        self.assertIn("GIPointOutput[pixel]=float4(pointIrradiance, float(localSamples))", RAY_OUT)
        self.assertIn("Output[id.xy]=float4(sum/max(total,1e-8),center.a);", SPATIAL)

    def test_diagnostic_counts_and_empty_frame_stamp(self):
        start = RAY_OUT.index("void DiffuseGIRayGen()")
        end = RAY_OUT.index("GIReceiverResponse.Load(int3(pixel,0)).a<0.5")
        for stamp in ("if (all(pixel == 0u))", "Store(80, GIExtentSamplesSeed.z)", "Store(84, 0x45444731u)"):
            self.assertIn(stamp, RAY_OUT[start:end])
        self.assertIn("WaveActiveSum(initialDirections)", RAY_OUT)
        self.assertIn("WaveActiveSum(localSamples == 2u ? 1u : 0u)", RAY_OUT)
        self.assertIn("GIDiagnostics.InterlockedAdd(32,receivers)", RAY_OUT)
        self.assertIn("GIDiagnostics.InterlockedAdd(72, initialTotal)", RAY_OUT)
        self.assertIn("GIDiagnostics.InterlockedAdd(76, edgeTotal)", RAY_OUT)
        for n in (1,4):
            counts = [sample_count(n, 1, [(1, x)]) for x in (.7, 1, .91, .4, 1)]
            self.assertEqual(sum(counts), len(counts)*n+counts.count(2))
            self.assertEqual(counts.count(2), 2 if n == 1 else 0)

    def test_coverage_is_reconstructed_before_mass_lookup(self):
        self.assertIn("ResolvePolicy.z > 0.5 ? min(1.0, rawAlpha) : rawAlpha", TAA_OUT)
        self.assertIn("reconstructed += float4(sampleRGB, coverage) * weight;", TAA_OUT)
        self.assertIn("neighborhood.centerMass = rawAlpha;", TAA_OUT)
        self.assertIn("movingFootprintMatches = currentSample.a >= 0.999", TAA_OUT)
        self.assertIn("const bool stationaryReceiverMatches = (staticGI || velocityOnlyGI)", TAA_OUT)
        self.assertIn("const float n = localMass;", TAA_OUT)
        self.assertIn("historyWeight = oldMass / max(1.0, stochasticCount);", TAA_OUT)
        self.assertEqual(resolve(1, [(2,.5), (0,.5)], 64, False), (.5, 2))
        self.assertEqual(resolve(1, [(1,.5), (2,.5)], 64, True), (1, 65))
        self.assertEqual(resolve(1, [(2,.5), (1,.5)], 64, True), (1, 66))
        self.assertEqual(resolve(1, [(0,.5), (2,.5)], 64, True), (.5, 0))
        self.assertEqual(resolve(1, [(2,1)], 1023, True), (1, 1024))
        self.assertEqual(resolve(4, [(4,.75), (0,.25)], 64, True), (.75, 68))
        self.assertEqual(resolve(0, [(2,.75), (0,.25)], 64, False), (1.5, 1.5))


if __name__ == "__main__":
    unittest.main()

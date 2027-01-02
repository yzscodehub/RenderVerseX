"""Offline controls for the raw coat observation, no RVXCook or GPU invocation."""
import importlib.util
from pathlib import Path
import re
import struct
import unittest


HERE = Path(__file__).resolve().parent
RT = HERE.parents[3]/"Source/Runtime/Render/Shaders/RayTracing"
spec = importlib.util.spec_from_file_location("specular_ray", HERE/"ray.py")
ray = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ray)


def observe(first_hits):
    """None = rejected proposal, empty path = direct sky, signed front distance = physical first hit."""
    if not first_hits:
        return 0.
    emitted = [path[0] if path else 65504. for path in first_hits if path is not None]
    distance = min(emitted, key=abs, default=-65504.)
    return struct.unpack("<e", struct.pack("<e", distance))[0]


class RawCoat(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.original = (RT/"RayTracedDiffuseGI.hlsl").read_text(encoding="utf-8-sig")
        cls.body = (RT/"FilteredClearcoat.hlsli").read_text(encoding="utf-8-sig")

    def test_isolated_entry(self):
        plain, diagnostic = (ray.shader(self.original, enabled) for enabled in (False, True))
        self.assertEqual(plain.replace("#define RVX_COAT_DIAGNOSTICS 0", "#define RVX_COAT_DIAGNOSTICS 1"), diagnostic)
        self.assertTrue(plain.startswith("#define RVX_GI_COAT_HIT_DISTANCE 1\n"))
        self.assertTrue(plain.endswith('#include "RayTracedDiffuseGI.hlsl"\n'))
        self.assertEqual(self.original.count(ray.ENTRY), 1)
        self.assertEqual(self.original.count("GITraceIncident("), 4)
        self.assertNotIn("register(",plain)
        self.assertNotIn("register(", self.body)
        self.assertNotIn("TraceRay(", self.body)
        self.assertEqual(self.body.count("GITraceIncident("), 1)
        self.assertIn("GIEnvironmentAndBias.w == 2.0", self.body)
        for bad in (plain, self.original*2, self.original+"\nvoid Other() {}", self.original.replace(ray.ENTRY, "")):
            with self.assertRaises(ValueError):
                ray.shader(bad, True)
        with self.assertRaises(ValueError):
            ray.shader(self.original, 1)

    def test_distance_domain(self):
        self.assertEqual(observe([]), 0)
        self.assertEqual(observe([None]*4), -65504)
        self.assertEqual(observe([None, (), ()]), 65504)
        self.assertEqual(observe([(3., .1), (-1.5, 2.), (), None]), -1.5)
        self.assertEqual(observe([(-2.,), (1.,), ()]), 1.)
        self.assertIn("if (segment == 0u)", self.original)
        self.assertIn("hit.hit == GI_TRANSMISSION ? -distanceMeters : distanceMeters", self.original)
        self.assertIn("dot(hit.position - position, direction)", self.original)
        self.assertIn("nearest == -65504.0 || abs(first) < abs(nearest)", self.body)
        self.assertIn("const bool scheduled = eligible && w > 0.0;", self.body)
        self.assertIn("sum * ((-tag) * RVXExposureProducerScale(GIExposure[0]) / float(samples))", self.body)
        self.assertNotIn("weightSum", self.body)
        self.assertNotIn("GITextures[", self.body)

    def test_prefix_and_budget(self):
        self.assertIn("GIExtentSamplesSeed.w * 16u + stratum", self.body)
        self.assertIn("reversebits(GIExtentSamplesSeed.w ^ GIHash(seed)) >> 28u", self.body)
        self.assertIn("samples == 16u ? i : (i ^ rotation)", self.body)
        self.assertIn("policy == 1u && budget > 1u", self.body)
        self.assertIn("RVX_CoatCanReduce(pixel,guide,tag,coat,view,h.w,w)", self.body)
        self.assertIn("samples = budget / 2u;", self.body)
        self.assertIn("(budget & (budget - 1u)) == 0u", self.body)
        for seed in (0, 1, 0xffffffff, 0x10000000):
            reference = [(seed*16+i) & 0xffffffff for i in range(16)]
            for budget in (1, 2, 4, 8, 16):
                for policy in (0, 1):
                    for supported in (False,True):
                        count = budget//2 if policy and supported and budget > 1 else budget
                        self.assertTrue(0 < count <= budget and count & (count-1) == 0)
                        for scramble in (0, 5, 15):
                            bins = [0]*16
                            for tick in range(16):
                                rotation = int(f"{(seed^tick^scramble)&15:04b}"[::-1],2)
                                chosen = [i if count==16 else i^rotation for i in range(count)]
                                indices = [reference[i] for i in chosen]
                                self.assertTrue(set(indices)<=set(reference))
                                self.assertEqual(len(set(indices)),count)
                                if count==16:
                                    self.assertEqual(indices,reference)
                                for i in chosen:
                                    bins[i]+=1
                            self.assertEqual(bins,[count]*16)

    def test_counter_boundaries(self):
        offsets = re.compile(r"GIDiagnostics\.(?:InterlockedAdd|Store)\((\d+)u,")
        self.assertEqual(len(ray.COUNTERS), 24)
        self.assertEqual(len(set(ray.COUNTERS)), 24)
        self.assertEqual(sorted(map(int, offsets.findall(self.body))),
                         [4*i for i in range(24) if not 3 <= i <= 7])
        self.assertIn(f"Store(64u, 0x{ray.MAGIC:08x}u)", self.body)
        fast = re.sub(r"(?ms)^#if RVX_COAT_DIAGNOSTICS\n.*?^#endif", "", self.body)
        self.assertEqual(offsets.findall(fast), ["4"])
        self.assertNotIn("WaveActive", fast)
        self.assertIn("GIInvalid(", fast)


if __name__ == "__main__":
    unittest.main()

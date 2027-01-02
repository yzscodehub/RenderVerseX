"""Offline contract and quadrature checks for the fixed room coat variant."""
import json
import math
import struct
import unittest

import numpy as np

import cook_coat as cook


class Coat(unittest.TestCase):
    def test_catalog_and_delta(self):
        spec = json.loads((cook.SOURCE/"Programs.rvxshadercatalog.json").read_bytes())
        for target in ("DX12", "Vulkan"):
            row, = cook.selection(spec, target)["programs"]
            self.assertEqual((row["stage"], row["entry"]), ("RayGeneration", "DiffuseGIRayGen"))
            with self.assertRaises(ValueError):
                cook.selection({"programs": [row, row]}, target)
        original = {"ray": "a", "hit": "b"}
        changed = {"ray": "c"}
        cook.check_package(original, {**original, **changed}, changed, "ray")
        for wrong in (original, changed, {"ray": "c", "hit": "d"}, {"ray": "c", "hit": "b", "extra": "d"}):
            with self.assertRaises(ValueError):
                cook.check_package(original, wrong, changed, "ray")

    def test_room(self):
        materials, pins = cook.room_inputs()
        self.assertEqual(len(materials), 3)
        self.assertTrue(all(m["factor"] == 1 for m in materials.values()))
        data = next(p.read_bytes() for p in pins if p.name == "material_1.rvmat")
        pair = struct.pack("<ff", 1, materials["material_1.rvmat"]["roughness"])
        self.assertEqual(data.count(pair), 1)
        with self.assertRaises(ValueError):
            cook.coat(data.replace(pair, struct.pack("<ff", .5, .35)))

    def test_shader_scope(self):
        original = (cook.SOURCE/cook.RAY).read_text(encoding="utf-8-sig")
        candidate = cook.shader(original)
        self.assertIn("!pointLightsEnabled && guide.w == 2.0", candidate)
        self.assertIn("roomCoat ? reflected / float(GIExtentSamplesSeed.z)", candidate)
        self.assertIn("response*(weightSum>0 ? reflected/weightSum : 0)", candidate)
        self.assertIn("fresnel * RoomCoatG1(ni, alpha2) * RoomCoatG1(no, alpha2) * oh / (no * nh)", candidate)
        for token in ("GITraceIncident(", "RVXExposureProducerScale(", "RVX_SampleReflectionPrefilter(", "register("):
            self.assertEqual(original.count(token), candidate.count(token))
        with self.assertRaises(ValueError):
            cook.shader(candidate)

    def test_white_furnace(self):
        # Independent integrals over incoming solid angle and the unit NDF sample square.
        # Use a deterministic midpoint rule, including zero-weight rejected directions.
        alpha2 = .15**2
        u = (np.arange(640)[:, None]+.5)/640
        cos_phi = np.cos(2*math.pi*u.T)

        def smith(c):
            return 2*c/(c+np.sqrt(alpha2+(1-alpha2)*c*c))

        def fresnel(c):
            return .04+.96*(1-c)**5

        values = []
        for no in (1., .25):
            so = math.sqrt(1-no*no)
            # Evaluate f * cos(theta_i) under uniform solid angle.
            oh = np.sqrt((1+no*u+so*np.sqrt(1-u*u)*cos_phi)/2)
            nh = (no+u)/(2*oh)
            distribution = alpha2/(math.pi*(1-nh*nh+nh*nh*alpha2)**2)
            expected = 2*math.pi*np.mean(fresnel(oh)*distribution*smith(u)*smith(no)/(4*no))
            # Evaluate the same integral with the shader's half-vector proposal.
            nh = np.sqrt((1-u)/(1-u+alpha2*u))
            oh = no*nh+so*np.sqrt(1-nh*nh)*cos_phi
            ni = np.maximum(0., 2*oh*nh-no)
            weight = fresnel(oh)*smith(ni)*smith(no)*oh/(no*nh)
            self.assertAlmostEqual(float(np.mean(weight)), float(expected), delta=.0001)
            self.assertGreater(float(np.mean(weight[ni > 0])), expected+.0005)
            values.append(expected)
        self.assertGreater(values[1], 3*values[0])


if __name__ == "__main__":
    unittest.main()

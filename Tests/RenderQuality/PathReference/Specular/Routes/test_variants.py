"""Offline controls for integer routing and precise SSR traversal."""
from pathlib import Path
import struct
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
try:
    import variants as routes
    import legacy_fixture
finally:
    sys.path.pop(0)


class Variants(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.text = legacy_fixture.shader(routes)
        cls.catalog = legacy_fixture.catalog(routes)

    def test_center_selection(self):
        for n in (*range(1, 64), 1439, 1440, 2559, 2560, 16383, 16384):
            for m in (n, (n+1)//2):
                for i in range(m):
                    center = 2*i+1
                    value = i if m == n else min(center, n-1) if n == 2*m else min(center*n//(2*m), n-1)
                    self.assertEqual(value, center*n//(2*m))
                    self.assertLess(center*n, 2**32)

    def test_integer_scope(self):
        text = routes.shader(self.text, "integer")
        self.assertIn("RVX_RouteReceiver(tracePixel, renderExtent, traceExtent)", text)
        self.assertIn("RVX_RouteReceiver(candidate, renderExtent, traceExtent)", text)
        self.assertEqual(text.count("RVX_RouteReceiver("), 3)
        self.assertIn("if (fullSize == 2u * traceSize) return min(center, fullSize - 1u);", text)
        self.assertIn("(center * fullSize) / (2u * traceSize)", text)
        for anchor in ("const float2 uv = RVX_TexelCenterUV(tracePixel, traceExtent);",
                       "RVX_TexelCenterUV(candidate, traceExtent);", "RVX_ReconstructWorld(uv, deviceDepth);",
                       "RVX_TexelFromUV(refinedUV, renderExtent);"):
            self.assertIn(anchor, text)
        self.assertNotIn("const precise ", text)

    def test_precision_and_combination(self):
        text = routes.shader(self.text, "precise")
        combined = routes.shader(self.text, "combined")
        self.assertNotIn("RVX_RouteReceiver(", text)
        self.assertEqual(combined, routes.integer(text))
        for token in ("float4 world =", "float2 sampleUV =", "float3 refinedWorld =", "float xBoundaryTravel =",
                      "float refinedDelta =", "float2 tracePosition ="):
            self.assertIn("precise "+token, text)
        for anchor in ("float RVX_ConfirmedSSRHitConfidence(", "float RVX_ProbeInfluence(",
                       "    const float3 ssr = screenSpaceRadiance * specularResponse;"):
            self.assertEqual(text[text.index(anchor):].split("\n}")[0], self.text[self.text.index(anchor):].split("\n}")[0])
        for line in self.text.splitlines():
            if any(k in line for k in ("maxSteps", "refinementSteps", "stepIndex", "guideWeightSum", "hitWeightSum")):
                self.assertIn(line, text)
        for bad in (text, combined, self.text.replace("const float refinedDelta =", "float renamed =")):
            with self.assertRaises(ValueError):
                routes.shader(bad, "precise")

    def test_catalog_and_binary_decorations(self):
        doc = routes.selection(self.catalog, routes.ENTRIES)
        self.assertEqual(len(doc["programs"]), 4)
        broken = [dict(row, defines=[]) for row in doc["programs"]]
        with self.assertRaises(ValueError):
            routes.selection({"programs": broken}, routes.ENTRIES)
        # One actual decoration and an unrelated instruction with the same operand.
        data = struct.pack("<11I", 0x07230203, 0, 0, 0, 0, (3 << 16) | 71, 12, 42, (3 << 16) | 71, 42, 9)
        self.assertEqual(routes.no_contraction(data), 1)
        with self.assertRaises(ValueError):
            routes.no_contraction(data[:-4])

    def test_delta(self):
        programs = dict(zip(routes.ENTRIES, "abcd", strict=True))
        stock = {k: "old" for k in "abcde"}
        for variant in routes.VARIANTS:
            changed = dict(c="trace", d="resolve")
            if variant != "integer":
                changed["a"] = "base"
            routes.check_package(stock, {**stock, **changed}, changed, programs, variant)
            for bad in (dict(changed, b="reduction"), dict(changed, e="other"), {"d": "resolve"}, {}):
                with self.assertRaises(ValueError):
                    routes.check_package(stock, {**stock, **bad}, bad, programs, variant)
        with self.assertRaises(ValueError):
            routes.check_package(stock, {**stock, **changed}, changed, programs, "integer")


if __name__ == "__main__":
    unittest.main()

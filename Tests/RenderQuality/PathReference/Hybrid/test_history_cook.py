"""Offline checks for the two isolated history observers."""
from pathlib import Path
import sys
from types import ModuleType
import unittest
from unittest.mock import patch

import numpy as np

import history_cook as history


class HistoryCook(unittest.TestCase):
    def test_namespaces(self):
        modules = {name: ModuleType(name) for name in ("cook", "host", "compare", "quality", "study", "reasons")}
        original = sys.path.copy()
        with patch.dict(sys.modules, modules):
            hybrid, reasons, _ = history.dependencies()
            self.assertEqual(Path(hybrid.__file__), history.HERE/"cook.py")
            self.assertEqual(Path(reasons.cook.__file__), history.MOTION/"cook.py")
            self.assertEqual(sys.path, original)
            for name, module in modules.items():
                self.assertIs(sys.modules[name], module)

    def test_distinct_observers(self):
        source = (history.reasons.cook.SOURCE/history.reasons.cook.PROGRAM).read_text(encoding="utf8")
        gi = history.reasons.instrument(source)
        display = history.presentation(source)
        self.assertIn("output.ResolvedColor.a = float(observedReason);", gi)
        self.assertNotIn("presentationLabel", gi)
        self.assertNotIn("observedReason", display)
        self.assertIn("float3 presentationLabel = float3(0,0,1);", display)
        self.assertIn("presentationLabel = historyWeight > 0.0 ? float3(1,0,0)", display)
        self.assertIn("(!previousUVInBounds || !depthMatches) ? float3(0,1,0) : float3(0,0,1)", display)
        self.assertIn("if (!opaqueRefraction && ResolvePolicy.z < 0.5)\n"
                      "        output.ResolvedColor.rgb = presentationLabel;", display)
        self.assertGreater(display.index("presentationLabel = historyWeight"), display.index("historyWeight *="))
        for result in (gi, display):
            marker = "    output.HistoryColorCandidate = float4(historyCandidate,"
            self.assertEqual(source.split(marker)[1], result.split(marker)[1])
            self.assertEqual(result.count("resolved = lerp(current, history, historyWeight);"), 1)
            with self.assertRaises(ValueError):
                history.presentation(result)

    def test_reject_extra_changes(self):
        baseline = {"taa": "a", "ray": "b", "resolve": "c"}
        delta = {"taa": "d"}
        candidate = {**baseline, **delta}
        history.check_package(baseline, candidate, delta, "taa")
        for bad in (baseline, delta, dict(candidate, extra="e"), dict(candidate, ray="other")):
            with self.assertRaises(ValueError):
                history.check_package(baseline, bad, delta, "taa")

    def test_labels(self):
        pixels = np.zeros((1440, 2560, 3), dtype=np.uint8)
        pixels[:, :, 2] = 128
        pixels[0, :2] = [[128, 35, 18], [7, 123, 3]]
        actual = history.classify_presentation(pixels)
        self.assertEqual(actual.dtype, np.uint8)
        self.assertEqual(actual.shape, pixels.shape[:2])
        np.testing.assert_array_equal(np.bincount(actual.ravel()), [1, 1, pixels.shape[0]*pixels.shape[1]-2])
        for bad in ([0, 0, 0], [125, 126, 0], [255, 255, 255], [0, 0, 63]):
            pixels[-1, -1] = bad
            with self.assertRaises(ValueError):
                history.classify_presentation(pixels)
        with self.assertRaises(ValueError):
            history.classify_presentation(pixels[:1])


if __name__ == "__main__":
    unittest.main()

"""Checks for the analytic near-wall probe experiment."""
import math
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "Samples/RenderVerseSamples/Tools"))
import analyze_probe_grid as grid


class ProbeGridTests(unittest.TestCase):
    def test_quadrature_integrates_constant_and_quadratic(self):
        for n in (24, 48):
            nodes = grid.quadrature(n)
            self.assertAlmostEqual(sum(w for x, w in nodes), 2)
            self.assertAlmostEqual(sum(w*x*x for x, w in nodes), 2/3)

    def test_clipped_weights_are_local_normalized_and_nonnegative(self):
        for spacing in grid.SPACINGS:
            for plane in grid.ORIGINAL[1:] + grid.EXTRA:
                for x in (math.nextafter(plane, -math.inf), plane - 0.03,
                          math.nextafter(plane, math.inf), plane + 0.03):
                    for mode in ("sameSide", "nearWall"):
                        nodes = grid.support(x, plane, spacing, mode)
                        self.assertAlmostEqual(sum(w for _, w in nodes), 1)
                        self.assertTrue(all(0 <= w <= 1 and (p - plane)*(x - plane) > 0
                                            for p, w in nodes))

    def test_wall_and_outside_grid_are_not_valid_receivers(self):
        with self.assertRaises(ValueError):
            grid.support(1.05, 1.05, 0.25, "nearWall")
        with self.assertRaises(ValueError):
            grid.lattice(0, 0, 1, 0.25)

    def test_clear_reference_matches_prior_sampling(self):
        for lamp, expected in [(1.05, 0.03848969), (2.05, 0.03493031)]:
            values = [q for q in grid.evaluate(lamp, None, 24) if q["spacing"] == 0.25]
            self.assertEqual(len(values), 3)
            for q in values:
                self.assertEqual(q["lit"], 289)
                self.assertIsNone(q["maxLeakOverClearMean"])
                self.assertAlmostEqual(q["maxLitRelativeError"], expected, places=5)

    def test_blocked_patch_has_no_relative_lit_error(self):
        by_mode = {q["mode"]: q for q in grid.evaluate(2.05, 1.14, 24) if q["spacing"] == 0.25}
        self.assertGreater(by_mode["plain"]["maxLeakOverClearMean"], 0.1)
        for mode in ("sameSide", "nearWall"):
            self.assertEqual(by_mode[mode]["shadow"], 289)
            self.assertIsNone(by_mode[mode]["maxLitRelativeError"])
            self.assertEqual(by_mode[mode]["maxLeakOverClearMean"], 0)

    def test_near_wall_samples_address_lit_side_bias(self):
        by_mode = {q["mode"]: q for q in grid.evaluate(2.05, 1.023, 24) if q["spacing"] == 0.25}
        self.assertGreater(by_mode["plain"]["maxLeakOverClearMean"], 0.7)
        self.assertGreater(by_mode["sameSide"]["maxLitRelativeError"], 0.15)
        self.assertLess(by_mode["nearWall"]["maxLitRelativeError"], 0.05)
        self.assertEqual(by_mode["nearWall"]["maxLeakOverClearMean"], 0)


if __name__ == "__main__":
    unittest.main()

"""Run directly with Python -B to check optical metrics without a GPU."""

import json
import unittest

import numpy as np

from coverage_metrics import LIT_PHASES, compare_quality
from coverage_projection import ACCEPTED, CACHED, PANELS


def _shot(panel, seed, radiance, cache=False, hits=(True, True), no_ready=()):
    desc = PANELS[panel]
    # Broadcast one two-receiver snapshot over the logical ticks. Large
    # backing arrays are unnecessary even though the readback shape is real.
    pixels = np.zeros((30720, 16), dtype="<f4")
    points = np.tile(desc.center, (2, 1))
    points[:, list(desc.tangents)] += np.asarray(desc.half_extent) * np.array(
        [[-.75, -.75], [.75, .75]])
    pixels[:2, :3] = points
    flags = pixels[:2, 3].view("<u4")
    flags[:] = ACCEPTED | 1
    if cache:
        flags[np.asarray(hits)] |= CACHED
    pixels[:2, 12:15] = radiance
    words = np.zeros((120, 128), dtype="<u4")
    words[:, 27].view("<f4")[:] = 300.0
    words[19:34, 27] = 0
    if cache:
        words[:, 18] = 1
        for first, last in no_ready:
            words[first - 1:last, 18] = 2
    return dict(seed=seed, pixels=np.broadcast_to(pixels, (120, *pixels.shape)),
                words=words, view=np.zeros((120, 16), dtype="<f4"))


def _pair(panel, seed, a, b, **options):
    return _shot(panel, seed, a), _shot(panel, seed, b, cache=True, **options)


class CoverageMetricsTests(unittest.TestCase):
    def test_one_seed_and_non_hits_do_not_affect_qualified_rgb(self):
        pair = _pair("floor", 2603, [[.1, .2, .3], [.14, .18, .22]],
                     [[.102, .2, .297], [float("nan")] * 3], hits=(True, False))
        report = compare_quality("floor", [pair])
        self.assertTrue(report["passed"])
        self.assertAlmostEqual(report["max_pooled_pct"], 2., places=4)
        self.assertAlmostEqual(report["max_seed_pct"], 2., places=4)
        self.assertAlmostEqual(report["max_bin_pct"], 2., places=4)
        self.assertEqual(report["empty_spatial_bins"], 15 * len(LIT_PHASES))
        for phase in report["phases"]:
            self.assertEqual(phase["pooled"]["samples"], phase["end"] - phase["start"] + 1)
            self.assertIsNone(phase["cross_seed_noise"]["reference_rms"])
            self.assertIsNone(phase["spatial_bins"][-1]["passed"])
        json.dumps(report, allow_nan=False)

    def test_pooled_cancellation_does_not_hide_a_seed_failure(self):
        pairs = [_pair("wall", i, .1, .1) for i in range(3)]
        pairs.append(_pair("wall", 3, .1, .106))
        report = compare_quality("wall", pairs)
        self.assertFalse(report["passed"])
        self.assertLess(report["max_pooled_pct"], 3.0)
        self.assertEqual(report["worst_seed"]["seed"], 3)
        self.assertAlmostEqual(report["max_seed_pct"], 6.0, places=4)

    def test_spatial_cancellation_does_not_hide_a_bin_failure(self):
        pair = _pair("seam", 42131, .1, [[.115, .1, .1], [.085, .1, .1]])
        report = compare_quality("seam", [pair])
        self.assertFalse(report["passed"])
        self.assertAlmostEqual(report["max_pooled_pct"], 0., places=4)
        self.assertAlmostEqual(report["max_bin_pct"], 15., places=4)
        self.assertEqual(report["worst_bin"]["channel"], "R")
        self.assertTrue(all(row["kind"] == "bin" for row in report["failures"]))

    def test_pooled_limit_is_stricter_than_single_seed_and_bin_limits(self):
        report = compare_quality("wall", [_pair("wall", 2603, .1, .104)])
        self.assertFalse(report["passed"])
        self.assertAlmostEqual(report["max_pooled_pct"], 4., places=4)
        self.assertTrue(all(row["kind"] == "pooled" for row in report["failures"]))

    def test_low_signal_explicit_absolute_check(self):
        good = compare_quality("wall", [_pair("wall", 17389, [0.0, .1, .1], [5.e-8, .1, .1])])
        self.assertTrue(good["passed"])
        self.assertIsNone(good["phases"][0]["pooled"]["relative_error_pct"][0])
        self.assertEqual(good["phases"][0]["pooled"]["channels"][0], "low_signal_absolute")
        self.assertAlmostEqual(good["worst_low_signal"]["absolute_mean_error"], 5.e-8)
        bad = compare_quality("wall", [_pair("wall", 17389, [0.0, .1, .1], [2.e-7, .1, .1])])
        self.assertFalse(bad["passed"])
        self.assertAlmostEqual(bad["worst_low_signal"]["absolute_mean_error"], 2.e-7)
        json.dumps(good, allow_nan=False)

    def test_empty_lit_phase_does_not_pass(self):
        report = compare_quality(
            "wall", [_pair("wall", 17389, .1, .1, no_ready=((35, 49),))])
        self.assertFalse(report["passed"])
        self.assertEqual(report["phases"][1]["pooled"]["samples"], 0)
        self.assertIn("no_hits", [row["reason"] for row in report["failures"]])

    def test_cross_seed_noise_uses_the_intersection_of_real_hits(self):
        pairs = [_pair("seam", seed, float(seed), float(seed),
                       hits=(True, seed != 1)) for seed in (1, 2, 3, 4)]
        report = compare_quality("seam", pairs)
        self.assertTrue(report["passed"])
        noise = report["phases"][0]["cross_seed_noise"]
        self.assertEqual(noise["common_pixels_times_ticks"], 19)
        self.assertEqual(noise["common_ticks"], 19)
        np.testing.assert_allclose(noise["reference_rms"], np.sqrt(1.25))
        np.testing.assert_array_equal(noise["cache_rms"], noise["reference_rms"])

    def test_nonfinite_qualified_rgb_is_rejected(self):
        pair = _pair("wall", 2603, .1, float("inf"))
        with self.assertRaisesRegex(ValueError, "Nonfinite"):
            compare_quality("wall", [pair])


if __name__ == "__main__":
    unittest.main()

"""Offline display-error fixtures with known edge and mask support."""
import json
import unittest

import numpy as np

import quality


def gray(values, dtype=np.uint8):
    return np.repeat(np.asarray(values, dtype=dtype)[..., None], 3, axis=2)


def all_pixels(base, candidate, warm):
    result = quality.measure(base, candidate, warm, {"all": np.ones(warm.shape[:2], bool)})
    json.dumps(result, allow_nan=False)
    return result["regions"]["all"]


class RecoveryQuality(unittest.TestCase):
    def test_extrema_bias_and_percentile(self):
        warm = gray([[255, 0]])
        base = gray([[0, 5]])
        row = all_pixels(base, warm.astype(np.float32), warm)
        self.assertEqual((row["pixels"], row["edges"], row["strongEdges"]), (2, 1, 1))
        for key, value in dict(mae=130, rms=np.sqrt((255**2+25)/2), bias=-125,
                               p95=242.5, peak=255, gradientMAE=260, gradientGain=-5/255).items():
            self.assertAlmostEqual(row["base"][key], value)
        for key in ("mae", "rms", "bias", "p95", "peak", "gradientMAE"):
            self.assertEqual(row["candidate"][key], 0.)
        self.assertAlmostEqual(row["candidate"]["strongGradientGain"], 1.)

    def test_display_rgb_and_fractional_codes(self):
        black = np.zeros((1, 1, 3), np.uint8)
        red = black.astype(np.float32)
        red[0, 0, 0] = 12.5
        row = all_pixels(red, black, black)
        self.assertAlmostEqual(row["base"]["bias"], 12.5*.2126)
        self.assertEqual((row["edges"], row["strongEdges"]), (0, 0))
        for key in ("gradientGain", "gradientMAE", "gradientRMS", "strongGradientMAE", "strongGradientGain"):
            self.assertIsNone(row["base"][key])

    def test_strong_edges_chosen_only_by_warm_reference(self):
        warm = gray([[0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 101]])
        candidate = gray([[0, 0, 200, 0, 0, 0, 0, 0, 0, 1, 51]])
        row = all_pixels(warm, candidate, warm)
        self.assertEqual(row["strongEdges"], 1)
        self.assertAlmostEqual(row["strongThreshold"], 10.9)
        self.assertAlmostEqual(row["candidate"]["strongGradientGain"], .5)
        self.assertAlmostEqual(row["candidate"]["strongGradientMAE"], 50.)
        self.assertGreater(row["candidate"]["gradientRMS"], row["warmGradientRMS"])

    def test_native_adjacency_and_nonrectangular_masks(self):
        mask = np.array([[1, 0, 1], [1, 0, 0]], bool)
        warm = gray([[10, 230, 80], [30, 230, 230]])
        flat = gray([[10, 10, 10], [10, 10, 10]])
        reverse = gray([[30, 230, 80], [10, 230, 230]])
        row = quality.measure(flat, reverse, warm, {"edge": mask})["regions"]["edge"]
        self.assertEqual((row["pixels"], row["edges"]), (3, 1))
        self.assertAlmostEqual(row["warmGradientRMS"], 20.)
        self.assertEqual(row["base"]["gradientGain"], 0.)
        self.assertAlmostEqual(row["candidate"]["gradientGain"], -1.)
        self.assertAlmostEqual(row["candidate"]["gradientMAE"], 40.)

    def test_flat_reference_has_no_contrast_ratio(self):
        warm = gray([[50, 50], [50, 50]])
        row = all_pixels(warm, gray([[25, 75], [25, 75]]), warm)
        self.assertEqual(row["edges"], 4)
        self.assertEqual(row["strongEdges"], 0)
        self.assertIsNone(row["candidate"]["gradientGain"])
        self.assertAlmostEqual(row["candidate"]["gradientMAE"], 25.)
        self.assertIsNone(row["candidate"]["strongGradientGain"])

    def test_reject_invalid_inputs(self):
        a = gray([[0, 1]])
        for bad in (a.astype(float), a[..., :2], a[0], a[:, :1], a.astype(np.float32)-1,
                    a.astype(np.float32)+256, a.astype(np.float32)+np.nan, a.astype(np.float32)+np.inf):
            with self.assertRaises(ValueError):
                all_pixels(a, bad, a)
        for masks in ({}, {"x": np.zeros((1, 2), bool)}, {"x": np.ones((1, 2), np.uint8)},
                      {"x": np.ones((2, 1), bool)}, {"": np.ones((1, 2), bool)}):
            with self.assertRaises(ValueError):
                quality.measure(a, a, a, masks)

    def test_2k_windows_follow_the_post_event_pose(self):
        cut, obj = quality.windows("cut"), quality.windows("object")
        self.assertEqual(set(cut), set(obj))
        self.assertEqual(cut, quality.windows("warmcut"))
        self.assertEqual(cut, quality.windows("mark"))
        self.assertEqual(obj, quality.windows("warmobject"))
        self.assertGreater(cut["table"][0], obj["table"][0])
        self.assertTrue({"ceiling", "wall", "sofa", "hearth", "mirrorEdge", "table", "windowEdge"} <= set(cut))
        for windows in (cut, obj):
            for x, y, width, height in windows.values():
                self.assertTrue(0 <= x < x+width <= 2560 and 0 <= y < y+height <= 1440)
        with self.assertRaises(ValueError):
            quality.windows("unknown")


if __name__ == "__main__":
    unittest.main()

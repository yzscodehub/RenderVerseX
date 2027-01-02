"""Synthetic checks for paired display and linear specular statistics."""
import json
import unittest

import numpy as np

import metrics


def captures():
    # Two rows with different horizontal and vertical slopes, under shared motion.
    grid = np.array([[10, 20, 30], [50, 60, 70]], dtype=np.float32)
    moving = np.broadcast_to(grid[None, None, :, :, None], (2, 3, 2, 3, 3)).copy()
    moving[:, 1] += 10
    moving[:, 2] += 40
    seq = {k: moving.copy() for k in ("raw", "filtered", "full", "extra")}
    hold = {k: v[:, -1].copy() for k, v in seq.items()}
    return seq, hold, {"all": np.ones(grid.shape, bool)}


class Display(unittest.TestCase):
    def test_shared_motion_and_blur(self):
        seq, hold, masks = captures()
        seq["filtered"] *= .5
        seq["filtered"] += 3
        result = metrics.measure(seq, hold, masks)
        self.assertEqual(json.loads(json.dumps(result, allow_nan=False)), result)
        region = result["regions"]["all"]
        self.assertEqual(region["edges"], 7)
        row = region["modes"]["filtered"]
        self.assertAlmostEqual(row["gradientGain"], .5)
        self.assertAlmostEqual(row["crossSeedGradientGain"], .5)
        self.assertAlmostEqual(row["gradientMAE"], 80 / 7)
        self.assertAlmostEqual(row["crossSeedFullPower"], 5200 / 7)
        self.assertEqual(len(row["gradientByFrame"]), 3)
        original = region["modes"]["extra"]
        self.assertAlmostEqual(original["changeMAE"], 20)
        self.assertAlmostEqual(original["changeP95"], 30)
        self.assertAlmostEqual(original["flickerRMS"], 0)
        self.assertAlmostEqual(original["gradientGain"], 1)

    def test_common_residual_and_seed_flicker(self):
        seq, hold, masks = captures()
        seq["raw"][0, 1] += 2
        seq["raw"][1, 1] -= 2
        hold["raw"] += 5
        hold["filtered"][0] -= 3
        hold["filtered"][1] += 3
        rows = metrics.measure(seq, hold, masks)["regions"]["all"]["modes"]
        a, b = rows["raw"], rows["filtered"]
        self.assertAlmostEqual(a["endpointBias"], -5)
        self.assertAlmostEqual(a["endpointCrossPower"], 25)
        self.assertAlmostEqual(a["endpointP95"], 5)
        self.assertAlmostEqual(a["flickerRMS"], np.sqrt(8))
        self.assertAlmostEqual(a["fullMAE"], 0)
        self.assertAlmostEqual(b["endpointMeanMAE"], 0)
        self.assertAlmostEqual(b["endpointMAE"], 3)
        self.assertAlmostEqual(b["endpointCrossPower"], -9)

    def test_no_bridges_and_single_pose(self):
        seq, hold, masks = captures()
        seq = {k: v[:1, -1:] for k, v in seq.items()}
        hold = {k: v[:1] for k, v in hold.items()}
        masks["isolated"] = np.array([[1, 0, 1], [0, 1, 0]], bool)
        masks["vertical"] = np.array([[0, 1, 0], [0, 1, 0]], bool)
        seq["raw"][0, 0, 0, 1] += 40
        regions = metrics.measure(seq, hold, masks)["regions"]
        self.assertEqual(regions["isolated"]["edges"], 0)
        isolated = regions["isolated"]["modes"]["raw"]
        for key in ("gradientGain", "gradientMAE", "flickerRMS", "endpointCrossPower", "changeMAE"):
            self.assertNotIn(key, isolated)
            self.assertIn(key, isolated["omitted"])
        vertical = regions["vertical"]["modes"]["raw"]
        self.assertAlmostEqual(vertical["gradientGain"], 0)
        self.assertAlmostEqual(vertical["gradientMAE"], 40)
        self.assertAlmostEqual(vertical["endpointMAE"], 20)
        self.assertAlmostEqual(vertical["endpointP95"], 38)

    def test_flat_reference(self):
        seq, hold, masks = captures()
        seq["full"].fill(0)
        row = metrics.measure(seq, hold, masks)["regions"]["all"]["modes"]["raw"]
        self.assertIn("gradientGain", row["omitted"])
        self.assertIn("crossSeedGradientGain", row["omitted"])
        self.assertGreater(row["gradientMAE"], 0)

    def test_cross_seed_gradient_excludes_self_products(self):
        seq, hold, _ = captures()
        masks = {"pair": np.array([[1, 1, 0], [0, 0, 0]], bool)}
        for key, slopes in (("full", (2, 6)), ("raw", (4, 2))):
            for seed, slope in enumerate(slopes):
                seq[key][seed, :, 0, 1] = seq[key][seed, :, 0, 0] + slope
        row = metrics.measure(seq, hold, masks)["regions"]["pair"]["modes"]["raw"]
        self.assertAlmostEqual(row["gradientGain"], 3 / 4)
        self.assertAlmostEqual(row["crossSeedFullPower"], 12)
        self.assertAlmostEqual(row["crossSeedGradientGain"], 14 / 12)

    def test_bad_inputs(self):
        seq, hold, masks = captures()
        for bad in ({}, {"x": np.ones((3, 2), bool)}, {"x": np.zeros((2, 3), bool)},
                    {"x": masks["all"].astype(np.int32)}):
            with self.assertRaises(ValueError):
                metrics.measure(seq, hold, bad)
        for bad in ({}, {**hold, "raw": hold["raw"][1:]}, {**hold, "full": hold["full"].astype(float)}):
            with self.assertRaises(ValueError):
                metrics.measure(seq, bad, masks)
        for invalid in (np.nan, np.inf, -1, 256):
            seq["extra"][0, 0, 0, 0, 0] = invalid
            with self.assertRaises(ValueError):
                metrics.measure(seq, hold, masks)


class Linear(unittest.TestCase):
    def test_shadows_peak_and_noise(self):
        raw = np.repeat(np.array([[[0, 1, 3, 400]], [[0, 3, 5, 600]]], np.float32)[..., None], 3, axis=-1)
        filtered = np.broadcast_to(raw.mean(axis=0), raw.shape).copy()
        filtered[:, 0, 0] = .25
        filtered[:, 0, -1] = 490
        result = metrics.linear(raw, filtered, np.ones((1, 4), bool))
        json.dumps(result, allow_nan=False)
        self.assertAlmostEqual(result["raw"]["noiseRMS"], np.sqrt(5001))
        self.assertAlmostEqual(result["filtered"]["noiseRMS"], 0)
        self.assertAlmostEqual(result["raw"]["peakY"], 500)
        self.assertAlmostEqual(result["raw"]["samplePeakY"], 600)
        self.assertAlmostEqual(result["dark"]["biasY"], .125)
        self.assertAlmostEqual(result["bright"]["biasY"], -10)
        self.assertAlmostEqual(result["biasY"], -9.75 / 4)
        self.assertAlmostEqual(result["peakAbsY"], 10)

    def test_one_seed_black_and_invalid(self):
        a = np.zeros((1, 2, 3, 3), np.float32)
        mask = np.ones((2, 3), bool)
        result = metrics.linear(a, a, mask)
        self.assertNotIn("noiseRMS", result["raw"])
        self.assertIn("raw.noiseRMS", result["omitted"])
        self.assertEqual(result["bright"]["pixels"], 6)
        self.assertEqual(result["peakAbsY"], 0)
        for bad in (a - 1, a + np.inf, a[:, :, :2], a.astype(np.float64)):
            with self.assertRaises(ValueError):
                metrics.linear(a, bad, mask)


if __name__ == "__main__":
    unittest.main()

"""Analytic signals for the offline motion measurements."""
import json
import unittest

import numpy as np

from motion import MODES, measure


def captures(seeds=2):
    # A common, nonlinear camera signal plus spatial and persistent seed offsets.
    values = np.array([30, 40, 70], dtype=np.float32)[None, :, None, None, None]
    rgb = np.broadcast_to(values, (seeds, 3, 2, 3, 3)).copy()
    rgb += np.arange(seeds, dtype=np.float32)[:, None, None, None, None]
    rgb[:, :, 1] += 20
    sequence = {key: rgb.copy() for key in MODES}
    hold = {key: rgb[:, -1].copy() for key in MODES}
    masks = {"pair": np.array([[True, False, False], [False, False, True]]),
             "single": np.array([[False, True, False], [False, False, False]])}
    return sequence, hold, masks


class Motion(unittest.TestCase):
    def test_shared_motion_is_not_noise(self):
        result = measure(*captures())
        self.assertEqual(json.loads(json.dumps(result, allow_nan=False)), result)
        pair = result["regions"]["pair"]
        self.assertEqual(pair["pixels"], 2)
        for row in pair["modes"].values():
            self.assertAlmostEqual(row["changeMAE"], 20.)
            self.assertAlmostEqual(row["changeP95"], 30.)
            for key in ("flickerRMS", "endpointBias", "endpointP95", "fullMAE", "fullP95"):
                self.assertAlmostEqual(row[key], 0.)

    def test_opposed_noise_and_matching_seed_means(self):
        for offsets, expected in (([2, -2], np.sqrt(8.)), ([2, 0, -2], 2.)):
            sequence, hold, masks = captures(len(offsets))
            for seed, offset in enumerate(offsets):
                sequence["hybrid"][seed, 1, 0, 1] += offset
            regions = measure(sequence, hold, masks)["regions"]
            row = regions["single"]["modes"]["hybrid"]
            self.assertAlmostEqual(row["flickerRMS"], expected)
            self.assertAlmostEqual(row["changeMAE"], 20.)
            self.assertAlmostEqual(row["fullMAE"], 0.)
            self.assertAlmostEqual(regions["pair"]["modes"]["hybrid"]["flickerRMS"], 0.)

    def test_endpoint_pairs_before_averaging(self):
        sequence, hold, masks = captures()
        # Four signed errors in the two-pixel ROI are -10, 0, 0, 10.
        hold["ssr"][0, 0, 0] += 10
        hold["ssr"][1, 1, 2] -= 10
        row = measure(sequence, hold, masks)["regions"]["pair"]["modes"]["ssr"]
        self.assertAlmostEqual(row["endpointBias"], 0.)
        self.assertAlmostEqual(row["endpointMAE"], 5.)
        self.assertAlmostEqual(row["endpointP95"], 10.)
        self.assertAlmostEqual(row["endpointFullMAE"], 0.)
        self.assertAlmostEqual(row["holdFullMAE"], 5.)

    def test_full_distance_and_display_luma(self):
        sequence, hold, masks = captures()
        sequence["off"][:, -1, 0, 1, 0] -= 30
        row = measure(sequence, hold, masks)["regions"]["single"]["modes"]["off"]
        self.assertAlmostEqual(row["endpointBias"], -30 * .2126)
        self.assertAlmostEqual(row["endpointFullMAE"], 30 * .2126)
        self.assertAlmostEqual(row["fullMAE"], 10 * .2126)
        self.assertAlmostEqual(row["fullP95"], 27 * .2126)
        self.assertAlmostEqual(row["holdFullMAE"], 0.)

    def test_invalid_inputs(self):
        with self.assertRaises(ValueError):
            measure(*captures(1))
        sequence, hold, masks = captures()
        for bad in ({}, {"a": np.zeros((2, 3), bool)}, {"a": np.ones((3, 2), bool)},
                    {"a": np.ones((2, 3), np.uint8)}, {"": masks["pair"]}):
            with self.assertRaises(ValueError):
                measure(sequence, hold, bad)
        for bad in ({}, {k: v[:, :2] for k, v in sequence.items()},
                    {**sequence, "ssr": sequence["ssr"].astype(np.float64)},
                    {**sequence, "hybrid": sequence["hybrid"][:, :, :, :1]}):
            with self.assertRaises(ValueError):
                measure(bad, hold, masks)
        with self.assertRaises(ValueError):
            measure(sequence, {**hold, "full": hold["full"][:1]}, masks)
        for value in (np.nan, np.inf, -1., 256.):
            # Invalid pixels outside every ROI must also be rejected.
            hold["hybrid"][0, 1, 0, 0] = value
            with self.assertRaises(ValueError):
                measure(sequence, hold, masks)


if __name__ == "__main__":
    unittest.main()

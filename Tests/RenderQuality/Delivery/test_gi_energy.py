"""Reconstruct signed energy deltas independently of file IO."""
from copy import deepcopy
import unittest

import numpy as np

import gi_energy as audit


def bits(values):
    return np.asarray(values, dtype="<f2").view("<u2")


class EnergyTests(unittest.TestCase):
    def setUp(self):
        # IDs straddle x=32 and y=32 and two records share one tile.
        self.obs = dict(ids=np.array([0, 1, 64, 20480]), positions=np.zeros((4, 2), dtype=int),
                        donors=bits(np.ones((4, 2, 4))), estimate=bits(np.ones((4, 3))),
                        held=bits(np.zeros((4, 2, 3))))
        self.sim = deepcopy(self.obs)
        self.sim["held"] = bits(np.ones((4, 2, 3)))
        self.base = np.zeros(audit.stages.GRID, np.int64)
        self.after = self.base.copy()
        self.after[0, 0] = 4*audit.UNIT
        self.after[1, 0] = self.after[0, 1] = 2*audit.UNIT

    def test_exact_prediction_and_repeated_region_accumulation(self):
        accounted = audit.attributed_delta(self.obs, self.sim, self.base, self.after)
        self.assertEqual(accounted, dict(deltaRGB=[8, 8, 8], changedTiles=3, heldPixels=8))
        self.after[3, 0, 1] += 1
        with self.assertRaises(ValueError):
            audit.attributed_delta(self.obs, self.sim, self.base, self.after)

    def test_changed_source_donor_or_output_is_not_a_pair(self):
        for field in ("positions", "donors", "ids", "held"):
            bad = deepcopy(self.sim)
            bad[field].flat[0] += 1
            with self.subTest(key=field), self.assertRaises(ValueError):
                audit.attributed_delta(self.obs, bad, self.base, self.after)

    def test_signed_and_absolute_errors_and_zero_class_do_not_cancel(self):
        self.obs["held"][:, 0] = bits([2, 2, 2])
        detail = audit.section([self.obs])
        self.assertEqual(detail["totalDelta"], 0)
        self.assertEqual(detail["zeroReference"], 4)
        self.assertEqual(detail["deltaWhenZero"], 12)
        self.assertEqual(detail["deltaWhenPositive"], -12)
        with self.assertRaises(ValueError):
            audit.compare_signal(self.base, self.after)
        a = self.after.copy()
        a[0, 0, 0] -= 1
        a[2, 1, 0] += 1
        difference = audit.compare_signal(self.after, a)
        self.assertEqual(difference["relativeSum"], 0)
        self.assertGreater(difference["absoluteTileChange"], 0)
        self.assertEqual(difference["changedTiles"], 2)


if __name__ == "__main__":
    unittest.main()

"""Exercise the optical and coverage gates with no GPU or scene data."""
import unittest

import numpy as np

from audit_gorge import STRIDES, comparable, compare_attachments


def pair():
    full = [np.zeros(5, dtype=f"<u{stride}") for stride in STRIDES]
    full[3][:] = [0, 453, 454, 455, 453]
    lite = [a.copy() for a in full]
    for layer in (0, 1):
        lite[layer][[1, 2, 4]] = 7
    return full, lite


class OpticalTests(unittest.TestCase):
    def test_samples_and_final_ownership_have_distinct_semantics(self):
        self.assertEqual(compare_attachments(*pair()), {"211": 2, "212": 1})

    def test_depth_identity_emissive_or_non_target_drift(self):
        for layer in range(5):
            full, lite = pair()
            lite[layer][3] = 1
            with self.subTest(layer=layer), self.assertRaises(ValueError):
                compare_attachments(full, lite)

    def test_inactive_target_and_nonfinite_depth(self):
        full, lite = pair()
        lite[0][2] = 0
        with self.assertRaises(ValueError):
            compare_attachments(full, lite)
        full, lite = pair()
        for planes in (full, lite):
            planes[4].view("<f4")[0] = np.nan
        with self.assertRaises(ValueError):
            compare_attachments(full, lite)

    def test_coverage_is_a_constraint_invocations_are_observations(self):
        values = dict(iaVertices=3, iaPrimitives=1, vs=3, clipIn=1, clipOut=1, samples=2, ps=4)
        row = dict(draws=[dict(sourceNodeIndex=65, draw=1, counters=values)])
        baseline = comparable(row)
        values.update(vs=4, ps=8)
        self.assertEqual(comparable(row), baseline)
        for field in ("iaPrimitives", "iaVertices", "clipIn", "clipOut", "samples"):
            values[field] += 1
            self.assertNotEqual(comparable(row), baseline)
            values[field] -= 1


if __name__ == "__main__":
    unittest.main()

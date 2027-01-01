import unittest
import numpy as np

from transport import compare_lighting


class TransportTest(unittest.TestCase):
    def test_secondary_change_and_unchanged_multiplier(self):
        # Four receivers, with only the two surface returns getting brighter.
        rgb = np.ones((4, 3))
        trial = rgb.copy()
        trial[:2] += .25
        first = np.array([1., -3., 65504., -65504.])
        result = compare_lighting(rgb, trial * .5, trial, first, .5)
        self.assertEqual(result["above"], 6)
        self.assertEqual(result["below"], 0)
        self.assertEqual(result["receiverOutside"], 0)
        self.assertEqual(result["outsideByNearest"], dict(opaque=3, thin=3, sky=0, rejected=0))
        self.assertTrue(result["consistent"])
        self.assertFalse(compare_lighting(rgb, trial, trial, first, .5)["consistent"])

    def test_counterexamples_are_visible(self):
        x = np.ones((1, 3))
        for distance, scale in [(65504., 1.2), (1., .98), (-65504., 2.)]:
            with self.subTest(distance=distance):
                result = compare_lighting(x, x * scale, x * scale, np.array([distance]), 1.)
                self.assertFalse(result["consistent"])
        s = x.astype(np.float16)
        self.assertTrue(compare_lighting(s, s, s, np.array([1.]), 1.)["consistent"])
        with self.assertRaises(RuntimeError):
            compare_lighting(x, x, x, np.array([0.]), 1.)


if __name__ == "__main__":
    unittest.main()

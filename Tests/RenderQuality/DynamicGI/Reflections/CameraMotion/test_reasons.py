import unittest

import numpy as np

import reasons


class RejectionTests(unittest.TestCase):
    def test_history_rgb_and_depth_output_code_remains_untouched(self):
        original = (reasons.cook.SOURCE/reasons.cook.PROGRAM).read_text("utf8")
        altered = reasons.instrument(original)
        self.assertEqual(original.count("return false;"), altered.count("return false;"))
        self.assertEqual(original.split("output.HistoryColorCandidate =")[1],
                         altered.split("output.HistoryColorCandidate =")[1])
        self.assertIn("output.ResolvedColor.a = float(observedReason);", altered)
        self.assertIn("stochasticCount = accepted ? min(historySample.a + 1.0, movingGI ? 8.0 : 256.0)", altered)
        with self.assertRaises(ValueError):
            reasons.instrument(original.replace("return false;", "return (false);", 1))

    def test_only_receiver_pixels_enter_the_counts(self):
        age = np.array([[1., 1., 1., 2., 6.]])
        labels = np.array([[1., 6., 11., 0., 0.]])
        mask = np.array([[False, True, True, True, True]])
        counts = reasons.classify(np.stack([age,labels],axis=2), age, mask)
        self.assertEqual(sum(counts.values()), 4)
        self.assertEqual(counts["depthMismatch"], 1)
        self.assertEqual(counts["motionOverFour"], 1)
        self.assertEqual(counts["accepted"], 2)

    def test_rejects_corrupt_or_unaccounted_history_and_mask(self):
        values = np.array([[[2., 0.], [1., 7.]]])
        mask = np.array([[True, True]])
        for label in (0., 1., -1., 3.5, 14., 15., np.nan):
            trial = values.copy()
            trial[0,1,1] = label
            with self.assertRaises(ValueError):
                reasons.classify(trial, values[:,:,0], mask)
        with self.assertRaises(ValueError):
            reasons.classify(values, np.array([[3., 1.]]), mask)
        with self.assertRaises(ValueError):
            reasons.classify(values, values[:,:,0], ~mask)


if __name__ == "__main__":
    unittest.main()

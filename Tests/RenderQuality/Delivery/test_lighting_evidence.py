"""The extra shadow words must not alias the ray count or the first source record."""
import unittest

import numpy as np

import lighting_evidence as audit


class VisibilityTests(unittest.TestCase):
    def test_layout_and_coverage(self):
        data = np.arange(1024, dtype="<u4")
        data[0] = 0x52565832
        observed = audit.visibility(data)
        self.assertEqual(observed["position"], [44, 45])
        self.assertEqual(observed["origin"], [52, 53])
        self.assertEqual(observed["transport"], [62, 63])
        self.assertFalse(any(51 in values for values in observed.values()))
        for i in (0, 44, 58, 62):
            trial = data.copy()
            trial[i:i+2] = 0
            with self.assertRaises(ValueError):
                audit.visibility(trial)
        data[0] -= 1
        with self.assertRaises(ValueError):
            audit.visibility(data)


if __name__ == "__main__":
    unittest.main()

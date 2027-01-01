"""Independent controls for storage range, precision and cohort comparison."""

import unittest

import numpy as np

import check_storage as audit


class StorageTests(unittest.TestCase):
    def test_zero_subnormal_and_normal_boundary(self):
        self.assertEqual(audit.precision(0)["newHalf"], 0)
        self.assertTrue(audit.precision(2**-21)["underflowToZero"])
        self.assertEqual(audit.precision(2**-20)["decoded"], 2**-20)
        self.assertEqual(audit.precision(2**-10)["newHalf"], 2**-14)
        self.assertEqual(audit.precision(0.1)["decodedMinusOld"], 0.0)

    def test_half_domain_against_independent_vectorized_cast(self):
        values = np.arange(0x7c00, dtype="<u2").view("<f2").astype(np.float32)
        restored = (values / 16.0).astype(np.float16).astype(np.float32) * 16.0
        model = audit.numerical()
        self.assertEqual(int((values != restored).sum()), model["changed"])
        self.assertEqual(int(((values > 0) & (restored == 0)).sum()), model["zeroed"])
        self.assertEqual(float(np.abs(restored-values).max()), model["maxAdditionalAbsoluteError"])

    def test_bright_samples_keep_extended_range(self):
        actual = audit.precision(66755.609375)
        self.assertIsNone(actual["oldHalf"])
        self.assertEqual(actual["decoded"], 66752)
        self.assertEqual(audit.precision(106877.6796875)["decoded"], 106880)
        self.assertEqual(audit.precision(65504*16)["decoded"], 65504*16)
        self.assertIsNone(audit.precision(65504*16+1)["decoded"])
        for invalid in (-1.0, float("nan"), float("inf")):
            with self.assertRaises(ValueError):
                audit.precision(invalid)

    def test_registered_range_replay_and_malformed_values(self):
        line = "[info] Scene GI range: frame=147, incidentPeak=66755.61, storedPeak=4172.2256"
        self.assertEqual(audit.ranges(line, 211, 66755.6094)[0]["decoded"], 66752)
        for other in (line+"\n"+line, line.replace("147", "212"), line.replace("4172", "4166"),
                      line.replace("66755.61", "nan"), line.replace("66755.61", "1e20")):
            with self.assertRaises(ValueError):
                audit.ranges(other, 211, 66755.6094)
        with self.assertRaises(ValueError):
            audit.ranges("", 147, 66755.6094)

    def test_dark_mask_is_defined_on_the_first_image(self):
        before = np.array([[0,0,0],[1,5,2],[32,1,0],[0,33,0],[255,16,128]], dtype=np.uint8)
        after = np.array([[1,2,3],[0,0,0],[32,1,0],[0,0,0],[255,16,127]], dtype=np.uint8)
        d = audit.differences(before, after)
        self.assertEqual((d["dark"]["pixels"], d["dark"]["changed"]), (3,2))
        self.assertEqual((d["darkToBlack"],d["blackToNonzero"]), (1,1))
        self.assertEqual(d["full"]["peak"], 33)
        self.assertEqual(d["full"]["beyondOneCode"], 3)
        self.assertEqual(audit.differences(after,after)["full"]["changed"], 0)
        with self.assertRaises(ValueError):
            audit.differences(before,after[1:])


if __name__ == "__main__":
    unittest.main()

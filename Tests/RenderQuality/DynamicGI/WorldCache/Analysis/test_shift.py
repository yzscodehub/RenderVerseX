import unittest

from response_shift import separate


class ShiftTests(unittest.TestCase):
    def test_static_offset_preserves_dynamics(self):
        r = separate([0,245],[10,255],[12,243],[22,253])
        self.assertEqual(r["directToDirect"],r["reuseToReuse"])
        self.assertEqual(r["changeDifference"]["mae"],0)
        self.assertEqual(r["endpointShift"]["mae"],10)

    def test_absolute_value_cancellation(self):
        r = separate([255],[255],[0],[255])
        self.assertEqual(r["reuseToReuse"]["mae"],0)
        self.assertEqual(r["reuseToDirect"]["mae"],255)
        self.assertEqual(r["changeDifference"]["signedMean"],-255)

    def test_shape_or_empty(self):
        for left in ([],[1,2]):
            with self.assertRaises(ValueError):
                separate(left,[2],[2],[2])
        with self.assertRaises(ValueError):
            separate([],[],[],[])


if __name__ == "__main__":
    unittest.main()

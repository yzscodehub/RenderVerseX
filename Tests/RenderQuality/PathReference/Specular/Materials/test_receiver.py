"""Check that the receiver experiment changes one factor without selecting away failures."""
import unittest

import numpy as np

import receiver


class ReceiverTest(unittest.TestCase):
    def test_no_change_to_transport(self):
        shader = (receiver.cook.SOURCE / receiver.INCLUDE).read_text(encoding="utf-8-sig")
        control = receiver.unit_source(shader)
        self.assertEqual(control.replace("sum * (1.0 * RVXExposureProducerScale",
                                         "sum * ((-tag) * RVXExposureProducerScale"), shader)
        with self.assertRaises(RuntimeError):
            receiver.unit_source(control)
        with self.assertRaises(RuntimeError):
            receiver.unit_source(shader + shader)

    def setUp(self):
        self.roles = dict(Floor=np.array([True, False, False, False]),
                          TableWood=np.array([False, True, False, False]),
                          Paneling=np.array([False, False, True, False]))
        self.control = {field: np.zeros(4) for field in receiver.GUIDES}
        self.control.update(tag=np.array([-.5, -.25, -1., 0.]),
                            active=np.array([True, True, True, False]),
                            eligible=np.array([True, True, True, False]),
                            raw=np.array([[4, 8, 2, 1], [2, 4, 8, -1], [4, 1, 1, 2],
                                          [0, 0, 0, 0]], dtype=np.float16))
        self.actual = {k:v.copy() for k,v in self.control.items()}
        self.actual["raw"][:, :3] *= -self.actual["tag"][:, None]

    def compare(self):
        return receiver.compare_signals(self.actual, self.control, self.roles)

    def test_identical_incident_light(self):
        self.assertTrue(all(r["outside"] == 0 for r in self.compare().values()))
        self.actual["raw"][0,0] = 1
        self.assertEqual(self.compare()["Floor"]["outside"], 1)

    def test_nearest_distance_alone_is_not_a_path_witness(self):
        for field in receiver.GUIDES:
            before = self.actual[field].copy()
            self.actual[field][0] = not bool(self.actual[field][0])
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                self.compare()
            self.actual[field] = before
        self.actual["raw"][0, 3] = -1
        with self.assertRaises(RuntimeError):
            self.compare()

    def test_unaccounted_active_receiver(self):
        self.roles["Floor"][0] = False
        with self.assertRaises(RuntimeError):
            self.compare()


if __name__ == "__main__":
    unittest.main()

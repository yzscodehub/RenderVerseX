import copy
import unittest

import numpy as np

import linked_filter as audit


class IsolationTest(unittest.TestCase):
    def setUp(self):
        self.x = dict(tick=118, imageSha256="f"*64,
                      linear={k: dict(plane="a"*64, grid="b"*64) for k in audit.stages.STAGES})
        self.y = copy.deepcopy(self.x)
        self.a = {k: np.ones(audit.stages.GRID, dtype=np.int64) for k in audit.stages.STAGES}
        self.b = copy.deepcopy(self.a)

    def check(self, arm=audit.capture.BASE, paired=True):
        frame = dict(tick=118, checks=dict(paired=paired))
        audit.isolate(frame, arm, self.x, self.y, self.a, self.b)
        return frame["passed"]

    def test_intervention_includes_first_pass_for_probes_only(self):
        self.b["spatial1"][0, 2] = 3
        self.y["linear"]["spatial1"]["plane"] = "d"*64
        self.assertTrue(self.check())
        self.assertFalse(self.check(audit.capture.FULL))

    def test_equal_tile_sums_do_not_override_a_different_raw_digest(self):
        self.y["linear"]["raw"]["plane"] = "c"*64
        self.assertFalse(self.check())

    def test_equal_digest_cannot_hide_changed_grid_or_display(self):
        self.b["raw"][2, 2] = 6
        self.assertFalse(self.check(audit.capture.REUSE))
        self.b["raw"][2, 2] = 1
        self.y["imageSha256"] = "d"*64
        self.assertFalse(self.check(audit.capture.FULL))
        self.assertTrue(self.check(audit.capture.OBSERVE))

    def test_preserve_prior_checks_and_frame_identity(self):
        self.assertFalse(self.check(paired=False))
        self.y["tick"] = 119
        with self.assertRaises(ValueError):
            self.check()


if __name__ == "__main__":
    unittest.main()

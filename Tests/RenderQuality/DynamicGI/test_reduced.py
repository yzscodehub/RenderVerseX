"""CPU regressions for independent sampling, quality and frame budget decisions."""
import unittest

from reduced import check_work, detail_pass, fingerprint


class RayBudget(unittest.TestCase):
    def test_detects_ignored_quality_setting_and_missing_visibility_work(self):
        source = dict(rays=40000, hits=36000, visible=400, emitted=440, lights=2, sceneRevision=4, truncated=0)
        reduced = dict(source, rays=10000, hits=9000, emitted=110, visible=100)
        check_work(source, reduced, 1)
        for row in (source, dict(reduced, lights=1), dict(reduced, visible=0), dict(reduced, truncated=1),
                    dict(reduced, sceneRevision=5)):
            with self.assertRaises(ValueError):
                check_work(source, row, 1)

    def test_fingerprint_removes_only_samples(self):
        proof = dict(renderConfiguration="room-gi-samples=1|view=hero", adapter="GPU")
        self.assertEqual(fingerprint(proof, 1), dict(renderConfiguration="view=hero", adapter="GPU"))
        for bad in ("room-gi-samples=2", "room-gi-samples=1|room-gi-samples=2"):
            with self.assertRaises(ValueError):
                fingerprint(dict(renderConfiguration=bad), 1)

    def test_static_bias_and_edge_loss_are_independent(self):
        control = dict(rgb=dict(mae=[0., 0., .01]), lumaMeanBias=.001, highContrastLumaMae=.1,
                       highContrastGradientRatio=1.)
        self.assertTrue(detail_pass(control))
        self.assertFalse(detail_pass(dict(control, highContrastGradientRatio=.75)))
        self.assertFalse(detail_pass(dict(control, lumaMeanBias=.6)))
        self.assertFalse(detail_pass(dict(control, rgb=dict(mae=[0., 0., 1.1]))))


if __name__ == "__main__":
    unittest.main()

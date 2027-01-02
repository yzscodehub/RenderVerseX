"""Controls for the difference between a valid shorter range and a skipped draw."""
import unittest

import numpy as np

from audit_lod import positive_view_distance, quality
from run_lod import CHOICES, LodTrial
from profile_gorge import check_guards
from run_order import HASHES


class LodEvidenceTests(unittest.TestCase):
    def test_candidate_upload_requires_the_exact_short_range(self):
        trial = LodTrial("fine")
        baseline = dict(schema="RVX.GorgeIndex.v1", valid=True, error="", assetId=8982253321145511132,
                        sourceRevision=112, revision=42, bytes=trial.wall_count*4, sourceSha256=HASHES["original.bin"],
                        selectedSha256=CHOICES["fine"][1], originalBuffer="A", selectedBuffer="B",
                        distinctBuffers=True, handle=dict(slot=258, generation=1), completion=dict(domain=0, value=12))
        trial.validate_upload(baseline)
        for wrong in (dict(bytes=1841664), dict(selectedSha256=HASHES["original.bin"]), dict(bytes=0)):
            with self.assertRaises(ValueError):
                trial.validate_upload({**baseline, **wrong})

    def test_guard_reads_actual_indices(self):
        count = LodTrial("coarse").wall_count
        guards = {12: dict(wall=5, control=10, wallSlot=453, controlSlot=454, wallIndices=5*count,
                           controlIndices=605220, valid=1, opaque=424)}
        check_guards(guards, [12], [424], "hero", wall_count=count)
        with self.assertRaises(ValueError):
            check_guards(guards, [12], [424], "hero")

    def test_perspective_depth_is_not_linear(self):
        depth = np.asarray([0, .5, 1], dtype="<f4")
        actual = positive_view_distance(depth, .07, 400)
        np.testing.assert_allclose(actual, [.07, 2*.07*400/(.07+400), 400])
        with self.assertRaises(ValueError):
            positive_view_distance(np.asarray([1.01]), .07, 400)

    def test_same_slot_can_exhibit_a_large_depth_jump(self):
        a = [np.zeros((3, 3), dtype="<u4") for _ in range(5)]
        a[3][:] = 453
        b = [s.copy() for s in a]
        b[4].view("<f4")[1, 1] = .95
        rgb = np.zeros((3, 3, 3), dtype=np.uint8)
        result = quality(a, b, rgb, rgb, .07, 400)
        self.assertEqual(result["changedOwner"], 0)
        self.assertEqual(result["sharedDepthOver50cm"], 1)
        self.assertEqual((result["worstDepth"]["x"], result["worstDepth"]["y"]), (1, 1))
        a[3][1, 1] = b[3][1, 1] = 454
        with self.assertRaises(ValueError):
            quality(a, b, rgb, rgb, .07, 400)


if __name__ == "__main__":
    unittest.main()

import unittest
from unittest.mock import patch

import near_plane as probe


class NearPlaneTests(unittest.TestCase):
    def setUp(self):
        self.bookmark = dict(id="hero", nearPlane=.07, farPlane=400., position=[0., 0., 4.],
                             target=[0., 0., 0.], verticalFieldOfViewDegrees=46.)
        self.prior = dict(adapter="A", view="hero", mode="still", files={"view.bin": "old"},
                          correction=dict(clipped=0), audit=dict(groups=dict(near=dict(covered=0)),
                          sha256=dict(sourceIds="prior", originalDepth="oldDepth")))
        normal = {key: dict(over=int(key == "normal")) for key in probe.study.LIMITS}
        self.row = dict(adapter="A", view="hero", mode="still", files={"view.bin": "new"},
                        referenceSignalsVerified=True, motionVerified=True,
                        correction=dict(clipped=12, corrected=5, uncertain=0, nonuniformTriangles=0,
                                        badByCode=[0, 0, 0, 1], packed="a"*64),
                        audit=dict(groups=dict(near=dict(covered=12, **normal), all=normal),
                                   uniqueTriangles=dict(near=4), covered=200, failures=dict(depthDiff=0),
                                   sha256=dict(sourceIds="next", originalDepth="newDepth", visibility="b"*64)))

    def test_adjusts_only_depth_for_all_time_controls(self):
        for mode in probe.study.MODES:
            changed = probe.cut_view("hero", self.bookmark, mode)
            self.assertEqual(changed["nearPlane"], 36.)
            self.assertEqual(self.bookmark["nearPlane"], .07)
            self.assertEqual(self.bookmark, dict(changed, nearPlane=.07))

    def test_rejects_foreign_camera_or_empty_depth_interval(self):
        for field in (dict(id="forest"), dict(nearPlane=37.), dict(farPlane=32.)):
            with self.assertRaises(ValueError):
                probe.cut_view("hero", dict(self.bookmark, **field), "motion")

    def test_detects_xy_change_in_previous_matrix(self):
        a, b = probe.gorge.cameras(self.bookmark, "motion")
        c, d = probe.gorge.cameras(dict(self.bookmark, nearPlane=36.), "motion")
        d[0, 1] += 1
        with patch.object(probe.gorge, "cameras", side_effect=[(a, b), (c, d)]), self.assertRaises(ValueError):
            probe.cut_view("hero", self.bookmark, "motion")

    def test_reports_exceedance_without_masking_it(self):
        self.assertEqual(probe.check_cut(self.prior, self.row)["normal"], 1)

    def test_repair_must_keep_words_and_fix_only_clipped_failures(self):
        clean = dict(self.row["correction"], badByCode=[0]*4)
        result = dict(self.row, repair=dict(candidates=7, draws=1), qualified=True, correction=clean)
        probe.repaired(self.row, result)
        for change in (dict(qualified=False), dict(correction=dict(clean, packed="0"*64)),
                       dict(repair=dict(candidates=0, draws=0)), dict(correction=self.row["correction"])):
            with self.assertRaises(ValueError):
                probe.repaired(self.row, dict(result, **change))

    def test_rejects_mismatched_control_or_raster(self):
        for changes in (dict(adapter="B"), dict(mode="motion"), dict(files=self.prior["files"]),
                        dict(referenceSignalsVerified=False), dict(motionVerified=False),
                        dict(audit=dict(self.row["audit"], failures=dict(depthDiff=1)))):
            with self.assertRaises(ValueError):
                probe.check_cut(self.prior, dict(self.row, **changes))

    def test_requires_geometry_and_hardware_clip_witnesses(self):
        for record, key in ((self.row["audit"]["groups"]["near"], "covered"),
                            (self.row["audit"]["uniqueTriangles"], "near"),
                            (self.row["correction"], "clipped")):
            value = record[key]
            record[key] = 0
            with self.assertRaises(ValueError):
                probe.check_cut(self.prior, self.row)
            record[key] = value


if __name__ == "__main__":
    unittest.main()

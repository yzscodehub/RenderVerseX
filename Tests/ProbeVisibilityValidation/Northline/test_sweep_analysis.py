import unittest
from unittest.mock import patch

import numpy as np

from coverage_audit import NO_SURFACE
from sweep_analysis import (MAGIC, check_accepted_capture, check_baseline_field, check_batch, generation_fields,
                            sweep_bounds, transition)


class SweepAnalysisTests(unittest.TestCase):
    def test_real_work_denominators_and_bit_order(self):
        words = np.zeros(128, dtype="<u4")
        supported = np.ones(32, dtype=bool)
        words[40:42] = [32 * 256 * 64, 500]
        words[106:115] = [0x80000001, 1, 2, 1, 2, 3, 2, 1, 32 * 256]
        first, to_light = check_batch(words, supported)
        self.assertEqual(np.flatnonzero(first).tolist(), [0, 31])
        self.assertEqual(np.flatnonzero(to_light).tolist(), [0])

    def test_reject_unsupported_risk_and_inconsistent_counters(self):
        words = np.zeros(128, dtype="<u4")
        supported = np.ones(32, dtype=bool)
        words[40:42] = [32 * 256 * 64, 500]
        words[106:115] = [1, 1, 1, 1, 1, 3, 2, 1, 32 * 256]
        supported[0] = False
        with self.assertRaisesRegex(AssertionError, "unsupported"):
            check_batch(words, supported)
        supported[0] = True
        for lane, value, error in ((114, 256, "work count"), (107, 3, "site/block"),
                                   (111, 65, "block/sample"), (112, 501, "traced samples"),
                                   (113, 4, "sample intersection"),
                                   (110, 2, "shared blocks")):
            with self.subTest(lane=lane):
                bad = words.copy()
                bad[lane] = value
                with self.assertRaisesRegex(AssertionError, error):
                    check_batch(bad, supported)

    def test_assemble_three_fields_and_map_bits_to_global_sites(self):
        words = np.zeros((120, 128), dtype="<u4")
        meta = np.zeros((120, 12), dtype="<u8")
        raw = np.zeros((120, 256, 4), dtype="<u4")
        row = dict(words=words, meta=meta, grid=raw.view("<f4"))
        for generation, start in enumerate((0, 48, 96), 1):
            for batch in range(8):
                frame, offset = start + batch, 32 * batch
                meta[frame, 6] = generation
                words[frame, 16:19] = [offset, 32, 2]
                words[frame, 40] = 256 * 64
                words[frame, 63] = 1
                words[frame, 106:115] = [0x80000000, 0, 1, 0, 1, 64, 0, 0, 256]
                raw[frame, offset:offset+31, 3] = NO_SURFACE
                raw[frame, offset+31, 3] = generation
        fields = generation_fields(row)
        self.assertEqual(len(fields), 3)
        for generation, field in enumerate(fields, 1):
            self.assertEqual(np.flatnonzero(field["primary"]).tolist(), list(range(31, 256, 32)))
            self.assertEqual(field["field"][255, 3], generation)
            self.assertEqual(field["totals"][114], 8 * 256)
        words[32, 114] = 1
        with self.assertRaisesRegex(AssertionError, "outside update"):
            generation_fields(row)

    def make_fields(self):
        field = np.zeros((256, 4), dtype="<u4")
        field[:, 3] = NO_SURFACE
        field[:5, 3] = 1
        field[:5, 0] = np.float32(1.).view("<u4")
        fields = [dict(field=field.copy(), primary=np.zeros(256, dtype=bool),
                       shadow=np.zeros(256, dtype=bool), totals=np.zeros(128, dtype="<u8"),
                       generation=i, buildTicks=[]) for i in (1, 2)]
        return fields

    def test_per_site_reuse_demands_clear_paths_and_matching_support(self):
        a, b = self.make_fields()
        a["primary"][1] = True  # Equal RGB but a possibly affected first leg.
        a["shadow"][2] = True   # Changed RGB and a possibly affected light leg.
        b["field"][2, 0] = np.float32(2.).view("<u4")
        b["field"][3] = [0, 0, 0, NO_SURFACE]
        b["field"][4, 3] = 2
        b["field"][5] = b["field"][0]
        result = transition(a, b)
        self.assertEqual(result["reusableSites"], [0])
        self.assertEqual(result["pathCertifiedSites"], [0, 3, 4])
        self.assertEqual(result["pathCertifiedLostOrRetagged"], 2)
        self.assertEqual(result["sameTagRgbChanged"], 1)
        self.assertAlmostEqual(result["maxSameTagRelativeRgbL2"], .5)
        self.assertEqual(result["supportLost"], 1)
        self.assertEqual(result["supportGained"], 1)
        self.assertEqual(result["supportedRetagged"], 1)

    def test_reject_clear_same_tag_with_different_raw_bytes(self):
        a, b = self.make_fields()
        b["field"][1, 1] = np.float32(-0.).view("<u4")
        with self.assertRaisesRegex(AssertionError, r"changed at \[1\]"):
            transition(a, b)

    def test_no_reusable_site_is_valid(self):
        a, b = self.make_fields()
        a["primary"][:5] = True
        self.assertEqual(transition(a, b)["reusableSiteCount"], 0)

    def test_sweep_box_constant_and_contains_mesh_at_both_holds(self):
        words = np.zeros((120, 128), dtype="<u4")
        words[:, 105] = MAGIC
        words[:, 116:122] = np.array([-3.289, -.002, -.929, -1.561, .967, -.171], "<f4").view("<u4")
        vertices = np.array([[-.636, 0., -.376], [.636, .964, .376]])
        translations = np.array([[-2.65, 0., -.55], [-2.20, 0., -.55]])
        self.assertAlmostEqual(sweep_bounds(words, "floor", vertices, translations)["meshMax"][0], -1.564)
        wrong = vertices.copy()
        wrong[1, 1] = 1.
        with self.assertRaisesRegex(AssertionError, "misses the real"):
            sweep_bounds(words, "floor", wrong, translations)
        for lane, error in ((105, "missing"), (116, "between ticks"), (122, "reserved")):
            with self.subTest(lane=lane):
                bad = words.copy()
                bad[119, lane] ^= 1
                with self.assertRaisesRegex(AssertionError, error):
                    sweep_bounds(bad, "floor", vertices, translations)

    def test_baseline_requires_the_accepted_capture_identity(self):
        info = dict(name="study-floor-settled-9457", seed=9457, panel="floor", mode="settled",
                    layout="uniform", host="host", cook="cook", result="result")
        receipt = dict(schema="RVX.BayMotion.Results.v1", passed=True, prefix="study",
                       panels={"floor": {"captures": [info.copy()]}})
        with patch("sweep_analysis.read", return_value=receipt), patch("sweep_analysis.digest", return_value="sha"):
            self.assertEqual(check_accepted_capture(info, "study"), "sha")
            with self.assertRaisesRegex(AssertionError, "baseline prefix"):
                check_accepted_capture(info, "other")
            with self.assertRaisesRegex(AssertionError, "baseline result"):
                check_accepted_capture({**info, "result": "replaced"}, "study")

    def test_baseline_slot_remap_preserves_roles_and_both_sentinels(self):
        current, old = np.zeros((2, 4, 4), dtype="<u4")
        current[:, 3] = [0, NO_SURFACE, 76, 79]
        old[:, 3] = [0, NO_SURFACE, 79, 76]
        current_roles, old_roles = {"deck": 75, "joint": 78}, {"deck": 78, "joint": 75}
        names = ["deck", "joint"]
        self.assertEqual(check_baseline_field(current, old, current_roles, old_roles, names), 2)
        with self.assertRaisesRegex(AssertionError, "changed baseline probe support"):
            check_baseline_field(current, old, current_roles, current_roles, names)
        for bad_tag, error in ((NO_SURFACE, "changed baseline probe support"), (500, "unknown material tag")):
            with self.subTest(tag=bad_tag):
                bad = current.copy()
                bad[0, 3] = bad_tag
                with self.assertRaisesRegex(AssertionError, error):
                    check_baseline_field(bad, old, current_roles, old_roles, names)
        current[2, 0] = 1
        with self.assertRaisesRegex(AssertionError, "changed baseline probe RGB"):
            check_baseline_field(current, old, current_roles, old_roles, names)


if __name__ == "__main__":
    unittest.main()

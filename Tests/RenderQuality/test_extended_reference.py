"""Checks for the analytically clipped G2.3 reference fixture."""

import math
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ProbeVisibilityValidation"))
import extended_reference as extended


class ExtendedReferenceTests(unittest.TestCase):
    def test_shelf_intervals_match_direct_segment_intersections(self):
        wall_z = extended.reference.WALL_Z
        light_y = extended.reference.LIGHT_Y
        light_z = extended.reference.LIGHT_Z
        receiver_y = extended.RECEIVER_Y
        for _, height, depth in extended.SHAPES[:4]:
            for receiver_z in (-3.09, -3.03, -2.97):
                axis, intervals = extended.wall_intervals(
                    extended.SHELF, height, depth, 1.05, 1.05, receiver_z
                )
                self.assertEqual(axis, 1)
                for index in range(60):
                    site_y = 2.033 + index * 0.01
                    reaches_wall = True
                    for endpoint_y, endpoint_z in ((light_y, light_z), (receiver_y, receiver_z)):
                        if (endpoint_y < height) == (site_y < height):
                            continue
                        fraction = (height - site_y) / (endpoint_y - site_y)
                        crossing = wall_z + fraction * (endpoint_z - wall_z)
                        if crossing <= wall_z + depth:
                            reaches_wall = False
                    self.assertEqual(
                        any(a < site_y < b for a, b in intervals), reaches_wall,
                        (height, depth, receiver_z, site_y),
                    )

    def test_oblique_partition_requires_both_segments_on_one_side(self):
        axis, intervals = extended.wall_intervals(extended.PARTITION, 1.024, 0.38, 1.05, 1.09, -3.03)
        self.assertEqual(axis, 0)
        threshold = 1.024 + 0.38 * (extended.reference.WALL_Z + 3.03)
        self.assertEqual(intervals, ((threshold, math.inf),))
        self.assertEqual(
            extended.wall_intervals(extended.PARTITION, 1.024, 0.38, 1.05, 0.99, -3.03),
            (0, ()),
        )

    def test_screen_interval_projects_to_declared_edges(self):
        center, radius, x, z = 1.05, 0.12, 1.02, -3.03
        axis, intervals = extended.wall_intervals(extended.SCREEN, center, radius, 1.05, x, z)
        self.assertEqual(axis, 0)
        fraction = (extended.SCREEN_Z - extended.reference.WALL_Z) / (z - extended.reference.WALL_Z)
        self.assertAlmostEqual(intervals[0][1] * (1 - fraction) + x * fraction, center - radius)
        self.assertAlmostEqual(intervals[1][0] * (1 - fraction) + x * fraction, center + radius)

    def test_unobstructed_integral_matches_original_calibration(self):
        for lamp in extended.reference.CLEAR_MEAN:
            direct = tuple(extended.reference.wall_samples(lamp, None, 48))
            for x, z in (extended.RECEIVERS[0], extended.RECEIVERS[144], extended.RECEIVERS[-1]):
                expected = extended.reference.radiance(x, extended.RECEIVER_Y, z, lamp, None, direct)
                for axis in (0, 1):
                    value = extended.integrate(lamp, x, z, axis, ((-math.inf, math.inf),), 36)
                    self.assertAlmostEqual(value, expected, places=10)

    def test_fixture_layout_and_reference_energy(self):
        with tempfile.TemporaryDirectory() as scratch:
            file = Path(scratch) / "nested/extended.bin"
            extended.write_fixture(file)
            raw = file.read_bytes()
            self.assertEqual(list(file.parent.iterdir()), [file])
        self.assertEqual(extended.HEADER.unpack_from(raw), (b"G2E1", 38, 289))
        cases = list(extended.RECORD.iter_unpack(raw[extended.HEADER.size:]))
        self.assertEqual(len(cases), 38)
        self.assertTrue(any(0 in case[6:] and max(case[6:]) > 0 for case in cases))
        self.assertTrue(any(min(case[6:]) > 0 for case in cases))
        for index, (kind, p, q) in enumerate(extended.SHAPES):
            for lamp_index, (lamp, expected_clear) in enumerate(extended.reference.CLEAR_MEAN.items()):
                case_kind, case_p, case_q, lamp_x, clear, drift, *radiance = cases[index * 2 + lamp_index]
                self.assertEqual(case_kind, kind)
                self.assertAlmostEqual(case_p, p, places=6)
                self.assertAlmostEqual(case_q, q, places=6)
                self.assertAlmostEqual(lamp_x, lamp, places=6)
                self.assertAlmostEqual(clear, expected_clear, places=7)
                self.assertLessEqual(drift, 2e-6)
                self.assertTrue(all(math.isfinite(v) and v >= 0 for v in radiance))

    def test_narrow_screen_defeats_four_corner_contrast(self):
        def value(i, j):
            x, z = extended.RECEIVERS[i * 17 + j]
            axis, allowed = extended.wall_intervals(extended.SCREEN, 1.04, 0.05, 1.05, x, z)
            return extended.integrate(1.05, x, z, axis, allowed, 36)

        corners = [value(i, j) for i in (4, 8) for j in (0, 4)]
        self.assertLess(max(corners), 1.25 * min(corners))
        self.assertGreater(abs(sum(corners) / (4 * value(6, 2)) - 1), 0.07)

    def test_failed_reference_keeps_existing_output(self):
        with tempfile.TemporaryDirectory() as scratch:
            file = Path(scratch) / "extended.bin"
            file.write_bytes(b"unchanged")
            with patch.object(extended, "records", side_effect=ValueError("invalid reference")):
                with self.assertRaisesRegex(ValueError, "invalid reference"):
                    extended.write_fixture(file)
            self.assertEqual(file.read_bytes(), b"unchanged")


if __name__ == "__main__":
    unittest.main()

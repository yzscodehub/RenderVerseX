import unittest

import numpy as np

from hiz_bounds import (DEPTH_GUARD, canonical_depth, captured_depth_convention, counter_class,
                        farthest_pyramid, ideal_clip_bounds, query_depth, screen_bounds, without_targets)


def bounds(rect, depth):
    return dict(status="testable", rect=rect, objectNearest=depth)


class HiZBoundsTests(unittest.TestCase):
    def test_regular_completely_covered_rectangle(self):
        levels = farthest_pyramid(np.full((8, 8), .25))
        evidence = query_depth(levels, bounds([2, 2, 6, 6], .6))
        self.assertTrue(evidence["hizOccluded"])
        self.assertTrue(evidence["oracleOccluded"])
        self.assertEqual(evidence["hizFarthest"], .25)
        self.assertEqual(evidence["sampledTiles"], 4)

    def test_single_clear_hole_prevents_rejection(self):
        depth = np.full((8, 8), .3)
        depth[3, 5] = 1.
        evidence = query_depth(farthest_pyramid(depth), bounds([2, 2, 6, 6], .7))
        self.assertFalse(evidence["hizOccluded"])
        self.assertFalse(evidence["oracleOccluded"])
        self.assertEqual(evidence["oracleFarthest"], 1.)

    def test_coarse_tile_is_never_more_aggressive_than_oracle(self):
        depth = np.full((6, 7), .2)
        depth[0, 0] = 1.  # In an intersected tile, outside the precise query.
        evidence = query_depth(farthest_pyramid(depth), bounds([1, 1, 3, 2], .6))
        self.assertFalse(evidence["hizOccluded"])
        self.assertTrue(evidence["oracleOccluded"])
        broken = farthest_pyramid(depth)
        broken[1].fill(0.)
        with self.assertRaisesRegex(ValueError, "omitted a covered depth texel"):
            query_depth(broken, bounds([1, 1, 3, 2], .6))

    def test_odd_extent_and_last_row_column_are_included(self):
        depth = np.full((5, 7), .25)
        levels = farthest_pyramid(depth)
        self.assertEqual([mip.shape for mip in levels], [(5, 7), (3, 4), (2, 2), (1, 1)])
        self.assertEqual(levels[-1].item(), .25)
        for y, x in ((4, 1), (1, 6), (4, 6)):
            with self.subTest(y=y, x=x):
                edge = depth.copy()
                edge[y, x] = 1.
                levels = farthest_pyramid(edge)
                self.assertEqual(levels[-1].item(), 1.)
                self.assertFalse(query_depth(levels, bounds([0, 0, 7, 5], .75))["hizOccluded"])

    def test_unknowns_and_equal_or_nearly_equal_depths_fail_open(self):
        for raw in (np.nan, np.inf, -np.inf, -.001, 1.001):
            with self.subTest(raw=raw):
                depth = canonical_depth(np.array([[.25, raw]]))
                self.assertEqual(depth[0, 1], 1.)
                result = query_depth(farthest_pyramid(depth), bounds([0, 0, 2, 1], .75))
                self.assertFalse(result["hizOccluded"])
                self.assertFalse(result["oracleOccluded"])
        levels = farthest_pyramid(np.full((2, 2), .5))
        for near in (.5, .5 + DEPTH_GUARD/2, .5 + DEPTH_GUARD):
            self.assertFalse(query_depth(levels, bounds([0, 0, 2, 2], near))["oracleOccluded"])
        self.assertTrue(query_depth(levels, bounds([0, 0, 2, 2], .5+2*DEPTH_GUARD))["oracleOccluded"])

    def test_both_target_materials_are_removed_and_leave_real_holes(self):
        base = np.full((3, 3), .25)
        materials = np.full((3, 3), 37, dtype=np.uint32)
        materials[0, 0], materials[2, 2] = 453, 454
        masked = without_targets(base, materials, [453, 454])
        self.assertEqual(np.argwhere(masked == 1.).tolist(), [[0, 0], [2, 2]])
        query = bounds([0, 0, 3, 3], .75)
        self.assertTrue(query_depth(farthest_pyramid(base), query)["hizOccluded"])
        self.assertFalse(query_depth(farthest_pyramid(masked), query)["oracleOccluded"])

    def test_jitter_transform_conservative_screen_bounds_and_clip_rejections(self):
        points = np.array([[-.2, -.2, .3], [.2, .2, .6]])
        matrix = np.identity(4)
        a = screen_bounds(points, matrix, (10, 10))
        self.assertEqual(a["rect"], [3, 3, 7, 7])
        self.assertEqual(a["objectNearest"], .3)
        matrix[0, 3] = .2
        self.assertEqual(screen_bounds(points, matrix, (10, 10))["rect"], [4, 3, 8, 7])
        for point, status in (([.2, .2, 0.], "eyeOrNearPlane"), ([.2, .2, np.nan], "nonfinite"),
                              ([.2, .2, 1.1], "crossesFarPlane")):
            with self.subTest(status=status):
                reject = screen_bounds([points[0], point], matrix, (10, 10))
                self.assertEqual(reject["status"], status)
                self.assertIsNone(query_depth([], reject))
        self.assertEqual(screen_bounds(points + [3., 0., 0.], matrix, (10, 10))["status"], "outsideViewport")
        matrix[3, 3] = -1.
        self.assertEqual(screen_bounds(points, matrix, (10, 10))["status"], "eyeOrNearPlane")

    def test_ideal_clip_bound_keeps_near_guard_and_cannot_grow(self):
        source = bounds([2, 2, 9, 9], .55)
        result = ideal_clip_bounds([[4., 4.], [7., 7.]], source, (12, 12))
        self.assertEqual(result["rect"], [3, 3, 8, 8])
        self.assertEqual(result["objectNearest"], .55)
        self.assertEqual(ideal_clip_bounds(None, source, (12, 12))["status"], "noProjectedTriangles")
        with self.assertRaisesRegex(ValueError, "enlarged the source envelope"):
            ideal_clip_bounds([[0., 4.], [7., 7.]], source, (12, 12))

    def test_reverse_z_uses_same_canonical_inequality(self):
        forward = np.array([[.25, .5, .75]], dtype=np.float32)
        reverse = 1.-forward
        self.assertTrue(np.array_equal(canonical_depth(reverse, reverse_z=True), canonical_depth(forward)))
        begin = np.identity(4)
        end = begin.copy()
        end[2, 2], end[2, 3] = -1., 1.
        points = np.array([[-.2, -.2, .25], [.2, .2, .75]])
        a = screen_bounds(points, begin, (10, 10))
        self.assertEqual(a, screen_bounds(points, end, (10, 10), reverse_z=True))
        camera = dict(position=[0., 0., 0.], target=[0., 0., 1.], nearPlane=0., farPlane=1.)
        self.assertFalse(captured_depth_convention(camera, begin))
        self.assertTrue(captured_depth_convention(camera, end))

    def test_visibility_categories_do_not_treat_early_samples_as_final_owner(self):
        self.assertEqual(counter_class(dict(clipOut=0, samples=0)), "noClippedPrimitives")
        self.assertEqual(counter_class(dict(clipOut=41, samples=0)), "noPassingSamples")
        self.assertEqual(counter_class(dict(clipOut=41, samples=2)), "passedSamples")
        with self.assertRaisesRegex(ValueError, "unexpectedly passed samples"):
            counter_class(dict(clipOut=0, samples=1))


if __name__ == "__main__":
    unittest.main()

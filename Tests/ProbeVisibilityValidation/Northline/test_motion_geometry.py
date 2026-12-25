"""CPU controls for the Northline motion geometry audit."""

from dataclasses import replace
import unittest

import numpy as np

from coverage_projection import ACCEPTED, PANELS, RESOLUTION
from motion_geometry import _anchor, _frame_geometry, _raster_depth, cart_geometry


def geometry_frame():
    matrix = np.eye(4)
    matrix[2, 3] = 1.
    baseline = np.zeros((3, 16), dtype="<f4")
    baseline[:, 2] = 3.
    baseline[:, 3].view("<u4")[:] = ACCEPTED | 3
    sample = baseline.copy()
    sample[1, 2] = 2.
    sample[:, 3].view("<u4")[1] = 7
    near = np.array([np.inf, 2.999, 2.999])
    far = np.array([np.inf, 3.001, np.inf])
    return matrix, baseline, sample, near, far


class MotionTests(unittest.TestCase):
    def test_trajectory_has_two_holds_and_exact_reversal(self):
        for panel, a, b in (("floor", -2.65, -2.20), ("seam", -3.05, -2.81)):
            for tick in (1, 24, 96, 97, 120):
                self.assertEqual(_anchor(panel, tick)[0], np.float32(a))
            for tick in (48, 49, 72):
                self.assertEqual(_anchor(panel, tick)[0], np.float32(b))
            for tick in range(25, 48):
                np.testing.assert_array_equal(_anchor(panel, tick), _anchor(panel, 120-tick))
            self.assertEqual(_anchor(panel, 36)[0], np.float32((a+b)/2.))

    def test_raster_texel_edge_has_only_possible_coverage(self):
        spec = replace(PANELS["floor"], origin=(0, 0), size=(3, 3))
        xy = np.array([[.5, .5], [2.56, .5], [.5, 2.56]])
        ndc = (xy * 2. / RESOLUTION - 1.) * [1., -1.]
        triangles = np.column_stack((ndc, np.zeros(3)))[None]
        near, far = _raster_depth(triangles, np.eye(4), spec)
        self.assertEqual(near[0], 1.)
        self.assertTrue(np.isinf(far[0]))
        self.assertEqual(far[4], 1.)
        self.assertTrue(np.isinf(near[8]))

    def test_full_depth_mask_and_material_strictly_match(self):
        matrix, baseline, sample, near, far = geometry_frame()
        blocked, slot, edge, depth_edge = _frame_geometry(matrix, sample, baseline, near, far)
        self.assertEqual(blocked.tolist(), [False, True, False])
        self.assertEqual((slot, edge, depth_edge), (7, 1, 0))

        sample[:, 3].view("<u4")[1] = 3
        with self.assertRaisesRegex(AssertionError, "material"):
            _frame_geometry(matrix, sample, baseline, near, far)
        sample[:, 3].view("<u4")[1] = 7
        sample[1, 2] -= 1.e-2
        with self.assertRaisesRegex(AssertionError, "foreground depth"):
            _frame_geometry(matrix, sample, baseline, near, far)

    def test_rejects_stale_blocker_or_stale_ground(self):
        matrix, baseline, sample, near, far = geometry_frame()
        with self.assertRaisesRegex(AssertionError, "outside cart"):
            _frame_geometry(matrix, sample, baseline, np.full(3, np.inf), np.full(3, np.inf))
        with self.assertRaisesRegex(AssertionError, "failed to obscure"):
            _frame_geometry(matrix, baseline, baseline, near, far)

    def test_restore_requires_same_ground_surface(self):
        matrix, baseline, sample, near, far = geometry_frame()
        sample[0, 2] -= 1.e-3
        with self.assertRaisesRegex(AssertionError, "ground position"):
            _frame_geometry(matrix, sample, baseline, near, far)

    def test_cart_geometry_is_the_pinned_mesh(self):
        triangles, contact = cart_geometry()
        self.assertEqual(triangles.shape, (29394, 3, 3))
        np.testing.assert_allclose(contact, [-.02089211, -.00356001, -.00812727], atol=1.e-7)


if __name__ == "__main__":
    unittest.main()

"""Exercise winding, apex, ambiguity and ineligible geometry."""

import unittest

import numpy as np

from cones import cones, oracle, reject


class NormalCones(unittest.TestCase):
    def setUp(self):
        self.lower = np.array([[0., 0., 0.], [0., 0., 1.], [1., 0., 0.]])
        self.offsets = np.array([0], dtype=np.intp)

    def check_pose(self, triangles, camera, cone_reject, oracle_reject, eligible=True):
        low = triangles.min(axis=(0, 1))[None, :]
        high = triangles.max(axis=(0, 1))[None, :]
        axes, apex, sine, valid, _ = cones(triangles, low, high, self.offsets)
        self.assertEqual(bool(valid[0]), eligible)
        eye = np.array(camera, dtype=np.float64)
        actual = reject(eye, axes, apex, sine, valid)
        exact, _ = oracle(triangles, np.zeros(3), eye, self.offsets)
        self.assertEqual(bool(actual[0]), cone_reject)
        self.assertEqual(bool(exact[0]), oracle_reject)
        return apex

    def test_apex_accounts_for_the_lower_plane(self):
        upper = self.lower + np.array([0., 2., 0.])
        triangles = np.array([self.lower, upper])
        apex = self.check_pose(triangles, [0.25, 0.5, 0.25], False, False)
        self.assertLessEqual(apex[0, 1], 0.)
        self.check_pose(triangles, [0.25, -0.5, 0.25], True, True)

    def test_winding_changes_back_face(self):
        self.check_pose(self.lower[None, :, :], [0.25, 1., 0.25], False, False)
        self.check_pose(self.lower[None, ::-1, :], [0.25, 1., 0.25], True, True)

    def test_eye_on_face_retained(self):
        self.check_pose(self.lower[None, :, :], [0.25, 0., 0.25], False, False)

    def test_wide_cone_retained(self):
        triangles = np.array([self.lower, self.lower[::-1]])
        self.check_pose(triangles, [0.25, 1., 0.25], False, False, eligible=False)

    def test_degenerate_leaf_retained(self):
        triangles = np.array([self.lower, self.lower[[0, 0, 1]]])
        self.check_pose(triangles, [0.25, -1., 0.25], False, False, eligible=False)


if __name__ == "__main__":
    unittest.main()

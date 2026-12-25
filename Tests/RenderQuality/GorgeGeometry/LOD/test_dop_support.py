"""Independent geometry and fail-open controls for the Gorge DOP enclosure."""

from decimal import Decimal
import unittest

import numpy as np

from dop_support import (
    DIRECTIONS, MARGIN_SCALE, _direction_index, _render_header, _study, build_support, refine, support_upper,
)
from geometry_projection import Mesh


class DopSupportTests(unittest.TestCase):
    def test_outward_direction_table_and_lossless_cpp_encoding(self):
        points = np.asarray([
            [2.**28, -2.**28, -1.e-5], [2.**28, -2.**28, 1.e-5], [-.1, .3, .2],
        ], dtype=np.float32)
        table = build_support(points)
        self.assertEqual([_direction_index(item) for item in DIRECTIONS], list(range(27)))
        self.assertEqual(table[13], 0.)
        for i, direction in enumerate(DIRECTIONS):
            exact = max(sum(Decimal.from_float(float(x))*axis for x, axis in zip(point, direction))
                        for point in points)
            self.assertGreaterEqual(Decimal.from_float(float(table[i])), exact)
        body = _render_header(table).decode().split("{", 2)[-1].split("}")[0]
        rebuilt = [float.fromhex(value.strip()) for value in body.split(",")]
        np.testing.assert_array_equal(table, rebuilt)

    def test_equal_magnitudes_negative_axis_and_zero_normal(self):
        points = np.array([[-4., 2., 1.], [-1., -3., -.5], [2., 1., -4.]])
        table = build_support(points)
        for normal in (np.array([2., -2., 2.]), np.array([-1., -1., 0.]), np.array([0., 0., 0.])):
            with self.subTest(normal=normal):
                self.assertAlmostEqual(support_upper(table, normal), (points @ normal).max(), delta=2.e-13)

    def test_bounds_random_normals_through_rotation_and_negative_scale(self):
        rng = np.random.default_rng(211)
        points = rng.uniform(-4., 9., (271, 3)).astype(np.float32).astype(np.float64)
        table = build_support(points)
        rotation, _ = np.linalg.qr(rng.normal(size=(3, 3)))
        world_linear = rotation @ np.diag([-2.0, .75, 1.5])
        offset = np.array([.5, 7., -1.25])
        world_points = points @ world_linear.T + offset
        for plane in rng.normal(size=(256, 4)):
            normal = plane[:3] @ world_linear
            local_offset = plane[:3] @ offset + plane[3]
            upper = support_upper(table, normal) + local_offset
            exact = (world_points @ plane[:3] + plane[3]).max()
            self.assertGreaterEqual(upper + 1.e-12, exact)

    def test_full_pixel_guard_and_strict_rejection_margin(self):
        table = build_support(np.array([[0., 0., .5]]))
        world = np.eye(4)
        world[0, 3] = -1.015
        # The point is outside the nominal left plane but inside the
        # expanded one. The strict tolerance matters past the expanded edge.
        self.assertFalse(refine(table, np.eye(4), (100, 100), world)["rejected"])
        at_margin = MARGIN_SCALE/(1.-MARGIN_SCALE)
        world[0, 3] = -1.02-at_margin*.9
        self.assertFalse(refine(table, np.eye(4), (100, 100), world)["rejected"])
        world[0, 3] = -1.02-at_margin*1.1
        self.assertTrue(refine(table, np.eye(4), (100, 100), world)["rejected"])

    def test_near_plane_crossing_and_nonfinite_transform_stay_visible(self):
        points = np.array([[-8., 0., -.0625], [-8., 0., .0625]])
        table = build_support(points)
        world = np.eye(4)
        result = refine(table, np.eye(4), (100, 100), world)
        self.assertEqual(result["failOpen"], "nearPlane")
        self.assertFalse(result["rejected"])
        self.assertLess(result["planes"][0]["upperWithOffset"], -1.)
        world[1, 1] = np.nan
        result = refine(table, np.eye(4), (100, 100), world)
        self.assertEqual(result["failOpen"], "nonfinite")
        self.assertFalse(result["rejected"])

    def test_same_plane_must_prove_rejection_for_every_jitter_oracle(self):
        points = np.array([[-4., 0., .5]])
        mesh = Mesh(211, "Control", 11, points, np.empty((0, 3), dtype=int), "UInt32")
        shifted = np.eye(4)
        shifted[0, 3] = 4.
        record = {
            "extent": [100, 100],
            "unjitteredViewProjection": np.eye(4).tolist(),
            "instances": [{"meshIndex": 211, "nodeIndex": 79, "sourceNodeName": "Wall",
                           "worldMatrix": np.eye(4).tolist()}],
            "frames": [{"tick": 22, "frameSequence": 1, "jitterPixels": [0., 0.],
                        "viewProjection": shifted.tolist(),
                        "instances": [{"nodeIndex": 79, "frustumCandidate": True}]}],
        }
        with self.assertRaisesRegex(ValueError, "Unsafe jittered rejection"):
            _study(record, mesh, build_support(points))


if __name__ == "__main__":
    unittest.main()

import unittest
from collections import Counter

import numpy as np

from grid import CELLS, SIDE, STEPS, indices, vertical_error


def _planar_coordinates():
    z, x = np.indices((SIDE, SIDE))
    return x, z


def _boundary(triangles):
    edges = Counter(tuple(sorted((int(first), int(last))))
                    for tri in triangles for first, last in zip(tri, np.roll(tri, -1)))
    if any(multiplicity not in (1, 2) for multiplicity in edges.values()):
        raise AssertionError("Unexpected edge multiplicity")
    return {edge for edge, multiplicity in edges.items() if multiplicity == 1}


class GridTests(unittest.TestCase):
    def test_reference_topology_and_counts(self):
        fine = []
        for z in range(CELLS):
            for x in range(CELLS):
                a = z * SIDE + x
                fine.extend(((a, a + SIDE, a + 1), (a + 1, a + SIDE, a + SIDE + 1)))
        np.testing.assert_array_equal(indices(1), fine)
        for step in STEPS:
            with self.subTest(step=step):
                triangles = indices(step)
                expected = 2 * (CELLS // step)**2 + 4 * (CELLS - CELLS // step)
                self.assertEqual(triangles.shape, (expected, 3))
                self.assertEqual(triangles.dtype, np.uint16)
                self.assertLess(triangles.max(), SIDE**2)
                columns = triangles.astype(np.int64) % SIDE
                rows = triangles.astype(np.int64) // SIDE
                twice_area = ((columns[:, 2] - columns[:, 0]) * (rows[:, 1] - rows[:, 0]) -
                              (rows[:, 2] - rows[:, 0]) * (columns[:, 1] - columns[:, 0]))
                self.assertTrue((twice_area > 0).all())
                self.assertEqual(twice_area.sum(), 2 * CELLS**2)

    def test_boundary_and_neighbors_match_at_all_levels(self):
        expected = set()
        for i in range(CELLS):
            expected.update(((i, i + 1), (CELLS * SIDE + i, CELLS * SIDE + i + 1),
                             (i * SIDE, (i + 1) * SIDE),
                             (i * SIDE + CELLS, (i + 1) * SIDE + CELLS)))
        boundaries = {step: _boundary(indices(step)) for step in STEPS}
        for a in STEPS:
            self.assertEqual(boundaries[a], expected)
            for b in STEPS:
                left_east = {(first // SIDE, last // SIDE) for first, last in boundaries[a]
                             if first % SIDE == last % SIDE == CELLS}
                right_west = {(first // SIDE, last // SIDE) for first, last in boundaries[b]
                              if first % SIDE == last % SIDE == 0}
                self.assertEqual(left_east, right_west)

    def test_planar_batches_and_reference(self):
        x, z = _planar_coordinates()
        heights = np.stack((np.zeros_like(x), 2*x - 3*z + 7, -x + 64*z)).astype(np.float32)
        for step in STEPS:
            err = vertical_error(heights, step)
            self.assertEqual(err.dtype, np.float64)
            np.testing.assert_allclose(err, 0, atol=1e-11)
        arbitrary = np.random.default_rng(42).normal(size=(8, SIDE, SIDE)).astype(np.float32)
        np.testing.assert_array_equal(vertical_error(arbitrary, 1), np.zeros(8))
        self.assertEqual(vertical_error(arbitrary[:0], 4).shape, (0,))

    def test_diagonal_overlay_extremum_exists_between_fine_vertices(self):
        x, z = _planar_coordinates()
        heights = np.maximum(0, x + 2*z - 8).astype(np.float32)[None]
        # For step 8, the crease lies exactly on the simplified edge from
        # (8,0) to (0,4). All fine vertices lie on the simplified surface.
        # At (1, 3.5) the simplified height is zero, and the fine vertical
        # edge interpolates heights 0 and 1. No fine edge spans > 2 units
        # in x+2z, so no ground-truth interpolation jump exceeds 0.5.
        result, = vertical_error(heights, 8)
        self.assertGreaterEqual(result, 0.5)
        self.assertLess(result, 0.5 + 1e-12)

    def test_dropped_vertex_and_float32_range(self):
        heights = np.zeros((3, SIDE, SIDE), dtype=np.float32)
        heights[0, 17, 17] = 4
        heights[1, 17, 17] = -4
        heights[2, 17, 17] = np.finfo(np.float32).max
        for step in (2, 4, 8):
            estimates = vertical_error(heights, step)
            exact = abs(heights[:, 17, 17]).astype(np.float64)
            self.assertTrue((estimates >= exact).all())
            np.testing.assert_allclose(estimates, exact, rtol=3e-15)

    def test_invalid_inputs_and_result_isolation(self):
        for value in (False, 0, 3, 16, 2.0, None):
            with self.assertRaises(ValueError):
                indices(value)
        for values in ([], np.zeros((SIDE, SIDE), np.float32),
                       np.zeros((1, SIDE, SIDE), np.float64),
                       np.full((1, SIDE, SIDE), np.nan, np.float32),
                       np.full((1, SIDE, SIDE), np.inf, np.float32)):
            with self.assertRaises(ValueError):
                vertical_error(values, 1)
        changed = indices(4)
        changed[0, 0] = 17
        self.assertNotEqual(indices(4)[0, 0], 17)


if __name__ == "__main__":
    unittest.main()

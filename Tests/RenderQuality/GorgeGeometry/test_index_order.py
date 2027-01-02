"""In-memory controls for the Gorge index order experiment."""

from pathlib import Path
import unittest
from unittest.mock import MagicMock

import numpy as np

from index_order import _metrics, _publish, morton_permutation, verify_order


class IndexOrderTests(unittest.TestCase):
    def test_morton_interleaves_xyz_and_ties_keep_source_order(self):
        base = np.array([[-.125, -.125, 0.], [.125, -.125, 0.], [0., .25, 0.]])
        center = np.array([[0, 0, 1], [1, 0, 0], [0, 0, 0], [0, 1, 0]])
        positions = (base[None]+center[:, None]).reshape(-1, 3)
        triangles = np.r_[np.arange(12).reshape(-1, 3), [[6, 7, 8]]]
        permutation = morton_permutation(positions, triangles)
        np.testing.assert_array_equal(permutation, [2, 4, 1, 3, 0])
        verify_order(triangles, triangles[permutation], permutation)

    def test_flat_extent_preserves_equal_centroids(self):
        positions = np.array([[0., 0., 0.], [1., 0., 0.], [0., 1., 0.]])
        triangles = np.array([[2, 0, 1], [1, 2, 0], [0, 1, 2]])
        np.testing.assert_array_equal(morton_permutation(positions, triangles), [0, 1, 2])

    def test_rejects_out_of_range_noninteger_or_nonfinite_input(self):
        points = np.eye(3)
        for indices in (np.array([[0, -1, 2]]), np.array([[0, 1, 3]]), np.array([[0., 1., 2.]])):
            with self.subTest(indices=indices):
                with self.assertRaisesRegex(ValueError, "in-range"):
                    morton_permutation(points, indices)
        points[1, 0] = np.nan
        with self.assertRaisesRegex(ValueError, "finite vertex positions"):
            morton_permutation(points, np.array([[0, 1, 2]]))

    def test_rejects_missing_ordinal_even_when_triplets_are_identical(self):
        triangles = np.array([[0, 1, 2], [0, 1, 2], [1, 3, 2]])
        with self.assertRaisesRegex(ValueError, "bijective"):
            verify_order(triangles, triangles, np.array([0, 0, 2]))

    def test_rejects_winding_change(self):
        original = np.array([[0, 1, 2], [0, 2, 3]])
        reordered = np.array([[3, 2, 0], [0, 1, 2]])
        with self.assertRaisesRegex(ValueError, "oriented"):
            verify_order(original, reordered, np.array([1, 0]))

    def test_fifo_estimator_checks_neighbor_sharing_and_eviction(self):
        triangles = np.r_[np.arange(33).reshape(-1, 3), [[0, 31, 32]]]
        self.assertEqual(_metrics(triangles), {
            "fifo32Misses": 34,
            "adjacentPairs": 11,
            "adjacentPairsWithoutSharedVertex": 10,
        })

    def test_publication_rejects_existing_directory_before_opening_files(self):
        directory = MagicMock(spec=Path)
        directory.mkdir.side_effect = FileExistsError
        with self.assertRaises(FileExistsError):
            _publish(directory, {"original.bin": b"data"}, {"passed": True})
        directory.mkdir.assert_called_once_with(exist_ok=False)
        directory.__truediv__.assert_not_called()


if __name__ == "__main__":
    unittest.main()

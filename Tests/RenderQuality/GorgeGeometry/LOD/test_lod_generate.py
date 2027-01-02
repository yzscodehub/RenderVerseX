"""CPU controls for the protected index-only Gorge LOD generator."""

import unittest

import numpy as np

from lod_generate import _candidates, _locks, _patch_error, _rebuild, _topology, _uv_valid


def grid(side=9, offset=0.):
    points = np.array([[offset + .01*x, .01*y, 0.] for y in range(side) for x in range(side)])
    cells = [side*y+x for y in range(side-1) for x in range(side-1)]
    faces = np.array([face for a in cells
                      for face in ((a, a+1, a+side+1), (a, a+side+1, a+side))])
    return points, faces


class LodTests(unittest.TestCase):
    def test_texture_foldover_and_uv_slivers_are_refused(self):
        uv = np.array([[[0., 0.], [1., 0.], [.5, .00001]]])
        self.assertTrue(_uv_valid(uv, uv))
        for scale in (-1., 0., .1):
            with self.subTest(scale=scale):
                self.assertFalse(_uv_valid(uv, uv * [1., scale]))

    def test_rejects_duplicate_degenerate_and_nonmanifold_faces(self):
        points = np.array([[0., 0., 0.], [1., 0., 0.], [0., 1., 0.],
                           [0., -1., 0.], [0., 0., 1.]])
        fixtures = (
            ([(0, 1, 2), (2, 1, 0)], "Duplicate triangle"),
            ([(0, 2, 0)], "repeats a vertex"),
            ([(0, 1, 2), (1, 0, 3), (0, 1, 4)], "Nonmanifold edge"),
            ([(0, 1, 2), (0, 1, 3)], "Inconsistent edge winding"),
            ([(0, 1, 2), (0, 3, 4)], "Nonmanifold vertex fan"),
        )
        for triangles, error in fixtures:
            with self.subTest(error=error):
                with self.assertRaisesRegex(ValueError, error):
                    _topology(points, np.array(triangles))

    def test_index_range_and_zero_area_are_rejected(self):
        points = np.array([[0., 0., 0.], [1., 0., 0.], [2., 0., 0.]])
        with self.assertRaisesRegex(ValueError, "Invalid indexed"):
            _topology(points, np.array([[0, 1, 3]]))
        with self.assertRaisesRegex(ValueError, "Degenerate triangle area"):
            _topology(points, np.array([[0, 1, 2]]))

    def test_coincident_seam_vertices_and_both_crease_faces_are_frozen(self):
        points = np.array([[0., 0., 0.], [1., 0., 0.], [0., 1., 0.],
                           [0., 0., -1.], [0., 0., 0.], [-1., 0., 0.], [0., -1., 0.]])
        triangles = np.array([[0, 1, 2], [1, 0, 3], [4, 5, 6]])
        locks, faces, evidence = _locks(points, triangles, _topology(points, triangles))
        self.assertEqual(evidence["coincidentPositionVertices"], 2)
        self.assertTrue(locks[[0, 1, 2, 3, 4]].all())
        np.testing.assert_array_equal(faces, [0, 1])

    def test_local_bidirectional_error_detects_parallel_displacement(self):
        source = np.array([[[0., 0., 0.], [1., 0., 0.], [0., 1., 0.]]])
        self.assertAlmostEqual(_patch_error(source, source), 0., delta=1.e-12)
        self.assertAlmostEqual(_patch_error(source, source+[0., 0., .003]), .003, delta=1.e-12)

    def test_collapsing_one_valid_edge_preserves_boundary_and_source_order(self):
        positions, triangles = grid()
        topo = _topology(positions, triangles)
        locked, crease, _ = _locks(positions, triangles, topo)
        normals = np.broadcast_to([0., 0., 1.], positions.shape)
        tangent = np.broadcast_to([1., 0., 0., 1.], (len(positions), 4))
        uv = positions[:, :2]*.1
        found = _candidates(positions, triangles, normals, uv, tangent, topo, locked)
        self.assertTrue(found)
        candidate = found[0]
        lod, evidence = _rebuild(positions, triangles, topo, locked, crease, [candidate])
        mapped = np.where(triangles == candidate.remove, candidate.keep, triangles)
        valid = ~(np.diff(np.sort(mapped, axis=1), axis=1) == 0).any(axis=1)
        np.testing.assert_array_equal(lod, mapped[valid])
        self.assertEqual(len(lod), len(triangles)-2)
        self.assertEqual(evidence["boundaryEdges"], topo.summary()["boundaryEdges"])
        with self.assertRaisesRegex(ValueError, "previously edited one-ring"):
            _rebuild(positions, triangles, topo, locked, crease, [candidate, candidate])
        locked[candidate.keep] = True
        with self.assertRaisesRegex(ValueError, "protected"):
            _rebuild(positions, triangles, topo, locked, crease, [candidate])

    def test_uv_and_tangent_rules_can_rule_out_all_short_edges(self):
        positions, triangles = grid()
        topo = _topology(positions, triangles)
        locked, _, _ = _locks(positions, triangles, topo)
        normals = np.broadcast_to([0., 0., 1.], positions.shape)
        tangents = np.broadcast_to([1., 0., 0., 1.], (len(positions), 4))
        uv = positions[:, :2]*100.
        result = _candidates(positions, triangles, normals, uv, tangents, topo, locked)
        self.assertEqual(result, [])


if __name__ == "__main__":
    unittest.main()

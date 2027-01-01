"""Projection, silhouette and finite-segment controls without a GPU."""
import math
import unittest
from types import SimpleNamespace

import numpy as np

import rock_proxy
import rock_raster as raster


class Raster(unittest.TestCase):
    def test_positive_w_and_near_plane_required(self):
        pair = np.array([[1, 0]])
        for bad in ([0., 0., .1, 0.], [0., 0., -.01, 1.], [1., 3., 1.01, 1.]):
            clip = np.array([bad, [1., 3., .2, 1.]])
            self.assertTrue(math.isinf(raster.envelope(clip, pair, [0, 1])))

    def test_material_guard_covers_triangles_and_blocks_crossing_the_camera(self):
        clip = np.array([[-.75, -.25, .3, 1.], [-.5, -.25, .5, 1.], [-.5, .25, .2, 1.]])
        faces = np.array([[0, 1, 2]])
        mask = raster.occupied(clip, faces, 32, 16)
        self.assertTrue(raster.touches(clip, faces[0], mask))
        other = clip.copy()
        other[:, 0] *= -1
        self.assertFalse(raster.touches(other, faces[0], mask))
        clip[0, 3] = -.2
        self.assertTrue(raster.occupied(clip, faces, 32, 16).all())

    def test_perspective_bound_dominates_barycentric_motion(self):
        a = np.array([[.2, 1., .3, 2.], [1., .5, .5, 1.], [-1., 0., .2, .7], [.2, 1., .3, 2.02]])
        limit = raster.envelope(a, np.array([[3, 0]]), np.arange(4))
        self.assertGreater(limit, 0)
        barycentrics = np.random.default_rng(2701).dirichlet([.4, .6, 1.], size=5000)
        initial = barycentrics @ a[:3]
        final = barycentrics @ a[[3, 1, 2]]
        delta = (initial[:, :2]/initial[:, 3, None] - final[:, :2]/final[:, 3, None])*[1280., 720.]
        self.assertLessEqual(np.linalg.norm(delta, axis=1).max(), limit)

    def test_silhouette_neighborhood_does_not_wrap(self):
        a = np.zeros((4, 6), bool)
        b = a.copy()
        a[0, 0], b[1, 1] = True, True
        self.assertEqual(raster.outside(a, b), 0)
        a[0, -1] = True
        self.assertEqual(raster.outside(a, b), 1)

    def test_previous_view_can_prevent_collapse(self):
        current = np.array([[.3, .1, .2, 1.], [.3, .1, .2, 1.]])
        previous = current.copy()
        previous[1, 0] = .6
        group = SimpleNamespace(coarse=True, fine_pairs=np.array([[1, 0]]), coarse_pairs=np.array([[1, 0]]))
        self.assertEqual(raster.choice("budget", 2, group, [current, previous], [0, 1])[0], "original")
        self.assertEqual(raster.choice("budget", 2, group, [current, current], [0, 1])[0], "coarse")

    def test_segment_nearest_and_range(self):
        triangles = np.array([[[0., 0., z], [1., 0., z], [0., 1., z]] for z in (2., 1.)])
        scene = [(4, SimpleNamespace(material_index=11), triangles, triangles.min(1), triangles.max(1), True)]
        ray = np.array([.2, .2, 0., .01, 0., 0., 1., 2.1])
        hit = rock_proxy.cast(scene, ray)
        self.assertEqual((hit["primitive"], hit["instance"], hit["material"], hit["distance"]), (1, 4, 11, 1.))
        ray[7] = .9
        self.assertFalse(rock_proxy.cast(scene, ray)["hit"])
        ray[3], ray[7] = 1.1, 3.
        self.assertEqual(rock_proxy.cast(scene, ray)["primitive"], 0)


if __name__ == "__main__":
    unittest.main()

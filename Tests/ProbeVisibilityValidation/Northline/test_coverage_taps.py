"""Positive and negative controls for the Northline cache audit."""

import unittest

import numpy as np

from coverage_projection import ACCEPTED, CACHED, PANELS
from coverage_taps import (
    BUILDING, COUNT, GENERATION, NO_SURFACE, PATH, SIDE, SITE_COUNT,
    _check_warm_pixels, _site_positions, _site_tags, check_taps,
)
from test_coverage_projection import make_panel, make_view


class TapTests(unittest.TestCase):
    def setUp(self):
        self.panel = PANELS["wall"]
        self.samples = np.zeros((1, 16), dtype="<f4")
        self.samples[0, :3] = self.panel.center
        self.samples[:, 3].view("<u4")[:] = ACCEPTED | CACHED | 9
        self.samples[:, 8:11] = [.5, .25, .125]
        self.grid = np.zeros((SITE_COUNT, 4), dtype="<f4")
        self.grid[:, 3].view("<u4")[:] = 10
        self.tags = np.full(SITE_COUNT, 10, dtype="<u4")
        # At the plane center both weights are exactly .5. Distinct RGB on
        # the four corners detects swapped channels, offsets, and scaling.
        self.corners = np.array([7 + 7*SIDE, 8 + 7*SIDE, 7 + 8*SIDE, 8 + 8*SIDE])
        self.grid[self.corners, :3] = [[1, 2, 4], [2, 3, 1], [3, 1, 4], [2, 6, 5]]
        self.samples[:, 12:15] = np.array([2, 3, 3.5]) * .5 * self.samples[:, 8:11]

    def test_wide_preserves_extent_and_budget(self):
        points = _site_positions(self.panel, 32).reshape(8, 32, 3)
        span = points[-1, -1]-points[0, 0]
        np.testing.assert_allclose(span, [.48, .56, 0.], atol=1e-7)
        wide = self.grid.copy()
        wide[:, :3] = 0.
        wide[[111, 112, 143, 144], :3] = self.grid[self.corners, :3]
        self.assertEqual(_check_warm_pixels(self.panel, self.samples, wide, self.tags, 150.,
                                            width=32), (1, 0.))

    def test_guard_refuses_an_unsupported_neighbor(self):
        self.grid[6+7*SIDE, 3:4].view("<u4")[:] = NO_SURFACE
        self.assertEqual(_check_warm_pixels(self.panel, self.samples, self.grid, self.tags, 150.), (1, 0.))
        with self.assertRaisesRegex(AssertionError, "cached-bit"):
            _check_warm_pixels(self.panel, self.samples, self.grid, self.tags, 150., guard=True)

    def test_warm_bilinear_rgb(self):
        self.assertEqual(_check_warm_pixels(self.panel, self.samples, self.grid, self.tags, 150.), (1, 0.))
        self.samples[0, 13] += .001
        with self.assertRaisesRegex(AssertionError, "RGB"):
            _check_warm_pixels(self.panel, self.samples, self.grid, self.tags, 150.)

    def test_warm_requires_all_four_build_and_current_material_tags(self):
        self.grid[:, 3].view("<u4")[self.corners[-1]] = 11
        with self.assertRaisesRegex(AssertionError, "unsupported reads"):
            _check_warm_pixels(self.panel, self.samples, self.grid, self.tags, 150.)
        self.grid[:, 3].view("<u4")[self.corners[-1]] = 10
        self.tags[self.corners[0]] = NO_SURFACE
        with self.assertRaisesRegex(AssertionError, "unsupported reads"):
            _check_warm_pixels(self.panel, self.samples, self.grid, self.tags, 150.)

    def test_warm_raised_joint_requires_fallback(self):
        panel = PANELS["seam"]
        self.samples[:, :3] = [-2.135, .003, .20]
        with self.assertRaisesRegex(AssertionError, "unsupported reads"):
            _check_warm_pixels(panel, self.samples, self.grid, self.tags, 150.)
        self.samples[:, 3].view("<u4")[:] = ACCEPTED | 9
        self.assertEqual(_check_warm_pixels(panel, self.samples, self.grid, self.tags, 150.), (0, 0.))

    def test_warm_rejects_receiver_beyond_lattice(self):
        self.samples[0, 0] += .25
        with self.assertRaisesRegex(AssertionError, "beyond cache panel"):
            _check_warm_pixels(self.panel, self.samples, self.grid, self.tags, 150.)

    def test_site_tags_derive_from_jittered_depth_and_detect_clipping(self):
        for phase in ((0., 0.), (.0003, -.0006)):
            with self.subTest(jitter=phase):
                eye, matrix = make_view(phase)
                panel = PANELS["seam"]
                samples = make_panel("seam", matrix, eye)
                tags, _ = _site_tags(panel, matrix, samples, _site_positions(panel))
                self.assertEqual(set(tags), {12, 13, NO_SURFACE})
        _, wrong_matrix = make_view((-.25, 0.))
        with self.assertRaisesRegex(AssertionError, "outside readback"):
            _site_tags(panel, wrong_matrix, samples, _site_positions(panel))

    def test_detects_wrong_build_tag(self):
        eye, matrix = make_view()
        pixels = make_panel("wall", matrix, eye)
        pixels[:, 3].view("<u4")[:] &= ~np.uint32(CACHED)
        count = 32
        words = np.zeros((120, 128), dtype="<u4")
        words[0, [GENERATION, COUNT, PATH]] = [1, count, BUILDING]
        grid = np.zeros((SIDE, SIDE, 4), dtype="<f4")
        grid[:, :, 3].view("<u4").flat[:count] = 12
        views = np.broadcast_to(matrix.reshape(16), (120, 16))
        frames = np.broadcast_to(pixels, (120, *pixels.shape))
        grids = np.broadcast_to(grid, (120, *grid.shape))
        self.assertEqual(check_taps("wall", views, frames, words, grids)["built_sites"], count)
        grid[0, 0, 3:4].view("<u4")[0] = 13
        with self.assertRaisesRegex(AssertionError, "frame 1: build site tag"):
            check_taps("wall", views, frames, words, grids)

    def test_reference_rejects_cached_flags(self):
        eye, matrix = make_view()
        pixels = make_panel("wall", matrix, eye)
        words = np.zeros((120, 128), dtype="<u4")
        grid = np.zeros((120, SIDE, SIDE, 4), dtype="<f4")
        views = np.broadcast_to(matrix.reshape(16), (120, 16))
        frames = np.broadcast_to(pixels, (120, *pixels.shape))
        with self.assertRaisesRegex(AssertionError, "outside warm path"):
            check_taps("wall", views, frames, words, grid)
        pixels[:, 3].view("<u4")[:] &= ~np.uint32(CACHED)
        self.assertEqual(check_taps("wall", views, frames, words, grid)["warm_frames"], 0)


if __name__ == "__main__":
    unittest.main()

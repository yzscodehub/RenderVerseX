import unittest

import numpy as np

import tour


class TourTests(unittest.TestCase):
    def setUp(self):
        self.wall = np.array([[[1., -2., -2.], [1., 2., -2.], [1., 0., 2.]]])

    def test_interpolated_camera_segment_crosses_a_wall_between_safe_keys(self):
        a, b = np.array([0., 0., 0.]), np.array([2., 0., 0.])
        self.assertAlmostEqual(tour.intersections(self.wall, a, b)[0], .5)
        self.assertFalse(len(tour.intersections(self.wall, a, -b)))
        self.assertLess(tour.camera_clearance(self.wall, [a, b], .1, 55.)["minimumMargin"], 0)

    def test_near_corner_overlap_rejects_a_clear_eye(self):
        points = [np.zeros(3), np.array([.89, 0., 0.])]
        self.assertGreater(tour.camera_clearance(self.wall, points, .01, 58.)["minimumMargin"], 0)
        self.assertLess(tour.camera_clearance(self.wall, points, .1, 58.)["minimumMargin"], 0)
        with self.assertRaises(ValueError):
            tour.camera_clearance(self.wall, points, .1, 180.)

    def test_low_contrast_is_detected_even_with_a_few_bright_pixels(self):
        rgb = np.full((1440, 2560, 3), 113, dtype=np.uint8)
        rgb[8, 8] = 255
        self.assertEqual(tour.luma_metrics(rgb)["sample"]["spread"], 0)
        rgb[:720] = 255
        self.assertEqual(tour.luma_metrics(rgb)["full"]["spread"], 142)
        self.assertEqual(tour.luma_metrics(rgb)["sample"]["spread"], 142)
        with self.assertRaises(ValueError):
            tour.luma_metrics(rgb[:-1])


if __name__ == "__main__":
    unittest.main()

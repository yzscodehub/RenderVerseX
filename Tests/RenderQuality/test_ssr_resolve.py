"""Reference checks for the clipped, ordered SSR receiver footprint."""

import math
import unittest
from itertools import product


def legacy(x, y, width, height, radius):
    """The reference loop considers 49 taps, then discards ineligible ones."""
    for j in range(-3, 4):
        for i in range(-3, 4):
            if radius and (abs(i) > radius or abs(j) > radius):
                continue
            if not radius and (i not in (0, 1) or j not in (0, 1)):
                continue
            if 0 <= x + i < width and 0 <= y + j < height:
                yield i, j


def clipped(x, y, width, height, radius):
    lower, upper = (-radius, radius) if radius else (0, 1)
    for j in range(max(lower, -y), min(upper, height - 1 - y) + 1):
        for i in range(max(lower, -x), min(upper, width - 1 - x) + 1):
            yield i, j


class AmbientOcclusionFootprint(unittest.TestCase):
    def test_bilateral_retains_all_noncentral_taps_in_order(self):
        for configured in range(-2, 13):
            radius = min(8, max(1, configured))
            reference = [i for i in range(-8, 9) if i and abs(i) <= radius]
            self.assertEqual([i for i in range(-radius, radius + 1) if i], reference)


class ReflectionFootprint(unittest.TestCase):
    def test_edges_odd_sizes_and_full_frame_centers(self):
        for w, h in [(1, 1), (1, 9), (2, 2), (3, 5), (7, 8), (13, 11),
                     (1279, 721), (1280, 720), (2560, 1440)]:
            def boundary(n):
                return {-1, 0, 1, 2, 3, n // 2, n - 4, n - 3, n - 2, n - 1, n}
            for x, y, radius in product(boundary(w), boundary(h), range(4)):
                args = x, y, w, h, radius
                self.assertEqual(list(legacy(*args)), list(clipped(*args)), args)

    def test_roughness_thresholds_and_half_resolution(self):
        for w in (1, 2, 3, 7, 15, 16, 31, 2560):
            for trace in (w, (w + 1) // 2):
                for x in (0, w // 2, w - 1):
                    coord = (x + 0.5) / w * trace - 0.5
                    for roughness in (0, 0.1, 0.10001, 0.28, 0.33, 0.41, 1):
                        sigma = min(1.5, max(0.5, roughness**2 * 12 * trace / w))
                        radius = math.ceil(2 * sigma) if roughness > 0.1 else 0
                        center = math.floor(coord + (0.5 if radius else 0))
                        args = center, 0, trace, 1, radius
                        self.assertEqual(list(legacy(*args)), list(clipped(*args)), args)


if __name__ == "__main__":
    unittest.main()

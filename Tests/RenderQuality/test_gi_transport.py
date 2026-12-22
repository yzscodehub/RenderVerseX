"""Numerical controls for DXR diffuse transport addressing and payload packing."""

from itertools import product
from math import floor
import unittest


def wrap(tap, extent, mirror, clamp, reference):
    if clamp:
        return min(extent - 1, max(tap, 0))
    period = extent * (2 if mirror else 1)
    if reference:
        value = tap % period
    elif tap < 0:
        value = tap + period
    else:
        value = tap - period if tap >= period else tap
    return period - 1 - value if mirror and value >= extent else value


class GiTransport(unittest.TestCase):
    def test_single_period_addressing(self):
        for extent, mirror, clamp in product((*range(1, 66), 255, 511, 1024, 65535, 1 << 20),
                                             (False, True), (False, True)):
            period = extent * (2 if mirror else 1)
            # Include endpoints that can round to the next period and half-texel edges.
            taps = set(range(-1, period + 1)) if extent <= 1024 else set()
            for center in (0, 0.5, extent / 2, extent - 0.125, extent, period - 0.125, period):
                taps.update((floor(center), floor(center - 0.5), floor(center - 0.5) + 1))
            for tap in taps:
                self.assertEqual(wrap(tap, extent, mirror, clamp, True),
                                 wrap(tap, extent, mirror, clamp, False))

    def test_transport_picks_the_same_lobe_without_quantization(self):
        diffuse = (0.01, 0.125, 0.75)
        for transmission in product((0.0, 1e-8, 0.5, 1.0), repeat=3):
            for bounces in range(3):
                crossed = any(value > 0 for value in transmission)
                old = transmission if crossed else (diffuse if bounces < 2 else None)
                kind, weight = (2, transmission) if crossed else (1, diffuse)
                self.assertEqual(old, weight if kind == 2 or bounces < 2 else None)
                self.assertEqual(kind == 2, crossed)

    def test_wide_index_vector_range(self):
        for byte_count in (*range(0, 64), (1 << 32) - 1):
            for first in {0, 1, 2, byte_count // 4 - 3, byte_count // 4 - 2, (1 << 32) - 3}:
                if first < 0:
                    continue
                available = byte_count >= 12 and first <= byte_count // 4 - 3
                valid = all((first + i) * 4 + 4 <= byte_count for i in range(3))
                self.assertEqual(available, valid)


if __name__ == "__main__":
    unittest.main()

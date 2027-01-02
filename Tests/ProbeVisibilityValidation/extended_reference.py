"""Independent wall-bounce integrals for the extended DXR probe fixture.

Geometry clips the illuminated disk before quadrature. Only the calibrated
back wall reflects. Added blockers are black and do not contribute radiance.
The little-endian G2E1 file contains a <4sII header and <I294f records.
Each record holds kind, shape parameters p and q, lamp X, unobstructed mean,
quadrature drift relative to that mean, and 289 receiver values.
"""

import argparse
from functools import lru_cache
import math
import os
from pathlib import Path
import struct
import tempfile

from generate_room import BUFFER, MODEL, ROOM_ASSETS, pinned_input, reference


SHELF = 1
PARTITION = 2
SCREEN = 3
SCREEN_Z = -3.31
PARTITION_CENTER_Z = -3.03
GRID_SIZE = 17
SAMPLE_COUNT = GRID_SIZE**2
HEADER = struct.Struct("<4sII")
RECORD = struct.Struct(f"<I{5 + SAMPLE_COUNT}f")
SHAPES = (
    (SHELF, 2.401, 0.071), (SHELF, 2.465, 0.147),
    (SHELF, 2.438, 0.201), (SHELF, 2.491, 0.248),
    (PARTITION, 1.024, 0.38), (PARTITION, 1.076, -0.42),
    (PARTITION, 1.009, -0.65), (PARTITION, 1.083, 0.71),
) + tuple((SCREEN, center, 0.12) for center in (
    0.65, 0.75, 0.85, 0.95, 1.05, 1.15, 1.25, 1.35, 1.45,
)) + ((SCREEN, 1.04, 0.05), (SCREEN, 1.06, 0.05))
RECEIVERS = tuple(
    (1.05 + x * 0.0075, -3.03 + z * 0.0075)
    for x in range(-8, 9) for z in range(-8, 9)
)
DISK_GAP = reference.LIGHT_Z - reference.WALL_Z
DISK_RADIUS = math.sqrt(reference.RANGE**2 - DISK_GAP**2)
RECEIVER_Y = reference.ROOM[1]
FLUX = 20 * 0.1 * 0.578596 * DISK_GAP / math.pi**2


def wall_intervals(kind, p, q, lamp, receiver_x, receiver_z):
    """Return the clipped coordinate axis and its visible intervals."""
    infinity = math.inf
    if kind == SHELF:
        # A site below the shelf can be obscured from the ceiling, and a
        # site above it can be obscured from the lamp. In each case solve
        # the segment's shelf-plane intersection for the rear edge.
        length = receiver_z - reference.WALL_Z
        lower = p - q * (RECEIVER_Y - p) / (length - q)
        upper = (
            infinity if q >= DISK_GAP
            else p + q * (p - reference.LIGHT_Y) / (DISK_GAP - q)
        )
        return 1, ((-infinity, lower), (upper, infinity))

    if kind == PARTITION:
        def side(x, z):
            return x - (p + q * (z - PARTITION_CENTER_Z))

        light_side = side(lamp, reference.LIGHT_Z)
        receiver_side = side(receiver_x, receiver_z)
        if light_side == 0.0 or receiver_side == 0.0:
            raise ValueError("Lamp or receiver lies on the partition")
        if (light_side < 0) != (receiver_side < 0):
            return 0, ()
        boundary = p + q * (reference.WALL_Z - PARTITION_CENTER_Z)
        intervals = ((-infinity, boundary),) if light_side < 0 else ((boundary, infinity),)
        return 0, intervals

    if kind == SCREEN:
        # The lamp-to-wall segment is behind the screen. Project the
        # screen's edges onto the wall from the receiver's position.
        fraction = (SCREEN_Z - reference.WALL_Z) / (receiver_z - reference.WALL_Z)
        low = (p - q - fraction * receiver_x) / (1 - fraction)
        high = (p + q - fraction * receiver_x) / (1 - fraction)
        return 0, ((-infinity, low), (high, infinity))

    raise ValueError(f"Unknown blocker kind {kind}")


@lru_cache(maxsize=24)
def quadrature_samples(lamp, axis, lower, upper, order):
    """Map an allowed strip to smooth Gauss-Legendre coordinates."""
    center = lamp if axis == 0 else reference.LIGHT_Y
    clipped_lower = max(lower, center - DISK_RADIUS)
    clipped_upper = min(upper, center + DISK_RADIUS)
    if clipped_lower >= clipped_upper:
        return ()
    angle_lower = math.asin(max(-1.0, (clipped_lower - center) / DISK_RADIUS))
    angle_upper = math.asin(min(1.0, (clipped_upper - center) / DISK_RADIUS))
    angle_middle = (angle_lower + angle_upper) / 2
    angle_scale = (angle_upper - angle_lower) / 2
    nodes = reference.quadrature(order)
    samples = []
    for node, weight in nodes:
        angle = angle_middle + node * angle_scale
        primary = DISK_RADIUS * math.sin(angle)
        half_span = DISK_RADIUS * math.cos(angle)
        for cross_node, cross_weight in nodes:
            secondary = cross_node * half_span
            dx, dy = (primary, secondary) if axis == 0 else (secondary, primary)
            distance2 = DISK_GAP**2 + dx*dx + dy*dy
            attenuation = max(0, 1 - distance2 / reference.RANGE**2)**2
            jacobian = angle_scale * half_span**2
            power = FLUX * attenuation / distance2**1.5 * jacobian * weight * cross_weight
            samples.append((lamp + dx, RECEIVER_Y - reference.LIGHT_Y - dy, power))
    return tuple(samples)


def integrate(lamp, x, z, axis, intervals, order):
    height = z - reference.WALL_Z
    height2 = height * height
    result = 0.0
    for lower, upper in intervals:
        for wall_x, dy, power in quadrature_samples(lamp, axis, lower, upper, order):
            dx = x - wall_x
            distance2 = dx*dx + dy*dy + height2
            result += power * dy / (distance2 * distance2)
    return height * result


def records():
    for kind, p, q in SHAPES:
        for lamp, clear_mean in reference.CLEAR_MEAN.items():
            values = []
            drift = 0.0
            for x, z in RECEIVERS:
                axis, intervals = wall_intervals(kind, p, q, lamp, x, z)
                coarse = integrate(lamp, x, z, axis, intervals, 24)
                fine = integrate(lamp, x, z, axis, intervals, 36)
                if not math.isfinite(fine) or fine < 0 or not math.isfinite(coarse) or coarse < 0:
                    raise ValueError(f"Invalid radiance for {(kind, p, q, lamp, x, z)}")
                drift = max(drift, abs(fine - coarse) / clear_mean)
                values.append(fine)
            if not math.isfinite(drift) or drift > 2e-6:
                raise ValueError(f"Quadrature failed to converge for {(kind, p, q, lamp)}: {drift}")
            yield (kind, p, q, lamp, clear_mean, drift, *values)


def write_fixture(output):
    pinned_input(ROOM_ASSETS, MODEL)
    pinned_input(ROOM_ASSETS, BUFFER)
    data = b"".join(RECORD.pack(*row) for row in records())
    count = len(SHAPES) * len(reference.CLEAR_MEAN)
    if len(data) != count * RECORD.size:
        raise ValueError("Unexpected extended room record count")

    output.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(
            dir=output.parent, prefix=f".{output.name}.", delete=False
        ) as stream:
            temporary = Path(stream.name)
            stream.write(HEADER.pack(b"G2E1", count, SAMPLE_COUNT))
            stream.write(data)
        os.replace(temporary, output)
    finally:
        if temporary is not None and temporary.exists():
            temporary.unlink()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    options = parser.parse_args()
    try:
        write_fixture(options.output)
    except (ValueError, OSError) as error:
        parser.exit(1, f"{error}\n")

"""Independently audit the Northline Bay optical readback for one recording."""

import numpy as np


WALL_CENTER = np.array([-0.75, 1.9, -4.8745], dtype=np.float32)
WALL_XY_HALF_EXTENT = np.float32(0.06)
WALL_Z_TOLERANCE = np.float32(0.004)
WALL_RESPONSE = np.array([0.5546875, 0.5283203125, 0.4443359375])
LAMP_POSITION = np.array([-1.9, 3.52, 1.7])
LAMP_RGB = np.array([1.0, 0.83, 0.64])
LAMP_RANGE = 7.0
LAMP_BASE_POWER = 300.0
LAMP_INNER = np.cos(np.deg2rad(20.65))
LAMP_OUTER = np.cos(np.deg2rad(35.0))
FLOOR_WITNESSES = ((-1.4, 0.0, 0.2), (0.0, 0.0, -2.18))

# Indices relative to the diagnostic UAV, with the CPU envelope removed.
REFERENCE = 0
RESIDENT = 1
WARMUP = 2
COMPOSITE_DISABLED = 3
JOB_PATH = 18
POWER = 27
RECEIVER_COUNT = 8
GRID_SIZE = 9


def _lamp_axes():
    axis = np.array([1.9, -2.77, -1.0])
    axis /= np.linalg.norm(axis)
    turn = np.deg2rad(8)
    x, y, z = axis
    rotated = np.array([
        np.cos(turn) * x + np.sin(turn) * z,
        y,
        -np.sin(turn) * x + np.cos(turn) * z,
    ])
    return axis, rotated


def _witnesses(words, optical):
    direct = np.isin(words[:, JOB_PATH], (REFERENCE, COMPOSITE_DISABLED))
    sampled = direct & (optical[:, POWER] > 0.0)
    assert np.all(words[~sampled, 64:104] == 0), "unexpected witness rays"
    if not np.any(sampled):
        return {}

    lamp = optical[sampled, 20:23]
    axis = optical[sampled, 28:31]
    power = optical[sampled, POWER]
    error = 0.0
    min_unoccluded = float("inf")
    for i, point in enumerate(FLOOR_WITNESSES):
        start = 64 + 20 * i
        position = optical[sampled, start:start+3]
        normal = optical[sampled, start+4:start+7]
        reflectance = optical[sampled, start+8:start+11]
        incoming = optical[sampled, start+12:start+15]
        counters = words[sampled, start+16:start+20]
        np.testing.assert_allclose(position, np.broadcast_to(point, position.shape),
                                   rtol=0.0, atol=0.001)
        assert np.all(optical[sampled, start+3] == 1.0), "witness did not reach its floor point"
        np.testing.assert_allclose(np.linalg.norm(normal, axis=1), 1.0, rtol=0.0, atol=1.0e-5)
        assert np.all(normal[:, 1] > 0.99), "witness hit has the wrong floor orientation"
        assert np.all((reflectance > 0.0) & (reflectance <= 1.0)), "invalid floor BRDF"

        light_to_hit = position - lamp
        distance = np.linalg.norm(light_to_hit, axis=1)
        direction = light_to_hit / distance[:, None]
        cone_dot = np.sum(direction * axis, axis=1)
        cone = np.clip((cone_dot - LAMP_OUTER) / (LAMP_INNER - LAMP_OUTER), 0.0, 1.0)
        range_attenuation = (1.0 - (distance / LAMP_RANGE)**2)**2 / distance**2
        floor_cosine = -np.sum(normal * direction, axis=1)
        assert np.all((distance > 0.01) & (distance < LAMP_RANGE)), "witness outside lamp range"
        assert np.all((floor_cosine > 0.0) & (cone > 0.0)), "witness outside lamp cone"
        expected = (cone * range_attenuation * floor_cosine * power / np.pi)[:, None]
        expected = expected * LAMP_RGB * reflectance

        if i == 0:
            assert np.all(counters == [1, 0, 0, 1]), "open floor witness lost visibility"
            np.testing.assert_allclose(incoming, expected, rtol=5.0e-6, atol=1.0e-8)
            error = float(np.max(np.abs(incoming - expected)))
        else:
            # The cone and attenuation also predict positive energy for this
            # point. It is the actual opaque hit that makes the result zero.
            assert np.all(counters == [1, 1, 0, 0]), "blocked floor witness lacks an opaque hit"
            assert not np.any(incoming), "blocked floor witness contributed energy"
            min_unoccluded = float(expected.min())

    return {
        "litWitnessFrames": int(sampled.sum()),
        "openWitnessMaxAbsoluteError": error,
        "blockedWitnessMinUnoccludedRadiance": min_unoccluded,
    }


def _bilinear(words, grid, pixels, receiver):
    radiance_error = 0.0
    for frame in np.flatnonzero(words[:, JOB_PATH] == RESIDENT):
        field = grid[frame]
        assert np.isfinite(field).all(), f"nonfinite cache field at tick {frame+1}"
        assert np.all(field[:, :, 3] == 1.0), f"invalid cache node at tick {frame+1}"
        assert np.all(field[:, :, :3] >= 0.0), f"negative cache radiance at tick {frame+1}"
        # Use double precision and explicit corner weights, independently of
        # HLSL's float interpolation. GPU storage has x varying fastest.
        samples = pixels[frame, receiver[frame]].astype(np.float64)
        grid_position = np.clip(
            (samples[:, :2] - WALL_CENTER[:2]) / (2.0 * WALL_XY_HALF_EXTENT) + 0.5,
            0.0, 1.0) * (GRID_SIZE - 1)
        base = np.minimum(grid_position.astype(np.intp), GRID_SIZE - 2)
        x, y = base.T
        u, v = (grid_position - base).T
        rgb = ((1-u)*(1-v))[:, None] * field[y, x, :3]
        rgb += (u*(1-v))[:, None] * field[y, x+1, :3]
        rgb += ((1-u)*v)[:, None] * field[y+1, x, :3]
        rgb += (u*v)[:, None] * field[y+1, x+1, :3]
        power = words[frame, POWER].view(np.float32)
        expected = rgb * (power / LAMP_BASE_POWER) * samples[:, 8:11]
        np.testing.assert_allclose(samples[:, 12:15], expected, rtol=2.0e-6, atol=5.0e-10,
                                   err_msg=f"cache energy or bilinear lookup mismatch at tick {frame+1}")
        radiance_error = max(radiance_error, float(np.max(np.abs(samples[:, 12:15] - expected))))
    return radiance_error


def check_pixels(words, grid, pixels):
    """Check the pinned 2K Bay receiver, RGB transport and optical witnesses.

    The inputs contain 120 presented frames. words is the 128-dword GPU
    header, grid is the 9×9 field, and pixels is the 64×64 audit rectangle.
    The pixel fields include position/eligibility, normal/depth, response
    and unexposed RGB with the composed red contribution in the last lane.
    """
    if not __debug__:
        raise RuntimeError("Optical verification requires Python assertions")
    assert words.shape == (120, 128) and words.dtype == np.uint32
    assert grid.shape == (120, GRID_SIZE, GRID_SIZE, 4) and grid.dtype == np.float32
    assert pixels.shape == (120, 64 * 64, 16) and pixels.dtype == np.float32
    assert np.isin(words[:, JOB_PATH], (REFERENCE, RESIDENT, WARMUP, COMPOSITE_DISABLED)).all()
    assert np.isfinite(pixels).all(), "nonfinite G-buffer or optical data"

    optical = words.view(np.float32).astype(np.float64)
    np.testing.assert_allclose(optical[:, 20:23], np.broadcast_to(LAMP_POSITION, (120, 3)),
                               atol=1.0e-6, rtol=0.0)
    np.testing.assert_allclose(optical[:, 24:27], np.broadcast_to(LAMP_RGB, (120, 3)),
                               atol=1.0e-6, rtol=0.0)
    assert np.all(optical[:, 23] == LAMP_RANGE)
    np.testing.assert_allclose(optical[:, 31], LAMP_INNER, atol=1.0e-6, rtol=0.0)
    np.testing.assert_allclose(optical[:, 51], LAMP_OUTER, atol=1.0e-6, rtol=0.0)
    assert np.all(optical[:, 48:51] == WALL_CENTER)
    power = optical[:, POWER]
    assert np.isin(power, (0.0, 150.0, 300.0)).all()
    axis = optical[:, 28:31]
    authored, rotated = _lamp_axes()
    axis_error = np.minimum(np.linalg.norm(axis - authored, axis=1),
                            np.linalg.norm(axis - rotated, axis=1))
    assert np.all(axis_error < 2.0e-6), "unexpected lamp orientation in optical input"

    mask_value = pixels[..., 3]
    assert np.all((mask_value == 0.0) | (mask_value == 1.0))
    receiver = mask_value == 1.0
    distance = np.abs(pixels[..., :3] - WALL_CENTER)
    expected = ((pixels[..., 11] >= 0.5) & (pixels[..., 6] > 0.995) &
                (distance[..., :2] <= WALL_XY_HALF_EXTENT).all(axis=2) &
                (distance[..., 2] <= WALL_Z_TOLERANCE))
    np.testing.assert_array_equal(receiver, expected)
    coverage = receiver.sum(axis=1)
    np.testing.assert_array_equal(coverage, words[:, RECEIVER_COUNT])
    assert np.min(coverage) >= 1000, "insufficient coverage of the pinned Bay receiver"
    assert not np.any(pixels[~receiver, 12:]), "the pass wrote bounce outside the receiver"

    samples = pixels[receiver].astype(np.float64)
    np.testing.assert_allclose(np.linalg.norm(samples[:, 4:7], axis=1), 1.0,
                               atol=1.0e-5, rtol=0.0)
    assert np.all((samples[:, 7] > 0.0) & (samples[:, 7] < 1.0)), "invalid receiver depth"
    np.testing.assert_allclose(samples[:, 8:11], np.broadcast_to(WALL_RESPONSE, (len(samples), 3)),
                               atol=0.001, rtol=0.0)
    assert np.all(samples[:, 12:16] >= 0.0), "negative optical result"

    def per_receiver(values):
        return np.repeat(values, coverage, axis=0)

    # Exclude the actual inspection light's direct term with the recorded
    # pose. An out-of-cone wall pixel can still see in-cone reflected light.
    lamp_to_wall = samples[:, :3] - per_receiver(optical[:, 20:23])
    direction = lamp_to_wall / np.linalg.norm(lamp_to_wall, axis=1)[:, None]
    cone_dot = np.sum(direction * per_receiver(axis), axis=1)
    min_cone_margin = float(np.min(per_receiver(optical[:, 51]) - cone_dot))
    assert min_cone_margin > 0.0, "receiver admits direct light from the spotlight"

    off = power == 0.0
    if np.any(off):
        assert not np.any(pixels[off, :, 12:]), "off frames have nonzero light"
        assert not np.any(words[off, 0]) and not np.any(words[off, 32:46]), "off frames traced"
    for frame in np.flatnonzero(~off):
        assert np.all(pixels[frame, receiver[frame], 12:15].mean(axis=0) > 0.0), (
            f"missing RGB contribution at tick {frame+1}")

    exposure = optical[:, 53]
    assert np.all(np.isfinite(exposure) & (exposure > 0.0)), "invalid producer exposure"
    expected_red = samples[:, 12] * per_receiver(exposure)
    irradiance = expected_red * np.pi / samples[:, 8]
    error = np.abs(samples[:, 15] - expected_red)
    # The RGBA16F producer converts irradiance before material modulation
    # in the compositor. Admit one half-precision spacing even at zero and
    # in the subnormal range. The margin covers subsequent float32 arithmetic.
    spacing = np.ldexp(1.0, np.maximum(np.frexp(irradiance)[1] - 11, -24))
    red_spacing = spacing * samples[:, 8] / np.pi
    max_ulp = float(np.max(error / red_spacing))
    assert max_ulp <= 1.002, f"producer exposure or compositor mismatch ({max_ulp} FP16 ULP)"

    return {
        "receiverMinPixels": int(coverage.min()),
        "receiverMaxPixels": int(coverage.max()),
        "minimumDirectConeMargin": min_cone_margin,
        "offFrames": int(off.sum()),
        "residentFrames": int(np.count_nonzero(words[:, JOB_PATH] == RESIDENT)),
        "maxResidentLookupError": _bilinear(words, grid, pixels, receiver),
        "maxCompositeError": float(np.max(error)),
        "maxCompositeHalfUlp": max_ulp,
        **_witnesses(words, optical),
    }

"""Audit Northline cache ownership and scene-linear radiance from GPU readback."""

import numpy as np

from coverage_projection import ACCEPTED, CACHED, PANELS, RESOLUTION, SLOT_MASK


SIDE = 16
SITE_COUNT = SIDE * SIDE
NO_SURFACE = np.uint32(0xffffffff)
BASE_POWER = 300.
PLANE_LIMIT = .001
GENERATION, FIRST, COUNT, PATH, POWER = 14, 16, 17, 18, 27
REFERENCE, WARM, BUILDING, COMPOSITE_DISABLED = 0, 1, 2, 3
LAYOUTS = {"uniform": 0, "wide": 1, "guard": 2, "grazing": 3}


def _site_positions(panel, width=SIDE):
    # X varies fastest, and the lattice includes both panel endpoints.
    row, column = np.divmod(np.arange(SITE_COUNT), width)
    fraction = np.column_stack((column, row)) / [width - 1, SITE_COUNT//width - 1]
    points = np.tile(panel.center, (SITE_COUNT, 1))
    points[:, panel.tangents] += (2. * fraction - 1.) * panel.half_extent
    return points


def _site_tags(panel, view, pixels, sites):
    matrix = view.astype(np.float64).reshape(4, 4)
    clip = np.column_stack((sites, np.ones(SITE_COUNT))) @ matrix
    assert np.isfinite(clip).all() and (clip[:, 3] > 0.).all(), "invalid site projection"
    screen = (clip[:, :2] / clip[:, 3, None] * [.5, -.5] + .5) * RESOLUTION
    # This capture must fully cover the lattice. Treat a clipped readback as
    # an invalid test rather than interpreting missing evidence as no support.
    texels = np.floor(screen).astype(np.intp)
    x, y = (texels - panel.origin).T
    width, height = panel.size
    assert ((x >= 0) & (x < width) & (y >= 0) & (y < height)).all(), "site outside readback window"
    samples = pixels[y * width + x]
    slots = samples[:, 3].view("<u4") & SLOT_MASK
    guides = (samples[:, 11] >= .5) & (samples[:, 4 + panel.normal] > .995) & (slots != 0)

    # Reconstruct depth at the sampled texel center, independently of the
    # position and cache bits written by the shader.
    sample_ndc = ((texels + .5) * 2. / RESOLUTION - 1.) * [1., -1.]
    homogeneous = np.column_stack((sample_ndc, samples[:, 7], np.ones(SITE_COUNT)))
    homogeneous = homogeneous @ np.linalg.inv(matrix)
    assert np.isfinite(homogeneous[guides]).all() and (homogeneous[guides, 3] > 0.).all(), (
        "invalid G-buffer depth at supported site"
    )
    height = homogeneous[guides, panel.normal] / homogeneous[guides, 3]
    from_depth = np.abs(height - sites[guides, panel.normal]) <= PLANE_LIMIT
    from_gbuffer = np.abs(samples[guides, panel.normal] -
                          np.float32(panel.center[panel.normal])) <= np.float32(PLANE_LIMIT)
    assert np.array_equal(from_depth, from_gbuffer), "site plane test diverges under depth reconstruction"
    supported = guides.copy()
    supported[guides] = from_depth
    tags = np.where(supported, slots + np.uint32(1), NO_SURFACE)
    pixel_margin = float(np.abs(screen - np.rint(screen)).min())
    return tags, pixel_margin


def _check_warm_pixels(panel, samples, field, tags, power, *, width=SIDE, guard=False):
    taps_rgb = field[:, :3]
    assert np.isfinite(taps_rgb).all() and (taps_rgb >= 0.).all(), "invalid field radiance"
    flags = samples[:, 3].view("<u4")
    cached = (flags & CACHED) != 0
    receiver_tag = (flags & SLOT_MASK) + np.uint32(1)
    center = np.asarray(panel.center, dtype="<f4")
    radius = np.asarray(panel.half_extent, dtype="<f4")

    # Cell selection is discrete. Use the recorded shader position and the
    # exact float32 arithmetic of its coordinate mapping before taking floor.
    # Using depth reconstructed in double here would assign genuine boundary
    # pixels to neighboring cells. No cached-bit mismatches are tolerated.
    local = samples[:, :3] - center
    assert np.isfinite(local).all() and (np.abs(local[:, panel.tangents]) <= radius).all(), (
        "receiver beyond cache panel"
    )
    assert (np.abs(local[:, panel.normal]) <= np.float32(.004)).all(), "receiver beyond panel depth"
    plane_ok = np.abs(local[:, panel.normal]) <= np.float32(PLANE_LIMIT)
    shape = np.array([width, SITE_COUNT//width])
    coord = np.clip(local[:, panel.tangents]/(2.*radius)+.5, 0., 1.) * (shape-1).astype("<f4")
    base = np.minimum(np.floor(coord).astype(np.intp), shape-2)
    tap_indices = (base[:, 0] + width*base[:, 1])[:, None] + [0, 1, width, width+1]
    stored_tags = field[:, 3].view("<u4")
    expected = (plane_ok &
                np.all(stored_tags[tap_indices] == receiver_tag[:, None], axis=1) &
                np.all(tags[tap_indices] == receiver_tag[:, None], axis=1))
    if guard:
        # Cross-shaped dilation of the four-point footprint. The outer grid
        # edge alone is not a material discontinuity.
        for dx, dy in ((-1,0), (-1,1), (2,0), (2,1), (0,-1), (1,-1), (0,2), (1,2)):
            x, y = (base + [dx, dy]).T
            exists = (x >= 0) & (x < width) & (y >= 0) & (y < shape[1])
            expected[exists] &= stored_tags[x[exists]+width*y[exists]] == receiver_tag[exists]
    assert np.array_equal(cached, expected), (
        f"cached-bit mismatch: {np.count_nonzero(cached & ~expected)} unsupported reads, "
        f"{np.count_nonzero(~cached & expected)} missed reads"
    )

    # Use explicit double-precision corner weights to verify the shader's
    # float32 nested lerps. The tolerance is absolute per channel, scaled by
    # the largest possible contribution, to cover cancellation near zero.
    u, v = (coord[cached].astype(np.float64) - base[cached]).T
    weights = np.column_stack(((1-u)*(1-v), u*(1-v), (1-u)*v, u*v))
    corners = taps_rgb[tap_indices[cached]]
    response = samples[cached, 8:11].astype(np.float64)
    assert np.isfinite(response).all() and ((response >= 0.) & (response <= 1.)).all(), (
        "invalid receiver response"
    )
    scale = (power / BASE_POWER) * response
    estimate = np.sum(corners * weights[:, :, None], axis=1) * scale
    observed = samples[cached, 12:15]
    error = np.abs(observed - estimate)
    # Three binary32 lerps plus the power division and two multiplications.
    # Each lerp acts on nonnegative endpoints with a unit-range weight.
    bound = 12. * np.finfo(np.float32).eps * corners.max(axis=1) * scale
    assert (error <= bound).all(), "cache RGB disagrees with bilinear interpolation"
    return int(cached.sum()), float(error.max(initial=0.))


def check_taps(panel: str, view: np.ndarray, pixels: np.ndarray,
               words: np.ndarray, grid: np.ndarray) -> dict:
    """Validate build tags, current-frame cache eligibility, and warm RGB."""
    if not __debug__:
        raise RuntimeError("Assertions are required for the cache audit")
    window = PANELS[panel]
    width, height = window.size
    assert view.shape == (120, 16) and view.dtype == np.dtype("<f4")
    assert pixels.shape == (120, width * height, 16) and pixels.dtype == np.dtype("<f4")
    assert words.shape == (120, 128) and words.dtype == np.dtype("<u4")
    layout = int(words[0, 104])
    assert layout in LAYOUTS.values() and np.all(words[:, 104] == layout)
    columns = 32 if layout in (LAYOUTS["wide"], LAYOUTS["grazing"]) else SIDE
    assert grid.shape == (120, SITE_COUNT//columns, columns, 4) and grid.dtype == np.dtype("<f4")

    sites = _site_positions(window, columns)
    built = {}
    built_sites = 0
    warm_counts = []
    max_error = 0.
    min_pixel_margin = None
    for tick, (matrix, raw, header, field) in enumerate(zip(view, pixels, words, grid, strict=True), 1):
        try:
            generation, first, count, path = map(int, header[[GENERATION, FIRST, COUNT, PATH]])
            assert path in (REFERENCE, WARM, BUILDING, COMPOSITE_DISABLED), "invalid cache path"
            assert first + count <= SITE_COUNT, "site slice exceeds the lattice"
            flags = raw[:, 3].view("<u4")
            accepted = (flags & ACCEPTED) != 0
            cached = (flags & CACHED) != 0
            assert not np.any(cached & ~accepted), "cached pixel outside receiver set"
            assert not np.any(accepted & ((flags & SLOT_MASK) == 0)), "invalid receiver slot"
            if path != WARM:
                assert not cached.any(), "cached pixel outside warm path"
            if not count and path != WARM:
                continue

            tags, margin = _site_tags(window, matrix, raw, sites)
            min_pixel_margin = margin if min_pixel_margin is None else min(min_pixel_margin, margin)
            values = field.reshape(SITE_COUNT, 4)
            stored = values[:, 3].view("<u4")
            if count:
                assert path == BUILDING and generation > 0, "invalid build slice owner"
                updated = slice(first, first + count)
                assert np.array_equal(stored[updated], tags[updated]), "build site tag mismatch"
                unsupported = tags[updated] == NO_SURFACE
                assert not np.any(values[updated, :3][unsupported]), "unsupported build site has energy"
                provenance = built.setdefault(generation, np.zeros(SITE_COUNT, dtype="<u4"))
                provenance[updated] = tags[updated]
                built_sites += count

            if path == WARM:
                assert generation in built and built[generation].all(), "warm field has unverified build sites"
                assert np.array_equal(stored, built[generation]), "warm field tag differs from build provenance"
                power = float(header[POWER].view("<f4"))
                assert np.isfinite(power) and power >= 0., "invalid light power"
                cached_count, error = _check_warm_pixels(
                    window, raw[accepted], values, tags, power, width=columns,
                    guard=layout == LAYOUTS["guard"])
                warm_counts.append(cached_count)
                max_error = max(max_error, error)
        except AssertionError as error:
            raise AssertionError(f"{panel} frame {tick}: {error}") from error

    return {
        "built_sites": built_sites,
        "generations": len(built),
        "warm_frames": len(warm_counts),
        "warm_cached_pixels": sum(warm_counts),
        "warm_cached_pixel_range": [min(warm_counts), max(warm_counts)] if warm_counts else None,
        "max_cache_rgb_error": max_error,
        "min_site_texel_boundary_px": min_pixel_margin,
    }

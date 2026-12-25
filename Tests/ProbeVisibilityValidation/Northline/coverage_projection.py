"""CPU validation of Northline's three windowed G-buffer captures."""

from dataclasses import dataclass
from functools import lru_cache

import numpy as np


@dataclass(frozen=True)
class Panel:
    origin: tuple
    size: tuple
    center: tuple
    half_extent: tuple
    tangents: tuple
    normal: int
    witnesses: tuple


PANELS = {
    "wall": Panel(
        (400, 136), (160, 192), (-.77, 1.90, -4.8745), (.24, .28), (0, 1), 2,
        (("enamel", (-.76, 1.87, -4.8745)),),
    ),
    "floor": Panel(
        (352, 960), (320, 96), (-1.4, 0., -1.4), (.23, .26), (0, 2), 1,
        (("satin", (-1.4, 0., -1.4)),),
    ),
    "seam": Panel(
        (112, 1224), (240, 128), (-2.125, 0., .2), (.12, .20), (0, 2), 1,
        (("satin", (-2.055, 0., .2)), ("concrete", (-2.197, 0., .2)),
         ("joint", (-2.135, .003, .2))),
    ),
}

RESOLUTION = np.array([2560., 1440.])
SLOT_MASK = 0x3fffffff
ACCEPTED = 0x80000000
CACHED = 0x40000000
DEPTH_TOLERANCE = .004
WORLD_ERROR_LIMIT = .001
SCREEN_ERROR_LIMIT = .15
MATERIAL_BORDER = .00075


@lru_cache(maxsize=len(PANELS))
def _coordinates(panel):
    x0, y0 = panel.origin
    w, h = panel.size
    x, y = np.meshgrid(np.arange(x0, x0 + w), np.arange(y0, y0 + h))
    raster = np.column_stack((x.ravel(), y.ravel())) + .5
    ndc = (raster * 2. / RESOLUTION - 1.) * [1., -1.]
    return raster, ndc


def _project(points, matrix):
    clip = np.column_stack((points, np.ones(len(points)))) @ matrix
    assert np.isfinite(clip).all() and (clip[:, 3] > 0.).all(), "invalid projected window"
    projected = clip[:, :3] / clip[:, 3, None]
    assert ((projected[:, 2] > 0.) & (projected[:, 2] < 1.)).all(), "window straddles clip depth"
    screen = (projected[:, :2] * [1., -1.] + 1.) * RESOLUTION / 2.
    return screen, projected[:, 2]


def _validate_window(panel, matrix):
    corners = []
    for u in (-1., 1.):
        for v in (-1., 1.):
            for z in (-1., 1.):
                p = np.array(panel.center)
                p[list(panel.tangents)] += np.asarray(panel.half_extent) * (u, v)
                p[panel.normal] += z * DEPTH_TOLERANCE
                corners.append(p)
    projected, _ = _project(np.array(corners), matrix)
    origin = np.array(panel.origin)
    assert (projected.min(0) >= origin + .5).all(), "low window boundary clips panel"
    assert (projected.max(0) <= origin + panel.size - .5).all(), "high window boundary clips panel"


def _witness_slot(panel, matrix, name, point, accepted, slots, should_accept):
    w, h = panel.size
    projected, _ = _project(np.array([point]), matrix)
    x, y = np.floor(projected[0]).astype(int) - panel.origin
    assert 2 <= x < w - 2 and 2 <= y < h - 2, f"{name} witness clipped"
    footprint = (y + np.arange(-2, 3)[:, None]) * w + x + np.arange(-2, 3)
    actual = slots[footprint]
    assert (accepted[footprint] == should_accept).all(), f"{name} witness eligibility mismatch"
    assert actual.flat[0] and (actual == actual.flat[0]).all(), f"{name} witness crosses materials"
    return int(actual.flat[0])


def _witness_slots(panel, matrix, accepted, slots):
    result = {
        name: _witness_slot(panel, matrix, name, point, accepted, slots, True)
        for name, point in panel.witnesses
    }
    assert len(set(result.values())) == len(result), "distinct material witnesses share a slot"
    return result


def _wall_mount(panel, matrix, slots, accepted, flags, points, roles):
    # The two tips on the lamp mount are within 4 mm of the enamel. Their
    # identity was corroborated by CPU first hits on the pinned cooked scene.
    # Match the material to a 5x5 footprint on the projecting lamp base,
    # which is safely outside the receiver's depth band in all eight phases.
    unknown = slots[accepted] != roles["enamel"]
    count = int(unknown.sum())
    if count:
        lamp = _witness_slot(panel, matrix, "lamp mount",
                             (-.95169, 2.174817, -4.860637), accepted, slots, False)
        assert lamp != roles["enamel"], "lamp and wall share a slot"
        assert count <= 6 and (slots[accepted][unknown] == lamp).all(), "unexpected wall material"
        assert not np.any(flags[accepted][unknown] & CACHED), "wall lamp must fall back"
        x, y, z = points[unknown].T
        assert (np.minimum(abs(x + 1.004), abs(x + .8964)) <= .002).all(), "lamp tip x"
        assert ((y >= 2.157) & (y <= 2.174)).all(), "lamp tip y"
        offset = z - panel.center[2]
        assert ((offset >= .00235) & (offset <= .00365)).all(), "lamp tip z"
    return {"enamel": int(accepted.sum()) - count, "wall_lamp_mount": count}


def _check_roles(panel, roles, points, slots):
    material = {name: slots == slot for name, slot in roles.items()}
    assert np.logical_or.reduce(list(material.values())).all(), "unknown material inside panel"
    if panel is PANELS["seam"]:
        x, y = points[:, :2].T
        joint = material["joint"]
        concrete = material["concrete"]
        satin = material["satin"]
        assert (abs(y[joint] - .003) <= MATERIAL_BORDER).all(), "joint height mismatch"
        assert (abs(y[~joint]) <= MATERIAL_BORDER).all(), "deck height mismatch"
        assert (x[joint] >= -2.16 - MATERIAL_BORDER).all(), "joint extends into concrete"
        assert (x[joint] <= -2.11 + MATERIAL_BORDER).all(), "joint extends onto deck"
        assert (x[concrete] <= -2.16 + MATERIAL_BORDER).all(), "concrete extends onto deck"
        assert (x[satin] >= -2.16 - MATERIAL_BORDER).all(), "deck material extends into concrete"
    return {name: int(mask.sum()) for name, mask in material.items()}


def _check_frame(panel, view, pixels):
    # glm's columns are contiguous. Reshape the serialized floats and use
    # row-vector multiplication to evaluate the same matrix independently.
    matrix = np.asarray(view, dtype=np.float64).reshape(4, 4)
    assert np.isfinite(matrix).all(), "nonfinite view-projection matrix"
    _validate_window(panel, matrix)
    assert np.isfinite(pixels[:, :3]).all(), "nonfinite recorded positions"
    assert np.isfinite(pixels[:, 4:12]).all(), "nonfinite G-buffer"
    flags = pixels[:, 3].view("<u4")
    accepted = (flags & ACCEPTED) != 0
    slots = flags & SLOT_MASK

    center = np.asarray(panel.center, dtype=np.float32)
    extent = np.asarray(panel.half_extent, dtype=np.float32)
    gpu_delta = np.abs(pixels[:, :3] - center)
    depth = pixels[:, 7]
    valid_depth = (depth > 0.) & (depth < 1.)
    guide = (pixels[:, 11] >= .5) & (pixels[:, 4 + panel.normal] > .995)
    tangent_fit = (gpu_delta[:, panel.tangents] <= extent).all(axis=1)
    normal_fit = gpu_delta[:, panel.normal] <= DEPTH_TOLERANCE
    expected = guide & valid_depth & tangent_fit & normal_fit
    assert np.array_equal(accepted, expected), "GPU eligibility mismatch"
    assert accepted.any() and np.all(slots[accepted] != 0), "empty or invalid receiver set"
    assert np.all((pixels[accepted, 8:11] >= 0.) & (pixels[accepted, 8:11] <= 1.)), "bad diffuse response"
    lengths = np.linalg.norm(pixels[accepted, 4:7], axis=1)
    assert (np.abs(lengths - 1.) < 1.e-4).all(), "invalid receiver normal"

    # Validate the capture against actual raster coordinates and depth, not
    # just against the positions written by the eligibility shader.
    raster, ndc = _coordinates(panel)
    selected = (pixels[:, 11] >= .5) & valid_depth
    clip = np.column_stack((ndc[selected], depth[selected], np.ones(int(selected.sum()))))
    homogeneous = clip @ np.linalg.inv(matrix)
    assert np.isfinite(homogeneous).all() and np.all(homogeneous[:, 3] > 0.), "bad unprojection"
    world = homogeneous[:, :3] / homogeneous[:, 3, None]
    difference = np.abs(world - pixels[selected, :3])
    world_error = float(difference.max())
    assert world_error <= WORLD_ERROR_LIMIT, f"world/depth disagreement {world_error} m"
    screen, _ = _project(pixels[selected, :3], matrix)
    screen_error = float(np.abs(screen - raster[selected]).max())
    assert screen_error <= SCREEN_ERROR_LIMIT, f"position projects {screen_error} pixels away"

    # Repeat panel membership with independently reconstructed positions.
    # Float precision may perturb exact silhouettes. Count and limit these
    # samples rather than weakening the eligibility test away from an edge.
    independent_delta = np.abs(world - np.asarray(panel.center))
    distances = np.column_stack((
        np.asarray(panel.half_extent) - independent_delta[:, panel.tangents],
        DEPTH_TOLERANCE - independent_delta[:, panel.normal],
    ))
    covered = guide[selected] & (distances >= 0.).all(axis=1)
    disagreement = covered != accepted[selected]
    assert ((np.abs(distances[disagreement]) <= WORLD_ERROR_LIMIT).any(axis=1)).all(), (
        "unexpected eligibility away from the world-space boundary"
    )
    edge_samples = int(disagreement.sum())
    assert edge_samples <= max(32, int(accepted.sum()) // 100), "too many ambiguous boundary samples"

    roles = _witness_slots(panel, matrix, accepted, slots)
    accepted_world = world[accepted[selected]]
    if panel is PANELS["wall"]:
        role_counts = _wall_mount(panel, matrix, slots, accepted, flags, accepted_world, roles)
    else:
        role_counts = _check_roles(panel, roles, accepted_world, slots[accepted])
    return roles, role_counts, world_error, screen_error, edge_samples


def check_projection(panel: str, view: np.ndarray, pixels: np.ndarray) -> dict:
    """Check 120 matched frames and return render-slot-independent role counts."""
    if not __debug__:
        raise RuntimeError("Assertions are required for the optical audit")
    if panel not in PANELS:
        raise ValueError(f"Unknown panel {panel!r}")
    window = PANELS[panel]
    width, height = window.size
    assert view.shape == (120, 16) and view.dtype == np.dtype("<f4")
    assert pixels.shape == (120, width * height, 16) and pixels.dtype == np.dtype("<f4")
    phase_counts = {}
    counts = {name: [] for name, _ in window.witnesses}
    if panel == "wall":
        counts["wall_lamp_mount"] = []
    max_world = max_screen = 0.
    edge_samples = max_edges = changes = 0
    previous_roles = None
    for frame, (matrix, raw) in enumerate(zip(view, pixels, strict=True), 1):
        try:
            roles, frame_counts, world, screen, edges = _check_frame(window, matrix, raw)
        except AssertionError as error:
            raise AssertionError(f"{panel} frame {frame}: {error}") from error
        if previous_roles is not None and roles != previous_roles:
            changes += 1
        previous_roles = roles
        for name, total in frame_counts.items():
            counts[name].append(total)
        key = matrix.tobytes()
        phase_counts[key] = phase_counts.get(key, 0) + 1
        max_world = max(max_world, world)
        max_screen = max(max_screen, screen)
        edge_samples += edges
        max_edges = max(max_edges, edges)
    return {
        "role_counts": {name: [min(values), max(values)] for name, values in counts.items()},
        "frames": 120,
        "view_phase_counts": sorted(phase_counts.values()),
        "max_world_error_m": max_world,
        "max_screen_error_px": max_screen,
        "independent_edge_disagreements": edge_samples,
        "max_edge_disagreements_per_frame": max_edges,
        "slot_remap_changes": changes,
    }

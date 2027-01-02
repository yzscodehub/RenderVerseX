"""Verify the real Northline tool cart against jitter-matched ground captures."""

from functools import lru_cache
from hashlib import sha256

import numpy as np

from coverage_projection import ACCEPTED, PANELS, RESOLUTION, SLOT_MASK, _check_frame, _coordinates
from run import PACKAGE


TRAJECTORIES = {"floor": (-2.65, -2.20, -.55), "seam": (-3.05, -2.81, .60)}
MIN_BLOCKED = {"floor": 4500, "seam": 2000}
CART = PACKAGE / "cooked/workshop-tool-cart-cooked-v1"
MODEL = "8f531289068c45f35963a69b0d32e9799bf7cfca8ca5f66a2f1539bded1cda9e"
MESH = "0651c1ff34684e505f79bae9f8488c81acd464186daa45b4b6bc8627fdd13e23"
# Four 1/256-pixel raster units cover vertex snapping and FP32 projection.
RASTER_GUARD = 4. / 256.
# The static depth/position audit resolves this scene to within 1 mm. Allow a
# further 2 mm for interpolated cart depth, independently of the edge guard.
DEPTH_TOLERANCE = .003


@lru_cache(maxsize=1)
def cart_geometry():
    """Read the pinned one-node, single-material opaque cart and its real triangles."""
    model = (CART / "tool_cart_2k.rva").read_bytes()
    mesh = (CART / "tool_cart_2k.rvdeps/meshes.rva").read_bytes()
    assert sha256(model).hexdigest() == MODEL and sha256(mesh).hexdigest() == MESH, "cart asset changed"
    fields = dict(line.split("=", 1) for line in model.decode().splitlines() if "=" in line)
    lo = np.array([float(fields[f"boundsMin.{axis}"]) for axis in "xyz"])
    hi = np.array([float(fields[f"boundsMax.{axis}"]) for axis in "xyz"])
    contact = ((lo + hi) / 2.).astype("<f4")
    contact[1] = lo[1]
    index_marker = mesh.index(b"RVX_MESH_0_INDEX_DATA_BEGIN")
    position_marker = mesh.index(b"RVX_MESH_0_ATTRIBUTE_1_DATA_BEGIN name=position")
    index = np.frombuffer(mesh, "<u4", 88182, mesh.index(b"\n", index_marker) + 1)
    position = np.frombuffer(mesh, "<f4", 88182 * 3, mesh.index(b"\n", position_marker) + 1)
    return position.reshape(-1, 3)[index.reshape(-1, 3)], contact


def _anchor(panel, tick):
    a, b, z = TRAJECTORIES[panel]
    u = np.clip(min(tick - 24, 96 - tick) / 24., 0., 1.)
    return np.array([a + (b-a) * (u*u*(3.-2.*u)), 0., z], dtype="<f4")


def _raster_depth(triangles, matrix, window):
    """Closest cart depth that may cover, and that must cover, each texel."""
    width, height = window.size
    clip = np.concatenate((triangles, np.ones((*triangles.shape[:2], 1))), axis=2) @ matrix
    assert np.isfinite(clip).all() and (clip[:, :, 3] > 0.).all(), "invalid cart projection"
    reciprocal_w = 1. / clip[:, :, 3]
    xy = (clip[:, :, :2] * reciprocal_w[:, :, None] * [1., -1.] + 1.) * RESOLUTION / 2.
    xy -= np.asarray(window.origin) + .5
    lo = np.maximum(np.ceil(xy.min(1) - RASTER_GUARD).astype(np.intp), 0)
    hi = np.minimum(np.floor(xy.max(1) + RASTER_GUARD).astype(np.intp), [width-1, height-1])
    relevant = (lo <= hi).all(1)
    span = hi[relevant] - lo[relevant] + 1
    counts = span.prod(axis=1)
    ids = np.repeat(np.arange(len(counts)), counts)
    offsets = np.arange(len(ids)) - np.repeat(np.cumsum(counts) - counts, counts)
    x = offsets % span[ids, 0] + lo[relevant, 0][ids]
    y = offsets // span[ids, 0] + lo[relevant, 1][ids]
    texels = y*width + x

    tri = xy[relevant][ids]
    p = np.column_stack((x, y)) - tri[:, 0]
    a, b = tri[:, 1] - tri[:, 0], tri[:, 2] - tri[:, 0]
    area = a[:, 0]*b[:, 1] - a[:, 1]*b[:, 0]
    valid = np.abs(area) > 1.e-12
    m = np.divide(p[:, 0]*b[:, 1] - p[:, 1]*b[:, 0], area, out=np.zeros(len(area)), where=valid)
    n = np.divide(a[:, 0]*p[:, 1] - a[:, 1]*p[:, 0], area, out=np.zeros(len(area)), where=valid)
    weights = np.column_stack((1.-m-n, m, n))
    edge = np.stack((a-b, b, a), axis=1)
    edge_guard = RASTER_GUARD * np.linalg.norm(edge, axis=2)
    signed_area = weights * np.abs(area[:, None])
    inv = np.sum(weights * reciprocal_w[relevant][ids], axis=1)
    possible = valid & (signed_area >= -edge_guard).all(1) & (inv > 0.)
    certain = possible & (signed_area >= edge_guard).all(1)
    near = np.full(width*height, np.inf)
    far = near.copy()
    np.minimum.at(near, texels[possible], 1. / inv[possible])
    np.minimum.at(far, texels[certain], 1. / inv[certain])
    return near, far


def _frame_geometry(matrix, raw, ground, near, far):
    accepted = (raw[:, 3].view("<u4") & ACCEPTED) != 0
    base_mask = (ground[:, 3].view("<u4") & ACCEPTED) != 0
    assert not (accepted & ~base_mask).any(), "unexpected receivers beyond baseline"
    w = raw[:, :3] @ matrix[:3, 3] + matrix[3, 3]
    ground_w = ground[:, :3] @ matrix[:3, 3] + matrix[3, 3]
    can_block = base_mask & (near < ground_w - DEPTH_TOLERANCE)
    must_block = base_mask & (far < ground_w - DEPTH_TOLERANCE)
    blocked = base_mask & ~accepted
    assert not (blocked & ~can_block).any(), "receiver lost outside cart raster envelope"
    assert not (must_block & accepted).any(), "cart failed to obscure receiver"
    assert np.all((w[blocked] >= near[blocked] - DEPTH_TOLERANCE) &
                  (w[blocked] <= np.minimum(ground_w[blocked], far[blocked]) + DEPTH_TOLERANCE) &
                  (w[blocked] < ground_w[blocked] - DEPTH_TOLERANCE)), "wrong cart foreground depth"
    assert np.array_equal(raw[accepted, :3], ground[accepted, :3]), "ground position changed"
    assert np.array_equal(raw[accepted, 4:12], ground[accepted, 4:12]), "ground G-buffer changed"
    slots = raw[:, 3].view("<u4") & SLOT_MASK
    ground_slots = ground[:, 3].view("<u4") & SLOT_MASK
    assert np.array_equal(slots[accepted], ground_slots[accepted]), "ground material changed"
    if not blocked.any():
        return blocked, None, int((can_block & ~must_block).sum()), 0
    cart_slots = np.unique(slots[blocked])
    assert (len(cart_slots) == 1 and cart_slots[0] and
            not np.isin(cart_slots[0], ground_slots[base_mask])), "foreground material is not the cart"
    uncertain_depth = blocked & ((far - np.where(np.isfinite(near), near, 0.)) > DEPTH_TOLERANCE)
    return blocked, int(cart_slots[0]), int((can_block & ~must_block).sum()), int(uncertain_depth.sum())


def check_motion_geometry(panel: str, view: np.ndarray, pixels: np.ndarray) -> dict:
    """Verify 120 ticks of real cart occlusion, motion and restored ground."""
    if not __debug__:
        raise RuntimeError("Assertions are required for the geometry audit")
    assert panel in TRAJECTORIES
    spec = PANELS[panel]
    width, height = spec.size
    assert view.shape == (120, 16) and view.dtype == np.dtype("<f4")
    assert pixels.shape == (120, width*height, 16) and pixels.dtype == np.dtype("<f4")
    triangles, contact = cart_geometry()
    baseline = {}
    depth_by_pose = {}
    counts = []
    edge_samples = edge_depth_samples = 0
    cart_slot = None
    raster, _ = _coordinates(spec)
    for tick, (gl, raw) in enumerate(zip(view, pixels, strict=True), 1):
        try:
            key = gl.tobytes()
            if key not in baseline:
                assert tick <= 24, "unexpected camera projection after initial A plateau"
                _check_frame(spec, gl, raw)
                baseline[key] = raw
            ground = baseline[key]
            matrix = gl.astype(np.float64).reshape(4, 4)
            anchor = _anchor(panel, tick)
            pose = (key, anchor.tobytes())
            if pose not in depth_by_pose:
                stages = (triangles + (anchor-contact)).astype(np.float64)
                depth_by_pose[pose] = _raster_depth(stages, matrix, spec)
            near, far = depth_by_pose[pose]
            blocked, slot, uncertain, depth_uncertain = _frame_geometry(matrix, raw, ground, near, far)
            edge_samples += uncertain
            edge_depth_samples += depth_uncertain
            counts.append(int(blocked.sum()))
            if slot is not None:
                assert cart_slot is None or cart_slot == slot, "cart material identity changed"
                cart_slot = slot
                clip = np.column_stack((raw[blocked, :3], np.ones(blocked.sum()))) @ matrix
                screen = (clip[:, :2] / clip[:, 3, None] * [1., -1.] + 1.) * RESOLUTION / 2.
                assert np.all(np.abs(screen-raster[blocked]) <= .15), "cart depth from wrong screen texel"
                assert np.all(np.abs(clip[:, 2]/clip[:, 3] - raw[blocked, 7]) <= 2.e-6), "cart depth readback disagrees"
        except AssertionError as error:
            raise AssertionError(f"{panel} tick {tick}: {error}") from error
    phases = [m.tobytes() for m in view]
    for start in range(0, 120, 24):
        assert len(baseline) == 8 and all(phases[start:start+24].count(k) == 3 for k in baseline), (
            "unexpected jitter phase distribution"
        )
    assert not any(counts[:24] + counts[96:]), "open A ground was not restored"
    assert min(counts[48:72]) >= MIN_BLOCKED[panel], "blocked B area too small"
    assert any(0 < c < min(counts[48:72]) for c in counts[24:47]), "no partial entry before B"
    assert any(0 < c < min(counts[48:72]) for c in counts[72:95]), "no partial exit before A"
    return {
        "b_blocked_range": [min(counts[48:72]), max(counts[48:72])],
        "blocked_by_tick": counts,
        "cart_slot": cart_slot,
        "first_blocked_tick": counts.index(next(c for c in counts if c)) + 1,
        "last_blocked_tick": max(i for i, c in enumerate(counts, 1) if c),
        "subpixel_ambiguous_receiver_samples": edge_samples,
        "subpixel_ambiguous_depth_samples": edge_depth_samples,
        "jitter_phases": len(baseline),
    }

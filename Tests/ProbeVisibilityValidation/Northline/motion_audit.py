"""CPU, raster and TLAS agreement for the fixed-lamp moving Bay cart."""
from functools import lru_cache
import re

import numpy as np

from analyze import cart_records
from coverage_projection import PANELS
from coverage_taps import NO_SURFACE
from motion_geometry import _anchor, cart_geometry, check_motion_geometry
from optics import LAMP_POSITION, LAMP_RGB, LAMP_INNER, LAMP_OUTER, _lamp_axes


TICKS = np.arange(1, 121)
MOVING = ((TICKS > 24) & (TICKS <= 48)) | ((TICKS > 72) & (TICKS <= 96))
HOLDS = ((1, 24), (48, 72), (96, 120))
EYE = np.array([-2.4, 1.43, 4.32])
EYE_GROUND = {"floor": [-1.5412, 0., -1.1654], "seam": [-2.2258, 0., .1832]}
LAMP_GROUND = {"floor": EYE_GROUND["floor"], "seam": [-2.005, 0., .39]}


def validate_poses(panel, directory, meta):
    text = cart_records(directory/"stdout.log")
    carts = re.findall(r"G292Cart (\d+) (\d+) (\d+)", text)
    assert len(carts) == 1
    scene, root, entity = map(int, carts[0])
    assert root and entity and np.all(meta[:, 2] == scene)
    poses = [line.split()[1:] for line in text.splitlines() if line.startswith("G292Pose ")]
    assert len(poses) == 120
    ids = np.array([p[:6] for p in poses], dtype="<u8")
    xyz = np.array([p[6:] for p in poses], dtype=float)
    assert np.array_equal(ids[:, 0], meta[:, 0]) and np.array_equal(ids[:, 1], TICKS)
    assert (ids[:, 2] == entity).all() and np.isfinite(xyz).all()
    assert (ids[:, 4:] == ids[0, 4:]).all() and ids[0, 4] < 160
    instance, material = map(int, ids[0, 4:])
    assert material and (material & 0xffffffff) and (material >> 32)
    # The same absolute pose after an excursion has a new scene revision.
    for column in (ids[:, 3], meta[:, 11]):
        assert np.array_equal(column[1:] != column[:-1], MOVING[1:]), "stale object revision or geometry key"
        assert len(np.unique(column)) == 49
    assert (ids[1:, 3] >= ids[:-1, 3]).all()
    expected = np.stack([_anchor(panel, tick) for tick in TICKS])
    _, contact = cart_geometry()
    assert np.allclose(xyz[:, :3], expected, rtol=0, atol=2.e-6), "cart bounds mismatch"
    assert np.allclose(xyz[:, 3:], expected-contact, rtol=0, atol=2.e-6), "world transform mismatch"
    return entity, instance, material


def check_light(panel, meta, words):
    v = words.view("<f4")
    assert np.allclose(v[:, 20:28], [*LAMP_POSITION, 7., *LAMP_RGB, 300.], rtol=0, atol=1.e-6)
    assert np.allclose(v[:, 28:32], [*_lamp_axes()[0], LAMP_INNER], rtol=0, atol=1.e-6)
    assert np.allclose(v[:, 48:52], [*PANELS[panel].center, LAMP_OUTER], rtol=0, atol=1.e-6)
    assert np.isfinite(v[:, 53]).all() and (v[:, 53] > 0).all(), "invalid exposure"
    assert np.allclose(v[1:, 53], 1/(1.2*2**1.35), rtol=0, atol=1.e-5)
    assert (words[:, 14] == meta[:, 6]).all() and (words[:, 54] == words[:, 17]).all()


@lru_cache(maxsize=128)
def _cart_intersection(panel, step, lamp):
    """Closest double-precision ray/triangle intersection on the real moving mesh."""
    triangles, contact = cart_geometry()
    points = triangles.astype(float) + (_anchor(panel, 24+step) - contact)
    if lamp:
        start = np.array(LAMP_GROUND[panel]) + [0., .002, 0.]
        end = LAMP_POSITION
    else:
        start, end = EYE, np.array(EYE_GROUND[panel])
    # Parameter t is relative to the finite segment. Check both windings.
    direction = end - start
    a, b, c = points.transpose(1, 0, 2)
    e1, e2 = b-a, c-a
    h = np.cross(direction, e2)
    det = np.einsum("ij,ij->i", e1, h)
    inv = np.divide(1., det, out=np.zeros_like(det), where=abs(det)>1.e-13)
    s = start-a
    u = np.einsum("ij,ij->i", s, h)*inv
    q = np.cross(s, e1)
    v = np.einsum("j,ij->i", direction, q)*inv
    t = np.einsum("ij,ij->i", e2, q)*inv
    hit = (u >= 0) & (v >= 0) & (u+v <= 1) & (t > 0) & (t < 1)
    return start + direction*t[hit].min() if hit.any() else None


def check_witnesses(panel, words, instance, material):
    optical = words.view("<f4")
    assert np.all(words[:, 103] == 0x47323932)
    assert np.isfinite(optical[:, 64:67]).all(), "non-finite camera hit"
    assert np.isfinite(optical[:, 72:75]).all(), "non-finite shadow hit"
    assert np.allclose(optical[:, 100:103], EYE, rtol=0, atol=1.e-6)
    assert np.all(words[:, [67, 71, 79, 83]] == 1)
    assert np.allclose(optical[:, 80:83], LAMP_GROUND[panel], rtol=0, atol=2.e-6)
    assert np.allclose(optical[:, 84:88], [0., 1., 0., .002], rtol=0, atol=1.e-6)
    assert ((optical[:, 88:91] > 0) & (optical[:, 88:91] <= 1)).all()
    assert (optical[:, 88:91] == optical[0, 88:91]).all()
    assert np.all(words[:, 91] == words[0, 91]) and words[0, 91] != material >> 32
    cart = np.array([instance, material & 0xffffffff, material >> 32], dtype="<u4")
    assert words[0, 68] != instance and words[0, 70] != cart[2]

    # At the ground, evaluate the actual finite cone and range independently
    # of the GPU visibility bit. A dark sample is informative only inside the cone.
    # Use the independently verified FP32 lamp constants for the penumbra:
    # subtracting the outer cutoff amplifies small input quantization errors.
    lamp = optical[:, 20:32].astype(float)
    to_light = lamp[:, :3] - optical[:, 80:83]
    distance = np.linalg.norm(to_light, axis=1)
    direction = to_light / distance[:, None]
    outer = optical[:, 51].astype(float)
    cosine = -np.sum(direction * lamp[:, 8:11], axis=1)
    cone = np.clip((cosine - outer)/(lamp[:, 11]-outer), 0., 1.)
    factor = 300.*direction[:, 1]*cone*(1.-(distance/7.)**2)**2/(distance**2*np.pi)
    expected = factor[:, None]*LAMP_RGB*optical[:, 88:91]
    assert (distance < 7).all() and (expected > 0).all()
    blocked_eye, blocked_lamp = [], []
    worst = 0.
    for i, tick in enumerate(TICKS):
        step = int(np.clip(min(tick-24,96-tick),0,24))
        eye = _cart_intersection(panel, step, False)
        light = _cart_intersection(panel, step, True)
        if eye is not None:
            blocked_eye.append(int(tick))
        assert np.array_equal(words[i, 68:71], cart if eye is not None else words[0, 68:71]), "wrong eye hit"
        target = EYE_GROUND[panel] if eye is None else eye
        worst = max(worst, float(np.linalg.norm(optical[i, 64:67]-target)))
        if light is not None:
            blocked_lamp.append(int(tick))
            assert words[i, 75] == 1 and np.array_equal(words[i, 76:79], cart), "wrong shadow caster"
            assert np.array_equal(words[i, 96:100], [1, 1, 0, 0])
            assert not optical[i, 92:95].any(), "blocked lamp leaked"
            worst = max(worst, float(np.linalg.norm(optical[i, 72:75]-light)))
        else:
            assert not words[i, 72:79].any(), "stale shadow blocker"
            assert np.array_equal(words[i, 96:100], [1, 0, 0, 1])
            np.testing.assert_allclose(optical[i, 92:95], expected[i], rtol=1.e-5, atol=1.e-8)
    assert worst < .002, f"TLAS witness position differs by {worst} m"
    assert set(range(48, 73)) <= set(blocked_eye)
    assert bool(blocked_lamp) == (panel == "floor")
    return dict(blockedEye=blocked_eye, blockedLamp=blocked_lamp, maxHitErrorM=worst,
                openRGB=optical[0, 92:95].tolist(), minExpectedOpen=float(expected.min()))

def check_restoration(meta, words, variant, first_ready):
    assert (words[:, 122] == 0x47325231).all()
    assert (words[:, 125] == words[0, 125]).all() and words[0, 125] > 0
    retained = words[:, 126].astype("<u8") + (words[:, 127].astype("<u8") << 32)
    assert (retained == meta[0, 7]).all(), "different saved GPU buffer"
    assert np.array_equal(words[:, 124], (TICKS >= first_ready).astype("<u4")), "unconfirmed saved field"
    # 1 candidate, 2 common key match, 4 exact input match,
    # 8 actually restored, 16 one-ulp rejection in the negative arm.
    attempts = np.zeros(120, dtype="<u4")
    attempts[48] = 3
    attempts[96] = 15 if variant == "restore" else 23
    assert np.array_equal(words[:, 123] & 255, attempts), "unexpected return decision"
    durations = words[:, 123] >> 8
    assert (durations < 0xffffff).all() and not durations[~np.isin(TICKS, [1, 49, 97])].any()
    if variant == "restore":
        assert (meta[96:, 7] == meta[0, 7]).all(), "restoration changed field identity"
        assert (words[96:, 18] == 1).all() and not words[96:, 17].any(), "late recovery"
    else:
        assert (meta[96:, 7] != meta[0, 7]).all() and (words[96:104, 17] == 32).all(), "negative control reused A"


def check_generations(meta, words, grid, variant):
    raw = grid.reshape(120, 256, 4).view("<u4")
    if variant == "reference":
        assert not meta[:, 6:8].any() and not words[:, 16:19].any() and not raw.any()
        return []
    assert variant in ("cache", "settled", "restore", "reject")
    if variant == "cache":
        expected = 1 + np.cumsum(MOVING)
    else:
        final = 1 if variant == "restore" else 3
        expected = np.where(MOVING, 0, np.where(TICKS <= 24, 1, np.where(TICKS <= 72, 2, final)))
        assert not meta[MOVING, 7].any() and not words[MOVING, 16:18].any()
        assert not raw[MOVING].any()
    assert np.array_equal(expected, meta[:, 6]), "unexpected cart field generation"
    assert (words[MOVING, 18] == 2).all() and not words[MOVING, 57].any(), "stale cache during motion"

    starts, ids = [], set()
    for generation in sorted(set(expected.tolist()) - {0}):
        idx = np.flatnonzero(expected == generation)
        handles = set(meta[idx, 7].tolist())
        assert len(handles) == 1 and 0 not in handles and ids.isdisjoint(handles)
        ids.update(handles)
        steps = min(8, len(idx))
        jobs = words[idx, 16:19]
        assert np.array_equal(jobs[:steps, 0], np.arange(steps)*32)
        assert (jobs[:steps, 1:] == [32, 2]).all()
        assembled = np.zeros((256, 4), dtype="<u4")
        for i, frame in enumerate(idx[:steps]):
            section = slice(32*i, 32*(i+1))
            patch = raw[frame, section]
            assert not raw[frame, :32*i].any() and not raw[frame, 32*(i+1):].any()
            assert (patch[:, 3] != 0).all()
            supported = patch[:, 3] != NO_SURFACE
            assert int(supported.sum()) == int(words[frame, 63])
            assert not patch[~supported, :3].any()
            values = patch[supported, :3].view("<f4")
            assert np.isfinite(values).all() and (values >= 0).all()
            assembled[section] = patch
        if steps < 8:
            assert len(idx) == 1 and MOVING[idx[0]], "incomplete stationary generation"
            continue
        assert (jobs[8:, :2] == [256, 0]).all()
        warmed = np.flatnonzero(jobs[:, 2] == 1)
        assert warmed.size and 8 <= warmed[0] <= 11
        first = int(warmed[0])
        assert (jobs[:first, 2] == 2).all() and (jobs[first:, 2] == 1).all()
        assert not raw[idx[8:first]].any()
        assert (raw[idx[first:]] == assembled).all(), "stale or unfinished field after cart stopped"
        starts.append(int(idx[first]+1))
    if variant in ("restore", "reject"):
        check_restoration(meta, words, variant, starts[0])
    if variant == "restore":
        starts.append(97)
    assert len(starts) == 3
    return starts


def check_motion(panel, directory, variant, meta, view, words, grid, pixels):
    check_light(panel, meta, words)
    entity, instance, material = validate_poses(panel, directory, meta)
    visibility = check_motion_geometry(panel, view, pixels)
    assert visibility["cart_slot"] == (material >> 32), "cart GBuffer slot differs from TLAS"
    probes = check_witnesses(panel, words, instance, material)
    ready = check_generations(meta, words, grid, variant)
    return dict(ready=ready, cartId=entity, cartInstance=instance, cartMaterial=material,
                visibility=visibility, witnesses=probes)

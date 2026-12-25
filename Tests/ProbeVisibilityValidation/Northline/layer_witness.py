"""CPU audit of the finite, authored Northline optical witness rays."""

from dataclasses import dataclass

import numpy as np


MISS, OPAQUE, COAT, BLEND, THIN = range(5)
ARRIVED, BLOCKED, UNSUPPORTED = range(3)
EMPTY = np.array([0xffffffff, 0, 0, 0], dtype="<u4")
T_MIN = np.float32(.001)
DISTANCE_TOLERANCE_M = 25.e-6
WEIGHT_TOLERANCE = 3.e-6
ALPHA_TEST, TRANSPARENT, DOUBLE_SIDED = 1, 2, 4
BASE_COLOR_TEXTURE, METALLIC_ROUGHNESS_TEXTURE = 8, 16


@dataclass(frozen=True)
class Material:
    kind: int
    texture_flags: int
    metallic: float
    roughness: float
    color: tuple
    coat: float
    instances: int


# Fingerprints from the cooked .rvmat parameter blocks. Repeated signatures
# are expected only where several BLAS geometries share that same material.
MATERIALS = {
    "lamp_glass": Material(THIN, 0x7, 0., 1., (1., 1., 1., 1.), 0., 1),
    "lamp_housing": Material(OPAQUE, 0x17, 0., 1., (1., 1., 1., 1.), 0., 1),
    "porsche_thin": Material(THIN, 0x2, 1., .181886628, (0., 0., 0., .25), 0., 1),
    "porsche_blend": Material(BLEND, 0x7, 1., .175813615, (1., 1., 1., 1.), 1., 10),
    "reception_glass": Material(BLEND, 0., 0., .26, (.5, .66, .7, .16), 0., 1),
    "porsche_coat": Material(COAT, 0x1c0c, 1., .424807012, (.095871538, .088857561, .086208008, 1.),
                            .868136704, 2),
}


@dataclass(frozen=True)
class Contact:
    material: str
    primitive: int
    distance: float
    front: bool


# Primitive IDs are relative to each BLAS submesh: these cooked meshes all
# have a single submesh, indexOffset == baseVertex == 0. Distances and
# windings were measured by intersecting the full, stationary baked scene.
LAMP_IN = Contact("lamp_glass", 562, .120000000, True)
LAMP_CASE = Contact("lamp_housing", 342, .294916758, True)
LAMP_ANGLE = Contact("lamp_glass", 545, .120000000, True)
LAMP_EXIT = Contact("lamp_glass", 533, .271298765, False)
CAR_IN = Contact("porsche_thin", 42, .022000001, False)
CAR_BLEND = Contact("porsche_blend", 53, .024197606, False)
OFFICE = Contact("reception_glass", 7, .350000000, True)
CAR_COAT = Contact("porsche_coat", 164, .350000000, False)

ORIGINS = (
    (-.739199255, 2.281000525, -4.948347844),
    (-.780729604, 2.216449998, -4.907498262),
    (-.497391583, .428469924, 1.611517314),
    (8.35, 1.237999956, 2.441666643),
    (.374640694, .291424284, .772538064),
)
DIRECTIONS = (
    (-.996917391, 0., -.078458371),
    (-.842902932, .537921058, .012473270),
    (-.054496121, .997568842, -.043434762),
    (-1., 0., 0.),
    (.097526779, .983497510, .152384956),
)
CASES = (
    ("lamp front short", 0, .115, None, None),
    ("lamp front one", 0, .125, LAMP_IN, None),
    ("lamp front housing", 0, .298, LAMP_IN, LAMP_CASE),
    ("lamp oblique short", 1, .115, None, None),
    ("lamp oblique one", 1, .125, LAMP_ANGLE, None),
    ("lamp oblique exit", 1, .276, LAMP_ANGLE, LAMP_EXIT),
    ("Porsche short", 2, .019, None, None),
    ("Porsche one", 2, .0231, CAR_IN, None),
    ("Porsche blend behind", 2, .028, CAR_IN, CAR_BLEND),
    ("reception short", 3, .345, None, None),
    ("reception blend", 3, .36, OFFICE, None),
    ("Porsche coated body", 4, .36, CAR_COAT, None),
)


def _matches(values, expected, tolerance=2.e-6):
    return np.isclose(values, expected, atol=tolerance, rtol=0.)


def _material_instances(metadata, profile):
    factors = metadata.view("<f4")
    blend_flags = metadata[..., 12] & (ALPHA_TEST | TRANSPARENT | DOUBLE_SIDED)
    blended = profile.kind in (BLEND, THIN)
    assert profile.instances > 0
    return (
        (metadata[..., 68] == profile.texture_flags) &
        (metadata[..., 69] == 1) &
        (metadata[..., 70] == (3 if profile.kind == THIN else 0)) &
        (metadata[..., 15] == 0) &
        (blend_flags == (DOUBLE_SIDED | (TRANSPARENT if blended else 0))) &
        _matches(factors[..., 8], profile.metallic) &
        _matches(factors[..., 9], profile.roughness) &
        _matches(factors[..., 56], profile.coat) &
        (factors[..., 59] == (1. if profile.kind == THIN else 0.)) &
        (factors[..., 61] == 0.) &
        _matches(factors[..., :4], profile.color).all(axis=-1)
    )


def _contact(payload, ids, metadata, lower, upper, expected, label, candidate, binding):
    if expected is None:
        assert np.array_equal(payload, np.broadcast_to(EMPTY, payload.shape)), f"{label}: expected miss"
        assert not ids.any(), f"{label}: material ID on miss"
        return None, 0.
    raw = payload[:, 0]
    instance = raw & 255
    assert (instance < metadata.shape[1]).all(), f"{label}: instance out of bounds"
    assert (candidate[np.arange(120), instance]).all(), f"{label}: wrong cooked material profile"
    assert np.all(raw >> 9 == expected.primitive), f"{label}: wrong PrimitiveIndex"
    assert np.all(((raw >> 8) & 1) == expected.front), f"{label}: wrong front face"
    profile = MATERIALS[expected.material]
    assert np.all(payload[:, 3] == profile.kind), f"{label}: wrong hit class"
    row = metadata[np.arange(120), instance]
    assert np.array_equal(ids, row[:, 13:15]) and (ids != 0).all(), f"{label}: wrong full material ID"
    assert np.all(raw == raw[0]) and np.all(ids == ids[0]), f"{label}: geometry identity changed"
    # The same material can cover multiple BLAS rows, but each cooked
    # contact must keep its chosen instance as it recurs across the lanes.
    key = (expected.material, expected.primitive)
    actual = (int(instance[0]), int(ids[0, 0]), int(ids[0, 1]))
    assert binding.setdefault(key, actual) == actual, f"{label}: inconsistent identity across rays"
    values = payload.view("<f4")
    distance, roughness = values[:, 1], values[:, 2]
    assert np.all((distance >= lower) & (distance <= upper)), f"{label}: hit outside finite segment"
    error = np.abs(distance.astype(np.float64) - expected.distance)
    assert np.all(error <= DISTANCE_TOLERANCE_M), f"{label}: wrong geometric distance"
    if profile.kind == COAT:
        assert np.all(roughness == 0.), f"{label}: unsupported coat evaluated"
    else:
        factor = row[:, 9].view("<f4")
        sampled = (row[:, 12] & METALLIC_ROUGHNESS_TEXTURE) != 0
        assert np.all((roughness >= 0.) & (roughness <= factor + 2.e-6)), f"{label}: invalid roughness"
        assert _matches(roughness[~sampled], factor[~sampled]).all(), f"{label}: unsampled roughness differs"
    return row, float(error.max())


def _fresnel_transport(normal, direction, roughness, metadata):
    """Recompute GIResolve's admitted thin-layer throughput in float64."""
    state = metadata.view("<f4").astype(np.float64)
    flags = metadata[:, 12]
    metallic = np.clip(state[:, 8], 0., 1.)[:, None]
    # For the textured lamp glass, the zero authored metallic factor
    # cancels the sampled MR texture's B and makes its albedo irrelevant.
    # The Porsche has only a normal map, already reflected in the hit normal.
    uses_texture = (flags & (BASE_COLOR_TEXTURE | METALLIC_ROUGHNESS_TEXTURE)) != 0
    assert not np.any(uses_texture & (metallic[:, 0] != 0.)), "unread optical texture coefficient"
    assert (state[:, 61:63] == 0.).all(), "unexpected volumetric attenuation"
    ior = np.maximum(state[:, 60:61], 1.)
    specular = np.clip(state[:, 55:56], 0., 1.)
    dielectric = np.minimum(((ior-1.)/(ior+1.))**2 * np.maximum(state[:, 52:55], 0.), 1.) * specular
    f0 = dielectric * (1.-metallic) + state[:, :3] * metallic
    f90 = specular * (1.-metallic) + metallic
    cosine = np.clip(np.sum(normal * -direction, axis=1), .001, 1.)[:, None]
    schlick = (1.-cosine)**5
    roughness = np.clip(roughness, .04, 1.)[:, None]
    fresnel = f0 + (np.maximum((1.-roughness)*f90, f0)-f0) * schlick
    coat = np.clip(state[:, 56:57], 0., 1.) * (.04 + .96*schlick)
    return state[:, 59:60] * (1.-fresnel) * (1.-coat)


def check_witnesses(witness: np.ndarray, metadata: np.ndarray, policy: str) -> dict:
    """Validate all pinned optical witnesses, including absent continuation."""
    if not __debug__:
        raise RuntimeError("Witness validation requires assertions")
    if policy not in ("stop", "single", "opacity"):
        raise ValueError(f"Unknown layer policy {policy!r}")
    assert witness.shape == (120, 12, 32) and witness.dtype == np.dtype("<u4")
    assert metadata.shape == (120, 160, 72) and metadata.dtype == np.dtype("<u4")
    candidates = {name: _material_instances(metadata, mat) for name, mat in MATERIALS.items()}
    for name, mask in candidates.items():
        assert np.all(mask.sum(axis=1) == MATERIALS[name].instances), f"{name}: cooked instance count"

    optical = witness.view("<f4")
    binding, results = {}, []
    farthest_error = largest_rgb_error = 0.
    for lane, (name, group, limit, first, following) in enumerate(CASES):
        raw, values = witness[:, lane], optical[:, lane]
        assert _matches(values[:, 24:27], ORIGINS[group], 1.e-6).all(), f"{name}: ray origin"
        direction = np.array(DIRECTIONS[group])
        direction /= np.linalg.norm(direction)
        assert _matches(values[:, 28:31], direction, 1.e-6).all(), f"{name}: ray direction"
        assert np.all(values[:, 31] == T_MIN), f"{name}: ray TMin"
        assert np.all(values[:, 27] == np.float32(limit)), f"{name}: ray endpoint"
        assert not np.any(raw[:, 15]), f"{name}: reserved witness lane"
        first_candidate = candidates[first.material] if first is not None else None
        row, error = _contact(raw[:, :4], raw[:, 20:22], metadata, T_MIN, values[:, 27],
                              first, f"{name} first", first_candidate, binding)
        farthest_error = max(farthest_error, error)
        kind = MATERIALS[first.material].kind if first is not None else MISS
        second = following if policy == "single" and kind == THIN else None
        second_candidate = candidates[second.material] if second is not None else None
        _, error = _contact(raw[:, 4:8], raw[:, 22:24], metadata,
                            np.nextafter(values[:, 1], np.float32(np.inf)), values[:, 27],
                            second, f"{name} second", second_candidate, binding)
        farthest_error = max(farthest_error, error)

        normal = values[:, 8:11].astype(np.float64)
        ray = values[:, 28:31].astype(np.float64)
        transport = values[:, 12:15]
        if kind in (MISS, COAT):
            assert not np.any(normal), f"{name}: spurious hit normal"
        else:
            assert _matches(np.linalg.norm(normal, axis=1), 1., 2.e-5).all(), f"{name}: invalid hit normal"
            assert np.all(np.sum(normal*ray, axis=1) <= 1.e-6), f"{name}: normal faces away from the ray"
        expected_flags = 0 if row is None else row[:, 68]
        assert np.all(raw[:, 11] == expected_flags), f"{name}: wrong source texture flags"
        if kind == THIN:
            expected = _fresnel_transport(normal, ray, values[:, 2], row)
            err = np.abs(transport - expected)
            assert np.all((transport >= 0.) & (transport <= 1.)), f"{name}: out-of-bounds thin attenuation"
            assert np.all(err <= WEIGHT_TOLERANCE), f"{name}: thin Fresnel transport mismatch"
            largest_rgb_error = max(largest_rgb_error, float(err.max()))
        elif policy == "opacity" and kind == BLEND:
            # The pinned, untextured reception pane is a coverage control.
            assert not row[:, 68].any(), "expected an untextured blend witness"
            fraction = 1.-row.view("<f4")[:, 3]
            assert (transport == fraction[:, None]).all(), "wrong uncovered fraction"
        else:
            assert not np.any(transport), f"{name}: transport on unsupported material or miss"

        state = BLOCKED if kind == COAT else UNSUPPORTED
        if kind == MISS or (policy == "single" and kind == THIN and following is None):
            state = ARRIVED
        elif policy == "opacity" and kind == BLEND:
            state = ARRIVED
        elif policy == "single" and second is not None and MATERIALS[second.material].kind == OPAQUE:
            state = BLOCKED
        assert np.all(raw[:, 19] == state), f"{name}: wrong terminal status"
        rgb = values[:, 16:19]
        if state == ARRIVED and kind == BLEND:
            assert np.array_equal(rgb, transport), "wrong visibility behind the reception pane"
        elif state == ARRIVED and kind == THIN:
            err = np.abs(rgb - expected)
            assert np.array_equal(rgb, transport), f"{name}: transport not applied exactly once"
            assert np.all(err <= WEIGHT_TOLERANCE), f"{name}: terminal Fresnel weight mismatch"
            largest_rgb_error = max(largest_rgb_error, float(err.max()))
        else:
            assert np.all(rgb == (1. if state == ARRIVED else 0.)), f"{name}: wrong terminal weight"
        results.append(state)

    return {
        "witnesses": len(CASES),
        "frames": 120,
        "arrived": results.count(ARRIVED),
        "blocked": results.count(BLOCKED),
        "unsupported": results.count(UNSUPPORTED),
        "max_distance_error_m": farthest_error,
        "max_fresnel_error": largest_rgb_error,
    }

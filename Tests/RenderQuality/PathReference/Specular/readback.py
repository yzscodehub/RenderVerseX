"""Validate a paired ray/compute StageProof capture, never the timing variant.

The counters cover the full image. read() exposes the sparse [2::4, 2::4]
grid only. raw.w contains the signed current first hit, hit the strongest
compatible previous tap, spatial.w sigma, prior/history.w effective ages.
The stored prior is already rescaled. Previous depth, original tap colors,
normals and camera transforms are not in this record, so exact reprojection
and exposure rescaling require separate capture identity checks.
"""
import importlib.util
from pathlib import Path
import struct

import numpy as np


_spec = importlib.util.spec_from_file_location("coat_ray", Path(__file__).with_name("ray.py"))
ray = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(ray)
HEIGHT, WIDTH = 1440, 2560
HEADER = struct.Struct("<3Q64I")
REASONS = ("cold", "outside", "receiver", "hit", "change", "reuse", "noRay")
SKY = 65504.
RECORD = np.dtype(
    [(k, "<f4") for k in ("depth", "tag", "weight", "route")] +
    [("guide", "<f2", (4,)), ("material", "<u4"), ("previousMaterial", "<u4")] +
    [(k, "<f2", (4,)) for k in ("baseline", "scene", "raw", "spatial", "prior", "history", "output")] +
    [(k, "<f2") for k in ("hit", "coverage", "packedBeta", "localWeight")] +
    [("prevPixel", "<f4", (2,)), ("reason", "<u4"), ("beta", "<f4")])


def _check(ok, reason):
    if not ok:
        raise ValueError(reason)


def _decode(folder):
    path = Path(folder)
    raw = (path / "retrace.bin" if path.is_dir() else path).read_bytes()
    shape = HEIGHT // 4, WIDTH // 4
    _check(len(raw) == HEADER.size + shape[0]*shape[1]*RECORD.itemsize, "Wrong coat record size")
    records = np.frombuffer(raw, dtype=RECORD, offset=HEADER.size).reshape(shape)
    p = {key: records[key] for key in RECORD.names}
    _check(all(np.isfinite(x).all() for x in p.values()), "Nonfinite coat observation")
    p["eligible"] = (p["guide"][..., 3] == 2) & (p["tag"] >= -1) & (p["tag"] < 0)
    p["active"] = p["eligible"] & (p["weight"] > 0)
    p["previousHit"] = p["hit"]
    return HEADER.unpack_from(raw), p


def read(folder):
    """Return named arrays, keeping all four channels of each RT observation."""
    return _decode(folder)[1]


def _counters(header, log, frame, mode, budget, adaptive):
    _check(type(mode) is int and mode in range(4) and type(budget) is int and
           budget in (1, 2, 4, 8, 16) and type(adaptive) is bool and (not adaptive or mode == 3),
           "Invalid expected coat policy")
    seq, request, completion, *w = header
    markers = [line for line in log.splitlines() if "RVX_RETRACE" in line]
    _check(markers == ["RVX_RETRACE " + " ".join(map(str, header))] and
           type(frame) is int and seq == frame > 0 and 0 < request < 2**64-1 and 0 < completion < 2**64-1,
           "Unbound frame, request or completion")
    _check(w[16] == ray.MAGIC and w[36] == 0x53504631 and w[37] == mode and
           w[38] in (0, 1) and (not w[38] or mode & 2) and w[39] == (frame & 0xffffffff) and
           w[40] > 0 and w[41] == budget and w[42] == (mode | budget << 8 | int(adaptive) << 16),
           "Wrong shader identity, recording or policy")
    exposure, = struct.unpack("<f", struct.pack("<I", w[43]))
    _check(float(np.float32(4.8506380e-11)) <= exposure <= 3495253.5, "Invalid producer exposure")
    _check(not (w[1] or w[3] or any(w[4:8]) or w[11] or w[25] or any(w[44:])),
           "Invalid GPU diagnostic or reserved counter")
    result = dict(zip(ray.COUNTERS, w[:24], strict=True))
    result.update(zip(REASONS, w[29:36], strict=True))
    result.update(frame=frame, request=request, completion=completion, mode=mode, budget=budget,
                  adaptive=adaptive, offered=bool(w[38]), sequence=w[39], materials=w[40], policy=w[42],
                  exposure=exposure, records=w[26], active=w[27], clamped=w[28])
    pixels, active = HEIGHT * WIDTH, w[27]
    _check(w[0] == w[24] == pixels and w[26] == pixels//16 and 0 < active == w[15] == w[13]+w[14] and
           active + w[12] == w[2] <= pixels and w[28] <= active and sum(w[29:36]) == active,
           "Inconsistent full-frame coverage")
    _check((w[29] == 0 and w[35] == w[23]) if w[38] else w[29] == active,
           "Inconsistent cold or rejected-ray classification")
    proposals, rejected, opaque, thin, sky, sky_only, exhausted = w[17:24]
    accepted = proposals - rejected
    _check(accepted == opaque + thin + sky and 0 < accepted <= w[8] <= accepted*32 and
           thin <= w[10] <= w[9] <= w[8] and opaque <= w[9]-w[10] and
           sky <= w[8]-w[9] <= accepted and sky_only <= sky and
           sky_only + exhausted <= active and active-exhausted <= accepted and
           active-exhausted-sky_only <= opaque + thin, "Inconsistent ray or first-hit counters")
    half = budget//2 if adaptive and budget > 1 else 0
    saved = active*budget - proposals
    _check((0 <= saved <= active*half and saved % half == 0) if half else saved == 0,
           "Inconsistent proposal budget")
    result["reduced"] = saved//half if half else 0
    _check(exhausted*budget - min(exhausted, result["reduced"])*half <= rejected,
           "Insufficient rejected proposals")
    return result


def _routes(p, stats):
    route, weight = p["route"], p["weight"]
    selected, active = p["eligible"], p["active"]
    _check(((route >= 0) & (route <= 1)).all(), "Out-of-range route")
    code = np.rint(route*255).astype(np.int32)
    legacy = np.isin(code, [0, 17, 32, 85, 170, 255])
    encoded = (code >= 33) & ~legacy
    _check((legacy | encoded).all() and np.max(np.abs(route - code/255.)) < 2e-7 and
           np.array_equal(encoded, selected), "Unrecognized or misrouted coat")
    expected = np.where(encoded, (code - 33 - (code > 85) - (code > 170))/219., 0.)
    _check(((weight >= 0) & (weight <= 1)).all() and np.max(np.abs(weight-expected)) < 2e-7 and
           np.array_equal(weight == 0, expected == 0) and np.array_equal(weight == 1, expected == 1),
           "Incorrect fallback weight")
    z = p["depth"]
    _check(((z >= 0) & (z <= 1)).all() and (z[selected] < 1).all() and
           (p["material"][active] < stats["materials"]).all(), "Invalid receiver depth or material")
    hit = p["raw"][..., 3]
    _check(np.array_equal(active, hit != 0) and not p["raw"][..., :3][hit == -SKY].any(),
           "Missing raw hit or nonzero all-rejected estimator")
    proposals = p["baseline"][...,3]
    maximum = stats["budget"]
    reduced = active & (proposals == maximum//2) & (stats["adaptive"] and maximum>1)
    if stats["adaptive"]:
        _check(not proposals[~active].any() and np.all(reduced | ~active | (proposals==maximum)) and
               np.all(p["guide"][...,2][reduced]>=.30), "Bad observed adaptive budget")
    else:
        _check(not proposals.any(), "Unexpected proposal metadata in fixed budget")
    counts = dict(eligible=int(selected.sum()), active=int(active.sum()), zero=int((selected & ~active).sum()),
                  one=int((weight == 1).sum()), partial=int((active & (weight < 1)).sum()),
                  skyOnly=int((hit == SKY).sum()), allRejected=int((hit == -SKY).sum()),
                  thin=int(((hit < 0) & (hit != -SKY)).sum()), opaque=int(((hit > 0) & (hit != SKY)).sum()),
                  reduced=int(reduced.sum()), route32=int((code == 32).sum()))
    _check(0 < counts["active"] < active.size and
           all(counts[k] <= stats[k] for k in counts if k != "route32") and
           active.size-counts["eligible"] <= stats["examined"]-stats["eligible"] and
           counts["active"]-counts["reduced"] <= stats["active"]-stats["reduced"],
           "Sampled route classes exceed full-frame counts")
    return counts


def half_spacing(x):
    """Spacing in the active binade including zero and binary16 subnormals."""
    magnitude = np.maximum(np.abs(x),2.**-14)
    return np.ldexp(1.,np.frexp(magnitude)[1].astype(np.int32)-11)


_ulp = half_spacing


def _history(p, stats, counts):
    reason, active, beta = p["reason"], p["active"], p["beta"].astype(np.float64)
    _check((reason <= 7).all() and np.array_equal(reason != 0, active), "Invalid rejection category")
    for i, label in enumerate(REASONS, 1):
        counts[label] = int((reason == i).sum())
        _check(counts[label] <= stats[label], "Sampled rejection count exceeds GPU count")
    current = p["raw"][..., 3].astype(np.float64)
    prev = p["hit"].astype(np.float64)
    prior, age = p["prior"], p["prior"][..., 3].astype(np.float64)
    coverage = p["coverage"].astype(np.float64)
    reuse = reason == 6
    tested = (reason == 5) | reuse
    projected = (reason >= 3) & (reason <= 6)
    _check(np.array_equal(reason == 7, (current == -SKY) & stats["offered"]) and
           np.array_equal(reason == 1, active & (not stats["offered"])), "Unexpected history availability")
    coord = p["prevPixel"]
    _check(not coord[~projected].any() and (coord[projected] >= 0).all() and
           (coord[projected] < [WIDTH-1, HEIGHT-1]).all(), "Invalid previous bilinear footprint")
    # The shader permits 24 pixels of receiver motion plus up to eight
    # pixels of virtual-hit offset, only for a finite opaque reflection.
    y, x = np.nonzero(projected)
    delta = coord[projected] - (np.column_stack((x, y))*4 + 2)
    opaque = (current[projected] > 0) & (current[projected] < SKY)
    distance = np.linalg.norm(delta, axis=1)
    _check((distance <= 24.001 + 8*opaque).all(), "Previous footprint exceeds reprojection bounds")
    _check(((coverage >= 0) & (coverage <= 1)).all() and (coverage[tested] >= .60 - 2**-11).all() and
           not coverage[~projected].any() and (coverage[reason == 3] <= .94 + 2**-11).all(),
           "Invalid history coverage")
    matched = coverage > 0
    _check(np.array_equal(matched, prev != 0) and not p["previousMaterial"][~matched].any() and
           np.array_equal(p["previousMaterial"][matched], p["material"][matched]),
           "Previous material or hit identity mismatch")
    rough = p["guide"][..., 2].astype(np.float64)
    limit = .035 + np.minimum(np.abs(prev), np.abs(current))*(.08 + 3.5*rough*rough)
    same_sky = (prev == SKY) & (current == SKY)
    physical = (np.abs(prev) < SKY) & (np.abs(current) < SKY) & ((prev < 0) == (current < 0))
    _check((~matched | same_sky | (physical & (np.abs(prev-current) < limit))).all(),
           "Incompatible thin, sky or physical hit")
    _check(not prior[~tested].any() and ((age[tested] >= 1) & (age[tested] <= 16)).all(),
           "Invalid prior sample age or rejected signal")
    bound = np.minimum(.9375, age/(age+1.))*np.minimum(1., (coverage + 2**-11)/.94)
    _check((beta[projected][distance > 1.501 + 8*opaque] <= .875).all(),
           "Motion exceeds the stationary history cap")
    _check(not beta[~reuse].any() and (beta[reuse] > .001).all() and (beta <= .9375).all() and
           (beta <= bound + 2e-6).all() and
           (np.abs(beta-p["packedBeta"]) <= _ulp(beta)).all(), "Invalid history blend weight")
    expected_age = np.where(active, 1./(1.-beta), 0.)
    actual_age = p["history"][..., 3].astype(np.float64)
    _check((actual_age[active] >= 1).all() and (actual_age <= 16).all() and
           (np.abs(expected_age-actual_age) <= _ulp(expected_age)+2e-6).all() and
           (actual_age[active & ~reuse] == 1).all(), "Invalid accumulated age")
    counts.update(meanAge=float(actual_age[active].mean()), maxAge=float(actual_age.max()),
                  meanBeta=float(beta[active].mean()), maxPriorAge=float(age.max()),
                  thinReuse=int((reuse & (current < 0)).sum()))


def _energy(p, stats, counts):
    active = p["active"]
    scene, output = p["scene"], p["output"]
    _check(all((p[key] >= 0).all() for key in ("scene", "baseline", "spatial", "prior", "history", "output")) and
           (p["raw"][..., :3] >= 0).all(), "Invalid HDR")
    _check(np.array_equal(scene[~active], output[~active]) and np.array_equal(scene[..., 3], output[..., 3]) and
           not any(p[k][~active].any() for k in ("raw", "spatial", "prior", "history", "localWeight")),
           "Protected pixels or alpha changed")
    local = p["localWeight"][active]
    _check(((local >= 1) & (local <= 21)).all(), "Spatial support outside the kernel")
    def rgb(name):
        return p[name][active, :3].astype(np.float64)
    spatial, history = rgb("spatial"), rgb("history")
    if not stats["mode"] & 1:
        _check((local == 1).all() and np.array_equal(spatial, rgb("raw")), "Spatial filtering disabled")
    beta = p["beta"][active, None].astype(np.float64)
    estimate = spatial*(1-beta) + rgb("prior")*beta
    blend_error = np.abs(estimate-history)
    blend_limit = _ulp(history) + (1-beta)*_ulp(spatial) + beta*_ulp(rgb("prior")) + 2e-6
    _check((blend_error <= blend_limit).all() and np.array_equal(history[beta[:, 0] == 0],
           spatial[beta[:, 0] == 0]), "Reconstructed history disagrees with blend")
    residual = p["weight"][active, None].astype(np.float64)
    expected = rgb("scene") + residual*(history-rgb("baseline"))
    tolerance = residual*_ulp(history) + _ulp(np.maximum(0, expected)) + 2e-6
    error = np.abs(rgb("output") - np.maximum(0, expected))
    _check((error <= tolerance).all(), "Selected-lobe replacement mismatch")
    counts.update(maxHistoryError=float(blend_error.max()), maxOutputError=float(error.max()),
                  meanLocalWeight=float(local.mean(dtype=np.float64)))


def validate(folder, frame, mode, budget, adaptive=False):
    """Return counter names, identity, producer scale and sparse verification statistics."""
    folder = Path(folder)
    header, p = _decode(folder)
    stats = _counters(header, (folder/"host.log").read_text(encoding="utf-8-sig", errors="replace"),
                      frame, mode, budget, adaptive)
    sampled = _routes(p, stats)
    _history(p, stats, sampled)
    _energy(p, stats, sampled)
    return {**stats, "sampled": sampled}

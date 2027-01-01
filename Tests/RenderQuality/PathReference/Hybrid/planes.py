"""Decode StageProof hybrid captures. Only counters cover the complete sensor.

read(folder_or_file) returns arrays on the [2::4, 2::4] sample grid.
validate(folders, frames) binds each header to its presentation and host log,
then checks the four arms together. All color metrics are pre-exposed HDR.
"""
from pathlib import Path
import struct

import numpy as np


MODES = ("ssr", "hybrid", "full", "off")
HEADER = struct.Struct("<3Q64I")
HEIGHT, WIDTH = 1440, 2560
RECORD = np.dtype([(key, "<f4") for key in ("depth", "tag", "weight", "route")] +
                  [(key, "<f2", (4,)) for key in
                   ("guide", "before", "baseline", "scene", "traced", "output")])


def _check(ok, reason):
    if not ok:
        raise ValueError(reason)


def _decode(path):
    path = Path(path)
    raw = (path / "retrace.bin" if path.is_dir() else path).read_bytes()
    rows, cols = HEIGHT // 4, WIDTH // 4
    _check(len(raw) == HEADER.size + rows * cols * RECORD.itemsize, "Invalid hybrid capture size")
    data = np.frombuffer(raw, dtype=RECORD, offset=HEADER.size).reshape(rows, cols)
    planes = {key: data[key] for key in RECORD.names}
    _check(all(np.isfinite(a).all() for a in planes.values()), "Non-finite hybrid record")
    flag = planes["before"][..., 3]
    _check(((flag == 0) | (flag == 1)).all() and not planes["baseline"][..., 3].any() and
           not planes["traced"][..., 3].any(), "Corrupt eligibility or reserved alpha")
    planes["eligible"] = flag == 1
    for key in ("before", "baseline", "traced"):
        planes[key] = planes[key][..., :3]
    return HEADER.unpack_from(raw), planes


def read(path):
    return _decode(path)[1]


def _counters(header, log, frame, mode):
    seq, request, completion, *words = header
    markers = [line for line in log.splitlines() if "RVX_RETRACE" in line]
    _check(markers == ["RVX_RETRACE " + " ".join(map(str, header))] and
           seq == frame > 0 and 0 < request < 2**64 - 1 and 0 < completion < 2**64 - 1,
           f"{mode}: retrace submission mismatch")
    pixels, invalid, eligible, records = words[:4]
    rays, hits, through, unencoded, zero, one, partial, clamped = words[8:16]
    _check(words[16] == 0x48594230 + MODES.index(mode) and not any(words[17:]) and
           invalid == unencoded == 0 and not any(words[4:8]), f"{mode}: invalid GPU diagnostics")
    _check(pixels == WIDTH * HEIGHT and records == pixels // 16 and
           0 < zero + one + partial == eligible < pixels and
           clamped <= eligible, f"{mode}: incomplete global route coverage")
    active = {"hybrid": one + partial, "full": eligible}.get(mode, 0)
    _check(through <= hits <= rays <= active * 16 * 32 and bool(rays) == bool(active),
           f"{mode}: inconsistent ray counts")
    return dict(frame=seq, request=request, completion=completion, pixels=pixels, records=records,
                eligible=eligible, rays=rays, hits=hits, through=through, unencoded=unencoded,
                zero=zero, one=one, partial=partial, clamped=clamped)


def _routes(p):
    tag, route, weight = p["tag"], p["route"], p["weight"]
    depth, eligible = p["depth"], p["eligible"]
    _check(((depth >= 0) & (depth <= 1)).all() and (depth[eligible] < 1).all(),
           "Invalid depth")
    _check(((route >= 0) & (route <= 1)).all(), "Out-of-range route")
    code = np.rint(route * 255).astype(np.int32)
    legacy = np.isin(code, (0, 17, 32, 85, 170, 255))
    encoded = (code >= 33) & ~legacy
    _check((encoded | legacy).all() and np.max(np.abs(route - code / 255.0)) < 2e-7,
           "Unrecognized R8 route")
    selected = (p["guide"][..., 3] == 2) & (tag >= -1) & (tag < 0)
    _check(np.array_equal(selected, eligible) and np.array_equal(encoded, eligible),
           "Selected, eligible and encoded coat masks disagree")
    ordinal = code - 33 - (code > 85) - (code > 170)
    expected = np.where(encoded, ordinal / 219.0, 0.0)
    _check(np.max(np.abs(expected - weight)) < 2e-7 and ((weight >= 0) & (weight <= 1)).all() and
           np.array_equal(weight == 0, expected == 0) and np.array_equal(weight == 1, expected == 1),
           "Incorrect fallback weight")
    return dict(eligible=int(eligible.sum()), protected=int((~eligible).sum()),
                zero=int((eligible & (weight == 0)).sum()), one=int((weight == 1).sum()),
                partial=int(((weight > 0) & (weight < 1)).sum()), route32=int((code == 32).sum()))


def _ulp(values):
    # Half spacing away from zero, including subnormals and max finite half.
    return np.ldexp(1.0, np.maximum(-24, np.frexp(np.abs(values))[1].astype(np.int32) - 11))


def _composition(mode, p):
    mask, weight = p["eligible"], p["weight"]
    scene, output, traced = p["scene"], p["output"], p["traced"]
    active = mask if mode == "full" else (mask & (weight > 0) if mode == "hybrid" else np.zeros_like(mask))
    _check((traced >= 0).all() and not traced[~active].any() and (p["baseline"][mask] >= 0).all(),
           f"{mode}: invalid radiance or unrequested trace")
    protected = ~mask if mode in ("full", "off") else ~active
    _check(np.array_equal(output[protected], scene[protected]) and
           np.array_equal(output[..., 3], scene[..., 3]), f"{mode}: protected RGB or alpha changed")
    if mode == "ssr":
        return 0.0
    rgb = output[mask, :3].astype(np.float64)
    baseline = p["baseline"][mask].astype(np.float64)
    term = traced[mask].astype(np.float64)
    if mode == "hybrid":
        factor = weight[mask, None].astype(np.float64)
        expected = scene[mask, :3].astype(np.float64) + factor * (term - baseline)
    else:
        factor = 1.0
        expected = p["before"][mask].astype(np.float64) - baseline + term
    expected = np.maximum(0, expected)
    # The shader packs traced and output independently. Account for a truncated
    # half conversion in each record, including cancellation near black.
    tolerance = _ulp(expected) + factor * _ulp(term) + 2e-6
    error = np.abs(rgb - expected)
    _check((rgb >= 0).all() and (error <= tolerance).all(), f"{mode}: HDR replacement mismatch")
    return float(error.max(initial=0))


def validate(folders, frames, *, report_replay=False):
    """Return full-frame GPU counters by mode and sampled-grid statistics."""
    _check(set(folders) == set(frames) == set(MODES), "Expected all four hybrid controls")
    modes, planes = {}, {}
    for mode in MODES:
        folder = Path(folders[mode])
        header, p = _decode(folder)
        log = (folder / "host.log").read_text(encoding="utf-8-sig", errors="replace")
        row = _counters(header, log, frames[mode], mode)
        if mode == "ssr":
            sampled = _routes(p)
            _check(sampled["eligible"] > 0 and sampled["protected"] > 0 and
                   all(sampled[k] <= row[k] for k in ("eligible", "one", "zero", "partial")) and
                   sampled["protected"] <= row["pixels"] - row["eligible"], "Missing sampled route coverage")
        else:
            keys = ("depth", "tag", "weight", "route", "guide", "eligible", "baseline")
            if report_replay:
                import alignment
                row["repeat"] = alignment.paired(planes["ssr"], p)
                _routes(p)
            else:
                keys += ("before", "scene")
            for key in keys:
                _check(np.array_equal(p[key], planes["ssr"][key]), f"{mode}: mismatched {key} source")
            for key in ("eligible", "zero", "one", "partial"):
                _check(row[key] == modes["ssr"][key], f"{mode}: mismatched global {key} count")
        row["maxAbsError"] = _composition(mode, p)
        modes[mode], planes[mode] = row, p
    _check(all(modes["hybrid"][k] <= modes["full"][k] for k in ("rays", "hits", "through")),
           "Hybrid traced more paths than the full control")
    overlap = planes["hybrid"]["weight"] > 0
    _check(np.array_equal(planes["hybrid"]["traced"][overlap], planes["full"]["traced"][overlap]),
           "Traced terms differ for the same proposals")
    return {"modes": modes, "sampled": sampled}

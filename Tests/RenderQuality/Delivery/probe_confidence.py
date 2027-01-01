"""Check continuous redistribution bounds for isolated four-ray reconstruction trials."""
import argparse
import json
from pathlib import Path

import numpy as np


def redistribute(cosine_spatial, visibility, center, scheme):
    """One row per probe. Zero scale represents a rejected neighbor direction."""
    q = np.asarray(cosine_spatial, dtype=np.float64)
    v = np.asarray(visibility, dtype=np.float64)
    if (q.shape != v.shape or q.ndim != 2 or q.shape[1] != 4 or not len(q)
            or not np.all((q >= 0.) & (q <= 2.) & (v >= 0.) & (v <= 1.))):
        raise ValueError("Expected nonempty N x 4 bounded probe weights and visibility")
    low = np.maximum(.1, q*.4) if center else np.minimum(q*v, q*.4)
    high = np.maximum(.1, q) if center else q
    weight = np.maximum(.1, q*np.maximum(.4, v)) if center else q*v
    excess = weight-low
    if scheme == "initial":
        return weight
    if scheme == "primary":
        if not center:
            return weight
        span = high-low
    elif scheme == "threshold":
        span = high-low if center else np.where(v > .4, high-low, 0.)
    elif scheme == "bounded":
        span = np.minimum(high-low, 2*excess)
    else:
        raise ValueError("Unknown redistribution")
    total = span.sum(axis=1, keepdims=True)
    confidence = np.divide(excess.sum(axis=1, keepdims=True), total,
                           out=np.zeros_like(total), where=total > 0.)
    return low + span * np.clip(confidence, 0., 1.)


def experiment():
    rng = np.random.default_rng(2596)
    q = rng.uniform(0., 2., size=(65536, 4))
    v = rng.random(q.shape)
    # Include exact floors, rejected directions, saturated visibility and tiny excess.
    q[::7, 0] = 0.
    q[::29] = 0.
    q[::11, 1] = .1
    v[::2, 0] = 0.
    v[::3, 1] = .4
    v[::5, 2] = 1.
    v[::13, 3] = np.nextafter(.4, 1.)
    v[::17] = .4
    tests = {}
    for center in (False, True):
        original = redistribute(q, v, center, "initial")
        lower = np.maximum(.1, .4*q) if center else np.minimum(original, .4*q)
        upper = np.maximum(.1, q) if center else q
        w = redistribute(q, v, center, "bounded")
        error = np.max(np.abs(w.sum(axis=1)-original.sum(axis=1)))
        checks = dict(finite=bool(np.isfinite(w).all()), total=bool(error <= 4e-15),
                      floor=bool((w >= lower).all()), ceiling=bool((w <= upper+5e-16).all()),
                      cap=bool((w-original <= original-lower+5e-16).all()),
                      noLiftAtFloor=bool((w[v <= .4] == original[v <= .4]).all()),
                      nontrivial=bool((np.abs(w-original) > .01).any()))
        tests["center" if center else "neighbor"] = dict(
            maximumSumError=float(error), directionsAtOrBelowFloor=int((v <= .4).sum()), checks=checks)
    # Only direction zero carries light. Three dark paths have high visibility.
    step = np.array([[.3999, .9, .9, .9], [.4001, .9, .9, .9], [0., .9, .9, .9]])
    result = {}
    for scheme in ("initial", "primary", "threshold", "bounded"):
        neighbor = redistribute(np.ones_like(step), step, False, scheme)
        center = redistribute(np.ones_like(step), step, True, scheme)
        result[scheme] = dict(neighborWeight=neighbor[:2, 0].tolist(),
                              neighborStep=float(neighbor[1, 0]-neighbor[0, 0]),
                              zeroVisibilityCenter=float(center[2, 0]))
    tests["counterexamples"] = dict(checks={
        "centerLiftReproduced": result["primary"]["zeroVisibilityCenter"] > .77,
        "thresholdJumpReproduced": result["threshold"]["neighborStep"] > .37,
        "continuousStep": 0. < result["bounded"]["neighborStep"] <= .000301,
        "centerFloor": result["bounded"]["zeroVisibilityCenter"] == .4,
    })
    return dict(schema="RVX.ProbeWeightModel.v1", seed=2596, rowsPerRole=len(q), diagnosticOnly=True,
                scope="Double precision model. Does not test the compiled shader, geometry, or physical accuracy.",
                counterexamples=result, tests=tests, evidenceComplete=True,
                passed=all(all(test["checks"].values()) for test in tests.values()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    report = experiment()
    with args.output.open("x", encoding="utf-8") as stream:
        json.dump(report, stream, indent=2, allow_nan=False)
        stream.write("\n")
    print(report["tests"])
    raise SystemExit(int(not report["passed"]))

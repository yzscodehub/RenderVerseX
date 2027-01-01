"""Audit the full-density, v2 Gather, Observe and Reuse arms before display, then report RGB8 separately."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import adaptive_capture as capture
from adaptive_capture import FULL, BASE, OBSERVE, REUSE
import adaptive_pairs as pairs
import gi_stages as stages
from matrix import checked_bytes, parse, require
import scene_transport as scene
import station_repeat


SHOTS = ("hero-room", "hero-bistro")
UNIT = 1 << 24


def compare_signal(source, trial):
    """Each entry is the exact sum in one 32x32 tile in a single stage's storage domain."""
    require(source.shape == trial.shape == stages.GRID and source.dtype == trial.dtype == np.int64,
            "Expected matched signed half grids")
    base = source.astype(np.float64)/UNIT
    change = (trial-source).astype(np.float64)/UNIT
    normalizer = float(base.sum())
    require(normalizer > 0, "Empty linear reference")
    magnitude = np.abs(change)
    per_pixel = magnitude.max(axis=-1)/1024
    y, x = np.unravel_index(int(per_pixel.argmax()), per_pixel.shape)
    return dict(sumRGB=base.sum(axis=(0, 1)).tolist(), deltaRGB=change.sum(axis=(0, 1)).tolist(),
                relativeSum=float(change.sum()/normalizer), absoluteTileChange=float(magnitude.sum()/normalizer),
                maxTileMeanChange=float(per_pixel[y, x]), tileXY=[int(x), int(y)],
                changedTiles=int(np.count_nonzero(per_pixel)), p99TileMeanChange=float(np.percentile(per_pixel, 99)))


def section(samples):
    ref = np.concatenate([s["held"] for s in samples]).reshape(-1, 3)
    pred = np.repeat(np.concatenate([s["estimate"] for s in samples]), 2, axis=0)
    truth = ref.view("<f2").astype(np.float64)
    estimate = pred.view("<f2").astype(np.float64)
    dark = ~np.any(truth > 0, axis=1)
    delta = (estimate-truth).sum(axis=1)
    result = pairs.measure(pred, ref)
    result.update(zeroReference=int(dark.sum()), deltaWhenZero=float(delta[dark].sum()),
                  deltaWhenPositive=float(delta[~dark].sum()), totalDelta=float(delta.sum()))
    return result


def attributed_delta(obs, actual, before, after):
    """Check the complete raw plane's tile totals against just the two omitted sites per quad."""
    require(np.array_equal(obs["ids"], actual["ids"]) and
            np.array_equal(obs["positions"], actual["positions"]) and
            np.array_equal(obs["donors"], actual["donors"]), "Unpaired held-out sites")
    require(pairs.verify_estimates(actual)["passed"], "Stored estimate differs from measured donors")
    old = obs["held"].view("<f2").astype(np.float64)
    new = actual["held"].view("<f2").astype(np.float64)
    require(np.isfinite(old).all() and np.isfinite(new).all(), "Invalid half input")
    units = ((new-old)*UNIT).astype(np.int64).sum(axis=1)
    tiles = obs["ids"] // 16
    expected = np.zeros(stages.GRID, dtype=np.int64)
    np.add.at(expected, (tiles//(320*4), (tiles%320)//4), units)
    require(np.array_equal(after-before, expected), "Unexplained change in raw plane")
    return dict(changedTiles=int(expected.any(axis=2).sum()), deltaRGB=(units.sum(axis=0)/UNIT).tolist(),
                heldPixels=len(old)*2)


def compare_arm(a, b, runs, grids):
    x, y = runs[a], runs[b]
    issues = capture.audit.matched_inputs(x, y)
    issues += capture.audit.differences(x, y, ("deterministicSeed", "finalViewIdentity"))
    frames = []
    for old, trial, src, dst in zip(x["frames"], y["frames"], grids[a], grids[b], strict=True):
        changed = capture.audit.matched_frame(old, trial)
        changed += capture.audit.differences(old, trial, station_repeat.ORDER+station_repeat.IDENTITY)
        signals = {k: dict(compare_signal(src[k], dst[k]),
                           planeExact=old["linear"][k]["plane"] == trial["linear"][k]["plane"]) for k in stages.STAGES}
        require(all(not v["planeExact"] or v["changedTiles"] == 0 for v in signals.values()),
                "Identical linear planes have different tile sums")
        if b == OBSERVE:
            before, after = capture.work(old), capture.work(trial)
            changed.extend("work."+k for k in capture.audit.differences(before, after, before))
        frames.append(dict(tick=old["tick"], mismatch=changed, planes=signals))
    return dict(before=a, after=b, issues=issues, frames=frames,
                paired=not issues and not any(f["mismatch"] for f in frames))


def read_shot(prefix, api, shot, ledger, product):
    runs, grids, maps, samples = {}, {}, {}, {}
    for arm in (FULL, BASE, OBSERVE, REUSE):
        key = f"{prefix}-{shot}-{arm}-{api}"
        state, log = capture.capture(key, api, shot, arm, ledger, product)
        if arm in capture.MODES:
            maps[arm], samples[arm] = pairs.analyze_arm(log, state, capture.MODES[arm])
        grids[arm] = stages.decode(log, state["frames"])
        runs[arm] = state
    station_repeat.independent(list(runs.values()))
    linear = [compare_arm(a, b, runs, grids) for a, b in ((FULL, BASE), (BASE, OBSERVE), (OBSERVE, REUSE), (FULL, REUSE))]
    held = section(samples[OBSERVE])
    identity = linear[2]["paired"]
    attribution = []
    for x, y, left, right, old, new in zip(runs[OBSERVE]["frames"], runs[REUSE]["frames"], samples[OBSERVE],
            samples[REUSE], grids[OBSERVE], grids[REUSE], strict=True):
        drift = pairs.drift(x, y, left, right)
        item = dict(tick=x["tick"], pairing=drift, held=section([left]))
        if identity and drift["passed"]:
            item["explained"] = attributed_delta(left, right, old["raw"], new["raw"])
        attribution.append(item)
    display = [capture.compare(shot, a, b, runs, maps) for a, b in capture.PAIRS]
    checks = dict(inputsAndWork=all(c["paired"] for c in linear), observed=all(runs[k]["sameFramePassed"]
                  for k in (OBSERVE, REUSE)), attributed=all("explained" in v for v in attribution),
                  gatherObserveRawExact=all(f["planes"]["raw"]["planeExact"] for f in linear[1]["frames"]),
                  priorComparisons=all(d["passed"] for d in display))
    return dict(checks=checks, observations=runs, linear=linear, observedSites=held,
                attribution=attribution, display=display, passed=all(checks.values()))


def collect(result):
    prefix, api = result["prefix"], result["backend"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid prefix")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    product = capture.first.product(prefix, api, ledger)
    result.update(archiveSha256=product["archiveSha256"], executableSha256=product["executableSha256"])
    for shot in SHOTS:
        result["shots"][shot] = read_shot(prefix, api, shot, ledger, product)
    require(capture.first.product(prefix, api, ledger) == product, "Archive changed")
    result["evidenceComplete"] = True
    result["passed"] = all(s["passed"] for s in result["shots"].values())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--backend", required=True, choices=scene.APIS)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.SceneGIEnergy.v1", prefix=args.prefix, backend=args.backend,
                  diagnosticOnly=True, visualApproval=False, performanceQualification=False,
                  scope="Compare within the same stage. Each grid is an exact sum of stored RGB16F per 32x32 tile. "
                        "Absolute tile error is not per-pixel error. Single-sample controls are not converged truth.",
                  passed=False, evidenceComplete=False, shots={}, errors=[])
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for scene_id, info in result["shots"].items():
        print(scene_id, info["checks"], "held pixels", info["observedSites"]["pixels"])
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()

"""Measure same-frame held-out samples before filtering and test independent reuse launches."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import adaptive_capture as capture
import adaptive_map as tiles
import gorge_first_hit as first
import gorge_retrace as replay
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene


PREFIX = "RVX_GI_QUAD_"
HEADER = replay.PREFIX + PREFIX
BLOCK = re.compile(HEADER + "INPUTS" + tiles.IDENTITY + r" first=(?P<first>[0-9]+) data=(?P<data>[a-f0-9]{72,2304})")
SUMMARY = re.compile(HEADER + "SUMMARY" + tiles.IDENTITY +
                     r" mode=(?P<mode>observe|reuse) count=(?P<count>[0-9]+)"
                     r" unchanged=(?P<unchanged>[a-f0-9]{64}) pairs=(?P<pairs>[a-f0-9]{64})")
RECORD = np.dtype([("id", "<u4"), ("rgba", "<u2", (4, 4))])
ARMS = (capture.OBSERVE, capture.REUSE)


def packets(raw, rows, mode):
    """Enforce request order and pair blocks -> summary -> tile blocks -> result.

    adaptive_map.bind separately checks the full tile payload, frame, seed and phase.
    """
    data, records = bytearray(), []
    phase = "pairs"
    for line_no, line in enumerate(raw.decode("utf-8-sig", "replace").splitlines(), 1):
        if PREFIX not in line and tiles.MARKER not in line:
            continue
        i = len(records)
        require(i < len(rows), "Extra pair or map request")
        row = rows[i]
        count = uint(row["sceneGI"]["sampling"]["adaptive"], "safeQuads", bits=32)
        require(count <= tiles.TILES*16, "Too many safe groups")
        if phase == "pairs":
            first_index = len(data) // RECORD.itemsize
            match = (BLOCK if first_index < count else SUMMARY).fullmatch(line)
        else:
            match = tiles.TILE_LINE.fullmatch(line)
            if not match and phase == "tiles":
                match = tiles.RESULT_LINE.fullmatch(line)
        require(match, f"Invalid or misplaced pair/map record on line {line_no}")
        item = match.groupdict()
        require(int(item["frame"]) == row["frameSequence"] and int(item["request"]) == row["requestId"] == i+1,
                f"Wrong frame or request on line {line_no}")
        if match.re is BLOCK:
            require(int(item["first"]) == first_index and
                    len(item["data"]) == min(32, count-first_index)*RECORD.itemsize*2,
                    f"Wrong pair offset or block length on line {line_no}")
            data.extend(bytes.fromhex(item["data"]))
        elif match.re is SUMMARY:
            require(item["mode"] == mode and int(item["count"]) == count and
                    digest(data) == item["pairs"], "Wrong pair mode, count or digest")
            unchanged = checksum(item["unchanged"], "unchanged irradiance")
            require((unchanged == row["adaptiveResult"]["raw"]) == (count == 0),
                    "Empty and nonempty masks must agree with the unmodified image digest")
            phase = "summary"
        elif match.re is tiles.TILE_LINE:
            phase = "tiles"
        else:
            expect(item, mode=mode, raw=row["adaptiveResult"]["raw"])
            records.append((unchanged, bytes(data)))
            data.clear()
            phase = "pairs"
    require(len(records) == len(rows) and not data and phase == "pairs", "Incomplete pair window")
    return records


def extract(payload, words):
    """The packet is in raster order within each quad, not in donor order."""
    records = np.frombuffer(payload, dtype=RECORD)
    reason, decision, masked, orientation = tiles.groups(words)
    ids = np.flatnonzero(decision.ravel() == 3)
    require(np.array_equal(records["id"], ids), "Missing, extra, repeated or reordered safe group")
    cause = reason.ravel()[ids]
    mask = masked.ravel()[ids].astype(bool)
    require(np.all(cause == np.where(mask, 6, 5)), "Wrong safe material classification")
    rgba = records["rgba"]
    require(np.all(rgba[:, :, 3] == 0x3c00), "Expected four real receiver samples")
    rgb = rgba[:, :, :3].view("<f2")
    require(np.isfinite(rgb).all() and (rgb >= 0).all(), "Non-finite or negative linear sample")
    diagonal = orientation.ravel()[ids].astype(np.intp)
    index = np.arange(len(ids))[:, None]
    donors = rgba[index, np.stack((diagonal, 3-diagonal), axis=1)]
    positions = np.stack((1-diagonal, 2+diagonal), axis=1)
    held = rgba[index, positions, :3]
    # Mirror RVXAdaptiveEstimate and RVXRoundSceneGIStorage. Do not add two
    # half values in binary16, which can overflow before multiplication.
    inputs = donors[:, :, :3].view("<f2").astype(np.float32)
    estimate = ((inputs[:, 0] + inputs[:, 1])*np.float32(.5)).astype("<f2").view("<u2")
    signature = digest(records["id"].tobytes() + diagonal.astype(np.uint8).tobytes() + donors.tobytes())
    return dict(ids=ids, masked=mask, diagonal=diagonal, positions=positions, donors=donors, held=held,
                estimate=estimate, donorSha256=signature)


def measure(predicted, actual):
    """One observation per held-out pixel, always three channels and no discarded zeros."""
    require(predicted.shape == actual.shape and actual.ndim == 2 and actual.shape[1] == 3, "Expected paired RGB")
    if not len(actual):
        return dict(pixels=0, observed=False)
    ref, est = (v.view("<f2").astype(np.float64) for v in (actual, predicted))
    diff = est-ref
    absolute = np.abs(diff)
    peak = absolute.max(axis=1)
    sums, predicted_sums = ref.sum(axis=0), est.sum(axis=0)
    return dict(pixels=len(ref), observed=True, meanAbsolute=float(absolute.mean()),
                biasRGB=diff.mean(axis=0).tolist(), meanAbsoluteRGB=absolute.mean(axis=0).tolist(),
                maxAbsolute=float(peak.max()), maxChannelPercentiles=dict(zip(("p50", "p95", "p99"),
                    np.percentile(peak, [50, 95, 99]).tolist(), strict=True)),
                actualSumRGB=sums.tolist(), predictedSumRGB=predicted_sums.tolist(),
                actualEnergy=float(sums.sum()), predictedEnergy=float(predicted_sums.sum()),
                relativeEnergyChange=float((predicted_sums.sum()-sums.sum())/sums.sum()) if sums.sum() else None,
                overFractionRGB=(diff > 0).mean(axis=0).tolist(), underFractionRGB=(diff < 0).mean(axis=0).tolist(),
                exactPixelFraction=float((peak == 0).mean()), zeroActualPixels=int((ref == 0).all(axis=1).sum()))


def held_out(samples):
    truth = np.concatenate([s["held"] for s in samples]).reshape(-1, 3)
    predicted = np.repeat(np.concatenate([s["estimate"] for s in samples]), 2, axis=0)
    masked = np.repeat(np.concatenate([s["masked"] for s in samples]), 2)
    return dict(all=measure(predicted, truth), opaque=measure(predicted[~masked], truth[~masked]),
                masked=measure(predicted[masked], truth[masked]))


def verify_estimates(sample):
    diff = sample["held"] != sample["estimate"][:, None, :]
    bad = diff.any(axis=2)
    detail = None
    if bad.any():
        i, j = map(int, np.argwhere(bad)[0])
        detail = dict(group=int(sample["ids"][i]), pixelInQuad=int(sample["positions"][i, j]),
                      expectedBits=sample["estimate"][i].tolist(), actualBits=sample["held"][i, j].tolist())
    return dict(pixels=int(bad.size), unequalPixels=int(bad.sum()), unequalChannels=int(diff.sum()),
                firstDifference=detail, passed=bool(bad.size and not bad.any()))


def analyze_arm(raw, state, mode):
    rows = state["frames"]
    maps = tiles.bind(raw, rows, mode, state["deterministicSeed"])
    samples = []
    for row, words, (unchanged, payload) in zip(rows, maps, packets(raw, rows, mode), strict=True):
        sample = extract(payload, words)
        samples.append(sample)
        count = len(sample["ids"])
        a = row["sceneGI"]["sampling"]["adaptive"]
        expect(a, safeQuads=count, safeMasked=int(sample["masked"].sum()),
               sharedQuads=count if mode == "reuse" else 0)
        info = row["pairEvidence"] = dict(unchanged=unchanged, pairs=digest(payload), count=count,
            donorSha256=sample["donorSha256"], exercised=row["adaptiveResult"]["exercised"])
        if mode == "observe":
            info["heldOut"] = held_out([sample])
        else:
            info["storage"] = verify_estimates(sample)
        info["passed"] = bool(count and info["exercised"] and (mode == "observe" or info["storage"]["passed"]))
    if mode == "observe":
        # Pool samples, not per-frame percentages. This summary is descriptive only.
        state["heldOut"] = held_out(samples)
    state["sameFramePassed"] = all(row["pairEvidence"]["passed"] for row in rows)
    return maps, samples


def drift(x, y, a, b):
    # Identical counts do not establish identical sources. If selections drift,
    # diagnose common donor positions separately without dropping unmatched groups.
    common, i, j = np.intersect1d(a["ids"], b["ids"], assume_unique=True, return_indices=True)
    same = a["diagonal"][i] == b["diagonal"][j]
    unequal = np.any(a["donors"][i[same]] != b["donors"][j[same]], axis=2)
    left, right = x["pairEvidence"], y["pairEvidence"]
    old, new = x["adaptiveResult"], y["adaptiveResult"]
    same_sites = len(a["ids"]) == len(b["ids"]) == len(common) and bool(same.all())
    # If exactly the same sites were zeroed and the rest is byte-identical,
    # these two sets of redacted bytes fully explain any raw hash difference.
    unchanged = left["unchanged"] == right["unchanged"]
    raw_equal = old["raw"] == new["raw"]
    held_equal = bool(np.array_equal(a["held"], b["held"])) if same_sites else None
    checks = dict(planExact=old["plan"] == new["plan"], mapExact=old["map"] == new["map"],
                  sameSites=same_sites, nonempty=bool(len(common)),
                  donorsExact=left["donorSha256"] == right["donorSha256"],
                  unchangedExact=unchanged,
                  rawConsistent=not (same_sites and unchanged) or raw_equal == held_equal)
    return dict(tick=x["tick"], checks=checks, passed=all(checks.values()),
                observeOnly=len(a["ids"])-len(common), reuseOnly=len(b["ids"])-len(common),
                commonQuads=len(common), changedDiagonals=int((~same).sum()),
                comparableDonorPixels=int(unequal.size), differentDonorPixels=int(unequal.sum()),
                unchangedComparable=same_sites, rawExact=raw_equal, heldSitesExact=held_equal)


def inspect_shot(prefix, api, shot, ledger, product):
    runs, maps, samples, errors = {}, {}, {}, []
    result = dict(scene=capture.SHOTS[shot], view="walkthrough" if shot == "window" else "hero",
                  evidenceComplete=False, passed=False, observations=runs, errors=errors, drift=[])
    for arm in ARMS:
        run = f"{prefix}-{shot}-{arm}-{api}"
        try:
            runs[arm], raw = capture.capture(run, api, shot, arm, ledger, product)
            maps[arm], samples[arm] = analyze_arm(raw, runs[arm], capture.MODES[arm])
        except first.BAD_EVIDENCE as exc:
            errors.append(f"{run}: {type(exc).__name__}: {exc}")
    if errors:
        return result
    try:
        observe, reuse = ARMS
        result["sameFramePassed"] = all(runs[arm]["sameFramePassed"] for arm in ARMS)
        result["drift"] = [drift(x, y, a, b) for x, y, a, b in zip(
            runs[observe]["frames"], runs[reuse]["frames"], samples[observe], samples[reuse], strict=True)]
        comparison = result["comparison"] = capture.compare(shot, observe, reuse, runs, maps)
        result["independentLaunchPassed"] = comparison["passed"] and all(d["passed"] for d in result["drift"])
        result["evidenceComplete"] = True
        result["passed"] = result["sameFramePassed"] and result["independentLaunchPassed"]
    except first.BAD_EVIDENCE as exc:
        errors.append(f"{shot}: {type(exc).__name__}: {exc}")
    return result


def collect(result):
    prefix, api = result["prefix"], result["backend"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid pair prefix")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    context = result["product"] = first.product(prefix, api, ledger)
    for shot in capture.SHOTS:
        item = result["shots"][shot] = inspect_shot(prefix, api, shot, ledger, context)
        result["errors"].extend(item["errors"])
    require(first.product(prefix, api, ledger) == context, "Archive changed during pair audit")
    shots = result["shots"].values()
    if result["errors"] or not all(s["evidenceComplete"] for s in shots):
        return
    result["evidenceComplete"] = True
    for key in ("sameFramePassed", "independentLaunchPassed", "passed"):
        result[key] = all(s[key] for s in shots)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--backend", required=True, choices=scene.APIS)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.AdaptivePairs.v1", prefix=args.prefix, backend=args.backend,
                  passed=False, evidenceComplete=False, visualApproval=False, performanceQualification=False,
                  shots={}, errors=[], units="Pre-exposed linear irradiance stored at 1/16 scale in RGB16F.",
                  scope="Observe error = rounded donor mean minus each of the two actual held-out samples. "
                        "Energy is the unweighted sum of stored RGB components. No clamp or bias acceptance. "
                        "Reuse is checked against its own two donors, independently of cross-launch drift. "
                        "Unchanged hashes include donors and all other active image bytes outside omitted sites. "
                        "A matching digest tests equality, not ground truth or timing.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for shot, summary in result["shots"].items():
        print(shot, summary["evidenceComplete"], summary.get("sameFramePassed"), summary.get("independentLaunchPassed"))
    for error in result["errors"]:
        print(error)
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

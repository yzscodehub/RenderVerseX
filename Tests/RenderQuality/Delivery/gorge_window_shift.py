"""Compare Gorge Observe readbacks at 898–900 and 896–900 on one archived Vulkan host."""
import argparse
from itertools import combinations, product
import json
from pathlib import Path
import re

import numpy as np

import adaptive_capture as capture
import adaptive_pairs
import gi_ao_repeat as ao
import gi_velocity_repeat as velocity
from matrix import checked_bytes, expect, parse, require, uint
import occlusion_programs as occlusion
import scene_transport as scene
import station_repeat as repeat


SHORT = velocity.TICKS
LONG = (896, 897, *SHORT)


def read_shift(prefix, i, ledger, host):
    run = f"{prefix}-r{i}-window-adaptive-observe-vulkan"
    state, log = capture.capture_shift(run, ledger, host)
    rows = state["frames"]
    maps, _ = adaptive_pairs.analyze_arm(log, state, "observe")
    require(state["sameFramePassed"], "Incomplete same-frame sample evidence")
    final = rows[-1]
    expect(state["finalFrameIdentity"], frameSequence=final["frameSequence"],
           sceneRevision=final["sourceSceneRevision"], configurationRevision=final["configurationRevision"],
           surfaceGeneration=final["surfaceGeneration"])
    expect(state["finalViewIdentity"], sceneRuntimeId=final["sceneRuntimeId"],
           cameraEntityPacked=final["cameraIdentity"], subViewIndex=0, role="main")
    for tick, row in zip(LONG, rows, strict=True):
        expect(row, tick=tick, aoExecuted=True, aoConsumed=True)
        for key in repeat.ORDER:
            uint(row, key, minimum=0 if key == "transparentOrderHash" and not row["transparentDraws"] else 1)
        guide = row["sceneGI"]["sampling"]["adaptive"]["sourceFrame"]
        require(guide > 0 and guide + 1 == row["frameSequence"], "Missing preceding guide")
    velocity.passes(state["passes"])
    grids = ao.decode(log, rows)
    ao.history(rows)
    for grid, linear in zip(grids, ao.linear.decode(log, rows, stage_names=ao.PLANES), strict=True):
        grid.update(linear)
    state["predecessor"], samples = velocity.decode_shift(log, rows, grids)
    return (state, maps, grids), samples


def check_windows(runs, ticks):
    require(len(runs) == 6, "Exactly six independent launches required")
    rows, links = [], []
    for run in runs:
        first = run["frames"][0]
        expect(run["predecessor"], tick=ticks[0]-1, frameSequence=first["frameSequence"]-1)
        for i, (tick, row) in enumerate(zip(ticks, run["frames"], strict=True)):
            expect(row, tick=tick, requestId=i+1, frameSequence=first["frameSequence"]+i)
            expect(row["aoHistory"], observed=i > 0)
            if i:
                expect(row["aoHistory"], fromTick=tick-1)
                links.append(row["aoHistory"])
            else:
                expect(row["aoHistory"], passed=None)
            rows.append(row)
    return dict(frames=len(rows), observedLinks=len(links), outsideWindow=len(rows)-len(links),
                mismatches={k:sum(not link["checks"][k] for link in links) for k in ao.PREVIOUS},
                cameraMotionObservedFrames=sum(r["velocitySamples"]["cameraMotionObserved"] for r in rows),
                enabledFrames=sum(r["aoConstants"]["historyEnabled"] for r in rows),
                depthCopies=sum(all(r["aoDepthCopy"].values()) for r in rows),
                cameraDepthMatches=sum(r["cameraDepthCopy"]["planeExact"] for r in rows))


def check_digests(runs):
    repeat.independent(runs)
    ao.validate_digests(runs)
    seen = {}
    for run in runs:
        for row in run["frames"]:
            for key in velocity.SAMPLE.names:
                plane = row["ao"][key]["plane"]
                sample = row["velocitySamples"][key+"Sha256"]
                require(seen.setdefault(plane, sample) == sample, "Equal planes with inconsistent centre samples")


def compare(left, right, *, overlap):
    """Cross windows start at the same tick only after skipping two real reads on the right."""
    ((a, ma, ga), sa), ((b, mb, gb), sb) = left, right
    repeat.independent((a, b))
    diff = capture.audit.matched_inputs(a, b)
    diff.extend(capture.audit.differences(a, b, ("deterministicSeed", "passes", "finalViewIdentity")))
    ticks, offset = (SHORT, 2) if overlap else (LONG, 0)
    # For the shared part the true predecessor of the short capture is observed
    # as a full frame in the long capture, never the latter's boundary at 895.
    prior = a["predecessor"]
    expect(prior, tick=ticks[0]-1)
    if overlap:
        expect(b["frames"][1], tick=897, requestId=2)
        other = b["frames"][1]["cameraConstants"]
    else:
        expect(b["predecessor"], tick=895)
        other = b["predecessor"]["constants"]
    previous = prior["constants"]["data"] == other["data"]
    frame_check = repeat.compare_shift_overlap if overlap else repeat.compare_frame
    frames = []
    for tick, x, y, tx, ty, u, v, l, r in zip(ticks, a["frames"], b["frames"][offset:],
            ma, mb[offset:], ga, gb[offset:], sa, sb[offset:], strict=True):
        expect(x, tick=tick)
        frame = frame_check(a, b, x, y, tx, ty)
        ao.enrich_shift(frame, x, y, u, v, overlap=overlap)
        velocity.enrich(frame, x, y, u, v, l, r)
        frame["requestIds"] = [x["requestId"], y["requestId"]]
        frames.append(frame)
    return dict(reference=a["run"], trial=b["run"], inputDifferences=diff,
                predecessorTick=ticks[0]-1, predecessorCameraExact=previous, frames=frames,
                passed=not diff and previous and all(f["passed"] for f in frames))


def classify(frame, paired):
    checks, planes = frame["checks"], frame["planes"]
    require(set(planes) == set(occlusion.PLANES) and len(planes) == 21, "Incomplete plane observations")
    exact = {k:p["planeExact"] for k, p in planes.items()}
    require(frame["passed"] == all(checks.values()) and (not frame["passed"] or all(exact.values())),
            "Inconsistent frame verdict")
    matched = paired and checks["matchedFrame"] and checks["sceneOrder"]
    camera = matched and frame["cameraInputsExact"] and checks["unchangedDepth"] and checks["cameraDepthSamples"]
    horizon = matched and checks["constants"] and checks["surfaceDepthCopy"] and all(
        exact[k] for k in occlusion.HORIZON_INPUTS)
    prior = all(exact[k] for k in ao.PREVIOUS)
    current = camera and horizon and all(exact[k] for k in ("gbuffer0", "cameraVelocity", "velocity")) and all(
        checks[k] for k in ("physicalWork", "maskCounts", "adaptiveMap", "originalPlan", "historyEnabled"))
    frame.update(planeExact=exact, sameCameraInputs=camera, sameHorizonInputs=horizon, priorAOExact=prior,
                 sameCurrentInputs=current, sameObservedInputs=current and prior and checks.get("historyLinks", True))


def counts(rows):
    paired = [r for r in rows if r["sameObservedInputs"]]
    # Keep the AO-only local tap controls, but require the whole window's work,
    # history links and sampling plan whenever reporting all observed inputs.
    filters = occlusion.filter_counts(rows)
    strict = occlusion.filter_counts(paired)
    for key in ("sameAllObservedInputsAndHorizon", "horizontalChangedWithAllObservedInputs",
                "sameAllObservedInputsHorizonAndHorizontal", "verticalChangedWithAllObservedInputs"):
        filters[key] = strict[key]
    return dict(pairFrames=len(rows), sameCurrentInputs=sum(r["sameCurrentInputs"] for r in rows),
                sameObservedInputs=len(paired), sameCameraInputs=sum(r["sameCameraInputs"] for r in rows),
                sameHorizonInputs=sum(r["sameHorizonInputs"] for r in rows),
                priorAOChanged=sum(not r["priorAOExact"] for r in rows),
                changedPhysicalWork=sum(not r["checks"]["physicalWork"] for r in rows),
                rgb8Different=sum(not r["checks"]["rgb8"] for r in rows),
                rgb8DifferentWithSameObservedInputs=sum(not r["checks"]["rgb8"] for r in paired),
                changedPairFrames={k:sum(not r["planeExact"][k] for r in rows) for k in occlusion.PLANES},
                changedWithSameObservedInputs={k:sum(not r["planeExact"][k] for r in paired) for k in occlusion.PLANES},
                **filters)


def summarize(pairs, ticks, *, overlap=False):
    expected = 36 if overlap else 15
    labels = {(p["reference"], p["trial"]) for p in pairs}
    left, right = {a for a, _ in labels}, {b for _, b in labels}
    require(len(pairs) == len(labels) == expected, "Incomplete or duplicate pair matrix")
    if overlap:
        require(ticks == SHORT and len(left) == len(right) == 6 and left.isdisjoint(right),
                "Expected six independent runs on each side")
    else:
        require(len(left | right) == 6 and all(a != b for a, b in labels) and
                len({frozenset(pair) for pair in labels}) == expected, "Expected all unique launch combinations")
    previous_key = "previousViewAt897Exact" if ticks == SHORT and not overlap else "predecessorCameraExact"
    rows = []
    for pair in pairs:
        paired = not pair["inputDifferences"] and pair[previous_key]
        for tick, frame in zip(ticks, pair["frames"], strict=True):
            expect(frame, tick=tick)
            classify(frame, paired)
            rows.append(frame)
        expect(pair, passed=paired and all(r["passed"] for r in pair["frames"]))
    by_tick = {str(tick):counts([r for r in rows if r["tick"] == tick]) for tick in ticks}

    def first(eligible):
        return {k:min((r["tick"] for r in rows if eligible(r) and
                       not (r["checks"]["rgb8"] if k == "rgb8" else r["planeExact"][k])), default=None)
                for k in (*occlusion.PLANES, "rgb8")}

    return dict(pairs=expected, byTick=by_tick, **counts(rows), firstDifference=first(lambda r: True),
                firstDifferenceWithSameObservedInputs=first(lambda r: r["sameObservedInputs"]),
                failedChecks=velocity.summary(rows)["failedChecks"],
                inputMismatchPairs=sum(bool(p["inputDifferences"]) for p in pairs),
                predecessorMismatchPairs=sum(not p[previous_key] for p in pairs),
                passed=all(p["passed"] for p in pairs))


def check_archives(before, after):
    require(len(before) == 353 and before == after, "Expected identical 353-file input archives")


def finish(result):
    before = {item["run"] for item in result["beforeObservations"]}
    after = {item["run"] for item in result["observations"]}
    for key, left, right in (("beforePairs", before, before), ("comparisons", after, after),
                             ("crossPairs", before, after)):
        require(all(p["reference"] in left and p["trial"] in right for p in result[key]),
                "Pair does not belong to the observed launches")
    result.update(beforeSummary=summarize(result["beforePairs"], SHORT),
                  summary=summarize(result["comparisons"], LONG),
                  cross=summarize(result["crossPairs"], SHORT, overlap=True))
    result.update(evidenceComplete=True, passed=all(result[k]["passed"] for k in ("beforeSummary", "summary", "cross")))


def collect(result):
    before, after = result["before"], result["after"]
    require(before != after and all(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", k) for k in (before, after)),
            "Expected two distinct capture prefixes")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    hosts = {k:capture.first.product(k, "vulkan", ledger) for k in (before, after)}
    check_archives(*(repeat.archive_files(h) for h in hosts.values()))
    result.update(archiveSha256={k:v["archiveSha256"] for k, v in hosts.items()},
                  executableSha256=hosts[before]["executableSha256"])
    short = [velocity.read(before, i, ledger, hosts[before]) for i in range(1, 7)]
    long = [read_shift(after, i, ledger, hosts[after]) for i in range(1, 7)]
    old, new = ([item[0][0] for item in group] for group in (short, long))
    check_digests(old + new)
    result.update(beforeObservations=old, observations=new, beforeHistory=check_windows(old, SHORT),
                  history=check_windows(new, LONG))
    result["beforePairs"] = [velocity.compare(a, b) for a, b in combinations(short, 2)]
    result["comparisons"] = [compare(a, b, overlap=False) for a, b in combinations(long, 2)]
    result["crossPairs"] = [compare(a, b, overlap=True) for a, b in product(short, long)]
    for prefix, host in hosts.items():
        require(capture.first.product(prefix, "vulkan", ledger) == host, "Changed archive during comparison")
    finish(result)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeWindowShift.v1", before=args.before, after=args.after, backend="vulkan",
                  errors=[], evidenceComplete=False, passed=False, diagnosticOnly=True, visualApproval=False,
                  performanceQualification=False, scope="Same-tick comparisons only. First differences are descriptive. "
                  "Previous AO inputs are compared even at the first readback. Their producers are unobserved "
                  "at each window boundary. Predecessor camera bytes are CPU observations. Neither order of "
                  "divergence nor exact samples establish GPU binding, causation or uninstrumented behavior.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except (*capture.first.BAD_EVIDENCE, np.linalg.LinAlgError) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    print(result.get("summary", result["errors"]))
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

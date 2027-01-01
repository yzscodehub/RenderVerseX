"""Audit registered 2K adaptive fallback captures independently for each view and backend."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import adaptive_map
import gather_rejections
import gorge_first_hit as first
import gorge_gather as gather
import gorge_sampling as audit
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene


FULL, BASE, OBSERVE, REUSE = "control-alpha", "gather-alpha", "adaptive-observe", "adaptive-reuse"
FLAGS = {FULL: 1, BASE: 65, OBSERVE: 577, REUSE: 577}
MODES = {OBSERVE: "observe", REUSE: "reuse"}
SHOTS = {"hero-gorge": audit.NAME, "hero-room": "authored-living-room", "hero-station": "roadside-station",
         "hero-bistro": "bistro-showcase", "window": audit.NAME}
PAIRS = ((FULL, BASE), (BASE, OBSERVE), (OBSERVE, REUSE), (BASE, REUSE), (FULL, REUSE))
TEMPORAL = dict(meanAbsRGB=1.0, p99=12)


def study_for(run, api, shot, arm, ledger):
    return _study_for(run, api, shot, arm, ledger, shift=False)


def _study_for(run, api, shot, arm, ledger, *, shift):
    if shift:
        require((api, shot, arm) == ("vulkan", "window", OBSERVE) and
                re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9-]*-r[1-6]-window-adaptive-observe-vulkan", run),
                "Expected an independent Vulkan Observe shift run")
    length = 5 if shift else 3
    root = scene.CAPTURES / run
    study, pin = audit.registered(root / "study.json", ledger, run)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == run)
    view, tick = ("walkthrough", 900) if shot == "window" else ("hero", 120)
    options = "" if arm == FULL else " -SceneGIGather"
    if arm in MODES:
        options += " -SceneGIAdaptive " + MODES[arm]
    expect(task, command=f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
           f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
           f"-Scenes {SHOTS[shot]} -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
           f"-View {view} -CaptureTick {tick} -Width 2560 -Height 1440 -BorderlessWindow "
           f"-SceneGI diffuse -SceneGISamples 1 -CaptureWindow {length} -SceneGIMask alpha" + options)
    expect(study, backend=api, runId=run, view=view, renderPath="direct", sceneGI="diffuse", sceneGISamples=1,
           sceneGISamplingFlags=FLAGS[arm], captureTick=tick, captureWindow=length, showcaseProfile="realtime",
           preset=matrix.PRESET, configuration="Release", visualApproval=False, width=2560, height=1440)
    require(not any(k in study for k in ("shaderRootOverride", "deferredInstancing", "instancingDisabled",
                                        "renderBudgetMiB")), "Unexpected capture override")
    return root, study, pin, task["command"]


def validate_frames(rows, shot, arm):
    ticks = audit.TICKS if shot == "window" else (118, 119, 120)
    _validate_frames(rows, shot, arm, ticks)


def _validate_frames(rows, shot, arm, ticks):
    name = SHOTS[shot]
    _, lights, tables, _ = scene.SCENES[name]
    first_frame = uint(rows[0], "frameSequence", minimum=ticks[0])
    for i, (tick, row) in enumerate(zip(ticks, rows, strict=True)):
        expect(row, tick=tick, requestId=i+1, frameSequence=first_frame+i, sceneGIRequest="diffuse",
               sceneGISamples=1, sceneGISamplingFlags=FLAGS[arm], historySampled=True, historyCommitted=True,
               historyResetReasons=0, cameraIdentity=rows[0]["cameraIdentity"])
        for key in ("visibleObjects", "opaqueDraws", "cameraIdentity", "sourceSceneRevision"):
            uint(row, key, minimum=1)
        if name == audit.NAME:
            uint(row, "vegetationVelocityDraws", minimum=1)
        stats = row["sceneGI"]
        expect(stats, lightContentKey=rows[0]["sceneGI"]["lightContentKey"],
               **dict(zip(scene.LIGHTS, lights, strict=True)), **dict(zip(scene.TABLES, tables, strict=True)))
        audit.temporal.validate_scene_counters(stats, row["diffuseGI"], first_frame+i, "diffuse", 1,
                                               sampling_flags=FLAGS[arm], adaptive_mode=MODES.get(arm))
        if sum(lights):
            uint(stats, "shadowVisible", minimum=1)
        if arm in MODES:
            expect(row, sceneGIAdaptiveMode=MODES[arm])
        else:
            require("sceneGIAdaptiveMode" not in row, "Legacy arm reported adaptive mode")
    if arm in MODES:
        audit.temporal.validate_adaptive_history(rows)


def capture(run, api, shot, arm, ledger, context):
    return _capture(run, api, shot, arm, ledger, context, shift=False)


def capture_shift(run, ledger, context):
    return _capture(run, "vulkan", "window", OBSERVE, ledger, context, shift=True)


def _capture(run, api, shot, arm, ledger, context, *, shift):
    root, study, pin, command = _study_for(run, api, shot, arm, ledger, shift=shift)
    name = SHOTS[shot]
    stem = name + "-deferred"
    expect(study, cookedShaderRoot=context["shaderRoot"])
    require(re.fullmatch("[0-9a-f]{40}", study["sourceCommit"]) and
            checksum(study["executableSha256"], "program") == context["executableSha256"], "Wrong program")
    if shift:
        current, rows = audit.temporal.read_gorge_shift(root)
    elif shot == "window":
        current, rows = audit.temporal.read_gorge_sampling(root, arm)
    elif arm in MODES:
        current, rows = audit.temporal.read_window(root, sampling_arm=arm)
    else:
        current, rows = audit.temporal.read_window(root, gather_arm=arm)
    require(current == study, "Study changed during audit")
    if shift:
        _validate_frames(rows, shot, arm, (896, 897, *audit.TICKS))
    else:
        validate_frames(rows, shot, arm)
    item, = study["results"]
    archive = Path(context["archive"])
    package = scene.BIN / "Assets" / matrix.PACKAGES[name]
    saved = archive / package.relative_to(scene.BUILD)
    manifest = checked_bytes(saved / "renderverse-samples.json")
    seed = matrix.read_fixed_time(parse(manifest), name)["deterministicSeed"]
    expect(item, scene=name, pipeline="deferred", report=str(root / (stem+".json")),
           catalog=str(package / "catalog.json"), deterministicSeed=seed)
    catalog = parse(checked_bytes(saved / "catalog.json", item["catalogSha256"]))
    shader = archive / Path(context["shaderRoot"]).relative_to(scene.BUILD)
    inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
    proof = scene.history.check_shaders(dict(study, cookedShaderRoot=str(shader)), shader,
                                        {"inventorySha256": inventory}, False)
    require(proof == context["shaderFixtureSha256"], "Changed shader proof")
    launch = parse(checked_bytes(root / (stem+"-launch.json"), item["launchSha256"]))
    expect(launch, readyTimeoutMs=1200000 if shot in ("window", "hero-bistro") else 120000)
    require("--borderless-window" in launch["arguments"], "Missing borderless capture")
    uint(launch, "processElapsedMs", minimum=1)
    scene.check_native(parse(checked_bytes(root / (stem+"-native.json"), item["nativeSha256"])), api)
    log = root / (stem+".log")
    raw = checked_bytes(log, item["logSha256"])
    scene.check_log(raw.decode("utf8", "replace"), api)
    require(matrix.check_log(log) == item["logSha256"].lower(), "Log changed")
    sample = parse(checked_bytes(root / (stem+".json"), item["reportSha256"]))
    expect(sample, assetId=scene.SCENES[name][0], assetLoaded=True, diagnostics=True,
           screenshotPath=str(root / (stem+".ppm")))
    expect(sample["readiness"], minimumFrames=study["captureTick"], maximumFrames=2400)
    matrix.asset_location(sample, item["catalog"], declared_root=str(package),
                          manifest=str(package / "renderverse-samples.json"))
    assets = scene.history.check_assets(sample, package)
    require(sorted(assets) == sorted(a["id"] for a in catalog["assets"]), "Incomplete scene assets")
    view = sample["visualContractReceipt"]
    expect(view, manifestContentSha256=digest(manifest), fixedTimeNumerator=1, fixedTimeDenominator=60,
           deterministicSeed=seed)
    execution, d = view["renderExecutionReceipt"], sample["renderDiagnostics"]
    scene.check_history(execution, d, rows[-1]["frameSequence"])
    expect(d, renderSceneObjectCount=scene.SCENES[name][2][0], materialUsedFallback=False,
           opaqueMaterialFallbackBindingCount=0, presentedMaterialBindingsOverflow=False)
    expect(execution["deferredOpaque"], available=True, status="completed")
    require(0 < uint(execution["deferredOpaque"], "executedPacketCount") <= rows[-1]["opaqueDraws"],
            "Missing deferred work")
    owners = {}
    for row, (owner, phase) in zip(execution["features"], scene.history.SPLIT, strict=True):
        names = row["graphPassNames"]
        expect(row, featureId=owner, phase=phase, requirement="required", graphPassCount=len(names),
               executedGraphPassCount=len(names), contractCompletedWithoutGraphWork=not names)
        audit.temporal.validate_split_readiness(row)
        owners[owner] = names
    require(owners[13] == (scene.history.GI_PASSES if arm == FULL else list(gather.ORDER)), "Wrong GI pass order")
    work = {k: uint(d, k) for k in first.RASTER_WORK}
    work["deferredPackets"] = uint(execution["deferredOpaque"], "executedPacketCount", minimum=1)
    post = execution["postProcess"]
    work.update(sceneLightStateHash=uint(execution["lighting"], "sceneLightStateHash", minimum=1),
                exposureMode=post["exposureMode"], exposureAdaptationPassCount=post["exposureAdaptationPassCount"],
                exposureHistogramPassCount=post["exposureHistogramPassCount"])
    route = audit.event.route(sample) if shot == "window" else None
    if route:
        expect(route, chunks=64)
        require(abs(route["elapsedSeconds"]-15) < .001 and route["cumulativeMeshLODSwitches"] > 0, "Wrong route")
    if arm == BASE:
        # The v2 screenshot log independently partitions the original F pixels.
        rejection_rows = gather_rejections.bind(raw, rows, seed, audit.TICKS if shot == "window" else (118, 119, 120))
        for row, record in zip(rows, rejection_rows, strict=True):
            row["fallbackReasons"] = record["reasons"]
    return dict(run=run, command=command, studySha256=pin, sourceCommit=study["sourceCommit"], assets=assets,
                shaderInventorySha256=inventory, shaderFixtureSha256=proof, deterministicSeed=seed, route=route,
                passes=owners, finalRasterWork=work, profileHash=uint(execution, "profileHash", minimum=1),
                finalFrameIdentity=execution["frameIdentity"], finalViewIdentity=execution["viewIdentity"],
                frames=rows, **{k: item[k] for k in audit.event.PINS}), raw


def work(row):
    stats = row["sceneGI"]
    p = stats["sampling"]
    g = p.get("gather", {})
    a = p.get("adaptive", {})
    # v2 counts F fallback rays launched. In v5 F remains a plan count.
    # Report P even for Observe, and never impute any hardware work to U.
    physical = a.get("physicalFallback", g.get("fallbackReceivers", 0))
    directions = g["probeDirections"] + physical if g else stats["receivers"]
    return dict(gather.physical(row), directions=directions, physicalFallback=physical,
                sharedReceivers=p["sharedReceivers"], segmentLimit=p["segmentLimit"], **g)


def saving_checks(before, after, skipped):
    limit = before["segmentLimit"]
    drop = {k: before[k] - after[k] for k in ("directions", "physicalFallback", "physicalRays", "physicalHits",
            "probeRays", "fallbackRays", "shadowRays", "shadowVisible", "lightEvaluations", "transmissionSegments")}
    rays, hits, shadows = drop["physicalRays"], drop["physicalHits"], drop["shadowRays"]
    visible, lights, transmission = drop["shadowVisible"], drop["lightEvaluations"], drop["transmissionSegments"]
    # Only skipped fallback paths and their own visibility queries can disappear.
    checks = dict(savedDirections=0 < skipped == drop["directions"] == drop["physicalFallback"],
                  probeWorkExact=drop["probeRays"] == 0, savedOnlyFallback=0 < rays == drop["fallbackRays"],
                  rayBudget=skipped <= rays <= 2*limit*skipped and skipped <= rays-shadows <= limit*skipped,
                  lightBudget=0 <= visible <= lights <= skipped and visible <= shadows <= limit*lights,
                  hitBudget=0 <= hits <= rays and lights+shadows-visible <= hits and 0 <= rays-hits-visible <= skipped,
                  transmissionBudget=0 <= transmission and shadows <= lights+transmission <= hits)
    return checks, drop


def decision_delta(left, right):
    """Count per-group changes including cause, contact test, mask eligibility and donor diagonal."""
    require(left.shape == right.shape and left.ndim == 2 and left.shape[1] == 8 and
            left.dtype == right.dtype == np.uint32 and len(left), "Invalid adaptive tile arrays")
    xor = left ^ right
    changed = 0
    for q in range(16):
        reason = (xor[:, 4+q//8] >> (4*(q%8))) & 15
        tested = (xor[:, 6] >> (2*q)) & 3
        mask = (xor[:, 7] >> q) & 0x10001
        changed += int(np.count_nonzero(reason | tested | mask))
    return dict(planTiles=int(np.count_nonzero(xor[:, :4].any(axis=1))), decisionGroups=changed)


def compare(shot, left, right, runs, tiles):
    reference, trial = runs[left], runs[right]
    issues = audit.matched_inputs(reference, trial)
    frames = []
    previous = None
    for i, (x, y) in enumerate(zip(reference["frames"], trial["frames"], strict=True)):
        mismatch = audit.matched_frame(x, y)
        mismatch.extend(audit.differences(x, y, ("sourceSceneRevision", "executedObjectIdHash", "transparentOrderHash")))
        a, b = work(x), work(y)
        src, dst = audit.read_rgb(reference, x), audit.read_rgb(trial, y)
        checks = dict(matchedInputs=not issues and not mismatch,
                      nonEmptyReadbacks=all(int(im.max())-int(im.min()) > 16 for im in (src, dst)))
        frame = dict(tick=x["tick"], checks=checks, inputDifferences=mismatch, before=a, after=b)
        if left != FULL:
            keys = [k for k in x["sceneGI"]["sampling"]["gather"] if k not in ("probeRays", "fallbackRays")]
            frame["planDifferences"] = audit.differences(a, b, keys)
            checks.update(planCounts=not frame["planDifferences"], active=min(a["activeProbes"], b["activeProbes"]) > 0)
        if left == OBSERVE:
            old, new = x["adaptiveResult"], y["adaptiveResult"]
            delta = decision_delta(tiles[left][i], tiles[right][i])
            frame.update(mapDifferences=delta, rawExact=old["raw"] == new["raw"],
                         rawSha256=[old["raw"], new["raw"]])
            old_stats, new_stats = (row["sceneGI"]["sampling"]["adaptive"] for row in (x, y))
            classes = [k for k in old_stats if k not in ("mode", "sourceFrame", "sharedQuads", "physicalFallback")]
            frame["classDifferences"] = audit.differences(old_stats, new_stats, classes)
            checks.update(planExact=old["plan"] == new["plan"] and delta["planTiles"] == 0,
                          decisionsExact=old["map"] == new["map"] and delta["decisionGroups"] == 0,
                          classCountsExact=not frame["classDifferences"],
                          exercised=bool(old["exercised"] and new["exercised"] and old_stats["sourceFrame"]
                                         and new_stats["sourceFrame"] and old_stats["safeQuads"] > 0))
            skipped = 2*new_stats["sharedQuads"]
            savings, drop = saving_checks(a, b, skipped)
            checks.update(savings)
            frame.update(skipped=skipped, saved=drop, directionReduction=drop["directions"]/a["directions"],
                         rayReduction=drop["physicalRays"]/a["physicalRays"])
        else:
            error, delta = audit.errors(src, dst)
            frame["error"] = error
            if right == OBSERVE:
                frame["workDifferences"] = audit.differences(a, b, a)
                checks.update(workExact=not frame["workDifferences"], rgb8Exact=error["differentPixels"] == 0)
            elif right == REUSE:
                frame["regions"] = adaptive_map.regions(tiles[right][i], src, dst, SHOTS[shot], shot != "window")
                checks.update(quality=error["passed"], regions=frame["regions"]["passed"])
            if previous is not None:
                temporal = frame["temporal"] = audit.residual(previous, delta)
                if left == BASE and right == REUSE:
                    checks["temporal"] = all(temporal[k] <= limit for k, limit in TEMPORAL.items())
            previous = delta
        frame["passed"] = all(checks.values())
        frames.append(frame)
    gates = {key: all(f["checks"].get(key, True) for f in frames) for key in dict.fromkeys(
        k for f in frames for k in f["checks"])}
    return dict(reference=left, trial=right, inputDifferences=issues, frames=frames, checks=gates,
                baselineOnly=right == BASE, passed=all(gates.values()))


def inspect_shot(prefix, api, shot, ledger, product):
    runs, tiles, pairs, errors = {}, {}, [], []
    ready = set()
    for arm in FLAGS:
        run = f"{prefix}-{shot}-{arm}-{api}"
        try:
            state, raw = capture(run, api, shot, arm, ledger, product)
            runs[arm] = state
            if arm in MODES:
                words = adaptive_map.bind(raw, state["frames"], MODES[arm], state["deterministicSeed"])
                require(len(words) == 3 and all(w.shape == (57600, 8) and w.dtype == np.uint32 for w in words),
                        "Expected three complete 2K adaptive tile maps")
                tiles[arm] = words
            ready.add(arm)
        except first.BAD_EVIDENCE as exc:
            errors.append(f"{run}: {type(exc).__name__}: {exc}")
    for left, right in PAIRS:
        if {left, right} <= ready:
            try:
                pairs.append(compare(shot, left, right, runs, tiles))
            except first.BAD_EVIDENCE as exc:
                errors.append(f"{shot} {left}/{right}: {type(exc).__name__}: {exc}")
    complete = not errors and len(pairs) == len(PAIRS)
    summaries = {}
    for pair in pairs:
        frames = pair["frames"]
        summary = summaries[pair["reference"]+"/"+pair["trial"]] = dict(
            passed=pair["passed"], failed=[k for k, ok in pair["checks"].items() if not ok])
        if pair["reference"] == OBSERVE:
            summary.update(skippedDirections=[f["skipped"] for f in frames],
                           savedRays=[f["saved"]["physicalRays"] for f in frames],
                           rawExact=[f["rawExact"] for f in frames])
        else:
            summary.update(differentPixels=[f["error"]["differentPixels"] for f in frames],
                           rgb8LimitsPassed=[f["error"]["passed"] for f in frames],
                           worstRGB8={k: max(f["error"]["values"][k] for f in frames) for k in audit.LIMITS})
    return dict(scene=SHOTS[shot], view="walkthrough" if shot == "window" else "hero",
                evidenceComplete=complete, passed=complete and all(p["passed"] for p in pairs),
                summary=summaries, errors=errors, observations=runs, comparisons=pairs)


def collect(result):
    prefix, api = result["prefix"], result["backend"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid capture prefix")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    product = result["product"] = first.product(prefix, api, ledger)
    for shot in SHOTS:
        item = result["shots"][shot] = inspect_shot(prefix, api, shot, ledger, product)
        result["errors"].extend(item["errors"])
    require(first.product(prefix, api, ledger) == product, "Archive changed during audit")
    shots = result["shots"].values()
    result["evidenceComplete"] = not result["errors"] and all(s["evidenceComplete"] for s in shots)
    result["passed"] = result["evidenceComplete"] and all(s["passed"] for s in shots)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--backend", required=True, choices=scene.APIS)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.AdaptiveCapture.v1", prefix=args.prefix, backend=args.backend,
                  passed=False, evidenceComplete=False, visualApproval=False, performanceQualification=False,
                  limits=audit.LIMITS, incrementalTemporalLimits=TEMPORAL, shots={}, errors=[],
                  scope="Full to gather is a descriptive RGB8 baseline. Observe must reproduce v2 work and display. "
                        "Raw and tile hashes exist only for the adaptive arms. Raw equality is descriptive. "
                        "Only same-frame directions count as donors. No timing or visual approval.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for key, shot in result["shots"].items():
        print(key, shot["evidenceComplete"], shot["summary"])
    for error in result["errors"]:
        print(error)
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

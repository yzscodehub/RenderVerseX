"""Audit two camera cuts in registered, native 2K SceneGI windows on one backend."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import adaptive_capture as control
from adaptive_capture import FULL, BASE, OBSERVE, REUSE
import adaptive_pairs as pairs
import gather_rejections
import gi_energy
import gi_stages
import gorge_sampling as audit
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene
import station_repeat


TICKS = tuple(range(105, 121))
CUTS = (109, 115)
VIEW = re.compile(pairs.replay.PREFIX + r"RVX_CUT_VIEW frame=(\d+) request=(\d+) tick=(\d+) data=([0-9a-f]{464})")


def registered_command(ledger, run, command):
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    request, = (r for r in feature["verification"] if r["id"] == run)
    record, = (r for r in feature["evidence"] if r["verificationId"] == run)
    expect(request, command=command)
    expect(record, command=command, result="passed", exitCode=0)


def product(prefix, api, ledger):
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid cut prefix")
    # replay_root inside first.product re-hashes the archived EXE, catalogs,
    # manifests, both shader fixtures and every program against the pinned index.
    item = control.first.product(prefix, api, ledger)
    index = parse(checked_bytes(Path(item["archive"])/"index.json", item["archiveSha256"]))
    require(len(index["files"]) == 353, "Expected the complete 353-entry cut host archive")
    return item


def command_for(run, api, shot, arm):
    require(shot in gi_energy.SHOTS and api in scene.APIS and arm in control.FLAGS and
            re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9-]*-" + re.escape(f"{shot}-{arm}-{api}"), run),
            "Unexpected cut study identity")
    prefix = f"$env:RVX_CUT_RUN_ID='{run}'; " if arm == REUSE else ""
    options = "" if arm == FULL else " -SceneGIGather"
    if arm in control.MODES:
        options += " -SceneGIAdaptive " + control.MODES[arm]
    return (prefix + f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
            f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
            f"-Scenes {control.SHOTS[shot]} -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
            "-View hero -CaptureTick 120 -Width 2560 -Height 1440 -BorderlessWindow "
            "-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 16 -SceneGIMask alpha" + options)


def bind_views(raw, rows):
    # These are the exact renderer constants, including projection jitter.
    lines = (s for s in raw.decode("utf-8-sig", "replace").splitlines() if "RVX_CUT_VIEW" in s)
    for i, (tick, row) in enumerate(zip(TICKS, rows, strict=True), 1):
        expect(row, tick=tick, requestId=i)
        match = VIEW.fullmatch(next(lines, ""))
        require(match and match.groups()[:3] == (str(row["frameSequence"]), str(i), str(tick)),
                f"Missing or misplaced cut view at tick {tick}")
        data = bytes.fromhex(match[4])
        require(np.isfinite(np.frombuffer(data, dtype="<f4")).all(), f"Non-finite cut view at tick {tick}")
        row["cutViewHex"] = match[4]
    require(next(lines, None) is None, "Extra cut view")


def capture(run, api, shot, arm, ledger, context):
    command = command_for(run, api, shot, arm)
    registered_command(ledger, run, command)
    root = scene.CAPTURES / run
    study, pin = audit.registered(root / "study.json", ledger, run)
    name = control.SHOTS[shot]
    stem = name + "-deferred"
    expect(study, **matrix.COMMON, runId=run, backend=api, sceneGI="diffuse", sceneGISamples=1,
           sceneGISamplingFlags=control.FLAGS[arm], captureTick=120, captureWindow=16, showcaseProfile="realtime",
           visualApproval=False, width=2560, height=1440, cookedShaderRoot=context["shaderRoot"])
    require(not any(k in study for k in ("shaderRootOverride", "deferredInstancing", "instancingDisabled",
                                         "renderBudgetMiB")), "Unexpected capture override")
    require(re.fullmatch("[0-9a-f]{40}", study["sourceCommit"]) and
            checksum(study["executableSha256"], "program") == context["executableSha256"], "Wrong program")
    current, rows = audit.temporal.read_gi_camera_cuts(root, arm)
    require(current == study, "Study changed during audit")
    _, lights, tables, _ = scene.SCENES[name]
    uint(rows[0], "frameSequence", minimum=TICKS[0])
    for row in rows:
        for key in ("visibleObjects", "opaqueDraws", "cameraIdentity", "sourceSceneRevision"):
            uint(row, key, minimum=1)
        stats = row["sceneGI"]
        expect(stats, **dict(zip(scene.LIGHTS, lights, strict=True)), **dict(zip(scene.TABLES, tables, strict=True)))
        if sum(lights):
            uint(stats, "shadowVisible", minimum=1)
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
    expect(launch, readyTimeoutMs=1200000 if shot == "hero-bistro" else 120000)
    require("--borderless-window" in launch["arguments"], "Missing borderless capture")
    uint(launch, "processElapsedMs", minimum=1)
    scene.check_native(parse(checked_bytes(root / (stem+"-native.json"), item["nativeSha256"])), api)
    log = root / (stem+".log")
    raw = checked_bytes(log, item["logSha256"])
    scene.check_log(raw.decode("utf8", "replace"), api)
    require(matrix.check_log(log) == item["logSha256"].lower(), "Log changed")
    bind_views(raw, rows)
    sample = parse(checked_bytes(root / (stem+".json"), item["reportSha256"]))
    expect(sample, assetId=scene.SCENES[name][0], assetLoaded=True, diagnostics=True,
           screenshotPath=str(root / (stem+".ppm")))
    expect(sample["readiness"], minimumFrames=120, maximumFrames=2400)
    matrix.asset_location(sample, item["catalog"], declared_root=str(package),
                          manifest=str(package / "renderverse-samples.json"))
    assets = scene.history.check_assets(sample, package)
    require(sorted(assets) == sorted(a["id"] for a in catalog["assets"]), "Incomplete scene assets")
    view = sample["visualContractReceipt"]
    expect(view, manifestContentSha256=digest(manifest), fixedTimeNumerator=1, fixedTimeDenominator=60,
           deterministicSeed=seed)
    execution, d = view["renderExecutionReceipt"], sample["renderDiagnostics"]
    scene.check_history(execution, d, rows[-1]["frameSequence"])
    expect(d, renderSceneObjectCount=tables[0], materialUsedFallback=False,
           opaqueMaterialFallbackBindingCount=0, presentedMaterialBindingsOverflow=False)
    expect(execution["deferredOpaque"], available=True, status="completed")
    require(0 < uint(execution["deferredOpaque"], "executedPacketCount") <= rows[-1]["opaqueDraws"],
            "Missing deferred work")
    owners = {}
    for entry, (owner, phase) in zip(execution["features"], scene.history.SPLIT, strict=True):
        names = entry["graphPassNames"]
        expect(entry, featureId=owner, phase=phase, requirement="required", graphPassCount=len(names),
               executedGraphPassCount=len(names), contractCompletedWithoutGraphWork=not names)
        audit.temporal.validate_split_readiness(entry)
        owners[owner] = names
    require(owners[13] == (scene.history.GI_PASSES if arm == FULL else list(control.gather.ORDER)), "Wrong GI passes")
    work = {k: uint(d, k) for k in control.first.RASTER_WORK}
    post = execution["postProcess"]
    work.update(deferredPackets=execution["deferredOpaque"]["executedPacketCount"],
                sceneLightStateHash=uint(execution["lighting"], "sceneLightStateHash", minimum=1),
                exposureMode=post["exposureMode"], exposureAdaptationPassCount=post["exposureAdaptationPassCount"],
                exposureHistogramPassCount=post["exposureHistogramPassCount"])
    if arm == BASE:
        for row, record in zip(rows, gather_rejections.bind(raw, rows, seed, TICKS), strict=True):
            row["fallbackReasons"] = record["reasons"]
    return dict(run=run, command=command, studySha256=pin, sourceCommit=study["sourceCommit"], assets=assets,
                shaderInventorySha256=inventory, shaderFixtureSha256=proof, deterministicSeed=seed, route=None,
                passes=owners, finalRasterWork=work, profileHash=uint(execution, "profileHash", minimum=1),
                finalFrameIdentity=execution["frameIdentity"], finalViewIdentity=execution["viewIdentity"],
                frames=rows, **{k: item[k] for k in audit.event.PINS}), raw


def recovery(rows, arm):
    """Separate reset and recovery from image quality and the number of eligible sites."""
    guide = arm in control.MODES
    bands = {105: [], 109: [], 115: []}
    cut_coverage = {}
    result = []
    for tick, row in zip(TICKS, rows, strict=True):
        cut = tick in CUTS
        expect(row, tick=tick, historySampled=not cut, historyResetReasons=816 if cut else 0, historyCommitted=True)
        expect(row["diffuseGI"], historySampled=not cut, historyCommitted=True, historyFrameSequence=row["frameSequence"])
        entry = dict(tick=tick, revision=row["cameraCutRevision"], temporalEpoch=row["temporalEpoch"],
                     resetReasons=row["historyResetReasons"],
                     taaSampled=row["historySampled"], giSampled=row["diffuseGI"]["historySampled"])
        if guide:
            s = row["sceneGI"]["sampling"]
            a = s["adaptive"]
            expect(a, mode=control.MODES[arm], sourceFrame=0 if cut else row["frameSequence"]-1)
            if cut:
                fallback = uint(s["gather"], "fallbackReceivers")
                expect(a, plannedQuads=0, testedQuads=0, safeQuads=0, sharedQuads=0, plannedMasked=0, safeMasked=0,
                       physicalFallback=fallback)
                cut_coverage[tick] = fallback > 0
            expect(a, sharedQuads=a["safeQuads"] if arm == REUSE else 0)
            entry.update(sourceFrame=a["sourceFrame"], safeQuads=a["safeQuads"], sharedQuads=a["sharedQuads"])
            if row["adaptiveResult"]["exercised"]:
                bands[max(start for start in bands if start <= tick)].append(tick)
        result.append(entry)
    return dict(passed=not guide or (all(bands.values()) and all(cut_coverage.values())), frames=result,
                fallbackObservedAtCut=cut_coverage if guide else None,
                exercisedTicksByEpoch=bands if guide else None)


def paired_transport(before, after, skip):
    if skip:
        checks, delta = control.saving_checks(before, after, skip)
        return dict(passed=all(checks.values()), skipped=skip, checks=checks, saved=delta)
    changed = audit.differences(before, after, before)
    return dict(passed=not changed, skipped=0, workDifferences=changed)


def attribution(runs, maps, samples, grids, *, inputs_paired):
    frames = []
    for i, (x, y) in enumerate(zip(runs[OBSERVE]["frames"], runs[REUSE]["frames"], strict=True)):
        a, b = samples[OBSERVE][i], samples[REUSE][i]
        delta = control.decision_delta(maps[OBSERVE][i], maps[REUSE][i])
        left, right = (row["sceneGI"]["sampling"]["adaptive"] for row in (x, y))
        fields = [k for k in left if k not in ("mode", "sourceFrame", "sharedQuads", "physicalFallback")]
        classes = audit.differences(left, right, fields)
        old, new = control.work(x), control.work(y)
        plan = audit.differences(old, new, [k for k in x["sceneGI"]["sampling"]["gather"]
                                           if k not in ("probeRays", "fallbackRays")])
        work = paired_transport(old, new, 2*right["sharedQuads"])
        entry = dict(tick=x["tick"], inputsPaired=inputs_paired, mapDifferences=delta,
                     classDifferences=classes, planDifferences=plan,
                     physical=work, held=gi_energy.section([a]))
        src, dst = grids[OBSERVE][i]["raw"], grids[REUSE][i]["raw"]
        if len(a["ids"]) or len(b["ids"]):
            drift = entry["pairing"] = pairs.drift(x, y, a, b)
            if inputs_paired and drift["passed"] and y["pairEvidence"]["storage"]["passed"]:
                entry["explained"] = gi_energy.attributed_delta(a, b, src, dst)
        else:
            # No substitution occurred. Both summaries must authenticate the entire raw plane.
            if (inputs_paired and x["adaptiveResult"]["raw"] == y["adaptiveResult"]["raw"] and
                    np.array_equal(src, dst) and
                    all(r["pairEvidence"]["unchanged"] == r["adaptiveResult"]["raw"] for r in (x, y))):
                entry["explained"] = dict(heldPixels=0, changedTiles=0, deltaRGB=[0, 0, 0])
        entry["passed"] = bool(not any(delta.values()) and not classes and not plan and work["passed"] and
                               "explained" in entry)
        frames.append(entry)
    return frames


def verify_views(runs):
    reference = runs[FULL]["frames"]
    for arm in control.FLAGS:
        for x, y in zip(reference, runs[arm]["frames"], strict=True):
            expect(y, tick=x["tick"], cutViewHex=x["cutViewHex"], cameraCutRevision=x["cameraCutRevision"])


def display_comparison(shot, left, right, runs, maps):
    report = control.compare(shot, left, right, runs, maps)
    if right == REUSE:
        previous = None
        for i, (row, frame) in enumerate(zip(runs[REUSE]["frames"], report["frames"], strict=True)):
            # The original Observe/Reuse comparison measures work and plans.
            # Retain each gate, including nonempty/savings failures. Add the
            # display comparison for the exact same two presentations.
            if left == OBSERVE:
                src = audit.read_rgb(runs[left], runs[left]["frames"][i])
                dst = audit.read_rgb(runs[right], row)
                frame["error"], delta = audit.errors(src, dst)
                frame["regions"] = control.adaptive_map.regions(maps[right][i], src, dst, control.SHOTS[shot], True)
                if previous is not None:
                    frame["temporal"] = audit.residual(previous, delta)
                previous = delta
            groups = frame["regions"]["groups"]
            skip = 2*row["sceneGI"]["sampling"]["adaptive"]["sharedQuads"]
            expect(groups["omitted"], pixels=skip)
            observed = [v["passed"] for v in groups.values() if v["pixels"]]
            frame["omittedObserved"] = bool(skip)
            frame["observedRegionsPassed"] = all(observed) if observed else None
    report["allFramesWithinRGB8Limits"] = all(f["error"]["passed"] for f in report["frames"])
    return report


def read_shot(prefix, api, shot, ledger, context):
    runs, maps, samples, grids, resets = {}, {}, {}, {}, {}
    for arm in control.FLAGS:
        key = f"{prefix}-{shot}-{arm}-{api}"
        state, log = capture(key, api, shot, arm, ledger, context)
        if arm in control.MODES:
            # analyze_arm calls adaptive_map.bind, authenticates every packet and
            # reconstructs each stored value. Its static-window occupancy gate is
            # reported separately here because a cut must have exactly zero pairs.
            maps[arm], samples[arm] = pairs.analyze_arm(log, state, control.MODES[arm])
        grids[arm] = gi_stages.decode(log, state["frames"])
        resets[arm] = recovery(state["frames"], arm)
        runs[arm] = state
        del log
    station_repeat.independent(list(runs.values()))
    verify_views(runs)
    linear = [gi_energy.compare_arm(a, b, runs, grids) for a, b in control.PAIRS]
    paired = all(c["paired"] for c in linear)
    # History links the entire Observe/Reuse window. A mismatch at any tick
    # precludes attribution, even when the local donor and raw checks agree.
    transport, = (c for c in linear if (c["before"], c["after"]) == (OBSERVE, REUSE))
    attribution_rows = attribution(runs, maps, samples, grids, inputs_paired=transport["paired"])
    display = [display_comparison(shot, a, b, runs, maps) for a, b in control.PAIRS]
    observe = next(c for c in linear if c["after"] == OBSERVE)
    checks = dict(inputsAndWork=paired, recovered=all(r["passed"] for r in resets.values()),
                  gatherObserveLinearExact=all(all(p["planeExact"] for p in f["planes"].values())
                                               for f in observe["frames"]),
                  observedTransport=transport["paired"] and all(f["passed"] for f in attribution_rows),
                  originalComparisons=all(d["passed"] for d in display),
                  rgb8=all(d["allFramesWithinRGB8Limits"] for d in display))
    return dict(observations=runs, recovery=resets, linear=linear, attribution=attribution_rows,
                observedSites=gi_energy.section(samples[OBSERVE]), display=display,
                checks=checks, passed=all(checks.values()))


def collect(result):
    prefix, api = result["prefix"], result["backend"]
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    context = product(prefix, api, ledger)
    result.update(archiveSha256=context["archiveSha256"], executableSha256=context["executableSha256"])
    for shot in gi_energy.SHOTS:
        try:
            report = result["shots"][shot] = read_shot(prefix, api, shot, ledger, context)
            print(shot, report["checks"], flush=True)
        except control.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{shot}: {type(exc).__name__}: {exc}")
    require(context == product(prefix, api, ledger), "Archive changed during camera audit")
    reports = result["shots"].values()
    complete = result["evidenceComplete"] = len(reports) == len(gi_energy.SHOTS) and not result["errors"]
    result["historyRecoveryPassed"] = complete and all(r["checks"]["recovered"] for r in reports)
    result["rgb8Passed"] = complete and all(r["checks"]["rgb8"] for r in reports)
    result["passed"] = complete and all(r["passed"] for r in reports)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--backend", choices=scene.APIS, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.SceneGICutWindow.v1", prefix=args.prefix, backend=args.backend, shots={}, errors=[],
                  passed=False, evidenceComplete=False, historyRecoveryPassed=False, rgb8Passed=False,
                  visualApproval=False, performanceQualification=False, diagnosticOnly=True,
                  limits=audit.LIMITS, incrementalTemporalLimits=control.TEMPORAL,
                  scope="Two Hero cuts at ticks 109 and 115. Recovery concerns committed history and the adaptive "
                        "guide. This audit checks view byte equality across arms. Physical camera geometry and "
                        "depth are checked separately. Original comparisons retain the "
                        "nonempty pair and omission gates, which fail on a cut. Observed regions are descriptive. "
                        "rgb8Passed checks full-screen single-sample comparisons only. Linear RGB sums cover 32x32 tiles.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except control.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()

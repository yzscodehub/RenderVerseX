"""Audit registered Gorge hardware, first-hit verification and reuse at ticks 898–900."""
import argparse
import json
from pathlib import Path
import re

import gorge_sampling as audit
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene
import transport_cost


CONTROL, VERIFY, TRACE = "control-both", "verify-both", "trace-both"
FLAGS = {CONTROL: 3, VERIFY: 51, TRACE: 19}
OPTIONS = {CONTROL: "", VERIFY: " -SceneGIScreen verify", TRACE: " -SceneGIScreen trace"}
OUTCOMES = ("matched", "differentMaterial", "differentPosition", "differentNormal", "differentTransport")
MIN_PERCENT = 99
NAME, STEM = audit.NAME, audit.STEM
RASTER_WORK = ("activeCameraCutRevision", "directionalShadowCasterCount", "directionalShadowMapSize",
               "directionalShadowProducedCascadeCount", "directionalShadowResolvedCascadeCount",
               "opaqueInstancingExecutedPacketCount", "gpuSceneAttemptedObjectCount", "gpuScenePublishedObjectCount",
               "gpuSceneFrameUploadBytes", "gpuSceneFrameUploadRangeCount", "directRasterInstanceUploadBytes",
               "directRasterInstanceIndexUploadBytes")
BAD_EVIDENCE = (ValueError, TypeError, KeyError, OSError, IndexError, AttributeError, OverflowError)


def product(prefix, api, ledger):
    label = prefix + "-input-archive"
    archive = transport_cost.replay_root(prefix, label, ledger)
    index, pin = audit.registered(archive / "index.json", ledger, label)
    package = scene.BIN / "Assets" / matrix.PACKAGES[NAME]
    catalog, manifest = package / "catalog.json", package / "renderverse-samples.json"
    shader = scene.BUILD / "Tests/Fixtures/Gfx25CandidateShaders" / scene.history.BACKENDS[api]

    def recorded(path):
        return index["files"][path.relative_to(scene.BUILD).as_posix()]

    def document(path):
        return parse(checked_bytes(archive / path.relative_to(scene.BUILD), recorded(path)))

    doc = document(manifest)
    entry, = (s for s in doc["samples"] if s["id"] == NAME)
    camera, = (c for c in entry["cameraBookmarks"] if c["id"] == "walkthrough")
    require(audit.TICKS[-1] in entry["captureTicks"], "Missing walkthrough endpoint")
    return dict(archive=str(archive), archiveSha256=pin, executableSha256=recorded(scene.EXE),
                package=str(package), catalog=str(catalog), catalogSha256=recorded(catalog),
                manifest=str(manifest), manifestSha256=recorded(manifest), camera=camera,
                fixedTime=matrix.read_fixed_time(doc, NAME), adapter=matrix.GPU,
                assetIds=sorted(x["id"] for x in document(catalog)["assets"]),
                shaderRoot=str(shader), shaderFixtureSha256=recorded(shader.with_suffix(".sha256")))


def study_for(run, api, arm, ledger):
    root = scene.CAPTURES / run
    study, pin = audit.registered(root / "study.json", ledger, run)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == run)
    expect(task, command=f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
           f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
           "-Scenes rainfall-gorge -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
           "-View walkthrough -CaptureTick 900 -Width 2560 -Height 1440 -BorderlessWindow "
           "-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 3 -SceneGIMask alpha -SceneGIProbes" + OPTIONS[arm])
    expect(study, backend=api, runId=run, view="walkthrough", renderPath="direct", sceneGI="diffuse",
           sceneGISamples=1, sceneGISamplingFlags=FLAGS[arm], captureTick=900, captureWindow=3,
           showcaseProfile="realtime", preset=matrix.PRESET, configuration="Release", visualApproval=False,
           width=2560, height=1440)
    return root, study, pin, task["command"]


def validate_frames(rows, arm):
    require(len(rows) == len(audit.TICKS), "Incomplete first-hit window")
    _, lights, tables, _ = scene.SCENES[NAME]
    initial = uint(rows[0], "frameSequence", minimum=audit.TICKS[0])
    for i, (tick, row) in enumerate(zip(audit.TICKS, rows, strict=True)):
        expect(row, tick=tick, requestId=i+1, frameSequence=initial+i, sceneGIRequest="diffuse",
               sceneGISamples=1, sceneGISamplingFlags=FLAGS[arm], historySampled=True, historyCommitted=True,
               historyResetReasons=0, localShadowDraws=0, cameraIdentity=rows[0]["cameraIdentity"])
        for key in ("cameraIdentity", "visibleObjects", "opaqueDraws", "shadowDraws", "vegetationVelocityDraws",
                    "executedObjectIdHash", "sourceSceneRevision"):
            uint(row, key, minimum=1)
        uint(row, "transparentOrderHash")
        stats, gi = row["sceneGI"], row["diffuseGI"]
        expect(stats, lightContentKey=rows[0]["sceneGI"]["lightContentKey"],
               **dict(zip(scene.LIGHTS, lights, strict=True)), **dict(zip(scene.TABLES, tables, strict=True)))
        audit.temporal.validate_scene_counters(stats, gi, initial+i, "diffuse", 1, sampling_flags=FLAGS[arm])
        uint(stats, "shadowVisible", minimum=1)
        expect(gi, historySampled=True)


def capture(run, api, arm, ledger, context):
    root, study, pin, command = study_for(run, api, arm, ledger)
    expect(study, cookedShaderRoot=context["shaderRoot"])
    require(re.fullmatch("[0-9a-f]{40}", study["sourceCommit"]) and
            checksum(study["executableSha256"], "program") == context["executableSha256"],
            "Missing source or changed executable")
    # The window reader binds launch, native validation, history, submission,
    # presentation and both copies of the final screen and transmission counts.
    current, rows = audit.temporal.read_gorge_sampling(root, arm)
    require(current == study, "Study changed during audit")
    validate_frames(rows, arm)
    item, = study["results"]
    report = root / (STEM + ".json")
    expect(item, scene=NAME, pipeline="deferred", report=str(report), catalog=context["catalog"],
           deterministicSeed=context["fixedTime"]["deterministicSeed"])
    require(checksum(item["catalogSha256"], "catalog") == context["catalogSha256"], "Changed asset catalog")
    sample = parse(checked_bytes(report, item["reportSha256"]))
    expect(sample, assetId=scene.SCENES[NAME][0], assetLoaded=True, diagnostics=True,
           screenshotPath=str(root / (STEM + ".ppm")))
    expect(sample["readiness"], minimumFrames=900, maximumFrames=2400)
    view = sample["visualContractReceipt"]
    expect(view, manifestContentSha256=context["manifestSha256"], fixedTimeNumerator=1, fixedTimeDenominator=60,
           deterministicSeed=item["deterministicSeed"])
    launch = parse(checked_bytes(root / (STEM + "-launch.json"), item["launchSha256"]))
    expect(launch, readyTimeoutMs=1200000, sceneGISamplingFlags=FLAGS[arm])
    require("--borderless-window" in launch["arguments"], "Missing borderless capture")
    uint(launch, "processElapsedMs", minimum=1)
    scene.check_native(parse(checked_bytes(root / (STEM + "-native.json"), item["nativeSha256"])), api)
    log = root / (STEM + ".log")
    scene.check_log(checked_bytes(log, item["logSha256"]).decode("utf8", "replace"), api)
    require(matrix.check_log(log) == item["logSha256"].lower(), "Log changed")
    shader = Path(context["archive"]) / Path(context["shaderRoot"]).relative_to(scene.BUILD)
    inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
    proof = scene.history.check_shaders(dict(study, cookedShaderRoot=str(shader)), shader,
                                        {"inventorySha256": inventory}, False)
    require(proof == context["shaderFixtureSha256"], "Changed shader proof")
    matrix.asset_location(sample, context["catalog"], declared_root=context["package"], manifest=context["manifest"])
    assets = scene.history.check_assets(sample, Path(context["package"]))
    require(sorted(assets) == context["assetIds"], "Incomplete Gorge assets")
    route = audit.event.route(sample)
    expect(route, chunks=64)
    require(abs(route["elapsedSeconds"] - 15.0) < .001 and route["cumulativeMeshLODSwitches"] > 0,
            "Wrong walkthrough endpoint")
    execution, d = view["renderExecutionReceipt"], sample["renderDiagnostics"]
    scene.check_history(execution, d, rows[-1]["frameSequence"])
    # All three arms run the same alpha + probe graph. The 5.1 helper only
    # consults the probe bit here. Never apply the 5.1 mask audit to a launch.
    passes = audit.raster_passes(execution, "both")
    expect(execution["lighting"], csmExecutionReady=True, iblExecutionReady=True)
    expect(execution["deferredOpaque"], available=True, status="completed", executedPacketCount=rows[-1]["opaqueDraws"])
    expect(d, renderSceneObjectCount=scene.SCENES[NAME][2][0], renderSceneLightCount=1, renderSceneValueLightCount=1,
           vegetationVelocityDraws=rows[-1]["vegetationVelocityDraws"], materialUsedFallback=False,
           directionalShadowSamplingEnabled=True, directionalShadowOutputReady=True)
    return dict(run=run, command=command, studySha256=pin, sourceCommit=study["sourceCommit"], assets=assets,
                route=route, shaderInventorySha256=inventory, shaderFixtureSha256=proof, passes=passes,
                finalRasterWork={k: uint(d, k) for k in RASTER_WORK}, profileHash=uint(execution, "profileHash", minimum=1),
                finalFrameIdentity=execution["frameIdentity"], finalViewIdentity=execution["viewIdentity"],
                frames=rows, **{k: item[k] for k in audit.event.PINS})


def segments(row):
    stats, gi = row["sceneGI"], row["diffuseGI"]
    sampling = stats["sampling"]
    screen = sampling.get("screen")
    reused = screen["reused"] if screen else 0
    first = screen["hardwareFirst"] if screen else sampling["tracedReceivers"]
    return dict(physicalRays=gi["rays"], physicalHits=gi["hits"], hardwareFirst=first, reused=reused,
                hardwareContinuation=gi["rays"] - stats["shadowRays"] - first,
                logicalRays=gi["rays"] + reused, logicalHits=gi["hits"] + reused,
                transmissionSegments=gi.get("transmissionSegments"), lightEvaluations=stats["lightEvaluations"],
                shadowRays=stats["shadowRays"], shadowVisible=stats["shadowVisible"],
                shadowHits=stats["shadowRays"] - stats["shadowVisible"])


def compare(reference, trial, arm):
    require(arm in (VERIFY, TRACE), "Expected verification or reuse")
    issues = audit.matched_inputs(reference, trial)
    frames = []
    previous = None
    for tick, x, y in zip(audit.TICKS, reference["frames"], trial["frames"], strict=True):
        expect(x, tick=tick, sceneGISamplingFlags=FLAGS[CONTROL])
        expect(y, tick=tick, sceneGISamplingFlags=FLAGS[arm])
        sx, sy = x["sceneGI"], y["sceneGI"]
        px, py = sx["sampling"], sy["sampling"]
        screen = py["screen"]
        proposed = screen["proposed"]
        work = audit.matched_frame(x, y)
        # Direct opaque object order and transparent order are reported separately
        # from the process-local draw plan, whose hash can change with resource IDs.
        work.extend(audit.differences(x, y, ("sourceSceneRevision", "executedObjectIdHash", "transparentOrderHash")))
        work.extend("sampling." + key for key in audit.differences(
            px, py, ("tracedReceivers", "sharedReceivers", "samples", "segmentLimit")))
        a, b = segments(x), segments(y)
        delta = {key: b[key] - a[key] for key in a if key != "transmissionSegments"}
        counts = audit.differences(x["diffuseGI"], y["diffuseGI"], ("rays", "hits", "reflectedRays"))
        counts += audit.differences(sx, sy, scene.WORK)
        counts += audit.differences(px, py, ("tracedReceivers", "sharedReceivers", *audit.CANDIDATES))
        src, dst = audit.read_rgb(reference, x), audit.read_rgb(trial, y)
        error, diff = audit.errors(src, dst)
        checks = dict(matchedInputs=not issues and not work,
                      nonEmptyReadbacks=all(int(p.max()) - int(p.min()) > 16 for p in (src, dst)),
                      shared=min(px["sharedReceivers"], py["sharedReceivers"]) > 0,
                      eligible=screen["eligibleSlots"] > 0 and screen["sceneBlocked"] == 0,
                      proposals=proposed > 0)
        frame = dict(tick=tick, checks=checks, workDifferences=work, counterDifferences=counts,
                     hardware=a, trial=b, delta=delta, screen=screen, error=error,
                     proposedFraction=proposed / screen["attempted"],
                     physicalRayReductionFraction=-delta["physicalRays"] / a["physicalRays"],
                     sameDrawPlanHash=x["drawPlanHash"] == y["drawPlanHash"],
                     sameObjectHash=x["executedObjectIdHash"] == y["executedObjectIdHash"])
        if previous is not None:
            frame["temporal"] = audit.residual(previous, diff)
        previous = diff
        if arm == VERIFY:
            frame["outcomeFractions"] = {k: screen[k] / proposed if proposed else None for k in OUTCOMES}
            checks.update(transportExact=not counts, rgb8Exact=error["differentPixels"] == 0,
                          fullHardware=screen["reused"] == 0 and screen["hardwareFirst"] == screen["attempted"],
                          agreement=proposed > 0 and 100 * screen["matched"] >= MIN_PERCENT * proposed)
        else:
            checks.update(firstRaysSaved=0 < screen["reused"] == -delta["hardwareFirst"],
                          fewerPhysicalRays=delta["physicalRays"] < 0, rgb8Tolerance=error["passed"])
        frame["passed"] = all(checks.values())
        frames.append(frame)
    return dict(reference=CONTROL, trial=arm, inputDifferences=issues, frames=frames,
                passed=all(frame["passed"] for frame in frames))


def coverage(verify, trace):
    # The hardware comparison is meaningful for trace only on the same
    # observed workload and proposal count. No per-pixel correspondence is available.
    rows = []
    for tick, x, y in zip(audit.TICKS, verify["frames"], trace["frames"], strict=True):
        expect(x, tick=tick)
        expect(y, tick=tick)
        a, b = x["sceneGI"]["sampling"]["screen"], y["sceneGI"]["sampling"]["screen"]
        fields = audit.differences(a, b, ("eligibleSlots", "sceneBlocked", "attempted", "proposed"))
        rows.append(dict(tick=tick, differences=fields, verified=a["proposed"], reused=b["reused"],
                         passed=not fields and a["proposed"] == b["reused"]))
    return rows


def collect(result):
    prefix, api = result["prefix"], result["backend"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid capture prefix")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    context = result["product"] = product(prefix, api, ledger)
    runs, pairs = result["observations"], result["comparisons"]
    for arm in FLAGS:
        run = f"{prefix}-window-{arm}-{api}"
        try:
            runs[arm] = capture(run, api, arm, ledger, context)
        except BAD_EVIDENCE as exc:
            result["errors"].append(f"{run}: {type(exc).__name__}: {exc}")
    for arm in (VERIFY, TRACE):
        if CONTROL in runs and arm in runs:
            try:
                pairs[arm] = compare(runs[CONTROL], runs[arm], arm)
            except BAD_EVIDENCE as exc:
                result["errors"].append(f"{CONTROL}/{arm}: {type(exc).__name__}: {exc}")
    if VERIFY in runs and TRACE in runs:
        result["coverage"] = coverage(runs[VERIFY], runs[TRACE])
    if result["errors"]:
        return
    require(product(prefix, api, ledger) == context, "Archive changed during audit")
    result["evidenceComplete"] = True
    result["sameWork"] = (all(f["checks"]["matchedInputs"] for p in pairs.values() for f in p["frames"])
                          and all(f["passed"] for f in result["coverage"]))
    result["reproducible"] = all(all(f["checks"][key] for key in
        ("matchedInputs", "nonEmptyReadbacks", "transportExact", "rgb8Exact")) for f in pairs[VERIFY]["frames"])
    result["qualityPassed"] = (result["sameWork"] and pairs[TRACE]["passed"] and
        all(all(value for key, value in f["checks"].items() if key not in ("rgb8Exact", "transportExact"))
            for f in pairs[VERIFY]["frames"]))
    result["passed"] = result["qualityPassed"] and result["reproducible"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--backend", required=True, choices=scene.APIS)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeFirstHit.v1", prefix=args.prefix, backend=args.backend,
                  passed=False, evidenceComplete=False, sameWork=False, reproducible=False, qualityPassed=False,
                  visualApproval=False, performanceQualification=False, observations={}, comparisons={},
                  coverage=[], errors=[], limits=dict(minimumMatchedPercent=MIN_PERCENT, perFrame=True,
                  verifyDifferentPixels=0, verifyCounterDifferences=0, traceRGB8=audit.LIMITS, largeChannelAbove=32),
                  scope="Gorge 898–900, diffuse alpha + shared 1 spp. First differing category per proposal. "
                        "Only verify compares with the hardware first hit. Trace replaces an opaque first ray. "
                        "Control has no transmission count. Draw plan hashes are process-local. Matching work and "
                        "counts cannot establish identical attachments or candidate pixels. Unmatched comparisons "
                        "are descriptive only. No timing, visual approval or long-term stability conclusion.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for error in result["errors"]:
        print(error)
    for arm, pair in result["comparisons"].items():
        print(arm, pair["inputDifferences"], [(f["tick"], [k for k, v in f["checks"].items() if not v])
                                             for f in pair["frames"]])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

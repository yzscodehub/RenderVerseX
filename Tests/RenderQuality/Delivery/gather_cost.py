"""Replay one archived DX12 control/gather motion pair per showcase scene."""
import argparse
import json
from pathlib import Path
import re

import gorge_gather as gather
import gorge_sampling_cost as timing
import matrix
import scene_recording_cost as recording
import scene_transport as scene
import transport_cost as cost
from analyze_temporal_window import validate_gi_owners, validate_scene_counters, validate_split_readiness
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint

FLAGS = {"control": 1, "gather": 65}
COUNT = 300


def check_launch(launch, config, name, arm, folder, fixed):
    camera = matrix.camera_for(name, True)
    expect(launch, executable=str(scene.EXE), shaderRoot=str(recording.SHADERS), camera=camera,
           sceneGISamplingFlags=FLAGS[arm], measuredTickRange=[61, 360])
    env = launch["environment"]
    require(set(env) == {"RVX_SHOWCASE_PREPARE_AHEAD", "RVX_SHOWCASE_SETUP_TIMING", "RVX_SHOWCASE_WORKER_OBSERVATION",
                         "RVX_VALIDATION_RUN_ID", "RVX_VALIDATION_PRESET", "RVX_VALIDATION_SOURCE_COMMIT"},
            "Unexpected timing environment")
    expect(env, RVX_SHOWCASE_WORKER_OBSERVATION="", RVX_SHOWCASE_PREPARE_AHEAD="0", RVX_SHOWCASE_SETUP_TIMING="0")
    matrix.check_fixed_time(config, fixed)
    sampling = f"scene-gi-sampling={FLAGS[arm]}"
    parts = config.split("|")
    require([v for v in parts if v.startswith(("scene-gi", "room-"))] ==
            ["scene-gi=diffuse", "scene-gi-samples=1", sampling], "Wrong GI fingerprint")
    options = ["--scene-gi-mask", "alpha"] + (["--scene-gi-gather"] if arm == "gather" else [])
    args = launch["arguments"]
    i = args.index("--scene-gi")
    require(args[i:i+4+len(options)] == ["--scene-gi", "diffuse", "--scene-gi-samples", "1", *options]
            and args[args.index("--ready-timeout-ms")+1] == "600000", "Incorrect sampling or timeout")
    normalized = cost.benchmark_options(launch, config)
    del normalized["arguments"][i:i+len(options)]
    matrix.check_args(normalized, name, "dx12", "realtime", recording.SHADERS, folder/"sample.json", camera)
    return [v for v in parts if v != sampling]


def summary_for(feature, base, name, arm):
    label = base.name
    task, = (t for t in feature["verification"] if t["id"] == label)
    record, = (r for r in feature["evidence"] if r["verificationId"] == label)
    path = base/"summary.json"
    expect(task, required=True, expectedArtifact=path.relative_to(scene.ROOT).as_posix())
    expect(record, command=task["command"], artifact=task["expectedArtifact"])
    command = (f"& ./Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId {label} "
               f"-BuildDir build/win_x64_release -Preset win_x64_release -Backend dx12 -Scenes {name} "
               "-ShowcaseProfile realtime -Pipeline deferred -RenderPath direct -View hero -BorderlessWindow -PythonExe ")
    suffix = " -Motion -SceneGI diffuse -SceneGISamples 1 -SceneGIComparisonRound -SceneGIMask alpha"
    require(re.fullmatch(re.escape(command) + r"[^\s|;&]+" +
                         re.escape(suffix + (" -SceneGIGather" if arm == "gather" else "")), task["command"]),
            "Wrong registered timing command")
    pin = checksum(record["artifactSha256"], label)
    summary = parse(checked_bytes(path, pin))
    matrix.tails.validate_summary(summary)
    timing.check_policy(summary, record, "dx12")
    expect(summary, **matrix.COMMON, runId=label, motion=True, cameras={name: matrix.camera_for(name, True)},
           showcaseProfile="realtime", extent=[2560, 1440], warmupFrames=60, measuredFrames=COUNT,
           measuredTickRange=[61, 360], pipeline="deferred", prepareAhead=False, workerObservation="",
           deferredInstancing=False, sceneGI="diffuse", sceneGISamples=1, sceneGISamplingFlags=FLAGS[arm],
           sceneGIDiagnosticReadbackBytesPerFrame=192 if arm == "gather" else 128)
    require(not set(summary).intersection(("queueMode", "shaderRootOverride", "readyLimits")), "Diagnostic mode")
    return summary, pin, record["exitCode"]


def endpoint(sample, run, series, commit, arm):
    name, proof = run["scene"], run["sceneGI"]
    asset, lights, tables, _ = scene.SCENES[name]
    gorge = name == "rainfall-gorge"
    last = series["rows"][-1]
    seq = uint(last, "sourceFrameSequence", minimum=360)
    matrix.check_last_frame(run, sample, last)
    expect(sample, visualContractReceipt=None, screenshotPath="", diagnostics=False, assetId=asset, assetLoaded=True)
    expect(sample["readiness"], waitRequested=True, ready=True, minimumFrames=300, maximumFrames=2400, timeoutMs=600000)
    d = sample["renderDiagnostics"]
    receipt = d["sceneGIExecutionReceipt"]
    expect(receipt, schemaVersion=13, backend="dx12", quality="high", requestedRecipe="deferred",
           resolvedRecipe="deferred", available=True, graphComposed=True, executionSucceeded=True,
           presented=True, succeeded=True, diagnostic="")
    expect(receipt["build"], sourceCommit=commit, preset=matrix.PRESET)
    revision = uint(d, "engineRequiredSceneRevision", minimum=1)
    expect(receipt["frameIdentity"], frameSequence=seq, surfaceGeneration=series["surfaceGeneration"], sceneRevision=revision)
    expect(receipt["viewIdentity"], role="main", subViewIndex=0, cameraEntityPacked=uint(d, "activeCameraIdentity", minimum=1))
    draws = last["work"]["opaqueDraws"]
    expect(d, renderSceneRequiredRevision=revision, renderSceneFrameSequence=seq, engineRequiredSceneFrameSequence=seq,
           renderPolicyReportFrameSequence=seq, materialUsedFallback=False, renderPolicySelectedTier="Direct",
           renderPolicyExecutedTier="Direct", renderPolicyTierFallbackReason="None", renderPolicyExecutionStatus="Completed",
           opaqueExecutionCompleted=True, opaqueExecutedDrawCountAvailable=True, gpuDrivenOpaqueDirectDrawCount=draws,
           gpuDrivenEnabled=False, renderSceneObjectCount=tables[0], renderSceneLightCount=sum(lights),
           renderSceneValueLightCount=sum(lights), sceneGIRequest="diffuse", sceneGISamples=1, textureIBLEnabled=True,
           diffuseGIRequested=True, diffuseGICompleted=True, diffuseGIFrameSequence=seq, diffuseGIHistoryFrameSequence=seq,
           diffuseGIHistoryCommitted=True, diffuseGIHistorySampled=not gorge, diffuseGIInvalidSamples=0,
           diffuseGIFailureMask=0, litReflectionRays=0, sceneGISamplingFlags=FLAGS[arm], **dict.fromkeys(scene.history.NO_LOSS, 0))
    packets = receipt["deferredOpaque"]
    expect(packets, available=True, status="completed")
    executed = uint(packets, "executedPacketCount", minimum=1)
    require(executed <= min(draws, uint(packets, "plannedPacketCount")), "Invalid deferred packet count")
    plan = receipt["lighting"]
    expect(plan, csmExecutionReady=bool(lights[0]), iblExecutionReady=True, pointLightRequestedCount=lights[1],
           pointLightAdmittedCount=lights[1], spotLightRequestedCount=lights[2], spotLightAdmittedCount=lights[2],
           pointLightOverflowCount=0, spotLightOverflowCount=0)
    require(bool(uint(plan, "primaryDirectionalLightId")) == bool(lights[0]), "Wrong sun selection")
    exposure = scene.check_history(receipt, d, seq)
    trace = d.get("presentedSSRTrace")
    require(("presentedSSRTrace" in d) == (not gorge), "Incorrect SSR route")
    if not gorge:
        expect(trace, frameSequence=seq, presented=True, graphExecutionFinalized=True, executed=True, hiZBuilt=True,
               traceScheduled=True, hiZMipCount=12, hiZPassCount=12, tracePassCount=1, resolvePassCount=1)
    expect(proof, frameSequence=seq, mode="diffuse", samples=1, diffuseGIFeatureId=13,
           rays=uint(d, "diffuseGIRays", 32, minimum=1), hits=uint(d, "diffuseGIHits", 32), reflectedRays=0,
           historySampled=d["diffuseGIHistorySampled"], historyCommitted=True, lighting=plan, exposureStateContentHash=exposure,
           sceneGI=d["sceneGI"], presentedSSRTrace=trace, sceneGISamplingFlags=FLAGS[arm])
    if arm == "gather":
        expect(proof, transmissionSegments=uint(d, "diffuseGITransmissionSegments", 32))
    else:
        require("diffuseGITransmissionSegments" not in d and "transmissionSegments" not in proof, "Control has gather data")
    gi = dict(proof, featureId=13, requested=True, completed=True, historyFrameSequence=seq, invalidSamples=0, failureMask=0)
    for stats in (d["sceneGI"], proof["sceneGI"]):
        validate_scene_counters(stats, gi, seq, "diffuse", 1, sampling_flags=FLAGS[arm])
        expect(stats, tablesReused=not gorge, **dict(zip(scene.TABLES, tables, strict=True)),
               **dict(zip(scene.LIGHTS, lights, strict=True)))
    validate_gi_owners(receipt["features"], proof, ssr_mips=0 if gorge else 12, gather=arm == "gather")
    raster = {}
    for row, (owner, phase) in zip(receipt["features"], scene.history.SPLIT, strict=True):
        names = row["graphPassNames"]
        expect(row, featureId=owner, phase=phase, requirement="required", graphPassCount=len(names),
               executedGraphPassCount=len(names), contractCompletedWithoutGraphWork=not names)
        validate_split_readiness(row)
        if owner != 13:
            raster[owner] = names
    route = "showcase-tour"
    if gorge:
        route = timing.optical.event.route(sample)
        expect(route, chunks=64, cumulativeMeshLODSwitches=75)
        require(abs(route["elapsedSeconds"] - 6) < .001, "Wrong Gorge endpoint")
    post = receipt["postProcess"]
    stable = dict(route=route, view=receipt["viewIdentity"], profile=uint(receipt, "profileHash", minimum=1),
                  jitter=post["currentJitterPixels"], previousJitter=post["previousJitterPixels"],
                  exposureMode=post["exposureMode"], receivers=stats["receivers"], lightContentKey=stats["lightContentKey"],
                  deferredPackets=executed, raster=raster, **{k: uint(d, k) for k in (
                      *gather.first.RASTER_WORK, *scene.history.STAGED, *scene.history.EXECUTED)})
    row = dict(sceneGI=stats, diffuseGI=gi)
    physical = gather.physical(row)
    if arm == "gather":
        physical.update(gather.coverage(row))
    state = dict(frameSequence=seq, sceneRevision=revision, sceneLightStateHash=uint(plan, "sceneLightStateHash", minimum=1),
                 lightingPlanIdentity=uint(plan, "lightingPlanIdentity", minimum=1), exposureStateContentHash=exposure,
                 transparentOrderHash=uint(d, "transparentOrderHash"))
    return stable, state, physical


def measure(summary, run, run_id, rows):
    metrics = recording.metrics(rows)
    actual = matrix.timings(summary, run, run_id, rows)
    uint(run["timings"], "p99PresentIntervalNs", minimum=1)
    matrix.tails.summarize_intervals_ns(sorted(r["presentIntervalNs"] for r in rows), run, True)
    present = metrics["presentInterval"]
    return dict(meanFps=actual["meanFps"], presentMs=dict(p50=present["median"], p95=present["p95"],
                p99=present["p99"], max=present["max"]), overBudgetFrames=actual["overBudgetFrames"],
                totalPresentIntervalNs=actual["totalPresentIntervalNs"], intervalCount=len(rows),
                gpuMs=metrics["gpu"], cpuActiveEstimateMs=metrics["activeProxy"])


def read_run(feature, label, name, arm, archive, info):
    root = scene.BUILD/"ShowcasePerformance"/label
    summary, pin, code = summary_for(feature, root, name, arm)
    inventory, fixture, fixed, package, catalog = recording.check_inputs(summary, archive, info, name)
    run, = summary["runs"]
    run_id, identity, rows = matrix.tails.read_run(root, summary, run)
    folder = root/run["artifacts"]
    require({p.name for p in root.iterdir()} == {"summary.json", folder.name}
            and {p.name for p in folder.iterdir()} == cost.FILES, "Unexpected file inventory")
    cost.proof_files(folder, run)
    pins = run["evidenceSha256"]
    launch, sample, series = (parse(checked_bytes(folder/file, pins[file]))
                              for file in ("launch.json", "sample.json", "frames.json"))
    expect(launch, shaderFixtureSha256=summary["shaderFixtureSha256"]["dx12"])
    matrix.check_device(run["device"])
    config = check_launch(launch, identity[0][3], name, arm, folder, fixed)
    interval = matrix.check_time(launch)
    expect(sample["assessment"], enabled=True, reportPath=str(folder/"assessment.json"))
    assets = scene.history.check_assets(sample, package)
    require(set(assets) == {a["id"] for a in catalog["assets"]}, "Wrong asset closure")
    keys = []
    for item in sample["assets"]:
        c = item["observedContentIdentity"]
        keys.append(f"{item['kind']}:{item['id']}@cooked-artifact:self-contained-artifact:sha256:"
                    f"{c['digest']}:bytes={c['byteCount']}:files=1")
    require(identity[0][4] == "rvx-asset-set-v1|"+"|".join(sorted(keys)) and identity[0][5] == "windows-x64",
            "Invalid asset or host fingerprint")
    for key, value in dict(sourceCommit=summary["sourceCommit"], engineBuild=identity[0][1], device=run["device"],
                           shaderInventorySha256=inventory, shaderFixtureSha256=fixture).items():
        require(info.setdefault(key, value) == value, "Mixed timing inputs: " + key)
    metrics = measure(summary, run, run_id, rows)
    work = timing.workloads(rows)
    paths = cost.path_messages(checked_bytes(folder/"stdout.log", pins["stdout.log"]).decode("utf8", "replace"),
                               rows[0]["sourceFrameSequence"], rows[-1]["sourceFrameSequence"])
    require(not paths["reportedTruncations"], "Observed truncated paths")
    stable, state, physical = endpoint(sample, run, series, summary["sourceCommit"], arm)
    stable.update(configuration=config, camera=run["camera"], sampleRevision=identity[0][0],
                  memoryQuerySupported=rows[0]["memoryQuerySupported"], assetSet=identity[0][4])
    entry = dict(label=label, runId=run_id, summarySha256=pin, evidenceSha256=pins, samplingFlags=FLAGS[arm],
                 runnerExitCode=code, nativeExitCode=launch["exitCode"], meetsBudget=run["meetsBudget"],
                 budgetMissReasons=run["budgetMissReasons"], timedInterval=[t.isoformat() for t in interval],
                 workloadSha256=digest(json.dumps(work, sort_keys=True, separators=(",", ":")).encode()),
                 endpoint=stable, observedState=state, finalSceneGI=physical, **metrics)
    return entry, work, interval


def compare(control, trial, left, right):
    require(set(left) == set(right) == set(range(61, 361)), "Incomplete workload ticks")
    changes = timing.workload_changes(left, right)
    endpoint = timing.changes(control["endpoint"], trial["endpoint"])
    return dict(matched=not (changes or endpoint), changedTickCount=len(changes), changedTicks=changes,
                endpointDifferences=endpoint, fpsDelta=trial["meanFps"]-control["meanFps"],
                observedStateDifferences=timing.changes(control["observedState"], trial["observedState"]))


def collect(prefix, report):
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid prefix")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    archive, info = recording.archive(prefix, ledger, feature)
    expect(info, verification=prefix+"-input-archive")
    report["archive"] = info
    intervals = []
    for name in matrix.PACKAGES:
        pair = report["scenes"][name] = {}
        work = {}
        for arm in FLAGS:
            label = f"{prefix}-motion-{arm}-{name}"
            try:
                entry, work[arm], interval = read_run(feature, label, name, arm, archive, info)
                pair[arm] = entry
                intervals.append(interval)
                report["intervalCount"] += entry["intervalCount"]
                if not entry["meetsBudget"]:
                    report["budgetMisses"].append(label)
            except Exception as exc:
                report["errors"].append(f"{label}: {type(exc).__name__}: {exc}")
        if len(pair) == 2:
            pair["comparison"] = compare(pair["control"], pair["gather"], work["control"], work["gather"])
    matrix.validate_intervals(intervals)
    require(not report["errors"] and len(intervals) == 8 and report["intervalCount"] == 2400, "Incomplete timing evidence")
    report["evidenceComplete"] = True
    report["allObservedRoundsMeetBudget"] = not report["budgetMisses"]
    report["evidenceMatched"] = all(pair["comparison"]["matched"] for pair in report["scenes"].values())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    report = dict(schema="RVX.GatherCost.v1", prefix=args.prefix, performanceQualification=False, visualApproval=False,
                  evidenceComplete=False, evidenceMatched=False, intervalCount=0, budgetMisses=[], scenes={}, errors=[],
                  scope="DX12 normal queue. One control and gather run per scene at 2560x1440, ticks 61-360. "
                        "Matching covers inputs, per-tick submission and raster work, and final receiver content. "
                        "GI counters describe only tick 360. Process-local state is listed separately. "
                        "GPU time covers the entire frame. Active CPU estimates subtract acquisition and Present "
                        "from accepted time. Present P50 is the median and tails are nearest rank.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(args.prefix, report)
        except Exception as exc:
            report["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(report, out, indent=2, allow_nan=False)
        out.write("\n")
    print("Evidence matched:", report["evidenceMatched"], "budget misses:", len(report["budgetMisses"]))
    if not report["evidenceMatched"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

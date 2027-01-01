"""Replay registered adaptive motion clocks and independent GraphicsOnly GI profiles."""
import argparse
import json
import math
from pathlib import Path
import re

import adaptive_capture as capture
import gather_cost as motion
import gather_schedule as schedule
import gorge_first_hit as first
import gorge_sampling as audit
import gorge_sampling_cost as timing
import matrix
import scene_recording_cost as recording
import scene_transport as scene
import screen_programs as programs
import summarize_showcase_gpu as gpu
import transport_cost as cost
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint


BASE, OBSERVE, REUSE = capture.BASE, capture.OBSERVE, capture.REUSE
MOTION = {"gather": BASE, "adaptive": REUSE}
PROFILE = (BASE, OBSERVE, REUSE)
GPU_FILES = {"launch.json", "sample.json", "gpu-passes.json", "gpu-summary.json", "stdout.log", "stderr.log"}
RASTER = dict(directOpaqueDraws="gpuDrivenOpaqueDirectDrawCount", indirectOpaqueBatches="gpuDrivenOpaqueIndirectBatchCount",
              indirectSourcePackets="gpuDrivenOpaqueSubmittedSourcePacketCount", visibleObjects="visibleObjectCount",
              directionalShadowDraws="directionalShadowDrawCount", localShadowDraws="localShadowCasterDrawCount")


def registered_programs(prefix, ledger, info):
    label = prefix + "-programs"
    path = scene.ROOT / "build/RVXBatch01" / (label + ".json")
    proof, pin = audit.registered(path, ledger, label)
    expect(proof, schema="RVX.ScreenGIPrograms.v1", variant="adaptive", passed=True, errors=[])
    expect(proof["after"], host=info["programSha256"], index=info["indexSha256"])
    # Rebuild both 165 -> 170 comparisons from the pinned shader containers.
    replay = dict(platforms={})
    programs.collect("gi56seal", prefix, replay, "adaptive")
    expect(proof, **replay)
    require(set(proof["platforms"]) == {"DX12", "Vulkan"}, "Wrong program backends")
    for record in proof["platforms"].values():
        expect(record, existingPrograms=165, existingRuntimeIdentitiesIdentical=True, existingPayloadsIdentical=True)
        require(len(record["runtimeIdentities"]) == 165 and len(record["added"]) == 5, "Wrong adaptive inventory")
    return dict(verification=label, sha256=pin, before=proof["before"], after=proof["after"],
                programCounts={api: len(p["runtimeIdentities"]) + len(p["added"])
                               for api, p in replay["platforms"].items()})


def check_mode(record, arm):
    require(arm in PROFILE, "Unknown adaptive cost arm")
    expect(record, sceneGISamplingFlags=capture.FLAGS[arm])
    require(not {"sceneGISurfaceMode", "sceneGIRadianceMode"}.intersection(record), "Unexpected cache mode")
    if arm == BASE:
        require("sceneGIAdaptiveMode" not in record, "Adaptive metadata on gather")
    else:
        expect(record, sceneGIAdaptiveMode=capture.MODES[arm])


def ready_frame_limit(label, name, api, arm, profiled):
    """Only the repeated Bistro GraphicsOnly cohort extends the asset-loading allowance."""
    if re.fullmatch(r"(?:time(?:uv|vis)?56p|timevis56q)-(?:a1|b1|b2|a2)-profile-bistro-showcase-(?:dx12|vulkan)", label):
        require(profiled and name == "bistro-showcase" and arm == BASE and
                api in scene.APIS and label.endswith("-"+api), "Wrong extended readiness role")
        return 10000
    return 2400


def command(feature, label, name, api, arm, profiled):
    task, = (t for t in feature["verification"] if t["id"] == label)
    require(arm in (PROFILE if profiled else MOTION.values()), "Observe cannot be a motion clock")
    start = (f"& ./Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId {label} "
             f"-BuildDir build/win_x64_release -Preset win_x64_release -Backend {api} -Scenes {name} "
             "-ShowcaseProfile realtime -Pipeline deferred -RenderPath direct -View hero -BorderlessWindow -PythonExe ")
    end = (" -SceneGI diffuse -SceneGISamples 1 -TraceGpuPasses" if profiled else
           " -Motion -SceneGI diffuse -SceneGISamples 1 -SceneGIComparisonRound")
    end += " -SceneGIMask alpha -SceneGIGather"
    if arm != BASE:
        end += " -SceneGIAdaptive " + capture.MODES[arm]
    if ready_frame_limit(label, name, api, arm, profiled) == 10000:
        end += " -GpuReadyMaxFrames 10000"
    require(re.fullmatch(re.escape(start) + r"[^\s|;&]+" + re.escape(end), task["command"]),
            "Wrong registered timing command")
    return task


def motion_configuration(launch, config, name, arm, folder, fixed):
    check_mode(launch, arm)
    if arm == BASE:
        return motion.check_launch(launch, config, name, "gather", folder, fixed)
    require(arm == REUSE, "Only adaptive reuse can be timed on the normal queue")
    matrix.check_fixed_time(config, fixed)
    parts = config.split("|")
    tokens = ["scene-gi=diffuse", "scene-gi-samples=1", "scene-gi-sampling=577", "scene-gi-adaptive=reuse"]
    require([v for v in parts if v.startswith(("scene-gi", "room-"))] == tokens and
            parts[parts.index(tokens[0]):parts.index(tokens[0])+4] == tokens, "Wrong adaptive fingerprint")
    camera = matrix.camera_for(name, True)
    expect(launch, executable=str(scene.EXE), shaderRoot=str(recording.SHADERS), camera=camera, measuredTickRange=[61, 360])
    env = launch["environment"]
    expect(env, RVX_SHOWCASE_WORKER_OBSERVATION="", RVX_SHOWCASE_PREPARE_AHEAD="0", RVX_SHOWCASE_SETUP_TIMING="0")
    require(set(env) == {"RVX_SHOWCASE_PREPARE_AHEAD", "RVX_SHOWCASE_SETUP_TIMING", "RVX_SHOWCASE_WORKER_OBSERVATION",
                         "RVX_VALIDATION_RUN_ID", "RVX_VALIDATION_PRESET", "RVX_VALIDATION_SOURCE_COMMIT"},
            "Unexpected timing environment")
    options = ["--scene-gi-mask", "alpha", "--scene-gi-gather", "--scene-gi-adaptive", "reuse"]
    args = launch["arguments"]
    i = args.index("--scene-gi")
    require(args[i:i+4+len(options)] == ["--scene-gi", "diffuse", "--scene-gi-samples", "1", *options] and
            args[args.index("--ready-timeout-ms")+1] == "600000", "Wrong adaptive timing launch")
    normalized = cost.benchmark_options(launch, config)
    del normalized["arguments"][i:i+len(options)]
    matrix.check_args(normalized, name, "dx12", "realtime", recording.SHADERS, folder/"sample.json", camera)
    return [v for v in parts if v not in tokens[2:]]


def summary_for(feature, root, name, api, arm, profiled):
    label, path = root.name, root/"summary.json"
    task = command(feature, label, name, api, arm, profiled)
    record, = (e for e in feature["evidence"] if e["verificationId"] == label)
    expect(task, required=True, expectedArtifact=path.relative_to(scene.ROOT).as_posix())
    expect(record, command=task["command"], artifact=task["expectedArtifact"])
    pin = checksum(record["artifactSha256"], label)
    summary = parse(checked_bytes(path, pin))
    check_mode(summary, arm)
    camera = matrix.camera_for(name, not profiled)
    expect(summary, **matrix.COMMON, runId=label, motion=not profiled, cameras={name: camera},
           showcaseProfile="realtime", extent=[2560, 1440], warmupFrames=60, measuredFrames=300, pairs=1,
           pipeline="deferred", prepareAhead=False, traceSetup=False, workerObservation="", backends=[api],
           deferredInstancing=False, sceneGI="diffuse", sceneGISamples=1,
           sceneGIDiagnosticReadbackBytesPerFrame=192 if arm == BASE else 320)
    if profiled:
        expect(record, result="passed", exitCode=0)
        expect(summary, schema="RVX.ShowcaseGpuPassStudy", diagnosticOnly=True, queueMode="GraphicsOnly",
               evaluatesRealtimeBudget=False, shaderRootOverride=False, passed=True, errors=[],
               readyLimits=dict(maxFrames=ready_frame_limit(label, name, api, arm, profiled), timeoutMs=600000))
    else:
        matrix.tails.validate_summary(summary)
        timing.check_policy(summary, record, api)
        expect(summary, measuredTickRange=[61, 360])
        require(not set(summary).intersection(("queueMode", "shaderRootOverride", "readyLimits")), "Diagnostic mode")
    run, = summary["runs"]
    folder = f"{name}-pair-1-{api}"
    expect(run, artifacts=folder, scene=name, backend=api, executedTier="Direct", camera=camera)
    if profiled or "runId" in run:
        expect(run, runId=label+"-"+folder)
    matrix.check_device(run["device"])
    return summary, run, pin, record["exitCode"]


def check_timing_log(raw):
    require(b"RVX_GI_ADAPTIVE_" not in raw and b"RVX_GI_QUAD_" not in raw,
            "Capture-only GI evidence in timing log")


def artifacts(root, run, profiled):
    folder = root / run["artifacts"]
    files = GPU_FILES if profiled else cost.FILES
    pins = run["evidenceSha256"]
    require(set(pins) == files and {p.name for p in root.iterdir()} == {"summary.json", folder.name} and
            {p.name for p in folder.iterdir()} == files, "Unexpected timing file inventory")
    if profiled:
        for file, key in (("launch.json", "launchSha256"), ("sample.json", "reportSha256"),
                          ("gpu-passes.json", "passReportSha256"), ("gpu-summary.json", "passSummarySha256")):
            require(checksum(pins[file], file) == checksum(run[key], key), "Conflicting profile digests")
        matrix.check_log(folder/"stdout.log")
        matrix.check_log(folder/"stderr.log", require_adapter=False)
    else:
        cost.proof_files(folder, run)
    records = {file: checked_bytes(folder/file, pin) for file, pin in pins.items()}
    for file in ("stdout.log", "stderr.log"):
        check_timing_log(records[file])
    return folder, records


def endpoint(sample, run, arm, commit, seq, identity, *, motion_run):
    name, api, proof = run["scene"], run["backend"], run["sceneGI"]
    asset, lights, tables, _ = scene.SCENES[name]
    gorge = name == audit.NAME
    reset = gorge and motion_run
    expect(sample, schemaId="RVX.SampleReport", validationRunId=run["runId"], sampleName=name,
           requestedBackend=api, backend=api, quality="high", requestedRenderPath="direct", actualRenderPath="direct",
           showcaseProfile="realtime", width=2560, height=1440, fallbackReasons=[], visualContractReceipt=None,
           screenshotPath="", diagnostics=False, assetId=asset, assetLoaded=True, submittedFrameSequence=seq,
           presentedFrameSequence=seq, **{"pass": True})
    expect(sample["readiness"], waitRequested=True, ready=True, minimumFrames=300 if motion_run else 24,
           maximumFrames=2400, timeoutMs=600000)
    expect(sample["runtimeComposition"], cookedShaderProvider=True, qualifiedCookedShaderProvider=True,
           sourceShaderFallbackEnabled=False, cookedShaderRoot=str(recording.SHADERS.parent / scene.history.BACKENDS[api]))
    d = sample["renderDiagnostics"]
    for doc in (d, proof):
        check_mode(doc, arm)
    receipt = d["sceneGIExecutionReceipt"]
    expect(receipt, schemaVersion=13, backend=api, quality="high", requestedRecipe="deferred",
           resolvedRecipe="deferred", available=True, graphComposed=True, executionSucceeded=True,
           presented=True, succeeded=True, diagnostic="")
    expect(receipt["build"], sourceCommit=commit, preset=matrix.PRESET)
    revision = uint(d, "engineRequiredSceneRevision", minimum=1)
    expect(receipt["frameIdentity"], frameSequence=seq, sceneRevision=revision, **identity)
    expect(receipt["viewIdentity"], role="main", subViewIndex=0, cameraEntityPacked=uint(d, "activeCameraIdentity", minimum=1))
    expect(d, renderSceneRequiredRevision=revision, completedPresentedFrameSequence=seq,
           renderSceneFrameSequence=seq, engineRequiredSceneFrameSequence=seq, renderPolicyReportFrameSequence=seq,
           materialUsedFallback=False, renderPolicySelectedTier="Direct", renderPolicyExecutedTier="Direct",
           renderPolicyTierFallbackReason="None", renderPolicyExecutionStatus="Completed", opaqueExecutionCompleted=True,
           opaqueExecutedDrawCountAvailable=True, gpuDrivenEnabled=False, renderSceneObjectCount=tables[0],
           renderSceneLightCount=sum(lights), renderSceneValueLightCount=sum(lights), sceneGIRequest="diffuse",
           sceneGISamples=1, textureIBLEnabled=True, diffuseGIRequested=True, diffuseGICompleted=True,
           diffuseGIFrameSequence=seq, diffuseGIHistoryFrameSequence=seq, diffuseGIHistoryCommitted=True,
           diffuseGIHistorySampled=not reset, diffuseGIInvalidSamples=0, diffuseGIFailureMask=0, litReflectionRays=0,
           **dict.fromkeys(scene.history.NO_LOSS, 0))
    draws = uint(d, "opaqueExecutedDrawCount", minimum=1)
    expect(d, gpuDrivenOpaqueDirectDrawCount=draws)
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
           transmissionSegments=uint(d, "diffuseGITransmissionSegments", 32),
           historySampled=d["diffuseGIHistorySampled"], historyCommitted=True, lighting=plan,
           exposureStateContentHash=exposure, sceneGI=d["sceneGI"], presentedSSRTrace=trace)
    gi = dict(proof, featureId=13, requested=True, completed=True, historyFrameSequence=seq, invalidSamples=0, failureMask=0)
    for stats in (d["sceneGI"], proof["sceneGI"]):
        audit.temporal.validate_scene_counters(stats, gi, seq, "diffuse", 1, sampling_flags=capture.FLAGS[arm],
                                               adaptive_mode=capture.MODES.get(arm))
        expect(stats, tablesReused=not reset, **dict(zip(scene.TABLES, tables, strict=True)),
               **dict(zip(scene.LIGHTS, lights, strict=True)))
    audit.temporal.validate_gi_owners(receipt["features"], proof, ssr_mips=0 if gorge else 12, gather=True)
    raster = {}
    for row, (owner, phase) in zip(receipt["features"], scene.history.SPLIT, strict=True):
        names = row["graphPassNames"]
        expect(row, featureId=owner, phase=phase, requirement="required", graphPassCount=len(names),
               executedGraphPassCount=len(names), contractCompletedWithoutGraphWork=not names)
        audit.temporal.validate_split_readiness(row)
        if owner != 13:
            raster[str(owner)] = names
    route = run["camera"]["mode"]
    if reset:
        route = audit.event.route(sample)
        expect(route, chunks=64, cumulativeMeshLODSwitches=75)
        require(abs(route["elapsedSeconds"] - 6) < .001, "Wrong Gorge motion endpoint")
    post = receipt["postProcess"]
    stable = dict(route=route, camera=run["camera"], profile=uint(receipt, "profileHash", minimum=1),
                  jitter=post["currentJitterPixels"], previousJitter=post["previousJitterPixels"],
                  exposureMode=post["exposureMode"], receivers=stats["receivers"], lightContentKey=stats["lightContentKey"],
                  deferredPackets=executed, raster=raster, **{k: uint(d, k) for k in (
                      *first.RASTER_WORK, *scene.history.STAGED, *scene.history.EXECUTED)})
    state = dict(frameSequence=seq, sceneRevision=revision, view=receipt["viewIdentity"],
                 sceneLightStateHash=uint(plan, "sceneLightStateHash", minimum=1),
                 lightingPlanIdentity=uint(plan, "lightingPlanIdentity", minimum=1), exposureStateContentHash=exposure,
                 transparentOrderHash=uint(d, "transparentOrderHash"))
    if not motion_run:
        stable["lighting"] = {k:v for k,v in plan.items() if k != "lightingPlanIdentity"}
    work = capture.work(dict(sceneGI=stats, diffuseGI=gi))
    if arm in capture.MODES:
        work["adaptive"] = stats["sampling"]["adaptive"]
    return dict(endpoint=stable, observedState=state, finalSceneGI=work)


def read_motion(feature, label, name, arm, archive, info):
    root = scene.BUILD / "ShowcasePerformance" / label
    summary, run, pin, code = summary_for(feature, root, name, "dx12", arm, False)
    inventory, fixture, fixed, package, catalog = recording.check_inputs(summary, archive, info, name)
    run_id, identity, rows = matrix.tails.read_run(root, summary, run)
    folder, files = artifacts(root, run, False)
    launch, sample, series = (parse(files[k]) for k in ("launch.json", "sample.json", "frames.json"))
    expect(launch, shaderFixtureSha256=fixture, shaderInventorySha256=inventory.upper())
    config = motion_configuration(launch, identity[0][3], name, arm, folder, fixed)
    expect(sample["assessment"], enabled=True, reportPath=str(folder/"assessment.json"))
    assets = scene.history.check_assets(sample, package)
    require(set(assets) == {a["id"] for a in catalog["assets"]}, "Wrong asset closure")
    keys = []
    for item in sample["assets"]:
        content = item["observedContentIdentity"]
        keys.append(f"{item['kind']}:{item['id']}@cooked-artifact:self-contained-artifact:sha256:"
                    f"{content['digest']}:bytes={content['byteCount']}:files=1")
    require(identity[0][4] == "rvx-asset-set-v1|"+"|".join(sorted(keys)) and identity[0][5] == "windows-x64",
            "Invalid asset or host fingerprint")
    metrics = motion.measure(summary, run, run_id, rows)
    matrix.check_last_frame(run, sample, rows[-1])
    end = endpoint(sample, dict(run, runId=run_id), arm, summary["sourceCommit"], rows[-1]["sourceFrameSequence"],
                   dict(surfaceGeneration=series["surfaceGeneration"]), motion_run=True)
    end["endpoint"].update(configuration=config, sampleRevision=identity[0][0], assetSet=identity[0][4],
                           shaderInventorySha256=inventory, shaderFixtureSha256=fixture,
                           memoryQuerySupported=rows[0]["memoryQuerySupported"], engineBuild=identity[0][1])
    paths = cost.path_messages(files["stdout.log"].decode("utf8", "replace"), rows[0]["sourceFrameSequence"],
                               rows[-1]["sourceFrameSequence"])
    require(not paths["reportedTruncations"], "Truncated paths during motion")
    entry = dict(label=label, runId=run_id, summarySha256=pin, evidenceSha256=run["evidenceSha256"],
                 sourceCommit=summary["sourceCommit"], device=run["device"], samplingFlags=capture.FLAGS[arm],
                 runnerExitCode=code, nativeExitCode=launch["exitCode"], meetsBudget=run["meetsBudget"],
                 budgetMissReasons=run["budgetMissReasons"], diagnosticBytes=summary["sceneGIDiagnosticReadbackBytesPerFrame"],
                 **end, **metrics)
    return entry, timing.workloads(rows), matrix.check_time(launch)


def check_gpu_inputs(summary, launch, sample, product, api):
    folder = Path(product["archive"]) / Path(product["shaderRoot"]).relative_to(scene.BUILD)
    inventory = checksum(summary["shaderInventoryHashes"][api], "inventory")
    proof = scene.history.check_shaders(dict(shaders=summary["shaderHashes"][api], cookedShaderRoot=str(folder),
                                        shaderFixtureSha256=summary["shaderFixtureSha256"][api]), folder,
                                        dict(inventorySha256=inventory), False)
    require(proof == product["shaderFixtureSha256"] and
            checksum(summary["executableSha256"], "host") == product["executableSha256"], "Profile program drift")
    expect(launch, executable=str(scene.EXE), shaderRoot=product["shaderRoot"],
           shaderInventorySha256=inventory.upper(), shaderFixtureSha256=proof,
           executableSha256=summary["executableSha256"], catalogSha256=product["catalogSha256"].upper(),
           manifestSha256=product["manifestSha256"].upper())
    expect(summary, catalogs={audit.NAME:dict(root=product["package"], path=product["catalog"],
           sha256=launch["catalogSha256"], manifest=product["manifest"], manifestSha256=launch["manifestSha256"])})
    matrix.asset_location(sample, product["catalog"], declared_root=product["package"], manifest=product["manifest"])
    require(sorted(scene.history.check_assets(sample, Path(product["package"]))) == product["assetIds"],
            "Incomplete profile assets")
    require("--borderless-window" in launch["arguments"], "Missing borderless profile")


def check_profile_history(frames, adaptive):
    source = uint(adaptive, "sourceFrame")
    if source:
        require(len(frames) >= 2, "Missing preceding adaptive GPU presentation")
        previous, final = frames[-2:]
        expect(previous, sourceFrameSequence=source, sceneRevision=uint(final, "sceneRevision", minimum=1))
        expect(final, sourceFrameSequence=source+1)


def read_profile(prefix, api, arm, product, ledger, feature):
    label = f"{prefix}-profile-{arm}-{api}"
    root = scene.BUILD / "ShowcaseGpuPasses" / label
    summary, run, pin, _ = summary_for(feature, root, audit.NAME, api, arm, True)
    folder, files = artifacts(root, run, True)
    raw, detail, launch, sample = (parse(files[k]) for k in
                                    ("gpu-passes.json", "gpu-summary.json", "launch.json", "sample.json"))
    for doc in (launch, raw, detail):
        check_mode(doc, arm)
    check_gpu_inputs(summary, launch, sample, product, api)
    # The old schedule reader understands the unchanged v2 baseline only.
    # Adaptive arms use the current v5-aware pass validator on the actual bytes.
    if arm == BASE:
        original = schedule.profile(prefix, api, BASE, product, ledger)
        expect(original, summarySha256=pin, timing=detail["sceneGITimings"])
    else:
        require(gpu.summarize(files["gpu-passes.json"]) == detail, "Changed GPU pass summary")
    gpu.validate_scene_gi_launch(detail, launch, folder/"gpu-passes.json")
    expect(detail, runId=run["runId"], backend=api, sample=audit.NAME, view="hero", pipeline="deferred",
           quality="high", renderPath="direct", showcaseProfile="realtime", width=2560, height=1440,
           queueMode="GraphicsOnly", warmupFrames=60, measuredFrames=300, fixedNumerator=1, fixedDenominator=60,
           sceneGI="diffuse", sceneGISamples=1, seed=product["fixedTime"]["deterministicSeed"], startTick=24,
           sourceCommit=summary["sourceCommit"], manifestSha256=product["manifestSha256"], sceneGITimings=run["sceneGITimings"])
    expect(run, measuredTickRange=[85, 384], device=detail["adapterName"]+"|"+detail["driverVersion"])
    phases = detail["sceneGITimings"]
    expect(phases["total"], measured=True, executionsPerFrame=9)
    for key in ("trace", "total", "terminal"):
        require(0 < phases[key]["p50Ms"] <= phases[key]["p95Ms"] and math.isfinite(phases[key]["p95Ms"]),
                "Invalid GPU timing")
    passes = {p["passName"]: p for p in detail["passes"] if p["passName"] in capture.gather.ORDER}
    require(len(passes) == 9, "Incomplete GI pass inventory")
    last = raw["frames"][-1]
    seq = uint(last, "sourceFrameSequence", minimum=1)
    expect(sample["renderDiagnostics"], engineRequiredSceneRevision=last["sceneRevision"],
           **{field: last[key] for key, field in RASTER.items()})
    expect(sample["assessment"], enabled=False)
    end = endpoint(sample, run, arm, summary["sourceCommit"], seq,
                   {k:last[k] for k in ("surfaceGeneration", "configurationRevision")}, motion_run=False)
    if arm in capture.MODES:
        check_profile_history(raw["frames"], end["finalSceneGI"]["adaptive"])
    end["endpoint"].update({k:detail[k] for k in ("osBuild", "capabilityHash", "timestampFrequency", "seed",
                                                  "passSchemaHash", "manifestSha256")})
    end["endpoint"].update(shaderInventorySha256=launch["shaderInventorySha256"],
                           shaderFixtureSha256=launch["shaderFixtureSha256"])
    work = {frame["sampleIndex"]: {k: frame[k] for k in gpu.COUNTERS} for frame in raw["frames"]}
    require(not cost.path_messages(files["stdout.log"].decode("utf8", "replace"), detail["firstSourceFrameSequence"],
                                   seq)["reportedTruncations"], "Truncated profile paths")
    entry = dict(label=label, runId=run["runId"], summarySha256=pin, evidenceSha256=run["evidenceSha256"],
                 sourceCommit=summary["sourceCommit"], device=run["device"], samplingFlags=capture.FLAGS[arm],
                 diagnosticBytes=summary["sceneGIDiagnosticReadbackBytesPerFrame"], timing=phases, passes=passes, **end)
    return entry, work, matrix.check_time(launch)


def physical_delta(left, right):
    """Only the last presentation has transport counters. Retain every discrepancy."""
    plan = ("receivers", "activeProbes", "probeDirections", "plannedProbes", "plannedReceivers", "fallbackReceivers",
            "plannedFallback", "gatheredReceivers", "resolvedFallback", "segmentLimit", "width", "height",
            "dispatchWidth", "dispatchHeight")
    changes = timing.changes({k:left[k] for k in plan}, {k:right[k] for k in plan})
    a, b = left.get("adaptive"), right.get("adaptive")
    skipped = 2 * b["sharedQuads"]
    checks, drop = capture.saving_checks(left, right, skipped)
    if not skipped:
        checks = dict(physicalWorkExact=not any(drop.values()))
    if a:
        def decisions(table):
            return {k:v for k,v in table.items() if k not in ("sourceFrame", "mode", "physicalFallback", "sharedQuads")}
        changes.update(timing.changes(decisions(a), decisions(b)))
        checks["sameGuideAvailability"] = bool(a["sourceFrame"]) == bool(b["sourceFrame"])
    checks["tracedReceiverDelta"] = left["tracedReceivers"] - right["tracedReceivers"] == skipped
    checks["sharedReceiverDelta"] = right["sharedReceivers"] - left["sharedReceivers"] == skipped
    return dict(matched=not changes and all(checks.values()), checks=checks, planDifferences=changes,
                guideAvailable=bool(b["sourceFrame"]), skippedDirections=skipped, drop=drop)


def compare_profiles(left, right, before, after):
    require(before.keys() == after.keys() == set(range(300)), "Incomplete profile workloads")
    changes = timing.workload_changes(before, after)
    endpoint_drift = timing.changes(left["endpoint"], right["endpoint"])
    physical = physical_delta(left["finalSceneGI"], right["finalSceneGI"])
    def delta(key):
        return {p: right["timing"][key][p] - left["timing"][key][p] for p in ("p50Ms", "p95Ms")}
    return dict(matched=not (changes or endpoint_drift) and physical["matched"], finalWork=physical,
                changedFrames=changes, endpointDifferences=endpoint_drift,
                observedStateDifferences=timing.changes(left["observedState"], right["observedState"]),
                elapsedDelta={k:delta(k) for k in ("selection", "trace", "gather", "total", "terminal")})


def finish(report):
    scenes, profiles = report["scenes"], report["profiles"]
    complete = (not report["errors"] and scenes.keys() == matrix.PACKAGES.keys() and
                profiles.keys() == set(scene.APIS) and report["intervalCount"] == 2400 and
                report["profileFrameCount"] == 1800 and all("comparison" in item for item in scenes.values()) and
                all(len(item.get("comparisons", {})) == 3 for item in profiles.values()))
    report["evidenceComplete"] = complete
    report["evidenceMatched"] = (complete and all(item["comparison"]["matched"] for item in scenes.values()) and
                                 all(c["matched"] for item in profiles.values() for c in item["comparisons"].values()))
    report["allObservedRoundsMeetBudget"] = complete and not report["budgetMisses"]
    report["reuseExercised"] = complete and all(item[REUSE]["finalSceneGI"]["adaptive"]["sharedQuads"] > 0
                                                 for item in profiles.values())
    report["passed"] = report["evidenceMatched"] and report["allObservedRoundsMeetBudget"] and report["reuseExercised"]


def collect(prefix, report):
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid prefix")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    archive, info = recording.archive(prefix, ledger, feature)
    expect(info, verification=prefix+"-input-archive")
    report["archive"] = info
    try:
        report["programs"] = registered_programs(prefix, ledger, info)
    except first.BAD_EVIDENCE as exc:
        report["errors"].append(f"Programs: {exc}")
    intervals, devices, commits = [], {}, set()

    def accept(entry, work, interval, api):
        entry["timedInterval"] = [t.isoformat() for t in interval]
        entry["workloadSha256"] = digest(json.dumps(work, sort_keys=True, separators=(",", ":")).encode())
        intervals.append(interval)
        commits.add(entry["sourceCommit"])
        devices.setdefault(api, set()).add(entry["device"])

    for name in matrix.PACKAGES:
        pair = report["scenes"][name] = {}
        work = {}
        for key, arm in MOTION.items():
            label = f"{prefix}-motion-{key}-{name}"
            try:
                entry, work[key], interval = read_motion(feature, label, name, arm, archive, info)
                pair[key] = entry
                accept(entry, work[key], interval, "dx12")
                report["intervalCount"] += entry["intervalCount"]
                if not entry["meetsBudget"]:
                    report["budgetMisses"].append(label)
            except first.BAD_EVIDENCE as exc:
                report["errors"].append(f"{label}: {type(exc).__name__}: {exc}")
        if len(pair) == 2:
            left, right = pair["gather"], pair["adaptive"]
            comparison = motion.compare(left, right, work["gather"], work["adaptive"])
            physical = physical_delta(left["finalSceneGI"], right["finalSceneGI"])
            comparison.update(finalWork=physical, matched=comparison["matched"] and physical["matched"],
                              presentP95DeltaMs=right["presentMs"]["p95"]-left["presentMs"]["p95"])
            pair["comparison"] = comparison

    for api in scene.APIS:
        group = report["profiles"][api] = {}
        work = {}
        product = first.product(prefix, api, ledger)
        expect(product, archiveSha256=info["indexSha256"], executableSha256=info["programSha256"])
        for arm in PROFILE:
            try:
                entry, work[arm], interval = read_profile(prefix, api, arm, product, ledger, feature)
                group[arm] = entry
                accept(entry, work[arm], interval, api)
                report["profileFrameCount"] += len(work[arm])
            except first.BAD_EVIDENCE as exc:
                report["errors"].append(f"{api} {arm}: {type(exc).__name__}: {exc}")
        comparisons = group["comparisons"] = {}
        for left, right in ((BASE, OBSERVE), (OBSERVE, REUSE), (BASE, REUSE)):
            if left in group and right in group:
                comparisons[left+"-to-"+right] = compare_profiles(group[left], group[right], work[left], work[right])
    matrix.validate_intervals(intervals)
    require(len(commits) == 1 and all(len(values) == 1 for values in devices.values()), "Mixed builds or devices")
    require(recording.archive(prefix, ledger, feature)[1] == info, "Archive changed during audit")
    finish(report)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.AdaptiveCost.v1", prefix=args.prefix, passed=False, evidenceComplete=False,
                  evidenceMatched=False, performanceQualification=False, visualApproval=False, scenes={}, profiles={},
                  intervalCount=0, profileFrameCount=0, budgetMisses=[], errors=[],
                  scope="Four single DX12 motion pairs, ticks 61–360. Independent fixed Gorge GraphicsOnly GPU "
                        "diagnostics on two APIs. Physical counters cover only the last presentation. "
                        "Timing deltas are trial minus reference. Work drops are reference minus trial.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(args.prefix, result)
        except first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    print("Complete", result["evidenceComplete"], "matched", result["evidenceMatched"],
          "budget misses", len(result["budgetMisses"]), "errors", result["errors"])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

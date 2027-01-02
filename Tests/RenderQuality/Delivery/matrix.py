"""Audit four-scene Release baselines. A complete measurement may miss its budget."""

import argparse
from datetime import datetime, timedelta
import json
import math
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "Samples/RenderVerseSamples/Tools"))
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "Scripts"))
from render_evidence import load_index, read_index
import analyze_frame_tails as tails
from diagnose_showcase import checksum, digest, parse
from showcase_asset_identity import asset_location
from summarize_showcase_gpu import require, text, uint


PACKAGES = {"authored-living-room": "AuthoredLivingRoomCooked", "bistro-showcase": "BistroCooked",
            "roadside-station": "RoadsideStationCooked", "rainfall-gorge": "RainfallGorgeCooked"}
GPU = "NVIDIA GeForce RTX 4070 Ti"
HEADER = b"P6\n2560 1440\n255\n"
PRESET = "win_x64_release"
COMMON = dict(configuration="Release", preset=PRESET, schemaVersion=1, renderPath="direct", view="hero")
UNPINNED = object()


def expect(obj, **fields):
    for key, value in fields.items():
        actual = obj[key]
        require(type(actual) is type(value) and actual == value, f"Unexpected {key}: {str(actual)[:120]}")


def checked_bytes(path, expected=UNPINNED):
    require(path.resolve(strict=True) == path, f"Redirected artifact: {path}")
    raw = path.read_bytes()
    if expected is not UNPINNED:
        require(digest(raw) == checksum(expected, path.name), f"SHA-256 mismatch: {path}")
    return raw


def check_log(path, *, require_adapter=True):
    raw = checked_bytes(path)
    log = raw.decode("utf-8-sig", errors="replace")
    selected = re.findall(r"Selected GPU: ([^\r\n]+)", log)
    if require_adapter or selected:
        require(set(selected) == {GPU}, f"Unexpected selected device in {path}")
    error = re.search(r"\[(?:error|critical|fatal|corruption)\]|\b(?:Validation|D3D12|DXGI|Runtime) Error\b"
                      r"|\b(?:VK_ERROR_|DXGI_ERROR_)\w+|\bD3D12 CORRUPTION\b", log, re.I)
    require(not error, f"Errors in {path}")
    return digest(raw)


def check_args(launch, scene, api, profile, shader, report, camera, image=None, *, budget_mib=None):
    args = launch["arguments"]
    expected = {"sample": scene, "backend": api, "pipeline": "deferred", "render-path": "direct",
                "view": camera["view"], "showcase-profile": profile, "quality": "high", "width": "2560",
                "height": "1440", "report": str(report), "cooked-shader-root": str(shader),
                "smoke": None, "wait-ready": None, "ready-max-frames": "2400"}
    if budget_mib is not None:
        require(type(budget_mib) is int and 0 < budget_mib <= 0xffffffff, "Invalid work budget")
        expected["render-budget-mib"] = str(budget_mib)
    if image:
        expected.update({"frames": "120", "capture-tick": "120", "fixed-delta": "0.0166666666666667",
                         "diagnostics": None, "validation": None, "screenshot": str(image)})
    else:
        expected.update({"frames": "300", "no-validation": None, "assessment-profile": "benchmark",
                         "assessment-report": str(report.parent / "assessment.json"),
                         "benchmark-frame-series": str(report.parent / "frames.json")})
    if camera["showcaseTour"]:
        expected["showcase-tour"] = None
    if "--borderless-window" in args:
        expected["borderless-window"] = None
    timeout = args[args.index("--ready-timeout-ms") + 1]
    require(str(timeout).isdigit() and int(timeout) > 0, "Invalid readiness timeout")
    if image:
        expect(launch, readyTimeoutMs=int(timeout))
    expected["ready-timeout-ms"] = timeout
    index = 0
    while index < len(args):
        flag = args[index]
        require(flag.startswith("--") and flag[2:] in expected, f"Unexpected or repeated option {flag}")
        value = expected.pop(flag[2:])
        index += 1
        if value is not None:
            require(args[index] == value, f"Wrong {flag}")
            index += 1
    require(not expected, f"Missing options {list(expected)}")


def execution(report, scene, profile):
    """Only claim what the final presented sample actually records."""
    d = report["renderDiagnostics"]
    frame = uint(report, "presentedFrameSequence", minimum=1)
    expect(d, renderPolicyExecutionStatus="Completed", renderPolicySelectedTier="Direct",
           renderPolicyExecutedTier="Direct", renderPolicyTierFallbackReason="None",
           opaqueExecutionCompleted=True, opaqueExecutedDrawCountAvailable=True,
           gpuDrivenOpaqueDirectDrawCount=uint(d, "opaqueExecutedDrawCount", minimum=1),
           gpuDrivenEnabled=False, gpuDrivenOpaqueIndirectBatchCount=0, gpuDrivenOpaqueSubmittedSourcePacketCount=0)
    ao, post = d["ambientOcclusionActualExecution"], d["postProcessActualExecution"]
    for observed in (ao, post):
        expect(observed, presentedFrameAligned=True, receiptFrameSequence=frame,
               executionReceiptSucceeded=True, fallbackUsed=False)
    expect(ao, executed=True, lightingConsumerExecuted=True, outputPublished=True,
           lightingAOFieldContentHash=uint(ao, "aoFieldContentHash", minimum=1))
    expect(post, taaExecuted=True)
    room = scene == "authored-living-room"
    ray = room and profile == "cinematic"
    expect(d, diffuseGIRequested=ray, diffuseGICompleted=ray, diffuseGIInvalidSamples=0)
    rays = uint(d, "diffuseGIRays")
    hits = uint(d, "diffuseGIHits")
    reflections = uint(d, "litReflectionRays")
    if ray:
        expect(d, diffuseGIFrameSequence=frame, diffuseGIHistoryFrameSequence=frame,
               diffuseGIHistorySampled=True, diffuseGIHistoryCommitted=True)
        require(0 < hits <= rays and reflections > 0, "Missing room ray evidence")
    else:
        require(rays == hits == reflections == 0, "Unexpected ray evidence")
    local = d.get("localIrradiance")
    if room and not ray:
        expect(local, requested=True, inputsReady=True, executedFrame=frame, presentedFrame=frame)
        require("LocalDiffuseIrradiance" in report["enabledFeatures"], "Missing room irradiance")
    return dict(presentedFrame=frame, enabledFeatures=report["enabledFeatures"],
                unsupportedFeatures=report["unsupportedFeatures"], fallbackReasons=report["fallbackReasons"],
                fallbackDiagnostics={k: v for k, v in d.items() if "fallback" in k.lower()},
                executedTier=d["renderPolicyExecutedTier"], opaqueDraws=d["opaqueExecutedDrawCount"],
                aoConsumed=ao["lightingConsumerExecuted"], taaExecuted=post["taaExecuted"],
                roomDiffuseGICompleted=ray, diffuseGIRays=rays, diffuseGIHits=hits,
                litReflectionRays=reflections, localIrradiance=local, textureIBL=d["textureIBLEnabled"],
                virtualGeometryEvidence=None, dynamicGIEvidence=None, specularReconstructionEvidence=None)


def camera_for(scene, motion):
    gorge = motion and scene == "rainfall-gorge"
    return dict(view="walkthrough" if gorge else "hero",
                mode="gorge-walkthrough" if gorge else "showcase-tour" if motion else "static",
                showcaseTour=motion and not gorge)


def validate_perf(summary, api, motion):
    tails.validate_summary(summary)
    cameras = {scene: camera_for(scene, motion) for scene in PACKAGES}
    expect(summary, **COMMON, backends=[api], motion=motion, cameras=cameras, showcaseProfile="realtime",
           extent=[2560, 1440], warmupFrames=60, measuredFrames=300, measuredTickRange=[61, 360],
           pairs=4, pipeline="deferred", prepareAhead=False, workerObservation="", deferredInstancing=False,
           evaluatesRealtimeBudget=True, minimumFps=60, frameBudgetMs=16.67)


def read_fixed_time(manifest, scene):
    entries = [s for s in manifest["samples"] if s["id"] == scene]
    require(len(entries) == 1, f"Missing or duplicate manifest entry for {scene}")
    fixed = entries[0]["fixedTime"]
    expect(fixed, numerator=1, denominator=60)
    uint(fixed, "deterministicSeed", bits=32, minimum=1)
    return fixed


def check_fixed_time(config, fixed):
    for key, value in [("fixed-time", f"{fixed['numerator']}/{fixed['denominator']}"),
                       ("deterministic-seed", str(fixed["deterministicSeed"]))]:
        fields = [token for token in config.split("|") if token.startswith(key + "=")]
        require(fields == [f"{key}={value}"], f"Unexpected {key} in timing fingerprint")


def timings(summary, run, run_id, rows):
    frames = tails.make_frames(summary, run, run_id, rows)
    supported = rows[0]["memoryQuerySupported"]
    require(type(supported) is bool, "Invalid memory capability")
    memory = []
    for row in rows:
        expect(row, memoryQuerySupported=supported)
        require(("deviceLocalMemory" in row) == (supported and row["sourceFrameSequence"] % 30 == 0),
                "Missing or extra memory sample")
        if "deviceLocalMemory" in row:
            memory.append(row["deviceLocalMemory"])
            uint(memory[-1], "budgetBytes", minimum=1)
        expect(row["submission"], directOpaqueDraws=uint(row["work"], "opaqueDraws", minimum=1),
               indirectOpaqueBatches=0, indirectSourcePackets=0)

    def stats(values):
        values = list(map(float, values))  # Producer aggregates [double[]], including byte counts.
        if not values:
            return None
        n = len(values)
        return dict(count=n, mean=sum(values) / n, p95=sorted(values)[math.ceil(.95*n)-1], max=max(values))

    cpu = {phase: stats(f["metrics"]["cpu"][phase] for f in frames) for phase in tails.CPU_PHASES}
    intervals_ns = sorted(row["presentIntervalNs"] for row in rows)
    count, total_ns = len(intervals_ns), sum(intervals_ns)
    p95_ns = intervals_ns[(95 * count + 99) // 100 - 1]
    present = dict(count=count, mean=total_ns / (count * 1e6), p95=p95_ns / 1e6, max=intervals_ns[-1] / 1e6)
    actual = dict(firstMeasuredFrame=rows[0]["sourceFrameSequence"], lastMeasuredFrame=rows[-1]["sourceFrameSequence"],
                  meanFps=(count * 1_000_000_000) / total_ns, presentReturnIntervalMs=present,
                  cpuAcceptedMs=cpu["accepted"], cpuPhaseMs=cpu,
                  gpuTerminalCriticalPathMs=stats(row["gpu"]["terminalCriticalPathMs"] for row in rows),
                  memoryQuerySupported=supported, memoryQueryMs=stats(uint(m, "queryNs") / 1e6 for m in memory),
                  deviceLocalUsageBytes=stats(uint(m, "usageBytes") for m in memory),
                  deviceLocalBudgetBytes=stats(m["budgetBytes"] for m in memory),
                  work={k: stats(row["work"][k] for row in rows) for k in (*tails.WORK_COUNTERS, "opaqueDraws")})

    def compare(expected, recorded, path):
        if isinstance(expected, dict):
            for key, value in expected.items():
                compare(value, recorded[key], path + "." + key)
        elif type(expected) is float:
            require(type(recorded) in (int, float) and math.isclose(expected, recorded, rel_tol=1e-12),
                    f"{path} differs from raw frames")
        else:
            require(type(expected) is type(recorded) and expected == recorded, f"Wrong {path}")

    compare(actual, run["timings"], run_id)
    tails.check_present_clock(run["timings"], total_ns, p95_ns)
    actual["totalPresentIntervalNs"] = total_ns
    actual["p95PresentIntervalNs"] = p95_ns
    actual["meetsMeanFps"] = count * 1_000_000_000 >= 60 * total_ns
    actual["meetsP95"] = p95_ns <= tails.FRAME_BUDGET_NS
    expect(run, meetsBudget=actual["meetsMeanFps"] and actual["meetsP95"])
    present["p99"] = intervals_ns[(99 * count + 99) // 100 - 1] / 1e6
    slowest = max(rows, key=lambda row: row["presentIntervalNs"])
    actual["slowestFrame"] = dict(tick=slowest["tick"], sourceFrameSequence=slowest["sourceFrameSequence"],
                                  presentIntervalMs=slowest["presentIntervalNs"] / 1e6,
                                  cpuAcceptedMs=slowest["cpuNs"]["accepted"] / 1e6,
                                  gpuTerminalCriticalPathMs=slowest["gpu"]["terminalCriticalPathMs"])
    actual["overBudgetFrames"] = sum(f["overBudget"] for f in frames)
    actual["sampledPeakDeviceLocalUsageBytes"] = max((m["usageBytes"] for m in memory), default=None)
    actual["memoryObservation"] = ("Device-local usage sampled every 30th source frame after Present."
                                   if supported else "Unavailable: device-local memory queries unsupported.")
    return actual


def check_last_frame(run, report, last):
    sequence = uint(last, "sourceFrameSequence", minimum=1)
    expect(report, submittedFrameSequence=sequence, presentedFrameSequence=sequence)
    d = report["renderDiagnostics"]
    expect(d, completedPresentedFrameSequence=sequence)
    for key in ("lastSubmittedFrameSequence", "lastPresentedFrameSequence"):
        expect(d[key], available=True, value=sequence)
    work = last["work"]
    expect(d, visibleObjectCount=uint(work, "visibleObjects"), opaqueExecutedDrawCount=uint(work, "opaqueDraws"),
           directionalShadowDrawCount=uint(work, "directionalShadowDraws"),
           localShadowCasterDrawCount=uint(work, "localShadowDraws"),
           gpuSceneAllocationBytes=uint(work, "gpuSceneAllocationBytes"),
           gpuSceneFrameUploadBytes=uint(work, "gpuSceneUploadBytes"))
    expect(run, executedTier="Direct", finalIndirectOpaqueBatches=0, finalOpaqueDraws=work["opaqueDraws"],
           finalVisibleObjects=work["visibleObjects"], finalGpuSceneAllocationBytes=work["gpuSceneAllocationBytes"],
           finalGpuSceneUploadBytes=work["gpuSceneUploadBytes"])


def check_time(launch):
    start, process, end = (datetime.fromisoformat(text(launch, key)) for key in
                           ("startedAtUtc", "processStartedAtUtc", "processExitedAtUtc"))
    elapsed = launch["elapsedMs"]
    require(all(t.utcoffset() == timedelta(0) for t in (start, process, end)) and start <= process < end
            and type(elapsed) in (int, float) and elapsed > 0
            and abs((end-process).total_seconds()*1000 - elapsed) < 1000, "Invalid process timing")
    return process, end


def validate_intervals(intervals):
    ordered = sorted(intervals)
    require(all(a[1] <= b[0] for a, b in zip(ordered, ordered[1:])), "Overlapping or repeated run times")


def check_device(device):
    adapter, _, driver = device.partition("|")
    require(adapter == GPU and driver.strip() and "driver-unavailable" not in driver, "Wrong GPU or missing driver")


def capture_set(study, api, profile):
    expect(study, **COMMON, schema="RVX.RealSceneStudy", backend=api, showcaseProfile=profile,
           probe="none", width=2560, height=1440, captureTick=120, roomGIView="beauty", visualApproval=False)
    results = study["results"]
    require(len(results) == len(PACKAGES) and {v["scene"] for v in results} == set(PACKAGES),
            "Missing or duplicate capture scene")
    for key in ("imageSha256", "reportSha256"):
        require(len({checksum(item[key], key) for item in results}) == len(results), f"Repeated {key}")
    return results


def check_inventory(root, capture_mode, api):
    if capture_mode:
        expected = {"study.json"} | {f"{scene}-deferred{suffix}" for scene in PACKAGES
                                    for suffix in (".ppm", ".json", "-launch.json", "-native.json")}
    else:
        expected = {"summary.json"} | {f"{scene}-pair-{pair}-{api}/{name}.json" for scene in PACKAGES
                                      for pair in range(1, 5) for name in ("sample", "assessment", "frames", "launch")}
    actual = {path.relative_to(root).as_posix() for path in root.rglob("*") if path.suffix.lower() in (".json", ".ppm")}
    require(actual == expected, f"Missing or unexpected artifacts in {root}: {sorted(actual ^ expected)[:4]}")


def capture(root, study, item, shader, catalog, fixed, *, budget_mib=None):
    scene, api, profile = item["scene"], study["backend"], study["showcaseProfile"]
    stem = f"{scene}-deferred"
    run_id = f"{study['runId']}-{stem}"
    report_path, image = root / (stem + ".json"), root / (stem + ".ppm")
    expect(item, runId=run_id, pipeline="deferred", report=str(report_path), catalog=catalog["path"],
           catalogSha256=catalog["sha256"], roomGI=scene == "authored-living-room" and profile == "cinematic")
    report = parse(checked_bytes(report_path, item["reportSha256"]))
    native = parse(checked_bytes(root / (stem + "-native.json"), item["nativeSha256"]))
    launch_data = checked_bytes(root / (stem + "-launch.json"))
    if "launchSha256" in item or "logSha256" in item:
        require(checksum(item["launchSha256"], "capture launch") == digest(launch_data),
                "Changed captured command")
        checked_bytes(root / (stem + ".log"), item["logSha256"])
    launch = parse(launch_data)
    expect(launch, runId=run_id, executableSha256=study["executableSha256"], exitCode=0)
    uint(launch, "processElapsedMs", minimum=1)
    check_args(launch, scene, api, profile, shader, report_path, camera_for(scene, False), image,
               budget_mib=budget_mib)
    image_data = checked_bytes(image, item["imageSha256"])
    require(image_data.startswith(HEADER) and len(image_data) == len(HEADER)+2560*1440*3, f"Invalid P6: {image}")
    expect(report, schemaId="RVX.SampleReport", sampleName=scene, validationRunId=run_id, width=2560,
           height=1440, quality="high", showcaseProfile=profile, backend=api, requestedBackend=api,
           actualRenderPath="direct", requestedRenderPath="direct", screenshotPath=str(image),
           fallbackReasons=[], **{"pass": True})
    require(report.get("showcaseTour", False) is False, "Unexpected tour")
    expect(report["readiness"], ready=True)
    expect(report["runtimeComposition"], cookedShaderRoot=str(shader), runtimeOnlyComposition=True,
           qualifiedCookedShaderProvider=True, sourceShaderFallbackEnabled=False, cookedResourcePolicy=True)
    asset_location(report, catalog["path"])
    d = report["renderDiagnostics"]
    expect(native, schemaVersion=1, available=True, readComplete=True, passed=True, warningCount=0,
           errorCount=0, corruptionCount=0)
    if api == "dx12":
        expect(native, schema="RVX.DX12DebugQueue", debugLayerEnabled=True, criticalMessagesVisible=True,
               discardedMessageCount=0)
    else:
        expect(native, schema="RVX.VulkanValidation", validationEnabled=True, messengerCreated=True,
               coverage="warning-error-through-instance-destruction", messageCount=0)
    expect(d, nativeValidationEnabled=True, nativeValidationAvailable=True, nativeValidationReadComplete=True,
           nativeValidationWarningCount=0, nativeValidationErrorCount=0, nativeValidationCorruptionCount=0)
    observed = execution(report, scene, profile)
    expect(item["submission"], tier="Direct", directOpaqueDraws=observed["opaqueDraws"], indirectOpaqueBatches=0,
           indirectOpaquePackets=0, executedOpaqueDraws=observed["opaqueDraws"])
    view = report["visualContractReceipt"]
    expect(item, deterministicSeed=fixed["deterministicSeed"])
    expect(view, satisfied=True, captureTick=120, captureCarryingFrameSequence=observed["presentedFrame"],
           manifestContentSha256=catalog["manifestSha256"].lower(), cameraBookmarkId="hero",
           fixedTimeNumerator=fixed["numerator"], fixedTimeDenominator=fixed["denominator"],
           deterministicSeed=uint(item, "deterministicSeed", minimum=1), requestedPipeline="deferred",
           observedPipeline="deferred", quality="high")
    receipt = view["renderExecutionReceipt"]
    expect(receipt, backend=api, requestedRecipe="deferred", resolvedRecipe="deferred", quality="high",
           available=True, graphComposed=True, executionSucceeded=True, presented=True, succeeded=True)
    expect(receipt["build"], sourceCommit=study["sourceCommit"], preset=PRESET)
    expect(receipt["frameIdentity"], frameSequence=observed["presentedFrame"],
           sceneRevision=view["captureSceneRevision"], surfaceGeneration=view["captureSurfaceGeneration"],
           configurationRevision=view["captureConfigurationRevision"])
    expect(receipt["viewIdentity"], role="main", subViewIndex=0, sceneRuntimeId=view["captureSceneRuntimeId"],
           cameraEntityPacked=view["captureCameraEntityPacked"])
    expect(receipt["lighting"], iblExecutionReady=True)
    expect(receipt["ambientOcclusion"], executed=True, lightingConsumerExecuted=True, fallbackUsed=False)
    expect(receipt["postProcess"], taaExecuted=True, fallbackUsed=False)
    passes = []
    for feature in receipt["features"]:
        expect(feature, fallbackUsed=False)
        if feature["selected"] is True:
            expect(feature["readiness"], executed=True)
            count = len(feature["graphPassNames"])
            expect(feature, graphPassCount=count, executedGraphPassCount=count)
            passes.extend(feature["graphPassNames"])
    require("GBufferPass" in passes and ("RayTracedDiffuseGI" in passes) == item["roomGI"],
            f"Unexpected executed geometry or GI passes for {run_id}")
    return dict(scene=scene, backend=api, profile=profile, runId=run_id, image=str(image),
                report=str(report_path), imageSha256=item["imageSha256"], reportSha256=item["reportSha256"],
                nativeSha256=item["nativeSha256"], launchSha256=digest(launch_data),
                logSha256=check_log(root / (stem + ".log")), executedPasses=passes, execution=observed)


def performance(root, summary, api, motion, shader, exe, bindings, intervals, fixed_times):
    validate_perf(summary, api, motion)
    errors, records = [], []
    for run in summary["runs"]:
        scene = run["scene"]
        run_id, identity, rows = tails.read_run(root, summary, run)
        directory = root / run["artifacts"]
        launch = tails.read_artifact(directory, "launch.json", run["launchSha256"])
        report = tails.read_artifact(directory, "sample.json", run["reportSha256"])
        expect(launch, executable=str(exe), shaderRoot=str(shader))
        check_args(launch, scene, api, "realtime", shader, directory / "sample.json", camera_for(scene, motion))
        intervals.append(check_time(launch))
        expect(report["assessment"], enabled=True, reportPath=str(directory / "assessment.json"))
        check_device(run["device"])
        check_fixed_time(identity[0][3], fixed_times[scene])
        for key, value in [(api, run["device"]), ("engineBuild", identity[0][1]), ((api, scene, motion), identity)]:
            require(bindings.setdefault(key, value) == value, f"Changed performance identity: {key}")
        if motion and scene == "rainfall-gorge":
            progress = [line for line in report["resourceDiagnostics"] if line.startswith("Gorge tour elapsed seconds=")]
            require(len(progress) == 1 and re.fullmatch(r"Gorge tour elapsed seconds=\d+(?:\.\d+)?", progress[0])
                    and float(progress[0].split("=")[1]) > 0, "Missing Gorge motion")
        observed = execution(report, scene, "realtime")
        check_last_frame(run, report, rows[-1])
        measured = timings(summary, run, run_id, rows)
        if not run["meetsBudget"]:
            errors.append(f"{run['artifacts']} missed the real-time FPS or P95 presentation budget.")
        records.append(dict(run, runId=run_id, motion=motion, timings=measured, execution=observed,
                            budgetRole="hard" if api == "dx12" else "reference",
                            budgetMissReasons=[name for name, failed in (
                                ("meanFps", not measured["meetsMeanFps"]),
                                ("presentP95", not measured["meetsP95"])) if failed],
                            processStartedAtUtc=launch["processStartedAtUtc"], elapsedMs=launch["elapsedMs"],
                            logSha256=check_log(directory / "stdout.log"),
                            stderrSha256=check_log(directory / "stderr.log", require_adapter=False)))
    expect(summary, errors=errors, passed=not errors)
    return records


def budgets(rounds):
    misses = [run["runId"] for run in rounds if not run["meetsBudget"]]
    by_api = {}
    for api in ("dx12", "vulkan"):
        group = [run for run in rounds if run["backend"] == api]
        require(len(group) == 32, f"Incomplete {api} rounds")
        failed = [run["runId"] for run in group if not run["meetsBudget"]]
        by_api[api] = dict(role="hard" if api == "dx12" else "reference", rounds=len(group),
                           allRoundsMeetBudget=not failed, budgetMisses=failed)
    return dict(budgetMisses=misses, allRoundsMeetBudget=not misses, budgetByBackend=by_api,
                dx12HardBudgetMet=by_api["dx12"]["allRoundsMeetBudget"])


def collect(build, prefix):
    require(re.fullmatch("[A-Za-z0-9-]+", prefix), "Invalid run prefix")
    build = build.resolve(strict=True)
    exe = build / "Samples/RenderVerseSamples/Release/RenderVerseSamplesCooked.exe"
    exe_hash = digest(checked_bytes(exe)).upper()
    catalogs, fixed_times = {}, {}
    for scene, package in PACKAGES.items():
        root = exe.parent / "Assets" / package
        catalog, manifest = root / "catalog.json", root / "renderverse-samples.json"
        manifest_raw = checked_bytes(manifest)
        fixed_times[scene] = read_fixed_time(parse(manifest_raw), scene)
        catalogs[scene] = dict(root=str(root), path=str(catalog), manifest=str(manifest),
                               sha256=digest(checked_bytes(catalog)).upper(),
                               manifestSha256=digest(manifest_raw).upper())
    captures, rounds, intervals = [], [], []
    studies, shaders, bindings = {}, {}, {}
    commit = None
    for api, folder in [("dx12", "DX12"), ("vulkan", "Vulkan")]:
        shader = build / "Tests/Fixtures/Gfx25CandidateShaders" / folder
        files = {str(f.relative_to(shader)): digest(checked_bytes(f)).upper()
                 for f in shader.rglob("*") if f.is_file()}
        require(files, f"Empty shader fixture: {shader}")
        for kind, mode in [("capture", "realtime"), ("capture", "cinematic"), ("perf", "static"), ("perf", "motion")]:
            capture_mode = kind == "capture"
            run_id = f"{prefix}-{kind}-{mode}-{api}"
            root = build / ("RealScene/Captures" if capture_mode else "ShowcasePerformance") / run_id
            raw = checked_bytes(root / ("study.json" if capture_mode else "summary.json"))
            check_inventory(root, capture_mode, api)
            studies[run_id] = digest(raw)
            study = parse(raw)
            commit = commit or study["sourceCommit"]
            require(re.fullmatch("[0-9a-f]{40}", commit), "Missing source revision")
            expect(study, runId=run_id, executableSha256=exe_hash, sourceCommit=commit)
            entries = study["shaders"] if capture_mode else study["shaderHashes"][api]
            require(len(entries) == len(files) and {v["path"]: v["sha256"] for v in entries} == files,
                    f"Shader inventory mismatch: {run_id}")
            fixture = study["shaderFixtureSha256"]
            fixture = checksum(fixture if capture_mode else fixture[api], "shader fixture")
            inventory = digest(json.dumps(entries, separators=(",", ":")).encode()).upper()
            identity = dict(fixtureSha256=fixture, inventorySha256=inventory)
            require(shaders.setdefault(api, identity) == identity, f"Changed shader fixture: {run_id}")
            if capture_mode:
                expect(study, cookedShaderRoot=str(shader))
                for item in capture_set(study, api, mode):
                    captures.append(capture(root, study, item, shader, catalogs[item["scene"]], fixed_times[item["scene"]]))
            else:
                expect(study, catalogs=catalogs, shaderInventoryHashes={api: inventory})
                rounds.extend(performance(root, study, api, mode == "motion", shader, exe, bindings, intervals, fixed_times))
    validate_intervals(intervals)
    return dict(schema="RVX.DeliveryBaseline", schemaVersion=1, prefix=prefix, build=str(build),
                sourceCommit=commit, executableSha256=exe_hash, engineBuild=bindings["engineBuild"],
                devices={api: bindings[api] for api in shaders}, catalogs=catalogs, shaders=shaders, fixedTimes=fixed_times,
                studySha256=studies, captures=captures, rounds=rounds, minimumFps=60, frameBudgetMs=16.67,
                **budgets(rounds), visualApproval=False, passed=True,
                scope="passed means complete baseline evidence only. No visual or product qualification. "
                      "Only DX12 has a hard timing threshold. Vulkan timings are reference measurements. "
                      "Execution describes the final presented frame. Null means no dedicated proof. "
                      "Room ray GI and local irradiance do not establish general dynamic GI.")


def write_output(path, result):
    data = json.dumps(result, indent=2, allow_nan=False) + "\n"
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("x", encoding="utf-8") as stream:
        stream.write(data)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        result = collect(args.build, args.prefix)
        write_output(args.output, result)
    except (OSError, ValueError, KeyError, TypeError, IndexError, AttributeError, OverflowError) as exc:
        parser.error(str(exc))
    print(f"{args.output}: {len(result['captures'])} captures, {len(result['rounds'])} rounds, "
          f"{len(result['budgetMisses'])} budget misses")

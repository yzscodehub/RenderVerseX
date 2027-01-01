"""Recompute sixteen four-process Cinematic Hero studies without assigning realtime budgets."""
import argparse
import json
import math
from pathlib import Path
import re
from statistics import median
import sys

# In an isolated staging tree the shared readers live in the enclosing checkout.
for _root in Path(__file__).resolve().parents:
    _delivery = _root/"Tests/RenderQuality/Delivery"
    if (_delivery/"cinematic_uhd.py").is_file():
        sys.path.insert(0, str(_delivery))
        break

import cinematic_uhd as uhd
import history_parity as history
import matrix
from matrix import checked_bytes, digest, expect, parse, require, uint
import scene_transport as scene
import transport_cost as cost


SIZES = {"qhd": (2560, 1440), "uhd": (3840, 2160)}
NAMES = dict(room="authored-living-room", station="roadside-station", gorge="rainfall-gorge", bistro="bistro-showcase")
PYTHON = "C:/Users/yinzs/.cache/codex-runtimes/codex-primary-runtime/dependencies/python/python.exe"
ROOT = scene.BUILD/"ShowcasePerformance"
TAILS = matrix.tails
KNOWN_ERRORS = (ValueError, TypeError, KeyError, OSError, IndexError, AttributeError, OverflowError)


def command(label, size, name, api):
    require(size in SIZES and name in NAMES.values() and api in scene.APIS, "Invalid Cinematic case")
    return (f"& ./Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId {label} "
            f"-BuildDir build/win_x64_release -Preset win_x64_release -Backend {api} -Scenes {name} "
            f"-ShowcaseProfile cinematic -Pipeline deferred -RenderPath direct -View hero -BorderlessWindow "
            f"-PythonExe {PYTHON} -SceneGI lit -SceneGISamples 2"+(" -CinematicUHD" if size == "uhd" else ""))


def same_fields(row, expected, scope):
    require(type(row) is dict and set(row) == set(expected.split()), "Unexpected or missing "+scope+" fields")


def device(value, api):
    matrix.check_device(value)
    driver = value.partition("|")[2]
    # DXGI supplies four words. Vulkan supplies labeled vendor properties and
    # optionally a nonzero raw uint32, never generic Vulkan API version fields.
    if api == "dx12":
        require(re.fullmatch(r"[0-9]+(?:\.[0-9]+){3}", driver) and
                0 < max(map(int, driver.split("."))) <= 65535, "Wrong DXGI driver fingerprint")
    else:
        parts = driver.split("; ")
        keys = ["driverName", "driverInfo", "rawDriverVersion"]
        fields = [p.partition("=")[0] for p in parts]
        require(api == "vulkan" and fields == [k for k in keys if k in fields] and
                all(p.partition("=")[2].strip() and "|" not in p for p in parts), "Wrong Vulkan driver fingerprint")
        if "rawDriverVersion" in fields:
            require(re.fullmatch(r"rawDriverVersion=0x[0-9a-f]{8}", parts[-1]) and int(parts[-1][-8:], 16) > 0,
                    "Invalid Vulkan raw driver version")


def check_summary(summary, label, size, name, api):
    same_fields(summary, "schema schemaVersion runId sourceCommit executableSha256 preset configuration showcaseProfile "
                "pipeline renderPath backends view motion prepareAhead cameras extent warmupFrames measuredFrames "
                "measuredTickRange sampleScope pairs traceSetup workerObservation deferredInstancing evaluatesRealtimeBudget "
                "presentClock memoryScope frameBudgetMs minimumFps runs errors shaderHashes shaderInventoryHashes catalogs "
                "shaderFixtureSha256 sceneGI sceneGISamples sceneGIDiagnosticReadbackBytesPerFrame sceneGIScope passed",
                "summary")
    require(TAILS.validate_summary(summary) is False, "Unexpected realtime verdict")
    expect(summary, **matrix.COMMON, runId=label, passed=True, errors=[], showcaseProfile="cinematic",
           sceneGI="lit", sceneGISamples=2, sceneGIDiagnosticReadbackBytesPerFrame=128, pipeline="deferred",
           backends=[api], cameras={name: matrix.camera_for(name, False)}, extent=list(SIZES[size]), motion=False,
           prepareAhead=False, workerObservation="", deferredInstancing=False, warmupFrames=60, measuredFrames=300,
           pairs=4, measuredTickRange=[61, 360], evaluatesRealtimeBudget=False, frameBudgetMs=None, minimumFps=None)
    for key in ("shaderHashes", "shaderInventoryHashes", "shaderFixtureSha256"):
        require(set(summary[key]) == {api}, "Wrong shader backend")
    require(set(summary["catalogs"]) == {name}, "Wrong catalog set")
    for pair, run in enumerate(summary["runs"], 1):
        same_fields(run, "scene pair backend pipeline renderPath executedTier finalIndirectOpaqueBatches device camera "
                    "measuredTickRange artifacts launchSha256 reportSha256 assessmentSha256 frameSeriesSha256 timings "
                    "finalVisibleObjects finalOpaqueDraws finalGpuSceneAllocationBytes finalGpuSceneUploadBytes meetsBudget "
                    "sceneGI evidenceSha256", "round")
        expect(run, scene=name, backend=api, pair=pair, executedTier="Direct", meetsBudget=None,
               artifacts=f"{name}-pair-{pair}-{api}", pipeline="deferred", renderPath="direct",
               camera=matrix.camera_for(name, False), measuredTickRange=[61, 360])
        device(run["device"], api)


def inputs(summary, name, api, host, baseline):
    catalog = baseline["catalogs"][name]
    expect(summary, catalogs={name: catalog}, sourceCommit=baseline["sourceCommit"],
           executableSha256=host["executableSha256"])
    package = scene.BIN/"Assets"/matrix.PACKAGES[name]
    expect(catalog, root=str(package), path=str(package/"catalog.json"), manifest=str(package/"renderverse-samples.json"))
    fixed = matrix.read_fixed_time(parse(checked_bytes(Path(catalog["manifest"]), catalog["manifestSha256"])), name)
    expect(baseline["fixedTimes"], **{name: fixed})
    ids = [a["id"] for a in parse(checked_bytes(Path(catalog["path"]), catalog["sha256"]))["assets"]]
    require(len(ids) == len(set(ids)) > 0, "Incomplete catalog")
    shader = scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders"/history.BACKENDS[api]
    inventory = summary["shaderInventoryHashes"][api]
    fixture = summary["shaderFixtureSha256"][api]
    proof = history.check_shaders(dict(cookedShaderRoot=str(shader), shaders=summary["shaderHashes"][api],
                                      shaderFixtureSha256=fixture), shader, dict(inventorySha256=inventory), False)
    require(fixture == proof, "Noncanonical shader fixture")
    return dict(shader=shader, inventory=inventory, fixture=fixture, package=package, assets=set(ids), fixed=fixed)


def expected_arguments(name, api, size, directory, shader):
    width, height = SIZES[size]
    return ["--sample", name, "--backend", api, "--pipeline", "deferred", "--showcase-profile", "cinematic",
            "--quality", "high", "--render-path", "direct", "--width", str(width), "--height", str(height),
            "--view", "hero", "--cooked-shader-root", str(shader), "--smoke", "--no-validation", "--wait-ready",
            "--report", str(directory/"sample.json"), "--ready-timeout-ms", "600000", "--ready-max-frames", "2400",
            "--frames", "300", "--assessment-profile", "benchmark", "--assessment-report", str(directory/"assessment.json"),
            "--benchmark-frame-series", str(directory/"frames.json"), "--scene-gi", "lit", "--scene-gi-samples", "2",
            "--borderless-window"]


def check_launch(launch, summary, name, api, size, directory, product):
    same_fields(launch, "executable executableSha256 scene backend camera showcaseProfile pipeline renderPath traceSetup "
                "measuredTickRange shaderRoot shaderInventorySha256 catalogSha256 manifestSha256 arguments environment "
                "startedAtUtc elapsedMs exitCode timedOut sceneGI sceneGISamples shaderFixtureSha256 processStartedAtUtc "
                "processExitedAtUtc", "launch")
    expect(launch, executable=str(scene.EXE), shaderRoot=str(product["shader"]), sceneGI="lit", sceneGISamples=2,
           shaderInventorySha256=product["inventory"], shaderFixtureSha256=product["fixture"],
           arguments=expected_arguments(name, api, size, directory, product["shader"]),
           environment=dict(RVX_SHOWCASE_PREPARE_AHEAD="0", RVX_SHOWCASE_SETUP_TIMING="0", RVX_SHOWCASE_WORKER_OBSERVATION="",
                            RVX_VALIDATION_RUN_ID=summary["runId"]+"-"+directory.name,
                            RVX_VALIDATION_SOURCE_COMMIT=summary["sourceCommit"], RVX_VALIDATION_PRESET=matrix.PRESET))
    return matrix.check_time(launch)


def fingerprint(assessment, report, launch, api, size, product):
    width, height = SIZES[size]
    fixed = product["fixed"]
    # ResolveInstancingMode disables Auto for Gorge's per-object deformation bindings.
    instancing = 0 if launch["scene"] == "rainfall-gorge" else 1
    expect(report["renderDiagnostics"], instancingRequestedMode="Auto" if instancing else "Disabled")
    config = (f"deferred|direct|high|{width}x{height}|instancing={instancing}|validation=off|scene-gi=lit|scene-gi-samples=2|"
              f"fixed-time=1/60|deterministic-seed={fixed['deterministicSeed']}|capture-tick=0|view=hero|"
              f"sample-manifest-v=1|sample-manifest-sha256={launch['manifestSha256'].lower()}|"
              "assessment-profile=benchmark|ready-timeout-ms=600000|ready-max-frames=2400")
    meta = assessment["metadata"]
    fp = meta["fingerprint"]
    expect(assessment["contract"], code="SAMPLE.FRAMEWORK", revision=fp["sampleRevision"])
    assets = history.check_assets(report, product["package"])
    require(set(assets) == product["assets"], "Cooked asset set differs from catalog")
    tokens = []
    values = {"assetContent.assetSetStatus": "verified", "profile": "benchmark", "readyTimeoutMs": "600000",
              "readyMaxFrames": "2400"}
    for a in report["assets"]:
        content = a["observedContentIdentity"]
        expect(content, domain="cooked-artifact", scope="self-contained-artifact", algorithm="sha256", fileCount=1)
        identity = f"cooked-artifact:self-contained-artifact:sha256:{content['digest']}:bytes={content['byteCount']}:files=1"
        tokens.append(f"{a['kind']}:{a['id']}@{identity}")
        key = f"assetContent.{a['kind']}.{a['id']}."
        values.update({key+"expected": identity, key+"observed": identity, key+"status": "verified"})
    expect(meta, values=values)
    expect(fp, renderConfiguration=config, assetSet="rvx-asset-set-v1|"+"|".join(sorted(tokens)),
           platform="windows-x64", backend=api)
    require(fp["sampleRevision"].endswith("+timing-v1") and
            re.fullmatch(r"[A-Z][a-z]{2} [ 0-3][0-9] [0-9]{4}T[0-9]{2}:[0-9]{2}:[0-9]{2}", fp["engineBuild"]),
            "Wrong host build or timing contract")
    device(fp["device"], api)
    return fp, assets


def stats(values):
    values = list(values)
    if not values:
        return None
    ordered = sorted(values)
    n = len(values)
    return dict(count=n, mean=sum(values)/n, p95=ordered[math.ceil(.95*n)-1], max=ordered[-1])


def verify_numbers(actual, recorded, path):
    if type(actual) is dict:
        require(type(recorded) is dict and actual.keys() == recorded.keys(), "Wrong measurement fields: "+path)
        for key, value in actual.items():
            verify_numbers(value, recorded[key], path+"."+key)
    elif type(actual) is float:
        require(type(recorded) in (int, float) and math.isfinite(recorded) and
                math.isclose(actual, recorded, rel_tol=1e-12, abs_tol=1e-12), "Wrong measurement: "+path)
    else:
        require(type(actual) is type(recorded) and actual == recorded, "Wrong value: "+path)


def measure(summary, run, run_id, rows):
    require(len(rows) == 300 and uint(rows[0], "sourceFrameSequence", minimum=61), "Missing measured window")
    frames = TAILS.make_frames(summary, run, run_id, rows)
    supported = rows[0]["memoryQuerySupported"]
    require(type(supported) is bool, "Invalid memory capability")
    visible, opaque, _ = scene.SCENES[run["scene"]][3]
    memory, ticks = [], []
    for row in rows:
        expect(row, memoryQuerySupported=supported)
        require(("deviceLocalMemory" in row) == (supported and row["sourceFrameSequence"] % 30 == 0),
                "Memory sample missing or at wrong source frame")
        if "deviceLocalMemory" in row:
            point = row["deviceLocalMemory"]
            memory.append(dict(tick=row["tick"], sourceFrameSequence=row["sourceFrameSequence"],
                               usageBytes=uint(point, "usageBytes"), budgetBytes=uint(point, "budgetBytes", minimum=1),
                               queryNs=uint(point, "queryNs")))
        # Static Hero coverage is a per-frame contract. Shadow work and
        # dynamic uploads retain their independently measured distributions.
        expect(row["work"], visibleObjects=visible, opaqueDraws=opaque)
        expect(row["submission"], directOpaqueDraws=opaque, indirectOpaqueBatches=0, indirectSourcePackets=0)
        gpu = row["gpu"]
        ticks.append((gpu["startTimestamp"], gpu["endTimestamp"]))
        require("deferredInstancing" not in row, "Unexpected instancing")
    require(len(memory) == (10 if supported else 0) and len(set(ticks)) == 300, "Incomplete or repeated samples")
    # Present uses integer nanoseconds. GPU critical paths come from wrapped timestamp deltas,
    # validated against each raw counter pair by make_frames.
    ordered = sorted(r["presentIntervalNs"] for r in rows)
    total = sum(ordered)
    p95, p99 = ordered[284], ordered[296]
    present = dict(count=300, mean=total/300e6, p95=p95/1e6, p99=p99/1e6, max=ordered[-1]/1e6)
    cpu = {key: stats(f["metrics"]["cpu"][key] for f in frames) for key in TAILS.CPU_PHASES}
    gpu_ms = [f["metrics"]["gpuTerminal"] for f in frames]
    actual = dict(work={key: stats(float(r["work"][key]) for r in rows) for key in (*TAILS.WORK_COUNTERS, "opaqueDraws")},
                  memoryQuerySupported=supported, memoryQueryMs=stats(m["queryNs"]/1e6 for m in memory),
                  deviceLocalUsageBytes=stats(float(m["usageBytes"]) for m in memory),
                  deviceLocalBudgetBytes=stats(float(m["budgetBytes"]) for m in memory),
                  presentReturnIntervalMs=present, totalPresentIntervalNs=total, p95PresentIntervalNs=p95,
                  p99PresentIntervalNs=p99, overRealtimeBudgetFrames=sum(t > TAILS.FRAME_BUDGET_NS for t in ordered),
                  meanFps=300_000_000_000/total, cpuAcceptedMs=cpu["accepted"], cpuPhaseMs=cpu,
                  gpuTerminalCriticalPathMs=stats(gpu_ms), firstMeasuredFrame=rows[0]["sourceFrameSequence"],
                  lastMeasuredFrame=rows[-1]["sourceFrameSequence"])
    verify_numbers(actual, run["timings"], run_id)
    TAILS.summarize_intervals_ns(ordered, run, False)
    return dict(meanFps=actual["meanFps"], totalPresentIntervalNs=total, presentMs=present,
                cpuAcceptedMs=cpu["accepted"], gpuTerminalCriticalPathMs=dict(actual["gpuTerminalCriticalPathMs"],
                    median=median(gpu_ms), p99=sorted(gpu_ms)[296]), firstSourceFrame=actual["firstMeasuredFrame"],
                lastSourceFrame=actual["lastMeasuredFrame"], memoryQuerySupported=supported, memoryQueryCount=len(memory),
                memorySamples=memory, sampledPeakDeviceLocalUsageBytes=max((m["usageBytes"] for m in memory), default=None),
                gpuTimestampSha256=digest(json.dumps(ticks, separators=(",", ":")).encode()))


def endpoint(report, run, last, commit, generation, size):
    name, api = run["scene"], run["backend"]
    seq = uint(last, "sourceFrameSequence", minimum=360)
    expect(last, tick=360)
    asset, _, _, (visible, opaque, transparent) = scene.SCENES[name]
    width, height = SIZES[size]
    expect(report, width=width, height=height, frameCount=seq, visualContractReceipt=None,
           screenshotPath="", diagnostics=False, assetLoaded=True, assetId=asset, unsupportedFeatures=[])
    expect(report["readiness"], waitRequested=True, ready=True, minimumFrames=300, maximumFrames=2400, timeoutMs=600000)
    expect(report["runtimeComposition"], cookedShaderProvider=True, shaderProgramProvider="CookedShaderArtifactV2")
    matrix.check_last_frame(run, report, last)
    d = report["renderDiagnostics"].copy()
    receipt = d.pop("sceneGIExecutionReceipt")
    expect(receipt, backend=api, diagnostic="")
    expect(receipt["build"], sourceCommit=commit, preset=matrix.PRESET)
    revision = uint(d, "engineRequiredSceneRevision", minimum=1)
    expect(receipt["frameIdentity"], frameSequence=seq, surfaceGeneration=generation, sceneRevision=revision)
    uint(receipt["frameIdentity"], "configurationRevision", minimum=1)
    expect(receipt["viewIdentity"], role="main", subViewIndex=0, cameraEntityPacked=uint(d, "activeCameraIdentity", minimum=1))
    uint(receipt["viewIdentity"], "sceneRuntimeId", minimum=1)
    expect(d, renderSceneRequiredRevision=revision, engineRequiredSceneFrameSequence=seq, renderSceneFrameSequence=seq,
           renderPolicyReportFrameSequence=seq, renderPolicyExecutionStatus="Completed", renderPolicyExecutedTier="Direct",
           renderPolicySelectedTier="Direct", renderPolicyTierFallbackReason="None", gpuDrivenEnabled=False,
           gpuDrivenOpaqueIndirectBatchCount=0, gpuDrivenOpaqueSubmittedSourcePacketCount=0, nativeValidationEnabled=False,
           opaqueExecutionCompleted=True, opaqueExecutedDrawCountAvailable=True, opaqueExecutedDrawCount=opaque,
           gpuDrivenOpaqueDirectDrawCount=opaque, visibleObjectCount=visible, materialUsedFallback=False,
           presentedMaterialBindingsAvailable=True, presentedMaterialBindingsOverflow=False, textureIBLEnabled=True,
           opaqueMaterialBindingsAvailable=True, opaqueMaterialBindingCount=opaque, transparentMaterialBindingCount=transparent,
           **dict.fromkeys(history.NO_LOSS, 0), **dict.fromkeys((*history.STAGED, *history.EXECUTED), transparent))
    bindings = d["presentedMaterialBindings"]
    require(len({uint(b, "materialSlot") for b in bindings}) == len(bindings) > 0, "Missing or duplicate material binding")
    for b in bindings:
        expect(b, fallbackUsed=False, frameSequence=seq, presentationSequence=seq)
    packets = receipt["deferredOpaque"]
    expect(packets, available=True, status="completed")
    require(0 < uint(packets, "executedPacketCount") <= min(opaque, uint(packets, "plannedPacketCount")),
            "Invalid final opaque work")
    passes = scene.owners(receipt, d, seq, False)
    exposure = uhd.presentation(receipt, d, seq, name, passes[2])
    proof = run["sceneGI"]
    same_fields(proof, "frameSequence mode samples diffuseGIFeatureId rays hits reflectedRays historySampled "
                "historyCommitted exposureStateContentHash lighting sceneGI presentedSSRTrace", "GI proof")
    expect(proof, frameSequence=seq, mode="lit", samples=2, diffuseGIFeatureId=13, rays=d["diffuseGIRays"],
           hits=d["diffuseGIHits"], reflectedRays=d["litReflectionRays"], historySampled=True, historyCommitted=True,
           exposureStateContentHash=exposure, lighting=receipt["lighting"], presentedSSRTrace=None)
    item = dict(sceneGIRequest="lit", sceneGISamples=2, sceneGI=proof["sceneGI"],
                presentedFrameSequence=seq, diffuseGIFeatureId=13)
    require({key for key in d if key.startswith("sceneGI")} == {"sceneGIRequest", "sceneGISamples", "sceneGI"},
            "Additional SceneGI settings in benchmark")
    if size == "qhd":
        counts = scene.counters(d, item, name, "lit", 2, seq, receipt["lighting"])
    else:
        counts = uhd.counters(d, item, name, seq, receipt["lighting"])
    return dict(**counts, frameSequence=seq, tick=last["tick"], meshBindings=len(bindings),
                mode="lit", samples=2, profileHash=uint(receipt, "profileHash", minimum=1), sceneRevision=revision,
                historySampled=True, historyCommitted=True, exposureStateContentHash=exposure, screenSpaceReflections=False)


def record(root, summary, run, product, size, bindings):
    name, api = run["scene"], run["backend"]
    run_id, group_identity, rows = TAILS.read_run(root, summary, run)
    directory = root/run["artifacts"]
    require({p.name for p in directory.iterdir()} == cost.FILES, "Unexpected process evidence inventory")
    cost.proof_files(directory, run)
    pins = run["evidenceSha256"]
    launch, report, assessment, series = (TAILS.read_artifact(directory, k, pins[k]) for k in
        ("launch.json", "sample.json", "assessment.json", "frames.json"))
    require(rows == series["rows"], "Changed timing source")
    interval = check_launch(launch, summary, name, api, size, directory, product)
    expect(report["assessment"], enabled=True, reportPath=str(directory/"assessment.json"))
    fp, assets = fingerprint(assessment, report, launch, api, size, product)
    require(group_identity[0][3] == fp["renderConfiguration"], "Fingerprint changed during audit")
    text = checked_bytes(directory/"stdout.log", pins["stdout.log"]).decode("utf8", errors="replace")
    stderr = checked_bytes(directory/"stderr.log", pins["stderr.log"]).decode("utf8", errors="replace")
    require(scene.BAND_TAG not in text and scene.BAND_TAG not in stderr, "Unexpected bands in ordinary clocks")
    if summary["runId"].startswith(tuple(prefix+"-cost-" for prefix in scene.REPAIRED_GALLERIES)):
        import gallery_identity
        gallery_identity.check_ordinary_log(text)
        gallery_identity.check_ordinary_log(stderr)
    require(re.findall(r"Selected GPU: ([^\r\n]+)", text) == [matrix.GPU] and
            text.count("=== RenderVerseX Engine Shutdown Complete ===") == 1 and
            text.count("RenderVerseX Logger Shutdown") == 1, "Incomplete benchmark log")
    for marker in ("WindowSubsystem initialized: ", history.BACKENDS[api]+" SwapChain created: ",
                   "RenderContext: Created swap chain ", "SceneRenderer: Created depth buffer "):
        observed = re.findall(re.escape(marker)+r"(\d+x\d+)\b", text)
        require(observed and set(observed) == {"%dx%d" % SIZES[size]}, "Wrong native benchmark extent")
    actual = measure(summary, run, run_id, rows)
    require(actual["totalPresentIntervalNs"] <= (interval[1]-interval[0]).total_seconds()*1e9,
            "Measured interval longer than process lifetime")
    final = endpoint(report, run, rows[-1], summary["sourceCommit"], series["surfaceGeneration"], size)
    paths = cost.path_messages(text, actual["firstSourceFrame"], actual["lastSourceFrame"])
    require(not paths["reportedTruncations"], "Reported truncated SceneGI path")
    clock = rows[0]["gpu"]
    for key, value in (("engineBuild", fp["engineBuild"]), ((size, api, name), group_identity),
                       (("device", api), (fp["device"], clock["timestampFrequency"], clock["timestampValidBits"],
                                          actual["memoryQuerySupported"], product["inventory"], product["fixture"])),
                       (("scene", name), (fp["assetSet"], assets, fp["sampleRevision"], final["lightContentKey"],
                                          final["profileHash"], final["meshBindings"]))):
        require(bindings.setdefault(key, value) == value, "Unstable benchmark identity: "+str(key))
    return dict(runId=run_id, size=size, extent=list(SIZES[size]), scene=name, backend=api, pair=run["pair"],
                fingerprint=fp, evidenceSha256=pins, processStartedAtUtc=launch["processStartedAtUtc"],
                processExitedAtUtc=launch["processExitedAtUtc"], timings=actual, finalSceneGI=final), interval


CASES = tuple((size, api, tag) for size in SIZES for api in scene.APIS for tag in NAMES)


def summarize(records, intervals):
    return _summarize(records, intervals, CASES)


def _summarize(records, intervals, cases):
    matrix.validate_intervals(intervals)
    expected = {(size, api, NAMES[tag], pair) for size, api, tag in cases for pair in range(1, 5)}
    runs = {(r["size"], r["backend"], r["scene"], r["pair"]): r for r in records}
    require(len(records) == len(intervals) == len(expected) and set(runs) == expected, "Wrong process coverage")
    for field in ("runId", "processStartedAtUtc", "processExitedAtUtc"):
        require(len({r[field] for r in records}) == len(expected), "Repeated process identity: "+field)
    for key in ("launch.json", "frames.json", "sample.json"):
        require(len({r["evidenceSha256"][key].lower() for r in records}) == len(expected), "Repeated "+key)
    require(len({r["timings"]["gpuTimestampSha256"] for r in records}) == len(expected),
            "Repeated GPU timestamp sequence")
    groups = []
    for size, api, tag in cases:
        name = NAMES[tag]
        tests = [runs[size, api, name, i]["timings"] for i in range(1, 5)]
        groups.append(dict(size=size, extent=list(SIZES[size]), backend=api, scene=name, rounds=4,
            fps=[t["meanFps"] for t in tests], presentP95Ms=[t["presentMs"]["p95"] for t in tests],
            presentP99Ms=[t["presentMs"]["p99"] for t in tests],
            gpuMeanMs=[t["gpuTerminalCriticalPathMs"]["mean"] for t in tests],
            gpuP95Ms=[t["gpuTerminalCriticalPathMs"]["p95"] for t in tests],
            memoryQueries=sum(t["memoryQueryCount"] for t in tests),
            sampledPeakDeviceLocalUsageBytes=max((t["sampledPeakDeviceLocalUsageBytes"] for t in tests
                                                 if t["memoryQuerySupported"]), default=None)))
    return groups


def review_group(prefix, size, tag, api):
    """Read one registered four-process study. Does not assert matrix coverage or write any output."""
    case = size, api, tag
    result = dict(schema="RVX.CinematicCost.Group.v1", prefix=prefix, case=case, studies=[], runs=[], errors=[],
                  fullMatrix=False, performanceQualification=False, evaluatesRealtimeBudget=False,
                  passed=False, evidenceComplete=False, memoryEvidenceComplete=False)
    try:
        require(case in CASES, "Unknown Cinematic group")
        _collect(result, (case,))
    except KNOWN_ERRORS as exc:
        result["errors"].append(f"{type(exc).__name__}: {exc}")
    return result


def collect(result):
    _collect(result, CASES)


def _collect(result, cases):
    prefix = result["prefix"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid benchmark prefix")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    host = uhd.product(prefix, ledger)
    import gallery_identity as identity
    baseline, pin = identity.selected(ledger,prefix)
    if identity.is_gallery(prefix):
        proof = identity.proof_label(prefix)
        result["catalogProofSha256"] = history.registered_hash(uhd.BATCH/(proof+".json"),ledger,proof)
    result.update(**host, sourceCommit=baseline["sourceCommit"], baselineSha256=pin)
    records, intervals, bindings = result["runs"], [], {}
    for size, api, tag in cases:
        name = NAMES[tag]
        label = f"{prefix}-cost-{size}-{tag}-{api}"
        root = ROOT/label
        try:
            summary, pin = uhd.registered(ledger, label, root/"summary.json", command(label, size, name, api))
            check_summary(summary, label, size, name, api)
            product = inputs(summary, name, api, host, baseline)
            require({p.name for p in root.iterdir()} == {"summary.json", *(r["artifacts"] for r in summary["runs"])},
                    "Unexpected benchmark directory contents")
            result["studies"].append(dict(runId=label, summarySha256=pin,
                shaderInventorySha256=product["inventory"], shaderFixtureSha256=product["fixture"]))
            prior = None
            for run in summary["runs"]:
                row, interval = record(root, summary, run, product, size, bindings)
                require(prior is None or prior <= interval[0], "Wrong process order within study")
                prior = interval[1]
                intervals.append(interval)
                records.append(row)
        except KNOWN_ERRORS as exc:
            result["errors"].append(f"{label}: {type(exc).__name__}: {exc}")
    if result["errors"]:
        return
    groups = _summarize(records, intervals, cases)
    require(uhd.product(prefix, ledger) == host, "Changed product during cost audit")
    result.update(groups=groups, processCount=len(records), measuredFrameCount=len(records)*300,
                  memoryQueryCount=sum(g["memoryQueries"] for g in groups),
                  memoryEvidenceComplete=all(g["memoryQueries"] == 40 for g in groups), evidenceComplete=True, passed=True)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--prefix", required=True)
    cli.add_argument("--output", type=Path, required=True)
    args = cli.parse_args()
    result = dict(schema="RVX.CinematicCost.v1", prefix=args.prefix, adapter=matrix.GPU,
                  studies=[], runs=[], errors=[], passed=False, evidenceComplete=False, memoryEvidenceComplete=False,
                  performanceQualification=False, visualApproval=False, evaluatesRealtimeBudget=False,
                  scope="Cinematic Hero. Each process records 300 intervals at ticks 61 through 360 following "
                        "60 warmup frames. GPU values measure the terminal critical path. Device-local usage is "
                        "sampled after Present every 30th source frame when supported. A sample maximum does not "
                        "establish a high-water mark. The 128-byte SceneGI diagnostic readback is enabled during "
                        "timing. Ray and visibility counters apply only to the final measured presentation.")
    with args.output.open("x", encoding="utf8") as stream:
        try:
            collect(result)
        except KNOWN_ERRORS as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")
    print(result["errors"] or f"Verified {result['processCount']} Cinematic processes")
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

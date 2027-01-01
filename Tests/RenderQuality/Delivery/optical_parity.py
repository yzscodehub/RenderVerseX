"""Read-only optical replay audit. Only the requested, create-once report is written."""

import argparse
from collections import Counter
import json
from pathlib import Path
import re
import sys

import numpy as np

from history_parity import GI_PASSES, LEGACY, ROOT, SPLIT, rgb_difference
from matrix import HEADER, checked_bytes, digest, expect, parse, require, uint, write_output

# Use the current source tree's parsers and metrics. No imports from captured programs.
SPEC = ROOT / "Tests/RenderQuality/PathReference/Specular"
sys.path.insert(0, str(SPEC))
import score
from score import capture, readback

HOME = ROOT / "build/Reference"
require(capture.HERE == SPEC and capture.HOME == HOME and Path(score.__file__).resolve() == SPEC / "score.py",
        "Unexpected optical analysis modules")
BACKENDS = {"dx": "dx12", "vk": "vulkan"}
ARMS = {"raw": (0, 16, False), "fast": (3, 8, True)}
VERSIONS = ("fixed", "split", "link")
PAIRS = (("fixed", "split"), ("fixed", "link"), ("split", "link"))
CASES = [(pose, tick, seed) for pose, tick in capture.NORMAL for seed in capture.SEEDS]
WORK = ("active", "proposals", "rays", "reduced", "reuse", "clamped")
SAMPLED_GEOMETRY = {"depth", "guide", "tag", "material", "route", "weight"}
HISTORY_FIELDS = {"previousMaterial", "prior", "history", "hit", "coverage", "packedBeta", "prevPixel", "reason", "beta"}
OPTICAL_FIELDS = {"baseline", "scene", "raw", "spatial", "output", "localWeight"}
require(set(readback.RECORD.names) == SAMPLED_GEOMETRY | HISTORY_FIELDS | OPTICAL_FIELDS, "Unknown readback layout")
CAPTURE_KEYS = {"schema", "passed", "build", "package", "suite", "sensor", "backend", "commit", "mode",
                "samples", "adaptive", "pins", "runs", "stage"}
REFLECTION = (["SSRHiZBase"] + ["SSRHiZReduce"] * 11 +
              ["SSRHiZTrace", "SSRProbeIBLResolve", "CoatCounterClear", "CoatTrace", "CoatFilterResolve", "CoatReadback"])


def exact(actual, expected, label):
    # Distinguish JSON booleans and integer counters.
    require(json.dumps(actual, sort_keys=True, allow_nan=False) == json.dumps(expected, sort_keys=True, allow_nan=False),
            "Mismatch: " + label)


def bind(feature, label, invocation):
    tasks = [t for t in feature["verification"] if t["id"] == label]
    records = [e for e in feature["evidence"] if e["verificationId"] == label]
    require(len(tasks) == len(records) == 1, f"Missing or repeated verification: {label}")
    task, record = tasks[0], records[0]
    path = HOME / label / "result.json"
    artifact = path.relative_to(ROOT).as_posix()
    expect(task, expectedArtifact=artifact, required=True)
    expect(record, artifact=artifact, command=task["command"], exitCode=0, result="passed")
    prefix = r"& '[^']+/python\.exe' -B -X utf8 Tests/RenderQuality/PathReference/Specular/"
    require(re.fullmatch(prefix + re.escape(invocation), task["command"]), "Wrong command: " + label)
    raw = checked_bytes(path, record["artifactSha256"])
    return parse(raw), digest(raw)


def check_pins(doc, proof, recipe):
    # Compare archived declarations. Build inputs may have legitimately changed since capture.
    for table in (proof["sources"], proof["inputs"], recipe["pins"]):
        require(isinstance(table, dict) and table, "Missing archived dependencies")
        for name, sha in table.items():
            require(re.fullmatch("[0-9a-f]{64}", sha) and doc["pins"].get(str(ROOT / name)) == sha,
                    "Conflicting archived pin: " + name)


def stage(feature, doc):
    build, package, backend = doc["build"], doc["package"], doc["backend"]
    proof, host_hash = bind(feature, build, "host.py " + build)
    recipe, cook_hash = bind(feature, package, f"cook.py {package} --backend {backend} --grid --recovery")
    expect(recipe, schema=capture.cook.SCHEMA, passed=True, grid=True, backend=backend)
    exe = HOME / build / capture.host.EXE
    expect(proof, schema=capture.host.SCHEMA, image=str(exe))
    check_pins(doc, proof, recipe)
    for path, sha in [(exe.parent / "result.json", host_hash), (HOME / package / "result.json", cook_hash),
                      (exe, proof["imageSHA256"])]:
        require(doc["pins"][str(path)] == sha, f"Changed host or shader receipt: {path}")
    checked_bytes(exe, proof["imageSHA256"])
    require(capture.cook.inventory(HOME / package / "Shaders") == recipe["shaders"], "Changed shader package")
    capture.cook.check_package(*(recipe[k] for k in ("stock", "shaders", "changed", "primary", "producer",
                                                    "resolve", "extra", "filter", "trace", "recovery")))
    return proof["imageSHA256"], recipe["shaders"]


def check_app(root, doc, exe_sha, shaders):
    app, files = root / "app", doc["stage"]
    actual = {p.relative_to(app).as_posix(): p for p in app.rglob("*") if p.is_file()}
    require(actual.keys() == files.keys() and files[capture.host.EXE] == exe_sha, f"Changed app: {root.name}")
    require({k[8:]: v for k, v in files.items() if k.startswith("Shaders/")} == shaders, "Wrong program set")
    programs = {}
    for name, path in actual.items():
        checked_bytes(path, files[name])
        if name.endswith(".rvxshader"):
            api = "DX12" if doc["backend"] == "dx12" else "Vulkan"
            parts = capture.cook.parts(path, api)
            programs[name] = dict(zip(("key", "permutation", "bytecode", "reflection"), map(digest, parts), strict=True))
        elif name.endswith(".dll") or name.startswith("Assets/AuthoredLivingRoomCooked/cooked/"):
            require(doc["pins"][str(capture.STOCK.parent / name)] == files[name], "Unbound stage file: " + name)
    require(programs, "No cooked shader programs")
    _, assets = capture.assets()
    for path, sha in assets.items():
        name = path.relative_to(capture.STOCK.parent).as_posix()
        require(files[name] == doc["pins"][str(path)] == sha, "Changed optical asset: " + name)
    return programs


def owners(features, legacy):
    plan = LEGACY if legacy else SPLIT
    require(len(features) == len(plan), "Unexpected or duplicate feature")
    passes = []
    for (number, phase), item in zip(plan, features):
        names = item["graphPassNames"]
        require(isinstance(names, list) and all(type(n) is str and n for n in names), "Invalid pass names")
        expect(item, featureId=number, phase=phase, featureSchemaVersion=1, requirement="required",
               selected=True, fallbackUsed=False, contractCompletedWithoutGraphWork=not names,
               selectedFallbackFeatureId=0, fallbackForFeatureId=0, diagnostic="",
               graphPassCount=len(names), executedGraphPassCount=len(names))
        expect(item["readiness"], compiled=True, hardwareSupported=True, implementationSupported=True,
               pipelineReady=True, inputsReady=True, executed=True, diagnostic="")
        if number == 13:
            require(names == GI_PASSES, "Incorrect GI work")
        elif number == 9:
            require(names == (GI_PASSES if legacy else []) + REFLECTION, "Incorrect reflection work")
        else:
            require(not any(n.startswith(("SSR", "Coat", "DiffuseGI", "IrradianceRecovery", "RayTracedDiffuseGI"))
                            for n in names), "Misplaced optical pass")
        passes.extend(names)
    require(passes.count("TAAResolve") == 1, "Missing or repeated TAA")
    return passes


def verify_receipt(receipt, api, post):
    expect(receipt, schemaVersion=13, available=True, graphComposed=True, backend=api, presented=True,
           executionSucceeded=True, succeeded=True, requestedRecipe="deferred", resolvedRecipe="deferred",
           quality="high", diagnostic="")
    for section in (receipt["postProcess"], post):
        expect(section, taaExecuted=True, fallbackUsed=False, historyAvailableBefore=True, historySampled=True,
               historyCandidateProduced=True, historyCommitted=True, historyAbandoned=False, historyResetReasons=0,
               exposureExecuted=True, exposureHistoryAvailableBefore=True, exposureHistorySampled=True,
               exposureHistoryCandidateProduced=True, exposureHistoryCommitted=True,
               exposureHistoryAbandoned=False, exposureHistoryResetReasons=0)
    expect(receipt["ambientOcclusion"], executed=True, lightingConsumerExecuted=True, fallbackUsed=False,
           historyAvailableBefore=True, historySampled=True, historyCandidateProduced=True,
           historyCommitted=True, historyAbandoned=False, historyResetReasons=0)
    expect(post, diagnostic="")


def verify_room(sample, sensor, stage):
    expect(sample["visualContractReceipt"], domain="rendering", intent="demonstration", deterministicQualification=False,
           quality="high", fixedTimeNumerator=1, fixedTimeDenominator=60)
    assets = sample["assets"]
    expected = {("model", "grey-white-room-v1", "model"): "living_room_extended.rva",
                ("environment", "grey-white-room-environment-v1", "environment"): "Sky19-world.rva"}
    require(len(assets) == 2 and {(a["role"], a["id"], a["kind"]) for a in assets} == expected.keys(),
            "Wrong room assets")
    for asset in assets:
        expect(asset, verified=True, loaded=True, observedContentIdentity=asset["expectedContentIdentity"])
        artifact = expected[asset["role"], asset["id"], asset["kind"]]
        key = f"Assets/AuthoredLivingRoomCooked/cooked/{asset['id']}/{artifact}"
        expect(asset, path=str(sensor / key))
        require(stage[key] == asset["observedContentIdentity"]["digest"], "Wrong loaded artifact")


def verify_signal(folder, row, doc, exposure):
    # The parser verifies the <3Q64I> header, shader sequence and host log, as
    # well as routing, history reuse and energy in every sampled record.
    signal = readback.validate(folder, row["frame"], doc["mode"], doc["samples"], doc["adaptive"])
    exact(row["signal"], signal, row["name"] + " readback")
    require(not signal["sampled"]["route32"] and abs(signal["exposure"]-exposure) < 1e-6 and
            signal["offered"] == bool(signal["reuse"]) == doc["adaptive"], "Invalid recovery or exposure")


def verify_capture(root, row, doc, legacy, pins):
    folder = score.evidence.frame(root, row, pins)
    frame, tick, seed = (uint(row, k, minimum=1) for k in ("frame", "tick", "seed"))
    pose, api = row["pose"], doc["backend"]
    sensor = Path(doc["sensor"])
    command = capture.command(root, folder, sensor, pose, tick, seed, doc)
    exact(parse(checked_bytes(folder / "command.json")), command, row["name"] + " launch")
    log = checked_bytes(folder / "host.log").decode("utf-8-sig", errors="replace")
    require(re.findall(r"Selected GPU: ([^\r\n]+)", log) == [capture.finish.compare.TARGET] and
            not re.search(r"\[(?:error|critical)\]", log, re.I), "Wrong device or runtime error")
    if api == "dx12":
        expect(parse(checked_bytes(folder / "dx12-queue.json")), available=True, readComplete=True,
               criticalMessagesVisible=True, debugLayerEnabled=True, messageCount=0)
    sample = parse(checked_bytes(folder / "sample.json"))
    d, v = sample["renderDiagnostics"], sample["visualContractReceipt"]
    e, pp = v["renderExecutionReceipt"], d["postProcessActualExecution"]
    expect(sample, schemaId="RVX.SampleReport", sampleName=capture.SCENE, backend=api, requestedBackend=api,
           validationRunId=command["settings"]["RVX_VALIDATION_RUN_ID"], width=2560, height=1440,
           submittedFrameSequence=frame, presentedFrameSequence=frame, requestedRenderPath="direct",
           actualRenderPath="direct", quality="high", showcaseProfile="cinematic", fallbackReasons=[],
           screenshotPath=str(folder / "frame.ppm"), assetRoot=str(sensor / "Assets/AuthoredLivingRoomCooked"),
           assetLoaded=True, **{"pass": True})
    require(sample.get("showcaseTour", False) is (pose != "fixed"), "Tour mismatch")
    expect(sample["runtimeComposition"], cookedShaderRoot=str(sensor / "Shaders"), sourceShaderFallbackEnabled=False,
           runtimeOnlyComposition=True, qualifiedCookedShaderProvider=True, cookedResourceRoot=sample["assetRoot"])
    verify_room(sample, sensor, doc["stage"])
    expect(v, satisfied=True, captureTick=tick, captureCarryingFrameSequence=frame, deterministicSeed=seed,
           cameraBookmarkId="hero", requestedPipeline="deferred", observedPipeline="deferred",
           manifestContentSha256=doc["stage"]["Assets/AuthoredLivingRoomCooked/renderverse-samples.json"])
    verify_receipt(e, api, pp)
    expect(v, captureSceneRevision=uint(row, "sceneRevision"), captureCameraEntityPacked=d["activeCameraIdentity"])
    expect(e["frameIdentity"], frameSequence=frame, sceneRevision=v["captureSceneRevision"],
           surfaceGeneration=v["captureSurfaceGeneration"], configurationRevision=v["captureConfigurationRevision"])
    expect(e["viewIdentity"], sceneRuntimeId=v["captureSceneRuntimeId"], cameraEntityPacked=v["captureCameraEntityPacked"],
           role="main", subViewIndex=0)
    expect(e["build"], sourceCommit=doc["commit"], preset="win_x64_release")
    passes = owners(e["features"], legacy)
    expect(d, nativeValidationEnabled=True, nativeValidationAvailable=True, nativeValidationReadComplete=True,
           nativeValidationErrorCount=0, nativeValidationWarningCount=0, nativeValidationCorruptionCount=0,
           diffuseGIRequested=True, diffuseGICompleted=True, diffuseGIHistorySampled=True,
           diffuseGIHistoryCommitted=True, diffuseGIFrameSequence=frame, diffuseGIHistoryFrameSequence=frame,
           diffuseGIInvalidSamples=0, activeCameraCutRevision=uint(row, "cutRevision"),
           renderSceneLightCount=0, renderSceneValueLightCount=0)
    require(0 < uint(d, "diffuseGIHits") <= uint(d, "diffuseGIRays"), "Invalid ray counts")
    capture.finish.check_local(d, frame, True)
    trace = capture.finish.compare.ssr_trace(d, sample["enabledFeatures"], Counter(passes), frame, True)
    expect(trace, hiZMipCount=12)
    expect(pp, mainView=True, presentedFrameAligned=True, frameFeatureSequence=frame, receiptFrameSequence=frame,
           lastPresentedFrameSequence=frame, exposureProbeReady=True, exposureMode="manual-ev100")
    require(row["historyReset"] == 0 and pp["targetEV100"] == pp["adaptedEV100"] == 1 and
            all(abs(pp[k]-1/2.4) < 1e-6 for k in ("exposureScale", "preExposure", "previousPreExposure")) and
            pp["exposureStateContentHash"] == pp["taaExposureStateHash"] == pp["toneMapExposureStateHash"] != 0,
            "Changed exposure or reset")
    camera = capture.parent.camera(folder, frame, tick, seed, pose, log)
    controls = dict(jitter=pp["currentJitterPixels"], previousJitter=pp["previousJitterPixels"],
                    preExposure=pp["preExposure"], camera=camera, primaryRays=d["diffuseGIRays"], primaryHits=d["diffuseGIHits"])
    exact(row["controls"], controls, row["name"] + " camera/controls")
    verify_signal(folder, row, doc, pp["preExposure"])
    capture.finish.pixels(folder / "frame.ppm")
    # The camera file includes pre-roll. track verifies the relative tick and seed of every replay record.
    track = score.track(folder, row)
    work = {k: uint(d, k) for k in ("visibleObjectCount", "renderSceneObjectCount", "opaqueExecutedDrawCount",
                                     "transparentExecutedDrawCount", "transparentOrderHash")}
    work.update({k: uint(v, k, minimum=1) for k in ("captureSceneRuntimeId", "captureCameraEntityPacked",
                                                    "captureSurfaceGeneration", "captureConfigurationRevision")})
    return dict(row=row, path=folder, passes=passes, track=track, work=work)


def group(feature, version, arm, api):
    label = f"spec-{version}-{arm}-{api}"
    generation = "link" if version == "repeat" else version
    build = "spec-mounted-engine" if generation == "fixed" else f"spec-{generation}-host"
    package = f"spec-{'pair' if generation == 'fixed' else generation}-cook-{api}"
    mode, samples, adaptive = ARMS[arm]
    command = (f"capture.py {label} --build {build} --package {package} --suite quality "
               f"--mode {mode} --samples {samples}" + (" --adaptive" if adaptive else ""))
    doc, sha = bind(feature, label, command)
    require(set(doc) == CAPTURE_KEYS, "Unexpected capture fields or experimental overrides")
    expect(doc, schema=capture.SCHEMA, passed=True, build=build, package=package, backend=BACKENDS[api],
           sensor=str(capture.station.LIVE), suite="quality", mode=mode, samples=samples, adaptive=adaptive)
    require(re.fullmatch("[a-f0-9]{40}", doc["commit"]), "Invalid capture revision")
    root = HOME / label
    expected = [f"{p}-{t}-{s}" for p, t, s in CASES]
    require([row["name"] for row in doc["runs"]] == expected and
            {p.name for p in root.iterdir()} == {*expected, "app", "result.json"}, "Unexpected replay inventory")
    programs = check_app(root, doc, *stage(feature, doc))
    pins, frames = {root / "result.json": sha}, {}
    for key, row in zip(CASES, doc["runs"], strict=True):
        expect(row, pose=key[0], tick=key[1], seed=key[2])
        frames[key] = verify_capture(root, row, doc, version == "fixed", pins)
    for seed in capture.SEEDS:
        track = frames["move", 120, seed]["track"]
        hold = frames["hold", 120, seed]["track"]
        require(all(frames["move", t, seed]["track"] == track[:t] for t in score.TICKS) and
                hold[-1] == track[-1] and len({r[33:36] for r in hold}) == 1 and
                len({r[33:36] for r in track[-3:]}) == 3, "Mismatched moving or held trajectories")
    return dict(label=label, doc=doc, sha256=sha, frames=frames, programs=programs, pins=pins)


def grade(quality, fixed, moving, hdr):
    computed = score.grade(fixed, moving, hdr)
    require(len(computed["checks"]) == 57, "Wrong quality recipe")
    exact(quality, computed, "57 optical checks")
    return dict(computed, passedCount=sum(computed["checks"].values()))


def rescore(feature, version, api, raw, fast):
    """Recreate the original sensor, regional and HDR measurements without running a producer."""
    label = f"spec-{version}-score-{'fast-' if version == 'fixed' else ''}{api}"
    doc, sha = bind(feature, label, f"score.py {label} --base {raw['label']} --trial {fast['label']}")
    expect(doc, schema=score.SCHEMA, passed=True, backend=BACKENDS[api], base=raw["label"], trial=fast["label"])
    for key in ("backend", "build", "package", "stage", "commit", "sensor"):
        require(raw["doc"][key] == fast["doc"][key], "Mismatched scoring inputs: " + key)
    files = [score.HERE / name for name in ("score.py", "evidence.py", "metrics.py")]
    files.extend(score.HYBRID / name for name in ("alignment.py", "analyze.py", "planes.py"))
    files.extend([score.HERE.parent / "Coat/capture.py", score.HERE.parent / "compare.py"])
    pins = {**raw["pins"], **fast["pins"], **{p: capture.digest(p) for p in files}}
    base, candidate = ({key: (v["row"], v["path"]) for key, v in data["frames"].items()} for data in (raw, fast))
    paths = score.original(api, pins, base)
    pairs = {}
    for key, entry in candidate.items():
        pairs[entry[0]["name"]] = score.pair(base[key], entry, False)
        paths[key]["filtered"] = entry[1]
    fixed = score.fixed_measures(paths, pins)
    moving = score.moving_measures(paths)
    hdr = score.hdr_measures(base, candidate)
    work = {arm: {k: sum(row["signal"][k] for row in data["doc"]["runs"]) for k in WORK}
            for arm, data in (("raw", raw), ("filtered", fast))}
    for field, value in (("pairs", pairs), ("fixed", fixed), ("moving", moving), ("hdr", hdr),
                         ("work", work), ("pins", {str(path): value for path, value in pins.items()})):
        exact(doc[field], value, label + "/" + field)
    return dict(label=label, resultSha256=sha, work=work, **grade(doc["quality"], fixed, moving, hdr))


def differences(before, after):
    return {k: dict(before=before.get(k), after=after.get(k)) for k in sorted(before.keys() | after.keys())
            if k not in before or k not in after or before[k] != after[k]}


def record_delta(before, after):
    """Compare every typed field including sign bits, rather than elapsed-time bytes."""
    require(len(before) == len(after) and len(before) % readback.RECORD.itemsize == 0, "Bad record extent")
    if before == after:
        return {}
    a, b = (np.frombuffer(data, readback.RECORD) for data in (before, after))
    result = {}
    for key in readback.RECORD.names:
        old, new = a[key], b[key]
        unsigned = np.dtype(f"u{old.dtype.itemsize}")
        changed = (old.view(unsigned) != new.view(unsigned)).reshape(len(a), -1)
        if changed.any():
            result[key] = dict(changedRecords=int(changed.any(axis=1).sum()), changedComponents=int(changed.sum()),
                               peak=float(np.abs(old.astype(np.float64)-new.astype(np.float64)).max()))
    return result


def compare_frame(before, after):
    def payload(entry, file, offset):
        raw = checked_bytes(entry["path"] / file, entry["row"]["files"][file])
        return raw[offset:]

    def identity(row):
        signal = row["signal"]
        return dict(frame=signal["frame"], request=signal["request"], completion=signal["completion"],
                    sequence=signal["sequence"], sceneRevision=row["sceneRevision"], cutRevision=row["cutRevision"],
                    historyReset=row["historyReset"], primaryRays=row["controls"]["primaryRays"],
                    primaryHits=row["controls"]["primaryHits"],
                    counters={k: signal[k] for k in (*WORK, "hits", "eligible", "records")})

    first, last = before["row"], after["row"]
    expect(last, name=first["name"], pose=first["pose"], tick=first["tick"], seed=first["seed"])
    # readback.validate already bound both <3Q64I> headers to their logs, exact
    # presentations and policies. Compare counters by name, excluding only local clocks.
    local = {"frame", "sequence", "completion"}
    signals = [{k: v for k, v in entry["signal"].items() if k not in local} for entry in (first, last)]
    deltas = record_delta(*(payload(entry, "retrace.bin", readback.HEADER.size) for entry in (before, after)))
    pixels = rgb_difference(*(payload(entry, "frame.ppm", len(HEADER)) for entry in (before, after)))
    controls = differences(first["controls"], last["controls"])
    changes = differences(*signals)
    work = differences(before["work"], after["work"])
    trajectory = before["track"] == after["track"]
    structure = before["passes"] == after["passes"]
    same_geometry = not SAMPLED_GEOMETRY.intersection(deltas)
    sensor = same_geometry and not controls and trajectory and structure and not work and all(
        first[k] == last[k] for k in ("sceneRevision", "cutRevision", "historyReset"))
    return dict(name=first["name"], before=identity(first), after=identity(last), sameTrajectory=trajectory,
                samePassOrder=structure, controlsChanged=controls, workChanged=work, comparable=sensor,
                sampledGeometry=same_geometry, sameFullFrameCounters=not (changes.keys() - {"sampled"}),
                sameSampledInputs=same_geometry, sameSampledHistory=not HISTORY_FIELDS.intersection(deltas),
                sameSampledOptics=not OPTICAL_FIELDS.intersection(deltas), signalChanges=changes, sampledChanges=deltas,
                sameSignal=not changes and not deltas, sameImage=pixels["differentPixels"] == 0, rgb8=pixels)


def compare_group(left, right, repeat=False):
    before, after = left["doc"], right["doc"]
    for field in ("commit", "backend", "mode", "samples", "adaptive", "suite", "sensor"):
        expect(after, **{field: before[field]})
    if repeat:
        expect(after, build=before["build"], package=before["package"], stage=before["stage"])
    stage_changes = differences(before["stage"], after["stage"])
    program_changes = differences(left["programs"], right["programs"])
    rows = [compare_frame(left["frames"][k], right["frames"][k]) for k in CASES]
    return dict(before=left["label"], after=right["label"], sameStage=not stage_changes,
                stageChanges=stage_changes, changedStageFileCount=len(stage_changes),
                sameProgramSections=not program_changes, programChanges=program_changes,
                comparable=all(r["comparable"] for r in rows) and not any(x.startswith("Assets/") for x in stage_changes),
                sampledGeometry=all(r["sampledGeometry"] for r in rows),
                sameSampledGeometryCount=sum(r["sampledGeometry"] for r in rows),
                sameSampledHistoryCount=sum(r["sameSampledHistory"] for r in rows),
                sameSampledOpticsCount=sum(r["sameSampledOptics"] for r in rows),
                sameCounterCount=sum(r["sameFullFrameCounters"] for r in rows),
                sameImageCount=sum(r["sameImage"] for r in rows), sameSignalCount=sum(r["sameSignal"] for r in rows),
                sameSampledInputsCount=sum(r["sameSampledInputs"] for r in rows), frames=rows)


def collect():
    ledger = parse(checked_bytes(ROOT / "feature_list.json"))
    feature, = [f for f in ledger["features"] if f["id"] == "gfx-24"]
    groups, grades = {}, []
    for version in VERSIONS:
        for api in BACKENDS:
            for arm in ARMS:
                groups[version, arm, api] = group(feature, version, arm, api)
            grades.append(rescore(feature, version, api, groups[version, "raw", api], groups[version, "fast", api]))
    repeat = group(feature, "repeat", "fast", "vk")
    grades.append(rescore(feature, "repeat", "vk", groups["link", "raw", "vk"], repeat))
    comparisons = {f"{a}-to-{b}": [compare_group(groups[a, arm, api], groups[b, arm, api])
                                     for api in BACKENDS for arm in ARMS] for a, b in PAIRS}
    replay = compare_group(groups["link", "fast", "vk"], repeat, repeat=True)
    return dict(schema="RVX.OpticalParity.v1", passed=True, qualityPassed=all(g["passed"] for g in grades),
                intent="demonstration", deterministicQualification=False,
                owners=dict(fixed={"9": GI_PASSES + REFLECTION}, splitLinkRepeat={"13": GI_PASSES, "9": REFLECTION}),
                captureSha256={g["label"]: g["sha256"] for g in [*groups.values(), repeat]},
                comparisons=comparisons, sameHostReplay=replay, scores=grades,
                scope="passed means all archived observations and scores verified. Comparable means matched "
                      "scene, camera, controls, sampled geometry and routes, recorded work and pass order. Program differences are listed "
                      "separately. Stage differences do not isolate a single cause. Sampled inputs include only "
                      "current receiver geometry and routing. Optical and history fields are evaluated separately. "
                      "Signal covers full-frame counters and the 640x360 readback grid. RGB8 covers "
                      "every pixel. Each generation uses its own registered host and cook. Historical source "
                      "and build dependencies are not revalidated against the current working tree.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        result = collect()
        write_output(args.output, result)
    except (OSError, ValueError, RuntimeError, TypeError, KeyError, IndexError, AttributeError, OverflowError) as exc:
        parser.error(str(exc))
    print(f"{args.output}: 3 x 40 version comparisons + 10 same-host replays, "
          f"qualityPassed={result['qualityPassed']}")

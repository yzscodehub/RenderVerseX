"""Locate temporal instability in same-view presented 2K readbacks.

The counts are display-space measurements, not pass/fail criteria. An ordered
Direct hash describes recorded object/submesh selections within one process.
It is not a portable ID or proof that a particular pixel passed the depth test.
"""

import argparse
import hashlib
import json
import math
import re
from pathlib import Path, PureWindowsPath

import numpy as np

SIZE = (2560, 1440)
TILE = 32


def require(state, message):
    if not state:
        raise ValueError(message)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def unsigned(value, label, minimum=0, maximum=(1 << 64) - 1):
    require(type(value) is int and minimum <= value <= maximum, f"Invalid {label}")
    return value


def same_positive(label, *values):
    for value in values:
        require(unsigned(value, label, 1) == values[0], f"Mismatched {label}")
    return values[0]


def flags(data, expected, *keys):
    for key in keys:
        require(data[key] is expected, f"Invalid {key}")


def sha(value):
    require(isinstance(value, str) and re.fullmatch(r"[0-9a-fA-F]{64}", value),
            "Invalid SHA-256 digest")
    return value.lower()


def artifact(root, name, expected=None):
    file = root / name
    require(file.parent == root and file.is_file() and not file.is_symlink() and
            file.resolve(strict=True) == file, f"Invalid study path {name}")
    if expected is not None:
        require(digest(file) == sha(expected), f"Changed readback or receipt {name}")
    return file


def document(root, name, expected=None):
    def unique(pairs):
        obj = dict(pairs)
        require(len(obj) == len(pairs), f"Duplicate JSON key in {name}")
        return obj

    def invalid(value):
        raise ValueError(f"Invalid JSON number {value} in {name}")

    raw = artifact(root, name).read_bytes()
    if expected is not None:
        require(hashlib.sha256(raw).hexdigest() == sha(expected), f"Changed receipt {name}")
    obj = json.loads(raw, object_pairs_hook=unique, parse_constant=invalid)
    require(isinstance(obj, dict), f"Expected JSON object in {name}")
    return obj


def validate_launch(launch, study, result, report, stem):
    args = launch["arguments"]
    require(isinstance(args, list) and unsigned(launch["exitCode"], "exitCode") == 0 and
            launch["runId"] == result["runId"] and
            sha(launch["executableSha256"]) == sha(study["executableSha256"]),
            "Mismatched capture process")
    for option in ("--showcase-tour", "--deterministic-orbit", "--ambient-occlusion-qualification-probe"):
        require(option not in args, "Screen-space comparisons require a stationary camera")
    expected = {"--sample": result["scene"], "--pipeline": result["pipeline"],
                "--backend": study["backend"], "--view": study["view"],
                "--showcase-profile": study["showcaseProfile"], "--quality": "high",
                "--render-path": study.get("renderPath", "direct"), "--width": SIZE[0], "--height": SIZE[1],
                "--frames": study["captureTick"], "--capture-tick": study["captureTick"],
                "--capture-window": study["captureWindow"], "--report": result["report"],
                "--screenshot": report["screenshotPath"]}
    for key, value in expected.items():
        require(args.count(key) == 1 and args[args.index(key) + 1:args.index(key) + 2] == [str(value)],
                f"Mismatched launch option {key}")
    if study.get("roomGIView") == "history":
        validate_history_launch(launch, expected, study)
    else:
        require(not any(isinstance(arg, str) and arg.startswith("--room-gi") for arg in args),
                "Unexpected GI launch option")
    # Paths in the launch file are provenance only. Never open an external path.
    require(PureWindowsPath(result["report"]).name == stem + ".json" and
            PureWindowsPath(report["screenshotPath"]).name == stem + ".ppm" and
            result["catalog"] == report["catalogPath"], "Mismatched artifact names")


def validate_native(native, diagnostics, backend):
    flags(native, True, "passed", "available", "readComplete")
    flags(diagnostics, True, "nativeValidationEnabled", "nativeValidationAvailable",
          "nativeValidationReadComplete")
    require(unsigned(native["schemaVersion"], "native version") == 1, "Invalid native version")
    if backend == "dx12":
        require(native["schema"] == "RVX.DX12DebugQueue", "Missing DX12 evidence")
        flags(native, True, "debugLayerEnabled", "criticalMessagesVisible")
    else:
        require(backend == "vulkan" and native["schema"] == "RVX.VulkanValidation" and
                native["coverage"] == "warning-error-through-instance-destruction" and
                unsigned(native["messageCount"], "messageCount") == 0, "Missing Vulkan evidence")
        flags(native, True, "validationEnabled", "messengerCreated")
    for level in ("Warning", "Error", "Corruption"):
        require(unsigned(native[level.lower() + "Count"], level) == 0 and
                unsigned(diagnostics["nativeValidation" + level + "Count"], level) == 0,
                f"Native validation reported {level}")


def validate_presentation(study, result, report):
    receipt = report["visualContractReceipt"]
    execution = receipt["renderExecutionReceipt"]
    diagnostics = report["renderDiagnostics"]
    flags(report, True, "pass")
    flags(receipt, True, "satisfied")
    flags(execution, True, "available", "graphComposed", "executionSucceeded", "succeeded", "presented")
    flags(execution["lighting"], True, "iblExecutionReady")
    flags(execution["ambientOcclusion"], True, "executed", "lightingConsumerExecuted")
    flags(execution["ambientOcclusion"], False, "fallbackUsed")
    flags(execution["postProcess"], True, "taaExecuted", "historyCandidateProduced", "historyCommitted")
    flags(execution["postProcess"], False, "historyAbandoned", "fallbackUsed")
    require(report.get("showcaseTour", False) is False and report["schemaId"] == "RVX.SampleReport" and
            report["sampleName"] == result["scene"] and report["validationRunId"] == result["runId"] and
            report["showcaseProfile"] == study["showcaseProfile"] and
            receipt["cameraBookmarkId"] == study["view"] and
            report["requestedBackend"] == report["backend"] == execution["backend"] == study["backend"] and
            report["requestedRenderPath"] == report["actualRenderPath"] == study.get("renderPath", "direct") and
            receipt["requestedPipeline"] == receipt["observedPipeline"] == result["pipeline"] ==
            execution["requestedRecipe"] == execution["resolvedRecipe"] and
            report["quality"] == receipt["quality"] == execution["quality"] == "high" and
            execution["build"]["sourceCommit"] == study["sourceCommit"] and
            execution["build"]["preset"] == study["preset"] and report["fallbackReasons"] == [],
            "Window does not match the static presentation contract")
    for feature in execution["features"]:
        flags(feature, False, "fallbackUsed")
    frame, view = execution["frameIdentity"], execution["viewIdentity"]
    same_positive("sample width", report["width"], SIZE[0])
    same_positive("sample height", report["height"], SIZE[1])
    same_positive("capture tick", receipt["captureTick"], study["captureTick"])
    same_positive("seed", receipt["deterministicSeed"], result["deterministicSeed"])
    same_positive("frame sequence", frame["frameSequence"], receipt["captureCarryingFrameSequence"],
                  report["submittedFrameSequence"], report["presentedFrameSequence"],
                  diagnostics["completedPresentedFrameSequence"], diagnostics["renderSceneFrameSequence"],
                  diagnostics["engineRequiredSceneFrameSequence"])
    same_positive("scene revision", frame["sceneRevision"], receipt["captureSceneRevision"],
                  diagnostics["renderSceneRequiredRevision"], diagnostics["engineRequiredSceneRevision"])
    same_positive("surface", frame["surfaceGeneration"], receipt["captureSurfaceGeneration"])
    same_positive("configuration", frame["configurationRevision"], receipt["captureConfigurationRevision"])
    same_positive("scene", view["sceneRuntimeId"], receipt["captureSceneRuntimeId"])
    same_positive("camera", view["cameraEntityPacked"], receipt["captureCameraEntityPacked"],
                  diagnostics["activeCameraIdentity"])
    require(view["role"] == "main" and unsigned(view["subViewIndex"], "subview") == 0, "Not the main view")


def jitter(value):
    require(type(value) in (int, float) and -.5 <= value <= .5, "Invalid subpixel jitter")
    return value


def validate_history(row, index):
    sampled = row["historySampled"]
    stationary = row["stationaryRasterCoverage"]
    reset = unsigned(row["historyResetReasons"], "history reset mask", maximum=0xfff)
    # A window can begin on a reset, but cannot span a break in history.
    require(type(stationary) is bool and row["historyCommitted"] is True and
            sampled is (reset == 0) and (sampled or (index == 0 and not stationary)),
            f"Discontinuous TAA history at tick {row['tick']}")


GI_PASSES = ("DiffuseGICounterClear", "RayTracedDiffuseGI", "DiffuseGISpatial1",
             "DiffuseGISpatial2", "DiffuseGITemporalResolve", "DiffuseGIReplacement",
             "DiffuseGIDiagnosticReadback")


def validate_history_launch(launch, expected, study):
    args = launch["arguments"]
    timeout = unsigned(launch["readyTimeoutMs"], "ready timeout", 1, 3600000)
    # Limit this diagnostic to the static capture producer's options. A new probe
    # must not silently become admissible just because the host accepts it.
    switches = {"--smoke", "--wait-ready", "--diagnostics", "--validation", "--room-gi"}
    valued = set(expected) | {"--room-gi-view", "--room-gi-seed", "--room-exposure-ev100",
                              "--fixed-delta", "--ready-max-frames", "--ready-timeout-ms",
                              "--cooked-shader-root"}
    options = {}
    i = 0
    while i < len(args):
        key = args[i]
        require(key in switches | valued | {"--borderless-window"} and key not in options,
                f"Unexpected or duplicate history option {key}")
        i += 1
        options[key] = True
        if key in valued:
            require(i < len(args), f"Missing value for {key}")
            if key == "--ready-timeout-ms":
                # PowerShell writes this particular launch argument as an integer.
                require(type(args[i]) in (str, int) and str(args[i]) == str(timeout),
                        "Readiness deadline differs from launch")
            else:
                require(isinstance(args[i], str) and not args[i].startswith("--"),
                        f"Missing value for {key}")
            options[key] = args[i]
            i += 1
    require(switches <= options.keys() and "--ready-timeout-ms" in options and
            options["--room-gi-view"] == "history" and
            options["--fixed-delta"] == "0.0166666666666667", "Invalid GI history launch")
    require(isinstance(study["cookedShaderRoot"], str) and study["cookedShaderRoot"] and
            options.get("--cooked-shader-root") == study["cookedShaderRoot"] and
            options.get("--ready-max-frames") == str(min(10000, max(2400, study["captureTick"] + 240))),
            "GI shader root or readiness frame limit differs from launch")
    seed = unsigned(study["roomGISeed"], "GI seed", 1, 2**32 - 1)
    exposure = study["roomExposureEV100"]
    text = options.get("--room-exposure-ev100", "1")
    # Match the decimal syntax consumed by the native CLI. Python float()
    # alone also accepts whitespace, underscores and a leading plus.
    require(options.get("--room-gi-seed", "2603") == str(seed) and
            type(exposure) in (int, float) and -16 <= exposure <= 16 and
            re.fullmatch(r"-?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?", text) and
            float(text) == exposure,
            "GI settings differ from launch")


def validate_room_history(study, result, report, rows):
    diagnostics = report["renderDiagnostics"]
    if study.get("roomGIView", "beauty") == "beauty":
        require(not any("diffuseGI" in row for row in rows) and
                study.get("roomGI", False) is False and result.get("roomGI", False) is False and
                diagnostics.get("diffuseGIRequested", False) is False and
                not (result["scene"] == "authored-living-room" and study["showcaseProfile"] == "cinematic"),
                "Unexpected GI window")
        return
    require(study["roomGIView"] == "history" and result["scene"] == "authored-living-room" and
            study["showcaseProfile"] == "cinematic" and study["backend"] == "dx12" and
            study["view"] == "hero" and study["renderPath"] == "direct" and result["pipeline"] == "deferred" and
            all(study.get(key, False) is False for key in
                ("roomGISsr", "roomGlobalIBL", "deferredInstancing", "instancingDisabled")) and
            "presentedSSRTrace" not in diagnostics, "Invalid GI history configuration")
    flags(study, True, "roomGI", "roomSettingsOverride")
    flags(result, True, "roomGI")
    post = report["visualContractReceipt"]["renderExecutionReceipt"]["postProcess"]
    require(diagnostics["instancingRequestedMode"] == "Auto" and
            post["exposureMode"] == "manual-ev100", "Invalid GI instancing or exposure mode")
    flags(post, True, "exposureRequested", "exposureExecuted")
    same_positive("GI seed", study["roomGISeed"], result["deterministicSeed"])
    for row in rows:
        gi = row["diffuseGI"]
        flags(gi, True, "requested", "completed", "historySampled", "historyCommitted")
        same_positive("GI frame", row["frameSequence"], gi["frameSequence"], gi["historyFrameSequence"])
        rays = unsigned(gi["rays"], "rays", 1, 2**32 - 1)
        unsigned(gi["hits"], "hits", 1, rays)
        for key in ("invalidSamples", "failureMask", "reflectedRays"):
            unsigned(gi[key], key, 0, 0)
        passes = gi["executedPasses"]
        require(gi["view"] == "history" and isinstance(passes, list) and
                len(passes) == len(GI_PASSES) and set(passes) == set(GI_PASSES),
                f"Incomplete GI execution at tick {row['tick']}")

    final = rows[-1]["diffuseGI"]
    for key in ("requested", "completed", "historySampled", "historyCommitted", "frameSequence",
                "historyFrameSequence", "rays", "hits", "invalidSamples", "reflectedRays"):
        field = "litReflectionRays" if key == "reflectedRays" else "diffuseGI" + key[0].upper() + key[1:]
        require(type(diagnostics[field]) is type(final[key]) and diagnostics[field] == final[key],
                f"Final GI report differs for {field}")
    # AuthoredLivingRoomSample reports the diagnostic enum in ResourceDiagnostic.
    messages = report["resourceDiagnostics"]
    require(isinstance(messages, list) and all(isinstance(line, str) for line in messages),
            "Invalid resource diagnostics")
    displays = [line for line in messages if line.startswith("Opaque GI diagnostic display ")]
    require(len(displays) == 1 and displays[0].startswith("Opaque GI diagnostic display 3;"),
            "Missing presented GI history view")
    features = report["visualContractReceipt"]["renderExecutionReceipt"]["features"]
    reflection = [feature for feature in features if feature["phase"] == "reflection"]
    require(len(reflection) == 1, "Expected one GI reflection feature")
    feature = reflection[0]
    flags(feature, True, "selected")
    flags(feature["readiness"], True, "executed")
    names = feature["graphPassNames"]
    same_positive("GI pass count", feature["graphPassCount"], feature["executedGraphPassCount"],
                  len(names), len(GI_PASSES))
    require(isinstance(names, list) and all(isinstance(name, str) and not name.startswith("SSR") for name in names)
            and all(names.count(name) == 1 for name in final["executedPasses"]), "Missing executed GI passes")


def validate_instancing(study, result, launch, report, rows):
    enabled = study.get("deferredInstancing", False)
    require(type(enabled) is bool and launch["arguments"].count("--deferred-instancing") == int(enabled),
            "Deferred batch option differs from launch")
    final = report["renderDiagnostics"].get("deferredInstancing")
    if not enabled:
        require(final is None and "deferredInstancing" not in result and
                all("deferredInstancing" not in row for row in rows), "Unexpected instancing report")
        return
    require(result["pipeline"] == "deferred" and result["scene"] != "rainfall-gorge" and
            final == result["deferredInstancing"] == rows[-1]["deferredInstancing"],
            "Mismatched Deferred batch summary")
    for row in rows:
        work = row["deferredInstancing"]
        flags(work, True, "requested", "preflightSucceeded")
        same_positive("batch sequence", row["frameSequence"], work["frameSequence"])
        same_positive("complete batches", work["batches"], work["plannedBatches"])
        count = same_positive("packet count", work["instances"], work["plannedPackets"], work["executedPackets"])
        require(unsigned(work["fallbackBatches"], "fallback count") == 0 and
                unsigned(work["draws"], "draw count", 1) < count and work["batches"] <= work["draws"],
                f"Incomplete Deferred batch at tick {row['tick']}")


def validate_submission(study, report, rows):
    path = study.get("renderPath", "direct")
    require(path in ("direct", "gpu-driven"), "Unsupported render path")
    if ("renderPath" not in study and path == "direct" and
            all("submission" not in row for row in rows)):
        # Pre-tier Direct windows have an exclusive Direct launch and receipt.
        return
    for row in rows:
        lane = row["submission"]
        require(lane["selectedTier"] == lane["executedTier"] and lane["tierFallbackReason"] == "None",
                "A submission fallback cannot qualify a temporal comparison")
        direct = unsigned(lane["directOpaqueDraws"], "direct draws")
        batches = unsigned(lane["indirectOpaqueBatches"], "indirect batches")
        packets = unsigned(lane["indirectSourcePackets"], "source packets")
        if path == "direct":
            require(lane["executedTier"] == "Direct" and not batches and not packets and
                    row["opaqueDraws"] == direct, "Unexpected Direct lane work")
        else:
            require(lane["executedTier"] in ("IndirectGrouped", "GPUResidentScene") and
                    not direct and 0 < batches <= packets and
                    (row["opaqueDraws"] is None or 0 < row["opaqueDraws"] <= batches),
                    "Missing GPU work or unexpected Direct submission")
    diagnostics = report["renderDiagnostics"]
    end = rows[-1]["submission"]
    require(diagnostics["renderPolicySelectedTier"] == end["selectedTier"] and
            diagnostics["renderPolicyTierFallbackReason"] == end["tierFallbackReason"] and
            diagnostics["renderPolicyExecutedTier"] == end["executedTier"] and
            diagnostics["gpuDrivenOpaqueDirectDrawCount"] == end["directOpaqueDraws"] and
            diagnostics["gpuDrivenOpaqueIndirectBatchCount"] == end["indirectOpaqueBatches"] and
            diagnostics["gpuDrivenOpaqueSubmittedSourcePacketCount"] == end["indirectSourcePackets"],
            "Final submission does not match its receipt")
    summary = study["results"][0]["submission"]
    require(summary["tier"] == end["executedTier"] and
            unsigned(summary["directOpaqueDraws"], "direct draws") == end["directOpaqueDraws"] and
            unsigned(summary["indirectOpaqueBatches"], "indirect batches") == end["indirectOpaqueBatches"] and
            unsigned(summary["indirectOpaquePackets"], "source packets") == end["indirectSourcePackets"] and
            summary["executedOpaqueDraws"] == rows[-1]["opaqueDraws"] and
            type(summary["executedOpaqueDraws"]) is type(rows[-1]["opaqueDraws"]),
            "Study summary differs from the final submission")
    if rows[-1]["opaqueDraws"] is None:
        flags(diagnostics, False, "opaqueExecutedDrawCountAvailable")
        require(unsigned(diagnostics["opaqueExecutedDrawCount"], "unobserved draw count") == 0,
                "Unobserved draw count carried an invented value")


def validate_final_frame(rows, report):
    last = rows[-1]
    post = report["visualContractReceipt"]["renderExecutionReceipt"]["postProcess"]
    flags(post, last["historySampled"], "historyAvailableBefore", "historySampled")
    require(unsigned(post["historyResetReasons"], "receipt history mask") == last["historyResetReasons"],
            "Mismatched final history")
    for key, row in (("currentJitterPixels", last), ("previousJitterPixels", rows[-2])):
        values = post[key]
        require(isinstance(values, list) and len(values) == 2 and
                all(math.isclose(jitter(v), row[k], abs_tol=1e-6)
                    for v, k in zip(values, ("jitterX", "jitterY"))), f"Mismatched {key}")
    diagnostics = report["renderDiagnostics"]
    for key, name in (("visibleObjects", "visibleObjectCount"),
                      ("transparentDraws", "transparentExecutedDrawCount"),
                      ("shadowDraws", "directionalShadowDrawCount"),
                      ("localShadowDraws", "localShadowCasterDrawCount"),
                      ("transparentOrderHash", "transparentOrderHash")):
        require(unsigned(diagnostics[name], name) == last[key], f"Mismatched {key}")
    if last["opaqueDraws"] is not None:
        flags(diagnostics, True, "opaqueExecutedDrawCountAvailable")
        require(unsigned(diagnostics["opaqueExecutedDrawCount"], "opaque draws") == last["opaqueDraws"],
                "Mismatched opaque draws")


def read_window(root):
    try:
        return _read_window(root.resolve(strict=True))
    except (KeyError, TypeError, IndexError, OSError) as exc:
        raise ValueError(f"Incomplete temporal capture: {exc}") from exc


def _read_window(root):
    study = document(root, "study.json")
    require(study["schema"] == "RVX.RealSceneStudy" and unsigned(study["schemaVersion"], "study version") == 1 and
            study["runId"] == root.name and study["probe"] == "none" and
            study["showcaseProfile"] in ("realtime", "cinematic") and
            isinstance(study["results"], list) and len(study["results"]) == 1,
            "Expected one native 2K scene and pipeline")
    require(study.get("showcaseTour", False) is False and study["view"] not in ("walkthrough", "play"),
            "Screen-space comparisons require a stationary camera")
    count = unsigned(study["captureWindow"], "window length", 2, 32)
    end = unsigned(study["captureTick"], "capture tick", count)
    result = study["results"][0]
    views = {"bistro-showcase": ("hero", "street", "overview", "interior"),
             "roadside-station": ("hero", "bay", "detail"), "authored-living-room": ("hero",),
             "rainfall-gorge": ("hero", "shore", "forest", "cascade", "vista")}
    require(study["view"] in views[result["scene"]] and result["pipeline"] in ("deferred", "forward-plus"),
            "Unsupported scene or static view")
    stem = result["scene"] + "-" + result["pipeline"]
    require(result["runId"] == f"{root.name}-{stem}", "Mismatched run identity")
    sha(result["catalogSha256"])
    window = document(root, stem + "-window.json", result["windowSha256"])
    report = document(root, stem + ".json", result["reportSha256"])
    native = document(root, stem + "-native.json", result["nativeSha256"])
    launch = document(root, stem + "-launch.json")
    validate_launch(launch, study, result, report, stem)
    validate_native(native, report["renderDiagnostics"], study["backend"])
    validate_presentation(study, result, report)
    receipt = report["visualContractReceipt"]
    rows = window["frames"]
    require(window["schema"] == "RVX.TemporalCaptureWindow" and
            unsigned(window["schemaVersion"], "window version") == 1 and
            isinstance(rows, list) and len(rows) == count, "Incomplete capture window")
    same_positive("width", study["width"], window["width"], SIZE[0])
    same_positive("height", study["height"], window["height"], SIZE[1])
    previous_revision = 0
    for i, row in enumerate(rows):
        offset = count - i - 1
        tick = end - offset
        name = stem + (f"-frame-{tick}" if offset else "") + ".ppm"
        flags(row, True, "taaExecuted", "aoExecuted", "aoConsumed", "iblExecuted")
        flags(row, False, "fallbackUsed")
        validate_history(row, i)
        same_positive("tick", row["tick"], tick)
        same_positive("request ID", row["requestId"], i + 1)
        same_positive("frame sequence", row["frameSequence"], report["presentedFrameSequence"] - offset)
        same_positive("temporal epoch", row["temporalEpoch"], report["renderDiagnostics"]["temporalEpoch"])
        for key, target in (("configurationRevision", "captureConfigurationRevision"),
                            ("surfaceGeneration", "captureSurfaceGeneration"),
                            ("cameraIdentity", "captureCameraEntityPacked"),
                            ("sceneRuntimeId", "captureSceneRuntimeId")):
            same_positive(key, row[key], receipt[target])
        previous_revision = unsigned(row["sourceSceneRevision"], "scene revision", max(1, previous_revision))
        for key in ("visibleObjects", "transparentDraws", "shadowDraws", "localShadowDraws",
                    "transparentOrderHash", "drawPlanHash"):
            unsigned(row[key], key)
        if row["executedObjectIdHash"] is not None:
            unsigned(row["executedObjectIdHash"], "object hash", 1)
        if row["opaqueDraws"] is not None:
            unsigned(row["opaqueDraws"], "opaqueDraws")
        if "vegetationVelocityDraws" in row:
            unsigned(row["vegetationVelocityDraws"], "vegetationVelocityDraws")
        jitter(row["jitterX"])
        jitter(row["jitterY"])
        require(row["image"] == name, f"Unexpected image name at tick {tick}")
        image = artifact(root, name, row["imageSha256"])
        header = ppm_header()
        with image.open("rb") as stream:
            require(stream.read(len(header)) == header and
                    image.stat().st_size == len(header) + SIZE[0] * SIZE[1] * 3, f"Invalid P6 file {name}")
    require(sha(rows[-1]["imageSha256"]) == sha(result["imageSha256"]) and
            previous_revision == receipt["captureSceneRevision"], "Final window image differs")
    validate_instancing(study, result, launch, report, rows)
    validate_submission(study, report, rows)
    validate_room_history(study, result, report, rows)
    validate_final_frame(rows, report)
    return study, rows


def ppm_header():
    return f"P6\n{SIZE[0]} {SIZE[1]}\n255\n".encode("ascii")


def frame_luma(root, row):
    raw = artifact(root, row["image"]).read_bytes()
    header = ppm_header()
    require(hashlib.sha256(raw).hexdigest() == sha(row["imageSha256"]) and raw.startswith(header) and
            len(raw) == len(header) + SIZE[0] * SIZE[1] * 3, "Changed or malformed RGB8 P6 readback")
    rgb = np.frombuffer(raw, np.uint8, offset=len(header)).reshape(SIZE[1], SIZE[0], 3).astype(np.float32)
    return (rgb[:, :, 0] * .2126 + rgb[:, :, 1] * .7152 + rgb[:, :, 2] * .0722).round().astype(np.uint8)


def measure(lumas):
    require(len(lumas) >= 2 and lumas.ndim == 3, "Two or more frames required")
    peak_delta = np.zeros(lumas.shape[1:], np.uint8)
    pairs = []
    for a, b in zip(lumas, lumas[1:]):
        change = np.abs(a.astype(np.int16) - b).astype(np.uint8)
        np.maximum(peak_delta, change, out=peak_delta)
        pairs.append(dict(meanAbsY8=float(change.mean()), p99AbsY8=float(np.percentile(change, 99)),
                          above16=int((change > 16).sum()), above64=int((change > 64).sum())))
    h, w = peak_delta.shape
    require(w % TILE == h % TILE == 0, "Tile dimensions must be exact")
    def tiles(image):
        return image.reshape(h // TILE, TILE, w // TILE, TILE).swapaxes(1, 2)
    activity = tiles(peak_delta)
    # Count strong changes in the same area. A single white pixel is not
    # evidence that a whole object disappeared.
    score = activity.astype(np.float32).mean(axis=(2, 3))
    hot = []
    for index in np.argsort(-score, axis=None, kind="stable"):
        iy, ix = map(int, np.unravel_index(index, score.shape))
        if score[iy, ix] <= 0 or len(hot) == 12:
            break
        x, y = ix * TILE, iy * TILE
        if any(abs(t["x"] - x) <= TILE and abs(t["y"] - y) <= TILE for t in hot):
            continue
        samples = lumas[:, y:y+TILE, x:x+TILE]
        worst = np.abs(np.diff(samples.astype(np.int16), axis=0)).mean(axis=(1, 2))
        hot.append(dict(x=x, y=y, size=TILE, peakMeanY8=float(score[iy, ix]),
                        maxPair=int(worst.argmax()), meanY8=samples.mean(axis=(1, 2)).round(3).tolist(),
                        above64=int((activity[iy, ix] > 64).sum())))
    return dict(pairs=pairs, meanAbsY8=float(np.mean([p["meanAbsY8"] for p in pairs])),
                anyStepAbove16=int((peak_delta > 16).sum()), anyStepAbove64=int((peak_delta > 64).sum()),
                largestTileAbove64=int((activity > 64).sum(axis=(2, 3)).max()), hotspots=hot)


def analyze(root):
    root = root.resolve(strict=True)
    study_hash = digest(artifact(root, "study.json"))
    study, rows = read_window(root)
    result = study["results"][0]
    images = np.stack([frame_luma(root, row) for row in rows])
    metrics = measure(images)
    # Recheck the inventory after decoding, before sealing the result.
    require((study, rows) == read_window(root) and study_hash == digest(root / "study.json"),
            "Study changed during analysis")
    identities = {}
    for key in ["sourceSceneRevision", "visibleObjects", "opaqueDraws", "transparentDraws",
                "shadowDraws", "localShadowDraws", "executedObjectIdHash", "transparentOrderHash"]:
        values = [row[key] for row in rows]
        identities[key] = dict(available=all(v is not None for v in values),
                               distinct=len(set(values)), values=values)
    diagnostic = {}
    if study.get("roomGIView") == "history":
        diagnostic = {key: study[key] for key in ("roomGIView", "roomGISeed", "roomExposureEV100")}
    return dict(schema="RVX.TemporalWindowMetrics", schemaVersion=1, runId=study["runId"], **diagnostic,
                scene=result["scene"], backend=study["backend"], view=study["view"],
                renderPath=study.get("renderPath", "direct"),
                executedTiers=[row.get("submission", {}).get("executedTier") for row in rows],
                profile=study["showcaseProfile"], pipeline=result["pipeline"],
                studySha256=study_hash, windowSha256=result["windowSha256"],
                executableSha256=study["executableSha256"], catalogSha256=result["catalogSha256"],
                ticks=[row["tick"] for row in rows], jitter=[[row["jitterX"], row["jitterY"]] for row in rows],
                historyFrames=sum(row["historySampled"] and row["historyCommitted"] for row in rows),
                stationaryCoverageFrames=sum(row["stationaryRasterCoverage"] for row in rows),
                identities=identities, metrics=metrics, visualApproval=False)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("study", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = analyze(args.study.resolve(strict=True))
    with args.output.open("x", encoding="utf-8") as f:
        json.dump(result, f, indent=2, allow_nan=False)
        f.write("\n")
    metrics = result["metrics"]
    print(result["runId"], metrics["meanAbsY8"], metrics["anyStepAbove64"], metrics["hotspots"][:1])

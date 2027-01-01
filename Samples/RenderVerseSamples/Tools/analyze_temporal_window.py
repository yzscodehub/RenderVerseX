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

# These are the only audited sampling windows. Compare implies mask audit
# in the engine, so the corresponding launch has no separate audit switch.
GORGE_SAMPLING = {"full": 4, "compare": 13, "alpha": 5, "shared": 6, "compare-shared": 15, "both": 7}
# Keep the original mask audit matrix independent of first-hit experiments.
GORGE_SCREEN = {mode + suffix: base | options
                for mode, base in (("trace", 16), ("verify", 48))
                for suffix, options in (("", 0), ("-alpha", 1), ("-shared", 2), ("-both", 3))}
GORGE_GATHER = {"gather": 64, "gather-alpha": 65, "control-alpha": 1}
CACHE_MODES = ("source", "fill", "verify", "reuse")
GORGE_SURFACE = {f"surface-{mode}{suffix}": flags for mode in CACHE_MODES
                 for suffix, flags in (("", 193), ("-full", 192))}
GORGE_RADIANCE = {f"radiance-{mode}{suffix}": flags for mode in CACHE_MODES
                  for suffix, flags in (("", 321), ("-full", 320))}
ADAPTIVE_MODES = ("observe", "reuse")
GORGE_ADAPTIVE = {f"adaptive-{mode}{suffix}": flags for mode in ADAPTIVE_MODES
                  for suffix, flags in (("", 577), ("-full", 576))}
SAMPLING_ARMS = GORGE_SURFACE | GORGE_RADIANCE | GORGE_ADAPTIVE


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


def validate_budget(study, args, diagnostics):
    fields = ("workBudget", "shutdownWorkBudget")
    if "renderBudgetMiB" not in study:
        require("--render-budget-mib" not in args and not any(k in diagnostics for k in fields),
                "Undeclared render work budget")
        return None
    mib = unsigned(study["renderBudgetMiB"], "render budget", 1, 2**32 - 1)
    limit = mib << 20
    for field in fields:
        budget = diagnostics[field]
        unsigned(budget["schemaVersion"], "budget schema", 1, 1)
        flags(budget, True, "enabled")
        for key in ("io", "decoded", "queued", "staging", "device"):
            unsigned(budget["limits"][key], key, limit, limit)
        for key in ("poolRejections", "deniedUploads"):
            unsigned(budget[key], key, 0, 0)
        peak = unsigned(budget["peakDevice"], "peak device", 1, limit)
        charged = sum(unsigned(budget["used"][key], key)
                      for key in ("staging", "resident", "retiring"))
        require(charged <= peak and (field != "shutdownWorkBudget" or charged == 0),
                "Inconsistent or outstanding device charges")
    same_positive("budget epoch", *(diagnostics[k]["epoch"] for k in fields))
    require(diagnostics["workBudget"]["peakDevice"] <= diagnostics["shutdownWorkBudget"]["peakDevice"],
            "Peak reset before shutdown")
    return mib


def validate_cache_request(sampling_flags, surface_mode, radiance_mode, adaptive_mode=None):
    require((surface_mode in CACHE_MODES if sampling_flags in (192, 193) else surface_mode is None) and
            (radiance_mode in CACHE_MODES if sampling_flags in (320, 321) else radiance_mode is None) and
            (adaptive_mode in ADAPTIVE_MODES if sampling_flags in (576, 577) else adaptive_mode is None),
            "Missing, unexpected or mixed SceneGI sampling modes")


def validate_launch(launch, study, result, report, stem, *, sampling_flags=None, surface_mode=None,
                    radiance_mode=None, adaptive_mode=None):
    args = launch["arguments"]
    require(sampling_flags is None or "sceneGI" in study, "Sampling requires a SceneGI capture")
    validate_cache_request(sampling_flags, surface_mode, radiance_mode, adaptive_mode)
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
    budget = validate_budget(study, args, report["renderDiagnostics"])
    if budget is not None:
        expected["--render-budget-mib"] = budget
    if "sceneGI" in study:
        require(study.get("renderPath") in ("direct", "gpu-driven"), "Missing SceneGI submission path")
        unsigned(report["schemaVersion"], "SceneGI report schema", 36, 36)
        ready, runtime = report["readiness"], report["runtimeComposition"]
        flags(ready, True, "waitRequested", "ready")
        flags(runtime, True, "runtimeOnlyComposition", "cookedShaderProvider",
              "qualifiedCookedShaderProvider", "cookedResourcePolicy")
        flags(runtime, False, "sourceShaderFallbackEnabled")
        shader_root = study["cookedShaderRoot"]
        require(isinstance(shader_root, str) and shader_root.strip() and
                (PureWindowsPath(shader_root).is_absolute() or Path(shader_root).is_absolute()) and
                ".." not in PureWindowsPath(shader_root).parts and
                runtime["cookedShaderRoot"] == shader_root and
                runtime["shaderProgramProvider"] == "CookedShaderArtifactV2" and runtime["diagnostic"] == "",
                "SceneGI did not use the declared cooked shader provider and root")
        expected["--scene-gi"] = study["sceneGI"]
        expected["--scene-gi-samples"] = unsigned(study["sceneGISamples"], "SceneGI samples", 1, 8)
        expected["--fixed-delta"] = "0.0166666666666667"
        expected["--cooked-shader-root"] = study["cookedShaderRoot"]
        expected["--ready-max-frames"] = min(10000, max(2400, study["captureTick"] + 240))
        if study.get("instancingDisabled", False):
            expected["--instancing"] = "disabled"
        timeout = unsigned(launch["readyTimeoutMs"], "timeout", 1, 3600000)
        same_positive("readiness deadline", ready["timeoutMs"], timeout)
        same_positive("readiness frame limit", ready["maximumFrames"], expected["--ready-max-frames"])
        require(args.count("--ready-timeout-ms") == 1 and
                args[args.index("--ready-timeout-ms")+1] == timeout, "Wrong readiness timeout")
        switches = {"--smoke", "--wait-ready", "--diagnostics", "--validation"}
        if sampling_flags is not None:
            validate_sampling_flags(sampling_flags)
            extra = []
            if sampling_flags & 1:
                mask = "compare" if sampling_flags & 8 else "alpha"
                expected["--scene-gi-mask"] = mask
                extra.extend(("--scene-gi-mask", mask))
            if sampling_flags & 2:
                extra.append("--scene-gi-probes")
                switches.add("--scene-gi-probes")
            if sampling_flags & (16 | 64) or sampling_flags == 1:
                require(study["showcaseProfile"] == "realtime" and study["renderPath"] == "direct" and
                        result["pipeline"] == "deferred" and study["sceneGI"] == "diffuse" and
                        study["sceneGISamples"] == 1, "Invalid SceneGI sampling capture")
            if sampling_flags & 64:
                switches.add("--scene-gi-gather")
                extra.append("--scene-gi-gather")
                if sampling_flags & 128:
                    expected["--scene-gi-surface"] = surface_mode
                    extra.extend(("--scene-gi-surface", surface_mode))
                elif sampling_flags & 256:
                    expected["--scene-gi-radiance"] = radiance_mode
                    extra.extend(("--scene-gi-radiance", radiance_mode))
                elif sampling_flags & 512:
                    expected["--scene-gi-adaptive"] = adaptive_mode
                    extra.extend(("--scene-gi-adaptive", adaptive_mode))
            elif sampling_flags & 16:
                mode = "verify" if sampling_flags & 32 else "trace"
                expected["--scene-gi-screen"] = mode
                extra.extend(("--scene-gi-screen", mode))
            elif sampling_flags & 4 and not sampling_flags & 8:
                extra.append("--scene-gi-mask-audit")
                switches.add("--scene-gi-mask-audit")
            start = args.index("--scene-gi")
            group = ["--scene-gi", "diffuse", "--scene-gi-samples", "1", *extra]
            require(args[start:start+len(group)] == group, "Wrong SceneGI sampling launch")
        if study.get("deferredInstancing", False):
            switches.add("--deferred-instancing")
        supplied = [k for k in args if isinstance(k, str) and k.startswith("--")]
        allowed = switches | set(expected) | {"--ready-timeout-ms"}
        require(len(supplied) == len(set(supplied)) and allowed <= set(supplied) <= allowed | {"--borderless-window"}
                and len(args) == len(supplied) + len(expected) + 1, "Unexpected SceneGI launch controls")
    else:
        require(not any(isinstance(k,str) and k.startswith("--scene-gi") for k in args),
                "Undeclared SceneGI option")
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
LAYER_PASSES = GI_PASSES[:4] + ("DiffuseGIPointSpatial1", "DiffuseGIPointSpatial2",
                               "DiffuseGIEnvironmentResolve") + GI_PASSES[4:]


def validate_split_readiness(feature):
    unsigned(feature["featureSchemaVersion"], "feature schema", 1, 1)
    flags(feature, True, "selected")
    flags(feature, False, "fallbackUsed")
    for key in ("selectedFallbackFeatureId", "fallbackForFeatureId"):
        unsigned(feature[key], key, 0, 0)
    ready = feature["readiness"]
    flags(ready, True, "compiled", "hardwareSupported", "implementationSupported",
          "pipelineReady", "inputsReady", "executed")
    require(feature["diagnostic"] == ready["diagnostic"] == "", "Unexpected owner diagnostic")


def uses_banded_scene_gi(study, sampling_flags):
    if study.get("backend") != "vulkan" or study.get("sceneGI") != "lit" or sampling_flags is not None:
        return False
    width = unsigned(study["width"], "SceneGI width", 1)
    height = unsigned(study["height"], "SceneGI height", 1)
    samples = unsigned(study["sceneGISamples"], "SceneGI samples", 1, 8)
    # The original combined counter budget selects bands. The effective
    # per-lobe path limit is separate and remains 64 for admitted lit work.
    combined_limit = 0xffffffff // width // height // samples // 4
    return 32 <= combined_limit < 64


def validate_window_bands(content, study, rows, sampling_flags):
    banded = uses_banded_scene_gi(study, sampling_flags)
    expected = set()
    if banded:
        width, height, samples = study["width"], study["height"], study["sceneGISamples"]
        for row in rows:
            frame = unsigned(row["frameSequence"], "banded capture frame", 1)
            expected.add(f"RVX_GI_BANDS frame={frame} width={width} height={height} spp={samples} "
                         f"count=8 mask=255 rows={height} pixels={width * height}")
        require(len(expected) == len(rows) and expected, "Missing or repeated SceneGI capture frame identities")
    marker = re.compile("RVX_GI_BANDS", re.IGNORECASE | re.ASCII)
    for line in content.splitlines():
        match = marker.search(line)
        if match is None:
            continue
        offset = match.start()
        record = line[offset:]
        require((offset == 0 or line[offset - 1].isspace()) and record in expected,
                "Unexpected or invalid SceneGI band completion")
        expected.remove(record)
    require(not expected, f"Missing SceneGI band completion for {len(expected)} capture frame(s)")


def validate_gi_owners(features, evidence, *, layers=False, ssr_mips=0, probes=False, gather=False, banded=False):
    """Read a room study from either side of the feature split. Never retry a failed new receipt as legacy."""
    split = "diffuseGIFeatureId" in evidence
    if split:
        unsigned(evidence["diffuseGIFeatureId"], "GI owner", 13, 13)
    unsigned(ssr_mips, "SSR mips", 0, 32)
    gi = list(LAYER_PASSES if layers else GI_PASSES)
    if banded:
        require(split and not layers and not probes and not gather and not ssr_mips,
                "Banded SceneGI requires an exclusive lighting owner")
        gi[2:2] = [f"RayTracedDiffuseGIBand{index}" for index in range(1, 8)]
    if gather:
        require(split and not layers and not probes, "Probe gather requires an exclusive SceneGI owner")
        gi.insert(1, "DiffuseGIProbePlan8")
        gi.insert(3, "DiffuseGIProbeGather8")
    if probes:
        require(split and not layers, "Probe selection requires the SceneGI owner")
        gi.insert(1, "DiffuseGIProbeSelection")
    ssr = (["SSRHiZBase"] + ["SSRHiZReduce"] * (ssr_mips - 1) +
           ["SSRHiZTrace", "SSRProbeIBLResolve"]) if ssr_mips else []
    expected = {9: ("reflection", ssr if split else gi + ssr)}
    if split:
        expected[13] = ("lighting", gi)
    for feature in features:
        owner = unsigned(feature.get("featureId"), "feature id", 1)
        names = feature.get("graphPassNames")
        require(isinstance(names, list) and all(isinstance(n, str) for n in names), "Invalid pass list")
        if owner not in (9, 13):
            require(feature["phase"] != "reflection" and
                    not any(n.startswith(("DiffuseGI", "RayTracedDiffuseGI", "SSR")) for n in names),
                    "GI or reflection work belongs to another feature")
            continue
        require(owner in expected, "Duplicate or unmarked GI/reflection feature")
        phase, passes = expected.pop(owner)
        require(feature["phase"] == phase and names == passes and feature["requirement"] == "required",
                "Wrong GI or reflection owner, phase or pass order")
        if split:
            validate_split_readiness(feature)
        else:
            unsigned(feature["featureSchemaVersion"], "feature schema", 1, 1)
            flags(feature, True, "selected")
            flags(feature, False, "fallbackUsed")
            flags(feature["readiness"], True, "executed")
        flags(feature, not passes, "contractCompletedWithoutGraphWork")
        for key in ("graphPassCount", "executedGraphPassCount"):
            unsigned(feature[key], key, len(passes), len(passes))
    require(not expected, "Missing GI or reflection feature")
    return gi + ssr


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


def validate_sampling_flags(value):
    mask = unsigned(value, "sampling flags", 1, 577)
    if mask >= 64:
        require(mask in (64, 65, 192, 193, 320, 321, 576, 577), "Invalid gather flags")
    elif mask >= 16:
        require(mask in GORGE_SCREEN.values(), "Invalid screen first-hit flags")
    else:
        require(not mask & 8 or mask & 5 == 5, "Incomplete opacity comparison")
    return mask


def validate_screen_sampling(screen, traced, materials, verify):
    """Mirror RenderSceneGIScreenStats::Matches, including disabled scenes."""
    unsigned(traced, "traced receivers", 1, 0xffffffff)
    unsigned(materials, "SceneGI materials", 1, 0xffffffff)
    require(type(verify) is bool, "Invalid verification mode")
    outcomes = ("matched", "differentMaterial", "differentPosition", "differentNormal", "differentTransport")
    fields = {"attempted", "proposed", "reused", "hardwareFirst", "eligibleSlots", "sceneBlocked", *outcomes}
    require(isinstance(screen, dict) and set(screen) == fields, "Unexpected screen sampling schema")
    for key in fields:
        unsigned(screen[key], key, 0, 0xffffffff)
    proposed, reused = screen["proposed"], screen["reused"]
    eligible, blocked = screen["eligibleSlots"], screen["sceneBlocked"]
    require(screen["attempted"] == traced and proposed <= traced and
            reused == (0 if verify else proposed) and screen["hardwareFirst"] + reused == traced and
            sum(screen[k] for k in outcomes) == (proposed if verify else 0),
            "Invalid screen first-hit partition")
    require(eligible <= materials and blocked <= 1 and not (blocked and eligible) and (eligible or not proposed),
            "Invalid screen material eligibility")


def validate_adaptive_sampling(adaptive, gather, mode, frame):
    """Check full fallback groups, historical admission and the two donor decisions."""
    fields = {"fullQuads", "surfaceRejected", "materialRejected", "motionRejected", "historyRejected",
              "plannedQuads", "plannedMasked", "testedQuads", "contactRejected", "varianceRejected",
              "safeQuads", "safeMasked", "sharedQuads", "physicalFallback", "failures"}
    require(isinstance(adaptive, dict) and set(adaptive) == {"mode", "sourceFrame", *fields},
            "Unexpected adaptive sampling schema")
    require(mode in ADAPTIVE_MODES and adaptive["mode"] == mode, "Wrong adaptive sampling mode")
    unsigned(frame, "adaptive frame", 1)
    source = unsigned(adaptive["sourceFrame"], "adaptive source frame")
    for key in fields:
        unsigned(adaptive[key], key, 0, 0xffffffff)
    full, planned, safe = adaptive["fullQuads"], adaptive["plannedQuads"], adaptive["safeQuads"]
    planned_masked, safe_masked = adaptive["plannedMasked"], adaptive["safeMasked"]
    fallback, physical = gather["fallbackReceivers"], adaptive["physicalFallback"]
    require((source == frame - 1 if source else not planned), "Invalid adaptive source frame or cold plan")
    rejected = sum(adaptive[key] for key in ("surfaceRejected", "materialRejected", "motionRejected", "historyRejected"))
    require(not adaptive["failures"] and 4 * full <= fallback and
            full <= (gather["width"] // 8) * (gather["height"] // 8) * 16 and
            full == rejected + planned and planned_masked <= planned and
            planned == adaptive["testedQuads"] == adaptive["contactRejected"] + adaptive["varianceRejected"] + safe and
            safe_masked <= min(safe, planned_masked) and safe - safe_masked <= planned - planned_masked,
            "Inconsistent adaptive plan or safety counts")
    require(adaptive["sharedQuads"] == (safe if mode == "reuse" else 0) and
            fallback == physical + 2 * adaptive["sharedQuads"] and physical >= 2 * planned,
            "Inconsistent adaptive fallback partition")
    return physical


def validate_gather_sampling(data, receivers, segments, shadows, *, adaptive_mode=None, frame=None):
    """Validate the original tile plan separately from actual physical fallback work."""
    gather = data["gather"]
    fields = {"width", "height", "dispatchWidth", "dispatchHeight", "activeProbes", "probeDirections",
              "fallbackReceivers", "plannedFallback", "gatheredReceivers", "resolvedFallback",
              "probeRays", "fallbackRays", "plannedProbes", "plannedReceivers", "invalidPlans"}
    require(isinstance(gather, dict) and set(gather) == fields, "Unexpected gather sampling schema")
    for key in fields:
        unsigned(gather[key], key, 0, 0xffffffff)
    width, height = gather["width"], gather["height"]
    columns, rows = (width + 7) // 8, (height + 7) // 8
    require((width, height) == SIZE and width and height and
            gather["dispatchWidth"] == 4 * columns and gather["dispatchHeight"] == rows,
            "Wrong native or 8x8 gather dispatch extent")
    unsigned(receivers, "gather receivers", 1, width * height)
    unsigned(shadows, "gather shadow rays", 0, 0xffffffff)
    active, fallback, gathered = gather["activeProbes"], gather["fallbackReceivers"], gather["gatheredReceivers"]
    physical = (validate_adaptive_sampling(data["adaptive"], gather, adaptive_mode, frame)
                if adaptive_mode is not None else fallback)
    require(not gather["invalidPlans"] and active == gather["plannedProbes"] <= (width // 8) * (height // 8) and
            gather["probeDirections"] == 4 * active and 4 * active <= gathered <= 64 * active and
            fallback == gather["plannedFallback"] == gather["resolvedFallback"] and
            receivers == gather["plannedReceivers"] == gathered + fallback and
            data["tracedReceivers"] == active + physical and
            data["sharedReceivers"] == gathered - active + (fallback - physical),
            "Inconsistent probe plan, dispatch or gather counts")
    # With no suitable tiles the entire frame can legitimately take the fallback path.
    for key, directions in (("probeRays", 4 * active), ("fallbackRays", physical)):
        path_limit = segments * directions
        require(directions <= gather[key] <= min(2 * path_limit, path_limit + shadows), f"Invalid {key} budget")


def validate_cache_header(cache, mode, frame, extra_counts):
    """Bind published cache statistics to the requested mode and presented frame."""
    counts = {"capacity", "stride", "eligible", "queries", "hits", "written",
              "reused", "refreshed", "verified", "failures", *extra_counts}
    require(isinstance(cache, dict) and set(cache) == {"mode", "generation", "sourceFrame", *counts},
            "Unexpected SceneGI cache schema")
    require(mode in CACHE_MODES and cache["mode"] == mode, "Wrong SceneGI cache mode")
    unsigned(frame, "cache frame", 1)
    unsigned(cache["generation"], "cache generation", 1)
    source = unsigned(cache["sourceFrame"], "cache source")
    require(not source or (mode in ("verify", "reuse") and 1 <= frame - source <= 8),
            "Invalid cache source frame")
    for key in counts:
        unsigned(cache[key], f"cache {key}", 0, 0xffffffff)
    hits = cache["hits"]
    require(cache["queries"] == (cache["eligible"] if source else 0) and hits <= cache["queries"] and
            cache["reused"] + cache["refreshed"] == (hits if mode == "reuse" else 0) and
            cache["verified"] == (hits if mode == "verify" else cache["refreshed"]) and
            not cache["failures"], "Inconsistent SceneGI cache counts")


def validate_surface_cache(cache, mode, frame):
    validate_cache_header(cache, mode, frame, ("contended", "mismatches"))
    require(cache["capacity"] == 65536 and cache["stride"] == 48 and cache["written"] <= cache["capacity"] and
            cache["written"] + cache["contended"] == (0 if mode == "source" else cache["eligible"]) and
            not cache["mismatches"], "Inconsistent surface cache counts")


def validate_radiance_cache(cache, mode, frame, directions, segments):
    validate_cache_header(cache, mode, frame, ("collisions", "rejected", "overflow", "highResiduals",
                                               "tailSegments", "keyMisses", "underfilled", "poisoned"))
    eligible, reused = cache["eligible"], cache["reused"]
    # A cell accumulates multiple samples. Only independently traced tails may
    # contribute, and high residuals remain observations, not failed queries.
    writes = cache["written"] + cache["collisions"] + cache["rejected"] + cache["overflow"]
    traced = eligible - reused
    require(cache["capacity"] == 131072 and cache["stride"] == 32 and eligible <= directions and
            cache["hits"] + cache["keyMisses"] + cache["underfilled"] + cache["poisoned"] == cache["queries"] and
            cache["highResiduals"] <= cache["verified"] and
            reused + writes == (0 if mode == "source" else eligible) and
            traced <= cache["tailSegments"] <= traced * (segments - 1), "Inconsistent radiance cache counts")


def validate_scene_sampling(stats, expected_flags, segments, *, surface_mode=None, radiance_mode=None,
                            adaptive_mode=None, frame=None):
    """Mirror RenderSceneGISamplingStats::Matches and bind the dispatch limit."""
    validate_cache_request(expected_flags, surface_mode, radiance_mode, adaptive_mode)
    if expected_flags is None:
        require("sampling" not in stats, "Undeclared SceneGI sampling")
        return stats["receivers"]
    mask = validate_sampling_flags(expected_flags)
    data = stats.get("sampling")
    counts = ("tracedReceivers", "sharedReceivers", "maskCandidates", "fastMaskCandidates", "ignoredMaskCandidates")
    fields = {"version", "flags", "samples", "segmentLimit", *counts}
    if mask & 16:
        fields.add("screen")
    if mask & 64:
        fields.add("gather")
    if mask & 128:
        fields.add("surfaceCache")
    if mask & 256:
        fields.add("radianceCache")
    if mask & 512:
        fields.add("adaptive")
    require(isinstance(data, dict) and set(data) == fields, "Unexpected sampling schema")
    version = {64: 2, 192: 3, 320: 4, 576: 5}.get(mask & ~1, 1)
    unsigned(data["version"], "sampling version", version, version)
    unsigned(data["flags"], "sampling dispatch flags", mask, mask)
    unsigned(data["samples"], "sampling directions", 1, 1)
    unsigned(segments, "dispatch segment limit", 32, 64)
    unsigned(data["segmentLimit"], "sampling segment limit", segments, segments)
    traced, shared, total, fast, ignored = (unsigned(data[k], k, 0, 0xffffffff) for k in counts)
    if mask & 64:
        validate_gather_sampling(data, stats["receivers"], segments, stats["shadowRays"],
                                 adaptive_mode=adaptive_mode, frame=frame)
    else:
        require(traced + shared == stats["receivers"] and shared <= 15 * traced and (mask & 2 or not shared),
                "Invalid receiver partition")
    require(fast <= total and ignored <= total and (mask & 4 or not total) and (mask & 1 or not fast),
            "Invalid mask candidate accounting")
    if mask & 16:
        validate_screen_sampling(data["screen"], traced, stats["materials"], bool(mask & 32))
    if mask & 128:
        validate_surface_cache(data["surfaceCache"], surface_mode, frame)
    if mask & 256:
        gather = data["gather"]
        directions = gather["probeDirections"] + gather["fallbackReceivers"]
        validate_radiance_cache(data["radianceCache"], radiance_mode, frame, directions, segments)
    return traced


def validate_scene_counters(stats, gi, frame, mode, samples, *, sampling_flags=None, surface_mode=None,
                            radiance_mode=None, adaptive_mode=None):
    """Count secondary light evaluations only when the selected plan contains lights."""
    limit = 2**32 - 1
    unsigned(samples, "SceneGI samples", 1, 8)
    require(mode in ("diffuse", "lit"), "Invalid SceneGI mode")
    unsigned(gi["featureId"], "SceneGI owner", 13, 13)
    flags(gi, True, "requested", "completed", "historyCommitted")
    require(type(gi["historySampled"]) is bool, "Invalid SceneGI history flag")
    same_positive("SceneGI frame", frame, gi["frameSequence"], gi["historyFrameSequence"])
    unsigned(gi["exposureStateContentHash"], "SceneGI exposure identity", 1)
    for field in ("invalidSamples", "failureMask"):
        unsigned(gi[field], field, 0, 0)
    # Only a trace with every first hit reused can have zero physical rays.
    rays = unsigned(gi["rays"], "rays", 0 if sampling_flags in (16, 17, 18, 19) else 1, limit)
    hits = unsigned(gi["hits"], "hits", 0, rays)
    reflected = unsigned(gi["reflectedRays"], "reflected rays", 0, rays)
    require(type(stats["tablesReused"]) is bool and stats["litReflections"] is (mode == "lit") and
            (reflected > 0) == (mode == "lit"), "Wrong SceneGI reflection mode")
    unsigned(stats["lightContentKey"], "light content", 1)
    unsigned(stats["materials"], "SceneGI materials", 1, limit)
    for key in ("indexBuffers", "normalBuffers", "tangentBuffers", "uvBuffers", "textures"):
        unsigned(stats[key], key, int(key in ("indexBuffers", "normalBuffers")), 640)
    pixels = SIZE[0] * SIZE[1]
    unsigned(stats["receivers"], "receivers", 1, pixels)
    # Preserve the old aggregate admission test and every sampled/diffuse limit.
    legacy = min(64, limit // pixels // samples // (4 if mode == "lit" else 2))
    require(legacy >= 32, "Unsupported SceneGI segment limit")
    require(sampling_flags is None or (mode == "diffuse" and samples == 1), "Unexpected sampling mode")
    segments = 64 if mode == "lit" else legacy
    if mode == "lit":
        require(2 * segments * pixels * samples <= limit, "Unsupported SceneGI lobe budget")
    diffuse = validate_scene_sampling(stats, sampling_flags, segments, surface_mode=surface_mode,
                                      radiance_mode=radiance_mode, adaptive_mode=adaptive_mode, frame=frame) * samples
    gather = stats.get("sampling", {}).get("gather")
    if gather:
        # The original plan still counts every fallback pixel, even those
        # resolved from donors. Only actual directions consume ray budgets.
        fallback = gather["fallbackReceivers"]
        if adaptive_mode is not None:
            adaptive = stats["sampling"]["adaptive"]
            require(not adaptive["sourceFrame"] or gi["historySampled"], "Adaptive source without GI history")
            fallback = adaptive["physicalFallback"]
        diffuse = gather["probeDirections"] + fallback
        require(gather["probeRays"] + gather["fallbackRays"] == rays, "Gather physical ray totals disagree")
    # A reused opaque first hit occupies one path slot. Only the remaining
    # segments, including all visibility rays, appear in the hardware counts.
    screen = stats.get("sampling", {}).get("screen")
    reused = screen["reused"] if screen else 0
    logical_rays, logical_hits = rays + reused, hits + reused
    # Reflections count their own shadow segments. Only subtract all shadow
    # rays from the combined total when bounding transport segments.
    directions = diffuse + min(reflected, diffuse)
    min_reflections = (reflected + 2 * segments - 1) // (2 * segments)
    require(diffuse <= logical_rays - reflected <= 2 * segments * diffuse and reflected <= 2 * segments * diffuse,
            "Invalid diffuse rays or reflection budget for the SceneGI receivers and samples")
    lights = unsigned(stats["directionalCount"], "directionalCount", 0, 1)
    lights += unsigned(stats["pointCount"], "pointCount", 0, 256)
    lights += unsigned(stats["spotCount"], "spotCount", 0, 128)
    evaluations = unsigned(stats["lightEvaluations"], "light evaluations", int(lights > 0),
                           min(logical_hits, directions) if lights else 0)
    shadows = unsigned(stats["shadowRays"], "shadow rays", 0, rays if lights else 0)
    if mode == "lit":
        # The independently counted reflection and visibility views overlap.
        # Bound both decompositions separately, never subtract both together.
        bound = 2 * segments * diffuse
        require(reflected <= bound and shadows <= bound and
                0 <= rays - reflected <= bound and 0 <= rays - shadows <= bound,
                "Inconsistent SceneGI lobe totals or wrapped ray count")
    visible = unsigned(stats["shadowVisible"], "visible shadows", 0, shadows)
    unsigned(stats["shadowTruncated"], "truncated shadows", 0, 0)
    if screen or gather:
        transmission = unsigned(gi.get("transmissionSegments"), "transmission segments", 0, hits)
        require(transmission + evaluations <= logical_hits, "Overcommitted SceneGI transmission and lighting")
        # Each visibility connection starts once and only a transmission continues it.
        require(shadows <= evaluations + transmission, "Shadow continuation without transmission")
        if surface_mode is not None:
            # Cache hits save attribute fetches, never intersections. Shadow and
            # transmission hits can overlap, but neither can consult the cache.
            eligible = stats["sampling"]["surfaceCache"]["eligible"]
            require(eligible + shadows - visible <= hits and eligible + transmission <= hits,
                    "Surface cache eligibility exceeds physical shading hits")
        if radiance_mode is not None:
            # Reuse terminates a path at its physical first hit. It cannot
            # create an intersection or a visibility segment.
            cache = stats["sampling"]["radianceCache"]
            eligible = cache["eligible"]
            require(eligible + shadows - visible <= hits and eligible + transmission <= hits and
                    rays - hits - visible + cache["reused"] <= directions and
                    directions + shadows + cache["tailSegments"] <= rays,
                    "Radiance cache exceeds physical hit, miss or tail budget")
    else:
        require("transmissionSegments" not in gi, "Undeclared SceneGI transmission count")
    if screen:
        # RVXCompareScreenHit tests position, normal and transport only after a
        # same-material diffuse hit. A shadow hit can itself be transmissive.
        confirmed = screen["proposed"] - screen["differentMaterial"] if sampling_flags & 32 else 0
        require(screen["hardwareFirst"] <= rays - shadows and confirmed + shadows - visible <= hits and
                confirmed + transmission <= hits, "Inconsistent physical first-hit, shadow or transmission counts")
    require(diffuse + min_reflections <= logical_rays - shadows <= segments * directions and
            max(reflected, logical_rays - reflected) <= segments * diffuse + shadows and
            shadows <= evaluations * segments and visible <= evaluations and
            evaluations + shadows - visible <= logical_hits and 0 <= rays - hits - visible <= directions,
            "Inconsistent SceneGI transport, hit or visibility counts")


NORTHLINE_EVENTS = {401: 390, 551: 540}


def validate_northline_event(rows, end):
    """Require one exact lighting change and GI restart in the registered walkthrough interval."""
    require(end in NORTHLINE_EVENTS and len(rows) == 16, "Unexpected Northline event window")
    event = NORTHLINE_EVENTS[end]
    unsigned(rows[0]["frameSequence"], "initial Northline frame", end - 15)
    keys = {}
    for i, row in enumerate(rows):
        tick = end - 15 + i
        same_positive("Northline tick", row["tick"], tick)
        same_positive("Northline sequence", row["frameSequence"], rows[0]["frameSequence"] + i)
        on = 390 <= tick < 540
        stats, gi = row["sceneGI"], row["diffuseGI"]
        key = unsigned(stats["lightContentKey"], "light identity", 1)
        require(keys.setdefault(on, key) == key and stats["directionalCount"] == stats["pointCount"] == 1 and
                stats["spotCount"] == (9 if on else 4) and (row["localShadowDraws"] > 0) == on,
                f"Wrong light set or local shadow work at tick {tick}")
        require(gi["historySampled"] is (tick != event), f"Unexpected GI history sampling at tick {tick}")
    require(keys[False] != keys[True], "Northline switch did not change the light identity")


def validate_cache_history(rows, family):
    """Check Timeline::Begin, Publish and Readable across consecutive, individually validated frames."""
    generation = first = published = 0
    observed = {}
    for row in rows:
        frame = row["frameSequence"]
        cache = row["sceneGI"]["sampling"][family + "Cache"]
        current, source = cache["generation"], cache["sourceFrame"]
        # Only the initial generation may have been active before the window.
        # A witnessed generation change discards all previously published work.
        if generation and current != generation:
            require(current > generation, f"{family} generation regressed")
            require(not source, f"New {family} generation must start cold")
            first, published = frame, 0
        if source:
            require(source >= first, f"{family} source predates its generation")
            require(source >= published, f"{family} source regressed")
            if source in observed:
                prior = observed[source]
                minimum_writes = int(cache["hits"] > 0)
                if family == "radiance":
                    # Every table starts empty. A hit and an underfilled lookup
                    # require distinct cells, even if either cell is queried often.
                    minimum_writes = 4 * minimum_writes + int(cache["underfilled"] > 0)
                    require(not cache["poisoned"] or prior["overflow"] > 0,
                            "Poisoned radiance lookup without overflow in its observed source")
                require(prior["written"] >= minimum_writes,
                        f"{family} hit on an empty observed table or insufficient samples")
            published = source
        elif published:
            # A delayed completion can leave the last table too old to read.
            require(frame - published > 8, f"Readable {family} source disappeared within its generation")
        generation = current
        observed[frame] = cache


def validate_surface_history(rows):
    validate_cache_history(rows, "surface")


def validate_radiance_history(rows):
    validate_cache_history(rows, "radiance")


def validate_adaptive_history(rows):
    """A guide is usable only on the immediately following, continuous presentation."""
    previous = None
    for row in rows:
        stats = row["sceneGI"]
        source = stats["sampling"]["adaptive"]["sourceFrame"]
        if source:
            require(source + 1 == row["frameSequence"] and row["diffuseGI"]["historySampled"] is True and
                    row["historySampled"] is True and row["historyResetReasons"] == 0,
                    "Adaptive guide crosses a history reset")
            if previous is not None:
                require(source == previous["frameSequence"] and previous["diffuseGI"]["historyCommitted"] is True and
                        row["sourceSceneRevision"] == previous["sourceSceneRevision"] and
                        stats["lightContentKey"] == previous["sceneGI"]["lightContentKey"],
                        "Adaptive guide crosses a presentation, scene revision or lighting change")
        previous = row


def validate_scene_history(study, result, report, rows, *, northline_event=False, sampling_flags=None,
                           surface_mode=None, radiance_mode=None, adaptive_mode=None):
    mode = study["sceneGI"]
    samples = unsigned(study["sceneGISamples"], "SceneGI samples", 1, 8)
    require(mode in ("diffuse", "lit") and result["pipeline"] == "deferred" and
            study["backend"] in ("dx12", "vulkan") and study["roomGIView"] == "beauty" and
            study["roomGISeed"] is None and study["roomExposureEV100"] is None and
            not any(k in study for k in ("roomGISsr", "roomSettingsOverride", "roomGIPoint", "roomGlobalIBL")),
            "Mixed SceneGI and room controls")
    flags(study, False, "roomGI")
    flags(result, False, "roomGI")
    flags(study, study["captureTick"] == 8, "shortDiagnostic")
    view = report["visualContractReceipt"]
    if study["shortDiagnostic"]:
        flags(view, False, "deterministicQualification")
    frame = same_positive("SceneGI presentation", result["presentedFrameSequence"], report["presentedFrameSequence"])
    execution, d = view["renderExecutionReceipt"], report["renderDiagnostics"]
    light, post = execution["lighting"], execution["postProcess"]
    unsigned(execution["schemaVersion"], "render execution schema", 13, 13)
    unsigned(result["diffuseGIFeatureId"], "SceneGI owner", 13, 13)
    ssr = mode == "diffuse" and (result["scene"] != "rainfall-gorge" or study["showcaseProfile"] == "cinematic")
    flags(result, ssr, "screenSpaceReflections")
    require(("presentedSSRTrace" in d) == ssr, "SceneGI SSR selection mismatch")
    mips = 0
    if ssr:
        trace = d["presentedSSRTrace"]
        flags(trace, True, "presented", "graphExecutionFinalized", "executed", "hiZBuilt", "traceScheduled")
        same_positive("SSR presentation", frame, trace["frameSequence"])
        # SSR.cpp CalculateMipCount uses the full input extent, even for a half-resolution trace.
        mips = max(SIZE).bit_length()
        same_positive("Hi-Z passes", mips, trace["hiZMipCount"], trace["hiZPassCount"])
        same_positive("SSR passes", 1, trace["tracePassCount"], trace["resolvePassCount"])
    validate_gi_owners(execution["features"], result, ssr_mips=mips,
                       probes=sampling_flags is not None and bool(sampling_flags & 2),
                       gather=sampling_flags is not None and bool(sampling_flags & 64),
                       banded=uses_banded_scene_gi(study, sampling_flags))
    for value in (result, d, *rows):
        require(value["sceneGIRequest"] == mode, "SceneGI mode changed")
        same_positive("SceneGI samples", value["sceneGISamples"], samples)
    selected = d["sceneGI"]
    directional = int(unsigned(light["primaryDirectionalLightId"], "directional identity") != 0)
    unsigned(selected["directionalCount"], "directional selection", directional, directional)
    for key in ("point", "spot"):
        count = unsigned(selected[key+"Count"], key+" selection")
        for source in (light, d):
            unsigned(source[key+"LightAdmittedCount"], key+" admitted", count, count)
        unsigned(light[key+"LightRequestedCount"], key+" requested", count, count)
        unsigned(light[key+"LightOverflowCount"], key+" overflow", 0, 0)
    request = dict(sampling_flags=sampling_flags, surface_mode=surface_mode, radiance_mode=radiance_mode,
                   adaptive_mode=adaptive_mode)
    for row in rows:
        stats = row["sceneGI"]
        validate_scene_counters(stats, row["diffuseGI"], row["frameSequence"], mode, samples, **request)
        if not northline_event:
            for key in ("lightContentKey", "directionalCount", "pointCount", "spotCount"):
                require(stats[key] == selected[key], f"Changed static light set at tick {row['tick']}")
    if surface_mode is not None:
        validate_surface_history(rows)
    if radiance_mode is not None:
        validate_radiance_history(rows)
    if adaptive_mode is not None:
        validate_adaptive_history(rows)
    if northline_event:
        validate_northline_event(rows, study["captureTick"])
    final = rows[-1]["diffuseGI"]
    for selected_row in (result["sceneGI"], selected):
        validate_scene_counters(selected_row, final, frame, mode, samples, **request)
        require(selected_row == rows[-1]["sceneGI"], "Final scene GI counters disagree")
    if "transmissionSegments" in final:
        count = final["transmissionSegments"]
        unsigned(d.get("diffuseGITransmissionSegments"), "final transmission segments", count, count)
    else:
        require("diffuseGITransmissionSegments" not in d, "Undeclared final SceneGI transmission count")
    for key in ("requested", "completed", "frameSequence", "historyFrameSequence", "historySampled",
                "historyCommitted", "rays", "hits", "invalidSamples", "failureMask", "reflectedRays"):
        field = "litReflectionRays" if key == "reflectedRays" else "diffuseGI" + key[0].upper() + key[1:]
        require(type(d[field]) is type(final[key]) and d[field] == final[key], f"Final {field} mismatch")
    observed = d["postProcessActualExecution"]
    flags(observed, True, "available", "presentedFrameAligned", "mainView")
    same_positive("SceneGI exposure frame", frame, observed["frameFeatureSequence"],
                  observed["receiptFrameSequence"], observed["lastPresentedFrameSequence"])
    for source in (post, observed):
        flags(source, True, "exposureRequested", "exposurePipelineReady", "exposureInputsReady", "exposureExecuted")
        same_positive("SceneGI exposure", final["exposureStateContentHash"], source["exposureStateContentHash"],
                      source["taaExposureStateHash"], source["toneMapExposureStateHash"])


def validate_room_history(study, result, report, rows):
    diagnostics = report["renderDiagnostics"]
    if "sceneGI" in study:
        validate_scene_history(study, result, report, rows)
        return
    require("diffuseGITransmissionSegments" not in diagnostics and
            all("transmissionSegments" not in row.get("diffuseGI", {}) for row in rows),
            "Undeclared SceneGI transmission count")
    require(not any(k in value for value in (result, diagnostics, *rows)
                    for k in ("sceneGI", "sceneGIRequest", "sceneGISamples")) and
            "sceneGISamples" not in study, "Undeclared SceneGI diagnostics")
    execution = report["visualContractReceipt"]["renderExecutionReceipt"]
    features = execution["features"]
    if "diffuseGIFeatureId" in result or any(f.get("featureId") == 13 for f in features):
        unsigned(execution["schemaVersion"], "execution schema", 13, 13)
    if study.get("roomGIView", "beauty") == "beauty":
        require(not any("diffuseGI" in row for row in rows) and
                "diffuseGIFeatureId" not in result and
                study.get("roomGI", False) is False and result.get("roomGI", False) is False and
                diagnostics.get("diffuseGIRequested", False) is False and
                not (result["scene"] == "authored-living-room" and study["showcaseProfile"] == "cinematic"),
                "Unexpected GI window")
        disabled = [f for f in features if f.get("featureId") == 13]
        require(len(disabled) <= 1 and not any(n.startswith(("DiffuseGI", "RayTracedDiffuseGI"))
                for f in features for n in f.get("graphPassNames", [])), "Unexpected GI work")
        for owner in disabled:
            require(owner["phase"] == "lighting" and owner["graphPassNames"] == [] and
                    owner["requirement"] == "required", "Invalid disabled GI feature")
            validate_split_readiness(owner)
            flags(owner, True, "contractCompletedWithoutGraphWork")
            for key in ("graphPassCount", "executedGraphPassCount"):
                unsigned(owner[key], key, 0, 0)
        return
    require(study["roomGIView"] == "history" and result["scene"] == "authored-living-room" and
            study["showcaseProfile"] == "cinematic" and study["backend"] in ("dx12", "vulkan") and
            (study["backend"] == "dx12" or "diffuseGIFeatureId" in result) and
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
        require(("featureId" in gi) == ("diffuseGIFeatureId" in result), "Mixed GI window ownership")
        if "featureId" in gi:
            unsigned(gi["featureId"], "window GI owner", 13, 13)
        flags(gi, True, "requested", "completed", "historySampled", "historyCommitted")
        same_positive("GI frame", row["frameSequence"], gi["frameSequence"], gi["historyFrameSequence"])
        rays = unsigned(gi["rays"], "rays", 1, 2**32 - 1)
        unsigned(gi["hits"], "hits", 1, rays)
        for key in ("invalidSamples", "failureMask", "reflectedRays"):
            unsigned(gi[key], key, 0, 0)
        passes = gi["executedPasses"]
        require(gi["view"] == "history" and passes == list(GI_PASSES),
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
    validate_gi_owners(features, result)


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
    if "sceneGI" in study:
        require("renderPath" in study and all(isinstance(row.get("submission"), dict) for row in rows)
                and isinstance(study["results"][0].get("submission"), dict), "Missing SceneGI submission evidence")
    elif ("renderPath" not in study and path == "direct" and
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


def read_window(root, *, screen_arm=None, gather_arm=None, sampling_arm=None):
    require(screen_arm is None or screen_arm in GORGE_SCREEN, "Unknown screen sampling arm")
    require(gather_arm is None or gather_arm in GORGE_GATHER, "Unknown gather sampling arm")
    require(sampling_arm is None or sampling_arm in SAMPLING_ARMS, "Unknown sampling arm")
    require(sum(arm is not None for arm in (screen_arm, gather_arm, sampling_arm)) <= 1, "Mixed sampling arms")
    try:
        return _read_window(root.resolve(strict=True), sampling_arm=screen_arm or gather_arm or sampling_arm)
    except (KeyError, TypeError, IndexError, OSError) as exc:
        raise ValueError(f"Incomplete temporal capture: {exc}") from exc


def read_northline_checkpoint(root):
    """Validate a lit-state checkpoint only. Never feed moving views to analyze()."""
    return _read_window(root.resolve(strict=True), walkthrough="northline-checkpoint")


def read_northline_event(root):
    """Read only a 16-frame Northline switch event, with no static-camera comparison."""
    try:
        return _read_window(root.resolve(strict=True), walkthrough="northline-event")
    except (KeyError, TypeError, IndexError, OSError) as exc:
        raise ValueError(f"Incomplete Northline event capture: {exc}") from exc


def read_gorge_event(root):
    """Read a Gorge walkthrough without inferring history reuse from a scene revision."""
    try:
        return _read_window(root.resolve(strict=True), walkthrough="gorge-event")
    except (KeyError, TypeError, IndexError, OSError) as exc:
        raise ValueError(f"Incomplete Gorge event capture: {exc}") from exc


def _read_sampling_event(root, scene, family):
    require(scene in ("roadside-station", "rainfall-gorge"), f"Unknown {family} event")
    event = "northline-event" if scene == "roadside-station" else "gorge-event"
    try:
        return _read_window(root.resolve(strict=True), walkthrough=event, sampling_arm=family+"-reuse")
    except (KeyError, TypeError, IndexError, OSError) as exc:
        raise ValueError(f"Incomplete {family} event capture: {exc}") from exc


def read_radiance_event(root, scene):
    """Read a registered physical light or mesh change, separate from static and 898–900 comparisons."""
    return _read_sampling_event(root, scene, "radiance")


def read_adaptive_event(root, scene):
    """Read only the registered Northline light switches and Gorge mesh transition."""
    study, rows = _read_sampling_event(root, scene, "adaptive")
    if scene == "rainfall-gorge":
        last = rows[-1]
        require(last["sourceSceneRevision"] > rows[-2]["sourceSceneRevision"] and
                last["diffuseGI"]["historySampled"] is False and
                last["sceneGI"]["sampling"]["adaptive"]["sourceFrame"] == 0,
                "Expected a cold adaptive guide at the Gorge tick 360 revision change")
    return study, rows


def read_gorge_sampling(root, arm):
    """Read only the named sampling arm, never select a capture by inspecting its scores."""
    require(arm in GORGE_SAMPLING or arm in GORGE_SCREEN or arm in GORGE_GATHER or arm in SAMPLING_ARMS or
            arm == "control-both",
            "Unknown Gorge sampling arm")
    try:
        return _read_window(root.resolve(strict=True), walkthrough="gorge-sampling", sampling_arm=arm)
    except (KeyError, TypeError, IndexError, OSError) as exc:
        raise ValueError(f"Incomplete Gorge sampling capture: {exc}") from exc


def read_gorge_shift(root):
    """Dedicated Vulkan Observe control with two additional readbacks before tick 898."""
    try:
        return _read_window(root.resolve(strict=True), walkthrough="gorge-shift", sampling_arm="adaptive-observe")
    except (KeyError, TypeError, IndexError, OSError) as exc:
        raise ValueError(f"Incomplete Gorge shift capture: {exc}") from exc


def read_gi_camera_cuts(root, arm):
    """Private Hero offset study only. No generic discontinuous-window mode."""
    require(arm in ("control-alpha", "gather-alpha", "adaptive-observe", "adaptive-reuse"),
            "Unknown camera cut arm")
    try:
        return _read_window(root.resolve(strict=True), sampling_arm=arm, camera_cuts=True)
    except (KeyError, TypeError, IndexError, OSError) as exc:
        raise ValueError(f"Incomplete camera cut capture: {exc}") from exc


def camera_cut_track(run):
    match = re.fullmatch(r"cut56([bc][0-9]*|[de])-hero-(?:room|bistro)-(?:control-alpha|gather-alpha|"
                         r"adaptive-observe|adaptive-reuse)-(?:dx12|vulkan)", run)
    require(match, "Unregistered camera trajectory")
    return "offset-v1" if match[1].startswith("b") else "offset-v2"


def _validate_camera_cut(row, index, initial, initial_epoch, track):
    tick = 105 + index
    cut = tick in (109, 115)
    count = (tick >= 109) + (tick >= 115)
    revision = unsigned(row["cameraCutRevision"], "camera cut revision", 1)
    require(track in ("offset-v1", "offset-v2") and row["cameraCutProbe"] == track and revision == initial + count,
            f"Unscheduled or missing camera cut at tick {tick}")
    same_positive("camera temporal epoch", row["temporalEpoch"], initial_epoch + count)
    if cut:
        # A new cut revision also requests an epoch restart in ObserveSnapshotIdentity.
        # Epoch changed | camera cut | explicit discontinuity | history unavailable.
        flags(row, False, "stationaryRasterCoverage", "historySampled")
        flags(row, True, "historyCommitted")
        unsigned(row["historyResetReasons"], "camera cut reset mask", 816, 816)
    else:
        validate_history(row, index)
        flags(row, True, "historySampled")
    flags(row["diffuseGI"], not cut, "historySampled")


def _validate_window_history(rows, index, camera_cuts):
    row = rows[index]
    if camera_cuts:
        _validate_camera_cut(row, index, rows[0]["cameraCutRevision"], rows[0]["temporalEpoch"],
                             rows[0]["cameraCutProbe"])
    else:
        require("cameraCutProbe" not in row and "cameraCutRevision" not in row,
                "Camera cut probe requires its dedicated reader")
        validate_history(row, index)


def _read_window(root, *, walkthrough=None, sampling_arm=None, camera_cuts=False):
    study = document(root, "study.json")
    require(study["schema"] == "RVX.RealSceneStudy" and unsigned(study["schemaVersion"], "study version") == 1 and
            study["runId"] == root.name and study["probe"] == "none" and
            study["showcaseProfile"] in ("realtime", "cinematic") and
            isinstance(study["results"], list) and len(study["results"]) == 1,
            "Expected one native 2K scene and pipeline")
    sampling_flags = (GORGE_SAMPLING | GORGE_SCREEN | GORGE_GATHER | SAMPLING_ARMS).get(sampling_arm)
    surface_mode = sampling_arm.split("-")[1] if sampling_arm in GORGE_SURFACE else None
    radiance_mode = sampling_arm.split("-")[1] if sampling_arm in GORGE_RADIANCE else None
    adaptive_mode = sampling_arm.split("-")[1] if sampling_arm in GORGE_ADAPTIVE else None
    if walkthrough == "gorge-sampling" and sampling_arm == "control-both":
        # This hardware reference has the same alpha and receiver options as
        # trace-both and verify-both. None of these paths has mask atomics.
        sampling_flags = 3
    if walkthrough:
        shift = walkthrough == "gorge-shift"
        gorge = shift or walkthrough in ("gorge-event", "gorge-sampling")
        checkpoint = walkthrough == "northline-checkpoint"
        scene = "rainfall-gorge" if gorge else "roadside-station"
        endpoints = (360,) if gorge else (360, 480) if checkpoint else NORTHLINE_EVENTS
        length = 8 if gorge or checkpoint else 16
        sampling_event = (walkthrough in ("northline-event", "gorge-event") and
                          sampling_arm in ("radiance-reuse", "adaptive-reuse"))
        if sampling_flags is not None and not sampling_event:
            endpoints, length = (900,), 5 if shift else 3
        if shift:
            require(sampling_arm == "adaptive-observe" and study["backend"] == "vulkan" and
                    re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9-]*-r[1-6]-window-adaptive-observe-vulkan", root.name),
                    "Unexpected Gorge shift run")
        require(study.get("showcaseTour", False) is False and study["view"] == "walkthrough" and
                study["results"][0]["scene"] == scene and study["captureTick"] in endpoints and
                study.get("sceneGI") == "diffuse" and study["captureWindow"] == length and
                study["showcaseProfile"] == "realtime" and study.get("renderPath") == "direct",
                f"Expected a {walkthrough} capture")
        if not checkpoint:
            unsigned(study["sceneGISamples"], "event samples", 1, 1)
            group = "gorge" if gorge else "north"
            base = f"scene-{group}-event-{study['captureTick']}-{study['backend']}"
            pattern = re.escape(base)
            if sampling_event:
                pattern = r"[A-Za-z0-9][A-Za-z0-9-]*" + re.escape(
                    f"-{group}-event-{study['captureTick']}-{study['backend']}")
            elif sampling_flags is not None:
                pattern = r"[A-Za-z0-9][A-Za-z0-9-]*" + re.escape(f"-window-{sampling_arm}-{study['backend']}")
            require(re.fullmatch(pattern + r"(?:-r[1-9][0-9]*)?", root.name) and
                    not any(k in study for k in ("deferredInstancing", "instancingDisabled", "renderBudgetMiB",
                                                "shaderRootOverride")), "Unexpected event run or overrides")
    else:
        require(study.get("showcaseTour", False) is False and study["view"] not in ("walkthrough", "play"),
                "Screen-space comparisons require a stationary camera")
    count = unsigned(study["captureWindow"], "window length", 2, 32)
    end = unsigned(study["captureTick"], "capture tick", count)
    result = study["results"][0]
    if camera_cuts:
        require(not walkthrough and count == 16 and end == 120 and study["view"] == "hero" and
                study["showcaseProfile"] == "realtime" and study.get("sceneGI") == "diffuse" and
                study.get("renderPath") == "direct" and result["pipeline"] == "deferred" and
                result["scene"] in ("authored-living-room", "bistro-showcase"), "Unexpected camera cut study")
        unsigned(study["sceneGISamples"], "camera cut samples", 1, 1)
    views = {"bistro-showcase": ("hero", "street", "overview", "interior"),
             "roadside-station": ("hero", "bay", "detail"), "authored-living-room": ("hero",),
             "rainfall-gorge": ("hero", "shore", "forest", "cascade", "vista")}
    if walkthrough:
        views = {scene: ("walkthrough",)}
    require(study["view"] in views[result["scene"]] and result["pipeline"] in ("deferred", "forward-plus"),
            "Unsupported scene or static view")
    stem = result["scene"] + "-" + result["pipeline"]
    require(result["runId"] == f"{root.name}-{stem}", "Mismatched run identity")
    sha(result["catalogSha256"])
    window = document(root, stem + "-window.json", result["windowSha256"])
    report = document(root, stem + ".json", result["reportSha256"])
    native = document(root, stem + "-native.json", result["nativeSha256"])
    content = ""
    if "sceneGI" in study or (root / (stem + ".log")).is_file():
        pin = sha(result["logSha256"]) if "sceneGI" in study else None
        content = artifact(root, stem + ".log", pin).read_text(encoding="utf-8-sig", errors="replace")
        require(camera_cuts or "RVX_CUT_" not in content, "Unexpected private camera cut diagnostics")
        require(adaptive_mode is not None or ("RVX_GI_ADAPTIVE_" not in content and "RVX_GI_QUAD_" not in content),
                "Unexpected adaptive capture log")
    if "sceneGI" in study:
        if sampling_arm in SAMPLING_ARMS:
            require("RVX_GI_GATHER_REJECTIONS" not in content, "Unexpected v2 histogram in a sampling capture")
        require(re.search(r"Selected GPU: [^\r\n]+", content) and
                not re.search(r"\[(?:error|critical)\]", content, re.I), "Missing GPU or capture errors")
        launch = document(root, stem + "-launch.json", sha(result["launchSha256"]))
    else:
        launch = document(root, stem + "-launch.json")
    request = dict(sampling_flags=sampling_flags, surface_mode=surface_mode, radiance_mode=radiance_mode,
                   adaptive_mode=adaptive_mode)
    validate_launch(launch, study, result, report, stem, **request)
    validate_native(native, report["renderDiagnostics"], study["backend"])
    validate_presentation(study, result, report)
    receipt = report["visualContractReceipt"]
    rows = window["frames"]
    require(window["schema"] == "RVX.TemporalCaptureWindow" and
            unsigned(window["schemaVersion"], "window version") == 1 and
            isinstance(rows, list) and len(rows) == count, "Incomplete capture window")
    for owner in (study, launch, result, report["renderDiagnostics"], *rows):
        require(("sceneGISurfaceMode" not in owner if surface_mode is None else
                 owner.get("sceneGISurfaceMode") == surface_mode), "Mismatched surface cache request")
        require(("sceneGIRadianceMode" not in owner if radiance_mode is None else
                 owner.get("sceneGIRadianceMode") == radiance_mode), "Mismatched radiance cache request")
        require(("sceneGIAdaptiveMode" not in owner if adaptive_mode is None else
                 owner.get("sceneGIAdaptiveMode") == adaptive_mode), "Mismatched adaptive request")
        if sampling_flags is None:
            require("sceneGISamplingFlags" not in owner, "Undeclared sampling flags")
        else:
            unsigned(owner["sceneGISamplingFlags"], "SceneGI sampling flags", sampling_flags, sampling_flags)
    same_positive("width", study["width"], window["width"], SIZE[0])
    same_positive("height", study["height"], window["height"], SIZE[1])
    previous_revision = 0
    for i, row in enumerate(rows):
        offset = count - i - 1
        tick = end - offset
        name = stem + (f"-frame-{tick}" if offset else "") + ".ppm"
        flags(row, True, "taaExecuted", "aoExecuted", "aoConsumed", "iblExecuted")
        flags(row, False, "fallbackUsed")
        _validate_window_history(rows, i, camera_cuts)
        same_positive("tick", row["tick"], tick)
        same_positive("request ID", row["requestId"], i + 1)
        same_positive("frame sequence", row["frameSequence"], report["presentedFrameSequence"] - offset)
        final_epoch = report["renderDiagnostics"]["temporalEpoch"]
        if camera_cuts:
            expected_epoch = unsigned(final_epoch, "final cut epoch", 3) - (tick < 109) - (tick < 115)
            same_positive("temporal epoch", row["temporalEpoch"], expected_epoch)
        else:
            same_positive("temporal epoch", row["temporalEpoch"], final_epoch)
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
    validate_window_bands(content, study, rows, sampling_flags)
    validate_instancing(study, result, launch, report, rows)
    validate_submission(study, report, rows)
    if sampling_flags is not None:
        validate_scene_history(study, result, report, rows, northline_event=walkthrough == "northline-event", **request)
    elif walkthrough == "northline-event":
        validate_scene_history(study, result, report, rows, northline_event=True)
    else:
        validate_room_history(study, result, report, rows)
    validate_final_frame(rows, report)
    if camera_cuts:
        require(rows[0]["cameraCutProbe"] == camera_cut_track(root.name), "Camera trajectory changed")
        reset_count = unsigned(report["renderDiagnostics"]["temporalResetCount"], "camera reset count", 2)
        same_positive("camera epoch resets", rows[-1]["temporalEpoch"], reset_count + 1)
        same_positive("final camera cut revision", rows[-1]["cameraCutRevision"],
                      report["renderDiagnostics"]["activeCameraCutRevision"])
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


def analyze(root, *, screen_arm=None, gather_arm=None, sampling_arm=None):
    root = root.resolve(strict=True)
    study_hash = digest(artifact(root, "study.json"))
    arms = dict(screen_arm=screen_arm, gather_arm=gather_arm, sampling_arm=sampling_arm)
    study, rows = read_window(root, **arms)
    result = study["results"][0]
    images = np.stack([frame_luma(root, row) for row in rows])
    metrics = measure(images)
    # Recheck the inventory after decoding, before sealing the result.
    require((study, rows) == read_window(root, **arms) and
            study_hash == digest(root / "study.json"),
            "Study changed during analysis")
    identities = {}
    for key in ["sourceSceneRevision", "visibleObjects", "opaqueDraws", "transparentDraws",
                "shadowDraws", "localShadowDraws", "executedObjectIdHash", "transparentOrderHash"]:
        values = [row[key] for row in rows]
        identities[key] = dict(available=all(v is not None for v in values),
                               distinct=len(set(values)), values=values)
    diagnostic = {}
    if sampling_arm is not None:
        key = "sceneGI" + sampling_arm.split("-")[0].capitalize() + "Mode"
        diagnostic[key] = study[key]
    if any(arms.values()):
        diagnostic["sceneGISamplingFlags"] = study["sceneGISamplingFlags"]
    if study.get("roomGIView") == "history":
        diagnostic = {key: study[key] for key in ("roomGIView", "roomGISeed", "roomExposureEV100")}
    if "sceneGI" in study:
        diagnostic.update(sceneGI=study["sceneGI"], sceneGISamples=study["sceneGISamples"],
                          shortDiagnostic=study["shortDiagnostic"],
                          sceneGIFrames=[dict(tick=row["tick"], diffuseGI=row["diffuseGI"],
                                              sceneGI=row["sceneGI"]) for row in rows])
    if "renderBudgetMiB" in study:
        diagnostic["renderBudgetMiB"] = study["renderBudgetMiB"]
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
    experiment = parser.add_mutually_exclusive_group()
    experiment.add_argument("--screen-arm", choices=GORGE_SCREEN, help="Expected static screen first-hit capture")
    experiment.add_argument("--gather-arm", choices=GORGE_GATHER, help="Expected static probe gather or control")
    experiment.add_argument("--sampling-arm", choices=SAMPLING_ARMS, help="Expected static sampling capture")
    experiment.add_argument("--adaptive-arm", dest="sampling_arm", choices=GORGE_ADAPTIVE)
    experiment.add_argument("--surface-arm", dest="sampling_arm", choices=GORGE_SURFACE)
    experiment.add_argument("--radiance-arm", dest="sampling_arm", choices=GORGE_RADIANCE)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = analyze(args.study.resolve(strict=True), screen_arm=args.screen_arm, gather_arm=args.gather_arm,
                     sampling_arm=args.sampling_arm)
    with args.output.open("x", encoding="utf-8") as f:
        json.dump(result, f, indent=2, allow_nan=False)
        f.write("\n")
    metrics = result["metrics"]
    print(result["runId"], metrics["meanAbsY8"], metrics["anyStepAbove64"], metrics["hotspots"][:1])

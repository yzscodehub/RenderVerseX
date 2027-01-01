"""Replay fixed Cinematic cameras and quantify changes in native, display-encoded RGB8."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import cinematic_uhd as uhd
import gallery_identity
import history_parity as history
import matrix
from matrix import checked_bytes, digest, expect, parse, require, uint
import pack_equivalence as material
import scene_transport as scene
import transport_cost as cost
import analyze_temporal_window as temporal


TICKS = tuple(range(113, 121))
QHD = (2560, 1440)
UHD = (3840, 2160)
REGIONS = ("all", "dark", "bright", "detail")
WORK = (*scene.GI, *scene.WORK)
LOBE_PREFIX = "gallery56b"
LOBE_RUNS = {f"{prefix}-uhd-spp4-{api}" for prefix in scene.REPAIRED_GALLERIES for api in scene.APIS}
BAND_RUN = "gallery56c-uhd-spp4-vulkan"
BAND_RUNS = frozenset(f"{prefix}-uhd-spp4-vulkan" for prefix in scene.BANDED_GALLERIES)
RECOVERY_PHASES = ("short", "repeat1", "repeat2")
D_SINGLE_RUNS = {f"vk56d-{kind}-{phase}":name
                 for kind, name in (("gorge", "rainfall-gorge"), ("bistro", "bistro-showcase"))
                 for phase in RECOVERY_PHASES}
D_WINDOW_RUN = "vk56d-recovery-window"
HIGH_STRESS_SCENES = {
    "high09-gorge-repeat1": "rainfall-gorge",
    "high09-bistro-repeat1": "bistro-showcase",
    "high09-bistro-repeat2": "bistro-showcase",
    "high09-gorge-repeat2": "rainfall-gorge",
}
ORDERED_HIGH_STRESS_SCENES = {
    "high09c-gorge-repeat1": "rainfall-gorge",
    "high09c-bistro-repeat1": "bistro-showcase",
    "high09c-bistro-repeat2": "bistro-showcase",
    "high09c-gorge-repeat2": "rainfall-gorge",
}
RECOVERY_SCENES = ({f"vk56c-gorge-{phase}":"rainfall-gorge" for phase in RECOVERY_PHASES}
                   | D_SINGLE_RUNS | HIGH_STRESS_SCENES | ORDERED_HIGH_STRESS_SCENES)
RECOVERY_RUNS = frozenset(RECOVERY_SCENES)
BAND_FIELDS = "frame width height spp count mask rows pixels".split()
BAND_LOG = re.compile(r"(?:\[\d{2}:\d{2}:\d{2}\] \[RENDER\] \[info\] )?"+scene.BAND_TAG+
                      "".join(" "+field+r"=(0|[1-9][0-9]{0,19})" for field in BAND_FIELDS))
LOBE_LIMIT = 64
LOBE_MAXIMUM = 2 * LOBE_LIMIT * UHD[0] * UHD[1] * 4
LOBE_TAG = "RVX_GI_LOBE_BOUNDS"
LOBE_FIELDS = "frame width height spp limit maximum rays hits reflected shadows pathMax shadowMax".split()
LOBE_LOG = re.compile(r"(?:\[\d{2}:\d{2}:\d{2}\] \[RENDER\] \[info\] )?"+LOBE_TAG+
                      "".join(" "+field+r"=(0|[1-9][0-9]{0,19})" for field in LOBE_FIELDS))
SCOPE = ("RGB8 after TAA, exposure, tone mapping and grading. A fixed camera does not freeze wind, "
         "water, simulation, jitter or temporal history. The 4 spp image is a sensitivity reference, "
         "not ground truth. At UHD, 4 spp uses a 32-segment ceiling versus 64 at 1 and 2 spp. "
         "No linear convergence, isolated noise, image approval, timing or frame-rate conclusion.")


def luma(image):
    v = image.astype(np.uint16)
    return ((54*v[..., 0] + 183*v[..., 1] + 19*v[..., 2] + 128) >> 8).astype(np.int16)


def measure(reference, observed):
    """Reference-defined masks. Include the preceding row across strip boundaries."""
    require(reference.dtype == observed.dtype == np.uint8 and reference.shape == observed.shape and
            reference.ndim == 3 and reference.shape[2] == 3 and min(reference.shape[:2]) > 0,
            "Expected equally sized RGB8 images")
    histograms = {name: np.zeros(256, np.int64) for name in REGIONS}
    totals = {name: [0, 0, 0] for name in REGIONS}
    for start in range(0, len(reference), 128):
        a, b = (image[start:start+128] for image in (reference, observed))
        y = luma(a)
        difference = np.abs(a.astype(np.int16) - b)
        worst = difference.max(axis=2)
        bias = luma(b) - y
        edge = np.zeros(y.shape, bool)
        edge[:, 1:] = np.abs(np.diff(y, axis=1)) >= 12
        edge[1:] |= np.abs(np.diff(y, axis=0)) >= 12
        if start:
            edge[0] |= np.abs(y[0] - luma(reference[start-1])) >= 12
        for key, mask in (("all", Ellipsis), ("dark", y < 64), ("bright", y >= 192), ("detail", edge)):
            values = worst[mask].ravel()
            histograms[key] += np.bincount(values, minlength=256)
            counters = totals[key]
            counters[0] += int(difference[mask].sum(dtype=np.int64))
            counters[1] += int(bias[mask].sum(dtype=np.int64))
            counters[2] += int(np.abs(bias[mask]).sum(dtype=np.int64))
    result = {}
    for key, hist in histograms.items():
        count = int(hist.sum())
        rgb, signed, absolute = totals[key]
        cumulative = hist.cumsum()
        def rank(percent):
            return int(cumulative.searchsorted((count*percent+99)//100)) if count else None
        result[key] = dict(pixels=count, differentPixels=count-int(hist[0]), over8=int(hist[9:].sum()),
                           meanAbsRGB=rgb/(3*count) if count else None, meanAbsLuma=absolute/count if count else None,
                           signedLumaBias=signed/count if count else None, p95MaxChannel=rank(95),
                           p99MaxChannel=rank(99), maxChannel=rank(100))
    return result


def check_lobes(total, hits, reflected, shadows, *, maximum=LOBE_MAXIMUM):
    # Reflection rays include their own shadow segments. The two partitions
    # overlap, so R + S is not a bound on T. The packed total itself is uint32.
    require(all(type(x) is int and 0 <= x <= 0xffffffff for x in (total, hits, reflected, shadows))
            and hits <= total and reflected <= maximum and shadows <= maximum
            and 0 <= total-reflected <= maximum and 0 <= total-shadows <= maximum,
            "Invalid UHD lobe partition")


def check_observation(row, frame):
    require(type(row) is dict and set(row) == set(LOBE_FIELDS), "Wrong lobe observation schema")
    seq = uint(row, "frame", minimum=1)
    expect(row, width=UHD[0], height=UHD[1], spp=4, limit=LOBE_LIMIT, maximum=LOBE_MAXIMUM)
    total, hits, reflected, shadows = (row[k] for k in ("rays", "hits", "reflected", "shadows"))
    check_lobes(total, hits, reflected, shadows)
    path_max, shadow_max = uint(row, "pathMax", bits=32), uint(row, "shadowMax", bits=32)
    # Every event covers at least one physical receiver, including a long
    # warm-up path. Each reflected direction consumes a non-shadow segment.
    minimum_reflections = (reflected+2*LOBE_LIMIT-1)//(2*LOBE_LIMIT)
    require(total-reflected >= 4 and total-shadows >= 4+minimum_reflections and
            seq <= frame and 1 <= path_max <= min(LOBE_LIMIT, total-shadows) and
            0 <= shadow_max <= min(LOBE_LIMIT, shadows) and bool(shadow_max) == bool(shadows) and
            (seq == frame or max(path_max, shadow_max) > 32), "Invalid lobe readback peaks or trigger")
    return seq


def check_terminal(terminal, frame, work):
    expect(work, segmentLimit=LOBE_LIMIT)
    expect(terminal, frame=frame, rays=work["diffuseGIRays"], hits=work["diffuseGIHits"],
           reflected=work["litReflectionRays"], shadows=work["shadowRays"])


def check_bands(row, frame, work, *, extent=UHD, spp=4):
    require(type(row) is dict and set(row) == set(BAND_FIELDS), "Unexpected SceneGI band evidence")
    require((extent,spp) in ((UHD,4),(QHD,8)), "Unregistered SceneGI band settings")
    width, height = extent
    expect(row, frame=frame, width=width, height=height, spp=spp, count=8, mask=255,
           rows=height, pixels=width*height)
    receivers = uint(work, "receivers", bits=32, minimum=1)
    rays = uint(work, "diffuseGIRays", bits=32, minimum=1)
    reflected = uint(work, "litReflectionRays", bits=32, minimum=1)
    expect(work, segmentLimit=LOBE_LIMIT)
    require(receivers <= row["pixels"] and rays-reflected >= receivers*row["spp"],
            "SceneGI band coverage disagrees with the physical work")


def trace_bands(text, run, frame, work):
    lines = [line for line in text.splitlines() if scene.BAND_TAG in line]
    if (run not in BAND_RUNS and run not in D_SINGLE_RUNS and run not in HIGH_STRESS_SCENES and
            run not in ORDERED_HIGH_STRESS_SCENES):
        require(not lines, "Unexpected SceneGI band telemetry")
        return None
    require(len(lines) == 1, "Missing or duplicate terminal SceneGI band evidence")
    match = BAND_LOG.fullmatch(lines[0])
    require(match is not None, "Malformed terminal SceneGI band evidence")
    row = dict(zip(BAND_FIELDS, map(int, match.groups()), strict=True))
    check_bands(row, frame, work)
    return row


def lobe_bounds(text, run, frame, work):
    """Bind one final readback by sequence, independently of the GPU completion order."""
    lines = [line for line in text.splitlines() if LOBE_TAG in line]
    if run not in LOBE_RUNS:
        require(not lines, "Unexpected lobe telemetry outside the new UHD 4 spp capture")
        return None
    require(type(frame) is int and 0 < frame < 1 << 64, "Wrong terminal frame")
    observed = {}
    for line in lines:
        match = LOBE_LOG.fullmatch(line)
        require(match, "Malformed lobe telemetry")
        row = dict(zip(LOBE_FIELDS, map(int, match.groups()), strict=True))
        seq = check_observation(row, frame)
        require(seq not in observed, "Repeated lobe telemetry")
        observed[seq] = row
    require(frame in observed, "Missing final UHD 4 spp lobe readback")
    # The original alert stream can independently identify long paths.
    # A missing extended line must not turn an earlier over-limit readback
    # into a successful terminal-only observation.
    alerts = set()
    for match in re.finditer(r"Scene GI paths: frame=(\d+), limit=(\d+), longest=(\d+), shadowLongest=(\d+),", text):
        number, ceiling, longest, shadow = map(int, match.groups())
        require(number not in alerts and ceiling == LOBE_LIMIT, "Repeated or inconsistent GI alert")
        alerts.add(number)
        if number in observed or max(longest, shadow) > 32:
            require(number in observed, "No lobe readback for long GI path")
            expect(observed[number], pathMax=longest, shadowMax=shadow)
    terminal = observed[frame]
    check_terminal(terminal, frame, work)
    return dict(terminal=terminal, observations=[observed[k] for k in sorted(observed)])


def path_work(name, stats, rays, hits, reflected, spp, extent, *, run=None):
    recovery_window = run == D_WINDOW_RUN
    require(type(spp) is int and ((extent == QHD and spp == 2) or (extent == UHD and spp in (1, 2, 4)) or
            (recovery_window and extent == QHD and spp == 8)),
            "Invalid Cinematic extent or sample count")
    if recovery_window:
        require(name == "authored-living-room" and (extent,spp) == (QHD,8), "Wrong recovery window settings")
    _, lights, tables, _ = scene.SCENES[name]
    require(set(stats) == {*scene.LIGHTS, *scene.TABLES, *scene.WORK, "tablesReused", "litReflections",
                           "lightContentKey"}, "Unexpected transport counter inventory")
    expect(stats, tablesReused=True, litReflections=True, shadowTruncated=0,
           **dict(zip(scene.LIGHTS, lights, strict=True)), **dict(zip(scene.TABLES, tables, strict=True)))
    uint(stats, "lightContentKey", minimum=1)
    receivers, evaluations, shadows, visible, _ = (uint(stats, k, bits=32) for k in scene.WORK)
    require(all(type(x) is int and 0 < x <= 0xffffffff for x in (rays, hits, reflected)), "Invalid physical work")
    pixels = extent[0]*extent[1]
    limit = min(64, 0xffffffff // pixels // spp // 4)
    if run in LOBE_RUNS or run in RECOVERY_RUNS:
        require(extent == UHD and spp == 4, "Wrong role for the extended lobe budget")
        if run in RECOVERY_RUNS:
            require(name == RECOVERY_SCENES[run], "Wrong recovery scene")
        check_lobes(rays, hits, reflected, shadows)
        limit = LOBE_LIMIT
    if recovery_window:
        check_lobes(rays,hits,reflected,shadows,maximum=2*LOBE_LIMIT*pixels*spp)
        limit = LOBE_LIMIT
    diffuse = receivers*spp
    directions = diffuse + min(reflected, diffuse)
    minimum = (reflected+2*limit-1)//(2*limit)
    require(limit >= 32 and 0 < receivers <= pixels and hits <= rays and reflected <= 2*limit*diffuse and
            diffuse <= rays-reflected <= 2*limit*diffuse and max(reflected, rays-reflected) <= limit*diffuse+shadows and
            diffuse+minimum <= rays-shadows <= limit*directions, "Invalid lit segment budget")
    require(visible <= shadows <= evaluations*limit and visible <= evaluations <= directions and
            evaluations+shadows-visible <= hits and 0 <= rays-hits-visible <= directions,
            "Invalid visibility or light evaluations")
    require(visible > 0 if sum(lights) else not (evaluations or shadows or visible), "Wrong Hero lights")
    return dict(**stats, diffuseGIRays=rays, diffuseGIHits=hits, litReflectionRays=reflected,
                diffuseGIInvalidSamples=0, diffuseGIFailureMask=0, segmentLimit=limit, diffuseDirections=diffuse)


def command(run, api, spp, window):
    require(api in scene.APIS and type(spp) is int and
            ((window and spp == 2) or (not window and spp in (1, 2, 4))), "Unexpected study mode")
    base = uhd.command(run, api, not window)
    require(base.endswith(" -SceneGISamples 2"), "Changed Cinematic control command")
    return base[:-1] + str(spp) + (" -CaptureWindow 8" if window else "")


def study_contract(study, run, api, hero, spp, window):
    width, height = QHD if window else UHD
    prefix = run.partition("-")[0]
    if prefix in scene.REPAIRED_GALLERIES:
        role = "history" if window else "uhd-spp"+str(spp)
        require(api in scene.APIS and run == f"{prefix}-{role}-{api}" and
                ((window and spp == 2) or (not window and spp in (1, 4))), "Wrong extended study identity")
    expect(study, **matrix.COMMON, schema="RVX.RealSceneStudy", runId=run, backend=api, probe="none",
           executableSha256=hero["executableSha256"], sourceCommit=hero["sourceCommit"], width=width, height=height,
           sceneGI="lit", sceneGISamples=spp, captureTick=120, showcaseProfile="cinematic", shortDiagnostic=False,
           roomGI=False, roomGIView="beauty", roomGISeed=None, roomExposureEV100=None, visualApproval=False)
    fields = {*matrix.COMMON, "schema", "runId", "backend", "probe", "executableSha256", "sourceCommit",
              "width", "height", "sceneGI", "sceneGISamples", "captureTick", "showcaseProfile", "shortDiagnostic",
              "roomGI", "roomGIView", "roomGISeed", "roomExposureEV100", "visualApproval", "note", "cookedShaderRoot",
              "shaders", "shaderFixtureSha256", "results"}
    result_keys = {"scene", "pipeline", "runId", "roomGI", "deterministicSeed", *uhd.PINS, "report", "catalog",
                   "diffuseGIFeatureId", "sceneGIRequest", "sceneGISamples", "sceneGI", "presentedFrameSequence",
                   "screenSpaceReflections", "submission"}
    if window:
        fields.add("captureWindow")
        result_keys.add("windowSha256")
        expect(study, captureWindow=8)
    require(set(study) == fields and tuple(i["scene"] for i in study["results"]) == uhd.SCENES,
            "Wrong capture options or incomplete scene order")
    for item in study["results"]:
        require(set(item) == result_keys, "Unexpected scene override")
        expect(item, runId=run+"-"+item["scene"]+"-deferred", pipeline="deferred", screenSpaceReflections=False,
               sceneGISamples=spp, sceneGIRequest="lit", roomGI=False, diffuseGIFeatureId=13)


def verify_launch(launch, study, item, root, shader):
    name = item["scene"]
    stem = name+"-deferred"
    timeout = uhd.launch_deadline(name,study["runId"],study["backend"])
    expect(launch, runId=item["runId"], executableSha256=study["executableSha256"], readyTimeoutMs=timeout, exitCode=0)
    uint(launch, "processElapsedMs", minimum=1)
    require(set(launch) == {"runId", "executableSha256", "readyTimeoutMs", "processElapsedMs", "exitCode", "arguments"},
            "Unexpected launch options")
    args = ["--sample", name, "--backend", study["backend"], "--cooked-shader-root", str(shader),
            "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", "hero",
            "--smoke", "--frames", "120", "--capture-tick", "120", "--fixed-delta", "0.0166666666666667",
            "--wait-ready", "--ready-timeout-ms", timeout, "--ready-max-frames", "2400",
            "--width", str(study["width"]), "--height", str(study["height"]), "--screenshot", str(root/(stem+".ppm")),
            "--report", str(root/(stem+".json")), "--diagnostics", "--validation", "--showcase-profile", "cinematic",
            "--scene-gi", "lit", "--scene-gi-samples", str(study["sceneGISamples"])]
    if "captureWindow" in study:
        args += ["--capture-window", "8"]
    require(launch["arguments"] == args+["--borderless-window"], "Wrong Hero launch or mixed queue/diagnostic flags")


def queue_config(text, api):
    require(not any(x in text for x in ("RVX_SCENE_GI_GRAPHICS_ONLY", "RVX_Q56_", "RVX_LINEAR_", "RVX_AO_RESULT",
                                        "RVX_GI_ADAPTIVE_", "RVX_GI_QUAD_", "RVX_CUT_", "RVX_CAM_FRAME")),
            "Private or GraphicsOnly instrumentation")
    records = re.findall(r"Command queues created \(([^\r\n]+)\)", text)
    require(len(records) == 1 and re.findall(r"FrameSynchronizer initialized with (\d+) frames", text) == ["2"],
            "Missing queue creation or frame slots")
    pattern = r"Graphics family \d+, Compute family \d+, Copy family \d+" if api == "vulkan" else "Graphics, Compute, Copy"
    require(re.fullmatch(pattern, records[0]), "Wrong backend queue topology")
    return records[0]


def final_receipt(sample, item, reference, api, commit, manifest, spp, extent, *, run=None):
    """Apply the original Hero requirements at the real extent, without rebasing sample counts."""
    name = item["scene"]
    if run in LOBE_RUNS:
        require(run.endswith(f"-uhd-spp4-{api}") and item["runId"] == f"{run}-{name}-deferred",
                "Unbound host launch for the lobe budget")
    asset, (sun, point, spot), tables, (visible, opaque, transparent) = scene.SCENES[name]
    frame = uint(sample, "presentedFrameSequence", minimum=120)
    expect(sample, schemaId="RVX.SampleReport", schemaVersion=36, validationRunId=item["runId"], sampleName=name,
           showcaseProfile="cinematic", requestedBackend=api, backend=api, width=extent[0], height=extent[1],
           quality="high", renderPath="direct", requestedRenderPath="direct", actualRenderPath="direct",
           submittedFrameSequence=frame, assetId=asset, assetLoaded=True, diagnostics=True, unsupportedFeatures=[],
           fallbackReasons=[], **{"pass": True})
    require(sample.get("showcaseTour", False) is False, "Moving camera in Hero study")
    expect(sample["readiness"], waitRequested=True, ready=True, minimumFrames=120, maximumFrames=2400)
    view = sample["visualContractReceipt"]
    expect(view, satisfied=True, captureTick=120, captureCarryingFrameSequence=frame, cameraBookmarkId="hero",
           requestedPipeline="deferred", observedPipeline="deferred", quality="high", fixedTimeNumerator=1,
           fixedTimeDenominator=60, manifestContentSha256=manifest, deterministicSeed=reference["fixedTime"]["deterministicSeed"])
    exe, d = view["renderExecutionReceipt"], sample["renderDiagnostics"]
    expect(exe, backend=api, profileHash=reference["profileHash"])
    expect(exe["build"], sourceCommit=commit, preset=matrix.PRESET)
    expect(exe["frameIdentity"], frameSequence=frame, sceneRevision=uint(view, "captureSceneRevision", minimum=1),
           configurationRevision=uint(view, "captureConfigurationRevision", minimum=1),
           surfaceGeneration=uint(view, "captureSurfaceGeneration", minimum=1))
    expect(exe["viewIdentity"], role="main", subViewIndex=0, sceneRuntimeId=uint(view, "captureSceneRuntimeId", minimum=1),
           cameraEntityPacked=uint(view, "captureCameraEntityPacked", minimum=1))
    expect(d, completedPresentedFrameSequence=frame, renderSceneFrameSequence=frame, engineRequiredSceneFrameSequence=frame,
           engineRequiredSceneRevision=view["captureSceneRevision"], renderSceneRequiredRevision=view["captureSceneRevision"],
           activeCameraIdentity=view["captureCameraEntityPacked"], renderPolicyExecutionStatus="Completed",
           renderPolicySelectedTier="Direct", renderPolicyExecutedTier="Direct", renderPolicyTierFallbackReason="None",
           renderPolicyRequestAvailable=True, renderPolicyPlanAvailable=True, renderPolicyReportAvailable=True,
           renderPolicyRequestFrameSequence=frame, renderPolicyReportFrameSequence=frame, renderPolicyPlanFrameSequence=frame,
           renderPolicyRequestedMode="ForceDisabled", gpuDrivenRequestedMode="ForceDisabled",
           opaqueExecutionCompleted=True, opaqueExecutedDrawCountAvailable=True, opaqueExecutedDrawCount=opaque,
           gpuDrivenEnabled=False, gpuDrivenOpaqueDirectDrawCount=opaque, gpuDrivenOpaqueIndirectBatchCount=0,
           gpuDrivenOpaqueSubmittedSourcePacketCount=0, gpuDrivenOpaqueIndirectSubmitted=False,
           textureIBLEnabled=True, visibleObjectCount=visible, nativeValidationEnabled=True, nativeValidationAvailable=True,
           nativeValidationReadComplete=True, nativeValidationWarningCount=0, nativeValidationErrorCount=0,
           nativeValidationCorruptionCount=0, opaqueMaterialBindingsAvailable=True, opaqueMaterialBindingCount=opaque,
           opaqueInstancingFallbackBatchCount=0, transparentMaterialBindingCount=transparent,
           **dict.fromkeys(history.NO_LOSS, 0), **dict.fromkeys((*history.STAGED, *history.EXECUTED), transparent))
    require(not any(key.startswith(("virtualGeometry", "sceneGISampling", "sceneGIAdaptive", "sceneGIRadiance",
                                    "sceneGISurface")) or key in ("workBudget", "gpuSceneBudget", "shutdownWorkBudget",
                                    "geometrySurfaces", "diffuseGITransmissionSegments") for key in d),
            "Mixed diagnostic variant")
    expect(exe["deferredOpaque"], available=True, status="completed")
    require(0 < uint(exe["deferredOpaque"], "executedPacketCount") <= opaque and
            exe["deferredOpaque"]["executedPacketCount"] <= uint(exe["deferredOpaque"], "plannedPacketCount"),
            "Missing Deferred work")
    expect(item["submission"], tier="Direct", directOpaqueDraws=opaque, indirectOpaqueBatches=0,
           indirectOpaquePackets=0, executedOpaqueDraws=opaque)
    expect(item, deterministicSeed=view["deterministicSeed"], sceneGISamples=spp, sceneGIRequest="lit",
           presentedFrameSequence=frame, sceneGI=d["sceneGI"], screenSpaceReflections=False, diffuseGIFeatureId=13)
    expect(d, sceneGIRequest="lit", sceneGISamples=spp, diffuseGIRequested=True, diffuseGICompleted=True,
           diffuseGIFrameSequence=frame, diffuseGIHistoryFrameSequence=frame, diffuseGIHistorySampled=True,
           diffuseGIHistoryCommitted=True, diffuseGIInvalidSamples=0, diffuseGIFailureMask=0,
           renderSceneObjectCount=tables[0], renderSceneLightCount=sun+point+spot, renderSceneValueLightCount=sun+point+spot,
           pointLightAdmittedCount=point, spotLightAdmittedCount=spot)
    lights = exe["lighting"]
    expect(lights, pointLightRequestedCount=point, pointLightAdmittedCount=point, spotLightRequestedCount=spot,
           spotLightAdmittedCount=spot, pointLightOverflowCount=0, spotLightOverflowCount=0, pointLightCapacity=256,
           spotLightCapacity=128, iblRequested=True, iblInputsReady=True, iblExecutionReady=True, csmExecutionReady=bool(sun))
    require(bool(uint(lights, "primaryDirectionalLightId")) == bool(sun), "Wrong directional light")
    for key in ("lightingPlanIdentity", "sceneLightStateHash"):
        uint(lights, key, minimum=1)
    require(material.fingerprint(item["sceneGI"]) == material.fingerprint(d["sceneGI"]), "Counter type mismatch")
    work = path_work(name, d["sceneGI"], *(uint(d, k, bits=32) for k in scene.GI[:3]), spp, extent, run=run)
    expect(work, lightContentKey=reference["work"]["lightContentKey"])
    banded = run in BAND_RUNS
    passes = scene.owners(exe, d, frame, False, banded=banded)
    require(("TransparentSortedAndAdditive" in passes[11]) == bool(transparent), "Wrong transparency work")
    if name == "rainfall-gorge":
        require("ObjectVelocityPass" in passes[4] and "RiverSurface" in passes[6] and
                uint(d, "vegetationVelocityDraws", minimum=1), "Missing live Gorge content")
    expected_passes = reference["passes"]
    if banded:
        expect(expected_passes, **{"13": scene.gi_passes()})
        expected_passes = dict(expected_passes, **{"13": scene.gi_passes(banded=True)})
    require(json.loads(json.dumps(passes)) == expected_passes, "Graph owners changed from the Hero reference")
    exposure = uhd.presentation(exe, d, frame, name, passes[2])
    bindings = material.materials(sample)
    require(len({v["materialSlot"] for v in d["presentedMaterialBindings"]}) == bindings["count"] ==
            reference["bindingCount"], "Changed or duplicated material inventory")
    result = dict(frame=frame, frameIdentity=exe["frameIdentity"], viewIdentity=exe["viewIdentity"],
                profileHash=exe["profileHash"], cameraBookmark="hero", fixedTime=reference["fixedTime"],
                materials=bindings, lighting=lights, frameExposureIdentity=exposure,
                exposureMode=exe["postProcess"]["exposureMode"], finalOutput=exe["postProcess"]["finalOutputFormat"],
                graphSha256=material.fingerprint(passes), draws=history.draw_identity(sample), work=work)
    if banded:
        # Keep the actual execution fingerprint. Compare the optical controls
        # against the ordinary graph after verifying the one ordered expansion.
        result["graphControlSha256"] = material.fingerprint(dict(passes) | {13: scene.gi_passes()})
    return result


def window_rows(window, sample, item):
    name = item["scene"]
    view = sample["visualContractReceipt"]
    expect(window, schema="RVX.TemporalCaptureWindow", schemaVersion=1, width=QHD[0], height=QHD[1])
    rows = window["frames"]
    require(type(rows) is list and len(rows) == 8, "Missing a presentation")
    previous_revision = 0
    visible, opaque, transparent = scene.SCENES[name][3]
    for i, (row, tick) in enumerate(zip(rows, TICKS, strict=True)):
        sequence = sample["presentedFrameSequence"] - 120 + tick
        filename = name + "-deferred" + (f"-frame-{tick}" if tick != 120 else "") + ".ppm"
        expect(row, tick=tick, requestId=i+1, image=filename, frameSequence=sequence, sceneGIRequest="lit",
               sceneGISamples=2, historyCommitted=True, historySampled=True, historyResetReasons=0,
               temporalEpoch=sample["renderDiagnostics"]["temporalEpoch"], taaExecuted=True, aoExecuted=True,
               aoConsumed=True, iblExecuted=True, fallbackUsed=False, surfaceGeneration=view["captureSurfaceGeneration"],
               configurationRevision=view["captureConfigurationRevision"], cameraIdentity=view["captureCameraEntityPacked"],
               sceneRuntimeId=view["captureSceneRuntimeId"], visibleObjects=visible, opaqueDraws=opaque,
               transparentDraws=transparent)
        require(not any(k in row for k in ("sceneGISamplingFlags", "sceneGIAdaptiveMode", "sceneGISurfaceMode",
                    "sceneGIRadianceMode", "cameraCutProbe", "cameraCutRevision", "geometrySurfaces", "virtualGeometry")),
                "Unexpected window override")
        temporal.validate_history(row, i)
        previous_revision = uint(row, "sourceSceneRevision", minimum=max(1, previous_revision))
        for k in ("shadowDraws", "localShadowDraws", "transparentOrderHash", "drawPlanHash"):
            uint(row, k)
        if row["executedObjectIdHash"] is not None:
            uint(row, "executedObjectIdHash", minimum=1)
        if "vegetationVelocityDraws" in row:
            uint(row, "vegetationVelocityDraws")
        temporal.jitter(row["jitterX"])
        temporal.jitter(row["jitterY"])
        expect(row["diffuseGI"], historySampled=True, historyCommitted=True, frameSequence=sequence,
               historyFrameSequence=sequence)
        expect(row["sceneGI"], lightContentKey=item["sceneGI"]["lightContentKey"])
        gi = row["diffuseGI"]
        path_work(name, row["sceneGI"], gi["rays"], gi["hits"], gi["reflectedRays"], 2, QHD)
        temporal.sha(row["imageSha256"])
    require(previous_revision == view["captureSceneRevision"] and
            rows[-1]["imageSha256"].lower() == item["imageSha256"].lower(), "Unbound window endpoint")
    return rows


def check_window(study, item, launch, sample, native, root):
    # The public reader opens exactly one scene. Bind its existing validators to the
    # current item only after checking the complete four-scene inventory and its hash.
    one = dict(study, results=[item])
    stem = item["scene"]+"-deferred"
    window = temporal.document(root, stem+"-window.json", item["windowSha256"])
    temporal.validate_launch(launch, one, item, sample, stem)
    temporal.validate_native(native, sample["renderDiagnostics"], study["backend"])
    temporal.validate_presentation(one, item, sample)
    rows = window_rows(window, sample, item)
    temporal.validate_instancing(one, item, launch, sample, rows)
    temporal.validate_submission(one, sample, rows)
    temporal.validate_scene_history(one, item, sample, rows)
    temporal.validate_final_frame(rows, sample)
    return rows


def replay_baseline(prefix, ledger):
    """Rebuild the registered UHD report, including the original QHD Hero readers and fixture generation."""
    expected = uhd.PROGRAM+f"Tests/RenderQuality/Delivery/cinematic_uhd.py --prefix {prefix} --output build/RVXBatch01/{prefix}-uhd.json"
    saved, pin = uhd.registered(ledger, prefix+"-uhd", uhd.BATCH/(prefix+"-uhd.json"), expected)
    expect(saved, schema="RVX.CinematicUHD.v1", prefix=prefix, adapter=matrix.GPU, width=3840, height=2160,
           passed=True, evidenceComplete=True, visualApproval=False, performanceQualification=False,
           temporalQualification=False, errors=[])
    rebuilt = dict(prefix=prefix, studies=[], frames=[], pairs=[])
    uhd.collect(rebuilt)
    for key, value in json.loads(json.dumps(rebuilt, allow_nan=False)).items():
        require(material.fingerprint(saved[key]) == material.fingerprint(value), "Changed UHD reference: "+key)
    hero = parse(checked_bytes(uhd.BATCH/(gallery_identity.hero_name(prefix)+".json"), saved["heroSha256"]))
    expect(hero, sourceCommit=saved["sourceCommit"], executableSha256=saved["executableSha256"])
    return hero, saved, pin


def read_study(ledger, hero, run, api, spp, window):
    root = scene.CAPTURES/run
    cmd = command(run, api, spp, window)
    study, pin = uhd.registered(ledger, run, root/"study.json", cmd)
    study_contract(study, run, api, hero, spp, window)
    names = {"study.json"}
    for name in uhd.SCENES:
        stem = name+"-deferred"
        names.update(stem+k for k in (".log", ".json", ".ppm", "-native.json", "-launch.json"))
        if window:
            names.add(stem+"-window.json")
            names.update(stem+f"-frame-{tick}.ppm" for tick in TICKS[:-1])
    require({p.name for p in root.iterdir()} == names, "Missing or unexpected native files: "+run)
    ref, = (s for s in hero["studies"] if s["backend"] == api and s["mode"] == "lit")
    shader = scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders"/history.BACKENDS[api]
    fixture = history.check_shaders(study, shader, ref, False)
    expect(ref, shaderFixtureSha256=fixture)
    return study, shader, dict(runId=run, backend=api, command=cmd, studySha256=pin,
                               inventorySha256=ref["inventorySha256"], shaderFixtureSha256=fixture)


def load_capture(study, item, reference, shader, catalog):
    name, api, spp = item["scene"], study["backend"], study["sceneGISamples"]
    root = scene.CAPTURES/study["runId"]
    stem = name+"-deferred"
    extent = study["width"], study["height"]
    expect(item, report=str(root/(stem+".json")), catalog=catalog["path"], catalogSha256=catalog["sha256"])
    sample = parse(checked_bytes(Path(item["report"]), item["reportSha256"]))
    launch = parse(checked_bytes(root/(stem+"-launch.json"), item["launchSha256"]))
    native = parse(checked_bytes(root/(stem+"-native.json"), item["nativeSha256"]))
    verify_launch(launch, study, item, root, shader)
    scene.check_native(native, api)
    expect(sample, screenshotPath=str(root/(stem+".ppm")))
    expect(sample["readiness"], timeoutMs=launch["readyTimeoutMs"])
    expect(sample["runtimeComposition"], cookedShaderRoot=str(shader), cookedResourceRoot=catalog["root"],
           runtimeOnlyComposition=True, cookedShaderProvider=True, qualifiedCookedShaderProvider=True,
           cookedResourcePolicy=True, sourceShaderFallbackEnabled=False)
    matrix.asset_location(sample, catalog["path"], declared_root=catalog["root"], manifest=catalog["manifest"])
    require(history.check_assets(sample, Path(catalog["root"])) == reference["assets"], "Different cooked scene inputs")
    path = root/(stem+".log")
    text = checked_bytes(path, item["logSha256"]).decode("utf-8-sig", "replace")
    scene.check_log(text, api, banded=study["runId"] in BAND_RUNS)
    require(matrix.check_log(path) == item["logSha256"].lower(), "Changed host log")
    if extent == UHD:
        uhd.check_extent(text, api)
    else:
        for label in ("WindowSubsystem initialized: ", history.BACKENDS[api]+" SwapChain created: ",
                      "RenderContext: Created swap chain ", "SceneRenderer: Created depth buffer "):
            require(set(re.findall(re.escape(label)+r"(\d+x\d+)\b", text)) == {"2560x1440"}, "Wrong QHD extent")
    detail = final_receipt(sample, item, reference, api, study["sourceCommit"], catalog["manifestSha256"].lower(),
                           spp, extent, run=study["runId"])
    bounds = lobe_bounds(text, study["runId"], detail["frame"], detail["work"])
    if bounds is not None:
        detail["lobeBounds"] = bounds
    band_proof = trace_bands(text, study["runId"], detail["frame"], detail["work"])
    if band_proof is not None:
        detail["traceBands"] = band_proof
    start = detail["frame"] - (7 if "captureWindow" in study else 0)
    paths = cost.path_messages(text, start, detail["frame"])
    require(not paths["reportedTruncations"] and all(int(k) == detail["work"]["segmentLimit"]
            for k in re.findall(r"Scene GI paths: frame=\d+, limit=(\d+),", text)), "Truncation or wrong path limit")
    detail.update(scene=name, backend=api, runId=item["runId"], spp=spp, extent=list(extent),
                  queueCreation=queue_config(text, api), pathDiagnostics=paths,
                  **{k:item[k] for k in uhd.PINS})
    if "captureWindow" in study:
        detail["windowSha256"] = item["windowSha256"]
        detail["frames"] = check_window(study, item, launch, sample, native, root)
    return detail


def native_image(run, name, pin, extent):
    path = scene.CAPTURES/run/name
    if extent == UHD:
        return uhd.pixels(checked_bytes(path, pin)).reshape(2160, 3840, 3)
    return scene.image_bytes(path, pin).reshape(1440, 2560, 3)


def controls(left, right):
    def signature(row, key):
        if key == "graphSha256":
            return row.get("graphControlSha256", row[key])
        return row[key]

    issues = [k for k in ("scene", "backend", "profileHash", "fixedTime", "cameraBookmark", "viewIdentity",
                          "graphSha256", "queueCreation", "exposureMode", "finalOutput", "extent")
              if signature(left, k) != signature(right, k)]
    for key in ("orderedContentSha256", "count"):
        if left["materials"][key] != right["materials"][key]:
            issues.append("materials."+key)
    for key in ("sceneLightStateHash", "primaryDirectionalLightId"):
        if left["lighting"][key] != right["lighting"][key]:
            issues.append("lighting."+key)
    for key in (*scene.LIGHTS, *scene.TABLES, "lightContentKey", "receivers"):
        if left["work"][key] != right["work"][key]:
            issues.append("work."+key)
    result = dict(matched=not issues, differences=issues,
                  contentRevisionsExact=left["materials"]["contentRevisions"] == right["materials"]["contentRevisions"],
                  frameExposureIdentityExact=left["frameExposureIdentity"] == right["frameExposureIdentity"])
    if "traceBands" in left or "traceBands" in right:
        result["executionGraphExact"] = left["graphSha256"] == right["graphSha256"]
    return result


def comparison(a, b, reference, observed):
    metrics = measure(reference, observed)
    exact = metrics["all"]["differentPixels"] == 0
    require(exact == (a["imageSha256"].lower() == b["imageSha256"].lower()), "Image pins disagree with samples")
    return dict(reference=a["runId"], observed=b["runId"], referenceSha256=a["imageSha256"],
                observedSha256=b["imageSha256"], rgb8Exact=exact, regions=metrics, controls=controls(a,b),
                workDelta={key:b["work"][key]-a["work"][key] for key in WORK})


def time_series(run, shot, baseline):
    frames = shot["frames"]
    previous = None
    adjacent = []
    for row in frames:
        current = native_image(run, row["image"], row["imageSha256"], QHD)
        if previous is not None:
            adjacent.append(dict(before=row["tick"]-1, after=row["tick"], regions=measure(previous, current)))
        previous = current
    base = scene.image_bytes(Path(baseline["image"]), baseline["imageSha256"]).reshape(1440, 2560, 3)
    endpoint = comparison(baseline, shot, base, previous)
    return dict(run=shot, adjacent=adjacent, endpoint=endpoint,
                endpointWorkExact=not any(endpoint["workDelta"].values()),
                adjacentMeanAbsRGB=float(np.mean([p["regions"]["all"]["meanAbsRGB"] for p in adjacent])))


def sensitivity(details, images):
    comparisons = {str(k):comparison(details[4], details[k], images[4], images[k]) for k in (1, 2)}
    delta = {}
    for name in REGIONS:
        one, two = (comparisons[k]["regions"][name]["meanAbsRGB"] for k in ("1", "2"))
        delta[name] = two-one if one is not None and two is not None else None
    return dict(samples={str(k):v for k,v in details.items()}, relativeTo4spp=comparisons,
                meanAbsRGB2Minus1Against4=delta)


def original(frame, study, extent):
    # The two original 2 spp reports have already been replayed, including native
    # validation, fixed timing, actual launch commands and all cooked products.
    name, api = frame["scene"], frame["backend"]
    expect(frame, samples=2, backend=study["backend"], mode="lit", screen=False, tick=120, profile="cinematic",
           runId=study["runId"]+"-"+name+"-deferred")
    root = scene.CAPTURES/study["runId"]
    checked_bytes(root/"study.json", study["studySha256"])
    sample = parse(checked_bytes(Path(frame["report"]), frame["reportSha256"]))
    text = checked_bytes(root/(name+"-deferred.log"), frame["logSha256"]).decode("utf8", "replace")
    queue = queue_config(text, api)
    lobe_bounds(text, study["runId"], frame["frame"], frame["work"])
    trace_bands(text, study["runId"], frame["frame"], frame["work"])
    fields = ("scene", "backend", "frame", "frameIdentity", "viewIdentity", "fixedTime", "profileHash",
              "runId", "work", "draws", "lighting", "image", *uhd.PINS)
    return dict(**{k:frame[k] for k in fields}, spp=2, extent=list(extent), cameraBookmark="hero",
                graphSha256=material.fingerprint({int(k):v for k,v in frame["passes"].items()}),
                queueCreation=queue, materials=material.materials(sample), frameExposureIdentity=frame["exposureStateContentHash"],
                exposureMode=sample["visualContractReceipt"]["renderExecutionReceipt"]["postProcess"]["exposureMode"],
                finalOutput=sample["visualContractReceipt"]["renderExecutionReceipt"]["postProcess"]["finalOutputFormat"])


def seal_role(role, record, prefix=LOBE_PREFIX):
    api, name = record["backend"], record["scene"]
    token = {"qhd":"capture-cinematic", "history":"history", "1":"uhd-spp1",
             "2":"uhd-pair", "4":"uhd-spp4"}[role]
    expect(record, runId=f"{prefix}-{token}-{api}-{name}-deferred")
    banded = f"{prefix}-{token}-{api}" in BAND_RUNS
    require(("lobeBounds" in record) == (role == "4"), "Missing or misplaced lobe evidence")
    require(("traceBands" in record) == ("graphControlSha256" in record) == banded,
            "Missing or misplaced SceneGI band evidence")
    if role == "4":
        frame, proof = uint(record, "frame", minimum=120), record["lobeBounds"]
        rows = proof["observations"]
        require(type(rows) is list and rows, "Empty lobe observations")
        ordered = [check_observation(r, frame) for r in rows]
        require(ordered == sorted(set(ordered)) and ordered[-1] == frame and
                material.fingerprint(rows[-1]) == material.fingerprint(proof["terminal"]), "Stale terminal lobe evidence")
        check_terminal(rows[-1], frame, record["work"])
        if banded:
            check_bands(record["traceBands"], frame, record["work"])


def seal(result):
    cases = result["cases"]
    prefix = result.get("prefix")
    require(set(cases) == {name+"-"+api for api in scene.APIS for name in uhd.SCENES}, "Incomplete camera coverage")
    launches, endpoints, comparisons = [], [], []
    for case_name, case in cases.items():
        window = case["history"]
        single, repeated = case["independentQHD"], window["run"]
        require(single["scene"]+"-"+single["backend"] == case_name, "Misplaced camera")
        require(tuple(f["tick"] for f in repeated["frames"]) == TICKS, "Missing or repeated history tick")
        require([(r["before"], r["after"]) for r in window["adjacent"]] == list(zip(TICKS, TICKS[1:])),
                "Incomplete adjacent history")
        endpoints.append(window["endpoint"])
        comparisons.append(window["endpoint"])
        sensitivity_data = case["uhd"]
        require(set(sensitivity_data["samples"]) == {"1", "2", "4"} and
                set(sensitivity_data["relativeTo4spp"]) == {"1", "2"}, "Incomplete sampling study")
        samples = sensitivity_data["samples"]
        for role, record in [("qhd", single), ("history", repeated), *samples.items()]:
            small = role in ("qhd", "history")
            expect(record, scene=single["scene"], backend=single["backend"],
                   extent=list(QHD if small else UHD), spp=2 if small else int(role))
            if prefix in scene.REPAIRED_GALLERIES:
                seal_role(role, record, prefix)
        pairs = [(window["endpoint"], single, repeated)]
        pairs.extend((sensitivity_data["relativeTo4spp"][k], samples["4"], samples[k]) for k in ("1", "2"))
        for pair, before, after in pairs:
            expect(pair, reference=before["runId"], observed=after["runId"],
                   referenceSha256=before["imageSha256"], observedSha256=after["imageSha256"],
                   rgb8Exact=before["imageSha256"].lower() == after["imageSha256"].lower())
        comparisons.extend(sensitivity_data["relativeTo4spp"].values())
        launches.extend([single, repeated, *samples.values()])
    for k in ("runId", "launchSha256", "reportSha256"):
        require(len({a[k].lower() for a in launches}) == 40, "Reused launch: "+k)
    require(all(len({r["queueCreation"] for r in launches if r["backend"] == api}) == 1 for api in scene.APIS),
            "Queue topology changed across captures")
    mismatches = [p["observed"] for p in endpoints if not p["rgb8Exact"]]
    drift = [p["observed"] for p in comparisons if not p["controls"]["matched"]]
    if prefix in scene.REPAIRED_GALLERIES:
        require(len({entry["logSha256"].lower() for entry in launches}) == 40,
                "Repeated extended gallery log")
        extended = [entry["lobeBounds"] for entry in launches if entry["spp"] == 4]
        require(len(extended) == 8, "Missing a 4 spp observation")
        result.update(lobeEndpoints=len(extended), lobeMaximum=LOBE_MAXIMUM,
                      lobeObservations=sum(len(e["observations"]) for e in extended))
    if prefix in scene.BANDED_GALLERIES:
        banded = [entry["traceBands"] for entry in launches if "traceBands" in entry]
        require(len(banded) == len(uhd.SCENES), "Incomplete Vulkan band evidence")
        result["bandEndpoints"] = len(banded)
    result.update(launchCount=40, historyFrames=64, adjacentPairs=56, endpointPairs=8, sensitivityPairs=16,
                  endpointExact=not mismatches, endpointMismatches=mismatches,
                  controlsMatched=not drift, controlDrift=drift, numericEvidenceValid=True, evidenceComplete=True, passed=True)


def collect(result):
    prefix = result["prefix"]
    require(prefix in ("gallery56", *scene.REPAIRED_GALLERIES), "Expected the registered Cinematic gallery")
    if prefix in scene.REPAIRED_GALLERIES:
        require(gallery_identity.hero_name(prefix) == f"{prefix}-hero-r2", "Wrong new Hero reference")
    ledger_path = scene.ROOT/"feature_list.json"
    ledger = parse(checked_bytes(ledger_path))
    host = uhd.product(prefix, ledger)
    hero, large, pin = replay_baseline(prefix, ledger)
    expected = scene.validate_matrix(hero["frames"])
    original_uhd = uhd.coverage(large["frames"])
    result.update(**host, sourceCommit=large["sourceCommit"], cameras=large["cameras"],
                  heroSha256=large["heroSha256"], uhdSha256=pin)
    for api in scene.APIS:
        q, = (r for r in hero["studies"] if r["backend"] == api and r["mode"] == "lit")
        u, = (r for r in large["studies"] if r["backend"] == api)
        result["studies"].extend((q, u))
        variants = {}
        for kind, spp in (("history", 2), ("uhd-spp1", 1), ("uhd-spp4", 4)):
            run = f"{prefix}-{kind}-{api}"
            study, shader, proof = read_study(ledger, hero, run, api, spp, kind == "history")
            result["studies"].append(proof)
            variants[spp] = study, shader
        for i, name in enumerate(uhd.SCENES):
            ref = expected[name, api, "lit"]
            large_ref = original_uhd[name, api]
            small = original(ref, q, QHD)
            details = {2:original(large_ref, u, UHD)}
            study, shader = variants[2]
            record = load_capture(study, study["results"][i], ref, shader, hero["catalogs"][name])
            series = time_series(study["runId"], record, small)
            for spp in (1, 4):
                study, shader = variants[spp]
                details[spp] = load_capture(study, study["results"][i], large_ref, shader, hero["catalogs"][name])
            images = {2:uhd.pixels(checked_bytes(Path(large_ref["image"]), large_ref["imageSha256"])).reshape(2160, 3840, 3)}
            for spp in (1, 4):
                images[spp] = native_image(variants[spp][0]["runId"], name+"-deferred.ppm", details[spp]["imageSha256"], UHD)
            result["cases"][name+"-"+api] = dict(independentQHD=small, history=series, uhd=sensitivity(details, images))
            del images
    require(len(result["studies"]) == 10, "Wrong number of gallery studies")
    for record in result["studies"]:
        checked_bytes(scene.CAPTURES/record["runId"]/"study.json", record["studySha256"])
    require(uhd.product(prefix, ledger) == host, "Gallery inputs changed during audit")
    checked_bytes(uhd.BATCH/(gallery_identity.hero_name(prefix)+".json"), result["heroSha256"])
    checked_bytes(uhd.BATCH/(prefix+"-uhd.json"), pin)
    seal(result)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--prefix", required=True, choices=("gallery56", *scene.REPAIRED_GALLERIES))
    cli.add_argument("--output", type=Path, required=True)
    args = cli.parse_args()
    scope = SCOPE if args.prefix not in scene.REPAIRED_GALLERIES else SCOPE.replace(
        "4 spp uses a 32-segment ceiling versus 64 at 1 and 2 spp.",
        "1, 2 and 4 spp all use a 64-segment ceiling. The 4 spp captures bind both lobe partitions "
        "to the final readback. Other telemetry lines are event-triggered, not a full frame series.")
    if args.prefix in scene.BANDED_GALLERIES:
        scope += (" Vulkan 4 spp also checks the eight ordered trace passes and terminal coverage "
                  "against the presented frame. Optical controls compare the verified logical graph "
                  "and report the difference in execution topology.")
    result = dict(schema="RVX.CinematicStability.v1", prefix=args.prefix, adapter=matrix.GPU, scope=scope,
                  passed=False, evidenceComplete=False, numericEvidenceValid=False, errors=[], visualApproval=False,
                  temporalQualification=False,
                  performanceQualification=False, diagnosticOnly=True, cases={}, studies=[],
                  decisions="Passed means the evidence was validated. Endpoint identity and control drift are separate.",
                  coverage="TAA, GI, exposure identities and submission counts per QHD frame. Full owner, material and "
                           "exposure policy receipts only at tick 120. No actual exposure-buffer samples or GPU queue timeline. "
                           "Process-local material revisions and exposure hashes are reported separately.",
                  metrics="Observed minus reference. Reference is the earlier tick, independent QHD Hero, or 4 spp UHD. "
                          "Luma=(54R+183G+19B+128)>>8. Dark <64, bright >=192, detail is a left/up luma step >=12. "
                          "Detail may overlap other masks. Percentiles are nearest ranks of maximum absolute channel "
                          "error per pixel. Empty masks have null metrics.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except (ValueError, TypeError, KeyError, OSError, IndexError, AttributeError, OverflowError) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    print(result["errors"] or {k:result[k] for k in ("endpointExact", "endpointMismatches", "controlsMatched")})
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

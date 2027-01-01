"""Audit registered SceneGI hardware captures. Completeness is not visual approval."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re

import numpy as np

import history_parity as history
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint

ROOT = Path(__file__).resolve().parents[3]
BUILD = ROOT / "build/win_x64_release"
CAPTURES = BUILD / "RealScene/Captures"
BIN = BUILD / "Samples/RenderVerseSamples/Release"
EXE = BIN / "RenderVerseSamplesCooked.exe"
APIS = ("dx12", "vulkan")
MODES = ("diffuse", "lit")
BANDED_GALLERIES = ("gallery56c", "gallery56d")
REPAIRED_GALLERIES = ("gallery56b", *BANDED_GALLERIES)
BAND_TAG = "RVX_GI_BANDS"
PIXELS = 2560 * 1440
# Source-specific full-scene demand, not a camera visibility list. SceneGI
# binds two additional extension textures in Northline versus the legacy CPU study.
TABLES = ("materials", "textures", "indexBuffers", "uvBuffers", "normalBuffers", "tangentBuffers")
LIGHTS = ("directionalCount", "pointCount", "spotCount")
WORK = ("receivers", "lightEvaluations", "shadowRays", "shadowVisible", "shadowTruncated")
GI = ("diffuseGIRays", "diffuseGIHits", "litReflectionRays", "diffuseGIInvalidSamples", "diffuseGIFailureMask")
# IDs, actual light set, RT tables, and static hero (visible, opaque, transparent).
SCENES = {
    "authored-living-room": ("grey-white-room-v1", (0,0,0), (65,4,65,65,65,0), (65,62,3)),
    "roadside-station": ("courtyard-porsche-v1", (1,1,9), (160,55,160,160,160,43), (140,114,26)),
    "bistro-showcase": ("bistro-v1", (1,14,3), (2909,591,551,551,551,551), (2421,2113,308)),
    "rainfall-gorge": ("rainfall-gorge-v1", (1,0,0), (887,42,267,267,267,264), (424,424,0)),
}


def settings(short, mode):
    require(mode in MODES, "Unknown SceneGI mode")
    return (8, "realtime", 1) if short else (120, "realtime", 1) if mode == "diffuse" else (120, "cinematic", 2)


def check_paths(stats, rays, hits, reflected, spp):
    """Validate counts independently of the nonzero-work requirements of the four Hero views."""
    receivers, evaluations, shadows, visible, truncated = (stats[k] for k in WORK)
    lit = stats["litReflections"]
    require(type(spp) is int and 1 <= spp <= 8, "Invalid SceneGI sampling budget")
    limit = min(64, 0xffffffff // PIXELS // spp // (4 if lit else 2))
    require(limit >= 32, "Unsupported SceneGI segment limit")
    diffuse = receivers * spp
    directions = diffuse + min(reflected, diffuse)
    min_reflections = (reflected + 2 * limit - 1) // (2 * limit)
    # A reflection count includes its own shadow segments. Only the total
    # shadow count can be subtracted to recover the transport segments.
    require(0 < receivers <= PIXELS and 0 <= hits <= rays and
            0 <= reflected <= 2 * limit * diffuse and (lit or not reflected) and
            diffuse <= rays - reflected <= 2 * limit * diffuse and
            max(reflected, rays - reflected) <= limit * diffuse + shadows and
            diffuse + min_reflections <= rays - shadows <= limit * directions, "Invalid SceneGI ray evidence")
    require(truncated == 0 and 0 <= visible <= shadows <= evaluations * limit and
            visible <= evaluations <= directions and evaluations + shadows - visible <= hits and
            0 <= rays - hits - visible <= directions, "Inconsistent SceneGI hit or visibility counts")


def counters(d, item, scene, mode, spp, frame, lights, *, expect_reuse=True):
    # Fixed Hero controls must reuse the prior inputs. The registered
    # walkthrough can also be checked on a known terrain replacement tick.
    require(type(expect_reuse) is bool and (expect_reuse or scene == "rainfall-gorge"),
            "Only the Gorge LOD control expects a full table replacement")
    _, selected, tables, _ = SCENES[scene]
    sun, point, spot = selected
    for source in (d, item):
        expect(source, sceneGIRequest=mode, sceneGISamples=spp)
        row = source["sceneGI"]
        require(set(row) == {*LIGHTS, *TABLES, *WORK, "tablesReused", "litReflections", "lightContentKey"},
                "Unexpected SceneGI readback shape")
        expect(row, tablesReused=expect_reuse, litReflections=mode == "lit", shadowTruncated=0,
               **dict(zip(LIGHTS, selected, strict=True)), **dict(zip(TABLES, tables, strict=True)))
        uint(row, "lightContentKey", minimum=1)
        for k in WORK:
            uint(row, k, bits=32)
    stats = d["sceneGI"]
    require(item["sceneGI"] == stats, "Study and readback disagree")
    expect(item, diffuseGIFeatureId=13, presentedFrameSequence=frame)
    expect(d, diffuseGIRequested=True, diffuseGICompleted=True, diffuseGIFrameSequence=frame,
           diffuseGIHistoryFrameSequence=frame, diffuseGIHistoryCommitted=True, diffuseGIHistorySampled=expect_reuse,
           diffuseGIInvalidSamples=0, diffuseGIFailureMask=0, renderSceneObjectCount=tables[0],
           renderSceneLightCount=sum(selected), renderSceneValueLightCount=sum(selected),
           pointLightAdmittedCount=point, spotLightAdmittedCount=spot)
    expect(lights, pointLightRequestedCount=point, pointLightAdmittedCount=point, spotLightRequestedCount=spot,
           spotLightAdmittedCount=spot, pointLightOverflowCount=0, spotLightOverflowCount=0,
           pointLightCapacity=256, spotLightCapacity=128, iblRequested=True, iblInputsReady=True,
           iblExecutionReady=True, csmExecutionReady=bool(sun))
    require(bool(uint(lights, "primaryDirectionalLightId")) == bool(sun), "Wrong selected directional source")
    for k in ("lightingPlanIdentity", "sceneLightStateHash"):
        uint(lights, k, minimum=1)
    rays, hits, reflected, _, _ = (uint(d, k, bits=32) for k in GI)
    check_paths(stats, rays, hits, reflected, spp)
    evaluations, shadows, visible = (stats[k] for k in ("lightEvaluations", "shadowRays", "shadowVisible"))
    require(hits > 0 and (reflected > 0) == (mode == "lit"), "Missing Hero ray evidence")
    if sum(selected):
        require(visible > 0, "Missing Hero light visibility work")
    else:
        require(not (evaluations or shadows or visible), "Unexpected light work in the unlit room")
    return {**stats, **{k:d[k] for k in GI}}


def gi_passes(*, banded=False):
    passes = history.GI_PASSES.copy()
    if banded:
        start = passes.index("RayTracedDiffuseGI") + 1
        passes[start:start] = [f"RayTracedDiffuseGIBand{i}" for i in range(1, 8)]
    return passes


def owners(execution, d, frame, screen, *, banded=False):
    if banded:
        expect(execution, backend="vulkan")
        require(not screen, "Banded GI cannot use the diffuse SSR path")
    expect(execution, schemaVersion=13, available=True, graphComposed=True, executionSucceeded=True,
           presented=True, succeeded=True, requestedRecipe="deferred", resolvedRecipe="deferred", quality="high")
    features = execution["features"]
    require(len(features) == len(history.SPLIT), "Incomplete feature receipt")
    passes = {}
    for row, (owner, phase) in zip(features, history.SPLIT, strict=True):
        names = row["graphPassNames"]
        require(type(names) is list and all(type(x) is str and x for x in names), "Invalid graph pass names")
        expect(row, featureId=owner, phase=phase, featureSchemaVersion=1, requirement="required", selected=True,
               fallbackUsed=False, fallbackForFeatureId=0, selectedFallbackFeatureId=0, diagnostic="",
               contractCompletedWithoutGraphWork=not names, graphPassCount=len(names), executedGraphPassCount=len(names))
        expect(row["readiness"], compiled=True, hardwareSupported=True, implementationSupported=True,
               pipelineReady=True, inputsReady=True, executed=True, diagnostic="")
        for name in names:
            if name.startswith(("DiffuseGI", "RayTracedDiffuseGI")):
                require(owner == 13, "GI pass outside the incident-light owner")
            if name.startswith("SSR"):
                require(owner == 9, "SSR outside the reflection owner")
        passes[owner] = names
    require(passes[13] == gi_passes(banded=banded), "Missing, reordered or duplicate GI work")
    for owner, name in ((4,"GBufferPass"), (4,"CameraVelocityPass"), (5,"DeferredLightingPass"),
                        (7,"GTAOTemporalResolve"), (2,"ExposureAdaptation"), (2,"TAAResolve"), (2,"ToneMapping")):
        require(passes[owner].count(name) == 1, "Missing or duplicate " + name)
    require(("presentedSSRTrace" in d) == screen, "Unexpected SSR route")
    expected = []
    if screen:
        trace = d["presentedSSRTrace"]
        mips = uint(trace, "hiZMipCount", bits=32, minimum=1)
        require(mips == max(2560, 1440).bit_length(), "Incomplete or oversized native 2K Hi-Z chain")
        expect(trace, frameSequence=frame, presented=True, graphExecutionFinalized=True, executed=True,
               hiZBuilt=True, traceScheduled=True, hiZPassCount=mips, tracePassCount=1, resolvePassCount=1)
        expected = ["SSRHiZBase"] + ["SSRHiZReduce"]*(mips-1) + ["SSRHiZTrace", "SSRProbeIBLResolve"]
    require(passes[9] == expected, "SSR did not execute exactly the selected path")
    return passes


def check_history(execution, d, frame):
    post = execution["postProcess"]
    ao = execution["ambientOcclusion"]
    exposure = uint(post, "exposureStateContentHash", minimum=1)
    for row in (post, d["postProcessActualExecution"]):
        expect(row, taaExecuted=True, exposureExecuted=True, fallbackUsed=False, exposureStateContentHash=exposure,
               taaExposureStateHash=exposure, toneMapExposureStateHash=exposure)
    for row in (d["postProcessActualExecution"], d["ambientOcclusionActualExecution"]):
        expect(row, receiptFrameSequence=frame, presentedFrameAligned=True, executionReceiptSucceeded=True)
    for row in (ao, d["ambientOcclusionActualExecution"]):
        expect(row, executed=True, lightingConsumerExecuted=True, outputPublished=True, fallbackUsed=False,
               lightingAOFieldContentHash=uint(row, "aoFieldContentHash", minimum=1))
    for row, prefix in ((post, "history"), (ao, "history"), (post, "exposureHistory")):
        expect(row, **{prefix+k:True for k in ("AvailableBefore","Sampled","CandidateProduced","Committed")},
               **{prefix+"Abandoned":False, prefix+"ResetReasons":0})
    return exposure


def verify_report(sample, item, api, profile, mode, spp, tick, commit, fixed, manifest):
    scene = item["scene"]
    asset, _, _, (visible, opaque, transparent) = SCENES[scene]
    frame = uint(sample, "presentedFrameSequence", minimum=tick)
    expect(sample, schemaId="RVX.SampleReport", validationRunId=item["runId"], sampleName=scene,
           showcaseProfile=profile, requestedBackend=api, backend=api, width=2560, height=1440, quality="high",
           requestedRenderPath="direct", actualRenderPath="direct", submittedFrameSequence=frame,
           assetId=asset, assetLoaded=True, diagnostics=True, fallbackReasons=[], **{"pass":True})
    require(sample.get("showcaseTour", False) is False, "Unexpected moving camera")
    expect(sample["readiness"], waitRequested=True, ready=True, minimumFrames=tick, maximumFrames=2400)
    view = sample["visualContractReceipt"]
    expect(view, satisfied=True, captureTick=tick, captureCarryingFrameSequence=frame, cameraBookmarkId="hero",
           requestedPipeline="deferred", observedPipeline="deferred", quality="high", fixedTimeNumerator=1,
           fixedTimeDenominator=60, manifestContentSha256=manifest, deterministicSeed=fixed["deterministicSeed"])
    if tick == 8:
        expect(view, deterministicQualification=False)
    exe = view["renderExecutionReceipt"]
    expect(exe, backend=api)
    expect(exe["build"], sourceCommit=commit, preset=matrix.PRESET)
    expect(exe["frameIdentity"], frameSequence=frame, sceneRevision=uint(view,"captureSceneRevision",minimum=1),
           configurationRevision=uint(view,"captureConfigurationRevision",minimum=1),
           surfaceGeneration=uint(view,"captureSurfaceGeneration",minimum=1))
    expect(exe["viewIdentity"], role="main", subViewIndex=0, sceneRuntimeId=uint(view,"captureSceneRuntimeId",minimum=1),
           cameraEntityPacked=uint(view,"captureCameraEntityPacked",minimum=1))
    d = sample["renderDiagnostics"]
    expect(d, completedPresentedFrameSequence=frame, renderSceneFrameSequence=frame, engineRequiredSceneFrameSequence=frame,
           engineRequiredSceneRevision=view["captureSceneRevision"], activeCameraIdentity=view["captureCameraEntityPacked"],
           renderPolicyExecutedTier="Direct", renderPolicySelectedTier="Direct", renderPolicyTierFallbackReason="None",
           renderPolicyExecutionStatus="Completed", renderPolicyReportFrameSequence=frame,
           opaqueExecutionCompleted=True, opaqueExecutedDrawCountAvailable=True, opaqueExecutedDrawCount=opaque,
           gpuDrivenOpaqueDirectDrawCount=opaque, gpuDrivenEnabled=False, gpuDrivenOpaqueIndirectBatchCount=0,
           gpuDrivenOpaqueSubmittedSourcePacketCount=0, textureIBLEnabled=True, visibleObjectCount=visible,
           nativeValidationEnabled=True, nativeValidationAvailable=True, nativeValidationReadComplete=True,
           nativeValidationWarningCount=0, nativeValidationErrorCount=0, nativeValidationCorruptionCount=0,
           materialUsedFallback=False, presentedMaterialBindingsAvailable=True, presentedMaterialBindingsOverflow=False,
           **{k:0 for k in history.NO_LOSS}, **{k:transparent for k in (*history.STAGED,*history.EXECUTED)})
    expect(exe["deferredOpaque"], available=True, status="completed")
    require(0 < uint(exe["deferredOpaque"],"executedPacketCount") <= opaque and
            exe["deferredOpaque"]["executedPacketCount"] <= uint(exe["deferredOpaque"],"plannedPacketCount"),
            "Missing actual Deferred packets")
    expect(item["submission"], tier="Direct", directOpaqueDraws=opaque, indirectOpaqueBatches=0,
           indirectOpaquePackets=0, executedOpaqueDraws=opaque)
    bindings = d["presentedMaterialBindings"]
    require(bindings and all(x["fallbackUsed"] is False and x["frameSequence"] == x["presentationSequence"] == frame
                             for x in bindings), "Missing or stale material execution")
    screen = mode == "diffuse" and scene != "rainfall-gorge"
    expect(item, screenSpaceReflections=screen, roomGI=False, deterministicSeed=fixed["deterministicSeed"])
    passes = owners(exe, d, frame, screen)
    require(("TransparentSortedAndAdditive" in passes[11]) == bool(transparent), "Unexpected translucency work")
    if scene == "rainfall-gorge":
        require("ObjectVelocityPass" in passes[4] and "RiverSurface" in passes[6] and
                uint(d, "vegetationVelocityDraws", minimum=1), "Incomplete live Gorge evidence")
    counts = counters(d, item, scene, mode, spp, frame, exe["lighting"])
    exposure = check_history(exe, d, frame)
    draws = history.draw_identity(sample)
    return dict(frame=frame, frameIdentity=exe["frameIdentity"], viewIdentity=exe["viewIdentity"],
                fixedTime=fixed, exposureStateContentHash=exposure, lighting=exe["lighting"], passes=passes,
                profileHash=uint(exe, "profileHash", minimum=1), work=counts, draws=draws, screen=screen,
                bindingCount=len(bindings), historySampled=True, historyCommitted=True)


def check_log(text, api, *, banded=False):
    require(banded or BAND_TAG not in text, "Unexpected SceneGI band telemetry")
    require(re.findall(r"Selected GPU: ([^\r\n]+)", text) == [matrix.GPU], "Unexpected or repeated GPU selection")
    stages = [f"{history.BACKENDS[api]} Device shutdown complete", "RenderContext shutdown complete",
              "JobSystem shutdown complete", "=== RenderVerseX Engine Shutdown Complete ===",
              "RenderVerseX Logger Shutdown"]
    require(all(text.count(k) == 1 for k in stages) and
            all(text.index(a) < text.index(b) for a,b in zip(stages,stages[1:])), "Incomplete shutdown")
    if api == "dx12":
        require(text.count("RVX_DX12_DEBUG_QUEUE_SUMMARY") == 1 and
                "messageCount=0 errorCount=0 corruptionCount=0 reportWritten=true" in text, "Missing DX12 summary")


def check_launch(launch, scene, run, folder, shader, exe, api, mode, short):
    tick, profile, spp = settings(short, mode)
    stem = scene + "-deferred"
    expect(launch, runId=run+"-"+stem, executableSha256=exe, exitCode=0)
    timeout = uint(launch, "readyTimeoutMs", minimum=1)
    uint(launch, "processElapsedMs", minimum=1)
    args = ["--sample",scene,"--backend",api,"--cooked-shader-root",str(shader),
            "--pipeline","deferred","--render-path","direct","--quality","high","--view","hero",
            "--smoke","--frames",str(tick),"--capture-tick",str(tick),"--fixed-delta","0.0166666666666667",
            "--wait-ready","--ready-timeout-ms",timeout,"--ready-max-frames","2400",
            "--width","2560","--height","1440","--screenshot",str(folder/(stem+".ppm")),
            "--report",str(folder/(stem+".json")),"--diagnostics","--validation","--showcase-profile",profile,
            "--scene-gi",mode,"--scene-gi-samples",str(spp),"--borderless-window"]
    require(launch["arguments"] == args and timeout <= 3600000, f"Noncanonical launch: {run}, {scene}")


def check_native(native, api):
    expect(native, schemaVersion=1, available=True, readComplete=True, passed=True, warningCount=0, errorCount=0,
           corruptionCount=0, messageCount=0)
    if api == "dx12":
        expect(native, schema="RVX.DX12DebugQueue", debugLayerEnabled=True, criticalMessagesVisible=True,
               discardedMessageCount=0, retrievalMessageCount=0, coverage="warning-error-corruption", messages=[])
    else:
        expect(native, schema="RVX.VulkanValidation", validationEnabled=True, messengerCreated=True,
               coverage="warning-error-through-instance-destruction")


def image_bytes(path, sha):
    raw = checked_bytes(path, sha)
    require(raw.startswith(matrix.HEADER) and len(raw) == len(matrix.HEADER) + 3*PIXELS, f"Wrong P6: {path}")
    pixels = np.frombuffer(raw, np.uint8, offset=len(matrix.HEADER)).reshape(-1,3)
    require(pixels.max() > pixels.min(), "Uniform readback")
    return pixels


def frame(study, item, baseline, shader, short):
    api, mode, run, scene = study["backend"], study["sceneGI"], study["runId"], item["scene"]
    tick, profile, spp = settings(short, mode)
    directory = CAPTURES/run
    stem = scene+"-deferred"
    catalog, fixed = baseline["catalogs"][scene], baseline["fixedTimes"][scene]
    path = directory / (stem+".json")
    image = directory / (stem+".ppm")
    expect(item, runId=run+"-"+stem, pipeline="deferred", report=str(path),
           catalog=catalog["path"], catalogSha256=catalog["sha256"])
    sample = parse(checked_bytes(path, item["reportSha256"]))
    expect(sample, screenshotPath=str(image))
    log = directory / (stem+".log")
    text = checked_bytes(log,item["logSha256"]).decode("utf8",errors="replace")
    check_log(text, api)
    if run.startswith(tuple(prefix+"-capture-" for prefix in REPAIRED_GALLERIES)):
        import gallery_identity as identity
        identity.check_ordinary_log(text)
    require(matrix.check_log(log) == item["logSha256"].lower(), "Log drift")
    check_native(parse(checked_bytes(directory/(stem+"-native.json"),item["nativeSha256"])),api)
    launch = parse(checked_bytes(directory/(stem+"-launch.json"),item["launchSha256"]))
    check_launch(launch, scene, run, directory, shader, study["executableSha256"], api, mode, short)
    if run.startswith(tuple(prefix+"-capture-" for prefix in REPAIRED_GALLERIES)):
        import cinematic_uhd
        expect(launch, readyTimeoutMs=cinematic_uhd.launch_deadline(scene, run, api))
    expect(sample["readiness"], timeoutMs=launch["readyTimeoutMs"])
    image_bytes(image, item["imageSha256"])
    expect(sample["runtimeComposition"], cookedShaderRoot=str(shader), cookedResourceRoot=catalog["root"],
           runtimeOnlyComposition=True, cookedShaderProvider=True, qualifiedCookedShaderProvider=True,
           cookedResourcePolicy=True, sourceShaderFallbackEnabled=False)
    matrix.asset_location(sample, catalog["path"], declared_root=catalog["root"], manifest=catalog["manifest"])
    assets = history.check_assets(sample, Path(catalog["root"]))
    catalog_ids = {x["id"] for x in parse(checked_bytes(Path(catalog["path"]),catalog["sha256"]))["assets"]}
    require(set(assets) == catalog_ids, f"Incomplete loaded assets for {scene}")
    detail = verify_report(sample, item, api, profile, mode, spp, tick, baseline["sourceCommit"], fixed,
                           catalog["manifestSha256"].lower())
    return dict(scene=scene, backend=api, mode=mode, profile=profile, samples=spp, tick=tick, runId=item["runId"],
                image=str(image), report=str(path), assets=assets, shutdownVerified=True,
                **{field:item[field] for field in ("reportSha256","launchSha256","logSha256","nativeSha256",
                                                    "imageSha256","catalogSha256")}, **detail)


def load_study(run, ledger, baseline, short, exe, shader_pins):
    require(re.fullmatch("[a-zA-Z0-9-]+",run), "Invalid run ID")
    folder = CAPTURES/run
    path = folder/"study.json"
    pin = history.registered_hash(path,ledger,run)
    feature, = [f for f in ledger["features"] if f["id"] == "gfx-24"]
    plan, = [p for p in feature["verification"] if p["id"] == run]
    record, = [p for p in feature["evidence"] if p["verificationId"] == run]
    expect(record, command=plan["command"], artifact=plan["expectedArtifact"])
    study = parse(checked_bytes(path,pin))
    api, mode = study["backend"], study["sceneGI"]
    require(api in APIS, "Invalid backend")
    tick, profile, spp = settings(short, mode)
    expect(study, **matrix.COMMON, schema="RVX.RealSceneStudy", runId=run, executableSha256=exe,
           sourceCommit=baseline["sourceCommit"], probe="none", width=2560, height=1440, captureTick=tick,
           sceneGISamples=spp, showcaseProfile=profile, shortDiagnostic=short, visualApproval=False,
           roomGI=False, roomGIView="beauty", roomGISeed=None, roomExposureEV100=None)
    for flag in ("shaderRootOverride","roomSettingsOverride","roomGlobalIBL","roomGISsr","showcaseTour",
                 "deferredInstancing","instancingDisabled","captureWindow","renderBudgetMiB"):
        require(flag not in study, f"Unexpected override: {flag}")
    names = [item["scene"] for item in study["results"]]
    if run.startswith(tuple(prefix+"-capture-" for prefix in REPAIRED_GALLERIES)):
        import cinematic_uhd
        require(not short and tuple(names) == cinematic_uhd.SCENES, "Wrong repaired Hero coverage")
        expect(plan, required=True, command=cinematic_uhd.hero_command(run, api, mode),
               expectedArtifact=path.relative_to(ROOT).as_posix())
    require(len(names) == (1 if short else 4) and len(set(names)) == len(names) and set(names) <= SCENES.keys(),
            "Wrong scene coverage")
    shader = BUILD / "Tests/Fixtures/Gfx25CandidateShaders" / history.BACKENDS[api]
    inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
    require(shader_pins.setdefault(api,inventory) == inventory, "Mixed shader generations")
    proof = history.check_shaders(study,shader,{"inventorySha256":inventory},False)
    frames = [frame(study,x,baseline,shader,short) for x in study["results"]]
    return dict(runId=run,studySha256=pin,backend=api,mode=mode,shaderFixtureSha256=proof,
                inventorySha256=inventory,command=record["command"]), frames


def rgb_difference(a,b):
    require(a.shape == b.shape and a.ndim == 2 and a.shape[1] == 3 and a.dtype == b.dtype == np.uint8,
            "Incompatible RGB8 frames")
    difference = np.abs(a.astype(np.int16)-b)
    pixel = difference.max(axis=1)
    edges = (0,1,2,5,9,17,33,65,256)
    labels = ("0","1","2-4","5-8","9-16","17-32","33-64","65-255")
    bins = np.histogram(pixel,bins=edges)[0]
    return dict(pixelCount=len(pixel), differentPixels=int(np.count_nonzero(pixel)),
                meanAbsoluteChannelError=float(difference.mean()), peakAbsoluteChannelError=int(pixel.max()),
                p99AbsoluteChannelError=float(np.percentile(difference,99)),
                maxChannelErrorBands=dict(zip(labels,map(int,bins),strict=True)))


def compare(dx,vk):
    for key in ("scene","mode","tick","samples","profile","profileHash","fixedTime","assets","screen","passes"):
        require(dx[key] == vk[key], "Different comparison inputs: "+key)
    for key in (*LIGHTS,*TABLES,"lightContentKey","litReflections"):
        require(dx["work"][key] == vk["work"][key], "Different light or material selection: "+key)
    require(dx["backend"] == "dx12" and vk["backend"] == "vulkan", "Wrong pair order")
    rgb = rgb_difference(*[image_bytes(Path(row["image"]),row["imageSha256"]) for row in (dx,vk)])
    return dict(scene=dx["scene"], mode=dx["mode"], dx12=dx["runId"], vulkan=vk["runId"], rgb8=rgb,
                workVulkanMinusDx12={k:vk["work"][k]-dx["work"][k] for k in (*GI,*WORK)},
                drawDifferences={k:{"dx12":v,"vulkan":vk["draws"][k]} for k,v in dx["draws"].items()
                                 if v != vk["draws"][k]})


def validate_matrix(frames):
    required = {(scene,api,mode) for scene in SCENES for api in APIS for mode in MODES}
    actual = Counter((x["scene"],x["backend"],x["mode"]) for x in frames)
    require(actual == Counter(required), "Expected exactly one capture per scene, backend and mode")
    by_key = {(x["scene"],x["backend"],x["mode"]):x for x in frames}
    for scene in SCENES:
        rows = [x for x in frames if x["scene"] == scene]
        for key in ("lightContentKey",*LIGHTS,*TABLES):
            require(len({row["work"][key] for row in rows}) == 1, f"Drifting {scene} {key}")
    return by_key


def collect(runs, short, report, *, gallery_release=None):
    require(len(runs) == len(set(runs)) == (16 if short else 4), "Expected unique capture IDs for this suite")
    ledger = parse(checked_bytes(ROOT/"feature_list.json"))
    host = None
    if gallery_release is None:
        require(not any(run.partition("-")[0] in REPAIRED_GALLERIES for run in runs),
                "Repaired Hero requires its own release proof")
        baseline, pin = history.registered_matrix(ROOT/"build/RVXBatch01/matrix.json",ledger)
    else:
        import gallery_identity as identity
        import cinematic_uhd
        expected = identity.hero_runs(gallery_release)
        require(not short and list(runs)==expected,
                "Wrong inputs for the gallery transition")
        baseline, pin = identity.selected(ledger,gallery_release)
        host = cinematic_uhd.product(gallery_release,ledger)
        expect(host, inputCount=353, executableSha256=digest(checked_bytes(EXE)).upper())
        report["archiveSha256"] = host["archiveSha256"]
        proof = identity.proof_label(gallery_release)
        report["catalogProofSha256"] = history.registered_hash(identity.LAB/(proof+".json"),ledger,proof)
    exe = digest(checked_bytes(EXE)).upper()
    report.update(sourceCommit=baseline["sourceCommit"], baselineSha256=pin, executableSha256=exe,
                  adapter=matrix.GPU, catalogs=baseline["catalogs"])
    for scene,package in matrix.PACKAGES.items():
        catalog = baseline["catalogs"][scene]
        root = BIN / "Assets" / package
        expect(catalog, root=str(root), path=str(root/"catalog.json"), manifest=str(root/"renderverse-samples.json"))
        fixed = matrix.read_fixed_time(parse(checked_bytes(root/"renderverse-samples.json",
                                                          catalog["manifestSha256"])), scene)
        require(fixed == baseline["fixedTimes"][scene], "Changed time or seed")
    shader_pins = {}
    for run in runs:
        try:
            study, frames = load_study(run,ledger,baseline,short,exe,shader_pins)
            report["studies"].append(study)
            report["frames"].extend(frames)
        except Exception as error:
            report["errors"].append(f"{run}: {type(error).__name__}: {error}")
    require(not report["errors"], "Incomplete or invalid studies")
    by_key = validate_matrix(report["frames"])
    for scene in SCENES:
        for mode in MODES:
            report["pairs"].append(compare(by_key[scene,"dx12",mode],by_key[scene,"vulkan",mode]))
    require(digest(checked_bytes(EXE)).upper() == exe, "Host changed during verification")
    if host is not None:
        require(host==cinematic_uhd.product(gallery_release,ledger), "Installed gallery changed during replay")
    report["passed"] = True


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--short",action="store_true")
    cli.add_argument("--gallery-release", choices=("gallery56", *REPAIRED_GALLERIES))
    cli.add_argument("--runs",nargs="+",required=True)
    cli.add_argument("--output",type=Path,required=True)
    args = cli.parse_args()
    report = dict(schema="RVX.SceneTransport.v1", passed=False, short=args.short, requested=args.runs,
                  visualApproval=False, performanceQualification=False, studies=[],frames=[],pairs=[],errors=[],
                  scope="Registered Hero captures only. No visual, timing, Shipping or arbitrary-scene qualification. "
                        "Error bands count pixels by largest RGB8 component difference. Draw hashes are process-local.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            collect(args.runs,args.short,report,gallery_release=args.gallery_release)
        except Exception as error:
            report["errors"].append(f"{type(error).__name__}: {error}")
            raise
        finally:
            json.dump(report,out,indent=2,ensure_ascii=False,allow_nan=False)
            out.write("\n")
    print(f"Verified {len(report['frames'])} SceneGI presentations, {len(report['pairs'])} comparisons")


if __name__ == "__main__":
    main()

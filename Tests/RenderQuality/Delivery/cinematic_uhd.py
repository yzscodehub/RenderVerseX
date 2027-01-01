"""Verify native 3840x2160 Cinematic Hero captures against the same installed 2K product."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import history_parity as history
import matrix
from matrix import checked_bytes, digest, expect, parse, require, uint
import scene_transport as scene
import transport_cost as cost


WIDTH, HEIGHT, SPP = 3840, 2160, 2
PIXELS = WIDTH * HEIGHT
HEADER = b"P6\n3840 2160\n255\n"
SCENES = ("bistro-showcase", "authored-living-room", "roadside-station", "rainfall-gorge")
# Cinematic profiles in Bistro, LivingRoom and Northline Scene.json, and RainfallGorgeSample.cpp.
BLOOM = {"bistro-showcase": True, "authored-living-room": False, "roadside-station": True, "rainfall-gorge": True}
BLOOM_PASSES = ("BloomExtract", "BloomDownsample1", "BloomDownsample2", "BloomCompositePyramid")
BATCH = scene.ROOT / "build/RVXBatch01"
PROGRAM = "& 'C:/Users/yinzs/.cache/codex-runtimes/codex-primary-runtime/dependencies/python/python.exe' -B -X utf8 "
PINS = ("reportSha256", "launchSha256", "logSha256", "nativeSha256", "imageSha256", "catalogSha256")


def registered(ledger, label, path, command):
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (t for t in feature["verification"] if t["id"] == label)
    evidence, = (e for e in feature["evidence"] if e["verificationId"] == label)
    relative = path.relative_to(scene.ROOT).as_posix()
    expect(task, command=command, expectedArtifact=relative, required=True)
    expect(evidence, command=command, artifact=relative)
    pin = history.registered_hash(path, ledger, label)
    return parse(checked_bytes(path, pin)), pin


def pair_study(prefix, api):
    import gallery_identity as identity
    return prefix+("-uhd-pair-" if identity.is_gallery(prefix) else "-uhd-")+api


def long_capture(run, api):
    import gallery_identity as identity
    return api in scene.APIS and run in {f"{prefix}-uhd-{role}-{api}" for prefix in identity.RELEASES
                                         for role in ("pair","spp1","spp4")}


def launch_deadline(name, run, api):
    # The native Hero path spends this one deadline on every pre-roll frame
    # and exact render wait. The 4K study has no throughput requirement.
    return 1200000 if name=="bistro-showcase" or long_capture(run,api) else 120000


def command(run, api, uhd):
    require(uhd or not long_capture(run,api), "An extended 4K request cannot be used for a 2K reference")
    deadline = " -ReadyTimeoutMs 1200000" if long_capture(run,api) else ""
    size = "3840 -Height 2160" if uhd else "2560 -Height 1440"
    return (f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
            f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
            f"-Scenes {','.join(SCENES)} -ShowcaseProfile cinematic -Pipelines deferred -RenderPath direct "
            f"-View hero -CaptureTick 120 -Width {size} -BorderlessWindow -SceneGI lit{deadline} -SceneGISamples 2")


def hero_command(run, api, mode):
    """Validate the exact registered 2K command including scene ordering."""
    import gallery_identity as identity
    prefix, _, _ = run.partition("-capture-")
    require(identity.is_gallery(prefix) and api in scene.APIS and mode in scene.MODES,
            "Invalid Hero release or mode")
    _, profile, spp = scene.settings(False, mode)
    require(run == f"{prefix}-capture-{profile}-{api}", "Wrong registered Hero role or backend")
    return (f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
            f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
            f"-Scenes {','.join(SCENES)} -ShowcaseProfile {profile} -Pipelines deferred -RenderPath direct "
            f"-View hero -CaptureTick 120 -Width 2560 -Height 1440 -BorderlessWindow -SceneGI {mode} -SceneGISamples {spp}")


def product(prefix, ledger):
    root = BATCH/(prefix+"-inputs")
    archive, pin = registered(ledger, prefix+"-input-archive", root/"index.json",
        PROGRAM+f"Tests/RenderQuality/Delivery/transport_cost.py --prefix {prefix} --archive "
                f"--output build/RVXBatch01/{prefix}-inputs/index.json")
    expect(archive, schema="RVX.SceneTransportCostInputs.v1", prefix=prefix)
    files = archive["files"]
    require(len(files) == 353, "Incomplete gallery archive")
    for base in (root, scene.BUILD):
        actual = {path.relative_to(base).as_posix(): digest(checked_bytes(path)) for path in cost.inputs(base)}
        require(actual == files, "Changed executable, shader fixture, catalog or manifest in "+str(base))
    return dict(archiveSha256=pin, inputCount=len(files),
                executableSha256=files[scene.EXE.relative_to(scene.BUILD).as_posix()].upper())


def references(prefix, ledger, host):
    runs = [f"{prefix}-capture-{kind}-{api}" for kind in ("realtime", "cinematic") for api in scene.APIS]
    import gallery_identity as identity
    label = identity.hero_name(prefix)
    flag = f" --gallery-release {prefix}" if identity.is_gallery(prefix) else ""
    hero, pin = registered(ledger,label,BATCH/(label+".json"),
        PROGRAM+"Tests/RenderQuality/Delivery/scene_transport.py"+flag+" --runs "+" ".join(runs)+
        f" --output build/RVXBatch01/{label}.json")
    baseline, baseline_pin = identity.selected(ledger,prefix)
    if identity.is_gallery(prefix):
        proof = identity.proof_label(prefix)
        expect(hero,catalogProofSha256=history.registered_hash(BATCH/(proof+".json"),ledger,proof))
        if prefix in scene.REPAIRED_GALLERIES:
            expect(hero, archiveSha256=host["archiveSha256"])
    expect(hero, schema="RVX.SceneTransport.v1", passed=True, requested=runs, short=False, errors=[],
           visualApproval=False, performanceQualification=False, executableSha256=host["executableSha256"],
           sourceCommit=baseline["sourceCommit"], baselineSha256=baseline_pin, adapter=matrix.GPU,
           catalogs=baseline["catalogs"])
    frames = scene.validate_matrix(hero["frames"])
    require([r["runId"] for r in hero["studies"]] == runs, "Wrong 2K runs")
    cameras = {}
    for name in SCENES:
        package = scene.BIN/"Assets"/matrix.PACKAGES[name]
        catalog = baseline["catalogs"][name]
        expect(catalog, root=str(package), path=str(package/"catalog.json"), manifest=str(package/"renderverse-samples.json"))
        doc = parse(checked_bytes(Path(catalog["manifest"]), catalog["manifestSha256"]))
        entry, = (s for s in doc["samples"] if s["id"] == name)
        camera, = (c for c in entry["cameraBookmarks"] if c["id"] == "hero")
        require(120 in entry["captureTicks"] and matrix.read_fixed_time(doc, name) == baseline["fixedTimes"][name],
                "Missing fixed Hero tick or wrong seed")
        cameras[name] = camera
    # Replay both 2K modes on the repaired host. Older groups keep their
    # original Cinematic-only comparison and their own signed Hero report.
    shaders = {}
    modes = scene.MODES if prefix in scene.REPAIRED_GALLERIES else ("lit",)
    for mode, api in ((mode, api) for mode in modes for api in scene.APIS):
        _, profile, _ = scene.settings(False, mode)
        run = f"{prefix}-capture-{profile}-{api}"
        study, rows = scene.load_study(run, ledger, baseline, False, host["executableSha256"], shaders)
        expected = hero_command(run, api, mode) if prefix in scene.REPAIRED_GALLERIES else command(run, api, False)
        expect(study, command=expected, mode=mode, backend=api)
        require(study in hero["studies"], "Changed 2K study")
        for row in rows:
            # Graph owner IDs are decimal string keys in serialized JSON.
            require(json.loads(json.dumps(row, allow_nan=False)) == frames[row["scene"], api, mode],
                    "Changed 2K Hero evidence")
            if mode != "lit":
                continue
            sample = parse(checked_bytes(Path(row["report"]), row["reportSha256"]))
            receipt = sample["visualContractReceipt"]["renderExecutionReceipt"]
            presentation(receipt, sample["renderDiagnostics"], row["frame"], row["scene"], row["passes"][2])
    return hero, pin, frames, cameras


def check_study(study, run, api, hero):
    expect(study, **matrix.COMMON, schema="RVX.RealSceneStudy", runId=run, backend=api, probe="none",
           executableSha256=hero["executableSha256"], sourceCommit=hero["sourceCommit"], width=WIDTH, height=HEIGHT,
           sceneGI="lit", sceneGISamples=SPP, captureTick=120, showcaseProfile="cinematic", shortDiagnostic=False,
           roomGI=False, roomGIView="beauty", roomGISeed=None, roomExposureEV100=None, visualApproval=False)
    require(set(study) == {*matrix.COMMON, "schema", "runId", "backend", "probe", "executableSha256", "sourceCommit",
            "width", "height", "sceneGI", "sceneGISamples", "captureTick", "showcaseProfile", "shortDiagnostic",
            "roomGI", "roomGIView", "roomGISeed", "roomExposureEV100", "visualApproval", "note", "cookedShaderRoot",
            "shaders", "shaderFixtureSha256", "results"}, "Unexpected capture options")
    require(tuple(item["scene"] for item in study["results"]) == SCENES, "Missing, duplicate or reordered Hero scene")
    for item in study["results"]:
        require(set(item) == {"scene", "pipeline", "runId", "roomGI", "deterministicSeed", *PINS, "report", "catalog",
                "diffuseGIFeatureId", "sceneGIRequest", "sceneGISamples", "sceneGI", "presentedFrameSequence",
                "screenSpaceReflections", "submission"}, "Unexpected per-scene override")


def check_launch(launch, name, run, folder, shader, exe, api):
    stem = name+"-deferred"
    timeout = launch_deadline(name,run,api)
    expect(launch, runId=run+"-"+stem, executableSha256=exe, readyTimeoutMs=timeout, exitCode=0)
    uint(launch, "processElapsedMs", minimum=1)
    require(set(launch) == {"runId", "executableSha256", "readyTimeoutMs", "processElapsedMs", "exitCode", "arguments"},
            "Unexpected launch options")
    args = ["--sample", name, "--backend", api, "--cooked-shader-root", str(shader),
            "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", "hero",
            "--smoke", "--frames", "120", "--capture-tick", "120", "--fixed-delta", "0.0166666666666667",
            "--wait-ready", "--ready-timeout-ms", timeout, "--ready-max-frames", "2400",
            "--width", "3840", "--height", "2160", "--screenshot", str(folder/(stem+".ppm")),
            "--report", str(folder/(stem+".json")), "--diagnostics", "--validation", "--showcase-profile", "cinematic",
            "--scene-gi", "lit", "--scene-gi-samples", "2", "--borderless-window"]
    require(launch["arguments"] == args, "Wrong native UHD launch")


def check_extent(text, api):
    for label in ("WindowSubsystem initialized: ", history.BACKENDS[api]+" SwapChain created: ",
                  "RenderContext: Created swap chain ", "SceneRenderer: Created depth buffer "):
        found = re.findall(re.escape(label)+r"(\d+x\d+)\b", text)
        require(found and set(found) == {"3840x2160"}, "Missing or inconsistent native extent for "+label)


def pixels(raw):
    require(raw.startswith(HEADER) and len(raw) == len(HEADER)+PIXELS*3, "Expected complete native UHD P6")
    image = np.frombuffer(raw, np.uint8, offset=len(HEADER)).reshape(-1, 3)
    require(np.any(image.max(axis=0) != image.min(axis=0)), "Uniform UHD readback")
    return image


def reduce_rgb8(image):
    # Exact area weights for 3:2 reduction, rounded once in encoded RGB8.
    # This is a display-space comparison only, never an irradiance measurement.
    require(image.shape == (PIXELS, 3) and image.dtype == np.uint8, "Wrong UHD RGB8 extent")
    src = image.reshape(HEIGHT//3, 3, WIDTH//3, 3, 3)
    result = np.empty((HEIGHT//3, 2, WIDTH//3, 2, 3), np.uint8)
    for i in range(0, HEIGHT//3, 24):
        block = src[i:i+24].astype(np.uint16)
        horizontal = 2*block[:, :, :, ::2]+block[:, :, :, 1:2]
        result[i:i+24] = (2*horizontal[:, ::2]+horizontal[:, 1:2]+4)//9
    return result.reshape(-1, 3)


def counters(d, item, name, frame, lights):
    _, selected, tables, _ = scene.SCENES[name]
    sun, point, spot = selected
    for source in (d, item):
        expect(source, sceneGIRequest="lit", sceneGISamples=SPP)
        require(not any(k.startswith("sceneGI") and k not in ("sceneGI", "sceneGIRequest", "sceneGISamples")
                        for k in source), "Unexpected sampling override")
        row = source["sceneGI"]
        require(set(row) == {*scene.LIGHTS, *scene.TABLES, *scene.WORK, "tablesReused", "litReflections",
                             "lightContentKey"}, "Unexpected SceneGI counter fields")
        expect(row, tablesReused=True, litReflections=True, shadowTruncated=0,
               **dict(zip(scene.LIGHTS, selected, strict=True)), **dict(zip(scene.TABLES, tables, strict=True)))
        uint(row, "lightContentKey", minimum=1)
        for key in scene.WORK:
            uint(row, key, bits=32)
    stats = d["sceneGI"]
    expect(item, sceneGI=stats, diffuseGIFeatureId=13, presentedFrameSequence=frame)
    expect(d, diffuseGIRequested=True, diffuseGICompleted=True, diffuseGIFrameSequence=frame,
           diffuseGIHistoryFrameSequence=frame, diffuseGIHistoryCommitted=True, diffuseGIHistorySampled=True,
           diffuseGIInvalidSamples=0, diffuseGIFailureMask=0, renderSceneObjectCount=tables[0],
           renderSceneLightCount=sum(selected), renderSceneValueLightCount=sum(selected),
           pointLightAdmittedCount=point, spotLightAdmittedCount=spot)
    expect(lights, pointLightRequestedCount=point, pointLightAdmittedCount=point, spotLightRequestedCount=spot,
           spotLightAdmittedCount=spot, pointLightOverflowCount=0, spotLightOverflowCount=0, pointLightCapacity=256,
           spotLightCapacity=128, iblRequested=True, iblInputsReady=True, iblExecutionReady=True, csmExecutionReady=bool(sun))
    require(bool(uint(lights, "primaryDirectionalLightId")) == bool(sun), "Wrong directional light")
    for key in ("lightingPlanIdentity", "sceneLightStateHash"):
        uint(lights, key, minimum=1)
    # SceneGIEvidence.ps1 accounts for both lobes and their visibility segments.
    # The fixed 2K scene.check_paths bound is intentionally left untouched.
    rays, hits, reflected, _, _ = (uint(d, k, bits=32) for k in scene.GI)
    receivers, evaluations, shadows, visible, _ = (stats[k] for k in scene.WORK)
    limit = min(64, 0xffffffff // PIXELS // SPP // 4)
    diffuse = receivers * SPP
    directions = diffuse + min(reflected, diffuse)
    minimum = (reflected + 2*limit - 1) // (2*limit)
    require(limit >= 32 and 0 < receivers <= PIXELS and 0 < hits <= rays and 0 < reflected <= 2*limit*diffuse and
            diffuse <= rays-reflected <= 2*limit*diffuse and max(reflected, rays-reflected) <= limit*diffuse+shadows and
            diffuse+minimum <= rays-shadows <= limit*directions, "Inconsistent UHD ray or reflection budget")
    require(visible <= shadows <= evaluations*limit and visible <= evaluations <= directions and
            evaluations+shadows-visible <= hits and 0 <= rays-hits-visible <= directions,
            "Inconsistent UHD light evaluation or visibility counters")
    require(visible > 0 if sum(selected) else not (evaluations or shadows or visible), "Wrong Hero light work")
    return {**stats, **{k: d[k] for k in scene.GI}, "segmentLimit": limit, "diffuseDirections": diffuse}


def presentation(exe, d, frame, name, post_passes):
    exposure = scene.check_history(exe, d, frame)
    for kind in ("postProcess", "ambientOcclusion"):
        live = d[kind+"ActualExecution"]
        expect(live, **exe[kind])
        expect(live, frameFeatureSequence=frame, lastPresentedFrameSequence=frame, mainView=True,
               sceneRuntimeId=exe["viewIdentity"]["sceneRuntimeId"], subViewIndex=0,
               cameraEntityPacked=exe["viewIdentity"]["cameraEntityPacked"])
    expect(exe["ambientOcclusion"], viewProjectionMotionObserved=False)
    post = exe["postProcess"]
    bloom = BLOOM[name]
    steps = ["ExposureAdaptation", "TAAResolve", *(BLOOM_PASSES if bloom else ()), "ToneMapping", "ColorGrading"]
    require(post_passes == steps, "Wrong Cinematic post-process sequence for "+name)
    expect(post, antiAliasingMode="taa", exposureMode="manual-ev100", exposureRequested=True,
           exposurePipelineReady=True, exposureInputsReady=True, exposureAdaptationPassCount=1,
           exposureHistogramPassCount=0, bloomExposureStateHash=exposure if bloom else 0, bloomPassCount=int(bloom),
           taaPassCount=1, toneMappingPassCount=1, colorGradingPassCount=1, fxaaPassCount=0,
           finalOutputFormat="bgra8-unorm", inputColorDomain="scene-linear-hdr",
           storedOutputColorDomain="display-encoded-ldr", hdrInputReady=True, encodedOutputReady=True)
    return exposure


def verify_report(sample, item, api, reference, commit, manifest):
    name = item["scene"]
    asset, _, _, (visible, opaque, transparent) = scene.SCENES[name]
    frame = uint(sample, "presentedFrameSequence", minimum=120)
    expect(sample, schemaId="RVX.SampleReport", validationRunId=item["runId"], sampleName=name,
           showcaseProfile="cinematic", requestedBackend=api, backend=api, width=WIDTH, height=HEIGHT, quality="high",
           renderPath="direct", requestedRenderPath="direct", actualRenderPath="direct", submittedFrameSequence=frame,
           assetId=asset, assetLoaded=True, diagnostics=True, unsupportedFeatures=[], fallbackReasons=[], **{"pass": True})
    require(sample.get("showcaseTour", False) is False, "Unexpected moving Hero")
    expect(sample["readiness"], waitRequested=True, ready=True, minimumFrames=120, maximumFrames=2400)
    view = sample["visualContractReceipt"]
    fixed = reference["fixedTime"]
    expect(view, satisfied=True, captureTick=120, captureCarryingFrameSequence=frame, cameraBookmarkId="hero",
           requestedPipeline="deferred", observedPipeline="deferred", quality="high", fixedTimeNumerator=1,
           fixedTimeDenominator=60, manifestContentSha256=manifest, deterministicSeed=fixed["deterministicSeed"])
    exe = view["renderExecutionReceipt"]
    expect(exe, backend=api, profileHash=reference["profileHash"])
    expect(exe["build"], sourceCommit=commit, preset=matrix.PRESET)
    expect(exe["frameIdentity"], frameSequence=frame, sceneRevision=uint(view, "captureSceneRevision", minimum=1),
           configurationRevision=uint(view, "captureConfigurationRevision", minimum=1),
           surfaceGeneration=uint(view, "captureSurfaceGeneration", minimum=1))
    expect(exe["viewIdentity"], role="main", subViewIndex=0, sceneRuntimeId=uint(view, "captureSceneRuntimeId", minimum=1),
           cameraEntityPacked=uint(view, "captureCameraEntityPacked", minimum=1))
    d = sample["renderDiagnostics"]
    expect(d, completedPresentedFrameSequence=frame, renderSceneFrameSequence=frame, engineRequiredSceneFrameSequence=frame,
           engineRequiredSceneRevision=view["captureSceneRevision"], activeCameraIdentity=view["captureCameraEntityPacked"],
           renderPolicyExecutedTier="Direct", renderPolicySelectedTier="Direct", renderPolicyTierFallbackReason="None",
           renderPolicyExecutionStatus="Completed", renderPolicyReportFrameSequence=frame, opaqueExecutionCompleted=True,
           opaqueExecutedDrawCountAvailable=True, opaqueExecutedDrawCount=opaque, gpuDrivenOpaqueDirectDrawCount=opaque,
           gpuDrivenEnabled=False, gpuDrivenOpaqueIndirectBatchCount=0, gpuDrivenOpaqueSubmittedSourcePacketCount=0,
           textureIBLEnabled=True, visibleObjectCount=visible, nativeValidationEnabled=True, nativeValidationAvailable=True,
           nativeValidationReadComplete=True, nativeValidationWarningCount=0, nativeValidationErrorCount=0,
           nativeValidationCorruptionCount=0, materialUsedFallback=False, presentedMaterialBindingsAvailable=True,
           presentedMaterialBindingsOverflow=False, opaqueMaterialBindingsAvailable=True, opaqueMaterialBindingCount=opaque,
           opaqueInstancingFallbackBatchCount=0, transparentMaterialBindingCount=transparent,
           **{k: 0 for k in history.NO_LOSS}, **{k: transparent for k in (*history.STAGED, *history.EXECUTED)})
    expect(exe["deferredOpaque"], available=True, status="completed")
    require(0 < uint(exe["deferredOpaque"], "executedPacketCount") <= opaque and
            exe["deferredOpaque"]["executedPacketCount"] <= uint(exe["deferredOpaque"], "plannedPacketCount"),
            "Missing Deferred work")
    expect(item["submission"], tier="Direct", directOpaqueDraws=opaque, indirectOpaqueBatches=0,
           indirectOpaquePackets=0, executedOpaqueDraws=opaque)
    bindings = d["presentedMaterialBindings"]
    require(len({uint(b, "materialSlot") for b in bindings}) == len(bindings) == reference["bindingCount"] > 0,
            "Missing or duplicate presented material")
    for binding in bindings:
        expect(binding, frameSequence=frame, presentationSequence=frame, fallbackUsed=False)
    expect(item, screenSpaceReflections=False, roomGI=False, deterministicSeed=fixed["deterministicSeed"])
    passes = scene.owners(exe, d, frame, False)
    require(("TransparentSortedAndAdditive" in passes[11]) == bool(transparent), "Wrong translucency work")
    if name == "rainfall-gorge":
        require("ObjectVelocityPass" in passes[4] and "RiverSurface" in passes[6] and
                uint(d, "vegetationVelocityDraws", minimum=1), "Incomplete live Gorge evidence")
    work = counters(d, item, name, frame, exe["lighting"])
    expect(work, lightContentKey=reference["work"]["lightContentKey"])
    require(passes[2] == reference["passes"]["2"], "Different 2K and UHD Hero post-processing work")
    exposure = presentation(exe, d, frame, name, passes[2])
    return dict(frame=frame, frameIdentity=exe["frameIdentity"], viewIdentity=exe["viewIdentity"],
                fixedTime=fixed, exposureStateContentHash=exposure, lighting=exe["lighting"], passes=passes,
                profileHash=exe["profileHash"], work=work, draws=history.draw_identity(sample), screen=False,
                bindingCount=len(bindings), historySampled=True, historyCommitted=True,
                bloomPassCount=exe["postProcess"]["bloomPassCount"],
                bloomExposureStateHash=exe["postProcess"]["bloomExposureStateHash"],
                exposureMode=exe["postProcess"]["exposureMode"], finalOutputFormat=exe["postProcess"]["finalOutputFormat"])


def frame(study, item, hero, reference, shader):
    api, run, name = study["backend"], study["runId"], item["scene"]
    expect(reference, backend=api, scene=name, mode="lit", profile="cinematic", samples=SPP, tick=120, screen=False)
    root = scene.CAPTURES/run
    stem = name+"-deferred"
    catalog = hero["catalogs"][name]
    path, image, log = (root/(stem+suffix) for suffix in (".json", ".ppm", ".log"))
    expect(item, runId=run+"-"+stem, pipeline="deferred", report=str(path),
           catalog=catalog["path"], catalogSha256=catalog["sha256"])
    sample = parse(checked_bytes(path, item["reportSha256"]))
    expect(sample, screenshotPath=str(image))
    text = checked_bytes(log, item["logSha256"]).decode("utf-8-sig", errors="replace")
    scene.check_log(text, api)
    import gallery_identity as identity
    if run in {pair_study(prefix, api) for prefix in scene.REPAIRED_GALLERIES}:
        identity.check_ordinary_log(text)
    check_extent(text, api)
    require(matrix.check_log(log) == item["logSha256"].lower(), "Log drift")
    scene.check_native(parse(checked_bytes(root/(stem+"-native.json"), item["nativeSha256"])), api)
    launch = parse(checked_bytes(root/(stem+"-launch.json"), item["launchSha256"]))
    check_launch(launch, name, run, root, shader, study["executableSha256"], api)
    expect(sample["readiness"], timeoutMs=launch["readyTimeoutMs"])
    expect(sample["runtimeComposition"], cookedShaderRoot=str(shader), cookedResourceRoot=catalog["root"],
           runtimeOnlyComposition=True, cookedShaderProvider=True, qualifiedCookedShaderProvider=True,
           cookedResourcePolicy=True, sourceShaderFallbackEnabled=False)
    matrix.asset_location(sample, catalog["path"], declared_root=catalog["root"], manifest=catalog["manifest"])
    assets = history.check_assets(sample, Path(catalog["root"]))
    catalog_ids = [x["id"] for x in parse(checked_bytes(Path(catalog["path"]), catalog["sha256"]))["assets"]]
    require(len(catalog_ids) == len(assets) and set(assets) == set(catalog_ids) and assets == reference["assets"],
            "Different or incomplete cooked asset set")
    detail = verify_report(sample, item, api, reference, hero["sourceCommit"], catalog["manifestSha256"].lower())
    paths = cost.path_messages(text, detail["frame"], detail["frame"])
    require(not paths["reportedTruncations"], "Reported SceneGI truncation in capture log")
    rgb = pixels(checked_bytes(image, item["imageSha256"]))
    base = scene.image_bytes(Path(reference["image"]), reference["imageSha256"])
    comparison = dict(reference=reference["runId"], referenceImageSha256=reference["imageSha256"],
                      rgb8At2560x1440=scene.rgb_difference(base, reduce_rgb8(rgb)),
                      workUhdMinus2K={k: detail["work"][k]-reference["work"][k] for k in (*scene.GI, *scene.WORK)})
    return dict(scene=name, backend=api, mode="lit", profile="cinematic", samples=SPP, tick=120, runId=item["runId"],
                image=str(image), report=str(path), assets=assets, shutdownVerified=True, nativeExtent=[WIDTH, HEIGHT],
                comparedWith2K=comparison, pathDiagnostics=paths, **{k: item[k] for k in PINS}, **detail)


def compare(dx, vk):
    for key in ("scene", "mode", "tick", "samples", "profile", "profileHash", "fixedTime", "assets",
                "screen", "passes", "bindingCount", "exposureMode", "finalOutputFormat"):
        require(dx[key] == vk[key], "Different UHD inputs: "+key)
    for key in (*scene.LIGHTS, *scene.TABLES, "lightContentKey", "litReflections"):
        require(dx["work"][key] == vk["work"][key], "Different light or material selection: "+key)
    require(dx["backend"] == "dx12" and vk["backend"] == "vulkan", "Wrong UHD pair order")
    rgb = scene.rgb_difference(*(pixels(checked_bytes(Path(row["image"]), row["imageSha256"])) for row in (dx, vk)))
    return dict(scene=dx["scene"], dx12=dx["runId"], vulkan=vk["runId"], rgb8=rgb,
                workVulkanMinusDx12={k: vk["work"][k]-dx["work"][k] for k in (*scene.GI, *scene.WORK)})


def coverage(frames):
    rows = {(r["scene"], r["backend"]): r for r in frames}
    require(len(rows) == len(frames) == 8 and set(rows) == {(s, a) for s in SCENES for a in scene.APIS},
            "Expected eight independent UHD presentations")
    for key in ("runId", "launchSha256", "reportSha256"):
        require(len({r[key] for r in frames}) == 8, "Repeated UHD evidence: "+key)
    for api in scene.APIS:
        require(len({rows[name, api]["imageSha256"].lower() for name in SCENES}) == 4,
                "Duplicated UHD screenshot across different scenes")
    return rows


def collect(result):
    prefix = result["prefix"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid prefix")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    host = product(prefix, ledger)
    hero, pin, refs, cameras = references(prefix, ledger, host)
    result.update(**host, heroSha256=pin, sourceCommit=hero["sourceCommit"], cameras=cameras, catalogs=hero["catalogs"])
    for api in scene.APIS:
        run = pair_study(prefix,api)
        root = scene.CAPTURES/run
        study, study_pin = registered(ledger, run, root/"study.json", command(run, api, True))
        check_study(study, run, api, hero)
        matrix.check_inventory(root, True, api)
        reference, = (r for r in hero["studies"] if r["backend"] == api and r["mode"] == "lit")
        shader = scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders"/history.BACKENDS[api]
        fixture = history.check_shaders(study, shader, reference, False)
        expect(reference, shaderFixtureSha256=fixture)
        result["studies"].append(dict(runId=run, backend=api, studySha256=study_pin, command=command(run, api, True),
                                      inventorySha256=reference["inventorySha256"], shaderFixtureSha256=fixture))
        for item in study["results"]:
            result["frames"].append(frame(study, item, hero, refs[item["scene"], api, "lit"], shader))
    rows = coverage(result["frames"])
    for name in SCENES:
        result["pairs"].append(compare(rows[name, "dx12"], rows[name, "vulkan"]))
    require(product(prefix, ledger) == host, "Installed or archived inputs changed")
    result.update(passed=True, evidenceComplete=True)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--prefix", required=True)
    cli.add_argument("--output", type=Path, required=True)
    args = cli.parse_args()
    result = dict(schema="RVX.CinematicUHD.v1", prefix=args.prefix, adapter=matrix.GPU, width=WIDTH, height=HEIGHT,
                  evidenceComplete=False, passed=False, visualApproval=False, performanceQualification=False,
                  temporalQualification=False, studies=[], frames=[], pairs=[], errors=[],
                  scope="Single presented Hero tick 120 only. Hardware lit reflections with SSR disabled. "
                        "History and exposure are receipt checks. No multi-frame convergence, noise, cost or VRAM "
                        "measurement. Native UHD RGB8 compares backends. 2K comparisons use 3:2 area reduction "
                        "in encoded RGB8 with one rounding step. Pixel differences have no approval threshold.")
    with args.output.open("x", encoding="utf8") as stream:
        try:
            collect(result)
        except (ValueError, TypeError, KeyError, OSError, IndexError, AttributeError, OverflowError) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")
    print(result["errors"] or f"Verified {len(result['frames'])} UHD presentations and {len(result['pairs'])} pairs")
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

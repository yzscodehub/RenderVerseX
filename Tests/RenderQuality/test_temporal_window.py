"""Temporal capture validation uses only synthetic artifacts in a temporary directory."""
from contextlib import ExitStack
from copy import deepcopy
import hashlib
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

SOURCE = Path(__file__).resolve().parents[2] / "Samples/RenderVerseSamples/Tools/analyze_temporal_window.py"
SPEC = importlib.util.spec_from_file_location("temporal", SOURCE)
temporal = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(temporal)


def feature(owner, names):
    return dict(featureId=owner, featureSchemaVersion=1, requirement="required",
                phase="reflection" if owner == 9 else "lighting", selected=True, fallbackUsed=False,
                diagnostic="", selectedFallbackFeatureId=0, fallbackForFeatureId=0,
                readiness=dict(compiled=True, hardwareSupported=True, implementationSupported=True, pipelineReady=True,
                               inputsReady=True, executed=True, diagnostic=""),
                graphPassCount=len(names), executedGraphPassCount=len(names),
                graphPassNames=list(names), contractCompletedWithoutGraphWork=not names)


class WindowTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        # Keep the same integer tile geometry while avoiding large fixture files.
        size = patch.object(temporal, "SIZE", (96, 64))
        size.start()
        self.addCleanup(size.stop)
        self.make_window()

    def make_window(self, scene="bistro-showcase", profile="realtime", view="street"):
        self.stem = scene + "-deferred"
        run = self.root.name + "-" + self.stem
        self.result = dict(scene=scene, pipeline="deferred", runId=run,
                           deterministicSeed=17, report=self.stem + ".json",
                           catalog="catalog.json", catalogSha256="B" * 64)
        self.study = dict(schema="RVX.RealSceneStudy", schemaVersion=1, runId=self.root.name,
                          probe="none", captureWindow=3, captureTick=24, backend="dx12",
                          width=96, height=64, showcaseProfile=profile, view=view,
                          sourceCommit="d" * 40, preset="test", executableSha256="A" * 64,
                          results=[self.result])
        self.launch = dict(runId=run, executableSha256="a" * 64, exitCode=0,
                           arguments=["--sample", scene, "--backend", "dx12",
                                      "--view", view, "--pipeline", "deferred",
                                      "--render-path", "direct", "--quality", "high",
                                      "--width", "96", "--height", "64", "--frames", "24",
                                      "--capture-tick", "24", "--capture-window", "3",
                                      "--screenshot", self.stem + ".ppm", "--report", self.stem + ".json",
                                      "--showcase-profile", profile])
        self.native = dict(schema="RVX.DX12DebugQueue", schemaVersion=1, debugLayerEnabled=True,
                           criticalMessagesVisible=True, passed=True, available=True, readComplete=True,
                           warningCount=0, errorCount=0, corruptionCount=0)
        self.post = dict(taaExecuted=True, historyCandidateProduced=True, historyCommitted=True,
                         historyAbandoned=False, historySampled=True, historyAvailableBefore=True,
                         historyResetReasons=0, fallbackUsed=False,
                         currentJitterPixels=[.25, 0.0], previousJitterPixels=[0.0, 0.0])
        self.execution = dict(schemaVersion=13, available=True, graphComposed=True, executionSucceeded=True,
                              succeeded=True, presented=True, backend="dx12", quality="high",
                              requestedRecipe="deferred", resolvedRecipe="deferred",
                              build=dict(sourceCommit="d" * 40, preset="test"),
                              frameIdentity=dict(frameSequence=44, sceneRevision=3,
                                                 surfaceGeneration=1, configurationRevision=2),
                              viewIdentity=dict(sceneRuntimeId=1, cameraEntityPacked=1,
                                                role="main", subViewIndex=0),
                              ambientOcclusion=dict(executed=True, lightingConsumerExecuted=True,
                                                    fallbackUsed=False),
                              lighting=dict(iblExecutionReady=True), postProcess=self.post,
                              features=[dict(fallbackUsed=False)])
        self.receipt = dict(satisfied=True, cameraBookmarkId=view, requestedPipeline="deferred",
                            observedPipeline="deferred", quality="high", captureTick=24,
                            deterministicSeed=17, captureCarryingFrameSequence=44,
                            captureCameraEntityPacked=1, captureSceneRuntimeId=1, captureSceneRevision=3,
                            captureConfigurationRevision=2, captureSurfaceGeneration=1,
                            renderExecutionReceipt=self.execution)
        self.diag = dict(temporalEpoch=4, activeCameraIdentity=1, visibleObjectCount=4,
                         transparentExecutedDrawCount=1, directionalShadowDrawCount=6,
                         localShadowCasterDrawCount=2, transparentOrderHash=23,
                         opaqueExecutedDrawCountAvailable=True, opaqueExecutedDrawCount=3,
                         completedPresentedFrameSequence=44, renderSceneFrameSequence=44,
                         engineRequiredSceneFrameSequence=44, renderSceneRequiredRevision=3,
                         engineRequiredSceneRevision=3, nativeValidationAvailable=True,
                         nativeValidationEnabled=True, nativeValidationReadComplete=True,
                         nativeValidationWarningCount=0, nativeValidationErrorCount=0,
                         nativeValidationCorruptionCount=0)
        self.report = dict(schemaId="RVX.SampleReport", sampleName=scene, validationRunId=run,
                           width=96, height=64, submittedFrameSequence=44, presentedFrameSequence=44,
                           requestedBackend="dx12", backend="dx12", requestedRenderPath="direct",
                           actualRenderPath="direct", quality="high", showcaseProfile=profile,
                           fallbackReasons=[], visualContractReceipt=self.receipt,
                           renderDiagnostics=self.diag, screenshotPath=self.stem + ".ppm",
                           catalogPath="catalog.json")
        self.report["pass"] = True
        self.frames = []
        for i in range(3):
            name = self.stem + (f"-frame-{22+i}" if i < 2 else "") + ".ppm"
            pixels = np.zeros((64, 96, 3), np.uint8)
            if i == 1:
                pixels[:32, :32] = 100
            content = temporal.ppm_header() + pixels.tobytes()
            (self.root / name).write_bytes(content)
            self.frames.append(dict(tick=22+i, requestId=i+1, frameSequence=42+i, temporalEpoch=4,
                                    sceneRuntimeId=1, cameraIdentity=1, sourceSceneRevision=3,
                                    configurationRevision=2, surfaceGeneration=1, image=name,
                                    imageSha256=hashlib.sha256(content).hexdigest(),
                                    visibleObjects=4, opaqueDraws=3, transparentDraws=1, shadowDraws=6,
                                    localShadowDraws=2, jitterX=(i-1)/4, jitterY=0.0,
                                    taaExecuted=True, aoExecuted=True, aoConsumed=True,
                                    iblExecuted=True, fallbackUsed=False, historySampled=True,
                                    historyCommitted=True, historyResetReasons=0,
                                    stationaryRasterCoverage=True, executedObjectIdHash=None,
                                    transparentOrderHash=23, drawPlanHash=100+i))
        self.window = dict(schema="RVX.TemporalCaptureWindow", schemaVersion=1,
                           width=96, height=64, frames=self.frames)
        self.result["imageSha256"] = self.frames[-1]["imageSha256"].upper()
        self.seal()

    def seal(self):
        launch_hash = "launchSha256" if "sceneGI" in self.study else None
        for suffix, field, obj in (("-native", "nativeSha256", self.native),
                                   ("-window", "windowSha256", self.window),
                                   ("", "reportSha256", self.report), ("-launch", launch_hash, self.launch)):
            payload = json.dumps(obj).encode()
            (self.root / (self.stem + suffix + ".json")).write_bytes(payload)
            if field:
                self.result[field] = hashlib.sha256(payload).hexdigest().upper()
        (self.root / "study.json").write_text(json.dumps(self.study), encoding="utf-8")

    def reject(self, obj, key, value):
        with self.subTest(key=key, value=value), patch.dict(obj, {key: value}):
            self.seal()
            with self.assertRaises(ValueError):
                temporal.read_window(self.root)

    def test_known_tile_delta_and_symmetric_pairs(self):
        result = temporal.analyze(self.root)
        self.assertEqual(result["ticks"], [22, 23, 24])
        self.assertEqual(result["historyFrames"], 3)
        self.assertEqual(result["stationaryCoverageFrames"], 3)
        self.assertFalse(result["identities"]["executedObjectIdHash"]["available"])
        metrics = result["metrics"]
        self.assertAlmostEqual(metrics["meanAbsY8"], 100 / 6)
        self.assertEqual(metrics["pairs"][0], metrics["pairs"][1])
        self.assertEqual(metrics["pairs"][0]["p99AbsY8"], 100)
        for key in ("anyStepAbove16", "anyStepAbove64", "largestTileAbove64"):
            self.assertEqual(metrics[key], 1024)
        self.assertEqual(metrics["hotspots"], [dict(x=0, y=0, size=32, maxPair=0, peakMeanY8=100,
                                                    meanY8=[0, 100, 0], above64=1024)])

    def make_history_window(self, scene="authored-living-room", profile="cinematic", view="hero"):
        self.make_window(scene, profile, view)
        self.study.update(roomGI=True, roomGIView="history", roomGISeed=2603, roomExposureEV100=1,
                          roomSettingsOverride=True, renderPath="direct")
        self.receipt["deterministicSeed"] = 2603
        self.result.update(roomGI=True, deterministicSeed=2603, submission=dict(
            tier="Direct", directOpaqueDraws=3, indirectOpaqueBatches=0,
            indirectOpaquePackets=0, executedOpaqueDraws=3))
        self.diag.update(renderPolicySelectedTier="Direct", renderPolicyTierFallbackReason="None",
                         renderPolicyExecutedTier="Direct", gpuDrivenOpaqueDirectDrawCount=3,
                         gpuDrivenOpaqueIndirectBatchCount=0, gpuDrivenOpaqueSubmittedSourcePacketCount=0)
        self.study["cookedShaderRoot"] = "C:/Shaders/DX12"
        self.diag["instancingRequestedMode"] = "Auto"
        self.execution["postProcess"].update(exposureMode="manual-ev100",
                                             exposureRequested=True, exposureExecuted=True)
        self.launch["readyTimeoutMs"] = 120000
        self.launch["arguments"] += ["--room-gi", "--room-gi-view", "history",
                                     "--smoke", "--wait-ready", "--diagnostics", "--validation",
                                     "--cooked-shader-root", self.study["cookedShaderRoot"],
                                     "--ready-max-frames", "2400",
                                     "--ready-timeout-ms", 120000,
                                     "--fixed-delta", "0.0166666666666667",
                                     "--room-gi-seed", "2603", "--room-exposure-ev100", "1"]
        passes = ["DiffuseGICounterClear", "RayTracedDiffuseGI", "DiffuseGISpatial1",
                  "DiffuseGISpatial2", "DiffuseGITemporalResolve", "DiffuseGIReplacement",
                  "DiffuseGIDiagnosticReadback"]
        for row in self.frames:
            row["submission"] = dict(selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                                     directOpaqueDraws=3, indirectOpaqueBatches=0, indirectSourcePackets=0)
            row["diffuseGI"] = dict(view="history", requested=True, completed=True,
                frameSequence=row["frameSequence"], historyFrameSequence=row["frameSequence"],
                historySampled=True, historyCommitted=True, rays=100, hits=70, invalidSamples=0,
                failureMask=0, reflectedRays=0, executedPasses=passes.copy())
        self.diag.update(diffuseGIRequested=True, diffuseGICompleted=True, diffuseGIFrameSequence=44,
                         diffuseGIHistoryFrameSequence=44, diffuseGIHistorySampled=True,
                         diffuseGIHistoryCommitted=True, diffuseGIRays=100, diffuseGIHits=70,
                         diffuseGIInvalidSamples=0, litReflectionRays=0)
        self.report["resourceDiagnostics"] = [
            "Opaque GI diagnostic display 3; common presentation/tone mapping retained; "
            "SSR disabled; not a beauty qualification"]
        self.execution["features"] = [feature(9, passes)]
        self.seal()

    def make_scene_window(self, mode="diffuse", **window):
        self.make_history_window(**window)
        self.study.pop("roomSettingsOverride")
        self.study.update(roomGI=False, roomGIView="beauty", roomGISeed=None, roomExposureEV100=None,
                          sceneGI=mode, sceneGISamples=8, shortDiagnostic=False)
        args = self.launch["arguments"]
        self.launch["arguments"] = (args[:args.index("--room-gi")] +
                                    args[args.index("--smoke"):args.index("--room-gi-seed")] +
                                    ["--scene-gi", mode, "--scene-gi-samples", "8"])
        log = b"[RHI] Selected GPU: offline\n"
        (self.root / (self.stem + ".log")).write_bytes(log)
        self.result.update(roomGI=False, presentedFrameSequence=44, diffuseGIFeatureId=13,
                           logSha256=hashlib.sha256(log).hexdigest(), screenSpaceReflections=mode == "diffuse")
        self.report.update(schemaVersion=37, readiness=dict(waitRequested=True, ready=True, maximumFrames=2400,
                                                           timeoutMs=self.launch["readyTimeoutMs"]),
                           runtimeComposition=dict(runtimeOnlyComposition=True, cookedShaderProvider=True,
                               qualifiedCookedShaderProvider=True, sourceShaderFallbackEnabled=False,
                               cookedResourcePolicy=True, cookedShaderRoot=self.study["cookedShaderRoot"],
                               shaderProgramProvider="CookedShaderArtifactV2", diagnostic=""))
        self.report.pop("resourceDiagnostics")
        self.execution["lighting"].update(primaryDirectionalLightId=5, pointLightAdmittedCount=1,
            pointLightRequestedCount=1, pointLightOverflowCount=0, spotLightAdmittedCount=0,
            spotLightRequestedCount=0, spotLightOverflowCount=0)
        exposure = dict(exposureRequested=True, exposurePipelineReady=True, exposureInputsReady=True,
                        exposureExecuted=True, exposureStateContentHash=33, taaExposureStateHash=33,
                        toneMapExposureStateHash=33)
        self.post.update(exposure)
        reflected = 30 if mode == "lit" else 0
        self.diag.update(pointLightAdmittedCount=1, spotLightAdmittedCount=0, diffuseGIFailureMask=0,
                         diffuseGIRays=8000 + reflected, diffuseGIHits=100, litReflectionRays=reflected,
                         postProcessActualExecution=dict(available=True, mainView=True, presentedFrameAligned=True,
                             frameFeatureSequence=44, receiptFrameSequence=44, lastPresentedFrameSequence=44, **exposure))
        for row in self.frames:
            row["diffuseGI"] = dict(featureId=13, requested=True, completed=True, historyCommitted=True,
                historySampled=True, frameSequence=row["frameSequence"], historyFrameSequence=row["frameSequence"],
                rays=8000 + reflected, hits=100, invalidSamples=0, failureMask=0, reflectedRays=reflected,
                exposureStateContentHash=33)
        for item in (self.result, self.diag, *self.frames):
            item.update(sceneGIRequest=mode, sceneGISamples=8, sceneGI=dict(
                lightContentKey=99, directionalCount=1, pointCount=1, spotCount=0,
                receivers=1000, lightEvaluations=100, shadowRays=0, shadowVisible=0, shadowTruncated=0,
                materials=2, textures=1, indexBuffers=2, normalBuffers=2, tangentBuffers=0, uvBuffers=2,
                tablesReused=True, litReflections=mode == "lit"))
        self.scene_passes(7 if mode == "diffuse" else 0)
        self.seal()

    def scene_passes(self, mips):
        ssr = []
        if mips:
            ssr = ["SSRHiZBase"] + ["SSRHiZReduce"] * (mips - 1) + ["SSRHiZTrace", "SSRProbeIBLResolve"]
            self.diag["presentedSSRTrace"] = dict(presented=True, graphExecutionFinalized=True, executed=True,
                hiZBuilt=True, traceScheduled=True, frameSequence=44, hiZMipCount=mips,
                hiZPassCount=mips, tracePassCount=1, resolvePassCount=1)
        self.execution["features"] = [feature(13, temporal.GI_PASSES), feature(9, ssr)]

    def test_scene_gi_cannot_downgrade_to_a_pre_tier_direct_window(self):
        self.make_scene_window()
        self.assertEqual(temporal.read_window(self.root)[1], self.frames)
        self.reject(self.frames[1], "submission", None)
        self.reject(self.result, "submission", None)
        del self.study["renderPath"]
        for row in self.frames:
            del row["submission"]
        del self.result["submission"]
        self.seal()
        with self.assertRaisesRegex(ValueError, "SceneGI submission"):
            temporal.read_window(self.root)
        with self.assertRaisesRegex(ValueError, "SceneGI submission"):
            temporal.validate_submission(self.study, self.report, self.frames)

    def test_scene_gi_requires_ready_cooked_execution_and_matching_shader_root(self):
        self.make_scene_window()
        temporal.read_window(self.root)
        self.reject(self.report, "schemaVersion", 35)
        for name, value in (("ready", False), ("ready", 1), ("waitRequested", False),
                            ("timeoutMs", 1), ("maximumFrames", 1200)):
            self.reject(self.report["readiness"], name, value)
        runtime = self.report["runtimeComposition"]
        for name in ("runtimeOnlyComposition", "cookedShaderProvider", "qualifiedCookedShaderProvider",
                     "cookedResourcePolicy", "sourceShaderFallbackEnabled"):
            self.reject(runtime, name, not runtime[name])
        self.reject(runtime, "shaderProgramProvider", "SourceShaderCompiler")
        self.reject(runtime, "cookedShaderRoot", "C:/OtherRoot/DX12")
        self.reject(runtime, "diagnostic", "unqualified fallback")
        args = self.launch["arguments"].copy()
        args[args.index("--cooked-shader-root") + 1] = "C:/OtherRoot/DX12"
        self.reject(self.launch, "arguments", args)

    def test_scene_gi_requires_exposure_execution_even_with_matching_hashes(self):
        self.make_scene_window("lit")
        self.assertEqual(temporal.analyze(self.root)["sceneGI"], "lit")
        observed = self.diag["postProcessActualExecution"]
        for section in (self.post, observed):
            self.reject(section, "exposureExecuted", False)
            self.reject(section, "exposureExecuted", 1)
            self.reject(section, "exposureInputsReady", False)
            self.reject(section, "taaExposureStateHash", 34)
        self.reject(observed, "receiptFrameSequence", 43)

    def test_scene_gi_hiz_count_comes_from_full_input_extent(self):
        self.make_scene_window()
        temporal.read_window(self.root)
        # Forge the trace, graph names and both pass counts together.
        self.scene_passes(6)
        self.seal()
        with self.assertRaisesRegex(ValueError, "Hi-Z passes"):
            temporal.read_window(self.root)
        with patch.object(temporal, "SIZE", (2560, 1440)):
            self.scene_passes(12)
            temporal.validate_scene_history(self.study, self.result, self.report, self.frames)
            self.scene_passes(11)
            with self.assertRaisesRegex(ValueError, "Hi-Z passes"):
                temporal.validate_scene_history(self.study, self.result, self.report, self.frames)

    def test_scene_gi_rejects_impossible_work_at_intermediate_ticks(self):
        self.make_scene_window("lit")
        temporal.read_window(self.root)
        gi = self.frames[1]["diffuseGI"]
        self.reject(gi, "rays", 8029)  # 30 reflected rays leave only 7999 diffuse rays.
        self.reject(gi, "hits", 99)
        self.reject(self.frames[1]["sceneGI"], "lightEvaluations", 101)
        self.make_scene_window()
        self.frames[1]["diffuseGI"].update(rays=1, hits=0)
        self.frames[1]["sceneGI"]["lightEvaluations"] = 1
        self.seal()
        with self.assertRaisesRegex(ValueError, "diffuse rays"):
            temporal.read_window(self.root)
        self.frames[1]["diffuseGI"]["rays"] = 8000
        self.seal()
        with self.assertRaisesRegex(ValueError, "light evaluations"):
            temporal.read_window(self.root)

    def test_scene_gi_physical_light_capacity_limits(self):
        self.make_scene_window()
        stats, gi = self.frames[0]["sceneGI"], self.frames[0]["diffuseGI"]
        stats.update(pointCount=256, spotCount=128)
        temporal.validate_scene_counters(stats, gi, 42, "diffuse", 8)
        for name in ("pointCount", "spotCount"):
            with self.subTest(name=name), patch.dict(stats, {name: stats[name] + 1}):
                with self.assertRaisesRegex(ValueError, name):
                    temporal.validate_scene_counters(stats, gi, 42, "diffuse", 8)

    def test_scene_gi_path_budgets_and_static_light_identity(self):
        self.make_scene_window()
        stats, gi = self.frames[1]["sceneGI"], self.frames[1]["diffuseGI"]
        self.reject(stats, "lightContentKey", 123)
        self.reject(stats, "spotCount", 9)
        self.reject(stats, "shadowRays", 1)  # All rays are already diffuse.
        self.reject(gi, "rays", 8101)  # More misses than available directions.
        self.reject(gi, "rays", 8000 * 64 + 1)
        gi.update(rays=8003, hits=102)
        stats.update(shadowRays=3, shadowVisible=1)
        self.seal()
        temporal.read_window(self.root)
        self.reject(gi, "hits", 101)
        self.reject(gi, "hits", 8003)
        self.reject(stats, "shadowVisible", 0)
        stats.update(lightEvaluations=1, shadowVisible=2)
        self.seal()
        with self.assertRaises(ValueError):
            temporal.read_window(self.root)
        stats.update(shadowRays=65, shadowVisible=0)
        gi.update(rays=8065, hits=66)
        self.seal()
        with self.assertRaises(ValueError):
            temporal.read_window(self.root)
        stats.update(lightEvaluations=0, shadowRays=0, directionalCount=0, pointCount=0)
        gi.update(rays=8000, hits=0)
        temporal.validate_scene_counters(stats, gi, 43, "diffuse", 8)
        self.make_scene_window("lit")
        stats, gi = self.frames[1]["sceneGI"], self.frames[1]["diffuseGI"]
        gi.update(rays=8032, hits=8031)
        self.reject(stats, "lightEvaluations", 8031)
        gi.update(rays=8030, hits=8030)
        self.reject(stats, "shadowRays", 30)  # At least one reflection transport segment.

    def make_walkthrough(self, end, count, scene="roadside-station"):
        self.make_scene_window(scene=scene, profile="realtime", view="walkthrough")
        self.study.update(captureTick=end, captureWindow=count, sceneGISamples=1)
        frame = end + 40
        self.receipt.update(captureTick=end, captureCarryingFrameSequence=frame)
        self.execution["frameIdentity"]["frameSequence"] = frame
        self.report.update(submittedFrameSequence=frame, presentedFrameSequence=frame)
        self.result.update(presentedFrameSequence=frame, sceneGISamples=1)
        self.diag.update(completedPresentedFrameSequence=frame, renderSceneFrameSequence=frame,
                         engineRequiredSceneFrameSequence=frame, diffuseGIFrameSequence=frame,
                         diffuseGIHistoryFrameSequence=frame, sceneGISamples=1, diffuseGIRays=1000)
        self.diag["postProcessActualExecution"].update(frameFeatureSequence=frame, receiptFrameSequence=frame,
                                                       lastPresentedFrameSequence=frame)
        self.diag["presentedSSRTrace"]["frameSequence"] = frame
        if scene == "rainfall-gorge":
            self.scene_passes(0)
            self.diag.pop("presentedSSRTrace")
            self.result["screenSpaceReflections"] = False
        args = self.launch["arguments"]
        for option, value in (("--capture-tick", end), ("--frames", end), ("--capture-window", count),
                              ("--scene-gi-samples", 1)):
            args[args.index(option) + 1] = str(value)
        template = self.frames[-1]
        self.frames.clear()
        for i, tick in enumerate(range(end - count + 1, end + 1)):
            row = deepcopy(template)
            on = 390 <= tick < 540
            name = self.stem + (f"-frame-{tick}" if tick != end else "") + ".ppm"
            (self.root / name).write_bytes((self.root / template["image"]).read_bytes())
            row.update(tick=tick, requestId=i+1, frameSequence=tick+40, image=name,
                       jitterX=.25 if tick == end else 0., sceneGISamples=1, localShadowDraws=2 if on else 0)
            row["sceneGI"].update(lightContentKey=11 if on else 7, spotCount=9 if on else 4)
            row["diffuseGI"].update(frameSequence=tick+40, historyFrameSequence=tick+40,
                                    historySampled=tick not in (390, 540), rays=1000)
            self.frames.append(row)
        selected = self.frames[-1]["sceneGI"]
        self.diag.update(localShadowCasterDrawCount=self.frames[-1]["localShadowDraws"],
                         spotLightAdmittedCount=selected["spotCount"], sceneGI=selected.copy())
        self.result["sceneGI"] = selected.copy()
        self.execution["lighting"].update(spotLightRequestedCount=selected["spotCount"],
                                           spotLightAdmittedCount=selected["spotCount"])
        self.seal()

    def test_northline_event_reader_is_separate_from_static_and_checkpoint_readers(self):
        parent = self.root
        for end in (401, 551):
            self.root = parent / f"scene-north-event-{end}-dx12"
            self.root.mkdir()
            self.make_walkthrough(end, 16)
            _, rows = temporal.read_northline_event(self.root)
            self.assertEqual(len(rows), 16)
            for reader in (temporal.read_window, temporal.read_northline_checkpoint):
                with self.assertRaises(ValueError):
                    reader(self.root)
            for obj, key, value in ((self.frames[4]["diffuseGI"], "historySampled", True),
                                    (self.frames[5]["diffuseGI"], "historySampled", False),
                                    (self.frames[4]["diffuseGI"], "historyFrameSequence", 1),
                                    (self.frames[4], "historySampled", False),
                                    (self.frames[3], "frameSequence", 9),
                                    (self.frames[6]["sceneGI"], "lightContentKey", 13),
                                    (self.frames[9]["sceneGI"], "shadowTruncated", 1),
                                    (self.study, "sceneGISamples", 2),
                                    (self.study, "view", "hero")):
                with self.subTest(end=end, field=key), patch.dict(obj, {key: value}):
                    self.seal()
                    with self.assertRaises(ValueError):
                        temporal.read_northline_event(self.root)
        self.root = parent
        for end in (360, 480):
            self.make_walkthrough(end, 8)
            temporal.read_northline_checkpoint(self.root)
            with self.assertRaises(ValueError):
                temporal.read_northline_event(self.root)
            self.frames[3]["sceneGI"]["lightContentKey"] = 13
            self.seal()
            with self.assertRaises(ValueError):
                temporal.read_northline_checkpoint(self.root)

    def test_gorge_events_preserve_static_lights_without_requiring_history_or_cache_reuse(self):
        self.root = self.root / "scene-gorge-event-360-dx12"
        self.root.mkdir()
        self.make_walkthrough(360, 8, "rainfall-gorge")
        for i, row in enumerate(self.frames):
            row["sourceSceneRevision"] = 2 if i < 3 else 3
            row["sceneGI"]["tablesReused"] = i != 3
            row["diffuseGI"]["historySampled"] = i != 3
        self.seal()
        temporal.read_gorge_event(self.root)
        for reader in (temporal.read_window, temporal.read_northline_checkpoint, temporal.read_northline_event):
            with self.assertRaises(ValueError):
                reader(self.root)
        for obj, key, value in ((self.frames[3]["sceneGI"], "lightContentKey", 8),
                                (self.study, "sceneGISamples", 2), (self.study, "renderBudgetMiB", 300),
                                (self.frames[4]["diffuseGI"], "historyFrameSequence", 1)):
            with self.subTest(field=key), patch.dict(obj, {key: value}):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_event(self.root)

    def make_sampling(self, arm, mask, options):
        self.root = self.root / f"sample05-window-{arm}-dx12-r1"
        self.root.mkdir()
        self.make_walkthrough(900, 3, "rainfall-gorge")
        self.apply_sampling(mask, options)

    def apply_sampling(self, mask, options):
        self.study["sceneGISamplingFlags"] = mask
        self.launch["sceneGISamplingFlags"] = mask
        self.launch["arguments"] += options.split()
        if mask & 64:
            names = list(temporal.GI_PASSES)
            names.insert(1, "DiffuseGIProbePlan8")
            names.insert(3, "DiffuseGIProbeGather8")
            self.execution["features"][0] = feature(13, names)
        if mask & 2:
            names = list(temporal.GI_PASSES)
            names.insert(1, "DiffuseGIProbeSelection")
            self.execution["features"][0] = feature(13, names)
            self.diag["diffuseGIRays"] = 640
            for row in self.frames:
                row["diffuseGI"]["rays"] = 640
        for value in (self.diag, self.result, *self.frames):
            value["sceneGISamplingFlags"] = mask
            value["sceneGI"]["sampling"] = dict(version=1,flags=mask,samples=1,segmentLimit=64,
                tracedReceivers=600 if mask & 2 else 1000, sharedReceivers=400 if mask & 2 else 0,
                maskCandidates=123, fastMaskCandidates=100 if mask & 1 else 0, ignoredMaskCandidates=75)
            data = value["sceneGI"]["sampling"]
            if not mask & 4:
                data.update(maskCandidates=0, fastMaskCandidates=0, ignoredMaskCandidates=0)
            if mask & 64:
                # 20 probes and 20 fallback receivers launch 100 directions.
                data.update(version=2, tracedReceivers=40, sharedReceivers=960,
                            gather=dict(width=96, height=64, dispatchWidth=48, dispatchHeight=8,
                                        activeProbes=20, probeDirections=80, fallbackReceivers=20, plannedFallback=20,
                                        gatheredReceivers=980, resolvedFallback=20, probeRays=80, fallbackRays=20,
                                        plannedProbes=20, plannedReceivers=1000, invalidPlans=0))
                if "diffuseGI" in value:
                    value["diffuseGI"].update(rays=100, hits=100, transmissionSegments=0)
                elif value is self.diag:
                    value.update(diffuseGIRays=100, diffuseGIHits=100, diffuseGITransmissionSegments=0)
            if mask & 16:
                traced = data["tracedReceivers"]
                verify = bool(mask & 32)
                reused = 0 if verify else 80
                data.update(maskCandidates=0, fastMaskCandidates=0, ignoredMaskCandidates=0,
                            screen=dict(attempted=traced, proposed=80, reused=reused, hardwareFirst=traced-reused,
                                        matched=70 if verify else 0, differentMaterial=1 if verify else 0,
                                        differentPosition=2 if verify else 0, differentNormal=3 if verify else 0,
                                        differentTransport=4 if verify else 0, eligibleSlots=2, sceneBlocked=0))
                if "diffuseGI" in value:
                    value["diffuseGI"].update(rays=traced-reused, hits=100-reused, transmissionSegments=0)
                elif value is self.diag:
                    value.update(diffuseGIRays=traced-reused, diffuseGIHits=100-reused,
                                 diffuseGITransmissionSegments=0)
        self.seal()

    def add_adaptive(self, mode, *, full=False):
        mask = 576 if full else 577
        options = ("" if full else "--scene-gi-mask alpha ") + "--scene-gi-gather --scene-gi-adaptive " + mode
        self.apply_sampling(mask, options)
        for owner in (self.study, self.launch, self.diag, self.result, *self.frames):
            owner["sceneGIAdaptiveMode"] = mode
        for row in self.frames:
            gi = row["diffuseGI"]
            data = row["sceneGI"]["sampling"]
            warm = gi["historySampled"]
            shared = 4 if mode == "reuse" and warm else 0
            physical = 40 - 2 * shared
            data.update(version=5, tracedReceivers=20+physical, sharedReceivers=940+2*shared,
                        adaptive=dict(mode=mode, sourceFrame=row["frameSequence"]-1 if warm else 0,
                                      fullQuads=10, surfaceRejected=1, materialRejected=1, motionRejected=1,
                                      historyRejected=1 if warm else 7, plannedQuads=6 if warm else 0,
                                      plannedMasked=3 if warm else 0, testedQuads=6 if warm else 0,
                                      contactRejected=int(warm), varianceRejected=int(warm),
                                      safeQuads=4 if warm else 0, safeMasked=2 if warm else 0,
                                      sharedQuads=shared, physicalFallback=physical, failures=0))
            data["gather"].update(fallbackReceivers=40, plannedFallback=40, resolvedFallback=40,
                                  gatheredReceivers=960, fallbackRays=physical)
            gi["rays"] = 80 + physical
        last = self.frames[-1]
        self.diag.update(diffuseGIRays=last["diffuseGI"]["rays"],
                         diffuseGIHistorySampled=last["diffuseGI"]["historySampled"])
        for owner in (self.result, self.diag):
            owner["sceneGI"] = deepcopy(last["sceneGI"])
        self.seal()

    def make_adaptive(self, mode, *, full=False):
        arm = "adaptive-" + mode + ("-full" if full else "")
        self.root = self.root / f"adaptive56-window-{arm}-dx12"
        self.root.mkdir()
        self.make_walkthrough(900, 3, "rainfall-gorge")
        self.add_adaptive(mode, full=full)
        return arm

    def test_adaptive_windows_bind_full_flags_mode_and_final_counters(self):
        parent = self.root
        for full in (True, False):
            for mode in ("observe", "reuse"):
                self.root = parent
                arm = self.make_adaptive(mode, full=full)
                study, rows = temporal.read_gorge_sampling(self.root, arm)
                self.assertEqual(study["sceneGISamplingFlags"], 576 if full else 577)
                self.assertEqual(rows[-1]["diffuseGI"]["rays"], 112 if mode == "reuse" else 120)
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, "gather-alpha")
        for owner in (self.study, self.launch, self.diag, self.result, *self.frames):
            for changes in (dict(sceneGIAdaptiveMode="observe"), dict(sceneGISamplingFlags=65),
                            dict(sceneGISurfaceMode="reuse"), dict(sceneGIRadianceMode=None)):
                with patch.dict(owner, changes):
                    self.seal()
                    with self.assertRaises(ValueError):
                        temporal.read_gorge_sampling(self.root, arm)
            with patch.dict(owner):
                del owner["sceneGIAdaptiveMode"]
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, arm)
        for owner in (self.result, self.diag):
            with patch.dict(owner["sceneGI"]["sampling"]["adaptive"], surfaceRejected=0, motionRejected=2):
                self.seal()
                with self.assertRaisesRegex(ValueError, "counters disagree"):
                    temporal.read_gorge_sampling(self.root, arm)
        args = self.launch["arguments"]
        for bad in (args[:-2], args[:-1]+["observe"], args+["--scene-gi-adaptive", "reuse"],
                    args+["--scene-gi-mask-audit"], args+["--scene-gi-probes"], args+["--scene-gi-screen", "trace"],
                    args+["--scene-gi-radiance", "reuse"], args+["--scene-gi-surface", "reuse"],
                    args[:-3]+["--scene-gi-adaptive", "reuse", "--scene-gi-gather"]):
            with self.subTest(args=bad), patch.dict(self.launch, arguments=bad):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, arm)

    def test_static_hero_adaptive_capture_and_legacy_isolation(self):
        for scene in ("rainfall-gorge", "roadside-station", "authored-living-room", "bistro-showcase"):
            self.make_walkthrough(120, 3, scene)
            self.study["view"] = self.receipt["cameraBookmarkId"] = "hero"
            args = self.launch["arguments"]
            args[args.index("--view")+1] = "hero"
            self.add_adaptive("observe")
            metrics = temporal.analyze(self.root, sampling_arm="adaptive-observe")
            self.assertEqual(metrics["sceneGIAdaptiveMode"], "observe")
            self.assertEqual(metrics["ticks"], [118, 119, 120])
            self.assertNotIn("sceneGIRadianceMode", metrics)
            for options in ({}, dict(gather_arm="gather-alpha"), dict(sampling_arm="adaptive-reuse"),
                            dict(sampling_arm="adaptive-observe-full")):
                with self.assertRaises(ValueError):
                    temporal.read_window(self.root, **options)
        self.make_sampling("gather-alpha", 65, "--scene-gi-mask alpha --scene-gi-gather")
        for owner, changes in ((self.study, dict(sceneGIAdaptiveMode=None)),
                               (self.frames[1]["sceneGI"]["sampling"], dict(adaptive={})),
                               (self.launch, dict(sceneGIAdaptiveMode="observe"))):
            with patch.dict(owner, changes):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, "gather-alpha")

    def test_adaptive_event_requires_cold_light_and_mesh_transitions(self):
        parent = self.root
        for site, scene, end, count, event in (("north", "roadside-station", 401, 16, 390),
                                              ("north", "roadside-station", 551, 16, 540),
                                              ("gorge", "rainfall-gorge", 360, 8, 360)):
            self.root = parent / f"adaptive56-{site}-event-{end}-dx12"
            self.root.mkdir()
            self.make_walkthrough(end, count, scene)
            if site == "gorge":
                for row in self.frames[:-1]:
                    row["sourceSceneRevision"] = 2
                self.frames[-1]["diffuseGI"]["historySampled"] = False
            self.add_adaptive("reuse")
            study, rows = temporal.read_adaptive_event(self.root, scene)
            self.assertEqual((study["captureTick"], len(rows)), (end, count))
            reset = next(r for r in self.frames if r["tick"] == event)
            adaptive = reset["sceneGI"]["sampling"]["adaptive"]
            self.assertEqual((adaptive["sourceFrame"], adaptive["physicalFallback"]), (0, 40))
            for reader in (temporal.read_window, lambda r: temporal.read_radiance_event(r, scene),
                           lambda r: temporal.read_gorge_sampling(r, "adaptive-reuse")):
                with self.assertRaises(ValueError):
                    reader(self.root)
            with patch.dict(adaptive, sourceFrame=reset["frameSequence"]-1):
                self.seal()
                with self.assertRaisesRegex(ValueError, "without GI history"):
                    temporal.read_adaptive_event(self.root, scene)
            if site == "gorge":
                with ExitStack() as patches:
                    for row in self.frames[:-1]:
                        patches.enter_context(patch.dict(row, sourceSceneRevision=reset["sourceSceneRevision"]))
                    self.seal()
                    with self.assertRaisesRegex(ValueError, "revision change"):
                        temporal.read_adaptive_event(self.root, scene)
                with patch.dict(reset["diffuseGI"], historySampled=True), patch.dict(self.diag, diffuseGIHistorySampled=True):
                    self.seal()
                    with self.assertRaisesRegex(ValueError, "revision change"):
                        temporal.read_adaptive_event(self.root, scene)

    def test_nonadaptive_readers_reject_adaptive_capture_logs(self):
        self.make_sampling("gather-alpha", 65, "--scene-gi-mask alpha --scene-gi-gather")
        for token in ("ADAPTIVE_RESULT", "ADAPTIVE_TILES", "ADAPTIVE_UNKNOWN", "QUAD_INPUTS", "QUAD_SUMMARY"):
            raw = f"[RHI] Selected GPU: offline\n[RENDER] [info] RVX_GI_{token} frame=938\n".encode()
            (self.root / (self.stem + ".log")).write_bytes(raw)
            self.result["logSha256"] = hashlib.sha256(raw).hexdigest()
            self.seal()
            with self.subTest(token=token), self.assertRaisesRegex(ValueError, "Unexpected adaptive"):
                temporal.read_gorge_sampling(self.root, "gather-alpha")
        self.make_window()
        (self.root / (self.stem + ".log")).write_bytes(b"RVX_GI_ADAPTIVE_RESULT frame=42")
        with self.assertRaisesRegex(ValueError, "Unexpected adaptive"):
            temporal.read_window(self.root)

    def test_adaptive_plan_requires_the_previous_frame_and_preserves_mask_partitions(self):
        self.make_adaptive("reuse")
        row = self.frames[1]
        frame, stats = row["frameSequence"], row["sceneGI"]
        data = stats["sampling"]
        adaptive = data["adaptive"]

        def check():
            temporal.validate_scene_counters(stats, row["diffuseGI"], frame, "diffuse", 1,
                                             sampling_flags=577, adaptive_mode="reuse")

        check()
        for name in tuple(adaptive):
            for invalid in (None, True, 1.0, -1, 2**64 if name == "sourceFrame" else 2**32):
                with self.subTest(name=name, invalid=invalid), patch.dict(adaptive), self.assertRaises(ValueError):
                    if invalid is None:
                        del adaptive[name]
                    else:
                        adaptive[name] = invalid
                    check()
        for changes in (dict(extra=1), dict(mode="observe"), dict(sourceFrame=0), dict(sourceFrame=frame-2),
                        dict(sourceFrame=frame), dict(sourceFrame=frame+1), dict(fullQuads=11, surfaceRejected=2),
                        dict(materialRejected=2), dict(motionRejected=2), dict(historyRejected=2),
                        dict(plannedMasked=7), dict(testedQuads=5), dict(contactRejected=2), dict(varianceRejected=2),
                        dict(safeQuads=3), dict(safeMasked=4), dict(safeMasked=0), dict(sharedQuads=3),
                        dict(physicalFallback=40), dict(failures=1), dict(surfaceRejected=2**32-1, materialRejected=3)):
            with self.subTest(changes=changes), patch.dict(adaptive, changes), self.assertRaises(ValueError):
                check()
        for changes in (dict(flags=65), dict(version=2), dict(radianceCache={}), dict(surfaceCache={}),
                        dict(screen={}), dict(adaptive=None), dict(tracedReceivers=60, sharedReceivers=940)):
            with self.subTest(changes=changes), patch.dict(data, changes), self.assertRaises(ValueError):
                check()
        for mask in (512, 513, 575, 577.0, 578, 592, 705, 833):
            with self.subTest(mask=mask), self.assertRaises(ValueError):
                temporal.validate_sampling_flags(mask)
        with patch.dict(adaptive, mode="observe"):
            with self.assertRaisesRegex(ValueError, "partition"):
                temporal.validate_adaptive_sampling(adaptive, data["gather"], "observe", frame)
        with patch.dict(adaptive, fullQuads=17, surfaceRejected=8, physicalFallback=60):
            small = dict(data["gather"], width=15, height=15, fallbackReceivers=68)
            with self.assertRaisesRegex(ValueError, "plan"):
                temporal.validate_adaptive_sampling(adaptive, small, "reuse", frame)
        with patch.dict(adaptive, sourceFrame=2**50+1):
            self.assertEqual(temporal.validate_adaptive_sampling(adaptive, data["gather"], "reuse", 2**50+2), 32)
        for owner, changes in ((row, dict(historySampled=False)), (row, dict(historyResetReasons=1)),
                               (row["diffuseGI"], dict(historySampled=False)),
                               (self.frames[0]["diffuseGI"], dict(historyCommitted=False)),
                               (self.frames[0], dict(sourceSceneRevision=2)),
                               (self.frames[0]["sceneGI"], dict(lightContentKey=9))):
            with patch.dict(owner, changes), self.assertRaises(ValueError):
                temporal.validate_adaptive_history(self.frames)

    def test_adaptive_physical_limits_exclude_shared_directions(self):
        self.make_adaptive("reuse")
        row = self.frames[1]
        stats, gi = row["sceneGI"], row["diffuseGI"]
        gather = stats["sampling"]["gather"]

        def check():
            temporal.validate_scene_counters(stats, gi, row["frameSequence"], "diffuse", 1,
                                             sampling_flags=577, adaptive_mode="reuse")

        # The unchanged tile plan has 40 fallbacks, but only 32 are traced.
        # The frame contains 80 + 32 actual directions, not 120.
        check()
        for owner, changes in ((gather, dict(fallbackRays=31, probeRays=81)),
                               (gather, dict(fallbackReceivers=32, plannedFallback=32, resolvedFallback=32)),
                               (stats, dict(shadowRays=1)), (stats, dict(lightEvaluations=101))):
            with patch.dict(owner, changes), self.assertRaises(ValueError):
                check()
        with patch.dict(stats, lightEvaluations=112), patch.dict(gi, hits=112):
            check()
            with patch.dict(stats, lightEvaluations=113), patch.dict(gi, rays=113, hits=113), \
                    patch.dict(gather, fallbackRays=33), self.assertRaises(ValueError):
                check()
        with patch.dict(stats, lightEvaluations=1), patch.dict(gi, hits=1):
            check()
            with patch.dict(gi, rays=114), patch.dict(gather, fallbackRays=34), self.assertRaises(ValueError):
                check()
        for shadows in (0, 1, 2049):
            limit = min(4096, 2048+shadows)
            with patch.dict(stats, shadowRays=shadows), patch.dict(gather, fallbackRays=limit):
                temporal.validate_scene_sampling(stats, 577, 64, adaptive_mode="reuse", frame=row["frameSequence"])
                gather["fallbackRays"] += 1
                with self.assertRaisesRegex(ValueError, "fallbackRays"):
                    temporal.validate_scene_sampling(stats, 577, 64, adaptive_mode="reuse", frame=row["frameSequence"])

    def make_cache_window(self, family, mode, full, static):
        mask = (192 if family == "surface" else 320) + int(not full)
        arm = family + "-" + mode + ("-full" if full else "")
        args = ("" if full else "--scene-gi-mask alpha ") + f"--scene-gi-gather --scene-gi-{family} " + mode
        if static:
            self.make_scene_window(profile="realtime")
            self.launch["arguments"][-1] = "1"
            for owner in (self.study, self.result, self.diag, *self.frames):
                owner["sceneGISamples"] = 1
            self.apply_sampling(mask, args)
        else:
            self.make_sampling(arm, mask, args)
        for owner in (self.study, self.launch, self.diag, self.result, *self.frames):
            owner[f"sceneGI{family.capitalize()}Mode"] = mode
        return arm

    def make_radiance(self, mode, *, full=False, static=False):
        arm = self.make_cache_window("radiance", mode, full, static)
        self.populate_radiance(mode)
        return arm

    def populate_radiance(self, mode):
        first = self.frames[0]["frameSequence"]
        for owner in (self.diag, self.result, *self.frames):
            current = owner.get("frameSequence", self.frames[-1]["frameSequence"])
            source = first if current != first and mode in ("verify", "reuse") else 0
            hits = 20 if source else 0
            reused = 15 if hits and mode == "reuse" else 0
            refreshed = 5 if reused else 0
            verified = hits if mode == "verify" else refreshed
            tail = 80 - reused
            write = mode != "source"
            cache = dict(mode=mode, generation=2**56+1, sourceFrame=source, capacity=131072, stride=32, eligible=80,
                         queries=80 if source else 0, hits=hits, written=tail-10 if write else 0,
                         collisions=4 if write else 0, rejected=4 if write else 0, overflow=2 if write else 0,
                         reused=reused, refreshed=refreshed, verified=verified, highResiduals=verified,
                         tailSegments=tail, keyMisses=40 if source else 0, underfilled=15 if source else 0,
                         poisoned=5 if source else 0, failures=0)
            stats = owner["sceneGI"]
            stats["lightEvaluations"] = 80
            stats["sampling"].update(version=4, radianceCache=cache)
            stats["sampling"]["gather"]["probeRays"] = 80 + tail
            if "diffuseGI" in owner:
                owner["diffuseGI"].update(rays=100+tail, hits=80)
            elif owner is self.diag:
                owner.update(diffuseGIRays=100+tail, diffuseGIHits=80)
        self.seal()

    def test_radiance_event_reader_binds_the_original_event_and_the_new_cache(self):
        parent = self.root
        for site, scene, end, count, old in (
                ("north", "roadside-station", 401, 16, temporal.read_northline_event),
                ("gorge", "rainfall-gorge", 360, 8, temporal.read_gorge_event)):
            self.root = parent / f"radiance55-{site}-event-{end}-dx12"
            self.root.mkdir()
            self.make_walkthrough(end, count, scene)
            self.apply_sampling(321, "--scene-gi-mask alpha --scene-gi-gather --scene-gi-radiance reuse")
            for owner in (self.study, self.launch, self.diag, self.result, *self.frames):
                owner["sceneGIRadianceMode"] = "reuse"
            self.populate_radiance("reuse")
            for row in self.frames[1:]:
                row["sceneGI"]["sampling"]["radianceCache"]["sourceFrame"] = row["frameSequence"] - 1
            for owner in (self.result, self.diag):
                owner["sceneGI"] = deepcopy(self.frames[-1]["sceneGI"])
            self.seal()
            study, rows = temporal.read_radiance_event(self.root, scene)
            self.assertEqual(len(rows), count)
            self.assertEqual(study["captureTick"], end)
            for reader in (old, temporal.read_window, lambda r: temporal.read_gorge_sampling(r, "radiance-reuse")):
                with self.assertRaises(ValueError):
                    reader(self.root)
            with patch.dict(self.frames[1], sceneGIRadianceMode="fill"), self.assertRaises(ValueError):
                self.seal()
                temporal.read_radiance_event(self.root, scene)

    def test_radiance_windows_require_independent_v4_request_and_counters(self):
        parent = self.root
        for full in (True, False):
            for mode in ("source", "fill", "verify", "reuse"):
                self.root = parent
                arm = self.make_radiance(mode, full=full)
                with self.subTest(arm=arm):
                    self.assertEqual(temporal.read_gorge_sampling(self.root, arm)[1], self.frames)
                    with self.assertRaises(ValueError):
                        temporal.read_gorge_sampling(self.root, "surface-" + mode)
        for owner in (self.study, self.launch, self.result, self.diag, *self.frames):
            for changes in (dict(sceneGIRadianceMode="fill"), dict(sceneGISurfaceMode="reuse"),
                            dict(sceneGISamplingFlags=65)):
                with patch.dict(owner, changes):
                    self.seal()
                    with self.assertRaises(ValueError):
                        temporal.read_gorge_sampling(self.root, arm)
            with patch.dict(owner):
                del owner["sceneGIRadianceMode"]
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, arm)
        for owner in (self.diag, self.result, *self.frames):
            with patch.dict(owner["sceneGI"]["sampling"], version=3):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, arm)
        args = self.launch["arguments"]
        for bad in (args[:-2], args[:-1]+["verify"], args+["--scene-gi-radiance", "reuse"],
                    args+["--scene-gi-surface", "reuse"], args+["--scene-gi-probes"],
                    args[:-3]+["--scene-gi-radiance", "reuse", "--scene-gi-gather"]):
            with self.subTest(args=bad), patch.dict(self.launch, arguments=bad):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, arm)
        for owner in (self.diag, self.result):
            with patch.dict(owner["sceneGI"]["sampling"]["radianceCache"], highResiduals=1):
                self.seal()
                with self.assertRaisesRegex(ValueError, "counters disagree"):
                    temporal.read_gorge_sampling(self.root, arm)

    def test_static_radiance_and_surface_arms_reject_each_others_evidence(self):
        arm = self.make_radiance("verify", static=True)
        metrics = temporal.analyze(self.root, sampling_arm=arm)
        self.assertEqual(metrics["sceneGISamplingFlags"], 321)
        self.assertEqual(metrics["sceneGIRadianceMode"], "verify")
        self.assertNotIn("sceneGISurfaceMode", metrics)
        self.assertEqual(metrics["sceneGIFrames"][1]["sceneGI"]["sampling"]["radianceCache"]["verified"], 20)
        for other in (None, "surface-verify", "radiance-source", "radiance-verify-full"):
            with self.assertRaises(ValueError):
                temporal.read_window(self.root, sampling_arm=other)
        surface = self.make_surface("verify", static=True)
        for owner, changes in ((self.launch, dict(sceneGIRadianceMode=None)),
                               (self.frames[1]["sceneGI"]["sampling"], dict(radianceCache={})),
                               (self.result, dict(sceneGIRadianceMode="verify"))):
            with patch.dict(owner, changes):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_window(self.root, sampling_arm=surface)

    def test_radiance_counter_schema_and_physical_tail_budgets(self):
        self.make_radiance("reuse")
        row = self.frames[1]
        stats, gi = row["sceneGI"], row["diffuseGI"]
        data = stats["sampling"]
        cache, gather = data["radianceCache"], data["gather"]
        frame = row["frameSequence"]

        def check():
            temporal.validate_scene_counters(stats, gi, frame, "diffuse", 1, sampling_flags=321, radiance_mode="reuse")

        check()
        for name in tuple(cache):
            for bad in (None, True, 1.0, -1, 2**64 if name in ("generation", "sourceFrame") else 2**32):
                with self.subTest(name=name, bad=bad), patch.dict(cache), self.assertRaises(ValueError):
                    if bad is None:
                        del cache[name]
                    else:
                        cache[name] = bad
                    check()
        for changes in (dict(extra=0), dict(mode="fill"), dict(generation=0), dict(sourceFrame=0),
                        dict(sourceFrame=frame), dict(sourceFrame=frame-9), dict(capacity=65536), dict(stride=48),
                        dict(queries=79), dict(hits=21), dict(keyMisses=39), dict(underfilled=16), dict(poisoned=6),
                        dict(written=56), dict(collisions=3), dict(rejected=5), dict(overflow=3), dict(reused=16),
                        dict(refreshed=4), dict(verified=4), dict(highResiduals=6), dict(failures=1),
                        dict(tailSegments=64), dict(tailSegments=66)):
            with self.subTest(changes=changes), patch.dict(cache, changes), self.assertRaises(ValueError):
                check()
        for changes in (dict(version=2), dict(flags=65), dict(screen={}), dict(surfaceCache={}), dict(gather=None)):
            with self.subTest(changes=changes), patch.dict(data, changes), self.assertRaises(ValueError):
                check()
        for mask in (256, 257, 319, 321.0, 322, 336, 449):
            with self.subTest(mask=mask), self.assertRaises(ValueError):
                temporal.validate_sampling_flags(mask)
        with patch.dict(cache, sourceFrame=frame-8):
            check()
        # 80 physical hits plus 15 early terminations leave room for 85 misses.
        for delta in (-1, 1):
            with patch.dict(gi, rays=165+delta), patch.dict(gather, probeRays=145+delta), \
                    self.assertRaisesRegex(ValueError, "tail budget"):
                check()
        with patch.dict(cache, tailSegments=65*63):
            temporal.validate_radiance_cache(cache, "reuse", frame, 100, 64)
            cache["tailSegments"] += 1
            with self.assertRaises(ValueError):
                temporal.validate_radiance_cache(cache, "reuse", frame, 100, 64)
        stats.update(lightEvaluations=70, shadowRays=21, shadowVisible=1)
        gather.update(probeRays=166)
        gi.update(rays=186, hits=100, transmissionSegments=20)
        check()  # The same 20 shadow hits may be transmissive.
        for owner, changes in ((stats, dict(shadowVisible=0)), (gi, dict(transmissionSegments=21))):
            with patch.dict(owner, changes), self.assertRaisesRegex(ValueError, "tail budget"):
                check()

    def test_radiance_accumulation_counts_samples_and_requires_enough_published_writes(self):
        arm = self.make_radiance("verify")
        first, mid, last = [r["sceneGI"]["sampling"]["radianceCache"] for r in self.frames]
        frame = self.frames[0]["frameSequence"]
        with patch.dict(first, eligible=150000, written=149990, tailSegments=150000):
            temporal.validate_radiance_cache(first, "verify", frame, 150000, 64)
            with self.assertRaises(ValueError):
                temporal.validate_radiance_cache(first, "verify", frame, 149999, 64)
        with patch.dict(first, written=3, collisions=71):
            self.seal()
            with self.assertRaisesRegex(ValueError, "insufficient samples"):
                temporal.read_gorge_sampling(self.root, arm)
        with patch.dict(first, written=4, collisions=70):
            self.seal()
            with self.assertRaisesRegex(ValueError, "insufficient samples"):
                temporal.read_gorge_sampling(self.root, arm)
        with patch.dict(first, written=5, collisions=69):
            self.seal()
            temporal.read_gorge_sampling(self.root, arm)
        with patch.dict(mid, generation=mid["generation"]+1, sourceFrame=frame-1):
            self.seal()
            with self.assertRaisesRegex(ValueError, "start cold"):
                temporal.read_gorge_sampling(self.root, arm)
        with patch.dict(mid, sourceFrame=frame-1), patch.dict(last, sourceFrame=frame-2):
            with self.assertRaisesRegex(ValueError, "source regressed"):
                temporal.validate_radiance_history(self.frames)
        with patch.dict(mid, hits=0, verified=0, highResiduals=0, keyMisses=60):
            self.seal()
            temporal.read_gorge_sampling(self.root, arm)

    def test_radiance_lookups_require_matching_source_cell_evidence(self):
        arm = self.make_radiance("verify")
        first, mid = [row["sceneGI"]["sampling"]["radianceCache"] for row in self.frames[:2]]
        # Isolate the middle row's queries. The last row samples the middle table.
        for owner in (self.diag, self.result, self.frames[-1]):
            owner["sceneGI"]["sampling"]["radianceCache"]["sourceFrame"] = self.frames[1]["frameSequence"]
        for hits, underfilled, poisoned, written, overflow, error in (
                (20, 0, 0, 3, 0, "insufficient samples"), (20, 0, 0, 4, 0, None),
                (0, 15, 0, 0, 0, "insufficient samples"), (0, 15, 0, 1, 0, None),
                (0, 0, 5, 0, 0, "without overflow"), (0, 0, 5, 0, 1, None),
                (20, 15, 5, 5, 0, "without overflow"), (20, 15, 5, 5, 1, None),
                (0, 0, 0, 0, 0, None)):
            with self.subTest(hits=hits, underfilled=underfilled, poisoned=poisoned, written=written, overflow=overflow):
                first.update(written=written, overflow=overflow, collisions=76-written-overflow)
                mid.update(hits=hits, verified=hits, highResiduals=hits, underfilled=underfilled, poisoned=poisoned,
                           keyMisses=80-hits-underfilled-poisoned)
                self.seal()
                if error:
                    with self.assertRaisesRegex(ValueError, error):
                        temporal.read_gorge_sampling(self.root, arm)
                else:
                    temporal.read_gorge_sampling(self.root, arm)
        # A pre-window source may be published late. Its writes and overflow
        # cannot be inferred from the empty table in the first visible row.
        mid.update(sourceFrame=self.frames[0]["frameSequence"]-1, hits=20, verified=20, highResiduals=20,
                   underfilled=15, poisoned=5, keyMisses=40)
        self.seal()
        temporal.read_gorge_sampling(self.root, arm)

    def test_radiance_zero_tail_requires_no_outstanding_eligible_directions(self):
        self.make_radiance("reuse")
        row = self.frames[1]
        stats, gi = row["sceneGI"], row["diffuseGI"]
        data = stats["sampling"]
        cache = data["radianceCache"]
        frame = row["frameSequence"]
        data["gather"]["probeRays"] = 80
        gi["rays"] = 100
        cache.update(hits=80, reused=80, refreshed=0, verified=0, highResiduals=0, written=0,
                     collisions=0, rejected=0, overflow=0, keyMisses=0, underfilled=0, poisoned=0, tailSegments=0)
        temporal.validate_scene_counters(stats, gi, frame, "diffuse", 1, sampling_flags=321, radiance_mode="reuse")
        for changes in (dict(written=1), dict(tailSegments=1), dict(reused=79, refreshed=1, verified=1, written=1)):
            with patch.dict(cache, changes), self.assertRaises(ValueError):
                temporal.validate_radiance_cache(cache, "reuse", frame, 100, 64)
        cache.update(eligible=0, queries=0, hits=0, reused=0, sourceFrame=0)
        temporal.validate_scene_counters(stats, gi, frame, "diffuse", 1, sampling_flags=321, radiance_mode="reuse")
        cache.update(mode="source", eligible=80, tailSegments=80)
        temporal.validate_radiance_cache(cache, "source", frame, 100, 64)
        with patch.dict(cache, written=80), self.assertRaises(ValueError):
            temporal.validate_radiance_cache(cache, "source", frame, 100, 64)

    def make_surface(self, mode, *, full=False, static=False):
        arm = self.make_cache_window("surface", mode, full, static)
        first = self.frames[0]["frameSequence"]
        for owner in (self.diag, self.result, *self.frames):
            current = owner.get("frameSequence", self.frames[-1]["frameSequence"])
            source = first if current != first and mode in ("verify", "reuse") else 0
            hits = 20 if source else 0
            refresh = 2 if hits and mode == "reuse" else 0
            cache = dict(mode=mode, generation=2**56+1, sourceFrame=source, capacity=65536, stride=48, eligible=80,
                         queries=80 if source else 0, hits=hits, written=0 if mode == "source" else 70,
                         contended=0 if mode == "source" else 10, reused=hits-refresh if mode == "reuse" else 0,
                         refreshed=refresh, verified=hits if mode == "verify" else refresh, mismatches=0, failures=0)
            owner["sceneGI"]["sampling"].update(version=3, surfaceCache=cache)
        self.seal()
        return arm

    def test_surface_windows_bind_mode_in_every_receipt_and_allow_cold_frames(self):
        parent = self.root
        for full in (True, False):
            for mode in ("source", "fill", "verify", "reuse"):
                self.root = parent
                arm = self.make_surface(mode, full=full)
                with self.subTest(arm=arm):
                    self.assertEqual(temporal.read_gorge_sampling(self.root, arm)[1], self.frames)
                    with self.assertRaises(ValueError):
                        temporal.read_gorge_sampling(self.root, "gather-alpha")
        for owner in (self.study, self.launch, self.result, self.diag, *self.frames):
            with patch.dict(owner, sceneGISurfaceMode="verify"):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, arm)
            with patch.dict(owner):
                del owner["sceneGISurfaceMode"]
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, arm)
        for owner in (self.result, self.diag, *self.frames):
            with patch.dict(owner["sceneGI"]["sampling"], surfaceCache=None):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, arm)
        args = self.launch["arguments"]
        for bad in (args[:-2], args+["--scene-gi-surface", "reuse"], args[:-1]+["verify"],
                    args[:-3]+["--scene-gi-surface", "reuse", "--scene-gi-gather"], args+["--scene-gi-probes"]):
            with self.subTest(args=bad), patch.dict(self.launch, arguments=bad):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, arm)
        mid = self.frames[1]["sceneGI"]["sampling"]["surfaceCache"]
        with patch.dict(mid, generation=2**56+2):
            self.seal()
            with self.assertRaisesRegex(ValueError, "generation"):
                temporal.read_gorge_sampling(self.root, arm)
        for owner in (self.diag, self.result):
            with patch.dict(owner["sceneGI"]["sampling"]["surfaceCache"], written=69, contended=11):
                self.seal()
                with self.assertRaisesRegex(ValueError, "counters disagree"):
                    temporal.read_gorge_sampling(self.root, arm)

    def set_surface_history(self, history):
        for row, (generation, source) in zip(self.frames, history, strict=True):
            cache = row["sceneGI"]["sampling"]["surfaceCache"]
            cache.update(generation=generation, sourceFrame=source, queries=cache["eligible"] if source else 0,
                         hits=0, reused=0, refreshed=0, verified=0)
        # Keep both final summaries consistent so a rejected window isolates history.
        for owner in (self.result, self.diag):
            owner["sceneGI"]["sampling"]["surfaceCache"] = deepcopy(cache)
        self.seal()

    def test_surface_generation_boundary_and_source_order(self):
        arm = self.make_surface("reuse")
        first = self.frames[0]["frameSequence"]
        for history, reason in (
                (((1, 0), (2, first-1), (2, first+1)), "start cold"),
                (((1, first-1), (2, 0), (2, first-1)), "predates"),
                (((1, 0), (2, 0), (2, first)), "predates"),
                (((1, 0), (2, 0), (1, 0)), "generation regressed"),
                (((1, first-2), (1, first-1), (1, first-2)), "source regressed"),
                (((1, 0), (1, first), (1, first-1)), "source regressed"),
                (((1, first-7), (1, 0), (1, first)), "disappeared")):
            with self.subTest(history=history):
                self.set_surface_history(history)
                with self.assertRaisesRegex(ValueError, reason):
                    temporal.read_gorge_sampling(self.root, arm)

    def test_surface_delayed_completion_and_expired_tables_can_be_cold(self):
        arm = self.make_surface("verify")
        first = self.frames[0]["frameSequence"]
        for history in (((1, 0), (1, first-1), (1, first-1)),
                        ((1, first-8), (1, 0), (1, first)),
                        ((1, first-7), (1, first-7), (1, 0)),
                        ((1, first-1), (2, 0), (2, first+1)),
                        ((1, 0), (2, 0), (2, 0))):
            with self.subTest(history=history):
                self.set_surface_history(history)
                temporal.read_gorge_sampling(self.root, arm)

    def test_surface_nonreading_modes_can_change_generation_but_cannot_regress(self):
        parent = self.root
        for mode in ("source", "fill"):
            self.root = parent
            arm = self.make_surface(mode)
            self.set_surface_history(((3, 0), (4, 0), (4, 0)))
            temporal.read_gorge_sampling(self.root, arm)
            self.set_surface_history(((3, 0), (4, 0), (3, 0)))
            with self.assertRaisesRegex(ValueError, "generation regressed"):
                temporal.read_gorge_sampling(self.root, arm)

    def test_surface_hit_requires_a_written_entry_in_an_observed_source(self):
        arm = self.make_surface("reuse")
        first = self.frames[0]["sceneGI"]["sampling"]["surfaceCache"]
        first.update(written=0, contended=first["eligible"])
        self.seal()
        with self.assertRaisesRegex(ValueError, "empty observed table"):
            temporal.read_gorge_sampling(self.root, arm)
        seq = self.frames[0]["frameSequence"]
        self.set_surface_history(((1, 0), (1, seq), (1, seq)))
        temporal.read_gorge_sampling(self.root, arm)

    def test_surface_static_metrics_and_version_isolation(self):
        arm = self.make_surface("verify", static=True)
        metrics = temporal.analyze(self.root, sampling_arm=arm)
        self.assertEqual(metrics["sceneGISamplingFlags"], 193)
        self.assertEqual(metrics["sceneGISurfaceMode"], "verify")
        self.assertEqual(metrics["sceneGIFrames"][1]["sceneGI"]["sampling"]["surfaceCache"]["verified"], 20)
        for options in ({}, dict(sampling_arm="surface-source"), dict(sampling_arm="surface-reuse"),
                        dict(sampling_arm=arm, gather_arm="gather-alpha"), dict(gather_arm="gather-alpha")):
            with self.subTest(options=options), self.assertRaises(ValueError):
                temporal.read_window(self.root, **options)
        data = self.frames[1]["sceneGI"]["sampling"]
        for changes in (dict(version=2), dict(flags=65), dict(gather=None), dict(screen={}), dict(surfaceCache={})):
            with patch.dict(data, changes):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_window(self.root, sampling_arm=arm)
        cache = data["surfaceCache"]
        self.make_sampling("gather-alpha", 65, "--scene-gi-mask alpha --scene-gi-gather")
        for owner, changes in ((self.study, dict(sceneGISurfaceMode=None)), (self.diag, dict(sceneGISurfaceMode="fill")),
                               (self.frames[1]["sceneGI"]["sampling"], dict(surfaceCache=cache))):
            with patch.dict(owner, changes):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, "gather-alpha")

    def test_surface_cache_schema_age_and_count_partitions(self):
        self.make_surface("reuse")
        row = self.frames[1]
        frame = row["frameSequence"]
        stats, gi = row["sceneGI"], row["diffuseGI"]
        cache = stats["sampling"]["surfaceCache"]

        def check(mode="reuse"):
            temporal.validate_scene_counters(stats, gi, frame, "diffuse", 1, sampling_flags=193, surface_mode=mode)

        check()
        for name in tuple(cache):
            bad_values = (None, True, -1, 2**64 if name in ("generation", "sourceFrame") else 2**32,
                          "Reuse" if name == "mode" else float(cache[name]))
            for bad in bad_values:
                with self.subTest(name=name, bad=bad), patch.dict(cache), self.assertRaises(ValueError):
                    if bad is None:
                        del cache[name]
                    else:
                        cache[name] = bad
                    check()
        for changes in (dict(extra=0), dict(generation=0), dict(sourceFrame=frame), dict(sourceFrame=frame+1),
                        dict(sourceFrame=frame-9), dict(sourceFrame=0), dict(queries=79), dict(capacity=65535),
                        dict(stride=64), dict(eligible=79), dict(hits=81, reused=79), dict(written=69),
                        dict(contended=9), dict(reused=17), dict(refreshed=1), dict(verified=20),
                        dict(mismatches=1), dict(failures=1)):
            with self.subTest(changes=changes), patch.dict(cache, changes), self.assertRaises(ValueError):
                check()
        with patch.dict(cache, sourceFrame=frame-8):
            check()
        with patch.dict(cache, eligible=65537, written=65536, contended=1, queries=65537):
            temporal.validate_surface_cache(cache, "reuse", frame)
            with patch.dict(cache, written=65537, contended=0), self.assertRaises(ValueError):
                temporal.validate_surface_cache(cache, "reuse", frame)
        with patch.dict(cache, hits=0, reused=0, refreshed=0, verified=0):
            check()  # Queries without hits are valid diagnostics.
        with patch.dict(cache, reused=0, refreshed=20, verified=20):
            check()  # Every hit may have refreshed from source.
        for mode in ("source", "fill", "verify", None):
            with self.assertRaises(ValueError):
                check(mode)
        for mode in ("source", "fill"):
            writes = 0 if mode == "source" else 80
            with patch.dict(cache, mode=mode, sourceFrame=0, queries=0, hits=0, written=writes,
                            contended=0, reused=0, refreshed=0, verified=0):
                check(mode)
                with patch.dict(cache, sourceFrame=frame-1, queries=80), self.assertRaises(ValueError):
                    check(mode)
                with patch.dict(cache, contended=1), self.assertRaises(ValueError):
                    check(mode)
        with patch.dict(cache, mode="verify", reused=0, refreshed=0, verified=20):
            check("verify")
            for changes in (dict(verified=19), dict(reused=1), dict(refreshed=1)):
                with patch.dict(cache, changes), self.assertRaises(ValueError):
                    check("verify")

    def test_surface_capture_rejects_a_v2_fallback_histogram(self):
        arm = self.make_surface("source")
        raw = b"[RHI] Selected GPU: offline\nRVX_GI_GATHER_REJECTIONS frame=938\n"
        (self.root / (self.stem + ".log")).write_bytes(raw)
        self.result["logSha256"] = hashlib.sha256(raw).hexdigest()
        self.seal()
        with self.assertRaisesRegex(ValueError, "histogram"):
            temporal.read_gorge_sampling(self.root, arm)

    def test_cache_hits_never_replace_rays_or_overlap_shadow_and_transmission(self):
        self.make_surface("reuse")
        row = self.frames[1]
        stats, gi = row["sceneGI"], row["diffuseGI"]
        gather = stats["sampling"]["gather"]
        stats.update(lightEvaluations=70, shadowRays=21, shadowVisible=1)
        gather.update(probeRays=101)
        gi.update(rays=121, hits=100, transmissionSegments=20)

        def check():
            temporal.validate_scene_counters(stats, gi, row["frameSequence"], "diffuse", 1,
                                             sampling_flags=193, surface_mode="reuse")

        check()  # The same 20 hits can transmit a shadow; neither can use the cache.
        for owner, changes in ((stats, dict(shadowVisible=0)), (gi, dict(transmissionSegments=21))):
            with patch.dict(owner, changes), self.assertRaisesRegex(ValueError, "eligibility"):
                check()
        with patch.dict(gather, probeRays=100), patch.dict(gi, rays=120), self.assertRaises(ValueError):
            check()  # Only 99 physical paths, despite 18 parameter reuses.

    def test_gather_and_hardware_windows_require_the_named_launch_and_passes(self):
        parent = self.root
        for arm, mask, options in (("control-both", 3, "--scene-gi-mask alpha --scene-gi-probes"),
                                   ("control-alpha", 1, "--scene-gi-mask alpha"),
                                   ("gather", 64, "--scene-gi-gather"),
                                   ("gather-alpha", 65, "--scene-gi-mask alpha --scene-gi-gather")):
            self.root = parent
            self.make_sampling(arm, mask, options)
            with self.subTest(arm=arm):
                self.assertEqual(temporal.read_gorge_sampling(self.root, arm)[1], self.frames)
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, "alpha")
        args = self.launch["arguments"]
        for bad in (args[:-1], args+["--scene-gi-gather"], args+["--scene-gi-probes"],
                    args+["--scene-gi-mask-audit"], args+["--scene-gi-screen", "verify"],
                    ["compare" if a == "alpha" else a for a in args],
                    args[:-3]+["--scene-gi-gather", "--scene-gi-mask", "alpha"]):
            with self.subTest(arguments=bad), patch.dict(self.launch, arguments=bad):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, "gather-alpha")
        names = self.execution["features"][0]["graphPassNames"]
        for i in (1, 3):
            for bad in (names[:i]+names[i+1:], names+[names[i]], names[:i]+["DiffuseGIProbeSelection"]+names[i+1:],
                        names[:i-1]+[names[i], names[i-1]]+names[i+1:]):
                with self.subTest(passes=bad), patch.dict(self.execution, features=[feature(13, bad), feature(9, [])]):
                    self.seal()
                    with self.assertRaises(ValueError):
                        temporal.read_gorge_sampling(self.root, "gather-alpha")
        for owner in (self.diag, self.result, *self.frames):
            with patch.dict(owner["sceneGI"]["sampling"], version=1):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, "gather-alpha")
        for owner, key in ((self.diag, "diffuseGITransmissionSegments"), (self.frames[1]["diffuseGI"], "transmissionSegments")):
            with patch.dict(owner):
                del owner[key]
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, "gather-alpha")

    def test_static_gather_requires_explicit_matching_arm(self):
        self.make_scene_window(profile="realtime")
        self.launch["arguments"][-1] = "1"
        for value in (self.study, self.result, self.diag, *self.frames):
            value["sceneGISamples"] = 1
        self.apply_sampling(64, "--scene-gi-gather")
        result = temporal.analyze(self.root, gather_arm="gather")
        self.assertEqual(result["sceneGISamplingFlags"], 64)
        self.assertEqual(result["sceneGIFrames"][1]["sceneGI"]["sampling"]["gather"]["probeDirections"], 80)
        for options in ({}, dict(gather_arm="gather-alpha"), dict(gather_arm="control-alpha"),
                        dict(screen_arm="gather"), dict(screen_arm="trace", gather_arm="gather")):
            with self.subTest(options=options), self.assertRaises(ValueError):
                temporal.read_window(self.root, **options)

    def test_gather_schema_dispatch_and_physical_totals(self):
        self.make_sampling("gather", 64, "--scene-gi-gather")
        row = self.frames[1]
        stats, gi = row["sceneGI"], row["diffuseGI"]
        data = stats["sampling"]
        gather = data["gather"]

        def check():
            temporal.validate_scene_counters(stats, gi, row["frameSequence"], "diffuse", 1, sampling_flags=64)

        check()
        for name in tuple(gather):
            for bad in (True, float(gather[name]), -1, 2**32, gather[name] + 1, None):
                with self.subTest(name=name, bad=bad), patch.dict(gather), self.assertRaises(ValueError):
                    if bad is None:
                        del gather[name]
                    else:
                        gather[name] = bad
                    check()
        for changes in (dict(gather=None), dict(gather=dict(gather, extra=0)), dict(version=1), dict(screen={}),
                        dict(flags=65), dict(maskCandidates=1), dict(tracedReceivers=41, sharedReceivers=959)):
            with self.subTest(changes=changes), patch.dict(data, changes), self.assertRaises(ValueError):
                check()
        with patch.dict(data):
            del data["gather"]
            with self.assertRaises(ValueError):
                check()
        with patch.dict(data, flags=1, version=1, tracedReceivers=1000, sharedReceivers=0), self.assertRaises(ValueError):
            temporal.validate_scene_sampling(stats, 1, 64)
        for changes in (dict(probeRays=79, fallbackRays=21), dict(probeRays=81, fallbackRays=19)):
            with patch.dict(gather, changes), self.assertRaises(ValueError):
                check()
        with patch.dict(gi, rays=101, hits=101), patch.dict(gather, fallbackRays=21):
            check()
            with patch.dict(stats, lightEvaluations=101), self.assertRaises(ValueError):
                check()  # At most 100 directions, irrespective of physical segment count.
            with patch.dict(stats, shadowRays=2, lightEvaluations=1), patch.dict(gi, transmissionSegments=1), \
                    self.assertRaises(ValueError):
                check()  # Only 99 non-shadow rays for 100 directions.
        with patch.dict(gi, rays=102, hits=102), patch.dict(gather, probeRays=82), \
                patch.dict(stats, shadowRays=2, lightEvaluations=1):
            with self.assertRaisesRegex(ValueError, "Shadow continuation"):
                check()
            gi["transmissionSegments"] = 1
            check()
        with patch.dict(gi, transmissionSegments=1), self.assertRaises(ValueError):
            check()  # 100 evaluations consume all 100 hits.
        with patch.object(temporal, "SIZE", (95, 63)), patch.dict(gather, width=95, height=63):
            check()  # Both tile extents round up.

    def test_gather_tile_coverage_with_otherwise_consistent_partitions(self):
        self.make_sampling("gather", 64, "--scene-gi-gather")
        stats = self.frames[1]["sceneGI"]
        data = stats["sampling"]
        for active, gathered, valid in ((1, 4, True), (1, 3, False), (1, 64, True), (1, 65, False),
                                        (96, 388, True), (97, 388, False)):
            fallback = 1000 - gathered
            data.update(tracedReceivers=active+fallback, sharedReceivers=gathered-active)
            data["gather"].update(activeProbes=active, plannedProbes=active, probeDirections=4*active,
                                  fallbackReceivers=fallback, plannedFallback=fallback, resolvedFallback=fallback,
                                  gatheredReceivers=gathered, probeRays=4*active, fallbackRays=fallback)
            with self.subTest(active=active, gathered=gathered):
                if valid:
                    temporal.validate_scene_sampling(stats, 64, 64)
                else:
                    with self.assertRaises(ValueError):
                        temporal.validate_scene_sampling(stats, 64, 64)

    def test_gather_branch_limits_and_all_fallback(self):
        self.make_sampling("gather", 64, "--scene-gi-gather")
        row = self.frames[1]
        stats, gi = row["sceneGI"], row["diffuseGI"]
        data = stats["sampling"]
        gather = data["gather"]
        for key, directions in (("probeRays", 80), ("fallbackRays", 20)):
            for shadows in (0, 1, 64 * directions + 1):
                limit = min(128 * directions, 64 * directions + shadows)
                with self.subTest(key=key, shadows=shadows), patch.dict(stats, shadowRays=shadows), \
                        patch.dict(gather, {key: limit}):
                    temporal.validate_scene_sampling(stats, 64, 64)
                    gather[key] += 1
                    with self.assertRaises(ValueError):
                        temporal.validate_scene_sampling(stats, 64, 64)
        for active, fallback in ((0, 1000), (25, 0)):
            data.update(tracedReceivers=active+fallback, sharedReceivers=1000-active-fallback)
            gather.update(activeProbes=active, plannedProbes=active, probeDirections=4*active,
                          fallbackReceivers=fallback, plannedFallback=fallback, resolvedFallback=fallback,
                          gatheredReceivers=1000-fallback, probeRays=4*active, fallbackRays=fallback)
            gi["rays"] = 4*active + fallback
            self.seal()
            temporal.read_gorge_sampling(self.root, "gather")
            empty = "fallbackRays" if active else "probeRays"
            with patch.dict(gather, {empty: 1}), self.assertRaises(ValueError):
                temporal.validate_scene_sampling(stats, 64, 64)

    def test_screen_windows_bind_mode_options_and_all_receipts(self):
        parent = self.root
        self.assertEqual(len(temporal.GORGE_SAMPLING), 6)
        for mode, base in (("trace", 16), ("verify", 48)):
            for suffix, bits, options in (("", 0, ""), ("-alpha", 1, "--scene-gi-mask alpha"),
                    ("-shared", 2, "--scene-gi-probes"), ("-both", 3, "--scene-gi-mask alpha --scene-gi-probes")):
                self.root = parent
                arm = mode + suffix
                self.make_sampling(arm, base + bits, f"{options} --scene-gi-screen {mode}")
                with self.subTest(arm=arm):
                    self.assertEqual(temporal.read_gorge_sampling(self.root, arm)[1], self.frames)
                    with self.assertRaises(ValueError):
                        temporal.read_window(self.root, screen_arm=arm)
                    with self.assertRaises(ValueError):
                        temporal.read_gorge_sampling(self.root, "full")
        args = self.launch["arguments"]
        for bad in (args[:-2], args[:-1]+["trace"], args+["--scene-gi-screen", "verify"],
                    args+["--scene-gi-mask-audit"], args+["--showcase-gpu-pass-report", "gpu.json"],
                    args[:-3]+args[-2:]+["--scene-gi-probes"], ["compare" if a == "alpha" else a for a in args]):
            with self.subTest(arguments=bad), patch.dict(self.launch, arguments=bad):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, "verify-both")
        for owner in (self.study, self.result, self.diag, self.launch, *self.frames):
            with patch.dict(owner, sceneGISamplingFlags=19):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, "verify-both")
        for owner in (self.result, self.diag, *self.frames):
            with patch.dict(owner["sceneGI"]["sampling"], screen=None):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root, "verify-both")

    def test_static_screen_metrics_require_explicit_matching_arm(self):
        self.make_scene_window(profile="realtime")
        self.launch["arguments"][-1] = "1"
        for value in (self.study, self.result, self.diag, *self.frames):
            value["sceneGISamples"] = 1
        self.apply_sampling(16, "--scene-gi-screen trace")
        result = temporal.analyze(self.root, screen_arm="trace")
        self.assertEqual(result["sceneGISamplingFlags"], 16)
        self.assertEqual(result["sceneGIFrames"][1]["sceneGI"]["sampling"]["screen"]["reused"], 80)
        for arm in (None, "verify", "full"):
            with self.assertRaises(ValueError):
                temporal.read_window(self.root, screen_arm=arm)
        for key, bad in (("showcaseProfile", "cinematic"), ("renderPath", "gpu-driven")):
            with patch.dict(self.study, {key: bad}):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_window(self.root, screen_arm="trace")

    def test_screen_schema_and_verification_partition(self):
        self.make_sampling("verify", 48, "--scene-gi-screen verify")
        stats = self.frames[1]["sceneGI"]
        data = stats["sampling"]
        screen = data["screen"]
        for name in tuple(screen):
            for bad in (False, float(screen[name]), -1, 2**32, None):
                with self.subTest(name=name, bad=bad), patch.dict(screen, {name: bad}), self.assertRaises(ValueError):
                    temporal.validate_scene_sampling(stats, 48, 64)
            with patch.dict(data, screen={k:v for k,v in screen.items() if k != name}), self.assertRaises(ValueError):
                temporal.validate_scene_sampling(stats, 48, 64)
        for changes in (dict(extra=0), dict(attempted=999), dict(proposed=1001, differentNormal=924),
                        dict(reused=1, hardwareFirst=999), dict(hardwareFirst=999), dict(differentTransport=5),
                        dict(eligibleSlots=3), dict(eligibleSlots=0), dict(sceneBlocked=1), dict(sceneBlocked=2)):
            with self.subTest(changes=changes), patch.dict(screen, changes), self.assertRaises(ValueError):
                temporal.validate_scene_sampling(stats, 48, 64)
        for mask in (True, 0, 8, 12, 20, 24, 29, 32, 35, 47, 52, 63, 64.0, 66, 68, 80, 112, 2**32):
            with self.subTest(mask=mask), self.assertRaises(ValueError):
                temporal.validate_sampling_flags(mask)
        for changes in (dict(screen=[]), dict(maskCandidates=1), dict(flags=16)):
            with patch.dict(data, changes), self.assertRaises(ValueError):
                temporal.validate_scene_sampling(stats, 48, 64)
        with patch.dict(data):
            del data["screen"]
            with self.assertRaises(ValueError):
                temporal.validate_scene_sampling(stats, 48, 64)
        with patch.dict(data, flags=4), self.assertRaises(ValueError):
            temporal.validate_scene_sampling(stats, 4, 64)

    def test_screen_reuse_counts_logical_paths_but_physical_shadows(self):
        self.make_sampling("trace", 16, "--scene-gi-screen trace")
        row = self.frames[1]
        stats, gi = row["sceneGI"], row["diffuseGI"]
        screen = stats["sampling"]["screen"]

        def check():
            temporal.validate_scene_counters(stats, gi, row["frameSequence"], "diffuse", 1, sampling_flags=16)

        check()  # 920 physical rays, 20 physical hits, 100 light evaluations.
        for changes in (dict(matched=1), dict(reused=79, hardwareFirst=921), dict(proposed=81)):
            with patch.dict(screen, changes), self.assertRaises(ValueError):
                check()
        for changes in (dict(rays=919), dict(hits=19), dict(rays=63921, hits=63921)):
            with patch.dict(gi, changes), self.assertRaises(ValueError):
                check()
        with patch.dict(gi, rays=63920, hits=63920):
            check()
        with patch.dict(stats, shadowRays=21, lightEvaluations=50), patch.dict(gi, rays=941):
            with self.assertRaises(ValueError):
                check()  # 21 shadow hits cannot come from 20 physical hits.
            stats["shadowVisible"] = 1
            check()
        with patch.dict(stats, shadowRays=3, shadowVisible=1, lightEvaluations=1), \
                patch.dict(gi, rays=923, transmissionSegments=2):
            check()
            gi["transmissionSegments"] = 1
            with self.assertRaisesRegex(ValueError, "Shadow continuation"):
                check()
        screen.update(proposed=1000, reused=1000, hardwareFirst=0)
        gi.update(rays=0, hits=0)
        check()
        with patch.dict(stats, shadowRays=1, shadowVisible=1), self.assertRaises(ValueError):
            check()
        screen.update(proposed=0, reused=0, hardwareFirst=1000, eligibleSlots=0, sceneBlocked=1)
        gi.update(rays=1000, hits=100)
        check()

    def test_confirmed_diffuse_hits_exclude_shadows_and_transmission_separately(self):
        self.make_sampling("verify", 48, "--scene-gi-screen verify")
        row = self.frames[1]
        # Of 80 proposals, 70 match and 9 disagree only after a diffuse hit.
        # The other 21 physical hits can all be transmissive shadow hits.
        row["sceneGI"].update(lightEvaluations=69, shadowRays=22, shadowVisible=1)
        row["diffuseGI"].update(rays=1022, hits=100, transmissionSegments=21)
        self.seal()
        temporal.read_gorge_sampling(self.root, "verify")
        for owner, changes in ((row["sceneGI"], dict(shadowVisible=0)),
                               (row["diffuseGI"], dict(transmissionSegments=22))):
            with self.subTest(changes=changes), patch.dict(owner, changes):
                self.seal()
                with self.assertRaisesRegex(ValueError, "physical"):
                    temporal.read_gorge_sampling(self.root, "verify")

    def test_screen_transmission_is_physical_and_bound_to_final_diagnostics(self):
        self.make_sampling("trace", 16, "--scene-gi-screen trace")
        for owner in (self.diag, self.result, *self.frames):
            owner["sceneGI"]["lightEvaluations"] = 80
        for row in self.frames:
            row["diffuseGI"]["transmissionSegments"] = 20
        self.diag["diffuseGITransmissionSegments"] = 20
        self.seal()
        temporal.read_gorge_sampling(self.root, "trace")
        mid = self.frames[1]
        for owner, name in ((mid["diffuseGI"], "transmissionSegments"), (self.diag, "diffuseGITransmissionSegments")):
            for value in (None, False, 20.0, -1, 21, 2**32):
                with self.subTest(name=name, value=value), patch.dict(owner):
                    if value is None:
                        del owner[name]
                    else:
                        owner[name] = value
                    self.seal()
                    with self.assertRaises(ValueError):
                        temporal.read_gorge_sampling(self.root, "trace")
        for obj, changes in ((mid["sceneGI"], dict(lightEvaluations=81)),
                             (self.diag, dict(diffuseGITransmissionSegments=19))):
            with patch.dict(obj, changes), self.assertRaises(ValueError):
                self.seal()
                temporal.read_gorge_sampling(self.root, "trace")
        with patch.dict(mid["sceneGI"], lightEvaluations=1), patch.dict(mid["diffuseGI"], transmissionSegments=21):
            self.seal()
            with self.assertRaises(ValueError):
                temporal.read_gorge_sampling(self.root, "trace")

    def test_sampling_is_explicit_and_cannot_be_used_as_a_static_or_event_capture(self):
        parent = self.root
        for arm, mask, options in (
                ("full",4,"--scene-gi-mask-audit"), ("compare",13,"--scene-gi-mask compare"),
                ("alpha",5,"--scene-gi-mask alpha --scene-gi-mask-audit"),
                ("shared",6,"--scene-gi-probes --scene-gi-mask-audit"),
                ("both",7,"--scene-gi-mask alpha --scene-gi-probes --scene-gi-mask-audit"),
                ("compare-shared",15,"--scene-gi-mask compare --scene-gi-probes")):
            self.root = parent
            self.make_sampling(arm,mask,options)
            self.assertEqual(temporal.read_gorge_sampling(self.root,arm)[1],self.frames)
            for reader in (temporal.read_window,temporal.read_gorge_event,temporal.read_northline_event,
                           temporal.read_northline_checkpoint):
                with self.assertRaises(ValueError):
                    reader(self.root)
            with self.assertRaises(ValueError):
                temporal.read_gorge_sampling(self.root,"alpha" if arm == "full" else "full")
            for owner in (self.diag,self.result,self.study,self.launch,*self.frames):
                with patch.dict(owner, sceneGISamplingFlags=mask+1):
                    self.seal()
                    with self.assertRaises(ValueError):
                        temporal.read_gorge_sampling(self.root,arm)
            args = self.launch["arguments"]
            for option in (args[:-1],args+["--scene-gi-mask-audit"],args+["--scene-gi-mask","compare"]):
                with patch.dict(self.launch,arguments=option):
                    self.seal()
                    with self.assertRaises(ValueError):
                        temporal.read_gorge_sampling(self.root,arm)
            invalid = list(temporal.GI_PASSES)
            if not mask & 2:
                invalid.insert(1,"DiffuseGIProbeSelection")
            with patch.dict(self.execution,features=[feature(13, invalid),feature(9,[])]):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root,arm)

    def test_sampling_rejects_unbound_dispatches_forged_partitions_and_invalid_work(self):
        self.make_sampling("shared",6,"--scene-gi-probes --scene-gi-mask-audit")
        mid = self.frames[1]
        data = mid["sceneGI"]["sampling"]
        for obj, changes in (
                (self.study,dict(captureTick=901)), (self.study,dict(renderBudgetMiB=512)),
                (self.result["sceneGI"]["sampling"],dict(maskCandidates=124)),
                (self.diag["sceneGI"]["sampling"],dict(maskCandidates=124)),
                (self.diag, dict(diffuseGITransmissionSegments=0)), (mid["diffuseGI"], dict(transmissionSegments=0)),
                (self.frames[0]["sceneGI"],dict(sampling=None)),
                (data,dict(version=True)), (data,dict(flags=4)), (data,dict(samples=2)),
                (data,dict(segmentLimit=32)), (data,dict(tracedReceivers=599)),
                (data,dict(tracedReceivers=62,sharedReceivers=938)),
                (data,dict(fastMaskCandidates=1)), (data,dict(ignoredMaskCandidates=124)),
                (data,dict(maskCandidates=2**32)), (data,dict(fastMaskCandidates=False)),
                (data,dict(extra=1)), (mid["diffuseGI"],dict(rays=599)), (mid["diffuseGI"],dict(rays=701))):
            with self.subTest(changes=changes), patch.dict(obj,changes):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root,"shared")
        expected = self.execution["features"][0]["graphPassNames"]
        for names in ([expected[1],expected[0],*expected[2:]],expected+[expected[1]]):
            with patch.dict(self.execution,features=[feature(13,names),feature(9,[])]):
                self.seal()
                with self.assertRaises(ValueError):
                    temporal.read_gorge_sampling(self.root,"shared")

    def test_sampling_metadata_cannot_leak_into_unmarked_controls(self):
        self.make_scene_window()
        self.reject(self.study,"sceneGISamplingFlags",4)
        self.reject(self.frames[1],"sceneGISamplingFlags",0)
        self.reject(self.frames[0]["sceneGI"],"sampling",{})
        self.reject(self.diag["sceneGI"],"sampling",None)
        self.reject(self.launch,"arguments",self.launch["arguments"]+["--scene-gi-probes"])

    def test_vulkan_history_requires_its_own_native_evidence_and_split_owner(self):
        self.make_history_window()
        self.study.update(backend="vulkan", cookedShaderRoot="C:/Shaders/Vulkan")
        self.report.update(requestedBackend="vulkan", backend="vulkan")
        self.execution.update(backend="vulkan", features=[feature(13, temporal.GI_PASSES), feature(9, [])])
        self.result["diffuseGIFeatureId"] = 13
        for row in self.frames:
            row["diffuseGI"]["featureId"] = 13
        args = self.launch["arguments"]
        args[args.index("--backend")+1] = "vulkan"
        args[args.index("--cooked-shader-root")+1] = self.study["cookedShaderRoot"]
        self.native = dict(schema="RVX.VulkanValidation", schemaVersion=1, validationEnabled=True,
                           messengerCreated=True, coverage="warning-error-through-instance-destruction",
                           messageCount=0, passed=True, available=True, readComplete=True,
                           warningCount=0, errorCount=0, corruptionCount=0)
        self.seal()
        self.assertEqual(temporal.analyze(self.root)["backend"], "vulkan")
        self.reject(self.report, "backend", "dx12")
        self.reject(self.native, "schema", "RVX.DX12DebugQueue")
        self.reject(self.native, "coverage", "render-only")
        self.reject(self.native, "messageCount", 1)
        self.reject(self.frames[0]["diffuseGI"], "featureId", 9)
        self.reject(self.study, "roomGISsr", True)
        self.reject(self.execution, "features", [feature(9, temporal.GI_PASSES)])
        # No legacy Vulkan GI window existed before GI acquired its own ID.
        del self.result["diffuseGIFeatureId"]
        for frame in self.frames:
            del frame["diffuseGI"]["featureId"]
        self.execution["features"] = [feature(9, temporal.GI_PASSES)]
        self.seal()
        with self.assertRaises(ValueError):
            temporal.read_window(self.root)

    def test_history_requires_matching_owners_on_every_frame(self):
        self.make_history_window()
        legacy = self.execution["features"]
        self.reject(legacy[0], "featureId", 13)
        self.reject(legacy[0], "contractCompletedWithoutGraphWork", True)
        self.reject(legacy[0], "graphPassNames", list(reversed(temporal.GI_PASSES)))
        self.reject(self.frames[0]["diffuseGI"], "featureId", 13)
        gi, reflection = feature(13, temporal.GI_PASSES), feature(9, [])
        self.execution["features"] = [gi, reflection]
        self.result["diffuseGIFeatureId"] = 13
        for row in self.frames:
            row["diffuseGI"]["featureId"] = 13
        self.seal()
        self.assertEqual(temporal.read_window(self.root)[1], self.frames)
        self.reject(self.execution, "schemaVersion", 2)
        self.reject(self.execution, "schemaVersion", "13")
        for owner in (gi, reflection):
            self.reject(owner, "diagnostic", "owner failed")
            self.reject(owner, "selectedFallbackFeatureId", 9)
            self.reject(owner, "fallbackForFeatureId", 13)
            self.reject(owner, "selectedFallbackFeatureId", False)
            self.reject(owner["readiness"], "diagnostic", "disabled")
            for name in ("compiled", "hardwareSupported", "implementationSupported",
                         "pipelineReady", "inputsReady", "executed"):
                self.reject(owner["readiness"], name, False)
                self.reject(owner["readiness"], name, 1)
        for wrong in (legacy, [gi], [reflection], [gi, gi, reflection], [gi, reflection, reflection],
                      [gi, reflection, feature(5, ["RayTracedDiffuseGI"])]):
            self.reject(self.execution, "features", wrong)
        for key, value in (("featureId", 9), ("phase", "reflection"), ("selected", False),
                           ("contractCompletedWithoutGraphWork", True), ("executedGraphPassCount", 6),
                           ("graphPassNames", list(reversed(temporal.GI_PASSES)))):
            self.reject(gi, key, value)
        self.reject(reflection, "contractCompletedWithoutGraphWork", False)
        self.reject(self.frames[0]["diffuseGI"], "featureId", 9)
        self.reject(self.frames[1]["diffuseGI"], "executedPasses", list(reversed(temporal.GI_PASSES)))
        self.reject(self.result, "diffuseGIFeatureId", 9)

    def test_layered_and_single_gi_ssr_passes_are_bound_to_their_owners(self):
        stamp = dict(diffuseGIFeatureId=13)
        ssr = ["SSRHiZBase", "SSRHiZReduce", "SSRHiZTrace", "SSRProbeIBLResolve"]
        for layers, gi in ((False, list(temporal.GI_PASSES)), (True, list(temporal.LAYER_PASSES))):
            for screen in (False, True):
                tail = ssr if screen else []
                args = dict(layers=layers, ssr_mips=2 if screen else 0)
                old = [feature(9, gi + tail)]
                new = [feature(13, gi), feature(9, tail)]
                self.assertEqual(temporal.validate_gi_owners(old, {}, **args), gi + tail)
                self.assertEqual(temporal.validate_gi_owners(new, stamp, **args), gi + tail)
                for wrong, record in ((old, stamp), (new, {}), ([feature(9, gi[:-1] + tail)], {}),
                                      ([feature(13, gi), feature(9, gi + tail)], stamp),
                                      ([feature(13, gi + ssr), feature(9, [])], stamp),
                                      ([*new, feature(5, ["SSRHiZTrace"])], stamp),
                                      ([feature(13, gi), feature(9, tail + ["SSRNeutralReflectionInputs"])], stamp)):
                    with self.assertRaises(ValueError):
                        temporal.validate_gi_owners(wrong, record, **args)

    def test_no_gi_window_rejects_false_passthrough_or_displaced_work(self):
        gi = feature(13, [])
        self.execution["features"] = [gi, feature(9, ["SSRHiZBase"])]
        self.seal()
        self.assertEqual(temporal.read_window(self.root)[1], self.frames)
        self.reject(gi, "contractCompletedWithoutGraphWork", False)
        self.reject(gi, "graphPassCount", 1)
        self.reject(self.execution, "features", [gi, feature(9, temporal.GI_PASSES)])

    def test_room_history_window_identifies_diagnostic(self):
        self.make_history_window()
        metrics = temporal.analyze(self.root)
        self.assertEqual(metrics["roomGIView"], "history")
        self.assertEqual(metrics["historyFrames"], 3)
        del self.launch["arguments"][-4:]  # Cinematic defaults to seed 2603 and EV100 1.
        self.seal()
        self.assertEqual(temporal.read_window(self.root)[1], self.frames)
        self.launch["arguments"] += ["--room-gi-seed", "4294967295", "--room-exposure-ev100", "-1.25"]
        self.receipt["deterministicSeed"] = self.result["deterministicSeed"] = 4294967295
        self.study.update(roomGISeed=4294967295, roomExposureEV100=-1.25)
        self.seal()
        self.assertEqual(temporal.analyze(self.root)["roomGISeed"], 4294967295)

    def test_optional_budget_requires_same_launch_frame_and_shutdown_limits(self):
        self.make_history_window()
        limit = 4096 << 20
        for scope in ("workBudget", "shutdownWorkBudget"):
            self.diag[scope] = dict(schemaVersion=1, enabled=True, epoch=1,
                                    limits=dict.fromkeys(("io", "decoded", "queued", "staging", "device"), limit),
                                    peakDevice=384, poolRejections=0, deniedUploads=0,
                                    used=dict(staging=0, resident=0, retiring=0))
        self.diag["workBudget"]["used"]["resident"] = 128
        self.study["renderBudgetMiB"] = 4096
        self.launch["arguments"].extend(["--render-budget-mib", "4096"])
        self.seal()
        self.assertEqual(temporal.analyze(self.root)["renderBudgetMiB"], 4096)
        for invalid in (0, 4097, True, "4096", 2**32):
            self.reject(self.study, "renderBudgetMiB", invalid)
        args = self.launch["arguments"]
        for other in (args[:-2], args[:-1] + ["8"], args + args[-2:]):
            self.reject(self.launch, "arguments", other)
        self.reject(self.diag["workBudget"]["limits"], "device", limit+1)
        self.reject(self.diag["shutdownWorkBudget"]["used"], "retiring", 1)
        self.reject(self.diag["shutdownWorkBudget"], "epoch", 2)
        self.reject(self.diag["workBudget"], "peakDevice", limit+1)
        self.reject(self.diag["workBudget"], "poolRejections", 1)
        del self.study["renderBudgetMiB"]
        self.seal()
        with self.assertRaises(ValueError):
            temporal.read_window(self.root)

    def test_history_timeout_matches_powershell_launch_metadata(self):
        self.make_history_window()
        args = self.launch["arguments"]
        index = args.index("--ready-timeout-ms") + 1
        self.assertEqual(temporal.read_window(self.root)[1], self.frames)
        self.reject(self.launch, "readyTimeoutMs", 1)
        for invalid in (True, 0, 1, 120000.0, "120000.0", None):
            forged = args.copy()
            forged[index] = invalid
            self.reject(self.launch, "arguments", forged)

    def test_room_history_binds_shader_root_frame_limit_and_actual_execution(self):
        self.make_history_window()
        args = self.launch["arguments"]
        for key, wrong in (("--cooked-shader-root", "C:/Other"),
                           ("--ready-max-frames", "5"), ("--ready-timeout-ms", 0)):
            offset = args.index(key)
            self.reject(self.launch, "arguments", args[:offset] + args[offset + 2:])
            changed = args.copy()
            changed[offset + 1] = wrong
            self.reject(self.launch, "arguments", changed)
        exposure = args.index("--room-exposure-ev100") + 1
        for invalid in ("+1", "0_1", " 1", "1 "):
            forged = args.copy()
            forged[exposure] = invalid
            self.reject(self.launch, "arguments", forged)
        self.reject(self.diag, "instancingRequestedMode", "Disabled")
        self.reject(self.execution["postProcess"], "exposureMode", "histogram-auto")
        self.reject(self.execution["postProcess"], "exposureExecuted", False)
        for key, value in (("hits", 101), ("hits", 2**32), ("rays", 2**32)):
            self.reject(self.frames[0]["diffuseGI"], key, value)

    def test_room_history_resealed_frame_evidence(self):
        self.make_history_window()
        self.reject(self.frames[0], "diffuseGI", None)
        gi = self.frames[1]["diffuseGI"]
        passes = gi["executedPasses"]
        for key, value in (("view", "raw"), ("requested", 1), ("completed", False),
                           ("frameSequence", 42), ("historyFrameSequence", 44),
                           ("historySampled", False), ("historyCommitted", False),
                           ("rays", True), ("hits", 0), ("invalidSamples", 1), ("failureMask", 1),
                           ("reflectedRays", 1), ("executedPasses", passes[:-1]),
                           ("executedPasses", passes + passes[:1])):
            self.reject(gi, key, value)

    def test_room_history_resealed_launch_and_mode(self):
        self.reject(self.frames[1], "diffuseGI", {})
        self.reject(self.launch, "arguments", self.launch["arguments"] + ["--room-gi-view", "history"])
        self.make_history_window()
        self.reject(self.study, "roomGIView", "beauty")
        self.reject(self.study, "roomGI", False)
        self.reject(self.result, "roomGI", False)
        args = self.launch["arguments"]
        for forged in ([a for a in args if a != "--room-gi"], args + ["--room-gi-ssr"],
                       args + ["--room-gi-view", "history"], args + ["--instancing", "disabled"],
                       args + ["--exposure-qualification-probe"], args + ["--benchmark"],
                       ["raw" if a == "history" else a for a in args],
                       ["18" if a == "2603" else a for a in args],
                       ["2" if a == "1" else a for a in args]):
            self.reject(self.launch, "arguments", forged)

    def test_room_history_resealed_final_report(self):
        self.make_history_window()
        for key, value in (("diffuseGIHits", 69), ("diffuseGIRays", 101),
                           ("diffuseGIHistoryFrameSequence", 43), ("diffuseGIHistoryCommitted", 1),
                           ("litReflectionRays", 1)):
            self.reject(self.diag, key, value)
        self.reject(self.report, "resourceDiagnostics", [])
        feature = self.execution["features"][0]
        self.reject(feature, "executedGraphPassCount", 6)
        self.reject(feature["readiness"], "executed", False)
        self.reject(feature, "graphPassNames", feature["graphPassNames"][:-1] + ["SSRTrace"])

    def test_batch_receipts_are_required_throughout_the_window(self):
        self.study["deferredInstancing"] = True
        self.launch["arguments"].append("--deferred-instancing")
        for frame in self.frames:
            frame["deferredInstancing"] = dict(requested=True, frameSequence=frame["frameSequence"],
                preflightSucceeded=True, batches=1, plannedBatches=1, plannedPackets=4,
                executedPackets=4, fallbackBatches=0, instances=4, draws=3)
        self.diag["deferredInstancing"] = self.frames[-1]["deferredInstancing"].copy()
        self.result["deferredInstancing"] = self.diag["deferredInstancing"].copy()
        self.seal()
        self.assertEqual(temporal.read_window(self.root)[1], self.frames)
        for key, value in (("frameSequence", 42), ("fallbackBatches", 1), ("executedPackets", 3),
                           ("draws", 4), ("preflightSucceeded", 1), ("batches", 2)):
            self.reject(self.frames[1]["deferredInstancing"], key, value)
        self.reject(self.diag["deferredInstancing"], "draws", 2)
        self.reject(self.study, "deferredInstancing", False)

    def test_indirect_window_tracks_startup_tier_without_inventing_draws(self):
        self.study["renderPath"] = "gpu-driven"
        self.report["requestedRenderPath"] = self.report["actualRenderPath"] = "gpu-driven"
        args = self.launch["arguments"]
        args[args.index("--render-path")+1] = "gpu-driven"
        for i, row in enumerate(self.frames):
            tier = "GPUResidentScene" if i else "IndirectGrouped"
            row["submission"] = dict(executedTier=tier, selectedTier=tier, tierFallbackReason="None",
                directOpaqueDraws=0, indirectOpaqueBatches=2, indirectSourcePackets=4)
            row["opaqueDraws"] = None
        self.result["submission"] = dict(tier="GPUResidentScene", directOpaqueDraws=0,
            indirectOpaqueBatches=2, indirectOpaquePackets=4, executedOpaqueDraws=None)
        self.diag.update(renderPolicySelectedTier="GPUResidentScene", renderPolicyTierFallbackReason="None",
                         renderPolicyExecutedTier="GPUResidentScene", gpuDrivenOpaqueDirectDrawCount=0,
                         gpuDrivenOpaqueIndirectBatchCount=2, gpuDrivenOpaqueSubmittedSourcePacketCount=4,
                         opaqueExecutedDrawCountAvailable=False, opaqueExecutedDrawCount=0)
        self.seal()
        self.assertEqual(temporal.analyze(self.root)["executedTiers"],
                         ["IndirectGrouped", "GPUResidentScene", "GPUResidentScene"])
        self.reject(self.frames[1]["submission"], "directOpaqueDraws", 1)
        self.reject(self.frames[0]["submission"], "executedTier", "Direct")
        self.reject(self.frames[0]["submission"], "selectedTier", "GPUResidentScene")
        self.reject(self.frames[1]["submission"], "tierFallbackReason", "PlannedFallback")
        self.reject(self.frames[0]["submission"], "indirectOpaqueBatches", 0)
        self.reject(self.frames[1], "opaqueDraws", 0)
        self.reject(self.frames[1], "opaqueDraws", 3)
        self.reject(self.result["submission"], "tier", "IndirectGrouped")
        self.reject(self.result["submission"], "executedOpaqueDraws", 0)
        self.reject(self.diag, "opaqueExecutedDrawCount", 2)
        self.reject(self.diag, "opaqueExecutedDrawCountAvailable", True)

    def test_thresholds_are_strict_and_roi_uses_adjacent_frame_pairs(self):
        samples = np.zeros((3, 32, 96), np.uint8)
        samples[2, :, 64:] = 65
        samples[1, 0, :3] = [16, 17, 64]
        metrics = temporal.measure(samples)
        self.assertEqual(metrics["anyStepAbove16"], 1026)
        self.assertEqual(metrics["anyStepAbove64"], 1024)
        self.assertEqual(metrics["hotspots"][0]["x"], 64)
        self.assertEqual(metrics["hotspots"][0]["maxPair"], 1)
        self.assertEqual(temporal.measure(np.zeros_like(samples))["hotspots"], [])

    def test_resealed_invalid_boolean_and_number_types(self):
        for key in ("historySampled", "historyCommitted", "stationaryRasterCoverage", "taaExecuted",
                    "iblExecuted", "aoExecuted", "aoConsumed", "fallbackUsed"):
            self.reject(self.frames[0], key, int(self.frames[0][key]))
        for key, value in (("requestId", True), ("cameraIdentity", True), ("sourceSceneRevision", 0),
                           ("visibleObjects", -1), ("jitterX", False), ("jitterY", float("nan")),
                           ("jitterX", .51), ("executedObjectIdHash", 2**64), ("historyResetReasons", False)):
            self.reject(self.frames[0], key, value)
        self.reject(self.native, "passed", 1)
        self.reject(self.native, "errorCount", False)
        self.reject(self.diag, "nativeValidationWarningCount", 1)
        self.reject(self.execution, "presented", "true")
        self.reject(self.report, "pass", 1)
        self.reject(self.study, "schemaVersion", True)
        self.reject(self.window, "schemaVersion", 1.0)

    def test_reset_only_on_first_frame_and_stationary_coverage_requires_history(self):
        self.reject(self.frames[0], "historyResetReasons", 1)
        self.reject(self.frames[1], "historyCommitted", False)
        self.reject(self.frames[1], "historySampled", False)
        self.frames[0].update(historySampled=False, historyResetReasons=1)
        self.seal()
        with self.assertRaises(ValueError):
            temporal.read_window(self.root)
        self.frames[0]["stationaryRasterCoverage"] = False
        self.seal()
        self.assertEqual(temporal.analyze(self.root)["historyFrames"], 2)
        self.reject(self.frames[0], "historyResetReasons", 1 << 12)
        self.reject(self.post, "historyAbandoned", True)
        self.reject(self.post, "currentJitterPixels", [0, 0])

    def test_camera_motion_cannot_be_hidden_by_dropping_study_flag(self):
        self.reject(self.study, "showcaseTour", True)
        self.reject(self.report, "showcaseTour", True)
        self.reject(self.study, "view", "walkthrough")
        self.reject(self.launch, "arguments", self.launch["arguments"] + ["--showcase-tour"])
        self.reject(self.launch, "arguments", self.launch["arguments"] + ["--view", "street"])
        for row in self.frames:
            row["stationaryRasterCoverage"] = False
        self.seal()
        self.assertEqual(temporal.analyze(self.root)["stationaryCoverageFrames"], 0)

    def test_resealed_identity_and_receipt_substitutions(self):
        for key in ("requestId", "frameSequence", "surfaceGeneration", "cameraIdentity",
                    "configurationRevision", "sceneRuntimeId", "temporalEpoch", "tick", "sourceSceneRevision"):
            self.reject(self.frames[1], key, self.frames[1][key] + 1)
        self.reject(self.frames[0], "image", "../other.ppm")
        self.reject(self.execution["frameIdentity"], "sceneRevision", 4)
        self.reject(self.execution["viewIdentity"], "cameraEntityPacked", 7)
        self.reject(self.receipt, "captureSurfaceGeneration", 3)
        self.reject(self.report, "submittedFrameSequence", 43)
        self.reject(self.native, "schema", "RVX.VulkanValidation")
        self.reject(self.result, "runId", "different")
        self.reject(self.study, "executableSha256", "F" * 64)
        self.reject(self.diag, "opaqueExecutedDrawCount", 2)

    def test_wrong_hash_even_if_valid_image_or_json(self):
        for suffix in ("-native.json", "-window.json", ".json", ".ppm"):
            with self.subTest(suffix=suffix):
                file = self.root / (self.stem + suffix)
                old = file.read_bytes()
                file.write_bytes(old + b" ")
                with self.assertRaises(ValueError):
                    temporal.read_window(self.root)
                file.write_bytes(old)
        self.reject(self.result, "imageSha256", "0" * 64)
        self.reject(self.result, "catalogSha256", "bad")
        self.reject(self.frames[0], "imageSha256", "g" * 64)

    def test_rehashed_malformed_ppm_and_truncated_window(self):
        file = self.root / self.frames[0]["image"]
        old = file.read_bytes()
        for bad in (old[:-1], old + b"x", b"P3" + old[2:], old.replace(b"96 64", b"64 96", 1),
                    old.replace(b"255", b"127", 1)):
            file.write_bytes(bad)
            self.reject(self.frames[0], "imageSha256", hashlib.sha256(bad).hexdigest())
        file.write_bytes(old)
        self.reject(self.window, "frames", self.frames[:-1])
        self.seal()
        (self.root / "study.json").write_text('{"runId": "x", "runId":"y"}', encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "Duplicate"):
            temporal.read_window(self.root)


if __name__ == "__main__":
    unittest.main()

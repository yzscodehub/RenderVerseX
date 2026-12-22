"""Temporal capture validation uses only synthetic artifacts in a temporary directory."""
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
        self.execution = dict(available=True, graphComposed=True, executionSucceeded=True,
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
        for suffix, field, obj in (("-native", "nativeSha256", self.native),
                                   ("-window", "windowSha256", self.window),
                                   ("", "reportSha256", self.report), ("-launch", None, self.launch)):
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

    def make_history_window(self):
        self.make_window("authored-living-room", "cinematic", "hero")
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
        self.execution["features"] = [dict(phase="reflection", selected=True, fallbackUsed=False,
            readiness=dict(executed=True), graphPassCount=7, executedGraphPassCount=7,
            graphPassNames=passes)]
        self.seal()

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

"""In-memory controls for the independent native 4K Hero verifier."""
from copy import deepcopy
from pathlib import Path
import unittest
from unittest.mock import patch

import numpy as np

import cinematic_uhd as audit
import test_scene_transport as source


RUN = "example-uhd-dx12"
HERO = dict(executableSha256="F"*64, sourceCommit="c"*40)


def study():
    items = [dict(scene=name, pipeline="deferred", runId=RUN+"-"+name+"-deferred", roomGI=False, deterministicSeed=1,
                  report="sample", catalog="catalog", diffuseGIFeatureId=13, sceneGIRequest="lit", sceneGISamples=2,
                  sceneGI={}, presentedFrameSequence=250, screenSpaceReflections=False, submission={},
                  **dict.fromkeys(audit.PINS, "a"*64)) for name in audit.SCENES]
    return dict(schema="RVX.RealSceneStudy", schemaVersion=1, runId=RUN, backend="dx12", probe="none",
                **HERO, width=3840, height=2160, sceneGI="lit", sceneGISamples=2,
                captureTick=120, showcaseProfile="cinematic", shortDiagnostic=False, roomGI=False,
                roomGIView="beauty", roomGISeed=None, roomExposureEV100=None, visualApproval=False, note="",
                cookedShaderRoot="shaders", shaders=[], shaderFixtureSha256="a"*64, results=items,
                preset="win_x64_release", configuration="Release", renderPath="direct", view="hero")


def lighting(name="bistro-showcase"):
    d, item, _, _, _, seq, lights = source.counters_for(name, "lit", 2)
    return d, item, name, seq, lights


def report():
    d, item, name, _, lights = lighting()
    item.update(scene=name, runId=RUN+"-"+name+"-deferred", screenSpaceReflections=False, roomGI=False,
                presentedFrameSequence=240, deterministicSeed=77,
                submission=dict(tier="Direct", directOpaqueDraws=2113, indirectOpaqueBatches=0,
                                indirectOpaquePackets=0, executedOpaqueDraws=2113))
    d.update(diffuseGIFrameSequence=240, diffuseGIHistoryFrameSequence=240,
             completedPresentedFrameSequence=240, renderSceneFrameSequence=240, engineRequiredSceneFrameSequence=240,
             engineRequiredSceneRevision=5, activeCameraIdentity=1, renderPolicyExecutedTier="Direct",
             renderPolicySelectedTier="Direct", renderPolicyTierFallbackReason="None", renderPolicyExecutionStatus="Completed",
             renderPolicyReportFrameSequence=240, opaqueExecutionCompleted=True, opaqueExecutedDrawCountAvailable=True,
             opaqueExecutedDrawCount=2113, gpuDrivenOpaqueDirectDrawCount=2113, gpuDrivenEnabled=False,
             gpuDrivenOpaqueIndirectBatchCount=0, gpuDrivenOpaqueSubmittedSourcePacketCount=0, textureIBLEnabled=True,
             visibleObjectCount=2421, nativeValidationEnabled=True, nativeValidationAvailable=True,
             nativeValidationReadComplete=True, nativeValidationWarningCount=0, nativeValidationErrorCount=0,
             nativeValidationCorruptionCount=0, materialUsedFallback=False, presentedMaterialBindingsAvailable=True,
             presentedMaterialBindingsOverflow=False, opaqueMaterialBindingsAvailable=True, opaqueMaterialBindingCount=2113,
             opaqueInstancingFallbackBatchCount=0, transparentMaterialBindingCount=308,
             presentedMaterialBindings=[dict(materialSlot=1, frameSequence=240, presentationSequence=240, fallbackUsed=False)],
             **dict.fromkeys(audit.history.NO_LOSS, 0),
             **dict.fromkeys((*audit.history.STAGED, *audit.history.EXECUTED), 308))
    flags = dict(historyAvailableBefore=True, historySampled=True, historyCandidateProduced=True, historyCommitted=True,
                 historyAbandoned=False, historyResetReasons=0, fallbackUsed=False)
    post = dict(**flags, taaExecuted=True, exposureExecuted=True, exposureStateContentHash=17, taaExposureStateHash=17,
                toneMapExposureStateHash=17, antiAliasingMode="taa", exposureMode="manual-ev100", exposureRequested=True,
                exposurePipelineReady=True, exposureInputsReady=True, exposureAdaptationPassCount=1,
                exposureHistogramPassCount=0, bloomExposureStateHash=17, bloomPassCount=1, taaPassCount=1,
                toneMappingPassCount=1, colorGradingPassCount=1, fxaaPassCount=0, finalOutputFormat="bgra8-unorm",
                inputColorDomain="scene-linear-hdr", storedOutputColorDomain="display-encoded-ldr",
                hdrInputReady=True, encodedOutputReady=True, exposureHistoryAvailableBefore=True,
                exposureHistorySampled=True, exposureHistoryCandidateProduced=True, exposureHistoryCommitted=True,
                exposureHistoryAbandoned=False, exposureHistoryResetReasons=0)
    ao = dict(**flags, executed=True, lightingConsumerExecuted=True, outputPublished=True, aoFieldContentHash=8,
              lightingAOFieldContentHash=8, viewProjectionMotionObserved=False)
    live = dict(receiptFrameSequence=240, presentedFrameAligned=True, executionReceiptSucceeded=True,
                frameFeatureSequence=240, lastPresentedFrameSequence=240, mainView=True, sceneRuntimeId=2,
                subViewIndex=0, cameraEntityPacked=1)
    d.update(postProcessActualExecution=dict(post, **live), ambientOcclusionActualExecution=dict(ao, **live))
    exe = source.graph(False)[0]
    post_steps = ["ExposureAdaptation", "TAAResolve", "BloomExtract", "BloomDownsample1", "BloomDownsample2",
                  "BloomCompositePyramid", "ToneMapping", "ColorGrading"]
    post_owner, = (r for r in exe["features"] if r["featureId"] == 2)
    post_owner.update(graphPassNames=post_steps, graphPassCount=len(post_steps), executedGraphPassCount=len(post_steps))
    transparency, = (r for r in exe["features"] if r["featureId"] == 11)
    transparency.update(contractCompletedWithoutGraphWork=False, graphPassCount=1, executedGraphPassCount=1,
                        graphPassNames=["TransparentSortedAndAdditive"])
    exe.update(backend="dx12", profileHash=43, build=dict(sourceCommit=HERO["sourceCommit"], preset="win_x64_release"),
               frameIdentity=dict(frameSequence=240, sceneRevision=5, configurationRevision=6, surfaceGeneration=1),
               viewIdentity=dict(role="main", subViewIndex=0, sceneRuntimeId=2, cameraEntityPacked=1),
               deferredOpaque=dict(available=True, status="completed", executedPacketCount=2113, plannedPacketCount=2200),
               postProcess=post, ambientOcclusion=ao, lighting=lights)
    view = dict(satisfied=True, captureTick=120, captureCarryingFrameSequence=240, cameraBookmarkId="hero",
                requestedPipeline="deferred", observedPipeline="deferred", quality="high", fixedTimeNumerator=1,
                fixedTimeDenominator=60, manifestContentSha256="m", deterministicSeed=77, captureSceneRevision=5,
                captureConfigurationRevision=6, captureSurfaceGeneration=1, captureSceneRuntimeId=2,
                captureCameraEntityPacked=1, renderExecutionReceipt=exe)
    sample = dict(schemaId="RVX.SampleReport", validationRunId=item["runId"], sampleName=name,
                  showcaseProfile="cinematic", requestedBackend="dx12", backend="dx12", width=3840, height=2160,
                  quality="high", renderPath="direct", requestedRenderPath="direct", actualRenderPath="direct",
                  submittedFrameSequence=240, presentedFrameSequence=240, assetId="bistro-v1", assetLoaded=True,
                  diagnostics=True, unsupportedFeatures=[], fallbackReasons=[], visualContractReceipt=view,
                  renderDiagnostics=d, readiness=dict(waitRequested=True, ready=True, minimumFrames=120, maximumFrames=2400),
                  **{"pass": True})
    reference = dict(bindingCount=1, fixedTime=dict(deterministicSeed=77), work=d["sceneGI"].copy(), profileHash=43,
                     passes={"2": post_steps.copy()})
    return sample, item, "dx12", reference, HERO["sourceCommit"], "m"


class UHDTests(unittest.TestCase):
    def test_banded_gallery_deadlines_are_scoped_to_registered_uhd_runs(self):
        for prefix in audit.scene.BANDED_GALLERIES:
            for api in audit.scene.APIS:
                for role in ("pair", "spp1", "spp4"):
                    run = f"{prefix}-uhd-{role}-{api}"
                    self.assertEqual(audit.launch_deadline("rainfall-gorge", run, api), 1200000)
                    self.assertIn("-ReadyTimeoutMs 1200000", audit.command(run, api, True))
                    with self.assertRaises(ValueError):
                        audit.command(run, api, False)
                    self.assertEqual(audit.launch_deadline("rainfall-gorge", run+"-retry", api), 120000)
                for role in ("history", "capture-cinematic", "capture-realtime"):
                    run = f"{prefix}-{role}-{api}"
                    self.assertEqual(audit.launch_deadline("rainfall-gorge", run, api), 120000)
                self.assertEqual(audit.pair_study(prefix, api), f"{prefix}-uhd-pair-{api}")

    def test_registered_command_and_evidence_are_both_pinned(self):
        path = audit.scene.CAPTURES/RUN/"study.json"
        expected = path.relative_to(audit.scene.ROOT).as_posix()
        cmd = audit.command(RUN, "dx12", True)
        task = dict(id=RUN, expectedArtifact=expected, command=cmd, required=True)
        pin = audit.digest(b"{}")
        evidence = dict(verificationId=RUN, result="passed", exitCode=0, command=cmd, artifact=expected,
                        artifactSha256=pin)
        ledger = dict(features=[dict(id="gfx-24", verification=[task], evidence=[evidence])])
        with patch.object(audit, "checked_bytes", return_value=b"{}") as read:
            self.assertEqual(audit.registered(ledger, RUN, path, cmd), ({}, pin))
            read.assert_called_once_with(path, pin)
            for row, key, bad in ((task, "required", False), (task, "command", cmd+" -SceneGIGather"),
                                  (evidence, "command", cmd.replace("3840", "2560")),
                                  (evidence, "result", "failed"), (evidence, "artifact", "other.json")):
                with patch.dict(row, {key: bad}), self.assertRaises(ValueError):
                    audit.registered(ledger, RUN, path, cmd)

    def test_archive_and_installed_files_must_all_match(self):
        host = audit.scene.EXE.relative_to(audit.scene.BUILD).as_posix()
        files = dict.fromkeys([host]+[str(i) for i in range(352)], audit.digest(b"same"))
        archive = dict(prefix="example", schema="RVX.SceneTransportCostInputs.v1", files=files)
        with patch.object(audit, "registered", return_value=(archive, "pin")), \
             patch.object(audit.cost, "inputs", side_effect=lambda root: [root/key for key in files]), \
             patch.object(audit, "checked_bytes", return_value=b"same") as read:
            self.assertEqual(audit.product("example", {})["inputCount"], 353)
            for changed in (audit.scene.BUILD/host, audit.BATCH/"example-inputs"/"351"):
                read.side_effect = lambda p: b"changed" if p == changed else b"same"
                with self.assertRaises(ValueError):
                    audit.product("example", {})
            files.pop("351")
            with self.assertRaises(ValueError):
                audit.product("example", {})

    def test_independent_coverage_and_native_comparison(self):
        rows = [dict(scene=name, backend=api, runId=api+name, reportSha256=api+name, launchSha256=api+name,
                     imageSha256=name) for api in audit.scene.APIS for name in audit.SCENES]
        self.assertEqual(len(audit.coverage(rows)), 8)
        for key in ("scene", "launchSha256", "runId", "reportSha256", "imageSha256"):
            with patch.dict(rows[1], {key: rows[0][key]}), self.assertRaises(ValueError):
                audit.coverage(rows)
        for bad in (rows[:-1], rows+rows[:1]):
            with self.assertRaises(ValueError):
                audit.coverage(bad)
        frame = dict(mode="lit", tick=120, samples=2, profile="cinematic", profileHash=7, fixedTime={}, assets={},
                     screen=False, passes={}, bindingCount=20, exposureMode="manual-ev100", finalOutputFormat="bgra8-unorm",
                     image="image.ppm", work=dict.fromkeys((*audit.scene.GI, *audit.scene.WORK, *audit.scene.LIGHTS,
                                                            *audit.scene.TABLES, "lightContentKey", "litReflections"), 1))
        dx, vk = (dict(frame, **rows[i]) for i in (0, 4))
        a = np.zeros((2, 3), np.uint8)
        b = a.copy()
        b[1, 2] = 2
        with patch.object(audit, "checked_bytes", return_value=b""), patch.object(audit, "pixels", side_effect=[a, b]):
            self.assertEqual(audit.compare(dx, vk)["rgb8"]["differentPixels"], 1)
        for key in ("profileHash", "screen", "passes", "assets"):
            with patch.dict(vk, {key: "other"}), self.assertRaises(ValueError):
                audit.compare(dx, vk)

    def test_exact_study_matrix_and_no_overrides(self):
        good = study()
        audit.check_study(good, RUN, "dx12", HERO)
        for key, value in (("width", 2560), ("height", 1440), ("backend", "vulkan"), ("sceneGISamples", 1),
                           ("sceneGI", "diffuse"), ("sceneGISamplingFlags", 0), ("renderBudgetMiB", 512),
                           ("showcaseTour", False), ("captureWindow", 1), ("shortDiagnostic", True),
                           ("view", "walkthrough"), ("executableSha256", "a"*64), ("captureTick", 119)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.check_study(dict(good, **{key: value}), RUN, "dx12", HERO)
        entries = good["results"]
        for bad in (entries[:3], entries[::-1], entries[:3]+entries[:1], entries[:3]+[dict(entries[3], windowSha256="x")]):
            with self.assertRaises(ValueError):
                audit.check_study(dict(good, results=bad), RUN, "dx12", HERO)

    def test_exact_launch_and_timeout(self):
        name = "rainfall-gorge"
        stem = Path("captures")/(name+"-deferred")
        args = ["--sample", name, "--backend", "dx12", "--cooked-shader-root", "shaders", "--pipeline", "deferred",
                "--render-path", "direct", "--quality", "high", "--view", "hero", "--smoke", "--frames", "120",
                "--capture-tick", "120", "--fixed-delta", "0.0166666666666667", "--wait-ready", "--ready-timeout-ms",
                120000, "--ready-max-frames", "2400", "--width", "3840", "--height", "2160", "--screenshot",
                str(stem)+".ppm", "--report", str(stem)+".json", "--diagnostics", "--validation", "--showcase-profile",
                "cinematic", "--scene-gi", "lit", "--scene-gi-samples", "2", "--borderless-window"]
        launch = dict(runId=RUN+"-"+stem.name, executableSha256="x", readyTimeoutMs=120000, processElapsedMs=500,
                      exitCode=0, arguments=args)

        def check(value):
            audit.check_launch(value, name, RUN, stem.parent, Path("shaders"), "x", "dx12")

        check(launch)
        for bad in (dict(launch, exitCode=1), dict(launch, readyTimeoutMs=1), dict(launch, arguments=args[:-1]),
                    dict(launch, arguments=args+["--scene-gi-gather"]), dict(launch, sceneGISamplingFlags=0),
                    dict(launch, arguments=["2560" if a == "3840" else a for a in args])):
            with self.assertRaises(ValueError):
                check(bad)

    def test_extent_requires_all_real_surfaces(self):
        lines = ["WindowSubsystem initialized: 3840x2160", "Vulkan SwapChain created: 3840x2160, 3 buffers",
                 "RenderContext: Created swap chain 3840x2160", "SceneRenderer: Created depth buffer 3840x2160"]
        audit.check_extent("\n".join(lines), "vulkan")
        for i in range(4):
            for extra in ([], [lines[i].replace("3840", "2560")]):
                with self.assertRaises(ValueError):
                    audit.check_extent("\n".join(lines[:i]+lines[i+1:]+extra), "vulkan")

    def test_native_pixels_and_area_reduction(self):
        data = bytearray(audit.HEADER)+bytearray(audit.PIXELS*3)
        with self.assertRaises(ValueError):
            audit.pixels(data)
        data[len(audit.HEADER)] = 90
        data[-1] = 180
        image = audit.pixels(data)
        small = audit.reduce_rgb8(image)
        self.assertEqual(small.shape, (2560*1440, 3))
        self.assertEqual(small[0].tolist(), [40, 0, 0])
        self.assertEqual(small[-1].tolist(), [0, 0, 80])
        self.assertEqual(int(small.sum()), 120)
        for raw in (data[:-1], data+b"x", audit.matrix.HEADER+data[len(audit.HEADER):]):
            with self.assertRaises(ValueError):
                audit.pixels(raw)

    def test_full_density_lit_includes_native_4k_receivers_only_in_this_reader(self):
        d, item, name, seq, plan = lighting()
        n = 3840*2160
        for row in (d, item):
            row["sceneGI"].update(receivers=n, shadowRays=1, shadowVisible=1, lightEvaluations=1)
        d.update(diffuseGIRays=n*4+1, diffuseGIHits=n*4, litReflectionRays=n*2)
        actual = audit.counters(d, item, name, seq, plan)
        self.assertEqual(actual["diffuseDirections"], 2*n)
        self.assertEqual(actual["segmentLimit"], 64)
        self.assertEqual(audit.scene.PIXELS, 2560*1440)
        with self.assertRaises(ValueError):
            audit.scene.counters(d, item, name, "lit", 2, seq, plan)
        for row in (d, item):
            row["sceneGI"]["receivers"] += 1
        with self.assertRaises(ValueError):
            audit.counters(d, item, name, seq, plan)

    def test_all_scenes_reject_false_or_impossible_transport(self):
        for name in audit.SCENES:
            audit.counters(*lighting(name))
        for key, value in (("litReflectionRays", 0), ("litReflectionRays", 1400), ("diffuseGIRays", 0xffffffff+1),
                           ("sceneGISamples", True), ("sceneGISamplingFlags", 1), ("diffuseGIHits", 1),
                           ("diffuseGIHistorySampled", False), ("diffuseGIFrameSequence", 90)):
            args = lighting()
            args[0][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.counters(*args)
        for key, value in (("tablesReused", False), ("materials", 42), ("sampling", {}), ("shadowTruncated", 1),
                           ("shadowVisible", 0), ("lightEvaluations", 720), ("textures", 3), ("pointCount", 0)):
            args = lighting()
            for row in args[:2]:
                row["sceneGI"][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.counters(*args)

    @patch.object(audit.history, "draw_identity", return_value={})
    def test_hero_frame_rejects_camera_material_exposure_and_reflection_substitution(self, _):
        valid = report()
        self.assertEqual(audit.verify_report(*valid)["frame"], 240)
        for field, key, value in (("sample", "width", 2560), ("sample", "fallbackReasons", ["failure"]),
                ("view", "cameraBookmarkId", "play"), ("view", "captureCameraEntityPacked", 3),
                ("view", "manifestContentSha256", "bad"), ("item", "screenSpaceReflections", True),
                ("d", "presentedSSRTrace", {}), ("d", "materialUsedFallback", True),
                ("d", "opaqueMaterialBindingCount", 1), ("d", "nativeValidationWarningCount", 1),
                ("post", "exposureStateContentHash", 100), ("post", "bloomExposureStateHash", 19),
                ("ao", "viewProjectionMotionObserved", True), ("mat", "frameSequence", 1),
                ("mat", "fallbackUsed", True), ("ref", "profileHash", 99), ("ref", "bindingCount", 3),
                ("ref", "passes", {"2": ["ExposureAdaptation", "TAAResolve", "ToneMapping", "ColorGrading"]})):
            args = deepcopy(valid)
            sample, item, _, ref, _, _ = args
            view, d = sample["visualContractReceipt"], sample["renderDiagnostics"]
            table = dict(sample=sample, view=view, d=d, item=item, ref=ref, mat=d["presentedMaterialBindings"][0],
                         post=d["postProcessActualExecution"], ao=d["ambientOcclusionActualExecution"])
            table[field][key] = value
            with self.subTest(field=field, key=key), self.assertRaises(ValueError):
                audit.verify_report(*args)

    def test_scene_specific_bloom_passes_and_exposure_identity(self):
        sample, _, _, reference, _, _ = report()
        exe = sample["visualContractReceipt"]["renderExecutionReceipt"]
        d = sample["renderDiagnostics"]
        enabled = reference["passes"]["2"]
        disabled = ["ExposureAdaptation", "TAAResolve", "ToneMapping", "ColorGrading"]
        for name in audit.SCENES:
            room = name == "authored-living-room"
            passes, opposite = (disabled, enabled) if room else (enabled, disabled)
            count, exposure = (0, 0) if room else (1, 17)

            def set_bloom(n, value):
                for row in (exe["postProcess"], d["postProcessActualExecution"]):
                    row.update(bloomPassCount=n, bloomExposureStateHash=value)

            set_bloom(count, exposure)
            self.assertEqual(audit.presentation(exe, d, 240, name, passes), 17)
            for steps in (opposite, passes[:-1], passes+["BloomExtract"]):
                with self.subTest(scene=name, steps=steps), self.assertRaises(ValueError):
                    audit.presentation(exe, d, 240, name, steps)
            for n, value in ((1-count, exposure), (count, 17 if room else 0), (count, 18)):
                set_bloom(n, value)
                with self.subTest(scene=name, count=n, exposure=value), self.assertRaises(ValueError):
                    audit.presentation(exe, d, 240, name, passes)


if __name__ == "__main__":
    unittest.main()

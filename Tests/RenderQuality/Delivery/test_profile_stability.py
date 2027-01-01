"""Synthetic controls only. No input archive, GPU, subprocess or installed scene is needed."""
from copy import deepcopy
import json
from pathlib import Path
import unittest

import numpy as np

import profile_stability as check
import test_cinematic_uhd as source


def fixture(spp=4):
    sample, item, api, ref, commit, manifest = source.report()
    sample.update(schemaVersion=36)
    d = sample["renderDiagnostics"]
    d.update(renderSceneRequiredRevision=5, renderPolicyRequestAvailable=True, renderPolicyPlanAvailable=True,
             renderPolicyReportAvailable=True, renderPolicyRequestFrameSequence=240, renderPolicyPlanFrameSequence=240,
             renderPolicyRequestedMode="ForceDisabled", gpuDrivenRequestedMode="ForceDisabled",
             gpuDrivenOpaqueIndirectSubmitted=False, opaqueMaterialFallbackBindingCount=0,
             transparentMaterialFallbackBindingCount=0, temporalEpoch=5,
             transparentAvailable=True, transparentOrderValid=True, transparentPresentedFrameAligned=True,
             transparentPreflightFailed=False, transparentExecutionFailed=False, transparentFrameFeatureSequence=240,
             transparentReceiptFrameSequence=240, transparentLastPresentedFrameSequence=240,
             renderSceneLightStateHash=3, opaqueInstancingExecutedPacketCount=2113, directionalShadowDrawCount=12,
             localShadowCasterDrawCount=14, transparentOrderHash=5, transparentMaterialTextureFlags=1,
             transparentPriorityBucketCount=2, transparentThinTransmissionDrawCount=0, transparentAlphaBlendDrawCount=308,
             transparentAdditiveDrawCount=0, transparentPremultipliedDrawCount=0,
             transparentReactiveMaskWriteDrawCount=0, directOpaqueRasterTranscript=dict(available=False))
    d["presentedMaterialBindings"][0].update(materialGeneration=1, descriptorContentKey=7, descriptorRevision=9,
        parameterLayoutHash=88, contentRevision=55, featureMask=1, textureEntryCount=0, shadingModel=0,
        surfacePathEligibility="DeferredOpaque")
    d["sceneGISamples"] = item["sceneGISamples"] = spp
    exe = sample["visualContractReceipt"]["renderExecutionReceipt"]
    ref["passes"] = {str(r["featureId"]):r["graphPassNames"] for r in exe["features"]}
    return sample, item, ref, api, commit, manifest, spp, check.UHD


def history():
    report, item, *_ = fixture(2)
    item["imageSha256"] = "b"*64
    rows = []
    for i, tick in enumerate(check.TICKS):
        seq = 233+i
        name = "bistro-showcase-deferred" + (f"-frame-{tick}" if tick != 120 else "") + ".ppm"
        rows.append(dict(tick=tick, requestId=i+1, frameSequence=seq, image=name, imageSha256="b"*64,
            sceneGIRequest="lit", sceneGISamples=2, historyCommitted=True, historySampled=True,
            historyResetReasons=0, temporalEpoch=5, taaExecuted=True, aoExecuted=True, aoConsumed=True,
            iblExecuted=True, fallbackUsed=False, surfaceGeneration=1, configurationRevision=6, cameraIdentity=1,
            sceneRuntimeId=2, visibleObjects=2421, opaqueDraws=2113, transparentDraws=308,
            shadowDraws=12, localShadowDraws=14, transparentOrderHash=5, drawPlanHash=6,
            stationaryRasterCoverage=False, sourceSceneRevision=5, jitterX=0.125, jitterY=-0.25, executedObjectIdHash=3,
            sceneGI=item["sceneGI"].copy(), diffuseGI=dict(frameSequence=seq, historyFrameSequence=seq,
                historySampled=True, historyCommitted=True, rays=1500, hits=1400, reflectedRays=500)))
    return dict(schema="RVX.TemporalCaptureWindow", schemaVersion=1, width=2560, height=1440, frames=rows), report, item


class StabilityTests(unittest.TestCase):
    def test_rgb_masks_strip_edges_and_unbiased_sign(self):
        reference = np.zeros((130, 3, 3), np.uint8)
        reference[128:] = 255
        observed = reference.copy()
        observed[0,0] = 9
        observed[128] = 0
        result = check.measure(reference, observed)
        self.assertEqual(result["all"]["differentPixels"], 4)
        self.assertEqual(result["all"]["over8"], 4)
        self.assertEqual(result["bright"]["pixels"], 6)
        self.assertEqual(result["dark"]["pixels"], 384)
        self.assertEqual(result["detail"]["pixels"], 3)
        self.assertEqual(result["detail"]["meanAbsRGB"], 255)
        self.assertEqual(result["detail"]["signedLumaBias"], -255)
        self.assertAlmostEqual(result["all"]["meanAbsRGB"], (9+3*255)/390)
        self.assertEqual(result["all"]["p99MaxChannel"], 9)
        self.assertEqual(result["all"]["p95MaxChannel"], 0)
        self.assertEqual(result["all"]["maxChannel"], 255)
        json.dumps(result, allow_nan=False)

    def test_empty_masks_and_mask_boundaries(self):
        a = np.array([[[63]*3, [64]*3, [191]*3, [192]*3]], np.uint8)
        result = check.measure(a, a)
        self.assertEqual([result[k]["pixels"] for k in check.REGIONS], [4, 1, 1, 1])
        self.assertEqual(result["all"]["maxChannel"], 0)
        self.assertIsNone(check.measure(a[:, :1], a[:, :1])["bright"]["meanAbsRGB"])
        for b in (a.astype(np.float32), a[:,:2], a[:,:,0]):
            with self.assertRaises(ValueError):
                check.measure(a, b)

    def test_uhd_physical_segment_ceiling_and_counter_types(self):
        _, item, *_ = fixture()
        stats = item["sceneGI"]
        for spp, ceiling in ((1,64), (2,64), (4,32)):
            self.assertEqual(check.path_work("bistro-showcase", stats, 1500, 1400, 500, spp, check.UHD)["segmentLimit"],
                             ceiling)
        for bad in (True, 3, 8):
            with self.assertRaises(ValueError):
                check.path_work("bistro-showcase", stats, 1500, 1400, 500, bad, check.UHD)
        for altered in (dict(shadowTruncated=1), dict(tablesReused=False), dict(litReflections=False),
                        dict(receivers=8294401), dict(materials=True), dict(shadowVisible=41)):
            with self.assertRaises(ValueError):
                check.path_work("bistro-showcase", dict(stats, **altered), 1500, 1400, 500, 4, check.UHD)
        # 150 receivers * 4 spp * 32 plus all visibility segments is 19,240.
        with self.assertRaises(ValueError):
            check.path_work("bistro-showcase", stats, 19741, 19700, 500, 4, check.UHD)

    def test_actual_uhd_owner_material_and_spp(self):
        for spp in (1, 2, 4):
            record = check.final_receipt(*fixture(spp))
            self.assertEqual(record["work"]["diffuseDirections"], 150*spp)
        for field, value in (("sceneGISamples", 1), ("diffuseGICompleted", False),
                             ("renderPolicyExecutedTier", "IndirectGrouped"), ("renderPolicyPlanFrameSequence", 239),
                             ("litReflectionRays", 0), ("nativeValidationWarningCount", 1),
                             ("sceneGISamplingFlags", 1), ("renderSceneRequiredRevision", 6)):
            args = fixture()
            args[0]["renderDiagnostics"][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                check.final_receipt(*args)
        args = fixture()
        args[0]["renderDiagnostics"]["presentedMaterialBindings"][0]["fallbackUsed"] = True
        with self.assertRaises(ValueError):
            check.final_receipt(*args)
        args = fixture()
        args[0]["visualContractReceipt"]["renderExecutionReceipt"]["postProcess"]["toneMapExposureStateHash"] = 8
        with self.assertRaises(ValueError):
            check.final_receipt(*args)

    def test_ordered_four_scene_inventory(self):
        study = source.study()
        for entry in study["results"]:
            entry.update(windowSha256="a"*64)
        study.update(captureWindow=8, width=2560, height=1440)
        def verify(doc):
            check.study_contract(doc, source.RUN, "dx12", source.HERO, 2, True)
        verify(study)
        for change in (dict(captureWindow=7), dict(sceneGISamples=1), dict(results=study["results"][::-1]),
                       dict(results=study["results"][:3]), dict(showcaseTour=True), dict(view="street")):
            with self.assertRaises(ValueError):
                verify(dict(study, **change))
        self.assertTrue(check.command("x", "dx12", 2, True).endswith("-SceneGISamples 2 -CaptureWindow 8"))
        self.assertTrue(check.command("x", "vulkan", 4, False).endswith("-SceneGISamples 4"))

    def test_hero_window_presentation_and_capture_ids(self):
        window, sample, item = history()
        self.assertEqual(len(check.window_rows(window, sample, item)), 8)
        for key, bad in (("requestId", 1), ("tick", 120), ("cameraIdentity", 4), ("frameSequence", 240),
                         ("sourceSceneRevision", 4), ("historySampled", False), ("historyResetReasons", 1),
                         ("temporalEpoch", 0), ("image", "../aliased.ppm"), ("opaqueDraws", 0),
                         ("sceneGIAdaptiveMode", "observe"), ("sceneGISamples", 1), ("aoConsumed", False)):
            wrong = deepcopy(window)
            wrong["frames"][3][key] = bad
            with self.subTest(key=key), self.assertRaises(ValueError):
                check.window_rows(wrong, sample, item)
        with self.assertRaises(ValueError):
            check.window_rows(window, sample, dict(item, imageSha256="c"*64))

    def test_no_instrumented_queue_or_duplicate_declaration(self):
        text = "Command queues created (Graphics, Compute, Copy)\nFrameSynchronizer initialized with 2 frames"
        self.assertEqual(check.queue_config(text,"dx12"), "Graphics, Compute, Copy")
        for bad in (text+" RVX_Q56_HOST", text+" RVX_SCENE_GI_GRAPHICS_ONLY", text+text, ""):
            with self.assertRaises(ValueError):
                check.queue_config(bad, "dx12")
        with self.assertRaises(ValueError):
            check.queue_config(text, "vulkan")

    def test_sample_count_and_window_in_native_arguments(self):
        study = source.study()
        item = study["results"][0]
        root = Path("captures")
        stem = root/"bistro-showcase-deferred"
        args = ["--sample", "bistro-showcase", "--backend", "dx12", "--cooked-shader-root", "shaders",
                "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", "hero",
                "--smoke", "--frames", "120", "--capture-tick", "120", "--fixed-delta", "0.0166666666666667",
                "--wait-ready", "--ready-timeout-ms", 1200000, "--ready-max-frames", "2400",
                "--width", "3840", "--height", "2160", "--screenshot", str(stem)+".ppm",
                "--report", str(stem)+".json", "--diagnostics", "--validation", "--showcase-profile", "cinematic",
                "--scene-gi", "lit", "--scene-gi-samples", "4", "--borderless-window"]
        launch = dict(runId=item["runId"], executableSha256=study["executableSha256"], readyTimeoutMs=1200000,
                      processElapsedMs=500, exitCode=0, arguments=args)
        study.update(sceneGISamples=4)
        check.verify_launch(launch, study, item, root, Path("shaders"))
        for bad in (args+["--scene-gi-graphics-only"], args[:-2]+["2", "--borderless-window"], args[:-1]):
            with self.assertRaises(ValueError):
                check.verify_launch(dict(launch, arguments=bad), study, item, root, Path("shaders"))
        study.update(captureWindow=8, width=2560, height=1440, sceneGISamples=2)
        args[args.index("3840")] = "2560"
        args[args.index("2160")] = "1440"
        args[-2] = "2"
        with self.assertRaises(ValueError):
            check.verify_launch(launch, study, item, root, Path("shaders"))
        args[-1:-1] = ["--capture-window", "8"]
        check.verify_launch(launch, study, item, root, Path("shaders"))

    def test_endpoint_disagreement_is_not_hidden_or_a_noise_threshold(self):
        record = check.final_receipt(*fixture())
        record.update(scene="bistro-showcase", backend="dx12", queueCreation="queues", extent=list(check.UHD),
                      runId="one", imageSha256="a"*64)
        other = deepcopy(record)
        other["runId"] = "two"
        other["materials"]["contentRevisions"] = [12]
        other["frameExposureIdentity"] += 1
        a = np.zeros((2,2,3), np.uint8)
        b = a.copy()
        b[0,0] = 1
        with self.assertRaises(ValueError):
            check.comparison(record, other, a, b)
        other["imageSha256"] = "b"*64
        result = check.comparison(record, other, a, b)
        self.assertFalse(result["rgb8Exact"])
        self.assertTrue(result["controls"]["matched"])
        self.assertFalse(result["controls"]["contentRevisionsExact"])
        self.assertFalse(result["controls"]["frameExposureIdentityExact"])
        other["materials"]["orderedContentSha256"] = "c"*64
        self.assertFalse(check.controls(record,other)["matched"])

    def test_all_launches_have_separate_identities_and_exact_roles(self):
        result = dict(cases={})
        def entry(label, spp, extent):
            run = name+"-"+api+"-"+label
            return dict(scene=name, backend=api, queueCreation=api, runId=run, launchSha256=run+"-launch",
                        reportSha256=run+"-report", imageSha256=run+"-image", spp=spp, extent=list(extent))
        def pair(a, b):
            return dict(reference=a["runId"], observed=b["runId"], referenceSha256=a["imageSha256"],
                        observedSha256=b["imageSha256"], rgb8Exact=False, controls=dict(matched=True))
        for api in check.scene.APIS:
            for name in check.uhd.SCENES:
                one = entry("single", 2, check.QHD)
                other = entry("history", 2, check.QHD)
                other["frames"] = [dict(tick=t) for t in check.TICKS]
                samples = {str(s):entry(str(s),s,check.UHD) for s in (1,2,4)}
                study = dict(samples=samples, relativeTo4spp={k:pair(samples["4"], samples[k]) for k in ("1","2")})
                sequence = dict(run=other, endpoint=pair(one, other),
                                adjacent=[dict(before=t,after=t+1) for t in check.TICKS[:-1]])
                result["cases"][name+"-"+api] = dict(independentQHD=one, history=sequence, uhd=study)
        check.seal(result)
        self.assertTrue(result["evidenceComplete"] and result["numericEvidenceValid"])
        self.assertFalse(result["endpointExact"])
        self.assertEqual(len(result["endpointMismatches"]), 8)
        for key in ("launchSha256","reportSha256","runId","spp","extent"):
            broken = deepcopy(result)
            selected = next(iter(broken["cases"].values()))
            selected["uhd"]["samples"]["4"][key] = selected["independentQHD"][key]
            with self.subTest(key=key), self.assertRaises(ValueError):
                check.seal(broken)
        sequence["adjacent"].pop()
        with self.assertRaises(ValueError):
            check.seal(result)

    def test_four_spp_reference_is_common_and_deltas_have_a_sign(self):
        row = check.final_receipt(*fixture())
        row.update(scene="bistro-showcase", backend="dx12", queueCreation="queues", extent=list(check.UHD))
        images = {k:np.full((2,2,3), v, np.uint8) for k,v in ((1,20), (2,13), (4,10))}
        records = {k:dict(row, runId=str(k), imageSha256=str(k)*64) for k in images}
        item = check.sensitivity(records, images)
        self.assertEqual(item["relativeTo4spp"]["1"]["reference"], "4")
        self.assertEqual(item["meanAbsRGB2Minus1Against4"]["all"], -7)
        self.assertIsNone(item["meanAbsRGB2Minus1Against4"]["bright"])


class LobeTests(unittest.TestCase):
    RUN = "gallery56b-uhd-spp4-dx12"
    MAXIMUM = 4246732800

    @staticmethod
    def work():
        return dict(diffuseGIRays=1500, diffuseGIHits=1400, litReflectionRays=500,
                    shadowRays=40, segmentLimit=64)

    @staticmethod
    def row(**changes):
        values = dict(frame=240, width=3840, height=2160, spp=4, limit=64, maximum=4246732800,
                      rays=1500, hits=1400, reflected=500, shadows=40, pathMax=18, shadowMax=3)
        values.update(changes)
        return values

    @staticmethod
    def line(**changes):
        values = LobeTests.row(**changes)
        return "[12:34:56] [RENDER] [info] RVX_GI_LOBE_BOUNDS "+" ".join(f"{k}={v}" for k,v in values.items())

    def test_uint32_total_and_both_overlapping_lobe_partitions(self):
        bound = self.MAXIMUM
        self.assertEqual(check.LOBE_MAXIMUM, bound)
        for args in ((bound, bound, bound, bound), (bound+1, bound, 1, 1),
                     (0xffffffff, 0xffffff00, 2200000000, 2200000000)):
            check.check_lobes(*args)
        for bad in ((0x100000000, 1, 1000000000, 1000000000), (100, 101, 1, 1), (100, 90, 101, 1),
                    (100, 90, 1, 101), (bound+1, 1, bound+1, 1), (bound+1, 1, 1, bound+1),
                    (bound+2, 1, 1, 2), (bound+2, 1, 2, 1), (11, 7, -1, 2), (11, 7, True, 2)):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                check.check_lobes(*bad)

    def test_exact_new_role_only_and_preserved_actual_receiver_limit(self):
        _, item, *_ = fixture()
        stats = item["sceneGI"]
        args = "bistro-showcase", stats, 19741, 19700, 500, 4, check.UHD
        for api in check.scene.APIS:
            run = f"gallery56b-uhd-spp4-{api}"
            self.assertEqual(check.path_work(*args, run=run)["segmentLimit"], 64)
            with self.assertRaises(ValueError):
                check.path_work(*args[:-2], 2, check.QHD, run=run)
        for run in (None, "gallery56-uhd-spp4-dx12", self.RUN+"-retry", "gallery56b-uhd-spp1-vulkan"):
            with self.assertRaises(ValueError):
                check.path_work(*args, run=run)
        # 150*4*64 + 40 visibility segments is still the per-lobe ceiling here.
        with self.assertRaises(ValueError):
            check.path_work("bistro-showcase", stats, 38941, 38900, 500, 4, check.UHD, run=self.RUN)
        current = fixture()
        with self.assertRaises(ValueError):
            check.final_receipt(*current, run=self.RUN)
        current[0]["validationRunId"] = current[1]["runId"] = self.RUN+"-bistro-showcase-deferred"
        self.assertEqual(check.final_receipt(*current, run=self.RUN)["work"]["segmentLimit"], 64)
        self.assertEqual(check.final_receipt(*fixture())["work"]["segmentLimit"], 32)

    def test_out_of_order_readbacks_bind_only_the_terminal_frame(self):
        a, b = self.line(frame=235, pathMax=64, rays=1511), self.line(frame=239, shadowMax=40, hits=1399)
        proof = check.lobe_bounds("\n".join([b, self.line(), a]), self.RUN, 240, self.work())
        self.assertEqual([r["frame"] for r in proof["observations"]], [235, 239, 240])
        self.assertEqual(proof["terminal"], self.row())
        for text in ("", a, self.line()+"\n"+self.line(), "\n".join([a, self.line(), a]),
                     self.line()+"\n"+self.line(frame=241, pathMax=33), self.line()+"\n"+self.line(frame=239)):
            with self.assertRaises(ValueError):
                check.lobe_bounds(text, self.RUN, 240, self.work())
        no_shadow = check.lobe_bounds(self.line(shadows=0, shadowMax=0), self.RUN, 240, dict(self.work(), shadowRays=0))
        self.assertEqual(no_shadow["terminal"]["shadowMax"], 0)

    def test_invalid_earlier_record_and_wrong_terminal_counters(self):
        for key, value in (("width", 2560), ("height", 1440), ("spp", 2), ("maximum", 4246732799),
                           ("limit", 32), ("pathMax", 65), ("shadowMax", 65), ("shadowMax", 41),
                           ("shadowMax", 0), ("pathMax", 0), ("rays", 2**32), ("hits", 1501),
                           ("shadows", 1501), ("reflected", 1501), ("frame", 0)):
            earlier = dict(frame=235, pathMax=35)
            earlier[key] = value
            with self.subTest(field=key, value=value), self.assertRaises(ValueError):
                check.lobe_bounds(self.line()+"\n"+self.line(**earlier), self.RUN, 240, self.work())
        for key, value in (("rays", 1501), ("hits", 1401), ("reflected", 501), ("shadows", 41)):
            with self.subTest(field=key), self.assertRaises(ValueError):
                check.lobe_bounds(self.line(**{key:value}), self.RUN, 240, self.work())
        with self.assertRaises(ValueError):
            check.lobe_bounds(self.line(), self.RUN, 240, dict(self.work(), segmentLimit=32))

    def test_bad_encoding_alert_disagreement_and_unexpected_sampling_controls(self):
        valid = self.line()
        alert = "Scene GI paths: frame=237, limit=64, longest=40, shadowLongest=3, unresolved=0, endpointStops=0"
        previous = self.line(frame=237, pathMax=40)
        check.lobe_bounds("\n".join((alert, previous, valid)), self.RUN, 240, self.work())
        for bad in (valid+" extra=1", valid.replace("hits=1400", "hits=1.4e3"), valid.split(" shadowMax=")[0],
                    valid.replace("rays=1500", "rays=True"), valid.replace("spp=4", "spp=-4"),
                    alert+"\n"+valid, "\n".join((alert, previous.replace("pathMax=40", "pathMax=39"), valid))):
            with self.assertRaises(ValueError):
                check.lobe_bounds(bad, self.RUN, 240, self.work())
        for run in ("gallery56-uhd-spp4-dx12", "gallery56b-uhd-pair-dx12", "gallery56b-history-dx12",
                    "gallery56b-capture-cinematic-vulkan", "gallery56b-uhd-spp1-vulkan"):
            self.assertIsNone(check.lobe_bounds("", run, 240, self.work()))
            with self.assertRaises(ValueError):
                check.lobe_bounds(valid, run, 240, self.work())

    def test_gallery_deadlines_and_receipts(self):
        self.assertEqual(check.gallery_identity.hero_name("gallery56b"), "gallery56b-hero-r2")
        for api in check.scene.APIS:
            for role, spp in (("pair",2), ("spp1",1), ("spp4",4)):
                run = f"gallery56b-uhd-{role}-{api}"
                expected = f"-SceneGI lit -ReadyTimeoutMs 1200000 -SceneGISamples {spp}"
                self.assertTrue(check.command(run, api, spp, False).endswith(expected))
                for name in check.uhd.SCENES:
                    self.assertEqual(check.uhd.launch_deadline(name, run, api), 1200000)
            for name in check.uhd.SCENES:
                self.assertEqual(check.uhd.launch_deadline(name, f"gallery56b-history-{api}", api),
                                 1200000 if name == "bistro-showcase" else 120000)
        proof = check.lobe_bounds(self.line(), self.RUN, 240, self.work())
        row = dict(runId=self.RUN+"-bistro-showcase-deferred", backend="dx12", scene="bistro-showcase",
                   frame=240, work=self.work(), lobeBounds=proof)
        check.seal_role("4", row)
        for bad in (dict(row, runId=row["runId"].replace("gallery56b", "gallery56")), dict(row, frame=241),
                    dict(row, lobeBounds=dict(proof, terminal=self.row(hits=1399))),
                    dict(row, lobeBounds=dict(proof, observations=[]))):
            with self.assertRaises(ValueError):
                check.seal_role("4", bad)
        del row["lobeBounds"]
        with self.assertRaises(ValueError):
            check.seal_role("4", row)

    def test_all_forty_launches_belong_to_the_new_host_generation(self):
        for prefix in check.scene.REPAIRED_GALLERIES:
            with self.subTest(prefix=prefix):
                self.assert_one_generation(prefix)

    def assert_one_generation(self, prefix):
        result = dict(prefix=prefix, cases={})
        def pair(a, b):
            return dict(reference=a["runId"], observed=b["runId"], referenceSha256=a["imageSha256"],
                        observedSha256=b["imageSha256"], rgb8Exact=False, controls=dict(matched=True))
        for api in check.scene.APIS:
            for name in check.uhd.SCENES:
                def frame(label, spp, extent):
                    study = f"{prefix}-{label}-{api}"
                    run = f"{study}-{name}-deferred"
                    row = dict(runId=run, frame=240, queueCreation=api, scene=name, backend=api, spp=spp,
                               extent=list(extent), work=dict(self.work(),receivers=150))
                    for field in ("imageSha256", "launchSha256", "reportSha256", "logSha256"):
                        row[field] = check.digest((run+field).encode())
                    if spp == 4:
                        row["lobeBounds"] = check.lobe_bounds(self.line(), study, 240, row["work"])
                    if study in check.BAND_RUNS:
                        row["traceBands"] = check.trace_bands(BandTests.line(), study, 240, row["work"])
                        row["graphControlSha256"] = "a"*64
                    return row
                single = frame("capture-cinematic", 2, check.QHD)
                repeated = frame("history", 2, check.QHD)
                repeated["frames"] = [dict(tick=t) for t in check.TICKS]
                samples = {"1":frame("uhd-spp1", 1, check.UHD), "2":frame("uhd-pair", 2, check.UHD),
                           "4":frame("uhd-spp4", 4, check.UHD)}
                window = dict(run=repeated, endpoint=pair(single, repeated),
                              adjacent=[dict(before=t, after=t+1) for t in check.TICKS[:-1]])
                uhd = dict(samples=samples, relativeTo4spp={k:pair(samples["4"], samples[k]) for k in ("1","2")})
                result["cases"][name+"-"+api] = dict(independentQHD=single, history=window, uhd=uhd)
        check.seal(result)
        self.assertEqual((result["launchCount"], result["lobeEndpoints"], result["lobeObservations"]), (40, 8, 8))
        self.assertEqual(result.get("bandEndpoints"), 4 if prefix in check.scene.BANDED_GALLERIES else None)
        self.assertFalse(result["endpointExact"])
        for role in ("1", "2", "4"):
            bad = deepcopy(result)
            record = bad["cases"]["bistro-showcase-dx12"]["uhd"]["samples"][role]
            record["runId"] = record["runId"].replace(prefix, "gallery56")
            with self.assertRaises(ValueError):
                check.seal(bad)
        samples["1"]["lobeBounds"] = samples["4"]["lobeBounds"]
        with self.assertRaises(ValueError):
            check.seal(result)


class BandTests(unittest.TestCase):
    @staticmethod
    def line(**changes):
        row = dict(frame=240, width=3840, height=2160, spp=4, count=8, mask=255, rows=2160, pixels=8294400)
        row.update(changes)
        return "[12:34:56] [RENDER] [info] "+check.scene.BAND_TAG+" "+" ".join(f"{k}={v}" for k,v in row.items())

    def test_bind_exact_terminal_frame_and_full_coverage(self):
        work = dict(LobeTests.work(), receivers=150)
        result = check.trace_bands(self.line(), check.BAND_RUN, 240, work)
        self.assertEqual(result, dict(frame=240, width=3840, height=2160, spp=4, count=8,
                                      mask=255, rows=2160, pixels=8294400))
        check.lobe_bounds(LobeTests.line(), check.BAND_RUN, 240, work)
        for changed in (dict(frame=239), dict(mask=254), dict(count=9), dict(rows=2159),
                        dict(width=2560), dict(height=1440), dict(spp=2), dict(pixels=8294399)):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                check.trace_bands(self.line(**changed), check.BAND_RUN, 240, work)
        for text in ("", self.line()+" extra=1", self.line()+"\n"+self.line(), self.line(frame="0240")):
            with self.assertRaises(ValueError):
                check.trace_bands(text, check.BAND_RUN, 240, work)
        for changed in (dict(receivers=0), dict(receivers=8294401), dict(segmentLimit=32),
                        dict(diffuseGIRays=1099, litReflectionRays=500)):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                check.trace_bands(self.line(), check.BAND_RUN, 240, dict(work,**changed))

    def test_other_roles_reject_telemetry(self):
        for run in ("gallery56-uhd-spp4-vulkan", "gallery56b-uhd-spp4-vulkan", "gallery56c-uhd-spp4-dx12",
                    "gallery56c-uhd-pair-vulkan", "gallery56c-history-vulkan", check.BAND_RUN+"-retry",
                    "gallery56d-uhd-spp4-dx12", "gallery56d-uhd-pair-vulkan", "gallery56d-uhd-spp4-vulkan-retry"):
            self.assertIsNone(check.trace_bands("", run, 240, {}))
            with self.subTest(run=run), self.assertRaises(ValueError):
                check.trace_bands(self.line(), run, 240, {})

    def test_recovered_gallery_and_diagnostics_bind_distinct_roles(self):
        work = dict(LobeTests.work(),receivers=150)
        self.assertEqual(check.trace_bands(self.line(),"gallery56d-uhd-spp4-vulkan",240,work)["mask"],255)
        self.assertEqual(check.trace_bands(self.line(),"vk56d-bistro-repeat1",240,work)["mask"],255)
        _,item,*_ = fixture()
        args = item["sceneGI"],1500,1400,500,4,check.UHD
        self.assertEqual(check.path_work("bistro-showcase",*args,run="vk56d-bistro-repeat1")["segmentLimit"],64)
        with self.assertRaisesRegex(ValueError,"Wrong recovery scene"):
            check.path_work("bistro-showcase",*args,run="vk56d-gorge-repeat1")
        qhd = dict(frame=240,width=2560,height=1440,spp=8,count=8,mask=255,rows=1440,pixels=3686400)
        check.check_bands(qhd,240,dict(work,receivers=100),extent=check.QHD,spp=8)
        with self.assertRaises(ValueError):
            check.check_bands(qhd,240,work)
        with self.assertRaises(ValueError):
            check.check_bands(dict(qhd,rows=1439),240,dict(work,receivers=100),extent=check.QHD,spp=8)

    def test_banded_capture_retains_executed_graph_and_verifies_the_hero_graph(self):
        sample, item, reference, _, commit, manifest, spp, extent = fixture()
        run = check.BAND_RUN
        item["runId"] = sample["validationRunId"] = run+"-bistro-showcase-deferred"
        sample.update(backend="vulkan", requestedBackend="vulkan")
        exe = sample["visualContractReceipt"]["renderExecutionReceipt"]
        exe["backend"] = "vulkan"
        owner = next(row for row in exe["features"] if row["featureId"] == 13)
        ordinary = check.final_receipt(sample, item, reference, "vulkan", commit, manifest, spp, extent)
        names = check.scene.gi_passes(banded=True)
        owner.update(graphPassNames=names, graphPassCount=len(names), executedGraphPassCount=len(names))
        args = (sample, item, reference, "vulkan", commit, manifest, spp, extent)
        evidence = check.final_receipt(*args, run=run)
        rows = {r["featureId"]:r["graphPassNames"] for r in exe["features"]}
        self.assertEqual(evidence["graphSha256"], check.material.fingerprint(rows))
        self.assertEqual(evidence["graphControlSha256"],
                         check.material.fingerprint({int(k):v for k,v in reference["passes"].items()}))
        self.assertEqual(evidence["work"]["segmentLimit"], 64)
        for row in (evidence, ordinary):
            row.update(scene="bistro-showcase", backend="vulkan", queueCreation="vulkan", extent=list(extent))
        evidence["traceBands"] = check.trace_bands(self.line(), run, evidence["frame"], evidence["work"])
        compared = check.controls(evidence, ordinary)
        self.assertTrue(compared["matched"])
        self.assertFalse(compared["executionGraphExact"])
        ordinary["graphSha256"] = "wrong"
        self.assertIn("graphSha256", check.controls(evidence, ordinary)["differences"])
        # A different pass or count in the ordinary reference stays an error.
        reference["passes"]["4"] += ["unexpected work"]
        with self.assertRaises(ValueError):
            check.final_receipt(*args, run=run)


if __name__ == "__main__":
    unittest.main()

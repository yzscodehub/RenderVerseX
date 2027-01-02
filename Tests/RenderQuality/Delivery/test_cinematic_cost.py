"""Small in-memory counterexamples for Cinematic process and clock evidence."""
from copy import deepcopy
from datetime import datetime, timedelta, timezone
from pathlib import Path
import unittest
from unittest.mock import patch

import cinematic_cost as audit
import test_cinematic_uhd as captures


NAME = "authored-living-room"
LABEL = "example-cost-qhd-room-dx12"
DEVICE = audit.matrix.GPU+"|32.0.16.2147"


def summary():
    rows = []
    for i in range(1, 5):
        rows.append(dict(scene=NAME, pair=i, backend="dx12", pipeline="deferred", renderPath="direct", executedTier="Direct",
            finalIndirectOpaqueBatches=0, device=DEVICE, camera=audit.matrix.camera_for(NAME, False), measuredTickRange=[61, 360],
            artifacts=f"{NAME}-pair-{i}-dx12", launchSha256="", reportSha256="", assessmentSha256="", frameSeriesSha256="",
            timings={}, finalVisibleObjects=65, finalOpaqueDraws=62, finalGpuSceneAllocationBytes=1024,
            finalGpuSceneUploadBytes=0, meetsBudget=None, sceneGI={}, evidenceSha256={}))
    return dict(schema="RVX.ShowcasePerformance", **audit.matrix.COMMON, runId=LABEL, sourceCommit="a"*40,
        executableSha256="b"*64, showcaseProfile="cinematic", pipeline="deferred", backends=["dx12"],
        motion=False, prepareAhead=False, cameras={NAME: audit.matrix.camera_for(NAME, False)}, extent=[2560, 1440],
        warmupFrames=60, measuredFrames=300, measuredTickRange=[61, 360], sampleScope="", pairs=4, traceSetup=False,
        workerObservation="", deferredInstancing=False, evaluatesRealtimeBudget=False, presentClock=audit.TAILS.CLOCK,
        memoryScope="", frameBudgetMs=None, minimumFps=None, runs=rows, errors=[], shaderHashes={"dx12": []},
        shaderInventoryHashes={"dx12": ""}, catalogs={NAME: {}}, shaderFixtureSha256={"dx12": ""},
        sceneGI="lit", sceneGISamples=2, sceneGIDiagnosticReadbackBytesPerFrame=128, sceneGIScope="", passed=True)


def constant(number, count=300):
    return dict(count=count, mean=number, p95=number, max=number)


def timing(memory=True):
    s = summary()
    r = s["runs"][0]
    rows = []
    work = dict(visibleObjects=65, opaqueDraws=62, directionalShadowDraws=0, localShadowDraws=0,
                gpuSceneAllocationBytes=1024, gpuSceneUploadBytes=0)
    for i in range(300):
        start = (65500+i*400) % 65536
        row = dict(tick=i+61, sourceFrameSequence=i+83, presentIntervalNs=(10_000_000+i*100_000),
                   memoryQuerySupported=memory, cpuNs=dict.fromkeys(audit.TAILS.CPU_PHASES, 1000000),
                   gpu=dict(timestampFrequency=100000, timestampValidBits=16, completionValue=i+1,
                            startTimestamp=start, endTimestamp=(start+300) % 65536,
                            elapsedTimestampTicks=300, terminalCriticalPathMs=3.),
                   submission=dict(selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                                   directOpaqueDraws=62, indirectOpaqueBatches=0, indirectSourcePackets=0),
                   work=work.copy())
        if memory and (83+i) % 30 == 0:
            row["deviceLocalMemory"] = dict(queryNs=1000, budgetBytes=20000, usageBytes=10000+(i+83)//30)
        rows.append(row)
    total = 7_485_000_000
    r["timings"] = dict(work={k: constant(v) for k, v in work.items()}, memoryQuerySupported=memory,
        memoryQueryMs=constant(.001, 10) if memory else None,
        deviceLocalUsageBytes=dict(count=10, mean=10007.5, p95=10012, max=10012) if memory else None,
        deviceLocalBudgetBytes=constant(20000, 10) if memory else None,
        presentReturnIntervalMs=dict(count=300, mean=24.95, p95=38.4, p99=39.6, max=39.9),
        totalPresentIntervalNs=total, p95PresentIntervalNs=38400000, p99PresentIntervalNs=39600000,
        overRealtimeBudgetFrames=233, meanFps=300e9/total, cpuAcceptedMs=constant(1.),
        cpuPhaseMs={k: constant(1.) for k in audit.TAILS.CPU_PHASES},
        gpuTerminalCriticalPathMs=constant(3.), firstMeasuredFrame=83, lastMeasuredFrame=382)
    return s, r, "case", rows


def all_records():
    records, intervals = [], []
    for size in audit.SIZES:
        for api in audit.scene.APIS:
            for name in audit.NAMES.values():
                for pair in range(1, 5):
                    i = len(records)
                    start = datetime(2026, 1, 1, tzinfo=timezone.utc)+timedelta(seconds=3*i)
                    end = start+timedelta(seconds=2)
                    intervals.append((start, end))
                    records.append(dict(runId=str(i), processStartedAtUtc=start.isoformat(), processExitedAtUtc=end.isoformat(),
                        size=size, backend=api, scene=name, pair=pair, evidenceSha256=dict.fromkeys(audit.cost.FILES, str(i)),
                        timings=dict(gpuTimestampSha256=str(i), memoryQueryCount=10, memoryQuerySupported=True,
                                     sampledPeakDeviceLocalUsageBytes=1000+i, meanFps=22., presentMs=dict(p95=40., p99=50.),
                                     gpuTerminalCriticalPathMs=dict(mean=43., p95=49.))))
    return records, intervals


class CostTests(unittest.TestCase):
    def test_static_cinematic_roles_and_command(self):
        s = summary()
        audit.check_summary(s, LABEL, "qhd", NAME, "dx12")
        command = audit.command(LABEL, "qhd", NAME, "dx12")
        self.assertTrue(command.endswith("-SceneGI lit -SceneGISamples 2"))
        self.assertEqual(audit.command(LABEL, "uhd", NAME, "dx12"), command+" -CinematicUHD")
        for key, value in (("sceneGIBudgetPolicy", "dx12-hard-vulkan-reference-v1"), ("minimumFps", 60),
                ("frameBudgetMs", 16.67), ("evaluatesRealtimeBudget", True), ("sceneGISamples", True),
                ("sceneGI", "diffuse"), ("sceneGISamplingFlags", 0), ("extent", [3840, 2160]),
                ("backends", ["vulkan"]), ("motion", True), ("pairs", 1), ("warmupFrames", 59),
                ("sceneGIComparisonRound", True), ("performanceQualification", True), ("traceSetup", True)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.check_summary(dict(s, **{key: value}), LABEL, "qhd", NAME, "dx12")
        for key, value in (("budgetRole", "reference"), ("budgetMissReasons", []), ("meetsBudget", False),
                           ("pair", 3), ("device", "Other|driver"), ("executedTier", "Indirect")):
            with patch.dict(s["runs"][0], {key: value}), self.assertRaises(ValueError):
                audit.check_summary(s, LABEL, "qhd", NAME, "dx12")

    def test_wraparound_gpu_ticks_and_memory_source_frame_phase(self):
        metrics = audit.measure(*timing())
        self.assertEqual(metrics["memoryQueryCount"], 10)
        self.assertEqual(metrics["memorySamples"][0]["sourceFrameSequence"], 90)
        self.assertEqual(metrics["sampledPeakDeviceLocalUsageBytes"], 10012)
        self.assertEqual(metrics["gpuTerminalCriticalPathMs"]["p99"], 3.)
        self.assertEqual(metrics["presentMs"]["p95"], 38.4)
        self.assertEqual(metrics["presentMs"]["p99"], 39.6)
        missing = audit.measure(*timing(False))
        self.assertIsNone(missing["sampledPeakDeviceLocalUsageBytes"])
        self.assertEqual(missing["memoryQueryCount"], 0)

    def test_static_hero_loss_even_with_matching_submission_and_recomputed_summary(self):
        for name in audit.scene.SCENES:
            visible, opaque, _ = audit.scene.SCENES[name][3]
            args = timing()
            _, run, _, rows = args
            run["scene"] = name
            stats = run["timings"]["work"]
            stats.update(visibleObjects=constant(visible), opaqueDraws=constant(opaque))
            for row in rows:
                row["work"].update(visibleObjects=visible, opaqueDraws=opaque)
                row["submission"]["directOpaqueDraws"] = opaque
            # Neither shadow draws nor uploads have the static count contract.
            for key in ("directionalShadowDraws", "localShadowDraws", "gpuSceneUploadBytes"):
                rows[150]["work"][key] = 300
                stats[key] = dict(count=300, mean=1., p95=0., max=300.)
            audit.measure(*args)
            for keys in (("visibleObjects",), ("opaqueDraws",), ("visibleObjects", "opaqueDraws")):
                test = deepcopy(args)
                changed = test[-1][150]
                for key in keys:
                    changed["work"][key] -= 1
                    test[1]["timings"]["work"][key]["mean"] -= 1/300
                changed["submission"]["directOpaqueDraws"] = changed["work"]["opaqueDraws"]
                with self.subTest(name=name, fields=keys), self.assertRaisesRegex(ValueError, "visibleObjects|opaqueDraws"):
                    audit.measure(*test)

    def test_single_group_is_separate_from_matrix_and_memory_coverage(self):
        rows, intervals = all_records()
        sample = summary()
        first = rows[:4]
        for row in first:
            row["timings"].update(memoryQuerySupported=False, memoryQueryCount=0, sampledPeakDeviceLocalUsageBytes=None)
        inventory = [Path("summary.json"), *(Path(r["artifacts"]) for r in sample["runs"])]

        def check(records):
            with patch.object(audit, "checked_bytes", return_value=b"{}"), \
                 patch.object(audit.uhd, "product", return_value={"inputCount": 353}), \
                 patch.object(audit.history, "registered_matrix", return_value=({"sourceCommit": "a"*40}, "digest")), \
                 patch.object(audit.uhd, "registered", return_value=(sample, "summary")) as pin, \
                 patch.object(audit, "inputs", return_value={"inventory": "x", "fixture": "y"}), \
                 patch.object(Path, "iterdir", return_value=inventory), \
                 patch.object(audit, "record", side_effect=zip(records, intervals[:4])):
                result = audit.review_group("example", "qhd", "room", "dx12")
                self.assertEqual(pin.call_args.args[1], LABEL)
                return result

        result = check(first)
        self.assertTrue(result["passed"] and result["evidenceComplete"])
        self.assertFalse(result["fullMatrix"] or result["memoryEvidenceComplete"] or result["performanceQualification"])
        self.assertEqual((result["processCount"], result["measuredFrameCount"], result["memoryQueryCount"]), (4, 1200, 0))
        self.assertIsNone(result["groups"][0]["sampledPeakDeviceLocalUsageBytes"])
        with self.assertRaises(ValueError):
            audit.summarize(first, intervals[:4])
        self.assertFalse(check(first[:3]+first[:1])["passed"])
        self.assertFalse(audit.review_group("example", "qhd", "unknown", "dx12")["passed"])

    def test_backend_specific_driver_evidence(self):
        vk = audit.matrix.GPU+"|driverName=NVIDIA; driverInfo=621.47; rawDriverVersion=0x9b4bc000"
        audit.device(vk, "vulkan")
        audit.device(DEVICE, "dx12")
        for api, value in (("dx12", vk), ("vulkan", DEVICE), ("dx12", audit.matrix.GPU+"|0.0.0.0"),
                           ("vulkan", vk[:-8]+"00000000"), ("vulkan", vk+"; driverName=NVIDIA")):
            with self.assertRaises(ValueError):
                audit.device(value, api)

    def test_actual_uhd_arguments_are_bound_to_output_directory_and_process_times(self):
        s = summary()
        folder = Path("process")
        product = dict(shader=Path("shader"), inventory="A"*64, fixture="b"*64)
        args = audit.expected_arguments(NAME, "dx12", "uhd", folder, product["shader"])
        env = dict(RVX_SHOWCASE_PREPARE_AHEAD="0", RVX_SHOWCASE_SETUP_TIMING="0", RVX_SHOWCASE_WORKER_OBSERVATION="",
                   RVX_VALIDATION_RUN_ID=LABEL+"-process", RVX_VALIDATION_SOURCE_COMMIT=s["sourceCommit"],
                   RVX_VALIDATION_PRESET=audit.matrix.PRESET)
        launch = dict(executable=str(audit.scene.EXE), executableSha256=s["executableSha256"], scene=NAME,
            backend="dx12", camera=s["cameras"][NAME], showcaseProfile="cinematic", pipeline="deferred", renderPath="direct",
            traceSetup=False, measuredTickRange=[61,360], shaderRoot="shader", shaderInventorySha256=product["inventory"],
            catalogSha256="C"*64, manifestSha256="D"*64, arguments=args, environment=env,
            startedAtUtc="2026-12-10T00:00:00+00:00", processStartedAtUtc="2026-12-10T00:00:01+00:00",
            processExitedAtUtc="2026-12-10T00:00:21+00:00", elapsedMs=20000., exitCode=0, timedOut=False,
            sceneGI="lit", sceneGISamples=2, shaderFixtureSha256=product["fixture"])
        test = launch, s, NAME, "dx12", "uhd", folder, product
        audit.check_launch(*test)
        for row, key, bad in ((launch, "arguments", args+["--validation"]),
                (launch, "arguments", ["2560" if a == "3840" else a for a in args]),
                (launch, "shaderFixtureSha256", "f"*64), (env, "RVX_SHOWCASE_SETUP_TIMING", "1"),
                (launch, "processExitedAtUtc", launch["startedAtUtc"]), (launch, "elapsedMs", 5.)):
            with patch.dict(row, {key: bad}), self.subTest(key=key), self.assertRaises(ValueError):
                audit.check_launch(*test)

    def test_raw_measurement_cannot_be_replaced_by_summary(self):
        args = timing()
        rows = args[-1]
        for index, key, value in ((0, "tick", 60), (1, "sourceFrameSequence", 86), (0, "graphSetup", {}),
                (30, "presentIntervalNs", 1), (0, "presentIntervalNs", True), (9, "memoryQuerySupported", False),
                (8, "deviceLocalMemory", rows[7]["deviceLocalMemory"])):
            with patch.dict(rows[index], {key: value}), self.subTest(key=key), self.assertRaises(ValueError):
                audit.measure(*args)
        for key, value in (("timestampValidBits", 63), ("endTimestamp", 0), ("completionValue", 1),
                           ("terminalCriticalPathMs", 2.9), ("timestampFrequency", 0), ("elapsedTimestampTicks", 1)):
            with patch.dict(rows[1]["gpu"], {key: value}), self.subTest(key=key), self.assertRaises(ValueError):
                audit.measure(*args)
        with patch.dict(rows[7]["deviceLocalMemory"], usageBytes=1000000), self.assertRaises(ValueError):
            audit.measure(*args)
        rows[7].pop("deviceLocalMemory")
        with self.assertRaises(ValueError):
            audit.measure(*args)

    def test_summary_tails_gpu_and_budget_verdict_must_agree(self):
        args = timing()
        r = args[1]
        for key, value in (("meanFps", 100), ("p99PresentIntervalNs", 1), ("p95PresentIntervalNs", 2),
                           ("overRealtimeBudgetFrames", 0), ("firstMeasuredFrame", 61),
                           ("gpuTerminalCriticalPathMs", constant(1.)), ("memoryQuerySupported", 1)):
            with patch.dict(r["timings"], {key: value}), self.subTest(key=key), self.assertRaises(ValueError):
                audit.measure(*args)
        with patch.dict(r, meetsBudget=True), self.assertRaises(ValueError):
            audit.measure(*args)

    def test_no_overlap_reused_timestamps_or_substituted_backends(self):
        rows, intervals = all_records()
        groups = audit.summarize(rows, intervals)
        self.assertEqual(len(groups), 16)
        self.assertEqual(groups[0]["memoryQueries"], 40)
        self.assertEqual(groups[-1]["sampledPeakDeviceLocalUsageBytes"], 1063)
        for key in ("runId", "processStartedAtUtc", "processExitedAtUtc", "pair", "timings", "evidenceSha256"):
            with patch.dict(rows[1], {key: rows[0][key]}), self.subTest(key=key), self.assertRaises(ValueError):
                audit.summarize(rows, intervals)
        with self.assertRaises(ValueError):
            audit.summarize(rows, [intervals[1]]+intervals[1:])
        with self.assertRaises(ValueError):
            audit.summarize(rows[1:], intervals[1:])
        with patch.dict(rows[-1], backend="dx12"), self.assertRaises(ValueError):
            audit.summarize(rows, intervals)

    @patch.object(audit.history, "check_assets", return_value={"room": {}})
    def test_same_host_fingerprint_identity(self, _):
        launch = dict(scene=NAME, manifestSha256="D"*64)
        config = ("deferred|direct|high|3840x2160|instancing=1|validation=off|scene-gi=lit|scene-gi-samples=2|"
                  "fixed-time=1/60|deterministic-seed=42|capture-tick=0|view=hero|sample-manifest-v=1|"
                  "sample-manifest-sha256="+"d"*64+"|assessment-profile=benchmark|ready-timeout-ms=600000|ready-max-frames=2400")
        content = dict(domain="cooked-artifact", scope="self-contained-artifact", algorithm="sha256",
                       fileCount=1, byteCount=12, digest="f"*64)
        identity = "cooked-artifact:self-contained-artifact:sha256:"+"f"*64+":bytes=12:files=1"
        report = dict(assets=[dict(kind="model", id="room", observedContentIdentity=content)],
                      renderDiagnostics=dict(instancingRequestedMode="Auto"))
        product = dict(package=Path("package"), fixed=dict(deterministicSeed=42), assets={"room"})
        fp = dict(assetSet="rvx-asset-set-v1|model:room@"+identity, renderConfiguration=config, backend="dx12",
                  sampleRevision="2+physics-disabled+timing-v1", engineBuild="Dec 28 2026T12:13:42",
                  platform="windows-x64", device=DEVICE)
        values = {"assetContent.assetSetStatus": "verified", "assetContent.model.room.expected": identity,
                  "assetContent.model.room.observed": identity, "assetContent.model.room.status": "verified",
                  "profile": "benchmark", "readyTimeoutMs": "600000", "readyMaxFrames": "2400"}
        assessment = dict(metadata=dict(fingerprint=fp, values=values),
                          contract=dict(code="SAMPLE.FRAMEWORK", revision=fp["sampleRevision"]))
        args = assessment, report, launch, "dx12", "uhd", product
        audit.fingerprint(*args)
        for name in audit.NAMES.values():
            gorge = name == "rainfall-gorge"
            expected = config.replace("instancing=1", "instancing=0") if gorge else config
            wrong = config if gorge else config.replace("instancing=1", "instancing=0")
            with patch.dict(launch, scene=name), patch.dict(fp, renderConfiguration=expected), \
                 patch.dict(report["renderDiagnostics"], instancingRequestedMode="Disabled" if gorge else "Auto"):
                audit.fingerprint(*args)
                with patch.dict(fp, renderConfiguration=wrong), self.assertRaises(ValueError):
                    audit.fingerprint(*args)
                with patch.dict(report["renderDiagnostics"], instancingRequestedMode="Auto" if gorge else "Disabled"), \
                     self.assertRaises(ValueError):
                    audit.fingerprint(*args)
        for key, value in (("renderConfiguration", config+"|scene-gi-sampling=1"),
                           ("renderConfiguration", config.replace("3840x2160", "2560x1440")),
                           ("renderConfiguration", config.replace("=lit", "=diffuse")),
                           ("platform", "other"), ("backend", "vulkan"), ("device", "NVIDIA GeForce RTX 4070 Ti|driver-unavailable"),
                           ("assetSet", "other")):
            with patch.dict(fp, {key: value}), self.assertRaises(ValueError):
                audit.fingerprint(*args)

    def test_only_final_measured_presentation_has_lit_counters(self):
        sample, item, _, _, commit, _ = captures.report()
        d = sample["renderDiagnostics"]
        exe = sample["visualContractReceipt"]["renderExecutionReceipt"]
        exe["diagnostic"] = ""
        sample.update(visualContractReceipt=None, screenshotPath="", frameCount=400, presentedFrameSequence=400,
                      submittedFrameSequence=400, diagnostics=False, runtimeComposition=dict(cookedShaderProvider=True,
                      shaderProgramProvider="CookedShaderArtifactV2"))
        sample["readiness"].update(minimumFrames=300, timeoutMs=600000)
        d.update(sceneGIExecutionReceipt=exe, nativeValidationEnabled=False, renderSceneRequiredRevision=5,
                 lastSubmittedFrameSequence=dict(available=True, value=400),
                 lastPresentedFrameSequence=dict(available=True, value=400), directionalShadowDrawCount=3,
                 localShadowCasterDrawCount=1, gpuSceneAllocationBytes=300, gpuSceneFrameUploadBytes=0)
        for source in (d, exe["frameIdentity"], d["presentedMaterialBindings"][0],
                       d["postProcessActualExecution"], d["ambientOcclusionActualExecution"]):
            for k, v in source.items():
                if v == 240:
                    source[k] = 400
        final = dict(frameSequence=400, mode="lit", samples=2, diffuseGIFeatureId=13, rays=d["diffuseGIRays"],
                     hits=d["diffuseGIHits"], reflectedRays=d["litReflectionRays"], historySampled=True,
                     historyCommitted=True, exposureStateContentHash=17, lighting=exe["lighting"],
                     sceneGI=deepcopy(d["sceneGI"]), presentedSSRTrace=None)
        run = dict(scene=item["scene"], backend="dx12", sceneGI=final, executedTier="Direct",
                   finalIndirectOpaqueBatches=0, finalOpaqueDraws=2113, finalVisibleObjects=2421,
                   finalGpuSceneAllocationBytes=300, finalGpuSceneUploadBytes=0)
        last = dict(tick=360, sourceFrameSequence=400, work=dict(visibleObjects=2421, opaqueDraws=2113,
                    directionalShadowDraws=3, localShadowDraws=1, gpuSceneAllocationBytes=300, gpuSceneUploadBytes=0))
        args = sample, run, last, commit, 1, "uhd"
        self.assertEqual(audit.endpoint(*args)["litReflectionRays"], 500)
        for obj, key, bad in ((d, "materialUsedFallback", True), (d, "sceneGISamplingFlags", 0),
                (d, "diffuseGIFrameSequence", 399), (final, "samples", 1), (final, "reflectedRays", 0),
                (final, "mode", "diffuse"), (final, "presentedSSRTrace", {}), (final, "exposureStateContentHash", 0),
                (last, "sourceFrameSequence", 399), (sample, "width", 2560)):
            with patch.dict(obj, {key: bad}), self.subTest(key=key), self.assertRaises(ValueError):
                audit.endpoint(*args)


if __name__ == "__main__":
    unittest.main()

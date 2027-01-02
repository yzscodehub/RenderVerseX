"""Offline contract tests for the four-scene baseline. No native launches required."""

import copy
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import matrix as m


def summary(motion=True):
    return dict(m.COMMON, schema="RVX.ShowcasePerformance", sourceCommit="1"*40, backends=["dx12"],
                motion=motion, cameras={s: m.camera_for(s, motion) for s in m.PACKAGES},
                showcaseProfile="realtime", extent=[2560, 1440], warmupFrames=60, measuredFrames=300,
                measuredTickRange=[61, 360], pairs=4, pipeline="deferred", prepareAhead=False,
                workerObservation="", deferredInstancing=False, traceSetup=False, evaluatesRealtimeBudget=True,
                minimumFps=60, frameBudgetMs=16.67, presentClock=m.tails.CLOCK,
                runs=[dict(scene=scene, pair=pair, backend="dx12") for scene in m.PACKAGES
                      for pair in range(1, 5)])


def series(present_ms=10):
    def fixed(value):
        return dict(count=300, mean=value, p95=value, max=value)

    work = dict.fromkeys(m.tails.WORK_COUNTERS, 1)
    work["opaqueDraws"] = 6
    cpu = dict.fromkeys(m.tails.CPU_PHASES, 1000000)
    rows = [dict(tick=i+61, sourceFrameSequence=i+100, memoryQuerySupported=False, cpuNs=cpu,
                 presentIntervalNs=present_ms*1000000, work=work,
                 gpu=dict(completionValue=i+1, timestampFrequency=1000, timestampValidBits=64,
                          startTimestamp=i*10, endTimestamp=i*10+3, elapsedTimestampTicks=3,
                          terminalCriticalPathMs=3.0),
                 submission=dict(selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                                 directOpaqueDraws=6, indirectOpaqueBatches=0, indirectSourcePackets=0))
            for i in range(300)]
    timings = dict(firstMeasuredFrame=100, lastMeasuredFrame=399, meanFps=1000 / present_ms,
                   presentReturnIntervalMs=fixed(present_ms), cpuPhaseMs={k: fixed(1) for k in cpu},
                   cpuAcceptedMs=fixed(1), gpuTerminalCriticalPathMs=fixed(3),
                   work={k: fixed(v) for k, v in work.items()}, memoryQuerySupported=False,
                   memoryQueryMs=None, deviceLocalUsageBytes=None, deviceLocalBudgetBytes=None)
    run = dict(scene="bistro-showcase", backend="dx12", executedTier="Direct", timings=timings,
               meetsBudget=present_ms <= 16.66)
    return summary(), run, "measurement", rows


class MatrixTest(unittest.TestCase):
    def test_complete_measurements_include_misses(self):
        for ms, misses in ((10, 0), (20, 300)):
            data = series(ms)
            result = m.timings(*data)
            self.assertEqual(result["meanFps"], 1000/ms)
            self.assertEqual(result["overBudgetFrames"], misses)
            self.assertEqual(result["presentReturnIntervalMs"]["p95"], ms)
        data[1]["meetsBudget"] = True
        with self.assertRaisesRegex(ValueError, "meetsBudget"):
            m.timings(*data)

    def test_p95_uses_nearest_rank(self):
        data = series()
        for row in data[3][-15:]:
            row["presentIntervalNs"] = 30000000
        data[1]["timings"].update(meanFps=1000/11, presentReturnIntervalMs=dict(count=300, mean=11, p95=10, max=30))
        result = m.timings(*data)
        self.assertEqual(result["overBudgetFrames"], 15)
        self.assertEqual(result["presentReturnIntervalMs"]["p99"], 30)
        self.assertEqual(result["slowestFrame"]["tick"], 346)
        self.assertIsNone(result["sampledPeakDeviceLocalUsageBytes"])
        self.assertIn("Unavailable", result["memoryObservation"])

    def test_exact_nanosecond_thresholds(self):
        for delta in (0, 1):
            data = series()
            for i, row in enumerate(data[3]):
                row["presentIntervalNs"] = 16666666 if i < 100 else 16666667
            data[3][0]["presentIntervalNs"] += delta
            total = 5_000_000_000 + delta
            data[1]["timings"].update(meanFps=300_000_000_000/total,
                                      presentReturnIntervalMs=dict(count=300, mean=total/300_000_000,
                                                                   p95=16.666667, max=16.666667))
            data[1]["meetsBudget"] = not delta
            result = m.timings(*data)
            self.assertEqual(result["totalPresentIntervalNs"], total)
            self.assertEqual(result["meetsMeanFps"], not delta)
            if not delta:
                self.assertEqual(result["meanFps"], 60)
            data = series()
            ns = 16_670_000 + delta
            for row in data[3][-16:]:
                row["presentIntervalNs"] = ns
            total = 284*10_000_000 + 16*ns
            data[1]["timings"].update(meanFps=300_000_000_000/total,
                                      presentReturnIntervalMs=dict(count=300, mean=total/300_000_000,
                                                                   p95=ns/1e6, max=ns/1e6))
            data[1]["meetsBudget"] = not delta
            result = m.timings(*data)
            self.assertEqual(result["meetsP95"], not delta)
            self.assertEqual(result["overBudgetFrames"], delta * 16)

    def test_memory_peak_is_sampled(self):
        data = series()
        for row in data[3]:
            row["memoryQuerySupported"] = True
            if row["sourceFrameSequence"] % 30 == 0:
                row["deviceLocalMemory"] = dict(queryNs=1000000, usageBytes=row["sourceFrameSequence"], budgetBytes=500)
        data[1]["timings"].update(memoryQuerySupported=True,
                                  deviceLocalUsageBytes=dict(count=10, mean=255, max=390, p95=390),
                                  deviceLocalBudgetBytes=dict(count=10, mean=500, max=500, p95=500),
                                  memoryQueryMs=dict(count=10, mean=1, max=1, p95=1))
        self.assertEqual(m.timings(*data)["sampledPeakDeviceLocalUsageBytes"], 390)
        del data[3][20]["deviceLocalMemory"]
        with self.assertRaises(ValueError):
            m.timings(*data)

    def test_final_render_must_be_last_measured_frame(self):
        row = series()[3][-1]
        observed = dict(available=True, value=399)
        diag = dict(lastSubmittedFrameSequence=observed, lastPresentedFrameSequence=observed,
                    completedPresentedFrameSequence=399, visibleObjectCount=1, opaqueExecutedDrawCount=6,
                    directionalShadowDrawCount=1, localShadowCasterDrawCount=1, gpuSceneAllocationBytes=1,
                    gpuSceneFrameUploadBytes=1)
        report = dict(submittedFrameSequence=399, presentedFrameSequence=399, renderDiagnostics=diag)
        run = dict(executedTier="Direct", finalIndirectOpaqueBatches=0, finalOpaqueDraws=6,
                   finalVisibleObjects=1, finalGpuSceneAllocationBytes=1, finalGpuSceneUploadBytes=1)
        m.check_last_frame(run, report, row)
        with self.assertRaises(ValueError):
            m.check_last_frame(run, dict(report, presentedFrameSequence=400), row)
        for key in row["work"]:
            with self.subTest(counter=key), self.assertRaises(ValueError):
                m.check_last_frame(run, report, dict(row, work=dict(row["work"], **{key: 2})))
        with self.assertRaises(ValueError):
            m.check_last_frame(dict(run, finalGpuSceneUploadBytes=2), report, row)

    def test_errors_in_either_log(self):
        with tempfile.TemporaryDirectory() as temp:
            for output in ("stdout", "stderr"):
                path = Path(temp).resolve() / (output+".log")
                normal = "Selected GPU: "+m.GPU+"\n" if output == "stdout" else ""
                path.write_text(normal)
                m.check_log(path, require_adapter=bool(normal))
                for error in ("[RENDER] [error] failure", "[RHI] [critical] bad", "D3D12 ERROR: invalid",
                              "Validation Error: VUID", "VK_ERROR_DEVICE_LOST"):
                    path.write_text(normal+error)
                    with self.subTest(output=output, error=error), self.assertRaises(ValueError):
                        m.check_log(path, require_adapter=bool(normal))

    def test_fixed_time_and_unique_per_scene_seed(self):
        sample = dict(id="room", fixedTime=dict(numerator=1, denominator=60, deterministicSeed=11))
        fixed = m.read_fixed_time(dict(samples=[dict(id="other"), sample]), "room")
        m.check_fixed_time("fixed-time=1/60|deterministic-seed=11", fixed)
        for config in ["fixed-time=1/30|deterministic-seed=11", "fixed-time=1/60|deterministic-seed=12",
                       "fixed-time=1/60|deterministic-seed=11|deterministic-seed=12", "fixed-time=1/60"]:
            with self.assertRaises(ValueError):
                m.check_fixed_time(config, fixed)
        with self.assertRaises(ValueError):
            m.read_fixed_time(dict(samples=[sample, sample]), "room")

    def test_vulkan_miss_is_reference_only(self):
        rows = [dict(backend=api, runId=f"{api}-{i}", meetsBudget=True)
                for api in ("dx12", "vulkan") for i in range(32)]
        rows[-1]["meetsBudget"] = False
        result = m.budgets(rows)
        self.assertFalse(result["allRoundsMeetBudget"])
        self.assertTrue(result["dx12HardBudgetMet"])
        self.assertEqual(result["budgetByBackend"]["vulkan"]["budgetMisses"], ["vulkan-31"])
        rows[0]["meetsBudget"] = False
        self.assertFalse(m.budgets(rows)["dx12HardBudgetMet"])

    def test_reject_forged_statistics(self):
        for field in ["meanFps", "presentReturnIntervalMs", "gpuTerminalCriticalPathMs", "cpuAcceptedMs"]:
            data = series()
            if field == "meanFps":
                data[1]["timings"][field] = 123
            else:
                data[1]["timings"][field]["p95"] = 0
            with self.subTest(field=field), self.assertRaises(ValueError):
                m.timings(*data)

    def test_clock_evidence_is_optional_only_as_a_pair(self):
        data = series()
        ticks = sorted(row["presentIntervalNs"] for row in data[3])
        total, p95 = sum(ticks), ticks[(95 * len(ticks) + 99) // 100 - 1]
        recorded = data[1]["timings"]
        recorded.update(totalPresentIntervalNs=total, p95PresentIntervalNs=p95)
        self.assertEqual(m.timings(*data)["p95PresentIntervalNs"], p95)
        for key in ("totalPresentIntervalNs", "p95PresentIntervalNs"):
            old = recorded[key]
            for bad in (None, True, float(old), old + 1):
                if bad is None:
                    del recorded[key]
                else:
                    recorded[key] = bad
                with self.subTest(key=key, bad=bad), self.assertRaises(ValueError):
                    m.timings(*data)
                recorded[key] = old

    def test_reject_corrupt_frames(self):
        for change in [dict(tick=61), dict(sourceFrameSequence=100), dict(presentIntervalNs=True),
                       dict(presentIntervalNs=0), dict(memoryQuerySupported=True)]:
            data = series()
            data[3][1].update(change)
            with self.subTest(change=change), self.assertRaises(ValueError):
                m.timings(*data)
        for change in [dict(completionValue=1), dict(endTimestamp=10), dict(terminalCriticalPathMs=float("nan"))]:
            data = series()
            data[3][1]["gpu"].update(change)
            with self.subTest(change=change), self.assertRaises(ValueError):
                m.timings(*data)

    def test_expected_motion_and_groups(self):
        original = summary()
        m.validate_perf(original, "dx12", True)
        self.assertEqual(original["cameras"]["rainfall-gorge"]["mode"], "gorge-walkthrough")
        for change in [dict(view="street"), dict(prepareAhead=True), dict(backends=["vulkan"]),
                       dict(renderPath="gpu-driven"), dict(preset="win_x64_debug"), dict(warmupFrames=10),
                       dict(cameras=summary(False)["cameras"]), dict(runs=original["runs"][:-1]),
                       dict(runs=original["runs"][:-1] + [original["runs"][0]])]:
            with self.subTest(change=change), self.assertRaises(ValueError):
                m.validate_perf(dict(original, **change), "dx12", True)

    def test_capture_set(self):
        original = dict(m.COMMON, schema="RVX.RealSceneStudy", backend="vulkan", showcaseProfile="realtime",
                        probe="none", width=2560, height=1440, captureTick=120, roomGIView="beauty",
                        visualApproval=False, results=[dict(scene=s, imageSha256=str(i)*64, reportSha256=str(i+4)*64)
                                                       for i, s in enumerate(m.PACKAGES, 1)])
        m.capture_set(original, "vulkan", "realtime")
        for key in ["scene", "imageSha256", "reportSha256", None]:
            study = copy.deepcopy(original)
            if key:
                study["results"][0][key] = study["results"][1][key]
            else:
                study["results"].pop()
            with self.subTest(key=key), self.assertRaises(ValueError):
                m.capture_set(study, "vulkan", "realtime")
        with self.assertRaises(ValueError):
            m.capture_set(original, "vulkan", "cinematic")

    def test_launch_time_and_adapter(self):
        launch = dict(startedAtUtc="2026-12-26T12:00:00Z", processStartedAtUtc="2026-12-26T12:00:01Z",
                      processExitedAtUtc="2026-12-26T12:00:06Z", elapsedMs=5000)
        interval = m.check_time(launch)
        with self.assertRaises(ValueError):
            m.validate_intervals([interval, interval])
        for change in [dict(processExitedAtUtc=launch["startedAtUtc"]), dict(elapsedMs=True), dict(elapsedMs=5)]:
            with self.assertRaises(ValueError):
                m.check_time(dict(launch, **change))
        m.check_device(m.GPU + "|32.0.16.2140")
        for device in [m.GPU, m.GPU + " SUPER|32.0.16.2140", m.GPU + "|driver-unavailable"]:
            with self.assertRaises(ValueError):
                m.check_device(device)

    def test_room_paths_are_not_general_gi_or_geometry(self):
        receipt = dict(presentedFrameAligned=True, receiptFrameSequence=200, executionReceiptSucceeded=True,
                       fallbackUsed=False)
        diagnostics = dict(renderPolicyExecutionStatus="Completed", renderPolicySelectedTier="Direct",
                           renderPolicyExecutedTier="Direct", renderPolicyTierFallbackReason="None",
                           opaqueExecutionCompleted=True, opaqueExecutedDrawCountAvailable=True,
                           gpuDrivenOpaqueDirectDrawCount=7, opaqueExecutedDrawCount=7, gpuDrivenEnabled=False,
                           gpuDrivenOpaqueIndirectBatchCount=0, gpuDrivenOpaqueSubmittedSourcePacketCount=0,
                           ambientOcclusionActualExecution=dict(receipt, executed=True, lightingConsumerExecuted=True,
                                                                outputPublished=True, lightingAOFieldContentHash=1,
                                                                aoFieldContentHash=1),
                           postProcessActualExecution=dict(receipt, taaExecuted=True), textureIBLEnabled=True,
                           diffuseGIRequested=True, diffuseGICompleted=True, diffuseGIInvalidSamples=0,
                           diffuseGIRays=9, diffuseGIHits=7, litReflectionRays=4, diffuseGIFrameSequence=200,
                           diffuseGIHistoryFrameSequence=200, diffuseGIHistorySampled=True, diffuseGIHistoryCommitted=True)
        report = dict(renderDiagnostics=diagnostics, presentedFrameSequence=200,
                      enabledFeatures=["RayTracedDiffuseGI"], unsupportedFeatures=[], fallbackReasons=[])
        result = m.execution(report, "authored-living-room", "cinematic")
        self.assertTrue(result["roomDiffuseGICompleted"])
        for field in ("virtualGeometryEvidence", "dynamicGIEvidence", "specularReconstructionEvidence"):
            self.assertIsNone(result[field])
        diagnostics["diffuseGIHistoryFrameSequence"] -= 1
        with self.assertRaises(ValueError):
            m.execution(report, "authored-living-room", "cinematic")
        with self.assertRaises(ValueError):
            m.execution(report, "bistro-showcase", "cinematic")

    def test_changed_missing_and_extra_artifacts(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            (root / "study.json").touch()
            for scene in m.PACKAGES:
                for suffix in (".ppm", ".json", "-native.json", "-launch.json"):
                    (root / (scene+"-deferred"+suffix)).touch()
            m.check_inventory(root, True, "dx12")
            for ext in ("ppm", "json"):
                path = root / ("rainfall-gorge-deferred." + ext)
                original = m.digest(m.checked_bytes(path))
                path.write_bytes(b"changed")
                with self.assertRaises(ValueError):
                    m.checked_bytes(path, original)
            (root / "copy.ppm").touch()
            with self.assertRaises(ValueError):
                m.check_inventory(root, True, "dx12")
            (root / "copy.ppm").unlink()
            path.unlink()
            with self.assertRaises(ValueError):
                m.check_inventory(root, True, "dx12")

    def test_create_once(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "results/matrix.json"
            m.write_output(path, {"passed": True})
            with self.assertRaises(FileExistsError):
                m.write_output(path, {"passed": False})
            self.assertEqual(json.loads(path.read_text()), {"passed": True})


if __name__ == "__main__":
    unittest.main()

"""Exercise the archived showcase timing and pairing contract."""

from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest


sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "Samples/RenderVerseSamples/Tools"))
import analyze_frame_tails as tool


def write_json(path, value):
    raw = json.dumps(value, ensure_ascii=False).encode()
    path.write_bytes(raw)
    return tool.digest(raw)


def write_fixture(root, profile="realtime"):
    source_commit, exe_sha, catalog_sha, manifest_sha, shader_sha = (
        "a" * 40, "b" * 64, "c" * 64, "d" * 64, "e" * 64)
    scene, backend = "test-scene", "dx12"
    camera = dict(view="hero", mode="static", showcaseTour=False)
    resource_root = "E:/fixtures/cooked"
    shader_root = "E:/fixtures/shaders"
    catalog = resource_root + "/catalog.json"
    extent, tick_range = [2560, 1440], [61, 64]
    realtime = profile == "realtime"
    summary = dict(schema="RVX.ShowcasePerformance", schemaVersion=1, runId="archive",
                   sourceCommit=source_commit, executableSha256=exe_sha, preset="win_x64_release",
                   configuration="Release", showcaseProfile=profile, pipeline="deferred", renderPath="direct",
                   backends=[backend], cameras={scene: camera}, extent=extent, prepareAhead=False,
                   warmupFrames=60, measuredFrames=4, measuredTickRange=tick_range, pairs=3,
                   traceSetup=False, presentClock=tool.CLOCK, runs=[], errors=[], passed=not realtime,
                   evaluatesRealtimeBudget=realtime, frameBudgetMs=16.67 if realtime else None,
                   minimumFps=60 if realtime else None,
                   shaderInventoryHashes={backend: shader_sha},
                   catalogs={scene: dict(path=catalog, root=resource_root, sha256=catalog_sha,
                                         manifestSha256=manifest_sha)})
    for pair, intervals in enumerate([[20, 21, 26, 16.67], [10, 11, 18, 16.71], [16.67, 10, 19, 1]], 1):
        label = f"{scene}-pair-{pair}-{backend}"
        run_id = f"archive-{label}"
        directory = root / label
        directory.mkdir()
        run = dict(scene=scene, backend=backend, pair=pair, pipeline="deferred", renderPath="direct", camera=camera,
                   measuredTickRange=tick_range, executedTier="Direct", device="test|1", artifacts=label,
                   meetsBudget=False if realtime else None,
                   timings=dict(meanFps=1000 / (sum(intervals) / len(intervals)),
                                presentReturnIntervalMs=dict(p95=max(intervals))))
        launch = dict(scene=scene, backend=backend, pipeline="deferred", renderPath="direct", camera=camera,
                      showcaseProfile=profile, shaderRoot=shader_root, measuredTickRange=tick_range,
                      traceSetup=False, timedOut=False, exitCode=0, executableSha256=exe_sha, catalogSha256=catalog_sha,
                      manifestSha256=manifest_sha, shaderInventorySha256=shader_sha,
                      arguments=["--report", f"E:/logs/{label}/sample.json"],
                      environment=dict(RVX_VALIDATION_SOURCE_COMMIT=source_commit, RVX_VALIDATION_RUN_ID=run_id,
                                       RVX_VALIDATION_PRESET=summary["preset"], RVX_SHOWCASE_SETUP_TIMING="0",
                                       RVX_SHOWCASE_PREPARE_AHEAD="0"))
        asset = dict(loaded=True, id="scene-mesh", assetRoot=resource_root, catalogPath=catalog,
                     cook={"cookedRoot": resource_root + "/mesh"}, path=resource_root + "/mesh/asset.rvxmesh")
        sample = dict(schemaId="RVX.SampleReport", validationRunId=run_id, sampleName=scene, backend=backend,
                      requestedBackend=backend, showcaseProfile=profile, quality="high", actualRenderPath="direct",
                      requestedRenderPath="direct",
                      width=extent[0], height=extent[1], fallbackReasons=[], readiness=dict(ready=True),
                      presentedFrameSequence=pair * 100 + 3, catalogPath=catalog, assetRoot=resource_root,
                      runtimeComposition=dict(cookedResourceRoot=resource_root, cookedShaderRoot=shader_root,
                                              runtimeOnlyComposition=True, qualifiedCookedShaderProvider=True,
                                              cookedResourcePolicy=True, sourceShaderFallbackEnabled=False),
                      renderDiagnostics=dict(renderPolicyExecutedTier="Direct"),
                      assessment={"pass": True}, assets=[asset])
        sample["pass"] = True
        configuration = ("deferred|direct|high|2560x1440|view=hero|validation=off|assessment-profile=benchmark"
                         f"|sample-manifest-sha256={manifest_sha}")
        assessment = dict(schema="RVX.FrameworkAssessmentReport", schemaVersion=2, blocked=False,
                          metadata=dict(fingerprint=dict(sampleId=scene, sampleRevision="1", engineBuild="test",
                                                         backend=backend, device=run["device"], platform="windows-x64",
                                                         renderConfiguration=configuration, assetSet="test-mesh")))
        rows = []
        for index, ms in enumerate(intervals):
            work = dict.fromkeys(tool.WORK_COUNTERS, 1)
            work["visibleObjects"] = 2 if (pair, index) == (2, 1) else 1
            submission = dict(selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                              directOpaqueDraws=7 if (pair, index) == (3, 1) else 8,
                              indirectOpaqueBatches=0, indirectSourcePackets=0)
            cpu = dict.fromkeys(tool.CPU_PHASES, 1000)
            cpu["accepted"] = (10 - pair) * 1_000_000
            rows.append(dict(tick=61 + index, sourceFrameSequence=pair * 100 + index,
                             presentIntervalNs=round(ms * 1e6), cpuNs=cpu, work=work, submission=submission,
                             gpu=dict(completionValue=index + 1, timestampFrequency=1000, timestampValidBits=64,
                                      startTimestamp=index * 10, endTimestamp=index * 10 + pair,
                                      elapsedTimestampTicks=pair, terminalCriticalPathMs=pair)))
        series = dict(schema="RVX.SampleBenchmarkFrameSeries", schemaVersion=1, runId=run_id,
                      sample=scene, showcaseProfile=profile, view=camera["view"], renderPath="direct",
                      presentIntervalClock=tool.CLOCK, surfaceGeneration=1, warmupFrames=60,
                      requestedMeasuredFrames=4, cpuSampleCount=4, gpuSampleCount=4, rows=rows)
        for name, value, key in (("launch.json", launch, "launchSha256"), ("sample.json", sample, "reportSha256"),
                                 ("assessment.json", assessment, "assessmentSha256"),
                                 ("frames.json", series, "frameSeriesSha256")):
            run[key] = write_json(directory / name, value)
        summary["runs"].append(run)
        if realtime:
            summary["errors"].append(f"{label} missed the real-time FPS or P95 presentation budget.")
    path = root / "summary.json"
    write_json(path, summary)
    return path


class SceneBudgetPolicyTest(unittest.TestCase):
    def test_role_depends_on_backend_and_preserves_legacy_results(self):
        timing = dict(totalPresentIntervalNs=5_000_000_001, p95PresentIntervalNs=16_670_001,
                      presentReturnIntervalMs=dict(count=300))
        run = dict(artifacts="vk", backend="vulkan", timings=timing, meetsBudget=False, budgetRole="reference",
                   budgetMissReasons=["meanFps", "presentP95"])
        legacy = dict(runs=[run])
        self.assertEqual(tool.budget_failures(legacy), ["vk missed the real-time FPS or P95 presentation budget."])
        stage = dict(legacy, sceneGIBudgetPolicy="dx12-hard-vulkan-reference-v1", sceneGI="diffuse",
                     evaluatesRealtimeBudget=True, showcaseProfile="realtime", referenceMisses=["vk"])
        self.assertEqual(tool.budget_failures(stage), [])
        hard = dict(run, artifacts="dx", backend="dx12", budgetRole="hard")
        self.assertEqual(tool.budget_failures(dict(stage, runs=[hard, run])),
                         ["dx missed the real-time FPS or P95 presentation budget."])
        for bad in (dict(referenceMisses=[]), dict(sceneGIBudgetPolicy="ignore"), dict(showcaseProfile="cinematic"),
                    dict(runs=[dict(run, budgetMissReasons=[])]), dict(runs=[dict(hard, budgetRole="reference")]),
                    dict(runs=[dict(run, meetsBudget=True)])):
            with self.assertRaises(ValueError):
                tool.budget_failures(dict(stage, **bad))

    def test_tail_counts_use_the_original_interval_clock(self):
        values = [16_670_000] * 296 + [16_670_001] * 4
        timing = dict(totalPresentIntervalNs=sum(values), p95PresentIntervalNs=16_670_000, p99PresentIntervalNs=16_670_001,
                      overRealtimeBudgetFrames=4, meanFps=300e9 / sum(values),
                      presentReturnIntervalMs=dict(p95=16.67, p99=16.670001))
        run = dict(artifacts="clock", timings=timing, meetsBudget=False)
        tool.summarize_intervals_ns(values, run, True)
        for key in ("p99PresentIntervalNs", "overRealtimeBudgetFrames"):
            with self.assertRaises(ValueError):
                tool.summarize_intervals_ns(values, dict(run, timings=dict(timing, **{key:timing[key]+1})), True)


class FrameTailsTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.path = write_fixture(Path(temp.name))

    def edit_artifact(self, name, hash_key, update, *, rehash=True):
        summary = tool.parse(self.path.read_bytes())
        run = summary["runs"][0]
        artifact = self.path.parent / run["artifacts"] / name
        value = tool.parse(artifact.read_bytes())
        update(value)
        sha256 = write_json(artifact, value)
        if rehash:
            run[hash_key] = sha256
            write_json(self.path, summary)

    def test_matches_independent_work_and_submission_controls(self):
        report = tool.analyze_summary(self.path)
        self.assertFalse(report["recordedSummaryPassed"])
        self.assertNotIn("passed", report)
        self.assertEqual((report["frames"], report["overBudgetFrames"]), (12, 6))
        self.assertEqual((report["matchedFrames"], report["unmatchedFrames"]), (2, 4))
        first = report["runs"][0]
        self.assertEqual((first["p99Ms"], first["maxMs"]), (26, 26))
        self.assertEqual([row["controlCount"] for row in first["slowFrames"]], [2, 0, 0])
        self.assertIsNone(first["slowFrames"][1]["slowMinusControlMs"])
        matched = first["slowFrames"][0]["slowMinusControlMs"]
        self.assertAlmostEqual(matched["presentInterval"], 20 - (10 + 16.67) / 2)
        self.assertAlmostEqual(matched["cpu"]["accepted"], 9 - (8 + 7) / 2)
        self.assertAlmostEqual(matched["gpuTerminal"], 1 - (2 + 3) / 2)
        self.assertAlmostEqual(matched["presentIntervalMinusAccepted"],
                               matched["presentInterval"] - matched["cpu"]["accepted"])
        self.assertAlmostEqual(report["meanSlowMinusControlMs"]["presentInterval"],
                               (matched["presentInterval"] + 16.71 - (16.67 + 1) / 2) / 2)
        self.assertIsNone(report["runs"][2]["meanSlowMinusControlMs"])

    def test_rejects_rewritten_frame_file(self):
        self.edit_artifact("frames.json", "frameSeriesSha256", lambda x: x.update(surfaceGeneration=2),
                           rehash=False)
        with self.assertRaisesRegex(ValueError, "frames.json SHA-256 mismatch"):
            tool.analyze_summary(self.path)

    def test_rejects_rehashed_source_identity_mismatch(self):
        self.edit_artifact("launch.json", "launchSha256",
                           lambda x: x["environment"].update(RVX_VALIDATION_SOURCE_COMMIT="f" * 40))
        with self.assertRaisesRegex(ValueError, "Launch provenance mismatch"):
            tool.analyze_summary(self.path)

    def test_rejects_setup_trace_in_normal_series(self):
        self.edit_artifact("frames.json", "frameSeriesSha256", lambda x: x["rows"][0].update(graphSetup={}))
        with self.assertRaisesRegex(ValueError, "Trace or frame identity mismatch"):
            tool.analyze_summary(self.path)

    def test_rejects_incomplete_summary(self):
        summary = tool.parse(self.path.read_bytes())
        summary["runs"].pop()
        write_json(self.path, summary)
        with self.assertRaisesRegex(ValueError, "Incomplete showcase runs"):
            tool.analyze_summary(self.path)

    def test_complete_budget_miss_remains_diagnosable(self):
        summary = tool.parse(self.path.read_bytes())
        summary["runs"][0].pop("meetsBudget")
        write_json(self.path, summary)
        report = tool.analyze_summary(self.path)
        self.assertEqual(report["matchedFrames"], 2)
        self.assertFalse(report["runs"][0]["recomputedMeetsRealtimeBudget"])
        self.assertEqual(report["runs"][0]["p95Ms"], 26)

    def test_rejects_forged_realtime_summary_pass(self):
        summary = tool.parse(self.path.read_bytes())
        summary.update(passed=True, errors=[])
        for run in summary["runs"]:
            run.pop("meetsBudget")
        write_json(self.path, summary)
        with self.assertRaisesRegex(ValueError, "Recorded summary result"):
            tool.analyze_summary(self.path)

    def test_exact_integer_nanosecond_budget(self):
        intervals = [16_666_666] * 100 + [16_666_667] * 200
        def check():
            return tool.summarize_intervals([v / 1e6 for v in intervals], {"artifacts": "threshold"}, True)
        self.assertEqual(check()["meanFps"], 60)
        self.assertTrue(check()["recomputedMeetsRealtimeBudget"])
        intervals[-1] += 1
        self.assertFalse(check()["recomputedMeetsRealtimeBudget"])

    def test_mean_fps_can_fail_when_p95_fits_budget(self):
        ordered = [16.0] * 19 + [60.0]
        timing = tool.summarize_intervals(ordered, dict(artifacts="fps-miss"), True)
        self.assertEqual(timing["p95Ms"], 16.0)
        self.assertLess(timing["meanFps"], 60)
        self.assertFalse(timing["recomputedMeetsRealtimeBudget"])

    def test_clock_evidence_must_match_frames_exactly(self):
        run = {"artifacts": "clock", "timings": {
            "meanFps": 100, "presentReturnIntervalMs": {"p95": 10},
            "totalPresentIntervalNs": 30_000_000, "p95PresentIntervalNs": 10_000_000}}
        ticks = [10_000_000] * 3
        self.assertTrue(tool.summarize_intervals_ns(ticks, run, True)["recomputedMeetsRealtimeBudget"])
        run["timings"]["totalPresentIntervalNs"] += 1
        with self.assertRaises(ValueError):
            tool.summarize_intervals_ns(ticks, run, True)
        del run["timings"]["totalPresentIntervalNs"]
        with self.assertRaises(ValueError):
            tool.summarize_intervals_ns(ticks, run, True)

    def test_cinematic_uses_matching_threshold_without_realtime_verdict(self):
        directory = self.path.parent / "cinematic"
        directory.mkdir()
        report = tool.analyze_summary(write_fixture(directory, profile="cinematic"))
        self.assertTrue(report["recordedSummaryPassed"])
        self.assertFalse(report["evaluatesRealtimeBudget"])
        self.assertEqual(report["matchedFrames"], 2)
        self.assertIsNone(report["runs"][0]["recomputedMeetsRealtimeBudget"])

    def test_rejects_changed_assessment_identity_across_pairs(self):
        self.edit_artifact("assessment.json", "assessmentSha256",
                           lambda x: x["metadata"]["fingerprint"].update(engineBuild="other"))
        with self.assertRaisesRegex(ValueError, "Launch inputs or executed configuration changed"):
            tool.analyze_summary(self.path)

    def test_rejects_shader_root_mismatch(self):
        self.edit_artifact("sample.json", "reportSha256",
                           lambda x: x["runtimeComposition"].update(cookedShaderRoot="E:/other"))
        with self.assertRaisesRegex(ValueError, "Cooked shader provider or root mismatch"):
            tool.analyze_summary(self.path)

    def test_cli_groups_multiple_inputs_and_writes_identical_json(self):
        output = self.path.with_name("tails.json")
        with redirect_stdout(io.StringIO()) as stdout:
            self.assertEqual(tool.main([str(self.path), str(self.path), "--output", str(output)]), 0)
        report = json.loads(stdout.getvalue())
        self.assertEqual(len(report["summaries"]), 2)
        self.assertEqual(json.loads(output.read_bytes()), report)


if __name__ == "__main__":
    unittest.main()

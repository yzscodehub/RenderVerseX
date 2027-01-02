"""Negative controls for the full-density performance audit."""
import copy
from pathlib import Path
import tempfile
import unittest

import transport_cost as cost


class PerformanceControls(unittest.TestCase):
    def test_receipt_headers_are_independently_pinned(self):
        bodies = b"body\n"*171
        a = b"tx_first\nold_tool\n"+bodies
        b = b"tx_second\nnew_tool\n"+bodies
        cost.check_publication_rows(a,b)
        for bad in (a,b[:-1],b.replace(b"body",b"other",1),b.replace(b"new_tool",b"old_tool")):
            with self.assertRaises(ValueError):
                cost.check_publication_rows(a,bad)
        exe = cost.scene.EXE.relative_to(cost.scene.BUILD).as_posix()
        lhs = {exe:"1"*64,**{f"file/{i}":"2"*64 for i in range(350)}}
        rhs = dict(lhs,**{exe:"3"*64})
        for path,(old,new) in cost.RECOVERY_RECEIPTS.items():
            lhs[path],rhs[path] = old,new
        self.assertEqual(cost.assert_host_only_transition(lhs,rhs),exe)
        for path in cost.RECOVERY_RECEIPTS:
            with self.assertRaises(ValueError):
                cost.assert_host_only_transition(lhs,dict(rhs,**{path:"e"*64}))
        with self.assertRaises(ValueError):
            cost.assert_host_only_transition(lhs,dict(rhs,**{"file/2":"c"*64}))

    def test_host_only_recovery_keeps_both_program_publications(self):
        exe = cost.scene.EXE.relative_to(cost.scene.BUILD).as_posix()
        old = {exe:"a"*64,**{f"file/{i}":"b"*64 for i in range(352)}}
        new = dict(old,**{exe:"c"*64})
        self.assertEqual(cost.assert_host_only_transition(old,new),exe)
        for changed in (old,dict(new,**{"file/0":"d"*64}),dict(new,extra="e"*64)):
            with self.assertRaises(ValueError):
                cost.assert_host_only_transition(old,changed)
        missing = dict(new)
        del missing[exe]
        missing["substituted"] = new[exe]
        with self.assertRaises(ValueError):
            cost.assert_host_only_transition(old,missing)

    def test_only_budget_misses_can_explain_failure(self):
        summary = dict(runs=[dict(artifacts="round", meetsBudget=False)], passed=False,
                       errors=["round missed the real-time FPS or P95 presentation budget."])
        failed = dict(exitCode=1, result="failed")
        cost.check_outcome(summary, failed)
        for change in (dict(passed=True), dict(errors=[]), dict(errors=summary["errors"] + ["crash"]),
                       dict(runs=[dict(artifacts="round", meetsBudget=0)])):
            with self.assertRaises(ValueError):
                cost.check_outcome(dict(summary, **change), failed)
        with self.assertRaises(ValueError):
            cost.check_outcome(summary, dict(exitCode=0, result="passed"))
        cost.check_outcome(dict(runs=[dict(meetsBudget=True)], passed=True, errors=[]),
                           dict(exitCode=0, result="passed"))

    def test_named_mode_matches_fingerprint_and_launch_once(self):
        config = "scene-gi=diffuse|scene-gi-samples=1"
        args = ["--scene-gi", "diffuse", "--scene-gi-samples", "1", "--borderless-window"]
        launch = dict(sceneGI="diffuse", sceneGISamples=1, arguments=args)
        self.assertEqual(cost.benchmark_options(launch, config)["arguments"], ["--borderless-window"])
        self.assertEqual(len(launch["arguments"]), 5)
        for variant in (args[:4], args+args, args[2:], args[:2]+["--scene-gi-samples", "2"]+args[-1:]):
            with self.assertRaises(ValueError):
                cost.benchmark_options(dict(launch, arguments=variant), config)
        for variant in (config+"|scene-gi=lit", config.replace("diffuse", "off"), config[:-1]+"2"):
            with self.assertRaises(ValueError):
                cost.benchmark_options(launch, variant)

    def test_an_early_truncation_survives_a_clean_last_frame(self):
        rows = ("[info] Scene GI paths: frame=3, limit=64, longest=3, shadowLongest=1, unresolved=0, endpointStops=0\n"
                "[info] Scene GI paths: frame=63, limit=64, longest=5, shadowLongest=64, unresolved=1, endpointStops=0\n"
                "[info] Scene GI paths: frame=360, limit=64, longest=7, shadowLongest=3, unresolved=0, endpointStops=0")
        result = cost.path_messages(rows, 61, 360)
        self.assertEqual((result["observedMessages"], result["duringMeasurement"]), (3,2))
        self.assertEqual(result["reportedTruncations"][0]["frame"], 63)
        self.assertIsNone(cost.path_messages("", 61, 360)["observedPathMax"])
        with self.assertRaises(ValueError):
            cost.path_messages(rows.replace("unresolved=0", "missing"), 61, 360)

    def test_replacement_requires_a_matching_fresh_history(self):
        from test_scene_transport import counters_for
        args = counters_for("rainfall-gorge")
        for v in args[:2]:
            v["sceneGI"]["tablesReused"] = False
        with self.assertRaises(ValueError):
            cost.scene.counters(*args, expect_reuse=False)
        args[0]["diffuseGIHistorySampled"] = False
        cost.scene.counters(*args, expect_reuse=False)
        with self.assertRaises(ValueError):
            cost.scene.counters(*args)
        args[0]["diffuseGIHistoryCommitted"] = False
        with self.assertRaises(ValueError):
            cost.scene.counters(*args, expect_reuse=False)

    def test_six_file_evidence(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp).resolve()
            pins = {}
            for name in cost.FILES:
                data = b"Selected GPU: NVIDIA GeForce RTX 4070 Ti\n" if name == "stdout.log" else b""
                (folder / name).write_bytes(data)
                pins[name] = cost.digest(data)
            run = dict(evidenceSha256=pins, launchSha256=pins["launch.json"], reportSha256=pins["sample.json"],
                       assessmentSha256=pins["assessment.json"], frameSeriesSha256=pins["frames.json"])
            cost.proof_files(folder, run)
            for name in cost.FILES:
                changed = copy.deepcopy(run)
                del changed["evidenceSha256"][name]
                with self.assertRaises(ValueError):
                    cost.proof_files(folder, changed)
            with self.assertRaises(ValueError):
                cost.proof_files(folder, dict(run, launchSha256="a"*64))
            (folder / "stderr.log").write_bytes(b"error")
            with self.assertRaises(ValueError):
                cost.proof_files(folder, run)

    def test_four_repetitions_are_not_interchangeable(self):
        times = dict(meanFps=65.1, presentReturnIntervalMs=dict(p95=16.5, p99=17.1, max=17.8), overBudgetFrames=7)
        records = [dict(backend=api, motion=motion, scene=name, pair=pair, meetsBudget=True, timings=times,
                        gpuMedianMs=12.0, cpuMedianMs=13.7)
                   for api in cost.scene.APIS for name in cost.scene.SCENES for motion in (False,True)
                   for pair in range(1,5)]
        records[0].update(timings=dict(times, meanFps=57.5), meetsBudget=False)
        groups = cost.group_summary(records)
        self.assertEqual((len(groups), groups[0]["metBoth"], groups[0]["worstFps"]), (16, 3, 57.5))
        self.assertFalse(cost.matrix.budgets([dict(r, runId=str(i)) for i,r in enumerate(records)])["dx12HardBudgetMet"])
        for invalid in (records[:-1], records[1:]+[records[1]]):
            with self.assertRaises(ValueError):
                cost.group_summary(invalid)


if __name__ == "__main__":
    unittest.main()

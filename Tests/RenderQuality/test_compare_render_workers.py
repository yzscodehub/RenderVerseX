"""Processor samples and independent run integrity for setup diagnostics."""

import copy
from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from unittest import TestCase, main
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "Samples/RenderVerseSamples/Tools"))
import compare_render_workers as worker
from test_diagnose_showcase import LABEL, encode, write_run


def frame():
    points = {label: dict(threadCycles=(i + 1) * 500, group=0, processor=4,
                          native=False, priority=-1, efficiencyClass=1, available=True)
              for i, label in enumerate(worker.POINTS)}
    return dict(graphSetup=dict(worker=dict(requested="default", points=points)), cpuNs=dict(prepare=1000000))


class WorkerChecks(TestCase):
    def test_observation_points_and_missing_class(self):
        a = frame()
        b = copy.deepcopy(a)
        for record in b["graphSetup"]["worker"]["points"].values():
            record["threadCycles"] += 3000
        b["graphSetup"]["worker"]["points"]["prepare"].update(processor=13, efficiencyClass=-1)
        result = worker.observe([a, b], "default")
        self.assertEqual(result["differentProcessorAtSamplePoints"], 1)
        self.assertEqual(result["medianCyclesPerFrame"], 2500)
        self.assertEqual(result["preparationByStartingClass"]["-1"]["meanMs"], 1.0)

    def test_performance_policy_uses_normal_priority_and_tracks_migrations(self):
        row = frame()
        row["cpuNs"]["accepted"] = 13500000
        record = row["graphSetup"]["worker"]
        record["requested"] = "performance"
        for point in record["points"].values():
            point["priority"] = 0
        record["points"]["build"].update(processor=20, efficiencyClass=0)
        result = worker.observe([row], "performance")
        self.assertEqual(result["measuredPriority"], 0)
        self.assertEqual(result["acceptedBySampledClasses"]["0,1"]["frames"], 1)
        self.assertEqual(result["acceptedBySampledClasses"]["0,1"]["meanMs"], 13.5)
        record["points"]["record"]["efficiencyClass"] = -1
        with self.assertRaisesRegex(ValueError, "unavailable"):
            worker.observe([row], "performance")

    def test_invalid_observations_fail(self):
        for change in ({"priority": 0}, {"threadCycles": 0}, {"available": False},
                       {"processor": -1}, {"group": False}, {"efficiencyClass": 256}):
            row = frame()
            row["graphSetup"]["worker"]["points"]["policy"].update(change)
            with self.assertRaises(ValueError):
                worker.observe([row], "default")

    def test_regression_across_frames_and_invalid_process_window(self):
        with self.assertRaisesRegex(ValueError, "regressed"):
            worker.observe([frame(), frame()], "default")
        record = dict(processStartedAtUtc="2026-12-12T00:05:00Z",
                      processExitedAtUtc="2026-12-12T00:05:04Z", elapsedMs=4001)
        start, end = worker.process_window(record)
        self.assertEqual(end-start, timedelta(seconds=4))
        record["processExitedAtUtc"] = "2026-12-12T00:04:59Z"
        with self.assertRaisesRegex(ValueError, "window"):
            worker.process_window(record)

    def test_balanced_motion_studies_preserve_worker_and_tick_identity(self):
        with TemporaryDirectory() as temp:
            pairs = []
            for i in range(4):
                pair = []
                for j, mode in enumerate(("normal", "performance")):
                    root = Path(temp) / f"pair-{i}-{mode}"
                    write_run(root, True)
                    pair.append(root)
                    summary = json.loads((root / "summary.json").read_bytes())
                    run = summary["runs"][0]
                    summary.update(motion=True, prepareAhead=True, workerObservation=mode)
                    camera = dict(view="hero", mode="showcase-tour", showcaseTour=True)
                    summary["cameras"]["bistro-showcase"] = run["camera"] = camera
                    directory = root / LABEL
                    launch = json.loads((directory / "launch.json").read_bytes())
                    start = datetime(2026, 12, 12, tzinfo=timezone.utc) + timedelta(seconds=2*i + (j ^ (i % 2)))
                    launch.update(camera=camera, processStartedAtUtc=start.isoformat(), elapsedMs=900,
                                  processExitedAtUtc=(start + timedelta(milliseconds=900)).isoformat())
                    launch["arguments"].append("--showcase-tour")
                    launch["environment"].update(RVX_SHOWCASE_PREPARE_AHEAD="1",
                                                 RVX_SHOWCASE_WORKER_OBSERVATION=mode)
                    sample = json.loads((directory / "sample.json").read_bytes())
                    sample["showcaseTour"] = True
                    series = json.loads((directory / "frames.json").read_bytes())
                    for row in series["rows"]:
                        row["preparedAhead"] = True
                        observed = frame()["graphSetup"]["worker"]
                        observed["requested"] = mode
                        for point in observed["points"].values():
                            point.update(priority=0, threadCycles=row["tick"] * 4000 + point["threadCycles"])
                        row["graphSetup"]["worker"] = observed
                    for name, data, key in (("frames.json", series, "frameSeriesSha256"),
                                            ("sample.json", sample, "reportSha256"),
                                            ("launch.json", launch, "launchSha256")):
                        raw = encode(data)
                        (directory / name).write_bytes(raw)
                        run[key] = worker.digest(raw)
                    (root / "summary.json").write_bytes(encode(summary))
                pairs.append(pair)
            report = worker.compare(pairs, motion=True)
            self.assertTrue(report["diagnosticOnly"])
            self.assertEqual([p["first"] for p in report["pairs"]], ["normal", "performance"] * 2)
            self.assertEqual(report["pairs"][0]["performance"]["acceptedBySampledClasses"]["1"]["frames"], 300)
            with self.assertRaises(ValueError):
                worker.compare(pairs)

    def test_motion_pairs_reject_different_per_tick_work(self):
        def load(i, requested, *, motion):
            self.assertTrue(motion)
            start = datetime(2026, 12, 12, tzinfo=timezone.utc) + timedelta(seconds=i)
            return dict(start=start, end=start+timedelta(milliseconds=900),
                        identity={"motionWorkSha256": str(i == 5)},
                        run=dict(runId=str(i), policy=requested,
                                 metrics={"accepted": {"meanMs": 12, "p95Ms": 16}}))

        with patch.object(worker, "load", load), self.assertRaisesRegex(ValueError, "workload changed"):
            worker.compare([(0, 1), (3, 2), (4, 5), (7, 6)], motion=True)

    def test_cross_run_scheduling_guards(self):
        def load(i, expected):
            start = datetime(2026, 12, 12, tzinfo=timezone.utc) + timedelta(seconds=i)
            return dict(start=start, end=start+timedelta(milliseconds=900), identity={"scene": 1},
                        run=dict(runId=str(i), policy=expected,
                                 metrics={"accepted": {"meanMs": 11 if expected == "normal" else 12, "p95Ms": 16}}))
        pairs = [(0, 1), (3, 2), (4, 5), (7, 6)]
        def changed(i, expected):
            result = load(i, expected)
            result["identity"]["configuration"] = ["seed=1" if i != 2 else "seed=2"]
            return result
        with patch.object(worker, "load", changed):
            with self.assertRaisesRegex(ValueError, "workload changed"):
                worker.compare(pairs)
        with patch.object(worker, "load", load):
            self.assertEqual(worker.compare(pairs)["metrics"]["accepted"]["fasterPairs"], 4)
            for bad in (pairs[:2], [(0, 1)] * 4, [(0, 1), (2, 3), (4, 5), (6, 7)]):
                with self.assertRaises(ValueError):
                    worker.compare(bad)


if __name__ == "__main__":
    main()

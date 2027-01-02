"""Failure and chronology checks for paired GPU shader studies."""

from datetime import datetime, timedelta, timezone
import json
from pathlib import Path
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from test_diagnose_showcase import LABEL, encode, write_run
import compare_gpu_variants as compare


class VariantTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.pairs = [(root / f"a{i}", root / f"b{i}") for i in range(4)]
        epoch = datetime(2026, 1, 1, tzinfo=timezone.utc)
        for i, pair in enumerate(self.pairs):
            for side, folder in enumerate(pair):
                write_run(folder, False)
                time = epoch + timedelta(seconds=2*i + (side ^ (i % 2)))
                self.rewrite(folder, time, str(side + 1))

    def rewrite(self, folder, start, value):
        path = folder / LABEL / "launch.json"
        launch = json.loads(path.read_bytes())
        summary = folder / "summary.json"
        data = json.loads(summary.read_bytes())
        inventory = data["shaderHashes"]["dx12"]
        inventory[0]["sha256"] = value * 64
        digest = compare.digest(encode(inventory))
        data["shaderInventoryHashes"]["dx12"] = digest
        launch.update(startedAtUtc=start.isoformat(), elapsedMs=950, shaderInventorySha256=digest)
        path.write_bytes(encode(launch))
        data["runs"][0]["launchSha256"] = compare.digest(path.read_bytes())
        summary.write_bytes(encode(data))

    def test_exact_window_supersedes_legacy_estimate_and_rejects_partial_data(self):
        record = dict(startedAtUtc="2026-12-12T00:02:00Z", elapsedMs=4000)
        start, end, kind = compare.launch_window(record)
        self.assertEqual(kind, "legacy-estimate")
        record["processStartedAtUtc"] = "2026-12-12T00:02:02Z"
        with self.assertRaisesRegex(ValueError, "Incomplete"):
            compare.launch_window(record)
        record["processExitedAtUtc"] = "2026-12-12T00:02:06Z"
        self.assertEqual(compare.launch_window(record),
                         (start + timedelta(seconds=2), end + timedelta(seconds=2), "process"))

    def install_limits(self, folder, maximum=2400, timeout=600000):
        path = folder / LABEL / "launch.json"
        launch = json.loads(path.read_bytes())
        summary = folder / "summary.json"
        data = json.loads(summary.read_bytes())
        launch["arguments"].extend(["--ready-max-frames", str(maximum), "--ready-timeout-ms", str(timeout)])
        data["readyLimits"] = {"maxFrames": maximum, "timeoutMs": timeout}
        sample = folder / LABEL / "sample.json"
        report = json.loads(sample.read_bytes())
        report["readiness"].update(waitRequested=True, maximumFrames=maximum, timeoutMs=timeout)
        sample.write_bytes(encode(report))
        data["runs"][0]["reportSha256"] = compare.digest(sample.read_bytes())
        path.write_bytes(encode(launch))
        data["runs"][0]["launchSha256"] = compare.digest(path.read_bytes())
        summary.write_bytes(encode(data))

    def test_recorded_readiness_is_part_of_the_gpu_comparison(self):
        for pair in self.pairs:
            for folder in pair:
                self.install_limits(folder, maximum=10000)
        result = compare.compare(self.pairs)
        self.assertEqual(result["identity"]["readyLimits"], {"maxFrames": 10000, "timeoutMs": 600000})
        summary = self.pairs[-1][-1] / "summary.json"
        data = json.loads(summary.read_bytes())
        data["readyLimits"]["maxFrames"] = 2400
        summary.write_bytes(encode(data))
        with self.assertRaisesRegex(ValueError, "readiness"):
            compare.compare(self.pairs)

    def test_unmatched_and_incomplete_readiness_limits_are_rejected(self):
        for i, pair in enumerate(self.pairs):
            for folder in pair:
                self.install_limits(folder, timeout=300000 if i == 3 else 600000)
        with self.assertRaisesRegex(ValueError, "Different"):
            compare.compare(self.pairs)
        folder = self.pairs[0][0]
        path = folder / LABEL / "launch.json"
        launch = json.loads(path.read_bytes())
        launch["arguments"] = launch["arguments"][:-2]
        path.write_bytes(encode(launch))
        summary = folder / "summary.json"
        data = json.loads(summary.read_bytes())
        data["runs"][0]["launchSha256"] = compare.digest(path.read_bytes())
        summary.write_bytes(encode(data))
        with self.assertRaisesRegex(ValueError, "ready-timeout"):
            compare.load_run(folder)

    def test_readiness_matches_effective_host_budget_even_for_legacy_summary(self):
        folder = self.pairs[0][0]
        self.install_limits(folder)
        path = folder / "summary.json"
        summary = json.loads(path.read_bytes())
        limits = summary.pop("readyLimits")
        path.write_bytes(encode(summary))
        self.assertEqual(compare.load_run(folder)["identity"]["readyLimits"], limits)
        sample = folder / LABEL / "sample.json"
        report = json.loads(sample.read_bytes())
        for changed in ({"maximumFrames": 512}, {"waitRequested": False}, {"timeoutMs": None}):
            with self.subTest(changed=changed):
                revised = dict(report, readiness={**report["readiness"], **changed})
                sample.write_bytes(encode(revised))
                summary["runs"][0]["reportSha256"] = compare.digest(sample.read_bytes())
                path.write_bytes(encode(summary))
                with self.assertRaisesRegex(ValueError, "readiness"):
                    compare.load_run(folder)

    def test_fixed_order_and_equal_values(self):
        data = compare.compare(self.pairs)
        self.assertEqual([r["order"] for r in data["pairs"]], ["AB", "BA", "AB", "BA"])
        self.assertEqual(data["terminal"]["fasterPairs"], 0)
        self.assertEqual(len(data["passes"]), 2)
        self.assertEqual(data["terminal"]["pairedDeltaMs"], [0] * 4)

    def test_delta_uses_the_two_members_of_each_pair(self):
        item = lambda x: {"meanMs": x, "p95Ms": 2 * x}
        out = compare.deltas([(item(3), item(2)), (item(7), item(3)),
                              (item(2), item(9)), (item(8), item(5))])
        self.assertEqual(out["medianPairedDeltaMs"], -2)
        self.assertEqual(out["fasterPairs"], 3)
        self.assertEqual(out["referenceP95Ms"], [6, 14, 4, 16])

    def test_same_order_or_overlapping_intervals_are_rejected(self):
        start = datetime(2026, 1, 1, 0, 0, 2, tzinfo=timezone.utc)
        self.rewrite(self.pairs[1][0], start, "1")
        with self.assertRaisesRegex(ValueError, "alternating"):
            compare.compare(self.pairs)
        self.rewrite(self.pairs[1][1], start + timedelta(seconds=1), "2")
        with self.assertRaisesRegex(ValueError, "alternating"):
            compare.compare(self.pairs)

    def test_repetition_missing_pairs_and_inventory_drift_are_rejected(self):
        with self.assertRaisesRegex(ValueError, "at least four"):
            compare.compare(self.pairs[:2])
        with self.assertRaisesRegex(ValueError, "Repeated run"):
            compare.compare([self.pairs[0]] * 4)
        self.rewrite(self.pairs[1][1], datetime(2026, 1, 1, 0, 0, 2, tzinfo=timezone.utc), "4")
        with self.assertRaisesRegex(ValueError, "drift"):
            compare.compare(self.pairs)


if __name__ == "__main__":
    unittest.main()

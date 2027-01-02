"""CPU checks for archived executable identity and exact replay evidence."""

from copy import deepcopy
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import velocity_run as velocity


def frame_series():
    rows = []
    for i in range(120):
        sequence, timestamp = 301+i, 100+i*32
        row = dict(tick=61+i, sourceFrameSequence=sequence, presentIntervalNs=10_000_000,
                   cpuNs={phase: 2_000_000 for phase in velocity.profile.bench.CPU_PHASES},
                   memoryQuerySupported=True,
                   gpu=dict(completionValue=401+i, timestampFrequency=1000, timestampValidBits=64,
                            elapsedTimestampTicks=9, startTimestamp=timestamp, endTimestamp=timestamp+9,
                            terminalCriticalPathMs=9.),
                   work={**dict.fromkeys(velocity.profile.bench.WORK_COUNTERS, 0),
                         "visibleObjects": 424, "opaqueDraws": 420, "directionalShadowDraws": 1000,
                         "packetReferenceCount": 450, "packetReferenceBytes": 450*240, "gpuSceneAllocationBytes": 2048},
                   submission=dict(selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                                   directOpaqueDraws=420, indirectOpaqueBatches=0, indirectSourcePackets=0))
        if sequence % 30 == 0:
            row["deviceLocalMemory"] = dict(budgetBytes=1024, usageBytes=256+i, queryNs=10)
        rows.append(row)
    return dict(schema="RVX.SampleBenchmarkFrameSeries", schemaVersion=1, runId="c7-test", sample="rainfall-gorge",
                view="walkthrough", renderPath="direct", showcaseProfile="realtime",
                presentIntervalClock=velocity.profile.bench.CLOCK, surfaceGeneration=1, warmupFrames=60,
                requestedMeasuredFrames=120, cpuSampleCount=120, gpuSampleCount=120, rows=rows)


def add_setup(document):
    for row in document["rows"]:
        row["graphSetup"] = {"sequence": row["sourceFrameSequence"], "events": [
            {"scope": "pass", "name": "ObjectVelocityPass", "ns": 300, "create": {}},
            {"scope": "phase", "name": "BuildRenderGraph", "ns": 1200, "create": {}},
            {"scope": "record", "name": "ObjectVelocityPass", "ns": 100, "create": {}},
            {"scope": "phase", "name": "RenderAcceptedFrame", "ns": 5000, "create": {}},
        ]}
        row["hostNs"] = dict.fromkeys(velocity.HOST_FIELDS, 10)
        row["handoffNs"] = dict.fromkeys(velocity.HANDOFF_FIELDS, 10)
    document["rows"][0]["graphSetup"]["events"][0]["create"] = {
        "buffer": {"calls": 1, "ns": 100, "requestedBytes": 256}}
    return document


class VelocityRunTests(unittest.TestCase):
    def setUp(self):
        shortened = patch.multiple(velocity, LAST_TICK=180, COUNT=120)
        shortened.start()
        self.addCleanup(shortened.stop)

    def test_archived_image_and_exact_dll_set_are_pinned(self):
        with TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            before = root / "before"
            before.mkdir()
            image = before / velocity.gorge.STOCK.name
            dll = before / "runtime.dll"
            image.write_bytes(b"production candidate")
            dll.write_bytes(b"production dependency")
            identity = {"imageSHA256": velocity.gorge.digest(image), "sourceCommit": "1"*40, "sourceDigest": "2"*64,
                        "stock": str(velocity.gorge.STOCK), "dlls": {str(dll): velocity.gorge.digest(dll)}}
            velocity.gorge.write(before / "identity.json", identity)
            with patch.object(velocity, "HOME", root):
                self.assertEqual(velocity.identity_for("before")[:2], (image, identity))
                (before / "unexpected.dll").touch()
                with self.assertRaisesRegex(ValueError, "DLL dependency"):
                    velocity.identity_for("before")
                (before / "unexpected.dll").unlink()
                dll.write_bytes(b"completely different")
                with self.assertRaisesRegex(ValueError, "Input changed"):
                    velocity.identity_for("before")

    def test_arguments_and_environment_keep_archived_identity_and_trace_isolation(self):
        with patch.object(velocity, "COUNT", 2049):
            args = velocity.arguments(Path("C7/fresh"), Path("DX12"))
        self.assertEqual(args[0], str(velocity.gorge.STOCK))
        self.assertEqual(args[args.index("--frames")+1], "2049")
        self.assertEqual(args[args.index("--view")+1], "walkthrough")
        self.assertFalse({"--screenshot", "--capture-tick", "--validation", "--showcase-tour"}.intersection(args))
        self.assertIn("--no-validation", args)
        identity = {"sourceCommit": "1"*40}
        bench = velocity.settings_for("bench", "c7-test", identity)
        trace = velocity.settings_for("trace", "c7-test", identity)
        self.assertEqual(trace.pop("RVX_SHOWCASE_SETUP_TIMING"), "1")
        self.assertEqual(trace, bench)
        self.assertEqual(bench["RVX_VALIDATION_SOURCE_COMMIT"], identity["sourceCommit"])

    def test_raw_timing_traces_and_production_measurements_are_separate(self):
        baseline = frame_series()
        trace = add_setup(deepcopy(baseline))
        result, sequences, work = velocity.check_profile(baseline, "c7-test", 420, "bench")
        self.assertEqual((sequences[0], sequences[-1]), (301, 420))
        self.assertEqual(result["meanFps"], 100.)
        traced, traced_sequences, traced_work = velocity.check_profile(trace, "c7-test", 420, "trace")
        self.assertEqual((traced_sequences, traced_work), (sequences, work))
        self.assertNotIn("meanFps", traced)
        self.assertEqual(traced["velocitySetup"]["framesPresent"], 120)
        self.assertGreater(traced["velocitySetup"]["creations"]["buffer"]["calls"]["max"], 0)
        with self.assertRaisesRegex(ValueError, "setup trace"):
            velocity.check_profile(trace, "c7-test", 420, "bench")
        trace["rows"][-1]["graphSetup"]["events"].pop(2)
        with self.assertRaisesRegex(ValueError, "record ObjectVelocityPass"):
            velocity.check_profile(trace, "c7-test", 420, "trace")

    def test_tick_work_digest_separates_direct_and_memory_changes(self):
        before = frame_series()
        after = deepcopy(before)
        for row in after["rows"]:
            row["sourceFrameSequence"] += 180
        identity = velocity.workload(before)
        self.assertEqual(velocity.workload(after), identity)
        after["rows"][10]["work"]["gpuSceneAllocationBytes"] += 128
        work = velocity.workload(after)
        self.assertEqual(work["directSha256"], identity["directSha256"])
        self.assertNotEqual(work["gpuSceneSha256"], identity["gpuSceneSha256"])
        after["rows"][10]["work"]["directionalShadowDraws"] -= 1
        self.assertNotEqual(velocity.workload(after)["directSha256"], identity["directSha256"])
        after["rows"][-1]["tick"] -= 1
        with self.assertRaisesRegex(ValueError, "logical tick"):
            velocity.workload(after)

    def test_fixed_period_reports_trace_cost_without_fps(self):
        document = frame_series()
        period = {"middle": (100, 102)}
        self.assertEqual(velocity.summarize_periods(document, period)["middle"]["meanFps"], 100.)
        add_setup(document)
        with self.assertRaisesRegex(ValueError, "qualify FPS"):
            velocity.summarize_periods(document, period)
        trace = velocity.summarize_periods(document, period, kind="trace")["middle"]
        self.assertEqual(trace["tickRange"], [100, 102])
        self.assertEqual(trace["velocitySetupBufferCalls"]["max"], 0)
        self.assertNotIn("meanFps", trace)


if __name__ == "__main__":
    unittest.main()

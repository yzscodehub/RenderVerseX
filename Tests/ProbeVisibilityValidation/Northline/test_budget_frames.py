import json
import unittest

import numpy as np

from budget_frames import CLOCK, CLOCK_MODULUS, CPU_PHASES, WARMUP, check_series


RUN = "g295-test"


def valid_series():
    sequences = np.arange(102, 222, dtype=np.uint64)
    rows = []
    for tick, sequence in enumerate(sequences.tolist(), WARMUP+1):
        start = 2**58 + sequence * 20_000_000
        rows.append(dict(tick=tick, sourceFrameSequence=sequence, presentIntervalNs=10_000_000,
                         cpuNs={phase: 5_000_000 if phase == "accepted" else 1000 for phase in CPU_PHASES},
                         gpu=dict(completionValue=3 * sequence, timestampFrequency=1_000_000_000,
                                  timestampValidBits=64, startTimestamp=start, endTimestamp=start+6_000_000,
                                  elapsedTimestampTicks=6_000_000, terminalCriticalPathMs=6.),
                         submission=dict(selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                                         directOpaqueDraws=15, indirectOpaqueBatches=0, indirectSourcePackets=0),
                         work=dict(visibleObjects=20, packetReferenceCount=30, packetReferenceBytes=8880,
                                   opaqueDraws=15, directionalShadowDraws=25, localShadowDraws=5,
                                   gpuSceneAllocationBytes=131072, gpuSceneUploadBytes=0),
                         memoryQuerySupported=True))
        if sequence % 30 == 0:
            rows[-1]["deviceLocalMemory"] = dict(budgetBytes=1 << 33, usageBytes=(1 << 30) + sequence, queryNs=2000)
    return dict(schema="RVX.SampleBenchmarkFrameSeries", schemaVersion=1, runId=RUN, sample="roadside-station",
                view="bay", renderPath="direct", showcaseProfile="realtime", presentIntervalClock=CLOCK,
                surfaceGeneration=1, warmupFrames=WARMUP, requestedMeasuredFrames=120,
                cpuSampleCount=120, gpuSampleCount=120, rows=rows), sequences


class BudgetFrameTests(unittest.TestCase):
    def test_valid_series_keeps_independent_clocks_and_phases(self):
        document, sequences = valid_series()
        result = check_series(document, RUN, sequences)
        all_frames = result["all"]
        for name, value in (("presentIntervalMs", 10.), ("cpuAcceptedMs", 5.), ("gpuTerminalCriticalPathMs", 6.)):
            self.assertEqual(all_frames[name], dict(mean=value, p95=value, p99=value, max=value))
        self.assertTrue(all_frames["meetsRealtimeBudget"])
        self.assertEqual(all_frames["meanFps"], 100.)
        self.assertEqual(all_frames["overBudgetPresentFrames"], [])
        phases = result["phases"]
        self.assertEqual([phase["motionTickRange"] for phase in phases.values()],
                         [[1, 24], [25, 48], [49, 72], [73, 96], [97, 120], [97, 105]])
        self.assertEqual([phase["frameCount"] for phase in phases.values()], [24, 24, 24, 24, 24, 9])
        self.assertEqual(result["work"]["packetReferenceCount"], {"min": 30, "max": 30})
        memory = result["deviceLocalMemory"]
        self.assertEqual([x["sourceFrameSequence"] for x in memory["samples"]], [120, 150, 180, 210])
        self.assertEqual(memory["peakUsageBytes"], (1 << 30) + 210)
        json.dumps(result, allow_nan=False)

    def test_nearest_rank_and_exact_budget_threshold(self):
        document, sequences = valid_series()
        for row, present in zip(document["rows"][113:], [16_670_000]+[18_000_000]*5+[20_000_000], strict=True):
            row["presentIntervalNs"] = present
        result = check_series(document, RUN, sequences)
        self.assertEqual(result["all"]["presentIntervalMs"]["p95"], 16.67)
        self.assertEqual(result["all"]["presentIntervalMs"]["p99"], 18.)
        self.assertTrue(result["all"]["meetsRealtimeBudget"])
        self.assertFalse(result["phases"]["returnedHold"]["meetsRealtimeBudget"])
        self.assertEqual(result["all"]["overBudgetPresentFrameCount"], 6)
        self.assertEqual([f["motionTick"] for f in result["all"]["overBudgetPresentFrames"]], list(range(115, 121)))

    def test_valid_budget_miss_is_reported(self):
        document, sequences = valid_series()
        for row in document["rows"]:
            row["presentIntervalNs"] = 16_670_000
        result = check_series(document, RUN, sequences)
        self.assertEqual(result["all"]["overBudgetPresentFrameCount"], 0)
        self.assertLess(result["all"]["meanFps"], 60)
        self.assertFalse(result["all"]["meetsRealtimeBudget"])

    def test_reject_invalid_document_and_external_sequences(self):
        for key, value in (("schemaVersion", True), ("sample", "bistro-showcase"), ("view", "hero"),
                           ("renderPath", "gpu-driven"), ("showcaseProfile", "cinematic"), ("surfaceGeneration", 0),
                           ("warmupFrames", 59), ("requestedMeasuredFrames", 119), ("cpuSampleCount", 119),
                           ("gpuSampleCount", 119), ("presentIntervalClock", "host"), ("runId", "other")):
            with self.subTest(key=key):
                document, sequences = valid_series()
                document[key] = value
                with self.assertRaisesRegex(ValueError, key):
                    check_series(document, RUN, sequences)
        document, sequences = valid_series()
        with self.assertRaisesRegex(ValueError, "uint64"):
            check_series(document, RUN, sequences.astype(np.int64))
        with self.assertRaisesRegex(ValueError, "logical tick or physical sequence mismatch"):
            check_series(document, RUN, sequences+1)
        sequences[30] = sequences[29]
        with self.assertRaisesRegex(ValueError, "discontinuous"):
            check_series(document, RUN, sequences)

    def test_reject_missing_or_inconsistent_frame_evidence(self):
        bad_rows = (("tick", 62, "logical tick"), ("sourceFrameSequence", 103, "physical sequence"),
                    ("presentIntervalNs", 0, "presentIntervalNs"), ("gpu", None, "missing gpu"),
                    ("graphSetup", {}, "detailed setup trace"), ("preparedAhead", 1, "prepared-ahead"),
                    ("memoryQuerySupported", 1, "memory-query support"),
                    ("deviceLocalMemory", {}, "sample cadence"))
        for key, value, reason in bad_rows:
            with self.subTest(key=key):
                document, sequences = valid_series()
                document["rows"][0][key] = value
                with self.assertRaisesRegex(ValueError, reason):
                    check_series(document, RUN, sequences)
        document, sequences = valid_series()
        document["rows"][0]["cpuNs"]["accepted"] = 0
        with self.assertRaisesRegex(ValueError, "invalid accepted"):
            check_series(document, RUN, sequences)
        document, sequences = valid_series()
        document["rows"][18].pop("deviceLocalMemory")
        with self.assertRaisesRegex(ValueError, "sample cadence"):
            check_series(document, RUN, sequences)
        document, sequences = valid_series()
        document["rows"][18]["deviceLocalMemory"]["usageBytes"] = 0
        with self.assertRaisesRegex(ValueError, "invalid usageBytes"):
            check_series(document, RUN, sequences)
        document["rows"].pop()
        with self.assertRaisesRegex(ValueError, "number of frame-series rows"):
            check_series(document, RUN, sequences)

    def test_reject_tier_fallback_and_bad_work_counters(self):
        for group, key, value, reason in (
            ("submission", "executedTier", "Instanced", "tier or fallback"),
            ("submission", "tierFallbackReason", "Unavailable", "tier or fallback"),
            ("submission", "indirectSourcePackets", 1, "indirect work"),
            ("work", "opaqueDraws", 14, "draw workload"),
            ("work", "visibleObjects", 0, "draw workload"),
            ("work", "packetReferenceBytes", 8881, "packet-reference stride"),
            ("work", "gpuSceneUploadBytes", -1, "invalid gpuSceneUploadBytes"),
        ):
            with self.subTest(key=key):
                document, sequences = valid_series()
                document["rows"][2][group][key] = value
                with self.assertRaisesRegex(ValueError, reason):
                    check_series(document, RUN, sequences)

    def test_reject_corrupted_gpu_join_clock_or_signal(self):
        for key, value, reason in (("completionValue", 306, "signal did not advance"),
                                   ("elapsedTimestampTicks", 5999999, "timestamp span"),
                                   ("timestampValidBits", 63, "timestamp width"),
                                   ("terminalCriticalPathMs", float("nan"), "raw clock"),
                                   ("terminalCriticalPathMs", float("inf"), "raw clock"),
                                   ("terminalCriticalPathMs", 6.02, "raw clock")):
            with self.subTest(key=key, value=value):
                document, sequences = valid_series()
                document["rows"][1]["gpu"][key] = value
                with self.assertRaisesRegex(ValueError, reason):
                    check_series(document, RUN, sequences)
        document, sequences = valid_series()
        document["rows"][1]["gpu"].update(timestampFrequency=500_000_000, terminalCriticalPathMs=12.)
        with self.assertRaisesRegex(ValueError, "frequency changed"):
            check_series(document, RUN, sequences)
        document, sequences = valid_series()
        previous, corrupt = (row["gpu"] for row in document["rows"][:2])
        corrupt.update(startTimestamp=previous["startTimestamp"], endTimestamp=previous["endTimestamp"])
        with self.assertRaisesRegex(ValueError, "overlapped or ran backwards"):
            check_series(document, RUN, sequences)

    def test_graphics_timestamp_wrap_and_memory_pressure_are_valid(self):
        document, sequences = valid_series()
        for index, row in enumerate(document["rows"]):
            start = CLOCK_MODULUS - 1_000_000 + index * 20_000_000
            row["gpu"].update(startTimestamp=start % CLOCK_MODULUS, endTimestamp=(start+6_000_000) % CLOCK_MODULUS)
        document["rows"][18]["deviceLocalMemory"]["budgetBytes"] = 1 << 29
        result = check_series(json.loads(json.dumps(document)), RUN, sequences)
        self.assertEqual(result["all"]["gpuTerminalCriticalPathMs"]["mean"], 6.)
        first = result["deviceLocalMemory"]["samples"][0]
        self.assertGreater(first["usageBytes"], first["budgetBytes"])


if __name__ == "__main__":
    unittest.main()

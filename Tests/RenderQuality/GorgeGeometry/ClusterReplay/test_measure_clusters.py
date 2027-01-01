"""Offline guards for the timing-only Gorge host."""
from copy import deepcopy
import unittest

import measure_clusters as timing


class Measurement(unittest.TestCase):
    def test_submission_order_is_significant(self):
        rows = [dict(node=n, mesh=211, inputCount=460416, submittedCount=201600, firstIndex=0,
                     decision="selected") for n in (66, 76)]
        self.assertNotEqual(timing.draw_shape(rows), timing.draw_shape(rows[::-1]))

    def test_measured_draw_matches_exact_completion_and_replay_shape(self):
        record = dict(node=66, mesh=211, inputCount=460416, submittedCount=201600, firstIndex=0,
                      decision="selected", qualified=1, completion=82)
        frame = dict(tick=61, gpu={"completionValue":82})
        frame["submission"] = dict(selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                                   directOpaqueDraws=400, indirectOpaqueBatches=0, indirectSourcePackets=0)
        frame["work"] = {name:4096 for name in timing.profile.bench.WORK_COUNTERS}
        frame["work"].update(opaqueDraws=400, visibleObjects=400)
        shape = timing.draw_shape([record])
        control = {"opaqueDraws":400}
        checked, reduction = timing.check_native_ranges(dict(rows=[frame]), {(12, 66):record}, [12], shape, control)
        self.assertEqual(checked, [frame["work"]])
        self.assertEqual(reduction, [(460416 - 201600)//3])
        for field, value in (("decision", "projection-fallback"), ("completion", 81), ("qualified", 0)):
            with self.subTest(field=field), self.assertRaises(ValueError):
                timing.check_native_ranges(dict(rows=[frame]), {(12, 66):dict(record, **{field:value})},
                                           [12], shape, control)

    def runs(self):
        runs, work = [], {}
        for i, (name, arm) in enumerate(timing.ORDER, start=1):
            spans = dict(mean=4., p95=4., p99=4., max=4.)
            runs.append(dict(tag=name, arm=arm, device="test GPU", wallStartNs=i*10, wallEndNs=i*10+8,
                             upload=dict(bufferSha256="a"*64, selectedBytes=4, ranges=[]),
                             measured=dict(meanFps=160., timestampFrequency=100_000_000,
                                           presentReturnIntervalMs=spans, cpuAcceptedMs=spans,
                                           gpuTerminalCriticalPathMs=spans,
                                           deviceLocalMemory=dict(peakObservedUsageBytes=4))))
            work[name] = [{key:1 for key in timing.profile.bench.WORK_COUNTERS}]
        return runs, work

    def test_reverse_always_reports_source_to_replay_delta(self):
        runs, values = self.runs()
        reordered = [runs[i] for i in (1, 0, 3, 2)]
        for i, run in enumerate(reordered):
            run.update(wallStartNs=2*i+1, wallEndNs=2*i+2)
            run["measured"]["meanFps"] = 120. if run["arm"] == "replay" else 100.
        series = {r["tag"]:values[r["tag"]] for r in reordered}
        pairs, _ = timing.compare_runs(reordered, series, reverse=True)
        for pair in pairs:
            self.assertAlmostEqual(pair["meanFpsChangePercent"], 20.)
        with self.assertRaises(ValueError):
            timing.compare_runs(reordered, series)

    def test_both_pairs_report_slower_result_without_discarding_it(self):
        runs, work = self.runs()
        runs[1]["measured"]["meanFps"] = runs[2]["measured"]["meanFps"] = 120.
        pairs, _ = timing.compare_runs(runs, work)
        self.assertEqual([p["meanFpsChangePercent"] for p in pairs], [-25., -25.])
        self.assertEqual(pairs[-1]["source"], "source-2")

    def test_requires_nonoverlapping_order_and_same_resident_bytes(self):
        runs, work = self.runs()
        for item in ("wallStartNs", "tag", "upload"):
            drift = deepcopy(runs)
            if item == "upload":
                drift[-1][item]["selectedBytes"] += 4
            else:
                drift[-1][item] = drift[-2][item]
            with self.subTest(item=item), self.assertRaises(ValueError):
                timing.compare_runs(drift, work)

    def test_separates_gpu_scene_bookkeeping_from_draw_population(self):
        runs, work = self.runs()
        work["replay-1"][0]["gpuSceneAllocationBytes"] += 4096
        _, changes = timing.compare_runs(runs, work)
        self.assertEqual(changes["replay-1"]["gpuSceneAllocationBytes"], 1)
        work["replay-1"][0]["opaqueDraws"] += 1
        with self.assertRaisesRegex(ValueError, "non-geometry scene work"):
            timing.compare_runs(runs, work)


if __name__ == "__main__":
    unittest.main()

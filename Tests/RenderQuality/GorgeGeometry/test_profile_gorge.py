"""CPU checks for the Gorge profile launch and evidence join."""

import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

import profile_gorge as profile


def pass_fixture():
    names = ("DirectionalShadowPass", "GBufferPass")
    frames = []
    for i in range(300):
        start = 100 + 32 * i
        frames.append(dict(sampleIndex=i, submittedFrame=61+i, completedFrame=61+i,
            sourceFrameSequence=1001+i, completionValue=61+i, timestampFrequency=1000, timestampValidBits=64,
            receiptSha256=f"{i+1:064x}", selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
            directOpaqueDraws=424, indirectOpaqueBatches=0, indirectSourcePackets=0, visibleObjects=424,
            directionalShadowDraws=1101, localShadowDraws=0, terminalStart=start, terminalEnd=start+9, terminalMs=9.,
            graphStart=start+1, graphEnd=start+7, graphMs=6.,
            passes=[dict(executionIndex=0, passName=names[0], startTimestamp=start+1, endTimestamp=start+3,
                         elapsedTimestampTicks=2, durationMs=2.),
                    dict(executionIndex=1, passName=names[1], startTimestamp=start+3, endTimestamp=start+7,
                         elapsedTimestampTicks=4, durationMs=4.)]))
    return dict(schema="RVX.ShowcaseGpuPassReport", schemaVersion=1, diagnosticOnly=True, queueMode="GraphicsOnly",
                runId="n0-test", sample="rainfall-gorge", view="hero", backend="dx12", adapterName=profile.ADAPTER,
                driverVersion="1.0", osBuild="test", capabilityHash="1"*64,
                manifestSha256=profile.ASSETS[profile.gorge.MANIFEST], pipeline="deferred", showcaseProfile="realtime",
                renderPath="direct", sourceCommit="2"*40, preset=profile.gorge.PRESET, quality="high", width=2560,
                height=1440, seed=2713, fixedNumerator=1, fixedDenominator=60, startTick=24, warmupFrames=60,
                measuredFrames=300, passSchemaHash=profile.passes.schema_hash(names), frames=frames)


def bench_fixture():
    rows = []
    for i in range(120):
        sequence = 301+i
        start = 100 + 32 * i
        row = dict(tick=61+i, sourceFrameSequence=sequence, presentIntervalNs=10_000_000,
                   cpuNs={phase: 2_000_000 for phase in profile.bench.CPU_PHASES}, memoryQuerySupported=True,
                   gpu=dict(completionValue=61+i, timestampFrequency=1000, timestampValidBits=64,
                            elapsedTimestampTicks=9, startTimestamp=start, endTimestamp=start+9,
                            terminalCriticalPathMs=9.),
                   work={**dict.fromkeys(profile.bench.WORK_COUNTERS, 0), "opaqueDraws": 424,
                         "packetReferenceCount": 450, "packetReferenceBytes": 450*240, "visibleObjects": 424},
                   submission=dict(selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                                   directOpaqueDraws=424, indirectOpaqueBatches=0, indirectSourcePackets=0))
        if sequence % 30 == 0:
            row["deviceLocalMemory"] = dict(budgetBytes=1024, usageBytes=256+i, queryNs=10)
        rows.append(row)
    return dict(schema="RVX.SampleBenchmarkFrameSeries", schemaVersion=1, runId="n0-test", sample="rainfall-gorge",
                view="hero", renderPath="direct", showcaseProfile="realtime", presentIntervalClock=profile.bench.CLOCK,
                surfaceGeneration=1, warmupFrames=60, requestedMeasuredFrames=120, cpuSampleCount=120,
                gpuSampleCount=120, rows=rows)


class GorgeProfileTests(unittest.TestCase):
    def test_launches_separate_graphics_and_benchmark_modes(self):
        for kind in ("passes", "bench"):
            argv = profile.arguments(Path("N0/fresh"), Path("DX12"), kind, "forest")
            self.assertIn("--no-validation", argv)
            self.assertFalse({"--screenshot", "--capture-window", "--validation", "--showcase-tour"}.intersection(argv))
            self.assertEqual(argv[argv.index("--frames")+1], "24" if kind == "passes" else "120")
            self.assertEqual("--capture-tick" in argv, kind == "passes")
            self.assertEqual("--benchmark-frame-series" in argv, kind == "bench")

    def test_guards_use_measured_sequences_and_exact_index_totals(self):
        with TemporaryDirectory() as temp:
            path = Path(temp) / "guards.csv"
            payload = ",".join(profile.GUARD_FIELDS) + "\n"
            payload += "10,400,0,0,0,0,0,0,0\n11,424,5,10,453,454,2302080,605220,1\n"
            path.write_text(payload, encoding="ascii")
            guards = profile.read_guards(path)
            self.assertEqual(profile.check_guards(guards, [11], [424], "hero")["totalRows"], 2)
            with self.assertRaisesRegex(ValueError, "frame 12"):
                profile.check_guards(guards, [12], [424], "hero")
            with self.assertRaisesRegex(ValueError, "frame 11"):
                profile.check_guards(guards, [11], [423], "hero")
            guards[11]["wallIndices"] += 1
            with self.assertRaisesRegex(ValueError, "frame 11"):
                profile.check_guards(guards, [11], [424], "hero")
            path.write_text(payload + payload.splitlines()[-1] + "\n", encoding="ascii")
            with self.assertRaisesRegex(ValueError, "duplicate"):
                profile.read_guards(path)

    def test_official_pass_timing_and_presentation_identity(self):
        document = pass_fixture()
        raw = json.dumps(document).encode()
        summary, sequences, draws = profile.check_passes(raw, "2"*40, "n0-test", "hero", 1300)
        self.assertEqual([sequences[0], sequences[-1]], [1001, 1300])
        self.assertEqual(set(draws), {424})
        self.assertEqual(summary["terminal"]["p95Ms"], 9.)
        self.assertEqual(summary["passes"][0]["passName"], "GBufferPass")
        with self.assertRaisesRegex(ValueError, "final presented"):
            profile.check_passes(raw, "2"*40, "n0-test", "hero", 1301)

    def test_official_bench_join_and_negative(self):
        document = bench_fixture()
        summary, sequences, draws = profile.check_bench(document, "n0-test", "hero", 420)
        self.assertEqual([sequences[0], sequences[-1]], [301, 420])
        self.assertEqual(set(draws), {424})
        self.assertEqual(summary["meanFps"], 100.)
        self.assertEqual(summary["cpuAcceptedMs"]["p95"], 2.)
        self.assertEqual(summary["gpuTerminalCriticalPathMs"]["p95"], 9.)
        self.assertEqual(len(summary["deviceLocalMemory"]["samples"]), 4)
        document["rows"][0]["preparedAhead"] = True
        with self.assertRaisesRegex(ValueError, "prepared-ahead"):
            profile.check_bench(document, "n0-test", "hero", 420)
        document["rows"][0].pop("preparedAhead")
        document["rows"][-1]["gpu"]["completionValue"] = 1
        with self.assertRaisesRegex(ValueError, "lost the GPU timeline"):
            profile.check_bench(document, "n0-test", "hero", 420)


if __name__ == "__main__":
    unittest.main()

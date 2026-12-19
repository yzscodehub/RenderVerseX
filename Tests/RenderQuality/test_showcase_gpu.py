"""Synthetic reports for the independent Graphics-only GPU pass summary."""

from contextlib import redirect_stderr
import hashlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest


sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "Samples/RenderVerseSamples/Tools"))
import summarize_showcase_gpu as gpu


def report():
    names = ("Shadow", "树冠", "Shadow")
    schema = 0xcbf29ce484222325
    for byte in b"\xff".join(s.encode() for s in ("3", "0", names[0], "1", names[1], "2", names[2], "")):
        schema = ((schema ^ byte) * 0x100000001b3) % (2 ** 64)
    frames = []
    for i in range(300):
        # Keep timestamps above the range of exactly representable doubles.
        start = 2 ** 60 + i * 32
        first = 0 if i < 150 else 8
        passes = []
        cursor = start + 2
        for j, ticks in enumerate((first, 6, 9 - first)):
            passes.append(dict(executionIndex=j, passName=names[j], startTimestamp=cursor,
                               endTimestamp=cursor + ticks, elapsedTimestampTicks=ticks, durationMs=ticks))
            cursor += ticks + 1
        frames.append(dict(sampleIndex=i, sourceFrameSequence=i + 900, submittedFrame=i + 61,
                           completedFrame=i + 61, completionValue=1800 + 2 * i,
                           timestampFrequency=1000, timestampValidBits=64, receiptSha256=f"{i+1:064x}",
                           selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                           directOpaqueDraws=4, indirectOpaqueBatches=0, indirectSourcePackets=0,
                           visibleObjects=5, directionalShadowDraws=3, localShadowDraws=0,
                           terminalStart=start, terminalEnd=start + 21, terminalMs=21,
                           graphStart=start + 2, graphEnd=start + 19, graphMs=17, passes=passes))
    return dict(schema="RVX.ShowcaseGpuPassReport", schemaVersion=1, diagnosticOnly=True,
                queueMode="GraphicsOnly", runId="trace", sample="bistro-showcase", view="hero",
                backend="dx12", adapterName="test", driverVersion="1", osBuild="test",
                capabilityHash="a" * 64, manifestSha256="b" * 64, sourceCommit="c" * 40,
                preset="win_x64_release", quality="high", pipeline="deferred", showcaseProfile="realtime",
                renderPath="direct", width=2560, height=1440, seed=2612, fixedNumerator=1,
                fixedDenominator=60, startTick=24, warmupFrames=60, measuredFrames=300,
                passSchemaHash=schema, frames=frames)


def encoded(data):
    return json.dumps(data, ensure_ascii=False).encode("utf-8")


class ShowcaseGpuTests(unittest.TestCase):
    def test_individual_occurrences_and_per_frame_totals(self):
        raw = encoded(report())
        summary = gpu.summarize(raw)
        self.assertEqual(summary["schema"], "RVX.ShowcaseGpuPassSummary")
        self.assertIs(summary["diagnosticOnly"], True)
        self.assertEqual(summary["sourceSha256"], hashlib.sha256(raw).hexdigest())
        self.assertEqual(summary["firstSourceFrameSequence"], 900)
        self.assertEqual(summary["lastSourceFrameSequence"], 1199)
        self.assertEqual(summary["terminal"]["meanMs"], 21)
        self.assertEqual(summary["graph"]["meanMs"], 17)
        self.assertEqual([p["executionIndex"] for p in summary["passes"]], [1, 2, 0])
        self.assertEqual([p["meanMs"] for p in summary["passes"]], [6, 5, 4])
        self.assertEqual([p["p95Ms"] for p in summary["passes"]], [6, 9, 8])
        self.assertEqual(summary["passes"][2]["p50Ms"], 4)
        self.assertEqual(summary["perFrameTotalsByName"][0],
                         dict(passName="Shadow", executionsPerFrame=2, meanMs=9, p50Ms=9, p95Ms=9))

    def test_gpu_driven_requires_stable_tier(self):
        data = report()
        data.update(renderPath="gpu-driven", backend="vulkan", pipeline="forward-plus")
        for frame in data["frames"]:
            frame.update(selectedTier="GPUResidentScene", executedTier="GPUResidentScene",
                         directOpaqueDraws=0, indirectOpaqueBatches=2, indirectSourcePackets=9)
        self.assertEqual(gpu.summarize(encoded(data))["executedTier"], "GPUResidentScene")
        data["frames"][17].update(selectedTier="IndirectGrouped", executedTier="IndirectGrouped")
        with self.assertRaises(ValueError):
            gpu.summarize(encoded(data))

    def test_rejects_missing_fields_and_untrusted_metadata(self):
        for key, value in (("schemaVersion", True), ("queueMode", "MultiQueue"),
                           ("diagnosticOnly", 1), ("measuredFrames", 299), ("warmupFrames", 0),
                           ("capabilityHash", "x" * 64), ("manifestSha256", ""), ("sourceCommit", "main"),
                           ("adapterName", None), ("passSchemaHash", 1), ("fixedDenominator", 0),
                           ("view", " "), ("renderPath", "auto"), ("quality", "medium")):
            with self.subTest(key=key), self.assertRaises(ValueError):
                data = report()
                if value is None:
                    del data[key]
                else:
                    data[key] = value
                gpu.summarize(encoded(data))
        data = report()
        data["frames"].pop()
        with self.assertRaises(ValueError):
            gpu.summarize(encoded(data))
        with self.assertRaises(ValueError):
            gpu.summarize(b'{"queueMode":"MultiQueue",' + encoded(report())[1:])

    def test_rejects_misaligned_frames_and_timestamps(self):
        for key, value in (("sourceFrameSequence", 900), ("submittedFrame", 61),
                           ("completedFrame", 63), ("sampleIndex", 0), ("completionValue", 1800),
                           ("timestampFrequency", 0), ("timestampValidBits", 32),
                           ("receiptSha256", f"{1:064x}"), ("receiptSha256", "0" * 64),
                           ("selectedTier", "IndirectGrouped"), ("tierFallbackReason", "Failure"),
                           ("indirectSourcePackets", 1), ("visibleObjects", True),
                           ("localShadowDraws", -1), ("directionalShadowDraws", 2 ** 32),
                           ("terminalMs", float("nan")), ("graphMs", 16), ("passes", [])):
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                data = report()
                data["frames"][1][key] = value
                gpu.summarize(encoded(data))
        for key, value in (("executionIndex", 2), ("passName", "Changed"), ("durationMs", 7),
                           ("elapsedTimestampTicks", 5), ("endTimestamp", 0)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                data = report()
                data["frames"][1]["passes"][1][key] = value
                gpu.summarize(encoded(data))
        for kind in ("overlap", "outside", "graph", "clock", "zero"):
            with self.subTest(kind=kind), self.assertRaises(ValueError):
                data = report()
                frame = data["frames"][1]
                start = frame["terminalStart"]
                if kind == "overlap":
                    frame["passes"][2].update(startTimestamp=start + 7, elapsedTimestampTicks=12,
                                              durationMs=12)
                elif kind == "outside":
                    frame.update(terminalEnd=start + 18, terminalMs=18)
                elif kind == "graph":
                    frame.update(graphStart=start + 1, graphMs=18)
                elif kind == "clock":
                    frame.update(terminalStart=start - 16, terminalMs=37)
                else:
                    frame["passes"][0].update(startTimestamp=0, endTimestamp=0)
                gpu.summarize(encoded(data))

    def test_cli_writes_only_new_files_after_validation(self):
        with tempfile.TemporaryDirectory() as temp, redirect_stderr(io.StringIO()):
            source = Path(temp) / "gpu-passes.json"
            output = Path(temp) / "summary.json"
            args = [str(source), "--output", str(output)]
            source.write_bytes(b"{}")
            with self.assertRaises(SystemExit):
                gpu.main(args)
            self.assertFalse(output.exists())
            source.write_bytes(encoded(report()))
            gpu.main(args)
            self.assertEqual(json.loads(output.read_bytes())["queueMode"], "GraphicsOnly")
            output.write_bytes(b"preserve")
            with self.assertRaises(SystemExit):
                gpu.main(args)
            self.assertEqual(output.read_bytes(), b"preserve")


if __name__ == "__main__":
    unittest.main()

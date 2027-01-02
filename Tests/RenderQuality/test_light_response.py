"""Acceptance boundaries for the fixed-camera light-response diagnostic."""
import copy
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "Samples/RenderVerseSamples/Tools"))
import analyze_light_response as tool


class ResponseTests(unittest.TestCase):
    def test_peak_channel_and_exclusive_roi_edges(self):
        left = bytes(4 * 2 * 3)
        right = bytearray(left)
        right[3] = 1
        right[7] = 4
        right[11] = 5
        right[18] = 9
        stats = tool.compare_pixels(left, right, 4, 2, (2, 0, 4, 1))
        self.assertEqual(stats["inside"]["changed"], 2)
        self.assertEqual(stats["inside"]["peak"], 5)
        self.assertEqual(stats["inside"]["aboveFour"], 1)
        self.assertEqual(stats["inside"]["mae"], 1.5)
        self.assertEqual(stats["outside"]["aboveOne"], 1)
        self.assertEqual(stats["far"]["changed"], 2)

    def test_wrong_shape_and_invalid_roi_rejected(self):
        for size, roi in [(5, (0, 0, 1, 1)), (6, (0, 0, 3, 1)), (6, (0, 0, 0, 1))]:
            with self.assertRaises(ValueError):
                tool.compare_pixels(bytes(6), bytes(size), 2, 1, roi)

    def test_equal_damage_in_both_arms_is_not_an_improvement(self):
        def result(count, mae):
            return {"inside": {"aboveFour": count, "mae": mae}}
        values = dict(control=result(10, 1), local=result(0, 0), versusUntouched=result(20, 2))
        metrics = tool.summarize(2603, values)
        self.assertEqual(metrics["matchedReduction"], 1)
        self.assertEqual(metrics["untouchedReduction"], -1)
        self.assertFalse(metrics["improvesUntouched"])
        values["versusUntouched"] = result(9, 2)
        self.assertFalse(tool.summarize(9457, values)["improvesUntouched"])
        values["control"] = result(0, 0)
        self.assertIsNone(tool.summarize(9457, values)["untouchedReduction"])

    def test_distributed_weighting_requires_exact_frame_and_no_reset(self):
        tick, seed, sequence = 107, 9457, (1 << 32) + 75
        effective = (tick - 1) ^ ((seed * 0x9E3779B9) & 0xffffffff)
        words = [0] * 58
        words[12:15] = [0x32425047, 75, 1]
        words[44:48] = [2560, 1440, 4, effective]
        row = dict(mode="pulse", cutEnabled=True, switched=False, candela=20,
                   lightPosition=[1.05, 2.32, -3.45], tick=tick, logicalTick=tick,
                   simulationTick=tick - 1, deterministicSeed=seed, state="20",
                   effectiveSeed=effective, cutTriggered=True, diffuseGIInvalidSamples=0,
                   failureMask=0, sceneRevision=8, appliedSceneRevision=8, requiredSceneRevision=8,
                   taaHistorySampled=True, taaHistoryResetReasons=0, words=words)
        for name in ("frameSequence lastPublishedFrameSequence lastSubmittedFrameSequence "
                     "lastPresentedFrameSequence receiptFrameSequence pointFrameSequence diffuseGIFrameSequence "
                     "diffuseGIHistoryFrameSequence taaFrameSequence").split():
            row[name] = sequence
        for name in ("continuous historyOK lightOK taaOK taaExecuted taaHistoryCommitted "
                     "diffuseGICompleted diffuseGIHistoryCommitted").split():
            row[name] = True

        def verify(duration):
            tool.check_frame(row, tick, sequence, seed, "20", True, "pulse", duration)

        verify(8)
        with self.assertRaisesRegex(ValueError, "Wrong light step"):
            verify(1)
        for name in ("taaHistoryResetReasons", "lastSubmittedFrameSequence", "failureMask"):
            row[name] += 1
            with self.assertRaises(ValueError):
                verify(8)
            row[name] -= 1
        words[14] = 0
        with self.assertRaisesRegex(ValueError, "Invalid GI"):
            verify(8)

    def test_receipt_requires_exact_presented_frame(self):
        frame = dict(frameSequence=1200, sceneRevision=8, surfaceGeneration=2, configurationRevision=3)
        view = dict(sceneRuntimeId=6, cameraEntityPacked=4)
        execution = dict(available=True, presented=True, executionSucceeded=True, succeeded=True,
                         build={"sourceCommit": "abc"}, backend="dx12", frameIdentity=frame, viewIdentity=view)
        receipt = dict(satisfied=True, deterministicSeed=9457, captureTick=120, cameraBookmarkId="hero",
                       observedPipeline="deferred", requestedPipeline="deferred", manifestContentSha256="def",
                       captureCarryingFrameSequence=1200, captureSceneRevision=8, captureSurfaceGeneration=2,
                       captureConfigurationRevision=3, captureSceneRuntimeId=6, captureCameraEntityPacked=4,
                       renderExecutionReceipt=execution)
        probe = dict(sampling="cone", lightId="1", frameSequence=1200, receiverPixels=1)
        report = dict(visualContractReceipt=receipt, renderDiagnostics={"pointBounce": probe})
        last = dict(**frame, **view, lightId="1")
        identity = dict(commit="abc", manifest="def")
        tool.check_receipt(report, last, 9457, identity)
        for owner, field in [(receipt, "captureTick"), (receipt, "captureCarryingFrameSequence"),
                             (frame, "sceneRevision"), (view, "sceneRuntimeId"), (execution, "presented")]:
            original = owner[field]
            owner[field] = 0
            with self.assertRaises(ValueError):
                tool.check_receipt(report, last, 9457, identity)
            owner[field] = original

    def test_missing_or_duplicate_case(self):
        doc = dict(schema="RVX.LightResponse.v1", roi=tool.ROI, tick=100,
                   cases=[dict(seed=2603, mode="pulse", local=False)] * 16)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "index.json"
            path.write_text(json.dumps(doc), encoding="utf8")
            with self.assertRaisesRegex(ValueError, "Missing or duplicate"):
                tool.analyze(path)

    def test_sequences_ignore_only_echoed_sequence_in_gi_words(self):
        keys = ("viewBits projectionBits jitter effectiveSeed cameraIdentity cameraCutRevision temporalEpoch "
                "surfaceGeneration configurationRevision lightId lightEntityPacked sceneRuntimeId objectCount "
                "taaHistorySampled taaHistoryCommitted targetEV100 adaptedEV100 diffuseGIHistorySampled "
                "sceneRevision").split()
        left = [dict(**dict.fromkeys(keys, 1), words=[0] * 58) for _ in range(120)]
        right = copy.deepcopy(left)
        right[99]["words"][13:15] = [44, 10]
        tool.compare_rows(left, right, True)
        right[99]["words"][32] += 1
        with self.assertRaisesRegex(ValueError, "GI result at 100"):
            tool.compare_rows(left, right, False)
        right[99]["words"][32] = 0
        right[1]["jitter"] = 2
        with self.assertRaisesRegex(ValueError, "jitter"):
            tool.compare_rows(left, right, True)


if __name__ == "__main__":
    unittest.main()

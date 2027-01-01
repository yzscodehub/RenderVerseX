"""Rejection cases for the private Vulkan ray observations."""
import unittest
from unittest.mock import patch

import numpy as np

import gorge_ray_source as audit


class RayRecordTests(unittest.TestCase):
    def setUp(self):
        self.words = np.zeros(1024, "<u4")
        self.words[:4] = (0x52565831, 11, 2560, 1440)
        self.words[51] = 120
        self.row = dict(frameSequence=900, requestId=1, adaptiveResult=dict(seed=11))
        self.tiles = np.zeros((57600, 8), "<u4")

    def blocks(self):
        return [f"RVX_PATH_TRACE frame=900 request=1 block={i} data=".encode() +
                self.words[i*128:(i+1)*128].tobytes().hex().encode() for i in range(8)]

    def read(self, lines):
        with patch.object(audit.capture, "work", return_value={"directions": 120}):
            return next(audit.words(b"\n".join(lines), [self.row]))

    def test_request_frame_phase_and_coverage_are_bound(self):
        lines = self.blocks()
        np.testing.assert_array_equal(self.read(lines), self.words)
        for case in (lines[::-1], lines[1:], lines+[lines[0]],
                     [lines[0].replace(b"900 ", b"901 ")]+lines[1:],
                     [lines[0].replace(b"request=1", b"request=2")]+lines[1:]):
            with self.assertRaises(ValueError):
                self.read(case)
        for off in (0, 1, 2, 3, 51):
            self.words[off] += 1
            with self.subTest(off=off), self.assertRaises(ValueError):
                self.read(self.blocks())
            self.words[off] -= 1

    def test_trace_must_match_fallback_mask_ray_and_hit_coordinates(self):
        self.words[64:68] = (635, 836, 997, 11)
        with self.assertRaises(ValueError):
            audit.evidence(self.words, self.tiles)
        self.tiles[33359, 1] = 1 << 3
        result = audit.evidence(self.words, self.tiles)
        self.assertIsNone(result["pixels"]["635,836"]["triangle"])
        self.assertIsNone(result["pixels"]["7,1176"])
        for off in (0, 1, 3, 16, 23):
            self.words[64+off] += 1
            with self.subTest(off=off), self.assertRaises(ValueError):
                audit.evidence(self.words, self.tiles)
            self.words[64+off] -= 1
        self.words[64+56] = 1
        self.words[64+57] = 23
        with self.assertRaises(ValueError):
            audit.evidence(self.words, self.tiles)
        self.words[64+215] = 23
        self.assertIsNotNone(audit.evidence(self.words, self.tiles)["pixels"]["635,836"]["triangle"])

    def test_window_rejects_frame_alias_epoch_drift_and_wrong_final_image(self):
        visual = dict(cameraBookmarkId="walkthrough", captureTick=900, captureSceneRevision=36,
                      captureCameraEntityPacked=1, captureConfigurationRevision=3, captureSceneRuntimeId=1,
                      captureSurfaceGeneration=1)
        report = dict(visualContractReceipt=visual, presentedFrameSequence=1600, renderDiagnostics=dict(temporalEpoch=5))
        item = dict(imageSha256="c"*64)
        rows = [dict(tick=tick, image=audit.STEM+(f"-frame-{tick}" if tick < 900 else "")+".ppm",
                     imageSha256="c"*64, frameSequence=tick+700, temporalEpoch=5, cameraIdentity=1,
                     configurationRevision=3, sceneRuntimeId=1, surfaceGeneration=1, sourceSceneRevision=36,
                     fallbackUsed=False, taaExecuted=True, aoExecuted=True, aoConsumed=True, iblExecuted=True,
                     historyCommitted=True, historySampled=True, stationaryRasterCoverage=False, historyResetReasons=0)
                for tick in range(898, 901)]
        audit.check_window(rows, report, item)
        for i, key, value in ((1, "image", rows[0]["image"]), (1, "temporalEpoch", 4), (2, "imageSha256", "f"*64)):
            old = rows[i][key]
            rows[i][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.check_window(rows, report, item)
            rows[i][key] = old

    def test_first_frame_requires_all_four_valid_issued_rays(self):
        pts = {f"{x},{y}": dict(direction=[0, 0x3f800000, 0x80000000], segments=[[0]*19+[1]]) for x, y in audit.PIXELS}
        frames = [dict(trace=dict(pixels=pts))]
        audit.require_sources(frames)
        entry = pts["635,836"]
        entry["segments"][0][19] = 0
        with self.assertRaises(ValueError):
            audit.require_sources(frames)
        entry["segments"][0][19] = 1
        for word in (0, 1, 0x80000000, 0x7f800000, 0x7fc00000, 0x40000000, 0x100000000, -1, True):
            with self.subTest(word=word), patch.dict(entry, direction=[word, 0, 0]), self.assertRaises(ValueError):
                audit.require_sources(frames)
        later = dict(pts)
        later["635,836"] = None
        audit.require_sources([*frames, dict(trace=dict(pixels=later))])
        later["635,836"] = dict(entry, direction=[0, 1, 0])
        with self.assertRaises(ValueError):
            audit.require_sources([*frames, dict(trace=dict(pixels=later))])
        del pts["635,836"]
        with self.assertRaises(ValueError):
            audit.require_sources(frames)

    def test_clean_native_log_does_not_override_disabled_or_failed_report(self):
        native = dict(schemaVersion=1, available=True, readComplete=True, passed=True, warningCount=0, errorCount=0,
                      corruptionCount=0, messageCount=0, schema="RVX.VulkanValidation", validationEnabled=True,
                      messengerCreated=True, coverage="warning-error-through-instance-destruction")
        diagnostics = dict(nativeValidationEnabled=True, nativeValidationAvailable=True,
                           nativeValidationReadComplete=True, nativeValidationWarningCount=0,
                           nativeValidationErrorCount=0, nativeValidationCorruptionCount=0)
        audit.check_device(native, diagnostics)
        for key, value in (("nativeValidationEnabled", False), ("nativeValidationErrorCount", 1)):
            with patch.dict(diagnostics, {key: value}), self.assertRaises(ValueError):
                audit.check_device(native, diagnostics)


if __name__ == "__main__":
    unittest.main()

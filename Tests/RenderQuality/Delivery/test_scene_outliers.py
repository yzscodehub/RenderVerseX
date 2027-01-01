"""Small offline controls for scene_outliers. No native execution or archived frames."""
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import scene_outliers as analysis


def rgb(w=15, h=13):
    return np.zeros((h, w, 3), dtype=np.uint8)


class OutlierEvidence(unittest.TestCase):
    def test_exact_bands_signed_values_and_roi_accounting(self):
        a, b = rgb(), rgb()
        a[0, :3, 0] = [16, 17, 64]
        b[-1, -1, 2] = 65
        b[6, 8, 1] = 255
        report = analysis.report_pair(analysis.channels(a, b))
        self.assertEqual((report["over16"]["pixels"], report["over64"]["pixels"]), (4, 2))
        self.assertEqual(report["worstPoint"]["dx12"], [0, 0, 0])
        self.assertEqual(report["worstPoint"]["vulkan"], [0, 255, 0])
        self.assertEqual(len(report["regions"]), 16)
        self.assertEqual(sum(r["pixels"] for r in report["regions"]), 13*15)
        self.assertEqual(sum(r["over64"] for r in report["regions"]), 2)
        self.assertAlmostEqual(report["signedRgbMean"][0], -97/(13*15))
        self.assertEqual(report["over16"]["componentCount"], 3)
        self.assertEqual(report["over16"]["largest"][0]["rect"], [1, 0, 2, 1])
        self.assertEqual(report["over64"]["peakComponent"]["shape"], "singlePixel")

    def test_eight_connected_runs_match_independent_flood_fill(self):
        generator = np.random.default_rng(115)
        for density in (0.0, 0.12, 0.32, 0.50, 0.92, 1.0):
            for _ in range(10):
                mask = generator.random((19, 23)) < density
                coords = list(zip(*np.nonzero(mask)))
                labels = analysis.connectivity(mask)
                self.assertEqual(len(coords), len(labels))
                by_position = dict(zip(coords, labels))
                left, seen = set(coords), set()
                while left:
                    todo = [left.pop()]
                    label = by_position[todo[0]]
                    self.assertNotIn(label, seen)
                    seen.add(label)
                    while todo:
                        y, x = todo.pop()
                        self.assertEqual(by_position[y, x], label)
                        for dy in (-1, 0, 1):
                            for dx in (-1, 0, 1):
                                point = y+dy, x+dx
                                if point in left:
                                    left.remove(point)
                                    todo.append(point)

    def test_peak_is_distinct_from_largest_region_and_edge_excludes_self(self):
        a, b = rgb(80, 80), rgb(80, 80)
        a[0, 0] = [255, 255, 255]
        b[70, 70] = [255, 255, 255]
        b[10:42, 20:52, 0] = 72
        report = analysis.report_pair(analysis.channels(a, b))
        for key in ("over16", "over64"):
            row = report[key]
            self.assertEqual(row["peakComponent"]["shape"], "singlePixel")
            self.assertEqual(row["peakComponent"]["rect"], [0, 0, 1, 1])
            self.assertEqual(row["largest"][0]["shape"], "largeDense")
            self.assertEqual(row["largest"][0]["meanSignedRgb"], [72, 0, 0])
            self.assertEqual(row["areas"]["atLeast1024"]["pixels"], 1024)
            self.assertEqual(row["areas"]["one"]["pixels"], 2)
            self.assertEqual(row["sharedEdgePixels"], 0)
            self.assertEqual(row["vulkanLuma"]["bright"], 1)
            self.assertEqual(row["dx12Luma"]["bright"], 1)
            self.assertEqual(row["worstPoints"][1]["vulkanEdge"], 0)

    def test_shared_edge_and_control_overlap_do_not_wrap_or_subtract(self):
        a, b, old_a, old_b = rgb(), rgb(), rgb(), rgb()
        a[:, 6:] = b[:, 6:] = 100
        b[5, 6] = 200
        b[6, 0] = 80
        b[0, 0] = 90
        old_b[5, 6] = 90
        old_b[4, 2] = 88
        old_b[-1, -1] = 255
        data = analysis.channels(a, b)
        row = analysis.outliers(data, 64, analysis.channels(old_a, old_b))
        self.assertEqual(row["pixels"], 3)
        self.assertEqual(row["sharedEdgePixels"], 1)
        self.assertEqual(row["controlOverlap"], dict(samePixel=1, withinTwoPixels=2, controlPixels=3))
        self.assertEqual(row["peakComponent"]["peak"]["control"]["maxError"], 90)
        self.assertEqual(row["peakComponent"]["peak"]["maxError"], 100)

    def test_empty_and_repeated_frame_rejected_or_explicit(self):
        image = rgb()
        row = analysis.report_pair(analysis.channels(image, image))
        self.assertIsNone(row["worstPoint"])
        self.assertIsNone(row["over16"]["peakComponent"])
        self.assertEqual(row["over64"]["largest"], [])
        with self.assertRaises(ValueError):
            analysis.index_pairs(["dx12", "dx12"], str, {"dx12", "vulkan"})
        with self.assertRaises(ValueError):
            analysis.channels(image, image[:2])

    def test_pair_requires_matching_api_tick_and_camera(self):
        a = dict(backend="dx12", tick=8, profile="realtime", camera={"entity": 1},
                 viewIdentity={}, frameIdentity={"sceneRevision": 3}, history={})
        b = dict(a, backend="vulkan", frameIdentity={"sceneRevision": 4})
        self.assertFalse(analysis.cross_api([(a,None), (b,None)])["sameSceneRevision"])
        for change in (dict(tick=120), dict(backend="dx12"), dict(camera={"entity": 2}), dict(profile="cinematic")):
            with self.assertRaises(ValueError):
                analysis.cross_api([(a,None), (dict(b, **change),None)])

    def test_registered_report_requires_hash_path_and_matching_command(self):
        path = analysis.HOME/"test.json"
        artifact = path.relative_to(analysis.scene.ROOT).as_posix()
        task = dict(id="test", required=True, expectedArtifact=artifact, command="check")
        evidence = dict(verificationId="test", artifact=artifact, artifactSha256=analysis.digest(b"{}"),
                        command="check", exitCode=0, result="passed")
        ledger = dict(features=[dict(id="gfx-24", verification=[task], evidence=[evidence])])
        with patch.object(Path, "resolve", lambda p, **kwargs:p), patch.object(Path,"read_bytes",return_value=b"{}"):
            self.assertEqual(analysis.registered(path, ledger, "test")[0], {})
            for key, value in (("command", "other"), ("artifactSha256", "1"*64), ("result", "failed"),
                               ("exitCode", 1), ("artifact", "test.json")):
                old = evidence[key]
                evidence[key] = value
                with self.assertRaises(ValueError):
                    analysis.registered(path, ledger, "test")
                evidence[key] = old


if __name__ == "__main__":
    unittest.main()

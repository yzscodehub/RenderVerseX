"""Offline tests for the Rainfall Gorge inputs and CPU setup measurements."""

import copy
import hashlib
from pathlib import Path
import sys
import tempfile
import unittest

import numpy as np


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "Scripts/Assets"))
sys.path.insert(0, str(ROOT / "Samples/RenderVerseSamples/Tools"))
import generate_rainfall_gorge as gorge
import rainfall_gorge_sources as scans
from summarize_render_setup import summarize


class GorgeQualityTests(unittest.TestCase):
    def test_cook_follows_runtime_path_and_river(self):
        scene = gorge.read_layout()
        route = gorge.walk_samples(scene)
        for point in scene["walkthrough"]["waypoints"]:
            self.assertLess(np.min(np.linalg.norm(route - point, axis=1)), 1e-6)
        self.assertTrue(np.all(np.diff(route[:, 2]) < 0))
        self.assertGreater(np.min(route[:, 1] - gorge.ground_height(scene, route[:, 0], route[:, 2])), 1.0)
        z = np.linspace(-127, 127, 509)
        center, water, width = gorge.river(scene, z)
        self.assertTrue(np.all(gorge.ground_height(scene, center, z) < water - .25))
        for side in (-1, 1):
            edge = gorge.ground_height(scene, center + side * width, z)
            self.assertTrue(np.all(edge > water + .09))

    def test_terrain_lod_boundary_samples_survive_mixed_steps(self):
        scene = gorge.read_layout()
        for a, b in ((0, 1), (1, 2), (2, 1)):
            first = gorge.patch_geometry(scene, -32, -32, a)
            second = gorge.patch_geometry(scene, 0, -32, b)
            def edge(mesh):
                xyz, normals = mesh[:2]
                return np.unique(np.column_stack((xyz, normals))[xyz[:, 0] == 0], axis=0)
            np.testing.assert_array_equal(edge(first), edge(second))

    def test_normal_and_index_validation(self):
        data = np.array([[0, 0, 0, 0, 2, 0, 0, 0], [0, 0, 1, 0, 2, 0, 0, 1],
                         [1, 0, 0, 0, 2, 0, 1, 0]], dtype=np.float32)
        valid = np.array([[0, 1, 2], [0, 0, 1]], dtype=np.uint32)
        _, normal, _, index = scans.decode_mesh(data, valid)
        np.testing.assert_array_equal(index, [0, 1, 2])
        np.testing.assert_allclose(normal[:, 1], 1)
        with self.assertRaises(ValueError):
            scans.decode_mesh(data, valid + 1)
        with self.assertRaises(ValueError):
            scans.decode_mesh(data * np.nan, valid)

    def test_sky_is_linear_and_the_hotspot_matches_the_sun(self):
        rgb = np.ones((128, 256, 3), np.float32)
        rgb[41:44, 70:74] = 12
        light = gorge.normalize(np.asarray(gorge.read_layout()["sunDirectionToLight"]))
        result = scans.orient_sky(rgb, light)
        y, x = np.unravel_index(result[:, :, 0].argmax(), result.shape[:2])
        elevation = (.5 - (y + .5) / result.shape[0]) * np.pi
        azimuth = ((x + .5) / result.shape[1] - .5) * 2 * np.pi
        observed = [np.cos(elevation) * np.cos(azimuth), np.sin(elevation), np.cos(elevation) * np.sin(azimuth)]
        self.assertGreater(np.dot(observed, light), .99)
        self.assertGreater(np.max(result), 1.0)
        self.assertLess(result[-1].max(), .2)

    def test_source_sha_rejects_changed_data_even_without_a_size_change(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            path = root / "scan.bin"
            path.write_bytes(b"abc")
            spec = dict(name=path.name, byteCount=3, sha256=hashlib.sha256(b"abc").hexdigest())
            self.assertEqual(scans.verified_file(root, spec), path)
            path.write_bytes(b"def")
            with self.assertRaises(ValueError):
                scans.verified_file(root, spec)


class SetupAttributionTests(unittest.TestCase):
    @staticmethod
    def sample():
        events = [
            dict(name="AtlasPage", scope="pass", ns=300, create={"buffer": dict(calls=1, ns=50, requestedBytes=48)}),
            dict(name="AtlasPage", scope="pass", ns=100, create={"buffer": dict(calls=2, ns=40, requestedBytes=128)}),
            dict(name="Shadow", scope="feature", ns=500, create={}),
            dict(name="BuildRenderGraph", scope="phase", ns=700, create={}),
            dict(name="RenderAcceptedFrame", scope="phase", ns=900, create={}),
        ]
        row = dict(tick=61, sourceFrameSequence=100, cpuNs=dict(graphBuild=720, accepted=1400),
                   graphSetup=dict(sequence=100, events=events))
        skipped = copy.deepcopy(row)
        skipped.update(tick=62, sourceFrameSequence=101)
        skipped["graphSetup"]["sequence"] = 101
        del skipped["graphSetup"]["events"][:3]
        return dict(schema="RVX.SampleBenchmarkFrameSeries", schemaVersion=1, runId="test",
                    showcaseProfile="realtime", requestedMeasuredFrames=2, cpuSampleCount=2, gpuSampleCount=2,
                    rows=[row, skipped], warmupFrames=60)

    def test_accumulates_repeated_names_per_frame_without_biasing_a_conditional_pass(self):
        entry, = summarize(self.sample())["pass"]
        self.assertEqual(entry["framesPresent"], 1)
        self.assertAlmostEqual(entry["inclusiveMs"]["mean"], .0002)
        self.assertEqual(entry["creations"]["buffer"]["calls"]["mean"], 1.5)
        self.assertEqual(entry["creations"]["buffer"]["requestedBytes"]["max"], 176)

    def test_corrupt_or_stale_data_fail_closed(self):
        for key in ("sequence", "timing", "calls"):
            sample = self.sample()
            trace = sample["rows"][0]["graphSetup"]
            if key == "sequence":
                trace["sequence"] += 1
            if key == "timing":
                trace["events"][-2]["ns"] = 721
            if key == "calls":
                trace["events"][0]["create"]["buffer"]["calls"] = -1
            with self.assertRaises(ValueError):
                summarize(sample)


if __name__ == "__main__":
    unittest.main()

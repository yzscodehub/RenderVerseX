import json
from pathlib import Path
import tempfile
import unittest

import numpy as np

import cook
import host
import quality
import study


class CameraMotionTests(unittest.TestCase):
    def test_both_conventions_predict_the_same_stable_history_uv(self):
        # Top-left pixel offsets corresponding to projection jitter.
        offsets = np.array([[-.0, -.1666667], [.25, .1666667], [-.25, -.3888889], [.375, -.0555556],
                            [-.125, .2777778], [.125, -.2777778], [-.375, .0555556], [.4375, .3888889]])
        sample = np.array([1234.5, 544.5])
        for shift in (np.zeros(2), np.array([1.125, -.667])):
            for now, prior in zip(offsets, np.roll(offsets, 1, axis=0), strict=True):
                motion = shift + now - prior
                raster = sample - motion
                old = raster-prior
                fixed = raster+now-prior
                np.testing.assert_allclose(fixed, sample-shift, atol=1.e-10, rtol=0)
                np.testing.assert_allclose(old-fixed, -now, atol=1.e-10, rtol=0)

    def test_change_is_isolated_and_rejects_source_drift(self):
        source = (cook.SOURCE/cook.PROGRAM).read_text(encoding="utf-8")
        phase = cook.change(source, "phase")
        long = cook.change(source, "long")
        self.assertEqual(phase.split("struct CurrentColorNeighborhood")[1],
                         source.split("struct CurrentColorNeighborhood")[1])
        self.assertIn("(currentRasterOffsetPixels - previousRasterOffsetPixels)", phase)
        self.assertEqual(long.replace("32.0 : 256.0", "8.0 : 256.0").replace("historyCount = 32.0;",
                                                                        "historyCount = 8.0;"), phase)
        for line in (" > 4.0 ||", " > 1.0)", "abs(depth - expectedDepth) > tolerance", "reactive < 0.001"):
            self.assertIn(line, phase)
        with self.assertRaises(ValueError):
            cook.change(phase, "phase")
        with self.assertRaises(ValueError):
            cook.change(source, "all")

    def test_host_is_scoped_to_room_tour_and_preserves_background(self):
        path = study.ROOT/host.RUNNER
        original = path.read_text(encoding="utf-8-sig")
        alternative = host.transform(path, original)
        self.assertEqual(alternative.count("ShouldFocusWindowOnShow()"), 1)
        self.assertIn('options.sampleId != "authored-living-room"', alternative)
        self.assertIn("holdTour ? motionEnd : motionTick", alternative)
        with self.assertRaises(ValueError):
            host.transform(path, alternative.replace("fixedBookmark = readBookmarkStamp();", ""))

    def test_first_and_final_pose_controls(self):
        def stamp(tick, moving):
            x = tick if moving else 120
            return "RVX_ROOM_CAMERA "+json.dumps(dict(
                mode="move120" if moving else "hold120", tick=tick, evaluatedTick=x,
                position=[x, 1, 2], target=[0, x, 4], nearPlane=.01, farPlane=100.,
                verticalFieldOfViewRadians=1., aspectRatio=16/9))
        logs = ["\n".join(stamp(tick, moving) for tick in (1, 120)) for moving in (True, False)]
        self.assertEqual(study.camera_control(logs[0], "move", 120), study.camera_control(logs[1], "hold", 120))
        for wrong in (logs[0].splitlines()[0], logs[0]+"\n"+logs[0], logs[1]):
            with self.assertRaises(ValueError):
                study.camera_control(wrong, "move", 120)

    def test_held_out_seed_never_contributes_to_reference(self):
        a = np.array([3., 5., 7., 101.])
        self.assertEqual(quality.reference(a, 3), 5.)
        a[3] = -100.
        self.assertEqual(quality.reference(a, 3), 5.)
        with self.assertRaises(ValueError):
            quality.reference(a[:3], 1)

    def test_post_process_must_belong_to_the_exact_presentation(self):
        sample = dict(mainView=True, presentedFrameAligned=True, frameFeatureSequence=7,
                      receiptFrameSequence=7, lastPresentedFrameSequence=7)
        quality.bind_frame(sample, 7)
        for key in sample:
            with self.assertRaises(ValueError):
                quality.bind_frame(dict(sample, **{key: 0}), 7)

    def test_final_evidence_verifier_reopens_the_named_capture(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            directory = root/"120-2603-hold"
            directory.mkdir()
            frame = directory/"frame.ppm"
            frame.write_bytes(b"sample")
            row = dict(tick=120, seed=2603, arm="hold", name=directory.name, files=study.files(directory))
            study.verify_files(root, [row])
            frame.write_bytes(b"other")
            with self.assertRaises(ValueError):
                study.verify_files(root, [row])

    def test_same_shader_key_does_not_prove_same_bytecode(self):
        original = dict(package={"Shaders/a": "original"})
        current = dict(backend="dx12", package={"Shaders/a": "phase"})
        report = dict(schema="RVX.Room.MotionShader.v1", variant="phase", backend="dx12",
                      baseline={"a": "original"}, changed={"a": "phase"}, passed=True)
        self.assertEqual(quality.bind_shader(current, report, original), ("a", "phase"))
        with self.assertRaises(ValueError):
            quality.bind_shader(current, dict(report, variant="long", changed={"a": "long"}), original)

    def test_edges_do_not_wrap_and_blur_cannot_pass(self):
        reference = np.zeros((8, 16), np.float32)
        reference[:, 8:] = 100
        edges = quality.gradient(reference)
        self.assertFalse(edges[:, [0, -1]].any())
        self.assertEqual(np.count_nonzero(edges), 16)
        before, after = quality.stats(reference+3, reference), quality.stats(reference+1, reference)
        self.assertFalse(quality.reject(before, after, .01))
        self.assertIn("edge contrast", quality.reject(before, dict(after, edgeRatio=.75), .01))
        self.assertIn("repeat", quality.reject(before, after, 1.5))


if __name__ == "__main__":
    unittest.main()

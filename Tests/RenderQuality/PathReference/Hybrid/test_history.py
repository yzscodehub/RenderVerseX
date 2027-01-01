"""Synthetic history observer checks. No executable launch or artifact writes."""
from pathlib import Path
import unittest

import numpy as np

import history as h


class HistoryTests(unittest.TestCase):
    def test_disjoint_grid_and_full_sensor(self):
        labels = np.zeros((8, 8), np.uint8)
        labels[2, 2] = labels[6, 2] = 1
        labels[2, 6] = labels[0, 0] = 2
        gi = np.zeros_like(labels)
        gi[2, 2] = gi[2, 6] = gi[6, 6] = gi[0, 0] = h.diagnostic.REASONS.index("depthMismatch")
        eligible = np.array([[True, True], [False, False]])
        out = h.region_counts(labels, gi, eligible)
        self.assertEqual(out["full"]["pixels"], 64)
        self.assertEqual(out["full"]["rejected"], 4)
        self.assertEqual(out["grid"]["rejected"], 3)
        self.assertEqual(out["grid"]["rejectedAndGiDepthMismatch"], 2)
        self.assertEqual(out["eligible"]["depthOrViewportAndGiDepthMismatch"], 1)
        self.assertEqual(out["ineligible"]["giDepthMismatch"], 1)
        self.assertEqual(out["ineligible"]["rejectedAndGiDepthMismatch"], 0)
        for key in out["grid"]:
            self.assertEqual(out["grid"][key], out["eligible"][key] + out["ineligible"][key])

    def test_bad_mask_or_labels(self):
        labels = np.zeros((8, 8), np.uint8)
        for mask in (np.ones((2,2), bool), np.ones((1,2), bool), np.ones((2,2), np.uint8)):
            with self.assertRaises((ValueError, RuntimeError, AssertionError)):
                h.region_counts(labels, labels, mask)
        labels[1,1] = 3
        with self.assertRaises((ValueError, RuntimeError, AssertionError)):
            h.region_counts(labels, labels, np.eye(2, dtype=bool))

    def test_fixed_launch(self):
        root = Path("test-run")
        for arm in h.ARMS:
            age = arm != "presentation"
            cmd = h.command(root, root / arm, root / "app", "vulkan", "a"*40, age)
            args, env = cmd["args"], cmd["settings"]
            self.assertEqual(args[0], str(root / "app" / "RenderVerseSamplesCooked.exe"))
            self.assertEqual(args[-1], "--showcase-tour")
            for key, value in (("--room-gi-seed","2603"), ("--frames","120"), ("--capture-tick","120"),
                               ("--width","2560"), ("--height","1440"), ("--backend","vulkan")):
                self.assertEqual(args.count(key), 1)
                self.assertEqual(args[args.index(key)+1], value)
            self.assertEqual(env["RVX_ROOM_RETRACE"], "copy")
            self.assertEqual(env["RVX_HYBRID_END"], "120")
            self.assertNotIn("RVX_HYBRID_HOLD", env)
            self.assertEqual("RVX_ROOM_AGE_REPORT" in env, age)
            if age:
                self.assertEqual(env["RVX_ROOM_AGE_REPORT"], str(root / arm / "age.json"))
        for backend, commit in (("dx12 --extra", "b"*40), ("vulkan", "bad")):
            with self.assertRaises((ValueError, RuntimeError, AssertionError)):
                h.command(root, root / "control", root / "app", backend, commit, True)

    def test_history_mass_and_coverage_must_survive_labels(self):
        labels = np.array([[[3,0], [1,1], [1,11]]], dtype=np.float32)
        mass = labels[...,0].copy()
        covered = np.array([[True,False,True]])
        counts = h.REASONS.classify(labels, mass, covered)
        self.assertEqual(counts["accepted"], 1)
        self.assertEqual(counts["depthMismatch"], 1)
        for badmass, mask in ((mass + 1, covered), (mass, ~covered)):
            with self.assertRaises((ValueError, RuntimeError, AssertionError)):
                h.REASONS.classify(labels, badmass, mask)


if __name__ == "__main__":
    unittest.main()

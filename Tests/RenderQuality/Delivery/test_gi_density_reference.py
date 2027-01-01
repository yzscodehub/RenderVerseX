"""Check input controls independently of the higher-density visual scores."""
from copy import deepcopy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

import gi_density_reference as audit
from test_gorge_sampling import rgb, window


class DensityTests(unittest.TestCase):
    def test_cli_explicitly_excludes_timing_and_visual_approval(self):
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)/"density.json"
            args = ["density", "--before", "a", "--after", "b", "--output", str(out)]
            with patch("sys.argv", args), patch.object(audit, "collect",
                    side_effect=lambda doc: doc.update(evidenceComplete=True, passed=True)):
                audit.main()
            report = json.loads(out.read_bytes())
            self.assertIs(report["diagnosticOnly"], True)
            self.assertIs(report["visualApproval"], False)
            self.assertIs(report["performanceQualification"], False)

    def setUp(self):
        self.left = window("alpha")
        self.left.update(finalViewIdentity={"cameraEntityPacked": 1}, deterministicSeed=2603)
        self.images = []
        for r in self.left["frames"]:
            r.update(sourceSceneRevision=3, transparentOrderHash=512, sceneRuntimeId=1, surfaceGeneration=1,
                     configurationRevision=3, temporalEpoch=5,
                     linear={k: {"plane": "a"*64} for k in audit.gi_stages.STAGES})
            self.images.append({k: np.ones(audit.gi_stages.GRID, dtype=np.int64) for k in audit.gi_stages.STAGES})
        self.right = deepcopy(self.left)

    def compare(self, equivalent=True):
        with patch.object(audit.audit, "read_rgb", rgb):
            return audit.compare(self.left, self.right, self.images, self.images, equivalent=equivalent)

    def test_exact_control_requires_identical_all_planes_and_work(self):
        self.assertTrue(self.compare()["matched"])
        self.right["frames"][1]["linear"]["spatial2"]["plane"] = "b"*64
        self.assertFalse(self.compare()["matched"])
        self.assertTrue(self.compare(False)["matched"])
        self.right = deepcopy(self.left)
        self.right["frames"][0]["sceneGI"]["shadowVisible"] += 1
        self.assertFalse(self.compare()["matched"])

    def test_higher_sample_count_is_not_the_equivalence_arm(self):
        for r in self.right["frames"]:
            r["sceneGISamples"] = 8
            self.assertEqual(audit.work(r)["directions"], 8 * r["sceneGI"]["receivers"])
            self.assertIsNone(audit.work(r)["transmission"])
        with self.assertRaises(ValueError):
            self.compare()
        self.assertTrue(self.compare(False)["matched"])
        self.right["frames"][0]["jitterY"] += .5
        self.assertFalse(self.compare(False)["matched"])

    def test_incomplete_reference_window_is_rejected(self):
        self.left["frames"].pop()
        with self.assertRaises(ValueError):
            self.compare(False)


if __name__ == "__main__":
    unittest.main()

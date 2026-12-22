"""Numerical and evidence checks for the offline Bistro material audit."""

import importlib.util
import hashlib
from pathlib import Path
import tempfile
import unittest

import numpy as np


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "Samples/RenderVerseSamples/Tools/audit_bistro_materials.py"
SPEC = importlib.util.spec_from_file_location("bistro_material_audit", SCRIPT)
AUDIT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(AUDIT)


class BistroMaterialAuditTests(unittest.TestCase):
    def test_srgb_midtones_and_roundtrip(self):
        self.assertAlmostEqual(AUDIT.read_srgb(.5), .21404114048223255, places=14)
        self.assertAlmostEqual(AUDIT.read_srgb(.01), .0007739938080495357, places=14)
        np.testing.assert_allclose(AUDIT.write_srgb(AUDIT.read_srgb(np.arange(256) / 255)),
                                   np.arange(256) / 255, atol=1e-14, rtol=0)

    def test_dielectric_and_metal_endpoints_and_linear_gloss_alpha(self):
        dielectric = np.array([.12, .30, .50, .25])
        base, metal, rough = AUDIT.expected_pbr(dielectric, np.full(3, .04), .8 * .5)
        np.testing.assert_allclose(base, dielectric, atol=1e-14, rtol=0)
        self.assertAlmostEqual(metal.item(), 0)
        self.assertAlmostEqual(rough.item(), .6)

        base, metal, rough = AUDIT.expected_pbr(np.array([0, 0, 0, 1]),
                                               np.array([.66, .36, .19]), 1)
        np.testing.assert_allclose(base, [.66, .36, .19, 1], atol=1e-14, rtol=0)
        self.assertAlmostEqual(metal.item(), 1)
        self.assertEqual(rough.item(), 0)

    def test_evidence_rejects_same_size_wrong_bytes(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            path = root / "sample.dds"
            path.write_bytes(b"abc")
            records = {
                "sample.dds": {"bytes": 3, "sha256": hashlib.sha256(b"abc").hexdigest()}
            }
            self.assertEqual(AUDIT.verify_file(root, "sample.dds", records), path.resolve())
            path.write_bytes(b"abd")
            with self.assertRaisesRegex(ValueError, r"SHA-256 or size mismatch"):
                AUDIT.verify_file(root, "sample.dds", records)


if __name__ == "__main__":
    unittest.main()

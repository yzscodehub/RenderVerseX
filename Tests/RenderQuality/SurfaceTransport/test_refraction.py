"""Independent geometry, negative model and evidence controls. No GPU or archived captures."""
import json
import math
from pathlib import Path
import sys
import tempfile
import unittest

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import backdrop
import material_fixture
import measure_refraction as audit


class Refraction(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix="rvx-snells-law-")
        cls.addClassCleanup(temp.cleanup)
        cls.root = Path(temp.name).resolve()
        parent, fixture = cls.root/"original", cls.root/"board"
        material_fixture.generate(parent)
        cls.manifest = backdrop.generate(parent, fixture)
        cls.boxes = audit.geometry(fixture)
        cls.regions = [audit.selection(box) for box in cls.boxes]

    def test_predeclared_rule_and_geometry_only_separability(self):
        self.assertEqual(audit.RULE, dict(borderFraction=0.1, minPixels=10000, minRmsCode=5.0,
            minCorrelation=0.55, minLead=0.08, minWinningQuadrants=3,
            minMedianDisplacementPixels=2.0, maxTemplateCorrelation=0.90))
        for box, (y, x, quadrant, models, summary) in zip(self.boxes, self.regions, strict=True):
            with self.subTest(node=box["node"]):
                self.assertGreater(len(x), 10000)
                self.assertEqual(len(np.unique(y*2560+x)), len(x))
                self.assertEqual(set(quadrant), {0, 1, 2, 3})
                self.assertEqual("shared20mm" in models, box["node"] == 14)
                # Even an exact template cannot override the geometry-only
                # resolution floor. A binary checker also has higher harmonics.
                signal = 130 + 50*models["snell"]
                measured = audit.assess(signal, quadrant, models, summary)
                expected = "supported" if box["thicknessMm"] >= 40 else "unresolved"
                self.assertEqual(measured["status"], expected)
                self.assertEqual(measured["quadrantWins"], 4)
                binary = audit.assess(130+50*np.sign(models["snell"]), quadrant, models, summary)
                self.assertEqual(binary["status"], expected)

    def test_snell_against_independent_angle_construction_and_full_mask(self):
        focal = 720/math.tan(math.pi/8)
        for box, (ys, xs, _, models, summary) in zip(self.boxes, self.regions, strict=True):
            low, high = box["minimum"], box["maximum"]
            depth = high[2]-low[2]
            shifts = []
            for j in range(0, len(xs), 173):
                du, dv = xs[j]+0.5-1280, 720-ys[j]-0.5
                radius = math.hypot(du, dv)
                incident = math.atan2(radius, focal)
                transmitted = math.asin(math.sin(incident)/1.5)
                entry = math.tan(incident)*(1.05-high[2])
                exit_radius = entry + depth*math.tan(transmitted)
                hit = exit_radius + (low[2]+0.21)*math.tan(incident)
                for axis, component in enumerate((du, dv)):
                    margin = (high[axis]-low[axis])/10
                    for r in (entry, exit_radius):
                        self.assertTrue(low[axis]+margin <= r*component/radius <= high[axis]-margin)
                shifts.append(abs(radius-focal*hit/1.26))
                expected = (-math.sin(math.pi*(hit*du/radius+0.9)/0.01) *
                            math.sin(math.pi*(hit*dv/radius+0.444)/0.025))
                self.assertAlmostEqual(models["snell"][j], expected, delta=2e-12)
            self.assertAlmostEqual(np.median(shifts), summary["medianDisplacementPixels"], delta=0.1)

    def test_every_wrong_projection_and_unscaled_shared_mesh_is_rejected(self):
        for _, _, quadrant, models, summary in self.regions[-2:]:
            for name, projection in models.items():
                if name == "snell":
                    continue
                with self.subTest(rival=name):
                    result = audit.assess(100+70*projection, quadrant, models, summary)
                    self.assertEqual(result["status"], "failed")
                    self.assertEqual(result["closestRival"], name)
                    self.assertLess(result["lead"], 0)

    def test_no_contrast_missing_control_or_partial_quadrant_support(self):
        _, _, q, models, summary = self.regions[-1]
        snell = models["snell"]
        for signal, usable in ((np.full(len(q), 90.), True), (100+snell, True), (100+50*snell, False)):
            result = audit.assess(signal, q, models, summary, usable)
            self.assertEqual(result["status"], "insufficientEvidence")
        mixed = np.where(q < 2, snell, models["straight"])
        result = audit.assess(100+50*mixed, q, models, summary)
        self.assertEqual(result["status"], "failed")
        self.assertEqual(result["quadrantWins"], 2)

    def test_control_rejects_reversed_checker(self):
        plane = np.zeros((1440, 2560))
        y, x = np.mgrid[960:1290, 95:400]
        scale = math.tan(math.pi/8)*1.26/720
        cx = np.floor(((x+0.5-1280)*scale+0.9)/0.01)
        cy = np.floor(((720-y-0.5)*scale+0.444)/0.025)
        plane[y, x] = 20 + 160*((cx+cy) % 2)
        self.assertTrue(audit.control(plane)["usable"])
        self.assertFalse(audit.control(255-plane)["usable"])

    def test_wrong_transform_or_material_cannot_supply_the_shared_shape(self):
        folder = self.root/"altered"
        (folder/"source").mkdir(parents=True)
        source = self.root/"board"
        for path in ("fixture.json", "source/SurfaceTransport.bin"):
            (folder/path).write_bytes((source/path).read_bytes())
        model = self.manifest["model"]
        for change in (dict(mesh=11), dict(scale=[1, 1, 3]), dict(scale=[-1, 1, 1])):
            scene = json.loads((source/model).read_bytes())
            scene["nodes"][14].update(change)
            (folder/model).write_text(json.dumps(scene), encoding="utf8")
            with self.assertRaises(ValueError):
                audit.geometry(folder)

    def test_receipt_requires_exact_frame_backend_sample_and_stage_hash(self):
        directory = self.root/"receipt"
        directory.mkdir()
        files = ("host.log", "native.json", "sample.json", "frame.ppm")
        for name in files:
            (directory/name).write_bytes(name.encode())
        pins = {k:audit.sha(directory/k) for k in files}
        receipt = dict(schema="RVX.SurfaceTransport.Run.v1", backend="dx12", stageSha256="a"*64,
                       start="2026-12-01T00:00:00+00:00", end="2026-12-01T00:01:00+00:00",
                       exitCode=0, artifacts=pins)
        audit.lab.save(directory/"receipt.json", receipt)
        audit.check_lab.verify_run(directory, "dx12", "a"*64)
        for api, pin in (("vulkan", "a"*64), ("dx12", "b"*64)):
            with self.assertRaises(ValueError):
                audit.check_lab.verify_run(directory, api, pin)
        for name in files:
            (directory/name).write_bytes(b"wrong")
            with self.assertRaises(ValueError):
                audit.check_lab.verify_run(directory, "dx12", "a"*64)
            (directory/name).write_bytes(name.encode())


if __name__ == "__main__":
    unittest.main()

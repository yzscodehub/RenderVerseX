"""Offline close-up controls. All generated inputs and outputs live in a temporary directory."""
import hashlib
from itertools import combinations
import json
import math
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import backdrop
import closeup
import material_fixture
import measure_closeup as near
import measure_refraction as first


class NearFixture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix="rvx-near-surface-")
        cls.addClassCleanup(temp.cleanup)
        cls.folder = Path(temp.name).resolve()
        cls.parent, cls.fixture = cls.folder/"parent", cls.folder/"near"
        material_fixture.generate(cls.parent)
        closeup.generate(cls.parent, cls.fixture)
        cls.doc = near.read(cls.fixture/"fixture.json")
        cls.scene = near.read(cls.fixture/cls.doc["model"])
        cls.trials = [(box, near.selection(box)) for box in near.geometry(cls.fixture)]

    def test_two_experiments_stay_independent(self):
        self.assertIs(near.assess, first.assess)
        self.assertIs(near.RULE, first.RULE)
        self.assertEqual((backdrop.PLANE, backdrop.COLS, backdrop.ROWS), (-0.21, 180, 12))
        self.assertEqual((first.EYE, first.Z, first.GLASS), (1.05, -0.21, (8, 9, 10, 11, 14)))
        original = near.read(self.parent/"fixture.json")
        old = near.read(self.parent/original["model"])
        self.assertEqual(self.doc["materials"][:12], original["materials"])
        self.assertEqual(self.doc["parentFixtureSha256"], near.sha(self.parent/"fixture.json"))
        self.assertEqual((self.parent/"transport.profile").read_bytes(), (self.fixture/"transport.profile").read_bytes())
        for field in ("materials", "meshes", "accessors", "bufferViews"):
            self.assertEqual(self.scene[field][:len(old[field])], old[field])
        binary = "source/SurfaceTransport.bin"
        self.assertTrue((self.fixture/binary).read_bytes().startswith((self.parent/binary).read_bytes()))
        other = self.folder/"replica"
        closeup.generate(self.parent, other)
        for name in [*self.doc["files"], "fixture.json"]:
            data = (self.fixture/name).read_bytes()
            self.assertEqual(data, (other/name).read_bytes())
            if name in self.doc["files"]:
                self.assertEqual(hashlib.sha256(data).hexdigest(), self.doc["files"][name])
        with self.assertRaises(FileExistsError):
            closeup.generate(self.parent, self.fixture)

    def test_all_controls_and_near_instances_visible_without_overlap(self):
        self.assertEqual([row["mesh"] for row in self.scene["nodes"]], [*range(14), 8, 9, 10])
        self.assertEqual([r["node"] for r in self.doc["glass"]], [14, 15, 16])
        self.assertEqual(self.doc["backdrop"]["grid"], [216, 34])
        self.assertEqual(self.doc["backdrop"]["cellSize"], [0.004, 0.005])
        all_rects = [obj["screenRectPixels"] for obj in self.doc["nodes"]]
        for x, y, u, v in all_rects:
            self.assertTrue(0 < x < u < 2560 and 0 < y < v < 1440)
        for (x, y, u, v), (a, b, c, d) in combinations(all_rects[:12]+all_rects[14:], 2):
            self.assertTrue(u < a or c < x or v < b or d < y)
        left, top, right, bottom = all_rects[12]
        self.assertTrue(all(r[3] < top for r in all_rects[:12]))
        for x, y, u, v in all_rects[14:]:
            self.assertTrue(400 < x < u < right and top < y < v < bottom)
        self.assertTrue(left < 95 and 400 < right and top < 960 and bottom > 1290)

    def test_angles_and_displacements_against_packed_geometry(self):
        focal = 720/math.tan(math.pi/8)
        for (box, (ys, xs, quadrant, models, summary)), total, shift in zip(
                self.trials, [31001, 30427, 29240], [3.878, 5.473, 7.535], strict=True):
            self.assertEqual(summary["pixels"], total)
            self.assertEqual(len(np.unique(ys*2560+xs)), total)
            self.assertEqual(set(quadrant), {0, 1, 2, 3})
            self.assertAlmostEqual(summary["medianDisplacementPixels"], shift, delta=0.001)
            self.assertNotIn("shared20mm", models)
            lo, hi = box["minimum"], box["maximum"]
            for j in range(0, len(xs), 199):
                x, y = xs[j]+0.5-1280, 720-ys[j]-0.5
                r = math.hypot(x, y)
                angle = math.atan2(r, focal)
                inside = math.asin(math.sin(angle)/1.5)
                entry = (1.05-hi[2])*math.tan(angle)
                exit_radius = entry+(hi[2]-lo[2])*math.tan(inside)
                for i, component in enumerate((x, y)):
                    for distance in (entry, exit_radius):
                        margin = (hi[i]-lo[i])*0.1
                        self.assertTrue(lo[i]+margin <= component*distance/r <= hi[i]-margin)
                final = exit_radius+(lo[2]-0.46)*math.tan(angle)
                expected = (-math.sin(math.pi*(x/r*final+0.432)/0.004) *
                            math.sin(math.pi*(y/r*final+0.23)/0.005))
                self.assertAlmostEqual(models["snell"][j], expected, delta=2e-12)

    def test_unfitted_checker_passes_and_wrong_projections_fail(self):
        for box, (_, _, quadrant, models, summary) in self.trials:
            for name, template in models.items():
                with self.subTest(node=box["node"], model=name):
                    result = near.assess(120+60*np.sign(template), quadrant, models, summary)
                    self.assertEqual(result["status"], "supported" if name == "snell" else "failed")
            self.assertEqual(near.assess(np.ones(len(quadrant)), quadrant, models, summary)["status"],
                             "insufficientEvidence")
        y, x = np.mgrid[960:1290, 95:400]
        scale = 0.59*math.tan(math.pi/8)/720
        a = np.floor(((x+0.5-1280)*scale+0.432)/0.004)
        b = np.floor(((720-y-0.5)*scale+0.23)/0.005)
        image = np.zeros((1440, 2560))
        image[y, x] = 120+80*((a+b) % 2)
        self.assertTrue(near.control(image)["usable"])
        self.assertFalse(near.control(255-image)["usable"])

    def test_wrong_occurrence_or_checker_rejected_even_if_manifest_rehashed(self):
        for i, field, value in ((14, "mesh", 9), (15, "scale", [1, 1, 1]),
                                (16, "translation", [0, 0, 0]), (12, "translation", [0.001, 0, 0])):
            with self.subTest(node=i):
                root = self.folder/f"altered-{i}"
                closeup.generate(self.parent, root)
                doc = near.read(root/"fixture.json")
                path = root/doc["model"]
                scene = near.read(path)
                scene["nodes"][i][field] = value
                path.write_text(json.dumps(scene), encoding="utf8")
                doc["files"][doc["model"]] = near.sha(path)
                (root/"fixture.json").write_text(json.dumps(doc), encoding="utf8")
                with self.assertRaises(ValueError):
                    near.geometry(root)

    def test_original_stage_cannot_masquerade_as_closeup(self):
        captures = self.folder/"wrong-stage"
        captures.mkdir()
        near.lab.save(captures/"stage.json", {})
        wrong = dict(fixture=str(self.fixture), product=dict(fixtureSha256=near.sha(self.fixture/"fixture.json"),
                     draws=15, transparent=6, meshes=14, nodes=16))
        with patch.object(near.check_lab, "verify_stage", return_value=(wrong, {})), self.assertRaises(ValueError):
            near.evaluate(self.fixture, captures)


if __name__ == "__main__":
    unittest.main()

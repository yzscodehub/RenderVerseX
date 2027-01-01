"""Offline synthetic geometry and counterfactual mask tests."""
import json
from pathlib import Path
import tempfile
import unittest

import numpy as np

import witness as w


def fixture():
    grid = np.zeros((2, 8), dtype=w.PIXEL)
    for k in ("primary", "reflected"):
        s = grid[k]
        s["mesh"] = 32
        s["material"] = 3
        s["distance"] = 4
        s["normal"][..., 2] = 1
    p, q = grid["primary"]
    grid["primary"]["depth"] = .75
    grid["primary"]["flags"] = w.COAT | w.INTERIOR
    x, y = grid["reflected"]
    for record, idx in ((p, 0), (q, 1), (x, 2), (y, 3), (x, 4), (y, 5), (p, 6), (q, 7)):
        record["mesh"][idx] = 62
        record["distance"][idx] = 2
    x["flags"][4] = w.THIN
    x[5] = (w.MISS, w.MISS, 0., 0., (0., 0., 0.), 0)
    p["flags"][6] = w.THIN
    q["flags"][7] = w.COAT
    grid["reflected"][:, 6] = (w.MISS, w.MISS, 0., 0., (0., 0., 0.), 0)
    return grid


class Witness(unittest.TestCase):
    def test_layout_and_event_direction(self):
        self.assertEqual((w.PIXEL.itemsize, w.SURFACE.itemsize), (64, 32))
        grid = fixture()
        w.validate_grid(grid)
        cases = w.classify(*grid)
        for i, name in enumerate((*w.GROUPS, "thinReflection", "skyReflection", "thinPrimary")):
            self.assertEqual(np.flatnonzero(cases[name]).tolist(), [i])
        self.assertFalse(any(cases[k][7] for k in w.GROUPS))
        # A changed primary surface disqualifies a reflection-only witness.
        grid["primary"]["mesh"][1, 2] = 44
        self.assertFalse(w.classify(*grid)["reflectionReveal"][2])

    def test_invalid_records(self):
        for field, invalid in (("depth", 1.1), ("distance", 0), ("mesh", 65),
                               ("material", 19), ("flags", 8), ("normal", (0, 0, .01))):
            with self.subTest(field=field):
                grid = fixture()
                grid["primary"][field][0, 0] = invalid
                with self.assertRaises(ValueError):
                    w.validate_grid(grid)
        grid = fixture()
        grid["primary"]["flags"][0, 2] = w.INTERIOR
        with self.assertRaisesRegex(ValueError, "Secondary"):
            w.validate_grid(grid)

    def test_gpu_support_filters_boundaries_and_outliers(self):
        # Synthetic perspective with device depth = 1 - 1/viewZ.
        matrix = np.eye(4)
        matrix[2, 3] = -1
        matrix[3] = [0, 0, 1, 0]
        camera = dict(vp=matrix.T.ravel().tolist())
        visible = fixture()["primary"][0]
        gpu = dict(guide=np.tile([.5, .5, 1., 2.], (8, 1)), depth=np.full(8, .75))
        gpu["depth"][1] = .8
        gpu["guide"][4, :2] = [1., .5]
        gpu["depth"][5] = 1.
        matched, depth, stats = w.compare(camera, visible, gpu)
        self.assertEqual(matched.tolist(), [True, False, True, True, False, False, False, True])
        self.assertAlmostEqual(depth[1], 5.)
        self.assertAlmostEqual(stats["matchedDepthMeters"]["peak"], 0.)
        self.assertAlmostEqual(stats["depthMeters"]["peak"], 4.)
        self.assertAlmostEqual(stats["normalDegrees"]["peak"], 90.)
        json.dumps(stats, allow_nan=False)

    def test_common_support_requires_independent_gpu_changes(self):
        cases = [w.classify(*fixture()) for _ in w.TICKS]
        matched = np.ones((4, 8), bool)
        active = matched.copy()
        material = np.ones_like(matched, dtype=np.uint32)
        depths = np.full((4, 8), 4.)
        depths[0, 0] = 2
        depths[1:, 1] = 2
        args = (cases, matched, depths, material, active)
        groups, report = w.common_masks(*args)
        self.assertTrue(all(mask.sum() == 1 for mask in groups.values()))
        self.assertTrue(all(row["verified"] == 1 for row in report.values()))
        matched[1, 0] = False
        material[2, 3] = 9
        groups, report = w.common_masks(*args)
        self.assertFalse(groups["primaryReveal"].any())
        self.assertFalse(groups["reflectionOcclude"].any())
        self.assertEqual(report["reflectionOcclude"]["stableCPU"], 1)
        active[3, 2] = False
        with self.assertRaisesRegex(ValueError, "unchanged receiver"):
            w.common_masks(*args)
        depths[:] = 4
        with self.assertRaisesRegex(ValueError, "primary visibility"):
            w.common_masks(*args)

    def test_issued_root_and_exact_mesh_set(self):
        lines = ["node.0.parent=-1", "node.0.rotation.w=1"]
        for axis in "xyz":
            for field in ("position", "rotation", "scale"):
                lines.append(f"node.0.{field}.{axis}={int(field == 'scale')}")
        stamp = dict(tick=118, delta=[0, 0, .8], entities=[])
        for mesh, label in enumerate(("Glass", "BottleCap", "Glass", "Glass",
                                      "TableWood", "TableWood", "TableWood"), 58):
            key = f"node.{mesh+1}."
            lines.extend([key+"parent=0", key+"meshIndexCount=1", key+f"meshIndex.0={mesh}",
                          key+"name="+f"{mesh}_{label}".encode().hex(),
                          *(key+"position."+a+"=0" for a in "xyz")])
            stamp["entities"].append(dict(mesh=mesh, before=[0]*3))
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"fixture"
            text = "\n".join(lines)
            path.write_text(text)
            w.room_transform(path, stamp)
            for bad in ("node.0.scale.x=1", "node.65.parent=0", "node.59.meshIndex.0=58"):
                path.write_text(text.replace(bad, bad[:-1]+"9"))
                with self.assertRaises(ValueError):
                    w.room_transform(path, stamp)


if __name__ == "__main__":
    unittest.main()

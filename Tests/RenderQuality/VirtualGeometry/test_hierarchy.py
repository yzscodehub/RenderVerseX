"""Tests for conservative projection, cuts, and independent corruption rejection."""
from pathlib import Path
from tempfile import TemporaryDirectory
import hashlib
import struct
import unittest

import numpy as np

from hierarchy import DTYPE, directory, project, select
from pack import HEADER, MAGIC, RECORD
from stage import digest, save


class Cuts(unittest.TestCase):
    def test_projection_encloses_vertical_displacement(self):
        # Off-axis and nonzero view-space Y derivative of w.
        camera = np.array([[0.9, 0.2, 0., -1.], [0., 0.7, 0., 0.],
                           [0., 0.3, 1., -0.1], [0., 0.3, 1., 0.]])
        lo, hi = np.array([[7., -1., 6.]]), np.array([[10., 1., 9.]])
        visible, clipped, scale = project(lo, hi, camera, 2560, 1440)
        self.assertTrue(visible[0])
        self.assertFalse(clipped[0])
        rng = np.random.default_rng(2603)
        samples = rng.uniform(lo, hi, size=(10000, 3))
        target = samples.copy()
        target[:, 1] = rng.uniform(-1., 1., len(samples))
        def screen(points):
            value = points @ camera[:, :3].T + camera[:, 3]
            return (value[:, :2]/value[:, 3:])*[1280., 720.]
        actual = np.linalg.norm(screen(samples)-screen(target), axis=1)
        self.assertTrue(np.all(actual <= scale[0]*abs(samples[:, 1]-target[:, 1])+1.e-9))

    def test_near_plane_and_camera_cut(self):
        table = np.zeros((3, 4), dtype=DTYPE)
        table["lo"][:] = np.array([[-1, -1, -1], [-1, -1, 5], [99, -1, 5]])[:, None]
        table["hi"][:] = table["lo"]+2
        table["error"][:] = [0., 0.0001, 0.0002, 0.0003]
        route = dict(width=2560, height=1440, verticalFovDegrees=60.)
        pose = dict(cut=True, eye=[0, 0, 0], target=[0, 0, 1])
        choice, bounds, clipped = select(table, route, pose, 1., np.array([3, 0, 3]))
        np.testing.assert_array_equal(choice, [0, 3, -1])
        self.assertTrue(clipped[0])
        near_threshold = bounds[1, 3]*1.05
        pose["cut"] = False
        hysteresis = select(table, route, pose, near_threshold, np.array([3, 0, 3]))[0]
        self.assertLess(hysteresis[1], 3)
        pose["cut"] = True
        self.assertEqual(select(table, route, pose, near_threshold, hysteresis)[0][1], 3)

    def test_resealed_overlapping_page_rejected(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            data = bytearray(HEADER.pack(MAGIC, 1, 1, 4, RECORD.size, 4096, 0, b"x"*32))
            for i in range(4):
                data.extend(RECORD.pack(i*4096, 100, 3, 3, i, 0., 0., 0., 1., 1., 1., i, b"x"*32))
            struct.pack_into("<Q", data, HEADER.size+RECORD.size, 0)
            (root/"hierarchy.bin").write_bytes(data+hashlib.sha256(data).digest())
            (root/"pages.bin").write_bytes(bytes(4*4096))
            (root/"route.json").write_bytes(b"{}")
            save(root/"manifest.json", dict(schema="RVX.GridHierarchy.v1", patches=1,
                                             files={p.name:digest(p) for p in root.iterdir()}))
            with self.assertRaisesRegex(ValueError, "partition"):
                directory(root)


if __name__ == "__main__":
    unittest.main()

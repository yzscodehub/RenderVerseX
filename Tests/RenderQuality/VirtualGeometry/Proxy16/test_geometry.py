import unittest
from types import SimpleNamespace

import numpy as np

import study


class LayoutTests(unittest.TestCase):
    def test_two_shared_endpoints_do_not_imply_a_shared_edge(self):
        faces = np.array([[0, 1, 2], [0, 3, 4], [1, 5, 6], [4, 3, 8]])
        # Both 0 and 1 occur in the second partition, but never as one edge.
        result = list(study.shared_edges(faces, np.array([0, 3]), np.array([1, 2])))
        self.assertEqual(result, [((3, 4), ((3, 2), (1, 0)))])

    def test_block_preserves_faces_and_corner_order(self):
        mesh = SimpleNamespace(positions=np.arange(21).reshape(7, 3),
                               triangles=np.array([[6, 0, 4], [3, 4, 6], [1, 0, 2]]))
        a = study.block_inventory(211, 1, mesh, np.array([1, 0]), True)
        b = study.block_inventory(211, 1, mesh, np.array([1, 0]), False)
        self.assertEqual(a["vertices"], 4)
        self.assertEqual(a["vbBytes"], 48)
        self.assertEqual(a["ibBytes"]*2, b["ibBytes"])
        self.assertEqual(a["positionSha256"], b["positionSha256"])
        self.assertEqual(a["ordinalSha256"], b["ordinalSha256"])
        self.assertEqual(a["indexSha256"], study.sha256(np.array([1, 2, 3, 3, 0, 2], "<u2")).hexdigest())
        self.assertEqual(a["positionSha256"], study.sha256(mesh.positions[[0, 3, 4, 6]].astype("<f4")).hexdigest())

    def test_ordering_changes_only_local_triangle_order(self):
        mesh = SimpleNamespace(positions=np.arange(15).reshape(5, 3),
                               triangles=np.array([[0, 3, 4], [1, 0, 2]]))
        meshes = {i: mesh for i in study.PHYSICAL}
        groups = {i: [np.array([1, 0])] for i in meshes}
        old = study.expected_layout(meshes, groups, "parts16")
        new = study.expected_layout(meshes, groups, "order16")
        for a, b in zip(old, new, strict=True):
            self.assertEqual(a["positionSha256"], b["positionSha256"])
            self.assertEqual(a["ibBytes"], b["ibBytes"])
            self.assertNotEqual(a["indexSha256"], b["indexSha256"])
            self.assertEqual(b["ordinalSha256"], study.sha256(np.array([0, 1], "<u4")).hexdigest())
        self.assertEqual(groups[211][0].tolist(), [1, 0])

    def test_overflow_is_rejected_before_casting(self):
        triangles = np.arange(65538).reshape(-1, 3)
        mesh = SimpleNamespace(positions=np.zeros((65538, 3)), triangles=triangles)
        with self.assertRaises(ValueError):
            study.block_inventory(211, 0, mesh, np.arange(len(triangles)), True)
        triangles[-1, 1:] = 0
        b = study.block_inventory(211, 0, mesh, np.arange(len(triangles)), True)
        self.assertEqual(b["vertices"], 65536)

    def test_failed_last_page_requires_complete_fallback(self):
        blocks = [dict(vbBytes=48, ibBytes=24)]
        a = dict(schema="RVX.Proxy16.Geometry.v1", blocks=blocks, geometryBytes=72,
                 mode="parts16", narrow=False, fallback="corrupt", requested=43, failedPage=287,
                 validated=42, peakPayload=12*65536)
        study.check_geometry(a, "parts16", blocks, True)
        for change in (dict(narrow=True), dict(failedPage=245), dict(fallback=""),
                       dict(requested=42), dict(geometryBytes=44), dict(validated=43)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                study.check_geometry(dict(a, **change), "parts16", blocks, True)
        with self.assertRaises(ValueError):
            study.check_geometry(a, "parts16", blocks, False)

    def test_negative_zero_motion_and_changed_depth_are_visible(self):
        z = np.array([[.6, 1., .25]], "<f4")
        v = np.zeros((1, 3, 2), "<f4")
        candidate = np.array([[.5, .5, .25]], "<f4")
        changed = v.copy()
        changed[0, 0, 0] = -0.
        result = study.compare((z, v), (candidate, changed))
        self.assertEqual(result, dict(coverageDifferences=1, depthDifferences=2,
                                      peakMotionErrorPixels=0., motionDifferences=1))

    def test_selected_pages_are_bound_to_the_cooked_asset(self):
        with self.assertRaises(ValueError):
            study.pages(b"foreign", {})


if __name__ == "__main__":
    unittest.main()

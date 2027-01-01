"""Synthetic checks for independent parent coverage, provenance and geometric error."""
from dataclasses import replace
import hashlib
import json
import struct
import unittest
from unittest.mock import patch

import numpy as np

import parent_geometry as pg
from test_scene_page_inputs import companions, mesh as simple_mesh


def grid(copies=1):
    side = 9
    vertices = np.array([[.01*x, .01*y, 0.] for y in range(side) for x in range(side)], dtype="<f4")
    faces = np.array([face for y in range(side-1) for x in range(side-1) for a in (side*y+x,)
                      for face in ((a, a+1, a+side+1), (a, a+side+1, a+side))], dtype="<u4")
    positions = np.concatenate([vertices+[float(i), 0, 0] for i in range(copies)]).astype("<f4")
    triangles = np.concatenate([faces+i*len(vertices) for i in range(copies)])
    attrs = dict(position=positions, normal=np.tile([0., 0., 1.], (len(positions), 1)).astype("<f4"),
                 tangent=np.tile([1., 0., 0., 1.], (len(positions), 1)).astype("<f4"),
                 uv=positions[:, :2]*.1)
    return pg.pages.Mesh("grid", triangles, attrs, 0, 4, False)


def chunks(mesh):
    groups = []
    for i in range(0, len(mesh.triangles), 128):
        indices = mesh.triangles[i:i+128]
        source = np.column_stack((np.arange(i, i+len(indices)), indices)).astype("<u4")
        groups.append(pg.Group(43+i//128, 1, 9, 5500+i, source))
    return groups


def material():
    return dict(alpha=0, blend=0, transmission=0., shading=0, workflow=0, sha256="a"*64,
                bindings={"0": dict(uv=0, transform=[0., 0., 1., 1., 0.])})


class ParentTests(unittest.TestCase):
    def test_cross_page_and_short_last_group(self):
        m = simple_mesh(4097)
        _, v2 = companions([m])
        groups = pg.source_groups(v2, m, 0)
        self.assertEqual([(g.first, g.leaves, g.page, g.offset) for g in groups],
                         [(0, 16, 0, 0), (16, 16, 0, 2048), (32, 1, 1, 4096)])
        self.assertEqual(groups[-1].ids.tolist(), [4096])
        damaged = groups[-1].records.copy()
        damaged[0, 0] = 0
        for invalid in (groups[:-1], [*groups, groups[-1]], [*groups[:-1], replace(groups[-1], records=damaged)],
                        [groups[1], groups[0], groups[2]]):
            with self.assertRaises(ValueError):
                pg.validate_partition(invalid, m)
        v2[-1] ^= 1
        with self.assertRaises(ValueError):
            pg.source_groups(v2, m, 0)

    def test_disconnected_components_conserve_survivors_and_local_order(self):
        m = grid(2)
        groups = chunks(m)
        level, info = pg.simplify(m, groups)
        self.assertEqual(info["sourceTopology"]["components"], 2)
        self.assertEqual(info["weldedTopology"]["components"], 2)
        self.assertGreater(info["contractions"], 0)
        rows, data, framed = pg.build_payload(m, groups, level)
        expected = hashlib.sha256()
        for group, row in zip(groups, rows, strict=True):
            r = data[row["byteOffset"]:row["byteOffset"]+row["byteCount"]]
            self.assertEqual(row["sha256"], pg.digest(r))
            self.assertEqual(row["sourceSha256"], pg.digest(group.records.tobytes()))
            payload = np.frombuffer(r, "<u4").reshape(-1, 4)
            mapping = np.arange(len(m.positions))
            for keep, remove in row["pairs"]:
                mapping[remove] = keep
            mapped = mapping[group.records[:, 1:]]
            valid = np.all(mapped != mapped[:, [1, 2, 0]], axis=1)
            np.testing.assert_array_equal(payload[:, 0], group.ids[valid])
            np.testing.assert_array_equal(payload[:, 1:], mapped[valid])
            np.testing.assert_array_equal(pg.rock_cut.directed_boundary(group.records[:, 1:]),
                                          pg.rock_cut.directed_boundary(payload[:, 1:]))
            expected.update(struct.pack("<I", len(payload)))
            expected.update(payload[:, 1:].tobytes())
            self.assertLess(len(payload), len(group.ids))
        self.assertEqual(expected.hexdigest(), framed)
        json.dumps([rows, info], allow_nan=False)

    def test_bound_covers_collapsed_barycentric_samples_not_just_sampled_distance(self):
        m = grid()
        groups = chunks(m)
        level, info = pg.simplify(m, groups)
        faces, error, pairs = level[0]
        self.assertGreater(error, info["sampledPatchDistanceMax"])
        mapping = np.arange(len(m.positions))
        mapping[pairs[:, 1]] = pairs[:, 0]
        before = m.positions[m.triangles].astype(float)
        after = m.positions[mapping[m.triangles]].astype(float)
        displacement = pg.lod.BARYCENTRICS @ (after-before)
        self.assertLessEqual(float(np.linalg.norm(displacement, axis=2).max()), error)
        with self.assertRaisesRegex(ValueError, "bound"):
            pg.build_payload(m, groups, [(faces, error*.99, pairs)])
        with self.assertRaisesRegex(ValueError, "mapping"):
            pg.build_payload(m, groups, [(faces[::-1], error, pairs)])

    def test_mixed_group_and_seam_endpoints_are_not_admissible(self):
        m = grid()
        groups = chunks(m)
        topo, _ = pg.topology(m)
        locked, _, _ = pg.lod._locks(m.positions, m.triangles, topo)
        owners = pg.owners_for(m, groups)
        pairs, _ = pg.choose_pairs(m, topo, locked, owners)
        self.assertGreater(len(pairs), 0)
        for invalid in (np.vstack((pairs, pairs)), np.array([[0, 1]])):
            with self.assertRaises(ValueError):
                pg.verify_pairs(m, invalid, owners, topo, locked)
        owners[pairs[0, 0]] = -2
        with self.assertRaisesRegex(ValueError, "Protected"):
            pg.verify_pairs(m, pairs, owners, topo, locked)

    def test_uv_tangent_and_normal_guards(self):
        m = grid()
        groups = chunks(m)
        topo, _ = pg.topology(m)
        locked, _, _ = pg.lod._locks(m.positions, m.triangles, topo)
        owners = pg.owners_for(m, groups)
        pairs, _ = pg.choose_pairs(m, topo, locked, owners)
        for attr, change in (("uv", [9., 9.]), ("normal", [0., 0., -1.]), ("tangent", [1., 0., 0., -1.])):
            data = m.attributes[attr].copy()
            data[pairs[0, 1]] = change
            with self.subTest(attr=attr), patch.dict(m.attributes, {attr: data}), self.assertRaises(ValueError):
                pg.verify_pairs(m, pairs, owners, topo, locked)

    def test_unproved_mesh_retains_source_without_fake_parent_bytes(self):
        m = simple_mesh(3)
        groups = chunks(m)
        level, why = pg.simplify(m, groups)
        self.assertIsNone(level)
        self.assertIn("source-topology", why["reason"])
        rows, data, signature = pg.build_payload(m, groups, level)
        self.assertFalse(data)
        self.assertIsNone(signature)
        self.assertEqual(rows[0]["state"], "sourceOnly")
        self.assertEqual(rows[0]["parentTriangles"], 0)
        self.assertIsNone(rows[0]["sha256"])
        m = grid()
        m.attributes["uv"] *= 2048.
        level, info = pg.simplify(m, chunks(m))
        self.assertIsNone(level)
        self.assertEqual(info["reason"], "no-interior-contractions")

    def test_masked_transparent_remapped_and_wind_inputs_are_excluded(self):
        m = grid()
        rows = [dict(material=0, reason="eligible")]
        self.assertIsNone(pg.eligibility(m, material(), rows))
        for changes in (dict(alpha=1, blend=1), dict(blend=2), dict(shading=3), dict(transmission=.5)):
            self.assertEqual(pg.eligibility(m, dict(material(), **changes), rows), "non-opaque-material")
        self.assertEqual(pg.eligibility(replace(m, wind=True), material(), rows), "wind-uv-marker")
        self.assertEqual(pg.eligibility(m, material(), rows+[dict(material=2, reason="eligible")]),
                         "ineligible-instance")


if __name__ == "__main__":
    unittest.main()

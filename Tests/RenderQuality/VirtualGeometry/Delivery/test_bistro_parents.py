"""Synthetic Bistro cohort, exact degeneracy, and conservative instance budget checks."""
from copy import deepcopy
from dataclasses import replace
import json
import unittest

import numpy as np

import bistro_parents as study
from test_parent_geometry import grid, chunks, material
from test_scene_page_inputs import mesh as triangle_mesh


def row(index=0, node=0, reason="eligible", world=None):
    return dict(mesh=index, node=node, ordinal=0, material=0, reason=reason,
                world=(np.eye(4) if world is None else world).tolist())


def fixture(index=0):
    return dict(scene=study.parent.BISTRO, assetId="bistro-v1", meshIndex=index, material=0, section=0,
                materialSha256="a"*64, instanceCount=1, sourceTriangles=2048, state="sourceOnly",
                reason=study.OLD_AREA_FAILURE, parentBytes=0, parentTriangles=0, groups=[], error=0.,
                **{k:"b"*64 for k in study.SOURCE_KEYS if k not in ("scene", "assetId")})


class BistroParentTests(unittest.TestCase):
    def test_fixed_selection_uses_input_instances_before_geometry_checks(self):
        meshes = [triangle_mesh(size) for size in (2047, 2048, 2049, 2300, 2301)]
        rows = [row(0, 0), row(1, 1), row(2, 2, "non-opaque-material"), row(2, 3),
                row(3, 4, "wind-uv-marker")]
        by_mesh, chosen = study.cohort(meshes, rows)
        self.assertEqual(chosen, [1, 2])
        self.assertEqual([len(v) for v in by_mesh], [1, 1, 2, 1, 0])
        self.assertEqual(study.selection(2047, by_mesh[0]), "below-2048")
        self.assertEqual(study.selection(2300, by_mesh[3]), "no-eligible-instance")
        with self.assertRaises(ValueError):
            study.cohort(meshes, [*rows, rows[0]])
        with self.assertRaises(ValueError):
            study.inventory_row(1, meshes[1], by_mesh[1], {}, None)

    def test_exact_and_tiny_faces_keep_the_original_numeric_gate(self):
        m = triangle_mesh(3)
        positions = np.array([[0., 0., 0.], [1., 0., 0.], [2., 0., 0.], [1., 1.e-12, 0.],
                              [1., 2.e-10, 0.]], dtype="<f4")
        faces = np.array([[0, 1, 2], [0, 1, 3], [0, 1, 4]], dtype="<u4")
        m = replace(m, triangles=faces, attributes={"position": positions})
        area = study.area_diagnostics(m)
        self.assertEqual(area["exactlyZero"], 1)
        self.assertEqual(area["nonzeroBelowOrEqualLimit"], 1)
        self.assertEqual(area["rejectedFaces"], 2)
        self.assertEqual(study.classification(fixture(), area), "zero-and-small")
        for i, reason in enumerate(("exact-zero", "positive-at-or-below-limit")):
            sub = replace(m, triangles=faces[i:i+1])
            self.assertEqual(study.classification(fixture(), study.area_diagnostics(sub)), reason)
        with self.assertRaises(ValueError):
            study.classification(dict(fixture(), state="parent"), area)
        with self.assertRaises(ValueError):
            study.classification(fixture(), study.area_diagnostics(replace(m, triangles=faces[-1:])))

    def test_binary_fraction_classification_survives_double_cancellation(self):
        # In double arithmetic subtracting the smallest float32 from one
        # rounds to one. The stored vertices are nevertheless noncollinear.
        points = np.array([[0., np.nextafter(np.float32(0), np.float32(1)), 0.],
                           [1., 1., 0.], [2., 2., 0.]], dtype="<f4")
        data = study.area_diagnostics(replace(triangle_mesh(1), attributes={"position":points}))
        self.assertEqual(data["minimumComputedDoubleArea"], 0.)
        self.assertEqual(data["exactlyZero"], 0)
        self.assertEqual(data["nonzeroBelowOrEqualLimit"], 1)
        points[0, 1] = 0.
        self.assertTrue(study.exact_zero(points))

    def test_original_rejections_must_match_their_entire_group_records(self):
        old = fixture(221)
        study.verify_previous(deepcopy(old), old)
        for key, bad in (("reason", "no-interior-contractions"), ("groups", [{"index":0}]),
                         ("instanceCount", 2), ("directorySha256", "1"*64)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                study.verify_previous(dict(old, **{key:bad}), old)
        control = fixture(study.CONTROL)
        control["reason"] = "non-opaque-material"
        study.verify_previous(deepcopy(control), control)
        self.assertEqual(study.classification(dict(control, reason="source-topology: Nonmanifold edge"), {}),
                         "other-source-topology")
        self.assertEqual(study.classification(dict(control, reason="no-interior-contractions"), {}),
                         "no-legal-contraction")

    def test_affine_error_bound_handles_translation_nonuniform_scale_and_shear(self):
        world = np.eye(4)
        world[:3, :3] = [[3., -2., 7.], [0., 5., 1.], [0., 0., 2.]]
        bound = study.scale_bound(world)
        self.assertGreaterEqual(bound, np.linalg.norm(world[:3, :3], 2))
        world[:3, 3] = 100000.
        self.assertEqual(study.scale_bound(world), bound)
        self.assertGreaterEqual(study.instance_cost(row(world=world), .25, True)["worldErrorUpper"], .25*bound)
        with self.assertRaises(ValueError):
            study.instance_cost(row(reason="inactive"), .25, True)
        world[3, 0] = .1
        with self.assertRaises(ValueError):
            study.scale_bound(world)

    def test_retained_l0_counts_prevent_false_savings(self):
        mesh = triangle_mesh(2048)
        instances = [row(node=i) for i in range(3)]
        base = study.inventory_row(0, mesh, instances, dict(rejectedFaces=0),
                                   dict(fixture(), instanceCount=3, reason="no-interior-contractions"))
        trial = study.inventory_row(1, mesh, [row(1, i) for i in range(5)], dict(rejectedFaces=0),
                                    dict(fixture(1), instanceCount=5, state="parent", reason="accepted",
                                         parentTriangles=2046, error=.012))
        totals = study.summarize([base, trial])
        self.assertEqual(totals["parentMeshes"], 1)
        self.assertEqual(totals["parentInstances"], 5)
        self.assertEqual(totals["unique"]["trianglesRemoved"], 2)
        self.assertEqual(totals["expanded"]["trianglesRemoved"], 10)
        self.assertEqual(totals["expanded"]["effectiveRecordBytes"], (8*2048-10)*16)
        self.assertEqual(totals["unique"]["retainedIndexPlusParentBytes"], 2*2048*12+2046*16)
        self.assertEqual(totals["unique"]["retainedSourcePageBytes"], 2048*16)
        json.dumps(totals, allow_nan=False)

    def test_real_simplifier_on_an_eligible_synthetic_population(self):
        # Sixteen independent grids with identical topology, each in its own
        # chunk. Use a single complete 2048-face group for this study.
        m = grid(16)
        groups = chunks(m)
        g = study.parent.Group(0, 16, 0, 0, np.concatenate([v.records for v in groups]))
        item = dict(fixture(), materials=[material()])
        model, binary = study.parent.encode_model(item, 0, m, [row()], [g])
        result = study.inventory_row(0, m, [row()], study.area_diagnostics(m), model)
        self.assertEqual(result["category"], "parent")
        self.assertLess(len(binary), 2048*16)
        self.assertEqual(result["budget"]["parentBytes"], len(binary))
        self.assertGreaterEqual(result["worldErrorUpper"], model["error"])
        mixed, raw = study.parent.encode_model(item, 0, m, [row(), row(0, 1, "inactive")], [g])
        self.assertEqual(mixed["state"], "sourceOnly")
        self.assertFalse(raw)


if __name__ == "__main__":
    unittest.main()

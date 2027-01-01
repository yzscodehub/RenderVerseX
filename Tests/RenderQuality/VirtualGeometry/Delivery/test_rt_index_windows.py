"""In-memory controls for format choice, physical word loads and VG61b source identity."""
from copy import deepcopy
from dataclasses import replace
import json
import struct
import unittest
from unittest.mock import patch

import numpy as np

import rt_index_windows as wire


def mesh(triangles, vertices=None, stride=4):
    faces = np.asarray(triangles, dtype="<u4")
    n = int(faces.max())+1 if vertices is None else vertices
    attrs = {"position":np.zeros((n, 3), "<f4"), "normal":np.zeros((n, 3), "<f4"),
             "uv":np.zeros((n, 2), "<f4"), "tangent":np.ones((n, 4), "<f4")}
    return wire.pages.Mesh("window", faces, attrs, 0, stride, False)


def setup():
    meshes = [mesh([[1, 2, 3]], stride=2), mesh([[0, 1, 65536]]),
              mesh([[70000, 70001, 135535], [70002, 70004, 70008]])]
    pages = [[np.asarray([0], "<u4")], [np.asarray([0], "<u4")],
             [np.asarray([1], "<u4"), np.asarray([0], "<u4")]]
    materials = [dict(sha256="a"*64), dict(sha256="b"*64)]
    rows = [dict(node=i+1, ordinal=0, mesh=index, material=i % 2, world=np.eye(4).tolist())
            for i,index in enumerate((0, 1, 2, 0))]
    return meshes, pages, rows, materials


def reseal(data, directory):
    directory["payloadSha256"] = wire.digest(data)
    directory["payloadBytes"] = len(data)
    for r in directory["windows"]:
        off = r["byteOffset"]
        r["windowSha256"] = wire.digest(data[off:off+r["byteCount"]])


class WireTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.meshes, cls.pages, cls.rows, cls.materials = setup()
        cls.source = dict(scene="fixture", assetId="synthetic",
                          **{k:wire.digest(k.encode()) for k in wire.SOURCE_PINS})
        cls.table, cls.blob = wire.manifest(cls.source, cls.meshes, cls.rows, cls.materials)

    def replay(self, blob, directory):
        return wire.verify_wire(blob, directory, self.meshes, self.pages, self.rows, self.materials,
                                expected_source=self.source)

    def test_resealed_manifest_cannot_change_independent_source(self):
        self.assertIsNot(self.table["source"], self.source)
        for key in self.source:
            for value in (None, 123, True, "e"*64):
                table = deepcopy(self.table)
                if value is None:
                    del table["source"][key]
                else:
                    table["source"][key] = value
                reseal(self.blob, table)
                with self.subTest(key=key, value=value), self.assertRaisesRegex(ValueError, "source identity"):
                    self.replay(self.blob, json.loads(wire.canonical(table)))
        for bad in (None, [], dict(self.source, extra="unknown")):
            with self.assertRaisesRegex(ValueError, "source identity"):
                self.replay(self.blob, dict(self.table, source=bad))
        with self.assertRaisesRegex(ValueError, "source identity"):
            self.replay(self.blob, {k:v for k,v in self.table.items() if k != "source"})
        with self.assertRaisesRegex(ValueError, "source identity"):
            wire.verify_wire(self.blob, self.table, self.meshes, self.pages, self.rows, self.materials,
                             expected_source=self.table["source"])
        malformed = dict(self.source, priorInstanceBindingsSha256=False)
        with self.assertRaisesRegex(ValueError, "source identity"):
            wire.verify_wire(self.blob, dict(self.table, source=dict(malformed)), self.meshes,
                             self.pages, self.rows, self.materials, expected_source=malformed)

    def test_wind_requires_referenced_uv1_positive_weight_and_uint32_source(self):
        base = mesh([[0, 1, 2]], vertices=4)
        uv = np.array([[-32768, 0], [0, 1], [0, 0], [-32768, 1]], "<f4")
        candidate = replace(base, attributes=dict(base.attributes, uv1=uv), wind=True)
        self.assertFalse(wire.wind_evidence(candidate)["referencedPositiveUV1"])
        uv[0, 1] = .125
        self.assertTrue(wire.wind_evidence(candidate)["classifierInputsPresent"])
        self.assertFalse(wire.wind_evidence(replace(candidate, indexStride=2))["classifierInputsPresent"])
        self.assertFalse(wire.wind_evidence(replace(base, wind=True))["classifierInputsPresent"])
        table, _ = wire.manifest(self.source, [candidate], [self.rows[0], self.rows[-1]], self.materials)
        counts = wire.totals([candidate], table)
        self.assertEqual(counts["windUInt32ClassifierInstances"], 2)
        self.assertEqual(counts["windRetainedSourceIndexBytes"], 12)
        self.assertEqual(counts["windWireIndexBytes"], 8)
        result = wire.aggregate([dict(counts=counts, manifestBytes=1)])
        self.assertEqual(result["windSourceOnlyStreamBytes"], result["sourceStreamBytes"])
        self.assertEqual(result["wirePlusWindSourceStreamBytes"], result["sourceStreamBytes"]+8)

    def test_dependency_list_includes_loaded_readers_without_running_them(self):
        with patch.object(wire.pages, "file_digest", return_value="a"*64):
            paths = wire.dependencies()
        names = {name.rsplit("/", 1)[-1] for name in paths}
        self.assertTrue({"rt_index_windows.py", "rt_parts.py", "parent_geometry.py", "scene_page_inputs.py",
                         "matrix.py", "scene_outliers.py", "transport_cost.py", "history_parity.py"} <= names)

    def test_exact_window_limits_and_aligned_loads(self):
        rows = self.table["windows"]
        self.assertEqual([r["indexStride"] for r in rows], [2, 4, 2])
        self.assertEqual([r["baseVertex"] for r in rows], [1, 0, 70000])
        self.assertEqual([r["byteOffset"] for r in rows], [0, 8, 20])
        self.assertEqual([r["indexElementOffset"] for r in rows], [0, 2, 10])
        self.assertEqual([r["paddingBytes"] for r in rows], [2, 0, 0])
        self.assertEqual(len(self.blob), 32)
        self.assertEqual(struct.unpack_from("<3H", self.blob, 20), (0, 1, 65535))
        self.assertEqual(rows[2]["asPositionOffset"], 70000*12)
        self.assertEqual(rows[2]["asVertexCount"], 65536)
        proof = self.replay(self.blob, json.loads(wire.canonical(self.table)))
        self.assertEqual(proof[2]["restoredIndexSha256"], wire.digest(self.meshes[2].triangles.tobytes()))
        self.assertEqual(sum(r["pageCount"] for r in proof), 4)
        self.assertEqual([r["logicalInstance"] for r in self.table["instances"]], [0, 1, 2, 3])
        self.assertEqual(self.table["instances"][3]["materialSha256"], "b"*64)
        self.assertEqual(self.table["instances"][3]["sourceMaterial"], 0)

    def test_empty_unaligned_or_out_of_domain(self):
        for faces, size, offset in (([], 7, 0), ([[0, 1, 3]], 3, 0), ([[0, 1, 2]], 3, 2),
                                    ([[0, 1, 2]], 3, -4), ([[0, 1, 2]], 3, 0xfffffffc),
                                    ([[0x80000000]*3], 0x80000001, 0)):
            with self.subTest(faces=faces), self.assertRaises(ValueError):
                wire.layout(np.asarray(faces, dtype="<u4"), size, offset)
        r = self.table["windows"][0]
        with self.assertRaises(ValueError):
            wire.decode(self.blob[:6], r, 0)
        for key in ("baseVertex", "indexElementOffset", "indexCount"):
            with self.assertRaises(ValueError):
                wire.decode(self.blob, dict(r, **{key:0xffffffff}), 0)

    def test_resealed_tail_and_boundary_corruption(self):
        for at in (0, 5, 6, 7, 9, 19, 31):
            data, t = bytearray(self.blob), deepcopy(self.table)
            data[at] ^= 1
            reseal(data, t)
            with self.subTest(at=at), self.assertRaises(ValueError):
                self.replay(data, t)
        for data in (self.blob[:-4], self.blob+bytes(4)):
            table = deepcopy(self.table)
            reseal(data, table)
            with self.assertRaises(ValueError):
                self.replay(data, table)

    def test_resealed_metadata_and_primitive_or_corner_order(self):
        for key, value in (("indexElementOffset", 8), ("indexElementOffset", True), ("byteOffset", 12),
                           ("meshIndex", 0), ("indexStride", 2), ("format", "UInt16"), ("asVertexCount", 5),
                           ("material", 2), ("paddingBytes", 4), ("section", 1), ("indexCount", 6)):
            table = deepcopy(self.table)
            table["windows"][1][key] = value
            reseal(self.blob, table)
            with self.subTest(field=key), self.assertRaises(ValueError):
                self.replay(self.blob, table)
        for replacement in (self.blob[26:32]+self.blob[20:26], self.blob[22:26]+self.blob[20:22]+self.blob[26:]):
            table, data = deepcopy(self.table), self.blob[:20]+replacement
            reseal(data, table)
            with self.assertRaisesRegex(ValueError, "PrimitiveIndex"):
                self.replay(data, table)

    def test_duplicate_missing_extra_and_foreign_page_ids(self):
        faces = self.meshes[2].triangles
        for bad in ([[1, 1]], [[0], [0]], [[0]], [[2, 0]], [[]], []):
            with self.assertRaises(ValueError):
                wire.page_mapping(faces, [np.asarray(p, "<u4") for p in bad])
        self.assertNotEqual(wire.page_mapping(faces, self.pages[2]),
                            wire.page_mapping(faces, self.pages[2][::-1]))

    def test_node_slot_material_transform_and_stream_identity(self):
        for key, value in (("logicalInstance", 1), ("node", 999), ("ordinal", 1), ("material", 1),
                           ("materialSha256", "e"*64), ("transformSha256", "f"*64)):
            table = deepcopy(self.table)
            table["instances"][0][key] = value
            with self.assertRaises(ValueError):
                self.replay(self.blob, table)
        with self.assertRaises(ValueError):
            wire.instance_bindings(self.meshes, self.rows+self.rows[:1], self.materials)
        original = self.meshes[0]
        short = replace(original, attributes=dict(original.attributes, tangent=np.ones((1, 4), "<f4")))
        with self.assertRaises(ValueError):
            wire.streams(short, short.triangles)

    def test_keep_l0_vs_replace_and_zero_base(self):
        counts = wire.totals(self.meshes, self.table)
        summary = wire.aggregate([dict(counts=counts, manifestBytes=77)])
        self.assertEqual(summary["baseRequiredFor16"], 1)
        self.assertEqual(summary["nonzeroBases"], 2)
        self.assertEqual(summary["zeroBaseExtraBytes"], 12)
        self.assertEqual(summary["savedIndexBytes"], 6+12+24-32)
        self.assertEqual(summary["retainedExtraIndexBytes"], 32)
        self.assertEqual(summary["replacementStreamBytes"], summary["sourceAttributeBytes"]+32)
        self.assertEqual(summary["retainedSourcePlusProxyBytes"], summary["sourceStreamBytes"]+32)
        self.assertEqual(summary["expandedTriangles"], 5)
        json.dumps(summary, allow_nan=False)

    def test_table_limit_and_concurrent_binding_only_add_index_slots(self):
        model = dict(uniqueMeshes=640, requestedUVStreams=639, verifiedTextures=637,
                     attributes=dict(uv=639, normal=640, tangent=40))
        tables = wire.tables([model])
        self.assertTrue(tables["sourceOrMeshReplacement"]["withinCapacity"])
        self.assertEqual(tables["bothMeshIndicesBound"]["excess"], dict(index=640))
        self.assertEqual(tables["hypotheticalModelArenaAndSource"]["excess"], dict(index=1))
        self.assertEqual(tables["hypotheticalModelArena"]["slots"]["uv"], 639)
        self.assertFalse(tables["runtimeOccupancyVerified"])


if __name__ == "__main__":
    unittest.main()

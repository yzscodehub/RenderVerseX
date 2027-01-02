"""CPU checks for the generated virtual geometry scene and its source proof."""

from pathlib import Path
import json
import struct
from tempfile import TemporaryDirectory
import unittest

import fixture


class VirtualGeometryFixture(unittest.TestCase):
    def setUp(self):
        temporary = TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.scene = self.root / "scene"

    def change_document(self, edit):
        path = self.scene / "scene.gltf"
        doc = json.loads(path.read_bytes())
        edit(doc)
        path.write_text(json.dumps(doc), encoding="utf-8")
        return doc

    def replace_indices(self, indices, start=0):
        doc = json.loads((self.scene / "scene.gltf").read_bytes())
        first = doc["meshes"][0]["primitives"][0]["indices"]
        offset = doc["bufferViews"][first]["byteOffset"]
        with (self.scene / "scene.bin").open("r+b") as stream:
            stream.seek(offset + start * 4)
            stream.write(struct.pack(f"<{len(indices)}I", *indices))

    def test_smoke_density_instances_bounds_and_repeatability(self):
        result = fixture.generate(self.scene, cells=32, tiles=2, copies=2)
        self.assertEqual(set(path.name for path in self.scene.iterdir()), {"scene.gltf", "scene.bin"})
        self.assertEqual(result, fixture.validate(self.scene))
        self.assertEqual(result, fixture.generate(self.root / "repeat", cells=32, tiles=2, copies=2))
        self.assertEqual(result["uniqueTriangles"], 4096)
        self.assertEqual(result["expandedTriangles"], 8192)
        self.assertEqual(result["vertices"], 2178)
        self.assertEqual(result["sourceBufferBytes"], 2178 * 32 + 4096 * 12)
        self.assertEqual(result["meshCount"], 2)
        self.assertEqual(result["nodeCount"], 4)
        self.assertEqual([row[::2] for row in result["bounds"]], [[0, 0], [140, 32]])
        doc = json.loads((self.scene / "scene.gltf").read_bytes())
        self.assertEqual([node["mesh"] for node in doc["nodes"]], [0, 1, 0, 1])

    def test_generation_preserves_existing_destination(self):
        self.scene.mkdir()
        original = self.scene / "scene.bin"
        original.write_bytes(b"existing")
        with self.assertRaises(FileExistsError):
            fixture.generate(self.scene, 8, 1, 1)
        self.assertEqual(original.read_bytes(), b"existing")

    def test_bad_dimensions_rejected_before_creating_directory(self):
        for dims in ((0, 1, 1), (8, 0, 1), (8, 1, 0), (2.5, 1, 1), (513, 1, 1)):
            with self.subTest(dimensions=dims), self.assertRaises(ValueError):
                fixture.generate(self.scene, *dims)
            self.assertFalse(self.scene.exists())

    def test_binary_length_mismatch(self):
        fixture.generate(self.scene, 8, 1, 1)
        with (self.scene / "scene.bin").open("ab") as stream:
            stream.write(b"x")
        with self.assertRaisesRegex(ValueError, "Binary length"):
            fixture.validate(self.scene)

    def test_invalid_buffer_view(self):
        fixture.generate(self.scene, 8, 1, 1)
        self.change_document(lambda doc: doc["bufferViews"][1].update(byteOffset=0))
        with self.assertRaisesRegex(ValueError, "NORMAL buffer range"):
            fixture.validate(self.scene)

    def test_invalid_index(self):
        fixture.generate(self.scene, 8, 1, 1)
        self.replace_indices((81,))
        with self.assertRaisesRegex(ValueError, "outside the mesh"):
            fixture.validate(self.scene)

    def test_wrong_winding(self):
        fixture.generate(self.scene, 8, 1, 1)
        self.replace_indices((0, 1, 9))
        with self.assertRaisesRegex(ValueError, "winding"):
            fixture.validate(self.scene)

    def test_duplicate_triangle(self):
        fixture.generate(self.scene, 8, 1, 1)
        self.replace_indices((0, 9, 1), start=3)
        with self.assertRaisesRegex(ValueError, "missing or duplicate"):
            fixture.validate(self.scene)

    def test_wrong_position_bounds(self):
        fixture.generate(self.scene, 8, 1, 1)
        self.change_document(lambda doc: doc["accessors"][0]["max"].__setitem__(0, 10))
        with self.assertRaisesRegex(ValueError, "POSITION bounds"):
            fixture.validate(self.scene)

    def test_wrong_instances(self):
        fixture.generate(self.scene, 8, 2, 2)
        self.change_document(lambda doc: doc["nodes"][2].update(mesh=1))
        with self.assertRaisesRegex(ValueError, "mesh reference"):
            fixture.validate(self.scene)


if __name__ == "__main__":
    unittest.main()

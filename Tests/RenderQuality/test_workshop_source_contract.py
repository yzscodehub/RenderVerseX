import copy
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "Scripts/Assets"))
from generate_workshop_catalog import CatalogError, validate_model


class WorkshopSourceContract(unittest.TestCase):
    def setUp(self):
        self.model = {"asset":{"version":"2.0"}, "meshes":[{"primitives":[{}]}],
                      "buffers":[{"uri":"model.bin"}],"images":[{"uri":"textures/base.jpg"}]}
        self.files = {"tool/model.gltf", "tool/model.bin", "tool/textures/base.jpg"}

    def test_static_package(self):
        validate_model(self.model, "tool/model.gltf", self.files)

    def test_missing_dependency(self):
        with self.assertRaises(CatalogError):
            validate_model(self.model, "tool/model.gltf", {"tool/model.gltf"})

    def test_escape_and_remote_uri(self):
        for uri in ("../base.jpg", "%2e%2e/base.jpg", "https://example.invalid/a.jpg", "C:/asset.jpg"):
            with self.subTest(uri=uri), self.assertRaises(CatalogError):
                model = copy.deepcopy(self.model)
                model["images"][0]["uri"] = uri
                validate_model(model, "tool/model.gltf", self.files)

    def test_unsupported_features(self):
        for field, value in (("skins", [{}]), ("animations", [{}]),
                             ("extensionsRequired", ["KHR_draco_mesh_compression"]),
                             ("extensionsUsed", ["unsupported_material"])):
            with self.subTest(field=field), self.assertRaises(CatalogError):
                validate_model({**self.model,field:value}, "tool/model.gltf", self.files)

    def test_morph_and_lines(self):
        for primitive in ({"targets":[{}]}, {"mode":1}):
            with self.subTest(primitive=primitive), self.assertRaises(CatalogError):
                validate_model({**self.model,"meshes":[{"primitives":[primitive]}]}, "tool/model.gltf", self.files)


if __name__ == "__main__":
    unittest.main()

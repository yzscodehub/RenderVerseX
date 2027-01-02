"""Numerical checks for static diffuse transport, independent of Blender and the asset pack."""
import importlib.util
import json
from pathlib import Path
import struct
import unittest
from unittest import mock

import numpy as np


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "Scripts/Assets/bake_room_irradiance.py"
SPEC = importlib.util.spec_from_file_location("room_baker", SCRIPT)
BAKE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BAKE)


class Empty:
    def cast(self, origins, directions):
        return np.full(len(origins), BAKE.LIMIT), np.zeros_like(origins), np.zeros_like(origins)


class Floor(Empty):
    """Infinite horizontal floor, no other obstructions."""
    def cast(self, origins, directions):
        t, normals, colors = super().cast(origins, directions)
        down = directions[:, 1] < 0
        t[down] = np.minimum(-origins[down, 1]/directions[down, 1], BAKE.LIMIT)
        normals[down] = (0, 1, 0)
        colors[down] = (.5, .25, 0)
        return t, normals, colors


class RoomIrradianceTests(unittest.TestCase):
    def test_scene_uses_only_the_bytes_that_passed_acquisition(self):
        doc = {
            "extras": {"pbrt": {"light_sources": [
                {"pbrt": "infinite", "pbrt_transform": np.eye(4).flatten().tolist()}]}},
            "images": [{"mimeType": "image/png", "bufferView": 0}],
            "bufferViews": [{"buffer": 0, "byteOffset": 3, "byteLength": 4}]}
        blobs = {"living_room_extended.gltf": json.dumps(doc).encode(),
                 "living_room.bin": b"xyzRGBAtriangles",
                 "Sky19.pfm": b"PF\n1 1\n-1\n" + struct.pack("<3f", 1, 2, 3),
                 "LICENSE.txt": b"license"}
        manifest = {"files": [{"path": name, "sha256": BAKE.digest(data), "byteCount": len(data)}
                              for name, data in blobs.items()]}
        blobs["acquisition.json"] = json.dumps(manifest).encode()
        files = blobs.copy()

        def read_then_replace(path):
            data = files[path.name]
            files[path.name] = b"replacement"
            return data

        with mock.patch.object(Path, "resolve", lambda path, strict=False: path), \
                mock.patch.object(Path, "read_bytes", read_then_replace), \
                mock.patch.object(BAKE, "Scene") as scene:
            _, inputs, sky, _ = BAKE.load_scene(ROOT, ROOT)
            np.testing.assert_array_equal(sky(BAKE.AXES), np.tile([1., 2., 3.], (6, 1)))
            model, binary, _ = scene.call_args.args
            self.assertEqual(model, doc)
            self.assertIs(binary, blobs["living_room.bin"])
            self.assertEqual(BAKE.embedded_png(model, binary, 0), b"RGBA")
            self.assertEqual({item["path"]: item["sha256"] for item in inputs},
                             {name: BAKE.digest(data) for name, data in blobs.items()})
            files.update(blobs)
            files["living_room.bin"] = b"bad" + blobs["living_room.bin"][3:]
            with self.assertRaisesRegex(ValueError, "Acquired bytes changed"):
                BAKE.load_scene(ROOT, ROOT)
            scene.assert_called_once()

    def test_images_cannot_escape_the_verified_buffer(self):
        doc = {"images": [{"mimeType": "image/png", "bufferView": 0}],
               "bufferViews": [{"buffer": 0, "byteLength": 4}]}
        for bad in ({"buffer": 1}, {"byteOffset": -1}, {"byteLength": 5}):
            doc["bufferViews"][0] = {"buffer": 0, "byteLength": 4, **bad}
            with self.assertRaisesRegex(ValueError, "outside verified"):
                BAKE.embedded_png(doc, b"RGBA", 0)
        doc["images"][0]["uri"] = "external.png"
        with self.assertRaisesRegex(ValueError, "Expected embedded"):
            BAKE.embedded_png(doc, b"RGBA", 0)

    def evaluate(self, scene, height=1):
        def sky(rays):
            return np.broadcast_to((2., 1., .5), rays.shape)
        return BAKE.probe(scene, sky, np.array([0., height, 0.]), BAKE.sequence(4096, 2), 2, [2603, 9])

    def test_constant_environment_integrates_to_pi_and_max_range(self):
        result, visibility, energy = self.evaluate(Empty())
        np.testing.assert_allclose(result[:6, :3], np.tile(np.pi*np.array([2, 1, .5]), (6, 1)), atol=.003)
        np.testing.assert_allclose(result[:6, 3], 32)
        np.testing.assert_allclose(result[6:].flatten()[:6], 1024)
        self.assertEqual(visibility, 1)
        np.testing.assert_array_equal(energy[1:], 0)
        self.assertEqual(result[7, 2], 1)

    def test_lambertian_floor_blocks_half_sky_and_returns_colored_light(self):
        result, visibility, energy = self.evaluate(Floor())
        self.assertEqual(visibility, .5)
        self.assertGreater(energy[1], 0)
        self.assertEqual(energy[2], 0)
        np.testing.assert_allclose(result[2, :3], np.pi*np.array([2, 1, .5]), atol=.003)
        np.testing.assert_allclose(result[3, :3], np.pi*np.array([1, .25, 0]), atol=.003)
        # For p(mu) proportional to mu^16, E(1/mu)=17/16, E(1/mu^2)=17/15.
        self.assertAlmostEqual(result[3, 3], 17/16, places=3)
        self.assertAlmostEqual(result[6, 3], 17/15, places=3)
        self.assertEqual(self.evaluate(Floor(), .001)[0][7, 2], 0)
        np.testing.assert_array_equal(result, self.evaluate(Floor())[0])

    def test_inside_solid_rejected_even_when_clear_of_surface(self):
        class Interior:
            def cast(self, origins, directions):
                return np.ones(len(origins)), directions.copy(), np.zeros_like(origins)
        result, visibility, _ = self.evaluate(Interior())
        self.assertEqual(result[7, 2], 0)
        self.assertEqual(visibility, 0)
        np.testing.assert_array_equal(result[:6, :3], 0)

    def test_hierarchy_and_winding(self):
        vertices = np.array([[0, 0, 0], [1, 0, 0], [0, 1, 0]], dtype="<f4")
        binary = vertices.tobytes() + struct.pack("<3H", 0, 1, 2)
        doc = {
            "buffers": [{"uri": "living_room.bin", "byteLength": len(binary)}],
            "bufferViews": [{"buffer": 0}, {"buffer": 0, "byteOffset": vertices.nbytes}],
            "accessors": [{"type": "VEC3", "bufferView": 0, "componentType": 5126, "count": 3},
                          {"type": "SCALAR", "bufferView": 1, "componentType": 5123, "count": 3}],
            "nodes": [{"translation": [2, 3, 4], "children": [1]}, {"scale": [-2, 1, 1], "mesh": 0}],
            "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1, "material": 0}]}],
            "scenes": [{"nodes": [0]}], "scene": 0}
        (_, xyz, faces, _), = BAKE.primitives(doc, binary)
        np.testing.assert_array_equal(xyz[1], [0, 3, 4])
        np.testing.assert_array_equal(faces, [[2, 1, 0]])
        doc["nodes"][1]["children"] = [0]
        with self.assertRaises(ValueError):
            list(BAKE.primitives(doc, binary))

    def test_texture_wrap_and_mask(self):
        scene = BAKE.Scene.__new__(BAKE.Scene)
        scene.mat = np.array([0])
        scene.xyz = np.array([[[0, 0, 0], [1, 0, 0], [0, 1, 0]]])
        scene.uv = scene.xyz[..., :2]
        scene.colors = np.array([[.5, .25, .1]])
        scene.masks = {0: .5}
        scene.textures = {0: np.array([[[1., 0., 0., 1.], [0., 1., 0., 0.]]])}
        rgb, holes = scene.surface(np.array([0, 0]), np.array([[.25, 0, 0], [.75, 0, 0]]))
        np.testing.assert_array_equal(rgb, [[.5, 0, 0], [0, .25, 0]])
        np.testing.assert_array_equal(holes, [False, True])
        np.testing.assert_array_equal(BAKE.bilinear(scene.textures[0], np.array([[1.25, 0]]), True),
                                      [[1, 0, 0, 1]])

    def test_little_endian_layout_and_rejection(self):
        image = BAKE.layout((2, 3, 4), (-1., .5, 0.), (.25, .5, 1.))
        image[1+2+3*3, 8+7] = (9, 10, 1, 0)
        blob = BAKE.encode(image)
        self.assertEqual(struct.unpack_from("<8sII", blob), (b"RVXIPV01", 16, 13))
        self.assertEqual(len(blob), 16+16*13*8)
        self.assertEqual(struct.unpack_from("<12e", blob, 16), (2, 3, 4, 1, -1, .5, 0, 0, .25, .5, 1, 0))
        self.assertEqual(blob[40:16+16*8], bytes(13*8))
        self.assertEqual(struct.unpack_from("<4e", blob, len(blob)-8), (9, 10, 1, 0))
        for invalid in (-1., np.nan, np.inf):
            image[1, 0, 0] = invalid
            with self.assertRaises(ValueError):
                BAKE.encode(image)
        for count in (1, 65):
            with self.assertRaises(ValueError):
                BAKE.layout((2, 2, count), [0]*3, [1]*3)


if __name__ == "__main__":
    unittest.main()

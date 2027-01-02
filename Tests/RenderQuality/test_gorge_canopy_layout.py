"""Synthetic, asset-free checks for the optional near-tree projection subset."""

import hashlib
import io
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest

import numpy as np


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "Scripts/Assets"))
sys.path.insert(0, str(ROOT / "Samples/RenderVerseSamples/Tools"))
import generate_rainfall_gorge as gorge
import stage_rainfall_gorge as staging


def twig():
    """One eight-sheet TwigAtlas row, with deliberately shuffled vertex IDs."""
    positions, normals, uv, faces = [], [], [], []
    for col in range(8):
        angle = (col // 2) * np.pi / 4
        across = np.array([np.cos(angle), 0., np.sin(angle)])
        normal = np.cross(across, [0., 1., 0.])
        center = np.array([1., 5., 0.]) + (.2 if col % 2 else -.2) * normal
        start = len(positions)
        for x, y in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
            positions.append(center + across * x + [0., y, 0.])
            normals.append(normal)
            uv.append([(col * 128 + 64 + x * 60) / 1024, (64 - y * 60) / 128])
        faces.extend([[start, start + 1, start + 2], [start, start + 2, start + 3]])
    order = np.random.default_rng(42).permutation(32)
    return dict(positions=np.asarray(positions, np.float32)[order],
                normals=np.asarray(normals, np.float32)[order],
                uv=np.asarray(uv, np.float32)[order],
                indices=np.argsort(order)[faces].astype(np.uint32),
                base_rgba=np.full((128, 1024, 4), 255, np.uint8),
                normal_rgb=np.full((128, 1024, 3), 128, np.uint8),
                orm_rgb=np.full((128, 1024, 3), 64, np.uint8))


def bundle(crown, count=3):
    data = {"source_blend_sha256": np.array(gorge.PINE_FOREST_BLEND_SHA256)}
    for i in range(count):
        prefix = f"tree{i}_"
        data[prefix + "source_object"] = np.array(f"synthetic{i}")
        data[prefix + "trunk_material"] = np.array("pine_bark")
        data[prefix + "trunk_positions"] = np.array([[0, 0, 0], [.2, 0, 0], [0, 5, 0]], np.float32)
        data[prefix + "trunk_normals"] = np.tile([0., 0., 1.], (3, 1))
        data[prefix + "trunk_uv"] = np.zeros((3, 2), np.float32)
        data[prefix + "trunk_indices"] = np.array([[0, 1, 2]], np.uint32)
        data[prefix + "crown_material"] = np.array("pine_twig")
        data.update({prefix + "crown_" + k: v for k, v in crown.items()})
    buf = io.BytesIO()
    np.savez_compressed(buf, **data)
    return buf.getvalue()


def load(source, *layout):
    # Enter the real near-tree parser without touching a file or a cook tree.
    path = SimpleNamespace(open=lambda mode: io.BytesIO(source),
                           stat=lambda: SimpleNamespace(st_size=len(source)))
    textures = gorge.PineForestTextures(None, {})
    materials = []

    def material(*args, **kwargs):
        materials.append((args, kwargs))
        return len(materials)

    gltf = SimpleNamespace(material=material, mesh=lambda name, *parts: parts)
    trees = gorge.load_pine_tree_parts(path, textures, gltf, {"pine_bark": 0}, *layout)
    return trees, materials, textures.source_identity


class NearCanopyLayoutTests(unittest.TestCase):
    def test_crossed_is_an_exact_compacted_subset_with_original_scale_and_wind(self):
        source = bundle(twig())
        baseline, materials, identity = load(source)
        explicit, _, _ = load(source, "layered")
        crossed, other_materials, other_identity = load(source, "crossed")
        self.assertEqual(identity, other_identity)
        self.assertEqual(identity["treeGeometry"]["sha256"], hashlib.sha256(source).hexdigest())
        self.assertEqual(materials, other_materials)
        self.assertEqual(len(crossed), 3)
        for i in range(3):
            for part in (0, 1):
                for original, layered in zip(baseline[i][part][0], explicit[i][part][0]):
                    self.assertEqual(original.tobytes(), layered.tobytes())
                self.assertEqual(baseline[i][part][1], crossed[i][part][1])
            for original, kept in zip(baseline[i][0][0], crossed[i][0][0]):
                np.testing.assert_array_equal(original, kept)
            before, after = baseline[i][1][0], crossed[i][1][0]
            mask = np.repeat([True, True, False, False, True, True, False, False], 6)
            self.assertEqual(len(after[0]), 16)
            self.assertEqual(len(after[3]), 24)
            np.testing.assert_array_equal(np.unique(after[3]), np.arange(16))
            for channel in (0, 1, 2, 4):
                np.testing.assert_array_equal(before[channel][before[3][mask]], after[channel][after[3]])
            self.assertEqual(before[0][:, 1].max(), after[0][:, 1].max())
            self.assertTrue(np.all(after[4][:, 0] == -32768))
            self.assertTrue(np.any(after[4][:, 1] > 0))

    def test_missing_source_and_unstamped_layout_fail(self):
        with self.assertRaises(ValueError):
            gorge.generate(None, near_canopy_layout="crossed")
        with self.assertRaises(ValueError):
            gorge.assemble(None, near_canopy_layout="crossed")
        with self.assertRaises(ValueError):
            staging.stage(None, "Release", near_canopy_layout="crossed")
        with self.assertRaises(ValueError):
            load(bundle(twig(), 2), "crossed")
        with self.assertRaises(ValueError):
            load(bundle(twig()), "typo")
        inputs = {"nearCanopyLayout": "crossed"}
        staging.check_canopy_layout(inputs, inputs)
        for bad in ({}, {"nearCanopyLayout": "layered"}):
            with self.assertRaises(ValueError):
                staging.check_canopy_layout(bad, inputs)

    def test_malformed_clusters_fail_closed(self):
        for case in ("no_atlas", "missing_map", "bad_width", "empty_tile", "wrong_gutter",
                     "mixed_tile", "misordered", "lost_pair", "duplicate_face", "tilted",
                     "same_depth", "lost_height", "extra_degenerate"):
            with self.subTest(case=case):
                crown = twig()
                faces = crown["indices"]
                if case == "no_atlas":
                    for name in ("base_rgba", "normal_rgb", "orm_rgb"):
                        del crown[name]
                elif case == "missing_map":
                    del crown["orm_rgb"]
                elif case == "bad_width":
                    for name in ("base_rgba", "normal_rgb", "orm_rgb"):
                        crown[name] = crown[name][:, :-1]
                elif case == "empty_tile":
                    crown["base_rgba"][:, :128, 3] = 0
                elif case == "wrong_gutter":
                    crown["uv"][0, 0] += .002
                elif case == "mixed_tile":
                    crown["uv"][faces[0, 0], 0] += .125
                elif case == "misordered":
                    faces[[0, 1, 2, 3]] = faces[[2, 3, 0, 1]]
                elif case == "lost_pair":
                    crown["indices"] = faces[:-2]
                elif case == "duplicate_face":
                    faces[1] = faces[0]
                elif case == "tilted":
                    ids = np.unique(faces[8:12])
                    crown["positions"][ids, 0] += crown["positions"][ids, 2] * .1
                elif case == "same_depth":
                    crown["positions"][faces[2:4]] = crown["positions"][faces[:2]]
                elif case == "lost_height":
                    crown["positions"][np.unique(faces[4:8]), 1] += 1
                elif case == "extra_degenerate":
                    crown["indices"] = np.vstack((faces, np.zeros((1, 3), dtype=np.uint32)))
                with self.assertRaises(ValueError):
                    load(bundle(crown), "crossed")


if __name__ == "__main__":
    unittest.main()

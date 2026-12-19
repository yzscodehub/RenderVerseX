"""Validate distant Gorge masks, placement, topology, and projected coverage."""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import unittest

import numpy as np
from PIL import Image


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("gorge_lod", ROOT / "Scripts/Assets/bake_gorge_canopy_lod.py")
BAKER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BAKER)


class CanopyLodTests(unittest.TestCase):
    def test_padding_preserves_alpha_and_extends_leaf_color(self):
        data = np.zeros((BAKER.TILE_INTERIOR, BAKER.TILE_INTERIOR, 8), np.float32)
        data[35:65, 28:61] = [.125, .225, .07, .5, .4, 0, 0, .5]
        color, normal, orm = BAKER.pad_pixels(data)
        alpha = color[..., 3]
        self.assertEqual(np.count_nonzero(alpha), 30 * 33)
        self.assertTrue(np.all(alpha[BAKER.GUTTER:-BAKER.GUTTER, BAKER.GUTTER:-BAKER.GUTTER]
                               == np.rint(data[..., 3] * 255)))
        self.assertTrue(np.all(color[14, 14, :3] > 0))
        np.testing.assert_array_equal(normal[0, 0], [128, 128, 255])
        self.assertEqual(orm.dtype, np.uint8)

    def test_masked_raster_uses_nearest_leaf_in_depth_band(self):
        triangle = np.array(((.05, .05, .2), (.95, .05, .2), (.05, .95, .2)))
        near = triangle + (0, 0, .35)
        positions = np.array([triangle, near])
        normals = np.broadcast_to([0., 0., 1.], positions.shape)
        uv = np.array([[[.05,.05],[.25,.05],[.05,.25]], [[.55,.05],[.75,.05],[.55,.25]]])
        source = np.zeros((4, 4, 8), np.float32)
        source[:, :2] = [.8, .24, .08, 1, .76, 0, 0, 1]
        source[:, 2:] = [.3, .7, .1, 1, .6, 0, 0, 1]
        def layer(bounds):
            return BAKER.rasterize(positions, normals, uv, source, np.eye(3),
                                    [0.,0.], np.array([1.,1.]), bounds, (0, 1))
        both = layer((0, 1))
        lower = layer((0, .3))
        self.assertGreater(np.count_nonzero(both[..., 3]), 100)
        self.assertGreater(np.count_nonzero(lower[..., 3]), 100)
        self.assertGreater(np.mean(both[both[..., 3] == 1, 1]), .5)
        self.assertGreater(np.mean(lower[lower[..., 3] == 1, 0]), .6)
        source[..., 3] = .05
        self.assertFalse(np.any(layer((0, 1))[..., 3]))

    def test_bounding_root_matches_near_import(self):
        fake = {}
        indices = np.array([[0, 1, 2]], np.uint32)
        for part, coord in (("trunk", [[3, -1, 4], [3.2, -1, 4], [3, 8, 4]]),
                            ("crown", [[1, 2, 4], [5, 2, 4], [3, 9, 4]])):
            prefix = f"tree0_{part}_"
            fake[prefix + "positions"] = np.asarray(coord, np.float32)
            fake[prefix + "normals"] = np.tile([0, 1, 0], (3, 1))
            fake[prefix + "uv"] = np.zeros((3, 2))
            fake[prefix + "indices"] = indices
            fake[prefix + "material"] = np.array("pine_bark")
        trunk, crown = BAKER.load_tree(fake, 0)
        self.assertAlmostEqual(trunk[0][:, 1].min(), 0)
        self.assertAlmostEqual(crown[0][:, 1].max(), 12.9, places=5)
        np.testing.assert_allclose(trunk[0][:2, (0, 2)].mean(axis=0), 0, atol=2e-6)


def mips(mask):
    """Approximate one global cutoff-aware Cook step per mip."""
    image = Image.fromarray(mask)
    levels = [np.asarray(image, dtype=np.float32) / 255]
    coverage = float((levels[0] >= BAKER.ALPHA_CUTOFF).mean())
    while image.size != (1, 1):
        image = image.resize(tuple(max(1, x // 2) for x in image.size), Image.Resampling.BOX)
        value = np.asarray(image, dtype=np.float32) / 255
        threshold = np.quantile(value, 1 - coverage)
        strength = BAKER.ALPHA_CUTOFF * 1.004 / threshold if threshold > 1e-6 else 1
        levels.append(np.minimum(value * strength, 1.0))
    return levels


def projected(positions, azimuth, elevation):
    normal = np.array([np.cos(azimuth) * np.cos(elevation), np.sin(elevation),
                       np.sin(azimuth) * np.cos(elevation)])
    horizontally = np.array([-np.sin(azimuth), 0, np.cos(azimuth)])
    vertically = np.cross(horizontally, normal)
    return positions @ np.column_stack((horizontally, vertically))


def occupied_pixels(screen, uv, atlas):
    size = np.ceil(screen.max(axis=(0, 1))).astype(np.int32) + 1
    lower = np.maximum(0, np.floor(screen.min(axis=1)-.5).astype(np.int32))
    upper = np.minimum(size, np.ceil(screen.max(axis=1)+.5).astype(np.int32))
    span = np.maximum(upper - lower, 0)
    side_a, side_b = screen[:, 1]-screen[:, 0], screen[:, 2]-screen[:, 0]
    det = side_a[:, 0] * side_b[:, 1] - side_a[:, 1] * side_b[:, 0]
    counts = np.where(abs(det)>1e-9, span[:, 0] * span[:, 1], 0)
    face = np.repeat(np.arange(len(screen)), counts)
    offset = np.arange(counts.sum()) - np.repeat(np.cumsum(counts)-counts, counts)
    x = lower[face, 0] + offset % span[face, 0]
    y = lower[face, 1] + offset // span[face, 0]
    rel = np.column_stack((x+.5, y+.5)) - screen[face, 0]
    a = (rel[:, 0]*side_b[face, 1] - rel[:, 1]*side_b[face, 0]) / det[face]
    b = (side_a[face, 0]*rel[:, 1] - side_a[face, 1]*rel[:, 0]) / det[face]
    hits = (a>=0)&(b>=0)&(a+b<=1)
    face, x, y, a, b = (values[hits] for values in (face, x, y, a, b))
    du, dv = uv[face, 1]-uv[face, 0], uv[face, 2]-uv[face, 0]
    coordinates = uv[face, 0] + a[:, None]*du + b[:, None]*dv
    dx = (side_b[face, 1:2]*du - side_a[face, 1:2]*dv) / det[face, None]
    dy = (side_a[face, 0:1]*dv - side_b[face, 0:1]*du) / det[face, None]
    dims = np.array(atlas[0].shape[::-1])
    rho = np.maximum(np.linalg.norm(dx*dims, axis=1), np.linalg.norm(dy*dims, axis=1))
    lod = np.clip(np.log2(np.maximum(rho, 1)), 0, len(atlas)-1)
    level = lod.astype(np.int32)
    fraction = lod - level
    alpha = np.zeros_like(lod)
    for index, data in enumerate(atlas):
        selected = level == index
        if np.any(selected):
            uv_sample = coordinates[selected]
            alpha[selected] = BAKER.sample(data[..., None], uv_sample)[:, 0] * (1-fraction[selected])
            if index+1 < len(atlas):
                alpha[selected] += BAKER.sample(atlas[index+1][..., None], uv_sample)[:, 0] * fraction[selected]
    return int(np.unique((x+y*size[0])[alpha>=BAKER.ALPHA_CUTOFF]).size)


def run_asset_check(near_path, far_path):
    """Exercise actual NPZ data at three new perspectives and three distances."""
    with np.load(near_path, allow_pickle=False) as near, np.load(far_path, allow_pickle=False) as far:
        assert far["source_trees_sha256"].item() == hashlib.sha256(near_path.read_bytes()).hexdigest()
        assert far["source_archive_sha256"].item() == BAKER.ARCHIVE_SHA256
        assert float(far["alpha_cutoff"]) == BAKER.ALPHA_CUTOFF
        atlas = far["base_rgba"]
        assert atlas.dtype == np.uint8 and max(atlas.shape[:2]) <= 2048 and atlas.shape[2] == 4
        assert far["normal_rgb"].shape == far["orm_rgb"].shape == (*atlas.shape[:2], 3)
        for y in range(0, BAKER.ATLAS_HEIGHT-BAKER.TILE+1, BAKER.TILE):
            for x in range(0, BAKER.ATLAS_WIDTH-BAKER.TILE+1, BAKER.TILE):
                tile = atlas[y:y+BAKER.TILE, x:x+BAKER.TILE, 3]
                if np.any(tile) and np.any(tile == 0):  # Fully opaque bark tiles use wrap padding.
                    w = BAKER.GUTTER
                    assert not any(np.any(edge) for edge in (tile[:w], tile[-w:], tile[:, :w], tile[:, -w:]))

        far_mips = mips(atlas[..., 3])
        for tree in range(BAKER.TREE_COUNT):
            near_crown = BAKER.load_tree(near, tree)[1]
            near_pos, _, near_uv, near_indices, _ = near_crown
            near_mips = mips(near[f"tree{tree}_crown_base_rgba"][..., 3])
            verts = far[f"tree{tree}_vertices"]
            indices = far[f"tree{tree}_triangles"]
            assert verts.dtype == np.float32 and indices.dtype == np.uint32
            assert verts.ndim == 2 and verts.shape[1] == 8 and indices.shape[1] == 3
            assert len(indices) < 300 and indices.max() < len(verts)
            assert np.isfinite(verts).all()
            assert abs(float(verts[:, 1].min())) < 1e-4
            assert abs(float(verts[:, 1].max())-float(near_pos[:, 1].max())) < .03
            assert np.ptp(verts[:, 0]) > 1 and np.ptp(verts[:, 2]) > 1
            np.testing.assert_allclose(np.linalg.norm(verts[:, 3:6], axis=-1), 1, atol=1e-5)
            far_crown = indices[70:]  # Fixed 7-sided, 5-segment vertical stem.
            assert np.any(verts[far_crown.ravel(), 4] > .99)
            positive = []
            for degrees in (0, 45, 75):
                row = {}
                for height in (128, 64, 32):
                    results = []
                    for angle in np.arange(8) * np.pi / 4:
                        a = projected(near_pos[near_indices], angle, np.deg2rad(degrees))
                        b = projected(verts[:, :3][far_crown], angle, np.deg2rad(degrees))
                        minimum = np.minimum(a.min((0, 1)), b.min((0, 1)))
                        maximum = np.maximum(a.max((0, 1)), b.max((0, 1)))
                        scale = (height - 2) / (maximum - minimum)[1]
                        bounds = np.prod(np.ceil((maximum - minimum)*scale) + 2)
                        affected = occupied_pixels((a-minimum)*scale+1, near_uv[near_indices], near_mips)
                        replacement = occupied_pixels((b-minimum)*scale+1, verts[:, 6:][far_crown], far_mips)
                        results.append((affected, replacement, 100*affected/bounds, 100*replacement/bounds))
                    typical = np.asanyarray(results).mean(axis=0)
                    assert all(result[1] > 0 for result in results)
                    assert typical[1] > typical[0] * .35
                    row[height] = {"pixels_near": round(typical[0]), "pixels_far": round(typical[1]),
                                   "frame_percent_near": round(typical[2], 2),
                                   "frame_percent_far": round(typical[3], 2)}
                positive.append((degrees, row))
            print(json.dumps({"tree": tree, "triangle_count": len(indices), "coverage": dict(positive)}))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--near", type=Path)
    parser.add_argument("--far", type=Path)
    args, remaining = parser.parse_known_args()
    if args.near is None and args.far is None:
        unittest.main(argv=[__file__, *remaining])
    elif args.near is not None and args.far is not None:
        run_asset_check(args.near, args.far)
    else:
        parser.error("Specify both --near and --far for the complete asset check")

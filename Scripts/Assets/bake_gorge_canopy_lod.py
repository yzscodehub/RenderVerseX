"""Cook depth-layered Pine Forest vegetation for the distant Gorge slopes.

The input is a verified local Forest archive and the near tree NPZ. Each tree
uses independently masked height bands, three vertical orientations, and
horizontal canopy planes for elevated views. All trees share one atlas.
"""

from __future__ import annotations

import argparse
import hashlib
import io
from pathlib import Path
import zipfile

import numpy as np
from PIL import Image


ARCHIVE_SHA256 = "9d08c4883a0b0eac2bd001ef874795d5120889b59e97c52f482cf1da77e42c33"
BLEND_SHA256 = "fdce77741081f462f11e5cefe8bf79a0bc796727dbb6e51d12fc6cf20e9c9cfb"
ALPHA_CUTOFF = 0.25
TILE = 144
GUTTER = 8
ATLAS_WIDTH = 2048
ATLAS_HEIGHT = 1024
TREE_COUNT = 3
HEIGHT_BANDS = 4
ANGLE_COUNT = 3
SUPERSAMPLE = 2
TILE_INTERIOR = TILE - 2 * GUTTER


def unit(values):
    return values / np.maximum(np.linalg.norm(values, axis=-1, keepdims=True), 1e-8)


def srgb_to_linear(values):
    return np.where(values <= .04045, values / 12.92, ((values + .055) / 1.055) ** 2.4)


def linear_to_srgb(values):
    values = np.maximum(values, 0)
    return np.where(values <= .0031308, values * 12.92, 1.055 * values ** (1 / 2.4) - .055)


def byte_image(values):
    return np.rint(np.clip(values, 0, 1) * 255).astype(np.uint8)


def read_source(archive, stem, suffix, mode):
    name = f"textures/{stem}_{suffix}.png"
    member = archive.getinfo(name)
    if member.file_size > 128 * 1024 * 1024:
        raise ValueError(f"Pine Forest map is too large: {name}")
    with Image.open(io.BytesIO(archive.read(member)), formats=["PNG"]) as image:
        return np.asarray(image.convert(mode).resize((TILE_INTERIOR, TILE_INTERIOR),
                                                     Image.Resampling.LANCZOS))


def load_tree(bundle, tree):
    streams = []
    for part in ("trunk", "crown"):
        prefix = f"tree{tree}_{part}_"
        coords, normals, uv, indices = (bundle[prefix + field] for field in
                                         ("positions", "normals", "uv", "indices"))
        if (coords.ndim != 2 or coords.shape[1] != 3 or normals.shape != coords.shape
                or uv.shape != (len(coords), 2) or indices.ndim != 2 or indices.shape[1] != 3
                or not len(indices) or indices.dtype.kind not in "ui"
                or indices.min() < 0 or indices.max() >= len(coords)
                or not all(np.isfinite(values).all() for values in (coords, normals, uv))):
            raise ValueError(f"Malformed Pine Forest mesh {prefix}")
        streams.append((coords, normals, uv, indices, bundle[prefix + "material"].item()))
    trunk, crown = streams
    base = float(trunk[0][:, 1].min())
    root = trunk[0][trunk[0][:, 1] < base + .45].mean(axis=0)
    root[1] = base
    height = float(crown[0][:, 1].max() - base)
    if height < 3 or height > 80:
        raise ValueError(f"Implausible Pine Forest tree height for tree {tree}")
    scale = (12.9 + .67 * tree) / height
    # Match load_pine_tree_parts before per-instance scales and rotation.
    return tuple(((coords - root) * scale, normals, uv, indices, material)
                 for coords, normals, uv, indices, material in streams)


def sample(texture, uv):
    dimension = np.array((texture.shape[1], texture.shape[0]))
    position = uv * dimension - .5
    base = np.floor(position).astype(np.int32)
    fx, fy = (position - base).T
    x, y = base.T
    w, h = dimension
    return (texture[y % h, x % w] * ((1 - fx) * (1 - fy))[:, None]
            + texture[y % h, (x + 1) % w] * (fx * (1 - fy))[:, None]
            + texture[(y + 1) % h, x % w] * ((1 - fx) * fy)[:, None]
            + texture[(y + 1) % h, (x + 1) % w] * (fx * fy)[:, None])


def tangent_frame(positions, uv, normals):
    edge_a = positions[:, 1] - positions[:, 0]
    edge_b = positions[:, 2] - positions[:, 0]
    uv_a = uv[:, 1] - uv[:, 0]
    uv_b = uv[:, 2] - uv[:, 0]
    determinant = uv_a[:, 0] * uv_b[:, 1] - uv_a[:, 1] * uv_b[:, 0]
    sign = np.where(determinant < 0, -1., 1.)[:, None]
    raw_t = (edge_a * uv_b[:, 1:2] - edge_b * uv_a[:, 1:2]) * sign
    raw_b = (edge_b * uv_a[:, :1] - edge_a * uv_b[:, :1]) * sign
    tangent = unit(raw_t - normals * np.sum(raw_t * normals, axis=-1, keepdims=True))
    bitangent = np.cross(normals, tangent)
    bitangent *= np.where(np.sum(raw_b * bitangent, axis=-1, keepdims=True) < 0, -1., 1.)
    return tangent, bitangent


def rasterize(positions, normals, uv, texture, basis, lo, hi, depth_bounds, height_bounds):
    """Resolve the nearest masked leaf within an oriented canopy slice."""
    projected = positions @ basis
    size = TILE_INTERIOR * SUPERSAMPLE
    grid = (projected[..., :2] - lo) / (hi - lo) * size
    grid[..., 1] = size - grid[..., 1]
    lower = np.clip(np.floor(grid.min(axis=1) - .5).astype(np.int32), 0, size)
    upper = np.clip(np.ceil(grid.max(axis=1) + .5).astype(np.int32), 0, size)
    span = upper - lower
    edge_a, edge_b = grid[:, 1] - grid[:, 0], grid[:, 2] - grid[:, 0]
    det = edge_a[:, 0] * edge_b[:, 1] - edge_a[:, 1] * edge_b[:, 0]
    counts = np.where(abs(det) > 1e-9, span[:, 0] * span[:, 1], 0)
    face = np.repeat(np.arange(len(grid)), counts)
    offset = np.arange(counts.sum()) - np.repeat(np.cumsum(counts) - counts, counts)
    x = lower[face, 0] + offset % span[face, 0]
    y = lower[face, 1] + offset // span[face, 0]
    relative = np.column_stack((x + .5, y + .5)) - grid[face, 0]
    a = (relative[:, 0] * edge_b[face, 1] - relative[:, 1] * edge_b[face, 0]) / det[face]
    b = (edge_a[face, 0] * relative[:, 1] - edge_a[face, 1] * relative[:, 0]) / det[face]
    hit = (a >= 0) & (b >= 0) & (a + b <= 1)
    a, b, face, x, y = (values[hit] for values in (a, b, face, x, y))
    weights = np.stack((1 - a - b, a, b), axis=1)
    depth = np.einsum("nk,nk->n", projected[face, :, 2], weights)
    height = np.einsum("nk,nk->n", positions[face, :, 1], weights)
    hit = ((depth >= depth_bounds[0]) & (depth <= depth_bounds[1])
           & (height >= height_bounds[0]) & (height <= height_bounds[1]))
    depth, weights, face, x, y = (values[hit] for values in (depth, weights, face, x, y))
    texcoords = np.einsum("nkd,nk->nd", uv[face], weights)
    texels = sample(texture, texcoords)
    hit = texels[:, 3] >= ALPHA_CUTOFF
    depth, weights, face, texels = (values[hit] for values in (depth, weights, face, texels))
    pixels = (x + y * size)[hit]
    order = np.lexsort((-depth, pixels))
    if order.size:
        order = order[np.r_[True, np.diff(pixels[order]) != 0]]
    pixels, texels, weights, face = (values[order] for values in (pixels, texels, weights, face))
    shade_normal = unit(np.einsum("nkd,nk->nd", normals[face], weights))
    tangent, bitangent = tangent_frame(positions[face], uv[face], shade_normal)
    normal = unit(tangent * texels[:, 5:6] + bitangent * texels[:, 6:7] + shade_normal * texels[:, 7:8])
    normal = normal @ basis
    normal = np.where(normal[:, 2:] < 0, -normal, normal)
    # The second tangent axis follows glTF V, which points down the texture.
    normal[:, 1] *= -1
    raw = np.zeros((size * size, 8), np.float32)
    raw[pixels, :3] = texels[:, :3]
    raw[pixels, 3] = 1
    raw[pixels, 4] = texels[:, 4]
    raw[pixels, 5:] = normal
    return raw.reshape(TILE_INTERIOR, SUPERSAMPLE, TILE_INTERIOR, SUPERSAMPLE, 8).mean(axis=(1, 3))


def pad_pixels(payload):
    """Extend valid attributes under transparent pixels without dilating alpha."""
    tile = np.zeros((TILE, TILE, 8), np.float32)
    inner = tile[GUTTER:-GUTTER, GUTTER:-GUTTER]
    inner[:] = payload / np.maximum(payload[..., 3:4], 1e-8)
    inner[..., 3] = payload[..., 3]
    attributes = [0, 1, 2, 4, 5, 6, 7]
    valid = tile[..., 3] > 0
    fallback = tile[valid][:, attributes].mean(axis=0)
    fallback[4:] = (0, 0, 1)
    for _ in range(GUTTER + 3):
        ready = valid.copy()
        for dest, source in ((np.s_[1:, :], np.s_[:-1, :]), (np.s_[:-1, :], np.s_[1:, :]),
                             (np.s_[:, 1:], np.s_[:, :-1]), (np.s_[:, :-1], np.s_[:, 1:])):
            fill = ~valid[dest] & ready[source]
            for attribute in attributes:
                tile[dest][..., attribute][fill] = tile[source][..., attribute][fill]
            valid[dest][fill] = True
    for i, attribute in enumerate(attributes):
        tile[..., attribute][~valid] = fallback[i]
    tile[..., :3] = linear_to_srgb(tile[..., :3])
    tile[..., 5:] = unit(tile[..., 5:]) * .5 + .5
    orm = np.zeros((TILE, TILE, 3), np.uint8)
    orm[..., 0] = 255
    orm[..., 1] = byte_image(tile[..., 4])
    return byte_image(tile[..., :4]), byte_image(tile[..., 5:]), orm


class Atlas:
    def __init__(self):
        self.base = np.zeros((ATLAS_HEIGHT, ATLAS_WIDTH, 4), np.uint8)
        self.normal = np.full((ATLAS_HEIGHT, ATLAS_WIDTH, 3), (128, 128, 255), np.uint8)
        self.orm = np.full((ATLAS_HEIGHT, ATLAS_WIDTH, 3), (255, 204, 0), np.uint8)
        self.count = 0

    def append(self, material):
        columns = ATLAS_WIDTH // TILE
        x, y = (self.count % columns) * TILE, (self.count // columns) * TILE
        if y + TILE > ATLAS_HEIGHT:
            raise ValueError("Canopy atlas exceeded its fixed dimensions")
        self.count += 1
        subset = np.s_[y:y + TILE, x:x + TILE]
        self.base[subset], self.normal[subset], self.orm[subset] = material
        lo = np.array(((x + GUTTER) / ATLAS_WIDTH, (y + GUTTER) / ATLAS_HEIGHT))
        hi = np.array(((x + TILE - GUTTER) / ATLAS_WIDTH, (y + TILE - GUTTER) / ATLAS_HEIGHT))
        return lo, hi


def add_sheet(vertices, indices, atlas, source, basis, lo, hi, depth):
    uv0, uv1 = atlas.append(pad_pixels(source))
    projected = np.array(((lo[0], lo[1], depth), (hi[0], lo[1], depth),
                          (hi[0], hi[1], depth), (lo[0], hi[1], depth)))
    uv = np.array(((uv0[0], uv1[1]), (uv1[0], uv1[1]), (uv1[0], uv0[1]), (uv0[0], uv0[1])))
    start = len(vertices)
    for position, texcoord in zip(projected @ basis.T, uv):
        vertices.append((*position, *basis[:, 2], *texcoord))
    indices.extend(((start, start + 1, start + 2), (start, start + 2, start + 3)))


def cook_trunk(archive, atlas, stream, vertices, indices):
    points, _, _, _, material = stream
    if material not in {"pine_bark", "fir_bark", "pine_trunk_01", "pine_trunk_02",
                        "pine_trunk_03", "fir_trunk_01", "fir_trunk_03"}:
        raise ValueError(f"Unexpected Pine Forest bark material: {material}")
    color = read_source(archive, material, "diff", "RGB")
    normal = read_source(archive, material, "nor_gl", "RGB")
    roughness = read_source(archive, material, "rough", "L")
    alpha = np.full_like(roughness, 255)
    base = np.dstack((color, alpha))
    orm = np.stack((alpha, roughness, np.zeros_like(roughness)), axis=-1)
    uv0, uv1 = atlas.append([np.pad(field, ((GUTTER, GUTTER), (GUTTER, GUTTER), (0, 0)),
                                   mode="edge") for field in (base, normal, orm)])

    height = float(points[:, 1].max())
    ring_heights = np.array([0, .08, .26, .50, .76, 1]) * height
    ring_positions = []
    ring_radii = []
    for i, y in enumerate(ring_heights):
        slice_mask = np.abs(points[:, 1] - y) < max(height * .045, .22)
        slice_points = points[slice_mask][:, (0, 2)]
        middle = np.median(slice_points, axis=0) if len(slice_points) else np.zeros(2)
        # Fitted radii are limited by the root diameter so a lateral branch
        # cannot become a bulge in the low-LOD trunk.
        widths = np.linalg.norm(slice_points - middle, axis=-1)
        radius = float(np.quantile(widths, .42)) if len(widths) else .01
        if i > 0:
            radius = min(radius, ring_radii[0] * (1 - .84 * y / height))
            if len(slice_points) == 0 or np.linalg.norm(middle-ring_positions[-1]) > .37:
                middle = ring_positions[-1]
        ring_positions.append(middle)
        ring_radii.append(max(radius, .01))
    start = len(vertices)
    radial_faces = 7
    for y, center, radius in zip(ring_heights, ring_positions, ring_radii):
        for i in range(radial_faces + 1):
            angle = i * 2 * np.pi / radial_faces
            x, z = np.cos(angle), np.sin(angle)
            u = (1 - i / radial_faces) * (uv1[0] - uv0[0]) + uv0[0]
            v = uv1[1] - y / height * (uv1[1] - uv0[1])
            vertices.append((center[0] + radius * x, y, center[1] + radius * z, x, 0, z, u, v))
    for layer in range(len(ring_heights) - 1):
        for i in range(radial_faces):
            a = start + layer * (radial_faces + 1) + i
            b = a + radial_faces + 1
            indices.extend(((a, b, a + 1), (a + 1, b, b + 1)))


def cook_crown(atlas, bundle, tree, stream, vertices, indices):
    points, normals, uv, geometry, _ = stream
    prefix = f"tree{tree}_crown_"
    rgba = bundle[prefix + "base_rgba"].astype(np.float32) / 255
    normal_map = bundle[prefix + "normal_rgb"].astype(np.float32) / 127.5 - 1
    rough = bundle[prefix + "orm_rgb"][..., 1:2].astype(np.float32) / 255
    if rgba.ndim != 3 or rgba.shape[2] != 4 or normal_map.shape != rgba[..., :3].shape:
        raise ValueError(f"Bad baked foliage atlas for tree {tree}")
    texture = np.concatenate((srgb_to_linear(rgba[..., :3]), rgba[..., 3:4],
                               rough, normal_map), axis=-1)
    positions, normals, uv = points[geometry], normals[geometry], uv[geometry]
    bounds = np.linspace(points[:, 1].min(), points[:, 1].max(), HEIGHT_BANDS + 1)
    for low, high in zip(bounds[:-1], bounds[1:]):
        included = ((positions[..., 1].max(axis=1) >= low) & (positions[..., 1].min(axis=1) <= high))
        sliced, slice_normal, slice_uv = positions[included], normals[included], uv[included]
        for azimuth in np.arange(ANGLE_COUNT) * np.pi / ANGLE_COUNT:
            direction = np.array((np.cos(azimuth), 0, np.sin(azimuth)))
            up = np.array((0, 1, 0))
            basis = np.column_stack((direction, up, np.cross(direction, up)))
            projected = sliced @ basis
            lo = np.array((projected[..., 0].min() - .02, low - .008))
            hi = np.array((projected[..., 0].max() + .02, high + .008))
            front = float(projected[..., 2].min()) - .001
            rear = float(projected[..., 2].max()) + .001
            midpoint = (front + rear) * .5
            for lower, upper in ((front, midpoint), (midpoint, rear)):
                layer = rasterize(sliced, slice_normal, slice_uv, texture, basis, lo, hi,
                                  (lower, upper), (low, high))
                if np.any(layer[..., 3]):
                    add_sheet(vertices, indices, atlas, layer, basis, lo, hi, (lower + upper) * .5)

        # A horizontal slice maintains the branch mass from high overlook
        # angles even when every vertical plane foreshortens.
        basis = np.column_stack(((1, 0, 0), (0, 0, -1), (0, 1, 0)))
        projected = sliced @ basis
        lo = projected[..., :2].min(axis=(0, 1)) - .02
        hi = projected[..., :2].max(axis=(0, 1)) + .02
        layer = rasterize(sliced, slice_normal, slice_uv, texture, basis, lo, hi,
                          (low, high), (low, high))
        if np.any(layer[..., 3]):
            add_sheet(vertices, indices, atlas, layer, basis, lo, hi, (low + high) * .5)


def cook(trees, archive_path, output):
    if output.exists():
        raise FileExistsError(output)
    if trees.stat().st_size > 128 * 1024 * 1024:
        raise ValueError("Unexpected near tree bundle size")
    tree_bytes = trees.read_bytes()
    with archive_path.open("rb") as source:
        archive_identity = hashlib.file_digest(source, "sha256").hexdigest()
        if archive_identity != ARCHIVE_SHA256:
            raise ValueError("Pine Forest archive does not match the pinned SHA256")
        source.seek(0)
        with zipfile.ZipFile(source) as archive, np.load(io.BytesIO(tree_bytes), allow_pickle=False) as bundle:
            if bundle["source_blend_sha256"].item() != BLEND_SHA256:
                raise ValueError("The near geometry must identify the verified Pine Forest scene")
            atlas = Atlas()
            result = {"source_trees_sha256": np.array(hashlib.sha256(tree_bytes).hexdigest()),
                      "source_archive_sha256": np.array(archive_identity),
                      "alpha_cutoff": np.float32(ALPHA_CUTOFF)}
            for tree in range(TREE_COUNT):
                trunk, crown = load_tree(bundle, tree)
                vertices, indices = [], []
                cook_trunk(archive, atlas, trunk, vertices, indices)
                cook_crown(atlas, bundle, tree, crown, vertices, indices)
                vertices = np.asarray(vertices, np.float32)
                indices = np.asarray(indices, np.uint32)
                if len(indices) >= 300 or len(indices) <= 70:
                    raise ValueError(f"Tree {tree} has an unexpected LOD triangle count")
                result[f"tree{tree}_vertices"] = vertices
                result[f"tree{tree}_triangles"] = indices
                result[f"tree{tree}_weight"] = np.clip(vertices[:, 1] / vertices[:, 1].max(), 0, 1)
                print(f"Tree {tree}: {len(vertices)} vertices, {len(indices)} triangles", flush=True)
            result.update(base_rgba=atlas.base, normal_rgb=atlas.normal, orm_rgb=atlas.orm)
    with output.open("xb") as stream:
        np.savez_compressed(stream, **result)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--trees", type=Path, required=True)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    cook(args.trees, args.archive, args.output)


if __name__ == "__main__":
    main()

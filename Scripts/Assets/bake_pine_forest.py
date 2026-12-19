"""Bake repeated Pine Forest twig meshes into local, textured foliage sheets."""

from __future__ import annotations

import hashlib
from pathlib import Path
import tempfile
import zipfile

import bpy
import numpy as np


ARCHIVE_SHA256 = "9d08c4883a0b0eac2bd001ef874795d5120889b59e97c52f482cf1da77e42c33"
TILE_SIZE = 128
GUTTER = 4
SUPERSAMPLE = 2
SHEET_ANGLES = np.arange(4) * np.pi / 4
DEPTH_BANDS = 2
ATLAS_COLUMNS = 8


def read_texture(archive, working_directory, stem, suffix):
    filename = f"{stem}_{suffix}.png"
    member = archive.getinfo(f"textures/{filename}")
    if member.file_size > 128 * 1024 * 1024:
        raise ValueError(f"Unexpected Pine Forest source image size for {filename}")
    location = working_directory / filename
    location.write_bytes(archive.read(member))
    image = bpy.data.images.load(str(location), check_existing=False)
    try:
        image.colorspace_settings.name = "Non-Color"
        image.scale(1024, 1024)
        rgba = np.empty((1024, 1024, 4), np.float32)
        image.pixels.foreach_get(rgba.reshape(-1))
    finally:
        bpy.data.images.remove(image)
    # Blender pixel buffers start at the bottom row. Atlas arrays are top-down.
    return np.ascontiguousarray(rgba[::-1])


def read_materials(archive_path, output_directory):
    """Read only pinned, named PNGs from the verified Pine Forest release."""
    with archive_path.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != ARCHIVE_SHA256:
            raise ValueError("Unexpected Pine Forest archive")
        source.seek(0)
        with zipfile.ZipFile(source) as archive, tempfile.TemporaryDirectory(
            prefix="pine_textures_", dir=output_directory
        ) as directory:
            atlas_sources = {}
            for stem in ("pine_twig", "fir_twig"):
                fields = [read_texture(archive, Path(directory), stem, suffix)
                          for suffix in ("diff", "alpha", "rough")]
                color = fields[0][..., :3]
                color = np.where(color <= 0.04045, color / 12.92, ((color + 0.055) / 1.055) ** 2.4)
                atlas_sources[stem] = np.concatenate(
                    (color, fields[1][..., :1], fields[2][..., :1]), axis=2
                )
            return atlas_sources


def normalize(vectors):
    return vectors / np.maximum(np.linalg.norm(vectors, axis=-1, keepdims=True), 1e-8)


def mesh_streams(mesh):
    mesh.calc_loop_triangles()
    angle_vertices = np.empty((len(mesh.vertices), 3), np.float32)
    mesh.vertices.foreach_get("co", angle_vertices.reshape(-1))
    angle_normals = np.empty((len(mesh.loops), 3), np.float32)
    mesh.corner_normals.foreach_get("vector", angle_normals.reshape(-1))
    uv = mesh.attributes.get("UVMap")
    if uv is None or uv.domain != "CORNER":
        raise ValueError("Pine twig does not have the authored UVMap")
    components = 2 if uv.data_type == "FLOAT2" else 3
    angle_uv = np.empty((len(mesh.loops), components), np.float32)
    uv.data.foreach_get("vector", angle_uv.reshape(-1))
    angle_uv[:, 1] = 1.0 - angle_uv[:, 1]
    loop_vertices = np.empty(len(mesh.loops), np.int32)
    mesh.loops.foreach_get("vertex_index", loop_vertices)
    indices = np.array([tuple(triangle.loops) for triangle in mesh.loop_triangles], np.int32)
    return angle_vertices, angle_vertices[loop_vertices[indices]], angle_normals[indices], angle_uv[indices, :2]


def sample_texture(texture, uv):
    texels = uv * texture.shape[0] - 0.5
    base = np.floor(texels).astype(np.int32)
    offset = texels - base
    x, y = base.T
    u, v = offset.T
    size = texture.shape[0]
    return (texture[y % size, x % size] * ((1 - u) * (1 - v))[:, None]
            + texture[y % size, (x + 1) % size] * (u * (1 - v))[:, None]
            + texture[(y + 1) % size, x % size] * ((1 - u) * v)[:, None]
            + texture[(y + 1) % size, (x + 1) % size] * (u * v)[:, None])


def rasterize(projected, normals, uv, source, lo, extent, depth_limits):
    """Rasterize original twig triangles with a depth test within one sheet band."""
    interior = TILE_SIZE - GUTTER * 2
    size = interior * SUPERSAMPLE
    screen = (projected[..., :2] - lo) / extent * size
    screen[..., 1] = size - screen[..., 1]
    lower = np.clip(np.floor(screen.min(axis=1) - 0.5).astype(np.int32), 0, size)
    upper = np.clip(np.ceil(screen.max(axis=1) + 0.5).astype(np.int32), 0, size)
    spans = upper - lower
    side_a, side_b = screen[:, 1] - screen[:, 0], screen[:, 2] - screen[:, 0]
    det = side_a[:, 0] * side_b[:, 1] - side_a[:, 1] * side_b[:, 0]
    counts = np.where(abs(det) > 1e-9, spans[:, 0] * spans[:, 1], 0)
    triangle = np.repeat(np.arange(len(screen)), counts)
    offset = np.arange(counts.sum()) - np.repeat(np.cumsum(counts) - counts, counts)
    x = lower[triangle, 0] + offset % spans[triangle, 0]
    y = lower[triangle, 1] + offset // spans[triangle, 0]
    relative = np.column_stack((x + 0.5, y + 0.5)) - screen[triangle, 0]
    a = (relative[:, 0] * side_b[triangle, 1] - relative[:, 1] * side_b[triangle, 0]) / det[triangle]
    b = (side_a[triangle, 0] * relative[:, 1] - side_a[triangle, 1] * relative[:, 0]) / det[triangle]
    hit = (a >= 0) & (b >= 0) & (a + b <= 1)
    a, b, triangle, x, y = a[hit], b[hit], triangle[hit], x[hit], y[hit]
    weight = np.stack((1 - a - b, a, b), axis=1)
    depth = np.einsum("nk,nk->n", projected[triangle, :, 2], weight)
    hit = (depth >= depth_limits[0]) & (depth <= depth_limits[1])
    depth, weight, triangle, x, y = depth[hit], weight[hit], triangle[hit], x[hit], y[hit]
    coordinates = np.einsum("nkd,nk->nd", uv[triangle], weight)
    shading = sample_texture(source, coordinates)
    covered = shading[:, 3] >= 0.25
    depth, weight, triangle = depth[covered], weight[covered], triangle[covered]
    pixels = (x + y * size)[covered]
    order = np.lexsort((-depth, pixels))
    seen = np.r_[True, pixels[order][1:] != pixels[order][:-1]] if len(order) else np.array([], bool)
    nearest = order[seen]
    pixels = pixels[nearest]

    values = np.zeros((size * size, 8), np.float32)
    selected = shading[covered][nearest]
    values[pixels, :3] = selected[:, :3]
    values[pixels, 3] = 1.0
    values[pixels, 4] = selected[:, 4]
    selected_normals = normalize(np.einsum(
        "nkd,nk->nd", normals[triangle[nearest]], weight[nearest]
    ))
    selected_normals = np.where(selected_normals[:, 2:] < 0, -selected_normals, selected_normals)
    # The export flips Blender's texture V for the top-down glTF atlas.
    # The generated bitangent follows that V and points opposite our sheet up.
    selected_normals[:, 1] *= -1
    values[pixels, 5:] = selected_normals
    return values.reshape(interior, SUPERSAMPLE, interior, SUPERSAMPLE, 8).mean(axis=(1, 3))


def export_tile(payload):
    """Filter premultiplied attributes and extend RGB into the transparent gutter."""
    array = np.zeros((TILE_SIZE, TILE_SIZE, 8), np.float32)
    inner = array[GUTTER:-GUTTER, GUTTER:-GUTTER]
    inner[...] = payload / np.maximum(payload[..., 3:4], 1e-8)
    inner[..., 3] = payload[..., 3]
    valid = array[..., 3] > 0
    array[..., 4] = np.where(valid, array[..., 4], 0.8)
    array[..., 7] = np.where(valid, array[..., 7], 1.0)
    for _ in range(GUTTER + 2):
        original = valid.copy()
        for target, source in ((np.s_[1:, :], np.s_[:-1, :]), (np.s_[:-1, :], np.s_[1:, :]),
                               (np.s_[:, 1:], np.s_[:, :-1]), (np.s_[:, :-1], np.s_[:, 1:])):
            fill = ~valid[target] & original[source]
            for component in (0, 1, 2, 4, 5, 6, 7):
                array[target][..., component][fill] = array[source][..., component][fill]
            valid[target][fill] = True
    color = np.maximum(array[..., :3], 0)
    array[..., :3] = np.where(color <= 0.0031308, color * 12.92, color ** (1 / 2.4) * 1.055 - 0.055)
    normals = normalize(array[..., 5:])
    normal_bytes = np.rint(np.clip(normals * 0.5 + 0.5, 0, 1) * 255).astype(np.uint8)
    normal_bytes[~valid] = (128, 128, 255)
    color_bytes = np.rint(np.clip(array[..., :4], 0, 1) * 255).astype(np.uint8)
    orm_bytes = np.zeros((*array.shape[:2], 3), np.uint8)
    orm_bytes[..., 0] = 255
    orm_bytes[..., 1] = np.rint(np.clip(array[..., 4], 0, 1) * 255).astype(np.uint8)
    return color_bytes, normal_bytes, orm_bytes


class TwigAtlas:
    def __init__(self, source, twig_count):
        self.source = source
        self.rows = (twig_count * len(SHEET_ANGLES) * DEPTH_BANDS + ATLAS_COLUMNS - 1) // ATLAS_COLUMNS
        shape = (self.rows * TILE_SIZE, ATLAS_COLUMNS * TILE_SIZE)
        self.base = np.zeros((*shape, 4), np.uint8)
        self.normal = np.tile(np.array([128, 128, 255], np.uint8), (*shape, 1))
        self.orm = np.tile(np.array([255, 204, 0], np.uint8), (*shape, 1))
        self.next_tile = 0

    def bake(self, mesh):
        points, vertices, normals, uv = mesh_streams(mesh)
        center = points.mean(axis=0)
        _, axes = np.linalg.eigh(np.cov(points.T))
        along, across = axes[:, -1], axes[:, -2]
        other = np.cross(along, across)
        positions, coordinates, quads = [], [], []
        for angle in SHEET_ANGLES:
            up = across * np.cos(angle) + other * np.sin(angle)
            normal = np.cross(along, up)
            basis = np.column_stack((along, up, normal))
            projected = (vertices - center) @ basis
            relative_normals = normals @ basis
            a, b = projected[..., :2].min(axis=(0, 1)), projected[..., :2].max(axis=(0, 1))
            margin = (b - a) * 0.015 + 0.0001
            lo, hi = a - margin, b + margin
            depth_range = np.linspace(projected[..., 2].min(), projected[..., 2].max(), DEPTH_BANDS + 1)
            for near, far in zip(depth_range[:-1], depth_range[1:]):
                payload = rasterize(projected, relative_normals, uv, self.source, lo, hi - lo, (near, far))
                tile = self.next_tile
                self.next_tile += 1
                if not np.any(payload[..., 3]):
                    continue
                col, row = tile % ATLAS_COLUMNS, tile // ATLAS_COLUMNS
                x, y = col * TILE_SIZE, row * TILE_SIZE
                region = np.s_[y:y + TILE_SIZE, x:x + TILE_SIZE]
                self.base[region], self.normal[region], self.orm[region] = export_tile(payload)
                depth = (near + far) / 2
                quads.append(tuple(range(len(positions), len(positions) + 4)))
                corners = ((lo[0], lo[1], depth), (hi[0], lo[1], depth),
                           (hi[0], hi[1], depth), (lo[0], hi[1], depth))
                positions.extend(np.asarray(corners) @ basis.T + center)
                u0, u1 = (x + GUTTER) / self.base.shape[1], (x + TILE_SIZE - GUTTER) / self.base.shape[1]
                v0 = 1 - (y + TILE_SIZE - GUTTER) / self.base.shape[0]
                v1 = 1 - (y + GUTTER) / self.base.shape[0]
                coordinates.extend(((u0, v0), (u1, v0), (u1, v1), (u0, v1)))
        if not quads:
            raise ValueError(f"Pine Forest twig has an empty baked silhouette: {mesh.name}")
        replacement = bpy.data.meshes.new(f"Gorge Cluster {mesh.name}")
        replacement.from_pydata(positions, [], quads)
        replacement.materials.append(next(material for material in mesh.materials if material is not None))
        replacement.uv_layers.new(name="UVMap").data.foreach_set(
            "uv", np.asarray(coordinates, np.float32).reshape(-1)
        )
        replacement.update()
        return replacement

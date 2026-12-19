#!/usr/bin/env python3
"""Author the original Rainfall Gorge scene and its independent sky."""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import math
from pathlib import Path
from zipfile import ZipFile

import numpy as np
from PIL import Image, ImageDraw

from generate_external_asset_catalog_v4 import (
    asset_content_id,
    dependency_identity,
    self_identity,
    sorted_records,
)
from rainfall_gorge_sources import Geology, load_bank_meshes, load_distant_forest, orient_sky, terrain_atlas

SAMPLES = Path(__file__).resolve().parents[2] / "Samples/RenderVerseSamples"
LAYOUT = SAMPLES / "Showcases/RainfallGorge/Scene.json"
MANIFEST = SAMPLES / "Manifests/renderverse-samples.json"
VERSION = "1"
AUTHOR = "RenderVerseX contributors"
LICENSE = (
    f"Original Rainfall Gorge assets by {AUTHOR}.\n"
    "These independently generated scene data, geometry, textures, and sky "
    "radiance are dedicated to the public domain under CC0 1.0 Universal. "
    "This dedication covers only the generated assets in the Rainfall Gorge "
    "package.\n"
    "https://creativecommons.org/publicdomain/zero/1.0/legalcode\n"
)
PINE_FOREST_ARCHIVE_SIZE = 2746288533
PINE_FOREST_ARCHIVE_SHA1 = "28f70adfe38f8fe6c82b5f16561dd865072881da"
PINE_FOREST_ARCHIVE_SHA256 = "9d08c4883a0b0eac2bd001ef874795d5120889b59e97c52f482cf1da77e42c33"
PINE_FOREST_BLEND_SHA256 = "fdce77741081f462f11e5cefe8bf79a0bc796727dbb6e51d12fc6cf20e9c9cfb"
PINE_FOREST_URL = "https://polyhaven.com/collections/pine_forest"
PINE_FOREST_LICENSE = (
    f"Selected textures from the Pine Forest collection by Poly Haven and its "
    f"credited contributors, available at {PINE_FOREST_URL}. "
    "The collection textures are licensed under CC0 1.0 Universal. "
    "RenderVerseX resampled and repacked the selected textures before applying "
    "them to the Rainfall Gorge scene. See Nature/material-sources.json for "
    "the source archive and member identities.\n"
)
PINE_FOREST_TRUNKS = {
    "fir_bark", "fir_trunk_01", "fir_trunk_03", "pine_bark",
    "pine_trunk_01", "pine_trunk_02", "pine_trunk_03",
}
PINE_FOREST_CROWNS = {"fir_twig", "pine_twig"}


def read_layout():
    layout = json.loads(LAYOUT.read_bytes())
    definition, = [item for item in json.loads(MANIFEST.read_bytes())["samples"] if item["id"] == "rainfall-gorge"]
    layout["cameraBookmarks"] = definition["cameraBookmarks"]
    anchors = {c["id"]: c for c in layout["cameraBookmarks"]}
    path = layout["walkthrough"]["waypoints"]
    if (layout["schema"] != "RVX.RainfallGorgeLayout" or layout["version"] != 1 or
            set(anchors) != {"hero", "shore", "forest", "cascade", "vista", "walkthrough"} or
            len(path) < 2 or any(len(point) != 3 or not np.isfinite(point).all() for point in path) or
            np.any(np.diff(np.asarray(path)[:, 2]) >= 0) or
            path[0] != anchors["walkthrough"]["position"]):
        raise ValueError("Missing or conflicting gorge route and camera definitions")
    return layout


def json_bytes(document) -> bytes:
    return (json.dumps(document, ensure_ascii=False, indent=2) + "\n").encode("utf-8")


def smoothstep(start, end, value):
    t = np.clip((value - start) / (end - start), 0, 1)
    return t * t * (3 - 2 * t)


def normalize(v):
    return v / np.maximum(np.linalg.norm(v, axis=-1, keepdims=True), 1e-9)


def river(layout, z):
    rows = np.array(layout["river"], dtype=np.float64)
    offsets = rows[:, 0]
    x = rows[:, 1]
    slope = np.r_[
        (x[1] - x[0]) / (offsets[1] - offsets[0]),
        (x[2:] - x[:-2]) / (offsets[2:] - offsets[:-2]),
        (x[-1] - x[-2]) / (offsets[-1] - offsets[-2]),
    ]
    z = np.clip(z, offsets[0], offsets[-1])
    interval = np.clip(np.searchsorted(offsets, z, side="right") - 1, 0, len(rows) - 2)
    span = offsets[interval + 1] - offsets[interval]
    t = (z - offsets[interval]) / span
    tc = t * t * t
    ts = t * t
    center = (
        (2 * tc - 3 * ts + 1) * x[interval]
        + (tc - 2 * ts + t) * span * slope[interval]
        + (-2 * tc + 3 * ts) * x[interval + 1]
        + (tc - ts) * span * slope[interval + 1]
    )
    return center, np.interp(z, offsets, rows[:, 2]), np.interp(z, offsets, rows[:, 3])


def ground_height(layout, x, z):
    center, water, half_width = river(layout, z)
    away = np.abs(x - center)
    across = away / half_width
    banks = 0.27 + 0.18 * np.sin(z * 0.198) + 0.13 * np.sin(z * 0.571 + x * 0.73)
    # Gravel bars and small lenses of coarse scree interrupt the water line.
    # All offsets are relative to the same Hermite cross section used for the
    # ribbon. The stream has a continuous deep core and intersects both banks.
    shoal = noise_world(x * .8, z, .34, 799) * .16 + noise_world(x, z, .88, 810) * .07
    bars = smoothstep(.22, .9, across) * (1 - smoothstep(1.03, 1.43, across))
    channel = water - .66 + .73 * smoothstep(.13, .98, across)
    channel += .19 * np.sin(z * .71 + x * .5) * (1 - smoothstep(.24, .9, across))
    beach = water + banks + np.clip(away - half_width, 0, 28) * 0.045
    beach += (0.24 * np.sin(x * 0.44 + z * 0.22) + 0.14 * np.cos(z * 0.55 - x * 0.8)) * smoothstep(
        1.0, 2.1, across
    )
    base = channel * (1 - smoothstep(0.98, 1.23, across)) + beach * smoothstep(0.98, 1.23, across)
    base += bars * shoal
    # Bound both edges above the ribbon. Avoid cuts exposing an open sheet
    # of water even on a low bank or a particularly coarse chunk.
    base = np.maximum(base, water + .13 - 1.13 * (1 - smoothstep(.73, .995, across)))
    wall = np.where(x < center, 31.5, 24.0) + 4.5 * np.sin(z * 0.087)
    wall += np.where(x < center, 4.1 * np.cos(z * 0.048), -3.7 * np.sin(z * 0.16))
    rock = smoothstep(wall - 4.4, wall + 12, away)
    ridges = (
        15.3
        + 8.5 * np.sin(z * 0.053 + x * 0.024)
        + 6.0 * np.sin(x * 0.079 - z * 0.050)
        + 2.4 * np.sin(z * 0.30 + x * 0.093)
    )
    fissures = (
        noise_world(x, z, 0.19, 73) * 2.6
        + noise_world(x, z, 0.43, 77) * 1.18
        + noise_world(x, z, 0.91, 97) * 0.48
    )
    bank_relief = noise_world(x, z, 1.7, 81) * 0.10 * smoothstep(1.17, 2.8, across)
    return base + rock * (ridges + fissures) + bank_relief


def heightfield(layout) -> bytes:
    terrain = layout["terrain"]
    x, z = (
        np.linspace(origin, origin + terrain["extent"], terrain["samples"], dtype=np.float32)
        for origin in terrain["origin"]
    )
    lower, upper = terrain["heightRange"]
    heights = ground_height(layout, x[None, :], z[:, None])
    if np.min(heights) < lower or np.max(heights) > upper:
        raise ValueError("Terrain heights exceed the declared R16 interval")
    return np.rint((heights - lower) * (65535 / (upper - lower))).astype("<u2").tobytes()


def coords_for_patch(start, end, special_start, special_end):
    selected = []
    coordinate = start
    while coordinate < end:
        selected.append(coordinate)
        step = 0.50 if special_start <= coordinate < special_end else 2.0
        coordinate += step
    return np.array(selected + [end], dtype=np.float32)


def terrain_uv(x, z):
    # Keep continuous UVs between chunks and spend most texels on the walk and
    # canyon walls. The inverse of the same mapping is used in the texture bake.
    coordinates = np.array([0.0, 0.11, 0.89, 1.0])
    return np.stack((
        np.interp(x, [-128, -34, 40, 128], coordinates),
        np.interp(z, [-128, -48, 40, 128], coordinates),
    ), axis=-1)


def patch_geometry(layout, x_start, z_start, lod):
    xs = coords_for_patch(x_start, x_start + 32, -40, 42)
    zs = coords_for_patch(z_start, z_start + 32, -53, 46)
    if lod == 0:
        x, z = np.meshgrid(xs, zs)
        row, col = np.mgrid[: len(zs) - 1, : len(xs) - 1]
        top = row * len(xs) + col
        lower = top + len(xs)
        triangles = np.stack((top, lower, top + 1, top + 1, lower, lower + 1), axis=-1).reshape(-1)
        x, z = x.ravel(), z.ravel()
    else:
        x, z, triangles = stitched_patch(xs, zs, 2 ** lod)
    y = ground_height(layout, x, z)
    dx = (ground_height(layout, x + 0.25, z) - ground_height(layout, x - 0.25, z)) * 2
    dz = (ground_height(layout, x, z + 0.25) - ground_height(layout, x, z - 0.25)) * 2
    normal = normalize(np.stack((-dx, np.ones_like(x), -dz), axis=-1)).reshape(-1, 3)
    position = np.stack((x, y, z), axis=-1).reshape(-1, 3)
    uv = terrain_uv(x, z).reshape(-1, 2)
    return position, normal, uv, triangles


def stitched_patch(xs, zs, stride):
    # Every LOD retains the same border samples. Four strips triangulate
    # between the dense perimeter and the decimated inner grid.
    inner_x = xs[stride:-1:stride]
    inner_z = zs[stride:-1:stride]
    if len(inner_x) < 2 or len(inner_z) < 2:
        raise ValueError("The patch interior needs at least two samples per axis")
    points = [(float(x), float(z)) for z in inner_z for x in inner_x]
    triangles = []
    width = len(inner_x)

    def triangle(a, b, c):
        ax, az = points[a]
        bx, bz = points[b]
        cx, cz = points[c]
        orientation = (bz - az) * (cx - ax) - (bx - ax) * (cz - az)
        if orientation < 0:
            b, c = c, b
        triangles.extend((a, b, c))

    for row in range(len(inner_z) - 1):
        for col in range(width - 1):
            a = row * width + col
            triangle(a, a + width, a + 1)
            triangle(a + 1, a + width, a + width + 1)

    def strip(border, interior):
        first = len(points)
        points.extend((float(x), float(z)) for x, z in border)
        i = j = 0
        while i + 1 < len(border) or j + 1 < len(interior):
            split_outer = (
                i + 1 < len(border)
                and (j + 1 == len(interior) or (i + 1) / (len(border) - 1) <= (j + 1) / (len(interior) - 1))
            )
            if split_outer:
                triangle(first + i, first + i + 1, interior[j])
                i += 1
            else:
                triangle(first + i, interior[j + 1], interior[j])
                j += 1

    strip([(x, zs[0]) for x in xs], list(range(width)))
    strip([(x, zs[-1]) for x in xs], list(range((len(inner_z) - 1) * width, len(inner_z) * width)))
    strip([(xs[0], z) for z in zs], [row * width for row in range(len(inner_z))])
    strip([(xs[-1], z) for z in zs], [row * width + width - 1 for row in range(len(inner_z))])
    coordinates = np.array(points, dtype=np.float32)
    return coordinates[:, 0], coordinates[:, 1], np.array(triangles, dtype=np.uint32)


def field(size, frequency, rng):
    """Periodic, bicubic noise with independent lattice values."""
    lattice = rng.random((frequency, frequency), dtype=np.float32)
    tiled = np.pad(lattice, 2, mode="wrap")
    channel = Image.fromarray(tiled)
    return np.asarray(channel.resize(
        (size, size), Image.Resampling.BICUBIC,
        box=(2, 2, frequency + 2, frequency + 2),
    )).clip(0, 1)


def noise(size, rng):
    return (
        0.32 * field(size, 8, rng)
        + 0.26 * field(size, 24, rng)
        + 0.21 * field(size, 65, rng)
        + 0.13 * field(size, 175, rng)
        + 0.08 * rng.random((size, size), dtype=np.float32)
    )


def png(pixels):
    buffer = io.BytesIO()
    Image.fromarray(np.asarray(pixels, dtype=np.uint8)).save(buffer, format="PNG", compress_level=5)
    return buffer.getvalue()


def rgb8(pixels):
    return np.rint(np.clip(pixels, 0, 255)).astype(np.uint8)


def verify_pine_forest_archive(source):
    source.seek(0, 2)
    if source.tell() != PINE_FOREST_ARCHIVE_SIZE:
        raise ValueError("Pine Forest archive is incomplete or has an unexpected size")
    source.seek(0)
    sha1, sha256 = hashlib.sha1(), hashlib.sha256()
    while block := source.read(8 * 1024 * 1024):
        sha1.update(block)
        sha256.update(block)
    if sha1.hexdigest() != PINE_FOREST_ARCHIVE_SHA1 or sha256.hexdigest() != PINE_FOREST_ARCHIVE_SHA256:
        raise ValueError("Pine Forest archive does not match its pinned digests")
    source.seek(0)
    return {"sha1": sha1.hexdigest(), "sha256": sha256.hexdigest(), "byteCount": PINE_FOREST_ARCHIVE_SIZE}


class PineForestTextures:
    # Store only the named images actually used by this asset recipe.
    # Blender files and all other members stay in the archive.
    def __init__(self, archive, source_identity):
        self.archive = archive
        self.source_identity = dict(source_identity)
        self.members = {}
        self.source_objects = []

    def image(self, name, mode, size, crop=None):
        path = f"textures/{name}.png"
        entries = [entry for entry in self.archive.infolist() if entry.filename == path]
        if len(entries) != 1 or entries[0].file_size > 128 * 1024 * 1024:
            raise ValueError(f"Missing or invalid pinned Pine Forest material member: {path}")
        data = self.archive.read(entries[0])
        self.members[path] = {"path": path, "byteCount": len(data), "sha256": hashlib.sha256(data).hexdigest()}
        with Image.open(io.BytesIO(data), formats=["PNG"]) as source:
            if crop:
                source = source.crop(crop)
            if source.mode.startswith("I;16"):
                source = Image.fromarray((np.asarray(source, dtype=np.uint16) >> 8).astype(np.uint8))
            return source.convert(mode).resize(size, Image.Resampling.LANCZOS)

    def pbr(self, prefix, size, alpha=None, crop=None):
        color = self.image(f"{prefix}_diff", "RGB", size, crop)
        if alpha:
            color = color.convert("RGBA")
            color.putalpha(self.image(alpha, "L", size, crop))
        normal = self.image(f"{prefix}_nor_gl", "RGB", size, crop)
        roughness = np.asarray(self.image(f"{prefix}_rough", "L", size, crop))
        packed = np.stack((np.full_like(roughness, 255), roughness, np.zeros_like(roughness)), axis=-1)
        return png(color), png(normal), png(packed)

    def tiled_ground(self):
        return [
            WorldTextureTiles(self, "forest_ground_04", 3.4),
            WorldTextureTiles(self, "rocky_trail", 2.6),
        ]

    def sources(self):
        result = {
            "schema": "RVX.RainfallGorgeMaterialSources",
            "version": 1,
            "sourceUrl": PINE_FOREST_URL,
            "license": "CC0-1.0",
            "archive": self.source_identity,
            "files": [self.members[name] for name in sorted(self.members)],
        }
        if "treeGeometry" in self.source_identity or "bankGeometry" in self.source_identity:
            result["sourceModel"] = {
                "path": "polyhaven_pine_fir_forest.blend",
                "sha256": PINE_FOREST_BLEND_SHA256,
                "objects": self.source_objects,
            }
        return result


class WorldTextureTiles:
    def __init__(self, textures, prefix, scale):
        self.scale = scale
        images = [
            textures.image(prefix + "_diff", "RGB", (512, 512)),
            textures.image(prefix + "_rough", "L", (512, 512)),
            textures.image(prefix + "_nor_gl", "RGB", (512, 512)),
        ]
        self.mips = [
            tuple(np.asarray(image.resize((n, n), Image.Resampling.BOX)) for image in images)
            for n in (128, 16)
        ]

    def sample(self, x, z):
        x_tile = (x / self.scale) % 1.0
        z_tile = (z / self.scale) % 1.0
        fine = (np.abs(np.gradient(z[:, 0]))[:, None] < .10) & (np.abs(np.gradient(x[0])) < .10)
        samples = []
        for index, (color, roughness, normal) in enumerate(self.mips):
            size = color.shape[0]
            u = (x_tile * size).astype(np.intp) % size
            v = (z_tile * size).astype(np.intp) % size
            level = color[v, u], roughness[v, u], normal[v, u]
            if index == 0:
                samples = level
            else:
                samples = (
                    np.where(fine[..., None], samples[0], level[0]),
                    np.where(fine, samples[1], level[1]),
                    np.where(fine[..., None], samples[2], level[2]),
                )
        return samples


def hash_unit(x, z, seed):
    a = np.asarray(x).astype(np.uint32)
    b = np.asarray(z).astype(np.uint32)
    with np.errstate(over="ignore"):
        data = a * np.uint32(374761393) + b * np.uint32(668265263) + np.uint32(seed)
        data = (data ^ (data >> np.uint32(13))) * np.uint32(1274126177)
    return (data ^ (data >> np.uint32(16))).astype(np.float32) * np.float32(2.3283064365386963e-10)


def noise_world(x, z, frequency, seed):
    x = np.asarray(x) * frequency
    z = np.asarray(z) * frequency
    ix, iz = np.floor(x), np.floor(z)
    fx, fz = x - ix, z - iz
    fx, fz = fx * fx * (3 - 2 * fx), fz * fz * (3 - 2 * fz)
    top = hash_unit(ix, iz, seed) * (1 - fx) + hash_unit(ix + 1, iz, seed) * fx
    bottom = hash_unit(ix, iz + 1, seed) * (1 - fx) + hash_unit(ix + 1, iz + 1, seed) * fx
    return (top * (1 - fz) + bottom * fz) * 2 - 1


def irregular_gravel(x, z, scale, seed):
    # A jittered point in each cell gives separated, rounded stones. Sampling
    # neighbors avoids cuts wherever a stone crosses a cell boundary.
    s = x * scale
    t = z * scale * 0.87
    i, j = np.floor(s), np.floor(t)
    nearest = np.full(np.broadcast_shapes(i.shape, j.shape), 10.0, dtype=np.float32)
    shade = np.zeros_like(nearest)
    for row in (-1, 0, 1):
        for col in (-1, 0, 1):
            ox, oz = i + col, j + row
            px = ox + 0.13 + 0.74 * hash_unit(ox, oz, seed)
            pz = oz + 0.13 + 0.74 * hash_unit(ox, oz, seed + 107)
            distance = (s - px) ** 2 + (t - pz) ** 2
            better = distance < nearest
            shade = np.where(better, hash_unit(ox, oz, seed + 37), shade)
            nearest = np.where(better, distance, nearest)
    return 1 - smoothstep(0.19, 0.42, np.sqrt(nearest)), shade


def ground_surface(layout, x, z, reference_tiles=None):
    center, water, widths = river(layout, z)
    y = ground_height(layout, x, z)
    dz, dx = np.gradient(y, z[:, 0], x[0])
    distance = np.abs(x - center) / widths
    broad = noise_world(x, z, .38, 2603)
    patch = noise_world(x + broad * .55, z - broad * .25, 1.30, 1901)
    grain = noise_world(x, z, 12.6, 655)
    micro = noise_world(x, z, 24.8, 627)
    wet = 1 - smoothstep(.14, .84, y - water + .17 * patch)
    beach = (1 - smoothstep(1.32, 1.83, distance + broad * .13)) * (1 - smoothstep(.45, 1.39, np.hypot(dx, dz)))
    rock = smoothstep(.43, 1.34, np.hypot(dx, dz) + .16 * broad)
    moss = smoothstep(-.43, .40, broad * .8 + patch * .4) * (1 - .65 * rock)
    mineral = noise_world(x + 1.6 * broad, z + y * 1.7, 2.6, 745)
    chips, chip_color = irregular_gravel(x, z, 5.7, 197)
    grit = 0.5 * grain + 0.18 * micro
    forest = np.array([65, 53, 41], dtype=np.float32) + (patch * 18 + grit * 21)[..., None]
    forest = forest * (1 - moss[..., None]) + (
        np.array([57, 71, 33], dtype=np.float32) + (broad * 27 + patch * 15 + grit * 19)[..., None]
    ) * moss[..., None]
    stone = np.array([80, 84, 81], dtype=np.float32) + (mineral * 22 + patch * 18 + grit * 25)[..., None]
    cleavage = smoothstep(.42, .81, np.abs(
        noise_world(x + 2.4 * broad, 0.82 * z + y * 2.9, 1.84, 433)
    ))
    stone *= (1 - .22 * cleavage[..., None])
    gravel = np.array([83, 84, 77], dtype=np.float32) + (
        broad * 11 + grit * 20 + chips * (13 + 50 * chip_color)
    )[..., None]
    color = forest * (1 - rock[..., None]) + stone * rock[..., None]
    color = (color * (1 - beach[..., None]) + gravel * beach[..., None]) * (1 - .26 * wet[..., None])
    roughness = 0.89 - .37 * wet - .12 * rock + .07 * patch
    relief = (.007 * grain + .004 * micro + .010 * mineral * rock - .009 * cleavage * rock
              + .038 * chips * beach + .012 * patch * (1 - beach))
    detail_normal = None
    if reference_tiles:
        forest_color, forest_rough, forest_normal = reference_tiles[0].sample(x, z)
        trail_color, trail_rough, trail_normal = reference_tiles[1].sample(x, z)
        scan_color = forest_color * (1 - beach[..., None]) + trail_color * beach[..., None]
        scan_rough = (forest_rough * (1 - beach) + trail_rough * beach) / 255.0
        # The reference forest floor contains dry brown needles. Let the
        # shaded moss layer break through the scan on wetter slopes.
        scan_weight = (.80 - .67 * rock) * (1 - .61 * moss * (1 - beach))
        color = color * (1 - scan_weight[..., None]) + (
            scan_color * (1 - .24 * wet[..., None]) * (1 + .10 * broad[..., None])
        ) * scan_weight[..., None]
        roughness = roughness * (1 - scan_weight) + scan_weight * np.clip(scan_rough - .27 * wet, .26, .96)
        detail_normal = normalize(
            (forest_normal / 127.5 - 1.0) * (1 - beach[..., None]) +
            (trail_normal / 127.5 - 1.0) * beach[..., None]
        )[..., :2] * scan_weight[..., None]
    return color, roughness, relief, detail_normal


def ground_textures(layout, reference_tiles=None):
    size = 4096
    positions = (np.arange(size, dtype=np.float32) + 0.5) / size
    x = np.interp(positions, [0, .11, .89, 1], [-128, -34, 40, 128]).astype(np.float32)
    z = np.interp(positions, [0, .11, .89, 1], [-128, -48, 40, 128]).astype(np.float32)
    maps = [np.empty((size, size, 3), dtype=np.uint8) for _ in range(3)]
    for first in range(0, size, 96):
        last = min(size, first + 96)
        edge_start, edge_end = max(0, first - 2), min(size, last + 2)
        color, roughness, relief, detail = ground_surface(
            layout, x[None, :], z[edge_start:edge_end, None], reference_tiles)
        dz, dx = np.gradient(relief, z[edge_start:edge_end], x)
        if detail is not None:
            dx -= .59 * detail[..., 0]
            dz -= .59 * detail[..., 1]
        normal = normalize(np.stack((-dx, -dz, np.ones_like(dx)), axis=-1))
        select = slice(first - edge_start, last - edge_start)
        maps[0][first:last] = rgb8(color[select])
        maps[1][first:last] = rgb8((normal[select] * .5 + .5) * 255)
        maps[2][first:last] = rgb8(np.stack((np.ones_like(roughness[select]), roughness[select],
                                            np.zeros_like(roughness[select])), axis=-1) * 255)
    return tuple(png(image) for image in maps)


def stone_texture(size, seed, mossy):
    rng = np.random.default_rng(seed)
    n = noise(size, rng)
    n2 = noise(size, rng)
    z, x = np.mgrid[0:size, 0:size] / size
    bands = (0.5 + 0.5 * np.sin(34 * z + 9 * x + 16 * n2)) ** 5
    quartz = smoothstep(0.64, 0.82, n) * (0.3 + 0.7 * bands)
    albedo = np.array([88, 92, 87]) + (87 * (n - 0.5) + 47 * quartz)[..., None]
    coverage = smoothstep(0.46, 0.68, n2 + 0.12 * np.sin(z * 5)) * (0.90 if mossy else 0.19)
    moss = np.array([71, 97, 33]) + (61 * (n - 0.42))[..., None]
    albedo = albedo * (1 - coverage[..., None]) + moss * coverage[..., None]
    h = 0.85 * n + 0.20 * bands
    dy, dx = np.gradient(h)
    normals = normalize(np.stack((-dx * 4, -dy * 4, np.ones_like(dx)), axis=-1))
    roughness = 0.55 + 0.24 * coverage + (n2 - 0.5) * 0.23
    packed = np.stack((np.ones_like(roughness), roughness, np.zeros_like(roughness)), axis=-1)
    return png(rgb8(albedo)), png(rgb8((normals * 0.5 + 0.5) * 255)), png(rgb8(packed * 255))


def bark_texture():
    size = 256
    rng = np.random.default_rng(883)
    z, x = np.mgrid[0:size, 0:size] / size
    n = noise(size, rng)
    grooves = (0.5 + 0.5 * np.cos(x * 2 * np.pi * 17 + n * 17 + 0.65 * np.sin(z * 23))) ** 3
    return png(rgb8(np.array([91, 61, 42]) + (52 * (n - 0.48) - grooves * 35)[..., None]))


def needle_texture(seed, blue_green=False):
    size = 512
    base = (43, 83, 59) if blue_green else (52, 85, 39)
    image = Image.new("RGBA", (size, size), (*base, 0))
    brush = ImageDraw.Draw(image)
    rng = np.random.default_rng(seed)
    brush.line((250, 508, 278, 29), fill=(83, 72, 46, 255), width=7)
    for index in range(22):
        y = 482 - index * 19.1
        extent = (108 + 96 * math.sin((index + 1) / 24 * math.pi)) * (1 - index / 27)
        for side in (-1, 1):
            x = 250 + (1 - y / 500) * 28
            tip = (x + side * extent * rng.uniform(.63, 1.22), y - rng.uniform(43, 76))
            brush.line((x, y, *tip), fill=(73, 68, 42, 255), width=4)
            for tooth in range(15):
                fraction = (tooth + 1) / 16
                px = x + (tip[0] - x) * fraction
                py = y + (tip[1] - y) * fraction
                for sign in (-1, 1):
                    reach = rng.uniform(15, 41) * (1 - 0.47 * fraction)
                    hue = int(rng.integers(-18, 23))
                    color = (base[0] + hue, base[1] + hue, base[2] + hue // 2, 255)
                    brush.line((px, py, px + side * reach * .76, py + sign * reach - 9),
                               fill=color, width=int(rng.integers(3, 6)))
    buffer = io.BytesIO()
    image.save(buffer, format="PNG", compress_level=5)
    return buffer.getvalue()


class Gltf:
    def __init__(self):
        self.binary = bytearray()
        self.doc = {
            "asset": {"version": "2.0", "generator": "Original Rainfall Gorge generator", "copyright": AUTHOR},
            "scene": 0,
            "scenes": [{"name": "Rainfall Gorge", "nodes": []}],
            "nodes": [],
            "meshes": [],
            "materials": [],
            "accessors": [],
            "bufferViews": [],
            "images": [],
            "textures": [],
            "samplers": [
                {"magFilter": 9729, "minFilter": 9987, "wrapS": 10497, "wrapT": 10497},
                {"magFilter": 9729, "minFilter": 9987, "wrapS": 33071, "wrapT": 33071},
            ],
        }

    def add(self, family, item):
        result = len(self.doc[family])
        self.doc[family].append(item)
        return result

    def view(self, data, target=None):
        self.binary.extend(bytes((-len(self.binary)) % 4))
        result = {"buffer": 0, "byteOffset": len(self.binary), "byteLength": len(data)}
        if target:
            result["target"] = target
        self.binary.extend(data)
        return self.add("bufferViews", result)

    def accessor(self, values, kind, indexed=False, bounds=False):
        arr = np.array(values, dtype="<u4" if indexed else "<f4")
        entry = {
            "bufferView": self.view(arr.tobytes(), 34963 if indexed else 34962),
            "componentType": 5125 if indexed else 5126,
            "count": arr.shape[0],
            "type": kind,
        }
        if bounds:
            entry.update(min=arr.min(axis=0).tolist(), max=arr.max(axis=0).tolist())
        return self.add("accessors", entry)

    def primitive(self, geometry, material):
        pos, normal, uv, indices, *wind = geometry
        attributes = {
            "POSITION": self.accessor(pos, "VEC3", bounds=True),
            "NORMAL": self.accessor(normal, "VEC3"),
            "TEXCOORD_0": self.accessor(uv, "VEC2"),
        }
        if wind:
            attributes["TEXCOORD_1"] = self.accessor(wind[0], "VEC2")
        return {
            "mode": 4,
            "material": material,
            "indices": self.accessor(indices, "SCALAR", indexed=True),
            "attributes": attributes,
        }

    def texture(self, label, data, clamp=False):
        index = self.add("images", {"name": label, "mimeType": "image/png", "bufferView": self.view(data)})
        return {"index": self.add("textures", {"source": index, "sampler": int(clamp)})}

    def material(self, name, color, roughness, maps=(), masked=False, sided=False,
                 repeat_mask=False, preserve_coverage=False, occlusion=False):
        pbr = {"baseColorFactor": [*color, 1], "metallicFactor": 0.0, "roughnessFactor": roughness}
        entry = {"name": name, "pbrMetallicRoughness": pbr}
        if maps:
            pbr["baseColorTexture"] = self.texture(name + " albedo", maps[0], masked and not repeat_mask)
        if len(maps) == 3:
            pbr["metallicRoughnessTexture"] = self.texture(name + " roughness", maps[2])
            entry["normalTexture"] = self.texture(name + " normal", maps[1])
            if occlusion:
                entry["occlusionTexture"] = dict(pbr["metallicRoughnessTexture"], strength=.78)
        if masked:
            entry.update(alphaMode="MASK", alphaCutoff=0.25)
            if preserve_coverage:
                entry["extras"] = {"rvxPreserveAlphaCoverage": True}
        if masked or sided:
            entry["doubleSided"] = True
        return self.add("materials", entry)

    def mesh(self, name, *parts):
        primitives = [self.primitive(geometry, material) for geometry, material in parts]
        return self.add("meshes", {"name": name, "primitives": primitives})

    def node(self, name, mesh, position=None, scale=None, angle=0.0):
        entry = {"name": name, "mesh": mesh}
        if position is not None:
            entry.update(translation=[float(value) for value in position])
        if scale is not None:
            entry.update(scale=[float(value) for value in scale])
        if angle:
            entry["rotation"] = [0, math.sin(angle / 2), 0, math.cos(angle / 2)]
        self.doc["scenes"][0]["nodes"].append(self.add("nodes", entry))

    def serialize(self):
        self.doc["buffers"] = [{"uri": "scene.bin", "byteLength": len(self.binary)}]
        return json_bytes(self.doc), bytes(self.binary)


class Surface:
    def __init__(self):
        self.pos, self.normal, self.uv, self.indices = [], [], [], []

    def triangle(self, a, b, c, uv, normal=None):
        normal = normalize(np.cross(np.subtract(b, a), np.subtract(c, a))) if normal is None else normal
        first = len(self.pos)
        self.pos.extend((a, b, c))
        self.normal.extend([normal] * 3)
        self.uv.extend(uv)
        self.indices.extend((first, first + 1, first + 2))

    def quad(self, a, b, c, d, uv):
        self.triangle(a, b, c, uv[:3])
        self.triangle(a, c, d, (uv[0], uv[2], uv[3]))

    def geometry(self):
        return self.pos, self.normal, self.uv, self.indices


def pine_bough(crown, weights, start, direction, length, droop, spread, rng):
    across = np.array((-direction[2], 0, direction[0]))
    upward = np.array((0.0, 1.0, 0.0))

    def spine(t):
        return start + direction * (length * t) + upward * length * (-droop * t + .15 * t * t)

    # A narrow terminal spray and several swept secondary sprays follow the
    # curved bough. Their planes interleave vertically as well as azimuthally.
    for step, sign in [(0.12, -1), (.23, 1), (.36, -1), (.48, 1), (.57, -1), (.68, 1), (.55, 0)]:
        anchor = spine(step)
        if sign == 0:
            tip = spine(1.09)
        else:
            reach = length * (.23 + spread * rng.uniform(.60, 1.12)) * (1 - .6 * step)
            tip = spine(min(1.0, step + .30)) + across * (sign * reach) + upward * length * rng.uniform(-.09, .06)
        plane = normalize(np.cross(upward, tip - anchor))
        pitch = rng.uniform(-.67, .67)
        lateral = (plane * math.cos(pitch) + upward * math.sin(pitch)) * length * rng.uniform(.085, .155)
        middle = (anchor + tip) * .5 + upward * length * rng.uniform(-.055, .035)
        crown.quad(anchor - lateral * .12, anchor + lateral * .12, middle + lateral, middle - lateral,
                   ((.38, 1), (.62, 1), (1, .48), (0, .48)))
        weights.extend([step, step, (step + .33), step, (step + .33), (step + .33)])
        crown.quad(middle - lateral, middle + lateral, tip + lateral * .06, tip - lateral * .06,
                   ((0, .48), (1, .48), (.53, 0), (.47, 0)))
        weights.extend([(step + .33), (step + .33), 1, (step + .33), 1, 1])


def tree_geometry(seed):
    rng = np.random.default_rng(seed)
    trunk, needles = Surface(), Surface()
    wind = []
    ring = 10
    height = float(rng.uniform(11.3, 15.4))
    bend = np.array((rng.uniform(-.36, .36), 0.0, rng.uniform(-.42, .42)))
    def center(y):
        t = max(0, y / height)
        return np.array((0, y, 0)) + bend * t ** 1.6 + .10 * math.sin(t * 6.2) * np.array((1, 0, -1))

    rings = [-.58, 0.0, .39, height * .12, height * .24, height * .42, height * .60, height * .81, height]
    for y0, y1 in zip(rings[:-1], rings[1:]):
        for side in range(ring):
            a0, a1 = 2 * math.pi * side / ring, 2 * math.pi * (side + 1) / ring
            def at(y, a):
                t = max(0, y / height)
                radius = .22 * (1 - .985 * t) + .18 * max(0.0, .38 - y)
                radius *= 1 + .10 * math.sin(a * 5 + t * 3)
                return center(y) + radius * np.array((math.cos(a), 0, math.sin(a)))
            lo = side / ring
            hi = (side + 1) / ring
            trunk.quad(at(y0, a0), at(y1, a0), at(y1, a1), at(y0, a1),
                       ((lo, y0 * 0.6), (lo, y1 * 0.6), (hi, y1 * 0.6), (hi, y0 * 0.6)))
    start = rng.uniform(.22, .36)
    root_angle = rng.uniform(0, math.tau)
    branch_count = 46
    for branch in range(branch_count):
        t = branch / (branch_count - 1)
        fraction = start + (.99 - start) * t
        angle = root_angle + branch * 2.3999632297 + rng.uniform(-.3, .3)
        along = np.array((math.cos(angle), 0.0, math.sin(angle)))
        base = center(height * fraction + rng.uniform(-.24, .24) * (1 - .6 * t))
        reach = (.35 + 2.72 * (1 - t) ** .89) * rng.uniform(.70, 1.24)
        pine_bough(needles, wind, base, along, reach, rng.uniform(.16, .33), .48, rng)
    # The Gorge vertex path reads wind weight from UV1. Mark the crowns only,
    # with smooth attachment from the branch base through every spray.
    branch_wind = [(-32768.0, min(1.0, weight)) for weight in wind]
    return trunk.geometry(), (*needles.geometry(), branch_wind)


def sanitize_pine_mesh(positions, normals, uv, indices):
    points = positions[indices]
    faces = np.cross(points[:, 1] - points[:, 0], points[:, 2] - points[:, 0])
    present = np.linalg.norm(faces, axis=1) > 1e-9
    if not np.any(present):
        raise ValueError("Pine Forest source primitive has no non-degenerate triangles")
    faces = faces[present]
    used, remapped = np.unique(indices[present].ravel(), return_inverse=True)
    indices = remapped.reshape(-1, 3)
    normals = normals[used].copy()
    invalid = np.linalg.norm(normals, axis=1) < .01
    if invalid.any():
        rebuilt = np.zeros_like(normals)
        for corner in range(3):
            np.add.at(rebuilt, indices[:, corner], faces)
        stacked = normalize(rebuilt[invalid])
        stacked[np.linalg.norm(stacked, axis=1) < .01] = (0, 1, 0)
        normals[invalid] = stacked
    return positions[used], normalize(normals), uv[used], indices.ravel()


def validate_near_canopy_layout(layout, trees):
    if layout not in ("layered", "crossed"):
        raise ValueError("Unknown near canopy layout")
    if layout == "crossed" and not trees:
        raise ValueError("Crossed canopy requires --pine-forest-trees")


def crossed_canopy(channels, base_rgba):
    """Keep both depth bands of the 0 and 90 degree twig projections."""
    position, normal, uv, indices, wind = channels
    height, width = base_rgba.shape[:2]
    # TwigAtlas writes one row per twig source, in angle-major order. Each
    # instance expands into eight independent two-triangle sheets. Recover
    # tile identity from UVs, never from the post-extraction vertex order.
    if (width != 1024 or height % 128 or not height or not indices.size or
            indices.size % 48 or indices.size // 6 * 4 != len(position)):
        raise ValueError("Crossed canopy requires complete eight-sheet twig clusters")
    faces = indices.reshape(-1, 3)
    pixels = uv.astype(np.float64) * (width, height)
    tile = np.floor(pixels / 128).astype(np.int32)
    local = pixels - tile * 128
    if (np.any(tile < 0) or np.any(tile >= (8, height // 128)) or
            np.any(np.minimum(abs(local - 4), abs(local - 124)) > .001)):
        raise ValueError("Crossed canopy requires the original four-pixel atlas gutter")
    blocks = tile[faces].reshape(-1, 8, 6, 2)
    columns, rows = blocks[..., 0], blocks[..., 1]
    if (np.any(columns != np.arange(8)[None, :, None]) or
            np.any(rows != rows[:, :1, :1])):
        raise ValueError("Crossed canopy requires paired triangles in one complete atlas row")
    alpha = base_rgba[..., 3].reshape(height // 128, 128, 8, 128)
    occupied = (alpha[:, 4:124, :, 4:124] >= 64).any(axis=(1, 3))
    if not np.all(occupied[rows[:, 0, 0]]):
        raise ValueError("Crossed canopy has an empty twig projection")

    # Exactly four vertex indices and the shared diagonal must describe
    # each quad. A duplicate triangle or a triangle spanning tiles is invalid.
    corner = (local[:, 0] > 64).astype(int) + 2 * (local[:, 1] > 64)
    corners = np.sort(corner[faces].reshape(-1, 6), axis=1)
    if not np.all(np.all(corners == [0, 0, 1, 2, 3, 3], axis=1) |
                  np.all(corners == [0, 1, 1, 2, 2, 3], axis=1)):
        raise ValueError("Crossed canopy contains an incomplete UV quad")
    ordered = np.sort(faces.reshape(-1, 6), axis=1)
    if (np.any(np.count_nonzero(np.diff(ordered, axis=1), axis=1) != 3) or
            len(np.unique(indices)) != len(position)):
        raise ValueError("Crossed canopy requires independent indexed quads")
    triangles = position[faces].astype(np.float64)
    planes = normalize(np.cross(triangles[:, 1] - triangles[:, 0],
                                triangles[:, 2] - triangles[:, 0])).reshape(-1, 4, 4, 3)
    axes = planes[:, :, 0]
    if (np.any((planes * axes[:, :, None]).sum(axis=-1) < .9999) or
            np.any(abs((axes[:, :2] * axes[:, 2:]).sum(axis=-1)) > .001) or
            np.any(abs(abs((axes[:, 1:] * axes[:, :-1]).sum(axis=-1)) - np.sqrt(.5)) > .001)):
        raise ValueError("Crossed canopy needs parallel pairs and orthogonal twig projections")
    bands = triangles.reshape(-1, 4, 2, 6, 3)
    separation = ((bands[:, :, 1, 0] - bands[:, :, 0, 0]) * axes).sum(axis=-1)
    if np.any(abs(separation) <= 1e-7):
        raise ValueError("Crossed canopy requires distinct depth bands")

    selected = faces[np.isin(tile[faces[:, 0], 0], (0, 1, 4, 5))]
    used, remapped = np.unique(selected.ravel(), return_inverse=True)
    if position[used, 1].max() != position[:, 1].max():
        raise ValueError("Crossed canopy would change the authored tree height")
    return position[used], normal[used], uv[used], remapped.astype(indices.dtype), wind[used]


def load_pine_tree_parts(path, textures, gltf, materials, near_canopy_layout="layered"):
    validate_near_canopy_layout(near_canopy_layout, path)
    max_vertices = 196608
    max_triangles = 196608
    geometry_identity = hashlib.sha256()
    with path.open("rb") as source:
        if path.stat().st_size > 128 * 1024 * 1024:
            raise ValueError("Pine Forest triangle export is larger than the geometry budget")
        while block := source.read(1024 * 1024):
            geometry_identity.update(block)
        source.seek(0)
        textures.source_identity.setdefault(
            "treeGeometry", {"sha256": geometry_identity.hexdigest(), "byteCount": path.stat().st_size}
        )
        with np.load(source, allow_pickle=False) as exported:
            trees = []
            contents = set(exported.files)
            if ("source_blend_sha256" not in contents or
                    str(exported["source_blend_sha256"].item()) != PINE_FOREST_BLEND_SHA256):
                raise ValueError("Pine Forest triangle export must identify the verified source Blender scene")
            for index in range(3):
                parts = []
                crown_base = None
                if f"tree{index}_trunk_positions" not in contents:
                    if near_canopy_layout == "crossed":
                        raise ValueError("Crossed canopy requires all three Pine Forest variants")
                    break
                object_key = f"tree{index}_source_object"
                if object_key in contents:
                    textures.source_objects.append(str(exported[object_key].item()))
                for portion, allowlist in (("trunk", PINE_FOREST_TRUNKS), ("crown", PINE_FOREST_CROWNS)):
                    prefix = f"tree{index}_{portion}_"
                    keys = [prefix + name for name in ("positions", "normals", "uv", "indices", "material")]
                    if any(key not in contents for key in keys):
                        raise ValueError(f"Incomplete Pine Forest tree part: {prefix}")
                    positions, normals, uv, indices, material = [exported[key] for key in keys]
                    material = str(material.item())
                    if material not in allowlist:
                        raise ValueError(f"Unknown Pine Forest material for {prefix}: {material}")
                    shape = positions.shape
                    if (positions.ndim != 2 or shape[1] != 3 or not 3 <= shape[0] <= max_vertices or
                            normals.shape != shape or uv.shape != (shape[0], 2) or
                            indices.ndim != 2 or indices.shape[1] != 3 or
                            not 1 <= indices.shape[0] <= max_triangles or
                            indices.dtype.kind not in "ui" or indices.min() < 0 or indices.max() >= shape[0] or
                            any(not np.all(np.isfinite(stream)) for stream in (positions, normals, uv)) or
                            np.max(np.abs(positions)) > 100):
                        raise ValueError(f"Invalid Pine Forest triangle streams for {prefix}")
                    atlas_keys = [prefix + suffix for suffix in ("base_rgba", "normal_rgb", "orm_rgb")]
                    if portion == "crown" and near_canopy_layout == "crossed" and not all(
                            k in contents for k in atlas_keys):
                        raise ValueError("Crossed canopy requires the complete Pine Forest cluster atlas")
                    if portion == "crown" and any(k in contents for k in atlas_keys):
                        if not all(k in contents for k in atlas_keys):
                            raise ValueError(f"Incomplete crown atlas {index}")
                        maps = [exported[k] for k in atlas_keys]
                        if any(arr.dtype != np.uint8 or arr.ndim != 3 or arr.shape[2] != channels or
                               arr.shape[:2] != maps[0].shape[:2] or not all(16 <= d <= 4096 for d in arr.shape[:2])
                               for arr, channels in zip(maps, [4, 3, 3])):
                            raise ValueError(f"Invalid crown atlas {index}")
                        if np.min(uv) < 0 or np.max(uv) > 1 or np.max(maps[0][..., 3]) <= 64:
                            raise ValueError(f"Invalid crown cluster UV or opacity {index}")
                        crown_base = maps[0]
                        material = f"{material}_cluster_{index}"
                        materials[material] = gltf.material(
                            f"Pine Forest {material}", (1, 1, 1), 1,
                            tuple(png(arr) for arr in maps), masked=True, preserve_coverage=True)
                    elif material not in materials:
                        crown = portion == "crown"
                        materials[material] = gltf.material(
                            f"Pine Forest {material}", (1, 1, 1), 1,
                            textures.pbr(material, (1024, 1024), alpha=f"{material}_alpha" if crown else None),
                            masked=crown, repeat_mask=crown,
                        )
                    streams = sanitize_pine_mesh(positions, normals, uv, indices)
                    if portion == "crown" and near_canopy_layout == "crossed" and (
                            streams[3].size != indices.size or len(streams[0]) != len(positions)):
                        raise ValueError("Crossed canopy cannot discard degenerate faces or unused vertices")
                    parts.append((*streams, materials[material]))
                trunk, crown = parts
                base = float(np.min(trunk[0][:, 1]))
                upper = float(np.max(crown[0][:, 1]))
                if not 3.0 <= upper - base <= 80.0:
                    raise ValueError("Pine Forest trunk and crown are not vertically aligned")
                anchor = np.mean(trunk[0][trunk[0][:, 1] < base + .45, :], axis=0)
                anchor[1] = base
                scale = (12.9 + index * .67) / (upper - base)
                cooked = []
                for portion, (p, n, uv, i, material_id) in zip(("trunk", "crown"), parts):
                    position = (p - anchor) * scale
                    channels = (position, n, uv, i)
                    if portion == "crown":
                        distance = np.linalg.norm(position[:, [0, 2]], axis=1)
                        weight = smoothstep(.25, 2.5, distance) * smoothstep(.1, 3, position[:, 1])
                        channels = (*channels, np.stack((np.full_like(weight, -32768), weight), axis=-1))
                        if near_canopy_layout == "crossed":
                            # Derive only after anchoring, scaling and computing
                            # wind for the complete source tree, just like layered.
                            channels = crossed_canopy(channels, crown_base)
                    cooked.append((channels, material_id))
                trees.append(gltf.mesh(f"Pine Forest imported conifer {index + 1}", *cooked))
            if not trees:
                raise ValueError("Expected at least one admitted Pine Forest tree")
            return trees


def stone_geometry(seed):
    rng = np.random.default_rng(seed)
    size = 14
    rings = 8
    pos, uv = [], []
    shift = rng.uniform(-0.6, 0.6, 3)
    for j in range(rings + 1):
        phi = (j / rings) * np.pi
        for i in range(size + 1):
            angle = (i % size) * math.tau / size
            direction = np.array((np.sin(phi) * np.cos(angle), np.cos(phi), np.sin(phi) * np.sin(angle)))
            x, y, z = direction
            displace = (
                0.94 + 0.12 * math.cos(4.0 * x + 3.0 * z + shift[0]) * math.sin(4.9 * y + shift[1])
                + 0.053 * math.cos(6 * z + 4.4 * y - 3.0 * x + shift[2])
            )
            verts = np.array((x, math.copysign(abs(y) ** 0.63, y) * 0.68, z)) * displace
            pos.append(verts)
            uv.append((i / size, j / rings))
    pos = np.array(pos)
    normal = np.zeros_like(pos)
    indices = []
    for j in range(rings):
        for i in range(size):
            a = j * (size + 1) + i
            b = a + size + 1
            triangles = [(a, a + 1, b), (a + 1, b + 1, b)]
            for k, tri in enumerate(triangles):
                if j == 0 and k == 0 or j == rings - 1 and k == 1:
                    continue
                points = pos[list(tri)]
                face = np.cross(points[1] - points[0], points[2] - points[0])
                if face @ np.mean(points, axis=0) < 0:
                    tri = (tri[0], tri[2], tri[1])
                    face = -face
                indices.extend(tri)
                normal[list(tri)] += face
    for row in range(rings + 1):
        first = row * (size + 1)
        last = first + size
        normal[[first, last]] = normal[first] + normal[last]
    return pos, normalize(normal), uv, indices


def fern_geometry(seed):
    rng = np.random.default_rng(seed)
    leaves = Surface()
    for leaf in range(7):
        angle = math.tau * leaf / 7
        axis = np.array((math.cos(angle), 0, math.sin(angle)))
        side = np.array((-math.sin(angle), 0, math.cos(angle)))
        reach = rng.uniform(0.56, 0.94)
        def spine(t):
            return axis * (reach * t) + np.array((0, 0.47 * math.sin(t * 2.47), 0))
        for segment in range(1, 10):
            t = segment * 0.091
            a = spine(t - 0.04)
            b = spine(t + 0.06)
            for sign in (-1, 1):
                tip = (a + b) * 0.5 + side * (sign * (0.16 * np.sin(t * 3.4))) + axis * 0.075
                tri = (a, b, tip) if sign < 0 else (a, tip, b)
                leaves.triangle(*tri, ((0, 0), (0.5, 1), (1, 0)))
    return leaves.geometry()


def scanned_fern_geometry(seed):
    rng = np.random.default_rng(seed)
    leaves = Surface()
    for blade in range(8):
        angle = math.tau * blade / 8 + rng.uniform(-.15, .15)
        axis = np.array((math.cos(angle), 0, math.sin(angle)))
        side = np.array((-math.sin(angle), 0, math.cos(angle)))
        length = rng.uniform(.53, .93)
        width = length * .113
        root = axis * .06
        middle = axis * (length * .42) + np.array((0, length * .67, 0))
        tip = axis * length + np.array((0, length * .39, 0))
        leaves.quad(root - side * width, root + side * width, middle + side * width,
                    middle - side * width, ((0, 1), (1, 1), (1, .38), (0, .38)))
        leaves.quad(middle - side * width, middle + side * width, tip + side * width,
                    tip - side * width, ((0, .38), (1, .38), (1, 0), (0, 0)))
    return leaves.geometry()


class TerrainSurface:
    def __init__(self):
        self.patches = {}

    def add(self, x, z, geometry):
        vertices, _, _, indices = geometry
        a, b, c = vertices[indices.reshape(-1, 3)].transpose(1, 0, 2)
        self.patches.setdefault((x, z), []).append((a, b - a, c - a))

    def root_height(self, x, z):
        patch = (32 * math.floor(x / 32), 32 * math.floor(z / 32))
        heights = []
        for a, b, c in self.patches[patch]:
            dx, dz = x - a[:, 0], z - a[:, 2]
            denominator = b[:, 0] * c[:, 2] - b[:, 2] * c[:, 0]
            u = (dx * c[:, 2] - dz * c[:, 0]) / denominator
            v = (b[:, 0] * dz - b[:, 2] * dx) / denominator
            contains = (u >= -1e-5) & (v >= -1e-5) & (u + v <= 1 + 1e-5)
            if not np.any(contains):
                raise ValueError(f"Plant and rock anchor is outside the terrain: {x}, {z}")
            heights.append(float(np.min((a[:, 1] + u * b[:, 1] + v * c[:, 1])[contains])))
        # Roots remain buried after the owning chunk switches to any LOD.
        return min(heights)


def copied_geometry(surface, geometry, position, scales, yaw):
    pos, normals, uv, indices = geometry
    c, s = math.cos(yaw), math.sin(yaw)
    rotation = np.array(((c, 0, s), (0, 1, 0), (-s, 0, c)), dtype=np.float32)
    first = len(surface.pos)
    surface.pos.extend((np.asarray(pos) * scales) @ rotation.T + position)
    surface.normal.extend(normalize((np.asarray(normals) / scales) @ rotation.T))
    surface.uv.extend(uv)
    surface.indices.extend(np.asarray(indices) + first)


def grass_geometry(seed):
    rng = np.random.default_rng(seed)
    surface = Surface()
    for index in range(33):
        angle = index * 2.3999632297 + rng.uniform(-.47, .47)
        spread = rng.uniform(.065, .38)
        direction = np.array((math.cos(angle), 0, math.sin(angle)))
        cross = np.array((-math.sin(angle), 0, math.cos(angle)))
        root = direction * spread + np.array((0, -.09, 0))
        reach = rng.uniform(.17, .61)
        radius = rng.uniform(.012, .036)
        lean = direction * reach * rng.uniform(.31, .95)
        joint = root + lean * .41 + np.array((0, reach * .68, 0))
        tip = root + lean + np.array((0, reach, 0))
        surface.quad(root - cross * radius, root + cross * radius, joint + cross * radius * .61,
                     joint - cross * radius * .61, ((0, 0), (1, 0), (1, .64), (0, .64)))
        surface.triangle(joint - cross * radius * .61, joint + cross * radius * .61, tip,
                         ((0, .64), (1, .64), (.5, 1)))
    return surface.geometry()


def ridge_geometry(x_origin, z_origin, scale, seed):
    xs = np.linspace(-1, 1, 101, dtype=np.float32)
    zs = np.linspace(-1, 1, 33, dtype=np.float32)
    x, z = np.meshgrid(xs, zs)
    spine = .24 + .17 * noise_world(x, 0, 2.3, seed) + .074 * noise_world(x, 0, 6.3, seed + 36)
    envelope = np.exp(-4.5 * (z - spine) ** 2) * np.clip(1.0 - np.abs(x * .97) ** 2, 0, 1)
    crest = 0.60 + .29 * noise_world(x, z, 2.3, seed + 1) + .13 * noise_world(x, z, 7.7, seed + 2)
    serration = .055 * noise_world(x, z, 23, seed + 3) + .025 * noise_world(x, z, 51, seed + 4)
    height = envelope * (crest + serration) * scale[1] + scale[3]
    x_world = x_origin + x * scale[0]
    z_world = z_origin + z * scale[2]
    dy_z, dy_x = np.gradient(height, zs * scale[2], xs * scale[0])
    normal = normalize(np.stack((-dy_x, np.ones_like(height), -dy_z), -1)).reshape(-1, 3)
    row, col = np.mgrid[: len(zs) - 1, : len(xs) - 1]
    first = row * len(xs) + col
    lower = first + len(xs)
    indices = np.stack((first, lower, first + 1, first + 1, lower, lower + 1), -1).reshape(-1)
    return np.stack((x_world, height, z_world), -1).reshape(-1, 3), normal, np.stack((x, z), -1).reshape(-1, 2), indices


def walk_samples(layout):
    """Sample the runtime Hermite spline, including its nonuniform world-Z spacing."""
    path = np.array(layout["walkthrough"]["waypoints"], dtype=np.float64)
    earlier = np.maximum(0, np.arange(len(path)) - 1)
    later = np.minimum(len(path) - 1, np.arange(len(path)) + 1)
    slope = (path[later] - path[earlier]) / (path[later, 2] - path[earlier, 2])[:, None]
    samples = []
    for index, (first, last) in enumerate(zip(path[:-1], path[1:])):
        span = last[2] - first[2]
        t = np.linspace(0, 1, math.ceil(-span * 4), endpoint=False)[:, None]
        samples.append((1 - 3*t*t + 2*t**3) * first + (t - 2*t*t + t**3) * span * slope[index] +
                       (3*t*t - 2*t**3) * last + (t**3 - t*t) * span * slope[index + 1])
    return np.vstack([*samples, path[-1:]])


def forest_placements(layout, gltf, surface, trees, rng, scanned_trees=None):
    walk = walk_samples(layout)
    # Protect a narrow, widening view of each subject while keeping the
    # framing trees on either side. Scenic views need a longer opening.
    windows = {"hero": (16, .24), "forest": (10, .23), "shore": (8, .21),
               "vista": (20, .23), "cascade": (14, .21), "walkthrough": (9, .18)}
    views = []
    for camera in layout["cameraBookmarks"]:
        eye = np.asarray(camera["position"])[[0, 2]]
        direction = normalize(np.asarray(camera["target"])[[0, 2]] - eye)
        views.append((eye, direction, *windows[camera["id"]]))

    def clear(x, z, radius):
        if not (-124 < x < 124 and -124 < z < 124):
            return False
        if np.min((x - walk[:, 0])**2 + (z - walk[:, 2])**2) < (radius + .65)**2:
            return False
        for eye, forward, distance, spread in views:
            dx, dz = x - eye[0], z - eye[1]
            along = forward[0] * dx + forward[1] * dz
            across = abs(forward[1] * dx - forward[0] * dz)
            if (math.hypot(dx, dz) < radius + 1.45 or
                    0 < along < distance and across < radius + along * spread):
                return False
        center, _, width = river(layout, z)
        if abs(x - center) < width + 2.1:
            return False
        dx = ground_height(layout, x + 1, z) - ground_height(layout, x - 1, z)
        dz = ground_height(layout, x, z + 1) - ground_height(layout, x, z - 1)
        return math.hypot(dx, dz) < 2.18

    locations = []
    for side in (-1, 1):
        for z0 in np.linspace(-113, 107, 37):
            center, _, width = river(layout, z0)
            cluster_x = center + side * (width + rng.uniform(5.7, 27.6))
            group_size = 9 if -48 < z0 < 39 else 5
            for index in range(group_size):
                x = cluster_x + rng.uniform(-5.1, 5.1)
                z = z0 + rng.uniform(-7.6, 7.6)
                scale = rng.uniform(.48, 1.23)
                # Radius of the actual branch clusters. The earlier 2 m
                # trunk corridor allowed the widest fir cards through the eye.
                if not clear(x, z, 5.35 * scale if scanned_trees else scale * 2.0):
                    continue
                if any(math.hypot(x - old_x, z - old_z) < 2.35 for old_x, old_z, _ in locations):
                    continue
                locations.append((float(x), float(z), float(scale)))
    for x, z, scale in [(-22.5, 26.7, 1.19), (-26.3, 7.7, 1.02), (-21.1, -13.2, .94),
                        (-20.3, -23.0, .81), (30.0, 23.1, 1.02), (21.6, -8.9, .89)]:
        if clear(x, z, (5.35 if scanned_trees else 2.0) * scale):
            locations.append((x, z, scale))
    # Keep both banks populated and use the same crown silhouette at every
    # distance. A distance to a bookmark says little about visibility on tour.
    models = scanned_trees or trees
    for i, (x, z, scale) in enumerate(locations):
        y = surface.root_height(x, z) - .16
        gltf.node(f"Bank fir {i + 1}", int(rng.choice(models)), (x, y, z),
                  (scale * rng.uniform(.95, 1.17), scale, scale * 1.06), rng.uniform(0, math.tau))


def ground_clutter(layout, gltf, surface, pebble_material, foliage_material, rng, fern_material=None):
    # Tile batches give the rocks and plants independent camera culling with
    # a bounded mesh count. Their component placement still follows the ground.
    batches = {}
    variants = [grass_geometry(seed) for seed in (161, 167)]
    fern_generator = scanned_fern_geometry if fern_material is not None else fern_geometry
    ferns = [fern_generator(seed) for seed in (94, 104)]
    granite = [stone_geometry(seed) for seed in (472, 528)]
    for side in (-1, 1):
        for z0 in np.linspace(-72, 66, 37):
            for index in range(16):
                z = float(z0 + rng.uniform(-3.7, 3.7))
                center, water, width = river(layout, z)
                reach = (rng.uniform(-.69, 1.68) if index < 9 else rng.uniform(.75, 9.3))
                x = float(center + side * (width + reach))
                y = surface.root_height(x, z)
                tile = (math.floor(x / 16), math.floor(z / 16))
                land, stones, fronds = batches.setdefault(tile, (Surface(), Surface(), Surface()))
                if index < 9:
                    size = rng.uniform(.09, .32)
                    copied_geometry(stones, granite[index % 2], (x, y + size * .07, z),
                                    (size, size * rng.uniform(.43, .67), size * rng.uniform(.59, 1.3)),
                                    rng.uniform(0, math.tau))
                if y > water + .12 and index > 1:
                    size = rng.uniform(.68, 1.37)
                    is_fern = index % 5 == 0
                    geometry = ferns[index % 2] if is_fern else variants[index % 2]
                    batch = fronds if is_fern and fern_material is not None else land
                    copied_geometry(batch, geometry, (x, y - .016, z), (size,) * 3, rng.uniform(0, math.tau))
    # Ferns grow in pockets away from the gravel bar. Restrict new colonies
    # to shallow slopes and keep the water path and its rocky lip legible.
    for side in (-1, 1):
        for z0 in np.linspace(-110, 62, 108):
            center, _, width = river(layout, z0)
            x0 = center + side * (width + rng.uniform(1.2, 13.5))
            dx = ground_height(layout, x0 + .5, z0) - ground_height(layout, x0 - .5, z0)
            dz = ground_height(layout, x0, z0 + .5) - ground_height(layout, x0, z0 - .5)
            if math.hypot(dx, dz) > .78:
                continue
            for i in range(16 if -43 < z0 < 31 else 6):
                x = float(x0 + rng.normal(0, 1.35))
                z = float(z0 + rng.normal(0, 1.77))
                center, water, width = river(layout, z)
                if abs(x - center) < width + .48:
                    continue
                y = surface.root_height(x, z)
                if y < water + .16:
                    continue
                tile = (math.floor(x / 16), math.floor(z / 16))
                land, _, fronds = batches.setdefault(tile, (Surface(), Surface(), Surface()))
                is_fern = i % 3 != 0
                mesh = ferns[i % 2] if is_fern else variants[i % 2]
                batch = fronds if is_fern and fern_material is not None else land
                scale = rng.uniform(.77, 1.78)
                copied_geometry(batch, mesh, (x, y - .026, z), (scale,) * 3, rng.uniform(0, math.tau))
    # Cover small irregular islands in the left bank foreground.
    for index in range(81):
        x = float(rng.uniform(-20, -6))
        z = float(rng.uniform(9.2, 23))
        center, water, width = river(layout, z)
        if abs(x - center) < width + .38:
            continue
        y = surface.root_height(x, z)
        patch = (math.floor(x / 16), math.floor(z / 16))
        land, _, _ = batches.setdefault(patch, (Surface(), Surface(), Surface()))
        spread = rng.uniform(.56, 1.04)
        copied_geometry(land, variants[index % 2], (x, y - .020, z), (spread,) * 3, rng.uniform(0, math.tau))
    for (x, z), (land, stones, fronds) in sorted(batches.items()):
        parts = []
        if land.indices:
            parts.append((land.geometry(), foliage_material))
        if stones.indices:
            parts.append((stones.geometry(), pebble_material))
        if fronds.indices:
            parts.append((fronds.geometry(), fern_material))
        if parts:
            name = f"Riparian scree and understory {x:+d} {z:+d}"
            gltf.node(name, gltf.mesh(name, *parts))


def cliff_geometry(layout, gltf, geology):
    # The two source scans expose the +Z face. Sink the unfinished back and
    # cut edges into the slope and break the silhouette with secondary ledges.
    models = []
    for name in ("mountainside", "rock_face_01"):
        maps = tuple(png(geology.pixels(name, kind)) for kind in ("diff", "nor_gl", "arm"))
        material = gltf.material(f"Rain-streaked {name}", (.83, .90, .94), .87, maps, occlusion=True)
        models.append(gltf.mesh(f"Scanned outcrop {name}", (geology.cliff(name), material)))
    for index, (x, z, width, height, yaw, low) in enumerate((
            (26.9, -8.0, 1.37, 1.33, -1.33, -1.9),
            (26.5, -18.4, 1.08, 1.76, -1.02, -1.0),
            (22.6, -28.7, 1.52, 1.18, -1.43, -1.4),
            (16.6, -40.5, 1.35, 1.51, -.76, -2.3),
            (14.2, -50.0, 1.46, 1.26, -1.23, -1.5),
            (-23.0, -28.8, 1.35, 1.46, 1.20, -1.6),
            (-27.2, -40.6, 1.20, 1.65, 1.80, -1.9),
            (-28.6, -52.6, 1.45, 1.25, 1.09, -2.0),
            (-32.3, -62.0, 1.33, 1.68, .92, -2.4))):
        bed = float(river(layout, z)[1])
        gltf.node(f"Gorge wall {index}", models[0], (x, bed + low, z), (width, height, 1.3), yaw)
        gltf.node(f"Foot of outcrop {index}", models[1],
                  (x + 4.2 * math.sin(yaw), bed - .35, z + 4.2 * math.cos(yaw) + 2.5),
                  (1.96, 1.39, 1.56), yaw + .20)
    for i, (x, y, z, yaw, scale) in enumerate((
            (18.3, 1.05, -15.5, -1.06, 1.22), (15.8, 1.28, -22.9, -1.39, 1.48),
            (13.8, 1.21, -27.5, -.84, .91), (-4.7, .48, -16.7, 1.10, .92),
            (-8.6, -.09, -2.6, 1.49, .76), (-3.8, .40, -28.0, 1.76, 1.06))):
        gltf.node(f"River ledge {i}", models[1], (x, y, z), (scale, scale * .87, scale), yaw)


def hillside_groves(layout, gltf, surface, distant):
    """Distant tree stands use baked multilayer crowns throughout the complete camera route."""
    models, maps = distant
    material = gltf.material("Pine Forest alpine canopy", (1, 1, 1), 1, tuple(png(arr) for arr in maps),
                             masked=True, preserve_coverage=True)
    rng = np.random.default_rng(80711)
    axis = np.arange(-121, 122, 3.45)
    x, z = np.meshgrid(axis, axis)
    x = x.ravel() + rng.uniform(-1.5, 1.5, size=x.size)
    z = z.ravel() + rng.uniform(-1.5, 1.5, size=z.size)
    center, water, width = river(layout, z)
    elevation = ground_height(layout, x, z)
    steepness = np.hypot(ground_height(layout, x + .5, z) - ground_height(layout, x - .5, z),
                         ground_height(layout, x, z + .5) - ground_height(layout, x, z - .5))
    clump = .62 * noise_world(x, z, .044, 1437) + .38 * noise_world(x, z, .132, 1619)
    density = (.68 + clump) * (1 - smoothstep(1.1, 2.62, steepness))
    mask = (np.abs(x - center) - width > 18.0) & (elevation > water)
    mask &= rng.random(len(x)) < density
    eyes = np.vstack((walk_samples(layout)[::8], np.array([c["position"] for c in layout["cameraBookmarks"]])))
    for eye in eyes:
        mask &= (x - eye[0])**2 + (z - eye[2])**2 > 31**2
    groups = {}
    for i in np.flatnonzero(mask):
        px, pz = float(x[i]), float(z[i])
        position, normal, uv, idx, weights = models[rng.integers(len(models))]
        scale = rng.uniform(.51, 1.22) * (1 - .28 * smoothstep(11, 32, elevation[i] - water[i]))
        angle = rng.uniform(0, math.tau)
        c, s = math.cos(angle), math.sin(angle)
        rotation = np.array(((c, 0, s), (0, 1, 0), (-s, 0, c)), dtype=np.float32)
        y = surface.root_height(px, pz) - .18
        p = (position * scale) @ rotation.T + (px, y, pz)
        wind = np.stack((np.full_like(weights, -32768), weights), axis=1)
        groups.setdefault((int(px // 32), int(pz // 32)), []).append((p, normal @ rotation.T, uv, idx, wind))
    for (cx, cz), parts in sorted(groups.items()):
        offsets = np.cumsum([0] + [len(mesh[0]) for mesh in parts[:-1]])
        streams = [np.concatenate([mesh[k] for mesh in parts]) for k in (0, 1, 2)]
        streams.append(np.concatenate([mesh[3] + off for mesh, off in zip(parts, offsets)]))
        streams.append(np.concatenate([mesh[4] for mesh in parts]))
        name = f"Alpine grove {cx:+d} {cz:+d}"
        gltf.node(name, gltf.mesh(name, (streams, material)))


def scanned_boulders(gltf, bank, textures):
    material = {index: gltf.material(
        f"Lichen and moss {index}", (.90, .95, .92), .78,
        textures.pbr(f"rock_moss_set_0{index}", (2048, 2048))) for index in (1, 2)}
    models, gravel = [], []
    for index in range(1, 14):
        group = 1 if index <= 6 else 2
        for level in (0, 1):
            key = f"rock_moss_set_0{group}_rock{index:02d}_lod{level}"
            p, n, uv, tri = bank[key]
            radius = .5 * np.max(np.ptp(p[:, (0, 2)], axis=0))
            center = (p.max(axis=0) + p.min(axis=0)) * .5
            geology = ((p - center) / radius, n, uv, tri)
            if level == 0:
                models.append(gltf.mesh(f"Bank stone {index}", (geology, material[group])))
            else:
                gravel.append((geology, material[group]))
    return models, gravel


def scanned_understory(layout, gltf, surface, bank, textures, gravel):
    """Pack small scans per cell, keeping material identity and individual bend weights."""
    rng = np.random.default_rng(42131)
    fern_material = gltf.material(
        "Gorge sword fern", (1, 1, 1), .92, textures.pbr("fern_02", (2048, 2048), "fern_02_alpha"),
        masked=True, preserve_coverage=True)
    grass_material = gltf.material(
        "Forest sedge", (1, 1, 1), .87, textures.pbr("grass_medium_01", (1024, 1024), "grass_medium_01_alpha"),
        masked=True, preserve_coverage=True)
    ferns = [bank[f"fern_02_{suffix}_lod1"] for suffix in "abcd"]
    grasses = [bank[f"grass_medium_01_mid_{suffix}_lod1"] for suffix in "abc"]
    cells = {}

    def place(material, geometry, x, y, z, scales, angle, wind=0.0):
        p, n, uv, idx = geometry
        c, s = math.cos(angle), math.sin(angle)
        rotation = np.array(((c, 0, s), (0, 1, 0), (-s, 0, c)), dtype=np.float32)
        point = (p * np.array(scales, dtype=np.float32)) @ rotation.T
        normal = normalize((n / np.array(scales, dtype=np.float32)) @ rotation.T)
        weight = None
        if wind > 0:
            h = smoothstep(.0, max(float(p[:, 1].max()), .02), p[:, 1])
            weight = np.stack([np.full_like(h, -32768), h * wind], axis=1)
        point += np.array([x, y, z], dtype=np.float32)
        tile = (math.floor(x / 12), math.floor(z / 12))
        parts = cells.setdefault(tile, {}).setdefault(material, [])
        parts.append((point, normal, uv, idx, weight))

    # Wet rocks extend into the water so that the depth-aware river can react
    # to the same surfaces that are visible in the opaque, shadow and depth passes.
    for side in (-1, 1):
        for z0 in np.linspace(-64, 49, 63):
            for _ in range(6 if -38 < z0 < 25 else 2):
                z = float(z0 + rng.normal(0, .86))
                center, water, width = river(layout, z)
                x = float(center + side * (width + rng.uniform(-1.45, 1.48)))
                y = surface.root_height(x, z)
                mesh, material = gravel[rng.integers(len(gravel))]
                radius = rng.uniform(.062, .28) * (1.3 if y < water else 1.0)
                place(material, mesh, x, y + .038 * radius, z,
                      (radius, radius * rng.uniform(.75, 1.14), radius), rng.uniform(0, math.tau))

    for side in (-1, 1):
        for z0 in np.linspace(-101, 56, 113):
            center, _, width = river(layout, z0)
            x0 = center + side * (width + rng.uniform(1.2, 14.2))
            near = -35 < z0 < 25
            for i in range(12 if near else 4):
                x = float(x0 + rng.normal(0, 1.17))
                z = float(z0 + rng.normal(0, 1.53))
                center, water, width = river(layout, z)
                if abs(x - center) < width + .46:
                    continue
                y = surface.root_height(x, z)
                if not water + .06 < y < water + 5:
                    continue
                is_grass = near and (i % 7 == 0 or abs(x - center) - width < 1.38)
                if is_grass:
                    mesh = grasses[rng.integers(len(grasses))]
                    scale = rng.uniform(.83, 1.72)
                    material, bend = grass_material, .24
                else:
                    mesh = ferns[rng.integers(len(ferns))]
                    scale = rng.uniform(1.68, 4.62)
                    material, bend = fern_material, .33
                place(material, mesh, x, y - .017, z, (scale,) * 3, rng.uniform(0, math.tau), bend)
    # Sedge tufts take root in the wet gravel along the margins. Use short
    # clusters with gaps where the current has exposed the gravel itself.
    for side in (-1, 1):
        for z0 in np.linspace(-32, 28, 73):
            if rng.random() < .32:
                continue
            delta = rng.uniform(.42, 2.25)
            for _ in range(5):
                z = float(z0 + rng.normal(0, .33))
                center, water, width = river(layout, z)
                x = float(center + side * (width + delta + rng.normal(0, .38)))
                y = surface.root_height(x, z)
                if y < water + .04:
                    continue
                part = grasses[rng.integers(len(grasses))]
                size = rng.uniform(1.05, 2.6)
                place(grass_material, part, x, y - .022, z, (size,) * 3, rng.uniform(0, math.tau), .31)

    # Shade-tolerant ferns gather on the higher western bank. Leave the
    # walking line open between the low fronds and taller outer colonies.
    shade = np.random.default_rng(12579)
    route = walk_samples(layout)[:, (0, 2)]
    for x0, z0, count in ((-16.3, -2.7, 18), (-11.4, -2.1, 15), (-16.8, -6.7, 25),
                          (-10.6, -9.6, 18), (-14.2, 3.5, 20), (-12.0, 8.3, 13),
                          (-7.6, 7.9, 15), (-5.9, 12.1, 9)):
        for _ in range(count):
            x = float(shade.normal(x0, 1.12))
            z = float(shade.normal(z0, .82))
            center, water, width = river(layout, z)
            if x > center - width - .6 or np.min((route[:, 0] - x)**2 + (route[:, 1] - z)**2) < 1.0:
                continue
            y = surface.root_height(x, z)
            if y < water + .09:
                continue
            frond = ferns[shade.integers(len(ferns))]
            scale = shade.uniform(1.8, 4.9)
            place(fern_material, frond, x, y - .027, z, (scale,) * 3, shade.uniform(0, math.tau), .33)

    for tile, materials in sorted(cells.items()):
        parts = []
        for material, group in sorted(materials.items()):
            offsets = np.cumsum([0] + [len(mesh[0]) for mesh in group[:-1]])
            streams = [np.concatenate([mesh[i] for mesh in group]) for i in range(3)]
            streams.append(np.concatenate([mesh[3] + shift for mesh, shift in zip(group, offsets)]))
            if group[0][-1] is not None:
                streams.append(np.concatenate([mesh[4] for mesh in group]))
            parts.append((streams, material))
        name = f"Forest floor {tile[0]:+d} {tile[1]:+d}"
        gltf.node(name, gltf.mesh(name, *parts))
    bark = gltf.material("Rain-darkened log", (.83, .88, .88), .82, textures.pbr("dead_tree", (2048, 2048)))
    log = gltf.mesh("Windfall", (bank["dead_tree_lod1"], bark))
    for index, (x, z, angle, scale) in enumerate((
            (-11.3, 7.3, .77, 1.35), (10.3, 2.9, -.70, 1.18),
            (13.4, -9.1, 1.32, 1.76), (-.4, -24.8, -1.1, 1.1),
            (-8.4, -41.1, 2.09, 1.33))):
        y = surface.root_height(x, z)
        gltf.node(f"Windfall {index}", log, (x, y + .024, z), (scale,) * 3, angle)


def assemble(layout, pine_textures=None, pine_forest_trees=None, bank=None, geology=None,
             pine_forest_distant=None, near_canopy_layout="layered"):
    validate_near_canopy_layout(near_canopy_layout, pine_forest_trees)
    gltf = Gltf()
    terrain_maps = (terrain_atlas(geology, pine_textures, png) if geology else
                    ground_textures(layout, pine_textures.tiled_ground() if pine_textures else None))
    terrain = gltf.material("Rain-dark slate, gravel and valley soil", (1, 1, 1), 1, terrain_maps)
    rock = [
        gltf.material("Wet fractured gneiss", (1, 1, 1), 1, stone_texture(512, 191, False)),
        gltf.material("Moss on wet gneiss", (1, 1, 1), 1, stone_texture(512, 352, True)),
    ] if not bank else []
    bark = gltf.material(
        "Evergreen bark", (1, 1, 1), 1, pine_textures.pbr("pine_bark", (1024, 1024))
    ) if pine_textures else gltf.material("Evergreen bark", (1, 1, 1), .83, (bark_texture(),))
    needles = [] if pine_forest_trees else [
        gltf.material("Hemlock sprays", (1.0, 1.0, .88), .79, (needle_texture(11231),), masked=True),
        gltf.material("Spruce sprays", (.96, 1.0, .91), .74, (needle_texture(5911, blue_green=True),), masked=True),
    ]
    fern = None if bank else gltf.material("Sword fern and sedge", (.078, .149, .026), .72, sided=True)
    fern_scan = gltf.material(
        "Pine Forest fern frond", (1, 1, 1), 1,
        pine_textures.pbr("fern_02", (256, 1024), alpha="fern_02_alpha", crop=(345, 438, 983, 3904)),
        masked=True,
    ) if pine_textures and not bank else None
    ridge_tones = [
        gltf.material("Near forest ridge", (.071, .114, .099), .94),
        gltf.material("Mid ridge violet slate", (.131, .187, .207), .99),
        gltf.material("Distant ridge blue slate", (.180, .237, .267), .99),
    ]
    surface = TerrainSurface()
    # Runtime looks up terrain mesh IDs by this stable, LOD-major ordering.
    for lod in range(3):
        for z_start in range(-128, 128, 32):
            for x_start in range(-128, 128, 32):
                name = f"Landscape LOD{lod} {x_start:+04d} {z_start:+04d}"
                geometry = patch_geometry(layout, x_start, z_start, lod)
                surface.add(x_start, z_start, geometry)
                if geology:
                    p = geometry[0]
                    relative_height = p[:, 1] - river(layout, p[:, 2])[1]
                    geometry = (*geometry, np.stack([np.full_like(relative_height, -16384),
                                                     relative_height], axis=1))
                mesh = gltf.mesh(name, (geometry, terrain))
                if lod == 0:
                    gltf.node(name, mesh)
    trees = []
    for model in range(0 if pine_forest_trees else 3):
        stem, crown = tree_geometry(500 + model)
        trees.append(gltf.mesh(f"Evergreen {model + 1}", (stem, bark), (crown, needles[model % 2])))
    scanned_trees = None
    if pine_forest_trees:
        if not pine_textures:
            raise ValueError("Pine Forest triangle data requires the verified source archive")
        scanned_trees = load_pine_tree_parts(pine_forest_trees, pine_textures, gltf,
                                             {"pine_bark": bark}, near_canopy_layout)
    if bank:
        stones, gravel = scanned_boulders(gltf, bank, pine_textures)
    else:
        stones = [gltf.mesh(f"Gneiss {variant + 1}", (stone_geometry(80 + variant), rock[variant % 2]))
                  for variant in range(6)]
    if geology:
        cliff_geometry(layout, gltf, geology)
    for index, (x, z, extent) in enumerate([
        (18, -161, (148, 49, 31, 3)), (64, -222, (171, 67, 44, 8)), (108, -293, (200, 87, 49, 14)),
    ]):
        name = f"Layered mountain ridge {index + 1}"
        gltf.node(name, gltf.mesh(name, (ridge_geometry(x, z, extent, 1945 + 47 * index), ridge_tones[index])))
    rng = np.random.default_rng(3102848)
    forest_placements(layout, gltf, surface, trees, rng, scanned_trees)
    if pine_forest_distant:
        hillside_groves(layout, gltf, surface, load_distant_forest(pine_forest_distant, pine_textures))
    for side in (-1, 1):
        for i, z in enumerate(np.linspace(-92, 78, 26)):
            z += float(rng.uniform(-2, 2))
            center, water, width = river(layout, z)
            x = center + side * (width + rng.uniform(-0.3, 4.6))
            size = rng.uniform(.45, .91) if i % 4 else rng.uniform(1.1, 2.1)
            scale = (size * rng.uniform(.83, 1.57), size * rng.uniform(.54, 1.13), size)
            gltf.node(f"Bank rock {side:+d}/{i}", int(rng.choice(stones)), (x, surface.root_height(x, z) - 0.05, z), scale, rng.uniform(0, math.tau))
    for i, (x, z, size) in enumerate([
        (-13.6, 10.9, 1.41), (-14.1, 16.6, 1.25), (-9.1, 11.6, .70),
        (-19.05, -.6, .79), (17.0, -17.5, 4.0), (19.2, -21.0, 5.4),
        (17.2, -26.7, 2.8), (3.3, -22.4, 2.05), (16.4, -15.3, 1.63),
        (-17.9, 11.8, 1.45), (-7.8, 9.8, .89), (-7.5, 12.1, .52),
        (-8.2, 13.7, .35), (-13.1, 10.1, .64), (-13.1, 9.2, .47),
        (-5.8, 1.7, .70), (-5.3, 2.6, .41), (-4.6, 1.9, .34),
    ]):
        gltf.node(f"Landmark boulder {i + 1}", stones[i % len(stones)], (x, surface.root_height(x, z) - .18 * size, z),
                  (size, 1.06 * size, size * .76), i * 2.1)
    if bank:
        # Author the silhouettes of the two bends in river coordinates.
        # Negative lateral values are on the path side of the stream.
        for i, (z, lateral, size, exposure) in enumerate((
                (13.8, -.71, .44, .36), (12.4, -.92, .76, .53), (11.7, -.85, .32, .62),
                (10.8, -1.08, 1.07, .45), (9.9, -.46, .39, .25), (9.4, -.58, .60, .41),
                (8.9, -.62, .41, .26), (8.1, -.74, .26, .40), (8.3, .81, .75, .49),
                (7.6, .71, .52, .57), (7.3, .98, 1.10, .32), (6.7, .66, .25, .33),
                (4.2, .34, .29, .2), (3.3, .47, .46, .42), (2.8, .58, .22, .39),
                (1.3, -.49, .48, .52), (.5, -.7, .81, .55), (-.4, -.32, .24, .33),
                (-2.1, -.84, 1.2, .41), (-3.1, -.79, .45, .35), (-2.9, -.51, .34, .5),
                (-3.7, .97, 1.51, .51), (-4.3, .69, .59, .38), (-6.1, .82, .92, .39),
                (-7.7, -.8, .42, .48), (-8.7, -.73, .61, .60), (-9.0, -.86, .86, .56),
                (-14.3, .92, .85, .47), (-15.4, .7, .64, .34), (-16.8, .24, .41, .29),
                (-18.15, -.68, 1.45, .42), (-18.7, -.48, .68, .4), (-18.8, .1, .29, .24),
                (-19.3, .85, 1.62, .52), (-19.8, .56, .78, .54), (-20.5, .07, .77, .50),
                (-21.0, -.12, .42, .42), (-21.7, -.85, .84, .52), (-22.9, .82, .68, .34))):
            center, water, width = river(layout, z)
            x = float(center + width * lateral)
            y = max(surface.root_height(x, z), float(water) - (1 - exposure) * size)
            gltf.node(f"Rapid stone {i+1}", stones[(i * 5 + 1) % len(stones)], (x, y, z),
                      (size, 1.42 * size, size * .89), i * 2.39996)
    if bank:
        scanned_understory(layout, gltf, surface, bank, pine_textures, gravel)
    else:
        ground_clutter(layout, gltf, surface, rock[0], fern, rng, fern_scan)
    return gltf.serialize()


def sky_radiance(layout, width=1024, height=512):
    zenith, azimuth = np.meshgrid(
        (0.5 - (np.arange(height) + 0.5) / height) * np.pi,
        ((np.arange(width) + 0.5) / width - 0.5) * math.tau,
        indexing="ij",
    )
    elevation = np.sin(zenith)
    direction = np.stack((np.cos(zenith) * np.cos(azimuth), elevation, np.cos(zenith) * np.sin(azimuth)), axis=-1)
    sun = normalize(np.asarray(layout["sunDirectionToLight"]))
    alignment = np.clip(direction @ sun, -1.0, 1.0)
    horizon = np.exp(-np.abs(elevation) * 7.9)
    daylight = np.array([0.28, 0.43, 0.63]) + horizon[..., None] * np.array([0.62, 0.69, 0.67])
    # Project the hemisphere onto a cloud layer, softening high frequencies
    # at the horizon. World directions keep the panorama seam continuous.
    inv_height = 1.0 / np.maximum(elevation + .19, .19)
    u, v = direction[..., 0] * inv_height, direction[..., 2] * inv_height
    clouds = sum(weight * noise_world(u, v, frequency, 610 + octave)
                 for octave, (weight, frequency) in enumerate(
                     ((.75, .65), (.42, 1.7), (.23, 3.6), (.13, 8.2), (.06, 17))))
    clouds = smoothstep(-.18, .38, clouds - .15 * elevation) * smoothstep(.012, .20, elevation)
    glow = np.power(np.maximum(alignment, 0), 44)
    cloud_tint = np.array([0.62, 0.68, 0.75]) + glow[..., None] * np.array([1.05, 0.58, 0.25])
    color = daylight * (1 - 0.83 * clouds[..., None]) + cloud_tint * (0.83 * clouds[..., None])
    color += glow[..., None] * np.array([0.62, .36, .10])
    # The core is deliberately finite. The authored directional light supplies
    # direct solar irradiance and shadows without depending on cubemap texel area.
    core = np.exp(-np.arccos(alignment) ** 2 / (2 * 0.012 ** 2))
    color += core[..., None] * np.array([17.0, 12.7, 7.7])
    ground = np.array([0.081, 0.104, 0.101]) + horizon[..., None] * np.array([0.19, 0.21, 0.20])
    above = smoothstep(-0.035, 0.035, elevation)[..., None]
    return (color * above + ground * (1 - above)).astype(np.float32)


def radiance_hdr(radiance):
    height, width, channels = radiance.shape
    if not (8 <= width <= 32767) or channels != 3 or not np.all(np.isfinite(radiance)) or np.min(radiance) < 0:
        raise ValueError("Expected finite positive RGB radiance with an HDR scanline width")
    maximum = np.max(radiance, axis=-1)
    mantissa, exponent = np.frexp(maximum)
    factor = np.divide(mantissa * 256, maximum, out=np.zeros_like(maximum), where=maximum > 1e-32)
    rgbe = np.dstack((np.clip(radiance * factor[..., None], 0, 255), np.where(maximum > 1e-32, exponent + 128, 0))).astype(np.uint8)
    output = bytearray(f"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y {height} +X {width}\n".encode("ascii"))
    for row in rgbe:
        output.extend((2, 2, width >> 8, width & 255))
        for channel in row.T:
            for start in range(0, width, 128):
                part = channel[start:start + 128]
                output.append(part.size)
                output.extend(part.tobytes())
    return bytes(output)


def license_notice(pine_sources, kind):
    license_text = LICENSE + (PINE_FOREST_LICENSE if pine_sources else "")
    if pine_sources and kind == "model" and "treeGeometry" in pine_sources["archive"]:
        license_text += "The adapted conifer meshes are also from Pine Forest and licensed CC0 1.0 Universal.\n"
    if pine_sources and "bankGeometry" in pine_sources["archive"]:
        license_text += ("Adapted stream-bank meshes and Evening Road 01 Pure Sky from Poly Haven Pine Forest. "
                         "These source assets are licensed CC0 1.0 Universal.\n")
    if pine_sources and "geology" in pine_sources and kind == "model":
        for asset in pine_sources["geology"]["assets"]:
            license_text += f"Adapted {asset['id']} from Poly Haven, CC0 1.0 Universal, {asset['page']}\n"
    return license_text


def write_package(root, name, asset_id, kind, outputs, pine_sources=None):
    root.mkdir()
    license_text = license_notice(pine_sources, kind)
    modifications = "Original procedural source authored for Rainfall Gorge."
    if pine_sources and kind == "environment":
        modifications = "Reprojected the linear Pine Forest sky to the authored sun and replaced the lower hemisphere."
    elif pine_sources:
        modifications = "Authored gorge terrain and placement. Resampled and repacked Pine Forest scan materials."
        if "treeGeometry" in pine_sources["archive"]:
            modifications += " Adapted conifers and branch clusters with wind."
        if "bankGeometry" in pine_sources["archive"]:
            modifications += " Transformed and batched undergrowth, boulders and driftwood."
        if "geology" in pine_sources:
            modifications += " Adapted CC0 Poly Haven rock scans and tiled rock surfaces."
    outputs = {**outputs, "LICENSE.txt": license_text.encode("utf-8")}
    records = []
    for index, (path, content) in enumerate(outputs.items()):
        (root / path).write_bytes(content)
        purpose = "license" if path == "LICENSE.txt" else "runtime-root" if index == 0 else "runtime-dependency"
        records.append({"path": path, "purpose": purpose, "byteCount": len(content), "sha256": hashlib.sha256(content).hexdigest()})
    ordered = sorted_records(records)
    asset = {
        "id": asset_id,
        "kind": kind,
        "path": records[0]["path"],
        "usagePolicy": "optional-nightly",
        "qualificationEligible": False,
        "redistributable": True,
        "license": {"spdxId": "CC0-1.0", "file": "LICENSE.txt", "coverage": "complete-declared-package"},
        "source": {"name": name, "uri": "urn:rvx:" + asset_id + ":v1", "author": AUTHOR, "version": VERSION},
        "attribution": (
            f"{name} by {AUTHOR}, CC0-1.0. "
            f"Includes Pine Forest scans from Poly Haven and credited contributors, {PINE_FOREST_URL}, CC0-1.0."
        ) if pine_sources else f"{name} by {AUTHOR}, CC0-1.0.",
        "modificationNotice": modifications,
        "files": ordered,
        "assetContentId": asset_content_id(ordered),
        "contentIdentity": dependency_identity(ordered) if kind == "model" else self_identity(records[0]),
    }
    (root / "catalog.json").write_bytes(json_bytes({"schemaId": "RVX.SampleAssetCatalog", "schemaVersion": 4, "assets": [asset]}))


def generate(output, pine_forest_archive=None, pine_forest_trees=None, pine_forest_details=None,
             geology_root=None, pine_forest_distant=None, near_canopy_layout="layered"):
    validate_near_canopy_layout(near_canopy_layout, pine_forest_trees)
    if output.exists() and (not output.is_dir() or any(output.iterdir())):
        raise ValueError(f"Output must be absent or an empty directory: {output}")
    layout = read_layout()
    pine_sources = None
    bank, sky_source = None, None
    if (pine_forest_trees or pine_forest_details or geology_root) and not pine_forest_archive:
        raise ValueError("Scanned inputs need the pinned --pine-forest-archive")
    if pine_forest_distant and not pine_forest_trees:
        raise ValueError("Distant trees require the matching near geometry")
    geology = Geology(geology_root) if geology_root else None
    if pine_forest_archive:
        with pine_forest_archive.open("rb") as source:
            source_identity = verify_pine_forest_archive(source)
            with ZipFile(source) as archive:
                pine_textures = PineForestTextures(archive, source_identity)
                if pine_forest_details:
                    bank, sky_source = load_bank_meshes(pine_forest_details, pine_textures,
                                                        PINE_FOREST_BLEND_SHA256, PINE_FOREST_ARCHIVE_SHA256)
                model, binary = assemble(layout, pine_textures, pine_forest_trees, bank, geology,
                                         pine_forest_distant, near_canopy_layout)
                pine_sources = pine_textures.sources()
                pine_sources["nearCanopyLayout"] = near_canopy_layout
                if geology:
                    pine_sources["geology"] = geology.manifest
    else:
        model, binary = assemble(layout)
    sky = radiance_hdr(orient_sky(sky_source, layout["sunDirectionToLight"])
                       if sky_source is not None else sky_radiance(layout))
    height_bytes = heightfield(layout)
    output.mkdir(parents=True, exist_ok=True)
    write_package(output / "model", "Rainfall Gorge", "rainfall-gorge-source", "model",
                  {"scene.gltf": model, "scene.bin": binary}, pine_sources)
    write_package(output / "sky", "Rainfall Gorge clearing sky", "rainfall-gorge-sky-source",
                  "environment", {"gorge.hdr": sky}, pine_sources if sky_source is not None else None)
    (output / "layout.json").write_bytes(LAYOUT.read_bytes())
    (output / "heights.r16").write_bytes(height_bytes)
    (output / "LICENSE.txt").write_bytes(license_notice(pine_sources, "model").encode("utf-8"))
    if pine_sources:
        (output / "material-sources.json").write_bytes(json_bytes(pine_sources))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--pine-forest-archive", type=Path, help="Verified local CC0 Pine Forest archive from Poly Haven")
    parser.add_argument("--pine-forest-trees", type=Path, help="Optional local Pine Forest triangle export in NPZ form")
    parser.add_argument("--pine-forest-details", type=Path, help="Stream bank meshes and linear sky export")
    parser.add_argument("--pine-forest-distant", type=Path, help="Layered crowns for distant slopes")
    parser.add_argument("--near-canopy-layout", choices=("layered", "crossed"), default="layered",
                        help="Near twigs only: original four directions or two orthogonal double layers")
    parser.add_argument("--geology-root", type=Path, help="Offline folder with pinned Poly Haven cliff and beach scans")
    try:
        args = parser.parse_args()
        generate(args.output, args.pine_forest_archive, args.pine_forest_trees, args.pine_forest_details,
                 args.geology_root, args.pine_forest_distant, args.near_canopy_layout)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")

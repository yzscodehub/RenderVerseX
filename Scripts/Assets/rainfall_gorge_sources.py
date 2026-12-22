"""Validated offline banks, sky and cliffs for the Rainfall Gorge scene."""

from __future__ import annotations

import hashlib
import json
import math
from pathlib import Path
from zipfile import ZipFile

import numpy as np
from PIL import Image

from fetch_rainfall_gorge_geology import geology_manifest, verified_file


def identity(path):
    with path.open("rb") as stream:
        return {"byteCount": path.stat().st_size, "sha256": hashlib.file_digest(stream, "sha256").hexdigest()}


def decode_mesh(vertices, triangles):
    if (vertices.ndim != 2 or vertices.shape[1] != 8 or not 3 <= len(vertices) <= 131072 or
            triangles.ndim != 2 or triangles.shape[1] != 3 or not 1 <= len(triangles) <= 196608 or
            vertices.dtype != np.float32 or triangles.dtype.kind not in "iu" or
            not np.isfinite(vertices).all() or np.max(np.abs(vertices)) > 128 or
            triangles.min() < 0 or triangles.max() >= len(vertices)):
        raise ValueError("Invalid gorge mesh stream")
    positions = vertices[:, :3]
    normals = vertices[:, 3:6]
    lengths = np.linalg.norm(normals, axis=1)
    if np.any(lengths < .01):
        raise ValueError("Mesh has a degenerate shading normal")
    a, b, c = positions[triangles].transpose(1, 0, 2)
    valid = np.linalg.norm(np.cross(b - a, c - a), axis=1) > 1e-10
    if not np.any(valid):
        raise ValueError("Empty gorge primitive")
    used, indices = np.unique(triangles[valid].ravel(), return_inverse=True)
    return positions[used], normals[used] / lengths[used, None], vertices[used, 6:8], indices.ravel()


def load_bank_meshes(path, textures, source_blend, source_archive):
    if path.stat().st_size > 64 * 1024 * 1024:
        raise ValueError("Bank export exceeds its file budget")
    with ZipFile(path) as archive:
        if sum(item.file_size for item in archive.infolist()) > 128 * 1024 * 1024:
            raise ValueError("Bank export exceeds its uncompressed budget")
    objects = {}
    with np.load(path, allow_pickle=False) as data:
        if (data["version"].item() != 1 or data["source_blend"].item() != source_blend or
                data["source_archive"].item() != source_archive):
            raise ValueError("Mismatched Pine Forest extraction")
        sky_member = data["sky_member"].item()
        if sky_member != "textures/evening_road_01_puresky_8k.exr":
            raise ValueError("Unknown Pine Forest sky")
        member = textures.archive.getinfo(sky_member)
        with textures.archive.open(member) as source:
            sky_hash = hashlib.file_digest(source, "sha256").hexdigest()
        if data["sky_sha256"].item() != sky_hash or data["sky_bytes"].item() != member.file_size:
            raise ValueError("The extracted sky does not match the archive")
        textures.members[sky_member] = dict(path=sky_member, byteCount=member.file_size, sha256=sky_hash)
        sky = data["sky"]
        if (sky.shape != (1024, 2048, 3) or sky.dtype != np.float32 or
                not np.isfinite(sky).all() or sky.min() < 0 or sky.max() <= 0):
            raise ValueError("Invalid extracted HDR sky")
        for key in data.files:
            if key.endswith("_vertices"):
                name = key.removesuffix("_vertices")
                objects[name] = decode_mesh(data[key], data[name + "_triangles"])
                textures.source_objects.append(name)
    textures.source_identity["bankGeometry"] = identity(path)
    return objects, sky


def load_distant_forest(path, textures):
    """Accept low-detail layers only when derived from these exact near trees."""
    with ZipFile(path) as archive:
        if sum(item.file_size for item in archive.infolist()) > 48 * 1024 * 1024:
            raise ValueError("Unexpected distant vegetation bundle size")
    identity_info = textures.source_identity
    models = []
    with np.load(path, allow_pickle=False) as data:
        if ("treeGeometry" not in identity_info or
                data["source_trees_sha256"].item() != identity_info["treeGeometry"]["sha256"] or
                data["source_archive_sha256"].item() != identity_info["sha256"] or
                data["alpha_cutoff"].item() != .25):
            raise ValueError("Distant conifers do not match the admitted source geometry and masks")
        maps = tuple(data[field] for field in ("base_rgba", "normal_rgb", "orm_rgb"))
        for image, channels in zip(maps, (4, 3, 3)):
            if image.dtype != np.uint8 or image.shape != (1024, 2048, channels):
                raise ValueError("Malformed distant tree atlas")
        for i in range(3):
            v, triangles = data[f"tree{i}_vertices"], data[f"tree{i}_triangles"]
            points, normal, uv, index = decode_mesh(v, triangles)
            weight = data[f"tree{i}_weight"].reshape(-1)
            if (len(index) > 900 or len(points) != len(v) or len(weight) != len(points) or
                    not np.isfinite(weight).all() or weight.min() < 0 or weight.max() > 1 or
                    uv.min() < 0 or uv.max() > 1 or abs(points[:, 1].min()) > .15 or
                    not 11 <= points[:, 1].max() <= 16):
                raise ValueError("Invalid distant canopy extent, complexity or wind profile")
            models.append((points, normal, uv, index, weight))
    identity_info["distantGeometry"] = identity(path)
    return models, maps


def orient_sky(rgb, direction):
    """Orient the brightest cloud opening toward the same sun that casts CSM shadows."""
    height, width, _ = rgb.shape
    lum = rgb[:height // 2, :, 0] * .2126 + rgb[:height // 2, :, 1] * .7152 + rgb[:height // 2, :, 2] * .0722
    y_sun, x_sun = np.unravel_index(lum.argmax(), lum.shape)
    source_azimuth = ((x_sun + .5) / width - .5) * math.tau
    source_elevation = (.5 - (y_sun + .5) / height) * math.pi
    target_azimuth = math.atan2(direction[2], direction[0])
    target_elevation = math.atan2(direction[1], math.hypot(direction[0], direction[2]))
    tilt = source_elevation - target_elevation
    cos_t, sin_t = math.cos(tilt), math.sin(tilt)
    output = np.empty_like(rgb)
    az = ((np.arange(width) + .5) / width - .5) * math.tau - target_azimuth
    for first in range(0, height, 64):
        altitude = (.5 - (np.arange(first, min(first + 64, height))[:, None] + .5) / height) * math.pi
        x = np.cos(altitude) * np.cos(az)
        y = np.sin(altitude)
        z = np.cos(altitude) * np.sin(az)
        u = ((np.arctan2(z, x * cos_t - y * sin_t) + source_azimuth) / math.tau + .5) * width - .5
        v = (.5 - np.arcsin(np.clip(x * sin_t + y * cos_t, -1, 1)) / math.pi) * height - .5
        ix, iy = np.floor(u).astype(np.int32), np.floor(v).astype(np.int32)
        sx, sy = (u - ix)[..., None], (v - iy)[..., None]
        jx, jy = (ix + 1) % width, np.clip(iy + 1, 0, height - 1)
        ix, iy = ix % width, np.clip(iy, 0, height - 1)
        top = rgb[iy, ix] * (1 - sx) + rgb[iy, jx] * sx
        base = rgb[jy, ix] * (1 - sx) + rgb[jy, jx] * sx
        # The skydome has a duplicated sky underneath. Supply diffuse bounce
        # from the valley instead of reflecting the sun from below.
        blend = np.clip((y + .09) / .15, 0, 1)[..., None]
        blend = blend * blend * (3.0 - 2.0 * blend)
        ground = np.array([.072, .088, .071]) + np.exp(-np.abs(y) * 7.0)[..., None] * [.12, .17, .18]
        output[first:first + len(altitude)] = ground * (1 - blend) + (top * (1 - sy) + base * sy) * blend
    return output


class Geology:
    def __init__(self, root):
        self.manifest = geology_manifest()
        self.files = {
            item["name"]: verified_file(root.resolve(strict=True), item)
            for asset in self.manifest["assets"] for item in asset["files"]
        }

    def pixels(self, prefix, kind, size=None):
        if prefix == "forest_leaves_02" and kind == "diff":
            kind = "diffuse"
        with Image.open(self.files[f"{prefix}_{kind}_2k.jpg"], formats=["JPEG"]) as source:
            if source.size != (2048, 2048):
                raise ValueError(f"Unexpected {prefix} {kind} resolution")
            image = source.convert("L" if kind == "disp" else "RGB")
            if size is not None:
                image = image.resize(size, Image.Resampling.LANCZOS)
            return np.array(image, dtype=np.uint8)

    def cliff(self, prefix):
        # These pinned glTFs each have one mesh and a single, untransformed
        # primitive. Resolve only members explicitly declared by our lock.
        model = json.loads(self.files[prefix + "_2k.gltf"].read_bytes())
        binary = self.files[prefix + ".bin"].read_bytes()
        if (len(model["nodes"]) != 1 or model["nodes"][0].get("mesh") != 0 or
                set(model["nodes"][0]) - {"name", "mesh"} or len(model["buffers"]) != 1 or
                model["buffers"][0]["uri"] != prefix + ".bin" or
                len(binary) != model["buffers"][0]["byteLength"]):
            raise ValueError(f"Unsupported transform or external data for {prefix}")
        primitive, = model["meshes"][0]["primitives"]
        if primitive.get("mode", 4) != 4:
            raise ValueError(f"Expected triangles for {prefix}")

        def stream(index, kind):
            item = model["accessors"][index]
            view = model["bufferViews"][item["bufferView"]]
            dtype = np.dtype({5126: "<f4", 5125: "<u4", 5123: "<u2"}[item["componentType"]])
            components = {"VEC2": 2, "VEC3": 3, "SCALAR": 1}[kind]
            stride = dtype.itemsize * components
            start = item.get("byteOffset", 0)
            if (item["type"] != kind or view.get("byteStride", stride) != stride or view["buffer"] != 0 or
                    start + item["count"] * stride > view["byteLength"]):
                raise ValueError(f"Unexpected glTF accessor in {prefix}")
            return np.frombuffer(binary, dtype, count=item["count"] * components,
                                 offset=view.get("byteOffset", 0) + start).reshape(-1, components)

        names = primitive["attributes"]
        vertices = np.column_stack([stream(names["POSITION"], "VEC3"), stream(names["NORMAL"], "VEC3"),
                                    stream(names["TEXCOORD_0"], "VEC2")])
        return decode_mesh(vertices, stream(primitive["indices"], "SCALAR").reshape(-1, 3))


def terrain_atlas(geology, textures, encode):
    # Four independent 1920-texel tiles with a 64-texel periodically wrapped
    # gutter on each edge. World-space sampling uses matching explicit gradients.
    atlas = [np.empty((4096, 4096, 3), np.uint8) for _ in range(3)]
    for i, name in enumerate(("forest_ground_04", "forest_leaves_02", "rock_ground", "rock_face")):
        size = (1920, 1920)
        if i == 0:
            color = np.asarray(textures.image(name + "_diff", "RGB", size))
            normal = np.asarray(textures.image(name + "_nor_gl", "RGB", size))
            roughness = np.asarray(textures.image(name + "_rough", "L", size))
            occlusion = np.full_like(roughness, 255)
            height = np.full_like(roughness, 128)
        else:
            color = geology.pixels(name, "diff", size)
            normal = geology.pixels(name, "nor_gl", size)
            arm = geology.pixels(name, "arm", size)
            occlusion, roughness = arm[:, :, 0], arm[:, :, 1]
            height = geology.pixels(name, "disp", size)
        packed = np.stack([occlusion, roughness, height], axis=-1)
        x, z = 2048 * (i % 2), 2048 * (i // 2)
        for dest, tile in zip(atlas, (color, normal, packed)):
            dest[z:z + 2048, x:x + 2048] = np.pad(tile, ((64, 64), (64, 64), (0, 0)), mode="wrap")
    return tuple(encode(image) for image in atlas)

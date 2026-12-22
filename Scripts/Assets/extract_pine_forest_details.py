"""Extract selected CC0 stream bank props and linear sky for the Rainfall Gorge Cook.

Run inside a factory-startup, offline Blender with script auto-execution disabled.
The project file and archive are the original Poly Haven Pine Forest release.
"""

import argparse
import hashlib
from pathlib import Path
import shutil
import sys
import tempfile
from zipfile import ZipFile

import bpy
import numpy as np


SOURCE_BLEND = "fdce77741081f462f11e5cefe8bf79a0bc796727dbb6e51d12fc6cf20e9c9cfb"
SOURCE_ARCHIVE = "9d08c4883a0b0eac2bd001ef874795d5120889b59e97c52f482cf1da77e42c33"
SKY = "textures/evening_road_01_puresky_8k.exr"


def sha256(path):
    with path.open("rb") as data:
        return hashlib.file_digest(data, "sha256").hexdigest()


def attributes(values, name, width, dtype=np.float32):
    result = np.empty((len(values), width), dtype=dtype)
    values.foreach_get(name, result.reshape(-1))
    return result


def geometry(obj, expected):
    mesh = obj.data
    if (len(mesh.materials) != 1 or mesh.materials[0].name != expected or
            obj.modifiers or not mesh.uv_layers.active):
        raise ValueError(f"Unexpected mesh layout for {obj.name}")
    mesh.calc_loop_triangles()
    tri = attributes(mesh.loop_triangles, "loops", 3, np.int32)
    point_ids = attributes(mesh.loops, "vertex_index", 1, np.int32).ravel()
    p = attributes(mesh.vertices, "co", 3)[point_ids]
    n = attributes(mesh.corner_normals, "vector", 3)
    uv = attributes(mesh.uv_layers.active.data, "uv", 2)
    uv[:, 1] = 1 - uv[:, 1]
    # Blender Z-up to glTF Y-up is a rotation. Keep authored triangle winding.
    p = p[:, (0, 2, 1)]
    n = n[:, (0, 2, 1)]
    p[:, 2] *= -1
    n[:, 2] *= -1
    unique, mapping = np.unique(np.concatenate((p, n, uv), axis=1), axis=0, return_inverse=True)
    if not np.isfinite(unique).all() or not len(tri):
        raise ValueError(f"Invalid corner stream for {obj.name}")
    return unique, mapping.reshape(-1)[tri].astype(np.uint32)


def sky_data(archive, output):
    with tempfile.TemporaryDirectory(dir=output.parent) as directory:
        local = Path(directory) / "sky.exr"
        with ZipFile(archive) as data, data.open(SKY) as source, local.open("xb") as target:
            shutil.copyfileobj(source, target)
        image = bpy.data.images.load(str(local), check_existing=False)
        try:
            width, height = image.size
            if width != 8192 or height != width // 2 or not image.is_float:
                raise ValueError(f"Unexpected EXR dimensions or storage: {width}x{height}")
            pixels = np.empty((height, width, 4), dtype=np.float32)
            image.pixels.foreach_get(pixels.reshape(-1))
            # Downsample linear energy before any transfer, north pole first.
            rgb = pixels[::-1, :, :3].reshape(height // 4, 4, width // 4, 4, 3).mean(axis=(1, 3))
            if not np.isfinite(rgb).all() or rgb.max() <= 0:
                raise ValueError("Invalid sky radiance")
            return np.maximum(0, rgb), sha256(local), local.stat().st_size
        finally:
            bpy.data.images.remove(image)


def main():
    if "--disable-autoexec" not in sys.argv or "--offline-mode" not in sys.argv:
        raise RuntimeError("Offline mode and disabled auto-execution are required")
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--archive", type=Path, required=True)
    args = parser.parse_args(sys.argv[sys.argv.index("--") + 1:])
    if sha256(Path(bpy.data.filepath)) != SOURCE_BLEND or sha256(args.archive) != SOURCE_ARCHIVE:
        raise ValueError("The selected inputs do not match the pinned Pine Forest source")
    if bpy.data.libraries or args.output.exists():
        raise ValueError("Expected the standalone scene and a new output file")
    result = {
        "version": np.array(1), "source_blend": np.array(SOURCE_BLEND),
        "source_archive": np.array(SOURCE_ARCHIVE), "sky_member": np.array(SKY),
    }
    objects = []
    for index in range(1, 14):
        prefix = "rock_moss_set_01" if index <= 6 else "rock_moss_set_02"
        for lod in (0, 1):
            objects.append((f"{prefix}_rock{index:02d}_lod{lod}", prefix))
    for suffix in "abcd":
        objects.append((f"fern_02_{suffix}_lod1", "fern_02"))
    for suffix in "abc":
        objects.append((f"grass_medium_01_mid_{suffix}_lod1", "grass_medium_01"))
    objects.append(("dead_tree_lod1", "dead_tree"))
    for name, material in objects:
        stream, triangles = geometry(bpy.data.objects[name], material)
        result[name + "_vertices"] = stream
        result[name + "_triangles"] = triangles
        print(f"{name}: {len(stream)} vertices, {len(triangles)} triangles")
    sky, identity, length = sky_data(args.archive, args.output)
    result.update(sky=sky, sky_sha256=np.array(identity), sky_bytes=np.array(length))
    with args.output.open("xb") as output:
        np.savez_compressed(output, **result)
    print("Bank meshes and sky", sha256(args.output))


if __name__ == "__main__":
    main()

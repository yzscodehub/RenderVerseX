"""Extract three wind-ready tree variants from Poly Haven's CC0 Pine Forest.

Run Blender offline with autoexec disabled, opening the official source .blend
before passing this script with --python. Pass --output after Blender's --.
The companion Gorge generator consumes the output as a pickle-free NumPy bundle.
"""

from __future__ import annotations

import argparse
from collections import defaultdict
import hashlib
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import sys

import bpy
import numpy as np


BLEND_SHA256 = "fdce77741081f462f11e5cefe8bf79a0bc796727dbb6e51d12fc6cf20e9c9cfb"
TREE_VARIANTS = (
    ("pine_sapling_medium_a", "pine_bark", "pine_twig"),
    ("fir_sapling_medium_a", "fir_bark", "fir_twig"),
    ("pine_sapling_medium_b", "pine_bark", "pine_twig"),
)
TWIG_COLLECTIONS = ("pine_twigs.001", "fir_twigs_main", "fir_twigs_tip")
TWIG_TRIANGLE_TARGET = 88


def reduce_twigs(depsgraph, atlases):
    """Simplify each repeated twig before expanding the author's tree instances."""
    result = {}
    for name in TWIG_COLLECTIONS:
        original = bpy.data.collections[name]
        reduced = bpy.data.collections.new(f"Gorge Cook {name}")
        bpy.context.scene.collection.children.link(reduced)
        reduced.hide_render = True
        for source in sorted(original.objects, key=lambda obj: obj.name):
            evaluated = source.evaluated_get(depsgraph)
            mesh = bpy.data.meshes.new_from_object(evaluated, preserve_all_data_layers=True,
                                                   depsgraph=depsgraph)
            material = next((entry for entry in mesh.materials if entry is not None), None)
            if material is not None and material.name in atlases:
                original_mesh = mesh
                mesh = atlases[material.name].bake(original_mesh)
                bpy.data.meshes.remove(original_mesh)
            mesh.calc_loop_triangles()
            triangle_count = len(mesh.loop_triangles)
            replacement = bpy.data.objects.new(source.name, mesh)
            reduced.objects.link(replacement)
            replacement.matrix_world = source.matrix_world.copy()
            if triangle_count > TWIG_TRIANGLE_TARGET:
                modifier = replacement.modifiers.new("Simplify twig for Cook", "DECIMATE")
                modifier.ratio = TWIG_TRIANGLE_TARGET / triangle_count
                modifier.use_collapse_triangulate = True
        result[original] = reduced
    bpy.context.view_layer.update()
    return result


def redirect_twig_collections(group, replacements, visited):
    if group in visited:
        return
    visited.add(group)
    for node in group.nodes:
        if node.type == "GROUP" and node.node_tree:
            redirect_twig_collections(node.node_tree, replacements, visited)
        for socket in node.inputs:
            collection = getattr(socket, "default_value", None)
            if isinstance(collection, bpy.types.Collection) and collection in replacements:
                socket.default_value = replacements[collection]


def as_float_array(size, get_values, field, components):
    values = np.empty((size, components), dtype=np.float32)
    get_values(field, values.reshape(-1))
    return values


def extract_tree(mesh, expected_materials):
    mesh.calc_loop_triangles()
    corner_count = len(mesh.loops)
    positions = as_float_array(len(mesh.vertices), mesh.vertices.foreach_get, "co", 3)
    normals = as_float_array(corner_count, mesh.corner_normals.foreach_get, "vector", 3)
    uv = mesh.attributes.get("UVMap")
    if uv is None or uv.domain != "CORNER" or uv.data_type not in {"FLOAT2", "FLOAT_VECTOR"}:
        raise ValueError("Tree UVMap is missing or not a corner-domain vector")
    uv_components = 2 if uv.data_type == "FLOAT2" else 3
    texcoords = as_float_array(corner_count, uv.data.foreach_get, "vector", uv_components)[:, :2]
    corner_vertices = np.empty(corner_count, dtype=np.int32)
    mesh.loops.foreach_get("vertex_index", corner_vertices)
    loops_by_material = defaultdict(list)
    for triangle in mesh.loop_triangles:
        material = mesh.materials[triangle.material_index]
        if material is not None and material.name in expected_materials:
            loops_by_material[material.name].append(tuple(triangle.loops))

    parts = {}
    for material in expected_materials:
        loops = np.asarray(loops_by_material[material], dtype=np.int32)
        if loops.ndim != 2 or loops.shape[0] == 0:
            raise ValueError(f"Tree contains no geometry for {material}")
        vertices = positions[corner_vertices[loops]]
        cross = np.cross(vertices[:, 1] - vertices[:, 0], vertices[:, 2] - vertices[:, 0])
        area = np.linalg.norm(cross, axis=1)
        # Collapsing a twig can produce zero-area faces.
        valid_faces = area > 1e-8
        face_normals = cross[valid_faces] / area[valid_faces, None]
        loops = loops[valid_faces].reshape(-1)
        directions = normals[loops].copy().reshape((-1, 3, 3))
        lengths = np.linalg.norm(directions, axis=2)
        valid_normals = lengths > 1e-6
        directions /= np.maximum(lengths, 1e-6)[..., None]
        directions = np.where(valid_normals[..., None], directions, face_normals[:, None, :])
        directions = directions.reshape((-1, 3))[:, (0, 2, 1)]
        points = positions[corner_vertices[loops]][:, (0, 2, 1)]
        points[:, 2] *= -1
        directions[:, 2] *= -1
        texture = texcoords[loops].copy()
        texture[:, 1] = 1 - texture[:, 1]
        corners = np.concatenate((points, directions, texture), axis=1)
        if len(corners) == 0 or not np.isfinite(corners).all():
            raise ValueError(f"Tree geometry is empty or non-finite for {material}")
        vertices, indices = np.unique(corners, axis=0, return_inverse=True)
        parts[material] = (vertices, indices.reshape((-1, 3)).astype(np.uint32))
    return parts


def save_tree_variants(variants, output, atlases):
    data = {
        "source": np.array("https://polyhaven.com/collections/pine_forest"),
        "source_blend_sha256": np.array(BLEND_SHA256),
        "source_license": np.array("CC0-1.0"),
    }
    scene = bpy.context.scene
    seen = set()
    replacements = reduce_twigs(bpy.context.evaluated_depsgraph_get(), atlases)
    for number, (name, trunk, crown) in enumerate(variants):
        original = bpy.data.objects[name]
        for modifier in original.modifiers:
            group = modifier.node_group
            redirect_twig_collections(group, replacements, seen)
            for socket in group.interface.items_tree:
                if socket.item_type != "SOCKET" or socket.in_out != "INPUT":
                    continue
                if socket.name == "branch_density":
                    modifier[socket.identifier] *= 1.15 if atlases else 1.7
                elif socket.name == "branch_res":
                    modifier[socket.identifier] = 13
                elif socket.name == "trunk_res":
                    modifier[socket.identifier] = 28
        original.update_tag()
        bpy.context.view_layer.update()
        depsgraph = bpy.context.evaluated_depsgraph_get()
        evaluated = original.evaluated_get(depsgraph)
        mesh = evaluated.to_mesh(preserve_all_data_layers=True, depsgraph=depsgraph)
        if mesh is None:
            raise ValueError(f"Could not evaluate {name}")
        try:
            parts = extract_tree(mesh, (trunk, crown))
        finally:
            evaluated.to_mesh_clear()
        base = float(parts[trunk][0][:, 1].min())
        for part, material in (("trunk", trunk), ("crown", crown)):
            vertices, indices = parts[material]
            vertices[:, 1] -= base
            prefix = f"tree{number}_{part}_"
            data[prefix + "positions"] = np.ascontiguousarray(vertices[:, :3])
            data[prefix + "normals"] = np.ascontiguousarray(vertices[:, 3:6])
            data[prefix + "uv"] = np.ascontiguousarray(vertices[:, 6:8])
            data[prefix + "indices"] = indices
            data[prefix + "material"] = np.array(material)
            print(f"{name} {part} {len(vertices)} vertices {len(indices)} triangles")
        if crown in atlases:
            atlas = atlases[crown]
            data[f"tree{number}_crown_base_rgba"] = atlas.base
            data[f"tree{number}_crown_normal_rgb"] = atlas.normal
            data[f"tree{number}_crown_orm_rgb"] = atlas.orm
        data[f"tree{number}_source_object"] = np.array(name)
    if bpy.context.scene != scene:
        raise RuntimeError("The tree scene became inactive during extraction")
    with output.open("xb") as stream:
        np.savez_compressed(stream, **data)


def main():
    if "--disable-autoexec" not in sys.argv or "--offline-mode" not in sys.argv:
        raise RuntimeError("Start Blender with --disable-autoexec and --offline-mode")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--canopy", choices=("simplified-mesh", "twig-clusters"),
                        default="simplified-mesh")
    parser.add_argument("--archive", type=Path, help="Pinned Pine Forest archive containing source maps")
    options = parser.parse_args(sys.argv[sys.argv.index("--") + 1:])
    if (options.canopy == "twig-clusters") != (options.archive is not None):
        parser.error("--canopy twig-clusters requires --archive")
    source = Path(bpy.data.filepath)
    with source.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != BLEND_SHA256:
            raise ValueError("Blender file differs from the verified Pine Forest release")
    if bpy.data.libraries:
        raise ValueError("The pinned Pine Forest file unexpectedly references linked Blender data")
    bpy.context.window.scene = bpy.data.scenes["trees"]
    atlases = {}
    if options.archive is not None:
        spec = spec_from_file_location("pine_forest_bake", Path(__file__).with_name("bake_pine_forest.py"))
        if spec is None or spec.loader is None:
            raise ValueError("Could not load the local twig rasterizer")
        baker = module_from_spec(spec)
        spec.loader.exec_module(baker)
        sources = baker.read_materials(options.archive, options.output.parent)
        pine, main, tip = (len(bpy.data.collections[name].objects) for name in TWIG_COLLECTIONS)
        atlases = {"pine_twig": baker.TwigAtlas(sources["pine_twig"], pine),
                   "fir_twig": baker.TwigAtlas(sources["fir_twig"], main + tip)}
    save_tree_variants(TREE_VARIANTS, options.output, atlases)


if __name__ == "__main__":
    main()

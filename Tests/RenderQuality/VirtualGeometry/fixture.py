"""Deterministic glTF 2.0 heightfield fixtures for virtual geometry studies."""

from hashlib import file_digest, sha256
from math import ceil, isqrt
from pathlib import Path
import json

import numpy as np


SEED = 0x52A497D1
TILE_WIDTH = 32
TILE_SPACING = 36
FIXED_ONE = 4096
ATTRIBUTES = (
    ("POSITION", 5126, "VEC3", 3, 34962, "<f4"),
    ("NORMAL", 5126, "VEC3", 3, 34962, "<f4"),
    ("TEXCOORD_0", 5126, "VEC2", 2, 34962, "<f4"),
    ("indices", 5125, "SCALAR", 1, 34963, "<u4"),
)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def _check_dimensions(cells, tiles, copies):
    require(all(type(value) is int for value in (cells, tiles, copies)),
            "Fixture dimensions must be integers")
    require(2 <= cells <= 512 and 1 <= tiles <= 64 and 1 <= copies <= 256,
            "Fixture dimensions outside supported ranges")


def _grid_width(count):
    return 1 + isqrt(count - 1)


def _translation(tile, copy, tiles, copies):
    tiles_wide = _grid_width(tiles)
    tiles_deep = ceil(tiles / tiles_wide)
    copies_wide = _grid_width(copies)
    x = tile % tiles_wide + (copy % copies_wide) * tiles_wide
    z = tile // tiles_wide + (copy // copies_wide) * tiles_deep
    return [x * TILE_SPACING, 0, z * TILE_SPACING]


def _noise(cells, frequency, seed):
    """Integer value noise with smooth interpolation in fixed-point units."""
    samples = np.arange(cells + 1, dtype=np.int64) * frequency * FIXED_ONE // cells
    lattice, fraction = divmod(samples, FIXED_ONE)
    weight = fraction * fraction * (3 * FIXED_ONE - 2 * fraction) // FIXED_ONE**2

    def random_lattice(x, z):
        state = x.astype(np.uint32) * np.uint32(0x9E3779B1)
        state = state ^ (z.astype(np.uint32) * np.uint32(0x85EBCA77)) ^ np.uint32(seed)
        state = (state ^ (state >> 16)) * np.uint32(0x7FEB352D)
        state = (state ^ (state >> 15)) * np.uint32(0x846CA68B)
        return ((state ^ (state >> 16)) & (FIXED_ONE - 1)).astype(np.int64)

    x, z = lattice[None, :], lattice[:, None]
    wx, wz = weight[None, :], weight[:, None]

    def interpolate(a, b, w):
        return (a * (FIXED_ONE - w) + b * w) // FIXED_ONE

    row0 = interpolate(random_lattice(x, z), random_lattice(x + 1, z), wx)
    row1 = interpolate(random_lattice(x, z + 1), random_lattice(x + 1, z + 1), wx)
    return interpolate(row0, row1, wz)


def _tile_attributes(cells, tile):
    # Meter-scale shape, broad ridges and fine variation use independent lattices.
    seed = (SEED + (tile + 1) * 0x9E3779B1) & 0xFFFFFFFF
    broad = _noise(cells, 3, seed)
    ridge = FIXED_ONE - 2 * abs(_noise(cells, 11, seed ^ 0xC2B2AE35) - FIXED_ONE // 2)
    fine = _noise(cells, 37, seed ^ 0x27D4EB2F)
    height = (6 * broad + 2 * ridge + fine / 2.0) / FIXED_ONE
    axis = np.linspace(0, TILE_WIDTH, cells + 1, dtype=np.float64)
    x, z = np.meshgrid(axis, axis)
    position = np.stack((x, height, z), axis=-1).reshape(-1, 3).astype("<f4")

    spacing = TILE_WIDTH / cells
    dydz, dydx = np.gradient(height, spacing)
    normal = np.stack((-dydx, np.ones_like(height), -dydz), axis=-1)
    normal /= np.linalg.norm(normal, axis=-1, keepdims=True)
    normal = normal.reshape(-1, 3).astype("<f4")
    uv = np.stack((x, z), axis=-1).reshape(-1, 2).astype("<f4") / TILE_WIDTH

    i = np.arange(cells, dtype="<u4")
    a = i[:, None] * (cells + 1) + i[None, :]
    b, c = a + 1, a + cells + 1
    # +Y front faces for cells in the X/Z plane.
    indices = np.stack((a, c, b, b, c, c + 1), axis=-1).reshape(-1)
    return position, normal, uv.astype("<f4"), indices.astype("<u4")


def generate(folder: Path, cells: int, tiles: int, copies: int) -> dict:
    """Create a new fixture directory and return independently verified metadata."""
    _check_dimensions(cells, tiles, copies)
    folder = Path(folder)
    folder.mkdir()
    views, accessors, meshes = [], [], []
    with (folder / "scene.bin").open("xb") as stream:
        for tile in range(tiles):
            primitive = {"attributes": {}, "material": 0, "mode": 4}
            for layout, values in zip(ATTRIBUTES, _tile_attributes(cells, tile)):
                semantic, component, shape, _, target, _ = layout
                index = len(accessors)
                views.append(dict(buffer=0, byteOffset=stream.tell(), byteLength=values.nbytes, target=target))
                values.tofile(stream)
                accessor = dict(bufferView=index, byteOffset=0, componentType=component,
                                count=len(values), type=shape)
                if semantic == "POSITION":
                    accessor.update(min=values.min(axis=0).tolist(), max=values.max(axis=0).tolist())
                accessors.append(accessor)
                if semantic == "indices":
                    primitive["indices"] = index
                else:
                    primitive["attributes"][semantic] = index
            meshes.append(dict(name=f"Heightfield {tile}", primitives=[primitive]))
            # Release the previous tile's arrays before allocating another tile.
            del values
        byte_length = stream.tell()

    nodes = [dict(name=f"Heightfield {tile} copy {copy}", mesh=tile,
                  translation=_translation(tile, copy, tiles, copies))
             for copy in range(copies) for tile in range(tiles)]
    scene = dict(
        asset=dict(version="2.0", generator="RenderVerseX virtual geometry fixture"),
        scene=0, scenes=[dict(nodes=list(range(len(nodes))))],
        nodes=nodes, meshes=meshes, accessors=accessors, bufferViews=views,
        buffers=[dict(uri="scene.bin", byteLength=byte_length)],
        materials=[dict(name="Rock", pbrMetallicRoughness=dict(
            baseColorFactor=[0.44, 0.42, 0.38, 1.0], metallicFactor=0.0, roughnessFactor=0.88))],
        extras=dict(schema="RVX.VirtualGeometry.Heightfield.v1", seed=SEED,
                    cells=cells, tiles=tiles, copies=copies),
    )
    (folder / "scene.gltf").write_bytes(
        (json.dumps(scene, sort_keys=True, ensure_ascii=True, allow_nan=False, indent=2) + "\n").encode("ascii"))
    return validate(folder)


def _read_accessor(stream, scene, referenced, index, layout, count, cursor):
    semantic, component, shape, columns, target, dtype = layout
    require(type(index) is int and 0 <= index < len(scene["accessors"]) and index not in referenced,
            f"Invalid or reused {semantic} accessor")
    referenced.add(index)
    accessor = scene["accessors"][index]
    require(accessor == dict(bufferView=index, byteOffset=0, componentType=component,
                             count=count, type=shape, **{key: accessor[key] for key in ("min", "max")
                                                       if key in accessor and semantic == "POSITION"}),
            f"Invalid {semantic} accessor layout or count")
    extent = count * columns * np.dtype(dtype).itemsize
    view = scene["bufferViews"][index]
    require(view == dict(buffer=0, byteOffset=cursor, byteLength=extent, target=target)
            and cursor % 4 == 0 and cursor + extent <= scene["buffers"][0]["byteLength"],
            f"Invalid {semantic} buffer range")
    stream.seek(cursor)
    values = np.fromfile(stream, dtype=dtype, count=count * columns)
    require(values.size == count * columns, f"Truncated {semantic} buffer")
    return accessor, values.reshape(count, columns), cursor + extent


def _check_topology(triangles, cells):
    width = cells + 1
    a, b, c = triangles.T
    first = (b == a + width) & (c == a + 1)
    second = (b == a + width - 1) & (c == a + width)
    require(np.all(first | second), "Indices do not match fixture cells")
    row, column = divmod(a.astype(np.int64), width)
    column -= second
    require(np.all((column >= 0) & (column < cells) & (row < cells)),
            "Triangle references cells outside the grid")
    slots = 2 * (row * cells + column) + second
    require(np.all(np.bincount(slots, minlength=2 * cells**2) == 1),
            "Triangle coverage has missing or duplicate cells")


def _validate_geometry(folder, scene, cells, tiles):
    byte_length = (folder / "scene.bin").stat().st_size
    require(scene["buffers"] == [dict(uri="scene.bin", byteLength=byte_length)],
            "Binary length or buffer URI differs from the glTF")
    require(len(scene["meshes"]) == tiles and len(scene["accessors"]) == len(scene["bufferViews"]) == 4 * tiles,
            "Mesh or accessor count differs from the fixture")
    expected_vertices = (cells + 1)**2
    expected_indices = 6 * cells**2
    cursor = 0
    parts, position_hashes, referenced = [], set(), set()
    with (folder / "scene.bin").open("rb") as stream:
        for mesh in scene["meshes"]:
            require(len(mesh["primitives"]) == 1, "Expected one primitive per mesh")
            primitive = mesh["primitives"][0]
            attributes = primitive["attributes"]
            require(primitive["mode"] == 4 and primitive["material"] == 0
                    and set(attributes) == {"POSITION", "NORMAL", "TEXCOORD_0"},
                    "Unexpected mesh primitive")
            accessors = {**attributes, "indices": primitive["indices"]}
            values = []
            for layout in ATTRIBUTES:
                semantic = layout[0]
                count = expected_indices if semantic == "indices" else expected_vertices
                accessor, data, cursor = _read_accessor(stream, scene, referenced, accessors[semantic],
                                                        layout, count, cursor)
                if semantic == "POSITION":
                    bounds = [data.min(axis=0).tolist(), data.max(axis=0).tolist()]
                    require(np.isfinite(data).all() and bounds == [accessor.get("min"), accessor.get("max")],
                            "POSITION bounds differ from the binary")
                    x_min, _, z_min = bounds[0]
                    x_max, _, z_max = bounds[1]
                    require(x_min == z_min == 0 and x_max == z_max == TILE_WIDTH,
                            "POSITION footprint differs from the fixture")
                    position_hashes.add(sha256(data).hexdigest())
                values.append(data)
            positions, normals, uv, elements = values
            require(np.isfinite(normals).all() and np.all(normals[:, 1] > 0)
                    and np.allclose(np.linalg.norm(normals, axis=1), 1.0, atol=1e-6, rtol=0),
                    "Expected unit normals pointing up")
            require(np.isfinite(uv).all() and np.all((uv >= 0) & (uv <= 1)), "Invalid UV range")
            require(elements.max() < len(positions), "Index references a vertex outside the mesh")
            triangles = elements.reshape(-1, 3)
            a, b, c = (positions[triangles[:, slot], ::2] for slot in range(3))
            edge0, edge1 = b - a, c - a
            require(np.all(edge0[:, 1] * edge1[:, 0] - edge0[:, 0] * edge1[:, 1] > 0),
                    "Degenerate triangle or winding does not face +Y")
            _check_topology(triangles, cells)
            parts.append(dict(bounds=bounds, triangles=len(triangles), vertices=len(positions)))
            # Keep only decoded metadata across meshes.
            del values, positions, normals, uv, elements, triangles, a, b, c, edge0, edge1, data
    require(cursor == byte_length, "Unreferenced bytes in binary")
    require(len(position_hashes) == tiles, "Fixture source meshes must have distinct geometry")
    return parts, byte_length


def validate(folder: Path) -> dict:
    """Read source bytes and verify fixture shape, instances, counts and bounds."""
    folder = Path(folder)
    scene = json.loads((folder / "scene.gltf").read_bytes())
    extras = scene["extras"]
    require(extras["schema"] == "RVX.VirtualGeometry.Heightfield.v1" and extras["seed"] == SEED
            and scene["asset"]["version"] == "2.0", "Unexpected fixture version or seed")
    cells, tiles, copies = (extras[key] for key in ("cells", "tiles", "copies"))
    _check_dimensions(cells, tiles, copies)
    parts, byte_length = _validate_geometry(folder, scene, cells, tiles)
    nodes = scene["nodes"]
    require(len(nodes) == tiles * copies and scene["scene"] == 0
            and scene["scenes"] == [dict(nodes=list(range(len(nodes))))],
            "Unexpected scene node inventory")
    bounds = np.array([[np.inf] * 3, [-np.inf] * 3])
    expanded_triangles = 0
    for index, node in enumerate(nodes):
        copy, tile = divmod(index, tiles)
        require(set(node) == {"name", "mesh", "translation"} and type(node["mesh"]) is int and node["mesh"] == tile
                and node["translation"] == _translation(tile, copy, tiles, copies),
                "Unexpected mesh reference or instance transform")
        part = parts[node["mesh"]]
        expanded_triangles += part["triangles"]
        lower, upper = np.asarray(part["bounds"]) + np.asarray(node["translation"])
        bounds[0] = np.minimum(bounds[0], lower)
        bounds[1] = np.maximum(bounds[1], upper)
    hashes = {}
    for name in ("scene.gltf", "scene.bin"):
        with (folder / name).open("rb") as stream:
            hashes[name] = file_digest(stream, "sha256").hexdigest()
    return dict(cells=cells, tiles=tiles, copies=copies, seed=SEED,
                uniqueTriangles=sum(part["triangles"] for part in parts),
                expandedTriangles=expanded_triangles, vertices=sum(part["vertices"] for part in parts),
                bounds=bounds.tolist(), meshCount=len(parts), nodeCount=len(nodes),
                sourceBufferBytes=byte_length, sourceSha256=hashes)

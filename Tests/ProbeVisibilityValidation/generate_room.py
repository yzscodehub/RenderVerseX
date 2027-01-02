"""Build the pinned G2.1 room fixture from Wig42's authored model.

Attribution and license are in assets/models/grey-white-room/LICENSE.txt.
The G2R1 layout is little-endian. It stores a 4sIII header, then vertexCount
float32 xyz triples in triangle order, then caseCount records of float32
plane x, lamp x, clear mean and sampleCount analytic radiances. Plane x = -1
marks the open case. The analytic values are CPU validation references.
"""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[2]
ROOM_ASSETS = ROOT / "assets/models/grey-white-room"
MODEL = "living_room_extended.gltf"
BUFFER = "living_room.bin"
HEADER = struct.Struct("<4sIII")
POSITION = struct.Struct("<3f")
INDEX = struct.Struct("<H")
GRID_SIZE = 17
SAMPLE_COUNT = GRID_SIZE**2
IDENTITY_COLUMNS = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0]
OPAQUE_VERTEX_COUNT = 386199

sys.path.insert(0, str(ROOT / "Samples/RenderVerseSamples/Tools"))
import analyze_probe_grid as reference

# Not aligned with the 1 mm x-strips in the hardware wall integrator.
DIVIDERS = reference.ORIGINAL + reference.EXTRA + (0.9824, 1.01543, 1.07742, 1.12428)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def pinned_input(directory, name):
    data = (directory / name).read_bytes()
    require(hashlib.sha256(data).hexdigest() == reference.ASSETS[name],
            f"Room asset changed. Recheck the fixture calibration for {name}")
    return data


def lookup(items, index, label):
    require(type(index) is int and 0 <= index < len(items), f"Bad {label} index")
    return items[index]


def read_accessor(model, data, index, component, shape, layout):
    accessor = lookup(model["accessors"], index, "accessor")
    require(accessor["componentType"] == component and accessor["type"] == shape
            and not accessor.get("normalized", False) and "sparse" not in accessor,
            "Unexpected room accessor representation")
    view = lookup(model["bufferViews"], accessor["bufferView"], "buffer view")
    offset = view.get("byteOffset", 0)
    count = accessor["count"]
    stride = layout.size
    require(type(offset) is int and type(count) is int and offset >= 0 and count > 0
            and view["buffer"] == 0 and view.get("byteStride", stride) == stride
            and accessor.get("byteOffset", 0) == 0 and view["byteLength"] == count * stride
            and offset + count * stride <= len(data), "Out-of-bounds or nonpacked room accessor")
    return list(layout.iter_unpack(memoryview(data)[offset:offset + count * stride]))


def is_opaque(material):
    transmission = material.get("extensions", {}).get("KHR_materials_transmission", {})
    factor = transmission.get("transmissionFactor", 0)
    require(type(factor) in (float, int) and 0 <= factor <= 1, "Invalid transmission factor")
    return material.get("alphaMode", "OPAQUE") == "OPAQUE" and factor == 0


def opaque_meshes(model, data):
    # The hash-pinned asset has one identity root, 65 static mesh nodes, one
    # camera, and translation-only matrices on a few furniture instances.
    require(model["asset"]["version"] == "2.0" and not model.get("animations") and not model.get("skins")
            and model["buffers"] == [{"uri": BUFFER, "byteLength": len(data)}],
            "Unexpected room asset topology")
    scene = lookup(model["scenes"], model["scene"], "scene")
    require(scene["nodes"] == [66] and len(model["nodes"]) == 67
            and model["nodes"][66] == {"name": "living-room_root", "translation": [0, 0, 0],
                                      "children": list(range(66))}
            and set(model["nodes"][65]) == {"name", "camera", "matrix"},
            "Unexpected room node tree")
    for node_index, node in enumerate(model["nodes"][:65]):
        require(set(node) <= {"name", "mesh", "matrix"}, "Unexpected room mesh node transform")
        matrix = node.get("matrix", [*IDENTITY_COLUMNS, 0, 0, 0, 1])
        require(len(matrix) == 16 and matrix[:12] == IDENTITY_COLUMNS and matrix[15] == 1
                and all(math.isfinite(value) for value in matrix), "Invalid room node translation")
        mesh = lookup(model["meshes"], node["mesh"], "mesh")
        require(len(mesh["primitives"]) == 1, "Unexpected room primitive count")
        primitive, = mesh["primitives"]
        require(primitive.get("mode", 4) == 4 and not primitive.get("targets")
                and not primitive.get("extensions"), "Expected static room triangle list")
        material = lookup(model["materials"], primitive["material"], "material")
        if not is_opaque(material):
            continue
        positions = read_accessor(model, data, primitive["attributes"]["POSITION"], 5126, "VEC3", POSITION)
        indices = read_accessor(model, data, primitive["indices"], 5123, "SCALAR", INDEX)
        require(len(indices) % 3 == 0 and all(i < len(positions) for i, in indices),
                "Room triangle indices are invalid")
        dx, dy, dz = matrix[12:15]
        translated = [(x + dx, y + dy, z + dz) for x, y, z in positions]
        require(all(math.isfinite(value) for vertex in translated for value in vertex),
                "Nonfinite room position")
        yield node_index, translated, indices


def reference_cases():
    coordinates = range(-(GRID_SIZE // 2), GRID_SIZE // 2 + 1)
    cells = [(1.05 + i * 0.0075, -3.03 + j * 0.0075) for i in coordinates for j in coordinates]
    for plane in DIVIDERS:
        for lamp, clear_mean in reference.CLEAR_MEAN.items():
            samples = tuple(reference.wall_samples(lamp, plane, 48))
            values = [reference.radiance(x, reference.ROOM[1], z, lamp, plane, samples) for x, z in cells]
            require(len(values) == SAMPLE_COUNT and all(math.isfinite(v) and v >= 0 for v in values),
                    "Invalid analytic room radiance")
            if plane is None:
                weights = [1] + [4, 2] * 7 + [4, 1]
                area_mean = sum(wx * wz * values[i * GRID_SIZE + j]
                                for i, wx in enumerate(weights)
                                for j, wz in enumerate(weights)) / 48**2
                require(abs(area_mean - clear_mean) <= 2e-7, "Clear-room reference mismatch")
            yield (-1 if plane is None else plane, lamp, clear_mean, *values)


def write_fixture(output, directory=ROOM_ASSETS):
    model = json.loads(pinned_input(directory, MODEL))
    data = pinned_input(directory, BUFFER)
    vertices = bytearray()
    furniture = {}
    for node, positions, indices in opaque_meshes(model, data):
        for index, in indices:
            vertices.extend(POSITION.pack(*positions[index]))
        if node in (53, 62):
            furniture[node] = len(indices) // 3
    vertex_count = len(vertices) // POSITION.size
    require(vertex_count == OPAQUE_VERTEX_COUNT and furniture == {53: 2, 62: 1660},
            "Opaque room fixture lost required geometry")
    cases = list(reference_cases())
    require(len(cases) == 30, "Unexpected analytic case count")
    case_layout = struct.Struct(f"<{3 + SAMPLE_COUNT}f")

    output.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(dir=output.parent, prefix=f".{output.name}.", delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(HEADER.pack(b"G2R1", vertex_count, len(cases), SAMPLE_COUNT))
            stream.write(vertices)
            for case in cases:
                stream.write(case_layout.pack(*case))
        os.replace(temporary, output)
    finally:
        if temporary is not None and temporary.exists():
            temporary.unlink()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    arguments = parser.parse_args()
    try:
        write_fixture(arguments.output)
    except (ValueError, KeyError, OSError, struct.error) as error:
        parser.exit(1, f"{error}\n")

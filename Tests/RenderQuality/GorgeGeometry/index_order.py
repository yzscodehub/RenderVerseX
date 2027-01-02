"""Prepare an isolated original-order and Morton-order Gorge index buffer pair."""

import argparse
from collections import deque
from hashlib import sha256
import json
import mmap
from pathlib import Path

import numpy as np

import geometry_projection as projection


OUTPUT = projection.ROOT / "build/N0/order"
MESH_INDEX = 211
VERTICES = 80238
INDICES = 460416
BITS_PER_AXIS = 10
INDEX_DTYPE = np.dtype("<u4")
SOURCE_INDEX_SHA256 = "b3281d2e230602d3e150b3aedc6968660ae301ff0f6da18932fd077ada94847d"


def morton_permutation(positions, triangles):
    """Return source triangle ordinals sorted by centroid with stable ties."""
    if (positions.ndim != 2 or positions.shape[1] != 3 or not len(positions)
            or not np.isfinite(positions).all()):
        raise ValueError("Expected finite vertex positions with shape (n, 3)")
    if (triangles.ndim != 2 or triangles.shape[1] != 3 or not len(triangles)
            or not np.issubdtype(triangles.dtype, np.integer)
            or triangles.min() < 0 or triangles.max() >= len(positions)):
        raise ValueError("Expected in-range indexed triangles")
    centroid = positions[triangles].mean(axis=1, dtype=np.float64)
    span = np.ptp(centroid, axis=0)
    if not np.isfinite(centroid).all() or not np.isfinite(span).all():
        raise ValueError("Invalid centroid bounds")
    fraction = np.divide(centroid-centroid.min(0), span,
                         out=np.zeros_like(centroid), where=span > 0.)
    max_coordinate = (1 << BITS_PER_AXIS) - 1
    quantized = np.clip(fraction*max_coordinate, 0., max_coordinate).astype(INDEX_DTYPE)
    keys = np.zeros(len(triangles), dtype=INDEX_DTYPE)
    for axis in range(3):
        for bit in range(BITS_PER_AXIS):
            keys |= ((quantized[:, axis] >> bit) & 1) << (3*bit + axis)
    return np.argsort(keys, kind="stable")


def verify_order(original, reordered, permutation):
    if (permutation.shape != (len(original),) or
            not np.issubdtype(permutation.dtype, np.integer) or
            not np.array_equal(np.sort(permutation), np.arange(len(original)))):
        raise ValueError("Expected a bijective triangle permutation")
    # A row-wise check preserves corner order and duplicate triangle counts.
    if not np.array_equal(reordered, original[permutation]):
        raise ValueError("Reordered indices do not match the oriented source triplets")


def _fifo32(triangles):
    queue = deque()
    resident = set()
    misses = 0
    for vertex in triangles.ravel().tolist():
        if vertex in resident:
            continue
        if len(queue) == 32:
            resident.remove(queue.popleft())
        queue.append(vertex)
        resident.add(vertex)
        misses += 1
    return misses


def _metrics(triangles):
    shares_vertex = (triangles[1:, :, None] == triangles[:-1, None, :]).any(axis=(1, 2))
    return {
        "fifo32Misses": _fifo32(triangles),
        "adjacentPairs": len(shares_vertex),
        "adjacentPairsWithoutSharedVertex": int(np.count_nonzero(~shares_vertex)),
    }


def _load_wall(inputs):
    with Path(inputs["mesh"]).open("rb") as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as raw:
        if sha256(raw).hexdigest() != inputs["meshSha256"]:
            raise ValueError("Cooked mesh table changed after capture validation")
        mesh = projection._read_mesh(raw, MESH_INDEX)
        marker = b"RVX_MESH_211_INDEX_DATA_BEGIN"
        start = projection._locate(raw, b"RVX_MESH_211_BEGIN")
        index_marker = projection._locate(raw, marker, start)
        header = projection._fields(raw[start:index_marker])
        if (mesh.index_type != "UInt32" or len(mesh.positions) != VERTICES
                or mesh.triangles.size != INDICES or mesh.material_index != 11
                or header["mesh.211.subMesh.0.indexOffset"] != "0"
                or header["mesh.211.subMesh.0.baseVertex"] != "0"
                or int(header["mesh.211.indexDataSize"]) != INDICES*INDEX_DTYPE.itemsize):
            raise ValueError("Unexpected pinned mesh 211 stream layout")
        begin = projection._locate(raw, b"\n", index_marker) + 1
        original = raw[begin:begin + INDICES*INDEX_DTYPE.itemsize]
    if (sha256(original).hexdigest() != SOURCE_INDEX_SHA256
            or original != mesh.triangles.astype(INDEX_DTYPE).tobytes()):
        raise ValueError("Cooked mesh 211 original index digest differs")
    return mesh, original


def prepare_order(window: Path) -> tuple[dict[str, bytes], dict]:
    """Compute artifacts in memory after checking the real Hero capture pins."""
    capture = projection.analyze("hero", window)
    inputs = capture["inputs"]
    mesh, original = _load_wall(inputs)
    permutation = morton_permutation(mesh.positions, mesh.triangles)
    ordered = mesh.triangles[permutation]
    verify_order(mesh.triangles, ordered, permutation)
    binaries = {
        "original.bin": original,
        "morton.bin": ordered.astype(INDEX_DTYPE).tobytes(),
        "permutation.bin": permutation.astype(INDEX_DTYPE).tobytes(),
    }
    return binaries, {
        "schema": "RVX.GorgeGeometry.IndexOrder.v1",
        "passed": True,
        "modelAssetId": projection.MODEL_ID,
        "meshIndex": MESH_INDEX,
        "submeshIndex": 0,
        "vertexCount": VERTICES,
        "indexType": "UInt32",
        "indexCount": INDICES,
        "triangleCount": len(mesh.triangles),
        "encoding": "Raw little-endian UInt32. Each permutation ordinal identifies a source triangle.",
        "order": "Stable Morton ordering of float64 triangle centroids on a 10-bit grid per axis.",
        "inputs": inputs,
        "files": {name: sha256(value).hexdigest() for name, value in binaries.items()},
        "byteCounts": {name: len(value) for name, value in binaries.items()},
        "cpuEstimate": {
            "model": "FIFO with 32 index entries. Not a hardware invocation or timing measurement.",
            "original": _metrics(mesh.triangles),
            "morton": _metrics(ordered),
        },
    }


def _publish(directory, binaries, receipt):
    report = (json.dumps(receipt, indent=2, allow_nan=False) + "\n").encode("utf8")
    # Claim a fresh destination and publish the completion marker last.
    # An interrupted publication must never overwrite an earlier result.
    directory.mkdir(exist_ok=False)
    for name, content in (*binaries.items(), ("result.json", report)):
        with (directory/name).open("xb") as output:
            output.write(content)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subcommands = parser.add_subparsers(dest="operation", required=True)
    order = subcommands.add_parser("order")
    order.add_argument("--window", required=True, type=Path)
    options = parser.parse_args()
    binaries, receipt = prepare_order(options.window)
    _publish(OUTPUT, binaries, receipt)


if __name__ == "__main__":
    main()

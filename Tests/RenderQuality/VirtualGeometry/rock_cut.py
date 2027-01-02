"""Build index-only, independently replaceable Gorge rock groups from pinned data."""

import argparse
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import struct
import sys

import numpy as np

import gorge
from cooked import require
from stage import ROOT, digest, save

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "GorgeGeometry/LOD"))
import lod_generate as lod


COMPANION = gorge.HOME / "gorge-128/geometry.rvvg"
COLLAPSES = ROOT / "build/N0/lod-data/result.json"
COMPANION_SHA256 = "37fd6632fb351f4aa1dea147707ae76079adaf23493d89e540fd9de53f8f09b5"
COLLAPSES_SHA256 = "33902022f2ec99fd7d8b27138793f7a918ef35a7a74edf347f34985704520a0c"
LEAF_SIZE = 128
LEAVES_PER_GROUP = 16
LEVELS = ("fine.bin", "coarse.bin")
MESH_PINS = {
    211: (80238, 153472, 11,
          "3d710e882eef96a35557b5456ae5ad658b49570b8e17c2235bb53b5f7f6edf66",
          "b3281d2e230602d3e150b3aedc6968660ae301ff0f6da18932fd077ada94847d"),
    212: (11106, 20174, 12,
          "8cbd8bc36b10e2ed8d8b9abd243a5a77e56997ce2db921aebef1030f9ae4bc63",
          "bdd2822052f2f256c27418f72fc88087dd5e625df22b197f5d39c5423abcab83"),
}


@dataclass(frozen=True)
class Group:
    """Original ordinals and optional replacement streams using the original VB."""

    ordinals: np.ndarray
    fine: np.ndarray | None = None
    coarse: np.ndarray | None = None
    fine_error: float = 0.0
    coarse_error: float = 0.0
    fine_pairs: np.ndarray | None = None
    coarse_pairs: np.ndarray | None = None


def pinned_file(path, expected):
    data = path.read_bytes()
    require(hashlib.sha256(data).hexdigest() == expected, f"Unpinned input: {path}")
    return data


def streams(meshes):
    require(set(meshes) == set(MESH_PINS), "Expected both source rocks")
    for index, mesh in meshes.items():
        verts, faces, material, vertices_hash, indices_hash = MESH_PINS[index]
        require(mesh.index == index and mesh.material_index == material and mesh.index_type == "UInt32" and
                mesh.positions.shape == (verts, 3) and mesh.triangles.shape == (faces, 3) and
                mesh.triangles.dtype.kind in "iu" and mesh.triangles.min() >= 0 and mesh.triangles.max() < verts,
                f"Unexpected source mesh {index} layout")
        require(hashlib.sha256(mesh.positions.astype("<f4").tobytes()).hexdigest() == vertices_hash and
                hashlib.sha256(mesh.triangles.astype("<u4").tobytes()).hexdigest() == indices_hash and
                np.array_equal(mesh.positions, mesh.positions.astype("<f4")),
                f"Source mesh {index} vertex or index hash changed")


def leaf_groups(meshes, data):
    require(len(data) >= 96 and data[:8] == b"RVXVGEO\0", "Invalid V1 companion")
    version, flags, leaf_size, leaves, triangles, reserved = struct.unpack_from("<6I", data, 8)
    require((version, flags, leaf_size, reserved) == (1, 0, LEAF_SIZE, 0) and
            data[32:64].hex() == gorge.SOURCE and len(data) == 96 + 44*leaves + 4*triangles and
            hashlib.sha256(memoryview(data)[:-32]).digest() == data[-32:], "Wrong V1 companion identity")
    table = np.frombuffer(data, "<u4", leaves * 11, 64).reshape(leaves, 11)
    source = np.frombuffer(data, "<u4", triangles, 64 + leaves * 44)
    require(np.all((table[:, 4] > 0) & (table[:, 4] <= LEAF_SIZE)) and
            np.array_equal(np.cumsum(table[:, 4], dtype=np.uint64),
                           table[:, 3].astype(np.uint64) + table[:, 4]) and
            int(table[:, 4].sum()) == triangles, "Gaps or overlaps in V1 leaf intervals")
    result = {}
    for index, mesh in meshes.items():
        part = table[table[:, 0] == index]
        require(len(part) > 0 and np.all(part[:, 1] == 0) and np.all(part[:, 2] == mesh.material_index) and
                np.all(part[:-1, 4] == LEAF_SIZE) and
                np.array_equal(part[:, 3].astype(np.uint64),
                               int(part[0, 3]) + np.arange(len(part), dtype=np.uint64) * LEAF_SIZE),
                f"Unexpected leaf grouping for {index}")
        count = len(mesh.triangles)
        start = int(part[0, 3])
        original = source[start:start + count]
        require(int(part[:, 4].sum()) == count and np.array_equal(np.sort(original), np.arange(count)),
                f"Leaf ordinals do not partition mesh {index}")
        groups = []
        for first in range(0, len(part), LEAVES_PER_GROUP):
            window = part[first:first + LEAVES_PER_GROUP]
            offset, size = int(window[0, 3]), int(window[:, 4].sum())
            groups.append(source[offset:offset + size].copy())
        require(np.array_equal(np.concatenate(groups), original), "Incomplete group inventory")
        result[index] = groups
    return result


def topology_check(before, positions, after, mapping):
    after_topology = lod._topology(positions, after)
    lod._check_topology_change(before, after_topology, mapping)
    return after_topology


def directed_boundary(triangles):
    """Sorted directed boundary, retaining vertex IDs and winding."""
    edges = triangles[:, [0, 1, 1, 2, 2, 0]].reshape(-1, 2)
    _, inverse, counts = np.unique(np.sort(edges, axis=1), axis=0,
                                   return_inverse=True, return_counts=True)
    boundary = edges[counts[inverse.ravel()] == 1]
    return boundary[np.lexsort((boundary[:, 1], boundary[:, 0]))]


def segment_survives(dying, survivors):
    if not len(dying):
        return
    edges = {tuple(edge) for edge in np.sort(survivors[:, [0, 1, 1, 2, 2, 0]]
                                             .reshape(-1, 2), axis=1)}
    for face in dying:
        segment = tuple(np.unique(face))
        require(len(segment) == 2 and segment in edges, "Collapsed face has no surviving segment")


def upper_error(positions, pairs):
    # Frozen source float32 positions are exact inputs to float64 here.
    # The margin covers delta, multiplication, summation and square-root rounding.
    if not len(pairs):
        return 0.0
    deltas = positions[pairs[:, 0]].astype(np.float64) - positions[pairs[:, 1]].astype(np.float64)
    error = float(np.linalg.norm(deltas, axis=1).max())
    return np.nextafter(error * (1.0 + 16 * np.finfo(np.float64).eps), np.inf).item()


def collapse_level(mesh, ordinals, pairs, owners, locked, topo, crease_faces, welded):
    positions, triangles = mesh.positions, mesh.triangles
    require(pairs.ndim == 2 and pairs.shape[1] == 2 and pairs.dtype.kind in "iu" and
            len(pairs) > 0 and pairs.min() >= 0 and pairs.max() < len(positions) and
            len(np.unique(pairs)) == 2 * len(pairs), "Invalid or repeated collapse endpoints")
    require(np.all(~locked[pairs]), "Archived collapse touches protected source attributes")
    eligible = (owners[pairs[:, 0]] >= 0) & (owners[pairs[:, 0]] == owners[pairs[:, 1]])
    pairs = pairs[eligible]
    require(len(pairs) > 0, "No interior contractions for this cut")
    moved = np.zeros(len(positions), dtype=bool)
    mapping = np.arange(len(positions))
    for keep, remove in pairs:
        shared = topo.neighbors[keep] & topo.neighbors[remove]
        footprint = list(topo.neighbors[keep] | topo.neighbors[remove] | {keep, remove})
        require(len(shared) == 2 and not moved[footprint].any(), "Intersecting or invalid contraction links")
        moved[footprint] = True
        mapping[remove] = keep
    remapped = mapping[triangles]
    dead = np.any(remapped == remapped[:, [1, 2, 0]], axis=1)
    require(int(dead.sum()) == 2 * len(pairs) and
            np.array_equal(remapped[crease_faces], triangles[crease_faces]), "Incorrect deleted or crease faces")
    checked = topology_check(topo, positions, remapped[~dead], mapping)
    points, local_ids, original = welded
    welded_map = np.arange(len(points))
    welded_map[local_ids[pairs[:, 1]]] = local_ids[pairs[:, 0]]
    topology_check(original, points, local_ids[remapped[~dead]], welded_map)
    changed = np.any(remapped[~dead] != triangles[~dead], axis=1)
    face_cosine = np.sum(topo.face_normals[~dead][changed] * checked.face_normals[changed], axis=1)
    require(np.all(face_cosine >= lod.MIN_FACE_COSINE), "Collapsed face orientation changed")
    by_group = []
    for group, source in enumerate(ordinals):
        emitted = remapped[source[~dead[source]]]
        require(len(emitted) > 0 and
                np.array_equal(directed_boundary(triangles[source]), directed_boundary(emitted)),
                f"Changed group boundary: {group}")
        # Matched barycentric points move by at most the largest endpoint
        # displacement. Deleted faces need a surviving segment as their image.
        segment_survives(remapped[source[dead[source]]], emitted)
        local = pairs[owners[pairs[:, 0]] == group]
        error = upper_error(positions, local)
        by_group.append((emitted.astype("<u4"), error, local.astype("<u4")))
    return by_group


def build(meshes) -> dict[int, list[Group]]:
    streams(meshes)
    ordinals = leaf_groups(meshes, pinned_file(COMPANION, COMPANION_SHA256))
    artifact = json.loads(pinned_file(COLLAPSES, COLLAPSES_SHA256))
    require(artifact["passed"] is True and artifact["meshIndex"] == 211 and
            artifact["inputs"]["meshSha256"] == gorge.SOURCE and
            artifact["originalIndexSha256"] == MESH_PINS[211][-1], "Wrong archived collapse provenance")
    mesh = meshes[211]
    groups = ordinals[211]
    positions, triangles = mesh.positions, mesh.triangles
    topo = lod._topology(positions, triangles)
    locked, creases, _ = lod._locks(positions, triangles, topo)
    points, local_ids = np.unique(positions, axis=0, return_inverse=True)
    local_ids = local_ids.ravel()
    welded = points, local_ids, lod._topology(points, local_ids[triangles])
    owners = np.full(len(positions), -1, dtype=np.int32)
    for i, source in enumerate(groups):
        vertices = np.unique(triangles[source])
        owners[vertices] = np.where(owners[vertices] == -1, i, -2)
    fine_pairs, coarse_pairs = (np.asarray(artifact["quality"][name]["sourceVertexCollapses"]) for name in LEVELS)
    require(np.array_equal(coarse_pairs[:len(fine_pairs)], fine_pairs), "Collapse levels do not share a prefix")
    fine, coarse = (collapse_level(mesh, groups, pairs, owners, locked, topo, creases, welded)
                    for pairs in (fine_pairs, coarse_pairs))

    result = {211: [], 212: [Group(group) for group in ordinals[212]]}
    for source, (middle, fine_error, inner), (root, coarse_error, outer) in zip(groups, fine, coarse, strict=True):
        require(len(root) <= len(middle) <= len(source) and fine_error <= coarse_error, "Nonmonotone cut")
        result[211].append(Group(source, middle, root, fine_error, coarse_error, inner, outer))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    output = args.output.absolute()
    require(output.parent.resolve(strict=True) == output.parent and
            output.parent.is_relative_to(gorge.HOME) and output.suffix == ".json" and
            not output.exists() and not output.is_symlink(), "Expected a fresh build/DXRecovery JSON file")
    meshes, _, _, _ = gorge.inputs()
    model = build(meshes)
    rows = {}
    for index, groups in model.items():
        levels = []
        for name in ("original", "fine", "coarse"):
            if name != "original" and groups[0].fine is None:
                break
            count = 0
            error = 0.0
            fingerprint = hashlib.sha256()
            for group in groups:
                if name == "original":
                    indices = meshes[index].triangles[group.ordinals]
                else:
                    indices = getattr(group, name)
                    error = max(error, getattr(group, name+"_error"))
                fingerprint.update(struct.pack("<I", len(indices)))
                fingerprint.update(indices.astype("<u4").tobytes())
                count += len(indices)
            levels.append(dict(name=name, triangles=count, maxLocalErrorMeters=error,
                               framedIndexSha256=fingerprint.hexdigest()))
        rows[str(index)] = dict(groups=len(groups), levels=levels, material=meshes[index].material_index)
    save(output, dict(schema="RVX.Gorge.RockCut.v1", meshes=rows, leafSize=LEAF_SIZE,
                      leavesPerGroup=LEAVES_PER_GROUP, source=gorge.SOURCE,
                      sidecar=COMPANION_SHA256, collapseArchive=COLLAPSES_SHA256, tool=digest(Path(__file__)),
                      immutability="Index-only. 212 retains its original nonmanifold indexed mesh."))
    print(json.dumps(rows, indent=2))


if __name__ == "__main__":
    main()

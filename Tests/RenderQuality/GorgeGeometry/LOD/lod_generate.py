"""Build two protected Gorge mesh 211 index-only LOD candidates."""

import argparse
from dataclasses import dataclass
from hashlib import sha256
from itertools import chain
import json
import mmap
from pathlib import Path
import sys

import numpy as np

sys.path.insert(0, str(Path.cwd()/"Tests/RenderQuality/GorgeGeometry"))
import geometry_projection as projection
import index_order


OUTPUT = projection.ROOT/"build/N0/lod-data"
MESH_INDEX = 211
CREATES_CREASE_AT = np.cos(np.radians(45.))
MIN_FACE_COSINE = np.cos(np.radians(30.))
MIN_VERTEX_COSINE = np.cos(np.radians(15.))
MIN_AREA_RATIO = .25
MAX_EDGE_METERS = .040
MAX_UV_TEXELS = 8.
UV_TEXEL_SCALE = 2048
BARYCENTRIC_DIVISIONS = 5
ERROR_LIMITS = {"fine.bin": .004, "coarse.bin": .008}
BARYCENTRICS = np.array([
    (i, j, BARYCENTRIC_DIVISIONS-i-j)
    for i in range(BARYCENTRIC_DIVISIONS+1)
    for j in range(BARYCENTRIC_DIVISIONS+1-i)
], dtype=np.float64) / BARYCENTRIC_DIVISIONS


@dataclass
class Topology:
    edges: np.ndarray
    boundary: np.ndarray
    paired_edges: np.ndarray
    paired_faces: np.ndarray
    neighbors: list
    incident: list
    components: np.ndarray
    face_normals: np.ndarray
    face_double_area: np.ndarray

    def summary(self):
        vertices = int(np.count_nonzero(self.components >= 0))
        return {
            "usedVertices": vertices,
            "edges": len(self.edges),
            "boundaryEdges": len(self.boundary),
            "components": len(np.unique(self.components[self.components >= 0])),
            "eulerCharacteristic": vertices-len(self.edges)+len(self.face_normals),
        }


def _topology(positions, triangles):
    if (positions.ndim != 2 or positions.shape[1] != 3 or not np.isfinite(positions).all()
            or triangles.ndim != 2 or triangles.shape[1] != 3 or not len(triangles)
            or triangles.dtype.kind not in "iu" or triangles.min() < 0 or triangles.max() >= len(positions)):
        raise ValueError("Invalid indexed triangle input")
    sorted_triangles = np.sort(triangles, axis=1)
    if np.any(np.diff(sorted_triangles, axis=1) == 0):
        raise ValueError("Triangle repeats a vertex")
    if len(np.unique(sorted_triangles, axis=0)) != len(triangles):
        raise ValueError("Duplicate triangle")
    points = positions[triangles]
    normal = np.cross(points[:, 1]-points[:, 0], points[:, 2]-points[:, 0])
    area = np.linalg.norm(normal, axis=1)
    if not np.isfinite(area).all() or np.any(area <= 1.e-10):
        raise ValueError("Degenerate triangle area")
    oriented = triangles[:, [0, 1, 1, 2, 2, 0]].reshape(-1, 2)
    edges, inverse, counts = np.unique(np.sort(oriented, axis=1), axis=0,
                                       return_inverse=True, return_counts=True)
    inverse = inverse.reshape(-1)
    pair = counts == 2
    forward = np.bincount(inverse, weights=oriented[:, 0] < oriented[:, 1], minlength=len(edges))
    if np.any(counts > 2):
        raise ValueError("Nonmanifold edge")
    if np.any(pair & (forward != 1)):
        raise ValueError("Inconsistent edge winding")
    edge_order = np.argsort(inverse, kind="stable")
    paired_faces = edge_order[np.cumsum(counts)[pair, None]-[2, 1]] // 3
    neighbors = [set() for _ in positions]
    for a, b in edges.tolist():
        neighbors[a].add(b)
        neighbors[b].add(a)
    incident = [[] for _ in positions]
    faces = triangles.tolist()
    for i, (a, b, c) in enumerate(faces):
        incident[a].append((i, b, c))
        incident[b].append((i, c, a))
        incident[c].append((i, a, b))
    components = np.full(len(positions), -1, dtype=np.intp)
    for vertex, adjacent in enumerate(incident):
        if not adjacent:
            continue
        # An incident fan is valid only when its link is a single path or cycle.
        link = {n: set() for n in neighbors[vertex]}
        for _, a, b in adjacent:
            link[a].add(b)
            link[b].add(a)
        degrees = [len(nodes) for nodes in link.values()]
        seen = set()
        pending = [next(iter(link))]
        while pending:
            n = pending.pop()
            if n not in seen:
                seen.add(n)
                pending.extend(link[n]-seen)
        if len(seen) != len(link) or max(degrees) > 2 or degrees.count(1) not in (0, 2):
            raise ValueError("Nonmanifold vertex fan")
        if components[vertex] < 0:
            pending = [vertex]
            components[vertex] = vertex
            while pending:
                for other in neighbors[pending.pop()]:
                    if components[other] < 0:
                        components[other] = vertex
                        pending.append(other)
    return Topology(edges, edges[counts == 1], edges[pair], paired_faces, neighbors,
                    [[item[0] for item in row] for row in incident], components, normal/area[:, None], area)


def _locks(positions, triangles, topo):
    _, group, repeats = np.unique(positions, axis=0, return_inverse=True, return_counts=True)
    seam = repeats[group.reshape(-1)] > 1
    border = seam.copy()
    border[topo.boundary.ravel()] = True
    ring = border.copy()
    ring[topo.edges[np.any(border[topo.edges], axis=1)].ravel()] = True
    first, second = topo.paired_faces.T
    crease = np.sum(topo.face_normals[first]*topo.face_normals[second], axis=1) < CREATES_CREASE_AT
    # Freeze both original faces incident to each crease edge.
    crease_faces = np.unique(topo.paired_faces[crease])
    locked = ring.copy()
    locked[triangles[crease_faces].ravel()] = True
    return locked, crease_faces, {
        "coincidentPositionVertices": int(seam.sum()),
        "boundaryOrCoincidentVertices": int(border.sum()),
        "boundaryOneRingVertices": int(ring.sum()),
        "creaseEdges": int(crease.sum()),
        "creaseFaces": len(crease_faces),
        "lockedVertices": int(locked.sum()),
    }


def _point_distances(points, triangles):
    a, b, c = triangles.transpose(1, 0, 2)
    u, v = b-a, c-a
    p = points[:, None, :]-a
    uu, uv, vv = np.sum(u*u, axis=1), np.sum(u*v, axis=1), np.sum(v*v, axis=1)
    pu, pv = np.sum(p*u, axis=2), np.sum(p*v, axis=2)
    weight_u = (pu*vv-pv*uv)/(uu*vv-uv*uv)
    weight_v = (pv*uu-pu*uv)/(uu*vv-uv*uv)
    normal = np.cross(u, v)
    plane_sq = np.sum(p*normal, axis=2)**2/np.sum(normal*normal, axis=1)
    inside = (weight_u >= 0.) & (weight_v >= 0.) & (weight_u+weight_v <= 1.)
    distance_sq = np.where(inside, plane_sq, np.inf)
    for i in range(3):
        start = triangles[:, i]
        edge = triangles[:, (i+1)%3]-start
        gap = points[:, None, :]-start
        fraction = np.clip(np.sum(gap*edge, axis=2)/np.sum(edge*edge, axis=1), 0., 1.)
        distance_sq = np.minimum(distance_sq, np.sum((gap-edge*fraction[:, :, None])**2, axis=2))
    return np.sqrt(distance_sq.min(axis=1))


def _patch_error(before, after):
    to_points = lambda mesh: (BARYCENTRICS @ mesh).reshape(-1, 3)
    return float(max(_point_distances(to_points(before), after).max(),
                     _point_distances(to_points(after), before).max()))


@dataclass(frozen=True)
class Candidate:
    keep: int
    remove: int
    patch_error: float
    face_cosine: float
    uv_texels: float
    edge_length: float
    footprint: tuple

    def key(self):
        return (self.patch_error, -self.face_cosine, self.uv_texels, self.edge_length, self.keep, self.remove)


def _uv_valid(before, after):
    # Similar endpoint UVs can still invert a narrow texture-space triangle.
    def signed_area(t):
        u, v = t[:, 1]-t[:, 0], t[:, 2]-t[:, 0]
        return u[:, 0]*v[:, 1] - u[:, 1]*v[:, 0]
    old, new = signed_area(before), signed_area(after)
    return bool(np.all((old*new > 0) & (np.abs(new) >= MIN_AREA_RATIO*np.abs(old))))


def _candidates(positions, triangles, vertex_normals, uv, tangent, topo, locked):
    a, b = topo.paired_edges.T
    edge_lengths = np.linalg.norm(positions[a]-positions[b], axis=1)
    uv_texels = np.abs(uv[a]-uv[b]).max(axis=1)*UV_TEXEL_SCALE
    vertex_cos = np.sum(vertex_normals[a]*vertex_normals[b], axis=1)
    allowed = (~locked[a] & ~locked[b] & (edge_lengths <= MAX_EDGE_METERS)
               & (uv_texels <= MAX_UV_TEXELS) & (vertex_cos >= MIN_VERTEX_COSINE)
               & (tangent[a, 3] == tangent[b, 3]))
    result = []
    for index in np.flatnonzero(allowed):
        x, y = int(a[index]), int(b[index])
        edge_faces = triangles[topo.paired_faces[index]].ravel()
        if topo.neighbors[x] & topo.neighbors[y] != set(edge_faces)-{x, y}:
            continue
        frame = np.union1d(topo.incident[x], topo.incident[y])
        original = triangles[frame]
        footprint = tuple(sorted((topo.neighbors[x] | topo.neighbors[y]) | {x, y}))
        choices = []
        for keep, remove in ((x, y), (y, x)):
            shared = np.any(original == keep, axis=1) & np.any(original == remove, axis=1)
            changed = ~shared & np.any(original == remove, axis=1)
            remap = np.where(original == remove, keep, original)[~shared]
            # Reject the tetrahedral-link case that would duplicate a triangle.
            if shared.sum() != 2 or len(np.unique(np.sort(remap, axis=1), axis=0)) != len(remap):
                continue
            after = positions[remap]
            updated = after[changed[~shared]]
            new = np.cross(updated[:, 1]-updated[:, 0], updated[:, 2]-updated[:, 0])
            area = np.linalg.norm(new, axis=1)
            if not len(area) or np.any(area < MIN_AREA_RATIO*topo.face_double_area[frame[changed]]):
                continue
            cosine = np.sum(topo.face_normals[frame[changed]]*new, axis=1)/area
            if np.any(cosine < MIN_FACE_COSINE) or not _uv_valid(
                    uv[original[changed]], uv[remap[changed[~shared]]]):
                continue
            error = _patch_error(positions[original], after)
            if error <= max(ERROR_LIMITS.values()):
                choices.append(Candidate(keep, remove, error, float(cosine.min()), float(uv_texels[index]),
                                         float(edge_lengths[index]), footprint))
        if choices:
            result.append(min(choices, key=Candidate.key))
    return sorted(result, key=Candidate.key)


def _check_topology_change(topo, replacement, mapping):
    before, after = topo.summary(), replacement.summary()
    if not np.array_equal(topo.boundary, replacement.boundary):
        raise ValueError("Open boundary changed")
    mapped_components = replacement.components[mapping[topo.components >= 0]]
    same = np.unique(np.column_stack((topo.components[topo.components >= 0], mapped_components)), axis=0)
    if (np.any(mapped_components < 0) or len(same) != before["components"]
            or before["components"] != after["components"]
            or before["eulerCharacteristic"] != after["eulerCharacteristic"]):
        raise ValueError("Collapse merged, split or removed a connected component")
    return after


def _rebuild(positions, triangles, topo, locked, crease_faces, selected):
    mapping = np.arange(len(positions))
    used = np.zeros(len(positions), dtype=bool)
    for candidate in selected:
        a, b = candidate.keep, candidate.remove
        footprint = list(candidate.footprint)
        if a == b or locked[a] or locked[b] or used[footprint].any():
            raise ValueError("Collapse crosses a protected or previously edited one-ring")
        used[footprint] = True
        mapping[b] = a
    remap = mapping[triangles]
    gone = np.any(np.diff(np.sort(remap, axis=1), axis=1) == 0, axis=1)
    if int(gone.sum()) != 2*len(selected) or not np.array_equal(remap[crease_faces], triangles[crease_faces]):
        raise ValueError("Unexpected deleted faces or modified crease")
    kept = remap[~gone]
    replacement = _topology(positions, kept)
    after = _check_topology_change(topo, replacement, mapping)
    normal_dot = np.sum(topo.face_normals[~gone]*replacement.face_normals, axis=1)
    if np.any(normal_dot < MIN_FACE_COSINE):
        raise ValueError("Final triangle winding or orientation changed")
    return kept, after


def simplify(positions, triangles, normals, uv, tangent):
    topo = _topology(positions, triangles)
    length = np.linalg.norm(normals, axis=1)
    if (normals.shape != positions.shape or uv.shape != (len(positions), 2)
            or tangent.shape != (len(positions), 4)
            or not all(np.isfinite(a).all() for a in (normals, uv, tangent))
            or np.any(length <= 0.) or not np.all(np.abs(tangent[:, 3]) == 1.)):
        raise ValueError("Invalid cooked vertex attributes")
    position_vertices, position_index = np.unique(positions, axis=0, return_inverse=True)
    position_index = position_index.reshape(-1)
    original_position_topology = _topology(position_vertices, position_index[triangles])
    locked, crease_faces, locks = _locks(positions, triangles, topo)
    candidates = _candidates(positions, triangles, normals/length[:, None], uv, tangent, topo, locked)
    used = np.zeros(len(positions), dtype=bool)
    selected = []
    variants = {}
    for name, cap in ERROR_LIMITS.items():
        prior = len(selected)
        for item in candidates:
            if item.patch_error > cap:
                break
            footprint = list(item.footprint)
            if not used[footprint].any():
                used[footprint] = True
                selected.append(item)
        if len(selected) == prior:
            raise ValueError(f"The geometric error gate produced no new contractions for {name}")
        lod, summary = _rebuild(positions, triangles, topo, locked, crease_faces, selected)
        position_mapping = np.arange(len(position_vertices))
        for item in selected:
            position_mapping[position_index[item.remove]] = position_index[item.keep]
        lod_position_topology = _topology(position_vertices, position_index[lod])
        position_summary = _check_topology_change(original_position_topology, lod_position_topology, position_mapping)
        variants[name] = (lod, {
            "topology": summary,
            "positionTopology": position_summary,
            "collapseCount": len(selected),
            "sampledPatchErrorLimitMeters": cap,
            "sampledPatchErrorMaxMeters": max(c.patch_error for c in selected),
            "sampledPatchErrorP95Meters": float(np.quantile([c.patch_error for c in selected], .95)),
            "maxEndpointMovementMeters": max(c.edge_length for c in selected),
            "maxEndpointUvTexels": max(c.uv_texels for c in selected),
            "minimumRetainedFaceCosine": min(c.face_cosine for c in selected),
            "sourceVertexCollapses": [[c.keep, c.remove] for c in selected],
        })
    return variants, {
        "topology": topo.summary(),
        "positionTopology": original_position_topology.summary(),
        "locks": locks,
        "legalCandidates": len(candidates),
    }


def _attributes(inputs):
    with Path(inputs["mesh"]).open("rb") as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as raw:
        if sha256(raw).hexdigest() != inputs["meshSha256"]:
            raise ValueError("Cooked vertex attributes changed after capture validation")
        begin = projection._locate(raw, b"RVX_MESH_211_BEGIN")
        end = projection._locate(raw, b"RVX_MESH_211_INDEX_DATA_BEGIN", begin)
        fields = projection._fields(raw[begin:end])
        attrs = {}
        for index in range(int(fields["mesh.211.attributeCount"])):
            key = f"mesh.211.attribute.{index}."
            name = fields[key+"name"]
            size = int(fields[key+"components"])
            if fields[key+"type"] != "Float" or int(fields[key+"byteSize"]) != 4*size*index_order.VERTICES:
                raise ValueError("Unexpected cooked vertex attribute format")
            marker = f"RVX_MESH_211_ATTRIBUTE_{index}_DATA_BEGIN name={name}".encode()
            at = projection._locate(raw, b"\n", projection._locate(raw, marker, end))+1
            attrs[name] = np.frombuffer(raw, "<f4", size*index_order.VERTICES, at).astype(np.float64).reshape(-1, size)
    return attrs


def prepare(window):
    capture = projection.analyze("hero", window)
    inputs = capture["inputs"]
    mesh, original = index_order._load_wall(inputs)
    attrs = _attributes(inputs)
    variants, source = simplify(mesh.positions, mesh.triangles, attrs["normal"], attrs["uv"], attrs["tangent"])
    binaries = {"original.bin": original}
    counts = {"original.bin": len(mesh.triangles)}
    quality = {}
    for name, (triangles, evidence) in variants.items():
        binaries[name] = triangles.astype(index_order.INDEX_DTYPE).tobytes()
        counts[name] = len(triangles)
        quality[name] = evidence
    return binaries, {
        "schema": "RVX.GorgeGeometry.LodData.v1",
        "passed": True,
        "modelAssetId": projection.MODEL_ID,
        "meshIndex": MESH_INDEX,
        "submeshIndex": 0,
        "vertexCount": len(mesh.positions),
        "indexType": "UInt32",
        "originalIndexSha256": sha256(original).hexdigest(),
        "generatorSha256": sha256(Path(__file__).read_bytes()).hexdigest(),
        "inputs": inputs,
        "files": {name: sha256(value).hexdigest() for name, value in binaries.items()},
        "byteCounts": {name: len(value) for name, value in binaries.items()},
        "triangleCounts": counts,
        "source": source,
        "constraints": {
            "maximumEndpointMovementMeters": MAX_EDGE_METERS,
            "maximumEndpointUvTexels": MAX_UV_TEXELS,
            "uvTexelScale": UV_TEXEL_SCALE,
            "maximumEndpointNormalAngleDegrees": 15,
            "maximumRetainedFaceNormalAngleDegrees": 30,
            "minimumRetainedFaceAreaRatio": MIN_AREA_RATIO,
            "creaseAngleDegrees": 45,
        },
        "quality": quality,
        "errorMethod": "Bidirectional nearest-triangle distance on each changed one-ring. "
                       "Barycentric samples do not certify continuous surface or screen error.",
        "barycentricDivisions": BARYCENTRIC_DIVISIONS,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(required=True)
    command = commands.add_parser("lod-data")
    command.add_argument("--window", required=True, type=Path)
    args = parser.parse_args()
    binaries, receipt = prepare(args.window)
    index_order._publish(OUTPUT, binaries, receipt)


if __name__ == "__main__":
    main()

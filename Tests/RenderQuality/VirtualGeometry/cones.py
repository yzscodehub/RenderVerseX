"""Measure single-sided normal cone rejection on audited virtual geometry.

The apex lies behind every oriented face plane in an eligible leaf. If a
camera direction from that apex is behind the entire normal cone, it is
also behind every face plane. A separate triangle test checks that claim.
"""

import argparse
from collections import Counter
import json
from pathlib import Path
import sys

import numpy as np

ROOT = Path(__file__).resolve().parents[3]
SCRIPTS = ROOT / "Tests/RenderQuality/VirtualGeometry"
if Path(__file__).resolve().parent != SCRIPTS:
    sys.path.insert(0, str(SCRIPTS))

from cooked import arrays, require
from leaves import decode
from resident import commands, projection
from stage import HOME, digest, save


CASES = {
    ("dense", 128): (1, 240, 315),
    ("dense", 64): (240,),
    ("instances", 128): (331,),
}
SLACK = 1.e-10


def face_normals(triangles):
    """Get normals from the actual cooked winding, ignoring degenerate faces."""
    edge_a = triangles[:, 1] - triangles[:, 0]
    edge_b = triangles[:, 2] - triangles[:, 0]
    raw = np.cross(edge_a, edge_b)
    area = np.linalg.norm(raw, axis=1)
    scale = np.linalg.norm(edge_a, axis=1) * np.linalg.norm(edge_b, axis=1)
    valid = np.isfinite(area) & (area > SLACK * scale) & (area > 0.0)
    unit = raw / np.where(valid, area, 1.0)[:, None]
    return unit, valid


def cones(triangles, low, high, offsets):
    """Construct double-precision axis, cutoff, apex and a validity bit."""
    normals, valid_face = face_normals(triangles)
    sizes = np.diff(offsets, append=len(normals))
    sums = np.add.reduceat(normals, offsets, axis=0)
    length = np.linalg.norm(sums, axis=1)
    axes = sums / np.where(length > 0.0, length, 1.0)[:, None]
    repeated = np.repeat(axes, sizes, axis=0)
    cosine = np.einsum("ij,ij->i", normals, repeated)
    lower_cosine = np.minimum.reduceat(cosine, offsets) - SLACK
    valid = np.logical_and.reduceat(valid_face, offsets) & (length > SLACK)
    valid &= lower_cosine > SLACK
    # Wide cones are unusable. Dividing only positive cosines also keeps
    # invalid groups out of the numerical calculation.
    center = (low + high) * 0.5
    anchor = np.repeat(center, sizes, axis=0) - triangles[:, 0]
    plane_dist = np.einsum("ij,ij->i", normals, anchor)
    back = np.maximum.reduceat(plane_dist / np.where(cosine > SLACK, cosine, 1.0), offsets)
    distance = np.maximum(back, 0.0)
    distance += SLACK * (1.0 + np.max(np.abs(center), axis=1) + distance) / np.maximum(lower_cosine, SLACK)
    apex = center - distance[:, None] * axes
    # Positive residuals indicate the floating-point apex is in front of a
    # face. Such a leaf is ineligible for cone rejection.
    residual = np.einsum("ij,ij->i", normals, np.repeat(apex, sizes, axis=0) - triangles[:, 0])
    valid &= np.maximum.reduceat(residual, offsets) <= 0.0
    sine = np.sqrt(1.0 - np.clip(lower_cosine, 0.0, 1.0) ** 2)
    return axes, apex, sine, valid, normals[:, 1]


def reject(eye, axes, apex, sine, valid):
    direction = eye - apex
    distance = np.linalg.norm(direction, axis=1)
    axial = np.einsum("ij,ij->i", axes, direction)
    slack = SLACK * (1.0 + np.max(np.abs(apex), axis=1) + np.max(np.abs(eye)) + distance)
    return valid & (axial < -sine * distance - slack)


def oracle(triangles, translation, eye, offsets):
    """Evaluate oriented area times camera distance on float32 world positions."""
    # Mirror the resident lab's expanded world representation. The cone was
    # derived in mesh-local space, so the oracle also probes rounding from
    # that translation. Co-planar and uncertain signs remain visible.
    world = (triangles.astype("<f4") + np.asarray(translation, dtype="<f4")).astype(np.float64)
    edge_a = world[:, 1] - world[:, 0]
    edge_b = world[:, 2] - world[:, 0]
    camera = eye - world[:, 0]
    # Scalar triple product written as minors. No normalized normal, cone
    # or apex inputs are used in this path.
    a, b, c = edge_a.T
    d, e, f = edge_b.T
    x, y, z = camera.T
    positive = x*b*f + y*c*d + z*a*e
    negative = x*c*e + y*a*f + z*b*d
    max_coord = np.maximum(np.abs(world).max(axis=(1, 2)), np.max(np.abs(eye)))
    error = 128 * np.finfo(np.float64).eps * (1.0 + max_coord) ** 3
    backfaces = positive < negative - error
    return np.logical_and.reduceat(backfaces, offsets), backfaces


def read(path):
    return json.loads(path.read_bytes())


def compare_scene(scene, limit, ticks):
    source = HOME / ("current-" + scene)
    companion = HOME / (source.name + "-" + str(limit))
    report_path = source / "report.json"
    proof_path = companion / "result.json"
    report, proof = read(report_path), read(proof_path)
    require(proof["workload"] == source.name and proof["workloadDigest"] == digest(report_path)
            and proof["clusterSize"] == limit, "Wrong companion identity")
    mesh = source / "package/cooked" / report["asset"] / "scene.rvdeps/meshes.rva"
    sidecar = companion / "first/geometry.rvvg"
    inputs = {path: digest(path) for path in
              (mesh, sidecar, source / "route.json", source / "source/scene.gltf", report_path, proof_path)}
    for path in (mesh, source / "route.json", source / "source/scene.gltf"):
        require(inputs[path] == report["files"][path.relative_to(ROOT).as_posix()], "Workload changed")
    require(inputs[mesh] == proof["meshDigest"] and inputs[sidecar] == proof["assetDigest"],
            "Geometry archive changed")
    summary = report["source"]
    table, ordinals = decode(sidecar.read_bytes(), inputs[mesh], limit, summary["uniqueTriangles"])
    gltf = read(source / "source/scene.gltf")
    nodes = gltf["nodes"]
    require(all(set(node) == {"name", "mesh", "translation"} for node in nodes), "Only translations supported")
    require(all(not material.get("doubleSided", False) for material in gltf["materials"]),
            "Normal cones must be disabled for double-sided materials")
    route = read(source / "route.json")
    views = {tick: route["poses"][tick - 1] for tick in ticks}
    results = {tick: Counter() for tick in ticks}
    starts = np.cumsum([0] + [int(np.count_nonzero(table[:, 0] == node["mesh"])) for node in nodes])
    candidates = {tick: commands(projection(pose, route), nodes, table)[:, 0] != 0
                  for tick, pose in views.items()}

    for mesh_index, (indices, positions) in enumerate(arrays(mesh, summary["cells"], summary["tiles"])):
        part = table[table[:, 0] == mesh_index]
        begin = int(part[0, 3])
        offsets = (part[:, 3] - begin).astype(np.intp)
        order = ordinals[begin:begin + len(indices)]
        require(np.array_equal(np.sort(order), np.arange(len(indices))), "Invalid leaf partition")
        triangles = positions[indices[order]].astype(np.float64)
        low, high = np.split(part[:, 5:].view("<f4").astype(np.float64), 2, axis=1)
        axes, apex, sine, valid, y = cones(triangles, low, high, offsets)
        require(np.all(y > 0.0), "Cooked heightfield winding differs from +Y")
        sizes = part[:, 4]
        for node_index, node in enumerate(nodes):
            if node["mesh"] != mesh_index:
                continue
            translation = np.asarray(node["translation"], dtype="<f4")
            for tick, pose in views.items():
                mask = candidates[tick][starts[node_index]:starts[node_index + 1]]
                if not np.any(mask):
                    continue
                eye = np.asarray(pose["eye"], dtype=np.float64)
                chosen_sizes = sizes[mask]
                rejected = reject(eye - translation, axes[mask], apex[mask], sine[mask], valid[mask])
                expanded = np.repeat(mask, sizes)
                chosen_offsets = np.cumsum(chosen_sizes, dtype=np.intp) - chosen_sizes.astype(np.intp)
                oracle_reject, oracle_faces = oracle(triangles[expanded], translation, eye, chosen_offsets)
                require(not np.any(rejected & ~oracle_reject),
                        f"Potential false rejection at tick {tick}, mesh {mesh_index}, node {node_index}")
                results[tick].update(
                    frustumLeaves=int(mask.sum()),
                    frustumTriangles=int(chosen_sizes.sum()),
                    eligibleLeaves=int(valid[mask].sum()),
                    coneLeavesRejected=int(rejected.sum()),
                    coneTrianglesRejected=int(chosen_sizes[rejected].sum()),
                    oracleLeavesRejected=int(oracle_reject.sum()),
                    oracleTrianglesInRejectedLeaves=int(chosen_sizes[oracle_reject].sum()),
                    oracleBackfacingTriangles=int(oracle_faces.sum()),
                )

    require(all(digest(path) == sha for path, sha in inputs.items()), "Inputs changed while measuring")
    rows = []
    for tick, counts in results.items():
        offline = proof["offline"][tick - 1]
        require(offline["tick"] == tick and offline["leaves"] == counts["frustumLeaves"]
                and offline["clusterTriangles"] == counts["frustumTriangles"], "Frustum control mismatch")
        rows.append(dict(tick=tick, **counts))
    return dict(scene=source.name, leafSize=limit, rows=rows,
                pins={path.relative_to(ROOT).as_posix(): sha for path, sha in inputs.items()})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    options = parser.parse_args()
    output = options.output.resolve()
    require(output.is_relative_to(HOME) and not output.exists(), "Use a new file under build/VG")
    scripts = (Path(__file__), *(SCRIPTS / name for name in
              ("cooked.py", "leaves.py", "resident.py", "stage.py")))
    pins = {path.resolve().relative_to(ROOT).as_posix(): digest(path) for path in scripts}
    result = dict(schema="RVX.VirtualGeometry.NormalCones.v1", method="mesh-local mean face normal and plane-bound apex",
                  poseMode="fixed perspective", twoSidedRejection=False, falseRejectedLeaves=0, scriptPins=pins,
                  cases=[compare_scene(scene, limit, ticks) for (scene, limit), ticks in CASES.items()])
    require(all(digest(ROOT / path) == sha for path, sha in pins.items()), "Scripts changed while measuring")
    save(output, result)
    for case in result["cases"]:
        for row in case["rows"]:
            print(case["scene"], case["leafSize"], row["tick"],
                  row["coneLeavesRejected"], "cone rejected /",
                  row["oracleLeavesRejected"], "oracle rejected /",
                  row["frustumLeaves"], "frustum leaves")


if __name__ == "__main__":
    main()

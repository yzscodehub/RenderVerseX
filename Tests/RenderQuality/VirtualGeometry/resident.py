"""Paired 2K offscreen raster over a real, independently audited V1 workload."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess

import numpy as np

from cooked import require
from leaves import decode
from stage import HOME, ROOT, TREE, digest, save

EXE = TREE/"Tests/Release/RVXVirtualGeometryLab.exe"


def projection(pose, route):
    eye = np.asarray(pose["eye"], dtype=float)
    z = np.asarray(pose["target"])-eye
    z /= np.linalg.norm(z)
    x = np.cross(z, [0, 1, 0])
    x /= np.linalg.norm(x)
    y = np.cross(x, z)
    h = np.tan(np.deg2rad(route["verticalFovDegrees"])*0.5)
    w = h*route["width"]/route["height"]
    near, far = 0.1, 5000.
    matrix = np.empty((4, 4))
    matrix[:, :3] = [x/w, y/h, z*far/(far-near), z]
    matrix[:, 3] = -(matrix[:, :3] @ eye)
    matrix[2, 3] -= far*near/(far-near)
    return matrix.astype("<f4")


def commands(matrix, nodes, table):
    # Independent positive-vertex plane test, computed in double precision.
    x, y, z, w = matrix.astype(float)
    planes = np.array([w+x, w-x, w+y, w-y, z, w-z])
    offset = 0
    draws = []
    for node in nodes:
        leaves = table[table[:, 0] == node["mesh"]]
        boxes = leaves[:, 5:].view("<f4")
        bounds = boxes + np.asarray(node["translation"]*2, dtype="<f4")
        visible = np.ones(len(leaves), dtype=bool)
        for plane in planes:
            farthest = np.where(plane[:3] >= 0, bounds[:, 3:], bounds[:, :3])
            visible &= (farthest @ plane[:3]) + plane[3] >= -1.e-5
        output = np.zeros((len(leaves), 5), "<u4")
        output[:, 0] = leaves[:, 4]*3*visible
        output[:, 1] = 1
        output[:, 2] = offset + (leaves[:, 3]-leaves[0, 3])*3
        offset += int(leaves[:, 4].sum())*3
        draws.append(output)
    return np.concatenate(draws)


def run(tag, workload, companion, tick, backend, compact):
    require(HOME.resolve() == HOME and all(re.fullmatch(r"[a-z][a-z0-9-]{0,45}", s)
                                           for s in (tag, workload, companion)), "Invalid local tag")
    folder, source, built = HOME/tag, HOME/workload, HOME/companion
    report = json.loads((source/"report.json").read_bytes())
    verification = json.loads((built/"result.json").read_bytes())
    require(verification["workload"] == workload and verification["workloadDigest"] == digest(source/"report.json"),
            "Wrong workload")
    mesh = source/"package/cooked"/report["asset"]/"scene.rvdeps/meshes.rva"
    sidecar = built/"first/geometry.rvvg"
    require(digest(mesh) == verification["meshDigest"] and digest(sidecar) == verification["assetDigest"],
            "Geometry archive drift")
    for name in (mesh, source/"route.json", source/"source/scene.gltf"):
        require(digest(name) == report["files"][name.relative_to(ROOT).as_posix()], "Changed workload input")
    table, _ = decode(sidecar.read_bytes(), verification["meshDigest"], verification["clusterSize"],
                      report["source"]["uniqueTriangles"])
    route = json.loads((source/"route.json").read_bytes())
    pose = next(p for p in route["poses"] if p["tick"] == tick)
    matrix = projection(pose, route)
    nodes = json.loads((source/"source/scene.gltf").read_bytes())["nodes"]
    expected = commands(matrix, nodes, table)
    folder.mkdir(exist_ok=False)
    with (folder/"view.bin").open("xb") as stream:
        stream.write(struct.pack("<8sI", b"RVXVIEW1", len(nodes)))
        stream.write(matrix.tobytes())
        for node in nodes:
            stream.write(struct.pack("<I3f", node["mesh"], *node["translation"]))
    args = [str(EXE), backend, str(mesh), str(sidecar), str(folder/"view.bin")]
    if compact:
        args.append("--compact")
    pins = {p.relative_to(ROOT).as_posix():digest(p) for p in
            (EXE, mesh, sidecar, source/"report.json", built/"result.json", folder/"view.bin",
             *EXE.parent.glob("*.dll"), *Path(__file__).resolve().parent.glob("*.py"),
             Path(__file__).resolve().with_name("Resident.cpp"), ROOT/"Tests/Common/VirtualGeometryNative.h")}
    save(folder/"launch.json", dict(args=args, pins=pins, pose=pose))
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    with (folder/"host.log").open("xb") as stream:
        subprocess.run(args, stdout=stream, stderr=subprocess.STDOUT, cwd=folder, env=env, check=True, timeout=600)
    log = (folder/"host.log").read_text(encoding="utf-8", errors="replace")
    adapter = re.search(r"Selected GPU: ([^\r\n]+)", log)
    require(adapter and not re.search(r"\[(?:error|critical)\]", log, re.I), "No clean native submission")
    row, = re.findall(r"^RVX_VG_RESULT (.+)$", log, re.MULTILINE)
    count, visible, triangles, coverage, command_hash, depth, color = row.split()
    emitted = expected[expected[:, 0] != 0] if compact else expected
    require(int(count) == len(expected) and int(visible) == np.count_nonzero(expected[:, 0]) and
            int(triangles)*3 == expected[:, 0].sum() and
            hashlib.sha256(emitted.tobytes()).hexdigest() == command_hash, "GPU command stream differs from CPU oracle")
    for path, value in pins.items():
        require(digest(ROOT/path) == value, "Changed runtime inputs")
    save(folder/"result.json", dict(schema="RVX.VirtualGeometry.Native.v2", backend=backend, adapter=adapter[1],
         tick=tick, workload=workload, companion=companion, totalLeaves=int(count), visibleLeaves=int(visible),
         compact=compact, commandCount=len(emitted), uniqueSourceTriangles=report["source"]["uniqueTriangles"],
         expandedTriangles=report["source"]["expandedTriangles"], selectedTriangles=int(triangles),
         coveredPixels=int(coverage), commandHash=command_hash, depthHash=depth, colorHash=color,
         launch=digest(folder/"launch.json"), log=digest(folder/"host.log")))
    print(tag, visible, "of", count, "leaves,", triangles, "triangles,", coverage, "covered pixels")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("workload")
    parser.add_argument("companion")
    parser.add_argument("tick", type=int)
    parser.add_argument("--backend", choices=("vulkan", "dx12"), default="vulkan")
    parser.add_argument("--compact", action="store_true")
    run(**vars(parser.parse_args()))

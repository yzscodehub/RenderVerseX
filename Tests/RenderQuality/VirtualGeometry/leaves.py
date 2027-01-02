"""Run RVXCook sidecar mode and check it independently against the cooked triangles."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess

import numpy as np

from cooked import arrays, require
from stage import COOK, HOME, ROOT, digest, execute, save


def decode(data, source, limit, expected, *, material_table=None):
    require(len(data) >= 96 and data[:8] == b"RVXVGEO\0", "Magic or size")
    version, flags, size, count, triangles, reserved = struct.unpack_from("<6I", data, 8)
    require((version, flags, size, triangles, reserved) == (1, 0, limit, expected, 0), "Unexpected header")
    require(data[32:64].hex() == source and len(data) == 96+44*count+4*triangles, "Source or size mismatch")
    require(hashlib.sha256(memoryview(data)[:-32]).digest() == data[-32:], "Payload checksum")
    table = np.frombuffer(data, "<u4", count*11, 64).reshape(count, 11)
    ordinals = np.frombuffer(data, "<u4", triangles, 64+count*44)
    require(np.all(table[:, 1] == 0) and np.all((table[:, 4] > 0) & (table[:, 4] <= limit)),
            "Unexpected section, material or cluster size")
    if material_table is None:
        require(np.all(table[:, 2] == 0), "Expected material-zero grid")
    else:
        require(np.all(table[:, 0] < len(material_table)) and
                np.array_equal(table[:, 2], np.asarray(material_table)[table[:, 0]]), "Wrong source material")
    require(np.array_equal(np.cumsum(table[:, 4]), table[:, 3].astype(np.uint64)+table[:, 4])
            and table[:, 4].sum() == triangles, "Cluster range gap")
    return table, ordinals


def inspect(path, summary, table, ordinals, limit):
    cursor = 0
    for mesh, (indices, positions) in enumerate(arrays(path, summary["cells"], summary["tiles"])):
        count = (len(indices)+limit-1)//limit
        part = table[cursor:cursor+count]
        require(len(part) == count and np.all(part[:, 0] == mesh), "Unexpected cluster mesh")
        begin = int(part[0, 3])
        order = ordinals[begin:begin+len(indices)]
        require(np.array_equal(np.sort(order), np.arange(len(indices))), "Invalid permutation")
        require(np.all(part[:-1, 4] == limit) and part[:, 4].sum() == len(indices), "Partial leaf before end")
        triangles = positions[indices[order]].reshape(-1, 3)
        offsets = (part[:, 3]-begin)*3
        bounds = part[:, 5:].view("<f4")
        require(np.array_equal(np.minimum.reduceat(triangles, offsets, axis=0), bounds[:, :3]) and
                np.array_equal(np.maximum.reduceat(triangles, offsets, axis=0), bounds[:, 3:]), "Wrong leaf AABB")
        cursor += count
    require(cursor == len(table), "Trailing clusters")


def planes(pose, route):
    eye = np.asarray(pose["eye"])
    z = np.asarray(pose["target"])-eye
    z /= np.linalg.norm(z)
    x = np.cross(z, [0, 1, 0])
    x /= np.linalg.norm(x)
    y = np.cross(x, z)
    h = np.tan(np.deg2rad(route["verticalFovDegrees"])*0.5)
    w = h*route["width"]/route["height"]
    normals = np.array([z*w+x, z*w-x, z*h+y, z*h-y, z, -z])
    return normals, -(normals @ eye)+[0, 0, 0, 0, -0.1, 5000.]


def visibility(table, nodes, route):
    """Offline six-plane upper bounds. No occlusion, material or GPU timing claims."""
    groups = {}
    for mesh in range(int(table[-1, 0])+1):
        part = table[table[:, 0] == mesh]
        boxes = part[:, 5:].view("<f4").astype(np.float64)
        groups[mesh] = ((boxes[:, :3]+boxes[:, 3:])*0.5, (boxes[:, 3:]-boxes[:, :3])*0.5,
                        part[:, 4], boxes[:, :3].min(axis=0), boxes[:, 3:].max(axis=0))
    rows = []
    for pose in route["poses"]:
        normals, offset = planes(pose, route)
        absolute = np.abs(normals)
        visible = objects = leaves = 0
        for node in nodes:
            mid, ext, counts, lo, hi = groups[node["mesh"]]
            t = offset + normals @ node["translation"]
            if np.any(normals @ ((lo+hi)*0.5) + absolute @ ((hi-lo)*0.5) + t < -1.e-6):
                continue
            objects += int(counts.sum())
            keep = np.all(mid @ normals.T + ext @ absolute.T + t >= -1.e-6, axis=1)
            visible += int(counts[keep].sum())
            leaves += int(keep.sum())
        rows.append(dict(tick=pose["tick"], objectTriangles=objects, clusterTriangles=visible, leaves=leaves))
    require(len(rows) == 420 and rows[0]["clusterTriangles"] and
            sum(r["clusterTriangles"] for r in rows) < sum(r["objectTriangles"] for r in rows),
            "No meaningful visibility contrast on the camera route")
    return rows


def evaluate(tag, workload, limit):
    require(HOME.resolve() == HOME and all(re.fullmatch(r"[a-z][a-z0-9-]{0,45}", s)
                                           for s in (tag, workload)), "Invalid local tag")
    source = HOME/workload
    report = json.loads((source/"report.json").read_bytes())
    mesh = source/"package/cooked"/report["asset"]/"scene.rvdeps/meshes.rva"
    for path in (mesh, source/"route.json", source/"source/scene.gltf"):
        require(digest(path) == report["files"][path.relative_to(ROOT).as_posix()], "Workload input changed")
    output = HOME/tag
    output.mkdir(exist_ok=False)
    cmd = [COOK, "--virtual-geometry", mesh, output/"first", str(limit)]
    execute(cmd, output/"build.log")
    asset = output/"first/geometry.rvvg"
    data = asset.read_bytes()
    summary = report["source"]
    check = digest(mesh)
    table, ordinals = decode(data, check, limit, summary["uniqueTriangles"])
    inspect(mesh, summary, table, ordinals, limit)
    result = subprocess.run(cmd, capture_output=True, timeout=60)
    require(result.returncode == 2 and digest(asset) == hashlib.sha256(data).hexdigest(), "Overwrite guard")
    execute([*cmd[:3], output/"repeat", str(limit)], output/"repeat.log")
    require(digest(asset) == digest(output/"repeat/geometry.rvvg"), "Nondeterministic builder")
    nodes = json.loads((source/"source/scene.gltf").read_bytes())["nodes"]
    route = json.loads((source/"route.json").read_bytes())
    rows = visibility(table, nodes, route)
    save(output/"result.json", dict(schema="RVX.VirtualGeometry.Leaves.v1", workload=workload,
         clusterSize=limit, leafCount=len(table), assetBytes=len(data), assetDigest=digest(asset),
         meshDigest=check, cookDigest=digest(COOK), workloadDigest=digest(source/"report.json"), offline=rows))
    print(tag, len(table), "leaves,", len(data), "bytes, offline route triangle ratio",
          sum(r["clusterTriangles"] for r in rows)/sum(r["objectTriangles"] for r in rows))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("workload")
    parser.add_argument("limit", type=int, choices=(64, 128))
    evaluate(**vars(parser.parse_args()))

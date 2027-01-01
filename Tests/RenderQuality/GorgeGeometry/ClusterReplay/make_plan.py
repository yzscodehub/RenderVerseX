"""Freeze 211 source-order index ranges and the proof for each discarded V1 leaf."""
import argparse
import hashlib
from itertools import product
import re
import struct
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]/"VirtualGeometry"))
import gorge
from cooked import require
from leaves import decode
from rock_cut import COMPANION, COMPANION_SHA256, MESH_PINS, streams
from stage import ROOT, digest, save

HOME = ROOT/"build/N0"
MARGIN_PIXELS = 3.0


def outside(boxes, view, world):
    # Check the bounding box corners against each plane over the whole
    # jitter envelope. The draw hook repeats the test on actual float matrices.
    selector = np.array(list(product([False, True], repeat=3)))
    corners = np.where(selector[None], boxes[:, None, 3:], boxes[:, None, :3]).astype(float)
    homogeneous = np.concatenate((corners, np.ones((*corners.shape[:2], 1))), axis=2)
    clip = (homogeneous @ world.T) @ view
    x, y, z, w = clip.transpose(2, 0, 1)
    dx, dy = [2*MARGIN_PIXELS / n for n in gorge.geo.EXTENT]
    planes = np.stack((w+x+dx*np.abs(w), w-x+dx*np.abs(w), w+y+dy*np.abs(w),
                       w-y+dy*np.abs(w), z, w-z))
    require(np.isfinite(planes).all(), "Nonfinite AABB projection")
    return (planes.max(axis=2) < -.002).any(axis=0)


def main(view, tag):
    require(HOME.resolve() == HOME and re.fullmatch(r"[a-z][a-z0-9-]{0,40}", tag), "Use a fresh local tag")
    folder = HOME/tag
    folder.mkdir()
    require(digest(COMPANION) == COMPANION_SHA256, "V1 archive changed")
    meshes, records, materials, bookmarks = gorge.inputs()
    streams(meshes)
    mesh = meshes[211]
    table, ordinals = decode(COMPANION.read_bytes(), gorge.SOURCE, 128, 2075964, material_table=materials)
    rows = table[table[:, 0] == 211]
    offset = int(rows[0, 3])
    permutation = ordinals[offset:offset+len(mesh.triangles)]
    require(np.array_equal(np.sort(permutation), np.arange(len(mesh.triangles))) and
            np.all(rows[:, 4] == 128), "Unexpected 211 source permutation")
    triangles = mesh.positions[mesh.triangles[permutation]].reshape(-1, 3)
    boxes = gorge.bounds(triangles, (rows[:, 3]-offset)*3)
    require(np.array_equal(boxes, rows[:, 5:].view("<f4")), "Untrusted source boxes")
    position_hash, index_hash = MESH_PINS[211][-2:]
    selected = [record for record in records if record["meshIndex"] == 211]
    require([n["nodeIndex"]+1 for n in selected] == list(range(66, 83, 2)), "Unexpected 211 node bindings")
    data = bytearray(struct.pack("<8sI", b"RVXGCUT1", len(selected)))
    data += bytes.fromhex(position_hash)+bytes.fromhex(index_hash)
    projection = gorge.geo._view_projection(bookmarks[view], gorge.geo.EXTENT)
    buffer = hashlib.sha256()
    ranges = []
    first = 0
    for record in selected:
        matrix = np.asarray(record["worldMatrix"], dtype="<f4")
        dropped = outside(boxes, projection, matrix.astype(float))
        if dropped.all():
            # Keep one complete cluster for nodes overlapping the broad object
            # frustum. Never alter registration, draw count or packet coverage.
            dropped[0] = False
        omitted = rows[dropped]
        payload = struct.pack("<II12f", record["nodeIndex"]+1, len(omitted), *matrix[:3].ravel())
        data += payload
        included = np.ones(len(mesh.triangles), dtype=bool)
        for row in omitted:
            start, count = map(int, row[3:5])
            ids = ordinals[start:start+count]
            require(included[ids].all(), "Repeated triangle ordinal")
            included[ids] = False
            data += struct.pack("<I", count)+ids.tobytes()
        count = 0
        if len(omitted):
            ib = mesh.triangles[included].astype("<u4")
            count = ib.size
            require(0 < count < mesh.triangles.size, "Missing selected index interval")
            buffer.update(ib)
        ranges.append(dict(node=record["nodeIndex"]+1, firstIndex=first if count else 0,
                           indexCount=count, omittedClusters=len(omitted)))
        first += count
    require(first > 0, "No 211 cluster savings in this camera")
    (folder/"plan.bin").write_bytes(data)
    pins = {p.relative_to(ROOT).as_posix():digest(p) for p in
            (Path(__file__).resolve(), COMPANION, gorge.MODEL, gorge.MESH, gorge.MANIFEST,
             Path(gorge.__file__).resolve(), Path(gorge.geo.__file__).resolve())}
    save(folder/"result.json", dict(schema="RVX.Gorge.ClusterPlan.v1", view=view,
         sourceSha256=gorge.SOURCE, bufferSha256=buffer.hexdigest(), planSha256=digest(folder/"plan.bin"),
         ranges=ranges, marginPixels=MARGIN_PIXELS, indexBytes=first*4, pins=pins))
    print(view, first*4, "index bytes", sum(n["omittedClusters"] for n in ranges), "excluded clusters")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("view", choices=("hero", "forest"))
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))

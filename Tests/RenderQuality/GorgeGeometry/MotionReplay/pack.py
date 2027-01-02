"""Pack and independently read back bounded, original-order 211 index pages.

The simulation samples are a planning aid. Each draw must still prove every
omission against its actual jittered camera and transform or use the source IB.
"""
import argparse
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import re
import struct
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]/"VirtualGeometry/Residency"))
import working_set as ws  # Sets single-thread limits before importing NumPy.
import numpy as np
import gorge
from cooked import require
from leaves import decode
from rock_cut import COMPANION, COMPANION_SHA256, MESH_PINS, streams
from stage import ROOT, digest, save

HOME = ROOT/"build/N0"
# The stock 898-900 and 1798-1800 windows each cross a 29-step boundary.
TICKS, STRIDE = 2109, 29
CAP = 4*1024*1024
HEADER = struct.Struct("<8s32s32sIII")
ENTRY = struct.Struct("<QII32s")
COUNT = struct.Struct("<I")
NODE = struct.Struct("<I12fII")
POSITION, INDEX = MESH_PINS[211][-2:]


@dataclass(frozen=True)
class Source:
    triangles: np.ndarray
    leaves: np.ndarray  # [leaf,128] source triangle ordinals
    boxes: np.ndarray
    worlds: dict
    cameras: np.ndarray  # [tick,4,4] clip rows
    pins: dict


def sha(data):
    return hashlib.sha256(data).hexdigest()


def pins():
    fixed = {gorge.MODEL: ws.MODEL_SHA, gorge.MESH: gorge.SOURCE,
             COMPANION: COMPANION_SHA256, gorge.MANIFEST: ws.MANIFEST_SHA,
             ws.LAYOUT: ws.LAYOUT_SHA,
             ws.CAMERA_CODE: "ed871fbf44de58de738b690fde118c5b8915ac24d6365064715fac00a32a4f4f"}
    require(all(digest(p) == value for p, value in fixed.items()), "Unexpected asset or camera source identity")
    for path in (Path(__file__).resolve(), Path(ws.__file__).resolve(), Path(gorge.__file__).resolve(),
                 Path(gorge.geo.__file__).resolve(), ws.HERE.parent/"rock_cut.py", ws.HERE.parent/"leaves.py"):
        fixed[path] = digest(path)
    return {p.relative_to(ROOT).as_posix(): value for p, value in fixed.items()}


def load_source():
    identities = pins()
    meshes, actors, materials, views = gorge.inputs()
    streams(meshes)
    mesh = meshes[211]
    worlds = {a["nodeIndex"]+1: np.array(a["worldMatrix"], dtype="<f4")
              for a in actors if a["meshIndex"] == 211}
    require(list(worlds) == list(range(66, 83, 2)), "Unexpected 211 instances")
    table, order = decode(COMPANION.read_bytes(), gorge.SOURCE, 128, 2075964, material_table=materials)
    rows = table[table[:, 0] == 211]
    require(len(rows) == 1199 and np.all(rows[:, 4] == 128), "Unexpected 211 leaves")
    leaves = order[rows[:, 3, None]+np.arange(128)]
    require(np.array_equal(np.sort(leaves.ravel()), np.arange(len(mesh.triangles))), "Invalid V1 partition")
    vertices = mesh.positions[mesh.triangles[leaves]].reshape(len(rows), -1, 3)
    boxes = rows[:, 5:].view("<f4")
    require(np.array_equal(boxes, np.column_stack((vertices.min(1), vertices.max(1)))),
            "V1 bounds do not describe the omitted triangles")
    layout = json.loads(ws.LAYOUT.read_bytes())
    # The first scene update advances the camera once before simulation tick 0 is exposed.
    cameras = np.array([gorge.geo._view_projection(ws.walk_pose(layout, t+1, views["walkthrough"]),
                                                   gorge.geo.EXTENT).T for t in range(TICKS)], dtype="<f4")
    require(np.isfinite(cameras).all(), "Invalid walkthrough camera")
    return Source(mesh.triangles.astype("<u4"), leaves, boxes, worlds, cameras, identities)


def omitted(boxes, cameras, world, *, audit=False):
    """Union all ticks. For a side plane max(w+x+d*w,w+x-d*w) = w+x+d*abs(w)."""
    x, y, z, w = (cameras.astype(float) @ world).transpose(1, 0, 2)
    dx, dy = (6./n for n in gorge.geo.EXTENT)
    planes = np.stack([w+v+s*d*w for v, d in ((x, dx), (-x, dx), (y, dy), (-y, dy))
                       for s in (1, -1)] + [z, w-z])
    coeff = planes.reshape(-1, 4)
    low, high = np.split(boxes.astype(float), 2, axis=1)
    if audit:
        # Alternate support function using the farthest signed corner.
        upper = np.maximum(coeff[:, :3], 0) @ high.T + np.minimum(coeff[:, :3], 0) @ low.T
    else:
        upper = coeff[:, :3] @ ((high+low)*.5).T + abs(coeff[:, :3]) @ ((high-low)*.5).T
    outside = (upper + coeff[:, 3:4] < -.002).reshape(10, len(cameras), len(boxes))
    dropped = ((outside[:8:2] & outside[1:8:2]).any(0) | outside[8:].any(0)).all(0)
    if dropped.all():
        dropped[0] = False
    return dropped


def selection(src, page, *, audit=False, cap=CAP):
    cameras = src.cameras[page*STRIDE:(page+1)*STRIDE]
    require(len(cameras) > 0, "Empty camera interval")
    choices = {}
    for node, world in src.worlds.items():
        mask = omitted(src.boxes, cameras, world, audit=audit)
        if mask.any():
            choices[node] = mask
    # Equal-sized leaves: more omissions always save more and cost fewer bytes.
    remaining = cap - COUNT.size
    selected = {}
    for node in sorted(choices, key=lambda n: (-int(choices[n].sum()), n)):
        mask = choices[node]
        cost = NODE.size + int(mask.sum())*24 + int((~mask).sum())*128*12
        if cost <= remaining:
            selected[node] = mask
            remaining -= cost
    return dict(sorted(selected.items()))


def encode_page(src, selected):
    data = bytearray(COUNT.pack(len(selected)))
    buffer = hashlib.sha256()
    ranges = []
    first = 0
    for node, mask in selected.items():
        keep = np.ones(len(src.triangles), dtype=bool)
        keep[src.leaves[mask]] = False
        ib = src.triangles[keep].astype("<u4", copy=False)
        count = int(mask.sum())
        data.extend(NODE.pack(node, *src.worlds[node][:3].ravel(), count, ib.size))
        data.extend(src.boxes[mask].astype("<f4", copy=False).tobytes())
        data.extend(ib.tobytes())
        buffer.update(ib)
        ranges.append(dict(node=node, omittedClusters=count, firstIndex=first, indexCount=ib.size))
        first += ib.size
    require(len(data) <= CAP, "Page exceeds 4 MiB")
    return data, buffer.hexdigest(), ranges


def audit_page(data, src, expected):
    require(COUNT.size <= len(data) <= CAP and COUNT.unpack_from(data)[0] == len(expected),
            "Wrong page size or node count")
    cursor = COUNT.size
    buffer = hashlib.sha256()
    ranges = []
    first = 0
    for node, mask in expected.items():
        require(cursor+NODE.size <= len(data), "Truncated node")
        actual, *matrix, count, indices = NODE.unpack_from(data, cursor)
        cursor += NODE.size
        require(actual == node and np.array_equal(matrix, src.worlds[node][:3].ravel()),
                "Duplicate, missing or misplaced source instance")
        require(0 < count == int(mask.sum()) < len(src.leaves) and
                indices == 3*(len(src.triangles)-128*count), "Invalid omitted or retained count")
        end = cursor + count*24
        require(end+4*indices <= len(data), "Truncated node payload")
        require(data[cursor:end] == src.boxes[mask].astype("<f4", copy=False).tobytes(),
                "Incorrect omitted leaf bounds or order")
        # Gather retained ordinals in V1 order, sort to restore source order,
        # and compare every index, independently of the writer's deletion mask.
        retained = np.sort(src.leaves[~mask].ravel())
        ib = memoryview(data)[end:end+indices*4]
        require(np.array_equal(np.frombuffer(ib, "<u4").reshape(-1, 3), src.triangles[retained]),
                "Index stream differs from the exact original-order complement")
        buffer.update(ib)
        cursor = end + indices*4
        ranges.append(dict(node=node, omittedClusters=count, firstIndex=first, indexCount=indices))
        first += indices
    require(cursor == len(data), "Trailing page bytes")
    return buffer.hexdigest(), ranges


def header():
    return HEADER.pack(b"RVXWALK1", bytes.fromhex(POSITION), bytes.fromhex(INDEX),
                       TICKS, STRIDE, len(range(0, TICKS, STRIDE)))


def metadata(src, index, pages_sha, records):
    return dict(schema="RVX.Gorge.WalkPages.v1", sourceSha256=gorge.SOURCE, indexSha256=sha(index),
                pagesSha256=pages_sha, totalTicks=TICKS, stride=STRIDE, pages=records,
                positionSha256=POSITION, sourceIndexSha256=INDEX, pins=src.pins,
                camera=dict(view="walkthrough", fixedDelta=[1, 60], firstCompletedStep=1, extent=list(gorge.geo.EXTENT),
                            clipRowsFloat32Sha256=sha(src.cameras), marginPixels=3, samples="every simulation tick"))


def write(directory, src):
    directory.mkdir()
    index = bytearray(header())
    records = []
    pages_path = directory/"pages.bin"
    with pages_path.open("xb") as stream:
        for page in range(0, (TICKS+STRIDE-1)//STRIDE):
            data, buffer_sha, ranges = encode_page(src, selection(src, page))
            offset = stream.tell()
            stream.write(data)
            index.extend(ENTRY.pack(offset, len(data), len(ranges), hashlib.sha256(data).digest()))
            records.append(dict(page=page, offset=offset, size=len(data), sha256=sha(data),
                                bufferSha256=buffer_sha, ranges=ranges))
    with (directory/"index.bin").open("xb") as stream:
        stream.write(index)
    save(directory/"manifest.json", metadata(src, index, digest(pages_path), records))


def verify(directory, src):
    index = (directory/"index.bin").read_bytes()
    page_count = len(range(0, TICKS, STRIDE))
    require(index[:HEADER.size] == header() and len(index) == HEADER.size + page_count*ENTRY.size,
            "Wrong walk index identity or size")
    records = []
    pages_hash = hashlib.sha256()
    with (directory/"pages.bin").open("rb") as stream:
        for page, (offset, size, count, checksum) in enumerate(ENTRY.iter_unpack(index[HEADER.size:])):
            require(offset == stream.tell() and COUNT.size <= size <= CAP, "Invalid page offset or size")
            data = stream.read(size)
            require(len(data) == size and hashlib.sha256(data).digest() == checksum, "Invalid page digest or size")
            pages_hash.update(data)
            expected = selection(src, page, audit=True)
            require(count == len(expected), "Wrong selected node count")
            buffer_sha, ranges = audit_page(data, src, expected)
            records.append(dict(page=page, offset=offset, size=size, sha256=sha(data),
                                bufferSha256=buffer_sha, ranges=ranges))
        require(not stream.read(1), "Trailing page data")
    require(json.loads((directory/"manifest.json").read_bytes()) ==
            metadata(src, index, pages_hash.hexdigest(), records), "Manifest, inputs or camera identity changed")


def main(tag, verify_only):
    require(re.fullmatch(r"[a-z][a-z0-9-]{0,40}", tag) and HOME.resolve() == HOME, "Expected a local N0 tag")
    directory = HOME/tag
    require(directory.resolve() == directory, "Unexpected output path")
    src = load_source()
    if not verify_only:
        write(directory, src)
    verify(directory, src)
    require(pins() == src.pins, "Source changed during processing")
    print("Verified", directory, (directory/"pages.bin").stat().st_size, "page bytes")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--verify", action="store_true", dest="verify_only")
    main(**vars(parser.parse_args()))

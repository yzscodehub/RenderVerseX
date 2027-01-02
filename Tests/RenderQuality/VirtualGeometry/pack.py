"""Cook a narrow, seam-locked heightfield hierarchy for the geometry lab."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import struct

import numpy as np

import grid
from cooked import arrays, require
from stage import HOME, ROOT, digest, save

PATCH = 32
LEVELS = (1, 2, 4, 8)
ALIGN = 4096
# A page is one atomic replacement unit. No native compiler ABI on disk.
HEADER = struct.Struct("<8s6I32s")
RECORD = struct.Struct("<Q4I6fd32s")
MAGIC = b"RVXGRID1"


def local_geometry(step):
    triangles = grid.indices(step)
    used, remap = np.unique(triangles.ravel(), return_inverse=True)
    return used, remap.astype("<u2").tobytes()


def split(triangles, positions, cells):
    """Reject non-grid topology, including a diagonal or winding change."""
    axis = np.arange(cells+1, dtype=np.float32)*(32.0/cells)
    field = positions.reshape(cells+1, cells+1, 3)
    require(np.all(field[:, :, 0] == axis[None, :]) and np.all(field[:, :, 2] == axis[:, None]),
            "Expected exact ordered XZ grid")
    base = np.arange(cells, dtype=np.uint32)
    a = (base[:, None]*(cells+1)+base[None, :]).ravel()
    expected = np.stack((a, a+cells+1, a+1, a+1, a+cells+1, a+cells+2), axis=1)
    require(np.array_equal(triangles.reshape(-1, 6), expected), "Cooked topology is not the source triangulation")
    starts = np.arange(0, cells, PATCH)
    offsets = (starts[:, None]*(cells+1)+starts[None, :]).ravel()
    local = np.arange(PATCH+1)
    ids = (local[:, None]*(cells+1)+local[None, :]).ravel()
    return positions[offsets[:, None]+ids[None, :]]


def pack(workload, tag):
    require(HOME.resolve() == HOME and all(re.fullmatch(r"[a-z][a-z0-9-]{0,45}", name)
                                           for name in (workload, tag)), "Bad local tag")
    source, target = HOME/workload, HOME/tag
    report = json.loads((source/"report.json").read_bytes())
    summary = report["source"]
    cells, tiles = summary["cells"], summary["tiles"]
    require(32 <= cells <= 512 and cells % PATCH == 0 and cells & (cells-1) == 0 and
            0 < tiles <= 64 and summary["copies"] == 1, "V1 requires a single copy of power-of-two tiles")
    mesh = source/"package/cooked"/report["asset"]/"scene.rvdeps/meshes.rva"
    for path in (mesh, source/"route.json", source/"source/scene.gltf"):
        require(digest(path) == report["files"][path.relative_to(ROOT).as_posix()], "Changed scene input")
    nodes = json.loads((source/"source/scene.gltf").read_bytes())["nodes"]
    require(len(nodes) == tiles and all(n["mesh"] == i and set(n) == {"name", "mesh", "translation"}
                                         for i, n in enumerate(nodes)), "Unsupported node transforms")
    target.mkdir(exist_ok=False)
    shutil.copyfile(source/"route.json", target/"route.json")
    groups = tiles*(cells//PATCH)**2
    levels = [local_geometry(step) for step in LEVELS]
    header = HEADER.pack(MAGIC, 1, groups, len(levels), RECORD.size, ALIGN, 0, bytes.fromhex(digest(mesh)))
    records = bytearray(header)
    totals = [0]*len(levels)
    maxima = np.zeros(len(levels))
    with (target/"pages.bin").open("xb") as output:
        for index, (triangles, positions) in enumerate(arrays(mesh, cells, tiles)):
            patches = split(triangles, positions, cells) + np.asarray(nodes[index]["translation"], dtype="<f4")
            require(np.isfinite(patches).all(), "Nonfinite patch")
            heights = patches[:, :, 1].reshape(-1, PATCH+1, PATCH+1)
            errors = np.maximum.accumulate(np.stack([grid.vertical_error(heights, step)
                                                     for step in LEVELS], axis=1), axis=1)
            require(np.isfinite(errors).all() and np.all(errors[:, 0] == 0), "Nonfinite or inexact leaf")
            maxima = np.maximum(maxima, errors.max(axis=0))
            for patch, bounds in zip(patches, errors):
                lo, hi = patch.min(axis=0), patch.max(axis=0)
                for level, (used, indices) in enumerate(levels):
                    payload = patch[used].astype("<f4", copy=False).tobytes()+indices
                    require(len(payload) <= 32768, "Oversized geometry page")
                    records.extend(RECORD.pack(output.tell(), len(payload), len(used), len(indices)//2, level,
                                               *lo, *hi, bounds[level], hashlib.sha256(payload).digest()))
                    padding = (-len(payload)) % ALIGN
                    output.write(payload)
                    output.write(bytes(padding))
                    totals[level] += len(payload)+padding
    require(len(records) == HEADER.size+groups*len(LEVELS)*RECORD.size, "Missing patches")
    records.extend(hashlib.sha256(records).digest())
    with (target/"hierarchy.bin").open("xb") as stream:
        stream.write(records)
    save(target/"manifest.json", dict(schema="RVX.GridHierarchy.v1", source=workload, patches=groups,
         sourceTriangles=summary["uniqueTriangles"], sourceReport=digest(source/"report.json"),
         levels=[dict(step=s, trianglesPerPatch=len(indices)//6, bytes=totals[i], maxError=float(maxima[i]))
                 for i, (s, (_, indices)) in enumerate(zip(LEVELS, levels))],
         files={name:digest(target/name) for name in ("hierarchy.bin", "pages.bin", "route.json")},
         tools={name:digest(Path(__file__).with_name(name)) for name in ("pack.py", "grid.py", "cooked.py")}))
    print(groups, "patch groups, level bytes", totals, "maximum vertical errors", maxima)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("workload")
    parser.add_argument("tag")
    pack(**vars(parser.parse_args()))

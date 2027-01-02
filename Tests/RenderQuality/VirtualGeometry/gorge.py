"""Vulkan 2K source-material / motion controls on the two native Rainfall Gorge rock meshes."""
import argparse
import hashlib
import json
import mmap
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

import numpy as np

from cooked import require
from leaves import decode
from resident import EXE, commands
from stage import ROOT, digest, save

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/"GorgeGeometry"))
import geometry_projection as geo

HOME = ROOT/"build/DXRecovery"
MANIFEST = geo.PACKAGE/"renderverse-samples.json"
MODEL = geo.PACKAGE/"cooked"/geo.MODEL_ID/"scene.rva"
MESH = MODEL.parent/"scene.rvdeps/meshes.rva"
SOURCE = "d26acb330b34e52aa8b5205dedfbf959070e4f9ee52333cacafc53d0323b93c6"


def inputs():
    model = geo._fields(MODEL.read_bytes())
    require((MODEL.parent/bytes.fromhex(model["meshArtifact"]).decode()).resolve() == MESH, "Wrong mesh binding")
    with MESH.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        require(hashlib.sha256(data).hexdigest() == SOURCE, "Gorge mesh changed")
        meshes = {i: geo._read_mesh(data, i) for i in geo.MESH_INDICES}
        materials = []
        first = 0
        for index in range(395):
            first = geo._locate(data, f"RVX_MESH_{index}_BEGIN".encode(), first)
            end = geo._locate(data, f"RVX_MESH_{index}_INDEX_DATA_BEGIN".encode(), first)
            fields = geo._fields(data[first:end])
            materials.append(int(fields[f"mesh.{index}.subMesh.0.materialId"]))
            first = end
    records = geo._instances(model, meshes)
    require([sum(n["meshIndex"] == i for n in records) for i in geo.MESH_INDICES] == [9, 15] and
            all(n["worldDeterminant"] > 0.0 for n in records) and
            [materials[i] for i in geo.MESH_INDICES] == [11, 12], "Unexpected rock instances or materials")
    sample = next(s for s in json.loads(MANIFEST.read_bytes())["samples"] if s["id"] == "rainfall-gorge")
    bookmarks = {b["id"]: b for b in sample["cameraBookmarks"]}
    return meshes, records, materials, bookmarks


def expand(meshes, records, companion, limit, materials):
    table, source = decode(companion.read_bytes(), SOURCE, limit, 2075964, material_table=materials)
    local = {}
    for index, mesh in meshes.items():
        leaves = table[table[:, 0] == index]
        start = int(leaves[0, 3])
        order = source[start:start+len(mesh.triangles)]
        require(int(leaves[:, 4].sum()) == len(order) and np.array_equal(np.sort(order), np.arange(len(mesh.triangles))),
                "Rock triangle permutation changed")
        triangles = mesh.triangles[order].reshape(-1)
        offsets = (leaves[:, 3]-start)*3
        require(np.array_equal(bounds(mesh.positions[triangles], offsets), leaves[:, 5:].view("<f4")),
                "Invalid source bounds")
        inverse = np.empty(len(order), dtype="<u4")
        inverse[order] = np.repeat(np.arange(len(leaves)), leaves[:, 4].astype(int))
        local[index] = leaves, triangles, offsets, inverse
    expanded, originals, source_leaves = [], [], []
    base = first = 0
    for ordinal, node in enumerate(records):
        index = node["meshIndex"]
        leaves, indices, offsets, inverse = local[index]
        matrix = np.asarray(node["worldMatrix"], dtype="<f4").astype(float)
        world = transform(meshes[index].positions, matrix)
        entry = leaves.copy()
        entry[:, 0] = ordinal
        entry[:, 5:].view("<f4")[:] = bounds(world[indices], offsets)
        expanded.append(entry)
        originals.append((meshes[index].triangles + base).astype("<u4"))
        source_leaves.append(inverse + first)
        first += len(leaves)
        base += len(world)
    return np.concatenate(expanded), np.concatenate(originals), np.concatenate(source_leaves)


def bounds(triangles, offsets):
    return np.column_stack((np.minimum.reduceat(triangles, offsets, axis=0),
                            np.maximum.reduceat(triangles, offsets, axis=0)))


def transform(positions, matrix):
    x, y, z = positions.T
    return np.column_stack([x*a+y*b+z*c+d for a, b, c, d in matrix[:3]]).astype("<f4")


def cameras(bookmark, mode):
    current = geo._view_projection(bookmark, geo.EXTENT)
    if mode == "analytic":
        # Offset exactly in clip XY relative to W. Every foreground pixel has
        # a known current-minus-previous NDC shift, including its direction.
        previous = current.copy()
        previous[:, 0] -= current[:, 3] / 512
        previous[:, 1] += current[:, 3] / 256
    elif mode == "still":
        previous = current
    else:
        # Keep both cameras parallel. Only the current frame is rasterized.
        moved = dict(bookmark)
        for k in ("position", "target"):
            moved[k] = np.asarray(bookmark[k]) + [-0.04, 0., 0.03]
        previous = geo._view_projection(moved, geo.EXTENT)
        if mode == "jitter":
            current = geo._apply_jitter(current, (0.25, -0.25), geo.EXTENT)
            previous = geo._apply_jitter(previous, (-0.25, 0.25), geo.EXTENT)
    return current.T.astype("<f4"), previous.T.astype("<f4")


def encode(records, current, previous):
    raw = bytearray(struct.pack("<8sI", b"RVXVIEW2", len(records)))
    raw += current.tobytes() + previous.tobytes() + bytes.fromhex(SOURCE)
    for n in records:
        raw += struct.pack("<II", n["meshIndex"], n["materialIndex"])
        raw += np.asarray(n["worldMatrix"], dtype="<f4")[:3].tobytes()
    return raw


def invoke(args, folder):
    env = {k:v for k, v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    with (folder/"host.log").open("xb") as stream:
        result = subprocess.run([str(a) for a in args], cwd=folder, stdout=stream, stderr=subprocess.STDOUT,
                                env=env, timeout=300)
    return result.returncode, (folder/"host.log").read_text(encoding="utf8", errors="replace")


def malformed(folder, raw, companion, backend):
    results = {}
    for name, offset, value, message in (
        ("count", 8, struct.pack("<I", 1), "node count"),
        ("nan", 76, struct.pack("<f", float("nan")), "non-finite"),
        ("singular", 180, bytes(12), "Singular or mirrored"),
        ("material", 176, struct.pack("<I", 777), "source material identity"),
        ("digest", 140, bytes(32), "source digest mismatch"),
        ("mesh", 172, struct.pack("<I", 395), "missing mesh"),
    ):
        arm = folder/("reject-"+name)
        arm.mkdir()
        view = arm/"view.bin"
        view.write_bytes(raw[:offset]+value+raw[offset+len(value):])
        code, log = invoke([EXE, backend, MESH, companion, view], arm)
        require(code == 2 and message in log and "Selected GPU" not in log, "Bad rejection: "+name)
        results[name] = digest(arm/"host.log")
    return results


def stable_commands(expected, originals, source_leaves, compact):
    # CPU reference uses boolean selection over the whole scene, then
    # scatters to block heads. The GPU scans each local block in parallel.
    enabled = expected[source_leaves, 0] > 0
    heads = np.arange(0, len(enabled), 256)
    counts = np.add.reduceat(enabled, heads)
    dest = np.repeat(heads-np.cumsum(counts)+counts, counts) + np.arange(counts.sum())
    indices = np.zeros_like(originals)
    indices[dest] = originals[enabled]
    commands = np.zeros((len(heads)+int(compact), 5), "<u4")
    selected = np.nonzero(counts)[0] if compact else np.arange(len(counts))
    draws = commands[int(compact):int(compact)+len(selected)]
    draws[:, 0] = 3*counts[selected]
    draws[:, 1] = 1
    draws[:, 2] = 3*heads[selected]
    if compact:
        commands[0, 0] = len(draws)
    return len(draws), hashlib.sha256(indices).hexdigest(), hashlib.sha256(commands).hexdigest()


def compare(arm, companion, raw, expected, compact, mode, stable=None, backend="vulkan"):
    arm.mkdir()
    view = arm/"view.bin"
    view.write_bytes(raw)
    options = ["--compact"] if compact else []
    if stable:
        options = ["--stable-compact" if compact else "--stable"]
    args = [EXE, backend, MESH, companion, view] + options
    code, log = invoke(args, arm)
    adapter = re.search(r"Selected GPU: ([^\r\n]+)", log)
    require(adapter and not re.search(r"\[(?:error|critical)\]", log, re.I), f"No clean submission: {arm}")
    match, = re.findall(r"^RVX_VG_SURFACE (.+)$", log, re.MULTILINE)
    surface = json.loads(match)
    if mode == "analytic":
        for key in ("motionMin", "motionMax"):
            error = np.abs(np.asarray(surface[key]) - [1/512, -1/256]) * (np.asarray(geo.EXTENT) / 2)
            require(np.max(error) < 0.02, f"Camera motion magnitude or sign failed: {arm} {error} pixels")
    row, = re.findall(r"^RVX_VG_RESULT (.+)$", log, re.MULTILINE)
    total, visible, triangles, covered, command_hash, depth, material = row.split()
    emitted = expected[expected[:, 0] != 0] if compact and not stable else expected
    if stable:
        scan, = re.findall(r"^RVX_VG_STABLE (.+)$", log, re.MULTILINE)
        count, index_hash, draws_hash = scan.split()
        require((int(count), index_hash, draws_hash) == stable, f"Wrong ordered GPU draw stream: {arm}")
    require(int(total) == len(expected) and int(visible) == np.count_nonzero(expected[:, 0]) and
            int(triangles)*3 == expected[:, 0].sum() and
            hashlib.sha256(emitted.tobytes()).hexdigest() == command_hash, f"Wrong GPU commands: {arm}")
    require(set(surface["materials"]) == {"11", "12"} and sum(surface["materials"].values()) == int(covered)
            and (surface["motionPixels"] == 0 if mode == "still" else surface["motionPixels"] > 100),
            f"Material identity or motion failed: {arm}")
    exact = code == 0 and all(surface[k] == 0 for k in ("depthDiff", "coverageDiff", "materialDiff", "normalDiff",
                                                      "uvDiff", "velocityDiff", "invalidPixels"))
    result = dict(arm=arm.name, exitCode=code, adapter=adapter[1], view=digest(view), log=digest(arm/"host.log"),
                  total=int(total), visible=int(visible), triangles=int(triangles), covered=int(covered),
                  commandHash=command_hash, ordered=stable, directDepth=depth, directMaterial=material, exact=exact,
                  **surface)
    save(arm/"result.json", result)
    print(arm.name, triangles, covered, surface, flush=True)
    return result


def run(tag, stable, backend):
    require(re.fullmatch(r"[a-z][a-z0-9-]{0,45}", tag) and HOME.resolve() == HOME, "Bad tag")
    folder = HOME/tag
    folder.mkdir(exist_ok=False)
    companions = {n:HOME/f"gorge-{n}/geometry.rvvg" for n in (128, 64)}
    inputs_to_pin = [EXE, MANIFEST, MODEL, MESH, *companions.values(), *EXE.parent.glob("*.dll"),
                     *Path(__file__).resolve().parent.glob("*.py"), Path(geo.__file__).resolve(),
                     Path(__file__).resolve().with_name("Resident.cpp"), ROOT/"Tests/Common/VirtualGeometryNative.h",
                     ROOT/"Tests/Common/VirtualGeometryStable.h"]
    pins = {p.relative_to(ROOT).as_posix():digest(p) for p in inputs_to_pin}
    meshes, records, materials, bookmarks = inputs()
    save(folder/"launch.json", dict(pins=pins, records=records, extent=geo.EXTENT, bookmarks=bookmarks,
                                   backend=backend, stable=stable))
    expanded = {size:expand(meshes, records, path, size, materials) for size, path in companions.items()}
    nodes = [dict(mesh=i, translation=[0., 0., 0.]) for i in range(len(records))]
    negative = malformed(folder, encode(records, *cameras(bookmarks["hero"], "motion")), companions[128], backend)
    results = []
    references = {}
    for name in ("hero", "forest"):
        for mode in ("motion", "still", "jitter", "analytic"):
            matrix, previous = cameras(bookmarks[name], mode)
            raw = encode(records, matrix, previous)
            for size in ((128, 64) if mode == "motion" else (128,)):
                table, original, inverse = expanded[size]
                expected = commands(matrix, nodes, table)
                for compact in (False, True):
                    arm = folder/f"{name}-{mode}-{size}-{'compact' if compact else 'fixed'}"
                    scan = stable_commands(expected, original, inverse, compact) if stable else None
                    result = compare(arm, companions[size], raw, expected, compact, mode, scan, backend)
                    key = (name, mode == "jitter")
                    pair = (result["directDepth"], result["directMaterial"])
                    require(references.setdefault(key, pair) == pair, "Unstable direct control")
                    results.append(result)
    for path, value in pins.items():
        require(digest(ROOT/path) == value, "Input drift: "+path)
    require(all(sum(r["materials"][k] for r in results) > 100 for k in ("11", "12")), "Insufficient coverage")
    save(folder/"result.json", dict(schema="RVX.Gorge.Resident.v2", backend=backend, negative=negative, results=results,
         instances=len(records), expandedTriangles=sum(len(meshes[n["meshIndex"]].triangles) for n in records),
         launch=digest(folder/"launch.json"), exact=sum(r["exact"] for r in results)))
    require(all(r["exact"] for r in results), "Lossless surface gate failed. See per-arm reports.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("vulkan", "dx12"), default="vulkan")
    parser.add_argument("--stable", action="store_true")
    run(**vars(parser.parse_args()))

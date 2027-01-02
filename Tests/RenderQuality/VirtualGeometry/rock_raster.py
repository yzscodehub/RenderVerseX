"""Non-grid LOD replay. Index substitutions never change the source surface streams or BLAS input."""
import argparse
from collections import Counter
import hashlib
import json
import math
from pathlib import Path
import re
import struct

import numpy as np

from cooked import require
import gorge
from resident import EXE, commands
import rock_cut
from stage import ROOT, digest, save

HERE = Path(__file__).resolve().parent
WIDTH, HEIGHT = gorge.geo.EXTENT
BUDGET = 1.0
LEVELS = ("original", "fine", "coarse")
FORMATS = {"depth": ("<f4", 1), "material": ("<u4", 1), "normal": ("<f4", 4),
           "uv": ("<f4", 2), "velocity": ("<f4", 2)}


def bind(magic, view, body):
    data = magic+bytes.fromhex(gorge.SOURCE)+hashlib.sha256(view).digest()+body
    return data + hashlib.sha256(data).digest()


def envelope(clip, pairs, ids):
    """Bound screen displacement for every barycentric point, even on a removed face.

    These are the actual world-space float32 positions, after nonuniform scaling.
    The post-collapse endpoint is a member of the same group. W has to remain
    positive for every convex combination, including the paired previous view.
    """
    if not len(pairs):
        return 0.0
    points = clip[ids]
    near = points[:, 3].min()
    if near <= 1.e-4 or points[:, 2].min() <= 0 or (points[:, 3]-points[:, 2]).min() <= 1.e-5:
        return math.inf
    # The sign of delta-W is immaterial in this conservative interval bound.
    extent = np.max(np.abs(points[:, :2]/points[:, 3, None]), axis=0)
    delta = np.abs(clip[pairs[:, 0]]-clip[pairs[:, 1]])
    pixels = (delta[:, :2]+delta[:, 3, None]*extent)*[WIDTH/2, HEIGHT/2]/near
    return float(np.linalg.norm(pixels, axis=1).max()) * (1 + 1.e-10) + 1.e-6


def occupied(clip, faces, width=WIDTH, height=HEIGHT):
    """Conservative screen rectangles for all triangles of the other material."""
    points = clip[faces]
    in_front = points[:, :, 3] > 1.e-4
    if (in_front.any(1) & ~in_front.all(1)).any():
        return np.ones((height, width), bool)
    points = points[in_front.all(1)]
    if not len(points):
        return np.zeros((height, width), bool)
    pixels = (points[:, :, :2]/points[:, :, 3, None]+1.)*[width/2, height/2]
    lo = np.clip(np.floor(pixels.min(axis=1)-1), 0, [width, height]).astype(int)
    hi = np.clip(np.ceil(pixels.max(axis=1)+1), 0, [width, height]).astype(int)
    rectangles = np.zeros((height+1, width+1), np.int32)
    for x, y, weight in ((lo, lo, 1), (lo, hi, -1), (hi, lo, -1), (hi, hi, 1)):
        np.add.at(rectangles, (y[:, 1], x[:, 0]), weight)
    rectangles.cumsum(axis=1, out=rectangles)
    rectangles.cumsum(axis=0, out=rectangles)
    return rectangles[:-1, :-1] > 0


def touches(clip, ids, mask):
    """Projection of every face before and after this group's contractions."""
    p = clip[ids]
    if np.any(p[:, 3] <= 1.e-4):
        return True
    height, width = mask.shape
    pixels = (p[:, :2]/p[:, 3, None]+1.)*[width/2, height/2]
    x, y = np.clip(np.floor(pixels.min(0)-1), 0, [width, height]).astype(int)
    right, top = np.clip(np.ceil(pixels.max(0)+1), 0, [width, height]).astype(int)
    return bool(mask[y:top, x:right].any())


def choice(policy, ordinal, group, clip, ids, locks=None):
    if policy == "original" or group.coarse is None:
        return "original", 0.
    for level in ("coarse", "fine"):
        pairs = getattr(group, level+"_pairs")
        bound = max(envelope(c, pairs, ids) for c in clip)
        if policy == "budget" and bound <= BUDGET:
            if locks is not None and any(touches(c, ids, mask) for c, mask in zip(clip, locks, strict=True)):
                return "original", 0.
            return level, bound
        if policy == "stress" and ordinal % 3 == LEVELS.index(level):
            return level, bound
    return "original", 0.


def camera(bookmarks, view):
    if view != "distant":
        return bookmarks[view]
    base = dict(bookmarks["hero"])
    target = np.asarray(base["target"])
    base["position"] = (target+8*(base["position"]-target)).tolist()
    return base


def prepare(meshes, records, groups, matrix, previous, policy):
    require(policy in ("original", "budget", "stress"), "Unknown selection policy")
    view = gorge.encode(records, matrix, previous)
    body = bytearray()
    draws, indices, inverse, details = [], [], [], []
    first_vertex = first_leaf = 0
    locks = None
    if policy == "budget":
        # 212 is always at source resolution. Test both frames so the guard
        # cannot disappear for a single frame when the camera moves.
        blockers = [gorge.transform(meshes[212].positions, np.asarray(r["worldMatrix"], dtype="<f4").astype(float))
                    for r in records if r["meshIndex"] == 212]
        blocker_faces = np.concatenate([meshes[212].triangles+i*len(b) for i, b in enumerate(blockers)])
        world = np.concatenate(blockers)
        homogeneous = np.column_stack((world, np.ones(len(world))))
        locks = [occupied(homogeneous @ m.T, blocker_faces) for m in (matrix, previous)]
    for n, record in enumerate(records):
        i = record["meshIndex"]
        mesh = meshes[i]
        world = gorge.transform(mesh.positions, np.asarray(record["worldMatrix"], dtype="<f4").astype(float))
        homogeneous = np.column_stack((world, np.ones(len(world))))
        clip = [homogeneous @ camera.T for camera in (matrix, previous)]
        leaves = (len(mesh.triangles)+127)//128
        source = np.empty(len(mesh.triangles), "<u4")
        faces = mesh.triangles.copy()
        live = np.ones(len(faces), dtype=bool)
        collapsed = []
        for g, group in enumerate(groups[i]):
            ordinals = group.ordinals
            source[ordinals] = 16*g + np.arange(len(ordinals))//128
            ids = np.unique(mesh.triangles[ordinals])
            level, error = choice(policy, len(details), group, clip, ids, locks)
            pairs = getattr(group, level+"_pairs", None)
            if pairs is not None:
                # Use the cooker-validated surviving faces for the expected IB.
                # C++ gets just the contractions and must reproduce it exactly.
                mapping = np.arange(len(world))
                mapping[pairs[:, 1]] = pairs[:, 0]
                remapped = mapping[mesh.triangles[ordinals]]
                valid = ~np.any(remapped == remapped[:, [1, 2, 0]], axis=1)
                require(np.array_equal(remapped[valid], getattr(group, level)), "Wrong collapse survivor set")
                faces[ordinals[valid]] = getattr(group, level)
                live[ordinals[~valid]] = False
                collapsed.append(np.column_stack((np.full(len(pairs), g), pairs)).astype("<u4"))
            details.append(dict(instance=n, group=g, mesh=i, level=level,
                                errorPixels=error if math.isfinite(error) else None))
        pairs = np.concatenate(collapsed) if collapsed else np.empty((0, 3), "<u4")
        body += struct.pack("<II", i, len(pairs))+pairs.tobytes()
        selection = faces[live]
        owners = source[live]
        counts = np.bincount(owners, minlength=leaves)
        require(len(counts) == leaves and np.all(counts > 0) and np.all(counts <= 128), "Invalid group cuts")
        offsets = np.cumsum(counts)-counts
        table = np.zeros((leaves, 11), "<u4")
        table[:, 0], table[:, 2] = n, mesh.material_index
        table[:, 3], table[:, 4] = offsets, counts
        corner = world[selection[np.argsort(owners, kind="stable")].reshape(-1)]
        table[:, 5:].view("<f4")[:] = gorge.bounds(corner, offsets*3)
        draws.append(table)
        indices.append((selection+first_vertex).astype("<u4"))
        inverse.append(owners+first_leaf)
        first_leaf += leaves
        first_vertex += len(world)
    original = np.concatenate(indices)
    stream_hash = hashlib.sha256(original).digest()
    table = np.concatenate(draws)
    nodes = [dict(mesh=i, translation=[0., 0., 0.]) for i in range(len(records))]
    visible = commands(matrix, nodes, table)
    expected = gorge.stable_commands(visible, original, np.concatenate(inverse), True)
    header = bytes.fromhex(rock_cut.COMPANION_SHA256)+struct.pack("<I", len(records))+stream_hash
    cut = bind(b"RVXROCK1", view, header+body)
    return view, cut, visible, expected, stream_hash.hex(), details


def read_buffers(folder):
    result = {}
    for key, (dtype, components) in FORMATS.items():
        path = folder/"buffers"/(key+".bin")
        require(path.stat().st_size == WIDTH*HEIGHT*components*4, "Invalid buffer size")
        shape = (HEIGHT, WIDTH) if components == 1 else (HEIGHT, WIDTH, components)
        result[key] = np.memmap(path, dtype=dtype, mode="r", shape=shape)
    return result


def outside(mask, control):
    """Count foreground pixels beyond a one-pixel dilation of the other silhouette."""
    pad = np.pad(control, 1)
    neighborhood = np.zeros_like(mask)
    height, width = mask.shape
    for dy in range(3):
        for dx in range(3):
            neighborhood |= pad[dy:dy+height, dx:dx+width]
    return int(np.count_nonzero(mask & ~neighborhood))


def differences(reference, candidate, bookmark):
    a, b = read_buffers(reference), read_buffers(candidate)
    x, y = a["depth"] < 1., b["depth"] < 1.
    same = x & y
    require(same.any(), "No common foreground")
    near, far = bookmark["nearPlane"], bookmark["farPlane"]

    def linear(z):
        return near*far/(far-z[same].astype(float)*(far-near))

    depth_error = np.abs(linear(a["depth"])-linear(b["depth"]))
    speed_error = np.linalg.norm((a["velocity"][same]-b["velocity"][same])*[WIDTH/2, HEIGHT/2], axis=1)
    normal_error = np.linalg.norm(a["normal"][same]-b["normal"][same], axis=1)
    uv_error = np.linalg.norm(a["uv"][same]-b["uv"][same], axis=1)
    stats = lambda v: dict(mean=float(v.mean()), p99=float(np.quantile(v, .99)), maximum=float(v.max()),
                           changed=int(np.count_nonzero(v)))
    return dict(lost=int(np.count_nonzero(x & ~y)), gained=int(np.count_nonzero(y & ~x)),
                beyondOnePixel=outside(x, y)+outside(y, x),
                materialMismatch=int(np.count_nonzero(a["material"][same] != b["material"][same])),
                depthMeters=stats(depth_error), motionPixels=stats(speed_error), normalL2=stats(normal_error),
                uvL2=stats(uv_error))


def replay(folder, backend, view, policy, meshes, records, groups, bookmark):
    arm = folder/f"{view}-{policy}"
    arm.mkdir()
    matrix, previous = gorge.cameras(bookmark, "motion")
    raw, cut, visible, expected, stream, details = prepare(meshes, records, groups, matrix, previous, policy)
    (arm/"view.bin").write_bytes(raw)
    (arm/"cut.bin").write_bytes(cut)
    save(arm/"selection.json", details)
    args = [EXE, backend, gorge.MESH, rock_cut.COMPANION, arm/"view.bin", "--rock", arm/"cut.bin", arm/"buffers"]
    code, log = gorge.invoke(args, arm)
    require(code == 0 and "Selected GPU: NVIDIA GeForce RTX 4070 Ti" in log and
            not re.search(r"\[(?:error|critical)\]", log, re.I), f"Rejected native cut: {arm}")
    row, = re.findall(r"^RVX_VG_RESULT (.+)$", log, re.MULTILINE)
    count, kept, triangles, covered, visibility_hash, depth, material = row.split()
    actual, = re.findall(r"^RVX_VG_STABLE (.+)$", log, re.MULTILINE)
    stable = actual.split()
    require(int(count) == len(visible) and int(kept) == np.count_nonzero(visible[:, 0]) and
            int(triangles)*3 == visible[:, 0].sum() and hashlib.sha256(visible).hexdigest() == visibility_hash,
            "Visible cluster oracle failed")
    require((int(stable[0]), stable[1], stable[2]) == expected, "Source ordered GPU indices or draw payload differ")
    surface, = re.findall(r"^RVX_VG_SURFACE (.+)$", log, re.MULTILINE)
    state = json.loads(surface)
    require(all(state[k] == 0 for k in ("depthDiff", "coverageDiff", "materialDiff", "normalDiff",
                                          "uvDiff", "velocityDiff", "invalidPixels")), "Selected cut mismatch")
    files = {p.name:digest(p) for p in (arm/"buffers").iterdir()}
    require(depth == files["depth.bin"] and material == files["material.bin"], "Wrong native exports")
    differences_to_full = None if policy == "original" else differences(folder/(view+"-original"), arm, bookmark)
    bounds = [d["errorPixels"] for d in details]
    peak = None if None in bounds else max(bounds)
    require(policy != "budget" or (peak is not None and peak <= BUDGET), "Projection budget exceeded")
    result = dict(view=view, policy=policy, backend=backend, levels=dict(Counter(d["level"] for d in details)),
                  peakBoundPixels=peak, actualTriangles=int(triangles), supportedPixels=int(covered), surface=state,
                  buffers=files, selectedIndexHash=stream, gpuIndices=stable[1], gpuCommands=stable[2],
                  visibleHash=visibility_hash, relativeToFull=differences_to_full,
                  cut=digest(arm/"cut.bin"), viewHash=digest(arm/"view.bin"), log=digest(arm/"host.log"),
                  selection=digest(arm/"selection.json"))
    save(arm/"result.json", result)
    print(view, policy, result["levels"], peak, triangles, "triangles, silhouette >1px",
          differences_to_full and differences_to_full["beyondOnePixel"], flush=True)
    return result


def negative(folder, backend):
    src = folder/"hero-original"
    intact = (src/"cut.bin").read_bytes()
    cases = [("damage", intact[:-1]+bytes([intact[-1]^1]), "checksum"),
             ("source", bytes(32), "source or view"),
             ("view", bytes(32), "source or view"),
             ("index", bytes(32), "source-order oracle"),
             ("instance", struct.pack("<I", 23), "node count")]
    results = {}
    for name, payload, reason in cases:
        if name != "damage":
            offset = {"source":8, "view":40, "instance":104, "index":108}[name]
            body = intact[:offset]+payload+intact[offset+len(payload):-32]
            payload = body+hashlib.sha256(body).digest()
        arm = folder/("reject-"+name)
        arm.mkdir()
        (arm/"cut.bin").write_bytes(payload)
        args = [EXE, backend, gorge.MESH, rock_cut.COMPANION, src/"view.bin", "--rock", arm/"cut.bin", arm/"invalid"]
        code, log = gorge.invoke(args, arm)
        require(code == 2 and reason in log and not (arm/"invalid").exists() and "Selected GPU" not in log,
                "Malformed cut was not rejected: "+name)
        results[name] = digest(arm/"host.log")
    return results


def run(tag, backend):
    require(gorge.HOME.resolve() == gorge.HOME and re.fullmatch("[a-z][a-z0-9-]{0,45}", tag), "Bad tag")
    folder = gorge.HOME/tag
    folder.mkdir()
    files = [gorge.MESH, gorge.MODEL, gorge.MANIFEST, rock_cut.COLLAPSES, rock_cut.COMPANION, EXE,
             *EXE.parent.glob("*.dll"), HERE/"Resident.cpp", HERE/"RockRaster.h",
             ROOT/"Tests/Common/VirtualGeometryNative.h", ROOT/"Tests/Common/VirtualGeometryStable.h",
             Path(__file__).resolve(), HERE/"rock_cut.py", HERE/"gorge.py", HERE/"resident.py",
             Path(rock_cut.lod.__file__).resolve(), Path(gorge.geo.__file__).resolve()]
    pins = {p.relative_to(ROOT).as_posix():digest(p) for p in files}
    meshes, records, _, bookmarks = gorge.inputs()
    groups = rock_cut.build(meshes)
    save(folder/"inputs.json", dict(backend=backend, pins=pins, instances=records, pixelBudget=BUDGET,
                                    generatedCamera=camera(bookmarks, "distant")))
    results = []
    for view in ("hero", "forest", "distant"):
        for policy in ("original", "budget", "stress"):
            results.append(replay(folder, backend, view, policy, meshes, records, groups, camera(bookmarks, view)))
    for path, value in pins.items():
        require(digest(ROOT/path) == value, "Input drift: "+path)
    rejects = negative(folder, backend)
    budget = [r for r in results if r["policy"] == "budget"]
    mixed = any("original" in r["levels"] and len(r["levels"]) > 1 for r in budget)
    require(all(r["levels"].get("original", 0) >= 150 for r in results), "212 must remain full resolution")
    clean = all(r["relativeToFull"]["beyondOnePixel"] == 0 and
                r["relativeToFull"]["materialMismatch"] == 0 for r in budget)
    save(folder/"result.json", dict(schema="RVX.Gorge.NativeCut.v1", backend=backend, results=results,
                                    inputs=digest(folder/"inputs.json"), negative=rejects, mixed=mixed, clean=clean))
    require(mixed and clean, "Material identity or one-pixel (8-neighbor) silhouette budget missed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12", "vulkan"), required=True)
    run(**vars(parser.parse_args()))

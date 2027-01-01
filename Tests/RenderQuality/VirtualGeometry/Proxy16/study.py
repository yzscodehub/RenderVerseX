"""Compare full-precision proxy layouts at the same 2K camera and on the same finite segments."""
import argparse
from collections import Counter
import csv
from hashlib import sha256
import json
import math
from pathlib import Path
import re
import struct
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import gorge
import rock_proxy
from cooked import require
from resident import EXE
from rock_raster import bind
from stage import HOME, ROOT, digest, save

LAYOUTS = ("source32", "parts32", "parts16")
ORDERED = ("source32", "order32", "order16")
ARCHIVE = gorge.HOME/"pages-cook-128/geometry.rvpages"
ARCHIVE_SHA = "d1ff42de1036f75dea6a935e38b6881df79da37351ed1e1bd82f22b14a9e25cf"
PAGE = struct.Struct("<8IQ2I32s")
PHYSICAL = {211: range(245, 283), 212: range(283, 288)}
# Replay cut identities from the earlier validated raster runs. The cut bytes
# bind each request. The executable and the geometry are verified independently.
CUTS = {
    "dx12": ("cut-checked-dx12", "7a16e811a4e11889358d6803544bd2b749797fd35b3ca762bed73ec77f39b4d6"),
    "vulkan": ("gorge-cut-vulkan", "b8f5689882849d42fb5180790a3e6e4eabfd60414cf4e1d1cd2c7af7ff7d8875")
}
INVALID = 0xffffffff


def read(path):
    return json.loads(path.read_bytes())


def cut_ids(backend, pins):
    name, expected = CUTS[backend]
    root = gorge.HOME/name
    path = root/"result.json"
    require(digest(path) == expected, "Changed cut receipt")
    pins[path] = expected
    report = read(path)
    require(report["schema"] == "RVX.Gorge.NativeCut.v1" and report["backend"] == backend and
            report["mixed"] and len(report["results"]) == 9, "Wrong cut inventory")
    result = {}
    for row in report["results"]:
        path = root/(row["view"]+"-"+row["policy"])/"cut.bin"
        data = path.read_bytes()
        key = sha256(data).hexdigest()
        require(data[:8] == b"RVXROCK1" and data[8:40].hex() == gorge.SOURCE and
                key == row["cut"] and sha256(data[:-32]).digest() == data[-32:], "Unbound cut bytes")
        pins[path] = key
        require(result.setdefault(int(key[:8], 16), key) == key, "Cut identifier collision")
    require(len(result) == 7, "Incomplete replay")
    return result


def pages(data, meshes):
    require(sha256(data).hexdigest() == ARCHIVE_SHA, "Unexpected archive bytes")
    groups = {}
    for index, ids in PHYSICAL.items():
        mesh = meshes[index]
        blocks = []
        for page in ids:
            entry = PAGE.unpack_from(data, 128+page*PAGE.size)
            offset, size, count, expected = entry[8:]
            payload = data[offset:offset+size]
            require(entry[:3] == (index, 0, mesh.material_index) and size == count*16 and
                    sha256(payload).digest() == expected, "Unexpected selected page")
            records = np.frombuffer(payload, "<u4").reshape(-1, 4)
            require(np.all(records[:, 0] < len(mesh.triangles)) and
                    np.array_equal(mesh.triangles[records[:, 0]], records[:, 1:]), "Source triangle mismatch")
            blocks.append(records[:, 0])
        order = np.concatenate(blocks)
        require(np.array_equal(np.sort(order), np.arange(len(mesh.triangles))), "Missing or duplicated source face")
        groups[index] = [np.concatenate(blocks[:20]), np.concatenate(blocks[20:])] if index == 211 else [order]
    return groups


def block_inventory(index, part, mesh, ordinals, narrow):
    faces = mesh.triangles[ordinals]
    vertices, remap = np.unique(faces.ravel(), return_inverse=True)
    require(len(vertices) > 0 and (not narrow or len(vertices) <= 65536), "Proxy index overflow or empty block")
    points = np.asarray(mesh.positions[vertices], "<f4")
    elements = np.asarray(remap, "<u2" if narrow else "<u4")
    require(np.array_equal(vertices[elements].reshape(-1, 3), faces), "Changed topology after packing")
    return dict(mesh=index, part=part, vertices=len(points), triangles=len(faces), vbBytes=points.nbytes,
                ibBytes=elements.nbytes, positionSha256=sha256(points).hexdigest(),
                indexSha256=sha256(elements).hexdigest(), ordinalSha256=sha256(ordinals.astype("<u4")).hexdigest())


def expected_layout(meshes, groups, layout):
    require(layout in LAYOUTS+ORDERED, "Unknown proxy layout")
    return [block_inventory(index, part, meshes[index], np.sort(values) if layout.startswith("order") else values,
                            layout.endswith("16"))
            for index in PHYSICAL
            for part, values in enumerate(groups[index] if layout != "source32"
                                          else [np.arange(len(meshes[index].triangles))])]


def shared_edges(faces, left, right):
    """Return only actual edges used on both sides, with a source face for each."""
    def unique_edges(part):
        # Pair the two other corners for each opposite vertex. The sorted
        # endpoints give an orientation-independent 64-bit key.
        tri = faces[part].astype(np.uint64)
        a, b = tri[:, [1, 2, 0]], tri[:, [2, 0, 1]]
        keys = (np.minimum(a, b) << 32) | np.maximum(a, b)
        unique, flat = np.unique(keys.ravel(), return_index=True)
        return unique, flat
    a, i = unique_edges(left)
    b, j = unique_edges(right)
    keys, first, second = np.intersect1d(a, b, assume_unique=True, return_indices=True)
    for key, l, r in zip(keys, i[first], j[second], strict=True):
        edge = (int(key) >> 32, int(key) & 0xffffffff)
        if edge[0] != edge[1]:
            yield edge, ((int(left[l//3]), int(l%3)), (int(right[r//3]), int(r%3)))


def seam_cases(scene, groups):
    """Hit both sides of the partition near a shared edge. Bracket contact by 0.3 mm."""
    index, mesh, triangles, *_ = next(s for s in scene if s[1].index == 211)
    a, b = groups[211]
    rays, answers, selected = [], [], []
    used = set()
    for edge, sides in shared_edges(mesh.triangles, a, b):
        if any(face in used for face, _ in sides):
            continue
        samples, expected = [], []
        for face, opposite in sides:
            vertices = triangles[face]
            normal = np.cross(vertices[1]-vertices[0], vertices[2]-vertices[0])
            if np.linalg.norm(normal) < 1.e-8:
                continue
            normal /= np.linalg.norm(normal)
            weights = np.full(3, .46)
            weights[opposite] = .08
            target = weights @ vertices
            ray = np.array([*(target + .012*normal), .0001, *-normal, .0123], dtype="<f4")
            hit = rock_proxy.cast(scene, ray.astype(float))
            if hit["instance"] != index or hit["primitive"] != face or hit["margin"] < .05:
                continue
            front = ray.copy()
            front[7] = .0117
            miss = rock_proxy.cast(scene, front.astype(float))
            if miss["hit"]:
                continue
            samples.extend([ray, front])
            expected.extend([hit, miss])
        if len(samples) != 4:
            continue
        rays.extend(samples)
        answers.extend(expected)
        faces = [face for face, _ in sides]
        selected.append(dict(edge=edge, faces=faces))
        used.update(faces)
        if len(selected) == 3:
            break
    require(len(selected) == 3, "Insufficient paired boundary contacts")
    return np.asarray(rays, "<f4"), answers, selected


def read_raster(folder, info, expected, records, backend, narrow):
    expected_draws = [dict(instance=i, mesh=x["mesh"], part=x["part"], indexCount=3*x["triangles"])
                      for i, n in enumerate(records) for x in expected if x["mesh"] == n["meshIndex"]]
    require(info["schema"] == "RVX.Proxy16.Raster.v1" and info["backend"] == backend and
            (info["width"], info["height"], info["depthFormat"], info["motionFormat"]) ==
            (2560, 1440, "D32_FLOAT", "RG32_FLOAT") and
            info["indexType"] == ("R16_UINT" if narrow else "R32_UINT") and
            info["drawRecords"] == expected_draws and info["draws"] == len(expected_draws) and
            info["triangles"] == 1683858 and info["blocks"] == len(expected) and
            info["instances"] == 24 and info["completion"] > 0 and not info["nativeWarningErrorCorruptionCount"],
            "Wrong submitted primitive, transform or surface inventory")
    require(digest(folder/"depth.d32") == info["depthSha256"] and
            digest(folder/"motion.bin") == info["motionSha256"], "Unbound depth or motion readback")
    depth = np.fromfile(folder/"depth.d32", "<f4").reshape(1440, 2560)
    velocity = np.fromfile(folder/"motion.bin", "<f4").reshape(1440, 2560, 2)
    require(np.isfinite(depth).all() and np.all((depth >= 0) & (depth <= 1)) and np.isfinite(velocity).all() and
            np.count_nonzero(depth < 1) == info["covered"] > 100000 and not velocity[depth == 1].any() and
            np.any(velocity != 0, axis=2).sum() == info["motionPixels"] > 100000, "Missing raster signal")
    return depth, velocity


def compare(reference, candidate):
    z, v = reference
    z2, v2 = candidate
    require(z.shape == z2.shape == v.shape[:2] == v2.shape[:2] and v.shape == v2.shape and v.shape[-1] == 2,
            "Unequal raster shapes")
    delta = np.hypot((v[..., 0]-v2[..., 0])*1280., (v[..., 1]-v2[..., 1])*720.)
    return dict(depthDifferences=int(np.count_nonzero(z.view("<u4") != z2.view("<u4"))),
                coverageDifferences=int(np.count_nonzero((z < 1) != (z2 < 1))),
                motionDifferences=int(np.any(v.view("<u4") != v2.view("<u4"), axis=2).sum()),
                peakMotionErrorPixels=float(np.max(delta)))


def check_trace(output, info, backend, adapter, cuts, rays, answers, blocks, expanded, narrow):
    require(info["schema"] == "RVX.Gorge.Proxy16.Trace.v1" and info["backend"] == backend and
            info["adapter"] == adapter and info["narrow"] is narrow and info["blocks"] == blocks and
            info["instances"] == 24 and info["tlasInstances"] == expanded and info["uniqueBLAS"] == blocks and
            info["rays"] == len(answers) and info["raySha256"] == sha256(rays).hexdigest() and
            info["shaderSha256"] == digest(rock_proxy.SHADER) and not info["nativeWarningErrorCorruptionCount"] and
            info["structuralHash"] and re.fullmatch("[0-9a-f]{64}", info["nativeInstanceRecordSha256"]) and
            info["hitsByMaterial"] == dict(Counter(str(x["material"]) for x in answers if x["hit"])) and
            info["misses"] == sum(not x["hit"] for x in answers), "Wrong hardware trace identity")
    maximum, last, stream = 0., 0, None
    for i, (cut, proof) in enumerate(zip(cuts, info["replays"], strict=True)):
        require(proof["cut"] == cut and proof["csv"] == f"cut-{cut}.csv" and
                proof["createdBLAS"] == proof["recordedBLAS"] == (0 if i else blocks) and
                proof["reusedBLAS"] == (blocks if i else 0) and proof["tlasGeneration"] > last and
                proof["tlasStorage"] and min(proof["blasBytes"], proof["tlasBytes"], proof["instanceBufferBytes"]) > 0
                and proof["totalTrackedResourceBytes"] >= proof["blasBytes"] + proof["tlasBytes"],
                "Bad AS build, reuse or storage report")
        last = proof["tlasGeneration"]
        path = output/proof["csv"]
        if stream is None:
            stream = digest(path)
        require(stream == digest(path), "Occlusion changed during cut replay")
        with path.open(encoding="ascii", newline="") as handle:
            for j, (row, target) in enumerate(zip(csv.DictReader(handle), answers, strict=True)):
                require(int(row["ray"]) == j and all(int(row[k]) == target[k]
                        for k in ("hit", "primitive", "instance", "material")), f"Changed hit at segment {j}")
                residual = abs(float(row["distance"])-target["distance"])
                require(math.isfinite(residual) and residual < .0002, "Changed finite segment distance")
                maximum = max(maximum, residual)
    return dict(hitSha256=stream, peakDistanceErrorMeters=maximum, trackedASOwnerBytes=proof["totalTrackedResourceBytes"])


def check_geometry(doc, mode, expected, damaged):
    require(doc["schema"] == "RVX.Proxy16.Geometry.v1" and doc["mode"] == mode and
            doc["narrow"] is (mode.endswith("16") and not damaged) and doc["blocks"] == expected and
            doc["geometryBytes"] == sum(x["vbBytes"] + x["ibBytes"] for x in expected),
            "Changed typed source order, vertex data, ordinal mapping or byte count")
    if damaged:
        require(doc["fallback"] == "corrupt" and doc["failedPage"] == 287 and doc["requested"] == 43 and
                doc["validated"] == 42, "Damage did not cause late full rollback")
    else:
        require(not doc["fallback"] and doc["failedPage"] == INVALID and
                doc["requested"] == doc["validated"] == (0 if mode == "source32" else 43),
                "Unplanned archive fallback or missing page requests")
    require(doc["peakPayload"] == (0 if mode == "source32" else 12*65536), "Wrong CPU payload bound")


def native(root, backend, views, mode, damaged, path, cuts, rays, answers, records, expected):
    arm = root/(views.name+"-"+("fault" if damaged else mode))
    arm.mkdir()
    out = arm/"native"
    args = [EXE, backend, "--proxy-typed", gorge.MESH, views/"view.bin", views/"rays.bin",
            rock_proxy.SHADER, out, path, mode]
    save(arm/"command.json", list(map(str, args)))
    code, log = gorge.invoke(args, arm)
    require(code == 0 and not re.search(r"\[(?:error|critical)\]", log, re.I) and
            re.findall(r"^RVX_PROXY16_CLEAN (.+)$", log, re.M) == [mode] and
            len(re.findall(r"\[\s*PASSED\s*\]\s+1 test\.", log)) == 1, "Hardware execution or shutdown failed")
    files = {"geometry.json", "raster.json", "trace.json", "motion.bin", "depth.d32"} | {f"cut-{i}.csv" for i in cuts}
    require({f.name for f in out.iterdir()} == files, "Missing or unexpected GPU output")
    geom, raster, trace = (read(out/name) for name in ("geometry.json", "raster.json", "trace.json"))
    check_geometry(geom, mode, expected, damaged)
    buffers = read_raster(out, raster, expected, records, backend, geom["narrow"])
    require("RTX 4070 Ti" in raster["adapter"], "Unexpected hardware")
    checks = check_trace(out, trace, backend, raster["adapter"], cuts, rays, answers, len(expected),
                         raster["draws"], geom["narrow"])
    hashes = {p.relative_to(arm).as_posix(): digest(p) for p in arm.rglob("*") if p.is_file()}
    return dict(label=arm.name, geometry=geom, raster=raster, trace=trace, files=hashes, checks=checks,
                trackedGeometryAndAS=geom["geometryBytes"]+checks["trackedASOwnerBytes"]), buffers


def run(tag, backend, ordered=False, holdout=False):
    require(Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and re.fullmatch("[a-z][a-z0-9-]{0,45}", tag),
            "Use a new checkout-local tag")
    root = HOME/tag
    root.mkdir()
    results = []
    doc = dict(schema="RVX.Gorge.TypedProxy.v1", backend=backend, status="invalid", qualified=False,
               scope="Opaque position-only buffers and manager-tracked AS resources, excluding the main material path.",
               results=results)
    try:
        sources = [EXE, *EXE.parent.glob("*.dll"), gorge.MESH, gorge.MODEL, gorge.MANIFEST, ARCHIVE,
                   *HERE.glob("*.h"), Path(__file__).resolve(), rock_proxy.SHADER, HERE.parent/"RockProxy.h",
                   HERE.parent/"Resident.cpp", HERE.parent/"RockRaster.h", Path(gorge.__file__).resolve(),
                   Path(gorge.geo.__file__).resolve(), Path(rock_proxy.__file__).resolve(), HERE.parent/"rock_raster.py",
                   ROOT/"Source/Runtime/ResourceRuntime/Private/Cooked/VirtualGeometryPageCache.cpp",
                   ROOT/"Source/Runtime/ResourceRuntime/Private/Cooked/VirtualGeometryPages.cpp"]
        pins = {p: digest(p) for p in sources}
        require(pins[ARCHIVE] == ARCHIVE_SHA, "Changed cooked archive")
        cuts = cut_ids(backend, pins)
        meshes, records, _, bookmarks = gorge.inputs()
        data = bytearray(ARCHIVE.read_bytes())
        groups = pages(data, meshes)
        modes = ORDERED if ordered else LAYOUTS
        layouts = {key: expected_layout(meshes, groups, key) for key in modes}
        scene = rock_proxy.project_scene(meshes, records, bookmarks)
        base, controls = rock_proxy.segments(scene)
        extra, contacts, faces = seam_cases(scene, groups)
        answers = controls+contacts
        rays = np.concatenate((base, extra)).astype("<f4")
        require(len(answers) == len(rays) == 60 and sum(r["offscreen"] for r in controls) >= 2,
                "Missing original finite segments or offscreen blockers")
        body = struct.pack("<II", len(rays), len(cuts))+np.array(list(cuts), "<u4").tobytes()+rays.tobytes()
        damaged = root/"fault.rvpages"
        data[PAGE.unpack_from(data, 128+287*PAGE.size)[8]] ^= 1
        with damaged.open("xb") as handle:
            handle.write(data)
        pins[damaged] = digest(damaged)
        doc.update(cuts=cuts, expected=answers, boundaryPairs=faces, layouts=layouts, ordered=ordered,
                   mainViewInstances=len(records), offscreenHits=sum(x["offscreen"] for x in answers))
        primary = ("hero", "forest")
        other = ("shore", "cascade", "vista", "walkthrough")
        require(set(bookmarks) == set(primary+other), "Unexpected authored camera inventory")
        selected = other if holdout else primary
        doc.update(holdout=holdout, cameras=selected)
        for name in selected:
            views = root/name
            views.mkdir()
            raw = gorge.encode(records, *gorge.cameras(bookmarks[name], "motion"))
            for file, payload in (("view.bin", raw), ("rays.bin", bind(b"RVXROCKR", raw, body))):
                with (views/file).open("xb") as handle:
                    handle.write(payload)
                pins[views/file] = digest(views/file)
            for layout in (*modes, "fault") if name == "hero" else modes:
                fault = layout == "fault"
                mode = modes[-1] if fault else layout
                expected = layouts["source32" if fault else layout]
                item, surfaces = native(root, backend, views, mode, fault, damaged if fault else ARCHIVE,
                                        cuts, rays, answers, records, expected)
                results.append(item)
                if layout == "source32":
                    original = surfaces
                    original_hit = item["checks"]["hitSha256"]
                if layout == modes[1]:
                    partition = surfaces
                item["versusSource"] = compare(original, surfaces)
                item["sameHitBytes"] = item["checks"]["hitSha256"] == original_hit
                if layout == modes[2]:
                    item["versusPartition32"] = compare(partition, surfaces)
                for file, expected_hash in item["files"].items():
                    pins[root/item["label"]/file] = expected_hash
                print(item["label"], item["geometry"]["geometryBytes"], item["trackedGeometryAndAS"],
                      item["versusSource"], flush=True)
            del original, partition, surfaces
        require(len(results) == len(selected)*3+int(not holdout) and
                len({v["raster"]["adapter"] for v in results}) == 1 and
                len({v["raster"]["depthSha256"] for v in results if v["label"].endswith("-source32")}) == len(selected),
                "Missing layout, device or camera controls")
        require(all(p.resolve(strict=True) == p and digest(p) == h for p, h in pins.items()),
                "Changed proxy input or result")
        doc["pins"] = {p.relative_to(ROOT).as_posix(): h for p, h in pins.items()}
        # No pixel-level tolerance is used to qualify an index width substitution.
        doc.update(status="measured", qualified=all(not any(v["versusSource"].values()) and
                   not any(v.get("versusPartition32", {}).values()) and v["sameHitBytes"] for v in results))
    except Exception as exc:
        doc["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        save(root/"result.json", doc)
    print("Exact typed proxy substitution:", doc["qualified"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12", "vulkan"), required=True)
    parser.add_argument("--ordered", action="store_true")
    parser.add_argument("--holdout", action="store_true", help="Test all other authored bookmarks")
    run(**vars(parser.parse_args()))

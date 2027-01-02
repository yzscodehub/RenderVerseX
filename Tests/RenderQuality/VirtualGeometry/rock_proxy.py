"""Shoot finite world-space segments at the original Gorge rocks under independently replayed raster cuts."""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import re
import struct

import numpy as np

from cooked import require
import gorge
from resident import EXE
from rock_raster import bind, camera
from stage import ROOT, digest, save

HERE = Path(__file__).resolve().parent
SHADER = HERE/"RockProxy.hlsl"
INVALID = 2**32-1


def project_scene(meshes, nodes, bookmarks):
    projections = [gorge.geo._view_projection(camera(bookmarks, k), gorge.geo.EXTENT) for k in ("hero", "forest")]
    scene = []
    for n, instance in enumerate(nodes):
        mesh = meshes[instance["meshIndex"]]
        transform = np.asarray(instance["worldMatrix"], dtype="<f4").astype(float)
        p = mesh.positions @ transform[:3, :3].T + transform[:3, 3]
        triangles = p[mesh.triangles]
        lo, hi = triangles.min(axis=1), triangles.max(axis=1)
        offscreen = all(gorge.geo._frustum_relation(instance["worldBounds"], matrix) == "outside"
                        for matrix in projections)
        scene.append((n, mesh, triangles, lo, hi, offscreen))
    return scene


def cast(scene, ray):
    """Double precision Moller-Trumbore. A segment AABB is only a conservative prefilter."""
    origin, direction = ray[:3], ray[4:7]
    ends = np.array([origin + direction*d for d in (ray[3], ray[7])])
    low, high = ends.min(0), ends.max(0)
    candidates = []
    for n, mesh, triangles, lo, hi, offscreen in scene:
        mask = (lo[:, 0] <= high[0]) & (hi[:, 0] >= low[0])
        for axis in (1, 2):
            mask &= (lo[:, axis] <= high[axis]) & (hi[:, axis] >= low[axis])
        ids = np.flatnonzero(mask)
        if not len(ids):
            continue
        a, b, c = triangles[ids].transpose(1, 0, 2)
        e1, e2 = b-a, c-a
        h = np.cross(direction, e2)
        scale = (e1*h).sum(1)
        valid = np.abs(scale) > 1.e-12
        reciprocal = np.divide(1., scale, where=valid, out=np.zeros_like(scale))
        s = origin-a
        u = (s*h).sum(1)*reciprocal
        q = np.cross(s, e1)
        v = (q*direction).sum(1)*reciprocal
        t = (q*e2).sum(1)*reciprocal
        for j in np.flatnonzero(valid & (u >= 0) & (v >= 0) & (u+v <= 1) & (t >= ray[3]) & (t <= ray[7])):
            candidates.append((float(t[j]), n, int(ids[j]), mesh.material_index, offscreen,
                               float(min(u[j], v[j], 1-u[j]-v[j]))))
    if not candidates:
        return dict(hit=0, distance=-1., instance=INVALID, primitive=INVALID, material=0, offscreen=False, margin=None)
    candidates.sort()
    t, n, primitive, material, offscreen, margin = candidates[0]
    return dict(hit=1, distance=t, instance=n, primitive=primitive, material=material,
                offscreen=offscreen, margin=margin, nextDistance=candidates[1][0] if len(candidates)>1 else None)


def segments(scene):
    rays, expected = [], []
    for n, mesh, triangles, _, _, _ in scene:
        primitive = 46637 if mesh.index == 211 else 4031
        a, b, c = triangles[primitive]
        normal = np.cross(b-a, c-a)
        normal /= np.linalg.norm(normal)
        origin = (a+b+c)/3 + .075*normal
        segment = np.array([*origin, .001, *-normal, .12], dtype="<f4").astype(float)
        hit = cast(scene, segment)
        if (not hit["hit"] or hit["margin"] < .05 or hit["distance"] < .005 or
                (hit["nextDistance"] is not None and hit["nextDistance"]-hit["distance"] < .001)):
            continue
        short = segment.astype("<f4")
        short[7] = hit["distance"] * .5
        miss = cast(scene, short.astype(float))
        require(miss["hit"] == 0, "CPU segment shortening did not remove the intersection")
        rays += [segment, short]
        expected += [hit, miss]
    require(len(rays) >= 16 and {r["material"] for r in expected if r["offscreen"]} == {11, 12},
            "No guaranteed off-screen blockers for both materials")
    return np.asarray(rays, dtype="<f4"), expected


def versions(run, backend):
    doc = json.loads((run/"result.json").read_bytes())
    require(doc["schema"] == "RVX.Gorge.NativeCut.v1" and doc["backend"] == backend and
            doc["inputs"] == digest(run/"inputs.json") and doc["mixed"], "Invalid raster source")
    pins = json.loads((run/"inputs.json").read_bytes())["pins"]
    require(all(digest(ROOT/p) == h for p, h in pins.items()), "The raster replay inputs changed")
    ids = {}
    for row in doc["results"]:
        name = row["view"]+"-"+row["policy"]
        arm = run/name
        require(json.loads((arm/"result.json").read_bytes()) == row and digest(arm/"cut.bin") == row["cut"]
                and digest(arm/"view.bin") == row["viewHash"] and digest(arm/"host.log") == row["log"] and
                all(digest(arm/"buffers"/p) == h for p, h in row["buffers"].items()), "Raster witness drift")
        # A close-up can legitimately resolve the bounded cut to the original.
        # Coalesce identical payloads only, not distinct hashes with a common prefix.
        key = int(row["cut"][:8], 16)
        match = ids.setdefault(key, dict(names=[], cut=row["cut"], indexHash=row["selectedIndexHash"]))
        require(match["cut"] == row["cut"] and match["indexHash"] == row["selectedIndexHash"]
                and name not in match["names"], "Duplicate name or colliding cut id")
        match["names"].append(name)
    require(len(ids) >= 3 and len({r["indexHash"] for r in ids.values()}) >= 2,
            "Missing distinct raster views or index cuts")
    return ids


def validate(directory, backend, ids, stream, expected):
    report = json.loads((directory/"result.json").read_bytes())
    require(report["backend"] == backend and report["schema"] == "RVX.Gorge.RockProxy.v1" and
            "RTX 4070 Ti" in report["adapter"] and report["instances"] == 24 and report["rays"] == len(expected) and
            report["nativeWarningErrorCorruptionCount"] == 0 and report["shaderSha256"] == digest(SHADER) and
            report["raySha256"] == hashlib.sha256(stream).hexdigest(), "Wrong native proxy proof")
    maximum, reference = 0., None
    for index, (cut, replay) in enumerate(zip(ids, report["replays"], strict=True)):
        require(replay["cut"] == cut and replay["csv"] == f"cut-{cut}.csv" and
                replay["createdBLAS"] == replay["recordedBLAS"] == (2 if index == 0 else 0) and
                replay["reusedBLAS"] == (0 if index == 0 else 2), "Missing BLAS reuse")
        path = directory/replay["csv"]
        if reference is None:
            reference = digest(path)
        require(digest(path) == reference, "Cut-dependent ray result")
        with path.open(encoding="ascii", newline="") as f:
            for ordinal, (record, cpu) in enumerate(zip(csv.DictReader(f), expected, strict=True)):
                require(int(record["ray"]) == ordinal and
                        all(int(record[k]) == cpu[k] for k in ("hit", "primitive", "instance", "material")),
                        f"Hit identity disagrees with CPU ray {ordinal}: {record} vs {cpu}")
                residual = abs(float(record["distance"])-cpu["distance"])
                require(residual < .0002, "Segment distance disagrees with CPU")
                maximum = max(maximum, residual)
    return dict(maxDistanceErrorMeters=maximum, hitStream=reference, replays=len(ids),
                uniqueBLAS=2, materialCounts=report["hitsByMaterial"], misses=report["misses"],
                native=digest(directory/"result.json"))


def reject_invalid(folder, backend, view, body, ids):
    tests = {}
    first = 8 + 4*len(ids)
    for name, index, value, message in (
            ("duplicate", 12, struct.pack("<I", next(iter(ids))), "distinct cut identities"),
            ("direction", first+16, bytes(12), "Invalid finite segment"),
            ("range", first+28, struct.pack("<f", 0.), "Invalid finite segment"),
            ("view", 0, b"", "Wrong rock source or view")):
        arm = folder/("reject-"+name)
        arm.mkdir()
        raw = body[:index]+value+body[index+len(value):]
        source_view = b"other" if name == "view" else view.read_bytes()
        (arm/"rays.bin").write_bytes(bind(b"RVXROCKR", source_view, raw))
        args = [EXE, backend, "--proxy", gorge.MESH, view, arm/"rays.bin", SHADER, arm/"output"]
        code, log = gorge.invoke(args, arm)
        require(code == 1 and message in log and "Selected GPU" not in log and not (arm/"output").exists(),
                f"Bad rejection {name}")
        tests[name] = digest(arm/"host.log")
    return tests


def run(tag, source):
    require(gorge.HOME.resolve() == gorge.HOME and all(re.fullmatch("[a-z][a-z0-9-]{0,45}", item)
                                                       for item in (tag, source)), "Invalid tag")
    folder = gorge.HOME/tag
    folder.mkdir()
    raster = gorge.HOME/source
    backend = json.loads((raster/"result.json").read_bytes())["backend"]
    require(backend in ("vulkan", "dx12"), "Invalid backend")
    ids = versions(raster, backend)
    meshes, nodes, _, bookmarks = gorge.inputs()
    stream, expected = segments(project_scene(meshes, nodes, bookmarks))
    view = raster/"hero-original/view.bin"
    require(view.read_bytes() == gorge.encode(nodes, *gorge.cameras(bookmarks["hero"], "motion")), "Wrong view")
    body = struct.pack("<II", len(stream), len(ids))+np.array(list(ids), "<u4").tobytes()+stream.tobytes()
    rays = folder/"rays.bin"
    rays.write_bytes(bind(b"RVXROCKR", view.read_bytes(), body))
    files = [EXE, gorge.MESH, view, rays, SHADER, SHADER.with_suffix(".h"), HERE/"Resident.cpp",
             Path(__file__).resolve(), raster/"result.json", *EXE.parent.glob("*.dll")]
    pins = {p.relative_to(ROOT).as_posix():digest(p) for p in files}
    save(folder/"launch.json", dict(pins=pins, expected=expected, cuts=ids))
    rejects = reject_invalid(folder, backend, view, body, ids)
    args = [EXE, backend, "--proxy", gorge.MESH, view, rays, SHADER, folder/"native"]
    code, log = gorge.invoke(args, folder)
    require(code == 0 and not re.search(r"\[(?:error|critical)\]", log, re.I), "Hardware proxy failed")
    summary = validate(folder/"native", backend, ids, stream, expected)
    require(all(digest(ROOT/p) == h for p, h in pins.items()), "Changed proxy input")
    summary.update(backend=backend, schema="RVX.Gorge.RockProxyComparison.v1", cpuRays=len(expected), negative=rejects,
                   offscreenHits=sum(r["offscreen"] for r in expected), launch=digest(folder/"launch.json"),
                   log=digest(folder/"host.log"))
    save(folder/"result.json", summary)
    print(summary)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("source")
    run(**vars(parser.parse_args()))

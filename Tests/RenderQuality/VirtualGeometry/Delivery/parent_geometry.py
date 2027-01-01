"""Offline, two-level replacement groups over immutable VG61b index pages."""
import argparse
from collections import Counter
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import struct
import sys
from types import SimpleNamespace

import numpy as np

import scene_page_inputs as pages
import rt_parts
from matrix import checked_bytes, digest, expect, parse, require

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import rock_cut
from rock_cut import lod


ROOT = pages.ROOT
HOME = pages.HOME
GORGE = "rainfall-gorge"
BISTRO = "bistro-showcase"
TARGETS = {GORGE: (211, 212), BISTRO: (221, 486, 239, 471)}
COARSE_HASH = "360ef50eb0c94a765b114bc2f6d17395cbc88409a51b289d6b41be6cabc8379f"
COARSE_ERROR = .03999403901209437
LEAVES = 16


@dataclass(frozen=True)
class Group:
    first: int
    leaves: int
    page: int
    offset: int
    records: np.ndarray

    @property
    def ids(self):
        return self.records[:, 0]


def load_input(path, ledger):
    require(path.absolute() == HOME/"vg61b-pages.json", "Expected the registered V2 recheck")
    doc, pin, files = rt_parts.source(path, ledger)
    for i, (name, package, asset, identity) in enumerate(pages.sources(files)):
        item = doc["models"][i]
        expect(item, scene=name, assetId=asset["id"], **identity)
        base = f'{doc["root"]}/{name}/{asset["id"]}'
        expect(item, instancesPath=base+"/instances.json")
        for j, key in enumerate(("leaves", "pages", "repeat")):
            arg = "--virtual-geometry-pages" if j else "--virtual-geometry"
            target = f"{base}/{key}"
            filename = target + ("/geometry.rvpages" if j else "/geometry.rvvg")
            expect(item, **{key+"Path": filename})
            expect(doc["commands"][3*i+j], outputPath=filename, outputSha256=item[key+"Sha256"],
                   inputSha256=item["meshSha256"], argv=[doc["cookerPath"], arg, item["meshPath"], target, "128"])
    return doc, pin, files


def read_asset(item, asset, package):
    """Rebind all V3 instances, actual material streams and globally verified V2 pages."""
    records = pages.package_files(package, asset)
    files = {package/k: v["sha256"] for k, v in records.items()}
    expect(item, assetContentId=asset["assetContentId"]["digest"],
           cookedContentSha256=asset["cook"]["cookedContentIdentity"]["digest"])
    for key, path in (("model", asset["path"]), ("cookManifest", asset["cook"]["manifestPath"])):
        expect(item, **{key+"Path": pages.relative(package/path), key+"Sha256": files[package/path]})
    model = pages.model_fields(rt_parts.pinned(item["modelPath"], item["modelSha256"]))
    source = (ROOT/item["modelPath"]).parent/bytes.fromhex(model["meshArtifact"]).decode("utf8")
    expect(item, meshPath=pages.relative(source), meshSha256=files[source])
    meshes = pages.mesh_inventory(rt_parts.pinned(item["meshPath"], item["meshSha256"]))
    materials, _ = rt_parts.read_materials(item, model, files, pages)
    rows = pages.instance_rows(model, meshes, materials)
    require(rt_parts.pinned(item["instancesPath"], item["instancesSha256"]) ==
            json.dumps(rows, sort_keys=True, separators=(",", ":"), allow_nan=False).encode(),
            "Instance identity mismatch")
    v1 = rt_parts.pinned(item["leavesPath"], item["leavesSha256"])
    v2 = rt_parts.pinned(item["pagesPath"], item["pagesSha256"])
    require(item["pagesPath"] != item["repeatPath"] and item["repeatSha256"] == item["pagesSha256"] and
            pages.file_digest(ROOT/item["repeatPath"]) == item["pagesSha256"], "Repeated V2 archive changed")
    expect(item, **pages.verify_geometry(v1, v2, meshes, item["meshSha256"]), instances=len(rows),
           instanceTriangles=sum(len(meshes[r["mesh"]].triangles) for r in rows),
           eligibleInstances=sum(r["reason"] == "eligible" for r in rows))
    return meshes, rows, v2


def source_groups(v2, mesh, mesh_index):
    """A V2 page holds up to 32 whole 128-triangle leaves of one section."""
    header = pages.HEADER.unpack_from(v2)
    table = np.frombuffer(v2, "<u4", 11*header[6], 128+80*header[5]).reshape(-1, 11)
    result = []
    for page in range(header[5]):
        idx, section, material, first, n, vertices, begin, total, pos, size, count, pin = pages.PAGE.unpack_from(
            v2, 128+80*page)
        if idx != mesh_index:
            continue
        require((section, material, vertices, begin, total) ==
                (0, mesh.material, len(mesh.positions), 0, len(mesh.triangles)), "Wrong V2 page owner")
        payload = memoryview(v2)[pos:pos+size]
        require(0 < count <= 4096 and size == count*16 and hashlib.sha256(payload).digest() == pin,
                "Invalid V2 page")
        records = np.frombuffer(payload, "<u4").reshape(-1, 4)
        local = 0
        for start in range(first, first+n, LEAVES):
            leaves = table[start:min(first+n, start+LEAVES)]
            length = int(leaves[:, 4].sum())
            data = records[local:local+length]
            require(length == len(data) and np.all(data[:, 0] < total) and
                    np.array_equal(data[:, 1:], mesh.triangles[data[:, 0]]), "Invalid V2 source triangles")
            result.append(Group(start, len(leaves), page, int(leaves[0, 3]), data))
            local += length
        require(local == count, "Incomplete V2 group coverage")
    validate_partition(result, mesh)
    return result


def validate_partition(groups, mesh):
    require(groups and np.array_equal(np.sort(np.concatenate([g.ids for g in groups])),
                                      np.arange(len(mesh.triangles))), "Incomplete or repeated source ordinals")
    leaf, offset = groups[0].first, groups[0].offset
    for g in groups:
        require(g.first == leaf and g.offset == offset and 0 < g.leaves <= LEAVES and
                (g.leaves-1)*128 < len(g.ids) <= g.leaves*128 and
                np.array_equal(g.records[:, 1:], mesh.triangles[g.ids]), "Broken leaf or corner sequence")
        leaf += g.leaves
        offset += len(g.ids)


def owners_for(mesh, groups):
    owners = np.full(len(mesh.positions), -1, dtype=np.int32)
    for i, group in enumerate(groups):
        ids = np.unique(mesh.triangles[group.ids])
        owners[ids] = np.where(owners[ids] == -1, i, -2)
    return owners


def eligibility(mesh, material, instances):
    require(instances, "Missing target mesh instances")
    if material["alpha"] or material["blend"] or material["transmission"] or material["shading"] == 3:
        return "non-opaque-material"
    if material["shading"] != 0 or material["workflow"] != 0:
        return "unsupported-material"
    if mesh.wind:
        return "wind-uv-marker"
    if any(r["material"] != mesh.material or r["reason"] != "eligible" for r in instances):
        return "ineligible-instance"
    if any(b["uv"] != 0 or b["transform"] != [0., 0., 1., 1., 0.] for b in material["bindings"].values()):
        return "unsupported-uv-transform"
    attrs = mesh.attributes
    if not {"normal", "uv", "tangent"}.issubset(attrs):
        return "missing-attribute"
    if any(attrs[name].shape != (len(mesh.positions), size) or not np.isfinite(attrs[name]).all()
           for name, size in (("normal", 3), ("uv", 2), ("tangent", 4))):
        return "invalid-attributes"
    if not np.all(np.abs(attrs["tangent"][:, 3]) == 1) or np.any(np.linalg.norm(attrs["normal"], axis=1) <= 0):
        return "invalid-normal-or-handedness"
    return None


def topology(mesh):
    positions, triangles = mesh.positions.astype(np.float64), mesh.triangles.astype(np.int64)
    topo = lod._topology(positions, triangles)
    points, ids = np.unique(positions, axis=0, return_inverse=True)
    ids = ids.ravel()
    welded = points, ids, lod._topology(points, ids[triangles])
    return topo, welded


def choose_pairs(mesh, topo, locked, owners):
    """Reuse the existing disjoint-footprint policy, restricting both endpoints to this group."""
    attrs = mesh.attributes
    normals = attrs["normal"].astype(np.float64)
    normals /= np.linalg.norm(normals, axis=1)[:, None]
    candidates = lod._candidates(mesh.positions.astype(np.float64), mesh.triangles.astype(np.int64),
                                 normals, attrs["uv"].astype(np.float64), attrs["tangent"].astype(np.float64),
                                 topo, locked | (owners < 0))
    selected = []
    used = np.zeros(len(owners), dtype=bool)
    for item in candidates:
        vertices = list(item.footprint)
        if owners[item.keep] == owners[item.remove] >= 0 and not used[vertices].any():
            used[vertices] = True
            selected.append((item.keep, item.remove))
    return np.asarray(selected, dtype=np.int64).reshape(-1, 2), len(candidates)


def archived_pairs(item, mesh, owners):
    data = parse(checked_bytes(rock_cut.COLLAPSES, rock_cut.COLLAPSES_SHA256))
    expect(item, meshSha256=rock_cut.gorge.SOURCE, leavesSha256=rock_cut.COMPANION_SHA256)
    expect(data, schema="RVX.GorgeGeometry.LodData.v1", passed=True, meshIndex=211, submeshIndex=0,
           modelAssetId=item["assetId"], originalIndexSha256=digest(mesh.triangles.astype("<u4").tobytes()),
           vertexCount=len(mesh.positions), indexType="UInt32")
    expect(data["inputs"], meshSha256=item["meshSha256"], modelSha256=item["modelSha256"])
    require(digest(mesh.positions.astype("<f4").tobytes()) == rock_cut.MESH_PINS[211][3], "Wrong Gorge positions")
    fine, coarse = (np.asarray(data["quality"][k]["sourceVertexCollapses"]) for k in rock_cut.LEVELS)
    require(np.array_equal(fine, coarse[:len(fine)]) and coarse.dtype.kind in "iu" and
            coarse.shape[1:] == (2,) and 0 <= coarse.min() and coarse.max() < len(owners),
            "Invalid archived N1 collapse pairs")
    allowed = (owners[coarse[:, 0]] >= 0) & (owners[coarse[:, 0]] == owners[coarse[:, 1]])
    return coarse[allowed], len(coarse)


def verify_pairs(mesh, pairs, owners, topo, locked):
    """Re-check local geometry and every changed UV triangle on the actual source attributes."""
    p, faces = mesh.positions.astype(np.float64), mesh.triangles
    require(pairs.ndim == 2 and pairs.shape[1] == 2 and len(pairs) and pairs.dtype.kind in "iu"
            and pairs.min() >= 0 and pairs.max() < len(p) and len(np.unique(pairs)) == 2*len(pairs),
            "Repeated or invalid endpoints")
    keep, remove = pairs.T
    require(not locked[pairs].any() and np.all(owners[keep] >= 0) and np.array_equal(owners[keep], owners[remove]),
            "Protected seam, crease or group boundary")
    normals = mesh.attributes["normal"].astype(np.float64)
    normals /= np.linalg.norm(normals, axis=1)[:, None]
    uv = mesh.attributes["uv"].astype(np.float64)
    tangent = mesh.attributes["tangent"]
    cosine = (normals[keep]*normals[remove]).sum(axis=1)
    uv_delta = np.abs(uv[keep]-uv[remove]).max()*lod.UV_TEXEL_SCALE
    lengths = np.linalg.norm(p[keep]-p[remove], axis=1)
    require(lengths.max() <= lod.MAX_EDGE_METERS and cosine.min() >= lod.MIN_VERTEX_COSINE and
            uv_delta <= lod.MAX_UV_TEXELS and np.array_equal(tangent[keep, 3], tangent[remove, 3]),
            "Invalid collapse displacement, normal, UV or tangent sign")
    remap = np.arange(len(p))
    remap[remove] = keep
    moved = remap[faces]
    dead = np.any(moved == moved[:, [1, 2, 0]], axis=1)
    changed = ~dead & np.any(moved != faces, axis=1)
    require(dead.sum() == 2*len(pairs) and changed.any() and
            lod._uv_valid(uv[faces[changed]], uv[moved[changed]]), "Wrong deleted faces or UV foldover")
    updated = p[moved[changed]]
    areas = np.linalg.norm(np.cross(updated[:, 1]-updated[:, 0], updated[:, 2]-updated[:, 0]), axis=1)
    require(np.all(areas >= lod.MIN_AREA_RATIO*topo.face_double_area[changed]), "Area ratio violated")
    peak_sample = 0.
    for a, b in pairs:
        patch = np.union1d(topo.incident[a], topo.incident[b])
        original = faces[patch]
        edge = np.any(original == a, axis=1) & np.any(original == b, axis=1)
        require(edge.sum() == 2 and topo.neighbors[a] & topo.neighbors[b] == set(original[edge].ravel())-{a, b},
                "Invalid interior edge link")
        peak_sample = max(peak_sample, lod._patch_error(p[original], p[moved[patch[~edge]]]))
    require(peak_sample <= lod.ERROR_LIMITS["coarse.bin"], "Sampled patch distance rejected")
    return dict(contractions=len(pairs), removedFaces=int(dead.sum()), changedFaces=int(changed.sum()),
                minimumEndpointNormalCosine=float(cosine.min()), maxEndpointUVAt2048=float(uv_delta),
                sampledPatchDistanceMax=float(peak_sample), sampledPatchDistanceLimit=lod.ERROR_LIMITS["coarse.bin"])


def simplify(mesh, groups, archived=None):
    """Never relax the index or welded topology gates to obtain a reduction."""
    owners = owners_for(mesh, groups)
    try:
        topo, welded = topology(mesh)
    except ValueError as exc:
        if archived is not None:
            raise
        return None, dict(reason=f"source-topology: {exc}")
    locked, creases, lock_stats = lod._locks(mesh.positions, mesh.triangles, topo)
    evidence = dict(sourceTopology=topo.summary(), weldedTopology=welded[2].summary(), locks=lock_stats,
                    multiGroupVertices=int((owners == -2).sum()))
    if archived is None:
        pairs, count = choose_pairs(mesh, topo, locked, owners)
        evidence.update(candidateCount=count, selection="N1 local candidates with group locks")
    else:
        pairs, count = archived_pairs(archived, mesh, owners)
        evidence.update(candidateCount=count, selection="pinned N1 coarse pairs restricted to one group",
                        collapseArchiveSha256=rock_cut.COLLAPSES_SHA256)
    if not len(pairs):
        return None, dict(evidence, reason="no-interior-contractions")
    evidence.update(verify_pairs(mesh, pairs, owners, topo, locked))
    # The implementation rechecks disjoint edge neighborhoods, both full
    # topologies, crease faces, winding and directed boundaries per group.
    # Deleted faces must map to an edge of a surviving face of that same group.
    try:
        geometry = SimpleNamespace(positions=mesh.positions.astype(np.float64), triangles=mesh.triangles)
        level = rock_cut.collapse_level(geometry, [g.ids for g in groups], pairs, owners, locked,
                                        topo, creases, welded)
    except ValueError as exc:
        if archived is not None:
            raise
        return None, dict(evidence, reason=f"replacement-rejected: {exc}")
    require(sum(len(local) for _, _, local in level) == len(pairs), "Lost contraction")
    return level, dict(evidence, reason="verified-interior-contractions")


def build_payload(mesh, groups, level):
    """Emit surviving records in V2 order. Each group is independently addressable."""
    output = bytearray()
    rows = []
    fingerprint = hashlib.sha256()
    validate_partition(groups, mesh)
    for index, group in enumerate(groups):
        points = mesh.positions[group.records[:, 1:].ravel()]
        row = dict(index=index, firstLeaf=group.first, leafCount=group.leaves, pageIndices=[group.page],
                   firstTriangle=group.offset, sourceTriangles=len(group.ids), material=mesh.material, section=0,
                   lo=points.min(axis=0).tolist(), hi=points.max(axis=0).tolist(),
                   sourceSha256=digest(group.records.astype("<u4", copy=False).tobytes()),
                   byteOffset=len(output), state="sourceOnly" if level is None else "parent")
        if level is None:
            row.update(pairs=[], error=0., byteCount=0, parentTriangles=0, sha256=None)
        else:
            faces, error, pairs = level[index]
            require(error == rock_cut.upper_error(mesh.positions, pairs), "Parent displacement bound mismatch")
            mapping = np.arange(len(mesh.positions), dtype="<u4")
            mapping[pairs[:, 1]] = pairs[:, 0]
            moved = mapping[group.records[:, 1:]]
            valid = ~np.any(moved == moved[:, [1, 2, 0]], axis=1)
            require(np.array_equal(moved[valid], faces) and len(faces) == len(group.ids)-2*len(pairs) and
                    len(faces) > 0, "Parent source mapping changed")
            payload = np.column_stack((group.ids[valid], faces)).astype("<u4").tobytes()
            fingerprint.update(struct.pack("<I", len(faces)))
            fingerprint.update(faces.astype("<u4").tobytes())
            output.extend(payload)
            row.update(pairs=pairs.tolist(), error=error, byteCount=len(payload),
                       parentTriangles=len(faces), sha256=digest(payload))
        rows.append(row)
    require(level is None or (len(groups) == len(level) and 0 < len(output) < 16*len(mesh.triangles)),
            "Empty or unreduced parent mesh")
    return rows, bytes(output), fingerprint.hexdigest() if level is not None else None


def encode_model(item, index, mesh, instances, groups):
    material = item["materials"][mesh.material]
    reason = eligibility(mesh, material, instances)
    reference = (item["scene"], index) == (GORGE, 211)
    level = None
    if (item["scene"], index) == (GORGE, 212):
        # Keep the original second material as an immutable boundary control.
        try:
            topology(mesh)
        except ValueError as exc:
            reason = f"fixed-source-topology: {exc}"
        else:
            reason = "fixed-source-control"
    if reason:
        evidence = dict(reason=reason)
    else:
        level, evidence = simplify(mesh, groups, item if reference else None)
    rows, data, framed = build_payload(mesh, groups, level)
    result = dict(scene=item["scene"], assetId=item["assetId"], meshIndex=index, material=mesh.material,
                  section=0, materialSha256=material["sha256"], instanceCount=len(instances),
                  state="parent" if data else "sourceOnly", reason=evidence["reason"], checks=evidence,
                  sourceTriangles=len(mesh.triangles), parentTriangles=len(data)//16, parentBytes=len(data),
                  error=max(r["error"] for r in rows), framedIndexSha256=framed, groups=rows,
                  **{key: item[key] for key in ("modelSha256", "meshSha256", "instancesSha256", "leavesSha256",
                                               "pagesSha256", "directorySha256")})
    if reference:
        expect(result, state="parent", sourceTriangles=153472, parentTriangles=149444, material=11,
               instanceCount=9, framedIndexSha256=COARSE_HASH)
        require(len(rows) == 75 and abs(result["error"]-COARSE_ERROR) < 1.e-14 and
                len({r["pageIndices"][0] for r in rows}) == 38, "Changed 211 reference error or coverage")
    if (item["scene"], index) == (BISTRO, 471):
        expect(result, state="sourceOnly", reason="non-opaque-material", material=208)
        expect(material, alpha=1, blend=1)
    return result, data


def publish(root, model, payload):
    folder = root/model["scene"]/f'mesh-{model["meshIndex"]}'
    folder.mkdir(parents=True, exist_ok=False)
    require(folder.resolve(strict=True) == folder, "Redirected parent folder")
    binary, directory = folder/"parent.bin", folder/"directory.json"
    model.update(parentPath=None, parentSha256=None)
    if payload:
        with binary.open("xb") as out:
            out.write(payload)
        model.update(parentPath=pages.relative(binary), parentSha256=digest(payload))
        checked_bytes(binary, model["parentSha256"])
    # Version the owner directory independently of the existing V2 page format.
    record = dict(schema="RVX.ParentIndexDirectory.v1", version=1, payloadVersion=1,
                  recordBytes=16, byteOrder="little", **model)
    blob = json.dumps(record, sort_keys=True, allow_nan=False, separators=(",", ":")).encode()
    with directory.open("xb") as out:
        out.write(blob)
    model.update(parentDirectoryPath=pages.relative(directory), parentDirectorySha256=digest(blob))
    checked_bytes(directory, model["parentDirectorySha256"])


def collect(report, path, root):
    ledger = parse(checked_bytes(ROOT/"feature_list.json"))
    doc, pin, files = load_input(path, ledger)
    report.update(inputPath=pages.relative(path.absolute()), inputSha256=pin, archive=doc["archive"],
                  archiveSha256=doc["archiveSha256"], cookerSha256=doc["cookerSha256"],
                  collapsePath=pages.relative(rock_cut.COLLAPSES), collapseSha256=rock_cut.COLLAPSES_SHA256,
                  simplifierSha256=pages.file_digest(Path(lod.__file__)),
                  rockCutSha256=pages.file_digest(Path(rock_cut.__file__)))
    report["sourceInventory"] = []
    for item, (name, package, asset, _) in zip(doc["models"], pages.sources(files), strict=True):
        meshes, rows, v2 = read_asset(item, asset, package)
        report["sourceInventory"].append({k: item[k] for k in ("scene", "assetId", "meshSha256",
                                           "directorySha256", "uniqueMeshes", "uniqueTriangles", "instances")})
        for index in TARGETS.get(name, ()):
            mesh = meshes[index]
            groups = source_groups(v2, mesh, index)
            instances = [r for r in rows if r["mesh"] == index]
            model, payload = encode_model(item, index, mesh, instances, groups)
            publish(root, model, payload)
            report["models"].append(model)
            print(name, index, model["state"], model["sourceTriangles"], model["parentTriangles"],
                  model["reason"], flush=True)
        del meshes, rows, v2
    expect_fields = [(name, idx) for name, indices in TARGETS.items() for idx in indices]
    require([(m["scene"], m["meshIndex"]) for m in report["models"]] == expect_fields and
            len(report["sourceInventory"]) == 12, "Incomplete parent targets or archive")
    for model in report["models"]:
        rt_parts.pinned(model["parentDirectoryPath"], model["parentDirectorySha256"])
        if model["state"] == "parent":
            rt_parts.pinned(model["parentPath"], model["parentSha256"])
    checked_bytes(path.absolute(), pin)
    checked_bytes(rock_cut.COLLAPSES, rock_cut.COLLAPSES_SHA256)
    report["states"] = dict(Counter(m["state"] for m in report["models"]))
    report["evidenceComplete"] = report["passed"] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    root, output = args.root.absolute(), args.output.absolute()
    require(args.input.absolute() == HOME/"vg61b-pages.json" and HOME.resolve(strict=True) == HOME and
            root == HOME/"vg62-parent-data" and output == HOME/"vg62-parent.json" and
            not any(p.exists() or p.is_symlink() for p in (root, output)), "Expected fresh parent outputs")
    result = dict(schema="RVX.ParentIndexStudy.v1", passed=False, evidenceComplete=False, errors=[], models=[],
                  root=pages.relative(root), offlineOnly=True, performanceQualification=False, visualApproval=False,
                  scope="Two levels over isolated source groups. Each parent retains the source vertex streams. "
                        "The error bound is in mesh-local units and covers geometry via corresponding barycentric "
                        "points and surviving edges. The sampled distances select candidates only. UV deltas use "
                        "the historical 2048 scale. No shading, visibility, self-intersection or frame-time guarantee.")
    root.mkdir(exist_ok=False)
    with output.open("x", encoding="utf8") as out:
        try:
            collect(result, args.input, root)
        except pages.ERRORS as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()

"""Offline two-level parent study for the complete size-qualified Bistro cohort."""
import argparse
from collections import Counter
import json
import math
from pathlib import Path
import sys

import numpy as np

import parent_geometry as parent
import scene_page_inputs as pages
import rt_parts
import cut_budget
from matrix import checked_bytes, digest, expect, parse, require
from scene_outliers import registered


HOME = pages.HOME
MIN_TRIANGLES = 2048
DOUBLE_AREA_LIMIT = 1.e-10
CONTROL = 471
ORIGINAL = (221, 486, 239)
OLD_AREA_FAILURE = "source-topology: Degenerate triangle area"
SOURCE_KEYS = ("scene", "assetId", "modelSha256", "meshSha256", "instancesSha256", "leavesSha256",
               "pagesSha256", "directorySha256")
BUDGET_FIELDS = ("sourceTriangles", "parentTriangles", "retainedSourceTriangles", "effectiveTriangles",
                 "sourceIndexBytes", "sourcePageBytes", "parentBytes", "retainedSourcePageBytes",
                 "effectiveRecordBytes", "retainedIndexPlusParentBytes", "vertexBytes")


def dependencies():
    modules = (parent, parent.lod, parent.rock_cut, pages, rt_parts, cut_budget,
               sys.modules["geometry_projection"])
    return {pages.relative(Path(m.__file__)): pages.file_digest(Path(m.__file__)) for m in modules}


def bind_prior(ledger, source, source_pin):
    """Use the registered first run as a fixed negative control, never as a shortcut for new builds."""
    path = HOME/"vg62-parent.json"
    prior, pin = registered(path, ledger, "vg62-parent")
    expect(prior, schema="RVX.ParentIndexStudy.v1", passed=True, evidenceComplete=True, errors=[],
           inputSha256=source_pin, inputPath="build/RVXBatch01/vg61b-pages.json",
           archive=source["archive"], archiveSha256=source["archiveSha256"], cookerSha256=source["cookerSha256"],
           root="build/RVXBatch01/vg62-parent-data", offlineOnly=True, performanceQualification=False,
           visualApproval=False, simplifierSha256=pages.file_digest(Path(parent.lod.__file__)),
           rockCutSha256=pages.file_digest(Path(parent.rock_cut.__file__)),
           collapseSha256=parent.rock_cut.COLLAPSES_SHA256, collapsePath=pages.relative(parent.rock_cut.COLLAPSES))
    checked_bytes(parent.rock_cut.COLLAPSES, prior["collapseSha256"])
    for item, previous in zip(source["models"], prior["sourceInventory"], strict=True):
        expect(previous, **{k: item[k] for k in ("scene", "assetId", "meshSha256", "directorySha256",
                                                 "uniqueMeshes", "uniqueTriangles", "instances")})
    require([(m["scene"], m["meshIndex"]) for m in prior["models"]] ==
            [(scene, idx) for scene, targets in parent.TARGETS.items() for idx in targets],
            "Incomplete or reordered first study")
    controls = {}
    for row in prior["models"]:
        item, = (m for m in source["models"] if m["scene"] == row["scene"] and m["assetId"] == row["assetId"])
        cut_budget.directory(row, item)
        if row["scene"] == parent.BISTRO:
            index = row["meshIndex"]
            expect(row, state="sourceOnly", reason="non-opaque-material" if index == CONTROL else OLD_AREA_FAILURE)
            controls[index] = row
    return controls, pin


def exact_zero(triangle):
    """All input coordinates are finite binary fractions. Use one shared dyadic denominator."""
    ratios = [float(x).as_integer_ratio() for x in triangle.ravel()]
    denominator = max(d for _, d in ratios)
    coordinates = [n*(denominator//d) for n, d in ratios]
    x, y, z = (coordinates[i:i+3] for i in (0, 3, 6))
    u = [a-b for a, b in zip(y, x)]
    v = [a-b for a, b in zip(z, x)]
    return all(u[i]*v[j] == u[j]*v[i] for i, j in ((0, 1), (0, 2), (1, 2)))


def area_diagnostics(mesh):
    # Reproduce N1's untransformed, double-precision doubled area test first.
    # Only the zero/nonzero classification of rejected faces is exact.
    triangles = mesh.positions.astype(np.float64)[mesh.triangles]
    area = np.linalg.norm(np.cross(triangles[:, 1]-triangles[:, 0], triangles[:, 2]-triangles[:, 0]), axis=1)
    require(np.isfinite(area).all() and len(area), "Invalid source geometry")
    rejected = np.flatnonzero(area <= DOUBLE_AREA_LIMIT)
    zeros, small = [], []
    for face in rejected:
        (zeros if exact_zero(triangles[face]) else small).append(int(face))
    return dict(localDoubleAreaThreshold=DOUBLE_AREA_LIMIT, minimumComputedDoubleArea=float(area.min()),
                rejectedFaces=len(rejected), exactlyZero=len(zeros), nonzeroBelowOrEqualLimit=len(small),
                firstZero=next(iter(zeros), None), firstSmall=next(iter(small), None),
                zeroOrdinalsSha256=digest(np.asarray(zeros, "<u4").tobytes()),
                smallOrdinalsSha256=digest(np.asarray(small, "<u4").tobytes()))


def classification(model, area):
    reason = model["reason"]
    if model["state"] == "parent":
        require(not area["rejectedFaces"], "Parent admitted despite a rejected source face")
        return "parent"
    if reason == OLD_AREA_FAILURE:
        require(area["rejectedFaces"] == area["exactlyZero"] + area["nonzeroBelowOrEqualLimit"] > 0,
                "No rejected face supports the area failure")
        if area["exactlyZero"] and area["nonzeroBelowOrEqualLimit"]:
            return "zero-and-small"
        return "exact-zero" if area["exactlyZero"] else "positive-at-or-below-limit"
    if reason.startswith("source-topology:"):
        return "other-source-topology"
    if reason.startswith("replacement-rejected:"):
        return "replacement-rejected"
    if reason == "no-interior-contractions":
        return "no-legal-contraction"
    return reason


def selection(count, instances):
    """Selection is locked before testing any collapse, including the topology screen."""
    if not any(row["reason"] == "eligible" for row in instances):
        return "no-eligible-instance"
    return "selected" if count >= MIN_TRIANGLES else "below-2048"


def scale_bound(world):
    """A conservative bound for the linear part, including nonuniform scale and shear."""
    transform = np.asarray(world, dtype=np.float64)
    require(transform.shape == (4, 4) and np.isfinite(transform).all() and
            np.array_equal(transform[3], [0., 0., 0., 1.]), "Invalid baked affine transform")
    a = np.abs(transform[:3, :3])
    norm1 = float(a.sum(axis=0).max())
    norm_inf = float(a.sum(axis=1).max())
    # An upper bound from induced norms. Inflate for the three-term sums,
    # product and square root. Translation cancels for displacement vectors.
    result = math.nextafter(math.sqrt(norm1*norm_inf)*(1+16*np.finfo(float).eps), math.inf) if norm1 else 0.
    require(math.isfinite(result), "Non-finite scale bound")
    return result


def instance_cost(row, error, parent_active):
    scale = scale_bound(row["world"])
    bound = math.nextafter(scale*error, math.inf) if parent_active and error else 0.
    require(math.isfinite(bound) and (not parent_active or (scale > 0 and row["reason"] == "eligible")),
            "Invalid parent instance")
    return dict(node=row["node"], ordinal=row["ordinal"], material=row["material"],
                originalEligibility=row["reason"], linearScaleUpper=scale, worldErrorUpper=bound,
                transformSha256=digest(np.asarray(row["world"], dtype="<f4").tobytes()))


def budget(mesh, parent_triangles):
    source = len(mesh.triangles)
    require(type(parent_triangles) is int and 0 <= parent_triangles < source, "Invalid parent triangle count")
    retained = 0 if parent_triangles else source
    original_bytes = mesh.triangles.size*mesh.indexStride
    return dict(sourceTriangles=source, parentTriangles=parent_triangles, retainedSourceTriangles=retained,
                effectiveTriangles=retained+parent_triangles, sourceIndexBytes=original_bytes,
                sourcePageBytes=16*source, parentBytes=16*parent_triangles, retainedSourcePageBytes=16*retained,
                effectiveRecordBytes=16*(retained+parent_triangles),
                retainedIndexPlusParentBytes=original_bytes+16*parent_triangles,
                vertexBytes=sum(values.nbytes for values in mesh.attributes.values()))


def summarize(inventory):
    def total(expanded):
        return {key:sum(x["budget"][key]*(x["instanceCount"] if expanded else 1) for x in inventory)
                for key in BUDGET_FIELDS}
    result = dict(meshes=len(inventory), instances=sum(x["instanceCount"] for x in inventory),
                  eligibleInstances=sum(x["eligibleInstances"] for x in inventory),
                  parentMeshes=sum(x["state"] == "parent" for x in inventory),
                  parentInstances=sum(x["instanceCount"] for x in inventory if x["state"] == "parent"),
                  sharedParentMeshes=sum(x["state"] == "parent" and x["instanceCount"] > 1 for x in inventory),
                  unique=total(False), expanded=total(True),
                  worldErrorUpper=max((x["worldErrorUpper"] for x in inventory), default=0.))
    for side in ("unique", "expanded"):
        t = result[side]
        t["trianglesRemoved"] = t["sourceTriangles"]-t["effectiveTriangles"]
        require(t["trianglesRemoved"] >= 0 and t["effectiveRecordBytes"] == t["parentBytes"]+t["retainedSourcePageBytes"]
                and t["retainedIndexPlusParentBytes"] == t["sourceIndexBytes"]+t["parentBytes"],
                "Inconsistent source and parent budgets")
    return result


def cohort(meshes, rows):
    by_mesh = [[] for _ in meshes]
    seen = set()
    for row in rows:
        index = row["mesh"]
        key = (row["node"], row["ordinal"])
        require(key not in seen and 0 <= index < len(meshes), "Repeated or invalid instance")
        by_mesh[index].append(row)
        seen.add(key)
    selected = [i for i, m in enumerate(meshes) if selection(len(m.triangles), by_mesh[i]) == "selected"]
    return by_mesh, selected


def inventory_row(index, mesh, instances, area, model):
    chosen = selection(len(mesh.triangles), instances)
    if model is None:
        require(chosen != "selected", "Dropped a selected mesh")
        state, reason, error, n = "sourceOnly", chosen, 0., 0
        category = reason
    else:
        expect(model, meshIndex=index, instanceCount=len(instances), sourceTriangles=len(mesh.triangles))
        state, reason, error, n = (model[k] for k in ("state", "reason", "error", "parentTriangles"))
        require((state == "parent" and n > 0 and chosen == "selected" and error > 0) or
                (state == "sourceOnly" and n == 0 and error == 0), "Invalid substitution")
        category = classification(model, area)
    addresses = [instance_cost(row, error, state == "parent") for row in instances]
    costs = budget(mesh, n)
    return dict(meshIndex=index, material=mesh.material, state=state, reason=reason, category=category,
                selection=chosen, instanceCount=len(instances), eligibleInstances=sum(
                    row["reason"] == "eligible" for row in instances),
                instanceReasons=dict(Counter(row["reason"] for row in instances)), instances=addresses,
                localErrorUpper=error, worldErrorUpper=max((v["worldErrorUpper"] for v in addresses), default=0.),
                area=area, budget=costs, expandedBudget={k:v*len(instances) for k,v in costs.items()})


def verify_previous(model, old):
    """Require identical source-only group identities and rejection, including the masked control."""
    expect(old, **{k: model[k] for k in (*SOURCE_KEYS, "meshIndex", "sourceTriangles", "material",
                                       "materialSha256", "instanceCount", "reason", "state", "groups")})
    expect(model, state="sourceOnly", parentBytes=0, parentTriangles=0,
           reason="non-opaque-material" if model["meshIndex"] == CONTROL else OLD_AREA_FAILURE)


def verify_directory(root, model):
    base = root/parent.BISTRO/f'mesh-{model["meshIndex"]}'
    expect(model, parentDirectoryPath=pages.relative(base/"directory.json"))
    raw = rt_parts.pinned(model["parentDirectoryPath"], model["parentDirectorySha256"])
    data = {k:v for k,v in model.items() if k not in ("parentDirectoryPath", "parentDirectorySha256")}
    record = dict(schema="RVX.ParentIndexDirectory.v1", version=1, payloadVersion=1, recordBytes=16,
                  byteOrder="little", **data)
    require(raw == json.dumps(record, sort_keys=True, allow_nan=False, separators=(",", ":")).encode(),
            "Changed parent directory")
    if model["state"] == "parent":
        expect(model, parentPath=pages.relative(base/"parent.bin"))
        payload = rt_parts.pinned(model["parentPath"], model["parentSha256"])
    else:
        expect(model, state="sourceOnly", parentPath=None, parentSha256=None)
        payload = b""
    require(len(payload) == model["parentBytes"] == 16*model["parentTriangles"], "Changed parent bytes")
    return payload, len(raw)


def validate_cohort(inventory, models, control, selected):
    require([r["meshIndex"] for r in inventory] == list(range(len(inventory))), "Incomplete mesh inventory")
    require([r["meshIndex"] for r in inventory if r["selection"] == "selected"] == selected ==
            [m["meshIndex"] for m in models], "Wrong cohort or missing attempts")
    require(CONTROL not in selected and set(ORIGINAL).issubset(selected), "Incorrect first-study controls")
    expect(control, meshIndex=CONTROL, state="sourceOnly", reason="non-opaque-material")
    return {str(i): inventory[i]["category"] for i in (*ORIGINAL, CONTROL)}


def collect(result, path, root):
    ledger = parse(checked_bytes(pages.ROOT/"feature_list.json"))
    inputs, pin, files = parent.load_input(path, ledger)
    old, base_pin = bind_prior(ledger, inputs, pin)
    result.update(inputPath=pages.relative(path.absolute()), inputSha256=pin, archive=inputs["archive"],
                  archiveSha256=inputs["archiveSha256"], cookerSha256=inputs["cookerSha256"],
                  priorPath="build/RVXBatch01/vg62-parent.json", priorSha256=base_pin, dependencies=dependencies())
    item, = (m for m in inputs["models"] if m["scene"] == parent.BISTRO)
    (_, package, asset, identity), = (v for v in pages.sources(files) if v[0] == parent.BISTRO)
    expect(item, scene=parent.BISTRO, assetId=asset["id"], **identity)
    meshes, rows, v2 = parent.read_asset(item, asset, package)
    result["source"] = {k: item[k] for k in (*SOURCE_KEYS, "catalogSha256", "manifestSha256", "cookManifestSha256",
                                              "assetContentId", "cookedContentSha256", "uniqueMeshes", "instances",
                                              "uniqueTriangles", "instanceTriangles", "eligibleInstances")}
    by_mesh, selected = cohort(meshes, rows)
    result["selectedIndices"] = selected
    require(len(selected) == 141 and len(meshes) == 551 and len(rows) == 2909, "Changed fixed Bistro population")
    models, inventory = result["models"], result["inventory"]
    directory_bytes = 0
    for index, (mesh, instances) in enumerate(zip(meshes, by_mesh, strict=True)):
        area = area_diagnostics(mesh)
        model = None
        if index in selected or index == CONTROL:
            groups = parent.source_groups(v2, mesh, index)
            model, payload = parent.encode_model(item, index, mesh, instances, groups)
            if index in old:
                verify_previous(model, old[index])
            # Decode against independent page intervals and the original corner IDs.
            cut_budget.geometry(model, mesh, v2, payload)
            parent.publish(root, model, payload)
            decoded, size = verify_directory(root, model)
            require(decoded == payload, "Parent binary changed across publication")
            directory_bytes += size
            if index == CONTROL:
                result["negativeControl"] = model
            else:
                models.append(model)
            print(index, model["state"], model["sourceTriangles"], model["parentTriangles"],
                  classification(model, area), flush=True)
        inventory.append(inventory_row(index, mesh, instances, area, model))
    result["originalControls"] = validate_cohort(inventory, models, result["negativeControl"], selected)
    result["directoryBytesIncludingControl"] = directory_bytes
    chosen = [inventory[i] for i in selected]
    result["allMeshes"] = summarize(inventory)
    result["attempts"] = summarize(chosen)
    result["attemptCategories"] = dict(Counter(x["category"] for x in chosen))
    result["selectionCounts"] = dict(Counter(x["selection"] for x in inventory))
    result["attemptAreaCounts"] = {key:sum(x["area"][key] for x in chosen)
                                   for key in ("rejectedFaces", "exactlyZero", "nonzeroBelowOrEqualLimit")}
    expect(result["allMeshes"], instances=item["instances"], eligibleInstances=item["eligibleInstances"])
    expect(result["allMeshes"]["unique"], sourceTriangles=item["uniqueTriangles"])
    expect(result["allMeshes"]["expanded"], sourceTriangles=item["instanceTriangles"])
    for model in (*models, result["negativeControl"]):
        verify_directory(root, model)
    checked_bytes(path.absolute(), pin)
    checked_bytes(pages.ROOT/result["priorPath"], base_pin)
    require(dependencies() == result["dependencies"], "Analysis code changed")
    result["evidenceComplete"] = result["passed"] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    root, output = args.root.absolute(), args.output.absolute()
    require(args.input.absolute() == HOME/"vg61b-pages.json" and HOME.resolve(strict=True) == HOME and
            root == HOME/"vg62b-parent-data" and output == HOME/"vg62b-parent.json" and
            not any(p.exists() or p.is_symlink() for p in (root, output)), "Expected fresh Bistro study outputs")
    result = dict(schema="RVX.BistroParentStudy.v1", passed=False, evidenceComplete=False, errors=[],
                  models=[], inventory=[], root=pages.relative(root), offlineOnly=True,
                  performanceQualification=False, visualApproval=False,
                  rule="All Bistro meshes with at least 2048 LOD0 triangles and at least one eligible VG61b node. "
                       "Any ineligible instance disallows a shared parent. Mesh 471 is a separate masked control.",
                  scope="Pass means complete offline accounting, even if every mesh retains L0. Parent bytes and "
                        "V2 source bytes use 16 bytes per face. Expanded totals describe unshared demand. Directory "
                        "and vertex bytes are separate. L0 remains resident. World displacement uses the stored "
                        "V3 affine matrices before sample placement. The local doubled-area gate uses computed "
                        "FP64 values. Among faces it rejects, only zero versus nonzero is tested exactly. "
                        "Sampled patch distances are filters only. "
                        "No visibility, shading, projected error, GPU residency or timing is inferred.")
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

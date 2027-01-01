"""Offline two-level bank-stone cuts over the pinned 6.1b Gorge scene and authored camera bookmarks."""
import argparse
from collections import Counter
import json
from pathlib import Path

import numpy as np

import bistro_budget as replay
import bistro_parents as accounting
import cut_budget as cut
import parent_geometry as parent
import rt_parts
import scene_page_inputs as pages
from matrix import checked_bytes, digest, expect, parse, require
from scene_outliers import registered


HOME = pages.HOME
CANDIDATES = (200, 202, 203, 205, 206, 207, 208, 210)
CONTROL = 212
TARGETS = (*CANDIDATES, CONTROL)
VIEWS = ("hero", "forest", "shore", "cascade", "vista", "walkthrough")
# Fixed VG61b model slot and authored occurrence count, before any culling.
BINDINGS = {200: (9, 11), 202: (9, 10), 203: (9, 6), 205: (10, 10), 206: (10, 7),
            207: (10, 6), 208: (10, 9), 210: (10, 11), 212: (12, 15)}


def dependencies():
    extra = {pages.relative(Path(m.__file__)): pages.file_digest(Path(m.__file__)) for m in (accounting, replay)}
    return accounting.dependencies() | extra | cut.PROJECTION_PINS


def source(path, result):
    ledger = parse(checked_bytes(pages.ROOT/"feature_list.json"))
    doc, pin, archive = parent.load_input(path, ledger)
    _, prior_pin = accounting.bind_prior(ledger, doc, pin)
    prior_path = HOME/"vg62-parent.json"
    prior, current_pin = registered(prior_path, ledger, "vg62-parent")
    require(prior_pin == current_pin, "The first Gorge parent study changed")
    control, = (m for m in prior["models"] if m["scene"] == parent.GORGE and m["meshIndex"] == CONTROL)
    expect(control, state="sourceOnly", reason="fixed-source-topology: Nonmanifold vertex fan")
    result.update(inputPath=pages.relative(path.absolute()), inputSha256=pin, archive=doc["archive"],
                  archiveSha256=doc["archiveSha256"], cookerSha256=doc["cookerSha256"],
                  priorPath=pages.relative(prior_path), priorSha256=prior_pin)
    result["sourceInventory"] = []
    gorge = None
    for item, (name, package, asset, _) in zip(doc["models"], pages.sources(archive), strict=True):
        meshes, rows, v2 = parent.read_asset(item, asset, package)
        result["sourceInventory"].append({k:item[k] for k in accounting.SOURCE_KEYS})
        if name == parent.GORGE:
            require(gorge is None, "Duplicate Gorge source")
            gorge = item, meshes, rows, v2
    require(gorge is not None and len(result["sourceInventory"]) == 12, "Incomplete source inventory")
    return control, gorge


def check_control(model, prior):
    # The output folder changes. The source-only group identities, exact
    # rejection, material and zero-byte payload must be identical.
    keys = (*accounting.SOURCE_KEYS, "meshIndex", "section", "material", "materialSha256", "instanceCount",
            "sourceTriangles", "parentTriangles", "parentBytes", "framedIndexSha256", "state", "reason", "groups")
    expect(model, **{key:prior[key] for key in keys})
    expect(model, state="sourceOnly", meshIndex=CONTROL, parentTriangles=0, parentBytes=0,
           reason="fixed-source-topology: Nonmanifold vertex fan")
    require(model["groups"] and all(g["state"] == "sourceOnly" and not g["pairs"] and
            g["parentTriangles"] == 0 and g["byteCount"] == 0 for g in model["groups"]),
            "Control mesh received a replacement")


def population(item, meshes, rows, groups, models, blocks, directory_bytes):
    """Carry every untested instance at source resolution in the denominator."""
    multiplicity = Counter(r["mesh"] for r in rows)
    require(len({(r["node"], r["ordinal"]) for r in rows}) == len(rows) and
            all(0 <= i < len(meshes) for i in multiplicity), "Ambiguous source instances")
    require([m["meshIndex"] for m in models] == list(groups) and len(set(groups)) == len(models),
            "Missing or repeated target")
    sizes = [len(m.triangles) for m in meshes]
    total = sum(sizes[r["mesh"]] for r in rows)
    expect(item, instances=len(rows), uniqueMeshes=len(meshes), uniqueTriangles=sum(sizes), instanceTriangles=total)
    tested = sum(sizes[i]*multiplicity[i] for i in groups)
    other = sum(sizes[r["mesh"]] for r in rows if r["mesh"] not in groups)
    require(tested+other == total and tested > 0, "Incorrect expanded source count")
    parent_bytes = upper = 0
    for m in models:
        i = m["meshIndex"]
        expect(m, instanceCount=multiplicity[i], sourceTriangles=sizes[i], parentBytes=m["parentTriangles"]*16)
        require((m["state"] == "parent" and 0 < m["parentTriangles"] < sizes[i]) or
                (m["state"] == "sourceOnly" and m["parentTriangles"] == 0), "Invalid retained source")
        if m["state"] == "parent":
            upper += (sizes[i]-m["parentTriangles"])*multiplicity[i]
            parent_bytes += m["parentBytes"]
    count = sum(multiplicity[i] for i in groups)
    return dict(replayedMeshes=len(groups), replayedInstances=count, replayedTriangles=tested,
                replayedUniqueTriangles=sum(sizes[i] for i in groups), fullSceneUniqueTriangles=sum(sizes),
                fullSceneSourceTriangles=total, fullSceneInstances=len(rows), untestedRetainedTriangles=other,
                untestedMeshes=len(meshes)-len(groups), untestedInstances=len(rows)-count,
                retainedL0IndexBytes=sum(m.triangles.size*m.indexStride for m in meshes),
                originalVertexBytes=sum(a.nbytes for m in meshes for a in m.attributes.values()),
                parentPayloadBytes=parent_bytes, parentDirectoryBytes=directory_bytes,
                v2DirectoryBytes=item["directoryBytes"], uniquePages=len(blocks),
                selectedFinePayloadBytes=sum(len(raw) for raw, _ in blocks.values()),
                upperRemovedIgnoringViewsAndPages=upper)


def verify_directory(root, model):
    base = root/parent.GORGE/f'mesh-{model["meshIndex"]}'
    expect(model, scene=parent.GORGE, parentDirectoryPath=pages.relative(base/"directory.json"))
    raw = rt_parts.pinned(model["parentDirectoryPath"], model["parentDirectorySha256"])
    metadata = {k:v for k,v in model.items() if k not in ("parentDirectoryPath", "parentDirectorySha256")}
    record = dict(schema="RVX.ParentIndexDirectory.v1", version=1, payloadVersion=1, recordBytes=16,
                  byteOrder="little", **metadata)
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


def build(result, item, meshes, rows, v2, root, control):
    expect(item, scene=parent.GORGE, assetId="rainfall-gorge-v1", meshSha256=parent.rock_cut.gorge.SOURCE,
           leavesSha256=parent.rock_cut.COMPANION_SHA256, uniqueMeshes=395, instances=887,
           uniqueTriangles=2075964, instanceTriangles=7240510)
    result["source"] = {k:item[k] for k in (*accounting.SOURCE_KEYS, "assetContentId", "cookedContentSha256",
                                             "catalogSha256", "manifestSha256", "cookManifestSha256")}
    groups, blocks = {}, {}
    directory_bytes = 0
    for index in TARGETS:
        mesh = meshes[index]
        owners = [r for r in rows if r["mesh"] == index]
        require((mesh.material, len(owners)) == BINDINGS[index], f"Unexpected source for mesh {index}")
        spans = parent.source_groups(v2, mesh, index)
        model, payload = parent.encode_model(item, index, mesh, owners, spans)
        if index == CONTROL:
            check_control(model, control)
        if model["state"] == "parent":
            require(parent.eligibility(mesh, item["materials"][mesh.material], owners) is None,
                    "Parent cannot represent all authored material bindings")
        checked, selected = cut.geometry(model, mesh, v2, payload)
        require(not blocks.keys() & selected.keys(), "Repeated source page owner")
        groups[index] = checked
        blocks.update(selected)
        parent.publish(root, model, payload)
        stored, size = verify_directory(root, model)
        require(stored == payload, "Different stored parent bytes")
        directory_bytes += size
        result["models"].append(model)
        print(index, model["state"], model["reason"], model["sourceTriangles"], model["parentTriangles"], flush=True)
    require(tuple(groups) == TARGETS and len(blocks) > max(cut.SLOTS), "Incomplete or too small replay population")
    info = result["population"] = population(item, meshes, rows, groups, result["models"], blocks, directory_bytes)
    instances, inventory = [], []
    for r in rows:
        i = r["mesh"]
        if i not in groups:
            continue
        mesh = meshes[i]
        world = cut.rock_raster.gorge.transform(mesh.positions, np.asarray(r["world"], dtype="<f4").astype(float))
        require(np.isfinite(world).all(), "Invalid transformed corners")
        instances.append(dict(meshIndex=i, mesh=mesh, node=r["node"], ordinal=r["ordinal"], groups=groups[i],
                              worldVertices=np.column_stack((world, np.ones(len(world))))))
        inventory.append(dict(meshIndex=i, node=r["node"], ordinal=r["ordinal"], material=r["material"],
                              eligibility=r["reason"], sourceTriangles=len(mesh.triangles),
                              transformSha256=digest(np.asarray(r["world"], "<f4").tobytes())))
    require(len(instances) == info["replayedInstances"], "Missing replay instance")
    result["instances"] = inventory
    result["states"] = dict(Counter(m["state"] for m in result["models"]))
    return instances, blocks


def schedule(bookmarks):
    require(len(bookmarks) == len(VIEWS) and {b["id"] for b in bookmarks} == set(VIEWS), "Wrong Gorge bookmarks")
    table = {b["id"]: b for b in bookmarks}
    visits, matrices = cut.schedule(parent.GORGE, table)
    # Repeat each additional bookmark so both entry and stationary view pairs are measured.
    visits[-3:-3] = [(name, "normal") for name in VIEWS[3:] for _ in range(2)]
    for name in VIEWS[3:]:
        matrices[name] = cut.projection._view_projection(table[name], (2560, 1440)).astype("<f4").astype(float)
    require(all(np.isfinite(m).all() for m in matrices.values()), "Nonfinite bookmark projection")
    return visits, matrices


def cold_cuts(instances, visits, projected, info, cache):
    """No delivered fine page. Compute actual cuts for each distinct view pair."""
    reports = {}
    before = visits[0][0]
    for name, _ in visits:
        identity = (before, name)
        if identity not in reports:
            now, prior = projected[name], projected[before]
            frame = cut.frame(instances, {}, now, prior)
            proof = replay.frame_facts(instances, now, prior, set(), cache)
            expect(frame, **{k:proof[k] for k in replay.CHECK_FIELDS})
            require(frame["removed"] <= info["upperRemovedIgnoringViewsAndPages"] and
                    frame["maxParentPixels"] <= cut.PIXELS, "Invalid no-fine-page cut")
            frame.update(view=name, previous=before, **replay.full_work(frame, info))
            reports[identity] = frame
        before = name
    return reports


def audit_scenario(trial, cold, info):
    """Check material-control preservation and distinguish ordinary and fault observations."""
    for frame in trial["frames"]:
        pair = frame["previous"], frame["view"]
        require(frame["removed"] <= cold[pair]["removed"] <= info["upperRemovedIgnoringViewsAndPages"] and
                frame["maxParentPixels"] <= cut.PIXELS, "More substitutions after supplying fine geometry")
        require(frame["byMesh"][CONTROL].get("parent", 0) == 0, "Nonmanifold control switched level")
        expect(frame, **replay.full_work(frame, info))
    normal = [f for f in trial["frames"] if f["event"] == "normal"]
    transitions = [f for f in normal if f["previous"] != f["view"]]
    settled = [f for f in normal if f["previous"] == f["view"]]
    require({f["view"] for f in settled} == set(VIEWS) and
            {f["view"] for f in transitions} == set(VIEWS), "Missing stationary or cross-view evidence")
    trial["stationaryRemoved"] = {v:max(f["removed"] for f in settled if f["view"] == v) for v in VIEWS}
    trial["crossViewRemoved"] = {f'{f["previous"]}->{f["view"]}':f["removed"] for f in transitions}
    trial["previousVetoObserved"] = any(f["previousVeto"] for f in transitions)


def peak(scenarios, group):
    entries = []
    for trial in scenarios:
        for i, f in enumerate(trial["frames"]):
            if group == "ordinary" and f["event"] != "normal":
                continue
            if group == "fault" and f["event"] not in replay.FAULTS:
                continue
            if group == "crossView" and (f["event"] != "normal" or f["previous"] == f["view"]):
                continue
            entries.append(dict(slots=trial["slots"], frame=i, **{k:f[k] for k in (
                "event", "previous", "view", "removed", "fullSceneEffectiveTriangles", "fullSceneFractionRemoved",
                "maxParentPixels", "orderedCutSha256")}))
    require(entries, f"Missing {group} frames")
    return max(entries, key=lambda e:e["removed"])


def run_cuts(result, instances, blocks, bookmarks, verify_open):
    visits, matrices = schedule(bookmarks)
    result["cameras"] = {b["id"]:dict(bookmark=b, matrixSha256=digest(matrices[b["id"]].astype("<f4").tobytes()))
                         for b in bookmarks}
    info = result["population"]
    projected = {name:[cut.bounds(obj, matrix) for obj in instances] for name,matrix in matrices.items()}
    cache = {}
    cold = cold_cuts(instances, visits, projected, info, cache)
    result["noFinePages"] = list(cold.values())
    scenarios = result["scenarios"]
    for slots in cut.SLOTS:
        trial = replay.replay(instances, blocks, visits, projected, slots, verify_open, info, cache)
        audit_scenario(trial, cold, info)
        scenarios.append(trial)
        print("slots", slots, trial["stationaryRemoved"], trial["crossViewRemoved"], flush=True)
    result["peaks"] = {key:peak(scenarios, key) for key in ("ordinary", "crossView", "fault")}
    # Do not count deliberately isolated single-page faults as ordinary rankings.
    result["isolatedParentPageChecks"] = (replay.independent_controls(instances, blocks, projected, verify_open, cache)
        if any(g.parent is not None for obj in instances for g in obj["groups"]) else None)


def collect(result, path, root):
    cut.check_dependencies()
    result["dependencies"] = dependencies()
    control, (item, meshes, rows, v2) = source(path, result)
    instances, blocks = build(result, item, meshes, rows, v2, root, control)
    manifest = parse(checked_bytes(pages.ROOT/item["manifestPath"], item["manifestSha256"]))
    sample, = (s for s in manifest["samples"] if s["id"] == parent.GORGE)
    run_cuts(result, instances, blocks, sample["cameraBookmarks"], lambda:cut.validate_open(v2, item))
    for model in result["models"]:
        verify_directory(root, model)
    checked_bytes(path.absolute(), result["inputSha256"])
    checked_bytes(pages.ROOT/result["priorPath"], result["priorSha256"])
    cut.check_dependencies()
    require(dependencies() == result["dependencies"], "Changed replay code")
    result["evidenceComplete"] = len(result["scenarios"]) == len(cut.SLOTS) and len(result["models"]) == len(TARGETS)
    result["passed"] = result["evidenceComplete"] and all(trial["passed"] for trial in result["scenarios"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    root, output = args.root.absolute(), args.output.absolute()
    require(args.input.absolute() == HOME/"vg61b-pages.json" and HOME.resolve(strict=True) == HOME and
            root == HOME/"vg62g-parent-data" and output == HOME/"vg62g-parent.json" and
            not any(p.exists() or p.is_symlink() for p in (root, output)), "Expected fresh Gorge outputs")
    result = dict(schema="RVX.GorgeParentStudy.v1", passed=False, evidenceComplete=False, errors=[], models=[],
                  scenarios=[], root=pages.relative(root), offlineOnly=True, performanceQualification=False,
                  visualApproval=False, extent=[2560, 1440], pixelLimit=cut.PIXELS, candidates=list(CANDIDATES),
                  control=CONTROL, scope="Authored V3 bindings and six static bookmarks, including the Walkthrough "
                  "bookmark. No simulated tour. Each ordered cut is replayed in original primitive order within "
                  "the nine tested meshes. All other meshes retain L0 in the expanded denominator. The pixel "
                  "limit bounds corresponding projected geometry only. No culling, occlusion, attribute or image "
                  "equivalence, GPU delivery, residency or speed claim. Negative and rejected inputs stay at L0. "
                  "Pass verifies the offline evidence and recovery, not a minimum triangle reduction.")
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

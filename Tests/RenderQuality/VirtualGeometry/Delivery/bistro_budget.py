"""CPU replay of two-view cuts and authenticated V2 deliveries for the complete VG62b Bistro cohort."""
import argparse
from collections import Counter
import hashlib
import json
import math
from pathlib import Path
import struct

import numpy as np

import bistro_parents as study
import cut_budget as cut
import parent_geometry as parent
import scene_page_inputs as pages
from matrix import checked_bytes, digest, expect, parse, require
from scene_outliers import registered


HOME = pages.HOME
VIEWS = ("hero", "street", "overview", "interior")
FAULTS = ("drop", "corrupt", "quarantined")
PRIME = ("open-good", "open-damaged")


def source(path, ledger):
    require(path.absolute() == HOME/"vg62b-parent.json", "Expected registered Bistro parents")
    doc, pin = registered(path.absolute(), ledger, "vg62b-parent")
    base, base_pin, files = parent.load_input(HOME/"vg61b-pages.json", ledger)
    previous, prior_pin = study.bind_prior(ledger, base, base_pin)
    expect(doc, schema="RVX.BistroParentStudy.v1", passed=True, evidenceComplete=True, errors=[], offlineOnly=True,
           inputPath="build/RVXBatch01/vg61b-pages.json", inputSha256=base_pin, archive=base["archive"],
           archiveSha256=base["archiveSha256"], cookerSha256=base["cookerSha256"], dependencies=study.dependencies(),
           root="build/RVXBatch01/vg62b-parent-data", priorPath="build/RVXBatch01/vg62-parent.json",
           priorSha256=prior_pin, visualApproval=False, performanceQualification=False)
    cut.check_dependencies()
    for item, (name, package, asset, _) in zip(base["models"], pages.sources(files), strict=True):
        meshes, rows, v2 = parent.read_asset(item, asset, package)
        if name == parent.BISTRO:
            bistro = item, meshes, rows, v2
    return doc, pin, previous, bistro


def audit_meshes(doc, previous, item, meshes, rows, v2):
    expect(doc["source"], **{k: item[k] for k in (*study.SOURCE_KEYS, "catalogSha256", "manifestSha256",
           "cookManifestSha256", "assetContentId", "cookedContentSha256", "uniqueMeshes", "instances",
           "uniqueTriangles", "instanceTriangles", "eligibleInstances")})
    by_mesh, selected = study.cohort(meshes, rows)
    require(len(selected) == 141 and len(rows) == 2909 and len(meshes) == 551, "Wrong published Bistro cohort")
    expect(doc, selectedIndices=selected, originalControls=study.validate_cohort(
        doc["inventory"], doc["models"], doc["negativeControl"], selected))
    models = {m["meshIndex"]:m for m in (*doc["models"], doc["negativeControl"])}
    groups, raw_pages, details = {}, {}, []
    require(len(models) == 142 and len(doc["inventory"]) == len(meshes), "Missing or duplicate mesh")
    directory_bytes = parent_bytes = 0
    for i, (mesh, owners, inventory) in enumerate(zip(meshes, by_mesh, doc["inventory"], strict=True)):
        model = models.get(i)
        computed = study.inventory_row(i, mesh, owners, study.area_diagnostics(mesh), model)
        require(computed == inventory, f"Source, transform or budget changed for mesh {i}")
        if model is None:
            continue
        expect(model, **{k:item[k] for k in study.SOURCE_KEYS}, material=mesh.material,
               materialSha256=item["materials"][mesh.material]["sha256"], instanceCount=len(owners))
        if i in previous:
            study.verify_previous(model, previous[i])
        if model["state"] == "parent":
            require(parent.eligibility(mesh, item["materials"][mesh.material], owners) is None,
                    f"Ineligible parent {i}")
        payload, size = study.verify_directory(pages.ROOT/doc["root"], model)
        sections, observed = cut.geometry(model, mesh, v2, payload)
        require(not (observed.keys() & raw_pages.keys()), "Page has multiple mesh owners")
        if i == study.CONTROL:
            expect(item["materials"][mesh.material], alpha=1, blend=1)
            require(all(g.parent is None for g in sections), "Masked control acquired a parent")
        groups[i] = sections
        raw_pages.update(observed)
        directory_bytes += size
        parent_bytes += len(payload)
        details.append(dict(meshIndex=i, state=model["state"], pages=sorted(observed),
                            instances=len(owners), groups=len(sections), sourceTriangles=len(mesh.triangles),
                            parentTriangles=model["parentTriangles"], parentSha256=model["parentSha256"],
                            parentDirectorySha256=model["parentDirectorySha256"]))
    expect(doc, directoryBytesIncludingControl=directory_bytes, allMeshes=study.summarize(doc["inventory"]),
           attempts=study.summarize([doc["inventory"][i] for i in selected]))
    expect(doc["attempts"], parentMeshes=16, parentInstances=26)
    expect(doc["attempts"]["unique"], parentBytes=parent_bytes)
    instances = []
    for row in rows:
        index = row["mesh"]
        if index not in groups:
            continue
        mesh = meshes[index]
        world = cut.rock_raster.gorge.transform(mesh.positions, np.asarray(row["world"], dtype="<f4").astype(float))
        require(np.isfinite(world).all(), "Nonfinite world position")
        instances.append(dict(meshIndex=index, mesh=mesh, groups=groups[index], node=row["node"], ordinal=row["ordinal"],
                              worldVertices=np.column_stack((world, np.ones(len(world))))))
    tested = sum(len(inst["mesh"].triangles) for inst in instances)
    excluded = sum(len(meshes[row["mesh"]].triangles) for row in rows if row["mesh"] not in groups)
    require(tested + excluded == item["instanceTriangles"] and len(instances) ==
            doc["attempts"]["instances"] + doc["negativeControl"]["instanceCount"], "Incomplete source denominator")
    meta = dict(meshes=details, replayedMeshes=len(groups), replayedInstances=len(instances),
                replayedTriangles=tested, untestedMeshes=len(meshes)-len(groups), untestedInstances=len(rows)-len(instances),
                untestedRetainedTriangles=excluded, fullSceneSourceTriangles=item["instanceTriangles"],
                retainedL0IndexBytes=doc["allMeshes"]["unique"]["sourceIndexBytes"],
                originalVertexBytes=doc["allMeshes"]["unique"]["vertexBytes"],
                replayedOrdinalBytes=4*sum(len(meshes[i].triangles) for i in groups),
                parentPayloadBytes=parent_bytes, parentDirectoryBytes=directory_bytes,
                selectedFinePayloadBytes=sum(len(b) for b, _ in raw_pages.values()),
                v2DirectoryBytes=item["directoryBytes"], uniquePages=len(raw_pages))
    return instances, raw_pages, meta


def camera_path(bookmarks):
    """Preserve the original fault windows. Add Interior before the final revisit."""
    visits, matrices = cut.schedule(parent.BISTRO, bookmarks)
    visits[-3:-3] = [("interior", "normal")]*2
    matrices["interior"] = cut.projection._view_projection(bookmarks["interior"], (2560, 1440)).astype("<f4").astype(float)
    require(set(matrices) == set(VIEWS) and all(np.isfinite(m).all() for m in matrices.values()), "Missing camera")
    return visits, matrices


def ordered_hash(obj, parental, cache):
    """Independently recover original-order output for a set of chosen parent groups."""
    mesh = obj["mesh"]
    key = (obj["meshIndex"], tuple(parental))
    if key not in cache:
        faces = mesh.triangles.copy()
        live = np.ones(len(faces), dtype=bool)
        for index in parental:
            g = obj["groups"][index]
            ids = g.parent[:, 0]
            require(np.isin(ids, g.ordinals).all() and live[g.ordinals].all(), "Foreign or duplicate parent")
            live[g.ordinals] = False
            live[ids] = True
            faces[ids] = g.parent[:, 1:]
        ids = np.flatnonzero(live).astype("<u4")
        output = np.column_stack((ids, faces[ids])).astype("<u4")
        cache[key] = len(ids), digest(output.tobytes())
    return cache[key]


def frame_facts(instances, now, prior, delivered, cache, fault=None):
    """Classify actual choices, including unchanged parents. Reproduce the cut digest independently."""
    levels, uses, parent_pages, permitted, reducing = Counter(), Counter(), set(), set(), set()
    reducing_instances, served = set(), set()
    ordered = hashlib.sha256()
    faults = []
    source = triangles = removed = veto = active = substitutions = 0
    for obj, current, previous in zip(instances, now, prior, strict=True):
        owner = (obj["node"], obj["ordinal"], obj["meshIndex"])
        chosen = []
        source += len(obj["mesh"].triangles)
        for i, (group, a, b) in enumerate(zip(obj["groups"], current, previous, strict=True)):
            available = group.page in delivered
            eligible = group.parent is not None and max(a, b) <= cut.PIXELS
            if group.parent is not None:
                parent_pages.add(group.page)
                if eligible:
                    permitted.add(group.page)
            kind = "fine" if available else "parent" if eligible else "source"
            levels[kind] += 1
            if kind == "fine":
                uses[group.page] += 1
                served.add((group.page, owner))
            elif kind == "parent":
                active += 1
                chosen.append(i)
                if len(group.pairs):
                    substitutions += 1
                    reducing.add(group.page)
                    reducing_instances.add(owner)
                    removed += 2*len(group.pairs)
            elif group.parent is not None and a <= cut.PIXELS < b:
                veto += 1
            if group.page == fault:
                faults.append(dict(node=owner[0], ordinal=owner[1], meshIndex=owner[2], group=i, level=kind,
                                   hasParent=group.parent is not None, removed=2*len(group.pairs) if kind=="parent" else 0))
        count, pin = ordered_hash(obj, chosen, cache)
        triangles += count
        ordered.update(struct.pack("<4I", *owner, count))
        ordered.update(bytes.fromhex(pin))
    require(source == triangles+removed and set(uses) == set(delivered), "Wrong original or fine work")
    users = Counter(k for k, _ in served)
    return dict(orderedCutSha256=ordered.hexdigest(), triangles=triangles, removed=removed,
                groups=dict(levels), fineUses={str(k):n for k,n in uses.items()}, previousVeto=veto,
                parentBearingPages=sorted(parent_pages), fineParentPages=sorted(parent_pages & set(delivered)),
                withinBoundPages=sorted(permitted), reducingParentPages=sorted(reducing),
                parentGroupInstances=active, reducingGroupInstances=substitutions,
                reducingInstances=len(reducing_instances), sharedFinePages=sorted(k for k,n in users.items() if n>1),
                fineInstanceUses=sum(users.values()), failedPageGroups=faults)


CHECK_FIELDS = ("orderedCutSha256", "triangles", "removed", "groups", "fineUses", "previousVeto")


def full_work(frame, population):
    require(frame["triangles"] + frame["removed"] == population["replayedTriangles"] and
            population["replayedTriangles"] + population["untestedRetainedTriangles"] ==
            population["fullSceneSourceTriangles"], "Lost source triangles from denominator")
    effective = frame["triangles"] + population["untestedRetainedTriangles"]
    return dict(fullSceneEffectiveTriangles=effective,
                fullSceneFractionRemoved=frame["removed"]/population["fullSceneSourceTriangles"])


def ranking(instances, current, previous, capacity):
    work = [(g, a, b) for obj, now, prior in zip(instances, current, previous, strict=True)
            for g, a, b in zip(obj["groups"], now, prior, strict=True)]
    votes = Counter()
    for group, a, b in work:
        votes[group.page] += int(group.parent is None or a > cut.PIXELS or b > cut.PIXELS)
    ordered = sorted(votes, key=lambda p: (-votes[p], p))
    require(ordered == cut.select(work, len(votes)) and len(ordered) > capacity, "Changed or incomplete page ranks")
    return ordered, digest(b"".join(struct.pack("<II", p, votes[p]) for p in ordered))


def summarize_observations(frames):
    """Absence of a naturally scheduled fault is not a recovery observation."""
    normal = [r for r in frames if r["event"] == "normal"]
    eligible = [r for r in normal if r["parentUse"]["withinBoundPages"]]
    faults = [g for r in frames if r["event"] in FAULTS for g in r["parentUse"]["failedPageGroups"]]
    parent_faults = [g for g in faults if g["hasParent"]]
    def unique(key):
        return sorted({p for r in normal for p in r["parentUse"][key]})
    return dict(ordinaryVisits=len(normal), withinBoundVisits=len(eligible),
                parentSelectedVisits=sum(bool(r["parentUse"]["parentGroupInstances"]) for r in normal),
                parentReducedVisits=sum(r["removed"] > 0 for r in normal),
                maximumRemoved=max(r["removed"] for r in normal),
                maximumFullSceneFractionRemoved=max(r["fullSceneFractionRemoved"] for r in normal),
                deliveredParentPages=unique("fineParentPages"), reducingParentPages=unique("reducingParentPages"),
                sharedDeliveredPages=unique("sharedFinePages"), failureGroupInstances=len(faults),
                failureLevels=dict(Counter(g["level"] for g in faults)),
                parentBearingFaultObserved=bool(parent_faults),
                parentBearingFaultLevels=dict(Counter(g["level"] for g in parent_faults)) if parent_faults else None,
                parentReducedDuringFault=any(g["removed"] for g in parent_faults) if parent_faults else None)


def replay(instances, raw_pages, visits, projected, slots, verify_open, population, cache):
    scenario = cut.simulate(instances, raw_pages, visits, projected, slots, verify_open)
    previous = visits[0][0]
    for frame, (view, event) in zip(scenario["frames"], visits, strict=True):
        expect(frame, view=view, previous=previous, event=event)
        now, prior = projected[view], projected[previous]
        ordered, pin = ranking(instances, now, prior, slots)
        wanted = ordered[1:slots+1] if event in PRIME else ordered[:slots]
        expect(frame, wanted=wanted)
        fault = wanted[0] if event in FAULTS else None
        delivered = set(wanted)-({fault} if fault is not None else set())
        expect(frame, available=sorted(delivered),
               consumerCopyBytes=sum(len(raw_pages[k][0]) for k in delivered))
        observed = frame_facts(instances, now, prior, delivered, cache, fault)
        expect(frame, **{k:observed[k] for k in CHECK_FIELDS})
        require(frame["residentBytes"] <= slots*cut.PAGE_BYTES and frame["maxParentPixels"] <= cut.PIXELS and
                (fault is None or (observed["failedPageGroups"] and
                 all(g["level"] != "fine" for g in observed["failedPageGroups"]))), "Invalid page delivery")
        frame.update(full_work(frame, population))
        frame["parentUse"] = {k:v for k,v in observed.items() if k not in CHECK_FIELDS}
        frame["parentUse"].update(prioritySha256=pin, priorityCount=len(ordered),
                                  parentPageRanks={str(p):i+1 for i,p in enumerate(ordered)
                                                   if p in observed["parentBearingPages"]})
        previous = view
    scenario["observations"] = summarize_observations(scenario["frames"])
    return scenario


def single_page_events(raw_pages, target, verify_open):
    """Independent one-slot fault/control experiment. Never inject a page into the ranked schedule."""
    sequence = []
    for epoch, events in ((1, ("drop", "retry", "warm")), (2, ("corrupt", "quarantined")), (3, ("reopen", "warm"))):
        verify_open()
        cache = cut.Cache(raw_pages, 1, epoch, target if epoch == 2 else None)
        for event in events:
            resident, io = cache.acquire([target], target if event == "drop" else None)
            failed = event in FAULTS
            require(set(resident) == (set() if failed else {target}), "Unexpected isolated delivery")
            expect(io, readPages=[target] if event in ("retry", "corrupt", "reopen") else [],
                   hitPages=[target] if event == "warm" else [],
                   failures={str(target): "Unavailable" if event == "drop" else "Corrupt"} if failed else {},
                   quarantined=[target] if epoch == 2 else [],
                   quarantineHits=[target] if event == "quarantined" else [])
            if not failed:
                require(resident[target].tobytes() == bytes(raw_pages[target][0]), "Recovered different page")
            sequence.append((event, epoch, resident, io))
    return sequence


def page_experiment(instances, raw_pages, projected, target, verify_open, cache):
    indices = [i for i, obj in enumerate(instances) if any(g.page == target for g in obj["groups"])]
    objects = [instances[i] for i in indices]
    require(objects, "No instance covers isolated page")
    sequence = single_page_events(raw_pages, target, verify_open)
    report = dict(page=target, meshIndex=objects[0]["meshIndex"], bindings=len(objects),
                  events=[dict(event=e, epoch=gen, activity=activity) for e,gen,_,activity in sequence], views={})
    for name, all_bounds in projected.items():
        current = [all_bounds[i] for i in indices]
        hashes = {}
        for event, _, resident, _ in sequence:
            # The page fault remains isolated. Other pages are absent from
            # this independent cold control in every arm, including the retry.
            output = cut.frame(objects, resident, current, current)
            facts = frame_facts(objects, current, current, set(resident), cache, target)
            expect(output, **{k:facts[k] for k in CHECK_FIELDS})
            target_rows = facts["failedPageGroups"]
            require(target_rows and all((g["level"] == "fine") == (event not in FAULTS) for g in target_rows),
                    "Unexpected isolated target level")
            label = "absent" if event in FAULTS else "delivered"
            summary = dict(orderedCutSha256=output["orderedCutSha256"], triangles=output["triangles"],
                           levels=dict(Counter(r["level"] for r in target_rows)),
                           targetRemoved=sum(g["removed"] for g in target_rows))
            require(hashes.setdefault(label, summary) == summary, "Isolated recovery changed the matching cut")
        require(hashes["absent"]["triangles"] + hashes["absent"]["targetRemoved"] ==
                hashes["delivered"]["triangles"], "Unexplained loss outside isolated target")
        report["views"][name] = hashes
    return report


def independent_controls(instances, raw_pages, projected, verify_open, cache):
    targets = sorted({g.page for obj in instances for g in obj["groups"] if g.parent is not None})
    cases = [page_experiment(instances, raw_pages, projected, target, verify_open, cache) for target in targets]
    require(cases, "Expected verified parent-bearing Bistro pages")
    summaries = {}
    for view in projected:
        observations = [c["views"][view]["absent"] for c in cases]
        levels = Counter()
        for obs in observations:
            levels.update(obs["levels"])
        summaries[view] = dict(affectedLevels=dict(levels), reducingPages=sum(r["targetRemoved"]>0 for r in observations),
                               fallbackToL0Observed=bool(levels["source"]), parentObserved=bool(levels["parent"]))
    return dict(scope="Isolated cold single-page faults only. Each case holds the same real camera for both views. "
                      "No priority edits or measured hardware IO. Cases are independent and never summed as a frame.",
                pageCount=len(cases), summaries=summaries, cases=cases)


def collect(result, path):
    ledger = parse(checked_bytes(pages.ROOT/"feature_list.json"))
    doc, pin, previous, (item, meshes, rows, v2) = source(path, ledger)
    result.update(inputPath=pages.relative(path.absolute()), inputSha256=pin, source=doc["source"],
                  sourceStudySha256=doc["inputSha256"], priorStudySha256=doc["priorSha256"],
                  archiveSha256=doc["archiveSha256"], dependencies=doc["dependencies"],
                  projectionDependencies=cut.PROJECTION_PINS, cohortToolSha256=pages.file_digest(Path(study.__file__)))
    instances, raw_pages, population = audit_meshes(doc, previous, item, meshes, rows, v2)
    result["population"] = population
    manifest = parse(checked_bytes(pages.ROOT/item["manifestPath"], item["manifestSha256"]))
    sample, = (v for v in manifest["samples"] if v["id"] == parent.BISTRO)
    bookmarks = {b["id"]:b for b in sample["cameraBookmarks"]}
    require(len(bookmarks) == len(sample["cameraBookmarks"]) and set(bookmarks) == set(VIEWS),
            "Expected the four pinned Bistro bookmarks")
    visits, matrices = camera_path(bookmarks)
    result["cameras"] = {name:dict(bookmark=bookmarks[name], matrixSha256=digest(m.astype("<f4").tobytes()))
                         for name,m in matrices.items()}
    projected = {name:[cut.bounds(instance, matrix) for instance in instances] for name,matrix in matrices.items()}
    cache = {}
    def verify_open():
        cut.validate_open(v2, item)
    for slots in cut.SLOTS:
        trial = replay(instances, raw_pages, visits, projected, slots, verify_open, population, cache)
        result["scenarios"].append(trial)
        print(slots, "slots", trial["observations"]["parentReducedVisits"], "ordinary visits reduced, peak",
              trial["observations"]["maximumRemoved"], "triangles removed", flush=True)
    result["isolatedParentPageChecks"] = independent_controls(instances, raw_pages, projected, verify_open, cache)
    checked_bytes(path.absolute(), pin)
    for key in ("input", "prior"):
        checked_bytes(pages.ROOT/doc[key+"Path"], doc[key+"Sha256"])
    for model in (*doc["models"], doc["negativeControl"]):
        study.verify_directory(pages.ROOT/doc["root"], model)
    cut.check_dependencies()
    require(study.dependencies() == doc["dependencies"] and
            pages.file_digest(Path(study.__file__)) == result["cohortToolSha256"], "Changed budget dependencies")
    result["evidenceComplete"] = len(result["scenarios"]) == 4
    result["passed"] = result["evidenceComplete"] and all(s["passed"] for s in result["scenarios"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    require(args.input.absolute() == HOME/"vg62b-parent.json" and args.output.absolute() == HOME/"vg62b-budget.json"
            and HOME.resolve(strict=True) == HOME and not args.output.is_symlink(), "Wrong input or output path")
    result = dict(schema="RVX.BistroCutBudget.v1", passed=False, evidenceComplete=False, scenarios=[], errors=[],
                  offlineOnly=True, performanceQualification=False, visualApproval=False, extent=[2560, 1440],
                  pixelLimit=cut.PIXELS, scope="CPU replay of the complete selected Bistro population plus the "
                  "source-only mask control. The ordered cut digest covers replayed instances in authored node and "
                  "primitive order, not untested meshes. The full-scene denominator retains every untested L0 "
                  "triangle. Ranks include all tested pages, ordered by votes then page ID. Priming opens omit "
                  "the highest priority page to prepare a miss. Only normal visits enter ordinary summaries. "
                  "Pass certifies replay checks, not an unobserved branch. Projection bounds concern geometry "
                  "only. No culling, visibility, rendered quality, device timing or actual GPU memory is inferred.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result, args.input)
        except pages.ERRORS as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, allow_nan=False, indent=2)
        out.write("\n")
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()

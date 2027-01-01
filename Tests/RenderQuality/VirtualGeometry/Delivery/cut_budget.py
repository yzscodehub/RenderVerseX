"""Replay complete, source-ordered index cuts over authenticated parent blocks and real V2 pages."""
import argparse
from collections import Counter, OrderedDict
from dataclasses import dataclass
from hashlib import sha256
import json
import math
from pathlib import Path
import struct
import sys

import numpy as np

import scene_page_inputs as pages
from matrix import checked_bytes, digest, expect, parse, require
from scene_outliers import registered
import geometry_projection as projection
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import rock_cut
import rock_raster


TARGETS = {"rainfall-gorge": (211, 212), "bistro-showcase": (221, 486, 239, 471)}
SLOTS = (1, 2, 4, 12)
PAGE_BYTES = 65536
PIXELS = 1.
PROJECTION_PINS = {
    "Tests/RenderQuality/GorgeGeometry/geometry_projection.py":"7a352ea4a75d10fa512a37b18aefdb5c0e5067f113571cd9483afc2304cdabe2",
    "Tests/RenderQuality/VirtualGeometry/rock_raster.py":"5d67445314939ba23dc28049e56acc71284c45c839853e43e457447056f45baa",
    "Tests/RenderQuality/VirtualGeometry/gorge.py":"4d7f697e0822bdef62383750221a40e65570f5943d886d5d8680b40174155212",
}


def check_dependencies():
    modules = (projection, rock_raster, rock_raster.gorge)
    for module, (path, pin) in zip(modules, PROJECTION_PINS.items(), strict=True):
        require(Path(module.__file__).resolve(strict=True) == pages.ROOT/path, "Wrong projection module")
        checked_bytes(pages.ROOT/path, pin)


@dataclass(frozen=True)
class Group:
    page: int
    first: int
    ordinals: np.ndarray
    parent: np.ndarray | None
    pairs: np.ndarray
    vertices: np.ndarray


def split_edges(faces):
    return faces[:, [0, 1, 1, 2, 2, 0]].reshape(-1, 2)


def protected(positions, faces):
    """Lock coincident vertex IDs and the ends of every unpaired or non-manifold group edge."""
    _, inverse, count = np.unique(positions, axis=0, return_inverse=True, return_counts=True)
    result = count[inverse.ravel()] > 1
    seen = np.zeros(len(positions), dtype=bool)
    for tri in faces:
        used = np.unique(tri)
        result[used] |= seen[used]
        seen[used] = True
        edges = split_edges(tri)
        unique, uses = np.unique(np.sort(edges, axis=1), axis=0, return_counts=True)
        result[unique[uses != 2].ravel()] = True
    return result


def parent_rows(source, pairs, locked):
    """Apply one simultaneous contraction map. Retain every surviving source ID and directed boundary."""
    if not len(pairs):
        return source
    require(len(np.unique(pairs)) == pairs.size and pairs.min() >= 0 and pairs.max() < len(locked) and
            not locked[pairs].any() and np.isin(pairs, source[:, 1:]).all(), "Invalid, seam or boundary endpoint")
    mapped = source.copy()
    remap = np.arange(len(locked), dtype="<u4")
    remap[pairs[:, 1]] = pairs[:, 0]
    mapped[:, 1:] = remap[source[:, 1:]]
    dead = (mapped[:, 1:] == mapped[:, [2, 3, 1]]).any(axis=1)
    live = mapped[~dead]
    require(len(live) and dead.sum() == 2*len(pairs), "Unexpected contraction loss")
    require(np.array_equal(rock_cut.directed_boundary(source[:, 1:]), rock_cut.directed_boundary(live[:, 1:])),
            "Changed directed half-edge boundary")
    rock_cut.segment_survives(mapped[dead, 1:], live[:, 1:])
    return live


def geometry(model, mesh, v2, payload):
    """Derive all page and group ranges from the checked V2, never from the parent directory."""
    index = model["meshIndex"]
    expect(model, material=mesh.material, section=0, sourceTriangles=len(mesh.triangles))
    raw_pages, intervals = {}, []
    first = 0
    for page in range(pages.HEADER.unpack_from(v2)[5]):
        entry = pages.PAGE.unpack_from(v2, pages.HEADER.size+page*pages.PAGE.size)
        offset, size, count, pin = entry[8:]
        if entry[0] == index:
            block = memoryview(v2)[offset:offset+size]
            require(entry[1:3] == (0, mesh.material) and size == count*16 and sha256(block).digest() == pin,
                    "Unbound V2 page")
            raw_pages[page] = (block, pin)
            for start in range(0, count, 2048):
                n = min(count-start, 2048)
                data = np.frombuffer(block, "<u4", n*4, start*16).reshape(-1, 4)
                require(np.array_equal(data[:,1:], mesh.triangles[data[:,0]]), "Wrong child triangle corners")
                intervals.append((page, start, first+start, entry[3]+start//128, data))
        first += count
    require(intervals and np.array_equal(np.sort(np.concatenate([r[4][:,0] for r in intervals])),
            np.arange(len(mesh.triangles))), "Incomplete L0 ownership")
    locked = protected(mesh.positions, [r[4][:,1:] for r in intervals])
    groups, cursor, framed = [], 0, sha256()
    for i, (row, interval) in enumerate(zip(model["groups"], intervals, strict=True)):
        page, local, global_start, leaf, data = interval
        nodes = np.unique(data[:,1:])
        coords = mesh.positions[nodes]
        expect(row, index=i, firstLeaf=leaf, leafCount=(len(data)+127)//128, pageIndices=[page],
               firstTriangle=global_start, sourceTriangles=len(data), material=mesh.material, section=0,
               sourceSha256=digest(data.tobytes()))
        require(np.array_equal(row["lo"],coords.min(0)) and np.array_equal(row["hi"],coords.max(0)),
                "Incorrect group bounds")
        pairs = np.asarray(row["pairs"], dtype=np.int64).reshape(-1,2)
        require(row["pairs"] == pairs.tolist() and row["error"] == rock_cut.upper_error(mesh.positions, pairs),
                "Invalid local error or endpoint list")
        parent = None
        if row["state"] == "parent":
            expected = parent_rows(data, pairs, locked)
            expect(row, byteOffset=cursor, parentTriangles=len(expected), byteCount=expected.nbytes)
            raw = memoryview(payload)[cursor:cursor+expected.nbytes]
            require(digest(raw) == row["sha256"] and raw == expected.tobytes(), "Changed parent records")
            parent = np.frombuffer(raw, "<u4").reshape(-1,4)
            framed.update(struct.pack("<I", len(parent)))
            framed.update(parent[:,1:].tobytes())
            cursor += len(raw)
        else:
            expect(row, state="sourceOnly", pairs=[], parentTriangles=0, byteOffset=0, byteCount=0, sha256=None)
        groups.append(Group(page, local, data[:,0].copy(), parent, pairs, nodes))
    require(cursor == len(payload) == model["parentTriangles"]*16 and
            model["state"] == ("parent" if cursor else "sourceOnly"), "Incomplete parent or trailing payload")
    expect(model, parentBytes=cursor, framedIndexSha256=framed.hexdigest() if cursor else None)
    return groups, raw_pages


def projection_bound(clip, pairs, vertices):
    # Even a zero-contraction parent must give way at a clip-plane crossing.
    p = clip[vertices]
    if (not np.isfinite(p).all() or p[:,3].min() <= 1.e-4 or p[:,2].min() <= 0 or
            (p[:,3]-p[:,2]).min() <= 1.e-5):
        return math.inf
    return rock_raster.envelope(clip, pairs, vertices)


def bounds(instance, matrix):
    clip = instance["worldVertices"] @ matrix
    return [projection_bound(clip, g.pairs, g.vertices) if g.parent is not None else math.inf
            for g in instance["groups"]]


def covers(groups, choices):
    """Exactly one assignment per logical group, including all children of a contraction."""
    require(len(choices) == len(groups) and sorted(i for i, _ in choices) == list(range(len(groups))),
            "Missing or duplicate group")
    for i, kind in choices:
        require(kind in ("source", "fine", "parent") and (kind != "parent" or groups[i].parent is not None),
                "Unknown or absent group level")


def cut(instance, resident, now, previous):
    groups = instance["groups"]
    faces = instance["mesh"].triangles
    selected = np.empty_like(faces)
    retained = np.zeros(len(faces), dtype=bool)
    choices, maximum, rejected, influenced = [], 0., 0, 0
    uses = Counter()
    for i, (group, current, prior) in enumerate(zip(groups, now, previous, strict=True)):
        limit = max(current, prior)
        if group.page in resident:
            kind = "fine"
            uses[group.page] += 1
            rows = resident[group.page][group.first:group.first+len(group.ordinals)]
            require(np.array_equal(rows[:,0], group.ordinals) and
                    np.array_equal(rows[:,1:], faces[group.ordinals]), "Incorrect resident child span")
        elif group.parent is not None and limit <= PIXELS:
            kind, rows = "parent", group.parent
            maximum = max(maximum, limit)
        else:
            # Resolve from the retained L0, never from the contents of a missing page.
            kind, rows = "source", None
            rejected += int(group.parent is not None)
            influenced += int(current <= PIXELS < prior)
        ids = group.ordinals if rows is None else rows[:,0]
        require(len(ids) and not retained[ids].any(), "Repeated or empty source coverage")
        selected[ids] = faces[ids] if rows is None else rows[:,1:]
        retained[ids] = True
        choices.append((i, kind))
    covers(groups, choices)
    require(sum(len(groups[i].ordinals) for i,_ in choices) == len(faces), "Incomplete group coverage")
    # Compact by ORIGINAL primitive number, independent of page and parent record order.
    ids = np.flatnonzero(retained).astype("<u4")
    output = np.column_stack((ids, selected[ids]))
    removed = sum(2*len(groups[i].pairs) for i,k in choices if k == "parent")
    require(len(output)+removed == len(faces) and np.all(ids[1:] > ids[:-1]), "Unaccounted cut triangles")
    if not removed:
        require(np.array_equal(output[:,1:], faces), "Unchanged level did not reproduce L0")
    return dict(choices=Counter(k for _,k in choices), byGroup=dict(choices), fineUses=uses,
                parentRejected=rejected, previousVeto=influenced,
                triangles=len(output), removed=removed, maxPixels=maximum, sha256=digest(output.tobytes()))


def select(work, capacity):
    """One vote per group-instance needing fine data. Break ties by page ID and charge each page once."""
    priorities = Counter()
    for group, now, previous in work:
        priorities[group.page] += int(group.parent is None or max(now, previous) > PIXELS)
    return sorted(priorities, key=lambda p: (-priorities[p], p))[:capacity]


class Cache:
    """CPU model of single-consumer LRU, quarantine and copy-before-next-acquire."""
    def __init__(self, archive, slots, epoch, damaged=None):
        require(archive and slots > 0 and epoch > 0, "Invalid cache generation")
        self.epoch = epoch
        self.capacity = min(slots, len(archive))
        self.pages = dict(archive)
        self.resident = OrderedDict()
        self.quarantine = set()
        if damaged is not None:
            # This open sees one immutable corrupted payload and the original trusted digest.
            raw, pin = self.pages[damaged]
            copy = bytearray(raw)
            copy[-1] ^= 1
            self.pages[damaged] = (bytes(copy), pin)

    def acquire(self, requests, unavailable=None):
        require(0 < len(requests) <= self.capacity and len(set(requests)) == len(requests) and
                all(p in self.pages for p in requests), "Invalid page request set")
        observed, reads, hits, failed, evicted, quarantined_hits = {}, [], [], {}, [], []
        before = list(self.resident)
        # Touch wanted resident pages before filling misses so they remain available.
        for page in sorted(requests, key=lambda p:p not in self.resident):
            if page in self.quarantine:
                failed[str(page)] = "Corrupt"
                quarantined_hits.append(page)
                continue
            if page in self.resident:
                data = self.resident[page]
                self.resident.move_to_end(page)
                hits.append(page)
            elif page == unavailable:
                failed[str(page)] = "Unavailable"
                continue
            else:
                raw, pin = self.pages[page]
                reads.append(page)
                data = bytes(raw)
                if sha256(data).digest() != pin:
                    self.quarantine.add(page)
                    failed[str(page)] = "Corrupt"
                    continue
                require(0 < len(data) <= PAGE_BYTES and len(data)%16 == 0, "Bad child payload")
                if len(self.resident) == self.capacity:
                    victim, _ = self.resident.popitem(last=False)
                    evicted.append(victim)
            self.resident[page] = data
            require(len(self.resident) <= self.capacity, "Exceeded model capacity")
            observed[page] = np.frombuffer(data, "<u4").reshape(-1,4).copy()
        return observed, dict(readPages=reads, hitPages=hits, reads=len(reads), hits=len(hits), failures=failed,
                              evicted=evicted, priorLRU=before, residentLRU=list(self.resident),
                              quarantined=sorted(self.quarantine), quarantineHits=quarantined_hits,
                              readBytes=sum(len(self.pages[p][0]) for p in reads))


def schedule(name, bookmarks):
    primary, other = ("forest", "shore") if name == "rainfall-gorge" else ("street", "overview")
    # Fresh opens prime good pages excluding the intended fault. The two endpoints
    # of the view pair are stationary throughout each fault and recovery sequence.
    visits = [("hero","normal")]*2
    visits += [(primary,e) for e in ("normal","open-good","drop","normal","normal")]
    visits += [(other,e) for e in ("normal","open-damaged","corrupt","quarantined","reopen","normal")]
    visits += [("hero","normal")]*3
    cameras = {key:bookmarks[key] for key in ("hero", primary, other)}
    return visits, {k:projection._view_projection(v, (2560,1440)).astype("<f4").astype(float)
                    for k,v in cameras.items()}



def frame(instances, resident, current, previous, watched=None):
    choices, uses, h = Counter(), Counter(), sha256()
    maximum = 0.
    totals = Counter()
    per_mesh, targets = {}, []
    for instance, now, prior in zip(instances, current, previous, strict=True):
        item = cut(instance, resident, now, prior)
        if watched is not None:
            for i, g in enumerate(instance["groups"]):
                if g.page != watched:
                    continue
                require(instance["meshIndex"] == 211 and g.parent is not None, "Expected a real 211 parent")
                kind = item["byGroup"][i]
                accepted = now[i] <= PIXELS and prior[i] <= PIXELS
                require(kind == ("fine" if watched in resident else "parent" if accepted else "source"),
                        "Incorrect target fallback selection")
                targets.append(dict(node=instance["node"], ordinal=instance["ordinal"], group=i, level=kind,
                                    currentPixels=now[i] if math.isfinite(now[i]) else None,
                                    previousPixels=prior[i] if math.isfinite(prior[i]) else None,
                                    removed=2*len(g.pairs) if kind == "parent" else 0))
        counts = item["choices"]
        choices.update(counts)
        uses.update(item["fineUses"])
        per_mesh.setdefault(instance["meshIndex"], Counter()).update(counts)
        maximum = max(maximum, item["maxPixels"])
        totals.update({k:item[k] for k in ("triangles", "removed", "parentRejected", "previousVeto")})
        h.update(struct.pack("<4I", instance["node"], instance["ordinal"], instance["meshIndex"], item["triangles"]))
        h.update(bytes.fromhex(item["sha256"]))
    require(sum(choices.values()) == sum(len(i["groups"]) for i in instances) and maximum <= PIXELS,
            "Cut omitted a required group or exceeded its bound")
    result = dict(**totals, groups=dict(choices), fineUses={str(k):v for k,v in uses.items()},
                  byMesh={k:dict(v) for k,v in per_mesh.items()},
                  maxParentPixels=maximum, orderedCutSha256=h.hexdigest())
    if watched is not None:
        require(targets, "Target has no group observations")
        result["target"] = dict(page=watched, levels=dict(Counter(r["level"] for r in targets)),
                                removed=sum(r["removed"] for r in targets), selections=targets)
    return result


def recovery(results):
    """An identical geometry digest alone cannot establish residency or recovery."""
    checks, details = {}, {}
    for i, row in enumerate(results):
        state = row["activity"]
        wanted, available = set(row["wanted"]), set(row["available"])
        hits, reads = set(state["hitPages"]), set(state["readPages"])
        uses = row["fineUses"]
        unrequested = set(state["residentLRU"])-wanted
        require(row["unrequestedResident"] == sorted(unrequested) and
                available == wanted.intersection(state["residentLRU"]) and
                row["unrequestedResidentBytes"]+row["consumerCopyBytes"] == row["residentBytes"],
                "Residency is not the delivered work list")
        require(len(reads) == len(state["readPages"]) == state["reads"] and
                len(hits) == len(state["hitPages"]) == state["hits"] and not hits & reads and
                set(uses) == set(map(str,available)) and all(n > 0 for n in uses.values()) and
                sum(uses.values()) == row["groups"].get("fine",0) and
                available <= set(state["residentLRU"]) and
                row["residentEpochs"] == {str(p):row["epoch"] for p in state["residentLRU"]},
                "Inconsistent page receipts")
        opened = i == 0 or row["event"] in ("open-good", "open-damaged", "reopen")
        require(row["epoch"] == (1 if not i else results[i-1]["epoch"]+int(opened)) and
                state["priorLRU"] == ([] if opened else results[i-1]["activity"]["residentLRU"]),
                "Incorrect open or stale cache state")
        require(hits == wanted.intersection(state["priorLRU"]) and not reads.intersection(state["priorLRU"]),
                "Read instead of a hit or hit without prior residency")
        if row["event"] not in ("drop","corrupt","quarantined"):
            require(available == wanted == reads | hits and not state["failures"] and not state["quarantined"],
                    "Missing normal page or unexplained fallback")
            continue
        event = row["event"]
        page = row["wanted"][0]
        status = "Unavailable" if event == "drop" else "Corrupt"
        checks[event] = (state["failures"] == {str(page):status} and page not in state["priorLRU"] and
                         state["quarantined"] == ([] if event == "drop" else [page]) and
                         state["quarantineHits"] == ([page] if event == "quarantined" else []) and
                         reads == ({page} if event == "corrupt" else set()) and hits == wanted-{page} and
                         available == hits and not state["evicted"] and bool(state["priorLRU"]) and
                         set(state["residentLRU"]) == set(state["priorLRU"]))
        if event == "quarantined":
            continue
        # The first attempt after Corrupt must still fail without IO. Only the
        # next Open can restore it. Unavailable is retried in the same epoch.
        index = i + (2 if event == "corrupt" else 1)
        fresh, warm = results[index:index+2]
        expected_epoch = row["epoch"] + int(event == "corrupt")
        expected_reads = wanted if event == "corrupt" else {page}
        proof = dict(repeatedRejection=event == "drop" or
                     (results[i+1]["event"] == "quarantined" and results[i+1]["wanted"] == row["wanted"]),
                     samePages=fresh["wanted"] == row["wanted"] == warm["wanted"],
                     reloaded=fresh["epoch"] == expected_epoch and set(fresh["available"]) == wanted and
                              set(fresh["activity"]["readPages"]) == expected_reads and
                              set(fresh["activity"]["hitPages"]) == wanted-expected_reads,
                     warm=warm["epoch"] == expected_epoch and set(warm["available"]) == wanted and
                          set(warm["activity"]["hitPages"]) == wanted and not warm["activity"]["reads"])
        details[event] = dict(index=i, page=page, firstRecovery=index, newEpoch=expected_epoch, checks=proof)
        checks[event+"Recovery"] = all(proof.values())
    require(set(details) == {"drop","corrupt"} and "quarantined" in checks, "Missing fault sequence")
    checks["warm"] = set(results[1]["activity"]["hitPages"]) == set(results[0]["wanted"])
    checks["revisit"] = (results[0]["orderedCutSha256"] == results[-1]["orderedCutSha256"] and
                         results[0]["available"] == results[-1]["available"] and
                         results[0]["epoch"] < results[-1]["epoch"] == results[-2]["epoch"] and
                         set(results[-1]["activity"]["hitPages"]) == set(results[0]["wanted"]) and
                         not results[-1]["activity"]["reads"])
    return checks, details


def simulate(instances, raw_pages, visits, projected, slots, verify_open, directed=None):
    epoch, results = 0, []
    previous = visits[0][0]
    for name, event in visits:
        now, prior = projected[name], projected[previous]
        work = [(g, x, y) for obj, a, b in zip(instances, now, prior, strict=True)
                for g,x,y in zip(obj["groups"], a, b, strict=True)]
        ranked = select(work, slots+1)
        if directed is not None:
            # Isolated counterfactual only. The ordinary priority ordering is reported separately.
            ranked = ([directed]+[p for p in ranked if p != directed])[:slots+1]
        target = ranked[0]
        prime = event in ("open-good", "open-damaged")
        wanted = ranked[1:] if prime else ranked[:slots]
        if not epoch or prime or event == "reopen":
            verify_open()
            epoch += 1
            cache = Cache(raw_pages, slots, epoch, target if event == "open-damaged" else None)
        resident, activity = cache.acquire(wanted, target if event == "drop" else None)
        output = frame(instances, resident, now, prior, directed)
        require(output["fineUses"] == dict(Counter(str(g.page) for g,_,_ in work if g.page in resident)),
                "Only part of a shared page was used")
        unused = sorted(cache.resident.keys()-set(wanted))
        results.append(dict(view=name, previous=previous, event=event, epoch=cache.epoch, wanted=wanted,
                            available=sorted(resident), residentBytes=sum(len(v) for v in cache.resident.values()),
                            unrequestedResident=unused, unrequestedResidentBytes=sum(len(cache.resident[p]) for p in unused),
                            unrequestedResidentGroupInstances=sum(g.page in unused for g,_,_ in work),
                            consumerCopyBytes=sum(a.nbytes for a in resident.values()),
                            residentEpochs={str(p):cache.epoch for p in cache.resident}, activity=activity, **output))
        previous = name
    checks, details = recovery(results)
    if directed is None:
        checks["fallback"] = any(r["groups"].get("source") for r in results)
    else:
        for event, detail in details.items():
            i, j = detail["index"], detail["firstRecovery"]
            checks[event+"Target"] = (detail["page"] == directed and
                all("fine" not in r["target"]["levels"] for r in results[i:j]) and
                all(set(r["target"]["levels"]) == {"fine"} for r in results[j:j+2]))
    return dict(slots=slots, poolBytes=slots*PAGE_BYTES, checks=checks, passed=all(checks.values()), frames=results,
                recovery=details, totalReadBytes=sum(r["activity"]["readBytes"] for r in results),
                peakResidentPayloadBytes=max(r["residentBytes"] for r in results),
                peakUnrequestedResidentBytes=max(r["unrequestedResidentBytes"] for r in results),
                peakConsumerCopyBytes=max(r["consumerCopyBytes"] for r in results),
                parentReducedAnyFrame=any(r["removed"] > 0 for r in results),
                peakEmittedBytes=max(r["triangles"] for r in results)*16)


def directed_faults(instances, raw_pages, visits, projected, remote, verify_open):
    # Choose by the independent distance control, never by the authored result.
    candidates = sorted({g.page for obj, bounds_by_group in zip(instances, remote, strict=True)
                         if obj["meshIndex"] == 211
                         for g, limit in zip(obj["groups"], bounds_by_group, strict=True)
                         if g.parent is not None and len(g.pairs) and limit <= PIXELS})
    require(candidates, "No parent-bearing far control for 211")
    target = candidates[0]
    result = dict(mesh=211, page=target, eligibleRemotePages=candidates,
                  scope="Separate full cuts. Force the lowest 211 page with a reducing eightfold-distance "
                        "witness to first priority, then keep the usual order. Bounds apply per group-instance. "
                        "Null projection limits are rejected. Performance and ordinary ranks are not inferred.")
    for key, path, bounds_by_view in (("authored",visits,projected),
                                    ("syntheticEightfoldDistance",[("remote",e) for _,e in visits],{"remote":remote})):
        cases = [simulate(instances,raw_pages,path,bounds_by_view,n,verify_open,directed=target) for n in SLOTS]
        failures = [r["target"] for s in cases for r in s["frames"] if r["event"] in ("drop","corrupt","quarantined")]
        result[key] = dict(scenarios=cases, reducedDuringFault=any(f["removed"] > 0 for f in failures),
                           allFaultsReduced=all(f["removed"] > 0 for f in failures),
                           passed=all(s["passed"] for s in cases))
    result["passed"] = (result["authored"]["passed"] and result["syntheticEightfoldDistance"]["passed"] and
                        result["syntheticEightfoldDistance"]["allFaultsReduced"])
    return result



def directory(model, item):
    index = model["meshIndex"]
    base = f'build/RVXBatch01/vg62-parent-data/{item["scene"]}/mesh-{index}'
    expect(model, scene=item["scene"], assetId=item["assetId"], parentDirectoryPath=base+"/directory.json",
           **{k:item[k] for k in ("meshSha256", "modelSha256", "leavesSha256", "pagesSha256",
                                   "directorySha256", "instancesSha256")})
    raw = checked_bytes(pages.ROOT/model["parentDirectoryPath"], model["parentDirectorySha256"])
    metadata = {k:v for k,v in model.items() if k not in ("parentDirectoryPath","parentDirectorySha256")}
    record = dict(schema="RVX.ParentIndexDirectory.v1", version=1, payloadVersion=1, recordBytes=16,
                  byteOrder="little", **metadata)
    require(json.dumps(parse(raw), sort_keys=True) == json.dumps(record, sort_keys=True),
            "Parent directory contradicts study")
    if model["state"] == "parent":
        expect(model, parentPath=base+"/parent.bin")
        data = checked_bytes(pages.ROOT/model["parentPath"], model["parentSha256"])
    else:
        expect(model, state="sourceOnly", parentPath=None, parentSha256=None)
        data = b""
    return data, len(raw)


def validate_open(v2, item):
    header = pages.HEADER.unpack_from(v2)
    size = item["directoryBytes"]
    require(header[9] == size and header[10] == len(v2) and header[11].hex() == item["meshSha256"] and
            header[12].hex() == item["directorySha256"] == digest(v2[:88]+bytes(32)+v2[120:size]),
            "Wrong mesh or V2 directory when reopening cache")


def replay_scene(name, item, models, meshes, rows, v2):
    require(tuple(m["meshIndex"] for m in models) == TARGETS[name], "Wrong replay population")
    instances, raw_pages, details = [], {}, []
    budget = Counter()
    for model in models:
        index = model["meshIndex"]
        mesh = meshes[index]
        payload, directory_size = directory(model, item)
        groups, selected = geometry(model, mesh, v2, payload)
        if name == "rainfall-gorge" and index == 211:
            expect(model, state="parent", sourceTriangles=153472, parentTriangles=149444, instanceCount=9)
        if index in (212,471):
            expect(model, state="sourceOnly")
        require(not raw_pages.keys() & selected.keys(), "Repeated V2 page owner")
        raw_pages.update(selected)
        bindings = [r for r in rows if r["mesh"] == index]
        require(bindings, "Missing authored instance")
        expect(model, instanceCount=len(bindings), materialSha256=item["materials"][mesh.material]["sha256"])
        for row in bindings:
            require(model["state"] == "sourceOnly" or
                    (row["material"] == mesh.material and row["reason"] == "eligible"), "Incompatible parent")
            world = rock_raster.gorge.transform(mesh.positions, np.asarray(row["world"], dtype="<f4").astype(float))
            instances.append(dict(meshIndex=index, mesh=mesh, groups=groups, node=row["node"], ordinal=row["ordinal"],
                                  worldVertices=np.column_stack((world, np.ones(len(world))))))
        budget.update(parentPayloadBytes=len(payload), parentDirectoryBytes=directory_size,
                      retainedL0IndexBytes=mesh.triangles.size*mesh.indexStride,
                      vertexStreamBytes=sum(v.nbytes for v in mesh.attributes.values()),
                      retainedOrdinalMapBytes=4*len(mesh.triangles))
        details.append(dict(index=index, material=mesh.material, state=model["state"], instances=len(bindings),
                            groups=len(groups), uniquePages=len(selected), parentSha256=model["parentSha256"],
                            reason=model["reason"], contractionPairs=sum(len(g.pairs) for g in groups),
                            parentDirectorySha256=model["parentDirectorySha256"], sourceTriangles=len(mesh.triangles),
                            parentTriangles=model["parentTriangles"]))
    manifest = parse(checked_bytes(pages.ROOT/item["manifestPath"], item["manifestSha256"]))
    sample, = (s for s in manifest["samples"] if s["id"] == name)
    bookmarks = {b["id"]:b for b in sample["cameraBookmarks"]}
    visits, matrices = schedule(name, bookmarks)
    projected = {k:[bounds(instance,m) for instance in instances] for k,m in matrices.items()}
    scenarios = [simulate(instances, raw_pages, visits, projected, n, lambda:validate_open(v2, item)) for n in SLOTS]
    budget.update(v2DirectoryBytes=pages.HEADER.unpack_from(v2)[9], singlePageStagingBytes=PAGE_BYTES,
                  singlePageDecodeBytes=PAGE_BYTES,
                  selectedFinePayloadBytes=sum(len(data) for data,_ in raw_pages.values()))
    persistent = sum(budget[k] for k in ("parentPayloadBytes", "parentDirectoryBytes", "retainedL0IndexBytes",
                                        "vertexStreamBytes", "retainedOrdinalMapBytes", "v2DirectoryBytes"))
    # A fully cold parent selection is an extra geometry-only stress comparison.
    # Keep it distinct from the authored bookmark runs and their IO counts.
    distant = rock_raster.camera(bookmarks,"distant")
    matrix = projection._view_projection(distant,(2560,1440)).astype("<f4").astype(float)
    remote = [bounds(i,matrix) for i in instances]
    stress = frame(instances, {}, remote, remote)
    directed = (directed_faults(instances,raw_pages,visits,projected,remote,lambda:validate_open(v2,item))
                if name == "rainfall-gorge" else None)
    all_cases = list(scenarios)
    if directed:
        for band in ("authored", "syntheticEightfoldDistance"):
            all_cases.extend(directed[band]["scenarios"])
    for trial in all_cases:
        trial["modeledBytesWithPool"] = persistent+trial["poolBytes"]
        trial["modeledBytesWithStagingAndOutput"] = (trial["modeledBytesWithPool"]+
                budget["singlePageStagingBytes"]+budget["singlePageDecodeBytes"]+
                trial["peakConsumerCopyBytes"]+trial["peakEmittedBytes"])
    return dict(scene=name, instancesSha256=item["instancesSha256"], manifestSha256=item["manifestSha256"],
                pagesSha256=item["pagesSha256"], directorySha256=item["directorySha256"],
                models=details, budgets=dict(budget), sourceInstances=len(instances),
                sourceTriangles=sum(len(i["mesh"].triangles) for i in instances),
                distinctSelectedPages=len(raw_pages), persistentModeledBytes=persistent,
                authoredReductionObserved=any(s["parentReducedAnyFrame"] for s in scenarios),
                viewProjection={k:m.tolist() for k,m in matrices.items()}, scenarios=scenarios,
                syntheticEightfoldDistance=dict(bookmark=distant, **stress), directed211=directed,
                passed=all(s["passed"] for s in scenarios) and
                       (name != "rainfall-gorge" or (stress["removed"] > 0 and directed["passed"])))


def collect(result, path):
    import parent_geometry as parent
    check_dependencies()
    result["projectionDependencies"] = PROJECTION_PINS
    ledger = parse(checked_bytes(pages.ROOT/"feature_list.json"))
    require(path.absolute() == pages.HOME/"vg62-parent.json", "Wrong parent study")
    doc, pin = registered(path.absolute(), ledger, "vg62-parent")
    source, source_pin, files = parent.load_input(pages.HOME/"vg61b-pages.json", ledger)
    expect(doc, schema="RVX.ParentIndexStudy.v1", passed=True, evidenceComplete=True, errors=[], offlineOnly=True,
           inputPath="build/RVXBatch01/vg61b-pages.json", inputSha256=source_pin, root="build/RVXBatch01/vg62-parent-data",
           archive=source["archive"], archiveSha256=source["archiveSha256"], cookerSha256=source["cookerSha256"],
           collapsePath=pages.relative(rock_cut.COLLAPSES), collapseSha256=rock_cut.COLLAPSES_SHA256,
           simplifierSha256=pages.file_digest(Path(rock_cut.lod.__file__)),
           rockCutSha256=pages.file_digest(Path(rock_cut.__file__)))
    checked_bytes(rock_cut.COLLAPSES, rock_cut.COLLAPSES_SHA256)
    require(len(doc["models"]) == 6 and len(doc["sourceInventory"]) == 12, "Incomplete parent study")
    for original, row in zip(source["models"], doc["sourceInventory"], strict=True):
        expect(row, **{k:original[k] for k in ("scene", "assetId", "meshSha256", "directorySha256",
                                               "uniqueMeshes", "uniqueTriangles", "instances")})
    result.update(parentSha256=pin, inputSha256=source_pin, archiveSha256=source["archiveSha256"])
    for i, (name, package, asset, _) in enumerate(pages.sources(files)):
        if name not in TARGETS:
            continue
        item = source["models"][i]
        models = [m for m in doc["models"] if m["scene"] == name]
        result["scenes"][name] = replay_scene(name, item, models, *parent.read_asset(item, asset, package))
    checked_bytes(path.absolute(), pin)
    checked_bytes(pages.HOME/"vg61b-pages.json", source_pin)
    check_dependencies()
    require(result["scenes"].keys() == TARGETS.keys(), "Missing scene")
    result["authoredReductionBySlots"] = {
        name:{str(s["slots"]):s["parentReducedAnyFrame"] for s in data["scenarios"]}
        for name,data in result["scenes"].items()}
    result.update(evidenceComplete=True, passed=all(s["passed"] for s in result["scenes"].values()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.CutBudget.v1", scenes={}, passed=False, evidenceComplete=False, errors=[],
                  offlineOnly=True, visualApproval=False, performanceQualification=False, pixelLimit=PIXELS,
                  scope="Selected static V3 instances only, 2560x1440 authored bookmark transitions. Identical "
                        "instance transforms at both times. Simulated page reads and epoch changes. Each group "
                        "of each instance requiring exact geometry contributes one demand vote for its page. "
                        "Ties use ascending page number. Each distinct page consumes one slot. Only successful "
                        "requests in available are consumed. Other good residentLRU pages remain charged, "
                        "and do not supply fine geometry until requested. Fault priming "
                        "opens a new model cache and requests the next-ranked pages instead of the target. "
                        "Corrupt pages remain quarantined until the next verified open. No culling, "
                        "GPU streaming, ray intersections, timing or visibility guarantees. Both homogeneous "
                        "bounds constrain geometric displacement only, without side-plane clipping or coverage "
                        "guarantees. Source fallback uses retained L0 and a "
                        "resident uint32 ordinal map. Budgets separate full V2 directory, selected unique inputs, "
                        "fine slots, staging and decode pages, consumer copies and expanded 16-byte output records. "
                        "Passed concerns replay correctness. Authored reduction excludes directed and remote trials. "
                        "Exclude Python workspace, allocator overhead, AS and retired generations.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result, args.input)
        except pages.ERRORS as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for name, scene in result["scenes"].items():
        print(name, [(p["slots"],p["passed"]) for p in scene["scenarios"]])
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()

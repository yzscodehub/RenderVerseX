"""Audit a three-zone return, replacement and damaged-page recovery in the grid lab.

This standalone, serial experiment targets existing RVXGRID2 heightfields. It
does not exercise the product mesh path, Scene GI, swap-chain Present or FPS.
"""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

import numpy as np

# Also support review in a private staging tree under this checkout.
for parent in Path(__file__).resolve().parents:
    sibling = parent / "Tests/RenderQuality/VirtualGeometry"
    if (sibling / "zones.py").is_file():
        sys.path.insert(1, str(sibling))
        break

import grid_native
import stream
import zones
from cooked import require
from pack import HEADER
from resident import projection
from stage import HOME, ROOT, digest

LAB = ROOT / "build/RVXBatch01"
ARCHIVE = HOME / "linked-terrain"
MANIFEST = "c1d8016d37506274b6f386be1813b2c7511dbc3555e011a743c83878181cefba"
HISTORICAL = {
    "dx12": "b933b34a77f5b6976e95a89620016777ff428008b1b2749d95e1ef46918d9050",
    "vulkan": "ac7359db6ee121e71ee86af8d9bfde710316f13faa482c350ac216c59c5e469d",
}
ARMS = ("discard", "retain", "damaged")
FAULT = (1775, 1)
WATCH = {3146: 0, 1775: 1}
# The camera, not the upload schedule, determines this readback window.
RETURN = tuple(range(232, 243))
READS = {"discard": (1, 61), "retain": (1, 61, *RETURN), "damaged": (1, 61, *RETURN)}
RECOVERY_END = {3146: 266, 1775: RETURN[-1]}
SHAPE = (1440, 2560)
FRAMES = 420
GROUPS = 3 * zones.GROUPS
COUNTERS = ("tick completion triangles uploads detailBytes rootBytes resident peak queued inFlight "
            "published evicted rejected stale readBytes uploadedBytes").split()


def sha(data):
    return hashlib.sha256(data).hexdigest()


def pinned(path, expected):
    require(path.resolve(strict=True) == path and path.is_file() and digest(path) == expected,
            f"Unbound or redirected file: {path}")
    return path


def encoded_route(route, group_count, metadata, reads):
    """Reconstruct the serial RVXFLOW1 request without calling stream.encode."""
    poses = route["poses"]
    ticks = [pose["tick"] for pose in poses]
    require(len(ticks) == FRAMES and ticks == list(range(1, FRAMES+1)) and
            len(set(reads)) == len(reads) and set(reads).issubset(ticks), "Invalid route or D32 readback schedule")
    data = bytearray(b"RVXFLOW1" + bytes.fromhex(metadata["source"])
                     + bytes.fromhex(metadata["files"]["hierarchy.bin"]))
    data.extend(struct.pack("<4I", group_count, len(poses), zones.SLOTS, zones.LIMIT))
    for pose in poses:
        tick = pose["tick"]
        data.extend(struct.pack("<4I", tick, pose["cut"], tick in reads, 0))
        data.extend(projection(pose, route).astype("<f4").tobytes())
    return bytes(data)


def terrain():
    # Pin the original three-sector cook, including its templates and all
    # quantized heights. hierarchy.directory is for the earlier V1 layout.
    metadata = json.loads(pinned(ARCHIVE/"manifest.json", MANIFEST).read_bytes())
    require(metadata["schema"] == "RVX.GridZones.v1" and metadata["groups"] == GROUPS and
            metadata["sourceTriangles"] == 31457280 and metadata["slots"] == zones.SLOTS == 1088 and
            metadata["geometryPoolBytes"] == zones.POOL == 66110208 and
            metadata["uploadsPerTick"] == zones.LIMIT == 32, "Changed zone contract")
    for name in ("hierarchy.bin", "pages.bin", "route.json"):
        pinned(ARCHIVE/name, metadata["files"][name])
    route = json.loads((ARCHIVE/"route.json").read_bytes())
    require(route == zones.cameras() and len(route["poses"]) == FRAMES, "Changed camera path")
    raw = (ARCHIVE/"hierarchy.bin").read_bytes()
    require(HEADER.unpack_from(raw) == (b"RVXGRID2", 2, GROUPS, 4, zones.DTYPE.itemsize, 64, 1,
                                       bytes.fromhex(metadata["source"])) and
            hashlib.sha256(raw[:-32]).digest() == raw[-32:], "Invalid hierarchy directory")
    table = np.frombuffer(raw, zones.DTYPE, 4*GROUPS, HEADER.size).reshape(GROUPS, 4)
    require(np.all(table["level"] == np.arange(4)) and np.all(table["indices"][:, 3] == 432) and
            np.all(table["bytes"][:, 3] == zones.ROOT_BYTES), "Wrong permanent root layout")
    return table, route, metadata


def ledger_rows(path, fields):
    with path.open("r", encoding="ascii", newline="") as data:
        reader = csv.DictReader(data)
        require(reader.fieldnames == fields, "Unknown ledger layout")
        for row in reader:
            require(set(row) == set(fields) and all(v and v.isdecimal() for v in row.values()),
                    "Malformed or negative ledger value")
            yield {k: int(v) for k, v in row.items()}


def physical_rows(events, counts):
    """Decode slots from both streams independently of the selected feedback."""
    previous = 0
    by_tick = {}
    for row in events:
        tick = row["tick"]
        require(previous <= tick and 1 <= tick <= len(counts), "Unordered or stray publication")
        previous = tick
        slot, v = divmod(row["vertexBase"] - GROUPS*137, 1089)
        other, i = divmod(row["firstIndex"] - GROUPS*432, 6144)
        require(not v and not i and slot == other and 0 <= slot < zones.SLOTS and
                row["completion"] == counts[tick-1]["completion"], "Bad physical publication")
        event = {k: row[k] for k in ("tick", "completion", "epoch", "group", "level")}
        event["slot"] = slot
        by_tick.setdefault(tick, []).append(event)
    return by_tick


def chain(group, wanted, target, pairs, publications, window=RETURN):
    """An intact publication must survive the first revisit, then lose its slot.

    Match a second publication to the first observed recovery, regardless
    of its frame number or slot. The damaged arm can only recover the parent.
    """
    require(0 <= wanted <= target < 3 and tuple(pairs[0]) == (wanted, 3) and
            tuple(pairs[60]) == (wanted, target), "Missing cold root or warm detail")
    key = (group, target)
    events = [event for tick in sorted(publications) for event in publications[tick]]
    first = next((e for e in events if (e["group"], e["level"]) == key), None)
    require(first is not None and 1 < first["tick"] <= 20, "No cold publication in the first sector")
    # Follow ownership even while the group is outside the camera. A numeric
    # slot may be reused later, but a previous completion cannot be reused.
    lost = next((e for e in events if e["slot"] == first["slot"] and e["tick"] > first["tick"]), None)
    require(lost is not None and lost["tick"] > 61 and lost["completion"] > first["completion"] and
            (lost["group"], lost["level"]) != key, "No overwrite after a retained warm hit")
    arrivals = [e for e in events if (e["group"], e["level"]) == key and e["tick"] > first["tick"]]
    start = next((t for t in range(121, window[-1]+1) if pairs[t-1][0] != 4), None)
    require(start in window and lost["tick"] < start and tuple(pairs[start-1]) == (wanted, 3),
            "Missing root on renewed demand after eviction")
    # 3146 can remain visible after the final D32 sample. Follow the page
    # ledger only through its continuous demand, without adding a GPU read.
    deadline = RECOVERY_END[group]
    require(window[-1] <= deadline <= len(pairs), "Recovery deadline outside feedback")
    dropped = next((t for t in range(start+1, deadline+1) if pairs[t-1][0] != wanted), deadline+1)
    end = dropped-1
    require(not np.any(pairs[dropped-1:deadline, 0] == wanted),
            "Interrupted return demand inside the observation window")
    restored = next((t for t in range(start+1, end+1) if tuple(pairs[t-1]) == (wanted, target)), None)
    fresh = arrivals[0] if arrivals else None
    if restored is None:
        require(fresh is None or fresh["tick"] > end, "Publication contradicts unresolved native feedback")
        retained_root = range(start, end+1)
        status = "unrecovered-under-demand"
    else:
        require(fresh is not None and fresh["tick"] == restored and fresh["completion"] > lost["completion"] and
                fresh["epoch"] > first["epoch"], "Missing new completion at the observed recovery")
        retained_root = range(start, restored)
        status = "recovered-in-depth-window" if restored in window else "recovered-after-depth-window"
    require(all(tuple(pairs[t-1]) == (wanted, 3) for t in retained_root),
            "Interrupted demand or premature detail")
    return dict(group=group, wanted=wanted, recoveredLevel=target, original=first, hitTick=61,
                overwrittenBy=lost, returnTick=start, rootTicks=list(retained_root), recoveryStatus=status,
                demandLastTick=end, recoveryDeadlineTick=deadline, depthWindowLastTick=window[-1],
                recovered=fresh if restored is not None else None,
                delayTicks=None if restored is None else restored-start,
                samePhysicalSlot=None if restored is None else first["slot"] == fresh["slot"])


def readback(path, pin):
    pinned(path, pin)
    require(path.stat().st_size == 4*SHAPE[0]*SHAPE[1], "Wrong D32 length")
    z = np.fromfile(path, "<f4").reshape(SHAPE)
    require(np.isfinite(z).all() and np.all((0 <= z) & (z <= 1)) and np.any(z < 1),
            "Missing coverage or invalid device depth")
    return z


def depth_delta(observed, alternate):
    require(observed.shape == alternate.shape and observed.ndim == 2 and
            observed.dtype == alternate.dtype == np.dtype("<f4") and
            all(np.all((0 <= z) & (z <= 1)) for z in (observed, alternate)), "Invalid D32 pair")
    changed = observed.view("<u4") != alternate.view("<u4")
    return dict(changedPixels=int(changed.sum()), lost=int(((observed < 1) & (alternate == 1)).sum()),
                gained=int(((alternate < 1) & (observed == 1)).sum()),
                maxDeviceDepthDelta=float(np.max(np.abs(observed-alternate))))


def evidence_kind(changed, omitted):
    if changed:
        return "level-change-observed"
    require(omitted is not None, "An unchanged level pair requires the omission control")
    return "equal-depth-with-contribution" if omitted else "no-distinguishable-depth-contribution"


def check_cut(folder, levels, matrix, proof):
    """Bind the exact immediate replay input, including all unchanged choices."""
    metadata = json.loads(pinned(ARCHIVE/"manifest.json", MANIFEST).read_bytes())
    expected = (b"RVXCUT01" + bytes.fromhex(metadata["source"])
                + bytes.fromhex(metadata["files"]["hierarchy.bin"]) + matrix.astype("<f4").tobytes()
                + struct.pack("<I", GROUPS) + levels.astype(np.uint8).tobytes())
    require(len(levels) == GROUPS and sha(expected) == proof["selection"], "Different replay matrix or group selection")
    pinned(folder/"cut.bin", proof["selection"])
    pinned(folder/"output/depth.bin", proof["depth"])
    log = pinned(folder/"gpu.log", proof["log"]).read_text("utf8", errors="replace")
    require(log.count("[  PASSED  ] 1 test.") == 1 and not re.search(r"\[(?:error|critical)\]", log, re.I),
            "Missing clean immediate replay")
    device, = re.findall(r"Selected GPU: ([^\r\n]+)", log)
    result, = re.findall(r"^RVX_VG_RESULT (.+)$", log, re.MULTILINE)
    work, = re.findall(r"^RVX_GRID_READ (.+)$", log, re.MULTILINE)
    count, visible, retained, coverage, commands, depth, color = result.split()
    read, decoded, vertices, triangles = map(int, work.split())
    require(device == proof["device"] and
            (int(count), int(visible), int(retained), int(coverage), commands, depth, color) ==
            tuple(proof[k] for k in ("leaves", "visibleLeaves", "retainedTriangles", "coverage",
                                     "commands", "depth", "color")) and
            (read, decoded, vertices, triangles) ==
            tuple(proof[k] for k in ("read", "decodedPayloadBytes", "vertices", "triangles")),
            "Immediate replay log differs from its proof")


def audit_arm(path, arm, api, table, route, metadata, old=None):
    """Check the immutable record chain, then independently follow both victims."""
    result = path/"result.json"
    if old is not None:
        pinned(result, old["sha256"])
    r = json.loads(result.read_bytes())
    policy = "discard" if arm == "discard" else "retain"
    bad = FAULT if arm == "damaged" else None
    fault = list(bad) if bad else None
    require(r["schema"] == "RVX.GridStream.v1" and r["backend"] == api and r["policy"] == policy and
            r["geometryPoolBytes"] == zones.POOL and r["detailCapacity"] == zones.SLOTS and
            r["damaged"] == fault and r["adapter"], "Wrong backend, pool, arm or failed page")
    out = path/"out"
    pinned(path/"host.log", r["log"])
    launch = json.loads(pinned(path/"launch.json", r["launch"]).read_bytes())
    subject = path/"damaged" if bad else ARCHIVE
    require(launch["fault"] == fault and launch["args"] == [
        str(stream.EXE), api, str(subject), str(path/"route.bin"), str(out), policy], "Unbound launch")
    reads = READS[arm] if old is None else ((20, 61, 331) if bad else zones.READBACK)
    route_bytes = encoded_route(route, len(table), metadata, reads)
    route_pin = sha(route_bytes)
    require(launch["pins"][str(path/"route.bin")] == route_pin, "Changed route or D32 mask")
    pinned(path/"route.bin", route_pin)
    require({p.name for p in out.glob("*.d32")} == {f"{tick}.d32" for tick in reads},
            "Native D32 outputs do not match the encoded mask")
    if bad:
        pristine = bytearray((ARCHIVE/"pages.bin").read_bytes())
        pristine[int(table[bad]["offset"])] ^= 1
        pinned(subject/"pages.bin", sha(pristine))
        pinned(subject/"hierarchy.bin", digest(ARCHIVE/"hierarchy.bin"))
    fb = pinned(out/"feedback.bin", r["feedback"])
    require(fb.stat().st_size == FRAMES*GROUPS*2, "Wrong GPU feedback length")
    feedback = np.fromfile(fb, dtype=np.uint8).reshape(FRAMES, GROUPS, 2)
    rows = list(ledger_rows(pinned(out/"frames.csv", r["counters"]), COUNTERS))
    events = pinned(out/"publications.csv", r["residency"]["publications"])
    require(len(rows) == FRAMES and rows[-1] == r["totals"], "Incomplete frame counters")
    by_tick = physical_rows(ledger_rows(events, zones.COLUMNS), rows)
    residency = zones.audit_slots(out, policy, route, table, feedback, rows, bad)
    require(json.loads(json.dumps(residency)) == r["residency"], "Unbound slot audit")
    demand = sha(feedback[:, :, 0].tobytes())
    require(np.array_equal(feedback[0, :, 0], feedback[60, :, 0]), "Revisit camera demand changed")
    if old is not None:
        require(old["device"] == r["adapter"] and old["demand"] == demand and
                old["totals"] == rows[-1] and old["damaged"] == fault and
                old["publications"] == digest(events), "Historical stream mismatch")
    rejected = [row["rejected"] for row in rows]
    require(rejected == sorted(rejected) and rejected[-1] == int(bool(bad)), "Wrong quarantine count")
    if bad:
        require(rejected[60] == 1 and not np.any(feedback[:, bad[0], 1] == bad[1]),
                "Corrupt level was selected or not rejected before revisit")
    watches = {}
    for group, wanted in WATCH.items():
        pairs = feedback[:, group]
        if policy == "discard":
            require(tuple(pairs[60]) == (wanted, 3), "Discard did not return to a permanent root")
        else:
            target = wanted + int((group, wanted) == bad)
            watches[str(group)] = chain(group, wanted, target, pairs, by_tick)
        values = {str(t): [int(v) for v in pairs[t-1]] for t in (1, 61, *RETURN)}
        watches.setdefault(str(group), {})["wantedSelected"] = values
    depth = {}
    require(set(r["depths"]) == {str(t) for t in reads}, "Incomplete depth window")
    ticks = READS[arm] if old is None else (61,)
    for tick in ticks:
        item = r["depths"][str(tick)]
        z = readback(out/f"{tick}.d32", item["depth"])
        require(item["device"] == r["adapter"] and item["coverage"] == int((z < 1).sum()) and
                item["triangles"] == rows[tick-1]["triangles"], "Wrong replay device, coverage or submission")
        if old is not None:
            require(item["depth"] == old["depth"][str(tick)], "Wrong historical D32")
        else:
            replay = path/f"replay-{tick}"
            levels = feedback[tick-1, :, 1].astype(np.int32)
            levels[levels == 4] = -1
            check_cut(replay, levels, projection(route["poses"][tick-1], route), item)
        depth[str(tick)] = dict(depth=item["depth"], coverage=item["coverage"], triangles=item["triangles"],
                                selection=item["selection"], completion=rows[tick-1]["completion"])
    summary = dict(resultSha256=digest(result), device=r["adapter"], demand=demand, final=rows[-1],
                   routeSha256=route_pin, requestedDepthTicks=list(reads),
                   publications=digest(events), overwrites=residency["overwrites"], fault=fault,
                   clearedAtCuts=residency["clearedAtCuts"], watched=watches, depth=depth)
    return summary, feedback


def levels_at(pair, group, level):
    """Use the native selection vector, not a new CPU traversal or an L0 rebuild."""
    require(pair.ndim == 2 and pair.shape[1] == 2 and pair.dtype == np.uint8 and
            np.all(pair <= 4) and 0 <= group < len(pair) and pair[group, 1] != 4 and
            level in (-1, 0, 1, 2, 3) and level != pair[group, 1], "Invalid single-group control")
    selected = pair[:, 1].astype(np.int32)
    selected[selected == 4] = -1
    selected[group] = level
    return selected


def control_name(group,tick,other,level):
    # The damaged arm has two different alternatives for the same group
    # and tick. Each needs its own omission draw when depths are equal.
    require(other in (0,1,2,3) and level in (other,-1), "Invalid one-group level or omission")
    return f"control-{group}-{tick}-against-{other}-{'omit' if level==-1 else 'replace'}"


def control(directory, table, route, backend, group, tick, other, feedback, info, recorded=None):
    """Change one group, keeping the other 15,359 choices and projection fixed."""
    key = str(tick)
    pose, pair = route["poses"][tick-1], feedback[tick-1]
    observed = info["depth"][key]
    chosen = int(pair[group, 1])
    image = readback(directory/"out"/f"{tick}.d32", observed["depth"])

    def compare_level(level, part):
        folder = directory/control_name(group,tick,other,level)
        levels = levels_at(pair, group, level)
        matrix = projection(pose, route)
        if recorded is None:
            alternate, proof = grid_native.raster(ARCHIVE, folder, table, levels, matrix, backend)
        else:
            entry = recorded[part]
            require(entry is not None and entry["level"] == level, "Missing or changed one-group replay")
            proof = entry["proof"]
            alternate = readback(folder/"output/depth.bin", proof["depth"])
        check_cut(folder, levels, matrix, proof)
        difference = depth_delta(image, alternate)

        def count(lod):
            return 0 if lod < 0 else int(table["indices"][group, lod])//3

        require(proof["device"] == info["device"] and proof["coverage"] == int((alternate < 1).sum()) and
                proof["triangles"] == observed["triangles"] - count(chosen) + count(level),
                "Changed more than the selected group or device")
        require(sha(alternate.tobytes()) == proof["depth"] and
                (difference["changedPixels"] == 0) == (observed["depth"] == proof["depth"]),
                "D32 samples disagree with their hashes")
        return dict(level=level, proof=proof, delta=difference)

    replacement = compare_level(other, "alternate")
    changed = replacement["delta"]["changedPixels"]
    omission = None if changed else compare_level(-1, "omission")
    kind = evidence_kind(changed, None if omission is None else omission["delta"]["changedPixels"])
    return dict(group=group, tick=tick, selected=chosen, native=observed, alternate=replacement,
                omission=omission, observation=kind)


def subject_plan(reports):
    plan, missing = [], []
    for arm, group in (("retain", 3146), ("retain", 1775), ("damaged", 1775)):
        info = reports[arm]
        event = info["watched"][str(group)]
        level = event["recoveredLevel"]
        plan.extend([(arm, group, 61, 3), (arm, group, event["returnTick"], level)])
        require({"61", str(event["returnTick"])}.issubset(info["depth"]),
                "Missing warm or return depth readback")
        recovery = event["recovered"]
        tick = recovery["tick"] if recovery is not None else None
        if tick is None or str(tick) not in info["depth"]:
            require(event["recoveryStatus"] in ("recovered-after-depth-window", "unrecovered-under-demand"),
                    "Missing in-window recovery depth")
            reason = "late-recovery-without-depth" if tick is not None else "no-recovery-under-demand"
            missing.append(dict(arm=arm, group=group, tick=tick, reason=reason, other=3))
            if arm == "damaged":
                missing.append(dict(arm=arm, group=group, tick=tick, reason=reason, other=FAULT[1]))
            continue
        require(event["recoveryStatus"] == "recovered-in-depth-window", "Recovery depth outside expected window")
        plan.append((arm, group, tick, 3))
        if arm == "damaged":
            # Only the independent intact archive may supply the quarantined
            # finer alternative. The streamed subject must never select it.
            plan.append((arm, group, tick, FAULT[1]))
    require(len(plan)+len(missing) == 10 and len(set(plan)) == len(plan), "Incomplete one-group control plan")
    return plan, missing


def subjects(root, table, route, backend, reports, feeds, recorded=None):
    plan, missing = subject_plan(reports)
    probes = []
    if recorded is not None:
        require(len(recorded) == len(plan) and all(type(row) is dict for row in recorded),
                "Changed or missing one-group control")
    for i, (arm, group, tick, other) in enumerate(plan):
        prior = None if recorded is None else recorded[i]
        sample = control(root/arm, table, route, backend, group, tick, other, feeds[arm], reports[arm], prior)
        probes.append(dict(arm=arm, **sample))
        if prior is not None:
            require(probes[-1] == prior, "Single-group counterfactual changed during audit")
    return probes, missing


def products():
    files = {stream.EXE, grid_native.EXE, Path(__file__).resolve(), *stream.EXE.parent.glob("*.dll")}
    for name in ("stream.py", "zones.py", "grid_native.py", "resident.py", "hierarchy.py", "pack.py",
                 "StreamGpu.h", "StreamCache.h", "StreamShader.h", "StreamMain.cpp", "StreamTypes.h",
                 "Resident.cpp", "GridArchive.h"):
        files.add(Path(zones.__file__).resolve().parent/name)
    return {p.relative_to(ROOT).as_posix(): digest(p) for p in sorted(files)}


def collect(result, output):
    backend = result["backend"]
    table, route, metadata = terrain()
    frozen = products()
    result.update(terrain=metadata, manifestSha256=MANIFEST, inputs=frozen, historical={}, runs={})
    baseline = HOME/("strict-zones-"+backend)
    pin = HISTORICAL[backend]
    reference = json.loads(pinned(baseline/"result.json", pin).read_bytes())
    require(reference["schema"] == "RVX.ZoneReturn.v1" and reference["backend"] == backend and
            reference["manifest"] == MANIFEST and reference["poolBytes"] == zones.POOL and
            set(reference["runs"]) == set(ARMS), "Unexpected strict-zone receipt")
    result["historicalSha256"] = pin
    for arm in ARMS:
        result["historical"][arm], _ = audit_arm(baseline/arm, arm, backend, table, route,
                                                  metadata, reference["runs"][arm])
    work = output.with_suffix("")
    work.mkdir()
    feeds = {}
    for arm in ARMS:
        path = work/arm
        stream.run_verified(ARCHIVE, path, table, route, arm == "damaged",
                            "discard" if arm == "discard" else "retain", backend=backend, slots=zones.SLOTS,
                            limit=zones.LIMIT, readback=READS[arm], audit_slots=zones.audit_slots)
        info, feeds[arm] = audit_arm(path, arm, backend, table, route, metadata)
        result["runs"][arm] = info
        info["sameHistoricalDemand"] = info["demand"] == result["historical"][arm]["demand"]
    discard, retain, damaged = (result["runs"][arm] for arm in ARMS)
    require(len({item["device"] for item in result["runs"].values()}) == 1 and
            len({item["demand"] for item in result["runs"].values()}) == 1, "Unpaired devices or demand")
    require(all(discard["depth"]["1"]["depth"] == arm["depth"]["1"]["depth"] for arm in (retain, damaged))
            and discard["depth"]["1"]["depth"] == discard["depth"]["61"]["depth"],
            "Repeated root-only depth differs at the same camera")
    result["warmDepthDiffersFromDiscard"] = retain["depth"]["61"]["depth"] != discard["depth"]["61"]["depth"]
    result["controls"], result["missingControls"] = subjects(work, table, route, backend, result["runs"], feeds)
    require(products() == frozen, "Executable or source changed during replay")
    for name, pin in metadata["files"].items():
        pinned(ARCHIVE/name, pin)
    pinned(ARCHIVE/"manifest.json", MANIFEST)
    replayed, replayed_feeds = {}, {}
    for arm in ARMS:
        current, replayed_feeds[arm] = audit_arm(work/arm, arm, backend, table, route, metadata)
        expected = {k:v for k,v in result["runs"][arm].items() if k != "sameHistoricalDemand"}
        require(current == expected, "Run changed during review")
        replayed[arm] = current
    _, missing = subjects(work, table, route, backend, replayed, replayed_feeds, recorded=result["controls"])
    require(missing == result["missingControls"], "Recovery qualification changed during review")
    result.update(streamFrames=len(ARMS)*FRAMES, streamedDepthFrames=sum(map(len, READS.values())),
                  singleGroupPairs=len(result["controls"]),
                  omissionDraws=sum(c["omission"] is not None for c in result["controls"]),
                  completeRecoveryDepth=not missing, evidenceComplete=True, passed=not missing)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backend", required=True, choices=tuple(HISTORICAL))
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--retry",action="store_true")
    args = parser.parse_args()
    release = "vg66-zones-r2" if args.retry else "vg66-zones"
    output = LAB/f"{release}-{args.backend}.json"
    require(args.output.absolute() == output and LAB.resolve(strict=True) == LAB, "Unexpected output location")
    result = dict(schema="RVX.GridZoneRevisit.v1", backend=args.backend, evidenceComplete=False, passed=False,
                  errors=[], performanceQualification=False, productQualification=False, visualApproval=False,
                  scope="Serial 420-tick heightfield lab. Whole-cut D32 must match immediate replay. "
                        "One-group comparisons use the intact archive, including the unavailable level. "
                        "Equal depth and no observable pixel are valid findings. "
                        "Recovery beyond the last requested depth is retained as page evidence only. "
                        "All ten paired depths are required to pass. No production VG, RT, GI or FPS claim.")
    with output.open("x", encoding="utf8") as out:
        try:
            collect(result, output)
        except (OSError, ValueError, KeyError, TypeError, RuntimeError, IndexError, OverflowError,
                struct.error, subprocess.SubprocessError) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        save_text = json.dumps(result, indent=2, allow_nan=False)
        out.write(save_text + "\n")
    print(output, result["passed"], result["errors"])
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())

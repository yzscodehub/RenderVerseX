"""Exercise finite page pools, GPU demand, delayed arrival and root fallback."""
import argparse
import csv
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess

import numpy as np

from cooked import require
from grid_native import raster
from hierarchy import audit_pages, directory, select
from pack import HEADER
from resident import EXE as REFERENCE, projection
from stage import HOME, TREE, digest, save

EXE = TREE/"Tests/Release/RVXGeometryStreamingLab.exe"
READBACK = (1, 60, 180, 240, 315, 331, 420)
SLOTS = 2048
UPLOAD_LIMIT = 128
PAIRED_POLICIES = ("serial-pair", "flight-pair")


def encode(path, root, route, table, policy, slots=SLOTS, limit=UPLOAD_LIMIT, readback=READBACK):
    with (root/"hierarchy.bin").open("rb") as data:
        source = HEADER.unpack(data.read(HEADER.size))[-1]
    with path.open("xb") as data:
        data.write(b"RVXFLOW1"+source+bytes.fromhex(digest(root/"hierarchy.bin")))
        data.write(struct.pack("<4I", len(table), len(route["poses"]), slots, limit))
        for pose in route["poses"]:
            tick = pose["tick"]
            data.write(struct.pack("<4I", tick, pose["cut"], tick in readback, 0))
            data.write(projection(pose, route).tobytes())
            if tick == 300 and policy in ("announced", "mismatch"):
                # Only the authored destination is announced. A mismatch
                # simulates a changed destination after the preload request.
                bookmark = route["poses"][330 if policy == "announced" else 99]
                expected, _, _ = select(table, route, bookmark, 1.)
                data.write(projection(bookmark, route).tobytes())
                data.write(np.where(expected < 0, 4, expected).astype(np.uint8).tobytes())


def inject_fault(root, folder, table, route):
    # A private byte-for-byte copy, except for one byte in a demanded detail page.
    wanted, _, _ = select(table, route, route["poses"][0], 1.)
    group = int(np.flatnonzero((wanted >= 0) & (wanted < 3))[0])
    level = int(wanted[group])
    folder.mkdir()
    for name in ("hierarchy.bin", "pages.bin"):
        shutil.copyfile(root/name, folder/name)
    with (folder/"pages.bin").open("r+b") as data:
        offset = int(table[group, level]["offset"])
        data.seek(offset)
        byte = data.read(1)[0]
        data.seek(offset)
        data.write(bytes([byte ^ 1]))
    return group, level


def verify_frame(table, route, pose, prior, feedback, counters, capacity, policy, limit=UPLOAD_LIMIT):
    wanted, selected = feedback.astype(np.int32).T
    require(np.all((wanted <= selected) & (selected <= 4)) and np.all((wanted == 4) == (selected == 4)),
            "Missing group or finer-than-requested selection")
    target, errors, clipped = select(table, route, pose, 1., prior)
    active = np.flatnonzero(wanted != 4)
    require(np.all((target == -1) == (wanted == 4)), f"CPU/GPU frustum disagreement at {pose['tick']}")
    require(np.all(wanted[clipped & (target >= 0)] == 0) and
            np.all(errors[active, wanted[active]] <= 1.0001), "GPU demand exceeds projected budget")
    differences = np.flatnonzero((target >= 0) & (target != wanted))
    if len(differences):
        test_level = np.maximum(target[differences], wanted[differences])
        threshold = np.ones(len(differences))
        if prior is not None and not pose["cut"]:
            threshold[(prior[differences] >= 0) & (test_level > prior[differences])] = 0.8
        require(np.all(abs(errors[differences, test_level]-threshold) < 0.0002),
                "Selection disagreement away from the float32 threshold")
    if pose["cut"] and pose["tick"] == 331 and policy == "announced":
        require(np.count_nonzero(selected[active] != wanted[active]) < len(active)//4,
                "Announced destination received too few prefetched levels")
    elif pose["cut"] and policy not in ("retain", *PAIRED_POLICIES):
        require(np.all(selected[active] == 3), "Old details survived a camera cut")
    require(int(table["indices"][active, selected[active]].sum()) == 3*counters["triangles"] and
            0 < counters["triangles"] and counters["tick"] == pose["tick"], "Triangle or tick mismatch")
    require(counters["resident"] <= counters["peak"] <= capacity and counters["uploads"] <= limit and
            counters["detailBytes"] <= limit*25356, "Stream budget exceeded")
    return dict(tick=pose["tick"], visible=len(active), fallback=int((selected != wanted).sum()),
                wantedTriangles=int(table["indices"][active, wanted[active]].sum())//3,
                selectedTriangles=counters["triangles"], thresholdTies=len(differences),
                overOnePixel=int((errors[active, selected[active]] > 1.0001).sum()),
                maxSelectedPixels=float(errors[active, selected[active]].max()))


def run(tag, name, fault, policy, backend="vulkan"):
    require(HOME.resolve() == HOME and all(re.fullmatch(r"[a-z][a-z0-9-]{0,45}", n)
                                           for n in (tag, name)), "Expected fresh local tags")
    root = HOME/tag
    table = directory(root)
    audit_pages(root, table)
    route = json.loads((root/"route.json").read_bytes())
    run_verified(root, HOME/name, table, route, fault, policy, backend=backend)


def run_verified(root, folder, table, route, fault, policy, replay=None, order=None, backend="vulkan",
                 *, slots=SLOTS, limit=UPLOAD_LIMIT, readback=READBACK, audit_slots=None):
    require(backend in ("dx12", "vulkan"), "Unknown streaming backend")
    paired = policy in PAIRED_POLICIES
    require((paired or policy in ("retain", "discard")) == (audit_slots is not None),
            "Missing or foreign slot audit")
    if paired:
        require(order is None and len(route["poses"]) == 420 and
                all(not p["cut"] or p["tick"] % 2 == 1 for p in route["poses"]),
                "Paired submissions cannot cross a cut or share a timestamp query")
    name = folder.name
    folder.mkdir()
    subject = root
    corrupted = None
    if fault:
        subject = folder/"damaged"
        corrupted = inject_fault(root, subject, table, route)
    encode(folder/"route.bin", root, route, table, policy, slots, limit, readback)
    results = folder/"out"
    args = [str(EXE), backend, str(subject), str(folder/"route.bin"), str(results), policy]
    if order is not None:
        require(order in ("direct-first", "stream-first"), "Unknown measurement order")
        args.append(order)
    capacity = 1280 + 1536 + 2048 if policy in ("tiers", "hybrid", "announced", "mismatch") else slots
    pins = {str(p):digest(p) for p in (EXE, REFERENCE, root/"manifest.json", subject/"hierarchy.bin",
            subject/"pages.bin", root/"route.json", folder/"route.bin", *EXE.parent.glob("*.dll"),
            *Path(__file__).resolve().parent.glob("Stream*"), Path(__file__).resolve(),
            Path(__file__).with_name("GridArchive.h").resolve(), Path(__file__).with_name("grid_native.py").resolve())}
    if audit_slots is not None:
        source = Path(audit_slots.__code__.co_filename).resolve()
        pins[str(source)] = digest(source)
        zones = Path(__file__).with_name("zones.py").resolve()
        pins[str(zones)] = digest(zones)
    if replay is not None:
        pins.update({str(replay/n):digest(replay/n) for n in ("manifest.json", "hierarchy.bin", "pages.bin")})
    save(folder/"launch.json", dict(args=args, pins=pins, fault=corrupted))
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    with (folder/"host.log").open("xb") as log:
        subprocess.run(args, cwd=folder, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=900, check=True)
    log = (folder/"host.log").read_text("utf-8", errors="replace")
    device, = re.findall(r"Selected GPU: ([^\r\n]+)", log)
    require(not re.search(r"\[(?:error|critical)\]", log, re.I) and "[  PASSED  ] 1 test." in log,
            "Unclean validation queue")
    count, geometry = re.findall(r"RVX_STREAM_DONE (\d+) (\d+)", log)[0]
    require(int(count) == len(route["poses"]) == 420 and int(geometry) <= 64*1024*1024, "Incomplete stream")
    with (results/"frames.csv").open() as stream:
        rows = [{k:int(v) for k,v in row.items()} for row in csv.DictReader(stream)]
    feedback = np.fromfile(results/"feedback.bin", dtype=np.uint8).reshape(420, len(table), 2)
    previous, cuts, depth = None, [], {}
    for pose, pair, row in zip(route["poses"], feedback, rows, strict=True):
        tick = pose["tick"]
        if pose["cut"]:
            previous = None
        metrics = verify_frame(table, route, pose, previous, pair, row, capacity, policy, limit)
        cuts.append(metrics)
        # The second camera uses the same immutable group table, including
        # hysteresis, as the first. Only completed pairs advance the prior.
        if not paired or tick % 2 == 0:
            previous = np.where(pair[:, 0] == 4, -1, pair[:, 0].astype(np.int32))
        if corrupted:
            group, level = corrupted
            require(pair[group, 1] != level, "Published failed page")
        if tick in readback:
            choice = np.where(pair[:, 1] == 4, -1, pair[:, 1].astype(np.int32))
            _, reference = raster(replay or root, folder/f"replay-{tick}", table, choice, projection(pose, route), backend)
            image = results/f"{tick}.d32"
            require(digest(image) == reference["depth"] and reference["device"] == device,
                    f"Streaming D32 differs from independent immediate replay on tick {tick}")
            depth[tick] = reference
    last = rows[-1]
    require(last["published"] > 0 and last["evicted"] > 0 and last["rejected"] == int(fault),
            "Did not exercise expected publication, eviction or rejection")
    require(last["uploadedBytes"] == sum(r["detailBytes"] for r in rows) and
            last["published"] == sum(r["uploads"] for r in rows), "Cumulative upload mismatch")
    require(cuts[59]["fallback"] < cuts[0]["fallback"], "No visible refinement after initial demand")
    extra = {}
    if audit_slots is not None:
        extra["residency"] = audit_slots(results, policy, route, table, feedback, rows, corrupted)
    require(all(digest(Path(p)) == h for p,h in pins.items()), "Input drift")
    save(folder/"result.json", dict(schema="RVX.GridStream.v1", adapter=device, backend=backend, geometryPoolBytes=int(geometry),
         policy=policy, detailCapacity=capacity,
         damaged=corrupted, feedback=digest(results/"feedback.bin"), counters=digest(results/"frames.csv"),
         launch=digest(folder/"launch.json"), log=digest(folder/"host.log"), totals=last, depths=depth, cuts=cuts, **extra))
    print(name, device, geometry, "geometry bytes", last, "fallback start and tick60",
          cuts[0]["fallback"], cuts[59]["fallback"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("name")
    parser.add_argument("--backend", choices=("vulkan", "dx12"), default="vulkan")
    parser.add_argument("--fault", action="store_true")
    parser.add_argument("--policy", choices=("flat", "priority", "tiers", "hybrid", "announced", "mismatch"),
                        default="flat")
    run(**vars(parser.parse_args()))

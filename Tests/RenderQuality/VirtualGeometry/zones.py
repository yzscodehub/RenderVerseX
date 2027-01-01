"""Three independent heightfields, one finite pool and no knowledge of the next camera."""
import argparse
from collections import defaultdict
import csv
import hashlib
import json
import math
from pathlib import Path
import re

import numpy as np

from cooked import require
from hierarchy import DTYPE
from library import templates
from library_gpu import validate
from pack import HEADER
from stage import HOME, ROOT, digest, save
from stream import run_verified

SECTORS = (0, 49, 99)
GROUPS = 5120
SLOTS = 1088
LIMIT = 32
ROOT_BYTES = 137*12 + 432*2
POOL = len(SECTORS)*GROUPS*ROOT_BYTES + SLOTS*(1089*12 + 6144*2)
READBACK = (1, 20, 21, 41, 61, 81, 101, 150, 210, 255, 301, 305, 331, 420)
COLUMNS = "tick completion epoch group level vertexBase firstIndex indexCount".split()


def cameras():
    poses = []
    for tick in range(1, 421):
        angle = 0.
        if tick <= 120:
            phase = "cold" if tick <= 60 else "return"
            zone = ((tick-1)//20) % 3
            cut = tick % 20 == 1
        elif tick <= 240:
            phase, cut, zone = "crossing", False, (240-tick)/60
        elif tick <= 300:
            phase, cut, zone = "turn", False, 0
            angle = (tick-240)*math.pi/30
        elif tick <= 330:
            phase, cut, zone = "rapid", tick % 2 == 1, (1 + (tick-301)//2) % 3
        else:
            phase, cut = "recover", tick in (331, 361, 381)
            zone = 1 if tick < 361 else 2 if tick < 381 else 0
        x = 88. + zone*180.
        poses.append(dict(tick=tick, cut=cut, phase=phase, eye=[x, 24., 88.],
                          target=[x+8*math.sin(angle), 0., 88.-8*math.cos(angle)]))
    return dict(width=2560, height=1440, fps=60, verticalFovDegrees=60, poses=poses)


def compose():
    library = HOME/"library"
    manifest = json.loads((library/"manifest.json").read_bytes())
    require(manifest["schema"] == "RVX.GridLibrary.v2" and len(manifest["sectors"]) == 100, "Wrong library")
    layouts, packed = templates()
    pages = bytearray()
    sections, origins = [], []
    for zone, sector in enumerate(SECTORS):
        item = manifest["sectors"][sector]
        require(item["name"] == f"sector-{sector:03d}", "Wrong zone identity")
        directory = library/item["name"]
        require(digest(directory/"manifest.json") == item["manifestSha256"], "Changed source sector")
        # Regenerate the original meshes and check every encoded height, index, bound and error term.
        section = validate(directory, sector).copy()
        payload = (directory/"pages.bin").read_bytes()
        section["offset"] += len(pages)
        pages.extend(payload)
        shift = zone * 180
        for key in ("lo", "hi"):
            section[key][:, :, 0] += shift
        # Heights are local. XZ and the digest of the decoded payload are world-space.
        for level, (used, indices) in enumerate(layouts):
            base = section[:, level]["lo"]
            xyz = np.broadcast_to(base[:, None], (GROUPS, len(used), 3)).copy()
            xyz[:, :, 0] += (used % 33)/16
            xyz[:, :, 2] += (used // 33)/16
            for view, record in zip(xyz, section[:, level], strict=True):
                view[:, 1] += np.frombuffer(pages, "<u2", len(used), int(record["offset"]))/8192
                sha = hashlib.sha256(view.tobytes()+indices).digest()
                if not shift:
                    require(sha == bytes(record["sha"]), "Decoded reference drift")
                record["sha"] = sha
        sections.append(section)
        origins.append(dict(sector=sector, x=shift, firstGroup=zone*GROUPS, manifest=item["manifestSha256"]))
    table = np.concatenate(sections)
    require(len(table) == 15360 and table.dtype == DTYPE and POOL <= 64*1024**2, "Geometry budget or ABI drift")
    identity = hashlib.sha256(json.dumps(origins, sort_keys=True).encode()).digest()
    header = HEADER.pack(b"RVXGRID2", 2, len(table), 4, DTYPE.itemsize, 64, 1, identity)
    index = header + table.tobytes() + packed
    index += hashlib.sha256(index).digest()
    files = {"pages.bin": pages, "hierarchy.bin": index}
    metadata = dict(schema="RVX.GridZones.v1", sectors=origins, sourceTriangles=len(table)*2048,
                    groups=len(table), source=identity.hex(), geometryPoolBytes=POOL, slots=SLOTS,
                    uploadsPerTick=LIMIT, files={k:hashlib.sha256(v).hexdigest() for k,v in files.items()})
    return table, files, metadata


def prepare(root):
    require(not root.exists(), "Choose a new zone archive")
    _, files, metadata = compose()
    root.mkdir()
    for name, data in files.items():
        with (root/name).open("xb") as handle:
            handle.write(data)
    save(root/"route.json", cameras())
    metadata["files"]["route.json"] = digest(root/"route.json")
    save(root/"manifest.json", metadata)
    print(root, metadata["sourceTriangles"], "triangles", POOL, "pool bytes")


class SlotLedger:
    def __init__(self, table, policy, damaged):
        require(policy in ("discard", "retain"), "Unknown cut policy")
        self.table, self.policy, self.damaged = table, policy, damaged
        self.owners = {}
        self.mapped = np.zeros((len(table), 3), dtype=bool)
        self.epoch = self.evicted = self.completion = self.published = self.peak = 0
        self.overwrites = 0
        self.previous = None

    def step(self, pose, row, uploads, feedback):
        tick = pose["tick"]
        if pose["cut"]:
            self.epoch += 1
            require(not uploads, "Unexpected publication on a cut")
            if self.policy == "discard":
                self.evicted += len(self.owners)
                self.owners.clear()
                self.mapped.fill(False)
        require(row["completion"] > self.completion and row["tick"] == tick and
                row["rootBytes"] == (len(self.table)*ROOT_BYTES if tick == 1 else 0),
                "Invalid completion or root upload")
        self.completion = row["completion"]
        used = set()
        # All admissions must be new relative to the same completed frame,
        # even when an earlier event in this batch recycles their old slot.
        incoming = {(p["group"], p["level"]) for p in uploads}
        require(len(incoming) == len(uploads) and incoming.isdisjoint(self.owners.values()),
                "Duplicate batch key or already resident detail")
        size = 0
        for p in uploads:
            g, level = p["group"], p["level"]
            slot, offset = divmod(p["vertexBase"]-len(self.table)*137, 1089)
            require(p["completion"] == self.completion and p["tick"] == tick and p["epoch"] == self.epoch,
                    "Unbound or stale publication")
            require(not offset and 0 <= slot < SLOTS and slot not in used and
                    p["firstIndex"] == 432*len(self.table)+6144*slot, "Wrong or duplicate physical slot")
            require(0 <= g < len(self.table) and 0 <= level < 3 and (g,level) != self.damaged and
                    not self.mapped[g, level] and p["indexCount"] == self.table["indices"][g, level],
                    "Bad, quarantined or duplicate group")
            prior = int(self.previous[g])
            require(level == prior or ((g,prior) == self.damaged and level == prior+1),
                    "Publication not justified by latest completed demand")
            used.add(slot)
            if slot in self.owners:
                self.mapped[self.owners[slot]] = False
                self.evicted += 1
                self.overwrites += 1
            self.owners[slot] = (g,level)
            self.mapped[g,level] = True
            size += int(self.table["bytes"][g,level])
        self.published += len(uploads)
        self.peak = max(self.peak, len(self.owners))
        require(len(uploads) == row["uploads"] <= LIMIT and size == row["detailBytes"] and
                row["resident"] == len(self.owners) and row["peak"] == self.peak and
                row["evicted"] == self.evicted and row["published"] == self.published,
                "Slot ownership or upload accounting mismatch")
        wanted, selected = feedback.T
        require(np.all(wanted <= 4), "Unknown requested level")
        expected = np.where(wanted == 4, 4, 3)
        for level in (2,1,0):
            expected[self.mapped[:,level] & (wanted <= level)] = level
        require(np.array_equal(expected, selected), "GPU chose an unavailable or incorrect resident level")
        self.previous = wanted


def audit_slots(results, policy, route, table, feedback, rows, corrupted):
    path = results/"publications.csv"
    pending = defaultdict(list)
    with path.open("r", encoding="ascii", newline="") as data:
        reader = csv.DictReader(data)
        require(reader.fieldnames == COLUMNS, "Unexpected page ledger")
        for event in reader:
            pending[int(event["tick"])].append({k:int(v) for k,v in event.items()})
    ledger = SlotLedger(table, policy, corrupted)
    returns, crossings, phases = {}, [], {}
    for pose, row, pair in zip(route["poses"], rows, feedback, strict=True):
        tick = pose["tick"]
        ledger.step(pose, row, pending.pop(tick, []), pair)
        wanted, selected = pair.T
        zones = np.flatnonzero((wanted < 4).reshape(3,GROUPS).any(axis=1)).tolist()
        if tick <= 120:
            require(zones == [((tick-1)//20) % 3], "Bookmarks must have disjoint demand")
        if pose["phase"] == "crossing" and len(zones) > 1:
            crossings.append([tick, zones])
        if pose["cut"]:
            returns[tick] = dict(zones=zones, desired=int((wanted < 3).sum()),
                                 residentSelected=int((selected < 3).sum()),
                                 exactDetail=int(((wanted == selected) & (wanted < 3)).sum()))
        summary = phases.setdefault(pose["phase"], dict(frames=0, published=0, decodedBytes=0, fallback=0))
        summary["frames"] += 1
        summary["published"] += row["uploads"]
        summary["decodedBytes"] += row["detailBytes"]
        summary["fallback"] += int((wanted != selected).sum())
    require(not pending and ledger.peak == SLOTS and ledger.overwrites > 0, "No real slot pressure or excess rows")
    require({tuple(s) for _,s in crossings} == {(0,1), (1,2)}, "Did not cross both zone boundaries")
    require(all(returns[t]["residentSelected"] == 0 for t in (1,21,41)), "Foreign zone on first visit")
    if policy == "retain":
        require(all(returns[t]["exactDetail"] > 0 for t in (61,81,101)), "No warm page reuse")
    return dict(publications=digest(path), cuts=returns, phases=phases, crossings=crossings,
                overwrites=ledger.overwrites, clearedAtCuts=ledger.evicted-ledger.overwrites)


def compare(root, output, backend):
    require(not output.exists(), "Choose a new comparison directory")
    table, blobs, metadata = compose()
    route = cameras()
    metadata["files"]["route.json"] = digest(root/"route.json")
    require(json.loads((root/"manifest.json").read_bytes()) == metadata and
            json.loads((root/"route.json").read_bytes()) == route and
            all((root/name).read_bytes() == data for name,data in blobs.items()), "Unbound zone archive or camera")
    output.mkdir()
    arms = {}
    for policy, fault in (("discard", False), ("retain", False), ("retain", True)):
        name = "damaged" if fault else policy
        folder = output/name
        run_verified(root, folder, table, route, fault, policy, backend=backend,
                     slots=SLOTS, limit=LIMIT, readback=READBACK if not fault else (20,61,331),
                     audit_slots=audit_slots)
        report = json.loads((folder/"result.json").read_bytes())
        require(report["geometryPoolBytes"] == POOL and report["backend"] == backend, "Changed pool or backend")
        with (folder/"out/feedback.bin").open("rb") as stream:
            wanted = np.fromfile(stream,np.uint8).reshape(-1, 2)[:, 0]
        arms[name] = dict(sha256=digest(folder/"result.json"), demand=hashlib.sha256(wanted.tobytes()).hexdigest(),
                          device=report["adapter"], totals=report["totals"], damaged=report["damaged"],
                          depth={k:v["depth"] for k,v in report["depths"].items()}, **report["residency"])
    require(len({(a["device"], a["demand"]) for a in arms.values()}) == 1, "Unmatched demand or adapter")
    left, right = arms["discard"], arms["retain"]
    require(all(left["depth"][t] == right["depth"][t] for t in ("1","21","41")) and
            all(left["depth"][t] != right["depth"][t] for t in ("61","81","101")),
            "Depth did not distinguish cold and warm visits")
    save(output/"result.json", dict(schema="RVX.ZoneReturn.v1", backend=backend, poolBytes=POOL, runs=arms,
                                   manifest=digest(root/"manifest.json"), driver=digest(Path(__file__))))
    for key, arm in arms.items():
        print(key, arm["phases"]["return"], arm["totals"]["evicted"], "evictions")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("prepare","compare"))
    parser.add_argument("archive")
    parser.add_argument("output", nargs="?")
    parser.add_argument("--backend", choices=("dx12","vulkan"))
    args = parser.parse_args()
    require(Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and
            all(re.fullmatch(r"[a-z][a-z0-9-]{0,38}", tag) for tag in (args.archive, args.output or "empty")),
            "Expected fresh local names")
    if args.mode == "prepare":
        require(not args.output and not args.backend, "Unexpected comparison arguments")
        prepare(HOME/args.archive)
    else:
        require(args.output and args.backend, "Expected an output folder and native backend")
        compare(HOME/args.archive, HOME/args.output, args.backend)

"""Compare every pair of six registered Vulkan Gorge launches, including the upstream GTAO chain."""
import argparse
from itertools import combinations
import json
from pathlib import Path
import re

import numpy as np

import adaptive_capture as capture
import gi_stages as linear
from lighting_evidence import PLANES
from matrix import checked_bytes, checksum, digest, expect, parse, require
import scene_transport as scene
import station_repeat as repeat


TAG = "RVX_AO_"
PRE = linear.pairs.replay.PREFIX + TAG
CONSTANTS = re.compile(PRE + r"CONSTANTS frame=(\d+) request=(\d+) data=([0-9a-f]{512})")
BLOCK = re.compile(PRE + "TILES" + linear.IDS + r" first=(\d+) data=([0-9a-f]{2880})")
RESULT = re.compile(PRE + "RESULT" + linear.IDS + r" bytes=([14]) plane=([0-9a-f]{64}) grid=([0-9a-f]{64})")
GEOMETRY = ("deviceDepth", "gbuffer0", "gbuffer1", "velocity")
PREVIOUS = ("previousDepth", "previousVisibility")
AO = ("preparedDepth", "horizon", "horizontal", "vertical", "temporalVisibility")
LAYOUT = tuple(zip(GEOMETRY + PREVIOUS + AO, (4, 4, 4, 4, 4, 1, 4, 1, 1, 1, 1), strict=True))
GROUPS = dict(geometry=GEOMETRY, priorAO=PREVIOUS, ao=AO, deferred=("sceneColor", "diffuseBaseline", "response"),
              gi=linear.STAGES[:4], replacement=("replacement",))
TARGETS = ("diffuseBaseline", "sceneColor")
FIELDS = ("renderSize", "depthParams", "horizonParams", "samplingParams", "filterParams", "temporalParams",
          "cameraPosition", "cameraForward", "inverseViewProjection", "previousInverseViewProjection")


def constants(data):
    raw = bytes.fromhex(data)
    values = np.frombuffer(raw, dtype="<f4")
    require(len(values) == 64 and np.isfinite(values[:12]).all() and np.isfinite(values[16:]).all(),
            "Invalid GTAO float constants")
    # GTAOGPUConstants.filterParams.w at byte 76 controls actual history sampling.
    require(tuple(values[:2]) == (2560, 1440) and values[19] in (0, 1), "Unexpected GTAO viewport or history flag")
    offsets = (*range(0, 129, 16), 192, 256)
    return dict(sha256=digest(raw), historyEnabled=bool(values[19] == 1), data=data,
                fields={k: digest(raw[offsets[i]:offsets[i+1]]) for i, k in enumerate(FIELDS)})


def decode(log, rows):
    lines = iter(line for line in log.decode("utf-8-sig", "replace").splitlines() if TAG in line)
    grids = []
    for row in rows:
        def packet(pattern, stage=None):
            m = pattern.fullmatch(next(lines, ""))
            require(m and int(m[1]) == row["frameSequence"] and int(m[2]) == row["requestId"] and
                    (stage is None or int(m[3]) == stage), "Wrong GTAO packet order, frame, request or plane")
            return m

        row["aoConstants"] = constants(packet(CONSTANTS)[3])
        planes = row["ao"] = {}
        grid = {}
        for stage, (name, size) in enumerate(LAYOUT):
            raw = bytearray()
            for first in range(0, 3600, 180):
                block = packet(BLOCK, stage)
                require(int(block[4]) == first, "Repeated, missing or reordered GTAO tile block")
                raw.extend(bytes.fromhex(block[5]))
            end = packet(RESULT, stage)
            require(int(end[4]) == size and len(raw) == 28800 and digest(raw) == end[6], "Wrong GTAO width or grid")
            planes[name] = dict(bytes=size, plane=checksum(end[5], name), grid=end[6])
            grid[name] = np.frombuffer(raw, dtype="<u8").reshape(45, 80)
        # PSSurface forwards the sampled D32 value to R32 without conversion.
        source, prepared = planes["deviceDepth"], planes["preparedDepth"]
        row["aoDepthCopy"] = dict(planeExact=source["plane"] == prepared["plane"],
                                  gridExact=bool(np.array_equal(grid["deviceDepth"], grid["preparedDepth"])))
        require(not row["aoDepthCopy"]["planeExact"] or row["aoDepthCopy"]["gridExact"],
                "Equal D32/R32 planes with different fingerprints")
        grids.append(grid)
    require(rows and next(lines, None) is None, "Extra or empty GTAO observation")
    return grids


def history(rows):
    rows[0]["aoHistory"] = dict(observed=False, passed=None)
    for old, new in zip(rows, rows[1:]):
        expect(new, tick=old["tick"]+1, frameSequence=old["frameSequence"]+1, requestId=old["requestId"]+1)
        checks = {}
        for src, dst in zip(("preparedDepth", "temporalVisibility"), PREVIOUS, strict=True):
            a, b = old["ao"][src], new["ao"][dst]
            checks[dst] = a["plane"] == b["plane"]
            require(not checks[dst] or a["grid"] == b["grid"], "Equal history plane with different tiles")
        new["aoHistory"] = dict(observed=True, fromTick=old["tick"], checks=checks, passed=all(checks.values()))


def validate_digests(runs):
    # Unsalted fingerprints permit cross-stage checks, even across non-adjacent frames.
    seen = {}
    for run in runs:
        for row in run["frames"]:
            for domain in ("ao", "linear"):
                for p in row[domain].values():
                    key = (domain, p["plane"])
                    require(seen.setdefault(key, p["grid"]) == p["grid"], "Equal plane with different grids")


def read(prefix, i, ledger, host):
    key = repeat.registered_window(f"{prefix}-r{i}-window-adaptive-observe-vulkan", ledger)
    # read_run validates capture, counters, three requests, adaptive maps, donors and held-out samples.
    state, maps = repeat.read_run(key, "vulkan", "window", ledger, host)
    rows = state["frames"]
    for tick, row in zip((898, 899, 900), rows, strict=True):
        expect(row, tick=tick, aoExecuted=True, aoConsumed=True)
    path = scene.CAPTURES/key/(capture.SHOTS["window"] + "-deferred.log")
    log = checked_bytes(path, state["logSha256"])
    ao = decode(log, rows)
    history(rows)
    rgb = linear.decode(log, rows, stage_names=PLANES)
    return state, maps, [dict(a, **b) for a, b in zip(ao, rgb, strict=True)]


def plane_delta(name, x, y, a, b):
    is_rgb = name in PLANES
    field = "linear" if is_rgb else "ao"
    old, new = x[field][name], y[field][name]
    mask = (a != b).any(axis=2) if is_rgb else a != b
    same = old["plane"] == new["plane"]
    require((old["grid"] == new["grid"]) == (not mask.any()) and not (same and mask.any()),
            "Inconsistent grid or plane digest for " + name)
    # Equal sums or fingerprints do not prove that the underlying pixels match.
    first = np.flatnonzero(mask)
    info = dict(planeExact=same, changedTiles=int(len(first)),
                firstTile=[int(first[0] % 80), int(first[0] // 80)] if len(first) else None)
    if is_rgb:
        info.update(linear.changed_tiles(a, b))
    return mask, info


def overlap(a, b):
    return dict(both=int((a & b).sum()), sourceOnly=int((a & ~b).sum()), targetOnly=int((~a & b).sum()))


def enrich(frame, x, y, a, b):
    _enrich(frame, x, y, a, b, shift_starts=None)


def enrich_shift(frame, x, y, a, b, *, overlap):
    """Keep history provenance separate when the two readbacks start on different ticks."""
    _enrich(frame, x, y, a, b, shift_starts=(898 if overlap else 896, 896))


def _enrich(frame, x, y, a, b, *, shift_starts):
    checks = frame["checks"]
    masks, planes = {}, {}
    for group, names in GROUPS.items():
        for name in names:
            masks[name], planes[name] = plane_delta(name, x, y, a[name], b[name])
        checks[group] = all(planes[name]["planeExact"] for name in names)
    for name, info in planes.items():
        info["overlap"] = {target: overlap(masks[name], masks[target]) for target in TARGETS if name != target}
    old, new = x["aoConstants"], y["aoConstants"]
    fields = [k for k in FIELDS if old["fields"][k] != new["fields"][k]]
    checks["constants"] = old["data"] == new["data"]
    if shift_starts is None:
        observed = x["aoHistory"]["observed"]
        require(y["aoHistory"]["observed"] is observed, "Different history windows")
        frame["historyLinkObserved"] = observed
        links = [r["aoHistory"]["passed"] for r in (x, y)]
        if observed:
            checks["historyLinks"] = all(value is True for value in links)
        else:
            require(links == [None, None] and x["tick"] == y["tick"] == 898,
                    "Unexpected missing history links")
    else:
        tick = x["tick"]
        require(max(shift_starts) <= tick <= 900, "Outside paired window")
        links = []
        for row, start in zip((x, y), shift_starts, strict=True):
            expect(row, tick=tick, requestId=tick-start+1)
            link = row["aoHistory"]
            expect(link, observed=tick > start)
            if tick > start:
                expect(link, fromTick=tick-1, passed=all(link["checks"][k] is True for k in PREVIOUS))
                links.append(link["passed"])
            else:
                expect(link, passed=None)
        frame["historyLinkObserved"] = len(links) == 2
        frame["historyLinksByRun"] = [row["aoHistory"] for row in (x, y)]
        if links:
            checks["historyLinks"] = all(links)
    checks["historyEnabled"] = old["historyEnabled"] and new["historyEnabled"]
    checks["surfaceDepthCopy"] = all(all(r["aoDepthCopy"].values()) for r in (x, y))
    checks["maskCounts"] = all(x["sceneGI"]["sampling"][k] == y["sceneGI"]["sampling"][k]
                               for k in capture.audit.CANDIDATES)
    frame.update(planes=planes, changedConstants=fields,
                 changedPlanes=[k for k, v in planes.items() if not v["planeExact"]],
                 firstChangedAO=next((k for k in AO if not planes[k]["planeExact"]), None),
                 firstChangedGI=next((k for k in GROUPS["gi"] if not planes[k]["planeExact"]), None),
                 passed=all(checks.values()))


def compare(left, right):
    a, ma, ga = left
    b, mb, gb = right
    # Includes an exact pixel comparison from the registered PPMs, not a display threshold.
    pair = repeat.compare(a, b, ma, mb)
    for f, x, y, u, v in zip(pair["frames"], a["frames"], b["frames"], ga, gb, strict=True):
        enrich(f, x, y, u, v)
    pair["passed"] = not pair["inputDifferences"] and all(f["passed"] for f in pair["frames"])
    return pair


def collect(result):
    prefix = result["prefix"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix) and result["count"] == 6, "Expected six runs")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    host = capture.first.product(prefix, "vulkan", ledger)
    result.update(archiveSha256=host["archiveSha256"], executableSha256=host["executableSha256"])
    data = [read(prefix, i, ledger, host) for i in range(1, 7)]
    runs = result["observations"] = [r[0] for r in data]
    repeat.independent(runs)
    validate_digests(runs)
    comparisons = result["comparisons"]
    for left, right in combinations(data, 2):
        comparisons.append(compare(left, right))
    require(len(comparisons) == 15 and capture.first.product(prefix, "vulkan", ledger) == host,
            "Incomplete comparisons or changed archive")
    frames = [f for pair in comparisons for f in pair["frames"]]
    require(len(frames) == 45, "Missing pair frames")
    observations = [row for run in runs for row in run["frames"]]
    links = [r["aoHistory"] for r in observations if r["aoHistory"]["observed"]]
    require(len(observations) == 18 and len(links) == 12, "Wrong history window")
    result["history"] = dict(enabledFrames=sum(row["aoConstants"]["historyEnabled"] for row in observations),
                             depthCopies=sum(all(row["aoDepthCopy"].values()) for row in observations),
                             observedLinks=len(links), outsideWindow=len(observations)-len(links),
                             mismatches={k: sum(not link["checks"][k] for link in links) for k in PREVIOUS})
    result.update(pairFrames=len(frames), changedPairFrames={
        k: sum(not f["planes"][k]["planeExact"] for f in frames) for k in frames[0]["planes"]},
        failedChecks={k: sum(not f["checks"][k] for f in frames if k in f["checks"])
                      for k in sorted({name for f in frames for name in f["checks"]})},
        evidenceComplete=True, passed=all(pair["passed"] for pair in comparisons))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--count", type=int, choices=(6,), required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeAORepeat.v1", prefix=args.prefix, count=args.count, backend="vulkan",
                  diagnosticOnly=True, visualApproval=False, performanceQualification=False, observations=[],
                  comparisons=[], evidenceComplete=False, passed=False, errors=[],
                  scope="Six native 2K Gorge Observe launches, all fifteen pairs. Exact plane hashes decide "
                        "equality. Tile overlaps use 32x32 AO fingerprints or linear RGB sums and can miss "
                        "pixel differences. First AO and GI changes follow pass order, not causation. "
                        "Tick 898 history is outside the observed window. Pair frames share inputs and are "
                        "not independent samples. No timing or visual acceptance.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    print(result.get("failedChecks", result["errors"]))
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

"""Compare six isolated Vulkan Gorge presentations through TAA, tone mapping and final display."""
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


TAG = "RVX_POST_"
PRE = linear.pairs.replay.PREFIX + TAG
CONSTANTS = re.compile(PRE + r"CONSTANTS frame=(\d+) request=(\d+) data=([0-9a-f]{352}) exposure=([0-9a-f]{32})")
BLOCK = re.compile(PRE + "TILES" + linear.IDS + r" first=(\d+) data=([0-9a-f]{2880})")
RESULT = re.compile(PRE + "RESULT" + linear.IDS + r" bytes=([148]) plane=([0-9a-f]{64}) grid=([0-9a-f]{64})")
TICKS = (898, 899, 900)
INPUTS = ("taaInput", "deviceDepth", "velocity", "reactiveMask")
PREVIOUS = ("previousColor", "previousDepth")
WRITES = ("candidateColor", "candidateDepth")
OUTPUTS = ("taaOutput", "toneMappingInput", "colorGradingInput")
LAYOUT = tuple(zip(INPUTS + PREVIOUS + WRITES + OUTPUTS, (8, 4, 4, 1, 8, 4, 8, 4, 8, 8, 4), strict=True))
FIELDS = ("renderSize", "feedbackParams", "resolveParams", "jitterPixels", "resolvePolicy", "depthProjection",
          "currentClipToPreviousClip", "previousDepthProjection")
GROUPS = dict(deferred=("sceneColor", "diffuseBaseline", "response"), gi=linear.STAGES[:4],
              replacement=("replacement",), taaInputs=INPUTS, priorHistory=PREVIOUS,
              historyWrites=WRITES, postOutputs=OUTPUTS)


def jitter(phase):
    """TemporalJitter.h advances an eight-phase Halton cycle on presentation."""
    def halton(base):
        n = phase % 8 + 1
        weight = np.float32(1)
        v = np.float32(0)
        while n:
            weight /= np.float32(base)
            v += np.float32(n % base)*weight
            n //= base
        return v - np.float32(.5)
    return [halton(2), halton(3)]


def constants(data, exposure, row):
    raw = bytes.fromhex(data)
    f = np.frombuffer(raw, dtype="<f4")
    e = np.frombuffer(bytes.fromhex(exposure), dtype="<f4")
    require(len(f) == 44 and len(e) == 4 and np.isfinite(f).all() and np.isfinite(e).all(),
            "Invalid TAA constants or exposure")
    require(np.array_equal(f[:4], np.array([2560, 1440, 1/2560, 1/1440], "<f4")), "Wrong TAA extent")
    require(np.array_equal(f[4:11], np.array([.88, .97, 1., 1000., .01, 1., .25], "<f4")) and f[11] in (0, 1),
            "Wrong TAA feedback or resolve constants")
    # Presentation samples device depth directly. GI and opaque refraction use distinct policies.
    require(not f[16:24].any() and np.array_equal(f[24:40].reshape(4, 4), np.eye(4)) and not f[40:].any(),
            "Wrong presentation resolve policy or reprojection")
    require(np.array_equal(f[12:14], [row["jitterX"], row["jitterY"]]), "Jitter differs from presented frame")
    require(any(np.array_equal(f[12:16], jitter(i)+jitter(i-1)) for i in range(8)), "Wrong TAA jitter sequence")
    # RainfallGorgeSample requests fixed manual EV100. The GPU computes exp2(-EV)/1.2.
    # Permit float instruction rounding in the formula only. Compare actual bytes across launches.
    require(e[3] == np.float32(1.15) and np.allclose(e[:3], 2.**(-float(e[3]))/1.2, rtol=1e-6, atol=0),
            "Wrong Gorge exposure scale or EV100")
    offsets = (0, 16, 32, 48, 64, 80, 96, 160, 176)
    return dict(data=data, exposure=exposure, sha256=digest(raw), exposureValues=e.tolist(),
                historyEnabled=bool(f[11]), jitter=f[12:16].tolist(),
                fields={k: digest(raw[offsets[i]:offsets[i+1]]) for i, k in enumerate(FIELDS)})


def same_plane(a, b):
    require(a["bytes"] == b["bytes"], "Mismatched texture width")
    same = a["plane"] == b["plane"]
    require(not same or a["grid"] == b["grid"], "Identical planes have different tile grids")
    return same


def decode(log, rows):
    lines = iter(line for line in log.decode("utf-8-sig", "replace").splitlines() if TAG in line)
    grids = []
    for row in rows:
        def packet(pattern, stage=None):
            m = pattern.fullmatch(next(lines, ""))
            require(m and int(m[1]) == row["frameSequence"] and int(m[2]) == row["requestId"] and
                    (stage is None or int(m[3]) == stage), "Wrong post-process frame, request or stage")
            return m

        record = packet(CONSTANTS)
        row["postConstants"] = constants(record[3], record[4], row)
        planes = row["post"] = {}
        grid = {}
        for stage, (name, size) in enumerate(LAYOUT):
            raw = bytearray()
            for first in range(0, 3600, 180):
                block = packet(BLOCK, stage)
                require(int(block[4]) == first, "Missing or repeated post-process tile block")
                raw.extend(bytes.fromhex(block[5]))
            end = packet(RESULT, stage)
            require(int(end[4]) == size and len(raw) == 28800 and digest(raw) == end[6],
                    "Wrong width or tile digest for " + name)
            planes[name] = dict(bytes=size, plane=checksum(end[5], name), grid=end[6])
            grid[name] = np.frombuffer(raw, dtype="<u8").reshape(45, 80)
        # TAA.hlsl writes the sampled D32 value to R32 on the presentation path.
        row["depthCopy"] = same_plane(planes["deviceDepth"], planes["candidateDepth"])
        grids.append(grid)
    require(rows and next(lines, None) is None, "Unexpected or empty post-process observation")
    return grids


def history(rows):
    require(tuple(r["tick"] for r in rows) == TICKS, "Wrong history range")
    rows[0]["postHistory"] = dict(observed=False, fromTick=897, passed=None)
    for old, new in zip(rows, rows[1:]):
        expect(new, tick=old["tick"]+1, frameSequence=old["frameSequence"]+1, requestId=old["requestId"]+1)
        checks = {dst: same_plane(old["post"][src], new["post"][dst])
                  for src, dst in zip(WRITES, PREVIOUS, strict=True)}
        a, b = old["postConstants"], new["postConstants"]
        checks.update(previousJitter=a["jitter"][:2] == b["jitter"][2:],
                      previousExposure=a["exposureValues"][:2] == b["exposureValues"][1:3])
        new["postHistory"] = dict(observed=True, fromTick=old["tick"], checks=checks, passed=all(checks.values()))


def validate_digests(runs):
    seen = {}
    for run in runs:
        for row in run["frames"]:
            for domain in ("post", "linear"):
                for p in row[domain].values():
                    # The linear grid contains signed RGB sums, while the post grid hashes all stored bytes.
                    key = (domain, p["plane"])
                    value = (p.get("bytes"), p["grid"])
                    require(seen.setdefault(key, value) == value, "Identical plane with inconsistent grid or width")


def read(prefix, i, ledger, host):
    key = f"{prefix}-r{i}-window-adaptive-observe-vulkan"
    state, maps = repeat.read_run(key, "vulkan", "window", ledger, host)
    rows = state["frames"]
    for tick, row in zip(TICKS, rows, strict=True):
        expect(row, tick=tick, taaExecuted=True, historySampled=True, historyCommitted=True, historyResetReasons=0,
               stationaryRasterCoverage=False, aoExecuted=True, aoConsumed=True)
    root = scene.CAPTURES/key
    stem = capture.SHOTS["window"] + "-deferred"
    sample = parse(checked_bytes(root/(stem+".json"), state["reportSha256"]))
    post = sample["visualContractReceipt"]["renderExecutionReceipt"]["postProcess"]
    expect(post, exposureMode="manual-ev100", taaPassCount=1, bloomPassCount=1, toneMappingPassCount=1,
           colorGradingPassCount=1, fxaaPassCount=0, finalOutputFormat="bgra8-unorm",
           bloomExposureStateHash=rows[-1]["diffuseGI"]["exposureStateContentHash"])
    log = checked_bytes(root/(stem+".log"), state["logSha256"])
    require(b"RVX_AO_" not in log and b"RVX_PATH_TRACE" not in log, "Mixed observation programs")
    grids = decode(log, rows)
    history(rows)
    rgb = linear.decode(log, rows, stage_names=PLANES)
    return state, maps, [dict(a, **b) for a, b in zip(grids, rgb, strict=True)]


def plane_delta(name, x, y, a, b):
    is_linear = name in PLANES
    field = "linear" if is_linear else "post"
    old, new = x[field][name], y[field][name]
    mask = (a != b).any(axis=2) if is_linear else a != b
    same = old["plane"] == new["plane"]
    require((old["grid"] == new["grid"]) == (not mask.any()) and not (same and mask.any()),
            "Inconsistent grid or plane digest for " + name)
    indices = np.flatnonzero(mask)
    info = dict(planeExact=same, changedTiles=len(indices),
                firstTile=[int(indices[0] % 80), int(indices[0] // 80)] if len(indices) else None)
    if is_linear:
        info.update(linear.changed_tiles(a, b))
    return mask, info


def rgb_tiles(src, dst, frame):
    require(src.shape == dst.shape == (1440, 2560, 3) and src.dtype == dst.dtype == np.uint8, "Wrong RGB8 shape")
    changed = (src != dst).any(axis=2)
    pixels = int(changed.sum())
    require(frame["differentPixels"] == pixels and frame["checks"]["rgb8"] is (pixels == 0),
            "Mismatched final pixel evidence")
    counts = changed.reshape(45, 32, 80, 32).sum(axis=(1, 3))
    first = int(changed.argmax())
    frame["display"] = dict(changedTiles=int((counts != 0).sum()), maximumPixelsPerTile=int(counts.max()),
                            firstPixel=[first % 2560, first // 2560] if pixels else None)
    return counts


def overlap(source, target):
    return dict(both=int((source & target).sum()), sourceOnly=int((source & ~target).sum()),
                targetOnly=int((~source & target).sum()))


def enrich(frame, x, y, a, b, counts):
    checks = frame["checks"]
    masks, planes = {}, {}
    for group, names in GROUPS.items():
        for name in names:
            masks[name], planes[name] = plane_delta(name, x, y, a[name], b[name])
        checks[group] = all(planes[k]["planeExact"] for k in names)
    masks["rgb8"] = counts > 0
    for name, info in planes.items():
        info["overlap"] = {k: overlap(masks[name], masks[k]) for k in (*OUTPUTS, "rgb8") if k != name}
        info["differentDisplayPixelsInChangedTiles"] = int(counts[masks[name]].sum())
    old, new = x["postConstants"], y["postConstants"]
    fields = [k for k in FIELDS if old["fields"][k] != new["fields"][k]]
    checks.update(constants=old["data"] == new["data"], exposure=old["exposure"] == new["exposure"],
                  historyEnabled=old["historyEnabled"] and new["historyEnabled"], depthCopy=x["depthCopy"] and y["depthCopy"],
                  maskCounts=all(x["sceneGI"]["sampling"][k] == y["sceneGI"]["sampling"][k]
                                 for k in capture.audit.CANDIDATES))
    links = [r["postHistory"] for r in (x, y)]
    observed = frame["historyLinkObserved"] = x["tick"] != 898
    require(x["tick"] == y["tick"] in TICKS and all(link["observed"] is observed and
            link["fromTick"] == x["tick"]-1 for link in links), "Wrong history link identity")
    if observed:
        checks["historyLinks"] = all(link["passed"] is True for link in links)
    else:
        require(all(link["passed"] is None for link in links), "History outside the window cannot qualify")
    frame.update(planes=planes, changedConstants=fields, changedPlanes=[k for k, v in planes.items() if not v["planeExact"]],
                 firstChangedOutput=next((k for k in OUTPUTS if not planes[k]["planeExact"]),
                                         None if checks["rgb8"] else "rgb8"), passed=all(checks.values()))


def compare(left, right):
    a, ma, ga = left
    b, mb, gb = right
    pair = repeat.compare(a, b, ma, mb)
    for f, x, y, u, v in zip(pair["frames"], a["frames"], b["frames"], ga, gb, strict=True):
        counts = rgb_tiles(capture.audit.read_rgb(a, x), capture.audit.read_rgb(b, y), f)
        enrich(f, x, y, u, v, counts)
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
    links = [r["postHistory"] for r in observations if r["postHistory"]["observed"]]
    require(len(observations) == 18 and len(links) == 12, "Wrong history window")
    result["history"] = dict(enabledFrames=sum(row["postConstants"]["historyEnabled"] for row in observations),
                             depthCopies=sum(row["depthCopy"] for row in observations),
                             observedLinks=len(links), outsideWindow=len(observations)-len(links),
                             mismatches={k: sum(not link["checks"][k] for link in links)
                                         for k in (*PREVIOUS, "previousJitter", "previousExposure")})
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
    result = dict(schema="RVX.GorgePostRepeat.v1", prefix=args.prefix, count=args.count, backend="vulkan",
                  diagnosticOnly=True, visualApproval=False, performanceQualification=False, observations=[],
                  comparisons=[], evidenceComplete=False, passed=False, errors=[],
                  scope="Six independent Vulkan launches. Fifteen pairs share observations. Exact hashes decide "
                        "plane equality. The 32x32 linear sums and post-process fingerprints can miss changes. "
                        "RGB8 counts use actual PPM pixels. Output order and tile overlap do not prove causation. "
                        "Tick 897 was not observed. No GBuffer or separate AO attachment capture. No timing.")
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

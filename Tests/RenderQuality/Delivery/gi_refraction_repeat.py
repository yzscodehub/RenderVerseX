"""Compare six registered Gorge launches across the opaque refraction and presentation resolves."""
import argparse
from itertools import combinations
import json
from pathlib import Path
import re

import numpy as np

import gi_post_repeat as post
from matrix import checked_bytes, checksum, digest, expect, parse, require
import scene_transport as scene


TAG = "RVX_MID_"
PRE = post.linear.pairs.replay.PREFIX + TAG
CONSTANTS = re.compile(PRE + r"CONSTANTS frame=(\d+) request=(\d+) data=([0-9a-f]{352}) exposure=([0-9a-f]{32})")
BLOCK = re.compile(PRE + "TILES" + post.linear.IDS + r" first=(\d+) data=([0-9a-f]{2880})")
RESULT = re.compile(PRE + "RESULT" + post.linear.IDS +
                    r" bytes=([148]) plane=([0-9a-f]{64}) grid=([0-9a-f]{64})")
PREVIOUS = ("refractionPreviousColor", "refractionPreviousDepth")
WRITES = ("refractionCandidateColor", "refractionCandidateDepth")
MASK = "refractionReactiveMask"
NAMES = ("beforeRiver", *PREVIOUS, *WRITES, "refractionOutput", MASK)
LAYOUT = tuple(zip(NAMES, (8, 8, 4, 8, 4, 8, 1), strict=True))
ROUTE = ("beforeRiver", "refractionOutput", "taaInput", *post.OUTPUTS, "rgb8")
GROUPS = dict(beforeRiver=("beforeRiver",), refractionPrior=PREVIOUS, refractionMask=(MASK,),
              refractionWrites=WRITES, refractionOutput=("refractionOutput",))


def constants(data, exposure, row, camera):
    raw = bytes.fromhex(data)
    f = np.frombuffer(raw, "<f4")
    main = np.frombuffer(bytes.fromhex(row["postConstants"]["data"]), "<f4")
    require(len(f) == len(main) == 44 and np.isfinite(f).all(), "Invalid refraction constants")
    e = np.frombuffer(bytes.fromhex(exposure), "<f4")
    require(len(e) == 4 and np.isfinite(e).all() and e[3] == np.float32(1.15) and
            np.allclose(e[:3], 2.**(-float(e[3]))/1.2, rtol=1e-6, atol=0), "Wrong Gorge producer exposure")
    # Same extent, feedback, depth threshold and reactive scale as the validated primary TAA.
    # OpaqueSceneColorHistory disables sharpening and converts device depth to view depth.
    require(np.array_equal(f[:10], main[:10]) and f[10] == 0 and f[11] in (0, 1) and
            np.array_equal(f[16:20], [1, 1, 0, 0]) and np.array_equal(f[24:40].reshape(4, 4), np.eye(4)) and
            not f[40:].any(), "Wrong opaque refraction purpose or configuration")
    require(np.array_equal(f[12:14], main[12:14]) and (not f[11] or np.array_equal(f[14:16], main[14:16])),
            "Refraction jitter does not belong to this view")
    near, far = camera["nearPlane"], camera["farPlane"]
    require(0 < near < far and np.allclose(f[20:24], [far/(near-far), near*far/(near-far), -1, 0],
                                         rtol=2e-7, atol=0), "Wrong depth projection for Gorge")
    offsets = (0, 16, 32, 48, 64, 80, 96, 160, 176)
    return dict(data=data, sha256=digest(raw), historyEnabled=bool(f[11]), jitter=f[12:16].tolist(),
                projection=f[20:24].tolist(), exposure=exposure, exposureValues=e.tolist(),
                fields={k: digest(raw[offsets[i]:offsets[i+1]]) for i, k in enumerate(post.FIELDS)})


def decode(log, rows, camera):
    # post.read already validates every POST tile. Bind the new group to that exact
    # frame, after the last POST result and before the next POST constants.
    lines = iter(line for line in log.decode("utf-8-sig", "replace").splitlines()
                 if TAG in line or "RVX_POST_CONSTANTS" in line or "RVX_POST_RESULT" in line)
    grids = []
    for row in rows:
        def packet(pattern, stage=None):
            m = pattern.fullmatch(next(lines, ""))
            require(m and int(m[1]) == row["frameSequence"] and int(m[2]) == row["requestId"] and
                    (stage is None or int(m[3]) == stage), "Wrong post/refraction frame, request or order")
            return m

        record = packet(post.CONSTANTS)
        expect(row["postConstants"], data=record[3], exposure=record[4])
        for i, (name, _) in enumerate(post.LAYOUT):
            end = packet(post.RESULT, i)
            expect(row["post"][name], bytes=int(end[4]), plane=end[5], grid=end[6])
        bound = packet(CONSTANTS)
        row["midConstants"] = constants(bound[3], bound[4], row, camera)
        grid = {}
        planes = row["mid"] = {}
        for stage, (name, width) in enumerate(LAYOUT):
            raw = bytearray()
            for first in range(0, 3600, 180):
                block = packet(BLOCK, stage)
                require(int(block[4]) == first, "Missing or reordered refraction block")
                raw.extend(bytes.fromhex(block[5]))
            end = packet(RESULT, stage)
            require(int(end[4]) == width and len(raw) == 28800 and digest(raw) == end[6],
                    "Wrong refraction width or grid for " + name)
            planes[name] = dict(bytes=width, plane=checksum(end[5], name), grid=end[6])
            grid[name] = np.frombuffer(raw, dtype="<u8").reshape(45, 80)
        # With sharpening off, TAA.hlsl exports the same resolved RGB and sanitized alpha.
        row["refractionColorCopy"] = post.same_plane(planes[WRITES[0]], planes["refractionOutput"])
        # RiverSurface may modify the R8 mask after the opaque resolve consumed it.
        same = post.same_plane(planes[MASK], row["post"]["reactiveMask"])
        row["reactiveBeforeAfter"] = dict(planeExact=same, gridExact=planes[MASK]["grid"] == row["post"]["reactiveMask"]["grid"])
        grids.append(grid)
    require(rows and next(lines, None) is None, "Extra or missing refraction observation")
    return grids


def history(rows):
    require(tuple(r["tick"] for r in rows) == post.TICKS, "Wrong refraction window")
    for i, row in enumerate(rows):
        enabled = row["midConstants"]["historyEnabled"]
        info = row["midHistory"] = dict(fromTick=row["tick"]-1, enabled=enabled, observed=False, passed=None)
        # Exposure.hlsl copies committed.xy into candidate.yz. Compare raw float words,
        # independently of whether temporal color history was sampled. Never alias buffers.
        producer = row["midConstants"]["exposure"]
        candidate = row["postConstants"]["exposure"]
        exposure = row["producerExposure"] = dict(fromTick=row["tick"]-1, observed=i > 0, passed=None,
            producerXYMatchesCandidateYZ=producer[:16] == candidate[8:24], sameFrameValuesExact=producer == candidate)
        if not i:
            continue
        old = rows[i-1]
        expect(row, frameSequence=old["frameSequence"]+1, requestId=old["requestId"]+1)
        exposure["passed"] = producer == old["postConstants"]["exposure"]
        if enabled:
            checks = {dst: post.same_plane(old["mid"][src], row["mid"][dst])
                      for src, dst in zip(WRITES, PREVIOUS, strict=True)}
            checks["previousJitter"] = old["midConstants"]["jitter"][:2] == row["midConstants"]["jitter"][2:]
            info.update(observed=True, checks=checks, passed=all(checks.values()))


def validate_passes(passes):
    required = ("OpaqueSceneTemporalResolve", "OpaqueSceneColorPyramidBase", "SceneDepthSnapshotCopy", "RiverSurface")
    require([name for name in passes if name in required] == list(required), "Missing or reordered river passes")
    require(passes.index("SceneDepthSnapshotCopy")+1 == passes.index("RiverSurface"),
            "Snapshot does not immediately precede RiverSurface")


def read(prefix, i, ledger, host):
    state, maps, grids = post.read(prefix, i, ledger, host)
    validate_passes(state["passes"][6])
    log = scene.CAPTURES/state["run"]/(post.capture.SHOTS["window"]+"-deferred.log")
    middle = decode(checked_bytes(log, state["logSha256"]), state["frames"], host["camera"])
    history(state["frames"])
    return state, maps, [dict(a, **b) for a, b in zip(grids, middle, strict=True)]


def validate_digests(runs):
    # All eighteen byte fingerprints use the same extent and unsalted per-tile hashes.
    # Keep the eight signed RGB sum grids in their separate domain.
    post.validate_digests([dict(frames=[dict(post=dict(r["post"], **r["mid"]), linear=r["linear"])
                                       for r in run["frames"]]) for run in runs])


def delta_masks(frame, x, y, a, b, counts):
    masks = {"rgb8": counts > 0}
    for name in ("taaInput", "reactiveMask", *post.OUTPUTS, *post.PLANES):
        masks[name] = (a[name] != b[name]).any(axis=2) if name in post.PLANES else a[name] != b[name]
    for name in NAMES:
        masks[name], frame["planes"][name] = post.plane_delta(
            name, dict(post=x["mid"]), dict(post=y["mid"]), a[name], b[name])
    for name in NAMES:
        info = frame["planes"][name]
        mask = masks[name]
        info["overlap"] = {k: post.overlap(mask, masks[k]) for k in (*post.PLANES, MASK, "reactiveMask", *ROUTE)
                           if k != name}
        info["differentDisplayPixelsInChangedTiles"] = int(counts[mask].sum())
    for name in (*ROUTE[:-1], MASK, "reactiveMask"):
        # Preserve sparse locations for direct comparison without treating a sum as a pixel ID.
        touched = np.flatnonzero(masks[name])
        frame["planes"][name]["firstTilesXY"] = [[int(k % 80), int(k // 80)] for k in touched[:8]]


def enrich(frame, x, y, a, b, counts, matched_inputs):
    checks, planes = frame["checks"], frame["planes"]
    delta_masks(frame, x, y, a, b, counts)
    for group, names in GROUPS.items():
        checks[group] = all(planes[k]["planeExact"] for k in names)
    old, new = x["midConstants"], y["midConstants"]
    checks.update(refractionConstants=old["data"] == new["data"],
                  refractionExposure=old["exposure"] == new["exposure"],
                  refractionHistoryEnabled=old["historyEnabled"] and new["historyEnabled"],
                  refractionColorCopy=x["refractionColorCopy"] and y["refractionColorCopy"])
    links = [row["midHistory"] for row in (x, y)]
    require(x["tick"] == y["tick"] == frame["tick"] in post.TICKS, "Wrong refraction tick")
    exposures = [r["producerExposure"] for r in (x, y)]
    for evidence in exposures:
        expect(evidence, fromTick=x["tick"]-1, observed=x["tick"] != 898)
        if not evidence["observed"]:
            require(evidence["passed"] is None, "Cannot verify the producer before the window")
    checks["producerExposureCarry"] = all(e["producerXYMatchesCandidateYZ"] for e in exposures)
    if x["tick"] != 898:
        checks["producerExposureLink"] = all(e["passed"] is True for e in exposures)
    for r, link in zip((x, y), links, strict=True):
        enabled = r["midConstants"]["historyEnabled"]
        expect(link, fromTick=r["tick"]-1, enabled=enabled, observed=enabled and r["tick"] != 898)
        if not link["observed"]:
            require(link["passed"] is None, "An unobserved link cannot qualify")
    frame["refractionLinkObserved"] = all(link["observed"] for link in links)
    if x["tick"] != 898:
        checks["refractionLinks"] = all(link["passed"] is True for link in links)
    eight = all(planes[k]["planeExact"] for k in post.PLANES)
    # Compare current image taps separately from incoming history. These observations do
    # not include the color pyramid mips or a readback immediately after the river draw.
    changed = [k for k in ROUTE[:-1] if not planes[k]["planeExact"]]
    if not checks["rgb8"]:
        changed.append("rgb8")
    controls = ("matchedFrame", "sceneOrder", "originalPlan", "physicalWork", "adaptiveMap", "rawIrradiance",
                "heldOut", "unchangedIrradiance", "maskCounts", "constants", "exposure", "refractionConstants",
                "historyEnabled", "refractionHistoryEnabled", "refractionMask", "refractionExposure",
                "producerExposureCarry")
    same = matched_inputs and all(checks[k] for k in controls) and all(
        planes[k]["planeExact"] for k in ("deviceDepth", "velocity", "reactiveMask"))
    if x["tick"] != 898:
        same = same and checks["producerExposureLink"] and checks["refractionLinks"] and checks["historyLinks"]
    frame.update(eightLinearExact=eight, controlsExact=same,
                 changedRefractionConstants=[k for k in post.FIELDS if old["fields"][k] != new["fields"][k]],
                 changedPlanes=[k for k, v in planes.items() if not v["planeExact"]],
                 changedCurrentTaps=changed, firstChangedAfterEight=(changed[0] if changed and eight else None),
                 passed=all(checks.values()))


def compare(left, right):
    # The original comparison reads the registered PPMs and enforces every prior gate.
    pair = post.compare(left, right)
    a, _, ga = left
    b, _, gb = right
    for f, x, y, u, v in zip(pair["frames"], a["frames"], b["frames"], ga, gb, strict=True):
        counts = post.rgb_tiles(post.capture.audit.read_rgb(a, x), post.capture.audit.read_rgb(b, y), f)
        enrich(f, x, y, u, v, counts, not pair["inputDifferences"])
    pair["passed"] = pair["passed"] and all(f["passed"] for f in pair["frames"])
    return pair


def summarize(frames):
    same = [f for f in frames if f["eightLinearExact"]]
    current = [f for f in same if not f["planes"]["taaInput"]["planeExact"]]
    return dict(pairFrames=len(frames), eightLinearExact=len(same),
                controlsAndEightExact=sum(f["controlsExact"] for f in same),
                changedTaaInputWithEightExact=dict(
                    count=len(current), matchedControls=sum(f["controlsExact"] for f in current),
                    changedBeforeRiver=sum(not f["planes"]["beforeRiver"]["planeExact"] for f in current),
                    changedRefractionMask=sum(not f["planes"][MASK]["planeExact"] for f in current),
                    changedPresentationMask=sum(not f["planes"]["reactiveMask"]["planeExact"] for f in current),
                    changedRefractionOutput=sum(not f["planes"]["refractionOutput"]["planeExact"] for f in current),
                    changedPriorColor=sum(not f["planes"][PREVIOUS[0]]["planeExact"] for f in current
                                          if f["checks"]["refractionHistoryEnabled"]),
                    bothUpstreamTapsExact=sum(f["firstChangedAfterEight"] == "taaInput" for f in current)),
                firstChangedAfterEight={k: sum(f["firstChangedAfterEight"] == k for f in same) for k in ROUTE},
                allCurrentTapsExact=sum(not f["changedCurrentTaps"] for f in same),
                changedWithEightExact={k: sum(k in f["changedCurrentTaps"] for f in same) for k in ROUTE},
                changedPairFrames={k: sum(not f["planes"][k]["planeExact"] for f in frames)
                                   for k in frames[0]["planes"]},
                failedChecks={k: sum(not f["checks"][k] for f in frames if k in f["checks"])
                              for k in sorted({key for f in frames for key in f["checks"]})})


def collect(result):
    prefix = result["prefix"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix) and result["count"] == 6, "Expected six runs")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    host = post.capture.first.product(prefix, "vulkan", ledger)
    result.update(archiveSha256=host["archiveSha256"], executableSha256=host["executableSha256"])
    data = [read(prefix, i, ledger, host) for i in range(1, 7)]
    runs = result["observations"] = [item[0] for item in data]
    post.repeat.independent(runs)
    validate_digests(runs)
    pairs = result["comparisons"]
    for a, b in combinations(data, 2):
        pairs.append(compare(a, b))
    frames = [f for pair in pairs for f in pair["frames"]]
    require(len(pairs) == 15 and len(frames) == 45 and all(len(f["planes"]) == 26 for f in frames),
            "Missing refraction comparison")
    require(post.capture.first.product(prefix, "vulkan", ledger) == host, "Changed input archive")
    rows = [r for run in runs for r in run["frames"]]
    require(len(rows) == 18, "Incomplete history audit")
    exposures = [r["producerExposure"] for r in rows]
    result["producerExposure"] = dict(observedLinks=sum(e["observed"] for e in exposures),
        outsideWindow=sum(not e["observed"] for e in exposures),
        failedLinks=sum(e["passed"] is False for e in exposures),
        sameFrameValuesExact=sum(e["sameFrameValuesExact"] for e in exposures),
        failedCarry=sum(not e["producerXYMatchesCandidateYZ"] for e in exposures))
    result["reactiveBeforeAfterChangedFrames"] = sum(not r["reactiveBeforeAfter"]["planeExact"] for r in rows)
    for domain, keys in (("post", (*post.PREVIOUS, "previousJitter", "previousExposure")),
                         ("mid", (*PREVIOUS, "previousJitter"))):
        links = [r[domain+"History"] for r in rows if r[domain+"History"]["observed"]]
        result[domain+"History"] = dict(enabledFrames=sum(r[domain+"Constants"]["historyEnabled"] for r in rows),
            outsideWindow=sum(r["tick"] == 898 for r in rows), observedLinks=len(links),
            unobservedInsideWindow=12-len(links),
            mismatches={k: sum(not link["checks"][k] for link in links) for k in keys})
    result.update(**summarize(frames), evidenceComplete=True,
                  passed=all(p["passed"] for p in pairs) and result["producerExposure"]["observedLinks"] == 12 and
                         all(result[k]["observedLinks"] == 12 for k in ("postHistory", "midHistory")))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--count", required=True, type=int, choices=(6,))
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeRefractionRepeat.v1", prefix=args.prefix, count=args.count, backend="vulkan",
                  observations=[], comparisons=[], errors=[], diagnosticOnly=True, visualApproval=False,
                  performanceQualification=False, evidenceComplete=False, passed=False,
                  scope="Six launches share fifteen pair comparisons. First change describes current image taps "
                        "in pipeline order only. Incoming histories are separate. Tick 897 was not observed. "
                        "No individual pyramid mip or isolated river output was read back. Overlap cannot assign "
                        "cause. Linear grids are RGB sums and other grids fingerprint all bytes per 32x32 tile. "
                        "Only whole-plane hashes establish equality. RGB8 uses actual PPM pixels. The pre-river "
                        "reactive mask and prior producer exposure are read separately from the presentation mask "
                        "and current exposure candidate. Matched controls do not imply matched history. No timing.")
    with args.output.open("x", encoding="utf8") as stream:
        try:
            collect(result)
        except post.capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")
    print(result.get("firstChangedAfterEight", result["errors"]))
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

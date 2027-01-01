"""Audit DiffuseGI resolve bindings and candidate handoffs in six Vulkan Gorge launches."""
import argparse
from itertools import combinations
import json
from pathlib import Path
import re
import struct

import numpy as np

import gi_post_repeat as post
import gi_refraction_repeat as mid
from matrix import checked_bytes, checksum, digest, expect, parse, require
import scene_transport as scene


TAG = "RVX_GIH_"
PRE = post.linear.pairs.replay.PREFIX + TAG
CONSTANTS = re.compile(PRE + r"CONSTANTS frame=(\d+) request=(\d+) data=([0-9a-f]{352}) exposure=([0-9a-f]{96})"
                       r" candidateExposure=([0-9a-f]{96}) historyColor=([1-9][0-9]{0,19})"
                       r" historyDepth=([1-9][0-9]{0,19}) candidateColor=([1-9][0-9]{0,19})"
                       r" candidateDepth=([1-9][0-9]{0,19})")
BLOCK = re.compile(PRE + "TILES" + post.linear.IDS + r" first=(\d+) data=([0-9a-f]{2880})")
RESULT = re.compile(PRE + "RESULT" + post.linear.IDS + r" bytes=([148]) plane=([0-9a-f]{64}) grid=([0-9a-f]{64})")
CURRENT = ("giCurrentColor", "giCurrentDepth", "giVelocity", "giReactiveMask")
PRIOR = ("giHistoryColor", "giHistoryDepth")
WRITES = ("giCandidateColor", "giCandidateDepth")
OUTPUT = "giOutput"
NAMES = CURRENT + PRIOR + WRITES + (OUTPUT,)
LAYOUT = tuple(zip(NAMES, (8, 4, 4, 1, 8, 4, 8, 4, 8), strict=True))
ALL = (*post.PLANES, *dict(post.LAYOUT), *mid.NAMES, *NAMES)
LINKS = (*PRIOR, "historyColorId", "historyDepthId", "previousJitter", "previousDepthProjection", "previousExposure")
INPUT_SOURCES = ("deviceDepth", "velocity", "refractionMask")


def exposure_config():
    # CalculateRenderExposureSettingsHash appends one uint32 at a time. RainfallGorge
    # sets ManualEV100 and 1.15, with the remaining RenderExposureSettings defaults.
    words = struct.unpack("<10I", struct.pack("<I9f", 0, 1.15, 0, .50, .95, .18, -12, 24, 3, 1))
    value = 14695981039346656037
    for word in words:
        value = ((value ^ word) * 1099511628211) & ((1 << 64)-1)
    return value


def exposure_state(data, short):
    # Match post.constants and mid.constants and bind both independent short records.
    # Preserve uint words even if the bit pattern encodes a floating-point NaN.
    raw = bytes.fromhex(data)
    require(len(raw) == 48 and data[:32] == short, "Exposure state differs from validated 16-byte observation")
    scales = np.frombuffer(raw, "<f4", count=4)
    target, nonce, reserved, config, mode, valid = struct.unpack_from("<fQIQII", raw, 16)
    require(target == scales[3] == np.float32(1.15) and np.isfinite(scales).all() and
            np.allclose(scales[:3], 2.**(-target)/1.2, rtol=1e-6, atol=0) and nonce > 0 and
            reserved == 0 and config == exposure_config() and mode == 0 and valid == 1,
            "Invalid manual GI exposure state or configuration")
    # RVXExposureStateIsValid reads ExposureValues, TargetAndNonce.x and
    # StateMeta.zw. TAA uses scale and pre-exposure. Identity is checked separately.
    return dict(data=data, nonce=nonce, configuration=config, shaderFields=data[:40]+data[80:])


def bindings(header, row):
    producer = exposure_state(header[4], row["midConstants"]["exposure"])
    candidate = exposure_state(header[5], row["postConstants"]["exposure"])
    # SampleTemporalCapture.h copies the POST candidate identity into diffuseGI.
    # The producer's nonce comes from the preceding frame, unavailable at tick 898.
    expect(row["diffuseGI"], exposureStateContentHash=candidate["nonce"])
    require(producer["nonce"] != candidate["nonce"], "GI exposure candidate reused producer identity")
    ids = [int(header[i]) for i in range(6, 10)]
    require(len(set(ids)) == 4 and all(0 < n < 1 << 64 for n in ids), "Invalid or aliased GI history resources")
    row["giResourceIds"] = dict(zip((*PRIOR, *WRITES), ids, strict=True))
    row["giProducerExposure"] = producer
    row["giCandidateExposure"] = candidate


def motion(f, camera):
    # SelectDiffuseGIReprojection stores previous jittered VP * inverse(current jittered VP).
    # Remove the two projections to check for rigid motion. The individual VP matrices
    # are not captured here, so this cannot verify the exact trajectory independently.
    degrees = camera["verticalFieldOfViewDegrees"]
    require(0 < degrees < 180, "Invalid vertical FOV")
    fy = 1 / np.tan(np.radians(degrees) / 2)

    def projection(jitter, depth):
        p = np.zeros((4, 4))
        p[0, 0], p[1, 1] = fy*9/16, fy
        p[:2, 2] = jitter / [1280., 720.]
        p[2:, 2:] = depth.reshape(2, 2)
        return p

    clip = f[24:40].astype(np.float64).reshape(4, 4).T
    current = projection(f[12:14], f[20:24])
    previous = projection(f[14:16], f[40:44])
    relative = np.linalg.solve(previous, clip @ current)
    rotation = relative[:3, :3]
    # Float VP roundoff is amplified by depth unprojection. Allow small residuals
    # only in the geometry sanity check. Pair comparisons use all 176 original bytes.
    require(np.allclose(relative[3], [0, 0, 0, 1], atol=.003, rtol=0) and
            np.allclose(rotation.T @ rotation, np.eye(3), atol=1e-4, rtol=0) and
            np.linalg.det(rotation) > 0 and np.linalg.norm(relative[:3, 3]) > 0,
            "Invalid moving GI clip transform")
    return relative[:3, 3].tolist()


def constants(data, row, camera):
    raw = bytes.fromhex(data)
    f = np.frombuffer(raw, "<f4")
    primary = bytes.fromhex(row["postConstants"]["data"])
    producer = bytes.fromhex(row["midConstants"]["data"])
    require(len(f) == 44 and np.isfinite(f).all() and raw[:40] == primary[:40] and
            raw[48:64] == primary[48:64] and np.array_equal(f[10:12], [0, 1]) and
            np.array_equal(f[16:20], [1, 1, 1, 2]), "Wrong GI jitter, history, feedback or camera policy")
    # The fixed walkthrough frustum is independently validated by mid.constants.
    require(raw[80:96] == raw[160:176] == producer[80:96], "Wrong current or previous GI depth projection")
    offsets = (0, 16, 32, 48, 64, 80, 96, 160, 176)
    return dict(data=data, sha256=digest(raw), historyEnabled=True,
                mode="CameraMotion", translation=motion(f, camera), jitter=f[12:16].tolist(),
                fields={k: digest(raw[offsets[i]:offsets[i+1]]) for i, k in enumerate(post.FIELDS)})


def decode(log, rows, camera):
    # mid.read has already verified the POST, MID and LINEAR streams. Anchor this
    # stream between the final MID result and the next POST constants of this log.
    lines = iter(line for line in log.decode("utf-8-sig", "replace").splitlines()
                 if TAG in line or "RVX_MID_RESULT" in line or "RVX_POST_CONSTANTS" in line)
    grids = []
    for row in rows:
        def packet(pattern, stage=None):
            m = pattern.fullmatch(next(lines, ""))
            require(m and int(m[1]) == row["frameSequence"] and int(m[2]) == row["requestId"] and
                    (stage is None or int(m[3]) == stage), "Wrong GI frame, request or order")
            return m

        header = packet(post.CONSTANTS)
        expect(row["postConstants"], data=header[3], exposure=header[4])
        for stage, name in enumerate(mid.NAMES):
            result = packet(mid.RESULT, stage)
            expect(row["mid"][name], bytes=int(result[4]), plane=result[5], grid=result[6])
        header = packet(CONSTANTS)
        bindings(header, row)
        row["giConstants"] = constants(header[3], row, camera)
        planes = row["giResolve"] = {}
        grid = {}
        for stage, (name, width) in enumerate(LAYOUT):
            raw = bytearray()
            for first in range(0, 3600, 180):
                block = packet(BLOCK, stage)
                require(int(block[4]) == first, "Missing or repeated GI tile block")
                raw.extend(bytes.fromhex(block[5]))
            end = packet(RESULT, stage)
            require(int(end[4]) == width and len(raw) == 28800 and digest(raw) == end[6],
                    "Wrong GI width or tile digest for " + name)
            planes[name] = dict(bytes=width, plane=checksum(end[5], name), grid=end[6])
            grid[name] = np.frombuffer(raw, "<u8").reshape(45, 80)
        # These duplicate RGBA16F readbacks hash the same bytes, including alpha.
        # LINEAR uses RGB sums per tile and therefore has a different grid digest.
        for name, linear in ((CURRENT[0], "spatial2"), (OUTPUT, "temporal")):
            expect(row["linear"][linear], plane=planes[name]["plane"])
        # Current depth and motion are independently read back at presentation.
        # The GI and refraction solves use the same device-to-view depth conversion.
        row["giCrossChecks"] = dict(
            deviceDepth=post.same_plane(planes[CURRENT[1]], row["post"]["deviceDepth"]),
            velocity=post.same_plane(planes[CURRENT[2]], row["post"]["velocity"]),
            refractionMask=post.same_plane(planes[CURRENT[3]], row["mid"][mid.MASK]),
            refractionDepth=post.same_plane(planes[WRITES[1]], row["mid"][mid.WRITES[1]]))
        grids.append(grid)
    require(rows and next(lines, None) is None, "Extra or missing GI observation")
    return grids


def history(rows):
    require(tuple(r["tick"] for r in rows) == post.TICKS, "Wrong GI window")
    require(len({r["giCandidateExposure"]["nonce"] for r in rows}) == len(rows), "Repeated exposure candidate")
    for i, row in enumerate(rows):
        expect(row, requestId=i+1)
        expect(row["diffuseGI"], completed=True, frameSequence=row["frameSequence"], historySampled=True,
               historyCommitted=True, historyFrameSequence=row["frameSequence"])
        expect(row["giConstants"], historyEnabled=True)
        link = row["giHistory"] = dict(fromTick=row["tick"]-1, observed=i > 0, passed=None)
        if not i:
            continue
        old = rows[i-1]
        expect(row, frameSequence=old["frameSequence"]+1)
        checks = {dst: post.same_plane(old["giResolve"][src], row["giResolve"][dst])
                  for src, dst in zip(WRITES, PRIOR, strict=True)}
        a, b = old["giConstants"]["data"], row["giConstants"]["data"]
        checks.update(historyColorId=old["giResourceIds"][WRITES[0]] == row["giResourceIds"][PRIOR[0]],
                      historyDepthId=old["giResourceIds"][WRITES[1]] == row["giResourceIds"][PRIOR[1]],
                      previousJitter=a[96:112] == b[112:128],
                      previousDepthProjection=a[160:192] == b[320:352],
                      previousExposure=old["giCandidateExposure"]["data"] == row["giProducerExposure"]["data"])
        link.update(checks=checks, passed=all(checks.values()))


def read(prefix, i, ledger, host):
    state, maps, grids = mid.read(prefix, i, ledger, host)
    log = scene.CAPTURES/state["run"]/(post.capture.SHOTS["window"]+"-deferred.log")
    extra = decode(checked_bytes(log, state["logSha256"]), state["frames"], host["camera"])
    history(state["frames"])
    return state, maps, [dict(a, **b) for a, b in zip(grids, extra, strict=True)]


def validate_digests(runs):
    mid.validate_digests([dict(frames=[dict(r, mid=dict(r["mid"], **r["giResolve"])) for r in run["frames"]])
                          for run in runs])


def enrich(frame, x, y, a, b, matched):
    checks, planes = frame["checks"], frame["planes"]
    require(frame["tick"] == x["tick"] == y["tick"] in post.TICKS, "Mismatched GI tick")
    observed = frame["giLinkObserved"] = x["tick"] != 898
    for row in (x, y):
        link = row["giHistory"]
        expect(link, fromTick=row["tick"]-1, observed=observed)
        if observed:
            require(set(link["checks"]) == set(LINKS) and
                    all(type(v) is bool for v in link["checks"].values()), "Incomplete GI handoff")
            expect(link, passed=all(link["checks"].values()))
        else:
            require(link["passed"] is None and "checks" not in link, "Tick 897 was not observed")
    if observed:
        checks["giLinks"] = all(row["giHistory"]["passed"] for row in (x, y))
    masks = {}
    for name in NAMES:
        masks[name], planes[name] = post.plane_delta(
            name, dict(post=x["giResolve"]), dict(post=y["giResolve"]), a[name], b[name])
    for name, mask in masks.items():
        planes[name]["overlap"] = {k: post.overlap(mask, masks[k]) for k in (*WRITES, OUTPUT) if k != name}
        planes[name]["firstTilesXY"] = [[int(t % 80), int(t // 80)] for t in np.flatnonzero(mask)[:8]]
    old, new = x["giConstants"], y["giConstants"]
    checks.update(giConstants=old["data"] == new["data"],
                  giProducerExposure=x["giProducerExposure"]["data"] == y["giProducerExposure"]["data"],
                  giCandidateExposure=x["giCandidateExposure"]["data"] == y["giCandidateExposure"]["data"],
                  giShaderExposure=x["giProducerExposure"]["shaderFields"] == y["giProducerExposure"]["shaderFields"],
                  giCurrent=all(planes[k]["planeExact"] for k in CURRENT),
                  giPrior=all(planes[k]["planeExact"] for k in PRIOR),
                  giCandidates=all(planes[k]["planeExact"] for k in WRITES), giOutput=planes[OUTPUT]["planeExact"],
                  giInputSources=all(row["giCrossChecks"][k] for row in (x, y) for k in INPUT_SOURCES),
                  giCrossChecks=all(all(row["giCrossChecks"].values()) for row in (x, y)))
    shader = all(checks[k] for k in ("giConstants", "giShaderExposure", "giCurrent", "giPrior"))
    same = shader and checks["giProducerExposure"]
    controls = ("matchedFrame", "sceneOrder", "originalPlan", "physicalWork", "adaptiveMap", "rawIrradiance",
                "heldOut", "unchangedIrradiance", "maskCounts")
    work = matched and all(checks[k] for k in controls)
    # A separate input-only stratum requires independent source checks and both
    # predecessor links. Never select on this frame's candidate, output or RGB8.
    verified = checks["giInputSources"] and observed and checks["giLinks"]
    unknown = checks["giInputSources"] and not observed
    frame.update(giInputsExact=same, giInputsAndWorkExact=same and work,
                 giShaderInputsExact=shader, giShaderInputsAndWorkExact=shader and work,
                 giInputsAndWorkVerified=same and work and verified,
                 giShaderInputsAndWorkVerified=shader and work and verified,
                 giInputsAndWorkUnknownPredecessor=same and work and unknown,
                 giShaderInputsAndWorkUnknownPredecessor=shader and work and unknown,
                 changedGIConstants=[k for k in post.FIELDS if old["fields"][k] != new["fields"][k]],
                 changedPlanes=[k for k, v in planes.items() if not v["planeExact"]],
                 passed=frame["passed"] and all(checks.values()))


def compare(left, right):
    pair = mid.compare(left, right)
    a, _, ga = left
    b, _, gb = right
    for f, x, y, u, v in zip(pair["frames"], a["frames"], b["frames"], ga, gb, strict=True):
        enrich(f, x, y, u, v, not pair["inputDifferences"])
    pair["passed"] = pair["passed"] and all(f["passed"] for f in pair["frames"])
    return pair


def subset(frames):
    return dict(pairFrames=len(frames),
                changedPairFrames={k: sum(not f["planes"][k]["planeExact"] for f in frames) for k in ALL},
                changedWork=sum(not f["checks"]["physicalWork"] for f in frames),
                changedRGB8=sum(not f["checks"]["rgb8"] for f in frames),
                differentPixels=sum(f["differentPixels"] for f in frames))


def collect(result):
    prefix = result["prefix"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix) and result["count"] == 6, "Expected six launches")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    host = post.capture.first.product(prefix, "vulkan", ledger)
    result.update(archiveSha256=host["archiveSha256"], executableSha256=host["executableSha256"])
    data = [read(prefix, i, ledger, host) for i in range(1, 7)]
    runs = result["observations"] = [r[0] for r in data]
    post.repeat.independent(runs)
    validate_digests(runs)
    pairs = result["comparisons"]
    for a, b in combinations(data, 2):
        pair = compare(a, b)
        expect(pair, reference=a[0]["run"], trial=b[0]["run"])
        require(tuple(f["tick"] for f in pair["frames"]) == post.TICKS, "Wrong pair coverage")
        pairs.append(pair)
    frames = [f for pair in pairs for f in pair["frames"]]
    require(len(pairs) == 15 and len(frames) == 45 and all(set(f["planes"]) == set(ALL) for f in frames),
            "Incomplete GI comparison")
    require(post.capture.first.product(prefix, "vulkan", ledger) == host, "Changed archive")
    rows = [r for run in runs for r in run["frames"]]
    links = [r["giHistory"] for r in rows if r["giHistory"]["observed"]]
    require(len(rows) == 18 and len(links) == 12, "Incomplete GI handoff coverage")
    result["giHistory"] = dict(observedLinks=len(links), outsideWindow=len(rows)-len(links),
                               mismatches={k: sum(not link["checks"][k] for link in links) for k in LINKS})
    result["crossCheckMismatches"] = {k: sum(not r["giCrossChecks"][k] for r in rows)
                                      for k in rows[0]["giCrossChecks"]}
    for domain in ("postHistory", "midHistory", "producerExposure"):
        observed = [r[domain] for r in rows if r[domain]["observed"]]
        result[domain] = dict(observedLinks=len(observed), failedLinks=sum(not link["passed"] for link in observed))
    result["allFrames"] = subset(frames)
    for group in ("giInputsExact", "giInputsAndWorkExact", "giInputsAndWorkVerified", "giInputsAndWorkUnknownPredecessor",
                  "giShaderInputsExact", "giShaderInputsAndWorkExact", "giShaderInputsAndWorkVerified",
                  "giShaderInputsAndWorkUnknownPredecessor"):
        result[group] = subset([f for f in frames if f[group]])
    result["unobservedPredecessor"] = subset([f for f in frames if not f["giLinkObserved"]])
    result["currentExactPriorChanged"] = subset(
        [f for f in frames if f["checks"]["giCurrent"] and not f["checks"]["giPrior"]])
    result.update(**mid.summarize(frames), evidenceComplete=True,
                  passed=all(pair["passed"] for pair in pairs) and all(result[k]["observedLinks"] == 12
                         for k in ("midHistory", "postHistory", "producerExposure")))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--count", required=True, type=int, choices=(6,))
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeGIHistoryInputs.v1", prefix=args.prefix, count=args.count, backend="vulkan",
                  diagnosticOnly=True, visualApproval=False, performanceQualification=False, observations=[],
                  comparisons=[], evidenceComplete=False, passed=False, errors=[],
                  scope="Six independent launches of one archived implementation share 15 pairs. GI inputs compare "
                        "six GPU texture readbacks, 48 producer exposure bytes and 176 CPU-submitted constant bytes. "
                        "Strict comparisons include both full exposure states and their frame-specific nonces. "
                        "Shader subsets compare only the exposure words used by TAA and its validity check. "
                        "Verified subsets require matching sources and two observed predecessor links. Resource "
                        "IDs bind candidates to reads within a launch only. "
                        "The GPU constant buffer and original camera matrices were not read back. Only complete "
                        "plane hashes establish equality. GI history alpha holds a sample count while output alpha "
                        "comes from current color. Tile fingerprints and linear RGB sums may miss changes. "
                        "Tick 897 is outside the window. No per-pixel acceptance, causality or timing claims.")
    with args.output.open("x", encoding="utf8") as stream:
        try:
            collect(result)
        except post.capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")
    print(result.get("failedChecks", result["errors"]))
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

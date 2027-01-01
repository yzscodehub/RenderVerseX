"""Audit the private Vulkan camera velocity snapshot before object overlays on six Gorge launches."""
import argparse
from itertools import combinations
import json
from pathlib import Path
import re

import numpy as np

import gi_ao_repeat as ao
from matrix import checked_bytes, checksum, digest, expect, parse, require
import scene_transport as scene


TAG = "RVX_CAM_"
PRE = ao.linear.pairs.replay.PREFIX + TAG
FRAME = re.compile(PRE + r"FRAME frame=([1-9][0-9]*) data=([0-9a-f]{448})")
BLOCK = re.compile(PRE + "TILES" + ao.linear.IDS + r" first=(\d+) data=([0-9a-f]{2880})")
RESULT = re.compile(PRE + "RESULT" + ao.linear.IDS +
                    r" bytes=4 plane=([0-9a-f]{64}) grid=([0-9a-f]{64})")
SAMPLES = re.compile(PRE + r"SAMPLES frame=(\d+) request=(\d+) first=(\d+) data=([0-9a-f]{2880})")
STAGES = ("cameraVelocity", "cameraDepth")
CHAIN = ("CameraVelocityPass", "CameraVelocitySnapshotCopy", "ObjectVelocityPass")
FIELDS = ("inverseJitteredVP", "previousJitteredVP", "outputSizeAndInvSize", "velocityParams", "currentJitteredVP")
SAMPLE = np.dtype([("cameraDepth", "<f4"), ("cameraVelocity", "<f2", 2), ("velocity", "<f2", 2)])
SIZE = np.array([2560., 1440.])
TICKS = (898, 899, 900)


def passes(owners):
    chain = owners[4]
    require(all(chain.count(k) == 1 for k in CHAIN) and
            sum(names.count(CHAIN[1]) for names in owners.values()) == 1, "Missing or duplicated private velocity pass")
    start = chain.index(CHAIN[0])
    require(tuple(chain[start:start+3]) == CHAIN, "Snapshot must be between camera and object velocity")


def matrices(data):
    raw = bytes.fromhex(data)
    f = np.frombuffer(raw, "<f4")
    require(len(f) == 56 and np.isfinite(f).all(), "Malformed camera constants")
    require(np.array_equal(f[32:36], np.array([2560., 1440., 1/2560, 1/1440], "<f4")) and
            np.array_equal(f[36:40], np.array([1., 0., 1., 1e-6], "<f4")), "Wrong extent or velocity policy")
    vp, inv, old = [a.astype(np.float64).reshape(4, 4).T for a in (f[40:56], f[:16], f[16:32])]
    require(all(np.linalg.det(m) != 0 for m in (vp, inv, old)), "Singular camera transform")
    # Same consistency bounds as gi_cut_depth.pose for a float32 GLM inverse.
    # Check even the final VP, which has no observed successor. These bounds do
    # not replace the byte-exact GTAO, previous-matrix or inter-launch comparisons.
    exact = np.linalg.inv(vp)
    residual = float(np.max(np.abs(vp @ inv - np.eye(4))))
    require(residual <= .003 and np.allclose(inv, exact, rtol=.003, atol=.003),
            "Current VP and inverse disagree")
    offsets = (0, 64, 128, 144, 160, 224)
    return dict(data=data, bufferSha256=digest(raw[:160]), currentVPSha256=digest(raw[160:]),
                inverseResidualMax=residual, inverseMaxAbsError=float(np.max(np.abs(inv-exact))),
                fields={k: digest(raw[offsets[i]:offsets[i+1]]) for i, k in enumerate(FIELDS)})


def bind_constants(lines, rows):
    return _bind_constants(lines, rows, TICKS)


def _bind_constants(lines, rows, ticks):
    require(tuple(row["tick"] for row in rows) == ticks, "Wrong camera window")
    first = rows[0]["frameSequence"] - 1
    records = {}
    for line in lines:
        match = FRAME.fullmatch(line)
        require(match, "Malformed camera frame packet")
        number = int(match[1])
        require(0 < number <= first+len(ticks) and number not in records, "Duplicate or late camera frame")
        records[number] = match[2]
    require(first > 0 and all(first+i in records for i in range(len(ticks)+1)),
            "Missing camera frame including predecessor")
    previous = matrices(records[first])
    boundary = dict(frameSequence=first, tick=ticks[0]-1, constants=previous, earlierFrames=sum(k < first for k in records))
    for i, row in enumerate(rows, 1):
        expect(row, frameSequence=first+i, requestId=i)
        current = row["cameraConstants"] = matrices(records[first+i])
        # Both passes consume the same jittered inverse. No CPU matrix inversion is
        # used to claim bit equality or to synthesize an absent predecessor.
        cb = row["aoConstants"]
        require(cb["historyEnabled"] and current["fields"]["inverseJitteredVP"] ==
                cb["fields"]["inverseViewProjection"] and previous["fields"]["inverseJitteredVP"] ==
                cb["fields"]["previousInverseViewProjection"], "Camera and GTAO matrices disagree")
        require(current["fields"]["previousJitteredVP"] == previous["fields"]["currentJitteredVP"],
                "Previous camera matrix is not from the immediately preceding frame")
        previous = current
    return boundary


def coordinates(index):
    return [int(index % 80)*32+16, int(index // 80)*32+16]


def reference(data, depth):
    """Evaluate CameraVelocity.hlsl in float64 using the uploaded float32 inputs."""
    f = np.frombuffer(bytes.fromhex(data), "<f4").astype(np.float64)
    index = np.arange(3600)
    pixels = np.column_stack((index % 80, index // 80))*32 + 16.5
    uv = pixels*f[34:36]
    ndc = (uv-.5)*[2., -2.]
    clip = np.column_stack((ndc, depth, np.ones(len(depth))))
    # GLM matrices are column-major. For row-vector batches the raw reshape
    # already represents the transpose required by mul(matrix, column).
    world = clip @ f[:16].reshape(4, 4)
    world[:, :3] /= np.where(np.abs(world[:, 3:]) > 1e-6, world[:, 3:], 1.)
    world[:, 3] = 1.
    old = world @ f[16:32].reshape(4, 4)
    valid = (np.abs(depth.astype(np.float64)-f[38]) > f[39]) & (np.abs(old[:, 3]) > 1e-6)
    result = np.zeros_like(ndc)
    result[valid] = ndc[valid]-old[valid, :2]/old[valid, 3:]
    require(np.isfinite(result).all(), "Non-finite CPU velocity reference")
    return result


def errors(a, b):
    delta = np.abs(a.astype(np.float64)-b.astype(np.float64))
    pixel = delta*(SIZE*.5)
    worst = int(pixel.max(axis=1).argmax())
    return dict(meanAbsNDC=delta.mean(axis=0).tolist(), maxAbsNDC=delta.max(axis=0).tolist(),
                meanAbsPixels=pixel.mean(axis=0).tolist(), maxAbsPixels=pixel.max(axis=0).tolist(),
                maxL2Pixels=float(np.linalg.norm(pixel, axis=1).max()),
                worstPixel=coordinates(worst) if pixel.max() else None)


def compare_vectors(a, b):
    bits = (a.view("<u2") != b.view("<u2")).any(axis=1)
    values = (a != b).any(axis=1)
    zero_a, zero_b = np.all(a == 0, axis=1), np.all(b == 0, axis=1)
    witness = None
    if bits.any():
        i = int(bits.argmax())
        witness = dict(pixel=coordinates(i), bits=[a[i].view("<u2").tolist(), b[i].view("<u2").tolist()],
                       values=[a[i].tolist(), b[i].tolist()])
    return bits.reshape(45, 80), dict(bitDifferences=int(bits.sum()), valueDifferences=int(values.sum()),
        signedZeroOnly=int((bits & ~values).sum()), zeroToNonzero=int((zero_a & ~zero_b).sum()),
        nonzeroToZero=int((~zero_a & zero_b).sum()), changedNonzero=int((~zero_a & ~zero_b & values).sum()),
        firstBitDifference=witness, **errors(a, b))


def consistency(changed, a, b, same, label):
    require(not (changed & (a == b)).any() and (not same or np.array_equal(a, b)),
            "Sample, fingerprint or full plane disagrees for "+label)


def sample_stats(row, samples, grids):
    require(samples.shape == (3600,) and samples.dtype == SAMPLE, "Expected 3600 packed centre samples")
    z, camera, final = (samples[k] for k in SAMPLE.names)
    require(np.isfinite(z).all() and z.min() >= 0 and z.max() <= 1 and np.isfinite(camera).all() and
            np.isfinite(final).all(), "Invalid velocity or device depth sample")
    clear = np.abs(z-np.float32(1)) <= np.float32(1e-6)
    require((~clear).any() and not np.any(camera[clear] != 0), "Missing surface or nonzero clear-depth motion")
    moving = int(np.count_nonzero(~clear & np.any(camera != 0, axis=1)))
    require(moving > 0, "No nonzero Gorge camera motion on sampled surfaces")
    before, after = row["ao"]["cameraVelocity"], row["ao"]["velocity"]
    changed, stats = compare_vectors(camera, final)
    same = before["plane"] == after["plane"]
    consistency(changed, grids["cameraVelocity"], grids["velocity"], same, "object overlay")
    result = dict(sha256=digest(samples.tobytes()), count=len(z), clear=int(clear.sum()),
                  nonBackground=int((~clear).sum()), movingNonBackground=moving, cameraMotionObserved=moving > 0,
                  cameraZero=int(np.all(camera == 0, axis=1).sum()), finalZero=int(np.all(final == 0, axis=1).sum()),
                  overlay=dict(planeExact=same, changedTiles=int((grids["cameraVelocity"] != grids["velocity"]).sum()),
                               **stats), reference=errors(camera, reference(row["cameraConstants"]["data"], z)))
    for name in SAMPLE.names:
        result[name+"Sha256"] = digest(samples[name].tobytes())
    return result


def decode(log, rows, grids):
    return _decode(log, rows, grids, TICKS)


def decode_shift(log, rows, grids):
    """Five-frame diagnostic only. The ordinary reader remains fixed at three frames."""
    return _decode(log, rows, grids, (896, 897, *TICKS))


def _decode(log, rows, grids, ticks):
    constants, packets = [], []
    for line in log.decode("utf-8-sig", "replace").splitlines():
        if "RVX_CAM_FRAME" in line:
            constants.append(line)
        elif TAG in line or "RVX_AO_RESULT" in line:
            packets.append(line)
    boundary = _bind_constants(constants, rows, ticks)
    lines = iter(packets)
    output = []
    for row, grid in zip(rows, grids, strict=True):
        def packet(pattern, stage=None):
            m = pattern.fullmatch(next(lines, ""))
            require(m and int(m[1]) == row["frameSequence"] and int(m[2]) == row["requestId"] and
                    (stage is None or int(m[3]) == stage), "Wrong AO/camera frame, request, or stage")
            return m

        for stage, (name, _) in enumerate(ao.LAYOUT):
            end = packet(ao.RESULT, stage)
            expect(row["ao"][name], bytes=int(end[4]), plane=end[5], grid=end[6])
        for stage, name in enumerate(STAGES):
            raw = bytearray()
            for first in range(0, 3600, 180):
                block = packet(BLOCK, stage)
                require(int(block[4]) == first, "Missing or repeated camera block")
                raw.extend(bytes.fromhex(block[5]))
            end = packet(RESULT, stage)
            require(len(raw) == 28800 and digest(raw) == end[5], "Wrong camera grid digest")
            row["ao"][name] = dict(bytes=4, plane=checksum(end[4], name), grid=end[5])
            grid[name] = np.frombuffer(raw, "<u8").reshape(45, 80)
        raw = bytearray()
        for first in range(0, 3600, 120):
            block = packet(SAMPLES)
            require(int(block[3]) == first, "Wrong camera sample offset")
            raw.extend(bytes.fromhex(block[4]))
        samples = np.frombuffer(raw, SAMPLE)
        row["velocitySamples"] = sample_stats(row, samples, grid)
        same = row["ao"]["cameraDepth"]["plane"] == row["ao"]["deviceDepth"]["plane"]
        depth_changes = (grid["cameraDepth"] != grid["deviceDepth"])
        require(not same or not depth_changes.any(), "Equal depth observations with different grid")
        row["cameraDepthCopy"] = dict(planeExact=same, changedTiles=int(depth_changes.sum()))
        output.append(samples)
    require(next(lines, None) is None, "Extra camera observation")
    return boundary, output


def read(prefix, i, ledger, host):
    state, maps, grids = ao.read(prefix, i, ledger, host)
    passes(state["passes"])
    log = scene.CAPTURES/state["run"]/(ao.capture.SHOTS["window"]+"-deferred.log")
    state["predecessor"], samples = decode(checked_bytes(log, state["logSha256"]), state["frames"], grids)
    return (state, maps, grids), samples


def enrich(frame, x, y, a, b, left, right):
    checks = frame["checks"]
    masks = {}
    for k in STAGES:
        masks[k], frame["planes"][k] = ao.plane_delta(k, x, y, a[k], b[k])
        checks[k] = frame["planes"][k]["planeExact"]
    for k in ("velocity", "temporalVisibility", "deviceDepth"):
        masks[k] = a[k] != b[k]
    for k in STAGES:
        frame["planes"][k]["overlap"] = {name: ao.overlap(masks[k], mask)
                                         for name, mask in masks.items() if k != name}
    ca, cb = x["cameraConstants"], y["cameraConstants"]
    fields = [k for k in FIELDS if ca["fields"][k] != cb["fields"][k]]
    checks.update(cameraBuffer=ca["bufferSha256"] == cb["bufferSha256"],
                  currentJitteredVP=ca["currentVPSha256"] == cb["currentVPSha256"],
                  unchangedDepth=x["cameraDepthCopy"]["planeExact"] and y["cameraDepthCopy"]["planeExact"])
    depth = (left["cameraDepth"].view("<u4") != right["cameraDepth"].view("<u4")).reshape(45, 80)
    data = dict(cameraDepth=dict(bitDifferences=int(depth.sum()),
                maxAbsolute=float(np.abs(left["cameraDepth"].astype(np.float64)-right["cameraDepth"]).max())))
    changes = {"cameraDepth": depth}
    for k in ("cameraVelocity", "velocity"):
        changes[k], data[k] = compare_vectors(left[k], right[k])
    for k, mask in changes.items():
        consistency(mask, a[k], b[k], frame["planes"][k]["planeExact"], k)
        checks[k+"Samples"] = not mask.any()
    data["sampleOverlap"] = ao.overlap(changes["cameraVelocity"], changes["velocity"])
    data["tileOverlap"] = ao.overlap(masks["cameraVelocity"], masks["velocity"])
    same_inputs = checks["cameraBuffer"] and checks["currentJitteredVP"] and checks["cameraDepth"]
    frame.update(changedCameraConstants=fields, velocitySampleChanges=data, cameraInputsExact=same_inputs,
                 changedPlanes=[k for k, v in frame["planes"].items() if not v["planeExact"]],
                 passed=all(checks.values()))


def compare(left, right):
    (first, samples), (second, others) = left, right
    pair = ao.compare(first, second)
    a, _, ga = first
    b, _, gb = second
    pair["previousViewAt897Exact"] = a["predecessor"]["constants"]["data"] == b["predecessor"]["constants"]["data"]
    for f, x, y, u, v, l, r in zip(pair["frames"], a["frames"], b["frames"], ga, gb, samples, others, strict=True):
        enrich(f, x, y, u, v, l, r)
    pair["passed"] = pair["passed"] and pair["previousViewAt897Exact"] and all(f["passed"] for f in pair["frames"])
    return pair


def summary(frames):
    return dict(pairFrames=len(frames),
                cameraChangedWithSameInputs=sum(f["cameraInputsExact"] and not f["checks"]["cameraVelocity"]
                                                for f in frames),
                finalChangedWithSameCamera=sum(f["checks"]["cameraVelocity"] and not f["planes"]["velocity"]["planeExact"]
                                               for f in frames),
                cameraChangedFinalMatched=sum(not f["checks"]["cameraVelocity"] and f["planes"]["velocity"]["planeExact"]
                                              for f in frames),
                changedPairFrames={k: sum(not f["planes"][k]["planeExact"] for f in frames)
                                   for k in frames[0]["planes"]},
                failedChecks={k: sum(not f["checks"][k] for f in frames if k in f["checks"])
                              for k in sorted({name for f in frames for name in f["checks"]})})


def collect(result):
    prefix = result["prefix"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix) and result["count"] == 6, "Expected six runs")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    host = ao.capture.first.product(prefix, "vulkan", ledger)
    result.update(archiveSha256=host["archiveSha256"], executableSha256=host["executableSha256"])
    data = [read(prefix, i, ledger, host) for i in range(1, 7)]
    runs = result["observations"] = [item[0][0] for item in data]
    ao.repeat.independent(runs)
    ao.validate_digests(runs)
    seen = {}
    for run in runs:
        for row in run["frames"]:
            for k in SAMPLE.names:
                key = row["ao"][k]["plane"]
                signature = row["velocitySamples"][k+"Sha256"]
                require(seen.setdefault(key, signature) == signature, "Equal planes with inconsistent centre samples")
    pairs = result["comparisons"]
    for a, b in combinations(data, 2):
        pairs.append(compare(a, b))
    frames = [f for pair in pairs for f in pair["frames"]]
    require(len(pairs) == 15 and len(frames) == 45 and all(len(f["planes"]) == 21 for f in frames),
            "Incomplete velocity comparisons")
    require(ao.capture.first.product(prefix, "vulkan", ledger) == host, "Archive changed during comparisons")
    rows = [row for run in runs for row in run["frames"]]
    links = [row["aoHistory"] for row in rows if row["aoHistory"]["observed"]]
    require(len(rows) == 18 and len(links) == 12, "Wrong AO history window")
    result["history"] = dict(observedLinks=len(links), outsideWindow=len(rows)-len(links),
        enabledFrames=sum(row["aoConstants"]["historyEnabled"] for row in rows),
        cameraMotionObservedFrames=sum(row["velocitySamples"]["cameraMotionObserved"] for row in rows),
        depthCopies=sum(all(row["aoDepthCopy"].values()) for row in rows),
        cameraDepthMatches=sum(row["cameraDepthCopy"]["planeExact"] for row in rows),
        mismatches={k: sum(not link["checks"][k] for link in links) for k in ao.PREVIOUS})
    result.update(**summary(frames), evidenceComplete=True, passed=all(p["passed"] for p in pairs))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--count", required=True, type=int, choices=(6,))
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeVelocityRepeat.v1", prefix=args.prefix, count=args.count, backend="vulkan",
                  observations=[], comparisons=[], errors=[], passed=False, evidenceComplete=False, diagnosticOnly=True,
                  visualApproval=False, performanceQualification=False,
                  scope="Private snapshot between camera and object draws. Six launches share fifteen pairs. "
                        "Only the camera constants are observed at the predecessor of tick 898. No AO image link "
                        "is inferred there. Full plane SHA-256 decides equality. Samples cover one point per 32x32 "
                        "tile (1/1024 of pixels). Unobserved pixels have no numeric velocity estimate. "
                        "Vector deltas use NDC and equivalent pixel units. Float64 shader reconstruction "
                        "from actual float32 constants is diagnostic only. A changed velocity after object draws "
                        "does not establish the cause. No timings or uninstrumented-path equivalence.")
    with args.output.open("x", encoding="utf8") as stream:
        try:
            collect(result)
        except (*ao.capture.first.BAD_EVIDENCE, np.linalg.LinAlgError) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")
    print(result.get("failedChecks", result["errors"]))
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

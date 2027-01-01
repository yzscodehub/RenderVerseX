"""Bounded reader and static cross-frame reuse model for the G4 demand capture."""
from collections import Counter, defaultdict
import math
import struct

import numpy as np

HEADER = struct.Struct("<7Q")
IDENTITY = struct.Struct("<16Q")
GPU_HEADER = struct.Struct("<16I")
FILE_MAGIC = 0x3154524434585652
SHADER_MAGIC = 0x31443447
CAPACITY = 65536
STRIDE = 112
EMPTY_TEXTURE = 0xffffffff
STAGE = {1: "closest", 2: "any", 3: "ignoredAny"}
IDENTITY_NAMES = ("frame", "tick", "sceneRevision", "surfaceGeneration", "graph", "recordingGeneration",
                  "recordEpoch", "rtPrepare", "structureHash", "resourceRevision", "exposureStateHash",
                  "seed", "width", "height", "sequenceStamp", "configurationRevision")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def mix32(value):
    value = ((value ^ (value >> 16)) * 0x7feb352d) & 0xffffffff
    value = ((value ^ (value >> 15)) * 0x846ca68b) & 0xffffffff
    return value ^ (value >> 16)


def selected(instance, primitive, bucket):
    return (mix32(mix32(instance) ^ mix32(primitive ^ 0x9e3779b9) ^
                  mix32(bucket ^ 0x76151f25)) & 2047) == 0


def parse(blob, *, inactive=False):
    require(len(blob) >= HEADER.size + IDENTITY.size + GPU_HEADER.size, "Truncated demand capture")
    magic, header_bytes, stride, capacity, instance_count, texture_count, token_count = HEADER.unpack_from(blob)
    require((magic, header_bytes, stride, capacity) == (FILE_MAGIC, 64, STRIDE, CAPACITY) and
            0 < instance_count <= 16384 and texture_count <= 256 and 0 < token_count <= 3,
            "Unknown demand capture header")
    identity = dict(zip(IDENTITY_NAMES, IDENTITY.unpack_from(blob, HEADER.size), strict=True))
    require(identity["frame"] and identity["tick"] in range(117, 122) and
            (identity["width"], identity["height"]) == (2560, 1440) and
            all(identity[name] for name in ("sceneRevision", "surfaceGeneration", "graph", "recordingGeneration",
                                            "rtPrepare", "structureHash", "resourceRevision", "exposureStateHash",
                                            "recordEpoch", "configurationRevision")) and
            identity["sequenceStamp"] == (identity["tick"] ^ ((identity["seed"] * 0x9e3779b9) & 0xffffffff)),
            "Invalid demand frame identity")
    offset = HEADER.size + IDENTITY.size
    size = 16*token_count + 208*instance_count + 24*texture_count
    require(len(blob) >= offset + size + GPU_HEADER.size, "Truncated demand tables")
    tokens = list(struct.iter_unpack("<2Q", blob[offset:offset+16*token_count]))
    require(all(q < 3 and 0 < value < 2**64-1 for q, value in tokens) and
            len({q for q, _ in tokens}) == token_count, "Bad native completion token")
    offset += 16*token_count
    instances = list(struct.iter_unpack("<26Q", blob[offset:offset+208*instance_count]))
    require(all(row[1] and row[2] and row[4] and row[5] and row[6] and
                max(row[10:]) < 2**32 for row in instances) and
            len({(r[4], r[3]) for r in instances}) == instance_count, "Bad frozen instance table")
    if instances:
        transforms = np.array([r[10:] for r in instances], dtype="<u4").view("<f4")
        require(np.isfinite(transforms).all(), "Nonfinite frozen transform")
    offset += 208*instance_count
    textures = list(struct.iter_unpack("<3Q", blob[offset:offset+24*texture_count]))
    require(all(all(r) for r in textures) and len({r[0] for r in textures}) == texture_count, "Bad texture table")
    offset += 24*texture_count
    counters = GPU_HEADER.unpack_from(blob, offset)
    marker, selected_count, overflow, echo = counters[12:]
    require(marker == SHADER_MAGIC and echo == identity["sequenceStamp"], "Stale or absent GPU demand stamp")
    require(0 <= counters[2] <= counters[0] and not counters[1] and not counters[4], "Invalid source transport")
    require(overflow == max(0, selected_count-CAPACITY) and
            len(blob) == offset+64+min(selected_count,CAPACITY)*STRIDE, "Truncated or inconsistent demand tail")
    require(overflow == 0 and ((selected_count == 0) if inactive else (selected_count > 0)),
            f"Demand capture missing records or overflowed ({overflow})")
    data = np.frombuffer(blob, dtype="<u4", count=selected_count*28, offset=offset+64).reshape(-1, 28)
    floats = data.view("<f4")
    for i, row in enumerate(data):
        instance, primitive, stage, pixel, flags, transmission, _, _, image, width, height, sampler = map(int, row[:12])
        require(instance < instance_count and stage in STAGE and transmission < 2 and
                (pixel & 0xffff) < identity["width"] and pixel >> 16 < identity["height"],
                "Bad demand row identity")
        require(flags == instances[instance][8] and (stage != 3 or bool(flags & 1)) and
                bool(flags & 8) == (image != EMPTY_TEXTURE), "Bad material or alpha classification")
        bary = floats[i, 6:8]
        require(np.isfinite(bary).all() and np.all(bary >= -1.e-6) and bary.sum() < 1.000002,
                "Bad triangle barycentrics")
        x, y = np.minimum((np.clip(bary, 0, 1)*64).astype(int), 63)
        bucket = int(row[27])
        require(bucket == int(x | (y << 8)) and selected(instance, primitive, bucket), "Wrong sampling membership")
        require(np.isfinite(floats[i, 16:27]).all() and
                abs(float(np.linalg.norm(floats[i, 24:27])) - 1.0) < .005, "Bad sampled material/normal")
        if image == EMPTY_TEXTURE:
            require(not row[9:20].any(), "Unexpected taps for a factor-only material")
            continue
        require(image < texture_count and 0 < width <= 1048576 and 0 < height <= 1048576 and sampler <= 31 and
                np.max(row[12:14]) < width and np.max(row[14:16]) < height and
                np.all(floats[i, 16:18] >= 0) and np.all(floats[i, 16:18] < 1),
                "Out-of-bounds texture taps or weights")
        if sampler & 4:
            require(row[12] == row[13] and row[14] == row[15] and not row[16:18].any(), "Bad nearest footprint")
    return dict(identity=identity, tokens=tokens, instances=instances, textures=textures,
                gpuCounters=list(counters), rows=data)


def adjacent(left, right, captured_frame, seed):
    a, b = left["identity"], right["identity"]
    require(b["frame"] == captured_frame and a["frame"]+1 == b["frame"] and a["tick"]+1 == b["tick"] and
            a["seed"] == b["seed"] == seed, "Missing capture frame or its immediately preceding frame")
    stable = ("sceneRevision", "surfaceGeneration", "structureHash", "resourceRevision", "width", "height",
              "configurationRevision")
    require(all(a[k] == b[k] for k in stable) and left["instances"] == right["instances"] and
            left["textures"] == right["textures"], "Changed receiver, material or texture identity")
    require({q for q, _ in left["tokens"]} == {q for q, _ in right["tokens"]} and
            all(value > dict(left["tokens"])[q] for q, value in right["tokens"]),
            "Non-increasing GPU completion")


def key(row, kind):
    if kind == "cell":
        return int(row[0]), int(row[1]), int(row[27])
    if kind == "triangle":
        return int(row[0]), int(row[1])
    if row[8] == EMPTY_TEXTURE:
        return None
    if kind == "footprint":
        return tuple(map(int, row[8:16]))
    if kind == "exact":
        return tuple(map(int, row[8:18]))
    raise ValueError("Unknown demand key")


def model(left, right, left_indices, right_indices, kind):
    def profiles(rows, selection):
        return Counter(k for i in selection if (k := key(rows[i], kind)) is not None)

    a = profiles(left, left_indices)
    b = profiles(right, right_indices)
    requests = sum(b.values())
    previous_hits = sum(b[k] for k in b.keys() & a.keys())
    return dict(queries=requests, distinct=len(b), uniqueInBoth=len(b.keys() & a.keys()),
                duplicateFraction=(requests-len(b))/requests if requests else None,
                earlierFrameCoverage=previous_hits/requests if requests else None)


def accuracy(left, right, left_indices, right_indices, kind):
    # The earlier frame is the training split. Average the values observed
    # at that key. Keep only test events whose key existed in the earlier
    # frame. A miss is expected to use direct shading.
    table = defaultdict(list)
    samples_left, samples_right = left.view("<f4"), right.view("<f4")
    for i in left_indices:
        index = key(left[i], kind)
        if index is not None:
            table[index].append(samples_left[i, 20:27])
    representatives = {index: np.mean(values, axis=0, dtype=np.float64) for index, values in table.items()}
    errors, normals = [], []
    for i in right_indices:
        value = representatives.get(key(right[i], kind))
        if value is None:
            continue
        target = samples_right[i, 20:27]
        errors.append(np.max(np.abs(value[:4]-target[:4])))
        length = np.linalg.norm(value[4:])
        ratio = (np.dot(value[4:], target[4:]) / (length * np.linalg.norm(target[4:]))) if length > 0 else -1.0
        normals.append(math.degrees(math.acos(min(1.0, max(-1.0, ratio)))))

    def distribution(data):
        return dict(mean=float(np.mean(data, dtype=np.float64)), p95=float(np.quantile(data, .95)), max=float(max(data)))

    return dict(matches=len(errors), sampledValueLInf=distribution(errors) if errors else None,
                worldNormalDegrees=distribution(normals) if normals else None)


def summarize(left, right):
    a, b = left["rows"], right["rows"]
    def subsets(rows):
        opaque = (rows[:, 2] == 1) & ((rows[:, 4] & 3) == 0) & (rows[:, 5] == 0)
        return dict(opaque=np.flatnonzero(opaque),
                    materialOnly=np.flatnonzero(opaque & (rows[:, 8] == EMPTY_TEXTURE)),
                    texturedOpaque=np.flatnonzero(opaque & (rows[:, 8] != EMPTY_TEXTURE)),
                    maskedClosest=np.flatnonzero((rows[:, 2] == 1) & ((rows[:, 4] & 1) != 0)),
                    transmissiveClosest=np.flatnonzero((rows[:, 2] == 1) & (rows[:, 5] == 1)),
                    anyHit=np.flatnonzero(rows[:, 2] == 2), rejectedAnyHit=np.flatnonzero(rows[:, 2] == 3))
    first, second = subsets(a), subsets(b)
    require(len(second["opaque"]) and len(first["opaque"]), "No sampled opaque closest-hit cohort")
    result = {}
    for cohort in first:
        rows_first, rows_second = first[cohort], second[cohort]
        result[cohort] = dict(earlier=len(rows_first), later=len(rows_second), curves={
            kind: model(a, b, rows_first, rows_second, kind) for kind in ("triangle", "cell", "footprint", "exact")})
    holdout = {kind: accuracy(a, b, first["texturedOpaque"], second["texturedOpaque"], kind)
               for kind in ("cell", "footprint", "exact")}
    exact = holdout["exact"]["sampledValueLInf"]
    if exact is not None:
        require(exact["max"] < 1.e-6, "Exact texture sampling key hid a different value")
    return dict(cohorts=result, texturedOpaqueHoldout=holdout)

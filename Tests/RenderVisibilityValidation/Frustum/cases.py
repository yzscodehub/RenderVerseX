"""Reference cases for conservative frustum culling with binary32 inputs."""
from collections import Counter
from itertools import product
import math
import random
import struct


def f32(x):
    return struct.unpack("<f", struct.pack("<f", x))[0]


def vector(v):
    return tuple(map(f32, v))


def expected(planes, lo, hi):
    """Exact maxima for these binary32 fixtures, with a one-sided FP32 guard band."""
    if not all(math.isfinite(x) for x in lo + hi) or any(a > b for a, b in zip(lo, hi)):
        return 3
    uncertain = False
    for p in planes:
        if not all(map(math.isfinite, p)) or not any(p[:3]):
            continue
        # Independent eight-corner reference, not the engine's center/extent formula.
        best = max(math.fsum([p[3], *(v * n for v, n in zip(corner, p))])
                   for corner in product(*zip(lo, hi)))
        magnitude = abs(p[3]) + sum(abs(p[i]) * max(abs(lo[i]), abs(hi[i])) for i in range(3))
        if best < -64 * 2**-23 * magnitude:
            return 0
        if best < 0:
            uncertain = True
    return None if uncertain else 1


def cases():
    groups = []
    rng = random.Random(17012027)
    zeros = (0., 0., 0., 0.)
    x = (1., 0., 0., 0.)
    inf = math.inf

    def box(a, b, force=0):
        return ((a, 0., 0.), (b, 0., 0.), force)

    def emit(name, planes, boxes, flags=1, camera=zeros):
        planes = list(map(vector, planes))
        planes += [zeros] * (6 - len(planes))
        payload = bytearray()
        cpu, gpu = [], []
        for low, high, force in boxes:
            lo, hi = vector(low), vector(high)
            result = expected(planes, lo, hi) if flags & 1 else 1
            if result is None:
                continue
            cpu.append(result)
            if result == 3:
                force = 1
                sphere = zeros
            else:
                center = vector((a + b) / 2 for a, b in zip(lo, hi))
                radius = f32(math.hypot(*[(b - a) / 2 for a, b in zip(lo, hi)]))
                sphere = (*center, radius)
            keep = bool(force or result)
            if not force and keep and flags & 2 and camera[3] > 0:
                keep = math.dist(center, camera[:3]) - radius <= camera[3]
            gpu.append(int(keep))
            payload.extend(struct.pack("<12fI", *lo, 0, *hi, 0, *sphere, force))
        assert 0 < len(cpu) <= 4096 and len(planes) == 6
        header = struct.pack("<24fI4fI", *(v for p in planes for v in p),
                             flags, *camera, len(cpu))
        groups.append((name, header + payload, cpu, gpu))

    emit("contact", [(1, 0, 0, 16777218)], [
        box(-16777220, -16777218), box(-16777218, -16777218), box(-16780000, -16779000)])
    for axis in range(3):
        for sign in (1, -1):
            for exponent in (10, 19, 27, 40):
                k = 2.**(exponent - 23)
                plane = [0., 0., 0., 2.**exponent + k]
                plane[axis] = sign
                entries = []
                for step in (0, 2, 8, 16, 1024, 65536):
                    pt = -sign * (plane[3] + step * k)
                    ext = -sign * (plane[3] + (step+1) * k)
                    lo, hi = [-1.0]*3, [1.0]*3
                    lo[axis], hi[axis] = sorted((pt, ext))
                    entries.append((lo, hi, 0))
                emit("axes", [plane], entries)
    for exp in (-112, -78, -41, -23, -20, -13, 0, 18, 65, 95, 116):
        s = 2.**exp
        emit("scale-small" if exp <= -20 else "scale-large" if exp >= 65 else "scale-mid",
             [(s, -2*s, 3*s, -s)], [box(1, 1), box(-0.25, 0.25), box(2, 3),
                                        ((-3, 2, -3), (-2, 3, -2), 0),
                                        ((-3, -2, -1), (2, 3, 5), 0)])
    for w in (float("nan"), -inf, inf):
        for p in ((0, 0, 0, -1), (1, 0, 0, w), (w, 1, 0, -50)):
            emit("bad-plane", [p, x], [box(0, 1), box(-5, -4), box(3, 4)])
    emit("invalid", [x], [box(2, 1), box(float("nan"), 0), box(-inf, -1),
                          box(-1, inf), box(-2, -1, 1), box(-8, -7)])
    emit("switches", [x], [box(-9, -8), box(1, 1), box(-6, -6, 1)], 0)
    emit("switches", [x], [box(-4, -3), box(4, 6), box(5, 5), box(7, 8),
                             box(12, 13, 1)], 3, (0., 0., 0., 5.))
    planes = [(1, 0, 0, 1), (-1, 0, 0, 1), (0, 1, 0, 1),
              (0, -1, 0, 1), (0, 0, 1, 0), (0, 0, -1, 1)]
    for depth in (planes[4:], list(reversed(planes[4:])), [zeros, planes[5]]):
        entries = [((0, 0, z), (0, 0, z), 0) for z in (0, 1, -0.01, 1.01)]
        for _ in range(513):
            lo = tuple(rng.uniform(-2.5, 1.8) for i in range(3))
            entries.append((lo, tuple(a + rng.uniform(0, 1.2) for a in lo), 0))
        emit("clip", planes[:4]+depth, entries)
    emit("micro", [x], [box(-2.**-n, -2.**-n) for n in (10, 20, 33, 50, 86, 110)]
         + [box(-2.**-73, 0), box(0, 2.**-80)])
    for sign in (1, -1):
        emit("overflow", [(-sign, 0, 0, 0)], [box(*sorted((2e38*sign, 3e38*sign))),
             box(*sorted((-2e38*sign, -3e38*sign))), box(-2e38, 2e38)])
        emit("overflow", [(-sign, 0, 0, 3e38)],
             [box(*sorted((1e38*sign, 3e38*sign))), box(*sorted((3.25e38*sign, 3.32e38*sign)))])
    for exponent in (12, 24, 48, 80, 112):
        k = 2.**exponent
        # Positive and negative terms cancel. A one-unit contribution must not disappear.
        for n in ((1, 1, -1, -1), (1, -1, 1, -1), (-1, 1, 1, -1)):
            positive = list(n[:3]).index(1)
            other = next(i for i in range(3) if n[i] == 1 and i != positive)
            v = [k]*3
            v[other] = 1.
            emit("cancellation", [n], [(v, v, 0), ([-k]*3, [-k]*3, 0), ([k]*3, [k]*3, 0)])
    for _ in range(10):
        p = vector(rng.uniform(-2., 2.) for _ in range(4))
        boxes = []
        for j in range(311):
            c = [rng.uniform(-3, 3) for i in range(3)]
            e = [rng.uniform(0, 0.85) for i in range(3)]
            boxes.append(([a-b for a,b in zip(c,e)], [a+b for a,b in zip(c,e)], 0))
        emit("oblique", [p], boxes)
    return groups


def write(path):
    groups = cases()
    path.write_bytes(struct.pack("<I", len(groups)) + b"".join(g[1] for g in groups))
    return groups


def count_errors(groups, path, gpu=False):
    data = path.read_bytes()
    expected_words = (2 if gpu else 1) * sum(len(g[2]) for g in groups)
    if len(data) != expected_words*4:
        raise ValueError("incomplete readback")
    outputs = iter(struct.unpack(f"<{expected_words}I", data))
    errors = {}
    for name, _, cpu, device in groups:
        for lane in (["legacy", "resident"] if gpu else ["cpu"]):
            entry = errors.setdefault(lane, {}).setdefault(name, Counter())
            for want in (device if gpu else cpu):
                got = next(outputs)
                entry["cases"] += 1
                if got != want:
                    entry["wrong"] += 1
                    entry["falseNegative" if want & 1 and not got & 1 else
                          "falsePositive" if got & 1 and not want & 1 else "diagnostic"] += 1
    return errors

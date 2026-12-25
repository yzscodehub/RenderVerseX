"""Evaluate near-wall probe placement in the authored room's ceiling patch.

This is a geometric reference, with noiseless Lambertian wall energy, fixed
downward receiver normals and an optional black divider spanning the room.
Visibility is known exactly. No GPU workload or distance-moment filter is modeled.
"""
import argparse
from functools import lru_cache
import hashlib
import json
import math
from pathlib import Path


# Metres. Calibration and coordinate conventions are in ArchitectureReview/C6D2.md.
ROOM = (5.122004985809326, 2.8790009021759033, 3.632798910140991)
WALL_Z = -ROOM[2]
LIGHT_Y = 2.32
LIGHT_Z = -3.45
RANGE = 0.34
INSET = 0.02
# Mean radiance over the clear 12 cm square from the independent G1 integration.
CLEAR_MEAN = {1.05: 0.06145120715759429, 2.05: 0.010376912944234519}
ORIGINAL = (None, 0.96, 1.023, 1.077, 1.14)
EXTRA = (0.987, 1.006, 1.032, 1.064, 1.094, 1.119)
SPACINGS = (0.5, 0.25, 0.125)
MODES = ("plain", "sameSide", "nearWall")
ASSETS = {
    "living_room_extended.gltf": "0af39302b1ce098b6dc67a47b9b225c3ad4a03d552f3ddb6fdced6665d56925a",
    "living_room.bin": "13365708f56b59b2e255070ae392af43df7d15c032da6ffd04bde7750c6e0c7c",
}


@lru_cache(maxsize=None)
def quadrature(order):
    """Gauss-Legendre nodes and weights over [-1,1]."""
    nodes = []
    for i in range(1, order + 1):
        x = math.cos(math.pi * (i - 0.25) / (order + 0.5))
        for _ in range(20):
            previous, value = 1.0, x
            for k in range(2, order + 1):
                previous, value = value, ((2*k - 1)*x*value - (k - 1)*previous) / k
            derivative = order * (x*value - previous) / (x*x - 1)
            if abs(value / derivative) < 1e-15:
                break
            x -= value / derivative
        else:
            raise ArithmeticError("Quadrature failed to converge")
        nodes.append((x, 2 / ((1 - x*x) * derivative**2)))
    return tuple(nodes)


def wall_samples(lamp, plane, order):
    # Integrate only the part of the wall's illuminated disk on the lamp side.
    # x = lamp + r sin(theta), y = lightY + v r cos(theta).
    gap = LIGHT_Z - WALL_Z
    radius = math.sqrt(RANGE**2 - gap**2)
    lo, hi = -math.pi / 2, math.pi / 2
    if plane is not None:
        cut = math.asin(max(-1, min(1, (plane - lamp) / radius)))
        if lamp < plane:
            hi = cut
        else:
            lo = cut
    flux = 20 * 0.1 * 0.578596 / math.pi**2
    for u, wu in quadrature(order):
        theta = (lo + hi + u * (hi - lo)) / 2
        dx = radius * math.sin(theta)
        span = radius * math.cos(theta)
        for v, wv in quadrature(order):
            dy = v * span
            distance2 = dx*dx + dy*dy + gap*gap
            attenuation = max(0, 1 - distance2 / RANGE**2)**2
            power = flux * attenuation * gap / distance2**1.5
            yield lamp + dx, LIGHT_Y + dy, power * wu * wv * (hi - lo) * span**2 / 2


def same_side(x, other, plane):
    return plane is None or (x < plane) == (other < plane)


def radiance(x, y, z, lamp, plane, samples):
    if not same_side(x, lamp, plane):
        return 0.0
    h = z - WALL_Z
    return h * sum(power * (y - py) / ((x - px)**2 + (y - py)**2 + h*h)**2
                   for px, py, power in samples)


def lattice(coord, start, size, spacing):
    step = size / math.ceil(size / spacing)
    u = (coord - start) / step - 0.5
    i = math.floor(u)
    if i < 0 or i + 1 >= math.ceil(size / spacing):
        raise ValueError("Receiver outside the interior probe grid")
    return [(start + step*(i + 0.5), 1 - (u - i)), (start + step*(i + 1.5), u - i)]


def support(x, plane, spacing, mode):
    """Use the regular cell away from the divider and never extrapolate."""
    pair = lattice(x, 0, ROOM[0], spacing)
    if mode not in MODES or x == plane:
        raise ValueError("Undefined filter or receiver on divider")
    if mode == "plain" or all(same_side(p, x, plane) for p, _ in pair):
        return pair
    site, = [p for p, _ in pair if same_side(p, x, plane)]
    if mode == "sameSide":
        return [(site, 1)]
    added = plane + (INSET if x > plane else -INSET)
    lo, hi = sorted((site, added))
    if x <= lo:
        return [(lo, 1)]
    if x >= hi:
        return [(hi, 1)]
    t = (x - lo) / (hi - lo)
    return [(lo, 1 - t), (hi, t)]


def evaluate(lamp, plane, order):
    samples = tuple(wall_samples(lamp, plane, order))
    cells = [(1.05 + i*0.0075, -3.03 + j*0.0075) for i in range(-8, 9) for j in range(-8, 9)]
    truth = [radiance(x, ROOM[1], z, lamp, plane, samples) for x, z in cells]
    if plane is None:
        weights = [1] + [4, 2]*7 + [4, 1]
        mean = sum(wx*wz*truth[i*17+j] for i, wx in enumerate(weights)
                   for j, wz in enumerate(weights)) / 48**2
        if abs(mean - CLEAR_MEAN[lamp]) > 2e-7:
            raise ValueError("Clear-room reference mismatch")

    @lru_cache(maxsize=None)
    def probe(px, pz):
        return radiance(px, ROOM[1] - INSET, pz, lamp, plane, samples)

    results = []
    for spacing in SPACINGS:
        for mode in MODES:
            lit, dark = [], []
            for (x, z), exact in zip(cells, truth):
                estimate = sum(wx*wz*probe(px, pz)
                               for px, wx in support(x, plane, spacing, mode)
                               for pz, wz in lattice(z, WALL_Z, ROOM[2], spacing))
                if exact > 0:
                    lit.append(abs(estimate / exact - 1))
                else:
                    dark.append(estimate / CLEAR_MEAN[lamp])
            results.append(dict(spacing=spacing, mode=mode, lit=len(lit), shadow=len(dark),
                                maxLitRelativeError=max(lit, default=None),
                                maxLeakOverClearMean=max(dark, default=None)))
    return results


def study():
    root = Path(__file__).resolve().parents[3] / "assets/models/grey-white-room"
    for filename, expected in ASSETS.items():
        if hashlib.sha256((root / filename).read_bytes()).hexdigest() != expected:
            raise ValueError(f"Recheck room calibration for {filename}")
    cases = []
    for lamp in CLEAR_MEAN:
        for plane in ORIGINAL + EXTRA:
            coarse, fine = (evaluate(lamp, plane, n) for n in (24, 48))
            drift = max(abs((a[k] or 0) - (b[k] or 0)) for a, b in zip(coarse, fine)
                        for k in ("maxLitRelativeError", "maxLeakOverClearMean"))
            if drift >= 1e-5:
                raise ValueError(f"Unstable diagnostic for {lamp}, {plane}")
            cases.append(dict(lampX=lamp, planeX=plane, extra=plane in EXTRA,
                              maxMetricDrift=drift, results=fine))
    return dict(schema="RVX.CeilingProbeStudy.v1", assets=ASSETS, samplesPerCase=289, cases=cases)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    result = json.dumps(study(), indent=2, allow_nan=False)
    if args.output:
        with args.output.open("x", encoding="utf8") as handle:
            handle.write(result + "\n")
    else:
        print(result)

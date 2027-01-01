"""Check real probe anchor motion and replay first-direction strata on an ideal plane."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import adaptive_capture as capture
import adaptive_map as tiles
from matrix import checked_bytes, parse, require
from station_repeat import independent


SHOTS = ("hero-room", "hero-bistro")
SALT = 0x51ed270b
# Aligned prefixes in samples, including the 2, 4 and 8 frame windows at four lanes.
PREFIXES = {2: (2, 1), 4: (2, 2), 8: (4, 2), 16: (4, 4), 32: (8, 4), 256: (16, 16)}


def rotation(ids, phases):
    """SceneGIProbePlan8: the first candidate wins all ties on an ideal plane."""
    return (phases ^ tiles.mix(ids ^ ((phases >> 6) * np.uint32(0x9e3779b9)))) & 63


def motion(words, phases):
    require(words.shape == (3, tiles.TILES, 8) and words.dtype == np.uint32, "Incomplete probe window")
    support = (words[:, :, 2] >> 6) & 127
    anchors = words[:, :, 2] & 63
    first = rotation(np.arange(tiles.TILES, dtype=np.uint32), np.asarray(phases, dtype=np.uint32)[:, None])
    # RVXGridCandidate flips bits 2 and 5, even when support is partial.
    require(np.all((support == 0) | (((anchors ^ first) & 0x1b) == 0)), "Anchor outside candidate set")
    active = (support > 0).all(axis=0)
    full = (support == 64).all(axis=0)
    require(full.any(), "No continuously full probe")
    a, b, c = anchors
    distinct = (a != b) & (b != c) & (c != a)
    blocks = full.reshape(tiles.HEIGHT//32, 4, tiles.WIDTH//32, 4).all(axis=(1, 3))
    return dict(activeAll=int(active.sum()), fullAll=int(full.sum()), full32x32All=int(blocks.sum()),
                threeAnchors=int((active & distinct).sum()), threeAnchorsFull=int((full & distinct).sum()),
                gatheredPixels=support.sum(axis=1).tolist(), activePerFrame=(support > 0).sum(axis=1).tolist())


def sobol_bins(phases):
    """High four bits of each coordinate before the digital shift. No floating point bins."""
    seq = (phases[..., None] * np.uint32(4) + np.arange(4, dtype=np.uint32)).reshape(*phases.shape[:-1], -1)
    u = sum(((seq >> i) & 1) << (3-i) for i in range(4))
    v = np.zeros_like(seq)
    direction = 0x80000000
    for i in range(32):
        v ^= ((seq >> i) & 1) * (direction >> 28)
        direction ^= direction >> 1
    return u, v


def fold(phases):
    return phases ^ ((phases >> 3) & 7)


def nested(phases, key):
    """Swap each of the low three bits using the original higher prefix."""
    return (phases ^ (tiles.mix((phases >> 1) ^ key) & 1) ^
            (tiles.mix((phases >> 2) ^ key) & 2) ^ (tiles.mix((phases >> 3) ^ key) & 4))


def occupancy(x, y, width, height):
    """Count distinct coarse angular bins in every disjoint aligned window."""
    n = width*height
    cells = ((x // (16//width))*height + y // (16//height)).reshape(-1, n)
    indices = np.arange(len(cells))[:, None]*n + cells
    counts = np.bincount(indices.ravel(), minlength=cells.size).reshape(-1, n)
    return (counts > 0).sum(axis=1)


def replay(seed, arm, count=tiles.TILES):
    """One 64-tick aligned block, four lanes per phase, one 8x8 probe per tile."""
    require(arm in ("anchor", "fixed", "folded", "nested"), "Unknown direction sampler")
    phases = np.array([tiles.replay.sampling_phase(t, seed) for t in range(64, 128)], dtype=np.uint32)
    u, v = sobol_bins(fold(phases) if arm == "folded" else phases)
    stats = []
    prefixes = {n: np.zeros(n+1, dtype=np.int64) for n in PREFIXES}
    for start in range(0, count, 1024):
        ids = np.arange(start, min(start+1024, count), dtype=np.uint32)[:, None]
        a = rotation(ids, phases)
        if arm == "anchor":
            pixel = ((ids % (tiles.WIDTH//8))*8 + (a & 7) +
                     ((ids // (tiles.WIDTH//8))*8 + (a >> 3))*tiles.WIDTH)
            key = tiles.mix(pixel)
        else:
            key = tiles.mix(ids ^ SALT)
        if arm == "nested":
            u, v = sobol_bins(nested(phases, key))
        # DiffuseGITransport: the hashed key gets a separate digital shift per axis.
        dx, dy = tiles.mix(key) >> 28, tiles.mix(key ^ 0xa511e9b3) >> 28
        if arm == "anchor":
            dx, dy = np.repeat(dx, 4, axis=1), np.repeat(dy, 4, axis=1)
        x, y = u ^ dx, v ^ dy
        # Only fixed and folded share a common direction order across all tiles.
        common = arm in ("fixed", "folded")
        for n, (width, height) in PREFIXES.items():
            # A fixed digital shift only permutes the bins in each aligned window.
            occupied = occupancy(x[:1] if common else x, y[:1] if common else y, width, height)
            prefixes[n] += np.bincount(occupied, minlength=n+1) * (len(ids) if common else 1)
        window = (x < 2) & (y < 2)
        # Folding changes which geometry is coupled to the third radial bit.
        parity = np.repeat(a, 4, axis=1)
        coupled = (x < 2) & ((parity & 1) == 0)
        checker = (x < 2) & (((parity ^ (parity >> 3)) & 1) == 0)
        stats.append(np.stack([window.sum(1), coupled.sum(1), checker.sum(1)], axis=1))
    hits, correlated, checker_hits = np.concatenate(stats).T

    def summarize(values):
        return dict(mean=float(values.mean()), std=float(values.std()), missed=int((values == 0).sum()),
                    minimum=int(values.min()), maximum=int(values.max()))

    windows = {}
    for n, counts in prefixes.items():
        require(counts.sum()*n == count*256, "Missing aligned windows")
        windows[str(n)] = dict(grid=list(PREFIXES[n]), windows=int(counts.sum()),
                               full=int(counts[n]), meanOccupied=float(np.average(np.arange(n+1), weights=counts)))
    return dict(occupied=summarize(np.repeat(np.arange(257), prefixes[256])), alignedSamples=windows,
                window=summarize(hits), coupled=summarize(correlated), checker=summarize(checker_hits))


def compare(seed, count=tiles.TILES):
    old, fixed, candidate, swaps = (replay(seed, arm, count) for arm in ("anchor", "fixed", "folded", "nested"))
    checks = dict(stratified=fixed["occupied"]["minimum"] == 256 > old["occupied"]["mean"],
                  window=fixed["window"]["minimum"] == fixed["window"]["maximum"] == 4 and
                         old["window"]["std"] > 0,
                  counterexample=fixed["coupled"]["std"] > old["coupled"]["std"],
                  foldedWindow=candidate["window"] == fixed["window"],
                  foldedAligned=candidate["alignedSamples"] == fixed["alignedSamples"] and
                                all(w["full"] == w["windows"] for w in candidate["alignedSamples"].values()),
                  evenXRecovered=candidate["coupled"]["minimum"] == candidate["coupled"]["maximum"] == 16,
                  checkerCounterexample=fixed["checker"]["minimum"] == fixed["checker"]["maximum"] == 16 and
                                        candidate["checker"]["minimum"] == 0 and candidate["checker"]["maximum"] == 32,
                  nestedAligned=swaps["alignedSamples"] == fixed["alignedSamples"],
                  nestedWindow=swaps["window"] == fixed["window"],
                  nestedEvenX=swaps["coupled"]["std"] < fixed["coupled"]["std"] and
                              swaps["coupled"]["missed"] < fixed["coupled"]["missed"],
                  nestedChecker=swaps["checker"]["std"] < candidate["checker"]["std"] and
                                swaps["checker"]["missed"] < candidate["checker"]["missed"])
    return dict(tiles=count, anchorKey=old, fixedKey=fixed, foldedKey=candidate, nestedKey=swaps,
                checks=checks, passed=all(checks.values()))


def collect(result):
    prefix = result["prefix"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid prefix")
    ledger = parse(checked_bytes(capture.scene.ROOT/"feature_list.json"))
    product = capture.first.product(prefix, "dx12", ledger)
    result.update(archiveSha256=product["archiveSha256"], executableSha256=product["executableSha256"])
    shots = result["shots"]
    for shot in SHOTS:
        run = f"{prefix}-{shot}-{capture.OBSERVE}-dx12"
        state, raw = capture.capture(run, "dx12", shot, capture.OBSERVE, ledger, product)
        seed, rows = state["deterministicSeed"], state["frames"]
        words = np.stack(tiles.bind(raw, rows, "observe", seed))
        frames = [dict(tick=r["tick"], frame=r["frameSequence"], phase=r["adaptiveResult"]["seed"],
                       plan=r["adaptiveResult"]["plan"], map=r["adaptiveResult"]["map"]) for r in rows]
        summary = motion(words, [f["phase"] for f in frames])
        shots[shot] = dict(frames=frames, motion=summary, **{k: state[k] for k in
                           ("run", "studySha256", "launchSha256", "logSha256", "deterministicSeed")})
    independent(list(shots.values()))
    require(capture.first.product(prefix, "dx12", ledger) == product, "Changed archive")
    for shot in shots.values():
        shot["idealPlane"] = compare(shot["deterministicSeed"])
    result["evidenceComplete"] = True
    result["passed"] = all(s["idealPlane"]["passed"] for s in shots.values())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.ProbeStrata.v1", prefix=args.prefix, backend="dx12", shots={}, errors=[],
                  evidenceComplete=False, passed=False, diagnosticOnly=True, visualApproval=False,
                  performanceQualification=False, fixedKey="RVXGridHash(tileId ^ 0x51ed270bu)",
                  foldedPhase="phase ^ ((phase >> 3u) & 7u)",
                  nestedPhase="phase ^ (RVXGridHash((phase >> 1) ^ key) & 1) ^ "
                              "(RVXGridHash((phase >> 2) ^ key) & 2) ^ (RVXGridHash((phase >> 3) ^ key) & 4)",
                  scope="Only motion uses real Observe plans. Simulation uses effect ticks 64..127, uint32 "
                        "4*phase+lane, constant normal and full support. Aligned windows count samples "
                        "in equal-probability cosine bins. Window u,v < 1/8 expects 4 hits. At u < 1/8, "
                        "even anchor x (coupled) or even x XOR y (checker) each expect 16 under independence. "
                        "Nested swaps are compared to the failing arm of each counterexample. "
                        "They preserve higher phase bits and cannot ensure joint independence. Only the primary "
                        "direction and its reconstruction use the changed key or phase. Anchor phases "
                        "stay original. No fallback, later bounce, visibility weighting, "
                        "history or rendered quality is simulated.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    if not result["passed"]:
        print(result["errors"] or "Failed ideal-plane checks")
        raise SystemExit(1)


if __name__ == "__main__":
    main()

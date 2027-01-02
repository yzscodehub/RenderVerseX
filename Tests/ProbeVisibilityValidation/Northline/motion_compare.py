"""Replay paired G2.9.2 motion captures with the exact arrival and visibility evidence."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

from analyze import stats
from coverage_audit import capture
from coverage_compare import check_fallback, flags, image_delta, require_matched
from coverage_metrics import compare_quality
from coverage_projection import ACCEPTED, CACHED
from motion_audit import HOLDS, MOVING
from motion_suite import ARMS
from run import MOTION_HOME, digest


def disocclusion(reference, candidate):
    """Compare against the last frame with exactly the same jitter, never an adjacent phase."""
    previous = {}
    exposed, first = 0, None
    for tick, (view, px) in enumerate(zip(candidate["view"], candidate["pixels"], strict=True), 1):
        key = view.tobytes()
        visible = (flags(px) & ACCEPTED) != 0
        if key in previous:
            prior_tick, prior = previous[key]
            assert tick-prior_tick == 8
            if tick > 72:
                new = visible & ~prior
                if new.any():
                    if first is None:
                        first = tick
                    assert not (flags(px)[new] & CACHED).any(), "old field applied on a newly exposed receiver"
                    assert np.array_equal(reference["pixels"][tick-1, new, 12:16], px[new, 12:16])
                    exposed += int(new.sum())
        previous[key] = tick, visible
    assert exposed > 0
    return dict(firstRevealedTick=first, revealedPixelTicks=exposed)


def cost(shots):
    ms = np.stack([s["ms"] for s in shots])
    words = np.stack([s["words"] for s in shots])
    batches = (words[:, :, 17] != 0).sum(1)
    assert (batches == batches[0]).all()
    return dict(all=stats(ms.ravel()), changing=stats(ms[:, MOVING].ravel()),
                perRunMean=ms.mean(1).tolist(), fieldBatches=int(batches[0]),
                fieldPrimary=int(words[:, :, 40].sum()), rays=int(words[:, :, 0].sum()),
                traceMs=float(np.mean([s["info"]["traceMs"]["mean"] for s in shots])),
                reductionMs=float(np.mean([s["info"]["reduceMs"]["mean"] for s in shots])),
                compositeMs=float(np.mean([s["info"]["compositeMs"]["mean"] for s in shots])))


def check_pair(reference, candidate):
    assert reference["info"]["cook"] == candidate["info"]["cook"]
    exact = check_fallback(reference, candidate)
    assert reference["info"]["witnesses"] == candidate["info"]["witnesses"]
    assert (reference["info"]["visibility"]["blocked_by_tick"] ==
            candidate["info"]["visibility"]["blocked_by_tick"])
    return dict(exact=exact, image=image_delta(reference, candidate),
                **disocclusion(reference, candidate))


def compare_panel(prefix, panel):
    runs = {}
    high = []
    layout = "uniform" if panel == "floor" else "wide"
    for arm in ("reference", "cache", "settled"):
        runs[arm] = [
            capture(f"{prefix}-{panel}-{arm}-{seed}", panel, arm, seed, layout=layout, motion=True)
            for seed, _ in ARMS
        ]
        print(panel, arm, "verified", len(runs[arm]), "captures", flush=True)
    if panel == "seam":
        high = [capture(f"{prefix}-seam-high-{seed}", panel, "reference", seed,
                        layout=layout, motion=True, spp=512) for seed, _ in ARMS]
        assert len({x["info"]["cook"] for x in high}) == 1
    all_runs = sum(runs.values(), [])
    assert len({x["info"]["cook"] for x in all_runs}) == 1
    assert len({x["info"]["host"] for x in all_runs + high}) == 1
    results = {}
    for arm in ("cache", "settled"):
        pairs = list(zip(runs["reference"], runs[arm], strict=True))
        validation = [check_pair(a, b) for a, b in pairs]
        quality = compare_quality(panel, pairs, lit_phases=HOLDS)
        high_quality = None
        if high:
            high_pairs = list(zip(high, runs[arm], strict=True))
            for a, b in high_pairs:
                require_matched(a, b)
            high_quality = compare_quality(panel, high_pairs, lit_phases=HOLDS)
        ready = [r["info"]["ready"] for r in runs[arm]]
        results[arm] = dict(validation=validation, quality=quality, highQuality=high_quality, ready=ready,
                            exactFallback=sum(item["exact"] for item in validation),
                            qualified=quality["passed"] and (not high_quality or high_quality["passed"]))
    # Counts partition the script into two 24-frame movements, two holds
    # and the restored initial pose. No full-frame FPS claim is implied.
    timing = {name: cost(items) for name, items in runs.items()}
    assert timing["cache"]["fieldBatches"] == 70 and timing["settled"]["fieldBatches"] == 24
    delays = np.array(results["settled"]["ready"]) - np.array(results["cache"]["ready"])
    assert (delays[:, 0] == 0).all() and (delays[:, 1:] <= 1).all(), "excess recovery latency"
    saved = 1. - timing["settled"]["all"]["mean"]/timing["cache"]["all"]["mean"]
    faster = all(a < b for a, b in zip(timing["settled"]["perRunMean"],
                                        timing["cache"]["perRunMean"], strict=True))
    qualified = results["settled"]["qualified"] and faster
    return dict(arms=results, timing=timing, saving=saved, allPairedFaster=faster, qualified=qualified,
                extraReadyTicks=delays.tolist(), captures=[x["info"] for x in all_runs+high])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("output")
    args = parser.parse_args()
    if not __debug__ or not all(re.fullmatch("[a-z0-9-]+", x) for x in (args.prefix, args.output)):
        raise ValueError("Use assertions and local tags")
    destination = MOTION_HOME/(args.output+".json")
    if destination.exists():
        raise FileExistsError(destination)
    inputs = {p.name: digest(p) for p in Path(__file__).resolve().parent.glob("*.py")}
    panels = {name: compare_panel(args.prefix, name) for name in ("floor", "seam")}
    records = [item for study in panels.values() for item in study["captures"]]
    assert len({item["name"] for item in records}) == 28
    assert len({item["host"] for item in records}) == 1
    assert inputs == {p.name: digest(p) for p in Path(__file__).resolve().parent.glob("*.py")}
    verdict = all(p["qualified"] for p in panels.values())
    result = dict(schema="RVX.BayMotion.Results.v1", prefix=args.prefix, panels=panels, passed=verdict,
                  scripts=inputs, runs=len(records), ticks=120*len(records))
    text = json.dumps(result, ensure_ascii=False, allow_nan=False, indent=2)
    with destination.open("x", encoding="utf8", newline="\n") as out:
        out.write(text+"\n")
    print("Verified", len(records), "captures. Settled policy qualified", verdict)
    if not verdict:
        raise SystemExit("The candidate did not qualify. See the complete retained measurements.")


if __name__ == "__main__":
    main()

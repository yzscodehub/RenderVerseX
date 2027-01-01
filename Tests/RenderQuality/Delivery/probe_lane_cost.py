"""Model ordered SceneGI fallback assignments from archived 2K Observe masks."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import adaptive_capture as control
from adaptive_capture import BASE, OBSERVE
import adaptive_map
from matrix import checked_bytes, checksum, digest, expect, parse, require
import scene_transport as scene
import station_repeat


GROUPS = (1, 2, 4, 8)
LAYOUTS = ((32, 1), (8, 4))
LANES = 32
STEPS = 16


def counts_and_pixels(masks):
    """Read the low word first and enumerate individual set bits in tile, bit order."""
    require(masks.ndim == 2 and masks.dtype == np.dtype("<u8") and masks.size and
            masks.shape[0] % 4 == 0 and masks.shape[1] % 8 == 0 and masks.size * 64 < 2**31,
            "Expected complete aligned rows of uint64 masks")
    octets = np.ascontiguousarray(masks).reshape(-1, 1).view(np.uint8)
    counts = adaptive_map.POPCOUNT[octets].sum(axis=1, dtype=np.int32).reshape(masks.shape)
    pixels = np.flatnonzero(np.unpackbits(octets, bitorder="little")).astype(np.int32)
    require(len(pixels) == counts.sum(), "Set bit enumeration disagrees with popcounts")
    return counts, pixels


def assign(counts, pixels, cells):
    """Map each set bit to its unique (dispatch index, iteration) and check the inverse."""
    require(cells in GROUPS, "Unsupported horizontal cell count")
    rows, columns = counts.shape
    require(columns % cells == 0 and np.all((counts >= 0) & (counts <= 64)) and
            np.all((pixels >= 0) & (pixels < counts.size*64)) and np.all(pixels[1:] > pixels[:-1]) and
            np.array_equal(np.bincount(pixels//64, minlength=counts.size), counts.ravel()),
            "Expected unique ordered targets matching every tile count")
    width = 4*cells
    # Group boundaries never cross a row. Each selected bit has an absolute
    # index in the concatenation of the group's masks in ascending tile order.
    totals = counts.reshape(-1, cells).sum(axis=1, dtype=np.int32)
    starts = np.cumsum(totals, dtype=np.int32) - totals
    group = pixels // (64*cells)
    rank = np.arange(len(pixels), dtype=np.int32) - starts[group]
    require(np.all((rank >= 0) & (rank < totals[group])), "Wrong group prefix")
    step, lane = np.divmod(rank, width)
    owner = group*width + lane
    require(np.all((step < STEPS) & (owner // (columns*4) == pixels // (columns*64))),
            "Lane escaped its dispatch row or exceeded sixteen directions")
    # Scatter the actual tile/bit IDs, then read back in group, iteration,
    # lane order. A collision, a hole or a different target fails the replay.
    schedule = np.full((len(totals)*width, STEPS), -1, dtype=np.int32)
    schedule[owner, step] = pixels
    replay = schedule.reshape(-1, width, STEPS).transpose(0, 2, 1)
    require(np.array_equal(replay[replay >= 0], pixels), "Missing, repeated or reordered fallback target")
    loads = (schedule >= 0).sum(axis=1, dtype=np.int32)
    expected = (totals[:, None] + width - 1 - np.arange(width, dtype=np.int32)) // width
    require(np.array_equal(loads.reshape(-1, width), expected) and loads.sum() == len(pixels),
            "Per-lane assignment disagrees with the quotient and remainder")
    return loads.reshape(rows, columns*4)


def rounds(loads, layout):
    """Aligned logical rectangles only, independent of hardware scheduling."""
    x, y = layout
    height, width = loads.shape
    require(layout in LAYOUTS and width % x == height % y == 0, "Incomplete logical layout")
    return loads.reshape(height//y, y, width//x, x).max(axis=(1, 3)).ravel()


def metrics(values, useful, baseline):
    total, original = int(values.sum()), int(baseline.sum())
    slots = LANES*total
    require(0 <= useful <= slots and values.shape == baseline.shape, "Unbalanced direction slots")
    return dict(groups=int(values.size), rounds=total, usefulSlots=useful, issuedSlots=slots,
                idleSlots=slots-useful, fillFraction=useful/slots if slots else None,
                roundsSaved=original-total, idleSlotsSaved=LANES*(original-total),
                roundReduction=(original-total)/original if original else None,
                groupsImproved=int((values < baseline).sum()), groupsWorse=int((values > baseline).sum()),
                maximum=int(values.max()), p95=int(np.percentile(values, 95, method="higher")),
                roundsHistogram=np.bincount(values, minlength=STEPS+2).tolist())


def model(masks, active):
    """One frame or vertically concatenated aligned frames. Probes keep their four original lanes."""
    counts, pixels = counts_and_pixels(masks)
    require(active.shape == masks.shape and active.dtype == np.bool_ and not np.any(active & (counts > 60)),
            "Each active probe needs at least four non-fallback receivers")
    probes = np.repeat(active, 4, axis=1).astype(np.int32)
    directions = int(probes.sum())
    result = dict(fallback=len(pixels), probeDirections=directions, totalDirections=len(pixels)+directions,
                  verifiedAssignments={}, layouts={})
    loads = {}
    for cells in GROUPS:
        assigned = loads[cells] = assign(counts, pixels, cells)
        result["verifiedAssignments"][str(cells)] = dict(
            orderedTargets=int(assigned.sum()), maxPerLane=int(assigned.max()),
            laneCountsSha256=digest(assigned.astype("u1").tobytes()))
    for layout in LAYOUTS:
        lanes = result["layouts"][f"{layout[0]}x{layout[1]}"] = {}
        initial = rounds(probes, layout)
        original = rounds(loads[1], layout)
        require(int(initial.sum())*LANES >= directions, "Missing probe round")
        for cells in GROUPS:
            cost = rounds(loads[cells], layout)
            if layout == (32, 1):
                totals = counts.reshape(-1, 8//cells, cells).sum(axis=2)
                reference = ((totals + 4*cells-1)//(4*cells)).max(axis=1)
                require(np.array_equal(cost, reference), "Aligned 32x1 group bound disagrees with assignment")
            lanes[str(cells)] = dict(fallback=metrics(cost, len(pixels), original),
                                     includingProbes=metrics(cost+initial, len(pixels)+directions, original+initial))
    return result


def counterexamples():
    empty = np.zeros((4, 8), dtype="<u8")
    full = np.full_like(empty, (1 << 64)-1)
    sparse = empty.copy()
    sparse[0, 0] = 1 << 63
    partial = empty.copy()
    partial[:, :2] = 0xff000000ff
    examples = {}
    for key, masks, active in (("background", empty, False), ("allProbes", empty, True),
                               ("allFallback", full, False), ("singleBit", sparse, False),
                               ("twoColumnsOfSixteen", partial, False)):
        examples[key] = model(masks, np.full_like(masks, active, dtype=bool))
    layout = examples["twoColumnsOfSixteen"]["layouts"]
    expect(layout["32x1"]["8"]["fallback"], rounds=4, roundsSaved=12)
    expect(layout["8x4"]["8"]["fallback"], rounds=4, roundsSaved=0)
    return examples


def historical_report(prefix, api, ledger, product):
    # These are failed quality gates. Preserve their recorded result and verify
    # their digests separately from the passing launch and archive receipts.
    run = f"{prefix}-compare-{api}"
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (f for f in feature["verification"] if f["id"] == run)
    record, = (f for f in feature["evidence"] if f["verificationId"] == run)
    path = f"build/RVXBatch01/{run}.json"
    expect(task, expectedArtifact=path)
    expect(record, artifact=path, command=task["command"])
    sha = checksum(record["artifactSha256"], run)
    report = parse(checked_bytes(scene.ROOT/path, sha))
    expect(report, schema="RVX.AdaptiveCapture.v1", prefix=prefix, backend=api, evidenceComplete=True)
    require(type(report["passed"]) is bool and set(report["shots"]) == set(control.SHOTS),
            "Incomplete historical comparison")
    expect(record, result="passed" if report["passed"] else "failed", exitCode=0 if report["passed"] else 1)
    expect(report["product"], archiveSha256=product["archiveSha256"], executableSha256=product["executableSha256"])
    return report, dict(artifact=path, sha256=sha, passed=report["passed"], exitCode=record["exitCode"])


def plan(words, row):
    require(words.shape == (adaptive_map.TILES, 8) and words.dtype == np.uint32, "Incomplete mask")
    mask = words[:, 0].astype("<u8") | (words[:, 1].astype("<u8") << 32)
    active = ((words[:, 2] >> 6) & 127) != 0
    shape = (adaptive_map.HEIGHT//8, adaptive_map.WIDTH//8)
    work = control.work(row)
    probes = int(active.sum())
    fallback = int(adaptive_map.POPCOUNT[mask.view(np.uint8)].sum())
    expect(work, activeProbes=probes, probeDirections=4*probes, directions=4*probes+fallback,
           physicalFallback=fallback, fallbackReceivers=fallback, tracedReceivers=probes+fallback,
           physicalRays=work["probeRays"]+work["fallbackRays"])
    return mask.reshape(shape), active.reshape(shape)


def inspect_shot(prefix, api, shot, ledger, product, historical):
    runs, pins = {}, {}
    for arm in (BASE, OBSERVE):
        key = f"{prefix}-{shot}-{arm}-{api}"
        state, log = control.capture(key, api, shot, arm, ledger, product)
        pins[arm] = {k: state[k] for k in ("run", "studySha256", "sourceCommit", "shaderInventorySha256",
                                          "deterministicSeed", *control.audit.event.PINS)}
        expect(historical["observations"][arm], **pins[arm])
        if arm == OBSERVE:
            words = adaptive_map.bind(log, state["frames"], "observe", state["deterministicSeed"])
        runs[arm] = state
        del log
    station_repeat.independent(list(runs.values()))
    comparison = control.compare(shot, BASE, OBSERVE, runs, {})
    prior, = (pair for pair in historical["comparisons"] if
              (pair["reference"], pair["trial"]) == (BASE, OBSERVE))
    expect(prior, passed=comparison["passed"], checks=comparison["checks"])
    require(len(words) == 3, "Expected three complete plans")
    masks, active, identity = [], [], []
    for data, row, before, original, pair in zip(words, runs[OBSERVE]["frames"], runs[BASE]["frames"],
                                                prior["frames"], comparison["frames"], strict=True):
        # The v2 log records counts and a rejection histogram, not its mask.
        # Equal totals do not establish the same set of fallback pixels.
        expect(original, tick=row["tick"], checks=pair["checks"], before=pair["before"], after=pair["after"])
        expect(original["error"], differentPixels=pair["error"]["differentPixels"],
               maxChannel=pair["error"]["maxChannel"])
        require(pair["checks"]["planCounts"] and pair["checks"]["active"] and pair["checks"]["nonEmptyReadbacks"],
                "Cannot project Observe work onto mismatched Gather counts")
        a, b = pair["before"], pair["after"]
        expect(a, directions=b["directions"], physicalFallback=b["physicalFallback"],
               probeDirections=b["probeDirections"], physicalRays=a["probeRays"]+a["fallbackRays"])
        mask, anchors = plan(data, row)
        masks.append(mask)
        active.append(anchors)
        proof = row["adaptiveResult"]
        expect(proof, actualOmissions=0, plan=digest(data[:, :4].tobytes()), map=digest(data.tobytes()))
        identity.append(dict(tick=row["tick"], request=row["requestId"], seed=proof["seed"],
                             observeFrame=row["frameSequence"], gatherFrame=before["frameSequence"],
                             observeImage=row["imageSha256"], gatherImage=before["imageSha256"],
                             planSha256=proof["plan"], mapSha256=proof["map"], maskSha256=digest(mask.tobytes()),
                             observeMinusGather={k: b[k]-a[k] for k in pair["workDifferences"]}))
    cost = model(np.concatenate(masks), np.concatenate(active))
    expect(cost, totalDirections=sum(f["after"]["directions"] for f in comparison["frames"]))
    return dict(scene=control.SHOTS[shot], inputs=pins, masks=identity, cost=cost, comparison=comparison,
                historicalShotPassed=historical["passed"], historicalSummary=historical["summary"])


def collect(result):
    prefix = result["prefix"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid archive prefix")
    result["counterexamples"] = counterexamples()
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    for api in scene.APIS:
        context = control.first.product(prefix, api, ledger)
        prior, receipt = historical_report(prefix, api, ledger, context)
        out = result["backends"][api] = dict(archiveSha256=context["archiveSha256"],
                                            executableSha256=context["executableSha256"],
                                            historicalComparison=receipt, shots={})
        for shot in control.SHOTS:
            try:
                out["shots"][shot] = inspect_shot(prefix, api, shot, ledger, context, prior["shots"][shot])
            except control.first.BAD_EVIDENCE as exc:
                result["errors"].append(f"{api}/{shot}: {type(exc).__name__}: {exc}")
        require(control.first.product(prefix, api, ledger) == context, "Input archive changed during analysis")
    require(len({b["archiveSha256"] for b in result["backends"].values()}) == 1, "Mixed archive")
    result["evidenceComplete"] = (not result["errors"] and len(result["backends"]) == 2 and
                                  all(len(b["shots"]) == 5 for b in result["backends"].values()))
    result["passed"] = result["evidenceComplete"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.ProbeLaneCost.v1", prefix=args.prefix, passed=False, evidenceComplete=False,
                  errors=[], backends={}, visualApproval=False, performanceQualification=False,
                  scope="Pass means complete archived evidence and an internally consistent offline model only. "
                        "The original comparisons and their failures remain in each backend. The mask comes from "
                        "Observe. Gather supplies counts only. Each modeled fallback pixel gets its own direction, "
                        "regardless of Observe's adaptive grouping. No real ray or dispatch has been changed.",
                  assumptions="Each aligned horizontal group of K cells distributes ascending set-bit ranks by "
                              "rank modulo 4K. Each logical rectangle runs one round per maximum direction count "
                              "in its lanes. A separate probe round occurs if any lane has an active probe. Totals "
                              "cover three presentations. Savings are relative to K=1 for that layout. This ignores "
                              "serial mask scans, path lengths, traversal, memory, occupancy and regrouping. "
                              "Neither hardware wave shape nor GPU time is inferred.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except control.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()

"""Verify complete input equality, exact GPU ownership and early A-pose recovery."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

from analyze import stats
from coverage_audit import capture
from coverage_compare import flags, image_delta, require_matched
from coverage_projection import ACCEPTED, CACHED, PANELS, SLOT_MASK, _witness_slots
from motion_compare import cost
from motion_suite import ARMS
from run import MOTION_HOME, digest
from sweep_analysis import PANEL_LAYOUTS, check_baseline_field, recipe_for, semantic_tags


def full_field_frame(baseline, tick):
    """Find a genuinely rebuilt return sample with the same raster projection."""
    if baseline["words"][tick, 18] == 1:
        return tick
    assert tick >= 96
    for index in range(tick+1, 120):
        if (baseline["words"][index, 18] == 1 and
                np.array_equal(baseline["view"][tick], baseline["view"][index])):
            return index
    raise AssertionError("no independent same-jitter rebuild")


def role_map(spec, row, index):
    px = row["pixels"][index]
    bits = flags(px)
    selected = (bits & ACCEPTED) != 0
    roles = _witness_slots(spec, row["view"][index].astype(float).reshape(4, 4),
                           selected, bits & SLOT_MASK)
    return roles


def compare_fields(panel, baseline, trial):
    require_matched(baseline, trial)
    assert baseline["info"]["cook"] == trial["info"]["cook"]
    assert baseline["info"]["witnesses"] == trial["info"]["witnesses"]
    assert baseline["info"]["visibility"]["blocked_by_tick"] == trial["info"]["visibility"]["blocked_by_tick"]
    mode = trial["info"]["mode"]
    assert mode in ("restore", "reject")
    assert baseline["info"]["ready"][:2] == trial["info"]["ready"][:2]
    assert np.array_equal(baseline["words"][:96, 16:19], trial["words"][:96, 16:19])
    spec = PANELS[panel]
    roles = [name for name, _ in spec.witnesses]
    old = baseline["grid"].view("<u4")
    new = trial["grid"].view("<u4")
    if mode == "restore":
        assert np.all(new[96:] == new[23]), "saved field bytes changed"
        assert trial["info"]["ready"][2] == 97
    else:
        assert trial["info"]["ready"] == baseline["info"]["ready"]
        assert np.array_equal(baseline["words"][:, 16:19], trial["words"][:, 16:19])

    changed_tags = additional_hits = same_frame_fallback = 0
    comparisons = []
    for i in range(120):
        # Fallback uses a tick-indexed scramble and must equal this exact
        # tick. Cached irradiance uses a site scramble, so only an independently
        # rebuilt, same-jitter field can serve as its oracle before warm-up.
        j = full_field_frame(baseline, i) if mode == "restore" and i >= 96 else i
        raw = trial["pixels"][i]
        before = baseline["pixels"][i]
        oracle = baseline["pixels"][j]
        x, y = flags(raw), flags(oracle)
        receiver = (x & ACCEPTED) != 0
        cached = (x & CACHED) != 0
        assert np.array_equal(raw[:, :3], oracle[:, :3]) and np.array_equal(raw[:, 4:12], oracle[:, 4:12])
        assert np.array_equal(x & (ACCEPTED | CACHED), y & (ACCEPTED | CACHED)), "different support"
        current_roles = role_map(spec, trial, i)
        oracle_roles = role_map(spec, baseline, j)
        changed_tags += check_baseline_field(new[i], old[j], current_roles, oracle_roles, roles)
        assert np.array_equal(semantic_tags((x[receiver] & SLOT_MASK)+1, current_roles, roles),
                              semantic_tags((y[receiver] & SLOT_MASK)+1, oracle_roles, roles))
        assert np.array_equal(raw[cached, 12:16].view("<u4"), oracle[cached, 12:16].view("<u4")), (
            "reused radiance differs from matched rebuild")
        assert np.array_equal(raw[~cached, 12:16].view("<u4"), before[~cached, 12:16].view("<u4")), (
            "tick-specific fallback changed")
        same_frame_fallback += int(np.count_nonzero(receiver & ~cached))
        if j != i:
            comparisons.append([i+1, j+1])
            additional_hits += int(cached.sum())
    difference = image_delta(baseline, trial)
    if mode == "reject":
        assert not difference["total"] and not comparisons
    else:
        assert additional_hits and len(comparisons) == baseline["info"]["ready"][2]-97
    assert np.all(trial["words"][[0,48,96], 123] >> 8), "missing host timing"
    cpu = (trial["words"][[0,48,96], 123] >> 8).astype(float)*.001
    return dict(seed=trial["seed"], mode=mode, comparedTicks=comparisons, rawTagDifferences=changed_tags,
                fallback=same_frame_fallback, extraHits=additional_hits, finalImage=difference,
                retainedInputBytes=int(trial["words"][0, 125]), extraFieldBytes=4096,
                hostMicroseconds=dict(capture=float(cpu[0]), rejectB=float(cpu[1]), returnA=float(cpu[2])))


def analyze_panel(prefix, panel):
    def load(variant, seed):
        tag = f"{prefix}-{panel}-{variant}-{seed}"
        recipe = recipe_for(tag)
        assert not recipe.get("sweep", False), "risk counters not allowed in timing runs"
        return capture(tag, panel, variant, seed, motion=True, layout=PANEL_LAYOUTS[panel])
    base, reused, evidence = [], [], []
    for seed, _ in ARMS:
        original, trial = load("settled", seed), load("restore", seed)
        evidence.append(compare_fields(panel, original, trial))
        base.append(original)
        reused.append(trial)
        print(panel, seed, "full field and fallback verified", flush=True)
    rejected = load("reject", 2603)
    negative = compare_fields(panel, base[1], rejected)
    captures = [item["info"] for item in base + reused + [rejected]]
    assert len({r["cook"] for r in captures}) == 1
    assert all(r["fieldBatches"] == size for r, size in ((cost(base), 24), (cost(reused), 16)))
    timings = {}
    for mode, group in (("settled", base), ("restore", reused)):
        t = cost(group)
        t["recoveryMs"] = stats(np.concatenate([
            row["ms"][96:ref["info"]["ready"][2]-1] for row, ref in zip(group, base, strict=True)]))
        timings[mode] = t
    means = np.array([x["all"]["mean"] for x in timings.values()])
    earlier = [len(t["comparedTicks"]) for t in evidence]
    faster = [x < y for x, y in zip(timings["restore"]["perRunMean"],
                                      timings["settled"]["perRunMean"], strict=True)]
    return dict(captures=captures, pairs=evidence, negative=negative, timing=timings,
                earlier=earlier, allRunsFaster=all(faster), saving=float(1.-means[1]/means[0]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("output")
    args = parser.parse_args()
    if not __debug__ or not all(re.fullmatch("[a-z0-9-]+", s) for s in (args.prefix, args.output)):
        raise ValueError("Expected local prefixes with assertions enabled")
    destination = MOTION_HOME.parent/"G294"/(args.output+".json")
    if destination.exists():
        raise FileExistsError(destination)
    here = Path(__file__).resolve().parent
    sources = {p.name: digest(p) for p in here.glob("*.py")}
    panels = {panel: analyze_panel(args.prefix, panel) for panel in PANEL_LAYOUTS}
    all_rows = [c for p in panels.values() for c in p["captures"]]
    assert len({c["host"] for c in all_rows}) == 1 and len(all_rows) == 18
    assert sources == {p.name: digest(p) for p in here.glob("*.py")}
    report = dict(schema="RVX.BayReturn.v1", prefix=args.prefix, panels=panels, scripts=sources,
                  runs=18, frames=2160, allRunsFaster=all(p["allRunsFaster"] for p in panels.values()))
    text = json.dumps(report, indent=2, ensure_ascii=False, allow_nan=False)
    destination.parent.mkdir(exist_ok=True)
    with destination.open("x", encoding="utf8", newline="\n") as out:
        out.write(text+"\n")
    print("18 return studies verified, faster for every measured pair:", report["allRunsFaster"])


if __name__ == "__main__":
    main()

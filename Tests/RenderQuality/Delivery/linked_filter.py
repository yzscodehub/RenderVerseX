"""Check a change to both probe filter passes at identical input irradiance."""
import argparse
import json
from pathlib import Path
import struct

import numpy as np

import adaptive_capture as capture
import balance_compare as balance
import filter_compare as spatial
import gi_energy as energy
import gi_stages as stages
import gorge_sampling as audit
from matrix import checked_bytes, expect, parse, require
import scene_transport as scene
import strata_compare as strata


def isolate(frame, arm, x, y, a, b):
    """First pass is the intervention. The original spatial2-only gate is independent."""
    expect(x, tick=frame["tick"])
    expect(y, tick=frame["tick"])
    exact = frame["planeExact"] = {k: x["linear"][k] == y["linear"][k] and np.array_equal(a[k], b[k])
                                    for k in stages.STAGES}
    frame["checks"]["rawInput"] = exact["raw"]
    if arm == capture.FULL:
        frame["checks"]["unchangedControl"] = all(exact.values()) and x["imageSha256"] == y["imageSha256"]
    else:
        frame["directLinearChange"] = {k: energy.compare_signal(a[k], b[k]) for k in stages.STAGES if k != "raw"}
    frame["passed"] = all(frame["checks"].values())


def compare(name, old, new, matched):
    shot = strata.compare_shot(name, old, new, matched)
    for arm, pair in shot["arms"].items():
        left, right = (v["observations"][arm] for v in (old, new))
        for f, x, y, a, b in zip(pair["frames"], left["frames"], right["frames"],
                                  spatial.grids(left, name), spatial.grids(right, name), strict=True):
            isolate(f, arm, x, y, a, b)
    balance.fixed_work(shot)
    shot["trend"] = balance.trends(shot["before"], shot["after"], shot["comparable"])
    shot["reuseRegionRisks"] = spatial.regions(old, new)
    return shot


def collect(result):
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    require(result["before"] != result["after"], "Identical audit prefixes")
    left, right = (strata.reproduce(result[k], ledger) for k in ("before", "after"))
    a, b = result["inputs"] = [left[0], right[0]]
    programs = result["programs"] = spatial.program_delta(left, right)
    checks = result["inputChecks"] = dict(host=a["executableSha256"] == b["executableSha256"],
                                           packages=a["packages"] == b["packages"], programs=programs["passed"])
    shots = result["shots"]
    for name in energy.SHOTS:
        shots[name] = compare(name, left[1][name], right[1][name], all(checks.values()))
    result.update(evidenceComplete=True, comparable=all(s["comparable"] for s in shots.values()),
                  passed=all(s["passed"] for s in shots.values()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    report = dict(schema="RVX.ConnectedFilterComparison.v1", before=args.before, after=args.after, backend="dx12",
                  diagnosticOnly=True, visualApproval=False, performanceQualification=False, evidenceComplete=False,
                  comparable=False, passed=False, shots={}, errors=[], rgb8Limits=audit.LIMITS,
                  scope="Both spatial passes change. Require exact physical work and raw image for every arm. "
                        "Every full-density stage and display image must match. Original regional and 1 spp "
                        "RGB8 gates remain mandatory. Linear statistics compare 32x32 tile sums. Improvement "
                        "means lower three-frame mean history tile error and display MAE. No convergence claim.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(report)
        except (*capture.first.BAD_EVIDENCE, struct.error) as exc:
            report["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(report, out, indent=2, allow_nan=False)
        out.write("\n")
    for key, item in report["shots"].items():
        print(key, "comparable", item["comparable"], "improved", item["improved"], "passed", item["passed"])
    if report["errors"]:
        print(report["errors"])
    raise SystemExit(int(not report["passed"]))

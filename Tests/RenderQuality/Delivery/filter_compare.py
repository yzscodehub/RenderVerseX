"""Isolate a single DX12 spatial-filter change using two complete native energy audits."""
import argparse
import json
from pathlib import Path
import struct

import numpy as np

import adaptive_capture as capture
from adaptive_capture import BASE, FULL, REUSE
import gi_energy as energy
import gi_stages as stages
import gorge_sampling as audit
from matrix import checked_bytes, expect, parse, require
from probe_shader_pair import ASSET
import scene_transport as scene
import screen_programs as programs
import strata_compare as strata


def program_delta(left, right):
    before, after = left[2], right[2]
    require(before.keys() == after.keys() and len(before) == 170, "Unexpected DX12 inventory")
    name, = (k for k, v in before.items() if v["asset"] == ASSET)
    for evidence, _, inventory in (left, right):
        item = inventory[name]
        expect(item, asset=ASSET, target="cs_6_0", entry="CSMain", export="CSMain", defines=[])
        root = scene.ROOT/"build/RVXBatch01"/(evidence["prefix"] + "-inputs")
        # Recheck stage, ABI 17, section layout and loader key against the actual container.
        programs.check_adaptive_loader(name, checked_bytes(root/name, item["containerSha256"]), "DX12", item)
    changed = sorted(k for k in before if before[k]["runtimeIdentity"] != after[k]["runtimeIdentity"])
    fields = audit.differences(before[name], after[name], programs.FIELDS)
    return dict(path=name, asset=ASSET, abi=17, entry="CSMain", changed=changed, changedFields=fields,
                before=before[name], after=after[name], passed=changed == [name] and fields == ["codeSha256"])


def grids(state, shot):
    path = scene.CAPTURES / state["run"] / (capture.SHOTS[shot] + "-deferred.log")
    return stages.decode(checked_bytes(path, state["logSha256"]), state["frames"])


def check_frame(frame, arm, x, y, a, b):
    """Keep the original frame gates, then tighten the isolation checks for a spatial trial."""
    expect(y, tick=x["tick"])
    expect(frame, tick=x["tick"])
    checks = frame["checks"]
    checks.update(physicalWork=frame["before"] == frame["after"],
                  rawExact=x["linear"]["raw"] == y["linear"]["raw"] and np.array_equal(a["raw"], b["raw"]),
                  spatial1Grid=np.array_equal(a["spatial1"], b["spatial1"]))
    exact = frame["planeExact"] = {k: x["linear"][k]["plane"] == y["linear"][k]["plane"] for k in stages.STAGES}
    frame["spatial1"] = [r["linear"]["spatial1"] for r in (x, y)]
    if arm == FULL:
        checks["controlExact"] = all(exact.values()) and x["imageSha256"] == y["imageSha256"]
    else:
        frame["directLinearChange"] = {k: energy.compare_signal(a[k], b[k])
                                       for k in ("spatial2", "temporal", "replacement")}
    frame["passed"] = all(checks.values())


def compare_arms(shot, report, left, right):
    for arm, match in report["arms"].items():
        old, new = (s["observations"][arm] for s in (left, right))
        for frame, x, y, a, b in zip(match["frames"], old["frames"], new["frames"],
                                      grids(old, shot), grids(new, shot), strict=True):
            check_frame(frame, arm, x, y, a, b)
            if arm != FULL:
                # This is a change between two versions of one arm, not its quality against full density.
                image, _ = audit.errors(audit.read_rgb(old, x), audit.read_rgb(new, y))
                frame["directRGB8Change"] = {k: image[k] for k in
                                            ("values", "meanRGB", "maxChannel", "differentPixels", "outliers")}
        match["passed"] = match["passed"] and all(f["passed"] for f in match["frames"])
    report["comparable"] = report["comparable"] and all(v["passed"] for v in report["arms"].values())
    if not report["comparable"]:
        report.update(improved=None, passed=False)


def region_risks(before, after):
    require(before.keys() == after.keys(), "Missing native region")
    risks = {}
    for name, x in before.items():
        y = after[name]
        observed = bool(x["pixels"] and y["pixels"])
        # Even with identical plans, reference-image edge masks may move.
        worse = [k for k in audit.LIMITS if y["values"][k] > x["values"][k]] if observed else []
        risks[name] = dict(before=x, after=y, observedBoth=observed, worsened=worse,
                           newlyFailed=x["passed"] is True and y["passed"] is False,
                           recovered=x["passed"] is False and y["passed"] is True)
    return risks


def regions(left, right):
    result = {}
    for ref in (FULL, BASE):
        rows = result[ref] = []
        pair = []
        for side in (left, right):
            item, = (p for p in side["display"] if (p["reference"], p["trial"]) == (ref, REUSE))
            pair.append(item["frames"])
        for x, y in zip(*pair, strict=True):
            expect(y, tick=x["tick"])
            risks = region_risks(x["regions"]["groups"], y["regions"]["groups"])
            rows.append(dict(tick=x["tick"], groups=risks,
                             failedBefore=[k for k, r in risks.items() if r["before"]["passed"] is False],
                             failedAfter=[k for k, r in risks.items() if r["after"]["passed"] is False],
                             newlyFailed=[k for k, r in risks.items() if r["newlyFailed"]],
                             worsened=[k for k, r in risks.items() if r["worsened"]]))
    return result


def collect(result):
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    require(result["before"] != result["after"], "Identical audit prefixes")
    left, right = (strata.reproduce(result[k], ledger) for k in ("before", "after"))
    a, b = result["inputs"] = [left[0], right[0]]
    delta = result["programs"] = program_delta(left, right)
    checks = result["inputChecks"] = dict(host=a["executableSha256"] == b["executableSha256"],
                                           packages=a["packages"] == b["packages"], programs=delta["passed"])
    shots = result["shots"]
    for name in energy.SHOTS:
        old, new = left[1][name], right[1][name]
        report = shots[name] = strata.compare_shot(name, old, new, all(checks.values()))
        compare_arms(name, report, old, new)
        report["reuseRegionRisks"] = regions(old, new)
    result.update(evidenceComplete=True, comparable=all(s["comparable"] for s in shots.values()),
                  passed=all(s["passed"] for s in shots.values()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.SpatialFilterComparison.v1", before=args.before, after=args.after, backend="dx12",
                  evidenceComplete=False, comparable=False, passed=False, diagnosticOnly=True, visualApproval=False,
                  performanceQualification=False, shots={}, errors=[], rgb8Limits=audit.LIMITS,
                  scope="DX12 fixed 2K captures. Both energy audits are replayed. Full-density output must match "
                        "at all stages. Probe arms allow a spatial1 alpha marker. Equal 32x32 RGB sums cannot "
                        "prove pixel equality when the full plane digest differs. Direct changes compare two "
                        "versions of the same arm. Improvement requires lower three-frame mean temporal absolute "
                        "tile change and RGB8 MAE versus full density for Gather. Native Reuse regional gates "
                        "use the named reference. Edge masks depend on its image. Empty regions are unobserved. "
                        "Passing requires comparability, all candidate native gates and Gather RGB8 limits. "
                        "One-sample controls do not establish converged truth or timing.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except (*capture.first.BAD_EVIDENCE, struct.error) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for name, item in result["shots"].items():
        print(name, "comparable", item["comparable"], "improved", item["improved"], "passed", item["passed"])
    if not result["passed"]:
        print(result["errors"] or "One or more comparison or quality checks failed")
        raise SystemExit(1)


if __name__ == "__main__":
    main()

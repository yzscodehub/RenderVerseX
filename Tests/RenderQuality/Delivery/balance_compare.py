"""Isolate DX12 probe reconstruction at fixed ray work. Audit 8 spp sensitivity separately."""
import argparse
import json
from pathlib import Path
import re
import struct

import numpy as np

import adaptive_capture as capture
from adaptive_capture import BASE, FULL
import filter_compare as filtering
import gi_density_reference as density
import gi_energy as energy
import gi_stages as stages
import gorge_sampling as audit
from matrix import checked_bytes, expect, parse, require
import scene_transport as scene
import screen_programs as programs
import station_repeat as repeat
import strata_compare as strata


def program_delta(left, right):
    before, after = left[2], right[2]
    require(before.keys() == after.keys() and len(before) == 170, "Unexpected DX12 program inventory")
    name, = (k for k, v in before.items() if v["asset"] == strata.RESOLVE)
    for evidence, _, inventory in (left, right):
        item = inventory[name]
        expect(item, asset=strata.RESOLVE, target="cs_6_0", entry="CSMain", export="CSMain", defines=[])
        root = scene.ROOT/"build/RVXBatch01"/(evidence["prefix"] + "-inputs")
        programs.check_adaptive_loader(name, checked_bytes(root/name, item["containerSha256"]), "DX12", item)
    changed = sorted(k for k in before if before[k]["runtimeIdentity"] != after[k]["runtimeIdentity"])
    fields = audit.differences(before[name], after[name], programs.FIELDS)
    return dict(path=name, asset=strata.RESOLVE, entry="CSMain", abi=17, changed=changed,
                unchanged=len(before)-len(changed), changedFields=fields, before=before[name], after=after[name],
                passed=changed == [name] and fields == ["codeSha256"])


def fixed_work(report):
    """Gather is downstream of the rays. Even probe segment counts must now be exact."""
    for arm, match in report["arms"].items():
        for f in match["frames"]:
            a, b = f["before"], f["after"]
            require(a.keys() == b.keys(), "Inconsistent physical counter layouts")
            f["workDifferences"] = audit.differences(a, b, a)
            f["checks"]["physicalWork"] = not f["workDifferences"]
            f["rawChanged"] = len(set(f["rawSha256"])) > 1
            f["rgb8Changed"] = len(set(f["rgb8Sha256"])) > 1
            if arm == FULL:
                f["checks"]["controlExact"] = not f["rawChanged"] and not f["rgb8Changed"] and f["checks"]["allStages"]
            f["passed"] = all(f["checks"].values())
        match["passed"] = match["passed"] and all(f["passed"] for f in match["frames"])
    report["comparable"] = report["comparable"] and all(m["passed"] for m in report["arms"].values())
    if not report["comparable"]:
        report.update(improved=None, passed=False)


def summary(frames):
    """Preserve both cancellation-sensitive totals and per-frame tile magnitudes."""
    require([f["tick"] for f in frames] == [118, 119, 120], "Incomplete Hero window")
    signals = {}
    for k in stages.STAGES:
        planes = [f["planes"][k] for f in frames]
        ref = np.sum([p["sumRGB"] for p in planes], axis=0, dtype=np.float64)
        diff = np.sum([p["deltaRGB"] for p in planes], axis=0, dtype=np.float64)
        require(ref.sum() > 0, "Empty stage reference")
        signals[k] = dict(relativeSum=float(diff.sum()/ref.sum()), deltaRGB=diff.tolist(), sumRGB=ref.tolist(),
                          relativeRGB=[float(d/r) if r else None for d, r in zip(diff, ref, strict=True)],
                          meanAbsoluteTileChange=float(np.mean([p["absoluteTileChange"] for p in planes])))
    return dict(planes=signals, rgb8={k: float(np.mean([f["rgb8"]["values"][k] for f in frames]))
                                     for k in audit.LIMITS})


def trends(before, after, comparable):
    a, b = summary(before["frames"]), summary(after["frames"])
    delta = {}
    for k in stages.STAGES:
        x, y = a["planes"][k], b["planes"][k]
        delta[k] = dict(signed=y["relativeSum"]-x["relativeSum"],
                        absoluteBias=abs(y["relativeSum"])-abs(x["relativeSum"]),
                        tile=y["meanAbsoluteTileChange"]-x["meanAbsoluteTileChange"])
    rgb = {k: b["rgb8"][k]-a["rgb8"][k] for k in audit.LIMITS}
    improved = delta["temporal"]["tile"] < 0 and rgb["mae"] < 0 if comparable else None
    return dict(before=a, after=b, changes=delta, rgb8Changes=rgb, improved=improved,
                biasReduced=delta["temporal"]["absoluteBias"] < 0 if comparable else None)


def sensitivity(prefix, name, ledger, product, left, right, comparable):
    # A one-sample full-hit run witnesses equivalence to *both* compact alpha controls.
    one, low = density.density_run(prefix, name, 1, ledger, product)
    eight, high = density.density_run(prefix, name, 8, ledger, product)
    sources = [s["observations"] for s in (left, right)]
    repeat.independent([one, eight, *(s[arm] for s in sources for arm in (FULL, BASE))])
    controls = [density.compare(one, s[FULL], low, filtering.grids(s[FULL], name), equivalent=True)
                for s in sources]
    trials = [density.compare(eight, s[BASE], high, filtering.grids(s[BASE], name)) for s in sources]
    matched = comparable and all(t["matched"] for t in controls + trials)
    references = [{k: state[k] for k in ("run", "studySha256", "logSha256", "shaderFixtureSha256",
                                         "shaderInventorySha256", "deterministicSeed")} for state in (one, eight)]
    return dict(references=references, alphaEquivalence=controls, comparable=matched, before=trials[0],
                after=trials[1], trend=trends(*trials, matched))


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
        fixed_work(report)
        report["trend"] = trends(report["before"], report["after"], report["comparable"])
        report["reuseRegionRisks"] = filtering.regions(old, new)
    result.update(primaryComplete=True, comparable=all(s["comparable"] for s in shots.values()),
                  primaryPassed=all(s["passed"] for s in shots.values()))

    prefix = result["density"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid density prefix")
    product = capture.first.product(prefix, "dx12", ledger)
    high = result["sensitivity"] = dict(archiveSha256=product["archiveSha256"],
                                       executableSha256=product["executableSha256"],
                                       sameHost=product["executableSha256"] == a["executableSha256"], shots={})
    for name, shot in shots.items():
        high["shots"][name] = sensitivity(prefix, name, ledger, product, left[1][name], right[1][name],
                                          high["sameHost"] and shot["comparable"])
    require(capture.first.product(prefix, "dx12", ledger) == product, "Changed density archive")
    high["comparable"] = all(s["comparable"] for s in high["shots"].values())
    result.update(evidenceComplete=True, passed=result["primaryPassed"] and high["comparable"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--density", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.ProbeBalanceComparison.v1", before=args.before, after=args.after, density=args.density,
                  backend="dx12", diagnosticOnly=True, visualApproval=False, performanceQualification=False,
                  evidenceComplete=False, comparable=False, primaryComplete=False, primaryPassed=False, passed=False,
                  shots={}, errors=[], rgb8Limits=audit.LIMITS,
                  scope="Independent 2K Hero windows. Signed changes pool three frame sums by stage. Absolute tile "
                        "changes average frame-relative 32x32 RGB sum errors. RGB8 means average per-frame metrics. "
                        "Improvement requires lower temporal tile error and MAE. Net bias is assessed separately. "
                        "Native regions compare Reuse with each named reference, whose edge mask may change. "
                        "Passing requires comparable evidence and the original 1 spp gates including Gather RGB8. "
                        "Eight spp is a separate sensitivity reference, not a quality gate or converged truth. "
                        "Sample phases scale with spp. Counters do not certify individual rays or timing.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except (*capture.first.BAD_EVIDENCE, struct.error) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for name, shot in result["shots"].items():
        print(name, "comparable", shot["comparable"], "improved", shot["improved"], "passed", shot["passed"])
    if not result["passed"]:
        print(result["errors"] or "Comparison or native quality checks failed")
        raise SystemExit(1)


if __name__ == "__main__":
    main()

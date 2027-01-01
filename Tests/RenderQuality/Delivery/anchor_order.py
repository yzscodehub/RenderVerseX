"""Audit a full-support anchor permutation and the original DX12 optical controls."""
import argparse
import json
from pathlib import Path
import re
import struct

import numpy as np

import adaptive_capture as capture
import adaptive_map as tiles
import balance_compare as balance
import filter_compare as filtering
import gi_cold_control as cold
import gi_density_reference as density
import gi_energy as energy
import gorge_sampling as audit
from matrix import checked_bytes, digest, expect, parse, require
import probe_strata
import scene_transport as scene
import station_repeat as repeat
import strata_compare as strata


BEFORE, AFTER = "anchor56a", "anchor56b"
ADAPTIVE = (capture.OBSERVE, capture.REUSE)


def alternate(r):
    return (((r & 1) << 2) | ((r & 2) << 4) | ((r & 4) >> 1) |
            ((r & 8) << 1) | ((r & 16) >> 4) | ((r & 32) >> 2))


def ideal():
    """Aligned 64-frame blocks only. A fixed tile/seed contributes a constant low-six-bit XOR."""
    values = np.arange(64,dtype=np.uint32)
    old = values[None,:] ^ values[:,None]
    new = alternate(old)
    require(np.array_equal(np.sort(new,axis=1), np.broadcast_to(values,new.shape)), "Not a permutation")
    rows = []
    for period, width, expected in ((4,2,1),(16,4,4),(64,8,64)):
        def coverage(anchors):
            cell = ((anchors & 7)*width//8) + width*((anchors >> 3)*width//8)
            ordered = np.sort(cell.reshape(-1,period),axis=1)
            counts = 1 + np.count_nonzero(np.diff(ordered,axis=1),axis=1)
            return dict(windows=len(counts), minimum=int(counts.min()), maximum=int(counts.max()),
                        full=int((counts == period).sum()))
        a, b = coverage(old), coverage(new)
        rows.append(dict(period=period, cellsPerAxis=width, before=a, after=b,
                         passed=a["minimum"] == a["maximum"] == expected and b["minimum"] == period))
    return dict(allLowSixBitXors=64, alignedWindows=rows, passed=all(r["passed"] for r in rows))


def plan_delta(old, new, phase):
    """Verify both complete plan words. No tag bits are discarded by the comparison."""
    require(old.shape == new.shape and old.ndim == 2 and old.shape[1] == 8 and len(old) and
            old.dtype == new.dtype == np.uint32 and type(phase) is int and 0 <= phase <= 0xffffffff,
            "Invalid plan pair")
    anchor, candidate = old[:,2] & 63, new[:,2] & 63
    support = (old[:,2] >> 6) & 127
    full = support == 64
    rotation = probe_strata.rotation(np.arange(len(old),dtype=np.uint32), np.array([phase],dtype=np.uint32))
    alt = alternate(rotation)
    changed = anchor != candidate
    allowed = full & (candidate == alt)
    expected = old[:,:4].copy()
    expected[:,2] = (old[:,2] & 0xfffc0) | np.where(allowed, alt, anchor)
    expected[:,2] |= tiles.tile_tag(expected,phase)
    # The auxiliary GPU validation tag and nearLimit are not exported. The
    # four trailing readback words are all logical data, including orientation.
    diff = (old[:,4:] != new[:,4:]).any(axis=1)
    checks = dict(sourceTag=bool(np.array_equal(old[:,2] & 0xfff00000,tiles.tile_tag(old,phase))),
                  trialTag=bool(np.array_equal(new[:,2] & 0xfff00000,tiles.tile_tag(new,phase))),
                  fullOwnership=bool(np.all((old[full,2] >> 13 & 127) == 64) and
                                     not old[full,:2].any() and not new[full,:2].any()),
                  oldCandidates=bool(np.all((support == 0) | (((anchor ^ rotation) & 0x1b) == 0))),
                  partialAnchors=not bool((changed & ~full).any()),
                  fullPermutation=not bool((changed & full & ~allowed).any()),
                  exactExpectedPlan=bool(np.array_equal(new[:,:4],expected)), allDecisionBits=not bool(diff.any()))
    return dict(tiles=len(old), full=int(full.sum()), changed=int(changed.sum()),
                changedFull=int((changed & full).sum()), changedPartial=int((changed & ~full).sum()),
                retainedFull=int((full & ~changed).sum()), alreadyAlternate=int((full & (anchor == alt)).sum()),
                retainedDifferent=int((full & ~changed & (anchor != alt)).sum()),
                changedDecisionTiles=int(diff.sum()), beforeDecisionSha256=digest(old[:,4:].tobytes()),
                afterDecisionSha256=digest(new[:,4:].tobytes()), checks=checks, passed=all(checks.values()))


def comparison_frame(arm, x, y, a, b):
    result = strata.match_frame(arm,x,y,a,b)
    checks = result["checks"]
    result["exactComparison"] = dict(passed=result["passed"], checks=checks.copy())
    # Separate old bit-identity checks from the intentional tag/anchor update.
    # All other counters, workload, fallback and held-pair gates remain in force.
    del checks["plan128"], checks["decisions"]
    change = result["anchors"] = plan_delta(a[0], b[0], x["adaptiveResult"]["seed"])
    checks.update(allowedPlan=change["passed"], logicalDecisions=result["tileChanges"]["decisionGroups"] == 0,
                  actualPlanDelta=result["tileChanges"]["planTiles"] == change["changed"])
    result["passed"] = all(checks.values())
    return result


def compare_arm(name, arm, old, new):
    if arm not in ADAPTIVE:
        result = strata.match_arm(name,arm,old,new)
    else:
        repeat.independent([old,new])
        issues = [k for k in audit.matched_inputs(old,new) if k not in ("shaderInventorySha256","shaderFixtureSha256")]
        issues += audit.differences(old,new,("deterministicSeed","finalViewIdentity","passes"))
        left, right = (strata.adaptive(state,name,arm) for state in (old,new))
        frames = [comparison_frame(arm,x,y,a,b)
                  for x,y,a,b in zip(old["frames"],new["frames"],left,right,strict=True)]
        counts = {k:sum(f["anchors"][k] for f in frames) for k in
                  ("full","changed","changedFull","changedPartial","retainedFull","alreadyAlternate","retainedDifferent")}
        result = dict(inputDifferences=issues, frames=frames, counts=counts, exercised=counts["changedFull"] > 0,
                      runs=[{k:s[k] for k in ("run","studySha256","logSha256","sourceCommit","deterministicSeed")}
                            for s in (old,new)])
        result["passed"] = not issues and result["exercised"] and all(f["passed"] for f in frames)
    for f in result["frames"]:
        a, b = f["before"], f["after"]
        f["workChanges"] = {k:b[k]-a[k] for k in ("directions","physicalRays","physicalHits","transportRays",
                "shadowRays","shadowVisible","lightEvaluations","transmissionSegments","probeRays","fallbackRays")
                if k in a and a[k] is not None and b[k] is not None}
    return result


def replay_density(ledger, left, right, label=AFTER+"-density"):
    require(re.fullmatch(re.escape(AFTER)+r"-density(?:-r[1-9][0-9]*)?", label), "Invalid density replay identity")
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    path = f"build/RVXBatch01/{label}.json"
    task, = (v for v in feature["verification"] if v["id"] == label)
    record, = (v for v in feature["evidence"] if v["verificationId"] == label)
    expect(task, required=True, expectedArtifact=path)
    require(task["command"].endswith(f" Tests/RenderQuality/Delivery/gi_density_reference.py --before {BEFORE} "
            f"--after {AFTER} --output {path}"), "Wrong density command")
    expect(record,command=task["command"],artifact=path)
    raw = checked_bytes(scene.ROOT/path,record["artifactSha256"])
    doc = parse(raw)
    expect(doc,schema="RVX.GIDensityReference.v1",before=BEFORE,after=AFTER,diagnosticOnly=True,
           visualApproval=False,performanceQualification=False,evidenceComplete=True,errors=[],
           archives={s["prefix"]:s["archiveSha256"] for s in (left,right)},executableSha256=left["executableSha256"])
    rebuilt = dict(before=BEFORE,after=AFTER,shots={},errors=[],evidenceComplete=False,passed=False)
    density.collect(rebuilt)
    for k,v in rebuilt.items():
        cold.same_record(v,doc[k],"density "+k)
    expect(record, exitCode=int(not rebuilt["passed"]), result="passed" if rebuilt["passed"] else "failed")
    return rebuilt["shots"],dict(label=label,sha256=digest(raw),exitCode=record["exitCode"],passed=rebuilt["passed"])


def density_metrics(source, matched):
    trials = source["relativeToEight"]
    keys = ("1","4",BEFORE+"-"+capture.BASE,AFTER+"-"+capture.BASE)
    require(set(trials) == set(keys) and len(source["alphaEquivalence"]) == 2, "Incomplete density references")
    expect(source, comparable=all(p["matched"] for p in [*source["alphaEquivalence"],*trials.values()]))
    a,b = (trials[k+"-"+capture.BASE] for k in (BEFORE,AFTER))
    paired = matched and source["comparable"]
    return dict(comparable=paired, alphaEquivalence=source["alphaEquivalence"],
                relativeToEight=trials, trend=balance.trends(a,b,paired))


def compare_shot(name, left, right, dense, isolation):
    arms = {arm:compare_arm(name,arm,left["observations"][arm],right["observations"][arm]) for arm in strata.ARMS}
    old, new = strata.summarize(left), strata.summarize(right)
    observed = all(arms[k]["exercised"] for k in ADAPTIVE)
    same_changes = arms[capture.OBSERVE]["counts"] == arms[capture.REUSE]["counts"]
    for source, metrics in ((left,old),(right,new)):
        fast, = (p for p in source["linear"] if (p["before"],p["after"]) == (capture.BASE,capture.OBSERVE))
        metrics["fastObserveAllPlanes"] = all(p["planeExact"] for f in fast["frames"] for p in f["planes"].values())
    controls = all(s["fastObserveExact"] and s["fastObserveAllPlanes"] and all(s["checks"][k] for k in
                   ("inputsAndWork","observed","attributed")) for s in (old,new))
    matched = isolation and controls and observed and same_changes and all(a["passed"] for a in arms.values())
    trend = balance.trends(old,new,matched)
    high = density_metrics(dense,matched)
    return dict(before=old,after=new,arms=arms,comparable=matched,observed=observed,controlsExact=controls,
                observeReuseChangeCountsExact=same_changes,
                trend=trend,improved=trend["improved"],sensitivity=high,
                reuseRegionRisks=filtering.regions(left,right),
                passed=matched and high["comparable"] and new["passed"] and new["baselineRGB8Passed"])


def collect(result):
    expect(result, before=BEFORE, after=AFTER, backend="dx12")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    left, right = (strata.reproduce(p, ledger) for p in (BEFORE,AFTER))
    a,b = result["inputs"] = [left[0], right[0]]
    archives = [cold.programs.load(p,ledger) for p in (BEFORE,AFTER)]
    delta = result["programs"] = cold.program_delta(*archives,"DX12")
    ideal_plan = result["ideal"] = ideal()
    checks = result["inputChecks"] = dict(host=a["executableSha256"] == b["executableSha256"],
               packages=a["packages"] == b["packages"], programs=delta["passed"], ideal=ideal_plan["passed"])
    shots = result["shots"]
    dense, result["density"] = replay_density(ledger,a,b,result.get("densityLabel", AFTER+"-density"))
    for name in energy.SHOTS:
        shots[name] = compare_shot(name,left[1][name],right[1][name],dense[name],all(checks.values()))
    result.update(evidenceComplete=True,comparable=all(s["comparable"] for s in shots.values()),
                  experimentPassed=all(s["comparable"] and s["sensitivity"]["comparable"] for s in shots.values()),
                  passed=all(s["passed"] for s in shots.values()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before",required=True,choices=(BEFORE,))
    parser.add_argument("--after",required=True,choices=(AFTER,))
    parser.add_argument("--density-label", default=AFTER+"-density", help="Registered density report to replay")
    parser.add_argument("--output",required=True,type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.AnchorOrder.v1",before=args.before,after=args.after,backend="dx12",diagnosticOnly=True,
                  densityLabel=args.density_label, evidenceComplete=False,comparable=False,
                  experimentPassed=False,passed=False,errors=[],shots={},
                  visualApproval=False,performanceQualification=False,limits=audit.LIMITS,
                  scope="Two native DX12 Hero windows. Ideal aligned periods assume a flat fully compatible "
                        "tile. Observe and Reuse expose the validated 128-bit plan and four logical decision "
                        "words. The secondary UAV tag and per-lane compatibility mask are not read back. "
                        "Unswitched full tiles may retain their anchor. Fast Gather exposes counts only. "
                        "Statistics use 32x32 linear sums. Improvement requires lower three-frame mean temporal "
                        "tile error and RGB8 MAE. Eight spp measures sensitivity, not convergence. "
                        "Passing also requires the original candidate gates and full-density Gather RGB8 limits.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            collect(result)
        except (*capture.first.BAD_EVIDENCE,struct.error) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result,out,indent=2,allow_nan=False)
        out.write("\n")
    if not result["passed"]:
        print(result["errors"] or "One or more isolation or quality gates failed")
        raise SystemExit(1)


if __name__ == "__main__":
    main()

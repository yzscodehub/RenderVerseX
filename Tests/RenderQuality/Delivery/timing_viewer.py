"""Build the offline review from the three registered 2K ABBA studies."""
import argparse
import hashlib
import json
import math
from pathlib import Path

import pack_cost as cost
from matrix import checked_bytes, digest, expect, parse, require
import scene_transport as scene


STUDIES = ("time56", "timeuv56", "timevis56")
ROLES = ("a1", "b1", "b2", "a2")
COMBOS = ("a1-b1", "a1-b2", "a1-a2", "b1-b2", "b1-a2", "b2-a2")
UI = Path(__file__).resolve().parent / "Viewer" / "timing.html.in"


def scalar(value, minimum=0):
    require(type(value) in (int, float) and math.isfinite(value) and value >= minimum, "Invalid timing number")
    return value


def metrics(run, mode):
    if mode == "motion":
        p = run["presentMs"]
        result = dict(fps=scalar(run["meanFps"]), p50=scalar(p["p50"]), p95=scalar(p["p95"]),
                      p99=scalar(p["p99"]), peak=scalar(p["max"]), late=scalar(run["overBudgetFrames"]))
        require(0 < result["p50"] <= result["p95"] <= result["p99"] <= result["peak"] and
                result["fps"] > 0 and type(result["late"]) is int and result["late"] <= 300,
                "Invalid Present distribution")
        require(type(run["meetsBudget"]) is bool, "Missing motion decision")
        result["budget"] = run["meetsBudget"]
        return result
    require(mode == "profile", "Unsupported timing domain")
    result = {}
    for key in ("trace", "total", "terminal"):
        phase = run["timing"][key]
        expect(phase, measured=True)
        result[key] = scalar(phase["p50Ms"])
        result[key+"95"] = scalar(phase["p95Ms"])
        require(0 < result[key] <= result[key+"95"], "Invalid GPU distribution")
    return result


def compact_group(key, group, records, prefix):
    mode, api, name = (group[k] for k in ("mode", "backend", "scene"))
    require(name in cost.GROUPS and (mode,api) in cost.MODES and key == f"{mode}-{name}-{api}",
            "Unsupported timing group")
    expect(group, causalAttribution=False)
    expect(group["coverage"], opticalDuringTiming=False, completeWindowPhysicalCounts=False)
    require(type(group["controlsMatched"]) is bool and all(type(v) is bool for v in group["controlChecks"].values())
            and group["controlsMatched"] == all(group["controlChecks"].values()), "Lost comparison failure")
    require(set(group["runs"]) == set(group["receipts"]) == set(ROLES) and
            set(group["comparisons"]) == set(COMBOS), "Incomplete ordered runs")
    runs = []
    for role in ROLES:
        launch = group["runs"][role]
        receipt = group["receipts"][role]
        label = f"{prefix}-{role}-{key}"
        evidence = records[label]
        expect(receipt, label=label, command=evidence["command"], artifact=evidence["artifact"],
               sha256=evidence["artifactSha256"], result=evidence["result"], exitCode=evidence["exitCode"])
        # The display layer also binds the real run identifier. A copied
        # receipt with only the ledger key renamed cannot enter a new cohort.
        actual_id = f"{label}-{name}-pair-1-{api}"
        expect(launch, label=label, runId=actual_id, summarySha256=receipt["sha256"])
        expect(launch["environment"], RVX_VALIDATION_RUN_ID=actual_id)
        area = "ShowcaseGpuPasses" if mode=="profile" else "ShowcasePerformance"
        relative = f"build/win_x64_release/{area}/{label}/summary.json"
        expect(receipt, artifact=relative)
        require(receipt["command"].count(" -RunId ") == 1 and
                f" -RunId {label} -BuildDir " in receipt["command"], "Wrong command identity")
        summary = parse(checked_bytes(scene.ROOT / relative, receipt["sha256"]))
        expect(summary, runId=label, warmupFrames=60, measuredFrames=300,
               passed=receipt["exitCode"]==0, backends=[api], motion=mode=="motion")
        row, = summary["runs"]
        expect(row, scene=name, backend=api, artifacts=f"{name}-pair-1-{api}")
        if mode=="profile":
            expect(row, runId=actual_id)
            expect(receipt, result="passed",exitCode=0)
        else:
            expect(row, pair=1, meetsBudget=launch["meetsBudget"])
            expect(summary, passed=launch["meetsBudget"])
            if "runId" in row:
                expect(row, runId=actual_id)
        start, end = launch["measuredTickRange"]
        require(type(start) is int and type(end) is int and end-start == 299, "Wrong 300 frame interval")
        runs.append(dict(role=role, label=label, digest=receipt["sha256"], run=launch["runId"],
                         first=start, last=end, **metrics(launch,mode)))
    pairs = []
    for name_pair in COMBOS:
        comparison = group["comparisons"][name_pair]
        expect(comparison, causalAttribution=False)
        require(comparison["matched"] == all(comparison["conditions"].values()), "Contradictory pair decision")
        pairs.append(dict(name=name_pair, matched=comparison["matched"], changed=comparison["changedTickCount"],
                          endpoint=sorted(comparison["endpointDifferences"]),
                          physical=sorted(comparison["finalPhysicalDifferences"])))
    for order, i, j in (("AB",0,1),("BA",3,2)):
        left, right = (group["runs"][ROLES[k]] for k in (i,j))
        require(group["trialMinusControl"][order] == cost.delta(left,right,mode), "Reversed or stale delta")
    return dict(scene=name, api=api, mode=mode, matched=group["controlsMatched"], images=group["optical"],
                issues=[k for k,v in group["controlChecks"].items() if not v], runs=runs, pairs=pairs)


def dataset():
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    records = {row["verificationId"]:row for row in feature["evidence"]}
    registered = {item["id"]:item for item in feature["verification"]}
    studies, run_ids, summaries = [], set(), set()
    for prefix in STUDIES:
        label = prefix+"-cost"
        record = records[label]
        path = f"build/RVXBatch01/{label}.json"
        expect(registered[label], expectedArtifact=path, required=True)
        expect(record, command=registered[label]["command"], artifact=path)
        require(record["command"].endswith(f" Tests/RenderQuality/Delivery/pack_cost.py --prefix {prefix} --output {path}"),
                "Wrong comparison invocation")
        raw = checked_bytes(scene.ROOT/path, record["artifactSha256"])
        report = parse(raw)
        expect(report, schema="RVX.GatherPackingCost.v1", prefix=prefix, evidenceComplete=True,
               intervalCount=4800, profileFrameCount=9600, errors=[], visualApproval=False,
               performanceQualification=False, jointGeometry=False, causalAttribution=False)
        ok = report["passed"]
        expect(record, exitCode=0 if ok else 1, result="passed" if ok else "failed")
        keys = [f"{mode}-{name}-{api}" for name in cost.GROUPS for mode,api in cost.MODES]
        require(set(keys) == set(report["groups"]), "Missing timing or scene")
        new_cohort = cost.extended_cohort(feature)
        restart = prefix == cost.VIS.prefix and cost.visibility_restarted(feature)
        launch_prefix = cost.campaign_name(prefix,new_cohort,restart)
        if new_cohort or "launchPrefix" in report:
            expect(report, launchPrefix=launch_prefix, bistroProfileReadyFrames=10000 if new_cohort else 2400)
        for role, mode, api, name, task_id in cost.schedule(
                prefix,new_cohort=new_cohort,repeat_visibility=restart):
            group = report["groups"][f"{mode}-{name}-{api}"]
            task = cost.registered_timing(feature,task_id,name,api,mode,cost.configuration(prefix),
                                          new_cohort=new_cohort,repeat_visibility=restart)
            require(task == group["receipts"][role], "Changed clock receipt")
        sections = [compact_group(k,report["groups"][k],records,launch_prefix) for k in keys]
        missing = [r["label"] for g in sections for r in g["runs"] if not r.get("budget", True)]
        require(sorted(missing) == sorted(report["budgetMisses"]), "Lost motion failures")
        for group in sections:
            for run in group["runs"]:
                run_ids.add(run["run"])
                summaries.add(run["digest"])
        optical_failures = [{"api":api,"shot":shot} for api,entry in report["optical"].items()
                            for shot, item in entry["shots"].items() if not item["passed"]]
        require(report["opticalPassed"] == (not optical_failures), "Contradictory optical decision")
        studies.append(dict(id=prefix, passed=ok, digest=digest(raw), groups=sections,
                            optical=report["opticalPassed"], opticalFailures=optical_failures,
                            visibility=report.get("visibilityPassed"), matched=report["controlsMatched"],
                            missed=len(missing)))
    require(len(run_ids) == len(summaries) == 144, "Launch reused across the timing matrix")
    return dict(schema="RVX.GatherTimingReview.v1", studies=studies)


def render(data):
    template = UI.read_text(encoding="utf8")
    require(template.count("@@EVIDENCE@@") == 1, "Invalid report template")
    source = json.dumps(data, ensure_ascii=False, separators=(",",":"), allow_nan=False).replace("<","\\u003c")
    return template.replace("@@EVIDENCE@@", source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--publish", action="store_true", help="Copy a verified page to the local review directory")
    args = parser.parse_args()
    page = render(dataset()).encode("utf8")
    if args.publish:
        target = scene.ROOT / "ArchitectureReview" / "SceneTiming.html"
        require(args.output.resolve() == target.resolve(), "Wrong local report path")
        ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
        feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
        record, = (row for row in feature["evidence"] if row["verificationId"] == "time56-viewer")
        expect(record, result="passed", exitCode=0, artifact="build/RVXBatch01/time56-viewer.html")
        require(page == checked_bytes(scene.ROOT / record["artifact"], record["artifactSha256"]),
                "A report or the template changed after rendering")
    with args.output.open("xb") as stream:
        stream.write(page)
    print("3 studies, 36 groups, 144 launches, SHA-256", hashlib.sha256(page).hexdigest())


if __name__ == "__main__":
    main()

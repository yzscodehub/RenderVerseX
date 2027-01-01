"""Audit a direct fallback on camera cuts without changing the original acceptance gates."""
import argparse
import json
from pathlib import Path
import struct

import adaptive_capture as capture
from adaptive_capture import FULL, BASE, OBSERVE, REUSE
import adaptive_pairs as pairs
import gi_cut_depth as depth
import gi_cut_window as window
import gi_energy as energy
import gi_stages as stages
import gorge_sampling as audit
from matrix import checked_bytes, digest, expect, parse, require
import scene_transport as scene
import screen_programs as programs
import station_repeat as repeat
import strata_compare as strata


PLANS = {programs.COMPUTE[0], programs.ADAPTIVE_PLAN}
PHYSICAL = ("receivers", "tracedReceivers", "directions", "physicalRays", "physicalHits", "transportRays",
            "lightEvaluations", "shadowRays", "shadowVisible", "sharedReceivers", "segmentLimit")


def registered(prefix, api, kind, ledger, host):
    label = f"{prefix}-{kind}-{api}"
    path = f"build/RVXBatch01/{label}.json"
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == label)
    record, = (v for v in feature["evidence"] if v["verificationId"] == label)
    expect(task, required=True, expectedArtifact=path)
    require(task["command"].endswith(f" Tests/RenderQuality/Delivery/gi_cut_{kind}.py --prefix {prefix} "
                                     f"--backend {api} --output {path}"), "Unexpected cut audit command")
    expect(record, artifact=path, command=task["command"])
    raw = checked_bytes(scene.ROOT/path, record["artifactSha256"])
    report = parse(raw)
    schema = "RVX.GICutDepth.v1" if kind == "depth" else "RVX.SceneGICutWindow.v1"
    expect(report, schema=schema, prefix=prefix, backend=api, evidenceComplete=True, errors=[], diagnosticOnly=True,
           visualApproval=False, performanceQualification=False, archiveSha256=host["archiveSha256"],
           executableSha256=host["executableSha256"])
    require(type(report["passed"]) is bool and set(report["shots"]) == set(depth.SHOTS), "Missing cut evidence")
    expect(record, exitCode=0 if report["passed"] else 1, result="passed" if report["passed"] else "failed")
    if kind == "window":
        expect(report, limits=audit.LIMITS, incrementalTemporalLimits=capture.TEMPORAL)
    return report, digest(raw)


def program_delta(old, new, platform):
    inventories = [programs.adaptive_inventory(root, files, platform) for root, files in (old, new)]
    a, b = inventories
    require(len(a) == 170 and a.keys() == b.keys(), "Unexpected program inventory")
    expected = {k for k, v in a.items() if v["asset"] in PLANS}
    require(len(expected) == 2 and {a[k]["asset"] for k in expected} == PLANS, "Missing planning program")
    modifications = {k for k in a if a[k]["runtimeIdentity"] != b[k]["runtimeIdentity"]}
    details = {}
    for k in sorted(expected):
        for (root, files), items in zip((old, new), inventories, strict=True):
            expect(items[k], asset=a[k]["asset"], entry="CSMain", target="cs_6_0", export="CSMain", defines=[])
            programs.check_adaptive_loader(k, checked_bytes(root/k, files[k]), platform, items[k])
        fields = audit.differences(a[k], b[k], programs.FIELDS)
        details[k] = dict(asset=a[k]["asset"], abi=17, fields=fields, before=a[k]["codeSha256"], after=b[k]["codeSha256"])
    return dict(changed=sorted(modifications), unchanged=170-len(modifications), plans=details,
                passed=modifications == expected and all(d["fields"] == ["codeSha256"] for d in details.values()))


def same_record(actual, saved, label):
    # JSON maps integer keys such as pass owners and grid ticks to strings.
    require(json.dumps(json.loads(json.dumps(actual, allow_nan=False)), sort_keys=True) ==
            json.dumps(saved, sort_keys=True), "Registered report differs from native capture: " + label)


def read_shot(prefix, api, shot, ledger, host, window_report, depth_report):
    runs, planes, quads = {}, {}, {}
    for arm in strata.ARMS:
        key = f"{prefix}-{shot}-{arm}-{api}"
        state, log = window.capture(key, api, shot, arm, ledger, host)
        if arm in capture.MODES:
            maps, samples = pairs.analyze_arm(log, state, capture.MODES[arm])
            quads[arm] = list(zip(maps, samples, strict=True))
        planes[arm] = stages.decode(log, state["frames"])
        same_record(state, window_report["observations"][arm], key)
        same_record(window.recovery(state["frames"], arm), window_report["recovery"][arm], "recovery " + key)
        runs[arm] = state
        del log
    window.verify_views(runs)
    repeat.independent(list(runs.values()))
    physical = depth.analyze(*depth.registered_run(prefix, api, shot, ledger, host))
    same_record(physical, depth_report, "depth " + shot)
    expect(physical, track="offset-v2", studySha256=runs[REUSE]["studySha256"])
    for view, row in zip(physical["views"], runs[FULL]["frames"], strict=True):
        expect(view, tick=row["tick"], viewSha256=digest(bytes.fromhex(row["cutViewHex"])))
    gates = [dict(reference=p["reference"], trial=p["trial"], passed=p["passed"], checks=p["checks"],
                  rgb8=p["allFramesWithinRGB8Limits"], failedFrames=[
                      dict(tick=f["tick"], failed=[k for k,v in f["checks"].items() if not v],
                           rgb8=f["error"]["gates"]) for f in p["frames"] if not f["passed"] or not f["error"]["passed"]])
             for p in window_report["display"]]
    require([(g["reference"], g["trial"]) for g in gates] == list(capture.PAIRS), "Incomplete native gates")
    status = dict(nativeGates=gates, checks=window_report["checks"], windowPassed=window_report["passed"],
                  depthPassed=physical["passed"], historyChecks=physical["checks"], grids=physical["grids"],
                  recovery=window_report["recovery"], runs={arm: {k: v[k] for k in
                  ("run", "studySha256", "logSha256", "windowSha256", "deterministicSeed", "sourceCommit")}
                  for arm,v in runs.items()})
    return dict(runs=runs, planes=planes, quads=quads, status=status)


def cold_work(arm, row, reference):
    actual, full = capture.work(row), capture.work(reference)
    receivers = full["receivers"]
    change = audit.differences(full, actual, PHYSICAL)
    count = actual["transmissionSegments"]
    # Full density currently exposes no separate transmission counter. A missing
    # control value is never a measured zero. The three probe arms report it.
    if full["transmissionSegments"] is not None:
        change += audit.differences(full, actual, ("transmissionSegments",))
    checks = dict(noProbes=all(actual[k] == 0 for k in ("activeProbes", "plannedProbes", "probeDirections",
                      "probeRays", "gatheredReceivers", "sharedReceivers")),
                  fallback=receivers > 0 and all(actual[k] == receivers for k in ("fallbackReceivers",
                      "plannedFallback", "resolvedFallback", "physicalFallback", "tracedReceivers", "directions")),
                  noInvalid=actual["invalidPlans"] == 0, allSegments=actual["fallbackRays"] == actual["physicalRays"],
                  transmissionObserved=type(count) is int and count >= 0, physical=not change)
    if arm in capture.MODES:
        a = row["sceneGI"]["sampling"]["adaptive"]
        checks["noOmissions"] = (not any(a[k] for k in ("sourceFrame", "plannedQuads", "testedQuads",
                                  "safeQuads", "sharedQuads")) and row["pairEvidence"]["count"] == 0 and
                                  row["adaptiveResult"]["actualOmissions"] == 0)
    return dict(checks=checks, differences=change, passed=all(checks.values()))


def transmission_check(frames):
    counts = {arm: frames[arm]["after"]["transmissionSegments"] for arm in (BASE, OBSERVE, REUSE)}
    same = all(type(v) is int and v >= 0 for v in counts.values()) and len(set(counts.values())) == 1
    for arm in counts:
        cold = frames[arm]["cold"]
        cold["checks"]["transmissionAgreement"] = same
        cold["passed"] = cold["passed"] and same
    return dict(counts=counts, passed=same)


def optics(x, y, gx, gy, src, dst):
    planes = {}
    for name in stages.STAGES:
        equal = x["linear"][name]["plane"] == y["linear"][name]["plane"]
        delta = energy.compare_signal(gx[name], gy[name])
        require(not equal or not delta["changedTiles"], "Contradictory plane digest")
        planes[name] = dict(planeExact=equal, **delta)
    rgb, _ = audit.errors(src, dst)
    exact = rgb["differentPixels"] == 0
    require(exact == (x["imageSha256"] == y["imageSha256"]), "Conflicting RGB8 digest")
    return dict(planes=planes, rgb8=rgb, rgb8Exact=exact, rawExact=planes["raw"]["planeExact"],
                allPlanesExact=all(p["planeExact"] for p in planes.values()))


def matches(arm, i, left, right):
    x, y = (s["runs"][arm]["frames"][i] for s in (left, right))
    cut = x["tick"] in window.CUTS and arm != FULL
    if cut:
        mismatch = audit.matched_frame(x, y) + audit.differences(x, y, repeat.ORDER + repeat.IDENTITY)
        item = dict(tick=x["tick"], before=capture.work(x), after=capture.work(y),
                    mismatch=mismatch, checks=dict(frame=not mismatch))
        item["cold"] = cold_work(arm, y, right["runs"][FULL]["frames"][i])
        item["cold"]["wasActive"] = item["before"]["activeProbes"] > 0
        item["fullWork"] = capture.work(right["runs"][FULL]["frames"][i])
    else:
        a, b = (s["quads"][arm][i] if arm in capture.MODES else None for s in (left, right))
        item = strata.match_frame(arm, x, y, a, b)
        item["checks"].update(work=item["before"] == item["after"], raw=x["linear"]["raw"] == y["linear"]["raw"])
    item["checks"]["view"] = not audit.differences(x, y, ("cutViewHex", "cameraCutRevision", "cameraCutProbe"))
    item["additional"] = {k: item["after"][k]-item["before"][k] for k in ("physicalRays", "directions",
                          "physicalHits", "lightEvaluations", "shadowRays", "transportRays")}
    return item


def compare_shot(left, right, isolated):
    repeat.independent([*left["runs"].values(), *right["runs"].values()])
    before, after = left["status"], right["status"]
    arms = {}
    for arm in strata.ARMS:
        a, b = (s["runs"][arm] for s in (left, right))
        changed = [k for k in audit.matched_inputs(a, b) if k not in ("shaderInventorySha256", "shaderFixtureSha256")]
        changed += audit.differences(a, b, ("deterministicSeed", "finalViewIdentity", "passes"))
        arms[arm] = dict(inputDifferences=changed, frames=[])
    pose = []
    for side in (left, right):
        rows = side["runs"][FULL]["frames"]
        pose.append([dict(start=t, end=t+10, exact=rows[i]["cutViewHex"] == rows[i+10]["cutViewHex"])
                     for i, t in enumerate(window.TICKS[:4])])
    grid_exact = {t: {k: before["grids"][t][k] == after["grids"][t][k] for k in ("depth", "age")}
                  for t in depth.GRIDS}
    transmissions = {}
    for i, tick in enumerate(window.TICKS):
        def image(side, arm):
            state = side["runs"][arm]
            return audit.read_rgb(state, state["frames"][i])

        def measure(a, b, first, second, src, dst):
            return optics(a["runs"][first]["frames"][i], b["runs"][second]["frames"][i],
                          a["planes"][first][i], b["planes"][second][i], src, dst)

        old_ref, new_ref = image(left, FULL), image(right, FULL)
        for arm in strata.ARMS:
            f = matches(arm, i, left, right)
            src, dst = (old_ref, new_ref) if arm == FULL else (image(left, arm), image(right, arm))
            cross = f["versionDelta"] = measure(left, right, arm, arm, src, dst)
            if arm == FULL or tick < window.CUTS[0]:
                f["checks"]["unchanged"] = cross["allPlanesExact"] and cross["rgb8Exact"]
            elif tick not in window.CUTS:
                f["checks"]["spatial"] = all(cross["planes"][k]["planeExact"] for k in ("spatial1", "spatial2"))
            if arm != FULL:
                old = f["oldVsFull"] = measure(left, left, FULL, arm, old_ref, src)
                new = f["newVsFull"] = measure(right, right, FULL, arm, new_ref, dst)
                f["rgb8Change"] = {k: new["rgb8"]["values"][k]-old["rgb8"]["values"][k] for k in audit.LIMITS}
            f["matched"] = all(f["checks"].values())
            arms[arm]["frames"].append(f)
        if tick in window.CUTS:
            transmissions[tick] = transmission_check({arm: group["frames"][i] for arm, group in arms.items()})
    for group in arms.values():
        group["matched"] = not group["inputDifferences"] and all(f["matched"] for f in group["frames"])
    comparable = (isolated and all(g["matched"] for g in arms.values()) and all(p["exact"] for band in pose for p in band)
                  and all(all(v.values()) for v in grid_exact.values()) and
                  all(s["checks"]["inputsAndWork"] for s in (before, after)))
    for arm in (BASE, OBSERVE, REUSE):
        group = arms[arm]
        cuts = [f for f in group["frames"] if f["tick"] in window.CUTS]
        group.update(coldWork=all(f["cold"]["passed"] and f["cold"]["wasActive"] for f in cuts),
                     coldRawExact=all(f["newVsFull"]["rawExact"] for f in cuts),
                     coldDisplayExact=all(f["newVsFull"]["rgb8Exact"] for f in cuts),
                     coldDisplayWithinLimits=all(f["newVsFull"]["rgb8"]["passed"] for f in cuts),
                     extraCutRays=sum(f["additional"]["physicalRays"] for f in cuts),
                     extraCutDirections=sum(f["additional"]["directions"] for f in cuts),
                     extraWindowRays=sum(f["additional"]["physicalRays"] for f in group["frames"]),
                     changedAfterCut={k: [f["tick"] for f in group["frames"] if f["tick"] > window.CUTS[0] and
                         f["tick"] not in window.CUTS and not (f["versionDelta"]["rgb8Exact"] if k == "rgb8"
                         else f["versionDelta"]["planes"][k]["planeExact"])]
                         for k in ("temporal", "replacement", "rgb8")},
                     maeReduced=all(f["rgb8Change"]["mae"] < 0 for f in cuts),
                     regressions={k: [f["tick"] for f in group["frames"] if f["rgb8Change"][k] > 0]
                                  for k in audit.LIMITS})
    experiment = comparable and all(arms[a]["coldWork"] and arms[a]["coldRawExact"] for a in (BASE, OBSERVE, REUSE))
    for arm in (BASE, OBSERVE, REUSE):
        arms[arm]["improved"] = arms[arm]["maeReduced"] if experiment else None
    return dict(before=before, after=after, arms=arms, samePose=pose, depthAndAgeExact=grid_exact,
                comparable=comparable, transmissionAgreement=transmissions, experimentPassed=experiment,
                passed=experiment and after["windowPassed"] and after["depthPassed"])


def collect(result):
    labels, api = (result["before"], result["after"]), result["backend"]
    require(labels[0] != labels[1], "Repeated camera cut version")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    hosts = [window.product(p, api, ledger) for p in labels]
    archives = [(Path(h["archive"]), repeat.archive_files(h)) for h in hosts]
    manifests = [{k:v for k,v in files.items() if programs.FIXTURES not in Path(k).parents}
                 for _, files in archives]
    shaders = result["programs"] = {k: program_delta(*archives, scene.history.BACKENDS[k]) for k in scene.APIS}
    checks = result["inputChecks"] = dict(executable=hosts[0]["executableSha256"] == hosts[1]["executableSha256"],
                                         packages=len(manifests[0]) == 9 and manifests[0] == manifests[1],
                                         programs=all(v["passed"] for v in shaders.values()))
    inputs, documents = [], []
    for prefix, host in zip(labels, hosts, strict=True):
        w, wp = registered(prefix, api, "window", ledger, host)
        d, dp = registered(prefix, api, "depth", ledger, host)
        documents.append((w, d))
        inputs.append(dict(prefix=prefix, executableSha256=host["executableSha256"], archiveSha256=host["archiveSha256"],
                           windowSha256=wp, depthSha256=dp, windowPassed=w["passed"], depthPassed=d["passed"]))
    result["inputs"] = inputs
    for name in depth.SHOTS:
        left, right = (read_shot(p, api, name, ledger, h, w["shots"][name], d["shots"][name])
                       for p, h, (w, d) in zip(labels, hosts, documents, strict=True))
        result["shots"][name] = compare_shot(left, right, all(checks.values()))
        del left, right
    require(hosts == [window.product(p, api, ledger) for p in labels], "Changed cut archive")
    shots = result["shots"].values()
    result.update(evidenceComplete=True, comparable=all(s["comparable"] for s in shots),
                  experimentPassed=all(s["experimentPassed"] for s in shots),
                  passed=all(s["passed"] for s in shots) and inputs[1]["windowPassed"] and inputs[1]["depthPassed"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--backend", required=True, choices=scene.APIS)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.ColdCutComparison.v1", before=args.before, after=args.after, backend=args.backend,
                  evidenceComplete=False, comparable=False, experimentPassed=False, passed=False, shots={}, errors=[],
                  visualApproval=False, performanceQualification=False, diagnosticOnly=True, limits=audit.LIMITS,
                  scope="Registered offset-v2 Hero tracks. Same-pose sections verify view and jitter, not equal RNG. "
                        "Experiment requires comparable captures and exact cut work and raw irradiance against "
                        "the same version's full control. All three probe arms must report identical transmission "
                        "counts on each cut. Full density does not expose separate transmission counts. "
                        "Only adaptive arms have plan bitmaps. Post-cut history, replacement and RGB8 may retain "
                        "differences even after spatial inputs match. Linear errors compare 32x32 RGB sums. "
                        "MAE reduction describes both cuts. Improvement is assessed only for a verified experiment. "
                        "Regressions include any increase by metric. "
                        "Original quality, nonempty, active-probe and savings gates are retained. No timing.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except (*depth.BAD, struct.error) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for name, shot in result["shots"].items():
        print(name, shot["comparable"], shot["experimentPassed"], shot["passed"])
    if not result["passed"]:
        print(result["errors"] or "Experiment or original gates failed")
        raise SystemExit(1)


if __name__ == "__main__":
    main()

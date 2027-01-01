"""Replay two registered DX12 energy audits and isolate a probe-direction experiment."""
import argparse
import json
from pathlib import Path
import re
import struct

import numpy as np

import adaptive_capture as capture
from adaptive_capture import BASE, FULL, OBSERVE, REUSE
import adaptive_pairs as pairs
import gi_energy as energy
import gorge_sampling as audit
from matrix import checked_bytes, digest, expect, parse, require
import scene_transport as scene
import screen_programs as programs
import station_repeat as repeat


RAY_LIBS = (programs.GATHER, programs.ADAPTIVE, programs.SURFACE, programs.RADIANCE)
RESOLVE = programs.COMPUTE[1]
ARMS = (FULL, BASE, OBSERVE, REUSE)


def registered(prefix, ledger):
    """A failed optical gate is admissible only with a complete and reproducible audit."""
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid audit prefix")
    label = prefix + "-energy-dx12"
    path = f"build/RVXBatch01/{label}.json"
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == label)
    record, = (v for v in feature["evidence"] if v["verificationId"] == label)
    expect(task, expectedArtifact=path, required=True)
    require(task["command"].endswith(f" Tests/RenderQuality/Delivery/gi_energy.py --prefix {prefix} "
                                     f"--backend dx12 --output {path}"), "Wrong energy command")
    expect(record, artifact=path, command=task["command"])
    raw = checked_bytes(scene.ROOT/path, record["artifactSha256"])
    report = parse(raw)
    expect(report, schema="RVX.SceneGIEnergy.v1", backend="dx12", prefix=prefix, evidenceComplete=True,
           errors=[], diagnosticOnly=True, visualApproval=False, performanceQualification=False)
    require(type(report["passed"]) is bool and set(report["shots"]) == set(energy.SHOTS), "Missing energy shot")
    expect(record, exitCode=0 if report["passed"] else 1, result="passed" if report["passed"] else "failed")
    return report, digest(raw)


def reproduce(prefix, ledger):
    report, pin = registered(prefix, ledger)
    # Re-open registered study, images, counters, adaptive logs, and the five half grids.
    # Comparing the recomputed report also binds the pre-existing optical failures.
    rebuilt = dict(prefix=prefix, backend="dx12", shots={})
    energy.collect(rebuilt)
    # Render owner IDs are integers in memory, decimal object keys on disk.
    for field, value in json.loads(json.dumps(rebuilt, allow_nan=False)).items():
        require(json.dumps(value, sort_keys=True, allow_nan=False) ==
                json.dumps(report[field], sort_keys=True, allow_nan=False), "Replayed audit differs: " + field)
    root, pins = programs.load(prefix, ledger)
    require(digest(checked_bytes(root/"index.json")) == report["archiveSha256"], "Archive drift")
    host = scene.EXE.relative_to(scene.BUILD).as_posix()
    require(pins[host] == report["executableSha256"], "Host drift")
    packages = {k: v for k, v in pins.items() if programs.FIXTURES not in Path(k).parents and k != host}
    require(len(packages) == 8, "Incomplete catalog and manifest inventory")
    evidence = dict(prefix=prefix, energySha256=pin, passed=report["passed"], packages=packages,
                    archiveSha256=report["archiveSha256"], executableSha256=pins[host])
    inventory = programs.adaptive_inventory(root, pins, "DX12")
    for name, item in inventory.items():
        if item["asset"] in RAY_LIBS or item["asset"] == RESOLVE:
            programs.check_adaptive_loader(name, checked_bytes(root/name, pins[name]), "DX12", item)
    return evidence, rebuilt["shots"], inventory


def program_delta(before, after):
    require(before.keys() == after.keys() and len(before) == 170, "Unexpected DX12 inventory")
    changed, issues = {}, []
    expected = {(a, e) for a in RAY_LIBS for e in programs.ENTRIES} | {(RESOLVE, "CSMain")}
    for name, old in before.items():
        new = after[name]
        if new["runtimeIdentity"] == old["runtimeIdentity"]:
            continue
        pair = old["asset"], old["entry"]
        fields = audit.differences(old, new, (*programs.FIELDS, "asset", "entry", "target", "export", "defines"))
        if pair not in expected or fields != ["codeSha256"]:
            issues.append(name)
        expected.discard(pair)
        changed[name] = dict(asset=pair[0], entry=pair[1], fields=fields,
                             before=old["codeSha256"], after=new["codeSha256"])
    for asset in RAY_LIBS:
        for side in ("before", "after"):
            if len({v[side] for v in changed.values() if v["asset"] == asset}) != 1:
                issues.append(f"{side}: mixed or missing {asset} exports")
    return dict(changed=changed, missing=sorted(expected), unexpected=issues, unchanged=len(before)-len(changed),
                passed=not issues and not expected and len(changed) == 17)


def sample_checks(a, b):
    return {k: bool(np.array_equal(a[k], b[k])) for k in
            ("ids", "positions", "diagonal", "masked", "donors", "held", "estimate")}


def adaptive(state, shot, arm):
    log = scene.CAPTURES / state["run"] / (capture.SHOTS[shot] + "-deferred.log")
    maps, samples = pairs.analyze_arm(checked_bytes(log, state["logSha256"]), state, capture.MODES[arm])
    return list(zip(maps, samples, strict=True))


def match_frame(arm, x, y, old, new):
    issues = audit.matched_frame(x, y) + audit.differences(x, y, repeat.ORDER + repeat.IDENTITY)
    a, b = capture.work(x), capture.work(y)
    left, right = (f["sceneGI"]["sampling"] for f in (x, y))
    # Primary hits and subsequent path lengths can change. Plan and fallback work cannot.
    common = ("directions", "physicalFallback", "sharedReceivers", "tracedReceivers", "segmentLimit")
    checks = dict(frame=not issues, directions=not audit.differences(a, b, common),
                  mask=not audit.differences(left, right, (*audit.CANDIDATES, "flags", "version", "samples")))
    result = dict(tick=x["tick"], localSequences=[x["frameSequence"], y["frameSequence"]],
                  rawSha256=[f["linear"]["raw"]["plane"] for f in (x, y)],
                  rgb8Sha256=[f["imageSha256"] for f in (x, y)],
                  checks=checks, mismatch=issues, before=a, after=b)
    if arm == FULL:
        checks.update(work=a == b, raw=x["linear"]["raw"] == y["linear"]["raw"],
                      allStages=x["linear"] == y["linear"], rgb8=x["imageSha256"] == y["imageSha256"])
    else:
        checks.update(planCounts=not audit.differences(a, b, [k for k in left["gather"]
                                                               if k not in ("probeRays", "fallbackRays")]),
                      fallbackRays=a["fallbackRays"] == b["fallbackRays"])
    if arm == BASE:
        checks["rejections"] = x["fallbackReasons"] == y["fallbackReasons"]
    if arm in capture.MODES:
        m, s = old
        n, t = new
        delta = result["tileChanges"] = repeat.plan_delta(m, n)
        pair = result["sampleEquality"] = sample_checks(s, t)
        result["pairDigests"] = [{k: f["pairEvidence"][k] for k in ("count", "donorSha256", "pairs")}
                                 for f in (x, y)]
        ox, oy = x["adaptiveResult"], y["adaptiveResult"]
        result["planSha256"] = [ox["plan"], oy["plan"]]
        result["mapSha256"] = [ox["map"], oy["map"]]
        checks.update(plan128=delta["planTiles"] == 0 and ox["plan"] == oy["plan"],
                      decisions=delta["decisionGroups"] == 0 and ox["map"] == oy["map"],
                      phase=ox["seed"] == oy["seed"], fallbackMask=delta["fallbackTiles"] == 0,
                      classCounts=not audit.differences(left["adaptive"], right["adaptive"],
                          [k for k in left["adaptive"] if k != "sourceFrame"]),
                      samples=all(pair.values()) and x["pairEvidence"]["pairs"] == y["pairEvidence"]["pairs"])
    result["passed"] = all(checks.values())
    return result


def match_arm(shot, arm, x, y):
    # Runtime identities are checked against the explicit program delta separately.
    issues = [k for k in audit.matched_inputs(x, y) if k not in ("shaderInventorySha256", "shaderFixtureSha256")]
    issues += audit.differences(x, y, ("deterministicSeed", "finalViewIdentity", "passes"))
    repeat.independent([x, y])
    old, new = (adaptive(state, shot, arm) if arm in capture.MODES else [None]*3 for state in (x, y))
    frames = [match_frame(arm, a, b, m, n) for a, b, m, n in
              zip(x["frames"], y["frames"], old, new, strict=True)]
    return dict(inputDifferences=issues, frames=frames, passed=not issues and all(f["passed"] for f in frames),
                runs=[{k: state[k] for k in ("run", "studySha256", "logSha256", "sourceCommit", "deterministicSeed",
                                             "shaderInventorySha256", "shaderFixtureSha256")} for state in (x, y)])


def summarize(shot):
    linear, = (p for p in shot["linear"] if (p["before"], p["after"]) == (FULL, BASE))
    display, = (p for p in shot["display"] if (p["reference"], p["trial"]) == (FULL, BASE))
    fast, = (p for p in shot["display"] if (p["reference"], p["trial"]) == (BASE, OBSERVE))
    frames = []
    for signal, image in zip(linear["frames"], display["frames"], strict=True):
        expect(signal, tick=image["tick"])
        frames.append(dict(tick=image["tick"], planes=signal["planes"], rgb8=image["error"]))
    gates = []
    for p in shot["display"]:
        rows = [dict(tick=f["tick"], checks=f["checks"], rgb8=f["error"]["gates"] if "error" in f else None)
                for f in p["frames"]]
        gates.append(dict(reference=p["reference"], trial=p["trial"], checks=p["checks"], passed=p["passed"],
                          baselineOnly=p["baselineOnly"], frames=rows))
    metrics = {stage: float(np.mean([f["planes"][stage]["absoluteTileChange"] for f in frames]))
               for stage in energy.stages.STAGES}
    metrics.update({k: float(np.mean([f["rgb8"]["values"][k] for f in frames])) for k in audit.LIMITS})
    return dict(checks=shot["checks"], nativeGates=gates, passed=shot["passed"], frames=frames, means=metrics,
                fastObserveExact=shot["checks"]["gatherObserveRawExact"] and fast["passed"],
                baselineRGB8Passed=all(f["rgb8"]["passed"] for f in frames))


def compare_shot(name, left, right, inputs):
    arms = {a: match_arm(name, a, left["observations"][a], right["observations"][a]) for a in ARMS}
    before, after = (summarize(s) for s in (left, right))
    comparable = (inputs and all(v["passed"] for v in arms.values()) and
                  all(v["fastObserveExact"] and all(v["checks"][k] for k in ("inputsAndWork", "observed", "attributed"))
                      for v in (before, after)))
    delta = {k: after["means"][k]-value for k, value in before["means"].items()}
    improved = delta["temporal"] < 0 and delta["mae"] < 0 if comparable else None
    return dict(arms=arms, before=before, after=after, comparable=comparable, deltaMeans=delta,
                improved=improved, passed=comparable and after["passed"] and after["baselineRGB8Passed"])


def collect(result):
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    require(result["before"] != result["after"], "Identical audit prefixes")
    left, right = (reproduce(result[k], ledger) for k in ("before", "after"))
    a, b = result["inputs"] = [left[0], right[0]]
    programs_changed = result["programs"] = program_delta(left[2], right[2])
    checks = result["inputChecks"] = dict(host=a["executableSha256"] == b["executableSha256"],
                                           packages=a["packages"] == b["packages"], programs=programs_changed["passed"])
    shots = result["shots"]
    for name in energy.SHOTS:
        shots[name] = compare_shot(name, left[1][name], right[1][name], all(checks.values()))
    result.update(evidenceComplete=True, comparable=all(s["comparable"] for s in shots.values()),
                  passed=all(s["passed"] for s in shots.values()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.ProbeStrataComparison.v1", before=args.before, after=args.after, backend="dx12",
                  evidenceComplete=False, comparable=False, passed=False, diagnosticOnly=True, visualApproval=False,
                  performanceQualification=False, shots={}, errors=[], rgb8Limits=audit.LIMITS,
                  scope="Replayed 2K fixed windows. Linear deltas use sums per 32x32 tile at the same stage. "
                        "Improved requires lower three-frame mean temporal absolute tile change and RGB8 MAE "
                        "against full density. Passing requires comparable inputs and all candidate gates, "
                        "including baseline RGB8. The one-sample control is noisy. Local presentation IDs "
                        "are checked within launches. Full plans and quad samples are observed on adaptive arms. "
                        "Fallback counters and sampled pairs cannot certify every fallback pixel or later RNG "
                        "dimension. Runtime program isolation does not prove the sampling formula. No timing.")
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

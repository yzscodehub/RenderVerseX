"""Verify the private Hero cut trigger from real plan uploads, including initial activation."""
import argparse
import json
from pathlib import Path
import re
import struct

import numpy as np

import gi_cold_control as cold
import gi_cut_depth as depth
import gi_cut_window as window
import gorge_retrace
import matrix
from adaptive_capture import BASE, FLAGS, FULL, OBSERVE, REUSE
from matrix import checked_bytes, digest, expect, parse, require, uint
import scene_transport as scene
import station_repeat


HOME = Path("build/RVXBatch01")
MARKER = "RVX_PLAN_HISTORY"
MODE = {BASE: 0, OBSERVE: 1, REUSE: 2}
FIELDS = ("frame", "tick", "request", "flags", "mode", "plan", "reset", "previous", "previousScene",
          "scene", "previousEpoch", "epoch", "previousCut", "cut", "sampled", "committed", "abandoned",
          "qualified", "matched", "noProjection", "source", "mark")
BITS = ("plan", "sampled", "committed", "abandoned", "qualified", "matched", "noProjection", "mark")
LINE = re.compile(gorge_retrace.PREFIX + MARKER +
                  "".join(f" {k}=(?P<{k}>0|[1-9][0-9]*)" for k in FIELDS))
CUT_RESET = 816


def eligible(p):
    """The schedule is deliberately absent from this predicate."""
    return (p["plan"] == 1 and p["reset"] == CUT_RESET and p["previous"] > 0 and
            p["frame"] == p["previous"]+1 and p["scene"] == p["previousScene"] > 0 and
            p["previousEpoch"] > 0 and p["epoch"] == p["previousEpoch"]+1 and
            p["previousCut"] > 0 and p["cut"] == p["previousCut"]+1 and
            p["sampled"] == p["committed"] == p["qualified"] == p["matched"] == 1 and
            p["abandoned"] == 0 and p["noProjection"] == 1 and p["source"] == 0)


def parse_plans(log, arm):
    require(arm in FLAGS, "Unexpected cut arm")
    result = []
    for line in log.decode("utf-8-sig", "replace").splitlines():
        if MARKER not in line:
            continue
        m = LINE.fullmatch(line)
        require(m and arm in MODE, "Malformed or unexpected plan upload")
        row = {k:int(v) for k, v in m.groupdict().items()}
        for k in FIELDS:
            uint(row, k, bits=1 if k in BITS else 32 if k in ("flags", "mode", "reset") else 64,
                 minimum=int(k in ("frame", "tick", "scene", "epoch", "cut")))
        expect(row, plan=1, flags=FLAGS[arm], mode=MODE[arm])
        require(row["reset"] <= 0xfff, "Unknown reset bit")
        result.append(row)
    return result


def check_chain(records, frames, arm):
    require(tuple(row["tick"] for row in frames) == window.TICKS, "Incomplete Hero history window")
    if arm == FULL:
        require(not records, "Full density has no planning pass")
        return dict(applicable=False, uploads=0, markedTicks=None, startupColdObserved=None,
                    startupInterventionAbsent=None, passed=None)
    require(len(records) == 120, "Missing or extra planning frames")
    start = frames[0]["frameSequence"]-104
    require(start > 0, "Invalid first frame")
    # Cold activation need not carry the exact reset mask of a later camera cut.
    # An absent mark alone gives no evidence that the old condition was exercised.
    startup_cold = records[0]["noProjection"] == 1 and records[0]["reset"] != 0
    marked, admitted, failures = [], [], []
    for tick, p in enumerate(records, 1):
        expect(p, tick=tick, frame=start+tick-1, request=max(0, tick-104), plan=1,
               flags=FLAGS[arm], mode=MODE[arm])
        cut = tick in window.CUTS
        trigger = eligible(p)
        if trigger:
            admitted.append(tick)
        if p["mark"]:
            marked.append(tick)
        checks = dict(mark=p["mark"] == int(trigger), scheduled=trigger == cut)
        if tick == 1:
            checks.update(noPrior=not any(p[k] for k in ("previous", "previousScene", "previousEpoch",
                           "previousCut", "source", "sampled", "committed", "abandoned", "qualified", "matched")),
                          noStartupMark=p["mark"] == 0, startupColdObserved=startup_cold)
        else:
            old = records[tick-2]
            checks.update(priorIdentity=all(p[src] == old[dst] for src, dst in (
                ("previous", "frame"), ("previousScene", "scene"), ("previousEpoch", "epoch"), ("previousCut", "cut"))),
                committedPrior=p["committed"] == p["qualified"] == 1 and not p["abandoned"],
                matchConsistent=not p["matched"] or p["scene"] == p["previousScene"],
                epoch=p["epoch"] == old["epoch"]+int(cut), cut=p["cut"] == old["cut"]+int(cut),
                reset=p["reset"] == (CUT_RESET if cut else 0))
            if tick == 2 or old["reset"]:
                checks["resetWasNotSampled"] = not p["sampled"]
        checks["validGuideSource"] = p["source"] == 0 or (
            arm != BASE and not p["noProjection"] and p["source"] == p["frame"]-1)
        if tick >= 105:
            row = frames[tick-105]
            checks["receipt"] = all(p[k] == row[other] for k, other in (
                ("frame", "frameSequence"), ("request", "requestId"), ("cut", "cameraCutRevision"),
                ("scene", "sourceSceneRevision"), ("epoch", "temporalEpoch"), ("reset", "historyResetReasons"),
                ("flags", "sceneGISamplingFlags")))
            if arm != BASE:
                checks["guide"] = p["source"] == row["sceneGI"]["sampling"]["adaptive"]["sourceFrame"]
            if tick > 105:
                prior = frames[tick-106]
                gi = prior["diffuseGI"]
                checks["previousPresentation"] = (p["sampled"] == int(gi["historySampled"]) and
                    p["committed"] == int(gi["historyCommitted"]) and p["previous"] == gi["historyFrameSequence"]
                    and p["abandoned"] == 0 and p["qualified"] == 1)
        if not all(checks.values()):
            failures.append(dict(tick=tick, failed=[k for k,v in checks.items() if not v], evidence=p))
    return dict(applicable=True, uploads=len(records), firstActivation=records[0], markedTicks=marked,
                eligibleTicks=admitted, noProjectionTicks=[p["tick"] for p in records if p["noProjection"]],
                unsampledPriorTicks=[p["tick"] for p in records if not p["sampled"]],
                startupColdObserved=startup_cold,
                startupInterventionAbsent=records[0]["mark"] == 0 and not any(t < 109 for t in marked),
                window=records[-16:], failures=failures,
                passed=not failures and marked == admitted == list(window.CUTS))


def registered(ledger, before, after, api):
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    own = f"{after}-trigger-{api}"
    owner, = (v for v in feature["verification"] if v["id"] == own)
    interpreter = re.match(r"^& '[^']+' -B -X utf8 ", owner["command"])
    require(interpreter, "Missing registered Python interpreter")
    python = interpreter[0]+"Tests/RenderQuality/Delivery/"
    versions = f"--before {before} --after {after} --backend {api}"
    dest = f"{HOME.as_posix()}/{own}.json"
    expect(owner, required=True, expectedArtifact=dest, command=python+f"cut_transition.py {versions} --output {dest}")
    receipts = {}

    def get(label, arguments, schema):
        path = f"{HOME.as_posix()}/{label}.json"
        task, = (v for v in feature["verification"] if v["id"] == label)
        record, = (e for e in feature["evidence"] if e["verificationId"] == label)
        expect(task, required=True, expectedArtifact=path, command=python+arguments+" --output "+path)
        expect(record, command=task["command"], artifact=path)
        raw = checked_bytes(scene.ROOT/path, record["artifactSha256"])
        saved = parse(raw)
        expect(saved, schema=schema, backend=api, evidenceComplete=True, errors=[], diagnosticOnly=True,
               performanceQualification=False, visualApproval=False)
        require(type(saved["passed"]) is bool and set(saved["shots"]) == set(depth.SHOTS), "Missing cut shot")
        expect(record, result="passed" if saved["passed"] else "failed", exitCode=0 if saved["passed"] else 1)
        receipts[label] = dict(artifact=path, sha256=digest(raw), command=task["command"],
                               passed=saved["passed"], exitCode=record["exitCode"])
        return saved

    windows = {}
    for prefix in (before, after):
        for kind, schema in (("window", "RVX.SceneGICutWindow.v1"), ("depth", "RVX.GICutDepth.v1")):
            label = f"{prefix}-{kind}-{api}"
            doc = get(label, f"gi_cut_{kind}.py --prefix {prefix} --backend {api}", schema)
            expect(doc, prefix=prefix)
            if kind == "window":
                windows[prefix] = doc
    paired = get(f"{after}-paired-{api}", "gi_cold_control.py "+versions, "RVX.ColdCutComparison.v1")
    expect(paired, before=before, after=after, limits=cold.audit.LIMITS)
    return receipts, windows, paired


def replay(ledger, before, after, api):
    receipts, windows, paired = registered(ledger, before, after, api)
    for prefix in (before, after):
        check = dict(prefix=prefix, backend=api, shots={}, errors=[])
        window.collect(check)
        for key, value in check.items():
            cold.same_record(value, windows[prefix][key], prefix+" "+key)
    # The original comparison also replays the two physical depth and age audits,
    # loader contracts, recovery, linear readbacks and every cut work counter.
    check = dict(before=before, after=after, backend=api, shots={}, errors=[])
    cold.collect(check)
    for key, value in check.items():
        cold.same_record(value, paired[key], "paired "+key)
    for index, prefix in enumerate((before, after)):
        expect(paired["inputs"][index], prefix=prefix,
               windowSha256=receipts[f"{prefix}-window-{api}"]["sha256"],
               depthSha256=receipts[f"{prefix}-depth-{api}"]["sha256"])
    return receipts, windows, paired


def pre_cut(a, b, comparison):
    """Compare the four observed pre-cut frames directly, separately from later history."""
    result = []
    for i, tick in enumerate(window.TICKS[:4]):
        x, y = a["frames"][i], b["frames"][i]
        expect(x, tick=tick)
        expect(y, tick=tick)
        stamps = comparison["frames"][i]
        expect(stamps, tick=tick)
        exact = {k:x["linear"][k]["plane"] == y["linear"][k]["plane"] for k in cold.stages.STAGES}
        for key, same in exact.items():
            expect(stamps["versionDelta"]["planes"][key], planeExact=same)
        rgb = [cold.audit.read_rgb(state, row) for state, row in ((a, x), (b, y))]
        pixels = int(np.count_nonzero((rgb[0] != rgb[1]).any(axis=2)))
        require((x["imageSha256"] == y["imageSha256"]) == (pixels == 0), "Inconsistent pre-cut image hashes")
        expect(stamps["versionDelta"]["rgb8"], differentPixels=pixels)
        checks = dict(linear=all(exact.values()), rgb8=pixels == 0, view=x["cutViewHex"] == y["cutViewHex"],
                      work=cold.capture.work(x) == cold.capture.work(y))
        result.append(dict(tick=tick, planes=exact, differentPixels=pixels, checks=checks, passed=all(checks.values())))
    return dict(frames=result, passed=all(item["passed"] for item in result))


def upload_trace(prefix, api, shot, arm, state, camera):
    key = f"{prefix}-{shot}-{arm}-{api}"
    expect(state, run=key, command=window.command_for(key, api, shot, arm))
    path = scene.CAPTURES/key/(cold.capture.SHOTS[shot]+"-deferred.log")
    log = checked_bytes(path, state["logSha256"])
    frames = state["frames"]
    records = parse_plans(log, arm)
    proof = check_chain(records, frames, arm)
    views = []
    for i, (tick, row) in enumerate(zip(window.TICKS, frames, strict=True)):
        cut = tick in window.CUTS
        expect(row, cameraCutProbe="offset-v2", tick=tick, requestId=i+1, sceneGISamplingFlags=FLAGS[arm],
               historyResetReasons=CUT_RESET if cut else 0, historySampled=not cut, historyCommitted=True)
        expect(row["diffuseGI"], historySampled=not cut, historyCommitted=True,
               frameSequence=row["frameSequence"], historyFrameSequence=row["frameSequence"])
        pose = depth.pose(bytes.fromhex(row["cutViewHex"]), row, camera)
        views.append(dict(tick=tick, frame=row["frameSequence"], eye=pose["eye"], viewSha256=pose["viewSha256"],
                          scene=row["sourceSceneRevision"], cut=row["cameraCutRevision"], epoch=row["temporalEpoch"]))
    return dict(run=key, studySha256=state["studySha256"], logSha256=state["logSha256"],
                windowSha256=state["windowSha256"], views=views, gate=proof)


def read_camera(host, shot):
    package = scene.BIN/"Assets"/matrix.PACKAGES[cold.capture.SHOTS[shot]]
    saved = Path(host["archive"])/package.relative_to(scene.BUILD)/"renderverse-samples.json"
    manifest = parse(checked_bytes(saved))
    entry, = (s for s in manifest["samples"] if s["id"] == cold.capture.SHOTS[shot])
    camera, = (c for c in entry["cameraBookmarks"] if c["id"] == "hero")
    return camera


def check_shot(name, before, after, api, windows, paired, hosts):
    comparison = paired["shots"][name]
    controls, trials = (windows[k]["shots"][name]["observations"] for k in (before, after))
    station_repeat.independent([*controls.values(), *trials.values()])
    for runs in (controls, trials):
        require(set(runs) == set(FLAGS), "Incomplete cut arms")
        window.verify_views(runs)
    cameras = [read_camera(h, name) for h in hosts]
    require(cameras[0] == cameras[1], "Changed Hero bookmark")
    arms = {}
    for arm in FLAGS:
        a, b = controls[arm], trials[arm]
        control = upload_trace(before, api, name, arm, a, cameras[0])
        trial = upload_trace(after, api, name, arm, b, cameras[1])
        original = comparison["arms"][arm]
        early = pre_cut(a, b, original)
        same_views = all(x["cutViewHex"] == y["cutViewHex"] for x, y in zip(a["frames"], b["frames"], strict=True))
        evidence = dict(before=control, after=trial, preCut=early, identicalViews=same_views,
                        originalMatched=original["matched"], triggerPassed=None, cutFrames=[])
        if arm != FULL:
            evidence["triggerPassed"] = control["gate"]["passed"] and trial["gate"]["passed"]
            for index, tick in enumerate(window.TICKS):
                if tick not in window.CUTS:
                    continue
                f = original["frames"][index]
                expect(f, tick=tick)
                # The control ignores the same mark. The candidate must show the
                # full receiver and physical workload, not just an uploaded flag.
                direct = cold.cold_work(arm, b["frames"][index], trials[FULL]["frames"][index])
                check = dict(controlActive=f["before"]["activeProbes"] > 0,
                             fullWork=direct["passed"] and f["cold"]["passed"],
                             transmissionAgreement=comparison["transmissionAgreement"][str(tick)]["passed"],
                             rawExact=f["newVsFull"]["rawExact"])
                evidence["cutFrames"].append(dict(tick=tick, checks=check, passed=all(check.values()),
                    additional=f["additional"], before=f["before"], after=f["after"], full=f["fullWork"],
                    rawExact=f["newVsFull"]["rawExact"], rgb8Exact=f["newVsFull"]["rgb8Exact"],
                    beforeRGB8=f["oldVsFull"]["rgb8"]["values"], afterRGB8=f["newVsFull"]["rgb8"]["values"]))
            evidence["postCutDrift"] = original["changedAfterCut"]
        arms[arm] = evidence
    checks = dict(views=all(s["identicalViews"] for s in arms.values()),
                  uploads=all(arms[k]["triggerPassed"] for k in MODE),
                  startupColdObserved=all(arms[k][v]["gate"]["startupColdObserved"]
                                          for k in MODE for v in ("before", "after")),
                  preCutExact=all(v["preCut"]["passed"] for v in arms.values()),
                  cutWorkAndRaw=all(len(arms[k]["cutFrames"]) == 2 and
                                    all(f["passed"] for f in arms[k]["cutFrames"]) for k in MODE),
                  originalExperiment=comparison["experimentPassed"])
    return dict(arms=arms, checks=checks, mechanismPassed=all(checks.values()),
                originalPassed=comparison["passed"], passed=all(checks.values()) and comparison["passed"])


def collect(result):
    before, after, api = result["before"], result["after"], result["backend"]
    require(before != after and all(re.fullmatch("cut56[a-z0-9-]+", p) for p in (before, after))
            and api in scene.APIS, "Invalid cut comparison labels")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    receipts, windows, paired = replay(ledger, before, after, api)
    result.update(receipts=receipts, inputChecks=paired["inputChecks"], programs=paired["programs"],
                  originalExperimentPassed=paired["experimentPassed"], originalComparisonPassed=paired["passed"],
                  originalWindows={k:dict(passed=v["passed"], history=v["historyRecoveryPassed"], rgb8=v["rgb8Passed"],
                        checks={name:s["checks"] for name,s in v["shots"].items()}) for k,v in windows.items()})
    hosts = [window.product(p, api, ledger) for p in (before, after)]
    for name in depth.SHOTS:
        try:
            result["shots"][name] = check_shot(name, before, after, api, windows, paired, hosts)
        except BAD as exc:
            result["errors"].append(f"{name}: {type(exc).__name__}: {exc}")
    for receipt in receipts.values():
        checked_bytes(scene.ROOT/receipt["artifact"], receipt["sha256"])
    require(hosts == [window.product(p, api, ledger) for p in (before, after)], "Changed cut archives")
    if result["errors"]:
        return
    shots = result["shots"].values()
    mechanism = all(paired["inputChecks"].values()) and paired["experimentPassed"] and all(s["mechanismPassed"] for s in shots)
    result.update(evidenceComplete=True, triggerPassed=all(s["checks"]["uploads"] for s in shots),
                  startupColdObserved=all(s["checks"]["startupColdObserved"] for s in shots),
                  startupInterventionAbsent=all(s["arms"][arm][version]["gate"]["startupInterventionAbsent"]
                    for s in shots for arm in MODE for version in ("before", "after")),
                  preCutExact=all(s["checks"]["preCutExact"] for s in shots), mechanismPassed=mechanism,
                  passed=mechanism and all(r["passed"] for r in receipts.values()) and all(s["passed"] for s in shots))


BAD = depth.BAD + (struct.error,)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--backend", required=True, choices=scene.APIS)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.CutTransition.v1", before=args.before, after=args.after, backend=args.backend,
                  errors=[], shots={}, evidenceComplete=False, triggerPassed=False, preCutExact=False,
                  startupInterventionAbsent=None, startupColdObserved=None,
                  mechanismPassed=False, passed=False, diagnosticOnly=True, performanceQualification=False,
                  visualApproval=False, scope="Private offset-v2. Each planning launch has 120 upload records. "
                  "Startup coverage requires a nonzero reset and unavailable projection on the first activation. "
                  "Only ticks 105-120 have independent presented image receipts. FULL has no plan or mark. "
                  "The prior match bit includes resource checks reported by the owner. Pre-cut exactness covers "
                  "105-108 only. Additional rays are work counts, not a performance result. Original image "
                  "and depth gates remain independent of trigger verification.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except BAD as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for shot, details in result["shots"].items():
        print(shot, details["checks"])
    if not result["passed"]:
        print(result["errors"] or "An original or transition gate failed")
        raise SystemExit(1)


if __name__ == "__main__":
    main()

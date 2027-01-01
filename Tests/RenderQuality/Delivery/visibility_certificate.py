"""Replay registered Gather controls and bind visibility certificates to presented frames."""
import argparse
import json
from pathlib import Path
import re

import gorge_retrace
import pack_equivalence as optical
from matrix import checked_bytes, digest, expect, parse, require, uint
import scene_transport as scene


GAT2 = 0x47415432
GVS2 = 0x47565332
LOCAL = ("generation", "structure")
ARM = dict(reference=0, repeat=0, trial=1)
FIELDS = ("frame", *LOCAL, "instances", "opaque", "filtered", "noncasters", "tag", "arm", "shadow")
# The GPU's high bit must differ between controls and trial. Check it per
# launch, not as part of the classification that must match across arms.
STABLE = tuple(k for k in FIELDS if k not in ("frame", *LOCAL, "arm"))
MARKER = "RVX_VIS_CERT"
LINE = re.compile(gorge_retrace.PREFIX + MARKER +
                  "".join(f" {k}=(?P<{k}>0|[1-9][0-9]*)" for k in FIELDS))


def labels(prefix):
    return dict(reference=prefix+"a", repeat=prefix+"r", trial=prefix+"b")


def registered(ledger, prefix, api):
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix) and api in scene.APIS, "Invalid study label")
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    label = f"{prefix}-compare-{api}"
    proof = f"{prefix}-proof-{api}"
    path = f"build/RVXBatch01/{label}.json"
    task, = (v for v in feature["verification"] if v["id"] == label)
    owner, = (v for v in feature["verification"] if v["id"] == proof)
    record, = (v for v in feature["evidence"] if v["verificationId"] == label)
    interpreter = re.match(r"^& '[^']+' -B -X utf8 ", owner["command"])
    require(interpreter, "Missing registered interpreter")
    python = interpreter[0]+"Tests/RenderQuality/Delivery/"
    dest = f"build/RVXBatch01/{proof}.json"
    expect(owner, required=True, expectedArtifact=dest, command=python+
           f"visibility_certificate.py --backend {api} --prefix {prefix} --output {dest}")
    expect(task, required=True, expectedArtifact=path, command=python+
           f"pack_equivalence.py --reference {prefix}a --repeat {prefix}r --trial {prefix}b --backend {api} --output {path}")
    expect(record, command=task["command"], artifact=path)
    raw = checked_bytes(scene.ROOT/path, record["artifactSha256"])
    report = parse(raw)
    expect(report, schema="RVX.GatherScheduleEquivalence.v1", backend=api, **labels(prefix),
           evidenceComplete=True, errors=[], diagnosticOnly=True, visualApproval=False, performanceQualification=False)
    require(set(report["shots"]) == set(optical.SHOTS), "Incomplete optical inventory")
    passed = all(s["passed"] for s in report["shots"].values())
    expect(report, passed=passed)
    expect(record, exitCode=0 if passed else 1, result="passed" if passed else "failed")
    return report, dict(label=label, sha256=digest(raw), command=task["command"], exitCode=record["exitCode"],
                        passed=passed)


def replay(ledger, prefix, api):
    report, receipt = registered(ledger, prefix, api)
    rebuilt = dict(**labels(prefix), backend=api, archives={}, isolation={}, shots={}, summary={}, errors=[])
    # Re-open archive inventories, ABI and loader keys, study and native evidence,
    # counters, rejection logs, full linear grids and actual PPMs, even for a failed gate.
    optical.collect(rebuilt)
    # Integer render-owner IDs are decimal JSON keys in the stored audit.
    for key, value in json.loads(json.dumps(rebuilt, allow_nan=False)).items():
        require(optical.fingerprint(value) == optical.fingerprint(report[key]), "Optical replay differs: "+key)
    require(set(rebuilt["archives"]) == set(optical.ROLES) and
            all(rebuilt["isolation"][x+"-"+y]["passed"] for x, y in optical.PAIRS), "Unverified shader isolation")
    return rebuilt, receipt


def packets(log, rows):
    """Join by absolute frame, not the position of a CPU log line in the stream."""
    entries, stages = {}, {}
    for line in log.decode("utf-8-sig", "replace").splitlines():
        if MARKER in line:
            match = LINE.fullmatch(line)
            require(match, "Malformed visibility certificate")
            values = {k: int(v) for k, v in match.groupdict().items()}
            for k in FIELDS:
                uint(values, k, bits=64 if k in ("frame", *LOCAL) else 32, minimum=int(k == "frame"))
            frame = values["frame"]
            require(frame not in entries, "Duplicate visibility frame")
            require(values["tag"] in (GAT2, GVS2), "Unknown GPU visibility tag")
            require(values["arm"] in (0, 1), "Invalid GPU visibility arm")
            entries[frame] = values
        elif "RVX_LINEAR_RESULT" in line:
            match = optical.linear.SUMMARY.fullmatch(line)
            require(match, "Malformed linear result")
            key = tuple(int(match[i]) for i in (1, 2, 3))
            require(key not in stages, "Duplicate linear result")
            stages[key] = (match[4], match[5])
    require(len(rows) == len(entries) == 3 and len(stages) == 15, "Incomplete certificate or plane inventory")
    records = []
    first = uint(rows[0], "frameSequence", minimum=1)
    for i, row in enumerate(rows):
        expect(row, frameSequence=first+i, requestId=i+1)
        frame = row["frameSequence"]
        require(frame in entries, "No certificate for the presented frame")
        for j, k in enumerate(optical.linear.STAGES):
            plane = row["linear"][k]
            require(stages.get((frame, i+1, j)) == (plane["plane"], plane["grid"]),
                    "Wrong linear frame, request or payload for "+k)
        records.append(entries[frame])
    return records


def proof(row, cert, room, role):
    require(role in ARM, "Unknown visibility role")
    expect(cert, arm=ARM[role])
    stats = row["sceneGI"]
    expect(row, sceneGISamplingFlags=65, sceneGISamples=1, sceneGIRequest="diffuse")
    expect(stats["sampling"], flags=65, version=2, samples=1)
    expect(row["diffuseGI"], frameSequence=cert["frame"], historyFrameSequence=cert["frame"],
           historySampled=True, historyCommitted=True)
    expect(row, frameSequence=cert["frame"])
    actual = uint(stats, "shadowRays", bits=32)
    expect(row["physical"], shadowRays=actual, shadowVisible=stats["shadowVisible"],
           lightEvaluations=stats["lightEvaluations"], shadowTruncated=0)
    # Count receiver-to-light visibility segments, not AnyHit invocations. The
    # unlit room is a zero-work control even when its TLAS received the tag.
    qualified = cert["tag"] == GVS2
    checks = dict(nonzeroIdentity=all(cert[k] > 0 for k in LOCAL),
                  instanceRows=cert["instances"] == stats["materials"] and 0 < cert["instances"] <= 1 << 24,
                  classification=cert["opaque"]+cert["filtered"] == cert["instances"],
                  noncasters=cert["noncasters"] <= (cert["filtered"] if qualified else cert["instances"]),
                  opaqueRows=cert["opaque"] > 0, certifiedEcho=qualified,
                  shadowBound=cert["shadow"] == actual,
                  sceneWork=(actual == stats["shadowVisible"] == stats["lightEvaluations"] == 0 if room
                             else 0 < stats["shadowVisible"] <= actual and stats["lightEvaluations"] > 0))
    passed = all(checks.values())
    return dict(**cert, tick=row["tick"], requestId=row["requestId"], sceneRevision=row["sourceSceneRevision"],
                version="GVS2" if qualified else "GAT2", observedShadowRays=actual,
                policy="native classification allowed" if qualified and cert["arm"] == 1 else "forced AnyHit",
                lightEvaluations=stats["lightEvaluations"], shadowVisible=stats["shadowVisible"],
                zeroShadowControl=room, shadowCovered=passed and actual > 0, checks=checks, passed=passed)


def read_run(prefix, api, shot, role, product, state):
    run = f"{labels(prefix)[role]}-{shot}-{optical.capture.BASE}-{api}"
    expect(state, run=run, shaderFixtureSha256=product["shaderFixtureSha256"])
    rows = state["frames"]
    ticks = optical.audit.TICKS if shot == "window" else (118, 119, 120)
    require(tuple(r["tick"] for r in rows) == ticks, "Wrong presentation window")
    log = scene.CAPTURES/run/(optical.capture.SHOTS[shot]+"-deferred.log")
    records = packets(checked_bytes(log, state["logSha256"]), rows)
    frames = [proof(row, cert, shot == "hero-room", role) for row, cert in zip(rows, records, strict=True)]
    return dict(run=run, command=state["command"], archiveSha256=product["archiveSha256"],
                executableSha256=product["executableSha256"], sourceCommit=state["sourceCommit"],
                shaderFixtureSha256=state["shaderFixtureSha256"], shaderInventorySha256=state["shaderInventorySha256"],
                assetsSha256=optical.fingerprint(state["assets"]), studySha256=state["studySha256"],
                **{k: state[k] for k in optical.audit.event.PINS},
                expectedArm=ARM[role],
                frames=frames, passed=all(f["passed"] for f in frames))


def compare(a, b, original):
    expect(original, reference=a["run"], trial=b["run"])
    frames = []
    for x, y, old in zip(a["frames"], b["frames"], original["frames"], strict=True):
        expect(y, tick=x["tick"], requestId=x["requestId"])
        expect(old, tick=x["tick"], localSequences=[x["frame"], y["frame"]])
        changed = optical.differences(x, y, STABLE)
        local = optical.differences(x, y, LOCAL)
        cert = not changed and x["passed"] and y["passed"]
        frames.append(dict(tick=x["tick"], arms=[x["arm"], y["arm"]],
                           localSequences=old["localSequences"], localDifferences=local,
                           stableDifferences=changed, certificatesMatch=cert, opticalPassed=old["passed"],
                           opticalChecks=old["checks"], differentPixels=old["differentPixels"],
                           firstChangedPlane=old["firstChangedPlane"], passed=cert and old["passed"]))
    require(len(frames) == 3, "Incomplete paired certificate inventory")
    valid = all(f["certificatesMatch"] for f in frames)
    return dict(reference=a["run"], trial=b["run"], frames=frames, certificatesMatch=valid,
                inputDifferences=original["inputDifferences"], opticalPassed=original["passed"],
                passed=valid and original["passed"] and all(f["passed"] for f in frames))


def summarize(shots):
    role_totals = {}
    for role in optical.ROLES:
        rows = [s["observations"][role]["frames"] for s in shots.values()]
        frames = [f for group in rows for f in group]
        require(len(frames) == 15, "Missing visibility frames")
        role_totals[role] = dict(frames=len(frames), expectedArm=ARM[role],
            matchingArm=sum(f["arm"] == ARM[role] for f in frames), gvs2=sum(f["tag"] == GVS2 for f in frames),
            fallback=sum(f["tag"] == GAT2 for f in frames),
            zeroShadowControls=sum(f["zeroShadowControl"] and f["passed"] for f in frames),
            shadowCovered=sum(f["shadowCovered"] for f in frames),
            actualShadowRays=sum(f["observedShadowRays"] for f in frames),
            coveredShadowRays=sum(f["observedShadowRays"] for f in frames if f["shadowCovered"]),
            failedTicks={k:[f["tick"] for f in s["observations"][role]["frames"] if not f["passed"]]
                         for k, s in shots.items()})
    covered = all(v["matchingArm"] == v["gvs2"] == 15 and v["zeroShadowControls"] == 3 and v["shadowCovered"] == 12 and
                  v["coveredShadowRays"] > 0 for v in role_totals.values())
    pairs = [p for shot in shots.values() for p in shot["comparisons"].values()]
    require(len(pairs) == 15, "Incomplete pair inventory")
    return dict(roles=role_totals, coveragePassed=covered, stableCertificates=all(p["certificatesMatch"] for p in pairs),
                localDifferencePairFrames=sum(bool(f["localDifferences"]) for p in pairs for f in p["frames"]))


def collect(result):
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    prefix, api = result["prefix"], result["backend"]
    report, receipt = replay(ledger, prefix, api)
    result.update(optical=receipt, opticalSummary=report["summary"], isolation=report["isolation"])
    for shot in optical.SHOTS:
        source = report["shots"][shot]
        output = result["shots"][shot] = dict(observations={}, comparisons={}, opticalPassed=source["passed"], passed=False)
        runs = output["observations"]
        for role in optical.ROLES:
            try:
                runs[role] = read_run(prefix, api, shot, role, report["archives"][role], source["observations"][role])
            except optical.BAD as exc:
                result["errors"].append(f"{shot} {role}: {optical.error(exc)}")
        for x, y in optical.PAIRS:
            key = x+"-"+y
            if x in runs and y in runs:
                output["comparisons"][key] = compare(runs[x], runs[y], source["comparisons"][key])
        output["passed"] = len(output["comparisons"]) == 3 and all(p["passed"] for p in output["comparisons"].values())
    if result["errors"]:
        return
    summary = summarize(result["shots"])
    result.update(summary=summary, evidenceComplete=True, passed=receipt["passed"] and summary["coveragePassed"]
                  and summary["stableCertificates"] and all(s["passed"] for s in result["shots"].values()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backend", choices=scene.APIS, required=True)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GatherVisibilityCertificate.v1", prefix=args.prefix, backend=args.backend,
        diagnosticOnly=True, performanceQualification=False, visualApproval=False, evidenceComplete=False,
        passed=False, errors=[], shots={}, scope="Each launch reports the prepared TLAS generation and structure "
        "hash locally. They are not independently reconstructed. GVS2 echoes eligibility on both control and "
        "trial shaders. The GPU arm bit identifies the compiled variant even on fallback. GAT2 always forces "
        "AnyHit. Only trial GVS2 may select native classification. The room exercises "
        "zero shadow rays. Segment counts and row classifications do not measure AnyHit calls, actual opaque "
        "intersections or savings. All original comparison failures remain failures.")
    with args.output.open("x", encoding="utf8") as stream:
        try:
            collect(result)
        except optical.BAD as exc:
            result["errors"].append(optical.error(exc))
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")
    print(result.get("summary", result["errors"]))
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

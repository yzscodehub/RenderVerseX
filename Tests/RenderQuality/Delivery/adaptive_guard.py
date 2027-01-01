"""Replay the zero-donor guard on recorded, unfiltered adaptive observations."""
import argparse
import json
from pathlib import Path
import re
import struct

import numpy as np

import adaptive_capture as capture
import adaptive_pairs as pairs
import gorge_first_hit as first
import gorge_sampling as audit
from matrix import checked_bytes, digest, expect, parse, require
import scene_transport as scene
import screen_programs as programs


OBSERVE, REUSE = pairs.ARMS
VERSIONS = ("before", "after")
DARK_CLASSES = {"oneDark": 1, "bothDark": 2}


def verify_programs(old, new):
    require(old.keys() == new.keys() and len(old) == 170, "Unexpected program inventory")
    changed = {}
    old_codes = {v["codeSha256"] for v in old.values()}
    for name, a in old.items():
        b = new[name]
        expect(b, asset=a["asset"], entry=a["entry"])
        fields = [k for k in programs.FIELDS if a[k] != b[k]]
        if a["asset"] == programs.ADAPTIVE:
            for item in (a, b):
                expect(item, target="lib_6_3", export=a["entry"], defines=[])
            require(fields == ["codeSha256"] and b["codeSha256"] not in old_codes and
                    a["entry"] not in changed, "Expected changed adaptive code only: " + name)
            changed[a["entry"]] = dict(path=name, before=a["codeSha256"], after=b["codeSha256"])
        else:
            require(not fields and a["runtimeIdentity"] == b["runtimeIdentity"],
                    "Unrelated runtime program changed: " + name)
    require(changed.keys() == programs.ENTRIES and
            sum(v["asset"] == programs.ADAPTIVE_PLAN for v in old.values()) == 1, "Missing adaptive stage")
    library = {}
    for tag in VERSIONS:
        codes = {entry[tag] for entry in changed.values()}
        require(len(codes) == 1, f"Mixed {tag} adaptive library exports")
        library[tag] = codes.pop()
    return dict(programs=170, unchangedRuntimeIdentities=166, librarySha256=library, changed=changed)


def packages(prefixes, ledger):
    archives = [programs.load(prefix, ledger) for prefix in prefixes]
    hosts = [{k: v for k, v in files.items() if programs.FIXTURES not in Path(k).parents} for _, files in archives]
    host = scene.EXE.relative_to(scene.BUILD).as_posix()
    require(host in hosts[0] and len(hosts[0]) == 9 and hosts[0] == hosts[1], "Host, catalog or manifest drift")
    return dict(hostAndCatalogs=hosts[0], archives=[digest(checked_bytes(root/"index.json")) for root, _ in archives],
                backends={api: verify_programs(*(programs.adaptive_inventory(root, pins, scene.history.BACKENDS[api])
                                               for root, pins in archives)) for api in scene.APIS})


def dark_count(sample):
    """Count donors without any positive RGB channel. Alpha and signed zero do not contribute."""
    rgb = sample["donors"][:, :, :3].view("<f2")
    return (~np.any(rgb > 0, axis=2)).sum(axis=1)


def classify(samples):
    """Pool the exact held-out sites. A rejected group would instead trace both sites."""
    counts = np.concatenate([dark_count(s) for s in samples])
    pooled = {k: np.concatenate([s[k] for s in samples]) for k in ("estimate", "held", "masked")}
    output = dict(safeQuads=len(counts), oneDark=int((counts == 1).sum()), bothDark=int((counts == 2).sum()),
                  predictedSafe=int((counts == 0).sum()), all=pairs.held_out([pooled]))
    for name, include in (("dark", counts > 0), ("kept", counts == 0),
                          ("oneDarkSites", counts == 1), ("bothDarkSites", counts == 2)):
        output[name] = pairs.held_out([{key: values[include] for key, values in pooled.items()}])
    # A fixed denominator separates removing a dark pair from simply changing
    # the subset on which the mean is computed. Never extrapolate to a frame.
    if len(counts):
        def error(group):
            score = output[group]["all"]
            return score["predictedEnergy"] - score["actualEnergy"] if score["observed"] else 0.
        total = output["all"]["all"]["actualEnergy"]
        output["originalSites"] = dict(pixels=2*len(counts), actualEnergy=total, originalError=error("all"),
            removedError=error("dark"), predictedRemainingError=error("kept"),
            predictedRelativeChange=error("kept")/total if total else None)
    return output


def rule(sample, row):
    counts = dark_count(sample)
    violations = sample["ids"][counts != 0]
    return dict(tick=row["tick"], safeQuads=len(counts), zeroDonorQuads=len(violations),
                firstViolation=int(violations[0]) if len(violations) else None,
                nonzeroDonors=not len(violations) if len(counts) else None,
                passed=bool(len(counts) and not len(violations) and row["pairEvidence"]["passed"]))


def replay(old_map, new_map, old, new):
    """Only a previous safe decision can change, and only from safe (3) to variance (2)."""
    counts = dark_count(old)
    dark = counts > 0
    rejected = old["ids"][dark]
    retained = old["ids"][~dark]
    expected = old_map.copy()
    # Multiple rejected groups can share one word. Indexed ^= loses updates.
    np.bitwise_xor.at(expected[:, 6], rejected//16, np.uint32(1) << (2*(rejected%16)).astype(np.uint32))
    delta = capture.decision_delta(expected, new_map)
    ids = old["ids"]
    original = (old_map[ids//16, 6] >> (2*(ids%16)).astype(np.uint32)) & 3
    require(np.all(original == 3), "Expected original safe decision for every donor pair")
    decisions = (new_map[ids//16, 6] >> (2*(ids%16)).astype(np.uint32)) & 3
    actual_rejected = ids[decisions == 2]
    transitions = {key: dict(predicted=int((counts == value).sum()),
                             actual=int(((counts == value) & (decisions == 2)).sum()))
                   for key, value in DARK_CLASSES.items()}
    checks = dict(tileBytesExact=bool(np.array_equal(expected, new_map)),
                  rejectedIdsExact=bool(np.array_equal(rejected, actual_rejected)),
                  safeIdsExact=bool(np.array_equal(retained, new["ids"])),
                  diagonalExact=bool(np.array_equal(old["diagonal"][~dark], new["diagonal"])),
                  materialClassExact=bool(np.array_equal(old["masked"][~dark], new["masked"])),
                  donorBytesExact=bool(np.array_equal(old["donors"][~dark], new["donors"])),
                  heldBytesExact=bool(np.array_equal(old["held"][~dark], new["held"])))
    return dict(predictedRejected=len(rejected), observedRejectedFromOldSafe=len(actual_rejected),
                darkTransitions=transitions,
                predictedSafe=len(retained), observedSafe=len(new["ids"]),
                missingRejected=np.setdiff1d(rejected, actual_rejected).tolist(),
                unexpectedRejected=np.setdiff1d(actual_rejected, rejected).tolist(),
                missingSafe=np.setdiff1d(retained, new["ids"]).tolist(),
                unexpectedSafe=np.setdiff1d(new["ids"], retained).tolist(),
                rejectedIdsSha256=digest(rejected.astype("<u4").tobytes()),
                expectedMapSha256=digest(expected.tobytes()), differences=delta,
                checks=checks, passed=all(checks.values()))


def pair_frames(before, after):
    x, earlier, a = before
    y, later, b = after
    # Code and fixture pins should differ. Host and asset archives must
    # already match, and each study has been checked against its own program.
    inputs = [k for k in audit.matched_inputs(x, y) if k not in ("shaderInventorySha256", "shaderFixtureSha256")]
    inputs += audit.differences(x, y, ("passes", "deterministicSeed"))
    frames = []
    for u, v, first_map, last_map, left, right in zip(x["frames"], y["frames"], earlier, later, a, b, strict=True):
        old, new = u["adaptiveResult"], v["adaptiveResult"]
        mismatch = inputs + audit.matched_frame(u, v) + audit.differences(
            u, v, ("sourceSceneRevision", "executedObjectIdHash", "transparentOrderHash"))
        mismatch.extend(audit.differences(old, new, ("tick", "request", "seed", "mode", "raw", "plan")))
        if bool(old["previous"]) != bool(new["previous"]):
            mismatch.append("guideAvailable")
        if not np.array_equal(first_map[:, :4], last_map[:, :4]):
            mismatch.append("originalPlanBytes")
        initial, final = capture.work(u), capture.work(v)
        mismatch += ["work."+k for k in audit.differences(initial, final, initial)]
        # No filtering by the outcome under test. A selection or retained
        # sample discrepancy on a matched source must fail exact replay.
        decision = None if mismatch else replay(first_map, last_map, left, right)
        frames.append(dict(tick=u["tick"], pairable=not mismatch, drift=mismatch,
                           displayExact=u["imageSha256"].lower() == v["imageSha256"].lower(),
                           replay=decision, passed=decision is not None and decision["passed"]))
    return frames


def observe_version(prefix, api, shot, product, ledger, guarded):
    bound, states, errors = {}, {}, []
    result = dict(prefix=prefix, arms=states, errors=errors, evidenceComplete=False, passed=False)
    for arm in pairs.ARMS:
        run = f"{prefix}-{shot}-{arm}-{api}"
        try:
            state, raw = capture.capture(run, api, shot, arm, ledger, product)
            maps, samples = pairs.analyze_arm(raw, state, capture.MODES[arm])
            bound[arm] = state, maps, samples
            frames = []
            for row, sample in zip(state["frames"], samples, strict=True):
                summary = dict(tick=row["tick"], result=row["adaptiveResult"], evidence=row["pairEvidence"])
                if arm == OBSERVE:
                    summary["selection"] = classify([sample])
                if guarded:
                    summary["rule"] = rule(sample, row)
                frames.append(summary)
            states[arm] = dict(run=run, studySha256=state["studySha256"], logSha256=state["logSha256"],
                               windowSha256=state["windowSha256"], frames=frames,
                               sameFramePassed=state["sameFramePassed"])
            if arm == OBSERVE:
                result["selection"] = classify(samples)
        except first.BAD_EVIDENCE as exc:
            errors.append(f"{run}: {type(exc).__name__}: {exc}")
    if errors:
        return result, bound.get(OBSERVE)
    if guarded:
        result["rulePassed"] = all(f["rule"]["passed"] for state in states.values() for f in state["frames"])
    result["sameFramePassed"] = all(state["sameFramePassed"] for state in states.values())
    try:
        (x, a, old), (y, b, new) = (bound[k] for k in pairs.ARMS)
        result["drift"] = [pairs.drift(u, v, one, two) for u, v, one, two in zip(
            x["frames"], y["frames"], old, new, strict=True)]
        comparison = result["comparison"] = capture.compare(shot, OBSERVE, REUSE, {OBSERVE:x, REUSE:y},
                                                           {OBSERVE:a, REUSE:b})
        result["independentLaunchPassed"] = comparison["passed"] and all(d["passed"] for d in result["drift"])
        result["evidenceComplete"] = True
        result["passed"] = result.get("rulePassed", True) and result["sameFramePassed"] and result["independentLaunchPassed"]
    except first.BAD_EVIDENCE as exc:
        errors.append(f"{prefix}/{api}/{shot}: {type(exc).__name__}: {exc}")
    return result, bound[OBSERVE]


def inspect_shot(prefixes, api, shot, products, ledger):
    result = dict(scene=capture.SHOTS[shot], view="walkthrough" if shot == "window" else "hero",
                  evidenceComplete=False, passed=False, errors=[], frames=[])
    observations = []
    for tag, prefix, product in zip(VERSIONS, prefixes, products, strict=True):
        evidence, observation = observe_version(prefix, api, shot, product, ledger, tag == "after")
        result[tag] = evidence
        result["errors"].extend(evidence["errors"])
        observations.append(observation)
    if all(value is not None for value in observations):
        try:
            frames = result["frames"] = pair_frames(*observations)
            matched = [f for f in frames if f["pairable"]]
            result.update(pairableFrames=len(matched), driftTicks=[f["tick"] for f in frames if not f["pairable"]],
                          matchedReplayPassed=all(f["passed"] for f in matched) if matched else None,
                          strictPairPassed=len(frames) == 3 and all(f["passed"] for f in frames))
        except first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{api}/{shot}: {type(exc).__name__}: {exc}")
    result["evidenceComplete"] = not result["errors"] and all(result[tag]["evidenceComplete"] for tag in VERSIONS)
    result["passed"] = (result["evidenceComplete"] and result["strictPairPassed"] and
                        all(result[tag]["passed"] for tag in VERSIONS))
    return result


def summarize_backend(shots):
    # Bright controls remain useful. Only an exact replay of a matched source
    # can demonstrate an actual transition from safe to rejected on this API.
    paired = [f for s in shots for f in s["frames"] if f["pairable"]]
    coverage = {}
    for key in DARK_CLASSES:
        transitions = [(f["replay"]["darkTransitions"][key], f["passed"]) for f in paired]
        verified = sum(t["actual"] for t, passed in transitions if passed)
        coverage[key] = dict(predicted=sum(t["predicted"] for t, _ in transitions),
                             actual=sum(t["actual"] for t, _ in transitions),
                             verified=verified, covered=verified > 0)
    covered = any(c["covered"] for c in coverage.values())
    return dict(pairableFrames=len(paired), darkCoverage=coverage, darkCoveragePassed=covered,
                rulePassed=all(s["after"]["rulePassed"] for s in shots),
                strictPairPassed=all(s["strictPairPassed"] for s in shots),
                independentLaunchPassed=all(s[tag]["independentLaunchPassed"] for s in shots for tag in VERSIONS),
                passed=covered and all(s["passed"] for s in shots))


def collect(result):
    prefixes = [result[tag] for tag in VERSIONS]
    require(prefixes[0] != prefixes[1] and all(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", p) for p in prefixes),
            "Need two distinct registered archives")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    package = result["programs"] = packages(prefixes, ledger)
    for api in scene.APIS:
        group = result["backends"][api] = dict(shots={}, evidenceComplete=False, passed=False)
        try:
            products = [first.product(p, api, ledger) for p in prefixes]
            require([p["archiveSha256"] for p in products] == package["archives"], "Archive identity mismatch")
            for shot in capture.SHOTS:
                item = group["shots"][shot] = inspect_shot(prefixes, api, shot, products, ledger)
                result["errors"].extend(item["errors"])
            require([first.product(p, api, ledger) for p in prefixes] == products, "Archive changed during guard audit")
            shots = group["shots"].values()
            if all(s["evidenceComplete"] for s in shots):
                group.update(evidenceComplete=True, **summarize_backend(shots))
        except first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{api}: {type(exc).__name__}: {exc}")
    backends = result["backends"].values()
    result["evidenceComplete"] = not result["errors"] and all(b["evidenceComplete"] for b in backends)
    if result["evidenceComplete"]:
        result["pairableFrames"] = sum(b["pairableFrames"] for b in backends)
        for key in ("rulePassed", "strictPairPassed", "independentLaunchPassed", "darkCoveragePassed", "passed"):
            result[key] = all(b[key] for b in backends)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.AdaptiveGuard.v1", before=args.before, after=args.after, evidenceComplete=False,
                  passed=False, visualApproval=False, performanceQualification=False, backends={}, errors=[],
                  scope="Observe held-out sites only. Dark means either donor has no positive RGB component. "
                        "Energy is the sum of pre-exposed RGB16F components at 1/16 scale, not whole-frame energy. "
                        "Errors are estimates minus the two real samples. Original-sites prediction traces rejected "
                        "sites exactly. Independent drift disqualifies strict replay. Each backend requires at least "
                        "one verified dark 3-to-2 transition on a matched frame. No bias or timing approval.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except first.BAD_EVIDENCE + (struct.error,) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for api, group in result["backends"].items():
        print(api, group.get("pairableFrames"), group.get("rulePassed"), group.get("strictPairPassed"),
              group.get("darkCoverage"))
    for error in result["errors"]:
        print(error)
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

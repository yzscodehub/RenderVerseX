"""Audit archived GTAO programs and two independent six-launch Gorge observation sets."""
import argparse
from itertools import product
import json
from pathlib import Path
import re
import struct

import numpy as np

import camera_programs as camera
import gi_velocity_repeat as velocity
from matrix import checked_bytes, digest, expect, parse, require
import pack_equivalence as inventory
import scene_transport as scene


HOME = Path("build/RVXBatch01")
ASSET = "Lighting/GTAO.hlsl"
CHANGED = ("PSHorizon", "PSBilateralHorizontal", "PSBilateralVertical", "PSTemporal")
BILATERAL = ("PSBilateralHorizontal", "PSBilateralVertical")
ENTRIES = ("PSSurface", *CHANGED)
IDENTITY = ("asset", "entry", "target", "export", "defines", "keySha256", "permutationSha256", "reflectionSha256")
PLANES = camera.PLANES
# PSHorizon reads the prepared device depth and normal field. Require a
# matching source depth and full GTAO constants too. Velocity and the prior
# visibility history belong to the later temporal stage.
HORIZON_INPUTS = ("deviceDepth", "preparedDepth", "gbuffer1")


def pixel_entry(raw, expected):
    """Check the compiled fragment entry independently of the outer names."""
    offset, size = struct.unpack_from("<QQ", raw, 104)
    code = raw[offset:offset+size]
    require(len(code) == size and size >= 20 and size % 4 == 0 and
            struct.unpack_from("<I", code)[0] == 0x07230203, "Malformed GTAO SPIR-V")
    cursor, entries = 20, []
    while cursor < size:
        word, = struct.unpack_from("<I", code, cursor)
        end = cursor + 4*(word >> 16)
        require(cursor < end <= size, "Bad GTAO SPIR-V instruction")
        if word & 65535 == 15:
            require(end-cursor >= 16, "Short GTAO entry")
            model, = struct.unpack_from("<I", code, cursor+4)
            name, nul, _ = code[cursor+12:end].partition(b"\0")
            require(nul, "Unterminated GTAO entry")
            entries.append((model, name))
        cursor = end
    require(entries == [(4, expected.encode("ascii"))], "Wrong GTAO fragment entry "+expected)


def targets(programs, api):
    require(api in scene.APIS, "Unknown backend")
    selected = {p["entry"]: k for k, p in programs.items() if p["asset"] == ASSET}
    require(set(selected) == set(ENTRIES) and sum(p["asset"] == ASSET for p in programs.values()) == len(ENTRIES),
            "Missing, additional or duplicate GTAO entry")
    for entry, path in selected.items():
        expect(programs[path], export=entry, target="ps_6_0",
               defines=[("RVX_FULLSCREEN_UV_Y_MATCHES_CLIP_Y", "1" if api == "vulkan" else "0")])
    return selected


def inspect(host, api):
    # Recheck all loader keys and payload identities, including the unchanged
    # CameraVelocity program and its actual Vulkan entry.
    pins, programs, _ = camera.inspect(host, api)
    for entry, path in targets(programs, api).items():
        raw = checked_bytes(Path(host["archive"])/path, pins[path])
        inventory.loader(path, raw, programs[path], scene.history.BACKENDS[api])
        require(struct.unpack_from("<I", raw, 24)[0] == 16, "GTAO must be a pixel stage")
        if api == "vulkan":
            pixel_entry(raw, entry)
    return pins, programs


def isolate(before, after, api, step=None):
    require(step in (None, "bilateral", "search"), "Invalid GTAO step")
    (left, old), (right, new) = before, after
    require(len(left) == 353 and left.keys() == right.keys() and len(old) == 170 and old.keys() == new.keys(),
            "Different archive or shader inventory")
    packages = {k: v for k, v in left.items() if k.startswith("Samples/") and k != inventory.HOST}
    require(len(packages) == 8 and left[inventory.HOST] == right[inventory.HOST] and
            all(v == right[k] for k, v in packages.items()), "Host or asset inputs changed")
    paths = targets(old, api)
    require(paths == targets(new, api), "Changed GTAO paths")
    changed = {None: CHANGED, "bilateral": BILATERAL, "search": ("PSHorizon",)}[step]
    allowed = {paths[k] for k in changed} if api == "vulkan" else set()
    changes, container_only = {}, []
    for path, x in old.items():
        y = new[path]
        expect(y, **{k: x[k] for k in IDENTITY})
        if path in allowed:
            require(x["codeSha256"] != y["codeSha256"] and x["runtimeIdentity"] != y["runtimeIdentity"]
                    and left[path] != right[path], "Missing isolated code change "+path)
            changes[path] = x["entry"]
        else:
            expect(y, codeSha256=x["codeSha256"], runtimeIdentity=x["runtimeIdentity"])
            if left[path] != right[path]:
                container_only.append(path)
    entries = {k:dict(path=p, before=old[p]["codeSha256"], after=new[p]["codeSha256"],
                      identity={f:old[p][f] for f in IDENTITY}) for k,p in paths.items()}
    return dict(programs=len(old), unchangedRuntime=len(old)-len(changes), changed=changes, entries=entries,
                abi=17, stage=16, containerOnly=container_only, assetPins=packages, hostSha256=left[inventory.HOST])


def commands(ledger, before, after, prefix, step=None):
    require(step in (None, "bilateral", "search") and prefix in (before, after), "Invalid audit identity")
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    owner, = (v for v in feature["verification"] if v["id"] == after+"-programs")
    label = prefix+"-velocity"
    task, = (v for v in feature["verification"] if v["id"] == label)
    record, = (e for e in feature["evidence"] if e["verificationId"] == label)
    match = re.match(r"^& '[^']+' -B -X utf8 ", owner["command"])
    require(match, "Missing registered interpreter")
    python = match[0]+"Tests/RenderQuality/Delivery/"
    dest, path = f"{HOME.as_posix()}/{after}-programs.json", f"{HOME.as_posix()}/{label}.json"
    option = f" --step {step}" if step is not None else ""
    expect(owner, required=True, expectedArtifact=dest,
           command=python+f"occlusion_programs.py --before {before} --after {after}{option} --output {dest}")
    expect(task, required=True, expectedArtifact=path,
           command=python+f"gi_velocity_repeat.py --prefix {prefix} --count 6 --output {path}")
    expect(record, command=task["command"], artifact=path)
    return task, record, path


def registered(ledger, before, after, prefix, step=None):
    task, record, path = commands(ledger, before, after, prefix, step)
    raw = checked_bytes(scene.ROOT/path, record["artifactSha256"])
    doc = parse(raw)
    expect(doc, schema="RVX.GorgeVelocityRepeat.v1", prefix=prefix, backend="vulkan", count=6, pairFrames=45,
           evidenceComplete=True, errors=[], diagnosticOnly=True, performanceQualification=False, visualApproval=False)
    require(len(doc["observations"]) == 6 and len(doc["comparisons"]) == 15, "Incomplete velocity evidence")
    passed = all(p["passed"] for p in doc["comparisons"])
    expect(doc, passed=passed)
    expect(record, exitCode=0 if passed else 1, result="passed" if passed else "failed")
    return doc, dict(artifact=path, sha256=digest(raw), command=task["command"], result=record["result"],
                     exitCode=record["exitCode"])


def replay(ledger, before, after, prefix, step=None):
    saved, receipt = registered(ledger, before, after, prefix, step)
    rebuilt = dict(prefix=prefix, count=6, backend="vulkan", observations=[], comparisons=[],
                   errors=[], evidenceComplete=False, passed=False)
    velocity.collect(rebuilt)
    for key, value in json.loads(json.dumps(rebuilt, allow_nan=False)).items():
        require(inventory.fingerprint(value) == inventory.fingerprint(saved[key]), "Velocity replay differs: "+key)
    host = velocity.ao.capture.first.product(prefix, "vulkan", ledger)
    expect(host, executableSha256=rebuilt["executableSha256"], archiveSha256=rebuilt["archiveSha256"])
    runs = [velocity.read(prefix, i, ledger, host) for i in range(1, 7)]
    for expected, ((state, _, _), _) in zip(rebuilt["observations"], runs, strict=True):
        require(inventory.fingerprint(state) == inventory.fingerprint(expected), "Changed launch data")
    return host, runs, rebuilt, receipt


def compact(pair, cross):
    result = camera.compact(pair, cross)
    result["programDifferences"] = sorted(set(pair["inputDifferences"]) & camera.SHADER_INPUTS) if cross else []
    for row, frame in zip(result["frames"], pair["frames"], strict=True):
        checks, planes = frame["checks"], frame["planes"]
        require(len(planes) == 21 and frame["passed"] == all(checks.values()) and
                checks["physicalWork"] == (not frame["changedWork"]) and
                checks["rgb8"] == (frame["differentPixels"] == 0), "Inconsistent frame checks")
        exact = {k: planes[k]["planeExact"] for k in PLANES}
        require((not frame["passed"] or all(exact.values())) and all(type(v) is bool for v in exact.values()) and
                all(not exact[k] or planes[k]["changedTiles"] == 0 for k in PLANES),
                "Changed grid on an equal plane")
        same = (not result["inputDifferences"] and checks["matchedFrame"] and checks["sceneOrder"] and
                checks["constants"] and checks["surfaceDepthCopy"] and all(exact[k] for k in HORIZON_INPUTS))
        # The first current-frame horizon is independent of previous AO history.
        # Prior AO may already reflect the other implementation at tick 897.
        prior = all(exact[k] for k in velocity.ao.PREVIOUS)
        row.update(sameHorizonInputs=same, priorAOExact=prior, planeExact=exact,
                   historyLinkObserved=frame["historyLinkObserved"], historyLinks=checks.get("historyLinks"),
                   checks=checks, changedFrame=frame["changedFrame"], changedOrder=frame["changedOrder"],
                   firstChangedAO=frame["firstChangedAO"], firstChangedGI=frame["firstChangedGI"],
                   horizon=planes["horizon"], finalAO=planes["temporalVisibility"], meanAbs=frame["meanAbs"])
    return result


def filter_counts(rows):
    # Both passes use the current depth, normal field and full GTAO constants.
    # The horizontal input is Horizon. Vertical reads the horizontal result.
    # Previous AO and velocity are consumed later by the temporal resolve.
    horizontal = [r for r in rows if r["sameHorizonInputs"] and r["planeExact"]["horizon"]]
    vertical = [r for r in rows if r["sameHorizonInputs"] and r["planeExact"]["horizontal"]]
    common = [r for r in horizontal if r["planeExact"]["horizontal"]]
    observed = [r for r in horizontal if r["sameCameraInputs"] and r["priorAOExact"] and
                all(r["planeExact"][k] for k in ("gbuffer0", "cameraVelocity", "velocity"))]
    observed_vertical = [r for r in observed if r["planeExact"]["horizontal"]]
    return dict(sameHorizontalInputs=len(horizontal),
                horizontalChangedWithSameInputs=sum(not r["planeExact"]["horizontal"] for r in horizontal),
                sameVerticalInputs=len(vertical),
                verticalChangedWithSameInputs=sum(not r["planeExact"]["vertical"] for r in vertical),
                sameHorizonAndHorizontalInputs=len(common),
                verticalChangedWithSameHorizonAndHorizontal=sum(not r["planeExact"]["vertical"] for r in common),
                sameAllObservedInputsAndHorizon=len(observed),
                horizontalChangedWithAllObservedInputs=sum(not r["planeExact"]["horizontal"] for r in observed),
                sameAllObservedInputsHorizonAndHorizontal=len(observed_vertical),
                verticalChangedWithAllObservedInputs=sum(not r["planeExact"]["vertical"] for r in observed_vertical))


def summarize(pairs, cross, step=None):
    require(step in (None, "bilateral", "search"), "Invalid GTAO step")
    expected = 36 if cross else 15
    require(len(pairs) == expected and len({(p["reference"], p["trial"]) for p in pairs}) == expected,
            "Incomplete or duplicated pair matrix")
    rows = [f for pair in pairs for f in pair["frames"]]
    require(len(rows) == expected*3, "Incomplete frame matrix")
    result = camera.summarize(pairs)
    by_tick = {}
    for tick in velocity.TICKS:
        group = [r for r in rows if r["tick"] == tick]
        require(len(group) == expected, "Incomplete tick coverage")
        by_tick[str(tick)] = dict(frames=len(group), sameHorizonInputs=sum(r["sameHorizonInputs"] for r in group),
            horizonChanged=sum(not r["planeExact"]["horizon"] for r in group),
            temporalChanged=sum(not r["planeExact"]["temporalVisibility"] for r in group),
            rgb8Different=sum(r["differentPixels"] > 0 for r in group))
        if step is not None:
            by_tick[str(tick)].update(filter_counts(group))
    if step is not None:
        result.update(filter_counts(rows))
    horizon = [r for r in rows if r["sameHorizonInputs"]]
    result.update(exactPairFrames=sum(f["passed"] and not pair["inputDifferences"] and
                                     pair["previousViewAt897Exact"] for pair in pairs for f in pair["frames"]),
                  sameHorizonInputs=len(horizon),
                  horizonChangedWithSameInputs=sum(not r["planeExact"]["horizon"] for r in horizon),
                  changedPhysicalWork=sum(bool(r["changedWork"]) for r in rows),
                  priorAOChanged=sum(not r["priorAOExact"] for r in rows),
                  priorOutsideWindow=sum(not r["historyLinkObserved"] for r in rows),
                  temporalChangedWithSameCurrentFilters=sum(
                      all(r["planeExact"][k] for k in ("horizon", "horizontal", "vertical")) and
                      not r["planeExact"]["temporalVisibility"] for r in rows),
                  byTick=by_tick)
    if cross:
        # Preserve equality counts but never label cross-program pairs repeatability trials.
        result["cameraExactOnAllPairs"] = result.pop("cameraRepeatableOnAllPairs")
    else:
        result["horizonRepeatableOnAllPairs"] = len(horizon) == len(rows) and not result["horizonChangedWithSameInputs"]
    return result


def observations(runs):
    result = []
    for run in runs:
        frames = []
        for row in run["frames"]:
            planes = {**row["ao"], **row["linear"]}
            require(set(planes) == set(PLANES), "Missing source plane")
            frames.append(dict(tick=row["tick"], frameSequence=row["frameSequence"], requestId=row["requestId"],
                               cameraCB=row["cameraConstants"]["bufferSha256"],
                               currentVP=row["cameraConstants"]["currentVPSha256"],
                               aoCB=row["aoConstants"]["sha256"], history=row["aoHistory"],
                               planes={k:planes[k]["plane"] for k in PLANES}, rgb8=row["imageSha256"],
                               physical=velocity.ao.capture.work(row)))
        result.append(dict(run=run["run"], command=run["command"], studySha256=run["studySha256"],
                           launchSha256=run["launchSha256"], logSha256=run["logSha256"],
                           predecessor=run["predecessor"], frames=frames))
    return result


def collect(result):
    before, after = result["before"], result["after"]
    step = result.get("step")
    require(step in (None, "bilateral", "search"), "Invalid GTAO step")
    require(before != after and all(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", k) for k in (before, after)),
            "Invalid program pair")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    groups = {}
    for prefix in (before, after):
        host, runs, report, receipt = (replay(ledger, before, after, prefix) if step is None else
                                      replay(ledger, before, after, prefix, step))
        groups[prefix] = host, runs
        pairs = [compact(pair, False) for pair in report["comparisons"]]
        result["studies"][prefix] = dict(receipt=receipt, archiveSha256=report["archiveSha256"],
            executableSha256=report["executableSha256"], observations=observations(report["observations"]),
            pairs=pairs, history=report["history"], summary=summarize(pairs, False, step), passed=report["passed"])
    (old, left), (new, right) = groups[before], groups[after]
    for api in scene.APIS:
        result["programs"][api] = isolate(inspect(old, api), inspect(new, api), api, step)
    result["programsIsolated"] = True
    runs = [r[0][0] for r in left+right]
    velocity.ao.repeat.independent(runs)
    velocity.ao.validate_digests(runs)
    pairs = result["crossPairs"]
    for x, y in product(left, right):
        pairs.append(compact(velocity.compare(x, y), True))
    result["cross"] = summarize(pairs, True, step)
    require({(p["reference"], p["trial"]) for p in pairs} ==
            {(x[0][0]["run"], y[0][0]["run"]) for x, y in product(left, right)},
            "Cross matrix is bound to the wrong launches")
    for prefix, (host, _) in groups.items():
        require(velocity.ao.capture.first.product(prefix, "vulkan", ledger) == host, "Archive changed during audit")
        receipt = result["studies"][prefix]["receipt"]
        checked_bytes(scene.ROOT/receipt["artifact"], receipt["sha256"])
    prior, current = (result["studies"][k]["passed"] for k in (before, after))
    exact = all(p["passed"] for p in pairs)
    result.update(evidenceComplete=True, beforePassed=prior, afterPassed=current, crossExact=exact,
                  passed=prior and current and exact)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--step", choices=("bilateral", "search"))
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    require(args.output.absolute() == scene.ROOT/HOME/(args.after+"-programs.json") and
            args.output.parent.resolve(strict=True) == scene.ROOT/HOME, "Wrong audit destination")
    result = dict(schema="RVX.OcclusionPrograms.v1", before=args.before, after=args.after, backend="vulkan",
                  programs={}, studies={}, crossPairs=[], errors=[], diagnosticOnly=True, programsIsolated=False,
                  performanceQualification=False, visualApproval=False, evidenceComplete=False, passed=False,
                  scope="Six launches per program group. Each internal study preserves all 15 strict pairs. "
                        "36 cross pairs share the same observations, yielding 108 paired frames. Only the two "
                        "program inventory fields are allowed to differ in cross-pair input matching. "
                        "21 texture planes include Horizon. RGB8 is compared separately from native PPMs. "
                        "Tick 897 camera constants are observed but its AO image is not. Prior AO may reflect "
                        "different equations before the measured window. Cross-program deltas are not a quality "
                        "score or a repeatability result. No GPU timings or visual acceptance are inferred.")
    if args.step == "search":
        result["step"] = args.step
        result["scope"] += (" Only the Vulkan PSHorizon implementation changes. The unchanged filters "
                            "can still produce different output from different incident visibility. "
                            "Report matched-input observations separately from cross-version changes.")
    if args.step == "bilateral":
        result["step"] = args.step
        result["scope"] += (" Only the two Vulkan bilateral pixel entries change. Horizontal and vertical "
                            "counts use exact Horizon and horizontal input planes respectively, with matched "
                            "geometry and GTAO constants. The stricter observed-input subset also compares "
                            "camera, velocity, base color and the prior AO planes. Empty subsets prove nothing.")
    with args.output.open("x", encoding="utf8") as stream:
        try:
            collect(result)
        except (*inventory.BAD, np.linalg.LinAlgError) as exc:
            result["errors"].append(inventory.error(exc))
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")
    for label, study in result["studies"].items():
        print(label, study["summary"])
    if not result["passed"]:
        print(result.get("cross", result["errors"]))
        raise SystemExit(1)


if __name__ == "__main__":
    main()

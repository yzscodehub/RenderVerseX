"""Replay two registered six-launch camera audits and compare the isolated Vulkan pixel program."""
import argparse
from itertools import product
import json
from pathlib import Path
import re
import struct

import numpy as np

import gi_velocity_repeat as velocity
from matrix import checked_bytes, digest, expect, parse, require
import pack_equivalence as inventory
import scene_transport as scene


ASSET = "PostProcess/CameraVelocity.hlsl"
LIMIT = .5
SHADER_INPUTS = {"shaderInventorySha256", "shaderFixtureSha256"}
PLANES = ("cameraDepth", "deviceDepth", "gbuffer0", "gbuffer1", "cameraVelocity", "velocity",
          *velocity.ao.PREVIOUS, *velocity.ao.AO, *velocity.ao.PLANES)


def pixel_entry(raw):
    """Validate the executable SPIR-V entry, separately from the loader's identity section."""
    offset, size = struct.unpack_from("<QQ", raw, 104)
    code = raw[offset:offset+size]
    require(len(code) == size and size >= 20 and size % 4 == 0 and
            struct.unpack_from("<I", code)[0] == 0x07230203, "Invalid camera SPIR-V")
    cursor, entries = 20, []
    while cursor < size:
        info, = struct.unpack_from("<I", code, cursor)
        end = cursor + 4*(info >> 16)
        require(cursor < end <= size, "Bad camera SPIR-V instruction")
        if info & 0xffff == 15:  # OpEntryPoint
            require(end-cursor >= 16, "Short camera entry")
            model, = struct.unpack_from("<I", code, cursor+4)
            name, nul, _ = code[cursor+12:end].partition(b"\0")
            require(nul, "Unterminated camera entry")
            entries.append((model, name))
        cursor = end
    require(entries == [(4, b"PSMain")], "Expected exactly the CameraVelocity fragment entry")


def inspect(host, api):
    pins, programs = inventory.archive(host, api)
    ps, = (path for path, p in programs.items() if p["asset"] == ASSET and p["entry"] == "PSMain")
    expect(programs[ps], target="ps_6_0", export="PSMain", defines=[])
    raw = checked_bytes(Path(host["archive"])/ps, pins[ps])
    # archive() also verifies the entire payload and recomputes each outer lookup key.
    inventory.loader(ps, raw, programs[ps], scene.history.BACKENDS[api])
    require(struct.unpack_from("<I", raw, 24)[0] == 16, "Camera program is not a pixel stage")
    if api == "vulkan":
        pixel_entry(raw)
    return pins, programs, ps


def isolate(before, after, api):
    (left, old, ps), (right, new, target) = before, after
    require(api in scene.APIS and ps == target and left.keys() == right.keys() and len(left) == 353 and
            old.keys() == new.keys() and len(old) == 170, "Different archive or program layout")
    packages = [k for k in left if k.startswith("Samples/") and k != inventory.HOST]
    require(len(packages) == 8 and left[inventory.HOST] == right[inventory.HOST] and
            all(left[k] == right[k] for k in packages), "Diagnostic executable or asset inputs changed")
    a, b = old[ps], new[ps]
    expect(a, asset=ASSET, entry="PSMain", target="ps_6_0", export="PSMain", defines=[])
    outer = ("asset", "entry", "target", "export", "defines", "keySha256", "permutationSha256", "reflectionSha256")
    container_only = []
    for path, x in old.items():
        y = new[path]
        expect(y, **{k: x[k] for k in outer})
        if api == "vulkan" and path == ps:
            require(x["codeSha256"] != y["codeSha256"] and x["runtimeIdentity"] != y["runtimeIdentity"],
                    "Missing Vulkan camera code change")
        else:
            expect(y, codeSha256=x["codeSha256"], runtimeIdentity=x["runtimeIdentity"])
            if left[path] != right[path]:
                container_only.append(path)
    return dict(programs=len(old), unchangedRuntime=169 if api == "vulkan" else 170, abi=17, stage=16,
                pixelPath=ps, before=a["codeSha256"], after=b["codeSha256"],
                identity={k: a[k] for k in outer}, containerOnly=container_only,
                hostSha256=left[inventory.HOST], assetPins={k:left[k] for k in packages})


def registered(ledger, before, after, prefix):
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    label = prefix+"-velocity"
    path = f"build/RVXBatch01/{label}.json"
    owner, = (v for v in feature["verification"] if v["id"] == after+"-programs")
    task, = (v for v in feature["verification"] if v["id"] == label)
    record, = (e for e in feature["evidence"] if e["verificationId"] == label)
    interpreter = re.match(r"^& '[^']+' -B -X utf8 ", owner["command"])
    require(interpreter, "Missing camera audit interpreter")
    python = interpreter[0]+"Tests/RenderQuality/Delivery/"
    dest = f"build/RVXBatch01/{after}-programs.json"
    expect(owner, required=True, expectedArtifact=dest, command=python+
           f"camera_programs.py --before {before} --after {after} --output {dest}")
    expect(task, required=True, expectedArtifact=path, command=python+
           f"gi_velocity_repeat.py --prefix {prefix} --count 6 --output {path}")
    expect(record, command=task["command"], artifact=path)
    raw = checked_bytes(scene.ROOT/path, record["artifactSha256"])
    doc = parse(raw)
    expect(doc, schema="RVX.GorgeVelocityRepeat.v1", prefix=prefix, backend="vulkan", count=6, pairFrames=45,
           evidenceComplete=True, errors=[], diagnosticOnly=True, performanceQualification=False, visualApproval=False)
    require(len(doc["observations"]) == 6 and len(doc["comparisons"]) == 15, "Incomplete camera run inventory")
    passed = all(p["passed"] for p in doc["comparisons"])
    expect(doc, passed=passed)
    expect(record, exitCode=0 if passed else 1, result="passed" if passed else "failed")
    return doc, dict(artifact=path, sha256=digest(raw), command=task["command"], exitCode=record["exitCode"])


def replay(ledger, before, after, prefix):
    saved, receipt = registered(ledger, before, after, prefix)
    rebuilt = dict(prefix=prefix, count=6, backend="vulkan", observations=[], comparisons=[],
                   errors=[], evidenceComplete=False, passed=False)
    velocity.collect(rebuilt)
    # Replay the complete audit, including the original negative results. Owner IDs
    # are integers in memory and decimal keys in JSON.
    for key, value in json.loads(json.dumps(rebuilt, allow_nan=False)).items():
        require(inventory.fingerprint(value) == inventory.fingerprint(saved[key]), "Changed velocity audit: "+key)
    host = velocity.ao.capture.first.product(prefix, "vulkan", ledger)
    expect(host, executableSha256=rebuilt["executableSha256"], archiveSha256=rebuilt["archiveSha256"])
    # Retain the original maps, tile grids and sample arrays for all 36 cross pairs.
    runs = [velocity.read(prefix, i, ledger, host) for i in range(1, 7)]
    for expected, ((run, _, _), _) in zip(rebuilt["observations"], runs, strict=True):
        require(inventory.fingerprint(run) == inventory.fingerprint(expected), "Reopened launch changed")
    return host, runs, rebuilt, receipt


def ranges(rows):
    """Ranges across launches, never across pooled repeated pair observations."""
    values = [r["velocitySamples"]["reference"] for r in rows]
    def bounds(items):
        data = np.asarray(items, dtype=np.float64)
        require(data.shape in ((6,), (6, 2)) and np.isfinite(data).all() and (data >= 0).all(),
                "Invalid numeric reference range")
        return dict(min=data.min(axis=0).tolist(), max=data.max(axis=0).tolist())
    return {k: bounds([v[k] for v in values]) for k in
            ("meanAbsNDC", "maxAbsNDC", "meanAbsPixels", "maxAbsPixels", "maxL2Pixels")}


def distribution(values):
    require(values.ndim == 1 and values.size and np.isfinite(values).all(), "Empty or invalid sample metric")
    return dict(min=float(values.min()), mean=float(values.mean()), max=float(values.max()),
                **dict(zip(("p50", "p95", "p99"), np.percentile(values, [50, 95, 99]).tolist(), strict=True)))


def accuracy(row, samples):
    """Independent same-pixel reference, excluding clear depth exactly as in CameraVelocity.hlsl."""
    z = samples["cameraDepth"]
    valid = np.abs(z-np.float32(1)) > np.float32(1e-6)
    ids = np.flatnonzero(valid)
    require(len(z) == 3600 and len(ids) > 0, "No non-background reference")
    cb = row["cameraConstants"]["data"]
    expected = velocity.reference(cb, z)[valid]*(velocity.SIZE*.5)
    half = samples["cameraVelocity"][valid]
    actual = half.astype(np.float64)*(velocity.SIZE*.5)
    error = np.linalg.norm(actual-expected, axis=1)
    motion = np.any(actual != 0, axis=1)
    forward = (actual*expected).sum(axis=1)
    outside = error >= LIMIT
    worst = int(error.argmax())
    summary = dict(nonBackground=len(ids), zero=int((~motion).sum()), oppositeToReference=int((forward < 0).sum()),
                   errorPixels=distribution(error), outsideLimit=int(outside.sum()),
                   worstSample=dict(pixel=velocity.coordinates(ids[worst]), reference=expected[worst].tolist(),
                                    observed=actual[worst].tolist()),
                   passed=bool(not outside.any() and motion.any() and (forward > 0).any()))
    return dict(data=cb, depth=row["ao"]["cameraDepth"]["plane"], sampleDepth=z.view("<u4"),
                ids=ids, actual=actual, bits=half.view("<u2"), error=error, summary=summary)


def matched(x, y):
    return x["data"] == y["data"] and x["depth"] == y["depth"] and np.array_equal(x["sampleDepth"], y["sampleDepth"])


def paired_accuracy(x, y):
    if not matched(x, y):
        return None
    a, b = x["actual"], y["actual"]
    zero_a, zero_b = np.all(a == 0, axis=1), np.all(b == 0, axis=1)
    delta = y["error"]-x["error"]
    return dict(nonBackground=len(delta), bitsEqual=int((x["bits"] == y["bits"]).all(axis=1).sum()),
                equal=int((a == b).all(axis=1).sum()), zeroToNonzero=int((zero_a & ~zero_b).sum()),
                nonzeroToZero=int((~zero_a & zero_b).sum()), reversed=int(((a*b).sum(axis=1) < 0).sum()),
                signFlipsXY=(a*b < 0).sum(axis=0).tolist(), improved=int((delta < 0).sum()),
                tied=int((delta == 0).sum()), worse=int((delta > 0).sum()),
                newlyOutside=int(((x["error"] < LIMIT) & (y["error"] >= LIMIT)).sum()),
                errorDeltaPixels=distribution(delta))


def novelty(controls, trial):
    """Compare each trial vector with every prior observation at its own coordinate."""
    prior = [x for x in controls if matched(x, trial)]
    if not prior:
        return None
    def count(key):
        values = np.stack([x[key] for x in prior])
        split = (values != values[0]).any(axis=(0, 2))
        unseen = ~(values == trial[key]).all(axis=2).any(axis=0)
        return dict(previouslySplit=int(split.sum()), unseen=int(unseen.sum()),
                    unseenAtSplitSites=int((unseen & split).sum()), unseenAtStableSites=int((unseen & ~split).sum()))
    return dict(matchingControls=len(prior), nonBackground=len(trial["ids"]), values=count("actual"), bits=count("bits"))


def compact(pair, cross):
    differences = pair["inputDifferences"]
    if cross:
        require(SHADER_INPUTS <= set(differences), "Cross pair lacks the registered program delta")
        differences = [k for k in differences if k not in SHADER_INPUTS]
    rows = []
    for tick, f in zip(velocity.TICKS, pair["frames"], strict=True):
        expect(f, tick=tick, historyLinkObserved=tick != 898)
        require(set(f["planes"]) == set(PLANES), "Incomplete cross-stage observations")
        changed = {k:f["planes"][k]["changedTiles"] for k in PLANES if not f["planes"][k]["planeExact"]}
        checks = f["checks"]
        same = (not differences and pair["previousViewAt897Exact"] and f["cameraInputsExact"] and
                all(checks[k] for k in ("matchedFrame", "sceneOrder", "unchangedDepth", "surfaceDepthCopy",
                                        "cameraBuffer", "currentJitteredVP", "cameraDepth", "cameraDepthSamples"))
                and "deviceDepth" not in changed)
        samples = f["velocitySampleChanges"]
        vector = {k:{v:samples[k][v] for v in ("bitDifferences", "valueDifferences", "signedZeroOnly",
                                               "meanAbsPixels", "maxAbsPixels", "maxL2Pixels")}
                  for k in ("cameraVelocity", "velocity")}
        rows.append(dict(tick=tick, sameCameraInputs=same, changedTiles=changed,
                         changedCameraConstants=f["changedCameraConstants"], changedAOConstants=f["changedConstants"],
                         vectorDifferences=vector, overlap=samples["tileOverlap"], changedWork=f["changedWork"],
                         differentPixels=f["differentPixels"], maxChannel=f["maxChannel"],
                         failedChecks=[k for k,v in checks.items() if not v], passed=f["passed"]))
    strict = not differences and pair["previousViewAt897Exact"] and all(r["passed"] for r in rows)
    if not cross:
        expect(pair, passed=strict)
    return dict(reference=pair["reference"], trial=pair["trial"], inputDifferences=differences,
                previousViewAt897Exact=pair["previousViewAt897Exact"], frames=rows, passed=strict)


def summarize(pairs):
    rows = [f for p in pairs for f in p["frames"]]
    matched = [f for f in rows if f["sameCameraInputs"]]
    differences = [f for f in matched if "cameraVelocity" in f["changedTiles"]]
    return dict(pairFrames=len(rows), sameCameraInputs=len(matched),
                sameInputCameraChanges=len(differences), sameInputDivergenceObserved=bool(differences) if matched else None,
                cameraRepeatableOnAllPairs=len(matched) == len(rows) and bool(rows) and not differences,
                changedPairFrames={k:sum(k in f["changedTiles"] for f in rows) for k in PLANES},
                finalChangedWithSameCamera=sum("cameraVelocity" not in f["changedTiles"] and
                                               "velocity" in f["changedTiles"] for f in matched),
                bothVelocitiesChanged=sum("velocity" in f["changedTiles"] for f in differences),
                rgb8Failures=sum(f["differentPixels"] > 0 for f in rows),
                rgb8Only=sum(f["differentPixels"] > 0 and not f["changedTiles"] for f in rows),
                rgb8WithExactVelocity=sum(f["differentPixels"] > 0 and
                    not {"cameraVelocity", "velocity"}.intersection(f["changedTiles"]) for f in matched),
                failedChecks={k:sum(k in f["failedChecks"] for f in rows)
                              for k in sorted({c for f in rows for c in f["failedChecks"]})})


def study(report, receipt, scores):
    pairs = [compact(p, False) for p in report["comparisons"]]
    observations = report["observations"]
    runs = []
    for run, metrics in zip(observations, scores, strict=True):
        detail = []
        for tick, r, metric in zip(velocity.TICKS, run["frames"], metrics, strict=True):
            sample = r["velocitySamples"]
            expect(r, tick=tick)
            expect(sample, count=3600, cameraMotionObserved=True)
            require(0 < sample["movingNonBackground"] <= sample["nonBackground"] <= 3600, "No real camera samples")
            detail.append(dict(tick=tick, frame=r["frameSequence"], request=r["requestId"],
                         cameraMatrix=r["cameraConstants"]["currentVPSha256"], cameraCB=r["cameraConstants"]["bufferSha256"],
                         planes={k:r["ao"][k]["plane"] for k in (*velocity.STAGES, "deviceDepth", "velocity")},
                         samples=sample["sha256"], moving=sample["movingNonBackground"],
                         nonBackground=sample["nonBackground"], reference=sample["reference"], surface=metric["summary"]))
        runs.append(dict(run=run["run"], studySha256=run["studySha256"], logSha256=run["logSha256"], frames=detail))
    return dict(receipt=receipt, archiveSha256=report["archiveSha256"], executableSha256=report["executableSha256"],
                history=report["history"], runs=runs, pairs=pairs, summary=summarize(pairs),
                accuracyPassed=all(metric["summary"]["passed"] for run in scores for metric in run),
                referenceRange={str(tick):ranges([r["frames"][i] for r in observations])
                                for i,tick in enumerate(velocity.TICKS)}, passed=report["passed"])


def collect(result):
    before, after = result["before"], result["after"]
    require(before != after and all(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", p) for p in (before, after)),
            "Invalid camera pair")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    groups, scores = {}, {}
    for label in (before, after):
        host, runs, report, receipt = replay(ledger, before, after, label)
        groups[label] = host, runs
        scores[label] = [[accuracy(row, data) for row, data in zip(state["frames"], samples, strict=True)]
                         for (state, _, _), samples in runs]
        result["studies"][label] = study(report, receipt, scores[label])
    hosts = [groups[k][0] for k in (before, after)]
    for api in scene.APIS:
        result["programs"][api] = isolate(inspect(hosts[0], api), inspect(hosts[1], api), api)
    result["programsIsolated"] = True
    a, b = groups[before][1], groups[after][1]
    runs = [r[0][0] for r in a+b]
    velocity.ao.repeat.independent(runs)
    velocity.ao.validate_digests(runs)
    pairs = result["crossPairs"]
    for i, j in product(range(6), repeat=2):
        pair = compact(velocity.compare(a[i], b[j]), True)
        for f, x, y in zip(pair["frames"], scores[before][i], scores[after][j], strict=True):
            f["pairedAccuracy"] = paired_accuracy(x, y) if f["sameCameraInputs"] else None
            require(not f["sameCameraInputs"] or f["pairedAccuracy"] is not None, "Inconsistent camera sample inputs")
        pairs.append(pair)
    require(len(pairs) == 36, "Missing camera cross pair")
    for label, (host, _) in groups.items():
        require(velocity.ao.capture.first.product(label, "vulkan", ledger) == host, "Archive changed during audit")
    result["cross"] = summarize(pairs)
    old, new = (result["studies"][label] for label in (before, after))
    for run, values in zip(new["runs"], scores[after], strict=True):
        for i, f in enumerate(run["frames"]):
            f["againstPriorValues"] = novelty([control[i] for control in scores[before]], values[i])
    result["accuracy"] = dict(before=old["accuracyPassed"], after=new["accuracyPassed"],
        strictPixelLimit=LIMIT, allCrossInputsMatched=result["cross"]["sameCameraInputs"] == 108,
        scope="Per non-clear centre, Euclidean error strictly below the limit in pixels, with nonzero motion "
              "and at least one positive dot product against the reference. Independent of display checks. "
              "Comparisons use signed after-minus-before errors. Prior values are matched at the same coordinate.")
    result.update(evidenceComplete=True, beforePassed=old["passed"], afterPassed=new["passed"],
                  crossExact=all(p["passed"] for p in pairs),
                  passed=old["passed"] and new["passed"] and old["accuracyPassed"] and new["accuracyPassed"]
                         and all(p["passed"] for p in pairs))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.CameraVelocityPrograms.v1", before=args.before, after=args.after, backend="vulkan",
                  programs={}, studies={}, crossPairs=[], errors=[], diagnosticOnly=True, programsIsolated=False,
                  performanceQualification=False, visualApproval=False, evidenceComplete=False, passed=False,
                  scope="Within each group, 15 pairs share six observations per tick. Cross-group differences "
                        "include the intended shader change and are not repeatability failures within a group. "
                        "The original and cross comparisons retain all strict image checks. A changed plane may "
                        "have zero changed tiles. Sample errors relative to float64 use one centre per 1024 pixels. "
                        "No AO source image is available at tick 897. Co-occurrence does not establish cause. "
                        "A finite sample without divergence cannot establish a global fix.")
    with args.output.open("x", encoding="utf8") as stream:
        try:
            collect(result)
        except (*inventory.BAD, np.linalg.LinAlgError) as exc:
            result["errors"].append(inventory.error(exc))
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")
    for label, item in result["studies"].items():
        print(label, item["summary"])
    if not result["passed"]:
        print(result.get("cross", result["errors"]))
        raise SystemExit(1)


if __name__ == "__main__":
    main()

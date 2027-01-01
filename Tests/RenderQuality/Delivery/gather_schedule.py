"""Compare the scalar and four-lane enumerators with identical inputs on one backend."""
import argparse
import json
import math
from pathlib import Path
import re
import struct

import gorge_first_hit as first
import gorge_gather as gather
from gorge_inputs import display_delta
import gorge_sampling as audit
from matrix import checked_bytes, checksum, digest, expect, parse, require
import probe_shader_pair as programs
import radiance_capture as radiance
import scene_transport as scene
import summarize_showcase_gpu as gpu
from screen_programs import ENTRIES, FIELDS, GATHER, RADIANCE, SURFACE


VARIANTS = {"gather-alpha": 65, "radiance-source": 321}
STAGES = {GATHER, RADIANCE, SURFACE}


def bytecode(before, after):
    require(before.keys() == after.keys() and len(before) == 165, "Unexpected program inventory")
    deltas = []
    for name, left in before.items():
        right = after[name]
        require((left["asset"], left["entry"]) == (right["asset"], right["entry"]), "Changed export")
        expected = left["asset"] in STAGES
        fields = [k for k in FIELDS if left[k] != right[k]]
        require(fields == (["codeSha256"] if expected else []), "Unexpected program delta " + name)
        if expected:
            deltas.append(dict(asset=left["asset"], entry=left["entry"],
                               before=left["codeSha256"], after=right["codeSha256"]))
    require(len(deltas) == 12 and {(d["asset"], d["entry"]) for d in deltas} ==
            {(asset, entry) for asset in STAGES for entry in ENTRIES}, "Incomplete schedule coverage")
    return deltas


def payload_hash(data):
    # ShaderArtifact.cpp computes FNV-1a with the payloadHash word cleared.
    value = 0xcbf29ce484222325
    for byte in data[:64] + bytes(8) + data[72:]:
        value = ((value ^ byte) * 0x100000001b3) & 0xffffffffffffffff
    return value


def runtime_identity(data):
    # ShaderArtifactHeaderV2 places contentHash and payloadHash at 56 and
    # 64. Source dependencies may change these two words without changing
    # the executable. Include all other header bytes and the whole body.
    require(len(data) >= 200 and data[:8] == b"RVXSHD2\0" and
            struct.unpack_from("<I", data, 16)[0] == 200 and
            struct.unpack_from("<Q", data, 32)[0] == len(data), "Wrong default shader header")
    content, payload = struct.unpack_from("<QQ", data, 56)
    require(content and payload == payload_hash(data), "Invalid default shader payload")
    return digest(data[:56] + data[72:])


def original_code(before, after):
    require(before.keys() == after.keys() and len(before) == 165, "Unexpected default program inventory")
    for name, old in before.items():
        require(all(old[k] == after[name][k] for k in (*FIELDS, "asset", "entry", "runtimeIdentity")),
                "Changed default program " + name)
    return len(before)


def package(before, after, api, ledger, *, original_only=False):
    def load(prefix):
        root, pins = programs.load(prefix, ledger)
        artifacts = {name: pin for name, pin in pins.items() if programs.FIXTURES not in Path(name).parents}
        stages, _ = programs.inspect(root, pins, scene.history.BACKENDS[api])
        if original_only:
            for name, item in stages.items():
                item["runtimeIdentity"] = runtime_identity(checked_bytes(root / name, pins[name]))
        return artifacts, stages
    left, original = load(before)
    right, updated = load(after)
    require(len(left) >= 9 and left == right, "Host or catalog changed alongside fallback scheduling")
    if original_only:
        return original_code(original, updated)
    return bytecode(original, updated)


def final_work(sample, detail, entry, variant):
    frame = detail["lastSourceFrameSequence"]
    require(type(frame) is int and frame > 0 and frame - detail["firstSourceFrameSequence"] == 299,
            "Invalid timing sequence")
    expect(sample, submittedFrameSequence=frame, presentedFrameSequence=frame)
    diag, completion = sample["renderDiagnostics"], entry["sceneGI"]
    trace = diag["sceneGIExecutionReceipt"]
    flags = VARIANTS[variant]
    expect(trace, schemaVersion=13, available=True, presented=True, succeeded=True, graphComposed=True,
           executionSucceeded=True, backend=detail["backend"], resolvedRecipe="deferred")
    expect(trace["frameIdentity"], frameSequence=frame)
    expect(diag, diffuseGIFrameSequence=frame, diffuseGIHistoryFrameSequence=frame, completedPresentedFrameSequence=frame,
           renderSceneFrameSequence=frame, renderPolicyReportFrameSequence=frame, sceneGISamplingFlags=flags,
           sceneGIRequest="diffuse", sceneGISamples=1, diffuseGIInvalidSamples=0, diffuseGIFailureMask=0,
           diffuseGIRequested=True, diffuseGICompleted=True, diffuseGIHistoryCommitted=True, diffuseGIHistorySampled=True)
    exposure = scene.check_history(trace, diag, frame)
    expect(completion, frameSequence=frame, mode="diffuse", samples=1, sceneGISamplingFlags=flags,
           exposureStateContentHash=exposure, lighting=trace["lighting"], sceneGI=diag["sceneGI"],
           historySampled=True, historyCommitted=True, diffuseGIFeatureId=13, reflectedRays=0,
           rays=diag["diffuseGIRays"], hits=diag["diffuseGIHits"], transmissionSegments=diag["diffuseGITransmissionSegments"])
    mode = "source" if variant == "radiance-source" else None
    require(diag.get("sceneGIRadianceMode") == completion.get("sceneGIRadianceMode") == mode,
            "Wrong final cache mode")
    gi = dict(completion, featureId=13, requested=True, completed=True, historyFrameSequence=frame,
              invalidSamples=0, failureMask=0)
    stats = diag["sceneGI"]
    audit.temporal.validate_scene_counters(stats, gi, frame, "diffuse", 1, sampling_flags=flags,
                                           radiance_mode=mode)
    tallies = dict(directOpaqueDraws="gpuDrivenOpaqueDirectDrawCount",
                   indirectOpaqueBatches="gpuDrivenOpaqueIndirectBatchCount",
                   indirectSourcePackets="gpuDrivenOpaqueSubmittedSourcePacketCount", visibleObjects="visibleObjectCount",
                   directionalShadowDraws="directionalShadowDrawCount", localShadowDraws="localShadowCasterDrawCount")
    for name, field in tallies.items():
        values = detail["work"][name]
        require(values["min"] <= diag[field] <= values["max"], "Out-of-range final workload " + name)
    work = physical(dict(diffuseGI=gi, sceneGI=stats), variant)
    work.update({k:stats[k] for k in (*scene.LIGHTS, *scene.TABLES, "lightContentKey", "tablesReused")})
    # The ordered selection and content are comparable. The plan handle and
    # exposure hash contain a local frame identity, verified only within a run.
    work.update(lighting={k:v for k,v in completion["lighting"].items() if k != "lightingPlanIdentity"},
                raster=detail["work"], finalDraws={k:diag[field] for k,field in tallies.items()})
    return work


def profile(prefix, api, variant, product, ledger):
    run = f"{prefix}-profile-{variant}-{api}"
    root = scene.BUILD / "ShowcaseGpuPasses" / run
    summary, pin = audit.registered(root / "summary.json", ledger, run)
    flags = VARIANTS[variant]
    expect(summary, schema="RVX.ShowcaseGpuPassStudy", schemaVersion=1, runId=run, extent=[2560, 1440],
           preset="win_x64_release", configuration="Release", pipeline="deferred", renderPath="direct",
           sceneGI="diffuse", sceneGISamples=1, sceneGISamplingFlags=flags, backends=[api], view="hero",
           sceneGIDiagnosticReadbackBytesPerFrame=320 if flags == 321 else 192,
           warmupFrames=60, measuredFrames=300, pairs=1, motion=False, prepareAhead=False, diagnosticOnly=True,
           queueMode="GraphicsOnly", evaluatesRealtimeBudget=False, shaderRootOverride=False, passed=True, errors=[])
    require(checksum(summary["executableSha256"], "profile host") == product["executableSha256"] and
            summary["shaderFixtureSha256"][api] == product["shaderFixtureSha256"], "Wrong timing input archive")
    entry, = summary["runs"]
    directory = f"{audit.NAME}-pair-1-{api}"
    expect(entry, scene=audit.NAME, artifacts=directory, runId=run+"-"+directory, executedTier="Direct")
    evidence = entry["evidenceSha256"]
    require(set(evidence) == {"launch.json", "stdout.log", "stderr.log", "sample.json", "gpu-passes.json",
                              "gpu-summary.json"}, "Incomplete timing artifacts")
    records = {k: checked_bytes(root / directory / k, pin) for k, pin in evidence.items()}
    detail = parse(records["gpu-summary.json"])
    require(gpu.summarize(records["gpu-passes.json"]) == detail, "Timed work or phase summary changed")
    launch = parse(records["launch.json"])
    gpu.validate_scene_gi_launch(detail, launch, root / directory / "gpu-passes.json")
    require(checksum(launch["executableSha256"], "timed program") == product["executableSha256"] and
            checksum(launch["catalogSha256"], "timed catalog") == product["catalogSha256"] and
            checksum(launch["shaderFixtureSha256"], "timed shaders") == product["shaderFixtureSha256"],
            "Unbound timing deployment")
    expect(detail, runId=entry["runId"], backend=api, sample=audit.NAME, view="hero", pipeline="deferred",
           quality="high", renderPath="direct", showcaseProfile="realtime", width=2560, height=1440,
           queueMode="GraphicsOnly", warmupFrames=60, measuredFrames=300, fixedNumerator=1, fixedDenominator=60,
           sceneGISamplingFlags=flags, sceneGISamples=1, seed=product["fixedTime"]["deterministicSeed"],
           sourceCommit=summary["sourceCommit"], manifestSha256=product["manifestSha256"],
           sourceSha256=evidence["gpu-passes.json"].lower(), sceneGITimings=entry["sceneGITimings"])
    if flags == 321:
        for doc in (detail, summary, entry["sceneGI"]):
            expect(doc, sceneGIRadianceMode="source")
    timing = detail["sceneGITimings"]
    expect(timing["total"], measured=True, executionsPerFrame=9)
    for k in ("trace", "total", "terminal"):
        require(timing[k]["measured"] and 0 < timing[k]["p50Ms"] <= timing[k]["p95Ms"] and
                math.isfinite(timing[k]["p95Ms"]), "Invalid GPU interval")
    environment = {k: detail[k] for k in ("adapterName", "driverVersion", "osBuild", "capabilityHash", "seed",
                                           "startTick", "manifestSha256", "sourceCommit", "executedTier")}
    return dict(summarySha256=pin, environment=environment, run=run, timing=timing,
                finalWork=final_work(parse(records["sample.json"]), detail, entry, variant))


def physical(row, variant):
    info = row["sceneGI"]["sampling"]
    counts = dict(gather.physical(row), sharedReceivers=info["sharedReceivers"], **info["gather"])
    if variant == "radiance-source":
        table = info["radianceCache"]
        expect(table, mode="source", queries=0, reused=0, written=0)
        counts.update(eligible=table["eligible"], tailSegments=table["tailSegments"])
    return counts


def observe(prefix, api, variant, product, ledger):
    label = f"{prefix}-window-{variant}-{api}"
    if variant == "radiance-source":
        window, raw = radiance.capture(label, api, "source", ledger, product)
        radiance.bind(raw, window["frames"], "source", product["fixedTime"]["deterministicSeed"])
    else:
        window = gather.capture(label, api, gather.GATHER, ledger, product)
    return window


def compare(variant, original, scheduled):
    left, right = original, scheduled
    # The package check independently pins the only twelve code differences.
    differences = [k for k in audit.matched_inputs(left, right)
                   if k not in ("shaderInventorySha256", "shaderFixtureSha256")]
    require(not differences and left["passes"] == right["passes"], "Changed window input " + str(differences))
    frames = []
    for tick, a, b in zip(audit.TICKS, left["frames"], right["frames"], strict=True):
        expect(a, tick=tick)
        expect(b, tick=tick)
        mismatch = audit.matched_frame(a, b) + audit.differences(
            a, b, ("sourceSceneRevision", "executedObjectIdHash", "transparentOrderHash"))
        first_work, last_work = physical(a, variant), physical(b, variant)
        display = display_delta(audit.read_rgb(left, a), audit.read_rgb(right, b))
        checks = dict(inputs=not mismatch, equalWork=first_work == last_work,
                      exercised=first_work["fallbackReceivers"] > 0 and first_work["activeProbes"] > 0,
                      rgb8Exact=display["nonEmpty"] and not display["differentPixels"])
        if variant == "radiance-source":
            checks["rawExact"] = a["radianceResult"]["raw"] == b["radianceResult"]["raw"]
        frames.append(dict(tick=tick, checks=checks, before=first_work, after=last_work,
                           inputDifferences=mismatch, display=display))
    return dict(frames=frames, opticalPassed=all(all(f["checks"].values()) for f in frames))


def clocks(base, trial):
    require(base["environment"] == trial["environment"], "Changed measurement environment")
    same = base["finalWork"] == trial["finalWork"]
    change = {k: trial["timing"][k]["p50Ms"] - base["timing"][k]["p50Ms"] for k in ("trace","total","terminal")}
    return dict(finalTimedWorkMatched=same, before=base, after=trial, observedP50DeltaMs=change)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--backend", required=True, choices=scene.APIS)
    parser.add_argument("--verify-original", action="store_true",
                        help="Verify two default packages only, without reclassifying the scheduling experiment.")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GatherSchedule.v1", backend=args.backend, evidenceComplete=False, passed=False,
                  comparisons={}, errors=[], performanceQualification=False, visualApproval=False,
                  scope="Gorge ticks 898–900 and an independent fixed Hero GraphicsOnly pair per variant. "
                  "Timing work describes the last frame. Raw equality is observed for radiance source only.")
    if args.verify_original:
        result.update(schema="RVX.GatherDefaultPrograms.v1", programsVerified=0,
                      scope="Default host, assets, RVXSHD2 runtime identity and payload integrity only.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            prefixes = (args.before, args.after)
            require(args.before != args.after and all(re.fullmatch("[A-Za-z0-9-]+", p) for p in prefixes),
                    "Need distinct registered inputs")
            ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
            products = [first.product(p, args.backend, ledger) for p in prefixes]
            result["archives"] = [p["archiveSha256"] for p in products]
            if args.verify_original:
                result["programsVerified"] = package(*prefixes, args.backend, ledger, original_only=True)
            else:
                result["stages"] = package(*prefixes, args.backend, ledger)
            for variant in (() if args.verify_original else VARIANTS):
                item = result["comparisons"][variant] = dict(passed=False)
                for kind, reader in (("optics", observe), ("timing", profile)):
                    try:
                        runs = [reader(p, args.backend, variant, product, ledger)
                                for p, product in zip(prefixes, products, strict=True)]
                        item.update(compare(variant, *runs) if kind == "optics" else clocks(*runs))
                    except first.BAD_EVIDENCE as exc:
                        result["errors"].append(f"{variant} {kind}: {type(exc).__name__}: {exc}")
                item["passed"] = bool(item.get("opticalPassed") and item.get("finalTimedWorkMatched"))
                print(variant, item["passed"], item.get("observedP50DeltaMs"))
            require(products == [first.product(p, args.backend, ledger) for p in prefixes], "Inputs changed")
            result["evidenceComplete"] = not result["errors"]
            result["passed"] = result["evidenceComplete"] and (
                result["programsVerified"] == 165 if args.verify_original else
                result["comparisons"].keys() == VARIANTS.keys() and all(i["passed"] for i in result["comparisons"].values()))
        except first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
            print(result["errors"])
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

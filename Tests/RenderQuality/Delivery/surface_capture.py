"""Audit four registered Gorge surface-parameterization windows, ticks 898–900."""
import argparse
import json
from pathlib import Path
import re

import gorge_first_hit as first
import gorge_gather as gather
from gorge_inputs import display_delta
import gorge_retrace as replay
import gorge_sampling as audit
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene


MODES = ("source", "fill", "verify", "reuse")
FLAGS = 193
MARKER = "RVX_GI_SURFACE_RESULT"
FIELDS = ("frame", "request", "tick", "seed", "mode", "generation", "previous", "raw")
FORMATS = {"mode": "|".join(MODES), "raw": replay.SHA}
LINE = re.compile(replay.PREFIX + MARKER + "".join(
    f" {k}=(?P<{k}>{FORMATS.get(k, '[0-9]+')})" for k in FIELDS))


def parse_log(raw):
    entries = {}
    for i, line in enumerate(raw.decode("utf-8-sig", "replace").splitlines(), 1):
        if MARKER not in line:
            continue
        match = LINE.fullmatch(line)
        require(match, f"Malformed surface result on line {i}")
        record = match.groupdict()
        record["raw"] = checksum(record["raw"], f"surface irradiance on line {i}")
        for k in FIELDS:
            if k not in FORMATS:
                record[k] = int(record[k])
                uint(record, k, bits=32 if k == "seed" else 64)
        request = record["request"]
        require(request not in entries, f"Duplicate surface result for request {request}")
        entries[request] = record
    require(set(entries) == {1, 2, 3}, "Missing or unexpected surface requests")
    return entries


def activity(cache):
    """Cold and empty observations are valid evidence but cannot prove adoption."""
    mode = cache["mode"]
    checks = dict(eligible=cache["eligible"] > 0)
    if mode != "source":
        checks.update(written=cache["written"] > 0)
    if mode in ("verify", "reuse"):
        checks.update(queried=cache["queries"] > 0, hit=cache["hits"] > 0, dualEvaluation=cache["verified"] > 0)
    if mode == "reuse":
        checks.update(reused=cache["reused"] > 0, refreshed=cache["refreshed"] > 0)
    return checks


def bind(raw, rows, mode, seed):
    entries = parse_log(raw)
    require(mode in MODES and len(rows) == len(audit.TICKS), "Wrong mode or window length")
    _, lights, tables, _ = scene.SCENES[audit.NAME]
    initial = uint(rows[0], "frameSequence", minimum=audit.TICKS[0])
    observed = {}
    last_generation = last_source = generation_start = 0
    for i, (tick, row) in enumerate(zip(audit.TICKS, rows, strict=True), 1):
        frame = initial+i-1
        expect(row, tick=tick, requestId=i, frameSequence=frame, sceneGIRequest="diffuse", sceneGISamples=1,
               sceneGISamplingFlags=FLAGS, sceneGISurfaceMode=mode, historySampled=True, historyCommitted=True,
               historyResetReasons=0, localShadowDraws=0, cameraIdentity=rows[0]["cameraIdentity"])
        for key in ("visibleObjects", "opaqueDraws", "shadowDraws", "vegetationVelocityDraws", "executedObjectIdHash"):
            uint(row, key, minimum=1)
        stats, gi = row["sceneGI"], row["diffuseGI"]
        expect(stats, lightContentKey=rows[0]["sceneGI"]["lightContentKey"],
               **dict(zip(scene.LIGHTS, lights, strict=True)), **dict(zip(scene.TABLES, tables, strict=True)))
        audit.temporal.validate_scene_counters(stats, gi, frame, "diffuse", 1, sampling_flags=FLAGS, surface_mode=mode)
        expect(gi, historySampled=True)
        uint(stats, "shadowVisible", minimum=1)
        cache = stats["sampling"]["surfaceCache"]
        previous, generation = cache["sourceFrame"], cache["generation"]
        record = entries[i]
        expect(record, frame=frame, tick=tick-1, seed=replay.sampling_phase(tick-1, seed),
               mode=mode, generation=generation, previous=previous)
        # At the left edge the generation may predate the window. Once a
        # transition is observed, even an unseen source must belong to the
        # new interval. A delayed publication can never revive the old table.
        if last_generation and generation != last_generation:
            require(generation > last_generation and not previous, f"Invalid generation transition at {tick}")
            generation_start, last_source = frame, 0
        if previous:
            require(previous >= generation_start, f"Source predates current generation at {tick}")
            require(last_source <= previous and 1 <= frame-previous <= 8, f"Stale or regressed source at {tick}")
            if previous in observed:
                require(not cache["hits"] or observed[previous]["written"] > 0, "Hit on an empty observed table")
            last_source = previous
        elif last_source:
            require(frame-last_source > 8, f"Lost an unexpired same-generation source at {tick}")
        observed[frame], last_generation = cache, generation
        checks = activity(cache)
        checks["activeProbes"] = stats["sampling"]["gather"]["activeProbes"] > 0
        row["surfaceResult"] = dict(record, sourceAge=frame-previous if previous else None,
            sourceEvidence=("inWindow" if previous in observed else "beforeWindow") if previous else "none",
            activity=checks, exercised=all(checks.values()))


def capture(run, api, mode, ledger, context):
    root, stem = scene.CAPTURES / run, audit.STEM
    study, pin = audit.registered(root / "study.json", ledger, run)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == run)
    expect(task, command=f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
           f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
           "-Scenes rainfall-gorge -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
           "-View walkthrough -CaptureTick 900 -Width 2560 -Height 1440 -BorderlessWindow "
           "-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 3 -SceneGIMask alpha -SceneGIGather "
           f"-SceneGISurface {mode}")
    expect(study, backend=api, runId=run, preset=matrix.PRESET, configuration="Release", visualApproval=False,
           cookedShaderRoot=context["shaderRoot"], sceneGISamplingFlags=FLAGS, sceneGISurfaceMode=mode)
    require(re.fullmatch("[0-9a-f]{40}", study["sourceCommit"]) and
            checksum(study["executableSha256"], "program") == context["executableSha256"], "Changed program")
    # The canonical reader binds the exact launch, native diagnostics, owners,
    # temporal history, submission and presentation to all three image hashes.
    current, rows = audit.temporal.read_gorge_sampling(root, "surface-"+mode)
    require(current == study, "Study changed during audit")
    item, = study["results"]
    expect(item, scene=audit.NAME, pipeline="deferred", report=str(root / (stem+".json")), catalog=context["catalog"],
           deterministicSeed=context["fixedTime"]["deterministicSeed"], sceneGISurfaceMode=mode)
    require(checksum(item["catalogSha256"], "catalog") == context["catalogSha256"], "Changed catalog")

    def load(suffix, key):
        return parse(checked_bytes(root / (stem+suffix+".json"), item[key]))

    launch = load("-launch", "launchSha256")
    expect(launch, readyTimeoutMs=1200000, sceneGISamplingFlags=FLAGS, sceneGISurfaceMode=mode)
    require("--borderless-window" in launch["arguments"], "Missing borderless capture")
    uint(launch, "processElapsedMs", minimum=1)
    scene.check_native(load("-native", "nativeSha256"), api)
    log = root / (stem+".log")
    raw = checked_bytes(log, item["logSha256"])
    scene.check_log(raw.decode("utf8", "replace"), api)
    require(matrix.check_log(log) == item["logSha256"].lower(), "Log changed")
    shader = Path(context["archive"]) / Path(context["shaderRoot"]).relative_to(scene.BUILD)
    inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
    proof = scene.history.check_shaders(dict(study, cookedShaderRoot=str(shader)), shader,
                                        {"inventorySha256": inventory}, False)
    require(proof == context["shaderFixtureSha256"], "Changed shader proof")
    sample = load("", "reportSha256")
    expect(sample, assetId=scene.SCENES[audit.NAME][0], assetLoaded=True, diagnostics=True,
           screenshotPath=str(root / (stem+".ppm")))
    expect(sample["readiness"], minimumFrames=900, maximumFrames=2400)
    matrix.asset_location(sample, context["catalog"], declared_root=context["package"], manifest=context["manifest"])
    assets = scene.history.check_assets(sample, Path(context["package"]))
    require(sorted(assets) == context["assetIds"], "Incomplete Gorge assets")
    route = audit.event.route(sample)
    expect(route, chunks=64)
    require(abs(route["elapsedSeconds"] - 15) < .001 and route["cumulativeMeshLODSwitches"] > 0, "Wrong endpoint")
    view = sample["visualContractReceipt"]
    expect(view, manifestContentSha256=context["manifestSha256"], fixedTimeNumerator=1, fixedTimeDenominator=60,
           deterministicSeed=item["deterministicSeed"])
    execution, d = view["renderExecutionReceipt"], sample["renderDiagnostics"]
    scene.check_history(execution, d, rows[-1]["frameSequence"])
    expect(d, sceneGISurfaceMode=mode, renderSceneObjectCount=scene.SCENES[audit.NAME][2][0], renderSceneLightCount=1,
           renderSceneValueLightCount=1, materialUsedFallback=False, opaqueMaterialFallbackBindingCount=0,
           vegetationVelocityDraws=rows[-1]["vegetationVelocityDraws"], directionalShadowOutputReady=True)
    expect(execution["deferredOpaque"], available=True, status="completed", executedPacketCount=rows[-1]["opaqueDraws"])
    work = {k: uint(d, k) for k in first.RASTER_WORK}
    work.update(sceneLightStateHash=uint(execution["lighting"], "sceneLightStateHash", minimum=1),
                opaqueMaterialBindingCount=uint(d, "opaqueMaterialBindingCount", minimum=1))
    return dict(run=run, command=task["command"], studySha256=pin, sourceCommit=study["sourceCommit"], assets=assets,
                route=route, shaderInventorySha256=inventory, shaderFixtureSha256=proof, finalRasterWork=work,
                passes=gather.graph(execution, gather.GATHER), profileHash=uint(execution, "profileHash", minimum=1),
                finalFrameIdentity=execution["frameIdentity"], finalViewIdentity=execution["viewIdentity"],
                frames=rows, **{k: item[k] for k in audit.event.PINS}), raw


def path_work(row):
    # Cache placement is contested. Compare the eligible workload, never
    # require identical winners, hit rates, or write/refresh counts.
    sampling = row["sceneGI"]["sampling"]
    return dict(gather.physical(row), sharedReceivers=sampling["sharedReceivers"],
                eligible=sampling["surfaceCache"]["eligible"], **sampling["gather"])


def compare(source, trial, mode, *, repeat=False):
    require(mode == "source" if repeat else mode in MODES[1:], "Wrong surface trial")
    issues = audit.matched_inputs(source, trial)
    frames = []
    for tick, x, y in zip(audit.TICKS, source["frames"], trial["frames"], strict=True):
        expect(x, tick=tick, sceneGISurfaceMode="source")
        expect(y, tick=tick, sceneGISurfaceMode=mode)
        inputs = audit.matched_frame(x, y)
        inputs.extend(audit.differences(x, y, ("sourceSceneRevision", "executedObjectIdHash", "transparentOrderHash")))
        a, b = path_work(x), path_work(y)
        changes = {k: [a[k], b[k]] for k in audit.differences(a, b, a)}
        left, right = x["surfaceResult"], y["surfaceResult"]
        display = display_delta(audit.read_rgb(source, x), audit.read_rgb(trial, y))
        checks = dict(matchedInputs=not issues and not inputs, workExact=not changes,
                      exercised=left["exercised"] and right["exercised"], rawExact=left["raw"] == right["raw"],
                      nonEmptyReadbacks=display["nonEmpty"], rgb8Exact=display["differentPixels"] == 0)
        frames.append(dict(tick=tick, checks=checks, passed=all(checks.values()), inputDifferences=inputs,
                           workDifferences=changes, rawSha256=[left["raw"], right["raw"]], display=display))
    return dict(reference="source", trial="sourceRepeat" if repeat else mode, inputDifferences=issues, frames=frames,
                passed=all(f["passed"] for f in frames))


def collect(result, *, repeat=False):
    prefix, api = result["prefix"], result["backend"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid capture prefix")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    context = result["product"] = first.product(prefix, api, ledger)
    runs, pairs = result["observations"], result["comparisons"]
    ready = set()
    labels = ("source", "sourceRepeat") if repeat else MODES
    for label in labels:
        mode = "source" if repeat else label
        run = f"{prefix}-window-surface-{mode}-{api}" + ("-r1" if label == "sourceRepeat" else "")
        try:
            runs[label], raw = capture(run, api, mode, ledger, context)
            bind(raw, runs[label]["frames"], mode, context["fixedTime"]["deterministicSeed"])
            ready.add(label)
        except first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{run}: {type(exc).__name__}: {exc}")
    for label in labels[1:]:
        if {"source", label} <= ready:
            try:
                pairs.append(compare(runs["source"], runs[label], "source" if repeat else label, repeat=repeat))
            except first.BAD_EVIDENCE as exc:
                result["errors"].append(f"source/{label}: {type(exc).__name__}: {exc}")
    if result["errors"]:
        return
    require(len(pairs) == len(labels) - 1 and first.product(prefix, api, ledger) == context, "Incomplete or changed inputs")
    result["evidenceComplete"] = True
    result["checks"] = {key: all(f["checks"][key] for pair in pairs for f in pair["frames"])
                        for key in pairs[0]["frames"][0]["checks"]}
    result["passed"] = all(result["checks"].values())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--backend", required=True, choices=scene.APIS)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--repeat-source", action="store_true")
    args = parser.parse_args()
    result = dict(schema="RVX.SurfaceCapture.v1", prefix=args.prefix, backend=args.backend,
                  passed=False, evidenceComplete=False, checks={}, performanceQualification=False,
                  visualApproval=False, observations={}, comparisons=[], errors=[],
                  scope="Gorge 898–900. Each mode is compared with source at the same tick. Raw hashes cover "
                        "full-resolution gathered RGBA16F before spatial and temporal filters. RGB8 compares "
                        "presented pixels. Source frame evidence covers only these three requests. Earlier table "
                        "completion is not independently observed. No attachment identity, timing or visual approval.")
    if args.repeat_source:
        result.update(schema="RVX.SurfaceSourceRepeat.v1",
                      scope="Same source mode, two independent launches at ticks 898–900. No cache reads or writes, "
                            "no timing or visual approval. This observation cannot override a four-way result.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result, repeat=args.repeat_source)
        except first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for error in result["errors"]:
        print(error)
    print(result["checks"])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

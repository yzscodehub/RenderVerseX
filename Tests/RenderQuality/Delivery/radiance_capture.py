"""Audit four registered Gorge world-space diffuse tail windows at ticks 898–900."""
import argparse
import json
from pathlib import Path
import re

import gorge_first_hit as first
import gorge_gather as gather
import gorge_retrace as replay
import gorge_sampling as audit
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene
import surface_capture as surface


MODES = surface.MODES
MARKER = "RVX_GI_RADIANCE_RESULT"
LINE = re.compile(replay.PREFIX + MARKER + "".join(
    f" {k}=(?P<{k}>{surface.FORMATS.get(k, '[0-9]+')})" for k in surface.FIELDS))


def parse_log(raw, *, count=3):
    require(type(count) is int and 1 <= count <= 32, "Invalid radiance request count")
    entries = {}
    for i, line in enumerate(raw.decode("utf-8-sig", "replace").splitlines(), 1):
        require(surface.MARKER not in line and "RVX_GI_GATHER_REJECTIONS" not in line,
                f"Mixed cache or gather evidence on line {i}")
        if MARKER not in line:
            continue
        match = LINE.fullmatch(line)
        require(match, f"Malformed radiance result on line {i}")
        record = match.groupdict()
        record["raw"] = checksum(record["raw"], f"radiance irradiance on line {i}")
        for k in surface.FIELDS:
            if k not in surface.FORMATS:
                record[k] = int(record[k])
                uint(record, k, bits=32 if k == "seed" else 64)
        request = record["request"]
        require(request not in entries, f"Duplicate radiance result for request {request}")
        entries[request] = record
    require(set(entries) == set(range(1, count + 1)), "Missing or unexpected radiance requests")
    return entries


def bind(raw, rows, mode, seed, *, full=False):
    entries = parse_log(raw)
    flags = 320 if full else 321
    require(mode in MODES and len(rows) == len(audit.TICKS), "Wrong mode or window length")
    _, lights, tables, _ = scene.SCENES[audit.NAME]
    initial = uint(rows[0], "frameSequence", minimum=audit.TICKS[0])
    for i, (tick, row) in enumerate(zip(audit.TICKS, rows, strict=True), 1):
        frame = initial+i-1
        expect(row, tick=tick, requestId=i, frameSequence=frame, sceneGIRequest="diffuse", sceneGISamples=1,
               sceneGISamplingFlags=flags, sceneGIRadianceMode=mode, historySampled=True, historyCommitted=True,
               historyResetReasons=0, localShadowDraws=0, cameraIdentity=rows[0]["cameraIdentity"])
        require("sceneGISurfaceMode" not in row, "Mixed surface and radiance modes")
        for key in ("visibleObjects", "opaqueDraws", "shadowDraws", "vegetationVelocityDraws", "executedObjectIdHash"):
            uint(row, key, minimum=1)
        stats, gi = row["sceneGI"], row["diffuseGI"]
        expect(stats, lightContentKey=rows[0]["sceneGI"]["lightContentKey"],
               **dict(zip(scene.LIGHTS, lights, strict=True)), **dict(zip(scene.TABLES, tables, strict=True)))
        audit.temporal.validate_scene_counters(stats, gi, frame, "diffuse", 1, sampling_flags=flags, radiance_mode=mode)
        expect(gi, historySampled=True)
        uint(stats, "shadowVisible", minimum=1)
        cache = stats["sampling"]["radianceCache"]
        previous = cache["sourceFrame"]
        record = entries[i]
        expect(record, frame=frame, tick=tick-1, seed=replay.sampling_phase(tick-1, seed),
               mode=mode, generation=cache["generation"], previous=previous)
        activity = surface.activity(cache)
        activity["activeProbes"] = stats["sampling"]["gather"]["activeProbes"] > 0
        row["radianceResult"] = dict(record, sourceAge=frame-previous if previous else None,
            sourceEvidence=("inWindow" if previous >= initial else "beforeWindow") if previous else "none",
            hitFraction=cache["hits"]/cache["queries"] if cache["queries"] else None,
            highResidualFraction=cache["highResiduals"]/cache["verified"] if cache["verified"] else None,
            activity=activity, exercised=all(activity.values()))
    audit.temporal.validate_radiance_history(rows)


def arm(mode, full):
    require(mode in MODES and type(full) is bool, "Invalid radiance arm")
    return "radiance-" + mode + ("-full" if full else "")


def capture(run, api, mode, ledger, context, *, full=False):
    tag = arm(mode, full)
    flags = 320 if full else 321
    mask = "" if full else " -SceneGIMask alpha"
    require(run.endswith(f"-window-{tag}-{api}"), "Wrong radiance capture selection")
    root, stem = scene.CAPTURES / run, audit.STEM
    study, pin = audit.registered(root / "study.json", ledger, run)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == run)
    expect(task, command=f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
           f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
           "-Scenes rainfall-gorge -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
           "-View walkthrough -CaptureTick 900 -Width 2560 -Height 1440 -BorderlessWindow "
           f"-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 3{mask} -SceneGIGather "
           f"-SceneGIRadiance {mode}")
    expect(study, backend=api, runId=run, preset=matrix.PRESET, configuration="Release", visualApproval=False,
           cookedShaderRoot=context["shaderRoot"], sceneGISamplingFlags=flags, sceneGIRadianceMode=mode)
    require(re.fullmatch("[0-9a-f]{40}", study["sourceCommit"]) and
            checksum(study["executableSha256"], "program") == context["executableSha256"], "Changed program")
    # The canonical reader binds the exact launch, native diagnostics, owners,
    # temporal history, submission and presentation to all three image hashes.
    current, rows = audit.temporal.read_gorge_sampling(root, tag)
    require(current == study, "Study changed during audit")
    item, = study["results"]
    expect(item, scene=audit.NAME, pipeline="deferred", report=str(root / (stem+".json")), catalog=context["catalog"],
           deterministicSeed=context["fixedTime"]["deterministicSeed"], sceneGIRadianceMode=mode)
    require(checksum(item["catalogSha256"], "catalog") == context["catalogSha256"], "Changed catalog")

    def load(suffix, key):
        return parse(checked_bytes(root / (stem+suffix+".json"), item[key]))

    launch = load("-launch", "launchSha256")
    expect(launch, readyTimeoutMs=1200000, sceneGISamplingFlags=flags, sceneGIRadianceMode=mode)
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
    expect(d, sceneGIRadianceMode=mode, renderSceneObjectCount=scene.SCENES[audit.NAME][2][0], renderSceneLightCount=1,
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


def work(row):
    sampling = row["sceneGI"]["sampling"]
    c = sampling["radianceCache"]
    # Neither successful writes nor races describe a physical ray. R already
    # includes visibility and the independently measured tail segments T.
    return dict(gather.physical(row), sharedReceivers=sampling["sharedReceivers"], segmentLimit=sampling["segmentLimit"],
                eligible=c["eligible"], tailSegments=c["tailSegments"], **sampling["gather"])


def compare(source, trial, mode):
    require(mode in MODES[1:], "Wrong radiance trial")
    reuse = mode == "reuse"
    issues = audit.matched_inputs(source, trial)
    frames = []
    previous = None
    for tick, x, y in zip(audit.TICKS, source["frames"], trial["frames"], strict=True):
        expect(x, tick=tick, sceneGIRadianceMode="source")
        expect(y, tick=tick, sceneGIRadianceMode=mode, sceneGISamplingFlags=x["sceneGISamplingFlags"])
        inputs = audit.matched_frame(x, y)
        inputs.extend(audit.differences(x, y, ("sourceSceneRevision", "executedObjectIdHash", "transparentOrderHash")))
        a, b = work(x), work(y)
        changes = {k: [a[k], b[k]] for k in audit.differences(a, b, a)}
        lighting = ("lightEvaluations", "shadowRays", "shadowVisible")
        tail = ("tailSegments", "physicalRays", "physicalHits", "transportRays", "transmissionSegments",
                "probeRays", "fallbackRays")
        plan_changes = [k for k in changes if k not in lighting+tail]
        saved_tails = a["tailSegments"] - b["tailSegments"]
        saved_rays = a["physicalRays"] - b["physicalRays"]
        saved_hits = a["physicalHits"] - b["physicalHits"]
        saved_transmission = a["transmissionSegments"] - b["transmissionSegments"]
        reused = y["sceneGI"]["sampling"]["radianceCache"]["reused"]
        maximum_saved = reused * (a["segmentLimit"] - 1)
        left, right = x["radianceResult"], y["radianceResult"]
        src, dst = audit.read_rgb(source, x), audit.read_rgb(trial, y)
        error, delta = audit.errors(src, dst)
        exact = dict(work=not changes, raw=left["raw"] == right["raw"], rgb8=error["differentPixels"] == 0)
        checks = dict(matchedInputs=not issues and not inputs, sameFirstWork=not plan_changes,
                      sameDirectAndVisibility=not any(k in changes for k in lighting),
                      exercised=left["exercised"] and right["exercised"],
                      nonEmptyReadbacks=all(int(p.max())-int(p.min()) > 16 for p in (src, dst)))
        if reuse:
            # A reused direction still traces its first hit. It removes at
            # least one tail segment and at most the rest of its path budget.
            # A miss (including a failed volume exit) ends the direction.
            # Every removed transmission segment was also a physical hit.
            checks.update(fewerTailSegments=saved_tails > 0, fewerPhysicalRays=saved_rays > 0,
                          tailSavingsBounded=reused <= saved_tails <= maximum_saved,
                          unchangedNonTailRays=saved_rays == saved_tails,
                          hitSavingsBounded=0 <= saved_hits <= saved_tails,
                          missSavingsBounded=0 <= saved_tails-saved_hits <= reused,
                          transmissionNotIncreased=saved_transmission >= 0,
                          transmissionSavingsBounded=0 <= saved_transmission <= saved_hits,
                          probeRaysNotIncreased=b["probeRays"] <= a["probeRays"],
                          fallbackRaysNotIncreased=b["fallbackRays"] <= a["fallbackRays"], quality=error["passed"])
        else:
            checks.update(workExact=exact["work"], rawExact=exact["raw"], rgb8Exact=exact["rgb8"])
        frame = dict(tick=tick, checks=checks, passed=all(checks.values()), inputDifferences=inputs,
                     firstWorkDifferences=plan_changes, workDifferences=changes, sourceWork=a, trialWork=b,
                     savedTailSegments=saved_tails, savedPhysicalRays=saved_rays, savedPhysicalHits=saved_hits,
                     savedTailMisses=saved_tails-saved_hits, savedTransmissionSegments=saved_transmission,
                     reused=reused, expectedSavedTailRange=[reused, maximum_saved],
                     tailReductionFraction=saved_tails/a["tailSegments"] if a["tailSegments"] else None,
                     physicalRayReductionFraction=saved_rays/a["physicalRays"],
                     exact=exact, rawSha256=[left["raw"], right["raw"]], error=error)
        if previous is not None:
            frame["temporal"] = audit.residual(previous, delta)
        previous = delta
        frames.append(frame)
    return dict(reference="source", trial=mode, inputDifferences=issues, frames=frames,
                passed=all(f["passed"] for f in frames))


def collect(result):
    prefix, api, full = result["prefix"], result["backend"], result["full"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid capture prefix")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    context = result["product"] = first.product(prefix, api, ledger)
    runs, pairs = result["observations"], result["comparisons"]
    ready = set()
    for mode in MODES:
        run = f"{prefix}-window-{arm(mode, full)}-{api}"
        try:
            runs[mode], raw = capture(run, api, mode, ledger, context, full=full)
            bind(raw, runs[mode]["frames"], mode, context["fixedTime"]["deterministicSeed"], full=full)
            ready.add(mode)
        except first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{run}: {type(exc).__name__}: {exc}")
    for mode in MODES[1:]:
        if {"source", mode} <= ready:
            try:
                pairs.append(compare(runs["source"], runs[mode], mode))
            except first.BAD_EVIDENCE as exc:
                result["errors"].append(f"source/{mode}: {type(exc).__name__}: {exc}")
    if result["errors"]:
        return
    require(len(pairs) == 3 and first.product(prefix, api, ledger) == context, "Incomplete or changed inputs")
    result["evidenceComplete"] = True
    result["checks"] = {p["trial"]: {key: all(f["checks"][key] for f in p["frames"])
                                    for key in p["frames"][0]["checks"]} for p in pairs}
    result["passed"] = all(p["passed"] for p in pairs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--backend", required=True, choices=scene.APIS)
    parser.add_argument("--full", action="store_true", help="Require all four -full captures without the alpha mask")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.RadianceCapture.v1", prefix=args.prefix, backend=args.backend,
                  full=args.full, sceneGISamplingFlags=320 if args.full else 321,
                  passed=False, evidenceComplete=False, checks={}, performanceQualification=False,
                  visualApproval=False, observations={}, comparisons=[], errors=[], limits=audit.LIMITS,
                  largeChannelAbove=32, scope="Gorge 898–900, diffuse 1 spp. Exact physical work, gathered raw "
                  "RGBA16F SHA-256 and RGB8 for fill and verify. Per-frame RGB8 limits for reuse. Temporal "
                  "residuals and high residual counts are descriptive. Matching work does not establish attachment "
                  "identity. Earlier table publication is not independently observed. No timing or visual approval.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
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

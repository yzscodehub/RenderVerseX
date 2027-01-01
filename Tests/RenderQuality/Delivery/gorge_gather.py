"""Compare the registered native Gorge alpha control and 8x8 gather, ticks 898–900."""
import argparse
import json
from pathlib import Path
import re

import gorge_first_hit as first
import gorge_sampling as audit
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene


CONTROL, GATHER = "control-alpha", "gather-alpha"
FLAGS = {CONTROL: 1, GATHER: 65}
NAME, STEM = audit.NAME, audit.STEM
SIZE = (2560, 1440)
ORDER = ("DiffuseGICounterClear", "DiffuseGIProbePlan8", "RayTracedDiffuseGI", "DiffuseGIProbeGather8",
         "DiffuseGISpatial1", "DiffuseGISpatial2", "DiffuseGITemporalResolve", "DiffuseGIReplacement",
         "DiffuseGIDiagnosticReadback")


def study_for(run, api, arm, ledger):
    root = scene.CAPTURES / run
    study, pin = audit.registered(root / "study.json", ledger, run)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == run)
    expect(task, command=f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
           f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
           "-Scenes rainfall-gorge -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
           "-View walkthrough -CaptureTick 900 -Width 2560 -Height 1440 -BorderlessWindow "
           "-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 3 -SceneGIMask alpha" +
           (" -SceneGIGather" if arm == GATHER else ""))
    expect(study, backend=api, runId=run, view="walkthrough", renderPath="direct", sceneGI="diffuse",
           sceneGISamples=1, sceneGISamplingFlags=FLAGS[arm], captureTick=900, captureWindow=3,
           showcaseProfile="realtime", preset=matrix.PRESET, configuration="Release", visualApproval=False,
           width=SIZE[0], height=SIZE[1])
    return root, study, pin, task["command"]


def graph(execution, arm):
    features = execution["features"]
    audit.temporal.validate_gi_owners(features, dict(diffuseGIFeatureId=13), gather=arm == GATHER)
    owners = {}
    for row, (owner, phase) in zip(features, scene.history.SPLIT, strict=True):
        names = row["graphPassNames"]
        expect(row, featureId=owner, phase=phase, requirement="required", graphPassCount=len(names),
               executedGraphPassCount=len(names), contractCompletedWithoutGraphWork=not names)
        audit.temporal.validate_split_readiness(row)
        owners[owner] = names
    expected = ORDER if arm == GATHER else tuple(scene.history.GI_PASSES)
    require(tuple(owners[13]) == expected, "Wrong incident, plan or reconstruction order")
    for owner, passes in ((4, ("GBufferPass", "ShadowPass", "CameraVelocityPass", "ObjectVelocityPass")),
                          (5, ("DeferredLightingPass",)), (7, ("GTAOTemporalResolve",)), (6, ("RiverSurface",)),
                          (2, ("ExposureAdaptation", "TAAResolve", "ToneMapping"))):
        require(all(owners[owner].count(p) == 1 for p in passes), f"Wrong raster work for owner {owner}")
    return owners


def validate_frames(rows, arm):
    require(len(rows) == len(audit.TICKS), "Incomplete gather window")
    _, lights, tables, _ = scene.SCENES[NAME]
    initial = uint(rows[0], "frameSequence", minimum=audit.TICKS[0])
    for i, (tick, row) in enumerate(zip(audit.TICKS, rows, strict=True)):
        expect(row, tick=tick, requestId=i+1, frameSequence=initial+i, sceneGIRequest="diffuse",
               sceneGISamples=1, sceneGISamplingFlags=FLAGS[arm], historySampled=True, historyCommitted=True,
               historyResetReasons=0, localShadowDraws=0, cameraIdentity=rows[0]["cameraIdentity"])
        for key in ("cameraIdentity", "visibleObjects", "opaqueDraws", "shadowDraws", "vegetationVelocityDraws",
                    "executedObjectIdHash", "sourceSceneRevision"):
            uint(row, key, minimum=1)
        uint(row, "transparentOrderHash")
        stats, gi = row["sceneGI"], row["diffuseGI"]
        expect(stats, lightContentKey=rows[0]["sceneGI"]["lightContentKey"],
               **dict(zip(scene.LIGHTS, lights, strict=True)), **dict(zip(scene.TABLES, tables, strict=True)))
        # The shared decoder checks types, v1/v2 exclusivity, the three independent
        # plan/dispatch/resolve counts, the D=4A+F path budget and physical visibility.
        audit.temporal.validate_scene_counters(stats, gi, initial+i, "diffuse", 1, sampling_flags=FLAGS[arm])
        expect(gi, historySampled=True)
        uint(stats, "shadowVisible", minimum=1)


def capture(run, api, arm, ledger, context):
    root, study, pin, command = study_for(run, api, arm, ledger)
    expect(study, cookedShaderRoot=context["shaderRoot"])
    require(re.fullmatch("[0-9a-f]{40}", study["sourceCommit"]) and
            checksum(study["executableSha256"], "program") == context["executableSha256"],
            "Missing source or changed executable")
    # Binds hashes, options, native dispatch diagnostics, exposures and the
    # final presented sample to its window. No static-view or legacy fallback.
    current, rows = audit.temporal.read_gorge_sampling(root, arm)
    require(current == study, "Study changed during audit")
    validate_frames(rows, arm)
    item, = study["results"]
    expect(item, scene=NAME, pipeline="deferred", report=str(root / (STEM + ".json")), catalog=context["catalog"],
           deterministicSeed=context["fixedTime"]["deterministicSeed"])
    require(checksum(item["catalogSha256"], "catalog") == context["catalogSha256"], "Changed asset catalog")

    def load(suffix, key):
        return parse(checked_bytes(root / (STEM + suffix + ".json"), item[key]))

    launch = load("-launch", "launchSha256")
    expect(launch, readyTimeoutMs=1200000, sceneGISamplingFlags=FLAGS[arm])
    require("--borderless-window" in launch["arguments"], "Missing borderless capture")
    uint(launch, "processElapsedMs", minimum=1)
    scene.check_native(load("-native", "nativeSha256"), api)
    log = root / (STEM + ".log")
    scene.check_log(checked_bytes(log, item["logSha256"]).decode("utf8", "replace"), api)
    require(matrix.check_log(log) == item["logSha256"].lower(), "Log changed")
    shader = Path(context["archive"]) / Path(context["shaderRoot"]).relative_to(scene.BUILD)
    inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
    proof = scene.history.check_shaders(dict(study, cookedShaderRoot=str(shader)), shader,
                                        {"inventorySha256": inventory}, False)
    require(proof == context["shaderFixtureSha256"], "Changed shader proof")
    sample = load("", "reportSha256")
    expect(sample, assetId=scene.SCENES[NAME][0], assetLoaded=True, diagnostics=True,
           screenshotPath=str(root / (STEM + ".ppm")))
    expect(sample["readiness"], minimumFrames=900, maximumFrames=2400)
    matrix.asset_location(sample, context["catalog"], declared_root=context["package"], manifest=context["manifest"])
    assets = scene.history.check_assets(sample, Path(context["package"]))
    require(sorted(assets) == context["assetIds"], "Incomplete Gorge assets")
    route = audit.event.route(sample)
    expect(route, chunks=64)
    require(abs(route["elapsedSeconds"] - 15.0) < .001 and route["cumulativeMeshLODSwitches"] > 0,
            "Wrong walkthrough endpoint")
    view = sample["visualContractReceipt"]
    expect(view, manifestContentSha256=context["manifestSha256"], fixedTimeNumerator=1, fixedTimeDenominator=60,
           deterministicSeed=item["deterministicSeed"])
    execution, d = view["renderExecutionReceipt"], sample["renderDiagnostics"]
    scene.check_history(execution, d, rows[-1]["frameSequence"])
    lighting = execution["lighting"]
    expect(lighting, csmExecutionReady=True, iblExecutionReady=True)
    expect(execution["deferredOpaque"], available=True, status="completed", executedPacketCount=rows[-1]["opaqueDraws"])
    expect(d, renderSceneObjectCount=scene.SCENES[NAME][2][0], renderSceneLightCount=1, renderSceneValueLightCount=1,
           vegetationVelocityDraws=rows[-1]["vegetationVelocityDraws"], materialUsedFallback=False,
           directionalShadowSamplingEnabled=True, directionalShadowOutputReady=True, materialReady=True,
           presentedMaterialBindingsAvailable=True, presentedMaterialBindingsOverflow=False,
           opaqueMaterialBindingsAvailable=True, opaqueMaterialFallbackBindingCount=0, opaqueMaterialFallbackTextureFlags=0)
    work = {k: uint(d, k) for k in first.RASTER_WORK}
    work.update(sceneLightStateHash=uint(lighting, "sceneLightStateHash", minimum=1),
                opaqueMaterialBindingCount=uint(d, "opaqueMaterialBindingCount", minimum=1))
    return dict(run=run, command=command, studySha256=pin, sourceCommit=study["sourceCommit"], assets=assets,
                route=route, shaderInventorySha256=inventory, shaderFixtureSha256=proof, passes=graph(execution, arm),
                finalRasterWork=work, profileHash=uint(execution, "profileHash", minimum=1),
                gpuSceneAllocationBytes=uint(d, "gpuSceneAllocationBytes", minimum=1),
                finalFrameIdentity=execution["frameIdentity"], finalViewIdentity=execution["viewIdentity"],
                frames=rows, **{k: item[k] for k in audit.event.PINS})


def physical(row):
    stats, gi = row["sceneGI"], row["diffuseGI"]
    sampling = stats["sampling"]
    gather = sampling.get("gather")
    directions = gather["probeDirections"] + gather["fallbackReceivers"] if gather else stats["receivers"]
    return dict(receivers=stats["receivers"], tracedReceivers=sampling["tracedReceivers"], directions=directions,
                physicalRays=gi["rays"], physicalHits=gi["hits"], transportRays=gi["rays"] - stats["shadowRays"],
                transmissionSegments=gi.get("transmissionSegments"), lightEvaluations=stats["lightEvaluations"],
                shadowRays=stats["shadowRays"], shadowVisible=stats["shadowVisible"])


def coverage(row):
    stats = row["sceneGI"]
    p = stats["sampling"]
    g = p["gather"]
    a, f, r = g["activeProbes"], g["fallbackReceivers"], stats["receivers"]
    # These are independent upper bounds. The counters do not split shadow
    # rays by branch, so the global shadow count cannot be assigned to either.
    def budget(directions):
        path = p["segmentLimit"] * directions
        return min(2 * path, path + stats["shadowRays"])

    width, height = g["width"], g["height"]
    tiles = g["dispatchWidth"] * g["dispatchHeight"] // 4
    atlas_height = height + (4 * tiles + width - 1) // width
    return dict(activeProbes=a, tiles=tiles, activeTileFraction=a / tiles, allFallback=a == 0,
                gatheredReceivers=g["gatheredReceivers"], gatheredFraction=g["gatheredReceivers"] / r,
                fallbackReceivers=f, fallbackFraction=f / r, probeDirections=g["probeDirections"],
                probeRays=g["probeRays"], fallbackRays=g["fallbackRays"],
                probeRayUpperBound=budget(4*a), fallbackRayUpperBound=budget(f),
                rayDispatch=[g["dispatchWidth"], g["dispatchHeight"]], nativeExtent=[width, height],
                logicalStorageBytes=dict(plan=tiles*16, atlas=width*atlas_height*8, resolved=width*height*8))


def compare(control, gather):
    issues = audit.matched_inputs(control, gather)
    frames = []
    previous = None
    for tick, x, y in zip(audit.TICKS, control["frames"], gather["frames"], strict=True):
        expect(x, tick=tick, sceneGISamplingFlags=FLAGS[CONTROL])
        expect(y, tick=tick, sceneGISamplingFlags=FLAGS[GATHER])
        work = audit.matched_frame(x, y)
        work.extend(audit.differences(x, y, ("sourceSceneRevision", "executedObjectIdHash", "transparentOrderHash")))
        a, b, observed = physical(x), physical(y), coverage(y)
        src, dst = audit.read_rgb(control, x), audit.read_rgb(gather, y)
        error, diff = audit.errors(src, dst)
        checks = dict(matchedInputs=not issues and not work,
                      nonEmptyReadbacks=all(int(p.max()) - int(p.min()) > 16 for p in (src, dst)),
                      activeProbes=observed["activeProbes"] > 0, fewerDirections=b["directions"] < a["directions"],
                      fewerPhysicalRays=b["physicalRays"] < a["physicalRays"], quality=error["passed"])
        frame = dict(tick=tick, checks=checks, passed=all(checks.values()), workDifferences=work,
                     control=a, gather=b, coverage=observed, error=error,
                     directionReductionFraction=1 - b["directions"] / a["directions"],
                     physicalRayReductionFraction=1 - b["physicalRays"] / a["physicalRays"],
                     sameDrawPlanHash=x["drawPlanHash"] == y["drawPlanHash"])
        if previous is not None:
            frame["temporal"] = audit.residual(previous, diff)
        previous = diff
        frames.append(frame)
    return dict(reference=CONTROL, trial=GATHER, inputDifferences=issues, frames=frames,
                passed=all(f["passed"] for f in frames))


def collect(result):
    prefix, api = result["prefix"], result["backend"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid capture prefix")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    context = result["product"] = first.product(prefix, api, ledger)
    runs = result["observations"]
    for arm in FLAGS:
        run = f"{prefix}-window-{arm}-{api}"
        try:
            runs[arm] = capture(run, api, arm, ledger, context)
        except first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{run}: {type(exc).__name__}: {exc}")
    if result["errors"]:
        return
    pair = compare(runs[CONTROL], runs[GATHER])
    result["comparisons"].append(pair)
    require(first.product(prefix, api, ledger) == context, "Archive changed during audit")
    result["evidenceComplete"] = True

    def every(*fields):
        return all(frame["checks"][key] for frame in pair["frames"] for key in fields)

    result["sameWork"] = every("matchedInputs")
    result["workReduced"] = result["sameWork"] and every("activeProbes", "fewerDirections", "fewerPhysicalRays")
    result["qualityPassed"] = result["sameWork"] and every("nonEmptyReadbacks", "quality")
    result["passed"] = pair["passed"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--backend", required=True, choices=scene.APIS)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeGather.v1", prefix=args.prefix, backend=args.backend, passed=False,
                  evidenceComplete=False, sameWork=False, qualityPassed=False, workReduced=False,
                  visualApproval=False, performanceQualification=False, observations={}, comparisons=[], errors=[],
                  limits=audit.LIMITS, largeChannelAbove=32,
                  scope="Gorge ticks 898–900. Per-frame RGB8 vs alpha 1 spp. Temporal residuals are descriptive. "
                        "Matching scene, order and work counters cannot prove attachment equality. Draw plan hashes "
                        "are process-local. Legacy control has no transmission count. Logical storage uses texture "
                        "extents and texel size only, excluding alignment and allocator overhead. No timing, VRAM "
                        "qualification, approval or long-term stability conclusion.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for error in result["errors"]:
        print(error)
    for pair in result["comparisons"]:
        print(pair["inputDifferences"], [(f["tick"], [k for k, v in f["checks"].items() if not v])
                                         for f in pair["frames"]])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

"""Bind Plan8 fallback reasons to four registered Hero captures and the Gorge window."""
import argparse
import json
from pathlib import Path
import re

import gorge_gather as gather
import gorge_retrace as replay
import gorge_sampling as audit
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene


PILOTS = {"gather-alpha": audit.NAME, "room": "authored-living-room",
          "station": "roadside-station", "bistro": "bistro-showcase"}
MARKER = "RVX_GI_GATHER_REJECTIONS"
REASONS = ("partial", "surface", "masked", "material", "motion", "noAnchor", "otherSlot", "plane", "disconnected")
FIELDS = ("frame", "request", "tick", "seed", "receivers", "fallback", *REASONS)
LINE = re.compile(replay.PREFIX + MARKER + "".join(f" {k}=(?P<{k}>[0-9]+)" for k in FIELDS))


def bind(raw, rows, seed, ticks):
    entries = {}
    for number, line in enumerate(raw.decode("utf-8-sig", "replace").splitlines(), 1):
        if MARKER not in line:
            continue
        match = LINE.fullmatch(line)
        require(match, f"Malformed rejection line {number}")
        record = {k: int(v) for k, v in match.groupdict().items()}
        for k in FIELDS:
            uint(record, k, bits=64 if k in ("frame", "request", "tick") else 32)
        request = record["request"]
        require(request not in entries, f"Repeated rejection record for request {request}")
        entries[request] = record
    require(set(entries) == set(range(1, len(ticks)+1)), "Missing or unexpected rejection requests")
    frames = []
    for i, (tick, row) in enumerate(zip(ticks, rows, strict=True), 1):
        expect(row, tick=tick, requestId=i, sceneGISamplingFlags=65)
        stats = row["sceneGI"]
        audit.temporal.validate_scene_counters(stats, row["diffuseGI"], row["frameSequence"], "diffuse", 1,
                                               sampling_flags=65)
        receivers = stats["receivers"]
        fallback = stats["sampling"]["gather"]["fallbackReceivers"]
        record = entries[i]
        expect(record, frame=row["frameSequence"], request=i, tick=tick-1, seed=replay.sampling_phase(tick-1, seed),
               receivers=receivers, fallback=fallback)
        require(sum(record[k] for k in REASONS) == fallback, f"Unaccounted fallback at tick {tick}")
        reasons = {k: dict(count=record[k], fractionOfFallback=record[k]/fallback if fallback else None,
                           fractionOfReceivers=record[k]/receivers) for k in REASONS}
        frames.append(dict(tick=tick, effectTick=tick-1, frame=record["frame"], request=i, seed=record["seed"],
                           reasons=reasons, coverage=gather.coverage(row), physical=gather.physical(row)))
    return frames


def pilot_row(study, item, sample):
    """Project only the one submitted and presented colour request, including its v2 counters."""
    audit.temporal.validate_presentation(study, item, sample)
    d = sample["renderDiagnostics"]
    execution = sample["visualContractReceipt"]["renderExecutionReceipt"]
    frame = uint(sample, "presentedFrameSequence", minimum=8)
    exposure = scene.check_history(execution, d, frame)
    asset, lights, tables, (visible, opaque, transparent) = scene.SCENES[item["scene"]]
    expect(sample, schemaVersion=36, assetId=asset, assetLoaded=True, diagnostics=True)
    expect(d, sceneGISamplingFlags=65, visibleObjectCount=visible, opaqueExecutedDrawCountAvailable=True,
           opaqueExecutedDrawCount=opaque, transparentExecutedDrawCount=transparent, materialUsedFallback=False,
           renderSceneObjectCount=tables[0], renderSceneLightCount=sum(lights), renderSceneValueLightCount=sum(lights))
    expect(d["sceneGI"], **dict(zip(scene.LIGHTS, lights, strict=True)), **dict(zip(scene.TABLES, tables, strict=True)))
    expect(d, renderPolicyExecutionStatus="Completed", renderPolicyReportFrameSequence=frame,
           opaqueExecutionCompleted=True, presentedMaterialBindingsAvailable=True, presentedMaterialBindingsOverflow=False)
    # Station has some direct draws outside the deferred packet subset.
    deferred = execution["deferredOpaque"]
    expect(deferred, available=True, status="completed")
    require(0 < uint(deferred, "executedPacketCount") <= min(opaque, uint(deferred, "plannedPacketCount")),
            "Missing actual Deferred packets")
    gi = {k: d["diffuseGI" + k[0].upper() + k[1:]] for k in ("requested", "completed", "frameSequence",
          "historyFrameSequence", "historySampled", "historyCommitted", "rays", "hits", "invalidSamples",
          "failureMask", "transmissionSegments")}
    gi.update(featureId=item["diffuseGIFeatureId"], reflectedRays=d["litReflectionRays"], exposureStateContentHash=exposure)
    lane = dict(selectedTier=d["renderPolicySelectedTier"], executedTier=d["renderPolicyExecutedTier"],
                tierFallbackReason=d["renderPolicyTierFallbackReason"], directOpaqueDraws=d["gpuDrivenOpaqueDirectDrawCount"],
                indirectOpaqueBatches=d["gpuDrivenOpaqueIndirectBatchCount"],
                indirectSourcePackets=d["gpuDrivenOpaqueSubmittedSourcePacketCount"])
    row = dict(tick=8, requestId=1, frameSequence=frame, opaqueDraws=opaque, submission=lane,
               sceneGIRequest=d["sceneGIRequest"], sceneGISamples=d["sceneGISamples"], sceneGISamplingFlags=65,
               sceneGI=d["sceneGI"], diffuseGI=gi)
    audit.temporal.validate_scene_history(study, item, sample, [row], sampling_flags=65)
    audit.temporal.validate_submission(study, sample, [row])
    return row


def pilot(run, name, api, ledger, context):
    root, stem = scene.CAPTURES / run, name + "-deferred"
    study, pin = audit.registered(root / "study.json", ledger, run)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == run)
    expect(task, command=f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
           f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
           f"-Scenes {name} -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct -View hero "
           "-CaptureTick 8 -Width 2560 -Height 1440 -BorderlessWindow -SceneGI diffuse -SceneGISamples 1 "
           "-SceneGIMask alpha -SceneGIGather")
    expect(study, schema="RVX.RealSceneStudy", runId=run, backend=api, **matrix.COMMON, probe="none",
           width=2560, height=1440, captureTick=8, shortDiagnostic=True, visualApproval=False,
           showcaseProfile="realtime", sceneGI="diffuse", sceneGISamples=1, sceneGISamplingFlags=65,
           cookedShaderRoot=context["shaderRoot"])
    require("captureWindow" not in study and re.fullmatch("[0-9a-f]{40}", study["sourceCommit"]) and
            checksum(study["executableSha256"], "program") == context["executableSha256"], "Wrong pilot build")
    item, = study["results"]
    package = scene.BIN / "Assets" / matrix.PACKAGES[name]
    catalog, manifest = package / "catalog.json", package / "renderverse-samples.json"
    archive = Path(context["archive"])
    data = checked_bytes(archive / manifest.relative_to(scene.BUILD))
    seed = matrix.read_fixed_time(parse(data), name)["deterministicSeed"]
    expect(item, scene=name, pipeline="deferred", runId=run+"-"+stem, report=str(root / (stem+".json")),
           catalog=str(catalog), deterministicSeed=seed, sceneGISamplingFlags=65)
    inventory = digest(json.dumps(study["shaders"], separators=(",", ":")).encode())
    shader = archive / Path(context["shaderRoot"]).relative_to(scene.BUILD)
    proof = scene.history.check_shaders(dict(study, cookedShaderRoot=str(shader)), shader,
                                        {"inventorySha256": inventory}, False)
    require(proof == context["shaderFixtureSha256"], "Changed shader proof")
    launch = parse(checked_bytes(root / (stem+"-launch.json"), item["launchSha256"]))
    expect(launch, sceneGISamplingFlags=65, readyTimeoutMs=1200000 if name == "bistro-showcase" else 120000)
    args = launch["arguments"]
    require(args[-4:] == ["--scene-gi-mask", "alpha", "--scene-gi-gather", "--borderless-window"],
            "Wrong gather options")
    # All remaining arguments must be the existing short diffuse Hero launch.
    scene.check_launch(dict(launch, arguments=args[:-4]+args[-1:]), name, run, root, context["shaderRoot"],
                       study["executableSha256"], api, "diffuse", True)
    sample = parse(checked_bytes(root / (stem+".json"), item["reportSha256"]))
    expect(sample, screenshotPath=str(root / (stem+".ppm")))
    expect(sample["readiness"], waitRequested=True, ready=True, minimumFrames=8, maximumFrames=2400,
           timeoutMs=launch["readyTimeoutMs"])
    expect(sample["runtimeComposition"], cookedShaderRoot=context["shaderRoot"], cookedResourceRoot=str(package),
           runtimeOnlyComposition=True, cookedShaderProvider=True, qualifiedCookedShaderProvider=True,
           cookedResourcePolicy=True, sourceShaderFallbackEnabled=False)
    expect(sample["visualContractReceipt"], manifestContentSha256=digest(data), fixedTimeNumerator=1,
           fixedTimeDenominator=60, deterministicSeed=seed)
    matrix.asset_location(sample, str(catalog), declared_root=str(package), manifest=str(manifest))
    assets = scene.history.check_assets(sample, package)
    archive_catalog = parse(checked_bytes(archive / catalog.relative_to(scene.BUILD), item["catalogSha256"]))
    require(sorted(assets) == sorted(x["id"] for x in archive_catalog["assets"]), "Incomplete assets")
    native = parse(checked_bytes(root / (stem+"-native.json"), item["nativeSha256"]))
    scene.check_native(native, api)
    audit.temporal.validate_native(native, sample["renderDiagnostics"], api)
    scene.image_bytes(root / (stem+".ppm"), item["imageSha256"])
    log = root / (stem+".log")
    scene.check_log(checked_bytes(log, item["logSha256"]).decode("utf8", "replace"), api)
    require(matrix.check_log(log) == item["logSha256"].lower(), "Log changed")
    return dict(studySha256=pin, sourceCommit=study["sourceCommit"], shaderInventorySha256=inventory,
                frames=[pilot_row(study, item, sample)], **{k: item[k] for k in audit.event.PINS if k != "windowSha256"}), seed


def collect(result):
    prefix, api = result["prefix"], result["backend"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid capture prefix")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    context = result["product"] = gather.first.product(prefix, api, ledger)
    runs = result["observations"]
    for tag, name in [*PILOTS.items(), ("window", audit.NAME)]:
        window = tag == "window"
        run = f"{prefix}-window-gather-alpha-{api}" if window else f"{prefix}-pilot-{tag}-{api}"
        try:
            if window:
                state = gather.capture(run, api, gather.GATHER, ledger, context)
                seed = context["fixedTime"]["deterministicSeed"]
            else:
                state, seed = pilot(run, name, api, ledger, context)
            raw = checked_bytes(scene.CAPTURES / run / (name+"-deferred.log"), state["logSha256"])
            frames = bind(raw, state["frames"], seed, audit.TICKS if window else (8,))
            runs[run] = dict(scene=name, view="walkthrough" if window else "hero", frames=frames,
                             deterministicSeed=seed, sourceCommit=state["sourceCommit"],
                             shaderInventorySha256=state["shaderInventorySha256"], studySha256=state["studySha256"],
                             **{k: state[k] for k in audit.event.PINS if k in state})
        except gather.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{run}: {type(exc).__name__}: {exc}")
    if result["errors"]:
        return
    require(len(runs) == 5 and len({(s["sourceCommit"], s["shaderInventorySha256"]) for s in runs.values()}) == 1,
            "Incomplete or mixed program evidence")
    require(gather.first.product(prefix, api, ledger) == context, "Changed archive")
    result["passed"] = result["evidenceComplete"] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--backend", required=True, choices=scene.APIS)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.GatherRejections.v1", prefix=args.prefix, backend=args.backend, passed=False,
                  evidenceComplete=False, performanceQualification=False, visualApproval=False, observations={}, errors=[],
                  scope="Per captured presentation. First recorded rejection per fallback receiver. "
                        "Zero fallback leaves fractions of fallback undefined. No quality or timing verdict.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except gather.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for error in result["errors"]:
        print(error)
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

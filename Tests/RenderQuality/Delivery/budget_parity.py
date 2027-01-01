"""Audit stock and budgeted four-scene captures on the same installed Release host."""

import argparse
import re
from pathlib import Path

import history_parity as history
import matrix
from history_parity import BACKENDS, PROFILES, ROOT
from matrix import HEADER, checked_bytes, digest, expect, parse, require, uint


CLASSES = ("geometry", "lighting", "shadow", "texture")
METRICS = ("io", "decoded", "queued", "staging", "resident", "retiring")
LIMITS = ("io", "decoded", "queued", "staging", "device")
GPU = ("staging", "resident", "retiring")
COUNTERS = ("estimatedDeviceUploads", "queriedDeviceUploads", "deniedUploads",
            "deferredUploads", "poolRejections", "poolReserveSkips")
TABLE_CHARGES = ("residentBytes", "stagingBytes", "estimatedResidentBytes", "estimatedStagingBytes", "rejections")
ALLOCATION = re.compile(r"GPUScene: allocated set=(\d+) version=(\d+) tooSmall=(\d+) "
                        r"unusable=(\d+) awaitingCompletion=(\d+) recycled=(true|false)")


def amounts(values, names):
    require(type(values) is dict and set(values) == set(names), f"Expected exactly {names}")
    return {k: uint(values, k) for k in names}


def check_snapshot(snapshot, capacity):
    expect(snapshot, schemaVersion=1, enabled=True)
    uint(snapshot, "epoch", minimum=1)
    limits = amounts(snapshot["limits"], LIMITS)
    require(all(value == capacity for value in limits.values()), "Wrong byte limits")
    used, peak = (amounts(snapshot[k], METRICS) for k in ("used", "peak"))
    classes = snapshot["byClass"]
    require(type(classes) is dict and set(classes) == set(CLASSES), "Wrong budget classes")
    for group in classes.values():
        amounts(group, METRICS)
    for metric in METRICS:
        require(sum(group[metric] for group in classes.values()) == used[metric], f"Wrong {metric} class sum")
        require(used[metric] <= peak[metric] <= capacity, f"Invalid {metric} peak")
    # Each device peak is an independent high-water mark. They need not occur simultaneously.
    simultaneous = sum(used[k] for k in GPU)
    peak_device = uint(snapshot, "peakDevice")
    require(max(simultaneous, *(peak[k] for k in GPU)) <= peak_device <= min(capacity, sum(peak[k] for k in GPU)),
            "Invalid simultaneous device peak")
    leases = uint(snapshot, "activeLeases")
    nonempty = sum(any(group.values()) for group in classes.values())
    require(nonempty <= leases <= sum(used.values()), "Inconsistent active lease count")
    for key in COUNTERS:
        uint(snapshot, key)
    expect(snapshot, deniedUploads=0, poolRejections=0)
    pool = uint(snapshot, "poolRequirementBytes") + uint(snapshot, "poolEstimatedBytes")
    require(classes["lighting"]["resident"] + classes["shadow"]["resident"] <= pool <= used["resident"],
            "Transient pool and resident usage disagree")
    return pool


def verify_accounting(diagnostics, mib, ray, shadow):
    if mib is None:
        require("workBudget" not in diagnostics and "shutdownWorkBudget" not in diagnostics,
                "Stock sample unexpectedly metered")
        return None
    require(type(mib) is int and 0 < mib <= 0xffffffff, "Invalid MiB")
    frame = diagnostics["workBudget"]
    stop = diagnostics["shutdownWorkBudget"]
    pool = check_snapshot(frame, mib * 1024 * 1024)
    remaining_pool = check_snapshot(stop, mib * 1024 * 1024)
    expect(stop, epoch=frame["epoch"])
    for key in COUNTERS + ("peakDevice",):
        require(stop[key] >= frame[key], f"Lost {key} during shutdown")
    for key in METRICS:
        require(stop["peak"][key] >= frame["peak"][key], f"Lost {key} peak")
    require(remaining_pool == 0 and all(stop["used"][key] == 0 for key in GPU),
            "GPU bytes retained after shutdown")
    require(frame["estimatedDeviceUploads"] + frame["queriedDeviceUploads"] > 0 and
            frame["peak"]["queued"] > 0 and frame["peak"]["staging"] > 0, "Missing upload evidence")
    require(0 < pool < frame["used"]["resident"], "Expected live pool and uploaded resources")
    require(frame["byClass"]["geometry"]["resident"] <= frame["used"]["resident"] - pool,
            "Pool overlaps geometry upload charges")
    for name, expected in [("geometry", True), ("texture", True), ("lighting", ray), ("shadow", shadow)]:
        charge = frame["byClass"][name]
        require((charge["resident"] > 0) == expected, f"Unexpected {name} residency")
        if name in ("lighting", "shadow"):
            require(not any(charge[k] for k in ("io", "decoded", "queued", "staging")),
                    f"Unexpected upload attribution to {name}")
    tables = amounts(diagnostics["gpuSceneBudget"], TABLE_CHARGES) if "gpuSceneBudget" in diagnostics else None
    table_estimate = tables and (tables["estimatedResidentBytes"] or tables["estimatedStagingBytes"])
    return dict(frame=frame, shutdown=stop, poolBytes=pool, deviceBytes=sum(frame["used"][k] for k in GPU),
                deviceReleased=True, allLeasesReleased=stop["activeLeases"] == 0,
                noRejections=not (stop["deniedUploads"] or stop["poolRejections"]),
                usesEstimates=bool(stop["estimatedDeviceUploads"] or frame["poolEstimatedBytes"] or table_estimate))


def capture_command(run, api, profile, mib):
    return (f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run}"
            f" -BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api}"
            " -Scenes bistro-showcase,authored-living-room,roadside-station,rainfall-gorge"
            f" -ShowcaseProfile {profile} -Pipelines deferred -RenderPath direct -View hero"
            " -CaptureTick 120 -Width 2560 -Height 1440 -BorderlessWindow"
            + ("" if mib is None else f" -RenderBudgetMiB {mib}"))


def registered(path, ledger, run, command):
    sha = history.registered_hash(path, ledger, run)
    feature, = [f for f in ledger["features"] if f["id"] == "gfx-24"]
    task, = [v for v in feature["verification"] if v["id"] == run]
    entry, = [v for v in feature["evidence"] if v["verificationId"] == run]
    expect(task, command=command, required=True, expectedArtifact=path.relative_to(ROOT).as_posix())
    expect(entry, command=command)
    return sha


def validate_study(study, mib):
    if mib is None:
        require("renderBudgetMiB" not in study, "Unexpected stock budget override")
    else:
        expect(study, renderBudgetMiB=mib)
    expect(study, roomGI=False, roomGISeed=None, roomExposureEV100=None)
    for flag in ("shaderRootOverride", "roomSettingsOverride", "roomGlobalIBL", "roomGISsr", "showcaseTour",
                 "deferredInstancing", "instancingDisabled"):
        require(study.get(flag, False) is False, f"Unexpected {flag}")


def normalize_launch(launch, mib):
    args = launch["arguments"].copy()
    require("--borderless-window" in args, "Missing borderless display control")
    for flag in ("--screenshot", "--report"):
        args[args.index(flag)+1] = "<output>"
    if mib is not None:
        index = args.index("--render-budget-mib")
        require(args[index+1] == str(mib), "Wrong launch budget")
        del args[index:index+2]
    require("--render-budget-mib" not in args, "Unexpected or repeated launch budget")
    return args


def check_passes(receipt, d, scene, ray):
    layout = history.owners(receipt, legacy=False, ray=ray)
    require(not any(name in ("ShadowPass", "LocalShadowAtlasPage")
                    for owner, names in layout.items() if owner != 4 for name in names), "Misplaced shadow pass")
    shadow = scene != "authored-living-room"
    local = scene in ("bistro-showcase", "roadside-station")
    expect(receipt["lighting"], csmRequested=shadow, csmExecutionReady=shadow)
    expect(d, directionalShadowSamplingEnabled=shadow, localShadowAtlasReady=local)
    require(layout[4].count("ShadowPass") == int(shadow) and
            (uint(d, "directionalShadowDrawCount") > 0) == shadow, "Missing or unexpected shadow execution")
    require(layout[4].count("LocalShadowAtlasPage") == {"bistro-showcase": 3, "roadside-station": 2}.get(scene, 0)
            and (uint(d, "localShadowCasterDrawCount") > 0) == local, "Wrong local shadow work")
    return layout, shadow


def allocation_events(log, set_count, resident_version):
    """Replay logged allocator decisions. Each miss accounts for every existing set."""
    events = []
    count = version = 0
    for line in log.splitlines():
        if "GPUScene: allocated" not in line:
            continue
        match = ALLOCATION.fullmatch(line[line.index("GPUScene: allocated"):])
        require(match, "Malformed GPUScene allocation record")
        index, current, small, unusable, waiting = map(int, match.groups()[:5])
        recycled = match[6] == "true"
        require(0 < current <= resident_version and current >= version, "Out-of-range allocation version")
        require(small + unusable + waiting == count, "Allocation reasons do not cover the prior sets")
        if recycled:
            require(index < count and small > 0, "Invalid recycled GPUScene set")
        else:
            require(index == count, "Missing or duplicate GPUScene set")
            count += 1
        version = current
        events.append(dict(set=index, version=current, tooSmall=small, unusable=unusable,
                           awaitingCompletion=waiting, recycled=recycled))
    require(count == set_count and count > 0, "GPUScene allocation log and reported set count disagree")
    return events


def gpu_scene(d, log, budgeted, tables):
    expect(d, gpuSceneAvailable=True, gpuScenePublicationAttempted=True, gpuScenePublicationPublished=True,
           gpuScenePublicationComplete=True, gpuScenePublicationFailed=False)
    groups = ("Primitives", "Bounds", "Transforms", "Materials", "Geometries", "Draws")
    for field, key in (("gpuSceneFrameUploadBytes", "gpuCopyBytes"),
                       ("gpuSceneFrameUploadRangeCount", "gpuCopyRangeCount")):
        total = sum(uint(d[f"gpuScene{group}UploadWork"], key) for group in groups)
        require(total == uint(d["gpuSceneUploadWork"], key) == uint(d, field),
                "GPUScene table work and published counts disagree")
    for group in groups:
        row = d[f"gpuScene{group}UploadWork"]
        require(bool(row["gpuCopyBytes"]) == bool(row["gpuCopyRangeCount"]), "Inconsistent copy ranges")
    result = {key: uint(d, key) for key in ("gpuSceneFrameUploadBytes", "gpuSceneFrameUploadRangeCount",
              "gpuSceneCumulativeUploadBytes", "gpuSceneCurrentBufferSetCount", "gpuSceneAllocationBytes",
              "gpuSceneResidentVersion", "gpuSceneCommittedVersion")}
    result["tableCopies"] = {
        group: {key: d[f"gpuScene{group}UploadWork"][key] for key in ("gpuCopyBytes", "gpuCopyRangeCount")}
        for group in groups
    }
    version = result["gpuSceneResidentVersion"]
    require(version == result["gpuSceneCommittedVersion"] > 0 and result["gpuSceneAllocationBytes"] > 0 and
            result["gpuSceneCumulativeUploadBytes"] >= result["gpuSceneFrameUploadBytes"] and
            result["gpuSceneCumulativeUploadBytes"] > 0, "Invalid GPUScene totals or resident version")
    result["logSha256"] = digest(log)
    result["allocations"] = allocation_events(log.decode("utf-8-sig", errors="replace"),
                                              result["gpuSceneCurrentBufferSetCount"], version)
    if budgeted and tables:
        charge = amounts(d["gpuSceneBudget"], TABLE_CHARGES)
        geometry = d["workBudget"]["byClass"]["geometry"]
        require(charge["residentBytes"] >= result["gpuSceneAllocationBytes"] and charge["rejections"] == 0,
                "Missing or rejected table residency")
        for key in ("resident", "staging"):
            require(charge[f"estimated{key.title()}Bytes"] <= charge[key + "Bytes"] <= uint(geometry, key),
                    f"GPUScene {key} estimate or class charge mismatch")
        result["gpuSceneBudget"] = charge
    else:
        require("gpuSceneBudget" not in d, "Unexpected GPUScene budget")
    return result


def read_frame(root, study, item, shader, baseline, mib, *, tables=False):
    scene = item["scene"]
    catalog = baseline["catalogs"][scene]
    frame = matrix.capture(root, study, item, shader, catalog, baseline["fixedTimes"][scene], budget_mib=mib)
    if tables:
        for key in ("launchSha256", "logSha256"):
            require(matrix.checksum(item[key], key) == frame[key], f"Unbound table study {key}")
    report = parse(checked_bytes(Path(frame["report"]), frame["reportSha256"]))
    launch = parse(checked_bytes(root / f"{scene}-deferred-launch.json", frame["launchSha256"]))
    args = normalize_launch(launch, mib)
    assets = history.check_assets(report, Path(catalog["root"]))
    view, d = report["visualContractReceipt"], report["renderDiagnostics"]
    receipt = view["renderExecutionReceipt"]
    ray = scene == "authored-living-room" and frame["profile"] == "cinematic"
    layout, shadow = check_passes(receipt, d, scene, ray)
    accounting = verify_accounting(d, mib, ray, shadow)
    log = checked_bytes(Path(frame["report"]).with_suffix(".log"), frame["logSha256"])
    gpu = gpu_scene(d, log, mib is not None, tables)
    draws = history.draw_identity(report)
    for key in ("renderSceneLightCount", "pointLightAdmittedCount", "spotLightAdmittedCount",
                "gpuSceneAllocationBytes", "gpuSceneFrameUploadBytes"):
        draws[key] = uint(d, key)
    drawn = draws["transparentExecutedDrawCount"]
    require(all(draws[key] == drawn for key in (*history.STAGED, *history.EXECUTED, "transparentMaterialBindingCount"))
            and not any(draws[k] for k in history.NO_LOSS) and not draws["materialUsedFallback"],
            "Incomplete or fallback draw work")
    expect(view, captureCameraEntityPacked=draws["activeCameraIdentity"], intent="demonstration",
           deterministicQualification=False)
    expect(report, submittedFrameSequence=frame["execution"]["presentedFrame"])
    post = d["postProcessActualExecution"]
    camera = {k: view[k] for k in ("cameraBookmarkId", "captureTick", "captureCameraEntityPacked",
                                   "fixedTimeNumerator", "fixedTimeDenominator", "deterministicSeed")}
    camera.update(cutRevision=d["activeCameraCutRevision"], currentJitter=post["currentJitterPixels"],
                  previousJitter=post["previousJitterPixels"], exposureMode=post["exposureMode"])
    temporal = history.history_identity(report, receipt, ray)
    for feature in ("taa", "exposure", "ao"):
        expect(temporal[feature], AvailableBefore=True, Sampled=True, CandidateProduced=True,
               Committed=True, Abandoned=False, ResetReasons=0)
    return dict(frame=frame, assets=assets, arguments=args, camera=camera, profileHash=receipt["profileHash"],
                sceneRevision=view["captureSceneRevision"], passes=layout, draws=draws,
                history=temporal, accounting=accounting, gpuScene=gpu)


def read_group(ledger, baseline, prefix, api, profile, exe_sha, mib, *, tables=False, archive=None):
    build = Path(baseline["build"])
    run = f"{prefix}-capture-{profile}-{api}"
    root = build / "RealScene/Captures" / run
    path = root / "study.json"
    sha = registered(path, ledger, run, capture_command(run, api, profile, mib))
    study = parse(checked_bytes(path, sha))
    matrix.check_inventory(root, True, api)
    expect(study, runId=run, sourceCommit=baseline["sourceCommit"], executableSha256=exe_sha)
    validate_study(study, mib)
    shader = build / "Tests/Fixtures/Gfx25CandidateShaders" / BACKENDS[api]
    shader_pin = baseline["shaders"][api].copy()
    if archive is not None:
        saved, = [s for s in archive["studies"] if s["runId"] == run]
        expect(saved, studySha256=sha)
        shader_pin["fixtureSha256"] = saved["shaderFixtureSha256"]
    fixture = history.check_shaders(study, shader, shader_pin, legacy=archive is not None)
    frames = {item["scene"]: read_frame(root, study, item, shader, baseline, mib, tables=tables)
              for item in matrix.capture_set(study, api, profile)}
    if archive is not None:
        side = "stock" if mib is None else "budgeted"
        for value in frames.values():
            old, = [p[side] for p in archive["pairs"] if p[side]["frame"]["runId"] == value["frame"]["runId"]]
            expect(old, frame=value["frame"])
    return frames, dict(runId=run, studySha256=sha, shaderFixtureSha256=fixture)


def compare(stock, charged):
    left, right = stock["frame"], charged["frame"]
    expect(right, scene=left["scene"], profile=left["profile"], backend=left["backend"])
    for key in ("arguments", "camera", "assets", "profileHash"):
        require(stock[key] == charged[key], f"Mismatched {key}")
    require(stock["accounting"] is None and charged["accounting"] is not None, "Wrong comparison arms")
    changed = {k: dict(stock=value, budgeted=charged["draws"][k]) for k, value in stock["draws"].items()
               if value != charged["draws"][k]}

    def rgb(frame):
        return checked_bytes(Path(frame["image"]), frame["imageSha256"])[len(HEADER):]

    pixels = history.rgb_difference(rgb(left), rgb(right))
    same_order = "transparentOrderHash" not in changed
    features = ("enabledFeatures", "unsupportedFeatures", "fallbackReasons", "fallbackDiagnostics",
                "executedTier", "aoConsumed", "taaExecuted", "roomDiffuseGICompleted", "textureIBL")
    flags = dict(sameImage=pixels["differentPixels"] == 0, sameTransparentOrder=same_order,
                 sameExecutionWork=not (changed.keys() - {"transparentOrderHash"}),
                 sameFeatures=all(left["execution"][k] == right["execution"][k] for k in features),
                 samePhysicalOwners=stock["passes"] == charged["passes"],
                 samePassOrder=left["executedPasses"] == right["executedPasses"],
                 sameHistory=stock["history"] == charged["history"],
                 sameSceneRevision=stock["sceneRevision"] == charged["sceneRevision"])
    a, b = stock["gpuScene"], charged["gpuScene"]
    gpu_changes = {key: dict(stock=a[key], budgeted=b[key]) for key in a
                   if key != "logSha256" and a[key] != b[key]}
    same_final_work = not (changed.keys() - {"transparentOrderHash", "gpuSceneAllocationBytes"}) and not (
        {"gpuSceneFrameUploadRangeCount", "gpuSceneFrameUploadBytes", "tableCopies"} & gpu_changes.keys())
    same_buffers = not ({"gpuSceneCurrentBufferSetCount", "gpuSceneAllocationBytes",
                         "gpuSceneResidentVersion", "gpuSceneCommittedVersion"} & gpu_changes.keys())
    same_upload_total = "gpuSceneCumulativeUploadBytes" not in gpu_changes
    same_events = "allocations" not in gpu_changes
    return dict(scene=left["scene"], backend=left["backend"], profile=left["profile"], stock=stock,
                budgeted=charged, rgb8=pixels, drawChanges=changed, orderHashChange=changed.get("transparentOrderHash"),
                gpuSceneChanges=gpu_changes, sameFinalFrameWork=same_final_work, sameBufferState=same_buffers,
                sameCumulativeUploadBytes=same_upload_total, sameAllocationEvents=same_events,
                sameCumulativeWork=same_upload_total and same_events,
                strictIncludingCumulative=all(flags.values()) and same_final_work and not gpu_changes,
                strictEquivalent=all(flags.values()) and same_final_work, **flags)


def collect(path, stock, budgeted, mib, *, tables=False):
    require(stock != budgeted and all(re.fullmatch("[A-Za-z0-9-]+", v) for v in (stock, budgeted)) and
            type(mib) is int and 0 < mib <= 0xffffffff, "Invalid capture selection")
    ledger = parse(checked_bytes(ROOT / "feature_list.json"))
    baseline, matrix_sha = history.registered_matrix(path, ledger)
    original, = [entry for f in ledger["features"] if f["id"] == "gfx-24"
                 for entry in f["verification"] if entry["id"] == "delivery-matrix"]
    require(re.fullmatch(r"& '[^']+/python\.exe' -B -X utf8 Tests/RenderQuality/Delivery/matrix\.py "
                         r"--build build/win_x64_release --prefix delivery01 --output build/RVXBatch01/matrix\.json",
                         original["command"]), "Unexpected baseline invocation")
    registered(path.absolute(), ledger, "delivery-matrix", original["command"])
    host = Path(baseline["build"]) / "Samples/RenderVerseSamples/Release/RenderVerseSamplesCooked.exe"
    archive = None
    if not tables and (stock, budgeted) == ("resident03", "charged03"):
        # The first paired study predates GPUScene metering. Re-audit it only
        # against its registered report, pinned executable and saved receipts.
        prior = ROOT / "build/RVXBatch01/resident-budget-proof.json"
        archive = parse(checked_bytes(prior, history.registered_hash(prior, ledger, "resident-budget-proof")))
        expect(archive, schema="RVX.BudgetParity.v1", passed=True, stock=stock, budgeted=budgeted, mib=mib,
               baselineSha256=matrix_sha, sourceCommit=baseline["sourceCommit"])
        folder = prior.parent / "resident03-program"
        index = parse(checked_bytes(folder / "index.json"))
        exe_sha = archive["executableSha256"]
        expect(index, executable=host.relative_to(ROOT).as_posix(), sha256=exe_sha.lower(),
               study="resident03-capture-realtime-dx12")
        require(any(s["runId"] == index["study"] and s["studySha256"] == index["studyHash"]
                    for s in archive["studies"]), "Wrong archived host study")
        checked_host = folder / host.name
        checked_bytes(checked_host, exe_sha)
    else:
        checked_host = host
        exe_sha = digest(checked_bytes(host)).upper()
    for scene, package in matrix.PACKAGES.items():
        root = host.parent / "Assets" / package
        catalog, manifest = root / "catalog.json", root / "renderverse-samples.json"
        info = baseline["catalogs"][scene]
        expect(info, root=str(root), path=str(catalog), manifest=str(manifest))
        checked_bytes(catalog, info["sha256"])
        fixed = matrix.read_fixed_time(parse(checked_bytes(manifest, info["manifestSha256"])), scene)
        require(fixed == baseline["fixedTimes"][scene], "Changed fixed time")
    pairs, studies = [], []
    for api in BACKENDS:
        for profile in PROFILES:
            old, source = read_group(ledger, baseline, stock, api, profile, exe_sha, None, tables=tables, archive=archive)
            new, target = read_group(ledger, baseline, budgeted, api, profile, exe_sha, mib, tables=tables, archive=archive)
            expect(target, shaderFixtureSha256=source["shaderFixtureSha256"])
            studies.extend([source, target])
            pairs.extend(compare(old[scene], new[scene]) for scene in matrix.PACKAGES)
    checked_bytes(checked_host, exe_sha)
    flags = ("sameImage", "sameExecutionWork", "sameTransparentOrder", "samePassOrder", "samePhysicalOwners",
             "sameFeatures", "sameHistory", "sameSceneRevision", "strictEquivalent", "sameFinalFrameWork",
             "sameBufferState", "sameCumulativeUploadBytes", "sameAllocationEvents", "sameCumulativeWork",
             "strictIncludingCumulative")
    return dict(schema="RVX.BudgetParity.v1", passed=True, mib=mib, stock=stock, budgeted=budgeted,
                baselineSha256=matrix_sha, sourceCommit=baseline["sourceCommit"], executableSha256=exe_sha,
                adapter=matrix.GPU, studies=studies, pairs=pairs, tables=tables, archivedHost=archive is not None,
                strictIncludingCumulative=all(p["strictIncludingCumulative"] for p in pairs),
                matchingPairs={k: sum(p[k] for p in pairs) for k in flags},
                noRejections=all(p["budgeted"]["accounting"]["noRejections"] for p in pairs),
                strictEquivalent=all(p["strictEquivalent"] for p in pairs), visualApproval=False,
                scope="passed means complete, internally consistent budget evidence and released GPU charges. "
                      "Strict equivalence requires identical RGB8, history, recorded work, transparent order, "
                      "pass order, feature ownership and scene revision. Opaque per-packet identity is unproven. "
                      "Engine charges are not total driver VRAM. Independent peaks are not simultaneous. "
                      "strictEquivalent includes the six individual copy workloads. strictIncludingCumulative adds "
                      "recorded GPUScene states, allocation decisions and upload counters. These summaries "
                      "cannot establish equality of the complete frame history.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--stock", required=True)
    parser.add_argument("--budgeted", required=True)
    parser.add_argument("--mib", type=int, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--tables", action="store_true", help="Require metered GPUScene tables on the budgeted side")
    args = parser.parse_args()
    try:
        result = collect(args.baseline, args.stock, args.budgeted, args.mib, tables=args.tables)
        matrix.write_output(args.output, result)
    except (ValueError, KeyError, TypeError, IndexError, AttributeError, OSError, OverflowError) as exc:
        parser.error(str(exc))
    print(f"{args.output}: {len(result['pairs'])} pairs, strictEquivalent={result['strictEquivalent']}, "
          f"noRejections={result['noRejections']}")

"""Capture and replay local shadow atlas evidence for the registered fixed and event windows."""
import argparse
from datetime import datetime, timedelta, timezone
from pathlib import Path
import re
import subprocess
import sys
import time

# The existing QHD, Direct and Northline readers keep their original contracts.
for _base in Path(__file__).resolve().parents:
    _quality = _base/"Tests/RenderQuality"
    if (_quality/"Delivery/scene_transport.py").is_file():
        sys.path[:0] = [str(_quality/"Delivery"), str(_quality/"VirtualGeometry/Delivery")]
        break

import budget_parity as budget
import history_parity as history
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import northline_event
import scene_transport as scene
import analyze_temporal_window as temporal


LAB = scene.ROOT/"build/RVXBatch01"
FIXTURES = scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders"
STATION = "roadside-station"
GORGE = "rainfall-gorge"
CASES = {"room": ("authored-living-room", 120, 3), "station": (STATION, 120, 3),
         "gorge": (GORGE, 120, 3), "bistro": ("bistro-showcase", 120, 3),
         "north-on": (STATION, 401, 16), "north-off": (STATION, 551, 16), "gorge-lod": (GORGE, 360, 8)}
MODES = {"full": 1, "demand": 2, "cache": 3}
TRIALS = tuple((case, mode, api) for api in scene.APIS for case in CASES for mode in MODES
               if mode != "full" or case in ("station", "bistro"))
LAYER_BYTES = 1024*1024*4
BUDGET = 4096
TAG = "RVX_LOCAL_ATLAS"
FIELDS = ("frame request mode plan generation capacity pages planned layers recorded reused draws source instance "
          "bytes charged receivers submitted presented pool memorySupported memory budget").split()
LOG = re.compile(r"(?:\[\d\d:\d\d:\d\d\] \[[A-Z_]+\] \[info\] )?"+TAG+
                 "".join(" "+key+r"=([0-9]{1,20})" for key in FIELDS))
OBSERVED = ("pages", "planned", "layers", "recorded", "reused", "draws", "source", "instance", "bytes",
            "charged", "receivers")
PAGE_PASS = "LocalShadowAtlasPage"
ERRORS = (ValueError, KeyError, TypeError, OSError, IndexError, OverflowError, RuntimeError, subprocess.SubprocessError)


def expected_pages(case, tick):
    if case == "bistro":
        return 3
    if case == "station" or (case.startswith("north-") and 390 <= tick < 540):
        return 2
    return 0


def atlas_line(line, row, case, mode):
    m = LOG.fullmatch(line)
    require(m, "Malformed local atlas evidence")
    a = dict(zip(FIELDS, map(int, m.groups()), strict=True))
    for k in FIELDS:
        uint(a, k, bits=32 if k in ("mode", "capacity", "pages", "planned", "layers", "recorded", "reused",
                                     "draws", "receivers", "submitted", "presented", "memorySupported") else 64)
    n = expected_pages(case, row["tick"])
    expect(a, frame=row["frameSequence"], request=row["requestId"], mode=MODES[mode], pages=n,
           draws=uint(row, "localShadowDraws", bits=32), submitted=1, presented=1)
    require(a["memorySupported"] in (0, 1) and (a["budget"] > 0 if a["memorySupported"] else
            not (a["memory"] or a["budget"])), "Invalid after-Present memory sample")
    require(a["capacity"] == (32 if a["plan"] else 0) and bool(a["generation"]) == bool(a["plan"]),
            "Invalid atlas plan identity or logical capacity")
    if not n:
        require(not any(a[k] for k in OBSERVED), "Inactive window recorded local shadow work")
        return a
    layers = 32 if mode == "full" else n
    expect(a, capacity=32, planned=layers, layers=layers, bytes=layers*LAYER_BYTES, receivers=1)
    require(a["instance"] and (a["charged"] == 0 or mode == "cache" and a["charged"] >= a["bytes"]),
            "Wrong physical atlas or retained allocation")
    require(a["charged"] <= BUDGET << 20, "Impossible retained allocation")
    if a["reused"]:
        # Only this route may expose an active atlas without recording depth pages.
        require(mode == "cache" and 0 < a["source"] < a["frame"] and a["charged"] >= a["bytes"],
                "Unconfirmed shadow cache source")
        expect(a, reused=n, recorded=0, draws=0)
    else:
        expect(a, recorded=n, source=0)
        require(a["draws"] > 0, "No caster work on freshly recorded pages")
    return a


def atlas_window(log, rows, case, mode):
    lines = [s for s in log.decode("utf-8-sig", "replace").splitlines() if TAG in s]
    _, end, count = CASES[case]
    require(len(lines) == len(rows) == count, "One atlas record required per presented color request")
    observations, retained, plans = [], {}, set()
    start = uint(rows[0], "frameSequence", minimum=end-count+1)
    for i, (line, row) in enumerate(zip(lines, rows, strict=True)):
        expect(row, tick=end-count+1+i, requestId=i+1, frameSequence=start+i)
        a = atlas_line(line, row, case, mode)
        if a["plan"]:
            # The atlas plan hashes frameSequence. Generation and physical
            # instance, not plan hash, carry retained depth between frames.
            require(a["plan"] not in plans, "Repeated per-frame plan")
            plans.add(a["plan"])
        a["sourceObserved"] = None
        if a["charged"]:
            origin = a["source"] or a["frame"]
            binding = (origin, a["generation"], a["pages"], a["layers"], a["charged"],
                       row["sourceSceneRevision"], row["surfaceGeneration"], row["configurationRevision"],
                       row["sceneRuntimeId"], row["cameraIdentity"], row["sceneGI"]["lightContentKey"])
            require(retained.setdefault(a["instance"], binding) == binding, "Stale or replaced retained atlas")
            if a["reused"]:
                a["sourceObserved"] = origin >= start
                if origin >= start:
                    old = observations[origin-start]
                    expect(old, frame=origin, instance=a["instance"], recorded=a["pages"], reused=0,
                           source=0, charged=a["charged"], generation=a["generation"])
                elif case == "north-on":
                    raise ValueError("Inspection shadows cannot predate the switch")
        observations.append(a)
    require(len({a["memorySupported"] for a in observations}) == 1, "Changing device memory capability")
    return observations


def local_graph(passes, atlas):
    owners = [owner for owner, names in passes.items() for name in names if name == PAGE_PASS]
    require(owners == [4]*atlas["recorded"], "Missing, extra or wrongly owned local shadow passes")
    require(not any(name.startswith("VirtualGeometry") for names in passes.values() for name in names),
            "Unexpected geometry study")
    if owners:
        lane = passes[4]
        require(lane[:lane.index("GBufferPass")].count(PAGE_PASS) == len(owners), "Shadows recorded after GBuffer")


def counters(row, case):
    name = CASES[case][0]
    tick, frame = row["tick"], row["frameSequence"]
    active = expected_pages(case, tick)
    _, lights, tables, _ = scene.SCENES[name]
    if case.startswith("north-") and not active:
        lights = (1, 1, 4)
    stats, gi = row["sceneGI"], row["diffuseGI"]
    expect(row, sceneGIRequest="diffuse", sceneGISamples=1)
    require(set(stats) == {*scene.LIGHTS, *scene.TABLES, *scene.WORK, "lightContentKey", "litReflections", "tablesReused"}
            and {k for k in row if k.startswith("sceneGI")} == {"sceneGI", "sceneGIRequest", "sceneGISamples"},
            "Only unmodified full-density SceneGI is admitted")
    temporal.validate_scene_counters(stats, gi, frame, "diffuse", 1)
    scene.check_paths(stats, gi["rays"], gi["hits"], gi["reflectedRays"], 1)
    expect(stats, tablesReused=tick != 360, shadowTruncated=0,
           **dict(zip(scene.LIGHTS, lights, strict=True)), **dict(zip(scene.TABLES, tables, strict=True)))
    expect(gi, historySampled=tick not in (360, 390, 540))
    require(gi["hits"] > 0 and (stats["shadowVisible"] > 0 if sum(lights) else
            not (stats["lightEvaluations"] or stats["shadowRays"] or stats["shadowVisible"])), "Unexpected GI light work")


def event(case, rows, report):
    if case == "gorge-lod":
        require(report["resourceDiagnostics"].count("Gorge terrain chunks=64, mesh LOD switches=75") == 1,
                "Missing Gorge LOD replacement")
        return
    if not case.startswith("north-"):
        return
    end = CASES[case][1]
    # The original event validator requires actual draws whenever lights are on.
    # Retain that path unchanged for ordinary rendering; cache hits instead
    # require a matching physical atlas and zero commands in atlas_window.
    if not any(row["atlas"]["reused"] for row in rows):
        northline_event.switch_report(report, end, rows)
        return
    on = case == "north-on"
    flags = report["enabledFeatures"]
    require(flags.count("RoadsideStationSwitchReached") == 1 and
            flags.count("RoadsideStationInspectionLightsOn") == int(on) and
            flags.count("RoadsideStationInspectionLightsOff") == int(not on), "Wrong Northline state")
    values = {}
    for line in report["resourceDiagnostics"]:
        match = re.fullmatch(r"roadside\.([a-z0-9_]+)=(.*)", line)
        if match:
            require(match[1] not in values, "Repeated inspection evidence")
            values[match[1]] = match[2]
    expect(values, walkthrough_tick=str(end), entered_bay="1", entered_office="1",
           inspection_toggle_count="1" if on else "2")
    require(abs(int(values["position_x_mm"])-3080) <= 20 and abs(int(values["position_z_mm"])-20) <= 20 and
            re.fullmatch(("814" if on else "0")+r"(?:\.0+)?", values["inspection_total_candela"]),
            "Wrong Northline position or inspection intensity")


def observe(root, stem, window, endpoint, case, mode, log):
    name, end, count = CASES[case]
    expect(window, schema="RVX.TemporalCaptureWindow", schemaVersion=1, width=2560, height=1440)
    rows = window["frames"]
    require(type(rows) is list and len(rows) == count, "Wrong window size")
    atlas = atlas_window(log, rows, case, mode)
    identities, keys = {}, {}
    for i, (row, a) in enumerate(zip(rows, atlas, strict=True)):
        tick = end-count+i+1
        image = stem.name+("" if tick == end else f"-frame-{tick}")+".ppm"
        expect(row, frameSequence=endpoint-count+i+1, tick=tick, requestId=i+1, image=image,
               taaExecuted=True, historySampled=True, historyCommitted=True, historyResetReasons=0,
               iblExecuted=True, aoExecuted=True, aoConsumed=True, fallbackUsed=False)
        require(not any(k.startswith(("geometry", "virtualGeometry")) for k in row), "Mixed geometry observations")
        for key in ("cameraIdentity", "sceneRuntimeId", "configurationRevision", "surfaceGeneration", "temporalEpoch"):
            value = uint(row, key, minimum=1)
            require(identities.setdefault(key, value) == value, "Changed window identity "+key)
        for key in ("jitterX", "jitterY"):
            temporal.jitter(row[key])
        for key in ("sourceSceneRevision", "executedObjectIdHash", "drawPlanHash"):
            uint(row, key, minimum=1)
        uint(row, "transparentOrderHash")
        visible, opaque, transparent = scene.SCENES[name][3]
        if case.startswith("north-"):
            visible, opaque, transparent = 122, 98, 24
        if case == "gorge-lod":
            visible = opaque = (317, 317, 316, 316, 316, 316, 314, 313)[i]
        expect(row, visibleObjects=visible, opaqueDraws=opaque, transparentDraws=transparent)
        expect(row["submission"], selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
               directOpaqueDraws=opaque, indirectOpaqueBatches=0, indirectSourcePackets=0)
        require(not any(k.startswith("virtualGeometry") for k in row["submission"]), "Not a pure Direct window")
        require(bool(uint(row, "shadowDraws")) == (case != "room") and
                bool(uint(row, "vegetationVelocityDraws")) == (name == GORGE), "Wrong CSM or vegetation evidence")
        temporal.validate_history(row, i)
        counters(row, case)
        if i:
            changed = row["sourceSceneRevision"] != rows[i-1]["sourceSceneRevision"]
            require(changed == (tick in (360, 390, 540)), "Unexpected scene revision transition")
        key = row["sceneGI"]["lightContentKey"]
        require(keys.setdefault(bool(a["pages"]), key) == key, "Lighting changed without a switch")
        row["atlas"] = a
        scene.image_bytes(root/image, row["imageSha256"])
    if case.startswith("north-"):
        require(keys[False] != keys[True], "Inspection state did not change GI lighting")
    return rows


def accounting(d, mode, last):
    if mode != "cache":
        # Stock depth belongs to the transient pool.
        result = budget.verify_accounting(d, BUDGET, True, bool(d["directionalShadowDrawCount"]))
        require(result["allLeasesReleased"], "Active leases at shutdown")
    else:
        # Retained depth is charged to Shadow outside the transient pool.
        # Validate the original totals without requiring those bytes in the pool.
        frame, stop = d["workBudget"], d["shutdownWorkBudget"]
        for snap in (frame, stop):
            expect(snap, schemaVersion=1, enabled=True, deniedUploads=0, poolRejections=0)
            uint(snap, "epoch", minimum=1)
            limits = budget.amounts(snap["limits"], budget.LIMITS)
            require(set(limits.values()) == {BUDGET << 20}, "Wrong stage capacity")
            used, peak = (budget.amounts(snap[k], budget.METRICS) for k in ("used", "peak"))
            groups = snap["byClass"]
            require(set(groups) == set(budget.CLASSES), "Wrong work classes")
            for group in groups.values():
                budget.amounts(group, budget.METRICS)
            for key in budget.METRICS:
                require(sum(g[key] for g in groups.values()) == used[key] <= peak[key] <= BUDGET << 20,
                        "Wrong shadow class or peak")
            require(max(sum(used[k] for k in budget.GPU), *(peak[k] for k in budget.GPU)) <=
                    uint(snap, "peakDevice") <= min(BUDGET << 20, sum(peak[k] for k in budget.GPU)), "Device peak")
            require(sum(any(g.values()) for g in groups.values()) <= uint(snap, "activeLeases") <= sum(used.values()),
                    "Inconsistent lease count")
            pool = uint(snap, "poolRequirementBytes")+uint(snap, "poolEstimatedBytes")
            require(groups["lighting"]["resident"] <= pool <= used["resident"], "Invalid pool")
            for k in budget.COUNTERS:
                uint(snap, k)
        expect(stop, epoch=frame["epoch"], activeLeases=0, poolRequirementBytes=0, poolEstimatedBytes=0)
        require(not any(stop["used"].values()) and all(stop[k] >= frame[k] for k in (*budget.COUNTERS, "peakDevice"))
                and all(stop["peak"][k] >= frame["peak"][k] for k in budget.METRICS), "Lost or retained work")
        require(frame["estimatedDeviceUploads"]+frame["queriedDeviceUploads"] and frame["peak"]["queued"] and
                frame["peak"]["staging"] and frame["byClass"]["shadow"]["resident"] >= last["charged"],
                "Insufficient retained shadow accounting")
    tables = budget.amounts(d["gpuSceneBudget"], budget.TABLE_CHARGES)
    geometry = d["workBudget"]["byClass"]["geometry"]
    require(not tables["rejections"] and tables["residentBytes"] >= uint(d, "gpuSceneAllocationBytes", minimum=1) and
            all(tables["estimated"+k.title()+"Bytes"] <= tables[k+"Bytes"] <= geometry[k] for k in ("resident", "staging")),
            "Inconsistent GPUScene work")
    return dict(frame=d["workBudget"], shutdown=d["shutdownWorkBudget"], gpuScene=tables)


def verify_report(report, rows, case, mode, api, frozen, run, stem, joint):
    name, tick, count = CASES[case]
    view = "hero" if tick == 120 else "walkthrough"
    last = rows[-1]
    atlas, frame = last["atlas"], last["frameSequence"]
    asset, _, tables, _ = scene.SCENES[name]
    expect(report, schemaId="RVX.SampleReport", validationRunId=run, sampleName=name, quality="high",
           requestedBackend=api, backend=api, renderPath="direct", requestedRenderPath="direct",
           actualRenderPath="direct", showcaseProfile="realtime", assetId=asset, screenshotPath=str(stem)+".ppm",
           assetLoaded=True, diagnostics=True, fallbackReasons=[], width=2560, height=1440,
           submittedFrameSequence=frame, presentedFrameSequence=frame, **{"pass": True})
    require(report.get("showcaseTour", False) is False, "Wrong camera route")
    expect(report["readiness"], waitRequested=True, ready=True, timeoutMs=timeout(case), minimumFrames=tick, maximumFrames=2400)
    package = scene.BIN/"Assets"/matrix.PACKAGES[name]
    catalog, manifest = package/"catalog.json", package/"renderverse-samples.json"
    expect(report["runtimeComposition"], runtimeOnlyComposition=True, cookedShaderProvider=True,
           cookedResourcePolicy=True, qualifiedCookedShaderProvider=True, sourceShaderFallbackEnabled=False,
           cookedResourceRoot=str(package), cookedShaderRoot=str(FIXTURES/history.BACKENDS[api]))
    matrix.asset_location(report, str(catalog), declared_root=str(package), manifest=str(manifest))
    assets = history.check_assets(report, package)
    require(set(assets) == {a["id"] for a in parse(checked_bytes(catalog))["assets"]}, "Incomplete asset set")
    raw = checked_bytes(manifest)
    doc = parse(raw)
    config, = (s for s in doc["samples"] if s["id"] == name)
    camera, = (v for v in config["cameraBookmarks"] if v["id"] == view)
    require(tick in config["captureTicks"], "Unregistered capture tick")
    fixed = matrix.read_fixed_time(doc, name)
    visual = report["visualContractReceipt"]
    expect(visual, satisfied=True, captureTick=tick, captureCarryingFrameSequence=frame, cameraBookmarkId=view,
           requestedPipeline="deferred", observedPipeline="deferred", quality="high", fixedTimeNumerator=1,
           fixedTimeDenominator=60, manifestContentSha256=digest(raw), deterministicSeed=fixed["deterministicSeed"],
           captureSceneRevision=last["sourceSceneRevision"], captureCameraEntityPacked=last["cameraIdentity"],
           captureConfigurationRevision=last["configurationRevision"], captureSceneRuntimeId=last["sceneRuntimeId"],
           captureSurfaceGeneration=last["surfaceGeneration"])
    execution = visual["renderExecutionReceipt"]
    expect(execution, backend=api, diagnostic="")
    expect(execution["build"], sourceCommit=frozen["commit"], preset=matrix.PRESET)
    expect(execution["frameIdentity"], frameSequence=frame, sceneRevision=last["sourceSceneRevision"],
           configurationRevision=last["configurationRevision"], surfaceGeneration=last["surfaceGeneration"])
    expect(execution["viewIdentity"], role="main", subViewIndex=0, sceneRuntimeId=last["sceneRuntimeId"],
           cameraEntityPacked=last["cameraIdentity"])
    expect(execution["deferredOpaque"], available=True, status="completed")
    require(0 < uint(execution["deferredOpaque"], "executedPacketCount") <= min(last["opaqueDraws"],
            uint(execution["deferredOpaque"], "plannedPacketCount")), "Invalid Deferred work")
    d = report["renderDiagnostics"]
    expect(d, completedPresentedFrameSequence=frame, renderSceneFrameSequence=frame,
           engineRequiredSceneRevision=last["sourceSceneRevision"], engineRequiredSceneFrameSequence=frame,
           activeCameraIdentity=last["cameraIdentity"], renderPolicyRequestFrameSequence=frame,
           renderPolicyPlanFrameSequence=frame, renderPolicyReportFrameSequence=frame, nativeValidationEnabled=True,
           nativeValidationAvailable=True, nativeValidationReadComplete=True, nativeValidationWarningCount=0,
           nativeValidationErrorCount=0, nativeValidationCorruptionCount=0, materialUsedFallback=False,
           presentedMaterialBindingsAvailable=True, presentedMaterialBindingsOverflow=False,
           opaqueMaterialBindingsAvailable=True, opaqueMaterialBindingCount=last["opaqueDraws"],
           sceneGIRequest="diffuse", sceneGISamples=1, sceneGI=last["sceneGI"], textureIBLEnabled=True,
           diffuseGIRequested=True, diffuseGICompleted=True, diffuseGIFrameSequence=frame, diffuseGIHistoryCommitted=True,
           diffuseGIHistoryFrameSequence=frame, diffuseGIHistorySampled=last["diffuseGI"]["historySampled"],
           diffuseGIRays=last["diffuseGI"]["rays"], diffuseGIHits=last["diffuseGI"]["hits"], litReflectionRays=0,
           diffuseGIFailureMask=0, diffuseGIInvalidSamples=0, renderSceneObjectCount=tables[0],
           spotShadowRequestedCount=atlas["pages"], localShadowRequestCount=atlas["pages"], pointShadowRequestedCount=0,
           localShadowAtlasReady=bool(atlas["pages"]), localShadowCasterDrawCount=atlas["draws"], localShadowFallbackReason="",
           **dict.fromkeys(history.NO_LOSS, 0), **dict.fromkeys((*history.STAGED, *history.EXECUTED), last["transparentDraws"]))
    require("geometrySurfaces" not in d and "sceneGISamplingFlags" not in d, "Mixed controls")
    joint.opaque_lane(d, last["opaqueDraws"], False)
    history.draw_identity(report)
    materials = d["presentedMaterialBindings"]
    require(materials and all(x["fallbackUsed"] is False and x["frameSequence"] == x["presentationSequence"] == frame
                              for x in materials), "Stale material execution")
    temporal.validate_final_frame(rows, report)
    passes = scene.owners(execution, d, frame, name != GORGE)
    local_graph(passes, atlas)
    require(("TransparentSortedAndAdditive" in passes[11]) == bool(last["transparentDraws"]), "Wrong transparent work")
    if name == GORGE:
        require("ObjectVelocityPass" in passes[4] and "RiverSurface" in passes[6], "Missing Gorge passes")
        expect(d, vegetationVelocityDraws=last["vegetationVelocityDraws"])
    expect(last["diffuseGI"], exposureStateContentHash=scene.check_history(execution, d, frame))
    if case != "north-off":
        item = dict(sceneGIRequest="diffuse", sceneGISamples=1, sceneGI=last["sceneGI"],
                    diffuseGIFeatureId=13, presentedFrameSequence=frame)
        scene.counters(d, item, name, "diffuse", 1, frame, execution["lighting"], expect_reuse=case != "gorge-lod")
    else:
        # Northline retains eleven scene lights but disables five spots at 540.
        expect(d, renderSceneLightCount=11, renderSceneValueLightCount=11, pointLightAdmittedCount=1,
               spotLightRequestedCount=4, spotLightAdmittedCount=4)
        lighting = execution["lighting"]
        expect(lighting, pointLightRequestedCount=1, pointLightAdmittedCount=1, spotLightRequestedCount=4,
               spotLightAdmittedCount=4, pointLightOverflowCount=0, spotLightOverflowCount=0,
               pointLightCapacity=256, spotLightCapacity=128, iblRequested=True, iblInputsReady=True,
               iblExecutionReady=True, csmExecutionReady=True)
        for field in ("lightingPlanIdentity", "sceneLightStateHash", "primaryDirectionalLightId"):
            uint(lighting, field, minimum=1)
    event(case, rows, report)
    return dict(profileHash=uint(execution, "profileHash", minimum=1), camera=camera, fixedTime=fixed,
                materials=len(materials), assets=assets, geometryPasses=passes[4],
                accounting=accounting(d, mode, atlas))


def timeout(case):
    return 1200000 if case == "bistro" or CASES[case][1] > 120 else 120000


def arguments(stem, case, mode, api):
    name, tick, count = CASES[case]
    view = "hero" if tick == 120 else "walkthrough"
    return ["--sample", name, "--backend", api, "--cooked-shader-root", str(FIXTURES/history.BACKENDS[api]),
            "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", view,
            "--smoke", "--frames", str(tick), "--capture-tick", str(tick), "--fixed-delta", "0.0166666666666667",
            "--wait-ready", "--ready-timeout-ms", str(timeout(case)), "--ready-max-frames", "2400",
            "--width", "2560", "--height", "1440", "--screenshot", str(stem)+".ppm", "--report", str(stem)+".json",
            "--diagnostics", "--validation", "--showcase-profile", "realtime", "--scene-gi", "diffuse",
            "--scene-gi-samples", "1", "--capture-window", str(count), "--render-budget-mib", str(BUDGET),
            "--local-shadow-study", mode, "--borderless-window"]


def paths(prefix, case, mode, api):
    key = "-".join((prefix, case, mode, api))
    root = scene.CAPTURES/key
    stem = root/(CASES[case][0]+"-deferred")
    return key, root, stem, key+"-"+stem.name


def launch(prefix, case, mode, api, frozen, joint):
    key, root, stem, run = paths(prefix, case, mode, api)
    require(not root.exists() and scene.CAPTURES.resolve(strict=True) == scene.CAPTURES, "Capture directory occupied")
    args = arguments(stem, case, mode, api)
    settings, env = joint.make_environment(run, api, frozen["commit"], stem)
    root.mkdir()
    start = datetime.now(timezone.utc).isoformat()
    clock = time.perf_counter_ns()
    with stem.with_suffix(".log").open("xb") as log:
        proc = subprocess.run([str(scene.EXE), *args], cwd=scene.BIN, env=env, stdout=log, stderr=subprocess.STDOUT,
                              timeout=1500, creationflags=subprocess.CREATE_NO_WINDOW)
    receipt = dict(runId=run, executable=str(scene.EXE), executableSha256=frozen["host"], arguments=args,
                   environment=settings, start=start, end=datetime.now(timezone.utc).isoformat(),
                   elapsedNs=time.perf_counter_ns()-clock, exitCode=proc.returncode)
    matrix.write_output(root/"launch.json", receipt)
    require(proc.returncode == 0, f"Capture failed for {key}. See {stem}.log")


def inspect(prefix, case, mode, api, frozen, joint):
    key, root, stem, run = paths(prefix, case, mode, api)
    require(root.resolve(strict=True) == root, "Redirected capture")
    raw = {suffix: checked_bytes(root/(stem.name+suffix)) for suffix in (".json", "-window.json", "-native.json", ".log")}
    launched = checked_bytes(root/"launch.json")
    receipt = parse(launched)
    settings, _ = joint.make_environment(run, api, frozen["commit"], stem)
    expect(receipt, runId=run, executable=str(scene.EXE), executableSha256=frozen["host"], environment=settings,
           arguments=arguments(stem, case, mode, api), exitCode=0)
    start, end = (datetime.fromisoformat(receipt[k]) for k in ("start", "end"))
    require(start.utcoffset() == end.utcoffset() == timedelta(0) and start < end and
            abs((end-start).total_seconds()-uint(receipt, "elapsedNs", minimum=1)/1e9) < 1, "Wrong launch interval")
    hashes = {stem.name+k: digest(data) for k, data in raw.items()}
    hashes["launch.json"] = digest(launched)
    scene.check_native(parse(raw["-native.json"]), api)
    scene.check_log(raw[".log"].decode("utf8", "replace"), api)
    require(matrix.check_log(stem.with_suffix(".log")) == digest(raw[".log"]), "Changed host log")
    report = parse(raw[".json"])
    frame = uint(report, "presentedFrameSequence", minimum=CASES[case][1])
    rows = observe(root, stem, parse(raw["-window.json"]), frame, case, mode, raw[".log"])
    detail = verify_report(report, rows, case, mode, api, frozen, run, stem, joint)
    hashes.update({r["image"]: checksum(r["imageSha256"], "RGB8") for r in rows})
    require(len(hashes) == CASES[case][2]+5 and set(hashes) == {p.name for p in root.iterdir()},
            "Unexpected capture contents")
    return dict(runId=key, backend=api, case=case, mode=mode, scene=CASES[case][0], frames=rows, files=hashes,
                start=receipt["start"], end=receipt["end"], **detail)


def row_summary(rows):
    active = [r["atlas"] for r in rows if r["atlas"]["pages"]]
    all_pages = [r["atlas"] for r in rows]
    memory = [a["memory"] for a in all_pages if a["memorySupported"]]
    return dict(frames=len(rows), activeFrames=len(active), reusedFrames=sum(bool(a["reused"]) for a in active),
                sourcesObserved=sum(a["sourceObserved"] is True for a in active),
                sourcesBeforeWindow=sum(a["sourceObserved"] is False for a in active),
                redraws=sum(bool(a["recorded"]) for a in active),
                recordedPages=sum(a["recorded"] for a in active), reusedPages=sum(a["reused"] for a in active),
                casterDraws=sum(a["draws"] for a in active), memorySamples=len(memory),
                maxSampledDeviceLocalBytes=max(memory, default=None),
                maxObservedPoolBytes=max(a["pool"] for a in all_pages))


def pair(before, after):
    require(before["mode"] == "demand" and after["mode"] in ("full", "cache"), "Wrong comparison roles")
    for key in ("case", "scene", "backend", "assets", "camera", "fixedTime", "profileHash", "materials"):
        expect(after, **{key: before[key]})
    frames = []
    for x, y in zip(before["frames"], after["frames"], strict=True):
        expect(y, tick=x["tick"], requestId=x["requestId"])
        old, new = x["atlas"], y["atlas"]
        expect(new, pages=old["pages"], capacity=old["capacity"], receivers=old["receivers"])
        # Source revisions and exposure nonces may differ by launch. Compare
        # selected work and measured effects independently of those identities.
        changed = [k for k in ("cameraIdentity", "jitterX", "jitterY", "visibleObjects", "opaqueDraws",
                   "transparentDraws", "shadowDraws", "vegetationVelocityDraws", "submission",
                   "executedObjectIdHash", "transparentOrderHash") if x[k] != y[k]]
        if not new["reused"] and old["draws"] != new["draws"]:
            changed.append("localShadowDraws")
        changed.extend("sceneGI."+k for k in x["sceneGI"] if x["sceneGI"][k] != y["sceneGI"][k])
        changed.extend("diffuseGI."+k for k in ("rays", "hits", "historySampled")
                       if x["diffuseGI"][k] != y["diffuseGI"][k])
        images = [scene.image_bytes(scene.CAPTURES/o["runId"]/r["image"], r["imageSha256"])
                  for o, r in ((before, x), (after, y))]
        rgb = scene.rgb_difference(*images)
        exact = rgb["differentPixels"] == 0
        require(exact == (checksum(x["imageSha256"], "RGB8") == checksum(y["imageSha256"], "RGB8")),
                "Pixel and file evidence disagree")
        frames.append(dict(tick=x["tick"], changedWork=changed, rgb8=rgb, sameWork=not changed,
            referencePages=old["recorded"], recordedPages=new["recorded"], reusedPages=new["reused"],
            referenceCasterDraws=old["draws"], casterDraws=new["draws"],
            referenceLayers=old["layers"], layers=new["layers"], theoreticalByteDelta=new["bytes"]-old["bytes"],
            chargedBytes=new["charged"], poolByteDelta=new["pool"]-old["pool"],
            sampledUsageDelta=(new["memory"]-old["memory"] if old["memorySupported"] and new["memorySupported"] else None),
            passed=not changed and exact))
    summary = row_summary(after["frames"])
    reuse_needed = after["mode"] == "cache" and summary["activeFrames"] > 0
    demonstrated = summary["reusedFrames"] > 0
    return dict(reference=before["runId"], trial=after["runId"], case=after["case"], mode=after["mode"],
                backend=after["backend"], frames=frames, summary=summary, reuseRequired=reuse_needed,
                reuseDemonstrated=demonstrated, noReuseFailure=reuse_needed and not demonstrated,
                passed=all(f["passed"] for f in frames) and (not reuse_needed or demonstrated))


def task(prefix, choice):
    if choice is None:
        label, fields = prefix+"-compare", ["--compare"]
    else:
        require(choice in TRIALS, "Unregistered shadow arm")
        case, mode, api = choice
        label = "-".join((prefix, case, mode, api))
        fields = ["--case", case, "--mode", mode, "--backend", api]
    relative = f"build/RVXBatch01/{label}.json"
    args = ["--prefix", prefix, *fields, "--output", relative]
    script = "Tests/RenderQuality/Delivery/shadow_pages.py"
    command = f"& '{Path(sys.executable).as_posix()}' -B -X utf8 {script} "+" ".join(args)
    return label, args, relative, command


def checked_task(ledger, prefix, choice, joint, current=False):
    label, args, relative, command = task(prefix, choice)
    feature = joint.active(ledger)
    plan, = [v for v in feature["verification"] if v["id"] == label]
    expect(plan, required=True, expectedArtifact=relative, command=command)
    if current:
        require(sys.argv[1:] == args and not any(e["verificationId"] == label for e in feature["evidence"]),
                "Unregistered arguments or reused task")
    return label, scene.ROOT/relative


def product(ledger, prefix, joint):
    spec, = [p for p in joint.active(ledger)["verification"] if p["id"] == prefix+"-input-archive"]
    archive = f"build/RVXBatch01/{prefix}-inputs/index.json"
    command = (f"& '{Path(sys.executable).as_posix()}' -B -X utf8 Tests/RenderQuality/Delivery/transport_cost.py "
               f"--prefix {prefix} --archive --output {archive}")
    expect(spec, required=True, expectedArtifact=archive, command=command)
    identity = joint.product(ledger, prefix, "gallery56d", live=True)
    fixtures = {api: joint.fixture(api) for api in scene.APIS}
    for api in scene.APIS:
        checked_bytes((FIXTURES/history.BACKENDS[api]).with_suffix(".sha256"), fixtures[api])
    return dict(identity, commit=joint.current_commit(), verifiedFixtures=fixtures)


def compare(result, ledger, prefix, frozen, joint):
    observations, intervals = {}, []
    for choice in TRIALS:
        label, path = checked_task(ledger, prefix, choice, joint)
        saved = joint.load_evidence(ledger, label, path)
        expect(saved, schema="RVX.LocalShadowLaunch.v1", passed=True, evidenceComplete=True, errors=[],
               prefix=prefix, product=frozen, performanceQualification=False, visualApproval=False)
        state = inspect(prefix, *choice, frozen, joint)
        expect(saved, observation=state)
        observations[choice] = state
        intervals.append(tuple(datetime.fromisoformat(state[k]) for k in ("start", "end")))
        result["studies"].append(dict(runId=label, sha256=history.registered_hash(path, ledger, label),
                                      **row_summary(state["frames"])))
    matrix.validate_intervals(intervals)
    require(len({o["files"]["launch.json"] for o in observations.values()}) == 32, "Repeated host observation")
    for (case, mode, api), trial in observations.items():
        if mode != "demand":
            result["comparisons"].append(pair(observations[case, "demand", api], trial))
    require(len(observations) == 32 and len(result["comparisons"]) == 18, "Incomplete comparisons")
    return all(p["passed"] for p in result["comparisons"])


def main():
    import joint_run as joint
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--prefix", required=True)
    cli.add_argument("--case", choices=CASES)
    cli.add_argument("--mode", choices=MODES)
    cli.add_argument("--backend", choices=scene.APIS)
    cli.add_argument("--compare", action="store_true")
    cli.add_argument("--output", type=Path, required=True)
    args = cli.parse_args()
    prefix = args.prefix
    require(Path.cwd() == scene.ROOT and re.fullmatch("[a-z][a-z0-9-]{1,44}", prefix), "Wrong root or prefix")
    choice = args.case, args.mode, args.backend
    require(all((s is None) == args.compare for s in choice), "Mixed launch and comparison")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    _, output = checked_task(ledger, prefix, None if args.compare else choice, joint, current=True)
    require(args.output.absolute() == output and LAB.resolve(strict=True) == LAB and not output.exists(),
            "Unexpected or occupied output")
    result = dict(schema="RVX.LocalShadowComparison.v1" if args.compare else "RVX.LocalShadowLaunch.v1",
                  prefix=prefix, errors=[], evidenceComplete=False, passed=False, diagnosticOnly=True,
                  performanceQualification=False, visualApproval=False, studies=[], comparisons=[],
                  scope="Local depth pages and per-request presentation samples. Theoretical D32 bytes, retained "
                        "charges, pooled estimates and sampled device usage are distinct. No VRAM peak, performance "
                        "or visual approval. Comparisons require matched work and exact displayed RGB8. Sources "
                        "predating a window have no independently observed initial draw.")
    try:
        frozen = result["product"] = product(ledger, prefix, joint)
        if args.compare:
            passed = compare(result, ledger, prefix, frozen, joint)
        else:
            launch(prefix, *choice, frozen, joint)
            result["observation"] = inspect(prefix, *choice, frozen, joint)
            result["summary"] = row_summary(result["observation"]["frames"])
            passed = True
        require(frozen == product(ledger, prefix, joint), "Product changed during observation")
        result.update(passed=passed, evidenceComplete=True)
    except ERRORS as exc:
        result["errors"].append(f"{type(exc).__name__}: {exc}")
    matrix.write_output(output, result)
    print(result["errors"] or result.get("summary") or [p["trial"] for p in result["comparisons"] if not p["passed"]])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

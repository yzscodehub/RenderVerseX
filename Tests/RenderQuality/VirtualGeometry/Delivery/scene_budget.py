"""Audit the sixteen normal-queue Realtime Hero and motion studies for batch 9."""
import argparse
import json
from pathlib import Path
import re
import struct
from statistics import median
import sys

for _root in Path(__file__).resolve().parents:
    _delivery = _root/"Tests/RenderQuality/Delivery"
    if (_delivery/"scene_transport.py").is_file():
        sys.path.insert(0, str(_delivery))
        break

import budget_parity as budget
import cinematic_cost as clock
from cinematic_cost import same_fields, stats, verify_numbers
import cinematic_uhd as uhd
import history_parity as history
import joint_run as joint
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene
import transport_cost as cost


TAILS = matrix.tails
NAMES = clock.NAMES
ROOT = clock.ROOT
SELECTED = dict(gorge=214, bistro=239)
MIXED = "direct+virtual-geometry"
CASES = tuple((mode, api, tag) for mode in ("static", "motion") for api in scene.APIS for tag in NAMES)
STEP = ("VirtualGeometryCullLeaves", "VirtualGeometryCompactTriangles")
ERRORS = clock.KNOWN_ERRORS + (RuntimeError, struct.error)


def command(prefix, mode, tag, api):
    require(prefix in joint.QUALIFICATION_PREFIXES and (mode, api, tag) in CASES, "Unknown benchmark case")
    label = f"{prefix}-{mode}-{tag}-{api}"
    geometry = (f" -VirtualGeometryDescriptor build/RVXBatch01/{prefix}-geometry/{tag}/descriptor.json"
                if tag in SELECTED else "")
    motion = " -Motion" if mode == "motion" else ""
    return (f"& ./Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId {label} "
            f"-BuildDir build/win_x64_release -Preset win_x64_release -Backend {api} -Scenes {NAMES[tag]} "
            f"-ShowcaseProfile realtime -Pipeline deferred -RenderPath direct -View hero -BorderlessWindow "
            f"-PythonExe {clock.PYTHON}{motion} -SceneGI diffuse -SceneGISamples 1{geometry}")


def blocks(raw, desc, header, page):
    # The complete V2 file has already been authenticated against the vg61b cook.
    # The descriptor selects one section, packed into fixed groups of 256 faces.
    require(header.size <= len(raw) <= 1 << 30, "Invalid V2 byte length")
    fields = header.unpack_from(raw)
    require(fields[0] == b"RVXVGPG2" and fields[1:5] == (2, 128, 65536, 128) and fields[10] == len(raw)
            and fields[9] == header.size + page.size*fields[5] + 44*fields[6] <= 64 << 20
            and len(raw) == fields[9] + fields[7]*16 and fields[13] == bytes(8)
            and 0 <= desc["meshIndex"] < fields[8] <= fields[5] <= fields[6] <= fields[7]
            and fields[11].hex() == desc["meshDigest"] and fields[12].hex() == desc["directoryDigest"] and
            digest(raw[:88]+bytes(32)+raw[120:fields[9]]) == desc["directoryDigest"], "Wrong V2 header")
    selected = []
    leaf = face = 0
    for i in range(fields[5]):
        entry = page.unpack_from(raw, header.size+i*page.size)
        require(entry[3] == leaf and 0 < entry[4] <= entry[10] <= min(4096, 128*entry[4])
                and entry[8] == fields[9]+16*face and entry[9] == 16*entry[10],
                "Inconsistent V2 page bounds")
        leaf += entry[4]
        face += entry[10]
        if entry[0] == desc["meshIndex"]:
            selected.append((i, entry))
    require(leaf == fields[6] and face == fields[7], "Incomplete V2 directory coverage")
    require(selected, "Missing selected source section")
    first, source = selected[0]
    require(all(i == first+offset and p[1] == p[6] == 0 and p[2] == source[2] and p[7] == source[7]
                for offset, (i, p) in enumerate(selected)), "Expected one contiguous selected source section")
    faces = sum(p[10] for _, p in selected)
    require(faces == source[7] > 0, "Wrong V2 face coverage")
    return dict(sourceTriangles=faces, commands=(faces+255)//256, firstPage=first, pageCount=len(selected))


def mesh_identity(joint, ledger, prefix, tag, frozen, desc, section):
    """Bind the stable mesh asset ID to the already required native joint captures."""
    assets, pins = set(), {}
    for api in scene.APIS:
        key = joint.registered_task(ledger, prefix, "capture", nick=tag, role="joint", api=api)
        path = uhd.BATCH/(key+".json")
        saved = joint.load_evidence(ledger, key, path)
        expect(saved, evidenceComplete=True, passed=True, errors=[])
        data = saved["data"]
        expect(data, schema="RVX.JointSceneLaunch.v1", prefix=prefix, runId=key, backend=api,
               scene=desc["scene"], role="joint", host=frozen["host"], commit=frozen["commit"])
        rows = data["frames"]
        require([r["tick"] for r in rows] == list(range(joint.FRAME-joint.WINDOW+1, joint.FRAME+1)),
                "Missing native mesh identity frames")
        for request, row in enumerate(rows, 1):
            frame = uint(row, "frame", minimum=1)
            expect(row, request=request)
            geometry, binding = row["geometry"], row["binding"]
            asset = uint(geometry, "meshAssetId", minimum=1)
            expect(geometry, frameSequence=frame, requestId=request,
                   firstPage=section["firstPage"], pageCount=section["pageCount"],
                   sourceTriangles=section["sourceTriangles"], submittedCommands=section["commands"],
                   **{k: desc[k] for k in ("meshIndex", "modelDigest", "meshDigest", "directoryDigest")})
            expect(binding, frameSequence=frame, requestId=request, meshAssetId=asset)
            assets.add(asset)
        pins[api] = history.registered_hash(path, ledger, key)
    require(len(assets) == 1, "Changed native mesh asset identity")
    return assets.pop(), pins


def product(prefix, ledger):
    # Pure file checks only. No fixture generation, process launch or capture.
    require(prefix in joint.QUALIFICATION_PREFIXES, "The final clock requires a qualification prefix")
    archive, pin = uhd.registered(ledger, prefix+"-input-archive", uhd.BATCH/(prefix+"-inputs")/"index.json",
        uhd.PROGRAM+f"Tests/RenderQuality/Delivery/transport_cost.py --prefix {prefix} --archive "
                    f"--output build/RVXBatch01/{prefix}-inputs/index.json")
    # Past generations keep their measured executable identity after a new install.
    identity = joint.product(ledger, prefix, "gallery56d", live=prefix == joint.ORDERED_QUALIFICATION_PREFIX)
    import media_programs
    expect(identity, indexSha256=pin)
    media_programs.validate_final(ledger,identity)
    require(len(archive["files"]) == 357, "Wrong joint input count")
    info = {}
    for tag, index in SELECTED.items():
        frozen, entry, source = joint.verify_product(ledger, prefix, identity, tag, "dx12", live=False)
        expect(frozen, errors=[], evidenceComplete=True, passed=True, performanceQualification=False)
        require(set(frozen["cases"]) == set(SELECTED) and set(frozen["verifiedFixtures"]) == set(scene.APIS),
                "Wrong joint preparation coverage")
        desc = entry["description"]
        expect(desc, scene=NAMES[tag], meshIndex=index, maxResidentPages=12, maxInFlight=4,
               pagesSha256=source["pagesSha256"], modelDigest=source["modelSha256"], meshDigest=source["meshSha256"],
               directoryDigest=source["directorySha256"])
        base = uhd.BATCH/(prefix+"-geometry")/tag
        path = base/"geometry.rvpages"
        raw = checked_bytes(path, desc["pagesSha256"])
        section = blocks(raw, desc, joint.source.HEADER, joint.source.PAGE)
        asset, peers = mesh_identity(joint, ledger, prefix, tag, frozen, desc, section)
        selection = dict(descriptor=str(base/"descriptor.json"), descriptorSha256=entry["descriptorSha256"],
                         pages=str(path), pagesSha256=desc["pagesSha256"], meshIndex=index, renderBudgetMiB=4096)
        info[tag] = dict(**section, selection=selection, description=desc, meshAssetId=asset, meshIdentityPeers=peers)
    name = joint.preparation_label(prefix)
    prepare = history.registered_hash(uhd.BATCH/(name+".json"), ledger, name)
    return dict(executableSha256=identity["host"].upper(), archiveSha256=pin, inputCount=357, prepareSha256=prepare,
                sourceCommit=frozen["commit"], fixtures=frozen["verifiedFixtures"], geometry=info)


def registered(ledger, label, requested):
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (t for t in feature["verification"] if t["id"] == label)
    evidence, = (e for e in feature["evidence"] if e["verificationId"] == label)
    path = ROOT/label/"summary.json"
    expected = path.relative_to(scene.ROOT).as_posix()
    expect(task, required=True, command=requested, expectedArtifact=expected)
    expect(evidence, command=requested, artifact=expected)
    pin = checksum(evidence["artifactSha256"], label)
    return parse(checked_bytes(path, pin)), pin, evidence


def selection(row, vg):
    if vg is None:
        require("virtualGeometryInput" not in row, "Unexpected geometry selection")
    else:
        expect(row, virtualGeometryInput=vg["selection"])
        expect(row["virtualGeometryInput"], **vg["selection"])


def check_summary(summary, label, motion, name, api, vg):
    extra = " virtualGeometryInput" if vg else ""
    selection(summary, vg)
    same_fields(summary, "schema schemaVersion runId sourceCommit executableSha256 preset configuration showcaseProfile "
                "pipeline renderPath backends view motion prepareAhead cameras extent warmupFrames measuredFrames "
                "measuredTickRange sampleScope pairs traceSetup workerObservation deferredInstancing evaluatesRealtimeBudget "
                "presentClock memoryScope frameBudgetMs minimumFps runs errors shaderHashes shaderInventoryHashes catalogs "
                "shaderFixtureSha256 sceneGI sceneGISamples sceneGIDiagnosticReadbackBytesPerFrame sceneGIScope passed "
                "sceneGIBudgetPolicy referenceMisses"+extra,
                "summary")
    require(TAILS.validate_summary(summary) is True, "Expected realtime study")
    expect(summary, **matrix.COMMON, runId=label, showcaseProfile="realtime",
           sceneGI="diffuse", sceneGISamples=1, sceneGIDiagnosticReadbackBytesPerFrame=128, pipeline="deferred",
           backends=[api], cameras={name: matrix.camera_for(name, motion)}, extent=[2560, 1440], motion=motion,
           prepareAhead=False, workerObservation="", deferredInstancing=False, warmupFrames=60, measuredFrames=300,
           pairs=4, measuredTickRange=[61, 360], evaluatesRealtimeBudget=True, frameBudgetMs=16.67, minimumFps=60,
           sceneGIBudgetPolicy="dx12-hard-vulkan-reference-v1")
    for key in ("shaderHashes", "shaderInventoryHashes", "shaderFixtureSha256"):
        require(set(summary[key]) == {api}, "Wrong shader backend")
    require(set(summary["catalogs"]) == {name}, "Wrong catalog set")
    mixed = " actualRenderPath finalVirtualGeometryBatches finalVirtualGeometryCommands" if vg else ""
    for pair, run in enumerate(summary["runs"], 1):
        same_fields(run, "scene pair backend pipeline renderPath executedTier finalIndirectOpaqueBatches device camera "
                    "measuredTickRange artifacts launchSha256 reportSha256 assessmentSha256 frameSeriesSha256 timings "
                    "finalVisibleObjects finalOpaqueDraws finalGpuSceneAllocationBytes finalGpuSceneUploadBytes meetsBudget "
                    "sceneGI evidenceSha256 budgetRole budgetMissReasons"+mixed, "round")
        expect(run, scene=name, backend=api, pair=pair, executedTier="Direct", budgetRole="hard" if api == "dx12" else "reference",
               artifacts=f"{name}-pair-{pair}-{api}", pipeline="deferred", renderPath="direct",
               camera=matrix.camera_for(name, motion), measuredTickRange=[61, 360])
        clock.device(run["device"], api)
        if vg:
            expect(run, actualRenderPath=MIXED, finalVirtualGeometryBatches=1, finalOpaqueDraws=None,
                   finalVirtualGeometryCommands=vg["commands"])


def verdict(summary, evidence, outcomes):
    require(len(outcomes) == len(summary["runs"]) == 4, "Incomplete budget decision")
    failures = TAILS.budget_failures(summary, outcomes)
    expect(summary, errors=failures, passed=not failures)
    expect(evidence, exitCode=int(bool(failures)), result="failed" if failures else "passed")
    return failures


def expected_arguments(name, api, camera, directory, shader, vg):
    width, height = 2560, 1440
    args = ["--sample", name, "--backend", api, "--pipeline", "deferred", "--showcase-profile", "realtime",
            "--quality", "high", "--render-path", "direct", "--width", str(width), "--height", str(height),
            "--view", camera["view"], "--cooked-shader-root", str(shader), "--smoke", "--no-validation", "--wait-ready",
            "--report", str(directory/"sample.json"), "--ready-timeout-ms", "600000", "--ready-max-frames", "2400",
            "--frames", "300", "--assessment-profile", "benchmark", "--assessment-report", str(directory/"assessment.json"),
            "--benchmark-frame-series", str(directory/"frames.json")]
    if camera["showcaseTour"]:
        args.append("--showcase-tour")
    args += ["--scene-gi", "diffuse", "--scene-gi-samples", "1", "--borderless-window"]
    if vg:
        args += ["--virtual-geometry", vg["selection"]["descriptor"], "--render-budget-mib", "4096"]
    return args


def check_launch(launch, summary, name, api, directory, product, vg):
    selection(launch, vg)
    extra = " virtualGeometryInput" if vg else ""
    clock.same_fields(launch, "executable executableSha256 scene backend camera showcaseProfile pipeline renderPath traceSetup "
                "measuredTickRange shaderRoot shaderInventorySha256 catalogSha256 manifestSha256 arguments environment "
                "startedAtUtc elapsedMs exitCode timedOut sceneGI sceneGISamples shaderFixtureSha256 processStartedAtUtc "
                "processExitedAtUtc"+extra, "launch")
    expect(launch, executable=str(scene.EXE), shaderRoot=str(product["shader"]), sceneGI="diffuse", sceneGISamples=1,
           shaderInventorySha256=product["inventory"], shaderFixtureSha256=product["fixture"],
           arguments=expected_arguments(name, api, summary["cameras"][name], directory, product["shader"], vg),
           environment=dict(RVX_SHOWCASE_PREPARE_AHEAD="0", RVX_SHOWCASE_SETUP_TIMING="0", RVX_SHOWCASE_WORKER_OBSERVATION="",
                            RVX_VALIDATION_RUN_ID=summary["runId"]+"-"+directory.name,
                            RVX_VALIDATION_SOURCE_COMMIT=summary["sourceCommit"], RVX_VALIDATION_PRESET=matrix.PRESET))
    return matrix.check_time(launch)


def fingerprint(assessment, report, launch, api, product):
    width, height = 2560, 1440
    fixed = product["fixed"]
    # ResolveInstancingMode disables Auto for Gorge's per-object deformation bindings.
    instancing = 0 if launch["scene"] == "rainfall-gorge" else 1
    expect(report["renderDiagnostics"], instancingRequestedMode="Auto" if instancing else "Disabled")
    config = (f"deferred|direct|high|{width}x{height}|instancing={instancing}|validation=off|scene-gi=diffuse|scene-gi-samples=1|"
              f"fixed-time=1/60|deterministic-seed={fixed['deterministicSeed']}|capture-tick=0|view={launch['camera']['view']}|"
              f"sample-manifest-v=1|sample-manifest-sha256={launch['manifestSha256'].lower()}|"
              "assessment-profile=benchmark|ready-timeout-ms=600000|ready-max-frames=2400")
    meta = assessment["metadata"]
    fp = meta["fingerprint"]
    expect(assessment["contract"], code="SAMPLE.FRAMEWORK", revision=fp["sampleRevision"])
    assets = history.check_assets(report, product["package"])
    require(set(assets) == product["assets"], "Cooked asset set differs from catalog")
    tokens = []
    values = {"assetContent.assetSetStatus": "verified", "profile": "benchmark", "readyTimeoutMs": "600000",
              "readyMaxFrames": "2400"}
    for a in report["assets"]:
        content = a["observedContentIdentity"]
        expect(content, domain="cooked-artifact", scope="self-contained-artifact", algorithm="sha256", fileCount=1)
        identity = f"cooked-artifact:self-contained-artifact:sha256:{content['digest']}:bytes={content['byteCount']}:files=1"
        tokens.append(f"{a['kind']}:{a['id']}@{identity}")
        key = f"assetContent.{a['kind']}.{a['id']}."
        values.update({key+"expected": identity, key+"observed": identity, key+"status": "verified"})
    expect(meta, values=values)
    expect(fp, renderConfiguration=config, assetSet="rvx-asset-set-v1|"+"|".join(sorted(tokens)),
           platform="windows-x64", backend=api)
    require(fp["sampleRevision"].endswith("+timing-v1") and
            re.fullmatch(r"[A-Z][a-z]{2} [ 0-3][0-9] [0-9]{4}T[0-9]{2}:[0-9]{2}:[0-9]{2}", fp["engineBuild"]),
            "Wrong host build or timing contract")
    clock.device(fp["device"], api)
    return fp, assets


def submission(row, name, vg):
    sub, work = row["submission"], row["work"]
    fields = "selectedTier executedTier tierFallbackReason directOpaqueDraws indirectOpaqueBatches indirectSourcePackets"
    same_fields(sub, fields+(" virtualGeometryBatches virtualGeometryCommands" if vg else ""), "submission")
    expect(sub, selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
           indirectOpaqueBatches=0, indirectSourcePackets=0)
    direct = uint(sub, "directOpaqueDraws", bits=32, minimum=1)
    visible = uint(work, "visibleObjects", bits=32, minimum=1)
    require("geometrySurfaces" not in row and "virtualGeometry" not in row and "virtualGeometryBinding" not in row,
            "Capture-only observations in performance frame")
    if vg:
        expect(work, opaqueDraws=None)
        expect(sub, virtualGeometryBatches=1)
        uint(sub, "virtualGeometryCommands", bits=32, minimum=1)
    else:
        expect(work, opaqueDraws=direct)
    # The selected static packet is replaced exactly once, regardless of how
    # many indirect commands actually survive. Do not infer raster visibility.
    opaque = direct+int(vg is not None)
    require(opaque <= visible <= scene.SCENES[name][2][0], "Impossible visible packet count")
    if name == NAMES["gorge"]:
        require(visible == opaque, "Gorge lost an opaque packet")
    # A structurally valid count can still represent drift. Compare all 300
    # ticks with their reference after collecting the four measured rounds.


COVERAGE = ("visibleObjects", "directOpaqueDraws", "virtualGeometryBatches", "virtualGeometryCommands")


def coverage(rows):
    """Dense columns have the original tick order, 61 through 360 inclusive."""
    require(len(rows) == 300, "Expected a full coverage stream")
    result = {key: [] for key in COVERAGE}
    for tick, row in enumerate(rows, 61):
        expect(row, tick=tick)
        for key in COVERAGE:
            source = row["work"] if key == "visibleObjects" else row["submission"]
            result[key].append(0 if key.startswith("virtual") and key not in source else uint(source, key, bits=32))
    return result


def motion_reference(ledger, baseline, cases):
    # Both legacy studies missed their old deadlines. Their registered frames
    # establish visibility and submitted L0 work only, never current timing.
    result = {}
    for api in scene.APIS:
        selected = {NAMES[tag] for mode, backend, tag in cases if mode == "motion" and backend == api}
        if not selected:
            continue
        label = "transport04-perf-motion-"+api
        root = ROOT/label
        summary, pin = cost.pin_summary(ledger, root/"summary.json", label)
        matrix.validate_perf(summary, api, True)
        expect(summary, catalogs=baseline["catalogs"], sourceCommit=baseline["sourceCommit"])
        refs = {}
        for name in sorted(selected):
            pins = {}
            source = None
            for run in summary["runs"]:
                if run["scene"] != name:
                    continue
                expect(run, backend=api, executedTier="Direct", camera=matrix.camera_for(name, True))
                series_pin = checksum(run["frameSeriesSha256"], "motion series")
                require(series_pin == checksum(run["evidenceSha256"]["frames.json"], "pinned motion series"),
                        "Conflicting motion reference pin")
                run_id, _, rows = TAILS.read_run(root, summary, run)
                require(run_id not in pins and series_pin not in pins.values(), "Repeated motion reference")
                pins[run_id] = series_pin
                for row in rows:
                    submission(row, name, None)
                values = coverage(rows)
                if source is None:
                    source = values
                require(values == source, "Ambiguous historical motion reference for "+name)
            require(len(pins) == 4, "Missing historical motion reference")
            refs[name] = dict(framesSha256=pins, coverage=source)
        result[api] = dict(runId=label, summarySha256=pin, scenes=refs)
    return result


def compare_coverage(records, cases, references, geometry):
    indexed = {(r["motion"], r["backend"], r["scene"], r["pair"]): r for r in records}
    groups, cross, trajectories, targets = [], [], {}, {}
    for mode, api, tag in cases:
        motion, name = mode == "motion", NAMES[tag]
        mixed = tag in SELECTED
        expected = scene.SCENES[name][3]
        if motion:
            historical = references[api]["scenes"][name]["coverage"]
            visible, opaque = historical["visibleObjects"], historical["directOpaqueDraws"]
        else:
            visible, opaque = [expected[0]]*300, [expected[1]]*300
        # Charge one replaced source packet, never the number of fixed-count
        # commands or a claimed executed draw count.
        target = dict(visibleObjects=visible, directOpaqueDraws=[n-int(mixed) for n in opaque],
                      virtualGeometryBatches=[int(mixed)]*300,
                      virtualGeometryCommands=[geometry[tag]["commands"] if mixed else 0]*300)
        rows = [indexed[motion, api, name, i] for i in range(1, 5)]
        observed = [r["timings"]["coverage"] for r in rows]
        require(all(set(c) == set(COVERAGE) and all(len(c[k]) == 300 for k in COVERAGE)
                    for c in [target, *observed]), "Missing per-tick coverage evidence")
        trajectories[mode, api, tag] = observed
        targets[mode, api, tag] = target
        # Compare every round with its own same-backend source. No majority vote:
        # four identical but shortened runs must still fail the reference check.
        differences = []
        for i in range(300):
            for key in COVERAGE:
                values = [c[key][i] for c in observed]
                if any(value != target[key][i] for value in values):
                    differences.append(dict(tick=i+61, field=key, expected=target[key][i], observed=values,
                                            roundsDisagree=len(set(values)) != 1))
        groups.append(dict(mode=mode, backend=api, scene=name, runs=[r["runId"] for r in rows],
                           source=references[api]["runId"] if motion else "static Hero",
                           changedTicks=sorted({d["tick"] for d in differences}),
                           differingRoundsTicks=sorted({d["tick"] for d in differences if d["roundsDisagree"]}),
                           differences=differences, passed=not differences))
    for mode, api, tag in cases:
        left, right = (mode, "dx12", tag), (mode, "vulkan", tag)
        if api != "dx12" or right not in trajectories:
            continue
        differences = []
        for i in range(300):
            for key in COVERAGE:
                dx, vk = ([row[key][i] for row in trajectories[case]] for case in (left, right))
                if dx != vk:
                    differences.append(dict(tick=i+61, field=key, dx12=dx, vulkan=vk,
                        matchesBothReferences=dx == [targets[left][key][i]]*4 and vk == [targets[right][key][i]]*4))
        cross.append(dict(mode=mode, scene=NAMES[tag], changedTicks=sorted({d["tick"] for d in differences}),
                          differences=differences))
    return dict(groups=groups, crossBackend=cross, passed=all(g["passed"] for g in groups))


def measure(summary, run, run_id, rows, vg):
    require(len(rows) == 300 and uint(rows[0], "sourceFrameSequence", minimum=61), "Missing measured window")
    frames = TAILS.make_frames(summary, run, run_id, rows)
    supported = rows[0]["memoryQuerySupported"]
    require(type(supported) is bool, "Invalid memory capability")
    memory, ticks = [], []
    for row in rows:
        expect(row, memoryQuerySupported=supported)
        require(("deviceLocalMemory" in row) == (supported and row["sourceFrameSequence"] % 30 == 0),
                "Memory sample missing or at wrong source frame")
        if "deviceLocalMemory" in row:
            point = row["deviceLocalMemory"]
            memory.append(dict(tick=row["tick"], sourceFrameSequence=row["sourceFrameSequence"],
                               usageBytes=uint(point, "usageBytes"), budgetBytes=uint(point, "budgetBytes", minimum=1),
                               queryNs=uint(point, "queryNs")))
        submission(row, run["scene"], vg)
        gpu = row["gpu"]
        ticks.append((gpu["startTimestamp"], gpu["endTimestamp"]))
        require("deferredInstancing" not in row, "Unexpected instancing")
    require(len(memory) == (10 if supported else 0) and len(set(ticks)) == 300, "Incomplete or repeated samples")
    # Present uses integer nanoseconds. GPU critical paths come from wrapped timestamp deltas,
    # validated against each raw counter pair by make_frames.
    ordered = sorted(r["presentIntervalNs"] for r in rows)
    total = sum(ordered)
    p95, p99 = ordered[284], ordered[296]
    present = dict(count=300, mean=total/300e6, p95=p95/1e6, p99=p99/1e6, max=ordered[-1]/1e6)
    cpu = {key: stats(f["metrics"]["cpu"][key] for f in frames) for key in TAILS.CPU_PHASES}
    gpu_ms = [f["metrics"]["gpuTerminal"] for f in frames]
    work = {key: stats(float(r["work"][key]) for r in rows) for key in TAILS.WORK_COUNTERS}
    work["opaqueDraws"] = None if vg else stats(float(r["work"]["opaqueDraws"]) for r in rows)
    actual = dict(work=work,
                  memoryQuerySupported=supported, memoryQueryMs=stats(m["queryNs"]/1e6 for m in memory),
                  deviceLocalUsageBytes=stats(float(m["usageBytes"]) for m in memory),
                  deviceLocalBudgetBytes=stats(float(m["budgetBytes"]) for m in memory),
                  presentReturnIntervalMs=present, totalPresentIntervalNs=total, p95PresentIntervalNs=p95,
                  p99PresentIntervalNs=p99, overRealtimeBudgetFrames=sum(t > TAILS.FRAME_BUDGET_NS for t in ordered),
                  meanFps=300_000_000_000/total, cpuAcceptedMs=cpu["accepted"], cpuPhaseMs=cpu,
                  gpuTerminalCriticalPathMs=stats(gpu_ms), firstMeasuredFrame=rows[0]["sourceFrameSequence"],
                  lastMeasuredFrame=rows[-1]["sourceFrameSequence"])
    verify_numbers(actual, run["timings"], run_id)
    outcome = TAILS.summarize_intervals_ns(ordered, run, True)
    observed = coverage(rows)
    counts = set(observed["virtualGeometryCommands"])
    return dict(**outcome, coverage=observed, directDraws=stats(r["submission"]["directOpaqueDraws"] for r in rows),
                virtualGeometryCommandsPerFrame=next(iter(counts)) if len(counts) == 1 else None,
                executedOpaqueDraws=work["opaqueDraws"], totalPresentIntervalNs=total, presentMs=present,
                cpuAcceptedMs=cpu["accepted"], gpuTerminalCriticalPathMs=dict(actual["gpuTerminalCriticalPathMs"],
                    median=median(gpu_ms), p99=sorted(gpu_ms)[296]), firstSourceFrame=actual["firstMeasuredFrame"],
                lastSourceFrame=actual["lastMeasuredFrame"], memoryQuerySupported=supported, memoryQueryCount=len(memory),
                memorySamples=memory, sampledPeakDeviceLocalUsageBytes=max((m["usageBytes"] for m in memory), default=None),
                gpuTimestampSha256=digest(json.dumps(ticks, separators=(",", ":")).encode()))


def accounting(d, vg):
    if not vg:
        require("gpuSceneBudget" not in d, "Unrequested table budget")
        return budget.verify_accounting(d, None, True, True)
    # Mixed transients are charged to both the geometry class and the pool.
    # Reuse the snapshot invariants but do not add these overlapping numbers.
    frame, stop = d["workBudget"], d["shutdownWorkBudget"]
    capacity = 4096 << 20
    pool = budget.check_snapshot(frame, capacity)
    remaining = budget.check_snapshot(stop, capacity)
    expect(stop, epoch=frame["epoch"], activeLeases=0)
    require(not remaining and not any(stop["used"].values()), "Reservations survived shutdown")
    for key in (*budget.COUNTERS, "peakDevice"):
        require(stop[key] >= frame[key], "Decreasing renderer counter "+key)
    for key in budget.METRICS:
        require(stop["peak"][key] >= frame["peak"][key], "Decreasing renderer peak "+key)
    require(pool and frame["byClass"]["geometry"]["resident"] and frame["peak"]["queued"] and
            frame["peak"]["staging"] and (frame["estimatedDeviceUploads"] or frame["queriedDeviceUploads"]),
            "Missing pool or geometry accounting")
    charge = budget.amounts(d["gpuSceneBudget"], budget.TABLE_CHARGES)
    live = frame["byClass"]["geometry"]
    require(charge["residentBytes"] >= uint(d, "gpuSceneAllocationBytes", minimum=1) and not charge["rejections"],
            "Missing or rejected GPUScene tables")
    for key in ("resident", "staging"):
        require(charge["estimated"+key.title()+"Bytes"] <= charge[key+"Bytes"] <= live[key],
                "Inconsistent geometry allocations")
    return dict(frame=frame, shutdown=stop, poolBytes=pool, gpuSceneBudget=charge)


def page_activity(d, vg, epoch):
    row = d.get("geometryPageActivity")
    same_fields(row, "assetId sourceRevision meshSlot meshGeneration committedContentRevision streamGeneration "
                "epoch meshIndex firstPage pageCount waitTicks enqueueRetries submitted published evicted "
                "inFlight residentPages", "geometry page activity")
    for key in ("assetId", "sourceRevision", "committedContentRevision", "streamGeneration", "epoch"):
        uint(row, key, minimum=1)
    for key in ("meshSlot", "meshGeneration", "pageCount", "waitTicks"):
        uint(row, key, bits=32, minimum=1)
    for key in ("meshIndex", "firstPage", "enqueueRetries", "inFlight", "residentPages"):
        uint(row, key, bits=32)
    for key in ("submitted", "published", "evicted"):
        uint(row, key, minimum=1)
    desc, count = vg["description"], vg["pageCount"]
    expect(row, epoch=epoch, assetId=vg["meshAssetId"], meshIndex=desc["meshIndex"],
           firstPage=vg["firstPage"], pageCount=count, submitted=count, published=count, evicted=count,
           inFlight=0, residentPages=0)
    # The stream consumes and evicts each successful page before admitting another batch.
    # The selected section can span more pages than the decoded pool retains at once.
    in_flight, resident = desc["maxInFlight"], desc["maxResidentPages"]
    require(type(in_flight) is int and type(resident) is int and 1 <= in_flight <= 16 and
            in_flight <= resident <= 4096, "Invalid CPU page pool limits")
    minimum = 1+(count+in_flight-1)//in_flight
    require(minimum <= row["waitTicks"] <= 120 and row["enqueueRetries"] <= 120,
            "Impossible CPU page publication or enqueue retry count")
    return row


def graph(passes, vg):
    scheduled = [(owner, name) for owner, names in passes.items() for name in names
                 if name.startswith("VirtualGeometry")]
    require(scheduled == ([(4, name) for name in STEP] if vg else []), "Wrong geometry ownership or capture pass")
    if vg:
        lane = passes[4]
        require(lane.index(STEP[-1]) < lane.index("GBufferPass"), "Compaction was not upstream of rasterization")


def endpoint(report, run, last, commit, generation, motion, vg):
    name, api = run["scene"], run["backend"]
    seq = uint(last, "sourceFrameSequence", minimum=360)
    expect(last, tick=360)
    submission(last, name, vg)
    expect(report, schemaId="RVX.SampleReport", frameCount=seq, submittedFrameSequence=seq, presentedFrameSequence=seq,
           sampleName=name, requestedBackend=api, backend=api, quality="high", renderPath="direct", requestedRenderPath="direct",
           actualRenderPath=MIXED if vg else "direct", screenshotPath="", visualContractReceipt=None,
           width=2560, height=1440, diagnostics=False, assetId=scene.SCENES[name][0], assetLoaded=True,
           showcaseProfile="realtime", unsupportedFeatures=[], fallbackReasons=[], **{"pass": True})
    require(report.get("showcaseTour", False) is run["camera"]["showcaseTour"], "Wrong motion route")
    expect(report["readiness"], waitRequested=True, ready=True, minimumFrames=300, maximumFrames=2400, timeoutMs=600000)
    d = report["renderDiagnostics"]
    receipt = d["sceneGIExecutionReceipt"]
    expect(receipt, backend=api, diagnostic="")
    expect(receipt["build"], sourceCommit=commit, preset=matrix.PRESET)
    revision = uint(d, "engineRequiredSceneRevision", minimum=1)
    expect(receipt["frameIdentity"], frameSequence=seq, surfaceGeneration=generation, sceneRevision=revision)
    uint(receipt["frameIdentity"], "configurationRevision", minimum=1)
    expect(receipt["viewIdentity"], role="main", subViewIndex=0, cameraEntityPacked=uint(d, "activeCameraIdentity", minimum=1))
    uint(receipt["viewIdentity"], "sceneRuntimeId", minimum=1)
    for k in ("lastSubmittedFrameSequence", "lastPresentedFrameSequence"):
        expect(d[k], available=True, value=seq)
    work = last["work"]
    direct = last["submission"]["directOpaqueDraws"]
    opaque = direct + int(vg is not None)
    transparent = work["visibleObjects"] - opaque
    expect(run, finalIndirectOpaqueBatches=0, finalVisibleObjects=work["visibleObjects"], finalOpaqueDraws=work["opaqueDraws"],
           finalGpuSceneAllocationBytes=work["gpuSceneAllocationBytes"], finalGpuSceneUploadBytes=work["gpuSceneUploadBytes"])
    expect(d, completedPresentedFrameSequence=seq, engineRequiredSceneFrameSequence=seq, renderSceneFrameSequence=seq,
           renderSceneRequiredRevision=revision, renderPolicyRequestedMode="ForceDisabled", gpuDrivenRequestedMode="ForceDisabled",
           renderPolicyRequestAvailable=True, renderPolicyPlanAvailable=True, renderPolicyReportAvailable=True,
           renderPolicyRequestFrameSequence=seq, renderPolicyPlanFrameSequence=seq, renderPolicyReportFrameSequence=seq,
           renderPolicyExecutionStatus="Completed", renderPolicyExecutedTier="Direct", renderPolicySelectedTier="Direct",
           renderPolicyTierFallbackReason="None", gpuDrivenEnabled=False, gpuDrivenOpaqueIndirectRequested=False,
           gpuDrivenOpaqueIndirectEligible=False, gpuDrivenOpaqueIndirectSubmitted=False, gpuDrivenOpaqueIndirectBatchCount=0,
           gpuDrivenOpaqueSubmittedSourcePacketCount=0, gpuDrivenOpaqueIndirectDrawUpperBound=0, nativeValidationEnabled=False,
           opaqueExecutionCompleted=True, opaqueExecutedDrawCountAvailable=not vg, opaqueExecutedDrawCount=0 if vg else direct,
           gpuDrivenOpaqueDirectDrawCount=direct, opaqueInstancingExecutedPacketCount=opaque,
           visibleObjectCount=work["visibleObjects"], directionalShadowDrawCount=work["directionalShadowDraws"],
           localShadowCasterDrawCount=work["localShadowDraws"], gpuSceneAllocationBytes=work["gpuSceneAllocationBytes"],
           gpuSceneFrameUploadBytes=work["gpuSceneUploadBytes"], materialUsedFallback=False, textureIBLEnabled=True,
           opaqueMaterialBindingsAvailable=True, presentedMaterialBindingsAvailable=True, presentedMaterialBindingsOverflow=False,
           **dict.fromkeys(history.NO_LOSS, 0), **dict.fromkeys((*history.STAGED, *history.EXECUTED), transparent))
    require("geometrySurfaces" not in d and "virtualGeometryBinding" not in d, "Capture evidence on timed path")
    if vg:
        expect(d, virtualGeometryRequested=True, virtualGeometryBatchCount=1, virtualGeometryCommandCount=vg["commands"],
               virtualGeometryDiagnostic="", virtualGeometry=None)
        model, = (a for a in report["assets"] if a["id"] == report["assetId"])
        expect(model["observedContentIdentity"], digest=vg["description"]["modelDigest"])
    else:
        require("geometryPageActivity" not in d and not any(key.startswith("virtualGeometry") for key in d),
                "Unrequested virtual geometry")
    bindings = d["presentedMaterialBindings"]
    require(len({uint(b, "materialSlot") for b in bindings}) == len(bindings) > 0, "Missing or duplicate binding")
    for binding in bindings:
        expect(binding, frameSequence=seq, presentationSequence=seq, fallbackUsed=False)
    packets = receipt["deferredOpaque"]
    expect(packets, available=True, status="completed")
    require(0 < uint(packets, "executedPacketCount") <= min(opaque, uint(packets, "plannedPacketCount")),
            "Invalid Deferred packet inventory")
    passes = scene.owners(receipt, d, seq, name != NAMES["gorge"])
    graph(passes, vg)
    expect(receipt["ambientOcclusion"], viewProjectionMotionObserved=motion)
    expect(d["ambientOcclusionActualExecution"], viewProjectionMotionObserved=motion)
    exposure = scene.check_history(receipt, d, seq)
    geometry_budget = accounting(d, vg)
    if vg:
        geometry_budget["pageActivity"] = page_activity(d, vg, geometry_budget["frame"]["epoch"])
    if motion and name == NAMES["gorge"]:
        require(report["resourceDiagnostics"].count("Gorge tour elapsed seconds=6.000000") == 1 and
                report["resourceDiagnostics"].count("Gorge terrain chunks=64, mesh LOD switches=75") == 1,
                "Missing Gorge walkthrough timing")
    require({key for key in d if key.startswith("sceneGI")} ==
            {"sceneGIRequest", "sceneGISamples", "sceneGI", "sceneGIExecutionReceipt"}, "Unexpected sampling options")
    same_fields(run["sceneGI"], "frameSequence mode samples diffuseGIFeatureId rays hits reflectedRays historySampled "
                "historyCommitted exposureStateContentHash lighting sceneGI presentedSSRTrace", "GI proof")
    # Includes the known tick-360 terrain replacement in the Gorge walkthrough.
    counters = cost.measured_work(report, run, last, commit, generation) if not vg else mixed_gi(
        d, run, receipt, seq, motion, revision, exposure)
    return dict(frameSequence=seq, tick=360, directOpaqueDraws=direct, opaquePackets=opaque,
                executedOpaqueDraws=work["opaqueDraws"], profileHash=uint(receipt, "profileHash", minimum=1),
                counters=counters, exposureStateContentHash=exposure, workBudget=geometry_budget)


def mixed_gi(d, run, receipt, seq, motion, revision, exposure):
    # A Direct-only verifier expects an available opaque draw count. Preserve
    # the real null on this route while verifying GI against its own receipt.
    proof, name = run["sceneGI"], run["scene"]
    reused = not (motion and name == NAMES["gorge"])
    expect(proof, frameSequence=seq, mode="diffuse", samples=1, diffuseGIFeatureId=13, rays=d["diffuseGIRays"],
           hits=d["diffuseGIHits"], reflectedRays=0, historySampled=reused, historyCommitted=True,
           exposureStateContentHash=exposure, lighting=receipt["lighting"], presentedSSRTrace=d.get("presentedSSRTrace"))
    item = dict(sceneGIRequest="diffuse", sceneGISamples=1, sceneGI=proof["sceneGI"],
                presentedFrameSequence=seq, diffuseGIFeatureId=13)
    counters = scene.counters(d, item, name, "diffuse", 1, seq, receipt["lighting"], expect_reuse=reused)
    return dict(counters, historySampled=reused, historyCommitted=True, sceneRevision=revision)


def record(root, summary, run, inputs, vg, bindings):
    name, api, motion = run["scene"], run["backend"], summary["motion"]
    directory = root/run["artifacts"]
    run_id = summary["runId"]+"-"+directory.name
    require(directory.resolve(strict=True) == directory and {p.name for p in directory.iterdir()} == cost.FILES,
            "Wrong process artifact inventory")
    cost.proof_files(directory, run)
    pins = run["evidenceSha256"]
    launch, report, assessment, series = (TAILS.read_artifact(directory, k, pins[k]) for k in
        ("launch.json", "sample.json", "assessment.json", "frames.json"))
    # read_run requires actualRenderPath == requestedRenderPath. Here both are
    # retained, and executed state is checked independently at the endpoint.
    expect(launch, scene=name, backend=api, pipeline="deferred", camera=run["camera"], renderPath="direct",
           traceSetup=False, timedOut=False, exitCode=0, measuredTickRange=[61, 360], showcaseProfile="realtime",
           executableSha256=summary["executableSha256"], catalogSha256=summary["catalogs"][name]["sha256"],
           manifestSha256=summary["catalogs"][name]["manifestSha256"])
    interval = check_launch(launch, summary, name, api, directory, inputs, vg)
    expect(report, validationRunId=run_id)
    expect(report["assessment"], enabled=True, reportPath=str(directory/"assessment.json"), **{"pass": True})
    expect(report["runtimeComposition"], cookedShaderRoot=str(inputs["shader"]), cookedResourceRoot=str(inputs["package"]),
           cookedShaderProvider=True, runtimeOnlyComposition=True, qualifiedCookedShaderProvider=True,
           cookedResourcePolicy=True, sourceShaderFallbackEnabled=False)
    catalog = summary["catalogs"][name]
    matrix.asset_location(report, catalog["path"], declared_root=catalog["root"], manifest=catalog["manifest"])
    expect(assessment, schema="RVX.FrameworkAssessmentReport", schemaVersion=2, blocked=False)
    fp, assets = fingerprint(assessment, report, launch, api, inputs)
    expect(fp, sampleId=name, device=run["device"])
    expect(series, schema="RVX.SampleBenchmarkFrameSeries", schemaVersion=1, presentIntervalClock=TAILS.CLOCK,
           runId=run_id, sample=name, view=run["camera"]["view"], renderPath="direct", showcaseProfile="realtime",
           warmupFrames=60, requestedMeasuredFrames=300, cpuSampleCount=300, gpuSampleCount=300)
    rows = series["rows"]
    require(type(rows) is list, "Invalid measured frame array")
    timing = measure(summary, run, run_id, rows, vg)
    require(timing["totalPresentIntervalNs"] <= (interval[1]-interval[0]).total_seconds()*1e9,
            "Timing exceeds process lifetime")
    final = endpoint(report, run, rows[-1], summary["sourceCommit"], uint(series, "surfaceGeneration", minimum=1), motion, vg)
    log = checked_bytes(directory/"stdout.log", pins["stdout.log"]).decode("utf8", errors="replace")
    require(re.findall(r"Selected GPU: ([^\r\n]+)", log) == [matrix.GPU] and
            log.count("=== RenderVerseX Engine Shutdown Complete ===") == log.count("RenderVerseX Logger Shutdown") == 1,
            "Incomplete benchmark log")
    for marker in ("WindowSubsystem initialized: ", history.BACKENDS[api]+" SwapChain created: ",
                   "RenderContext: Created swap chain ", "SceneRenderer: Created depth buffer "):
        require(set(re.findall(re.escape(marker)+r"(\d+x\d+)\b", log)) == {"2560x1440"}, "Wrong native extent")
    paths = cost.path_messages(log, timing["firstSourceFrame"], timing["lastSourceFrame"])
    require(not paths["reportedTruncations"], "Unresolved SceneGI path")
    gpu = rows[0]["gpu"]
    for key, value in (("engineBuild", fp["engineBuild"]), ((api, name, motion), fp),
                       (("device", api), (fp["device"], gpu["timestampFrequency"], gpu["timestampValidBits"],
                                          timing["memoryQuerySupported"], inputs["inventory"], inputs["fixture"])),
                       (("scene", name), (fp["assetSet"], assets, fp["sampleRevision"], final["profileHash"])),
                       (("lights", name, motion), final["counters"]["lightContentKey"])):
        require(bindings.setdefault(key, value) == value, "Unstable execution identity "+str(key))
    return dict(runId=run_id, scene=name, backend=api, motion=motion, pair=run["pair"], camera=run["camera"],
                actualRenderPath=report["actualRenderPath"], fingerprint=fp, evidenceSha256=pins,
                processStartedAtUtc=launch["processStartedAtUtc"], processExitedAtUtc=launch["processExitedAtUtc"],
                timings=timing, finalPresentation=final, budgetRole=run["budgetRole"], budgetMissReasons=run["budgetMissReasons"],
                meetsBudget=timing["recomputedMeetsRealtimeBudget"]), interval


def summarize(records, intervals, cases=CASES):
    matrix.validate_intervals(intervals)
    expected = {(mode == "motion", api, NAMES[tag], pair) for mode, api, tag in cases for pair in range(1, 5)}
    runs = {(r["motion"], r["backend"], r["scene"], r["pair"]): r for r in records}
    require(len(records) == len(intervals) == len(expected) and set(runs) == expected, "Wrong process coverage")
    for field in ("runId", "processStartedAtUtc", "processExitedAtUtc"):
        require(len({r[field] for r in records}) == len(expected), "Repeated process identity: "+field)
    for key in ("launch.json", "frames.json", "sample.json"):
        require(len({r["evidenceSha256"][key].lower() for r in records}) == len(expected), "Repeated "+key)
    require(len({r["timings"]["gpuTimestampSha256"] for r in records}) == len(expected),
            "Repeated GPU timestamp sequence")
    groups, by_api = [], {}
    for mode, api, tag in cases:
        name, motion = NAMES[tag], mode == "motion"
        rows = [runs[motion, api, name, i] for i in range(1, 5)]
        tests = [r["timings"] for r in rows]
        groups.append(dict(motion=motion, scene=name, backend=api, rounds=4, role=rows[0]["budgetRole"],
            meetsBoth=sum(r["meetsBudget"] for r in rows), fps=[t["meanFps"] for t in tests],
            presentP95Ms=[t["p95Ms"] for t in tests], presentP99Ms=[t["p99Ms"] for t in tests],
            gpuMeanMs=[t["gpuTerminalCriticalPathMs"]["mean"] for t in tests],
            gpuP95Ms=[t["gpuTerminalCriticalPathMs"]["p95"] for t in tests],
            memoryQueries=sum(t["memoryQueryCount"] for t in tests),
            sampledPeakDeviceLocalUsageBytes=max((t["sampledPeakDeviceLocalUsageBytes"] for t in tests
                                                  if t["memoryQuerySupported"]), default=None)))
    for api in scene.APIS:
        rows = [r for r in records if r["backend"] == api]
        if rows:
            failed = [r["runId"] for r in rows if not r["meetsBudget"]]
            by_api[api] = dict(role="hard" if api == "dx12" else "reference", rounds=len(rows),
                               allRoundsMeetBudget=not failed, budgetMisses=failed)
    hard = by_api.get("dx12", {}).get("allRoundsMeetBudget")
    return dict(groups=groups, budgetByBackend=by_api, processCount=len(records), measuredFrameCount=len(records)*300,
                memoryQueryCount=sum(g["memoryQueries"] for g in groups),
                memoryEvidenceComplete=all(g["memoryQueries"] == 40 for g in groups),
                dx12HardBudgetMet=hard, passed=hard is not False)


def collect(result, cases=CASES):
    prefix = result["prefix"]
    require(re.fullmatch("[a-z][a-z0-9-]{1,44}", prefix), "Invalid benchmark prefix")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    host = product(prefix, ledger)
    baseline, pin = history.registered_matrix(uhd.BATCH/"matrix.json", ledger)
    # The legacy motion observations bind the old manifest. Only the new
    # current summary uses the distinct, signed gallery catalog.
    import gallery_identity
    current, original_pin = gallery_identity.selected(ledger,gallery_identity.RECOVERED)
    catalog_label = gallery_identity.proof_label(gallery_identity.RECOVERED)
    require(pin==original_pin,"Changed motion baseline")
    result["catalogProofSha256"] = history.registered_hash(uhd.BATCH/(catalog_label+".json"),
                                                          ledger,catalog_label)
    expect(baseline, sourceCommit=host["sourceCommit"])
    result.update(**host, baselineSha256=pin)
    intervals, bindings = [], {}
    for mode, api, tag in cases:
        name, vg = NAMES[tag], host["geometry"].get(tag)
        label = f"{prefix}-{mode}-{tag}-{api}"
        root = ROOT/label
        try:
            requested = command(prefix, mode, tag, api)
            summary, summary_pin, evidence = registered(ledger, label, requested)
            check_summary(summary, label, mode == "motion", name, api, vg)
            inputs = clock.inputs(summary, name, api, host, current)
            require(inputs["fixture"] == host["fixtures"][api], "Timing fixture differs from prepared input")
            require({p.name for p in root.iterdir()} == {"summary.json", *(r["artifacts"] for r in summary["runs"])},
                    "Unexpected timing folder inventory")
            prior, outcomes = None, []
            for run in summary["runs"]:
                row, interval = record(root, summary, run, inputs, vg, bindings)
                require(prior is None or prior <= interval[0], "Process order changed")
                prior = interval[1]
                intervals.append(interval)
                result["runs"].append(row)
                outcomes.append(row["timings"])
            failures = verdict(summary, evidence, outcomes)
            result["studies"].append(dict(runId=label, command=requested, summarySha256=summary_pin,
                shaderInventorySha256=inputs["inventory"], shaderFixtureSha256=inputs["fixture"],
                exitCode=evidence["exitCode"], budgetFailures=failures, referenceMisses=summary["referenceMisses"]))
        except ERRORS as exc:
            result["errors"].append(f"{label}: {type(exc).__name__}: {exc}")
    if result["errors"]:
        return
    result_summary = summarize(result["runs"], intervals, cases)
    references = motion_reference(ledger, baseline, cases)
    result["motionReferences"] = references
    checks = result["coverage"] = compare_coverage(result["runs"], cases, references, host["geometry"])
    result_summary["passed"] = result_summary["passed"] and checks["passed"]
    require(product(prefix, ledger) == host, "Changed joint inputs during audit")
    result.update(**result_summary, evidenceComplete=True)


def audit(prefix, cases):
    result = dict(schema="RVX.JointSceneBudget.v1", prefix=prefix, adapter=matrix.GPU, fullMatrix=cases == CASES,
                  studies=[], runs=[], errors=[], passed=False, evidenceComplete=False, memoryEvidenceComplete=False,
                  performanceQualification=False, visualApproval=False, extent=[2560, 1440], warmupFrames=60,
                  measuredFrames=300, scope="Release Realtime. Every DX12 round requires 60 FPS and Present P95 "
                  "at most 16.67 ms. Vulkan is a reference. GPU terminal time is timestamp-derived. Driver usage "
                  "is sampled every 30 source frames and does not establish peak allocation. The 128-byte GI "
                  "readback runs each frame. GI counters describe only the final measured presentation. Submitted "
                  "geometry commands do not establish nonempty commands, pixel coverage or retained geometry. "
                  "Coverage columns are ordered by ticks 61 to 360. Motion compares each backend with its own "
                  "registered transport04 Direct trajectory after replacing exactly one source packet where selected.")
    try:
        collect(result, cases)
    except ERRORS as exc:
        result["errors"].append(f"{type(exc).__name__}: {exc}")
    return result


def review_group(prefix, mode, tag, api):
    """Audit a single registered four-process group with no output file."""
    require((mode, api, tag) in CASES, "Unknown benchmark case")
    return audit(prefix, ((mode, api, tag),))


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--prefix", required=True, choices=joint.QUALIFICATION_PREFIXES)
    cli.add_argument("--output", type=Path, required=True)
    args = cli.parse_args()
    with args.output.open("x", encoding="utf8") as stream:
        result = audit(args.prefix, CASES)
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")
    print(result["errors"] or dict(budget=result["budgetByBackend"], coverage=result["coverage"]["passed"]))
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

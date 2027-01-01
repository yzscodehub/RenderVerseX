"""Validate full-density SceneGI timing evidence, including every failed budget."""
import argparse
import json
from pathlib import Path
import re
from statistics import median

import matrix
import scene_transport as scene
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint


FILES = {"launch.json", "sample.json", "assessment.json", "frames.json", "stdout.log", "stderr.log"}


def pin_summary(ledger, path, label):
    # Performance exit 1 is acceptable only when the entire job is present,
    # individual budget results agree with raw counters and no other errors exist.
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (t for t in feature["verification"] if t["id"] == label)
    evidence, = (e for e in feature["evidence"] if e["verificationId"] == label)
    relative = path.relative_to(scene.ROOT).as_posix()
    expect(task, expectedArtifact=relative, required=True)
    expect(evidence, command=task["command"], artifact=relative)
    pin = checksum(evidence["artifactSha256"], label)
    summary = parse(checked_bytes(path, pin))
    expect(summary, runId=label, sceneGI="diffuse", sceneGISamples=1, sceneGIDiagnosticReadbackBytesPerFrame=128)
    check_outcome(summary, evidence)
    return summary, pin


def check_outcome(summary, evidence):
    for row in summary["runs"]:
        require(type(row["meetsBudget"]) is bool, "Missing budget decision")
    bad = matrix.tails.budget_failures(summary)
    expect(summary, errors=bad, passed=not bad)
    expect(evidence, exitCode=int(bool(bad)), result="failed" if bad else "passed")


def path_messages(log, begin, end):
    # This trace is event-triggered, never a sample of every presentation.
    # Preserve a reported truncation even if the last counters are healthy.
    samples = []
    for line in log.splitlines():
        if "Scene GI paths:" not in line:
            continue
        match = re.search(r"Scene GI paths: frame=(\d+), limit=(\d+), longest=(\d+), "
                          r"shadowLongest=(\d+), unresolved=(\d+), endpointStops=(\d+)", line)
        require(match, "Malformed SceneGI path diagnostic")
        frame, limit, path, shadow, truncated, stops = map(int, match.groups())
        require(frame > 0 and 32 <= limit <= 64 and max(path, shadow) <= limit and stops <= truncated,
                "Impossible path diagnostic")
        samples.append(dict(frame=frame, measured=begin <= frame <= end, longest=path,
                            shadowLongest=shadow, unresolved=truncated, endpointStops=stops, limit=limit))
    return dict(observedMessages=len(samples), duringMeasurement=sum(r["measured"] for r in samples),
                observedPathMax=max((r["longest"] for r in samples), default=None),
                observedShadowMax=max((r["shadowLongest"] for r in samples), default=None),
                reportedTruncations=[r for r in samples if r["unresolved"]])


def proof_files(directory, run):
    pins = run["evidenceSha256"]
    require(set(pins) == FILES, "Incomplete evidence inventory")
    for filename in FILES:
        checked_bytes(directory / filename, pins[filename])
    for name, key in (("launch", "launchSha256"), ("assessment", "assessmentSha256"),
                      ("sample", "reportSha256"), ("frames", "frameSeriesSha256")):
        require(checksum(pins[name + ".json"], name) == checksum(run[key], key), "Conflicting artifact digests")
    matrix.check_log(directory / "stdout.log")
    matrix.check_log(directory / "stderr.log", require_adapter=False)


def benchmark_options(launch, config):
    expect(launch, sceneGI="diffuse", sceneGISamples=1)
    args = launch["arguments"].copy()
    for name, expected in (("scene-gi", "diffuse"), ("scene-gi-samples", "1")):
        option = "--" + name
        require(args.count(option) == 1 and args[args.index(option) + 1:args.index(option) + 2] == [expected],
                "Unexpected " + option)
        i = args.index(option)
        del args[i:i+2]
        require([x for x in config.split("|") if x.startswith(name + "=")] == [name + "=" + expected],
                "Assessment does not identify the requested GI mode")
    require(args.count("--borderless-window") == 1, "Presentation mode changed")
    return dict(launch, arguments=args)


def measured_work(report, run, last, commit, generation):
    name, api = run["scene"], run["backend"]
    seq = uint(last, "sourceFrameSequence", minimum=1)
    expect(report, visualContractReceipt=None, screenshotPath="", diagnostics=False,
           assetLoaded=True, assetId=scene.SCENES[name][0])
    d = report["renderDiagnostics"]
    execution = d["sceneGIExecutionReceipt"]
    expect(execution, backend=api)
    expect(execution["build"], sourceCommit=commit, preset=matrix.PRESET)
    expect(execution["frameIdentity"], frameSequence=seq, surfaceGeneration=generation)
    expect(execution["viewIdentity"], role="main")
    # Forward-only opaque materials (e.g. two Northline packets) count in
    # Direct submissions but do not execute through the Deferred G-buffer.
    opaque = uint(last["work"], "opaqueDraws", minimum=1)
    expect(d, opaqueExecutionCompleted=True, opaqueExecutedDrawCountAvailable=True,
           opaqueExecutedDrawCount=opaque, gpuDrivenOpaqueDirectDrawCount=opaque,
           renderPolicyReportFrameSequence=seq, renderSceneFrameSequence=seq)
    packets = execution["deferredOpaque"]
    expect(packets, available=True, status="completed")
    require(uint(packets, "executedPacketCount", minimum=1) <= min(opaque, uint(packets, "plannedPacketCount")),
            "Invalid Deferred work")
    scene.owners(execution, d, seq, name != "rainfall-gorge")
    exposure = scene.check_history(execution, d, seq)
    stats = run["sceneGI"]
    # Observe the registered Gorge end state separately. The aggregate
    # LOD switch count does not date an individual replacement. Capture
    # the event window separately to locate changes in table reuse.
    replaces_terrain = run["camera"]["mode"] == "gorge-walkthrough"
    if replaces_terrain:
        require(name == "rainfall-gorge" and last["tick"] == 360 and
                report["resourceDiagnostics"].count("Gorge terrain chunks=64, mesh LOD switches=75") == 1,
                "Unexpected Gorge LOD schedule")
    expect(stats, frameSequence=seq, mode="diffuse", samples=1, diffuseGIFeatureId=13,
           rays=d["diffuseGIRays"], hits=d["diffuseGIHits"], reflectedRays=0,
           historySampled=not replaces_terrain, historyCommitted=True, exposureStateContentHash=exposure,
           lighting=execution["lighting"], presentedSSRTrace=d.get("presentedSSRTrace"))
    view = dict(sceneGIRequest=stats["mode"], sceneGISamples=stats["samples"], sceneGI=stats["sceneGI"],
                presentedFrameSequence=stats["frameSequence"], diffuseGIFeatureId=stats["diffuseGIFeatureId"])
    counters = scene.counters(d, view, name, "diffuse", 1, seq, execution["lighting"],
                              expect_reuse=not replaces_terrain)
    return dict(counters, historySampled=stats["historySampled"], historyCommitted=stats["historyCommitted"],
                sceneRevision=execution["frameIdentity"]["sceneRevision"])


def record(root, summary, run, motion, shader, fixed, bindings, intervals):
    name, api = run["scene"], run["backend"]
    run_id, identity, rows = matrix.tails.read_run(root, summary, run)
    directory = root / run["artifacts"]
    proof_files(directory, run)
    pins = run["evidenceSha256"]
    launch = matrix.tails.read_artifact(directory, "launch.json", pins["launch.json"])
    report = matrix.tails.read_artifact(directory, "sample.json", pins["sample.json"])
    series = matrix.tails.read_artifact(directory, "frames.json", pins["frames.json"])
    expect(launch, executable=str(scene.EXE), shaderRoot=str(shader),
           shaderFixtureSha256=summary["shaderFixtureSha256"][api])
    config = identity[0][3]
    matrix.check_args(benchmark_options(launch, config), name, api, "realtime", shader,
                      directory / "sample.json", matrix.camera_for(name, motion))
    intervals.append(matrix.check_time(launch))
    expect(report["assessment"], enabled=True, reportPath=str(directory / "assessment.json"))
    matrix.check_device(run["device"])
    matrix.check_fixed_time(config, fixed)
    for key, value in ((api, run["device"]), ("engineBuild", identity[0][1]), ((api, name, motion), identity)):
        require(bindings.setdefault(key, value) == value, f"Changed performance identity: {key}")
    if motion and name == "rainfall-gorge":
        lines = [line for line in report["resourceDiagnostics"] if line.startswith("Gorge tour elapsed seconds=")]
        require(len(lines) == 1 and re.fullmatch(r"Gorge tour elapsed seconds=\d+(?:\.\d+)?", lines[0])
                and float(lines[0].split("=")[1]) > 0, "Missing Gorge movement")
    matrix.check_last_frame(run, report, rows[-1])
    actual = measured_work(report, run, rows[-1], summary["sourceCommit"], series["surfaceGeneration"])
    measured = matrix.timings(summary, run, run_id, rows)
    if "sceneGIBudgetPolicy" in summary:
        require("p99PresentIntervalNs" in run["timings"], "Missing measured SceneGI tail")
        matrix.tails.summarize_intervals_ns(sorted(row["presentIntervalNs"] for row in rows), run, True)
    log = checked_bytes(directory / "stdout.log", pins["stdout.log"]).decode("utf-8", errors="replace")
    paths = path_messages(log, measured["firstMeasuredFrame"], measured["lastMeasuredFrame"])
    return dict(runId=run_id, scene=name, backend=api, motion=motion, pair=run["pair"], pathObservations=paths,
                meetsBudget=run["meetsBudget"], camera=run["camera"], evidenceSha256=pins,
                timings=measured, gpuMedianMs=median(row["gpu"]["terminalCriticalPathMs"] for row in rows),
                cpuMedianMs=median(row["cpuNs"]["accepted"] for row in rows) / 1e6,
                processStartedAtUtc=launch["processStartedAtUtc"], finalSceneGI=actual)

def group_summary(records):
    groups = []
    for api in scene.APIS:
        for motion in (False, True):
            for name in scene.SCENES:
                entries = [r for r in records if (r["backend"], r["motion"], r["scene"]) == (api, motion, name)]
                require(sorted(r["pair"] for r in entries) == [1, 2, 3, 4], "Missing or repeated timing round")
                times = [r["timings"] for r in entries]
                groups.append(dict(backend=api, motion=motion, scene=name, rounds=len(entries),
                                   metBoth=sum(r["meetsBudget"] for r in entries),
                                   worstFps=min(t["meanFps"] for t in times),
                                   bestFps=max(t["meanFps"] for t in times),
                                   worstP95Ms=max(t["presentReturnIntervalMs"]["p95"] for t in times),
                                   worstP99Ms=max(t["presentReturnIntervalMs"]["p99"] for t in times),
                                   maxPresentMs=max(t["presentReturnIntervalMs"]["max"] for t in times),
                                   overBudgetFrames=sum(t["overBudgetFrames"] for t in times),
                                   worstGpuMedianMs=max(r["gpuMedianMs"] for r in entries),
                                   worstCpuMedianMs=max(r["cpuMedianMs"] for r in entries)))
    return groups


def inputs(build):
    binary = build / scene.EXE.relative_to(scene.BUILD)
    yield binary
    for package in matrix.PACKAGES.values():
        for file in ("catalog.json", "renderverse-samples.json"):
            yield binary.parent / "Assets" / package / file
    for api in scene.APIS:
        folder = build / "Tests/Fixtures/Gfx25CandidateShaders" / scene.history.BACKENDS[api]
        yield folder.with_suffix(".sha256")
        for path in sorted(folder.rglob("*")):
            if path.is_file():
                yield path


# Rebuilding the RHI changes RVXCook's input digest. Lock each complete
# C and D receipt separately. Their 171 body entries must still be identical.
RECOVERY_RECEIPTS = {
    "Tests/Fixtures/Gfx25CandidateShaders/DX12.sha256": (
        "a4e049540e061d96f2b31a630424a935dc973dbf445b5dc45f2425608a8cbd45",
        "9cbe005a19bcd914ed80700128a1d558bb0e23c892b358ddc2996435f6ecb3d2"),
    "Tests/Fixtures/Gfx25CandidateShaders/Vulkan.sha256": (
        "77c9ca6e8dd07837d81ac506650361b27e18257ffbc323a498a14ab1696fe4d6",
        "0820b127f98d0a889a6b703485f075fc85fa6aab6ea2524a0f5fd0e3c9b7cc8c"),
}


def check_publication_rows(first, second):
    a, b = first.splitlines(keepends=True), second.splitlines(keepends=True)
    require(len(a)==len(b)==173 and a[2:]==b[2:] and a[0]!=b[0] and a[1]!=b[1],
            "Changed shader inventory or missing new publication receipt")


def assert_host_only_transition(before, after):
    """Only the EXE can change among runtime files. Two proof headers have their own pins."""
    require(type(before) is dict and type(after) is dict and len(before) == 353 and before.keys() == after.keys(),
            "Changed recovery archive layout")
    exe = scene.EXE.relative_to(scene.BUILD).as_posix()
    require(exe in before, "Missing gallery executable")
    changes = {key for key,pin in before.items() if checksum(pin,key) != checksum(after[key],key)}
    if set(RECOVERY_RECEIPTS) & before.keys():
        require(changes == {exe,*RECOVERY_RECEIPTS}, "Wrong recovery file or transaction set")
        for relative,expected in RECOVERY_RECEIPTS.items():
            require((before[relative],after[relative])==expected, "Unexpected compiler transaction")
    else:
        require(changes == {exe}, "Only the gallery executable can change during recovery")
    return exe


def archive(prefix, output):
    root = output.absolute().parent
    require(root == scene.ROOT / "build/RVXBatch01" / (prefix + "-inputs") and output.name == "index.json",
            "Use a new run-specific evidence directory")
    require(re.fullmatch("[A-Za-z0-9-]+", prefix) and not root.exists(), "Archive already exists")
    recovery_before = None
    if prefix == "gallery56d":
        ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
        prior_label = "gallery56c-input-archive"
        prior_root = replay_root("gallery56c", prior_label, ledger)
        prior_index = prior_root/"index.json"
        prior_pin = scene.history.registered_hash(prior_index,ledger,prior_label)
        recovery_before = parse(checked_bytes(prior_index,prior_pin))["files"]
        live = {path.relative_to(scene.BUILD).as_posix():digest(checked_bytes(path)) for path in inputs(scene.BUILD)}
        assert_host_only_transition(recovery_before,live)
    root.mkdir()
    inventory = {}
    for original in inputs(scene.BUILD):
        relative = original.relative_to(scene.BUILD)
        target = root / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        raw = checked_bytes(original)
        with target.open("xb") as stream:
            stream.write(raw)
        pin = digest(raw)
        checked_bytes(target, pin)
        inventory[relative.as_posix()] = pin
    if recovery_before is not None:
        assert_host_only_transition(recovery_before,inventory)
        require(inventory == live, "Live recovery inputs changed during archiving")
    write = dict(schema="RVX.SceneTransportCostInputs.v1", prefix=prefix, files=inventory,
                 scope="Executable, shader fixture, asset catalogs and sample manifests. No model or texture copies.")
    matrix.write_output(output, write)
    print(len(inventory), "archived inputs")


def replay_root(prefix, label, ledger):
    if not label:
        return scene.BUILD
    folder = scene.ROOT / "build/RVXBatch01" / (prefix + "-inputs")
    path = folder / "index.json"
    pin = scene.history.registered_hash(path, ledger, label)
    recorded = parse(checked_bytes(path, pin))
    expect(recorded, schema="RVX.SceneTransportCostInputs.v1", prefix=prefix)
    actual = {f.relative_to(folder).as_posix():digest(checked_bytes(f)) for f in inputs(folder)}
    require(recorded["files"] == actual, "Changed archived timing inputs")
    return folder


def collect(prefix, replay=None):
    require(re.fullmatch("[A-Za-z0-9-]+", prefix), "Invalid cost prefix")
    ledger = parse(checked_bytes(scene.ROOT / "feature_list.json"))
    material = replay_root(prefix, replay, ledger)
    def source_file(path):
        return material / path.relative_to(scene.BUILD)
    executable = digest(checked_bytes(source_file(scene.EXE))).upper()
    fixed, catalogs = {}, {}
    for name, package in matrix.PACKAGES.items():
        root = scene.EXE.parent / "Assets" / package
        catalog, manifest = root / "catalog.json", root / "renderverse-samples.json"
        source = checked_bytes(source_file(manifest))
        fixed[name] = matrix.read_fixed_time(parse(source), name)
        catalogs[name] = dict(root=str(root), path=str(catalog), manifest=str(manifest),
                              sha256=digest(checked_bytes(source_file(catalog))).upper(), manifestSha256=digest(source).upper())
    records, intervals, registered, shaders, bindings = [], [], {}, {}, {}
    commit = None
    for api in scene.APIS:
        shader = scene.BUILD / "Tests/Fixtures/Gfx25CandidateShaders" / scene.history.BACKENDS[api]
        for motion in (False, True):
            tag = f"{prefix}-perf-{'motion' if motion else 'static'}-{api}"
            folder = scene.BUILD / "ShowcasePerformance" / tag
            summary, registered[tag] = pin_summary(ledger, folder / "summary.json", tag)
            matrix.validate_perf(summary, api, motion)
            matrix.check_inventory(folder, False, api)
            commit = commit or summary["sourceCommit"]
            entries = summary["shaderHashes"][api]
            inventory = digest(json.dumps(entries, separators=(",", ":")).encode())
            expect(summary, sourceCommit=commit, executableSha256=executable, catalogs=catalogs,
                   shaderInventoryHashes={api: inventory.upper()})
            proof = scene.history.check_shaders(dict(shaders=entries, cookedShaderRoot=str(source_file(shader)),
                                                     shaderFixtureSha256=summary["shaderFixtureSha256"][api]),
                                                source_file(shader), dict(inventorySha256=inventory), False)
            require(shaders.setdefault(api, proof) == proof, "Shader fixture changed")
            for run in summary["runs"]:
                records.append(record(folder, summary, run, motion, shader, fixed[run["scene"]], bindings, intervals))
    matrix.validate_intervals(intervals)
    return dict(schema="RVX.SceneTransportCost.v1", sourceCommit=commit, executableSha256=executable,
                prefix=prefix, evidenceComplete=True, performanceQualification=False, visualApproval=False,
                shaderFixtureSha256=shaders, catalogs=catalogs, fixedTime=fixed,
                engineBuild=bindings["engineBuild"], devices={api:bindings[api] for api in scene.APIS},
                summarySha256=registered, warmup=60, intervalsPerRound=300, totalIntervals=300*len(records),
                diagnosticReadbackBytesPerFrame=128, groups=group_summary(records), **matrix.budgets(records),
                rounds=records, scope="Full density, native 2560x1440, 1 spp, conventional Direct meshes. "
                                     "No image capture. Per-frame diagnostic copy, explicit final wait. "
                                     "GI counters and feature execution describe only the last measured presentation. "
                                     "DX12 deadlines are mandatory for final qualification. Vulkan is informational.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--output", type=Path, required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--archive", action="store_true")
    mode.add_argument("--replay", metavar="ARCHIVE_VERIFICATION_ID")
    args = parser.parse_args()
    if args.archive:
        archive(args.prefix, args.output)
        raise SystemExit(0)
    result = collect(args.prefix, args.replay)
    matrix.write_output(args.output, result)
    for key, data in result["budgetByBackend"].items():
        print(key, data["role"], len(data["budgetMisses"]), "of", data["rounds"], "missed")

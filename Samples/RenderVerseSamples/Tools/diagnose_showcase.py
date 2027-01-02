"""Inspect independent CPU setup and Graphics-only pass traces for one matched showcase."""

import argparse
from collections import defaultdict
import hashlib
import json
import ntpath
from pathlib import Path
import statistics

import summarize_render_setup as setup
import summarize_showcase_gpu as gpu
from showcase_asset_identity import asset_location
from summarize_showcase_gpu import require, uint


CPU_PHASES = ("accepted", "frameApply", "frameBeginAcquire", "visibility", "prepare", "policy",
              "graphBuild", "graphCompile", "graphRecord", "submit", "present")
HANDOFF = ("publishToAcquire", "acquireToConsume")
HOST = ("engineTick", "extractionWithinTick", "frameWait", "sampleUpdate", "toMeasurement")
LANE = ("directOpaqueDraws", "indirectOpaqueBatches", "indirectSourcePackets")
DRAWS = ("visibleObjects", "directionalShadowDraws", "localShadowDraws")
DIAG_LANE = ("gpuDrivenOpaqueDirectDrawCount", "gpuDrivenOpaqueIndirectBatchCount",
             "gpuDrivenOpaqueSubmittedSourcePacketCount")
NOTICE = ("Separate runs, queue schedules and measurement windows. CPU timings include nested scopes. "
          "The Graphics-only probe measures GPU command intervals. No cross-run arithmetic or budget verdict.")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def parse(data):
    return json.loads(data.decode("utf-8-sig"), object_pairs_hook=gpu.unique_object,
                      parse_constant=gpu.reject_constant)


def checksum(value, label):
    require(isinstance(value, str), f"Missing {label}")
    gpu.sha256(value.lower(), label)
    return value.lower()


def same_path(a, b):
    # These are recorded Windows paths. The study may have been moved to another host.
    return bool(a and b) and ntpath.normcase(ntpath.normpath(a)) == ntpath.normcase(ntpath.normpath(b))


def option(args, key):
    require(args.count(key) == 1 and args.index(key) + 1 < len(args), f"Missing or repeated {key}")
    return args[args.index(key) + 1]


def gpu_ready_limits(args, summary, readiness):
    # Older captures did not persist a summary field. Derive their actual
    # bounds from the hashed launch, or keep unrecorded limits distinct.
    if "--ready-max-frames" not in args and "--ready-timeout-ms" not in args:
        require("readyLimits" not in summary and
                not any(k in readiness for k in ("maximumFrames", "timeoutMs")),
                "Missing readiness launch arguments")
        return None
    maximum = option(args, "--ready-max-frames")
    timeout = option(args, "--ready-timeout-ms")
    require(all(type(x) is str and x.isascii() and x.isdecimal() and len(x) <= 7
                for x in (maximum, timeout)), "Invalid readiness arguments")
    limits = dict(maxFrames=int(maximum), timeoutMs=int(timeout))
    require(512 <= limits["maxFrames"] <= 10000 and
            30000 <= limits["timeoutMs"] <= 3600000, "Out-of-range readiness limits")
    require(readiness.get("waitRequested") is True and
            type(readiness.get("maximumFrames")) is int and
            type(readiness.get("timeoutMs")) is int and
            readiness["maximumFrames"] == limits["maxFrames"] and
            readiness["timeoutMs"] == limits["timeoutMs"],
            "Effective GPU readiness differs from launch")
    if "readyLimits" in summary:
        recorded = summary["readyLimits"]
        require(type(recorded) is dict and all(type(x) is int for x in recorded.values())
                and recorded == limits, "GPU readiness summary differs from launch")
    return limits


def lane(row, tier):
    require(row["selectedTier"] == row["executedTier"] == tier and row["tierFallbackReason"] == "None",
            "Mixed submission tiers or fallback")
    direct, batches, packets = (uint(row, key, 32) for key in LANE)
    require((tier == "Direct" and direct and batches == packets == 0) or
            (tier in ("GPUResidentScene", "IndirectGrouped") and not direct and 0 < batches <= packets),
            "Invalid opaque lane counts")
    return direct, batches, packets


def study(root, cpu, *, motion=False):
    require(cpu or not motion, "GPU pass attribution requires a fixed camera")
    root = root.resolve(strict=True)
    hashes = {}

    def read(directory, name, expected=None):
        path = directory / name
        require(path.resolve(strict=True) == path and path.is_file(), f"Unsafe artifact {path}")
        raw = path.read_bytes()
        hashes[name] = digest(raw)
        if expected is not None:
            require(hashes[name] == checksum(run[expected], expected), f"{name} SHA-256 mismatch")
        return raw

    summary = parse(read(root, "summary.json"))
    schema = "RVX.ShowcasePerformance" if cpu else "RVX.ShowcaseGpuPassStudy"
    require(summary["schema"] == schema and uint(summary, "schemaVersion") == 1 and
            summary["runId"] == root.name and summary["traceSetup"] is cpu and
            summary["passed"] is True and summary["errors"] == [] and summary["configuration"] == "Release",
            f"Expected a successful {schema} trace in {root}")
    require(len(summary["runs"]) == 1 and uint(summary, "pairs") == 1,
            "Supply exactly one scene, backend and run per study")
    require(summary["motion"] is motion and summary.get("prepareAhead", False) is motion and
            summary["extent"] == [2560, 1440] and
            uint(summary, "warmupFrames") == gpu.WARMUP and uint(summary, "measuredFrames") == gpu.MEASURED,
            "Expected the requested 2560x1440 camera mode with 60 warmup and 300 measured frames")
    run = summary["runs"][0]
    scene, backend, tier = run["scene"], run["backend"], run["executedTier"]
    directory = root / run["artifacts"]
    require(directory.name == run["artifacts"] == f"{scene}-pair-1-{backend}" and
            directory.resolve(strict=True).parent == root and directory.resolve() == directory,
            "Invalid artifact directory")
    run_id = f"{root.name}-{directory.name}"
    launch = parse(read(directory, "launch.json", "launchSha256"))
    report = parse(read(directory, "sample.json", "reportSha256"))
    env, args = launch["environment"], launch["arguments"]
    require(launch["timedOut"] is False and uint(launch, "exitCode") == 0 and
            env["RVX_VALIDATION_RUN_ID"] == report["validationRunId"] == run_id and
            env["RVX_VALIDATION_PRESET"] == summary["preset"] and
            env["RVX_VALIDATION_SOURCE_COMMIT"] == summary["sourceCommit"] and
            launch["traceSetup"] is cpu and env["RVX_SHOWCASE_SETUP_TIMING"] == ("1" if cpu else "0"),
            f"Launch provenance mismatch for {run_id}")
    view, profile = summary["view"], summary["showcaseProfile"]
    path, pipeline = summary["renderPath"], summary["pipeline"]
    require(run["camera"] == launch["camera"] == summary["cameras"][scene] ==
            {"view": view, "mode": "showcase-tour" if motion else "static", "showcaseTour": motion} and
            summary["backends"] == [backend] and scene == launch["scene"] == report["sampleName"] and
            backend == launch["backend"] == report["backend"] == report["requestedBackend"] and
            path == run["renderPath"] == launch["renderPath"] == report["actualRenderPath"] ==
            report["requestedRenderPath"] and run["pipeline"] == launch["pipeline"] == pipeline and
            profile == launch["showcaseProfile"] == report["showcaseProfile"] and
            run["measuredTickRange"] == launch["measuredTickRange"], "Study, launch and sample disagree")
    require(report["schemaId"] == "RVX.SampleReport" and report["pass"] is True and
            report["readiness"]["ready"] is True and report["fallbackReasons"] == [] and
            report["quality"] == "high" and [report["width"], report["height"]] == summary["extent"] and
            report.get("showcaseTour", False) is motion, "Sample is incomplete or used fallback")
    if motion:
        require((scene, backend, path, pipeline, profile) ==
                ("bistro-showcase", "dx12", "direct", "deferred", "realtime") and
                env.get("RVX_SHOWCASE_PREPARE_AHEAD") == "1" and summary["deferredInstancing"] is False,
                "Unverified motion preparation policy")
    for key, value in (("sample", scene), ("backend", backend), ("pipeline", pipeline), ("view", view),
                       ("quality", "high"), ("showcase-profile", profile), ("render-path", path),
                       ("width", "2560"), ("height", "1440"), ("cooked-shader-root", launch["shaderRoot"])):
        require(option(args, "--" + key) == value, f"Launch argument mismatch: {key}")
    require(args.count("--showcase-tour") == int(motion) and "--no-validation" in args and
            "--validation" not in args and
            ("--deferred-instancing" in args) is summary["deferredInstancing"], "Mismatched launch mode")
    runtime = report["runtimeComposition"]
    catalog = summary["catalogs"][scene]
    require(runtime["runtimeOnlyComposition"] is True and runtime["qualifiedCookedShaderProvider"] is True and
            runtime["cookedResourcePolicy"] is True and runtime["sourceShaderFallbackEnabled"] is False and
            same_path(runtime["cookedShaderRoot"], launch["shaderRoot"]) and
            same_path(runtime["cookedResourceRoot"], catalog["root"]) and
            same_path(report["catalogPath"], catalog["path"]), "Unconfirmed cooked inputs")
    inventory = summary["shaderHashes"][backend]
    require(inventory and len({entry["path"] for entry in inventory}) == len(inventory),
            "Empty or duplicate shader inventory")
    for entry in inventory:
        checksum(entry["sha256"], "shader")
    inventory_hash = digest(json.dumps(inventory, ensure_ascii=False, separators=(",", ":")).encode())
    require(inventory_hash == summary["shaderInventoryHashes"][backend].lower() ==
            launch["shaderInventorySha256"].lower(), "Shader inventory mismatch")
    exe = checksum(launch["executableSha256"], "executable")
    manifest = checksum(launch["manifestSha256"], "manifest")
    catalog_hash = checksum(launch["catalogSha256"], "catalog")
    require(exe == summary["executableSha256"].lower() and manifest == catalog["manifestSha256"].lower()
            and catalog_hash == catalog["sha256"].lower(), "Executable or asset hash mismatch")
    diag = report["renderDiagnostics"]
    require(diag["opaqueExecutionCompleted"] is True, "Incomplete opaque submission")
    final_lane = dict(zip(LANE, (diag[k] for k in DIAG_LANE)),
                      selectedTier=diag["renderPolicySelectedTier"], executedTier=diag["renderPolicyExecutedTier"],
                      tierFallbackReason=diag["renderPolicyTierFallbackReason"])
    final_counts = lane(final_lane, tier)
    require(path == ("direct" if tier == "Direct" else "gpu-driven"), "Wrong submission tier")
    identity = dict(scene=scene, backend=backend, device=run["device"], view=view, pipeline=pipeline,
                    renderPath=path, executedTier=tier, extent=summary["extent"], quality="high",
                    showcaseProfile=profile, sourceCommit=summary["sourceCommit"], preset=summary["preset"],
                    executableSha256=exe, manifestSha256=manifest, catalogSha256=catalog_hash,
                    assetLocation=asset_location(report, catalog["path"], declared_root=catalog["root"],
                                                 manifest=catalog.get("manifest")),
                    shaderInventorySha256=inventory_hash, deferredInstancing=summary["deferredInstancing"],
                    borderlessWindow="--borderless-window" in args)
    info = dict(runId=run_id, measuredTickRange=run["measuredTickRange"], warmupFrames=gpu.WARMUP,
                measuredFrames=gpu.MEASURED, sha256=hashes)
    if not cpu:
        info["readyLimits"] = gpu_ready_limits(args, summary, report["readiness"])
    if cpu:
        raw = parse(read(directory, "frames.json", "frameSeriesSha256"))
        assessment = parse(read(directory, "assessment.json", "assessmentSha256"))
        require(report["assessment"]["pass"] is True and assessment["schema"] == "RVX.FrameworkAssessmentReport"
                and assessment["schemaVersion"] == 2 and assessment["blocked"] is False, "CPU assessment failed")
        fp = assessment["metadata"]["fingerprint"]
        tokens = fp["renderConfiguration"].split("|")
        require(fp["sampleId"] == scene and fp["backend"] == backend and fp["device"] == run["device"] and
                tokens[:4] == [pipeline, path, "high", "2560x1440"] and
                {f"view={view}", "validation=off", "assessment-profile=benchmark",
                 f"sample-manifest-sha256={manifest}"}.issubset(tokens) and
                ("deferred-instancing=on" in tokens) is summary["deferredInstancing"], "CPU fingerprint mismatch")
        require(raw["view"] == view and raw["runId"] == run_id and raw["sample"] == scene and
                raw["warmupFrames"] == gpu.WARMUP and len(raw["rows"]) == gpu.MEASURED and
                summary["measuredTickRange"] == info["measuredTickRange"] == [61, 360] and
                option(args, "--frames") == "300" and "--benchmark-frame-series" in args,
                "Wrong CPU measurement window")
        require(all(row.get("preparedAhead", False) is motion for row in raw["rows"]),
                "Frame preparation mode does not match the launch")
        if motion:
            # Ordered per-tick work is part of the comparison. Aggregates can
            # hide reordered visibility changes across a camera sequence.
            work = [(row["tick"], row["work"], row["submission"]) for row in raw["rows"]]
            identity["motionWorkSha256"] = digest(json.dumps(work, sort_keys=True, allow_nan=False).encode())
        info.update(cpu_metrics(raw, identity, report))
        if info["lastSourceFrameSequence"] == report["presentedFrameSequence"]:
            require(tuple(raw["rows"][-1]["submission"][k] for k in LANE) == final_counts,
                    "Final CPU submission disagrees with the sample report")
        trace = setup.summarize_study(root)["runs"][0]
        require(trace["frameSeriesSha256"].lower() == hashes["frames.json"] and
                digest((root / "summary.json").read_bytes()) == hashes["summary.json"], "CPU study changed")
        info["scopes"] = {scope: trace[scope] for scope in ("phase", "feature", "pass", "record")}
        return identity, info, tokens

    raw = read(directory, "gpu-passes.json", "passReportSha256")
    timing = gpu.summarize(raw)
    saved = parse(read(directory, "gpu-summary.json", "passSummarySha256"))
    require(saved == timing, "GPU summary differs from raw timestamps")
    require(summary["diagnosticOnly"] is True and summary["queueMode"] == "GraphicsOnly" and
            run["runId"] == timing["runId"] == run_id and timing["sample"] == scene and
            run["device"] == timing["adapterName"] + "|" + timing["driverVersion"] and
            all(timing[k] == identity[k] for k in ("view", "backend", "pipeline", "renderPath", "executedTier",
                                                  "showcaseProfile", "preset", "sourceCommit", "manifestSha256")),
            "Graphics-only trace identity mismatch")
    tick = timing["startTick"]
    require(info["measuredTickRange"] == [tick + 61, tick + 360] and
            option(args, "--capture-tick") == option(args, "--frames") == str(tick) and
            "--showcase-gpu-pass-report" in args and
            timing["lastSourceFrameSequence"] == report["presentedFrameSequence"], "Wrong GPU window")
    last = parse(raw)["frames"][-1]
    require(tuple(last[k] for k in LANE) == final_counts, "GPU report disagrees with the final draw lane")
    info.update({k: timing[k] for k in ("queueMode", "scope", "firstSourceFrameSequence", "lastSourceFrameSequence",
                                       "terminal", "graph", "perFrameTotalsByName", "passes", "work",
                                       "capabilityHash", "osBuild", "passSchemaHash")})
    return identity, info, timing


def cpu_metrics(series, identity, report):
    rows = series["rows"]
    require(series["presentIntervalClock"] == "render-steady-clock-present-return" and
            uint(series, "surfaceGeneration", minimum=1) and
            rows[-1]["sourceFrameSequence"] <= report["presentedFrameSequence"], "Unbound CPU frame series")
    work = defaultdict(list)
    traced_handoff = "handoffNs" in rows[0]
    previous_completion = 0
    for i, row in enumerate(rows):
        source = uint(row, "sourceFrameSequence", minimum=1)
        require(uint(row, "tick") == 61 + i and source == rows[0]["sourceFrameSequence"] + i and
                uint(row["graphSetup"], "sequence") == source, f"Wrong CPU identity at row {i}")
        for key in HOST:
            uint(row["hostNs"], key)
        # Historical reports predate the handoff trace. Never fill gaps with zeroes.
        require(("handoffNs" in row) == traced_handoff, f"Partial handoff trace at row {i}")
        if traced_handoff:
            require(isinstance(row["handoffNs"], dict), f"Invalid handoff trace at row {i}")
            for key in HANDOFF:
                uint(row["handoffNs"], key)
        for key in CPU_PHASES:
            uint(row["cpuNs"], key)
        require(uint(row, "presentIntervalNs", minimum=1) and row["cpuNs"]["accepted"] > 0 and
                row["hostNs"]["engineTick"] > 0, f"Missing CPU measurement at row {i}")
        for event in row["graphSetup"]["events"]:
            require(event["scope"] in ("phase", "feature", "pass", "record"), "Unknown setup scope")
        clock = row["gpu"]
        freq, bits = uint(clock, "timestampFrequency", minimum=1), uint(clock, "timestampValidBits", 8, 1)
        completion = uint(clock, "completionValue", minimum=1)
        ticks = uint(clock, "elapsedTimestampTicks", minimum=1)
        require(bits <= 64 and completion > previous_completion and
                (freq, bits) == (rows[0]["gpu"]["timestampFrequency"], rows[0]["gpu"]["timestampValidBits"]) and
                ticks == (uint(clock, "endTimestamp") - uint(clock, "startTimestamp")) % (1 << bits),
                "Inconsistent frame-series timestamp evidence")
        gpu.milliseconds(clock, "terminalCriticalPathMs", ticks, freq)
        previous_completion = completion
        direct, batches, _ = lane(row["submission"], identity["executedTier"])
        for key in LANE:
            work[key].append(row["submission"][key])
        for key in (*DRAWS, "gpuSceneAllocationBytes", "gpuSceneUploadBytes"):
            work[key].append(uint(row["work"], key))
        known = row["work"]["opaqueDraws"]
        if known is not None:
            work["opaqueDraws"].append(uint(row["work"], "opaqueDraws", minimum=1))
        require(known == direct if direct else known is None or known <= batches, "Opaque draw count mismatch")
        if identity["deferredInstancing"]:
            batch = row["deferredInstancing"]
            require(batch["requested"] is True and batch["preflightSucceeded"] is True and
                    batch["frameSequence"] == source and batch["fallbackBatches"] == 0 and
                    batch["plannedBatches"] == batch["batches"] > 0 and
                    0 < batch["draws"] < batch["instances"] == batch["executedPackets"] ==
                    batch["plannedPackets"], "Incomplete deferred instancing")

    def metrics(section, keys):
        return {key: gpu.distribution([row[section][key] / 1e6 for row in rows]) for key in keys}

    counts = {k: dict(samples=len(v), min=min(v), mean=statistics.fmean(v), max=max(v)) for k, v in work.items()}
    counts.setdefault("opaqueDraws", None)
    return dict(scope="Normal scheduling. Wait and acquire may block. Extraction is inside engineTick. "
                      "Setup scopes are inclusive and absent frames contribute zero.",
                firstSourceFrameSequence=rows[0]["sourceFrameSequence"],
                lastSourceFrameSequence=rows[-1]["sourceFrameSequence"],
                mainThread=metrics("hostNs", HOST), renderThread=metrics("cpuNs", CPU_PHASES),
                handoff=metrics("handoffNs", HANDOFF) if traced_handoff else None,
                presentInterval=gpu.distribution([r["presentIntervalNs"] / 1e6 for r in rows]),
                work=counts)


def checks(cpu, probe):
    """Tie each proposed measurement to an observed cost in its own trace."""
    result = []

    def add(scope, name, mean, p95, experiment):
        result.append(dict(scope=scope, name=name, meanMs=mean, p95Ms=p95, experiment=experiment))

    scopes = cpu["scopes"]
    for prefix, action in (
        ("Bindings", "Count constant-buffer maps and descriptor creations per visible draw. "
                     "Compare binding reuse with identical material generations and draw order."),
        ("Policy.", "Time partition validation and instance planning separately. Verify packet coverage and tier."),
    ):
        event = next((e for e in scopes["phase"] if prefix in e["name"] and e["inclusiveMs"]["mean"] > 0), None)
        if event:
            add("cpu.phase", event["name"], event["inclusiveMs"]["mean"], event["inclusiveMs"]["p95"], action)
    if scopes["record"]:
        event = scopes["record"][0]
        add("cpu.record", event["name"], event["inclusiveMs"]["mean"], event["inclusiveMs"]["p95"],
            "Inspect this pass's resource creation counters and recording calls. Repeat with the same submission tier.")
    host = cpu["mainThread"]
    if host["engineTick"]["meanMs"] > 0:
        add("cpu.host", "engineTick", host["engineTick"]["meanMs"], host["engineTick"]["p95Ms"],
            "Time World tick, snapshot projection, extraction and publication separately, including temporary teardown.")
    if host["frameWait"]["meanMs"] > host["engineTick"]["meanMs"]:
        add("cpu.host", "frameWait", host["frameWait"]["meanMs"], host["frameWait"]["p95Ms"],
            "Correlate normal-run acquisition, queue fences and present intervals by source frame. "
            "Check backpressure before attributing wall time to CPU computation.")
    seen = set()
    for item in probe["perFrameTotalsByName"][:8]:
        name = item["passName"]
        for key, action in (
            ("SSR", "Split Hi-Z trace and IBL resolve. Compare hit coverage and reflection edges at fixed resolution."),
            ("GTAO", "Check horizon samples and denoising separately. Verify contact shadows and temporal stability."),
            ("Shadow", "Compare cascade and local-page caster counts, atlas occupancy and shadow-edge parity."),
            ("GBuffer", "Inspect overdraw and masked coverage at the same view. Check depth and material parity."),
            ("Volumetric", "Track froxel grid size, history acceptance and composite cost at the same fog density."),
        ):
            if key in name and key not in seen and item["meanMs"] > 0:
                add("gpu.graphicsOnly", name, item["meanMs"], item["p95Ms"], action)
                seen.add(key)
                break
    if not seen:
        item = probe["perFrameTotalsByName"][0]
        add("gpu.graphicsOnly", item["passName"], item["meanMs"], item["p95Ms"],
            "Inspect execution indices and repeated calls for this pass. Verify matching output and work counts.")
    return result


def diagnose(cpu_root, gpu_root):
    cpu_id, cpu, tokens = study(cpu_root, True)
    gpu_id, probe, timing = study(gpu_root, False)
    mismatches = [key for key in cpu_id if cpu_id[key] != gpu_id[key]]
    require(not mismatches, "Incompatible CPU/GPU study identities: " + ", ".join(mismatches))
    require(f"fixed-time={timing['fixedNumerator']}/{timing['fixedDenominator']}" in tokens and
            f"deterministic-seed={timing['seed']}" in tokens, "Fixed time or seed mismatch")
    cpu_id.update({k: timing[k] for k in ("seed", "fixedNumerator", "fixedDenominator")})
    return dict(schema="RVX.ShowcaseDiagnosis", schemaVersion=1, diagnosticOnly=True, scope=NOTICE,
                identity=cpu_id, cpu=cpu, gpu=probe, checks=checks(cpu, probe))


def describe(result):
    identity, cpu, probe = result["identity"], result["cpu"], result["gpu"]
    print(f"{identity['scene']} / {identity['view']} / {identity['backend']} / {identity['executedTier']}")
    print(NOTICE)
    for name, part in (("CPU", cpu), ("GPU GraphicsOnly", probe)):
        print(f"{name} {part['runId']} | ticks {part['measuredTickRange']} | {part['measuredFrames']} samples")
        print("  Mean work: " + ", ".join(f"{key}={part['work'][key]['mean']:.1f}"
                                         for key in (*LANE, *DRAWS)))
    print("Mean / P95 (ms)")
    for label, metrics in (("Host", cpu["mainThread"]), ("Handoff", cpu.get("handoff") or {}),
                           ("Render", cpu["renderThread"])):
        for name, timing in sorted(metrics.items(), key=lambda pair: -pair[1]["meanMs"]):
            print(f"  {label} {name}: {timing['meanMs']:.3f} / {timing['p95Ms']:.3f}")
    for scope in ("phase", "record"):
        for event in cpu["scopes"][scope][:5]:
            cost = event["inclusiveMs"]
            print(f"  CPU {scope} {event['name']}: {cost['mean']:.3f} / {cost['p95']:.3f}"
                  f" ({event['framesPresent']} frames)")
    for name in ("terminal", "graph"):
        print(f"  GPU {name}: {probe[name]['meanMs']:.3f} / {probe[name]['p95Ms']:.3f}")
    for item in probe["perFrameTotalsByName"][:8]:
        print(f"  GPU {item['passName']} x{item['executionsPerFrame']}: {item['meanMs']:.3f} / {item['p95Ms']:.3f}")
    for item in result["checks"]:
        print(f"  Check {item['scope']} {item['name']} ({item['meanMs']:.3f} / {item['p95Ms']:.3f} ms)"
              f"  {item['experiment']}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("cpu", "gpu", "output"):
        parser.add_argument("--" + key, required=True, type=Path)
    args = parser.parse_args(argv)
    try:
        result = diagnose(args.cpu, args.gpu)
        contents = json.dumps(result, indent=2, ensure_ascii=False, allow_nan=False) + "\n"
        with args.output.open("x", encoding="utf-8", newline="\n") as stream:
            stream.write(contents)
        describe(result)
    except (ValueError, OSError, KeyError, TypeError, AttributeError, IndexError, OverflowError) as exc:
        parser.exit(1, f"Invalid showcase study or destination: {exc}\n")


if __name__ == "__main__":
    main()

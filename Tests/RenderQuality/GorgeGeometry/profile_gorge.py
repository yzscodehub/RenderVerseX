"""Measure guarded Direct Gorge frames using the SampleRunner timing reports."""

import argparse
import csv
import json
import os
from pathlib import Path
import re
import subprocess
import sys

import run_gorge as gorge


sys.path.insert(0, str(gorge.ROOT / "Samples/RenderVerseSamples/Tools"))
import budget_frames as bench
import summarize_showcase_gpu as passes


START_TICK = gorge.TICKS[-1]
ADAPTER = "NVIDIA GeForce RTX 4070 Ti"
GUARD_FIELDS = ("sequence", "opaque", "wall", "control", "wallSlot", "controlSlot",
                "wallIndices", "controlIndices", "valid")
COUNTS = {"hero": (5, 10), "forest": (7, 14)}
ASSETS = gorge.ASSET_PINS
require = gorge.require


def read_guards(path):
    """Load exactly one well-formed guard row per recorded physical sequence."""
    guards = {}
    with path.open(encoding="utf-8", newline="") as stream:
        reader = csv.DictReader(stream, strict=True)
        require(reader.fieldnames == list(GUARD_FIELDS), "Invalid Gorge guard header")
        for line, row in enumerate(reader, start=2):
            require(set(row) == set(GUARD_FIELDS) and
                    all(isinstance(s, str) and re.fullmatch(r"[0-9]{1,20}", s) for s in row.values()),
                    f"Invalid Gorge guard row {line}")
            values = {name: int(s) for name, s in row.items()}
            sequence = values.pop("sequence")
            require(0 < sequence < 1 << 64 and sequence not in guards and values["valid"] in (0, 1) and
                    all(value < 1 << 64 for value in values.values()),
                    f"Invalid or duplicate Gorge guard identity at row {line}")
            guards[sequence] = values
    require(guards, "Missing Gorge guard rows")
    return guards


def bound_draw_count(view, omit_wall):
    require(view in COUNTS and type(omit_wall) is bool and (not omit_wall or view == "forest"),
            "Only Forest may omit a wall packet")
    return {"hero": 424, "forest": 425}[view] - int(omit_wall)


def check_bound_work(summary, kind, view, *, omit_wall=False):
    draw_count = bound_draw_count(view, omit_wall)
    expected = {"visibleObjects": draw_count, "directionalShadowDraws": {"hero": 1101, "forest": 1082}[view],
                "localShadowDraws": 0, "directOpaqueDraws" if kind == "passes" else "opaqueDraws": draw_count}
    require(all(summary["work"][name]["min"] == summary["work"][name]["max"] == value
                for name, value in expected.items()), "Unexpected Gorge bound profile visibility or shadow workload")


def check_guards(guards, sequences, draws, view, *, wall_count=460416, omit_wall=False):
    require(type(wall_count) is int and 0 < wall_count <= 460416 and wall_count % 3 == 0,
            "Unexpected wall index count")
    wall, control = COUNTS[view]
    if omit_wall:
        require(wall_count == 460416 and all(draw == bound_draw_count(view, omit_wall) for draw in draws),
                "Wrong Forest bound draw count or target index range")
        wall -= 1
    expected = dict(wall=wall, control=control, wallSlot=453, controlSlot=454,
                    wallIndices=wall_count * wall, controlIndices=60522 * control, valid=1)
    for sequence, opaque in zip(sequences, draws, strict=True):
        require(opaque > 0 and guards.get(sequence) == dict(expected, opaque=opaque),
                f"Missing or mismatched Gorge workload guard for measured frame {sequence}")
    return {**expected, "measuredRows": len(sequences), "totalRows": len(guards),
            "opaqueDraws": {"min": min(draws), "max": max(draws)}}


def check_passes(raw, source, run_id, view, presented):
    summary = passes.summarize(raw)
    expected = {"runId": run_id, "sample": gorge.SCENE_ID, "view": view, "backend": "dx12",
                "adapterName": ADAPTER, "pipeline": "deferred", "renderPath": "direct",
                "showcaseProfile": "realtime", "startTick": START_TICK, "seed": gorge.SEED,
                "fixedNumerator": 1, "fixedDenominator": 60, "sourceCommit": source, "preset": gorge.PRESET,
                "manifestSha256": ASSETS[gorge.MANIFEST], "lastSourceFrameSequence": presented}
    require(all(summary[key] == value for key, value in expected.items()),
            "The official Gorge GPU pass report differs from the launch or final presented frame")
    # The official validator already proved that these measured frames are contiguous.
    report = json.loads(raw)
    return summary, [f["sourceFrameSequence"] for f in report["frames"]], [f["directOpaqueDraws"] for f in report["frames"]]


def check_bench(document, run_id, view, presented, *, count=bench.FRAME_COUNT):
    require(type(count) is int and 0 < count <= 10000, "Invalid measurement length")
    expected = {"schema": "RVX.SampleBenchmarkFrameSeries", "runId": run_id,
                "sample": gorge.SCENE_ID, "view": view, "renderPath": "direct", "showcaseProfile": "realtime",
                "presentIntervalClock": bench.CLOCK}
    require(all(document.get(key) == value for key, value in expected.items()), "Invalid Gorge benchmark identity")
    for key, value in {"schemaVersion": 1, "warmupFrames": bench.WARMUP, "requestedMeasuredFrames": count,
                       "cpuSampleCount": count, "gpuSampleCount": count}.items():
        require(bench.uint(document, key) == value, f"Invalid Gorge benchmark {key}")
    surface = bench.uint(document, "surfaceGeneration", minimum=1)
    rows = document["rows"]
    require(isinstance(rows, list) and len(rows) == count, "Invalid Gorge benchmark row count")

    physical, timings, work, vram = [], [], [], []
    frequency, previous_end, previous_completion = None, None, 0
    cpu = {phase: [] for phase in bench.CPU_PHASES}
    for tick, row in enumerate(rows, start=bench.WARMUP + 1):
        sequence = bench.uint(row, "sourceFrameSequence", minimum=1)
        require(bench.uint(row, "tick") == tick and (not physical or sequence == physical[-1] + 1),
                f"Discontinuous Gorge benchmark frame at tick {tick}")
        require(not {"graphSetup", "hostNs", "handoffNs", "preparedAhead"}.intersection(row),
                "A setup trace or prepared-ahead sample entered the regular Gorge benchmark")
        phases = bench.mapping(row, "cpuNs")
        for name, values in cpu.items():
            values.append(bench.uint(phases, name, minimum=int(name == "accepted")) / 1.e6)
        completion, hz, start, end, gpu_ms = bench.gpu_timing(row)
        require(completion > previous_completion and (frequency is None or frequency == hz) and
                (previous_end is None or (start - previous_end) % bench.CLOCK_MODULUS < bench.CLOCK_MODULUS // 2),
                f"Gorge benchmark lost the GPU timeline at tick {tick}")
        frequency, previous_end, previous_completion = hz, end, completion
        physical.append(sequence)
        work.append(bench.scene_work(row))
        mem = bench.memory_sample(row, sequence, tick)
        if mem:
            mem.pop("motionTick")
            vram.append(mem)
        timings.append((bench.uint(row, "presentIntervalNs", minimum=1), gpu_ms))
    require(physical[-1] == presented and len(vram) > 0 and len(vram) == sum(
                seq % bench.MEMORY_PERIOD == 0 for seq in physical),
            "Gorge benchmark measurements did not reach the final presented frame or lack VRAM evidence")
    stride, remainder = divmod(work[0]["packetReferenceBytes"], work[0]["packetReferenceCount"])
    require(stride > 0 and remainder == 0 and
            all(row["packetReferenceBytes"] == stride * row["packetReferenceCount"] for row in work),
            "The Gorge benchmark packet-reference stride does not match its work counters")
    intervals = [present for present, _ in timings]
    summary = {
        "queueScope": "normal", "surfaceGeneration": surface, "timestampFrequency": frequency,
        "presentReturnIntervalMs": bench.timing_summary([value / 1.e6 for value in intervals]),
        "meanFps": len(intervals) * 1.e9 / sum(intervals),
        "presentFramesAbove16_67Ms": sum(value > bench.PRESENT_BUDGET_NS for value in intervals),
        "cpuAcceptedMs": bench.timing_summary(cpu["accepted"]),
        "cpuPhaseMs": {name: bench.timing_summary(values) for name, values in cpu.items()},
        "gpuTerminalCriticalPathMs": bench.timing_summary([gpu for _, gpu in timings]),
        "deviceLocalMemory": {"samples": vram, "peakObservedUsageBytes": max(row["usageBytes"] for row in vram)},
        "work": {name: {"min": min(row[name] for row in work), "max": max(row[name] for row in work)}
                 for name in bench.WORK_COUNTERS},
    }
    return summary, physical, [row["opaqueDraws"] for row in work]


def check_sample(directory, context, *, packed=False):
    report = gorge.read(directory / "sample.json")
    runtime, diag = report["runtimeComposition"], report["renderDiagnostics"]
    require(report["schemaId"] == "RVX.SampleReport" and report["pass"] is True and
            report["validationRunId"] == context["runId"] and report["fallbackReasons"] == [] and
            report["sampleName"] == gorge.SCENE_ID and report["showcaseProfile"] == "realtime" and
            report["requestedBackend"] == report["backend"] == "dx12" and
            report["requestedRenderPath"] == report["actualRenderPath"] == "direct" and
            [report["width"], report["height"], report["quality"]] == [2560, 1440, "high"] and
            report["assetLoaded"] is True and report["assetId"] == gorge.ASSET_ID and
            report["readiness"]["ready"] is True and report["readiness"]["waitRequested"] is True and
            Path(report["catalogPath"]) == gorge.CATALOG and Path(runtime["cookedResourceRoot"]) == gorge.PACKAGE and
            Path(runtime["cookedShaderRoot"]) == context["shaderRoot"] and runtime["runtimeOnlyComposition"] is True and
            runtime["qualifiedCookedShaderProvider"] is True and runtime["cookedResourcePolicy"] is True and
            runtime["sourceShaderFallbackEnabled"] is False,
            "The Gorge SampleReport did not confirm the requested native configuration")
    require(type(packed) is bool and diag["renderPolicyExecutedTier"] == "Direct" and
            diag["diffuseGIRequested"] is packed,
            "Unexpected render lane in the Gorge profiling run")
    if packed:
        require(context["kind"]=="bench" and diag["diffuseGICompleted"] and
                not diag["diffuseGIInvalidSamples"] and not diag.get("pointLightsEnabled") and
                not diag["litReflectionRays"] and 0<diag["diffuseGIHits"]<=diag["diffuseGIRays"]<=2560*1440*32 and
                0<diag["diffuseGIFrameSequence"]<=report["presentedFrameSequence"] and
                diag["diffuseGIHistoryCommitted"] and diag["diffuseGIHistorySampled"],
                "Missing completed environment GI or temporal evidence in the packed benchmark")
    if context["kind"] == "bench":
        assessment = gorge.read(directory / "assessment.json")
        fingerprint = assessment["metadata"]["fingerprint"]
        config = fingerprint["renderConfiguration"].split("|")
        require(report["assessment"]["pass"] is True and assessment["schema"] == "RVX.FrameworkAssessmentReport" and
                assessment["schemaVersion"] == 2 and assessment["blocked"] is False and
                fingerprint["sampleId"] == gorge.SCENE_ID and fingerprint["backend"] == "dx12" and
                fingerprint["platform"] == "windows-x64" and fingerprint["device"].startswith(ADAPTER + "|") and
                config[:4] == ["deferred", "direct", "high", "2560x1440"] and
                {"validation=off", "capture-tick=0", "fixed-time=1/60", f"view={context['view']}",
                 "assessment-profile=benchmark", f"sample-manifest-sha256={ASSETS[gorge.MANIFEST]}"}.issubset(config),
                "The Gorge benchmark assessment did not match the unvalidated launch")
    return bench.uint(report, "presentedFrameSequence", minimum=1)


def inputs(host, view, diagnostic):
    reference = gorge.read_reference()
    pins = {gorge.STOCK: gorge.digest(gorge.STOCK), **gorge.pinned_assets(view),
            **gorge.launcher_pins(Path(__file__).resolve(), Path(bench.__file__).resolve(),
                                  Path(passes.__file__).resolve())}
    exe = gorge.executable_for(host, pins)
    shader_root, shaders, changes = gorge.pinned_shaders(reference, diagnostic)
    pins.update(shaders)
    gorge.verify_pins(pins)
    return exe, shader_root, pins, changes


def arguments(directory, shader_root, kind, view):
    args = [str(gorge.STOCK), "--sample", gorge.SCENE_ID, "--backend", "dx12", "--cooked-shader-root", str(shader_root),
            "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", view,
            "--smoke", "--borderless-window", "--fixed-delta", "0.0166666666666667", "--wait-ready",
            "--ready-timeout-ms", "600000", "--ready-max-frames", "2400", "--width", "2560", "--height", "1440",
            "--report", str(directory / "sample.json"), "--no-validation", "--showcase-profile", "realtime"]
    if kind == "passes":
        return args + ["--frames", str(START_TICK), "--capture-tick", str(START_TICK),
                       "--showcase-gpu-pass-report", str(directory / "gpu-passes.json")]
    return args + ["--frames", str(bench.FRAME_COUNT), "--assessment-profile", "benchmark",
                   "--assessment-report", str(directory / "assessment.json"),
                   "--benchmark-frame-series", str(directory / "frames.json")]


def run_profile(tag, host, view, kind, diagnostic_shaders, *, order=None):
    require(__debug__ and os.name == "nt" and Path.cwd().resolve() == gorge.ROOT and
            gorge.HOME.resolve(strict=True) == gorge.HOME and
            all(re.fullmatch(gorge.NAME_PATTERN, key) for key in (tag, host)),
            "Use fresh local N0 tags at the Windows checkout root")
    directory = gorge.HOME / tag
    if directory.exists():
        raise FileExistsError(f"Preserving {directory}")
    exe, shader_root, pins, changes = inputs(host, view, diagnostic_shaders)
    commit = gorge.revision()
    run_id = f"n0-{tag}"
    settings = {"RVX_VALIDATION_PRESET": gorge.PRESET, "RVX_VALIDATION_SOURCE_COMMIT": commit,
                "RVX_VALIDATION_RUN_ID": run_id, "RVX_N0_MODE": "profile",
                "RVX_N0_OUTPUT": str(directory / "guards.csv")}
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(gorge.RELEASE), str(gorge.TREE / "vcpkg_installed/x64-windows/bin"), env["PATH"]])
    if order is not None:
        require(not changes, "Index comparison may not change pixel shading")
        order.configure(directory, settings, pins)
    argv = arguments(directory, shader_root, kind, view)
    directory.mkdir(exist_ok=False)
    gorge.write(directory / "launch.json", dict(args=argv, settings=settings, executable=str(exe),
                executableSha256=pins[exe], inputPins={str(path): sha for path, sha in pins.items()},
                kind=kind, view=view, changedPrograms=changes))
    with (directory / "stdout.log").open("xb") as out:
        subprocess.run(argv, executable=str(exe), cwd=gorge.RELEASE, env={**env, **settings},
                       stdout=out, stderr=subprocess.STDOUT, check=True, timeout=800)
    log = (directory / "stdout.log").read_text(encoding="utf-8")
    require(f"Selected GPU: {ADAPTER}" in log and "DX12 SwapChain created: 2560x1440" in log and
            not re.search(r"\[(?:RHI|CORE|RENDER)\]\s+\[(?:error|critical)\]", log, re.IGNORECASE),
            "The Gorge profile lacks the expected native DX12 host evidence")
    presented = check_sample(directory, dict(runId=run_id, kind=kind, view=view, shaderRoot=shader_root))
    files = {"launch.json", "stdout.log", "sample.json", "guards.csv"}
    if kind == "passes":
        raw = (directory / "gpu-passes.json").read_bytes()
        summary, physical, draws = check_passes(raw, commit, run_id, view, presented)
        files.add("gpu-passes.json")
        first_tick = START_TICK + passes.WARMUP + 1
    else:
        summary, physical, draws = check_bench(gorge.read(directory / "frames.json"), run_id, view, presented)
        files.update(("assessment.json", "frames.json"))
        first_tick = bench.WARMUP + 1
    omit_wall = getattr(order, "omit_wall", False)
    if "RVX_N1_BOUNDS" in settings:
        check_bound_work(summary, kind, view, omit_wall=omit_wall)
    guard = check_guards(read_guards(directory / "guards.csv"), physical, draws, view,
                         wall_count=getattr(order, "wall_count", 460416), omit_wall=omit_wall)
    if order is not None:
        files.update(order.check(directory, view, physical))
    require({p.name for p in directory.iterdir() if p.is_file()} == files, "Unexpected Gorge profiling output")
    gorge.verify_pins(pins)
    require(gorge.revision() == commit, "The source revision changed during the Gorge profile")
    gorge.write(directory / "result.json", dict(schema="RVX.GorgeGeometry.Profile.v1", passed=True, kind=kind,
                view=view, runId=run_id, sourceCommit=commit, executableSha256=pins[exe], changedPrograms=changes,
                diagnosticShaders=diagnostic_shaders, timeline=dict(measuredTicks=[first_tick, first_tick + len(physical) - 1],
                    sourceFrameSequences=[physical[0], physical[-1]], measuredFrames=len(physical)), guard=guard,
                timing=summary, files={name: gorge.digest(directory / name) for name in sorted(files)}))
    print(f"{tag}: {len(physical)} guarded {kind} frames")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--view", choices=("hero", "forest"), required=True)
    parser.add_argument("--kind", choices=("passes", "bench"), required=True)
    parser.add_argument("--diagnostic-shaders", choices=("lite",))
    run_profile(**vars(parser.parse_args()))

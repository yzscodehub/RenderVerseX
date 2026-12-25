"""Capture a Northline image control or an exact, normal-queue 2K frame series."""

import argparse
import json
import math
import os
from pathlib import Path
import re
from struct import iter_unpack
import subprocess

from run import MOTION_CART_FILES, MOTION_LAYOUTS, PACKAGE, RELEASE, ROOT, SCENE, STOCK, TREE
from run import digest, read, write


HOME = ROOT / "build/G295"
FRAMES = 120
WARMUP = 60
PRESET = "win_x64_release"
SCENE_ID = "roadside-station"
SEEDS = (2603, 9457, 17389, 42131)
VARIANTS = ("off", "reference", "settled", "restore")
CATALOG = PACKAGE / "catalog.json"
MANIFEST = PACKAGE / "renderverse-samples.json"
ASSET_PINS = {
    CATALOG: "a61068df9d26e8ac448c4feddefdb113252b96a1f137a5f528acbc849eaa1d09",
    MANIFEST: "ad39a8ddfc0f945edc7654ef1818e8890d7d1d72ee5d89e00a245f1b7e1758dc",
    SCENE: "170e709f895274b54cdc16a268bc85a317d507d328f63231ff7b8774f1b13446",
    **MOTION_CART_FILES,
}
CPU_PHASES = ("accepted", "frameApply", "frameBeginAcquire", "visibility", "prepare", "policy",
              "graphBuild", "graphCompile", "graphRecord", "submit", "present")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def verify_pins(pins):
    for path, expected in pins.items():
        require(path.resolve(strict=True) == path and digest(path) == expected,
                f"G295 input changed: {path}")


def revision():
    commit = subprocess.check_output(
        ["git", "-c", f"safe.directory={ROOT.as_posix()}", "rev-parse", "HEAD"],
        cwd=ROOT, text=True).strip()
    require(re.fullmatch(r"[0-9a-f]{40}|[0-9a-f]{64}", commit), "Invalid source commit")
    return commit


def collect_inputs(host, cook, panel):
    exe = HOME / host / "BayCamera.exe"
    host_receipt = exe.parent / "result.json"
    cook_receipt = HOME / cook / "result.json"
    hashes = {receipt: digest(receipt) for receipt in (host_receipt, cook_receipt)}
    image = read(host_receipt)
    require(image["schema"] == "RVX.BayBudget.Host.v1" and Path(image["image"]) == exe and
            Path(image["stockPath"]) == STOCK and Path(image["argv0"]) == STOCK and
            Path(image["cwd"]) == RELEASE, "Mismatched G295 host receipt")
    shader_root = cook_receipt.parent / "shaders"
    dx12 = shader_root / "DX12"
    package = read(cook_receipt)
    require(package["schema"] == "RVX.BayBudget.Cook.v1" and package["budget"] is True and
            package["samplesPerPixel"] == 128 and package["referenceSlices"] == 8 and
            package["layout"] == MOTION_LAYOUTS[panel] and Path(package["artifactRoot"]) == dx12,
            "Mismatched G295 shader recipe")
    shader_names = {path.name for path in dx12.glob("*.rvxshader")}
    require(len(shader_names) == 139 and shader_names == package["files"].keys() and
            all(re.fullmatch(r"[a-zA-Z0-9_.-]+\.rvxshader", name) for name in shader_names),
            "Mismatched G295 DX12 shader inventory")
    pins = {**ASSET_PINS, **hashes, exe: image["imageSHA256"], STOCK: image["stock"],
            **{dx12 / name: value for name, value in package["files"].items()}}
    verify_pins(pins)
    return exe, shader_root, pins


def check_sample(result, shader_root, run_id, active):
    sample = read(result / "bay.json")
    runtime = sample["runtimeComposition"]
    require(sample["schemaId"] == "RVX.SampleReport" and sample["pass"] is True and
            sample["validationRunId"] == run_id and sample["fallbackReasons"] == [] and
            sample["requestedBackend"] == sample["backend"] == "dx12" and
            sample["sampleName"] == SCENE_ID and sample["showcaseProfile"] == "realtime" and
            sample["requestedRenderPath"] == sample["actualRenderPath"] == "direct" and
            [sample["width"], sample["height"], sample["quality"]] == [2560, 1440, "high"] and
            sample["readiness"]["ready"] is True and Path(sample["catalogPath"]) == CATALOG and
            Path(runtime["cookedShaderRoot"]) == shader_root and runtime["runtimeOnlyComposition"] is True and
            runtime["qualifiedCookedShaderProvider"] is True and runtime["cookedResourcePolicy"] is True and
            runtime["sourceShaderFallbackEnabled"] is False, "G295 sample executed a different configuration")
    diag = sample["renderDiagnostics"]
    require(diag["diffuseGIRequested"] is active and diag["diffuseGIInvalidSamples"] == 0 and
            (active or (diag["diffuseGICompleted"] is False and diag["diffuseGIFrameSequence"] == 0)),
            "G295 GI report disagrees with the requested arm")
    return sample


def check_capture(result, sample, active):
    receipt = sample["visualContractReceipt"]
    require(receipt["satisfied"] is True and receipt["cameraBookmarkId"] == "bay" and
            receipt["captureTick"] == FRAMES and
            receipt["captureCarryingFrameSequence"] == sample["presentedFrameSequence"],
            "G295 capture lost its declared camera or carrying frame")
    if active:
        diag = sample["renderDiagnostics"]
        require(diag["diffuseGICompleted"] is True and
                diag["diffuseGIFrameSequence"] == sample["presentedFrameSequence"],
                "G295 GI did not complete on the captured frame")
    native = read(result / "native.json")
    require(native["schema"] == "RVX.DX12DebugQueue" and native["schemaVersion"] == 1 and
            native["coverage"] == "warning-error-corruption" and
            all(native[name] is True for name in
                ("passed", "debugLayerEnabled", "available", "readComplete", "criticalMessagesVisible")) and
            all(native[name] == 0 for name in ("messageCount", "retrievalMessageCount", "discardedMessageCount",
                                              "warningCount", "errorCount", "corruptionCount")) and
            native["messages"] == [], "G295 capture lacks clean native DX12 debug evidence")
    with (result / "bay.ppm").open("rb") as ppm:
        header = b"P6\n2560 1440\n255\n"
        require(ppm.read(len(header)) == header and
                ppm.seek(0, os.SEEK_END) == len(header) + 2560 * 1440 * 3,
                "G295 capture has an invalid 2K PPM image")


def check_benchmark(result, sample, run_id, ticks):
    assessment = read(result / "assessment.json")
    fingerprint = assessment["metadata"]["fingerprint"]
    config = fingerprint["renderConfiguration"].split("|")
    require(sample["assessment"]["pass"] is True and
            assessment["schema"] == "RVX.FrameworkAssessmentReport" and assessment["schemaVersion"] == 2 and
            assessment["blocked"] is False and fingerprint["sampleId"] == SCENE_ID and
            fingerprint["backend"] == "dx12" and fingerprint["platform"] == "windows-x64" and
            config[:4] == ["deferred", "direct", "high", "2560x1440"] and
            {"validation=off", "fixed-time=1/60", "capture-tick=0", "view=bay",
             "assessment-profile=benchmark", f"sample-manifest-sha256={ASSET_PINS[MANIFEST]}"}.issubset(config),
            "G295 benchmark framework assessment disagrees with the launch")
    series = read(result / "frames.json")
    rows = series["rows"]
    require(series["schema"] == "RVX.SampleBenchmarkFrameSeries" and series["schemaVersion"] == 1 and
            series["runId"] == run_id and series["sample"] == SCENE_ID and series["view"] == "bay" and
            series["renderPath"] == "direct" and series["showcaseProfile"] == "realtime" and
            series["presentIntervalClock"] == "render-steady-clock-present-return" and
            series["surfaceGeneration"] > 0 and series["warmupFrames"] == WARMUP and
            all(series[name] == FRAMES for name in
                ("requestedMeasuredFrames", "cpuSampleCount", "gpuSampleCount")) and len(rows) == FRAMES,
            "G295 benchmark frame series is incomplete or has the wrong identity")
    completion = 0
    memory_supported = rows[0]["memoryQuerySupported"]
    clock = (rows[0]["gpu"]["timestampFrequency"], rows[0]["gpu"]["timestampValidBits"])
    frequency, bits = clock
    require(type(frequency) is int and frequency > 0 and type(bits) is int and 1 <= bits <= 64,
            "G295 benchmark has an invalid GPU clock")
    require(type(memory_supported) is bool, "G295 benchmark omitted its memory query capability")
    for index, (row, (tick, sequence)) in enumerate(zip(rows, ticks[WARMUP:], strict=True)):
        gpu, cpu, submission = row["gpu"], row["cpuNs"], row["submission"]
        elapsed = gpu["elapsedTimestampTicks"]
        require(row["tick"] == tick and row["sourceFrameSequence"] == sequence and
                not {"graphSetup", "preparedAhead", "hostNs", "handoffNs"}.intersection(row) and
                type(row["presentIntervalNs"]) is int and row["presentIntervalNs"] > 0 and
                all(type(cpu[name]) is int and cpu[name] >= 0 for name in CPU_PHASES) and cpu["accepted"] > 0 and
                submission["selectedTier"] == submission["executedTier"] == "Direct" and
                submission["tierFallbackReason"] == "None" and gpu["completionValue"] > completion and
                (gpu["timestampFrequency"], gpu["timestampValidBits"]) == clock and elapsed > 0 and
                (gpu["endTimestamp"] - gpu["startTimestamp"]) % (1 << bits) == elapsed and
                math.isclose(gpu["terminalCriticalPathMs"], elapsed * 1000. / frequency,
                             abs_tol=1.e-6, rel_tol=0.),
                f"Invalid G295 measurement row {index} (logical tick {tick})")
        require(row["memoryQuerySupported"] is memory_supported and
                ("deviceLocalMemory" in row) == (memory_supported and sequence % 30 == 0),
                f"G295 memory sample does not match physical frame {sequence}")
        if "deviceLocalMemory" in row:
            memory = row["deviceLocalMemory"]
            require(all(type(memory[name]) is int and memory[name] >= 0 for name in
                        ("budgetBytes", "usageBytes", "queryNs")) and memory["budgetBytes"] > 0,
                    f"Invalid G295 device-local memory data at physical frame {sequence}")
        completion = gpu["completionValue"]


def run_budget(host, cook, tag, panel, variant, seed, capture):
    require(os.name == "nt" and Path.cwd().resolve() == ROOT and HOME.resolve(strict=True) == HOME,
            "Run from the RenderVerseX repository root with a local build/G295")
    require(all(re.fullmatch(r"[a-z0-9-]{1,40}", value) for value in (host, cook, tag)) and
            panel in MOTION_LAYOUTS and variant in VARIANTS and seed in SEEDS,
            "Invalid G295 tags, panel, variant or seed")
    exe, shader_root, pins = collect_inputs(host, cook, panel)
    commit = revision()
    result = HOME / tag
    active = variant != "off"
    warmup = 0 if capture else WARMUP
    run_id = "g295-" + tag
    settings = {
        "RVX_G28_MODE": "static", "RVX_G28_VARIANT": variant, "RVX_G28_SEED": str(seed),
        "RVX_G28_OUTPUT": str(result), "RVX_G291_PANEL": panel, "RVX_G291_SLICES": "8",
        "RVX_G295_WARMUP": str(warmup), "RVX_VALIDATION_RUN_ID": run_id,
        "RVX_VALIDATION_PRESET": PRESET, "RVX_VALIDATION_SOURCE_COMMIT": commit,
    }
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(TREE / "vcpkg_installed/x64-windows/bin"), env["PATH"]])
    argv = [str(STOCK), "--sample", SCENE_ID, "--backend", "dx12",
            "--cooked-shader-root", str(shader_root), "--pipeline", "deferred",
            "--render-path", "direct", "--quality", "high", "--view", "bay",
            "--smoke", "--borderless-window", "--frames", str(FRAMES),
            "--fixed-delta", "0.0166666666666667", "--wait-ready", "--ready-timeout-ms", "120000",
            "--ready-max-frames", "2400", "--width", "2560", "--height", "1440",
            "--report", str(result / "bay.json"), "--showcase-profile", "realtime"]
    expected = {"launch.json", "stdout.log", "bay.json", "ticks.bin"}
    if active:
        expected.add("budget.bin")
    if capture:
        settings["RVX_DX12_DEBUG_QUEUE_REPORT_PATH"] = str(result / "native.json")
        argv += ["--capture-tick", str(FRAMES), "--screenshot", str(result / "bay.ppm"),
                 "--diagnostics", "--validation"]
        expected.update(("bay.ppm", "native.json"))
    else:
        argv += ["--no-validation", "--assessment-profile", "benchmark",
                 "--assessment-report", str(result / "assessment.json"),
                 "--benchmark-frame-series", str(result / "frames.json")]
        expected.update(("assessment.json", "frames.json"))
    total = FRAMES + warmup
    result.mkdir(exist_ok=False)
    write(result / "launch.json", dict(args=argv, settings=settings, executable=str(exe), host=pins[exe],
          launchScript=digest(__file__), inputs={str(path): value for path, value in pins.items()},
          capture=capture, panel=panel, variant=variant, seed=seed, expectedTicks=total))
    with (result / "stdout.log").open("xb") as output:
        completed = subprocess.run(argv, executable=str(exe), cwd=RELEASE, env={**env, **settings},
                                   stdout=output, stderr=output, timeout=230, check=False)
    require(completed.returncode == 0, f"G295 host exited {completed.returncode}: {result}")
    outputs = {path.name for path in result.iterdir() if path.is_file()}
    require(outputs == expected, f"G295 output inventory disagrees with launch: {outputs ^ expected}")
    require(not re.search(rb"\[(?:RHI|CORE|RENDER)\]\s+\[(?:error|critical)\]",
                          (result / "stdout.log").read_bytes(), re.IGNORECASE),
            "G295 host logged a rendering or runtime error")
    sample = check_sample(result, shader_root, run_id, active)
    raw_ticks = (result / "ticks.bin").read_bytes()
    require(len(raw_ticks) == 16 * total, "G295 logical-to-physical tick record length mismatch")
    ticks = list(iter_unpack("<QQ", raw_ticks))
    require(ticks[0][1] > 0 and ticks[-1][1] == sample["presentedFrameSequence"] and
            all(tick == index + 1 and physical == ticks[0][1] + index
                for index, (tick, physical) in enumerate(ticks)),
            "G295 logical or accepted frame sequence is discontinuous")
    if active:
        require((result / "budget.bin").stat().st_size == 376 * total, "G295 budget record length mismatch")
    if capture:
        check_capture(result, sample, active)
    else:
        check_benchmark(result, sample, run_id, ticks)
    verify_pins(pins)
    require(revision() == commit, "G295 source commit changed during capture")
    write(result / "result.json", {name: digest(result / name) for name in sorted(expected)})
    print(f"{tag} presented={sample['presentedFrameSequence']} ticks={total}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host")
    parser.add_argument("cook")
    parser.add_argument("tag")
    parser.add_argument("--panel", choices=tuple(MOTION_LAYOUTS), required=True)
    parser.add_argument("--variant", choices=VARIANTS, required=True)
    parser.add_argument("--seed", choices=SEEDS, type=int, default=2603)
    parser.add_argument("--capture", action="store_true", help="Capture the manifest's tick 120 and DX12 debug evidence")
    run_budget(**vars(parser.parse_args()))

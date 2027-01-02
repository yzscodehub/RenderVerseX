"""ABBA timing of the screened GI experiment, without capture/readback probes."""
import argparse
import json
import math
import os
from pathlib import Path
import re
import subprocess

import numpy as np

from probes import HOME, verify, shader_delta
from room import check, sha, write

FRAMES = 180


def run(host, folder, *, backend="vulkan", lights=False, layers=False, samples=None):
    folder.mkdir()
    exe = host/"RenderVerseSamplesCooked.exe"
    check(backend in ("dx12", "vulkan") and (lights or not layers), "Unsupported GI timing configuration")
    args = [str(exe), "--sample", "authored-living-room", "--backend", backend,
            "--cooked-shader-root", str(host/"Shaders"), "--pipeline", "deferred", "--render-path", "direct",
            "--quality", "high", "--view", "hero", "--smoke", "--borderless-window",
            "--fixed-delta", "0.0166666666666667", "--wait-ready", "--ready-timeout-ms", "180000",
            "--ready-max-frames", "900", "--width", "2560", "--height", "1440", "--no-validation",
            "--showcase-profile", "cinematic", "--room-gi", "--room-gi-view", "history",
            "--room-gi-seed", "2603", "--room-exposure-ev100", "1", "--frames", str(FRAMES),
            "--assessment-profile", "benchmark", "--assessment-report", str(folder/"assessment.json"),
            "--benchmark-frame-series", str(folder/"frames.json"), "--report", str(folder/"sample.json")]
    if lights:
        args += ["--room-gi-lights", "both"]
        if layers:
            args.append("--room-gi-layers")
    if samples is not None:
        check(layers and type(samples) is int and samples in (1, 2, 4), "Invalid timed GI sample count")
        args += ["--room-gi-samples", str(samples)]
    write(folder/"command.json", args)
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith("RVX_")}
    commit = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
    check(re.fullmatch(r"[0-9a-f]{40}", commit), "Missing validation commit")
    env.update(RVX_VALIDATION_RUN_ID="g3-"+folder.name, RVX_VALIDATION_PRESET="win_x64_release",
               RVX_VALIDATION_SOURCE_COMMIT=commit)
    write(folder/"identity.json", {k:v for k,v in env.items() if k.startswith("RVX_VALIDATION_")})
    with (folder/"host.log").open("xb") as stream:
        subprocess.run(args, cwd=folder, env=env, check=True, stdout=stream, stderr=subprocess.STDOUT, timeout=600)
    log = (folder/"host.log").read_text(encoding="utf-8", errors="replace")
    gpu, = re.findall(r"Selected GPU: ([^\r\n]+)", log)
    check(gpu == "NVIDIA GeForce RTX 4070 Ti", "Unexpected profiling adapter")
    check(not re.search(r"\[(?:error|critical)\]", log, re.I), "Sample runtime errors")
    series = json.loads((folder/"frames.json").read_bytes())
    doc = json.loads((folder/"sample.json").read_bytes())
    assessment = json.loads((folder/"assessment.json").read_bytes())
    controls = assessment["metadata"]["fingerprint"]
    config = controls["renderConfiguration"].split("|")
    check(("room-gi-lights=both" in config) == lights and ("room-gi-layers=on" in config) == layers,
          "Mismatched light history configuration")
    if samples is not None:
        check(f"room-gi-samples={samples}" in config and
              f"Separate point GI samples per pixel={samples}" in doc["resourceDiagnostics"],
              "Missing sample budget evidence")
    check(doc["pass"] and doc["backend"] == backend and doc["actualRenderPath"] == "direct" and
          doc["width"] == 2560 and doc["height"] == 1440 and doc["quality"] == "high" and not doc["fallbackReasons"]
          and not assessment["blocked"] and "validation=off" in config and "fixed-time=1/60" in config and
          "deterministic-seed=2603" in config and "view=hero" in config and
          "RayTracedDiffuseGI" in doc["enabledFeatures"] and series["showcaseProfile"] == "cinematic" and
          any("Opaque GI diagnostic display 3;" in d for d in doc["resourceDiagnostics"]), "Wrong rendering path")
    rows = series["rows"]
    check(series["schema"] == "RVX.SampleBenchmarkFrameSeries" and series["schemaVersion"] == 1 and
          series["runId"] == env["RVX_VALIDATION_RUN_ID"] and series["sample"] == "authored-living-room" and
          series["presentIntervalClock"] == "render-steady-clock-present-return" and
          all(y["sourceFrameSequence"] == x["sourceFrameSequence"]+1 and
              y["gpu"]["completionValue"] > x["gpu"]["completionValue"] for x,y in zip(rows, rows[1:])),
          "Unexpected benchmark provenance or completion ordering")
    check(series["warmupFrames"] == 60 and series["cpuSampleCount"] == series["gpuSampleCount"] == FRAMES
          and series["view"] == "hero" and series["renderPath"] == "direct" and
          [r["tick"] for r in rows] == list(range(61, FRAMES+61)), "Incomplete timeline")
    device = []
    for row in rows:
        g = row["gpu"]
        ms = g["terminalCriticalPathMs"]
        check(g["timestampFrequency"] > 0 and 0 < g["timestampValidBits"] <= 64 and g["elapsedTimestampTicks"] > 0
              and g["elapsedTimestampTicks"] == (g["endTimestamp"]-g["startTimestamp"]) % (1 << g["timestampValidBits"])
              and math.isclose(ms, 1000*g["elapsedTimestampTicks"]/g["timestampFrequency"], abs_tol=1.e-5),
              "Unmatched GPU timestamps")
        device.append(ms)
    present = np.array([r["presentIntervalNs"] for r in rows])*1.e-6
    check(np.all(present > 0), "Nonpositive frame interval")
    result = dict(adapter=gpu, mode=host.name, fps=1000/float(present.mean()), meanGpuMs=float(np.mean(device)),
                  gpuP95=float(np.percentile(device, 95)), presentP95=float(np.percentile(present, 95)),
                  overBudget=int((present>16.67).sum()))
    if lights:
        samples = [row["deviceLocalMemory"]["usageBytes"] for row in rows if "deviceLocalMemory" in row]
        check(samples and all(value > 0 for value in samples),
              "Missing local memory evidence or wrong hardware")
        result.update(peakLocalBytes=max(samples), memorySamples=len(samples))
    print(folder.name, result, flush=True)
    result["controls"] = controls
    result["files"] = {n:sha(folder/n) for n in ("command.json", "identity.json", "sample.json", "frames.json", "assessment.json", "host.log")}
    return result, [row["work"] for row in rows]


def main(tag, target):
    check(HOME.resolve() == HOME and all(re.fullmatch(r"[a-z][a-z0-9-]{0,30}", n)
                                        for n in (tag, target)), "Bad tag")
    root, output = HOME/tag, HOME/target
    pins = json.loads((root/"inputs.json").read_bytes())
    verify(root, pins)
    check(shader_delta(root) == pins["changes"], "Shader delta changed")
    output.mkdir()
    results = []
    reference = None
    for index, mode in enumerate(("dense", "probe", "probe", "dense")):
        result, workload = run(root/mode, output/f"{mode}-{index}")
        if reference is None:
            reference = workload
        for field in ("opaqueDraws", "visibleObjects", "packetReferenceCount", "packetReferenceBytes",
                      "directionalShadowDraws", "localShadowDraws"):
            check(all(x[field] == y[field] for x, y in zip(reference, workload, strict=True)),
                  "Changed scene work at "+field)
        result["memoryWorkMismatches"] = {key:sum(x[key] != y[key] for x,y in zip(reference, workload))
                                         for key in ("gpuSceneAllocationBytes", "gpuSceneUploadBytes")}
        results.append(result)
    check(len({r["adapter"] for r in results}) == 1, "Different GPUs")
    check(all(r["controls"] == results[0]["controls"] for r in results), "Benchmark fingerprint changed")
    verify(root, pins)
    write(output/"result.json", dict(schema="RVX.G3.Timing.v1", inputs=sha(root/"inputs.json"),
          runner=sha(Path(__file__)), frames=FRAMES, runs=results))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("target")
    main(**vars(parser.parse_args()))

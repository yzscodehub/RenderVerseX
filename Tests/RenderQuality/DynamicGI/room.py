"""Vulkan camera-matched controls for the existing authored-room GI diagnostic views."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

import numpy as np

ROOT = Path(__file__).resolve().parents[3]
TREE = ROOT/"build/win_x64_release"
BIN = TREE/"Samples/RenderVerseSamples/Release"
HOME = ROOT/"build/G211"
SEEDS = (2603, 2609, 2617, 2621)
VIEWS = ("raw", "spatial", "history")
HEADER = b"P6\n2560 1440\n255\n"


def check(condition, message):
    if not condition:
        raise ValueError(message)


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def write(path, data):
    with path.open("x", encoding="utf-8") as stream:
        json.dump(data, stream, indent=2, allow_nan=False)


def stage(host, shaders=None):
    host.mkdir()
    (host/"Assets/Samples").mkdir(parents=True)
    shutil.copyfile(BIN/"RenderVerseSamplesCooked.exe", host/"RenderVerseSamplesCooked.exe")
    for dll in BIN.glob("*.dll"):
        shutil.copyfile(dll, host/dll.name)
    manifest = Path("Assets/Samples/renderverse-samples.json")
    shutil.copyfile(BIN/manifest, host/manifest)
    room = Path("Assets/AuthoredLivingRoomCooked")
    shutil.copytree(BIN/room, host/room)
    shutil.copytree(shaders or TREE/"Tests/Fixtures/Gfx25CandidateShaders/Vulkan", host/"Shaders")
    return {p.relative_to(host).as_posix():sha(p) for p in host.rglob("*") if p.is_file()}


def capture(host, directory, seed, view, lights=None, *, layers=False, backend="vulkan", samples=None):
    check(backend in ("vulkan", "dx12"), "Unknown native GI backend")
    directory.mkdir()
    args = [str(host/"RenderVerseSamplesCooked.exe"), "--sample", "authored-living-room", "--backend", backend,
            "--cooked-shader-root", str(host/"Shaders"), "--pipeline", "deferred", "--render-path", "direct",
            "--quality", "high", "--view", "hero", "--smoke", "--borderless-window", "--frames", "120",
            "--capture-tick", "120", "--fixed-delta", "0.0166666666666667", "--wait-ready",
            "--ready-timeout-ms", "180000", "--ready-max-frames", "900", "--width", "2560", "--height", "1440",
            "--screenshot", str(directory/"frame.ppm"), "--report", str(directory/"report.json"),
            "--diagnostics", "--validation", "--showcase-profile", "cinematic", "--room-gi",
            "--room-gi-view", view, "--room-gi-seed", str(seed), "--room-exposure-ev100", "1", "--exposure-qualification-probe"]
    if lights is not None:
        args += ["--room-gi-lights", lights]
    if layers:
        args.append("--room-gi-layers")
    if samples is not None:
        check(layers and type(samples) is int and samples in (1, 2, 4), "Invalid GI sample count")
        args += ["--room-gi-samples", str(samples)]
    write(directory/"command.json", args)
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith("RVX_")}
    with (directory/"host.log").open("xb") as log:
        subprocess.run(args, cwd=directory, stdout=log, stderr=subprocess.STDOUT, check=True, env=env, timeout=500)
    log = (directory/"host.log").read_text("utf-8", errors="replace")
    adapter, = re.findall(r"Selected GPU: ([^\r\n]+)", log)
    native = ("Vulkan validation layers enabled" in log and "Raytracing=true" in log) if backend == "vulkan" else (
        "DX12 SwapChain created: 2560x1440" in log)
    check(adapter == "NVIDIA GeForce RTX 4070 Ti" and native and not re.search(r"\[(?:error|critical)\]", log, re.I),
          "Missing clean native GI trace on the pinned GPU")
    doc = json.loads((directory/"report.json").read_bytes())
    v, d = doc["visualContractReceipt"], doc["renderDiagnostics"]
    check(all(d["nativeValidation"+field] is True for field in ("Available", "Enabled", "ReadComplete")) and
          all(d["nativeValidation"+level+"Count"] == 0 for level in ("Warning", "Error", "Corruption")),
          "Incomplete or unclean native diagnostic queue")
    pp = d["postProcessActualExecution"]
    frame = v["captureCarryingFrameSequence"]
    check(doc["pass"] and doc["backend"] == backend and doc["actualRenderPath"] == "direct" and
          doc["quality"] == "high" and not doc["fallbackReasons"] and doc["readiness"]["ready"] and
          v["cameraBookmarkId"] == "hero" and v["captureTick"] == 120 and v["deterministicSeed"] == seed and
          v["observedPipeline"] == "deferred" and v["satisfied"] and
          frame == doc["presentedFrameSequence"] == d["diffuseGIFrameSequence"] == d["diffuseGIHistoryFrameSequence"] and
          d["diffuseGICompleted"] and d["diffuseGIHistorySampled"] == (lights != "jump") and
          d["diffuseGIHistoryCommitted"] and
          d["diffuseGIInvalidSamples"] == 0 and d["diffuseGIRays"] >= d["diffuseGIHits"] > 0 and
          pp["exposureMode"] == "manual-ev100" and pp["exposureProbeReady"] and
          abs(pp["exposureScale"]-1/2.4) < 1.e-6 and pp["exposureScale"] == pp["preExposure"] == pp["previousPreExposure"] and
          pp["exposureStateContentHash"] == pp["taaExposureStateHash"] == pp["toneMapExposureStateHash"] and
          pp["taaExecuted"] and pp["historySampled"] and pp["historyCommitted"],
          "GI was missing or not carried by the target frame")
    if view == "beauty":
        check(not any("Opaque GI diagnostic display " in x for x in doc["resourceDiagnostics"]),
              "Diagnostic pixels in a beauty comparison")
    else:
        check(any(f"Opaque GI diagnostic display {1+VIEWS.index(view)};" in x for x in doc["resourceDiagnostics"]),
              "Wrong GI view")
    if layers:
        check(d["diffuseGIEnvironmentHistoryFrameSequence"] == frame and d["diffuseGIEnvironmentHistoryCommitted"]
              and d["diffuseGIEnvironmentHistorySampled"], "Stable environment did not survive the light update")
        if samples is not None:
            check(f"Separate point GI samples per pixel={samples}" in doc["resourceDiagnostics"],
                  "Requested GI sample count was not applied")
    else:
        check(not d.get("diffuseGIEnvironmentHistoryFrameSequence", 0), "Unexpected second active GI layer")
    raw = (directory/"frame.ppm").read_bytes()
    check(raw.startswith(HEADER) and len(raw) == len(HEADER)+2560*1440*3, "Image dimensions or format changed")
    rgb = np.frombuffer(raw, np.uint8, offset=len(HEADER)).reshape(1440, 2560, 3)
    luma = rgb @ np.array([.2126, .7152, .0722], dtype=np.float32)
    check(luma.max() > luma.min(), "Blank GI capture")
    inputs = dict(adapter=adapter, manifest=v["manifestContentSha256"], jitter=pp["currentJitterPixels"],
                  previousJitter=pp["previousJitterPixels"], sceneRevision=v["captureSceneRevision"],
                  preExposure=pp["preExposure"])
    files = {name:sha(directory/name) for name in ("command.json", "frame.ppm", "report.json", "host.log")}
    print(seed, view, d["diffuseGIRays"], d["diffuseGIHits"], files["frame.ppm"][:16], flush=True)
    return luma, inputs, dict(seed=seed, view=view, frame=frame, exposureStateHash=pp["exposureStateContentHash"], rays=d["diffuseGIRays"], hits=d["diffuseGIHits"], files=files)


def main(tag):
    check(HOME.resolve() == HOME and re.fullmatch(r"[a-z][a-z0-9-]{0,40}", tag), "Expected new G211 run tag")
    root = HOME/tag
    root.mkdir(parents=True)
    host = root/"host"
    pins = stage(host)
    write(root/"inputs.json", pins)
    controls = None
    data = {v:[] for v in VIEWS}
    records = []
    for seed in SEEDS:
        # Observe transport counts separately from camera/exposure identity.
        for view in VIEWS:
            image, actual, record = capture(host, root/f"{seed}-{view}", seed, view)
            if controls is None:
                controls = actual
            check(controls == actual, f"Control drift: {actual} versus {controls}")
            data[view].append(image)
            records.append(record)
    for view in VIEWS:
        repeat, actual, record = capture(host, root/f"repeat-{view}", SEEDS[0], view)
        check(controls == actual, "Repeated seed camera or exposure drift")
        delta = np.abs(repeat-data[view][0])
        record["absoluteRepeatDeltaMean"] = float(delta.mean(dtype=np.float64))
        record["absoluteRepeatDeltaMax"] = float(delta.max())
        record["repeat"] = True
        records.append(record)
    for name, value in pins.items():
        check(sha(host/name) == value, "Renderer input changed: "+name)
    stats = {}
    for view, images in data.items():
        stack = np.stack(images)
        deviation = stack.std(axis=0, ddof=1)
        stats[view] = dict(displayLumaMean=float(stack.mean(dtype=np.float64)),
                           pixelStdMean=float(deviation.mean(dtype=np.float64)), pixelStdP95=float(np.percentile(deviation, 95)))
    for seed in SEEDS:
        group = [r for r in records if r["seed"] == seed]
        for field in ("rays", "hits"):
            samples = [r[field] for r in group]
            check(max(samples)-min(samples) < min(samples)*0.001, "Transport workload drift over 0.1%")
    write(root/"result.json", dict(schema="RVX.G211.Controls.v1", controls=controls, files=sha(root/"inputs.json"),
                                   runner=sha(Path(__file__)), records=records, statistics=stats))
    print(stats)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))

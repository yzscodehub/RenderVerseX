"""Capture a staged workload with an isolated, scale-appropriate Model Viewer bookmark."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

from stage import HOME, ROOT, TREE, digest, save

BIN = TREE/"Samples/RenderVerseSamples/Release"
MANIFEST = Path("Assets/Samples/renderverse-samples.json")


def capture(tag, workload, tick, backend):
    if not all(re.fullmatch(r"[a-z][a-z0-9-]{0,45}", k) for k in (tag, workload)) or HOME.resolve() != HOME:
        raise ValueError("Expected isolated workload and capture names")
    source = HOME/workload
    run = HOME/tag
    report = json.loads((source/"report.json").read_bytes())
    for name, checksum in report["files"].items():
        path = (ROOT/name).resolve(strict=True)
        if not path.is_relative_to(ROOT) or digest(path) != checksum:
            raise ValueError("Stale workload input "+name)
    route = json.loads((source/"route.json").read_bytes())
    pose = next(p for p in route["poses"] if p["tick"] == tick)
    manifest = json.loads((BIN/MANIFEST).read_bytes())
    viewer, = [s for s in manifest["samples"] if s["id"] == "model-viewer"]
    hero, = [p for p in viewer["cameraBookmarks"] if p["id"] == "hero"]
    hero.update(position=pose["eye"], target=pose["target"], verticalFieldOfViewDegrees=route["verticalFovDegrees"],
                nearPlane=0.1, farPlane=5000.0)
    run.mkdir(exist_ok=False)
    (run/MANIFEST).parent.mkdir(parents=True)
    save(run/MANIFEST, manifest)
    exe = run/"RenderVerseSamples.exe"
    shutil.copyfile(BIN/exe.name, exe)
    for dll in BIN.glob("*.dll"):
        shutil.copyfile(dll, run/dll.name)
    package = source/"package"
    args = [str(exe), "--sample", "model-viewer", "--asset", report["asset"],
            "--catalog", str(package/"catalog.json"), "--asset-root", str(package),
            "--backend", backend, "--pipeline", "deferred", "--render-path", "direct", "--quality", "high",
            "--width", "2560", "--height", "1440", "--smoke", "--wait-ready", "--ready-timeout-ms", "180000",
            "--ready-max-frames", "1200", "--frames", "120", "--fixed-delta", "0.0166666666666667",
            "--report", str(run/"sample.json"), "--screenshot", str(run/"frame.ppm"), "--diagnostics", "--validation"]
    pins = {p.relative_to(ROOT).as_posix():digest(p) for p in
            [source/"report.json", BIN/MANIFEST, run/MANIFEST, exe, *run.glob("*.dll")]}
    save(run/"launch.json", dict(args=args, pins=pins, pose=pose))
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith("RVX_")}
    with (run/"host.log").open("xb") as stream:
        subprocess.run(args, cwd=run, env=env, check=True, stdout=stream, stderr=subprocess.STDOUT, timeout=600)
    sample = json.loads((run/"sample.json").read_bytes())
    diagnostics = sample["renderDiagnostics"]
    if not (all(diagnostics["nativeValidation"+key] is True for key in ("Available", "Enabled", "ReadComplete")) and
            all(diagnostics["nativeValidation"+level+"Count"] == 0 for level in ("Warning", "Error", "Corruption"))):
        raise ValueError("Incomplete or unclean native diagnostic queue")
    frame = (run/"frame.ppm").read_bytes()
    receipt = sample["visualContractReceipt"]
    log = (run/"host.log").read_bytes()
    adapter = re.search(rb"Selected GPU: ([^\r\n]+)", log)
    if not (sample["pass"] and sample["assetLoaded"] and sample["assetId"] == report["asset"] and
            sample["quality"] == "high" and not sample["fallbackReasons"] and
            (sample["width"], sample["height"]) == (2560, 1440) and
            receipt["satisfied"] and receipt["manifestContentSha256"] == digest(run/MANIFEST) and
            receipt["cameraBookmarkId"] == "hero" and adapter and
            diagnostics["opaqueExecutedDrawCountAvailable"] and diagnostics["opaqueExecutedDrawCount"] > 0 and
            sample["backend"] == backend and sample["actualRenderPath"] == "direct" and
            sample["readiness"]["ready"] and sample["presentedFrameSequence"] >= 120 and
            diagnostics["visibleObjectCount"] > 0 and "DirectDrawSubmission" in sample["enabledFeatures"] and
            frame.startswith(b"P6\n2560 1440\n255\n") and len(frame) == 17+2560*1440*3):
        raise ValueError("No admitted native frame")
    if re.search(rb"\[(?:error|critical)\]", log, re.I):
        raise ValueError("Native validation error")
    if tick == 1 and diagnostics["visibleObjectCount"] != report["source"]["nodeCount"]:
        raise ValueError("Overview must show all instances")
    for name, checksum in pins.items():
        if digest(ROOT/name) != checksum:
            raise ValueError("Changed capture input "+name)
    result = dict(adapter=adapter[1].decode("utf-8"), opaqueDraws=diagnostics["opaqueExecutedDrawCount"],
                  workload=workload, backend=backend, pose=pose, visible=diagnostics["visibleObjectCount"],
                  files={name:digest(run/name) for name in ("launch.json", "sample.json", "frame.ppm", "host.log")})
    save(run/"result.json", result)
    print(workload, backend, tick, result["visible"], "visible objects")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("workload")
    parser.add_argument("tick", type=int)
    parser.add_argument("--backend", choices=("vulkan", "dx12"), default="vulkan")
    capture(**vars(parser.parse_args()))

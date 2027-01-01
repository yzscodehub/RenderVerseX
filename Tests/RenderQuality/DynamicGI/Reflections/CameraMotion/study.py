"""Actual moving and stationary camera controls. No change to the shared sample or renderer."""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent), str(HERE.parents[1])]
import compare
import room
from room import ROOT, TREE, SEEDS, HEADER, sha, check, write

HOME = ROOT/"build/G3"
TICKS = (120, 360)
MODES = ("move", "hold")
APP = "RenderVerseSamplesCooked.exe"
PHASES = ("DiffuseGICounterClear", "RayTracedDiffuseGI", "DiffuseGISpatial1", "DiffuseGISpatial2",
          "DiffuseGITemporalResolve", "DiffuseGIReplacement", "DiffuseGIDiagnosticReadback")


def read(p):
    return json.loads(p.read_bytes())


def files(root):
    return {p.relative_to(root).as_posix(): sha(p) for p in root.rglob("*") if p.is_file()}


def path_for(tag):
    check(re.fullmatch("[a-z][a-z0-9-]{0,41}", tag) and HOME.resolve() == HOME and Path.cwd().resolve() == ROOT,
          "Use a fresh checkout-local tag")
    return HOME/tag


def camera_control(log, mode, tick):
    observations = [json.loads(line) for line in re.findall(r"^RVX_ROOM_CAMERA (\{[^\r\n]+\})\r?$", log, re.M)]
    check(len(observations) == 2 and mode in MODES and tick in TICKS, "Missing camera endpoints")
    first, last = observations
    for row, t in zip(observations, (1, tick), strict=True):
        check(row["mode"] == mode+str(tick) and row["tick"] == t and
              row["evaluatedTick"] == (t if mode == "move" else tick) and
              all(len(row[k]) == 3 for k in ("position", "target")), "Camera route mismatch")
    fields = ("position", "target", "verticalFieldOfViewRadians", "nearPlane", "farPlane", "aspectRatio")
    for key in fields:
        check((first[key] == last[key]) == (mode == "hold" or key not in ("position", "target")),
              "Unexpected movement or lens change: "+key)
    return {key: last[key] for key in fields}


def inspect(folder, host, api, seed, mode, tick, run_id):
    log = (folder/"host.log").read_text("utf-8", errors="replace")
    check(re.findall(r"Selected GPU: ([^\r\n]+)", log) == [compare.TARGET] and
          not re.search(r"\[(?:error|critical)\]", log, re.I), "Unexpected adapter or runtime error")
    pose = camera_control(log, mode, tick)
    doc = read(folder/"sample.json")
    receipt, diag, runtime = doc["visualContractReceipt"], doc["renderDiagnostics"], doc["runtimeComposition"]
    execution = receipt["renderExecutionReceipt"]
    pp = diag["postProcessActualExecution"]
    frame = doc["presentedFrameSequence"]
    assets = host/"Assets/AuthoredLivingRoomCooked"
    check(doc["pass"] and doc["validationRunId"] == run_id and doc["backend"] == doc["requestedBackend"] == api and
          doc["sampleName"] == "authored-living-room" and doc["showcaseProfile"] == "cinematic" and
          doc["actualRenderPath"] == doc["requestedRenderPath"] == "direct" and doc["showcaseTour"] and
          doc["quality"] == "high" and (doc["width"], doc["height"]) == (2560, 1440) and not doc["fallbackReasons"] and
          doc["readiness"]["ready"] and doc["assetLoaded"] and doc["assetId"] == "grey-white-room-v1" and
          Path(doc["assetPath"]) == assets/"cooked/grey-white-room-v1/living_room_extended.rva" and
          Path(doc["catalogPath"]) == assets/"catalog.json" and Path(runtime["cookedShaderRoot"]) == host/"Shaders" and
          runtime["qualifiedCookedShaderProvider"] and not runtime["sourceShaderFallbackEnabled"] and
          receipt["manifestContentSha256"] == sha(assets/"renderverse-samples.json") and
          receipt["satisfied"] and receipt["cameraBookmarkId"] == "hero" and receipt["deterministicSeed"] == seed and
          receipt["captureTick"] == tick and receipt["captureCarryingFrameSequence"] == frame and
          execution["frameIdentity"]["frameSequence"] == frame, "Unbound room inputs or frame")
    check(all(execution[k] for k in ("available", "graphComposed", "succeeded", "executionSucceeded", "presented")),
          "Not a completed presentation")
    passes = Counter()
    for feature in execution["features"]:
        check(feature["selected"] and not feature["fallbackUsed"] and
              feature["executedGraphPassCount"] == feature["graphPassCount"] == len(feature["graphPassNames"]),
              "Unexecuted graph pass")
        passes.update(feature["graphPassNames"])
    trace = compare.ssr_trace(diag, doc["enabledFeatures"], passes, frame, True)
    check(trace["hiZMipCount"] == 12 and all(passes[name] == 1 for name in PHASES) and
          not passes["DiffuseGIEnvironmentResolve"] and diag["diffuseGIFrameSequence"] ==
          diag["diffuseGIHistoryFrameSequence"] == frame and diag["diffuseGIRequested"] and
          diag["diffuseGICompleted"] and diag["diffuseGIHistorySampled"] and diag["diffuseGIHistoryCommitted"] and
          not diag["diffuseGIInvalidSamples"] and 0 < .01*diag["diffuseGIRays"] <= diag["diffuseGIHits"]
          <= diag["diffuseGIRays"], "Invalid motion GI history")
    check(all(diag["nativeValidation"+name] for name in ("Available", "Enabled", "ReadComplete")) and
          not any(diag["nativeValidation"+name+"Count"] for name in ("Warning", "Error", "Corruption")),
          "Native diagnostics are incomplete")
    check(pp["mainView"] is True and pp["presentedFrameAligned"] is True and
          pp["frameFeatureSequence"] == pp["receiptFrameSequence"] == pp["lastPresentedFrameSequence"] == frame and
          pp["exposureMode"] == "manual-ev100" and pp["exposureStateContentHash"] ==
          pp["toneMapExposureStateHash"] == pp["taaExposureStateHash"] != 0 and
          all(pp[k] for k in ("exposureExecuted", "taaExecuted", "historySampled", "historyCommitted")),
          "Unbound temporal resolve or exposure")
    # The physical exposure must match across captures. Its storage hash
    # binds the consumers within this frame, including the producer epoch.
    physical = compare.exposure(pp)
    check(pp["targetEV100"] == pp["adaptedEV100"] == 1., "Unexpected room exposure")
    data = (folder/"frame.ppm").read_bytes()
    check(data.startswith(HEADER) and len(data) == len(HEADER)+2560*1440*3, "Wrong display readback")
    controls = dict(pose=pose, **physical,
                    camera=execution["viewIdentity"], surface=receipt["captureSurfaceGeneration"],
                    revision=receipt["captureSceneRevision"], configuration=receipt["captureConfigurationRevision"],
                    manifest=receipt["manifestContentSha256"])
    return dict(seed=seed, mode=mode, tick=tick, frame=frame, controls=controls,
                exposureHash=pp["exposureStateContentHash"], rays=diag["diffuseGIRays"],
                hits=diag["diffuseGIHits"], files=files(folder))


def launch(root, host, api, arm, tick, seed):
    mode = arm.split("-")[0]
    folder = root/f"{tick}-{seed}-{arm}"
    folder.mkdir()
    args = [str(host/APP), "--sample", "authored-living-room", "--backend", api, "--cooked-shader-root",
            str(host/"Shaders"), "--pipeline", "deferred", "--render-path", "direct", "--quality", "high",
            "--view", "hero", "--frames", str(tick), "--capture-tick", str(tick), "--smoke", "--borderless-window",
            "--fixed-delta", "0.0166666666666667", "--wait-ready", "--ready-timeout-ms", "240000",
            "--ready-max-frames", "2400", "--width", "2560", "--height", "1440", "--screenshot",
            str(folder/"frame.ppm"), "--report", str(folder/"sample.json"), "--diagnostics", "--validation",
            "--showcase-profile", "cinematic", "--showcase-tour", "--room-gi", "--room-gi-ssr",
            "--room-gi-seed", str(seed), "--room-exposure-ev100", "1", "--exposure-qualification-probe"]
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    run_id = root.name+"-"+folder.name
    env.update(RVX_ROOM_CAMERA_MOTION=mode+str(tick), RVX_VALIDATION_RUN_ID=run_id,
               RVX_VALIDATION_PRESET="win_x64_release", RVX_VALIDATION_SOURCE_COMMIT=subprocess.check_output(
                   ["git", "rev-parse", "HEAD"], text=True, creationflags=subprocess.CREATE_NO_WINDOW).strip())
    write(folder/"command.json", dict(args=args, environment={k:v for k,v in env.items() if k.startswith("RVX_")}))
    print("Launching", folder.name, flush=True)
    with (folder/"host.log").open("xb") as log:
        subprocess.run(args, cwd=folder, env=env, creationflags=subprocess.CREATE_NO_WINDOW,
                       stdout=log, stderr=subprocess.STDOUT, check=True, timeout=360)
    result = inspect(folder, host, api, seed, mode, tick, run_id)
    result.update(arm=arm, name=folder.name)
    return result


def prepare(root, api, requested, package):
    build = path_for(requested)
    info = read(build/"result.json")
    image = build/"RoomMotion.exe"
    unit = info["objects"]["SampleRunner"]
    check(info["schema"] == "RVX.RoomMotion.Host.v1" and Path(info["image"]) == image and
          info["stock"] == sha(room.BIN/APP) and
          info["imageSHA256"] == sha(image) and info["mapSHA256"] == sha(build/"RoomMotion.map") and
          info["sources"].get(str(HERE/"host.py")) == sha(HERE/"host.py") and
          all(sha(Path(p)) == h for p,h in info["sources"].items()) and
          Path(unit["source"]) == ROOT/"Samples/Common/Private/SampleRunner.cpp" and
          all(sha(Path(unit[k])) == unit[k+"SHA256"] for k in ("source","generated","object")),
          "Unbound camera host")
    original = TREE/"Tests/Fixtures/Gfx25CandidateShaders"/("DX12" if api == "dx12" else "Vulkan")
    host = root/"app"
    mounted = room.stage(host, original)
    check(mounted[APP] == info["stock"], "Wrong stock executable")
    shutil.copyfile(image, host/APP)
    mounted[APP] = info["imageSHA256"]
    if package:
        directory = path_for(package)
        report = read(directory/"result.json")
        check(report["schema"] == "RVX.Room.MotionShader.v1" and len(report["changed"]) == 1 and
              report["backend"] == api and report["passed"] and report["baseline"] == files(original),
              "Wrong trial shader inventory")
        for name, stamp in report["changed"].items():
            source = directory/"cooked"/name
            check(name in report["baseline"] and source.resolve() == source and directory in source.parents and
                  sha(source) == stamp and stamp != report["baseline"][name], "Unbound shader replacement")
            shutil.copyfile(source, host/"Shaders"/name)
            mounted["Shaders/"+name] = stamp
    check(files(host) == mounted, "Unplanned differences in the mounted room")
    return host, mounted, sha(build/"result.json")


def evidence(doc, path):
    check(doc["status"] == "measured" and doc["schema"] == "RVX.Room.CameraMotion.v1" and
          doc["baseline"] and files(path/"app") == doc["package"], "Missing pinned reference package")
    result = {}
    for row in doc["captures"]:
        key = (row["tick"], row["seed"], row["arm"])
        check(key not in result and row["name"] == "-".join(map(str,key)) and
              files(path/row["name"]) == row["files"], "Duplicate or changed reference capture")
        result[key] = row
    check(set(result) == {(tick,seed,mode) for tick in TICKS for seed in SEEDS for mode in MODES} |
          {(tick,SEEDS[0],"move-repeat") for tick in TICKS}, "Incomplete hold and moving controls")
    return result


def verify_files(root, rows):
    for row in rows:
        name = f'{row["tick"]}-{row["seed"]}-{row["arm"]}'
        check(row["name"] == name and (root/name).resolve(strict=True) == root/name and
              files(root/name) == row["files"], "Changed or missing capture evidence")


def run(tag, backend, host, baseline, shader, reference):
    root = path_for(tag)
    root.mkdir()
    doc = dict(schema="RVX.Room.CameraMotion.v1", status="invalid", backend=backend, host=host,
               baseline=baseline, shader=shader, reference=reference, captures=[],
               scope="Same-pose moving and stationary controls. No inference on linear radiance or frame time.")
    try:
        check(baseline == (shader is None and reference is None) and (baseline or (shader and reference)),
              "Choose baseline or a complete shader and reference pair")
        app, mounted, host_sha = prepare(root, backend, host, shader)
        pins = {p:sha(p) for p in (Path(__file__).resolve(), HERE/"host.py", Path(compare.__file__).resolve(),
                Path(room.__file__).resolve(), path_for(host)/"result.json", ROOT/"Samples/Common/Private/SampleRunner.cpp",
                ROOT/"Samples/RenderVerseSamples/Showcases/LivingRoom/Scene.json")}
        doc.update(package=mounted, hostSha256=host_sha)
        prior = {}
        if not baseline:
            path = path_for(reference)
            old = read(path/"result.json")
            prior = evidence(old, path)
            report = read(path_for(shader)/"result.json")
            check(old["backend"] == backend and old["hostSha256"] == host_sha and
                  old["package"].keys() == mounted.keys() and
                  {k for k,v in mounted.items() if old["package"][k] != v} ==
                  {"Shaders/"+k for k in report["changed"]}, "Different executable, inputs or shaders")
            for p in (path/"result.json", path_for(shader)/"result.json"):
                pins[p] = sha(p)
        controls = {}
        for tick in TICKS:
            for seed in SEEDS:
                for arm in (MODES if baseline or seed == SEEDS[0] else ("move",)):
                    row = launch(root, app, backend, arm, tick, seed)
                    doc["captures"].append(row)
                    check(controls.setdefault(tick, row["controls"]) == row["controls"],
                          "Camera, jitter, scene, exposure or asset changed between arms")
                    if not baseline:
                        prev = prior[tick, seed, arm]
                        check(row["controls"] == prev["controls"], "Changed camera or rendering inputs")
                        row["workDifference"] = {k:row[k]-prev[k] for k in ("rays", "hits")}
            row = launch(root, app, backend, "move-repeat", tick, SEEDS[0])
            doc["captures"].append(row)
            check(row["controls"] == controls[tick], "Repeat used different controls")
        check(controls[120]["pose"] != controls[360]["pose"], "Duplicate tour poses")
        verify_files(root, doc["captures"])
        check(files(app) == mounted and all(sha(p) == expected for p,expected in pins.items()), "Changed execution inputs")
        doc.update(status="measured", pins={p.relative_to(ROOT).as_posix():h for p,h in pins.items()})
    except Exception as exc:
        doc["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json", doc)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend", choices=("dx12","vulkan"), required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--baseline", action="store_true")
    parser.add_argument("--shader")
    parser.add_argument("--reference")
    run(**vars(parser.parse_args()))

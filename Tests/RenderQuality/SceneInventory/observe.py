"""Compare stock and RT input observation on the four fixed 2K gallery cameras."""
import argparse
from collections import Counter
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import re
import subprocess

import build_observer as host
from build_observer import HOME, ROOT, lab

stock = lab.gorge.stock_control
require, read, write, digest = lab.require, lab.read, lab.write, lab.digest
STOCK, RELEASE, SHADERS = lab.STOCK, lab.RELEASE, stock.SHADERS
SCENES = tuple(s._replace(view="hero", window=3) for s in stock.SCENES)
LIGHTS = ("total", "directional", "point", "spot")
REJECTIONS = ("invalidSource", "textureExtensions", "unsupportedShadingModel")
GPU = "NVIDIA GeForce RTX 4070 Ti"
VERIFY = ROOT / "Tests/CMake/ShowcaseShaderFixture.cmake"
COOKER = lab.TREE / "Source/Programs/RVXCook/Release/RVXCook.exe"
VERIFY_COMMAND = ["cmake", "-DRVX_FIXTURE_MODE=Verify", "-DRVX_BACKEND=DX12",
                  f"-DRVX_SOURCE_DIR={ROOT.as_posix()}", f"-DRVX_BUILD_DIR={lab.TREE.as_posix()}",
                  f"-DRVX_COOKER={COOKER.as_posix()}", "-P", str(VERIFY)]


def decode(line, frame, last, limits):
    require(line.startswith(lab.MARKER) and re.fullmatch(r"[0-9]+(?: [0-9]+)*", line[len(lab.MARKER):]),
            "Malformed inventory observation")
    values = [int(x) for x in line[len(lab.MARKER):].split()]
    head = len(lab.FIELDS)
    tail = head + len(lab.STREAMS) * len(lab.MEASURES)
    end = tail + len(LIGHTS) + len(REJECTIONS)
    require(len(values) >= end and all(x < 2**64 for x in values), "Invalid inventory size or value")
    row = dict(zip(lab.FIELDS, values[:head], strict=True))
    require(row["sequence"] == frame["frameSequence"] > 0 and row["request"] == frame["requestId"] > 0
            and last < row["completion"] < 2**64-1, "Unbound GPU observation")
    require(row["candidates"] == row["objects"] >= row["represented"] > 0 and
            row["coarse"] <= row["objects"] and row["outside"] <= row["instances"] and
            row["instances"] + row["skipped"] == row["draws"] and
            row["maskedObjects"] <= min(row["represented"], row["masked"]) and
            bool(row["maskedObjects"]) == bool(row["masked"]) and row["masked"] <= row["instances"] and
            0 < row["blas"] <= row["instances"] and row["unavailableTextures"] <= row["textures"] and
            all(row[k] <= row["instances"] for k in lab.CHECKS) and
            row["complete"] == row["supported"] == row["prepared"] == row["ready"] == 1 and
            row["trackedBytes"] > 0 and not any(row[k] for k in ("fallback","built","topBuilt","submitted","overflow")),
            "Inconsistent preparation or unexpected AS execution")
    row["streams"] = {}
    for i, name in enumerate(lab.STREAMS):
        start = head + i * len(lab.MEASURES)
        stats = dict(zip(lab.MEASURES, values[start:start+len(lab.MEASURES)], strict=True))
        require(stats["matches"] == 1 and stats["masked"] <= min(stats["count"], row["masked"]) and
                max(stats["missingAccess"], stats["copySources"]) <= stats["count"] <= row["instances"] and
                bool(stats["count"]) == bool(stats["bytes"]), "Plan and manager disagree")
        row["streams"][name] = stats
    row["lights"] = lights = dict(zip(LIGHTS, values[tail:tail+len(LIGHTS)], strict=True))
    require(lights["total"] == sum(lights[k] for k in LIGHTS[1:]), "Inconsistent light counts")
    failures = values[tail+len(LIGHTS):end]
    require(max(failures) <= row["rejectedMaterial"] <= sum(failures), "Inconsistent material policy")
    row["materialRejectionsByReason"] = dict(zip(REJECTIONS, failures, strict=True))
    row["materialRecordsPassingCpuPolicy"] = row["instances"] - row["rejectedMaterial"]
    skips = values[end:]
    require(len(skips) == row["skipped"] and all(0 < x < len(lab.REASONS) for x in skips),
            "Missing or unknown skip reason")
    row["skips"] = dict(Counter(lab.REASONS[x] for x in skips))
    row.update(lab.classify(row, limits), tick=frame["tick"])
    return row


def check_host(folder):
    proof = folder / "result.json"
    info = read(proof)
    image = folder / host.IMAGE
    units = {Path(spec[0]).stem: ROOT / spec[0] for spec in lab.UNITS_RT}
    require(info["schema"] == host.SCHEMA and Path(info["image"]) == image and
            info["stock"] == digest(STOCK) != info["imageSHA256"] and
            Path(info["stockPath"]) == Path(info["argv0"]) == STOCK and Path(info["cwd"]) == RELEASE and
            not list(folder.glob("*.dll")) and set(info["objects"]) == units.keys() and
            set(info["sources"]) == {str(p) for p in host.SOURCES} and
            info["inputs"][str(STOCK)] == info["stock"] and
            set(info["symbols"]) == {s[-1] for s in lab.UNITS_RT}, "Unrelated observer build")
    pins = {proof: digest(proof), image: info["imageSHA256"], image.with_suffix(".map"): info["mapSHA256"]}
    for table in (info["sources"], info["inputs"]):
        for name, sha in table.items():
            p = Path(name)
            require(p.is_absolute() and (p.is_relative_to(ROOT) or p.suffix.lower() in (".exe", ".lib")) and
                    pins.setdefault(p, sha) == sha, "Wrong host dependency")
    for name, source in units.items():
        unit = info["objects"][name]
        cpp = folder / (name + ".inventory.cpp")
        obj = cpp.with_suffix(".obj")
        require(Path(unit["source"]) == source and pins[source] == unit["sourceSHA256"] and
                Path(unit["generated"]) == cpp and Path(unit["object"]) == obj and
                cpp.read_text(encoding="utf8") == host.transform(source, source.read_text(encoding="utf-8-sig")),
                "Unexpected observer overlay")
        pins[cpp], pins[obj] = unit["generatedSHA256"], unit["objectSHA256"]
    lab.verify_pins(pins)
    return image, pins


def shader_pins():
    # Verify ties the current source tree, cooker, libraries and recipe to the
    # complete fixture. Bind that exact receipt to our per-file DX12 hashes.
    proof = SHADERS.with_suffix(".sha256")
    result = subprocess.check_output(VERIFY_COMMAND, cwd=ROOT, text=True)
    receipt = digest(proof)
    require(re.findall(r"RVX_SHADER_FIXTURE_SHA256=([0-9a-f]+)", result) == [receipt],
            "Stale or unbound DX12 fixture receipt")
    marker = SHADERS / ".rvx-gfx25-candidate-dx12-shaders"
    programs = sorted((SHADERS / "DX12").iterdir())
    lines = proof.read_text(encoding="utf8").splitlines()
    require(programs and marker.stat().st_size == 0 and len(lines) == len(programs)+3 and
            re.fullmatch(r"RVX.ShowcaseShaderFixture.v2 DX12 [0-9a-f]{20}", lines[0]) and
            re.fullmatch("[0-9a-f]{64}", lines[1]) and
            all(re.fullmatch(r"[0-9a-f]+[.]rvxshader", p.name) and p.stat().st_size for p in programs),
            "Missing DX12 shader fixture")
    pins = {p: digest(p) for p in [marker, *programs]}
    require(lines[2:] == [h+"  "+p.relative_to(SHADERS).as_posix() for p,h in pins.items()],
            "Mixed shader fixture")
    return {proof: receipt, VERIFY: digest(VERIFY), COOKER: digest(COOKER), **pins}


def asset_pins(scene):
    package = RELEASE / "Assets" / scene.package
    manifest, catalog = package / "renderverse-samples.json", package / "catalog.json"
    matches = [s for s in read(manifest)["samples"] if s["id"] == scene.name]
    assets = read(catalog)["assets"]
    require(len(matches) == 1 and scene.view in {v["id"] for v in matches[0]["cameraBookmarks"]} and
            scene.tick in matches[0]["captureTicks"] and
            matches[0]["fixedTime"] == dict(numerator=1, denominator=60, deterministicSeed=scene.seed) and
            {a["id"] for a in assets} == set(matches[0]["cookedAssetIds"]) and
            scene.asset in matches[0]["cookedAssetIds"], "Unmatched gallery manifest")
    payload = {}
    for asset in assets:
        for file in asset["files"]:
            rel = Path(file["path"])
            path = package / rel
            require(rel.parts[0] == "cooked" and ".." not in rel.parts and path not in payload and
                    path.stat().st_size == file["byteCount"], "Invalid cooked catalog entry")
            payload[path] = file["sha256"]
    files = {p for p in package.rglob("*") if p.is_file()}
    require(payload and payload.keys() == {p for p in files if p.is_relative_to(package/"cooked")},
            "Cooked payload coverage changed")
    return {**payload, **{p: digest(p) for p in files-payload.keys()}}


def arguments(scene, folder):
    args = stock.arguments(scene, folder)
    if "--showcase-tour" in args:
        args.remove("--showcase-tour")
    return args


def process_image(process):
    # argv[0] deliberately identifies the stock asset tree in both arms.
    # Ask Windows for the actual executable of this specific child instead.
    query = ctypes.WinDLL("kernel32", use_last_error=True).QueryFullProcessImageNameW
    query.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD)]
    query.restype = wintypes.BOOL
    path = ctypes.create_unicode_buffer(32768)
    size = wintypes.DWORD(len(path))
    if not query(int(process._handle), 0, path, ctypes.byref(size)):
        raise ctypes.WinError(ctypes.get_last_error())
    return Path(path.value).resolve(strict=True)


def validate_diagnostics(d):
    require(all(d["nativeValidation"+k] for k in ("Available","Enabled","ReadComplete")) and
            not any(d["nativeValidation"+k+"Count"] for k in ("Warning","Error","Corruption")) and
            not any(d["diffuseGI"+k] for k in ("Requested", "Completed", "FrameSequence", "Rays", "Hits",
                                                "InvalidSamples", "HistoryFrameSequence", "HistorySampled",
                                                "HistoryCommitted")) and not d["litReflectionRays"] and
            not any(d.get(k) for k in ("diffuseGIEnvironmentHistoryFrameSequence",
                    "diffuseGIEnvironmentHistorySampled", "diffuseGIEnvironmentHistoryCommitted",
                    "pointLightsEnabled", "pointLightCount", "pointLightRays", "pointLightVisible",
                    "pointLightTruncated", "pointBounce")) and
            d["renderSceneLightCount"] == d["renderSceneValueLightCount"] and d["renderSceneObjectCount"] > 0,
            "Native diagnostics, scene or execution mismatch")


def validate_work(scene, frame):
    require(frame["opaqueDraws"] > 0 and frame["visibleObjects"] > 0 and
            all(frame[k] is True for k in ("taaExecuted", "aoExecuted", "aoConsumed", "iblExecuted")) and
            (scene.name != "rainfall-gorge" or frame["vegetationVelocityDraws"] > 0),
            f"Missing visible work in {scene.name} tick {frame['tick']}")


def validate_scene(row, final):
    # Lighting diagnostics describe the final presented frame only. The gallery
    # has at most one directional source, and all its local lights are requested.
    require(row["objects"] == final["objects"] and row["lights"] == dict(
                total=final["lights"], directional=int(final["primaryDirectional"]),
                point=final["requestedPoint"], spot=final["requestedSpot"]),
            "Observer and renderer saw different objects or light types")


def validate_sample(scene, folder, settings, pins):
    stock.validate_native(folder)
    frames = stock.validate_window(scene, folder, settings, pins)
    report = read(folder / (scene.stem + ".json"))
    package = RELEASE / "Assets" / scene.package
    runtime = report["runtimeComposition"]
    assets = report["assets"]
    require(not report.get("showcaseTour", False) and Path(report["assetRoot"]) == package and
            Path(runtime["cookedResourceRoot"]) == package and not runtime["sourceShaderFallbackEnabled"] and
            all(runtime[k] for k in ("runtimeOnlyComposition", "qualifiedCookedShaderProvider", "cookedResourcePolicy"))
            and Counter(a["id"] for a in assets) == Counter(a["id"] for a in read(package/"catalog.json")["assets"])
            and all(a["verified"] and a["loaded"] and a["cook"]["accepted"] and
                    a["expectedContentIdentity"] == a["observedContentIdentity"] and
                    Path(a["assetRoot"]) == package and Path(a["path"]) in pins and
                    Path(a["catalogPath"]) == package/"catalog.json" for a in assets), "Unbound cooked assets")
    d = report["renderDiagnostics"]
    validate_diagnostics(d)
    require(len({f["requestId"] for f in frames}) == len(frames) and
            all(f["surfaceGeneration"] == frames[0]["surfaceGeneration"] > 0 and f["requestId"] > 0 and
                f["frameSequence"] > 0 for f in frames), "Incomplete capture window")
    for frame in frames:
        validate_work(scene, frame)
    execution = report["visualContractReceipt"]["renderExecutionReceipt"]
    lighting, ao = execution["lighting"], execution["ambientOcclusion"]
    require(lighting["iblExecutionReady"] and ao["executed"] and ao["lightingConsumerExecuted"] and
            (scene.name != "rainfall-gorge" or
             d.get("vegetationVelocityDraws", 0) == frames[-1]["vegetationVelocityDraws"]),
            "Final lighting or vegetation receipt disagrees with capture")
    final = dict(objects=d["renderSceneObjectCount"], lights=d["renderSceneLightCount"],
                 primaryDirectional=bool(lighting["primaryDirectionalLightId"]),
                 requestedPoint=lighting["pointLightRequestedCount"], requestedSpot=lighting["spotLightRequestedCount"])
    return frames, final


def launch(scene, folder, exe, commit, pins, limits):
    folder.mkdir()
    argv = arguments(scene, folder)
    settings = dict(RVX_VALIDATION_PRESET=stock.PRESET, RVX_VALIDATION_SOURCE_COMMIT=commit,
                    RVX_VALIDATION_RUN_ID=folder.parent.name+"-"+folder.name,
                    RVX_DX12_DEBUG_QUEUE_REPORT_PATH=str(folder/"native.json"))
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_", "GTEST_"))}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(lab.TREE/"vcpkg_installed/x64-windows/bin"), env["PATH"]])
    with (folder/"stdout.log").open("xb") as out, subprocess.Popen(
            argv, executable=str(exe), cwd=RELEASE, env={**env, **settings}, stdout=out,
            stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW) as child:
        try:
            actual = process_image(child)
            require(actual == exe and digest(actual) == pins[exe], "Unexpected child program")
            write(folder/"launch.json", dict(args=argv, settings=settings, cwd=str(RELEASE), pid=child.pid,
                  executable=str(actual), imageSHA256=pins[exe]))
            require(child.wait(timeout=600) == 0, f"Failed capture: {folder}")
        finally:
            if child.poll() is None:
                child.kill()
    log = (folder / "stdout.log").read_text(encoding="utf8")
    require(re.findall(r"Selected GPU: ([^\r\n]+)", log) == [GPU] and
            not re.search(r"\[(?:critical|error)\]", log, re.I), "Unexpected GPU or renderer error")
    frames, final = validate_sample(scene, folder, settings, pins)
    lines = [s for s in log.splitlines() if lab.MARKER in s]
    require(len(lines) == (0 if exe == STOCK else len(frames)), "Missing or unexpected observations")
    rows = []
    if lines:
        for line, frame in zip(lines, frames, strict=True):
            rows.append(decode(line, frame, rows[-1]["completion"] if rows else 0, limits))
        validate_scene(rows[-1], final)
    files = {p.name: digest(p) for p in folder.iterdir() if p.is_file()}
    return frames, rows, dict(files=files, final=final, imageSHA256=pins[exe])


def run(tag, host):
    require(__debug__ and os.name == "nt" and Path.cwd().resolve() == ROOT and HOME.resolve(strict=True) == HOME
            and all(re.fullmatch("[a-z][a-z0-9-]{0,28}", t) for t in (tag,host)), "Expected local Release tags")
    root = HOME / tag
    require(not os.path.lexists(root) and root.resolve() == root, "Preserve prior evidence")
    exe, pins = check_host(HOME / host)
    limits, commit = lab.limits(), lab.gorge.revision()
    pins.update(shader_pins())
    for scene in SCENES:
        pins.update(asset_pins(scene))
    for path in (Path(__file__).resolve(), *RELEASE.glob("*.dll")):
        pins[path] = digest(path)
    lab.verify_pins(pins)
    root.mkdir()
    report = dict(schema="RVX.SceneInventory.v1", passed=False, commit=commit, gpu=GPU, limits=limits,
                  fixtureVerify=dict(command=VERIFY_COMMAND, sha256=pins[SHADERS.with_suffix(".sha256")]),
                  scope="Independent manager preparation only. No AS build, GI dispatch, quality or speed claim.",
                  pins={str(p):h for p,h in pins.items()}, runs={})
    try:
        for scene in SCENES:
            print("Capturing", scene.name, flush=True)
            base, _, control = launch(scene, root/(scene.name+"-stock"), STOCK, commit, pins, limits)
            actual, rows, observer = launch(scene, root/(scene.name+"-observer"), exe, commit, pins, limits)
            require(control["final"] == observer["final"], "Different final scene diagnostics")
            images = stock.compare(scene, base, actual)
            report["runs"][scene.name] = dict(view=scene.view, stock=control, observer=observer,
                                              comparisons=images, observations=rows)
            print(scene.name, rows[-1]["instances"], rows[-1]["lights"], rows[-1]["overLimit"], flush=True)
        lab.verify_pins(pins)
        require(lab.gorge.revision() == commit and limits == lab.limits() and
                all(pins[p] == h for p,h in shader_pins().items()), "Changed run inputs")
        report["passed"] = True
    except Exception as error:
        report["failure"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        write(root/"result.json", report)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--host", required=True)
    run(**vars(cli.parse_args()))

"""Replay the Rainfall Gorge geometry experiment with exact native image controls."""

import argparse
import math
import os
from pathlib import Path
import re
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[3]
TOOLS = ROOT / "Tests/ProbeVisibilityValidation/Northline"
sys.path.insert(0, str(TOOLS))
import budget_stock as stock_control
from run import RELEASE, STOCK, TREE, digest, read, write


HOME = ROOT / "build/N0"
REFERENCE = Path(__file__).with_name("reference.json").resolve()
PRESET = "win_x64_release"
SCENE_ID = "rainfall-gorge"
ASSET_ID = "rainfall-gorge-v1"
PACKAGE = RELEASE / "Assets/RainfallGorgeCooked"
CATALOG = PACKAGE / "catalog.json"
MANIFEST = PACKAGE / "renderverse-samples.json"
STEM = f"{SCENE_ID}-deferred"
TICKS = (22, 23, 24)
SEED = 2713
STOCK_SHADERS = stock_control.SHADERS
NAME_PATTERN = r"[a-z][a-z0-9-]{0,47}"
RENDER_REPLAY_FIELDS = tuple(
    name for name in stock_control.WINDOW_FIELDS if name not in ("sceneRuntimeId", "cameraIdentity"))
ASSET_PINS = {
    CATALOG: "bdff99d2fa90fb3d33eee9f133b364c9ca33306f141d92e1a48f083daf025af5",
    MANIFEST: "922493ceff34e95b84d311831f89ba58a2615b71a3513543ec9f99398994343a",
    PACKAGE / ".rvx-rainfall-gorge-ready": "a3c7ee4fe0d8f3ba183e8e8eb0d1a7cb4bc5685a0f1d105f50a14eb6355fbf1a",
    PACKAGE / "Nature/heights.r16": "b04264a3ee761e28346cbe29697ec25be8f54202ab2db2bab9666ac60484d382",
    PACKAGE / "Nature/layout.json": "9d5ee7551851f0f79de40e5ada02c4e89db14cdca584f9702fde9413d659cc68",
    PACKAGE / "Nature/LICENSE.txt": "bb4182e253f999806fb13805c2510ce5b3dea89d51d67b1bd2ccc52d7c27ace9",
    PACKAGE / "Nature/material-sources.json": "ff9a71c057ec2250c2acedabe4817aa9e7cf2bbd102c8b5785fe06e6ead8f3f5",
    ROOT / "Samples/RenderVerseSamples/Showcases/RainfallGorge/Scene.json":
        "9d5ee7551851f0f79de40e5ada02c4e89db14cdca584f9702fde9413d659cc68",
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def verify_pins(pins):
    for path, checksum in pins.items():
        require(path.resolve(strict=True) == path and digest(path) == checksum, f"Input changed: {path}")


def revision():
    commit = subprocess.check_output(
        ["git", "-c", f"safe.directory={ROOT.as_posix()}", "rev-parse", "--verify", "HEAD"],
        cwd=ROOT, text=True).strip()
    require(re.fullmatch(r"[0-9a-f]{40}|[0-9a-f]{64}", commit), "Invalid source commit")
    return commit


def read_reference():
    reference = read(REFERENCE)
    require(reference["schema"] == "RVX.GorgeGeometry.Reference.v1" and reference["sample"] == SCENE_ID and
            reference["stockShaderRoot"] == STOCK_SHADERS.relative_to(TREE).as_posix() and
            set(reference["frames"]) == {"hero", "forest"}, "Invalid Gorge portable reference")
    for rows in reference["frames"].values():
        require([row["tick"] for row in rows] == list(TICKS) and
                all(set(row) == {*RENDER_REPLAY_FIELDS, "imageSha256"} and
                    re.fullmatch(r"[0-9a-f]{64}", row["imageSha256"]) for row in rows),
                "Invalid Gorge reference frame inventory")
    return reference


def launcher_pins(*scripts):
    sources = (REFERENCE, Path(__file__).resolve(), TOOLS / "budget_stock.py", TOOLS / "run.py", *scripts)
    return {path: digest(path) for path in sources}


def pinned_assets(view):
    verify_pins(ASSET_PINS)
    catalog = read(CATALOG)
    require({asset["id"] for asset in catalog["assets"]} == {ASSET_ID, "rainfall-gorge-environment-v1"},
            "Unexpected Gorge catalog asset inventory")
    payloads = {}
    for asset in catalog["assets"]:
        for row in asset["files"]:
            relative = Path(row["path"])
            require(not relative.is_absolute() and not relative.drive and ".." not in relative.parts and
                    relative.parts[0] == "cooked", f"Invalid Gorge asset path: {relative}")
            path = PACKAGE / relative
            require(path not in payloads and path.stat().st_size == row["byteCount"], f"Invalid Gorge asset: {path}")
            payloads[path] = row["sha256"]
    require(len(payloads) == 66 and set(payloads) == {p for p in (PACKAGE / "cooked").rglob("*") if p.is_file()},
            "Unexpected Gorge cooked file inventory")
    entries = [entry for entry in read(MANIFEST)["samples"] if entry["id"] == SCENE_ID]
    require(len(entries) == 1, "Missing Gorge Sample manifest entry")
    scene = entries[0]
    require(view in {item["id"] for item in scene["cameraBookmarks"]} and TICKS[-1] in scene["captureTicks"] and
            scene["fixedTime"] == {"numerator": 1, "denominator": 60, "deterministicSeed": SEED},
            f"The Gorge manifest does not declare the required view or capture timing: {view}")
    return {**ASSET_PINS, **payloads}


def pinned_shaders(reference, diagnostic_tag):
    marker = STOCK_SHADERS / ".rvx-gfx25-candidate-dx12-shaders"
    inventory = STOCK_SHADERS / "DX12"
    prior = {STOCK_SHADERS / name: value for name, value in reference["stockShaderInventory"].items()}
    stock = {path.name: value for path, value in prior.items()
             if path.parent == inventory and path.suffix == ".rvxshader"}
    require(len(stock) == 139 and set(prior) == {marker, *(inventory / name for name in stock)} and
            set(stock) == {path.name for path in inventory.glob("*.rvxshader")},
            "Unexpected accepted stock DX12 shader inventory")
    if diagnostic_tag is None:
        return STOCK_SHADERS, prior, []
    root = HOME / diagnostic_tag / "shaders"
    alternate = root / "DX12"
    require(alternate.resolve(strict=True) == alternate and
            {path.name for path in alternate.glob("*.rvxshader")} == set(stock),
            "Diagnostic DX12 shader inventory disagrees with stock")
    files = {path.name: digest(path) for path in alternate.glob("*.rvxshader")}
    expected = reference["diagnosticPixelCook"]
    changed = sorted(name for name, sha in files.items() if sha != stock[name])
    require(changed == expected["changedPrograms"], "Only the accepted isolated PSGBuffer program may differ")
    alternate_marker = root / marker.name
    pins = {**prior, alternate_marker: prior[marker], **{alternate / name: sha for name, sha in files.items()}}
    # Import on demand. The cook tool itself uses the stock path above.
    from gorge_pixel import validate_cook
    pins.update(validate_cook(root.parent, expected, inventory / changed[0], files))
    return root, pins, changed


def executable_for(host, pins):
    if host is None:
        return STOCK
    folder = HOME / host
    path = folder / "result.json"
    pins[path] = digest(path)
    result = read(path)
    exe = Path(result["image"])
    require(result["schema"] == "RVX.GorgeGeometry.Host.v1" and exe.parent == folder and exe.suffix == ".exe" and
            Path(result["stockPath"]) == STOCK and Path(result["argv0"]) == STOCK and Path(result["cwd"]) == RELEASE and
            result["stock"] == pins[STOCK], "Gorge instrumented host does not match the current stock image")
    pins[exe] = result["imageSHA256"]
    sources = {Path(name): sha for name, sha in result["sources"].items()}
    require(sources and result["objects"] and all(ROOT in source.parents for source in sources),
            "Missing or invalid Gorge host source identity")
    for unit in result["objects"].values():
        source, generated = Path(unit["source"]), Path(unit["generated"])
        require(ROOT in source.parents and generated.parent == folder, "Invalid Gorge host source paths")
        sources[source] = unit["sourceSHA256"]
        sources[generated] = unit["generatedSHA256"]
    pins.update(sources)
    return exe


def validate_window(directory, settings, shader_root, view, *, ticks=TICKS):
    report = read(directory / (STEM + ".json"))
    runtime = report["runtimeComposition"]
    require(report["schemaId"] == "RVX.SampleReport" and report["pass"] is True and
            report["validationRunId"] == settings["RVX_VALIDATION_RUN_ID"] and report["fallbackReasons"] == [] and
            report["sampleName"] == SCENE_ID and report["showcaseProfile"] == "realtime" and
            report["requestedBackend"] == report["backend"] == "dx12" and
            report["requestedRenderPath"] == report["actualRenderPath"] == "direct" and
            [report["width"], report["height"], report["quality"]] == [2560, 1440, "high"] and
            report["assetLoaded"] is True and report["assetId"] == ASSET_ID and
            Path(report["catalogPath"]) == CATALOG and Path(runtime["cookedShaderRoot"]) == shader_root and
            runtime["runtimeOnlyComposition"] is True and runtime["qualifiedCookedShaderProvider"] is True and
            runtime["cookedResourcePolicy"] is True and runtime["sourceShaderFallbackEnabled"] is False,
            "The executed Gorge visual configuration differs from the request")
    visual = report["visualContractReceipt"]
    require(visual["satisfied"] is True and visual["cameraBookmarkId"] == view and visual["captureTick"] == ticks[-1] and
            visual["deterministicSeed"] == SEED and [visual["fixedTimeNumerator"], visual["fixedTimeDenominator"]] == [1, 60] and
            visual["requestedPipeline"] == visual["observedPipeline"] == "deferred" and
            visual["manifestContentSha256"] == ASSET_PINS[MANIFEST], "The Gorge visual contract receipt is incomplete")
    execution = visual["renderExecutionReceipt"]
    scene = execution["viewIdentity"]["sceneRuntimeId"]
    camera = execution["viewIdentity"]["cameraEntityPacked"]
    require(all(execution[k] is True for k in ("available", "graphComposed", "executionSucceeded", "presented", "succeeded")) and
            execution["build"] == {"preset": PRESET, "sourceCommit": settings["RVX_VALIDATION_SOURCE_COMMIT"]} and
            visual["captureCarryingFrameSequence"] == execution["frameIdentity"]["frameSequence"] ==
            report["presentedFrameSequence"] and scene > 0 and camera > 0 and
            scene == visual["captureSceneRuntimeId"] and camera == visual["captureCameraEntityPacked"],
            "The Gorge final report lacks a matching render execution")

    window = read(directory / (STEM + "-window.json"))
    require(window["schema"] == "RVX.TemporalCaptureWindow" and window["schemaVersion"] == 1 and
            [window["width"], window["height"]] == [2560, 1440], "Wrong Gorge capture window schema or extent")
    frames = window["frames"]
    require(len(frames) == len(ticks) and frames[-1]["frameSequence"] == report["presentedFrameSequence"] and
            frames[0]["frameSequence"] > 0 and frames[0]["surfaceGeneration"] > 0,
            "The Gorge capture window lacks the expected frame sequence")
    for i, (tick, frame) in enumerate(zip(ticks, frames, strict=True)):
        require(frame["tick"] == tick and frame["frameSequence"] == frames[0]["frameSequence"] + i and
                frame["surfaceGeneration"] == frames[0]["surfaceGeneration"] and frame["sceneRuntimeId"] == scene and
                frame["cameraIdentity"] == camera and frame["fallbackUsed"] is False and frame["taaExecuted"] is True and
                all(math.isfinite(frame[key]) and abs(frame[key]) <= .5 for key in ("jitterX", "jitterY")) and
                frame["submission"] == {"selectedTier": "Direct", "executedTier": "Direct", "tierFallbackReason": "None",
                    "directOpaqueDraws": frame["opaqueDraws"], "indirectOpaqueBatches": 0, "indirectSourcePackets": 0},
                f"Invalid Gorge frame provenance or Direct execution at tick {tick}")
        name = STEM + (".ppm" if tick == ticks[-1] else f"-frame-{tick}.ppm")
        path = directory / name
        header = stock_control.PPM_HEADER
        require(frame["image"] == name and path.stat().st_size == len(header) + 2560 * 1440 * 3,
                f"Invalid Gorge image extent at tick {tick}")
        with path.open("rb") as stream:
            require(stream.read(len(header)) == header, f"Invalid Gorge PPM header at tick {tick}")
        require(digest(path) == frame["imageSha256"].lower(), f"Gorge image digest mismatch at tick {tick}")
    require(len({(frame["jitterX"], frame["jitterY"]) for frame in frames}) == len(ticks),
            "The Gorge temporal window lost its jitter progression")
    return frames


def reference_frames(mode, view, reference, pins, stock_prefix="stock"):
    if mode == "stock":
        return REFERENCE, reference["frames"][view]
    directory = HOME / f"{stock_prefix}-{view}"
    path = directory / "result.json"
    pins[path] = digest(path)
    evidence = read(path)
    require(evidence["schema"] == "RVX.GorgeGeometry.Capture.v1" and evidence["passed"] is True and
            evidence["mode"] == "stock" and evidence["view"] == view and evidence["changedPrograms"] == [] and
            evidence["stockSha256"] == evidence["executableSha256"] == pins[STOCK],
            "Invalid N0 stock comparison receipt")
    files = evidence["files"]
    names = {"launch.json", "native.json", "stdout.log", STEM + ".json", STEM + "-window.json",
             STEM + ".ppm", STEM + "-frame-22.ppm", STEM + "-frame-23.ppm"}
    require(set(files) == names, "Incomplete Gorge stock comparison evidence")
    baseline_pins = {directory / name: value for name, value in files.items()}
    verify_pins(baseline_pins)
    pins.update(baseline_pins)
    baseline = read(directory / "launch.json")
    settings = baseline["settings"]
    scene = stock_control.Scene(SCENE_ID, view, TICKS[-1], len(TICKS), PACKAGE.name, ASSET_ID, SEED)
    require(Path(baseline["executable"]) == STOCK and baseline["mode"] == "stock" and baseline["view"] == view and
            baseline["changedPrograms"] == [] and baseline["diagnosticShaderRoot"] is None and
            baseline["executableSha256"] == pins[STOCK] and baseline["args"] == stock_control.arguments(scene, directory) and
            settings == {"RVX_VALIDATION_PRESET": PRESET, "RVX_VALIDATION_SOURCE_COMMIT": evidence["sourceCommit"],
                         "RVX_VALIDATION_RUN_ID": f"n0-{directory.name}",
                         "RVX_DX12_DEBUG_QUEUE_REPORT_PATH": str(directory / "native.json")},
            "Stock comparison receipt does not identify the actual stock launch")
    actual_pins = {Path(name): checksum for name, checksum in baseline["inputPins"].items()}
    require(all(actual_pins.get(path) == sha for path, sha in pins.items()
                if path == STOCK or PACKAGE in path.parents or STOCK_SHADERS in path.parents),
            "Stock comparison was launched with different asset or shader inputs")
    stock_control.validate_native(directory)
    frames = validate_window(directory, settings, STOCK_SHADERS, view)
    require(evidence["frames"] == frames, "Stock comparison receipt does not match the actual capture window")
    compare_frames(frames, reference["frames"][view], False)
    return path, frames


def compare_frames(frames, baseline, diagnostic, *, omit_wall=False):
    comparisons = []
    for old, new in zip(baseline, frames, strict=True):
        tick = new["tick"]
        def expected(key):
            if omit_wall and key in ("visibleObjects", "opaqueDraws"):
                return old[key] - 1
            if omit_wall and key == "submission":
                return {**old[key], "directOpaqueDraws": old[key]["directOpaqueDraws"] - 1}
            return old[key]

        require(all(expected(key) == new[key] for key in RENDER_REPLAY_FIELDS),
                f"Gorge camera, draw work, or render history differed at tick {tick}")
        equal = old["imageSha256"].lower() == new["imageSha256"].lower()
        require(diagnostic or equal, f"Gorge stock pixels changed at tick {tick}")
        comparisons.append({"tick": tick, "stockImageSha256": old["imageSha256"].lower(),
                            "actualImageSha256": new["imageSha256"].lower(), "equal": equal})
    return comparisons


def run_gorge(tag, mode, view, host, diagnostic_shaders, stock_prefix="stock", *, order=None):
    require(__debug__ and os.name == "nt" and Path.cwd().resolve() == ROOT and HOME.resolve() == HOME,
            "Run from the RenderVerseX checkout root on Windows with assertions")
    require(all(re.fullmatch(NAME_PATTERN, name)
                for name in (tag, host, diagnostic_shaders, stock_prefix) if name is not None),
            "Expected local N0 directory tags")
    require((mode == "stock") == (host is None) and (diagnostic_shaders is None or mode in ("stats", "time")),
            "Stock uses the original host; diagnostics require an isolated stats or time capture")
    directory = HOME / tag
    if directory.exists():
        raise FileExistsError(f"Preserving {directory}")
    pins = {STOCK: digest(STOCK), **pinned_assets(view), **launcher_pins()}
    reference_data = read_reference()
    exe = executable_for(host, pins)
    shader_root, shader_pins, changed = pinned_shaders(reference_data, diagnostic_shaders)
    pins.update(shader_pins)
    reference, baseline = reference_frames(mode, view, reference_data, pins, stock_prefix)
    verify_pins(pins)
    commit = revision()
    scene = stock_control.Scene(SCENE_ID, view, TICKS[-1], len(TICKS), PACKAGE.name, ASSET_ID, SEED)
    args = stock_control.arguments(scene, directory)
    args[args.index("--cooked-shader-root") + 1] = str(shader_root)
    settings = {
        "RVX_VALIDATION_PRESET": PRESET, "RVX_VALIDATION_SOURCE_COMMIT": commit,
        "RVX_VALIDATION_RUN_ID": f"n0-{tag}", "RVX_DX12_DEBUG_QUEUE_REPORT_PATH": str(directory / "native.json"),
    }
    if host is not None:
        settings.update(RVX_N0_MODE=mode, RVX_N0_OUTPUT=str(directory / "queries.csv"))
    if order is not None:
        require(mode == "stats" and not changed, "Index capture needs unchanged shaders and counters")
        order.configure(directory, settings, pins)
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(TREE / "vcpkg_installed/x64-windows/bin"), env["PATH"]])
    directory.mkdir(parents=True, exist_ok=False)
    write(directory / "launch.json", dict(args=args, settings=settings, executable=str(exe),
          executableSha256=pins[exe], inputPins={str(path): value for path, value in pins.items()}, mode=mode,
          view=view, diagnosticShaderRoot=str(shader_root) if diagnostic_shaders else None, changedPrograms=changed))
    with (directory / "stdout.log").open("xb") as out:
        subprocess.run(args, executable=str(exe), cwd=RELEASE, env={**env, **settings},
                       stdout=out, stderr=subprocess.STDOUT, check=True, timeout=400)
    stock_control.validate_native(directory)
    require(not re.search(rb"\[(?:RHI|CORE|RENDER)\]\s+\[(?:error|critical)\]",
                          (directory / "stdout.log").read_bytes(), re.IGNORECASE),
            "The Gorge host logged a runtime or renderer error")
    frames = validate_window(directory, settings, shader_root, view)
    # Preserve a diagnostic candidate that failed optical equivalence, but
    # never classify changed pixels as an accepted match.
    compare_only = bool(changed) or (order is not None and order.variant in ("morton", "fine", "coarse"))
    omit_wall = getattr(order, "omit_wall", False)
    require(not omit_wall or (view == "forest" and not compare_only),
            "Only the Forest bound comparison may omit a wall with identical pixels")
    comparisons = compare_frames(frames, baseline, compare_only, omit_wall=omit_wall) if reference else []
    names = {"launch.json", "native.json", "stdout.log", STEM + ".json", STEM + "-window.json",
             STEM + ".ppm", STEM + "-frame-22.ppm", STEM + "-frame-23.ppm"}
    if mode in ("stats", "time"):
        names.add("queries.csv")
        require((directory / "queries.csv").stat().st_size > 0, "Empty Gorge GPU query output")
    if mode == "stats" and "DeferredRecipeFeatureAdapter" in read(HOME / host / "result.json")["objects"]:
        for frame in frames:
            for index, stride in enumerate((4, 4, 8, 4, 4)):
                name = f"gbuffer-{frame['requestId']}-{index}.bin"
                require((directory / name).stat().st_size == 2560 * 1440 * stride,
                        f"Wrong size for attachment {name}")
                names.add(name)
    if order is not None:
        names.update(order.check(directory, view, [row["frameSequence"] for row in frames], frames))
    observed = {file.name for file in directory.iterdir() if file.is_file()}
    require(names == observed, f"Unexpected Gorge output inventory: {names ^ observed}")
    verify_pins(pins)
    require(revision() == commit, "The source revision changed during the Gorge capture")
    status = "diagnostic-not-required" if changed else "matched" if reference else "baseline"
    if order is not None and not all(row["equal"] for row in comparisons):
        status = "changed"
    write(directory / "result.json", dict(schema="RVX.GorgeGeometry.Capture.v1", passed=True, mode=mode,
          view=view, sourceCommit=commit, stockSha256=pins[STOCK], executableSha256=pins[exe], changedPrograms=changed,
          frames=frames, imageParity={"status": status, "reference": str(reference) if reference else None,
                                      "referenceSha256": pins[reference] if reference else None,
                                      "comparisons": comparisons},
          files={name: digest(directory / name) for name in sorted(names)}))
    print(f"{tag}: ticks 22–24 validated, image parity {status}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--mode", choices=("stock", "none", "stats", "time"), required=True)
    parser.add_argument("--view", choices=("hero", "forest"), required=True)
    parser.add_argument("--host", help="Existing build/N0 host tag, required for instrumented modes")
    parser.add_argument("--diagnostic-shaders", help="Separate build/N0 cook tag for stats/time with pixel parity exempt")
    parser.add_argument("--stock-prefix", default="stock", help="Stock control tag prefix for instrumented comparisons")
    run_gorge(**vars(parser.parse_args()))

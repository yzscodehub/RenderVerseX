"""Publish lossless launcher PNGs from a complete set of verified local hero captures."""

import argparse
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
import re
import uuid


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def read_study(directory, catalog):
    study_path = directory / "study.json"
    study = json.loads(study_path.read_bytes())
    if (study["schema"] != "RVX.RealSceneStudy" or study["schemaVersion"] != 1
            or study["runId"] != directory.name or study["probe"] != "none"
            or study.get("view") != "hero" or study.get("showcaseTour", False)
            or study.get("showcaseProfile") not in ("realtime", "cinematic")
            or not study["results"] or (study["width"], study["height"]) != (2560, 1440)):
        raise ValueError(f"Expected a fixed showcase hero capture in {directory}")
    for result in study["results"]:
        scene = result["scene"]
        if scene not in catalog or result["pipeline"] != "deferred":
            raise ValueError(f"Unexpected scene or pipeline in {directory}")
        stem = f"{scene}-deferred"
        ppm = directory / f"{stem}.ppm"
        report_path = directory / f"{stem}.json"
        native_path = directory / f"{stem}-native.json"
        for path, key in ((ppm, "imageSha256"), (report_path, "reportSha256"), (native_path, "nativeSha256")):
            if sha256(path) != result[key].lower():
                raise ValueError(f"Capture hash mismatch for {path}")
        report = json.loads(report_path.read_bytes())
        native = json.loads(native_path.read_bytes())
        if (report.get("roomGlobalIBL", False) != study.get("roomGlobalIBL", False)
                or result.get("roomGlobalIBL", False) != study.get("roomGlobalIBL", False)
                or report["renderDiagnostics"].get("deferredInstancing", {}).get("requested", False)
                != study.get("deferredInstancing", False)):
            raise ValueError(f"Study and host diagnostics disagree for {scene}")
        receipt = report["visualContractReceipt"]
        execution = receipt["renderExecutionReceipt"]
        if study["backend"] == "dx12":
            enabled = native["schema"] == "RVX.DX12DebugQueue" and native["debugLayerEnabled"]
        elif study["backend"] == "vulkan":
            enabled = (native["schema"] == "RVX.VulkanValidation" and native["validationEnabled"]
                       and native["messengerCreated"])
        else:
            raise ValueError(f"Unknown graphics backend for {scene}")
        if not enabled or not native["available"] or not native["readComplete"] or native["schemaVersion"] != 1:
            raise ValueError(f"Native diagnostics unavailable for {scene}")
        if (not report["pass"] or not native["passed"] or native["warningCount"] or native["errorCount"]
                or native.get("corruptionCount", 0) or report["fallbackReasons"]
                or report["sampleName"] != scene or report["validationRunId"] != result["runId"]
                or report["showcaseProfile"] != study["showcaseProfile"]
                or report["backend"] != study["backend"] or report["actualRenderPath"] != "direct"
                or (report["width"], report["height"]) != (2560, 1440)
                or receipt["cameraBookmarkId"] != "hero" or not receipt["satisfied"]
                or receipt["captureTick"] != study["captureTick"] or receipt["observedPipeline"] != "deferred"
                or execution["resolvedRecipe"] != "deferred" or execution["viewIdentity"]["role"] != "main"
                or execution["viewIdentity"]["subViewIndex"] != 0 or execution["backend"] != study["backend"]
                or not execution["presented"] or not execution["succeeded"] or not execution["executionSucceeded"]
                or execution["frameIdentity"]["frameSequence"] != report["presentedFrameSequence"]
                or receipt["captureCarryingFrameSequence"] != report["presentedFrameSequence"]):
            raise ValueError(f"Incomplete presentation or native validation for {scene}")
        yield scene, ppm, dict(study=directory.name, studySha256=sha256(study_path),
                               imageSha256=result["imageSha256"], profile=study["showcaseProfile"],
                               backend=study["backend"], tick=receipt["captureTick"],
                               executableSha256=study["executableSha256"], catalogSha256=result["catalogSha256"])


def require_gallery_capture(directory, study):
    # Optional experiment switches can change the image without changing the
    # showcase name, profile or camera. Keep those captures in the lab.
    switches = ("shaderRootOverride", "roomSettingsOverride", "roomGlobalIBL",
                "roomGISsr", "deferredInstancing", "instancingDisabled", "captureWindow")
    if any(study.get(key) for key in switches) or study.get("roomGIView", "beauty") != "beauty":
        raise ValueError(f"Experimental capture cannot be a launcher preview: {directory}")
    for result in study["results"]:
        stem = f"{result['scene']}-{result['pipeline']}"
        launch = json.loads((directory / f"{stem}-launch.json").read_bytes())
        args = launch["arguments"]
        if (launch["runId"] != result["runId"] or launch["exitCode"] != 0
                or launch["executableSha256"].lower() != study["executableSha256"].lower()
                or not isinstance(args, list) or args.count("--cooked-shader-root") != 1 or any(
                    arg in args for arg in ("--instancing", "--deferred-instancing", "--capture-window",
                                            "--room-global-ibl", "--room-gi", "--room-gi-ssr",
                                            "--room-gi-view", "--room-gi-seed", "--room-exposure-ev100"))):
            raise ValueError(f"Expected a default showcase launch in {directory}")
        start = args.index("--cooked-shader-root") + 1
        if args[start:start+1] != [study["cookedShaderRoot"]]:
            raise ValueError(f"Shader root differs from recorded launch in {directory}")


def stage(build, studies):
    from PIL import Image

    build = build.resolve(strict=True)
    if not (build / "CMakeCache.txt").is_file():
        raise ValueError("Choose a configured build directory")
    catalog_file = Path(__file__).resolve().parents[1] / "Showcases/ShowcaseCatalog.json"
    catalog = {item["id"]: item["preview"] for item in json.loads(catalog_file.read_bytes())["scenes"]
               if item["group"] == "showcase"}
    sources = {}
    for directory in studies:
        directory = directory.resolve(strict=True)
        study = json.loads((directory / "study.json").read_bytes())
        verified = list(read_study(directory, catalog))
        require_gallery_capture(directory, study)
        if study != json.loads((directory / "study.json").read_bytes()):
            raise ValueError(f"Study changed during preview verification: {directory}")
        for scene, ppm, metadata in verified:
            if (scene in sources or not re.fullmatch("[a-z0-9-]+", scene)
                    or catalog[scene] != f"RealScene/Previews/{scene}.png"):
                raise ValueError(f"Duplicate or invalid gallery entry for {scene}")
            sources[scene] = (ppm, metadata)
    if sources.keys() != catalog.keys():
        raise ValueError(f"Missing showcases: {sorted(catalog.keys() - sources.keys())}")
    target = build / "RealScene/Previews"
    if target.resolve() != target:
        raise ValueError("Preview directory may not traverse links")
    target.mkdir(parents=True, exist_ok=True)
    index = {}
    # On Windows a private TemporaryDirectory can leave moved PNGs
    # inaccessible to the desktop account. Inherit the launcher's parent ACL.
    with ExitStack() as cleanup:
        scratch = target / f".preview-{uuid.uuid4().hex}"
        scratch.mkdir()
        cleanup.callback(scratch.rmdir)
        for scene, (ppm, metadata) in sorted(sources.items()):
            png = scratch / f"{scene}.png"
            cleanup.callback(png.unlink, missing_ok=True)
            with Image.open(ppm, formats=["PPM"]) as frame:
                if frame.mode != "RGB" or frame.size != (2560, 1440):
                    raise ValueError(f"Unexpected frame format: {ppm}")
                frame.save(png)
                with Image.open(png) as decoded:
                    if decoded.tobytes() != frame.tobytes() or sha256(ppm) != metadata["imageSha256"].lower():
                        raise ValueError(f"Frame changed during staging: {ppm}")
            index[scene] = dict(metadata, pngSha256=sha256(png))
        manifest = scratch / "previews.json"
        cleanup.callback(manifest.unlink, missing_ok=True)
        manifest.write_text(json.dumps(index, indent=2) + "\n", encoding="utf-8")
        for scene in index:
            (scratch / f"{scene}.png").replace(target / f"{scene}.png")
        manifest.replace(target / manifest.name)
    print(target / "previews.json")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("studies", type=Path, nargs="+", help="Capture directories with study.json")
    args = parser.parse_args()
    stage(args.build_dir, args.studies)

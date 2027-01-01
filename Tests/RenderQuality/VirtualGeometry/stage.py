"""Generate a fresh virtual geometry workload, cook it and admit its model catalog."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import re
import shutil
import subprocess

import cooked
import fixture

ROOT = Path(__file__).resolve().parents[3]
HOME = ROOT / "build/VG"
TREE = ROOT / "build/win_x64_release"
COOK = TREE / "Source/Programs/RVXCook/Release/RVXCook.exe"
WRITER = TREE / "Samples/Common/Release/RVXSampleCookedCatalogWriter.exe"
LICENSE = ROOT / "Samples/RenderVerseSamples/Assets/LICENSE.generated-fixtures.txt"


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def save(path, data):
    with path.open("x", encoding="utf-8") as stream:
        json.dump(data, stream, allow_nan=False, indent=2, sort_keys=True)
        stream.write("\n")


def route(bounds, last_origin):
    """Right handed, Y up, metres. Explicit per-tick poses avoid interpolation across cuts."""
    lower, upper = bounds
    center = [(a + b) / 2 for a, b in zip(lower, upper)]
    radius = math.dist(lower, upper) / 2
    if not math.isfinite(radius) or radius <= 0:
        raise ValueError("Invalid scene extent")
    cx, _, cz = center
    y = upper[1]
    near = [lower[0]+16, y+6, lower[2]+24]
    target = [lower[0]+16, center[1], lower[2]+12]
    x, _, z = last_origin
    keys = [
        (1, "overview", [cx, y+radius, cz+2*radius], center),
        (60, "overview", [cx, y+radius, cz+2*radius], center),
        (240, "approach", near, target),
        (300, "near", near, target),
        (315, "turn", near, [near[0]+12, center[1], near[2]]),
        (330, "turn", near, [near[0], center[1], near[2]+12]),
        (331, "teleport", [x+20, y+5, z+24], [x+16, center[1], z+14]),
        (420, "recover", [cx, y+radius, cz+2*radius], center),
    ]
    rows = []
    for i, (end, phase, eye, look) in enumerate(keys):
        start, _, last_eye, last_look = keys[max(0, i-1)]
        for tick in range(start+int(i > 0), end+1):
            t = 1 if end == start else (tick-start)/(end-start)
            def lerp(a, b):
                return [x+(z-x)*t for x, z in zip(a, b)]
            rows.append(dict(tick=tick, phase=phase, cut=tick in (1, 331),
                             eye=lerp(last_eye, eye), target=lerp(last_look, look)))
    return dict(width=2560, height=1440, fps=60, verticalFovDegrees=60, poses=rows)


def execute(args, log):
    with log.open("xb") as stream:
        subprocess.run(args, stdout=stream, stderr=subprocess.STDOUT, check=True, timeout=1800)


def stage(tag, cells, tiles, copies):
    if not re.fullmatch(r"[a-z][a-z0-9-]{0,45}", tag) or HOME.resolve() != HOME:
        raise ValueError("Expected a local build/VG tag")
    folder = HOME/tag
    folder.mkdir(parents=True, exist_ok=False)
    source = folder/"source"
    summary = fixture.generate(source, cells, tiles, copies)
    expected = 2*cells*cells*tiles
    if summary != fixture.validate(source) or (summary["uniqueTriangles"], summary["expandedTriangles"]) != (
            expected, expected*copies):
        raise ValueError("Geometry round trip failed")
    last = json.loads((source/"scene.gltf").read_bytes())["nodes"][-1]
    save(folder/"route.json", route(summary["bounds"], last["translation"]))
    package = folder/"package"
    package.mkdir()
    shutil.copyfile(LICENSE, package/LICENSE.name)
    asset = f"vg-{cells}-{tiles}-{copies}-v1"
    output = package/"cooked"/asset
    output.parent.mkdir()
    manifest = output/"CookManifest.rvxmanifest"
    catalog = package/"catalog.json"
    save(catalog, dict(schemaId="RVX.SampleAssetCatalog", schemaVersion=4, assets=[]))
    execute([COOK, "--source", source, "--output", output, "--manifest", manifest,
             "--model-only", "--non-recursive", "--fail-on-errors"], folder/"cook.log")
    execute([WRITER, "--input-catalog", catalog, "--output-catalog", catalog,
             "--asset-root", package, "--source-root", source, "--manifest", manifest,
             "--cooked-root", output, "--cooked-root-relative", f"cooked/{asset}",
             "--asset-id", asset, "--asset-kind", "model", "--asset-path-relative", f"cooked/{asset}/scene.rva",
             "--source-path", "scene.gltf", "--source-name", "Virtual geometry rock field",
             "--source-uri", "urn:rvx:"+asset, "--source-version", "1",
             "--attribution", "Generated test geometry by RenderVerseX contributors.",
             "--modification-notice", "Deterministic procedural grid generated locally.",
             "--derived-from", asset+"-source", "--generation-recipe", asset,
             "--usage-policy", "optional-nightly", "--qualification-eligible", "false"], folder/"writer.log")
    entry, = json.loads(catalog.read_bytes())["assets"]
    artifact = output/"scene.rva"
    if entry["id"] != asset or entry["contentIdentity"]["digest"] != digest(artifact):
        raise ValueError("Cooked model identity mismatch")
    mesh = output/"scene.rvdeps/meshes.rva"
    geometry = cooked.audit(artifact, mesh, summary)
    dependencies = []
    for item in entry["files"]:
        path = (package/item["path"]).resolve(strict=True)
        if not path.is_relative_to(package) or path.stat().st_size != item["byteCount"] or digest(path) != item["sha256"]:
            raise ValueError("Invalid cooked package dependency")
        dependencies.append(path)
    report = dict(schema="RVX.VirtualGeometry.Workload.v1", source=summary, asset=asset,
                  cooked=geometry, packageBytes=entry["assetContentId"]["byteCount"], files={
                      p.relative_to(ROOT).as_posix(): digest(p) for p in (
                          COOK, WRITER, LICENSE, Path(__file__).resolve(), Path(fixture.__file__).resolve(),
                          source/"scene.bin", source/"scene.gltf", catalog, package/LICENSE.name, Path(cooked.__file__).resolve(),
                          *dependencies, folder/"route.json")})
    save(folder/"report.json", report)
    print(asset, expected, "source triangles,", expected*copies, "expanded,", geometry["meshBytes"], "mesh bytes")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    for key in ("cells", "tiles", "copies"):
        parser.add_argument("--"+key, type=int, required=True)
    stage(**vars(parser.parse_args()))

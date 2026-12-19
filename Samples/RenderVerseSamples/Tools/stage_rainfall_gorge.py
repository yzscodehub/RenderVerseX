#!/usr/bin/env python3
"""Build and publish the original Rainfall Gorge cooked package offline."""

import argparse
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import sys
import tempfile
import uuid

SAMPLES = Path(__file__).resolve().parents[1]
REPO = SAMPLES.parents[1]
MANIFEST = SAMPLES / "Manifests/renderverse-samples.json"
SCRIPT = REPO / "Scripts/Assets/generate_rainfall_gorge.py"
LAYOUT = SAMPLES / "Showcases/RainfallGorge/Scene.json"
SOURCE_HELPERS = (SCRIPT.with_name("rainfall_gorge_sources.py"), SCRIPT.with_name("fetch_rainfall_gorge_geology.py"))
CATALOG_HELPER = SCRIPT.with_name("generate_external_asset_catalog_v4.py")
PACKAGE = "RainfallGorgeCooked"
MARKER = ".rvx-rainfall-gorge-ready"
SOURCES = (
    ("model", "rainfall-gorge-v1", "scene.gltf", "rainfall-gorge-source"),
    ("sky", "rainfall-gorge-environment-v1", "gorge.hdr", "rainfall-gorge-sky-source"),
)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def parse(path):
    return json.loads(path.read_bytes())


def write_json(path, value):
    path.write_bytes((json.dumps(value, indent=2) + "\n").encode("utf-8"))


def check_file(root, value):
    relative = PurePosixPath(value)
    if (relative.is_absolute() or ".." in relative.parts or str(relative) != value or
            "\\" in value or ":" in value):
        raise ValueError(f"Invalid package-relative path: {value}")
    candidate = root / relative
    if candidate.resolve(strict=True) != candidate or not candidate.is_file():
        raise ValueError(f"Package file does not resolve within its published root: {value}")
    return candidate


def validate_package(package, expected):
    catalog = parse(package / "catalog.json")
    if (catalog["schemaId"], catalog["schemaVersion"]) != ("RVX.SampleAssetCatalog", 4):
        raise ValueError("Expected a cooked sample catalog v4")
    assets = catalog["assets"]
    if sorted(entry["id"] for entry in assets) != sorted(row[1] for row in SOURCES):
        raise ValueError("Rainfall Gorge requires one model and one environment")
    for entry in assets:
        prefix = f"cooked/{entry['id']}/"
        if entry["cook"]["packageOnly"] is not True or not entry["files"]:
            raise ValueError(f"Expected an admitted cooked-only asset: {entry['id']}")
        license_path = entry["license"]["file"]
        records = {record["path"] for record in entry["files"]}
        if entry["license"]["spdxId"] != "CC0-1.0" or license_path not in records or entry["path"] not in records:
            raise ValueError(f"Incomplete source and license provenance for {entry['id']}")
        for record in entry["files"]:
            if not record["path"].startswith(prefix):
                raise ValueError(f"Cooked dependency outside its asset directory: {record['path']}")
            file = check_file(package, record["path"])
            if file.stat().st_size != record["byteCount"] or digest(file) != record["sha256"]:
                raise ValueError(f"Cooked dependency differs from its recorded identity: {file}")
    if digest(package / "catalog.json") != expected["catalogSha256"]:
        raise ValueError("Cooked catalog no longer matches its publication marker")
    if digest(package / "renderverse-samples.json") != expected["inputs"]["manifest"]:
        raise ValueError("Staged sample manifest no longer matches its publication marker")
    for name, sha in expected["nature"].items():
        if digest(check_file(package, name)) != sha:
            raise ValueError(f"Nature source data has changed: {name}")
    if "pineForestArchive" in expected["inputs"]:
        check_canopy_layout(parse(package / "Nature/material-sources.json"), expected["inputs"])


def check_canopy_layout(provenance, inputs):
    if provenance.get("nearCanopyLayout") != inputs["nearCanopyLayout"]:
        raise ValueError("Published near canopy layout does not match the admitted recipe")


@contextmanager
def publish_lock(assets):
    with (assets / ".rainfall-gorge-publish.lock").open("a+b") as stream:
        if sys.platform == "win32":
            import msvcrt

            stream.seek(0)
            msvcrt.locking(stream.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl

            fcntl.flock(stream.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield


@contextmanager
def staging_package(assets):
    # A normal mkdir inherits the packaged host's desktop ACL on Windows.
    path = assets / f".rg-{uuid.uuid4().hex[:12]}"
    path.mkdir()
    try:
        yield path
    finally:
        if path.exists():
            if path.resolve(strict=True) != path or path.parent != assets:
                raise ValueError(f"Unexpected staging path: {path}")
            shutil.rmtree(path)


def cook_asset(cook, writer, source, package, profile, source_spec):
    folder, identifier, input_file, source_id = source_spec
    source_root = source / folder
    catalog = parse(source_root / "catalog.json")
    entry, = catalog["assets"]
    if entry["path"] != input_file or entry["id"] != source_id:
        raise ValueError(f"Unexpected generator result: {source_root}")
    kind = "model" if folder == "model" else "environment"
    output = package / "cooked" / identifier
    receipt = output / "CookManifest.rvxmanifest"
    extra = ["--model-only"] if kind == "model" else ["--profile", profile]
    subprocess.run([cook, "--source", source_root, "--output", output, "--manifest", receipt,
                    "--non-recursive", "--fail-on-errors", *extra], check=True)
    shader_independent_path = f"cooked/{identifier}/{Path(input_file).stem}.rva"
    subprocess.run([
        writer, "--input-catalog", package / "catalog.json", "--output-catalog", package / "catalog.json",
        "--source-catalog", source_root / "catalog.json", "--asset-root", package, "--source-root", source_root,
        "--manifest", receipt, "--cooked-root", output, "--cooked-root-relative", f"cooked/{identifier}",
        "--asset-id", identifier, "--asset-kind", kind, "--asset-path-relative", shader_independent_path,
        "--source-path", input_file, "--source-name", entry["source"]["name"],
        "--source-uri", entry["source"]["uri"], "--source-version", entry["source"]["version"],
        "--attribution", entry["attribution"], "--modification-notice", entry["modificationNotice"],
        "--derived-from", source_id, "--generation-recipe", "rainfall-gorge-cook-v1",
        "--usage-policy", "optional-nightly", "--qualification-eligible", "false",
    ], check=True)


def stage(build, config, cook=None, writer=None, pine_forest_archive=None, pine_forest_trees=None,
          pine_forest_details=None, geology_root=None, pine_forest_distant=None, near_canopy_layout="layered"):
    if near_canopy_layout not in ("layered", "crossed"):
        raise ValueError("Unknown near canopy layout")
    if near_canopy_layout == "crossed" and not pine_forest_trees:
        raise ValueError("Crossed canopy requires --pine-forest-trees")
    build = build.resolve(strict=True)
    if not (build / "CMakeCache.txt").is_file():
        raise ValueError(f"Expected a configured build tree: {build}")
    if config and (Path(config).name != config or config in (".", "..")):
        raise ValueError("Expected a simple build configuration name")
    assets = (build / "Samples/RenderVerseSamples" / config / "Assets").resolve(strict=True)
    if not assets.is_dir() or not assets.is_relative_to(build):
        raise ValueError(f"Asset directory lies outside the build tree: {assets}")
    ext = ".exe" if sys.platform == "win32" else ""
    cook = (cook or build / "Source/Programs/RVXCook" / config / f"RVXCook{ext}").resolve(strict=True)
    writer = (writer or build / "Samples/Common" / config / f"RVXSampleCookedCatalogWriter{ext}").resolve(strict=True)
    manifest = MANIFEST.read_bytes()
    scenario = next((item for item in json.loads(manifest)["samples"] if item["id"] == "rainfall-gorge"), None)
    if scenario is None or sorted(scenario["cookedAssetIds"]) != sorted(row[1] for row in SOURCES):
        raise ValueError("The sample manifest must declare the exact Rainfall Gorge asset set")
    inputs = {
        "manifest": hashlib.sha256(manifest).hexdigest(),
        "nearCanopyLayout": near_canopy_layout,
        "recipe": digest(Path(__file__)),
        "generator": digest(SCRIPT),
        "layout": digest(LAYOUT),
        "catalogHelper": digest(CATALOG_HELPER),
        "cooker": digest(cook),
        "catalogWriter": digest(writer),
        "sourceHelpers": {script.name: digest(script) for script in SOURCE_HELPERS},
    }
    pine_args = []
    if pine_forest_trees is not None:
        if pine_forest_archive is None:
            raise ValueError("The Pine Forest triangle export requires --pine-forest-archive")
        pine_forest_trees = pine_forest_trees.resolve(strict=True)
        inputs["pineForestTrees"] = {
            "sha256": digest(pine_forest_trees), "byteCount": pine_forest_trees.stat().st_size,
        }
        pine_args.extend(["--pine-forest-trees", pine_forest_trees])
    if pine_forest_distant:
        if not pine_forest_trees:
            raise ValueError("A near-tree export is required with --pine-forest-distant")
        pine_forest_distant = pine_forest_distant.resolve(strict=True)
        inputs["distantTrees"] = {"sha256": digest(pine_forest_distant),
                                 "byteCount": pine_forest_distant.stat().st_size}
        pine_args.extend(["--pine-forest-distant", pine_forest_distant])
    if (pine_forest_details or geology_root) and not pine_forest_archive:
        raise ValueError("Bank and terrain scans require --pine-forest-archive")
    if pine_forest_details:
        pine_forest_details = pine_forest_details.resolve(strict=True)
        inputs["pineForestDetails"] = {
            "sha256": digest(pine_forest_details), "byteCount": pine_forest_details.stat().st_size,
        }
        pine_args.extend(["--pine-forest-details", pine_forest_details])
    if pine_forest_archive is not None:
        pine_forest_archive = pine_forest_archive.resolve(strict=True)
        # Match the generator's archive verification before using a cached cook.
        sys.path.insert(0, str(SCRIPT.parent))
        from generate_rainfall_gorge import verify_pine_forest_archive

        with pine_forest_archive.open("rb") as archive:
            inputs["pineForestArchive"] = verify_pine_forest_archive(archive)
        pine_args.extend(["--pine-forest-archive", pine_forest_archive])
    if geology_root:
        from rainfall_gorge_sources import Geology

        geology_root = geology_root.resolve(strict=True)
        inputs["geology"] = Geology(geology_root).manifest
        pine_args.extend(["--geology-root", geology_root])
    target = assets / PACKAGE
    with publish_lock(assets):
        previous = None
        if target.exists() or target.is_symlink():
            if target.resolve(strict=True) != target:
                raise ValueError(f"Unequal published package path: {target}")
            previous = parse(check_file(target, MARKER))
            if previous["schema"] != "RVX.RainfallGorgePublication" or previous["version"] != 1:
                raise ValueError(f"Unrecognized publication marker: {target}")
            if previous["inputs"] == inputs:
                validate_package(target, previous)
                print(f"Verified existing {target}")
                return
        # Use an Assets-local publication directory so the resulting package
        # inherits the same permissions as the installed sample.
        with tempfile.TemporaryDirectory(prefix="GorgeSource-", dir=build) as source_directory, staging_package(assets) as package:
            source = Path(source_directory)
            subprocess.run([sys.executable, "-B", SCRIPT, "--output", source,
                            "--near-canopy-layout", near_canopy_layout, *pine_args], check=True)
            profile = source / "gorge-sky.rvxprofile"
            (package / "cooked").mkdir()
            profile.write_bytes(b"RVX_COOK_PROFILE_V1\nenvironment.quality=high\n")
            write_json(package / "catalog.json", {"schemaId": "RVX.SampleAssetCatalog", "schemaVersion": 4, "assets": []})
            for spec in SOURCES:
                cook_asset(cook, writer, source, package, profile, spec)
            nature = package / "Nature"
            nature.mkdir()
            sidecars = ["heights.r16", "layout.json", "LICENSE.txt"]
            if pine_args:
                provenance = parse(source / "material-sources.json")
                check_canopy_layout(provenance, inputs)
                recorded = dict(provenance["archive"])
                trees = recorded.pop("treeGeometry", None)
                bank = recorded.pop("bankGeometry", None)
                far = recorded.pop("distantGeometry", None)
                if (recorded != inputs["pineForestArchive"] or trees != inputs.get("pineForestTrees")
                        or bank != inputs.get("pineForestDetails") or far != inputs.get("distantTrees")
                        or provenance.get("geology") != inputs.get("geology")):
                    raise ValueError("Consumed Pine Forest materials do not match the admitted archive")
                sidecars.append("material-sources.json")
            for name in sidecars:
                (nature / name).write_bytes((source / name).read_bytes())
            expected = {
                "schema": "RVX.RainfallGorgePublication",
                "version": 1,
                "inputs": inputs,
                "catalogSha256": digest(package / "catalog.json"),
                "nature": {f"Nature/{name}": digest(nature / name) for name in sidecars},
            }
            if (MANIFEST.read_bytes() != manifest or digest(LAYOUT) != inputs["layout"] or
                    digest(SCRIPT) != inputs["generator"] or
                    any(digest(p) != inputs["sourceHelpers"][p.name] for p in SOURCE_HELPERS)):
                raise ValueError("Sample manifest or authoring inputs changed during the cook")
            (package / "renderverse-samples.json").write_bytes(manifest)
            write_json(package / MARKER, expected)
            validate_package(package, expected)
            backup = None
            if previous is not None:
                if target.resolve(strict=True) != target or parse(check_file(target, MARKER)) != previous:
                    raise ValueError(f"Rainfall Gorge changed during staging: {target}")
                backup = assets / f"{PACKAGE}.previous-{uuid.uuid4().hex}"
                target.rename(backup)
            elif target.exists() or target.is_symlink():
                raise ValueError(f"Rainfall Gorge destination appeared during staging: {target}")
            try:
                package.rename(target)
            except OSError:
                if backup is not None and not target.exists():
                    backup.rename(target)
                raise
    print(f"Published verified Rainfall Gorge model and sky at {target}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=REPO / "build/win_x64_debug")
    parser.add_argument("--config", default="Debug", help="Executable subdirectory, or empty for single-config builds")
    parser.add_argument("--cook", type=Path)
    parser.add_argument("--catalog-writer", type=Path)
    parser.add_argument("--pine-forest-archive", type=Path, help="Verified local CC0 Pine Forest archive from Poly Haven")
    parser.add_argument("--pine-forest-trees", type=Path, help="Optional local Pine Forest triangle export in NPZ form")
    parser.add_argument("--pine-forest-details", type=Path, help="Stream bank meshes and linear sky export")
    parser.add_argument("--pine-forest-distant", type=Path, help="Stamped far-tree atlas and mesh geometry")
    parser.add_argument("--near-canopy-layout", choices=("layered", "crossed"), default="layered",
                        help="Keep four near twig directions or select two orthogonal double layers")
    parser.add_argument("--geology-root", type=Path, help="Offline folder with pinned Poly Haven cliff and beach scans")
    try:
        args = parser.parse_args()
        stage(args.build_dir, args.config, args.cook, args.catalog_writer,
              args.pine_forest_archive, args.pine_forest_trees, args.pine_forest_details, args.geology_root,
              args.pine_forest_distant, args.near_canopy_layout)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")

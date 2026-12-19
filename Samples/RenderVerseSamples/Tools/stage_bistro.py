"""Stage a licensed Bistro model and the existing courtyard environment for the cooked host."""

import argparse
import hashlib
import json
import re
import shutil
import subprocess
import sys
import uuid
from contextlib import contextmanager
from pathlib import Path, PurePosixPath

REPO = Path(__file__).resolve().parents[3]
MANIFEST = REPO / "Samples/RenderVerseSamples/Manifests/renderverse-samples.json"
SOURCE_ID = "bistro-source"
MODEL_ID = "bistro-v1"
ENVIRONMENT_ID = "courtyard-environment-v1"
ASSET_IDS = {MODEL_ID, ENVIRONMENT_ID}
MARKER = ".rvx-bistro-ready"
SAMPLE_MANIFEST = "renderverse-samples.json"
INPUT_KEYS = {"sourceCatalog", "courtyardCatalog", "sampleManifest", "cooker", "catalogWriter", "recipe"}


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def read_catalog(path):
    catalog = json.loads(path.read_bytes())
    if (catalog["schemaId"], catalog["schemaVersion"]) != ("RVX.SampleAssetCatalog", 4):
        raise ValueError(f"Expected a version 4 sample asset catalog at {path}")
    return catalog


def contained_file(root, path):
    relative = PurePosixPath(path)
    if (relative.is_absolute() or ".." in relative.parts or relative.as_posix() != path
            or "\\" in path or ":" in path):
        raise ValueError(f"Invalid catalog path: {path}")
    result = (root / relative).resolve(strict=True)
    if not result.is_relative_to(root) or not result.is_file():
        raise ValueError(f"Catalog file is outside the package: {path}")
    return result


def verify_entry(root, entry, destination=None):
    files = entry["files"]
    if not files:
        raise ValueError(f"Missing file inventory for {entry['id']}")
    for record in files:
        path = record["path"]
        source = contained_file(root, path)
        if destination is not None:
            copy = destination / PurePosixPath(path)
            copy.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, copy)
            source = copy
        if source.stat().st_size != record["byteCount"] or digest(source) != record["sha256"]:
            raise ValueError(f"Catalog size or hash mismatch: {source}")


def verify_cooked(path):
    catalog = read_catalog(path / "catalog.json")
    if sorted(entry["id"] for entry in catalog["assets"]) != sorted(ASSET_IDS):
        raise ValueError(f"Unexpected cooked assets under {path}")
    for entry in catalog["assets"]:
        cook = entry["cook"]
        paths = [record["path"] for record in entry["files"]]
        expected_kind = "model" if entry["id"] == MODEL_ID else "environment"
        if (cook["packageOnly"] is not True or entry["kind"] != expected_kind
                or cook["cookedRoot"] != f"cooked/{entry['id']}"
                or entry["path"] not in paths or cook["manifestPath"] not in paths
                or len({name.casefold() for name in paths}) != len(paths)
                or any(PurePosixPath(name).parts[:2] != ("cooked", entry["id"]) for name in paths)):
            raise ValueError(f"Invalid cooked package for {entry['id']}")
        verify_entry(path, entry)
    return catalog


def read_sample_manifest(path=None):
    data = (path or MANIFEST).read_bytes()
    manifest = json.loads(data)
    if (manifest["schema"], manifest["schemaVersion"]) != ("RVX.SampleManifest", 1):
        raise ValueError("Expected a version 1 sample manifest")
    scenarios = [entry for entry in manifest["samples"] if entry["id"] == "bistro-showcase"]
    if len(scenarios) != 1 or sorted(scenarios[0]["cookedAssetIds"]) != sorted(ASSET_IDS):
        raise ValueError("The Bistro scenario must declare the Bistro model and courtyard environment")
    ticks = scenarios[0].get("captureTicks")
    if not isinstance(ticks, list) or not 1 <= len(ticks) <= 4096:
        raise ValueError("Bistro captureTicks must contain between 1 and 4096 ticks")
    previous = 0
    for tick in ticks:
        if type(tick) is not int or not previous < tick <= 10_000_000:
            raise ValueError("Bistro captureTicks must be strictly increasing positive integers up to 10000000")
        previous = tick
    return data


@contextmanager
def publication_lock(assets):
    with (assets / ".bistro-publish.lock").open("a+b") as handle:
        if sys.platform == "win32":
            import msvcrt
            handle.seek(0)
            msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield


def sample_assets(build, config):
    build = build.resolve(strict=True)
    if not (build / "CMakeCache.txt").is_file():
        raise ValueError(f"Expected a configured CMake build directory: {build}")
    assets = (build / "Samples/RenderVerseSamples" / config / "Assets").resolve(strict=True)
    if not assets.is_relative_to(build):
        raise ValueError(f"The sample asset directory is outside the build directory: {assets}")
    return assets


@contextmanager
def staging_package(assets):
    # A short staging path accommodates nested RVXCook transaction directories.
    # Creating it under Assets lets it inherit the desktop user's read permissions.
    package = assets / f".bi-{uuid.uuid4().hex[:12]}"
    package.mkdir()
    try:
        yield package
    finally:
        if package.exists():
            if package.resolve(strict=True) != package or package.parent != assets:
                raise ValueError(f"Unexpected staging path: {package}")
            shutil.rmtree(package)


def publish(package, target, previous_marker_hash):
    assets = target.parent
    backup = None
    if previous_marker_hash is not None:
        if target.resolve(strict=True) != target or digest(target / MARKER) != previous_marker_hash:
            raise ValueError(f"Published package changed during staging: {target}")
        backup = assets / f"BistroCooked.previous-{uuid.uuid4().hex}"
        target.rename(backup)
    elif target.exists() or target.is_symlink():
        raise ValueError(f"Destination appeared during staging: {target}")
    try:
        package.rename(target)
    except OSError:
        if backup is not None and not target.exists():
            backup.rename(target)
        raise
    if backup is not None:
        print(f"Retained previous package {backup}")


def verified_publication(target):
    if target.resolve(strict=True) != target:
        raise ValueError(f"Destination is outside staging ownership: {target}")
    marker_bytes = contained_file(target, MARKER).read_bytes()
    marker = json.loads(marker_bytes)
    inputs = marker["inputs"]
    if set(inputs) != INPUT_KEYS or not all(
            isinstance(value, str) and re.fullmatch(r"[0-9a-f]{64}", value)
            for value in inputs.values()):
        raise ValueError(f"Invalid Bistro cook provenance: {target}")
    manifest = read_sample_manifest(contained_file(target, SAMPLE_MANIFEST))
    if (hashlib.sha256(manifest).hexdigest() != inputs["sampleManifest"]
            or digest(contained_file(target, "catalog.json")) != marker["catalogSha256"]):
        raise ValueError(f"Staged files do not match the publication marker: {target}")
    return marker, hashlib.sha256(marker_bytes).hexdigest(), verify_cooked(target)


def refresh_manifest(build, config):
    assets = sample_assets(build, config)
    target = assets / "BistroCooked"
    with publication_lock(assets):
        marker, previous_marker_hash, catalog = verified_publication(target)
        manifest = read_sample_manifest()
        latest = hashlib.sha256(manifest).hexdigest()
        previous_manifest_hash = marker["inputs"]["sampleManifest"]
        if latest == previous_manifest_hash:
            print(f"Verified existing {target}")
            return

        with staging_package(assets) as package:
            for entry in catalog["assets"]:
                verify_entry(target, entry, package)
            shutil.copyfile(target / "catalog.json", package / "catalog.json")
            (package / SAMPLE_MANIFEST).write_bytes(manifest)
            # This publication did not run a cooker or a catalog writer.
            marker["inputs"]["sampleManifest"] = latest
            (package / MARKER).write_text(json.dumps(marker, indent=2) + "\n", encoding="utf-8")
            if verified_publication(package)[0] != marker:
                raise ValueError("Staged Bistro marker changed during refresh")
            # Detect edits to an already copied file before retaining the old package.
            if verified_publication(target)[1] != previous_marker_hash or digest(MANIFEST) != latest:
                raise ValueError("Bistro inputs changed during refresh")
            publish(package, target, previous_marker_hash)
        print(f"Refreshed sample manifest in {target}")


def stage(source, build, config, cook):
    source = source.resolve(strict=True)
    build = build.resolve(strict=True)
    assets = sample_assets(build, config)

    source_catalog_path = source / "catalog.json"
    source_catalog = read_catalog(source_catalog_path)
    if [entry["id"] for entry in source_catalog["assets"]] != [SOURCE_ID]:
        raise ValueError(f"The source catalog at {source_catalog_path} must declare only {SOURCE_ID}")
    metadata = source_catalog["assets"][0]
    model = contained_file(source, metadata["path"])
    if model.parent != source or model.suffix.lower() not in {".gltf", ".glb"}:
        raise ValueError(f"Expected the Bistro glTF at the root of {source}")
    verify_entry(source, metadata)

    courtyard = (assets / "CourtyardCooked").resolve(strict=True)
    if courtyard.parent != assets:
        raise ValueError(f"Expected a courtyard package beside the cooked sample host: {courtyard}")
    courtyard_catalog = courtyard / "catalog.json"
    courtyard_hash = digest(courtyard_catalog)
    if (courtyard / ".rvx-courtyard-ready").read_text().strip().lower() != courtyard_hash:
        raise ValueError(f"Courtyard package marker does not match {courtyard_catalog}")
    catalog = read_catalog(courtyard_catalog)
    environment = next(entry for entry in catalog["assets"] if entry["id"] == ENVIRONMENT_ID)
    if not environment["cook"]["packageOnly"] or any(
        PurePosixPath(record["path"]).parts[:2] != ("cooked", ENVIRONMENT_ID)
        for record in environment["files"]
    ):
        raise ValueError(f"Invalid cooked environment package for {ENVIRONMENT_ID}")

    manifest_bytes = read_sample_manifest()
    extension = ".exe" if sys.platform == "win32" else ""
    cook = cook or build / "Source/Programs/RVXCook" / config / f"RVXCook{extension}"
    cook = cook.resolve(strict=True)
    writer = build / "Samples/Common" / config / f"RVXSampleCookedCatalogWriter{extension}"
    inputs = {
        "sourceCatalog": digest(source_catalog_path),
        "courtyardCatalog": courtyard_hash,
        "sampleManifest": hashlib.sha256(manifest_bytes).hexdigest(),
        "cooker": digest(cook),
        "catalogWriter": digest(writer),
        "recipe": digest(Path(__file__)),
    }

    target = assets / "BistroCooked"
    with publication_lock(assets):
        previous_marker_hash = None
        if target.exists() or target.is_symlink():
            if target.resolve(strict=True) != target or not (target / MARKER).is_file():
                raise ValueError(f"Destination is outside staging ownership: {target}")
            previous_marker = target / MARKER
            previous_marker_hash = digest(previous_marker)
            previous = json.loads(previous_marker.read_bytes())
            if previous["inputs"] == inputs:
                verify_entry(courtyard, environment)
                verify_cooked(target)
                if (digest(target / "catalog.json") != previous["catalogSha256"]
                        or digest(target / "renderverse-samples.json") != inputs["sampleManifest"]):
                    raise ValueError(f"Staged files do not match the publication marker: {target}")
                print(f"Verified existing {target}")
                return

        with staging_package(assets) as package:
            verify_entry(courtyard, environment, package)
            catalog_path = package / "catalog.json"
            catalog_path.write_text(json.dumps({**catalog, "assets": [environment]}, indent=2) + "\n",
                                    encoding="utf-8")
            cooked = package / "cooked" / MODEL_ID
            receipt = cooked / "CookManifest.rvxmanifest"
            subprocess.run([cook, "--source", source, "--output", cooked, "--manifest", receipt,
                            "--model-only", "--non-recursive", "--fail-on-errors"], check=True)
            runtime = f"cooked/{MODEL_ID}/{model.stem}.rva"
            subprocess.run([
                writer, "--input-catalog", catalog_path, "--output-catalog", catalog_path,
                "--source-catalog", source_catalog_path, "--asset-root", package, "--source-root", source,
                "--manifest", receipt, "--cooked-root", cooked, "--cooked-root-relative", f"cooked/{MODEL_ID}",
                "--asset-id", MODEL_ID, "--asset-kind", "model", "--asset-path-relative", runtime,
                "--source-path", model.name, "--source-name", metadata["source"]["name"],
                "--source-uri", metadata["source"]["uri"], "--source-version", metadata["source"]["version"],
                "--attribution", metadata["attribution"], "--modification-notice", metadata["modificationNotice"],
                "--derived-from", SOURCE_ID, "--generation-recipe", "bistro-cook-v1",
                "--usage-policy", metadata["usagePolicy"], "--qualification-eligible", "false",
            ], check=True)
            if digest(source_catalog_path) != inputs["sourceCatalog"]:
                raise ValueError("Source catalog changed during staging")
            verify_cooked(package)
            # Camera bookmarks are independent of the model cook. Bind the latest
            # asset-compatible manifest when publishing the completed package.
            manifest_bytes = read_sample_manifest()
            inputs["sampleManifest"] = hashlib.sha256(manifest_bytes).hexdigest()
            (package / "renderverse-samples.json").write_bytes(manifest_bytes)
            (package / MARKER).write_text(
                json.dumps({"inputs": inputs, "catalogSha256": digest(catalog_path)}, indent=2) + "\n",
                encoding="utf-8",
            )
            publish(package, target, previous_marker_hash)
        print(f"Published licensed cooked Bistro at {target}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--source", type=Path, help="Directory containing the glTF and source catalog")
    mode.add_argument("--refresh-manifest", action="store_true",
                      help="Refresh the sample manifest of a verified BistroCooked package without cooking")
    parser.add_argument("--build-dir", type=Path, default=REPO / "build/win_x64_debug")
    parser.add_argument("--config", default="Debug", help="Executable subdirectory, or empty for single-config builds")
    parser.add_argument("--cook", type=Path, help="Optional RVXCook executable, such as a Release host cooker")
    args = parser.parse_args()
    if args.refresh_manifest:
        if args.cook is not None:
            parser.error("--cook requires --source")
        refresh_manifest(args.build_dir, args.config)
    else:
        stage(args.source, args.build_dir, args.config, args.cook)

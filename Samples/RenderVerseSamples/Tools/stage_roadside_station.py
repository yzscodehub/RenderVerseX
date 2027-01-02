"""Stage the roadside station from the workshop package and two generated models."""

import argparse
from contextlib import contextmanager
import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path, PurePosixPath


SAMPLES = Path(__file__).resolve().parents[1]
REPO = SAMPLES.parents[1]
MANIFEST = SAMPLES / "Manifests/renderverse-samples.json"
GENERATORS = REPO / "Scripts/Assets"
GENERATOR_CATALOG_HELPER = GENERATORS / "generate_external_asset_catalog_v4.py"
GENERATED_MODELS = (
    ("service-bay-bench-v1", "service-bay-bench-source", GENERATORS / "generate_service_bay_bench.py"),
    ("roadside-station-v1", "roadside-station-source", GENERATORS / "generate_roadside_station.py"),
)
PACKAGE = "RoadsideStationCooked"
MARKER = ".rvx-roadside-station-ready"


def digest(path):
    hasher = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            hasher.update(block)
    return hasher.hexdigest()


@contextmanager
def publication_lock(assets):
    # Keep the same lock file across runs. Closing the handle, including on
    # process termination, releases the OS lock for the next publication.
    with (assets / ".roadside-station-publish.lock").open("a+b") as handle:
        if sys.platform == "win32":
            import msvcrt
            handle.seek(0)
            msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield


@contextmanager
def pending_package(assets):
    # A regular directory inherits the published Assets directory's ACL.
    # TemporaryDirectory uses a private ACL on Windows that survives rename.
    # RVXCook creates nested transaction paths inside this directory.
    package = assets / f".rs-{uuid.uuid4().hex[:12]}"
    package.mkdir()
    try:
        yield package
    finally:
        if package.exists():
            if package.resolve(strict=True) != package or package.parent != assets:
                raise ValueError(f"Unexpected pending package path: {package}")
            shutil.rmtree(package)


def verify_catalog(root, expected_ids, *, catalog=None, copy_to=None, copy_ids=()):
    if catalog is None:
        catalog = json.loads((root / "catalog.json").read_bytes())
    entries = catalog["assets"]
    if (catalog["schemaId"] != "RVX.SampleAssetCatalog" or catalog["schemaVersion"] != 4
            or sorted(entry["id"] for entry in entries) != sorted(expected_ids)):
        raise ValueError(f"Unexpected cooked asset inventory in {root}")
    for entry in entries:
        if entry["cook"]["packageOnly"] is not True or not entry["files"]:
            raise ValueError(f"{entry['id']} is missing its cooked file inventory")
        for item in entry["files"]:
            relative = PurePosixPath(item["path"])
            if (relative.parts[:2] != ("cooked", entry["id"]) or ".." in relative.parts
                    or relative.as_posix() != item["path"] or "\\" in item["path"]):
                raise ValueError(f"Invalid package path: {relative}")
            path = (root / relative).resolve(strict=True)
            if not path.is_relative_to(root) or not path.is_file():
                raise ValueError(f"Invalid cooked dependency: {path}")
            if copy_to is not None and entry["id"] in copy_ids:
                destination = copy_to / relative
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(path, destination)
                path = destination
            if path.stat().st_size != item["byteCount"] or digest(path) != item["sha256"]:
                raise ValueError(f"Cooked bytes differ from their catalog: {path}")


def cook_generated_model(cook, writer, package, source, cooked_id, source_id, generator):
    subprocess.run([sys.executable, "-B", generator, "--output", source], check=True)
    source_catalog = source / "catalog.json"
    entries = json.loads(source_catalog.read_bytes())["assets"]
    if len(entries) != 1 or entries[0]["id"] != source_id or entries[0]["path"] != "scene.gltf":
        raise ValueError(f"Generator did not produce the expected source asset: {source_id}")
    metadata = entries[0]
    output = package / "cooked" / cooked_id
    receipt = output / "CookManifest.rvxmanifest"
    subprocess.run([cook, "--source", source, "--output", output, "--manifest", receipt,
                    "--model-only", "--non-recursive", "--fail-on-errors"], check=True)
    subprocess.run([writer, "--input-catalog", package / "catalog.json", "--output-catalog", package / "catalog.json",
                    "--source-catalog", source_catalog, "--asset-root", package, "--source-root", source,
                    "--manifest", receipt, "--cooked-root", output, "--cooked-root-relative", f"cooked/{cooked_id}",
                    "--asset-id", cooked_id, "--asset-kind", "model", "--asset-path-relative", f"cooked/{cooked_id}/scene.rva",
                    "--source-path", "scene.gltf", "--source-name", metadata["source"]["name"],
                    "--source-uri", metadata["source"]["uri"], "--source-version", metadata["source"]["version"],
                    "--attribution", metadata["attribution"], "--modification-notice", metadata["modificationNotice"],
                    "--derived-from", source_id, "--generation-recipe", cooked_id,
                    "--usage-policy", "optional-nightly", "--qualification-eligible", "false"], check=True)


def stage(build, config, cook, writer):
    build = build.resolve(strict=True)
    if not (build / "CMakeCache.txt").is_file():
        raise ValueError(f"Expected a configured CMake build tree: {build}")
    assets = (build / "Samples/RenderVerseSamples" / config / "Assets").resolve(strict=True)
    if not assets.is_relative_to(build):
        raise ValueError(f"Assets directory lies outside the build tree: {assets}")
    workshop = (assets / "WorkshopCooked").resolve(strict=True)
    if workshop.parent != assets:
        raise ValueError(f"WorkshopCooked must be a package within {assets}")
    cook = cook or build / "Source/Programs/RVXCook" / config / ("RVXCook.exe" if sys.platform == "win32" else "RVXCook")
    writer = writer or build / "Samples/Common" / config / (
        "RVXSampleCookedCatalogWriter.exe" if sys.platform == "win32" else "RVXSampleCookedCatalogWriter")
    workshop_catalog = (workshop / "catalog.json").read_bytes()
    base_hash = hashlib.sha256(workshop_catalog).hexdigest()
    if (workshop / ".rvx-workshop-ready").read_text().strip().lower() != base_hash:
        raise ValueError("WorkshopCooked catalog disagrees with its publication marker")
    manifest_bytes = MANIFEST.read_bytes()
    scenarios = {entry["id"]: entry for entry in json.loads(manifest_bytes)["samples"]}
    # WorkshopCooked remains the licensed source of the car, IBL and props.
    # Its obsolete room is never included in the playable station.
    base_catalog = json.loads(workshop_catalog)
    base_ids = {entry["id"] for entry in base_catalog["assets"]}
    room = "workshop-room-cooked-v1"
    declared_ids = scenarios["roadside-station"]["cookedAssetIds"]
    generated_ids = {entry[0] for entry in GENERATED_MODELS}
    reused_ids = set(declared_ids) - generated_ids
    final_ids = reused_ids | generated_ids
    if (len(reused_ids) != 8 or room in reused_ids or base_ids != reused_ids | {room}
            or sorted(declared_ids) != sorted(final_ids)):
        raise ValueError("The station must declare the eight shared workshop assets, the bench and the station model")
    inputs = {"workshopCatalog": base_hash, "manifest": hashlib.sha256(manifest_bytes).hexdigest(),
              "generators": {cooked_id: digest(script) for cooked_id, _, script in GENERATED_MODELS},
              "generatorCatalogHelper": digest(GENERATOR_CATALOG_HELPER),
              "cooker": digest(cook), "catalogWriter": digest(writer), "recipe": digest(Path(__file__))}
    target = assets / PACKAGE
    marker = MARKER
    previous_marker_hash = None
    if target.exists() or target.is_symlink():
        if target.resolve(strict=True) != target or not (target / marker).is_file():
            raise ValueError(f"Existing destination is not a recipe-owned package: {target}")
        previous_marker_hash = digest(target / marker)
        previous = json.loads((target / marker).read_bytes())
        if previous["inputs"] == inputs:
            verify_catalog(workshop, base_ids, catalog=base_catalog)
            verify_catalog(target, final_ids)
            if (digest(target / "catalog.json") != previous["catalogSha256"]
                    or digest(target / "renderverse-samples.json") != inputs["manifest"]):
                raise ValueError(f"{PACKAGE} no longer matches its publication marker: {target}")
            print(f"Verified existing {target}")
            return

    with tempfile.TemporaryDirectory(prefix="RoadsideStation-stage-", dir=build) as scratch, pending_package(assets) as package:
        verify_catalog(workshop, base_ids, catalog=base_catalog, copy_to=package, copy_ids=reused_ids)
        catalog = {**base_catalog, "assets": [entry for entry in base_catalog["assets"] if entry["id"] in reused_ids]}
        (package / "catalog.json").write_text(json.dumps(catalog, indent=2) + "\n", encoding="utf-8")
        for cooked_id, source_id, generator in GENERATED_MODELS:
            cook_generated_model(cook, writer, package, Path(scratch) / cooked_id, cooked_id, source_id, generator)
        verify_catalog(package, final_ids)
        (package / "renderverse-samples.json").write_bytes(manifest_bytes)
        (package / marker).write_text(json.dumps({"inputs": inputs, "catalogSha256": digest(package / "catalog.json")},
                                                 indent=2) + "\n", encoding="utf-8")
        # Concurrent staging may cook in parallel, but only a complete package
        # can claim this name. Never move a package created by a competing run.
        with publication_lock(assets):
            backup = None
            if previous_marker_hash is not None:
                if target.resolve(strict=True) != target or digest(target / marker) != previous_marker_hash:
                    raise ValueError(f"{PACKAGE} changed during staging")
                backup = assets / f"{PACKAGE}.previous-{uuid.uuid4().hex}"
                target.rename(backup)
            elif target.exists() or target.is_symlink():
                raise ValueError(f"{PACKAGE} appeared during staging")
            try:
                package.rename(target)
            except OSError:
                if backup is not None and not target.exists():
                    backup.rename(target)
                raise
            if backup is not None:
                print(f"Retained previous {PACKAGE} at {backup}")
        print(f"Published {target} with {len(final_ids)} verified cooked assets")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=REPO / "build/win_x64_debug")
    parser.add_argument("--config", default="Debug", help="Executable subdirectory; use an empty value for single-config trees")
    parser.add_argument("--cook", type=Path)
    parser.add_argument("--catalog-writer", type=Path)
    args = parser.parse_args()
    stage(args.build_dir, args.config, args.cook, args.catalog_writer)

"""Cook the authored room with a verified local probe atlas, keeping prior packages intact."""

import argparse
from contextlib import contextmanager
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import uuid

SAMPLES = Path(__file__).resolve().parents[1]
REPO = SAMPLES.parents[1]
ROOM = REPO / "assets/models/grey-white-room"
SCRIPTS = REPO / "Scripts/Assets"
sys.path.insert(0, str(SCRIPTS))
from generate_external_asset_catalog_v4 import asset_content_id, dependency_identity, sha256, sorted_records, strict_relative_path
from prepare_grey_white_room import read_pfm, write_environment

PACKAGE = "AuthoredLivingRoomCooked"
MARKER = ".rvx-authored-scene-ready"
ENVIRONMENT = "grey-white-room-environment-v1"
VOLUME = "environment/Sky19-world.rvxprobes"
INPUTS = {"living_room_extended.gltf", "living_room.bin", "LICENSE.txt", "Sky19.pfm", "acquisition.json"}


def read(path):
    return json.loads(path.read_bytes())


def checked(root, name):
    item = root / strict_relative_path(name)
    if item.resolve(strict=True) != item or not item.is_file():
        raise ValueError(f"Expected an ordinary file below {root}: {name}")
    return item


def verify(file, record):
    if record["byteCount"] != file.stat().st_size or record["sha256"] != sha256(file):
        raise ValueError(f"Asset changed since its receipt was generated: {file}")


def verify_sources(volume):
    receipt = read(volume.with_suffix(".json"))
    if (receipt["schema"] != "RVX.StaticIrradianceBake" or receipt["version"] != 1 or
            receipt["commit"] != read(ROOM / "acquisition.json")["commit"] or
            receipt["license"] != "CC-BY-3.0" or receipt["output"]["path"] != volume.name or
            receipt["statistics"]["valid"] <= 0):
        raise ValueError("Unrecognized authored room bake")
    verify(volume, receipt["output"])
    if sorted(record["path"] for record in receipt["inputs"]) != sorted(INPUTS):
        raise ValueError("Incomplete geometry, lighting or attribution provenance")
    for record in receipt["inputs"]:
        verify(checked(ROOM, record["path"]), record)
    for name in ("bake_room_irradiance.py", "prepare_grey_white_room.py"):
        if receipt["tools"]["scripts"][name] != sha256(SCRIPTS / name):
            raise ValueError(f"Rebake the room after updating {name}")
    return receipt


def prepare(source, volume, receipt):
    catalog = read(ROOM / "catalog.json")
    expected = {"grey-white-room-source", "grey-white-room-environment-source"}
    if sorted(entry["id"] for entry in catalog["assets"]) != sorted(expected):
        raise ValueError("Unexpected room source catalog")
    for entry in catalog["assets"]:
        for record in entry["files"]:
            original = checked(ROOM, record["path"])
            verify(original, record)
            target = source / record["path"]
            target.parent.mkdir(exist_ok=True, parents=True)
            shutil.copyfile(original, target)
            verify(target, record)
        if entry["kind"] == "environment":
            shutil.copyfile(volume, source / VOLUME)
            verify(source / VOLUME, receipt["output"])
            files = sorted_records([*entry["files"], {
                "path": VOLUME, "purpose": "runtime-dependency",
                "byteCount": receipt["output"]["byteCount"], "sha256": receipt["output"]["sha256"],
            }])
            entry.update(files=files, assetContentId=asset_content_id(files), contentIdentity=dependency_identity(files))
            entry["modificationNotice"] += " " + receipt["modifications"]
    # The sky cubemap and the probe field must originate in the same light.
    # Validate the exact converted HDR, even when an earlier run cached it.
    inputs = {record["path"]: record for record in receipt["inputs"]}
    for name in ("living_room_extended.gltf", "living_room.bin", "LICENSE.txt"):
        verify(source / name, inputs[name])
    light = read(source / "living_room_extended.gltf")["extras"]["pbrt"]["light_sources"][0]
    if light["pbrt"] != "infinite":
        raise ValueError("Missing original environment light")
    with tempfile.TemporaryDirectory(prefix="sky-", dir=source.parent) as check:
        pfm = Path(check) / "Sky19.pfm"
        shutil.copyfile(checked(ROOM, "Sky19.pfm"), pfm)
        verify(pfm, inputs["Sky19.pfm"])
        converted = pfm.with_suffix(".hdr")
        write_environment(read_pfm(pfm), light["pbrt_transform"], converted)
        if sha256(converted) != sha256(source / "environment/Sky19-world.hdr"):
            raise ValueError("Cooked sky input does not match the probe scene's PFM and transform")
    (source / "catalog.json").write_text(json.dumps(catalog, indent=2) + "\n", encoding="utf-8")


def validate(package, probe=None):
    if package.resolve(strict=True) != package:
        raise ValueError("Refuse to publish through an alias")
    digest = sha256(checked(package, "catalog.json"))
    if checked(package, MARKER).read_text().strip() != digest:
        raise ValueError("Catalog changed since publication")
    entries = read(package / "catalog.json")["assets"]
    if sorted(e["id"] for e in entries) != sorted([ENVIRONMENT, "grey-white-room-v1"]):
        raise ValueError("Incomplete room package")
    for entry in entries:
        paths = {r["path"] for r in entry["files"]}
        if (not entry["cook"]["packageOnly"] or entry["license"]["spdxId"] != "CC-BY-3.0" or
                not {entry["path"], entry["license"]["file"], entry["cook"]["manifestPath"]} <= paths):
            raise ValueError(f"Missing cooked closure or license for {entry['id']}")
        for record in entry["files"]:
            verify(checked(package, record["path"]), record)
        if probe and entry["id"] == ENVIRONMENT:
            manifest = checked(package, entry["cook"]["manifestPath"]).read_text(encoding="utf-8")
            if ("entry.0.sourceDependencyCount=1\n" not in manifest or
                    probe["output"]["sha256"] not in manifest or "Sky19-world.rvxprobes" not in manifest):
                raise ValueError("Cook manifest does not name this probe input")
            with checked(package, entry["path"]).open("rb") as stream:
                if b"RVX_ENVIRONMENT_ARTIFACT_V3" not in stream.read(64):
                    raise ValueError("Expected the five-texture environment")
    if probe and sha256(checked(package, "renderverse-samples.json")) != sha256(SAMPLES / "Manifests/renderverse-samples.json"):
        raise ValueError("Staged manifest is stale")
    return digest


@contextmanager
def publish_lock(assets):
    with (assets / ".living-room-publish.lock").open("a+b") as handle:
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
    # A temporary source directory may be private to the cooker account.
    # Publish from a sibling inheriting the cooked host's access policy.
    path = assets / f".room-{uuid.uuid4().hex[:12]}"
    try:
        yield path
    finally:
        if path.exists():
            if path.resolve(strict=True) != path or path.parent != assets:
                raise ValueError(f"Unexpected staging path: {path}")
            shutil.rmtree(path)


def stage(args):
    build = args.build_dir.resolve(strict=True)
    if not (build / "CMakeCache.txt").is_file() or args.config not in ("Debug", "Release", "RelWithDebInfo", ""):
        raise ValueError("Expected a configured build tree and configuration")
    assets = build / "Samples/RenderVerseSamples" / args.config / "Assets"
    if not assets.is_dir() or assets.resolve(strict=True) != assets or not assets.is_relative_to(build):
        raise ValueError("Invalid sample asset directory")
    ext = ".exe" if sys.platform == "win32" else ""
    cook = (args.cook or build / "Source/Programs/RVXCook" / args.config / f"RVXCook{ext}").resolve(strict=True)
    writer = (args.catalog_writer or build / "Samples/Common" / args.config / f"RVXSampleCookedCatalogWriter{ext}").resolve(strict=True)
    volume = args.volume.resolve(strict=True)
    receipt = verify_sources(volume)
    target = assets / PACKAGE
    with publish_lock(assets), pending_package(assets) as package, \
            tempfile.TemporaryDirectory(prefix="RoomLight-", dir=build) as temp:
        previous = validate(target) if target.exists() else None
        if target.is_symlink():
            raise ValueError("Unexpected room destination")
        source = Path(temp) / "source"
        prepare(source, volume, receipt)
        subprocess.run(["cmake", f"-DREPOSITORY_ROOT={REPO.as_posix()}", f"-DBINARY_ROOT={build.as_posix()}",
                        f"-DDESTINATION_ROOT={package.as_posix()}", f"-DCOOK_EXECUTABLE={cook.as_posix()}",
                        f"-DCATALOG_WRITER={writer.as_posix()}", f"-DIRRADIANCE_SOURCE_ROOT={source.as_posix()}",
                        "-P", SAMPLES / "CMake/StageAuthoredLivingRoom.cmake"], check=True)
        current = validate(package, receipt)
        if verify_sources(volume) != receipt:
            raise ValueError("Probe inputs changed during staging")
        backup = None
        if previous is not None:
            if validate(target) != previous:
                raise ValueError("Published environment changed during staging")
            if (not args.republish and current == previous and
                    sha256(package / "renderverse-samples.json") == sha256(target / "renderverse-samples.json")):
                print(f"Verified existing {target}")
                return
            backup = assets / f"{PACKAGE}.previous-{uuid.uuid4().hex}"
            target.rename(backup)
        elif target.exists() or target.is_symlink():
            raise ValueError("Room package appeared during cook")
        try:
            package.rename(target)
        except OSError:
            if backup and not target.exists():
                backup.rename(target)
            raise
    print(f"Published {current} into {target}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--config", default="Release")
    parser.add_argument("--cook", type=Path)
    parser.add_argument("--catalog-writer", type=Path)
    parser.add_argument("--volume", type=Path, required=True)
    parser.add_argument("--republish", action="store_true",
                        help="Replace an identical catalog while preserving the previous package")
    stage(parser.parse_args())

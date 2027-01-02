"""Fetch and verify the NVIDIA RTXGI Bistro glTF dependency closure."""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path, PurePosixPath
import sys
import time
from urllib.parse import quote
from urllib.request import Request, urlopen

REVISION = "6c3caa658d419a00866fcf6b387b0140c1950e17"
REPOSITORY = "https://github.com/NVIDIA-RTX/RTXGI-Assets"
TREE = f"https://api.github.com/repos/NVIDIA-RTX/RTXGI-Assets/git/trees/{REVISION}?recursive=1"
RAW = f"https://raw.githubusercontent.com/NVIDIA-RTX/RTXGI-Assets/{REVISION}/"
ORCA = "https://developer.nvidia.com/orca/amazon-lumberyard-bistro"
USER_AGENT = {"User-Agent": "RenderVerseX-Bistro-Acquisition"}
CHUNK_SIZE = 1024 * 1024


def relative_dependency(value: str) -> PurePosixPath:
    name = PurePosixPath(value)
    if not value or name.is_absolute() or "\\" in value or ":" in value or ".." in name.parts or name.as_posix() != value:
        raise ValueError(f"Unexpected dependency URI {value!r}")
    return name


def verify(path: Path, node: dict) -> str | None:
    if not path.is_file() or path.stat().st_size != node["size"]:
        return None
    blob_hash = hashlib.sha1(f"blob {node['size']}\0".encode())
    sha256 = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(CHUNK_SIZE), b""):
            blob_hash.update(block)
            sha256.update(block)
    return sha256.hexdigest() if blob_hash.hexdigest() == node["sha"] else None


def fetch(root: Path, relative: str, node: dict) -> dict:
    destination = root / relative_dependency(relative)
    if destination.is_symlink() or not destination.resolve().is_relative_to(root):
        raise ValueError(f"Unexpected destination {destination}")
    checksum = verify(destination, node)
    if not checksum:
        if destination.exists():
            raise ValueError(f"Existing asset disagrees with pinned Git blob: {destination}")
        destination.parent.mkdir(parents=True, exist_ok=True)
        temporary = destination.with_suffix(destination.suffix + ".partial")
        if temporary.exists():
            raise ValueError(f"Another download or a retained partial file exists: {temporary}")
        request = Request(RAW + quote(relative, safe="/"), headers=USER_AGENT)
        for attempt in range(4):
            try:
                with temporary.open("xb") as stream:
                    try:
                        with urlopen(request, timeout=90) as response:
                            while block := response.read(CHUNK_SIZE):
                                stream.write(block)
                    except Exception:
                        stream.close()
                        temporary.unlink()
                        raise
                checksum = verify(temporary, node)
                if not checksum:
                    temporary.unlink()
                    raise ValueError(f"Bytes do not match pinned Git blob: {relative}")
                temporary.rename(destination)
                break
            except OSError:
                if attempt == 3 or temporary.exists():
                    raise
                time.sleep(2**attempt)
    return {"path": relative, "bytes": node["size"], "gitSha1": node["sha"], "sha256": checksum}


def acquire(root: Path, workers: int) -> None:
    root.mkdir(parents=True, exist_ok=True)
    root = root.resolve(strict=True)
    with urlopen(Request(TREE, headers=USER_AGENT), timeout=60) as response:
        tree = json.load(response)
    if tree.get("truncated"):
        raise ValueError("GitHub returned a truncated Git tree")
    listing = {
        entry["path"]: entry for entry in tree["tree"] if entry["type"] == "blob"
    }
    main_scene = "Bistro.scene.json"
    model = "Bistro/bistro.gltf"
    originals = [fetch(root, relative, listing[relative]) for relative in (main_scene, model)]
    gltf = json.loads((root / model).read_bytes())
    textures = {
        gltf["images"][texture["extensions"]["MSFT_texture_dds"]["source"]]["uri"]
        for texture in gltf["textures"]
    }
    dependencies = {buffer["uri"] for buffer in gltf["buffers"]} | textures
    required = [f"Bistro/{relative_dependency(uri)}" for uri in sorted(dependencies)]

    def fetch_dependency(relative):
        return fetch(root, relative, listing[relative])

    print(f"Verifying {len(required)} Bistro model dependencies", flush=True)
    with ThreadPoolExecutor(max_workers=workers) as pool:
        verified = []
        for item in pool.map(fetch_dependency, required):
            verified.append(item)
            if len(verified) % 25 == 0:
                print(f"{len(verified)}/{len(required)} dependencies verified", flush=True)

    record = {
        "repository": REPOSITORY,
        "commit": REVISION,
        "license": "CC-BY-4.0",
        "licenseSource": ORCA,
        "files": sorted([*originals, *verified], key=lambda item: item["path"]),
    }
    marker = root / "acquisition.json"
    encoded = (json.dumps(record, indent=2) + "\n").encode("utf-8")
    temporary = marker.with_suffix(".partial")
    with temporary.open("xb") as stream:
        stream.write(encoded)
    temporary.replace(marker)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--workers", type=int, choices=range(1, 13), default=8)
    args = parser.parse_args()
    try:
        acquire(args.output, args.workers)
    except (KeyError, ValueError, OSError) as error:
        print(error, file=sys.stderr)
        raise SystemExit(1) from error

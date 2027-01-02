#!/usr/bin/env python3
"""Explicit build-time acquisition of pinned CC0 terrain assets. Powered by Poly Haven."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile
from urllib.parse import urlsplit


MANIFEST = Path(__file__).with_name("rainfall_gorge_geology.json")


def verified_file(root, spec):
    path = root / spec["name"]
    if path.resolve() != path or not path.is_file() or path.stat().st_size != spec["byteCount"]:
        raise ValueError(f"Missing or invalid geology input: {path}")
    with path.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != spec["sha256"]:
            raise ValueError(f"Geology asset SHA-256 mismatch: {path}")
    return path


def geology_manifest():
    spec = json.loads(MANIFEST.read_bytes())
    if (spec["schema"] != "RVX.GorgeGeology" or spec["version"] != 1 or
            spec["license"] != "CC0-1.0" or spec["source"] != "https://polyhaven.com/license"):
        raise ValueError("Unsupported geology manifest or license")
    names = set()
    total = 0
    for asset in spec["assets"]:
        if asset["page"] != "https://polyhaven.com/a/" + asset["id"]:
            raise ValueError("Unrecognized geology attribution")
        for entry in asset["files"]:
            url = urlsplit(entry["url"])
            name = entry["name"]
            if (url.scheme != "https" or url.netloc != "dl.polyhaven.org" or
                    not url.path.startswith("/file/ph-assets/") or url.query or url.fragment or
                    not url.path.endswith("/" + name) or name in names or
                    not re.fullmatch(r"[a-z0-9_]+\.(bin|gltf|jpg)", name) or
                    not 0 < entry["byteCount"] <= 8388608 or
                    not re.fullmatch("[0-9a-f]{64}", entry["sha256"])):
                raise ValueError(f"Invalid geology file: {name}")
            names.add(name)
            total += entry["byteCount"]
    if not names or total > 64 * 1024 * 1024:
        raise ValueError("Empty or oversized geology package")
    return spec


def fetch(output, offline):
    spec = geology_manifest()
    output = output.resolve()
    if not offline:
        output.mkdir(parents=True, exist_ok=True)
    for asset in spec["assets"]:
        for entry in asset["files"]:
            path = output / entry["name"]
            if not offline and not path.exists() and not path.is_symlink():
                with tempfile.TemporaryDirectory(dir=output) as temp:
                    source = Path(temp) / path.name
                    subprocess.run([
                        "curl", "--disable", "--fail", "--silent", "--show-error", "--max-time", "120",
                        "--retry", "2", "--proto", "=https", "--max-filesize", str(entry["byteCount"]),
                        "-A", "RenderVerseX-AssetPreparation/1.0 (Powered by Poly Haven)",
                        "--output", str(source), entry["url"],
                    ], check=True)
                    verified_file(Path(temp), entry)
                    # Publish only after verification, without replacing another download.
                    path.hardlink_to(source)
            verified_file(output, entry)
            print("Verified", path.name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--verify-only", action="store_true")
    options = parser.parse_args()
    fetch(options.output, options.verify_only)

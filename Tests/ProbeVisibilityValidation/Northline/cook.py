"""Cook Northline's isolated DX12 shader package from local sources."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

import descriptors


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
SHADERS = ROOT / "Source/Runtime/Render/Shaders"
COOKER = ROOT / "build/win_x64_release/Source/Programs/RVXCook/Release/RVXCook.exe"
CATALOG = "Programs.rvxshadercatalog.json"


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def files_under(path):
    return {item.relative_to(path).as_posix(): digest(item)
            for item in sorted(path.rglob("*")) if item.is_file()}


def make_variant(source, includes):
    ray = source / "RayTracing"
    diffuse = ray / "RayTracedDiffuseGI.hlsl"
    diffuse.write_text(descriptors.ray_source(diffuse.read_text(encoding="utf-8-sig")),
                       encoding="utf8", newline="\n")
    composite = ray / "DiffuseGIComposite.hlsl"
    text = composite.read_text(encoding="utf-8-sig")
    marker = "[numthreads"
    if text.count(marker) != 1:
        raise ValueError("Cannot locate the start of the stock GI composite compute shader")
    composite.write_text(text[:text.index(marker)] + '#include "BayCompose.hlsli"\n',
                         encoding="utf8", newline="\n")
    for path in includes:
        with (ray / path.name).open("xb") as target:
            target.write(path.read_bytes())


def cook(tag, spp):
    if os.name != "nt" or Path.cwd().resolve() != ROOT:
        raise RuntimeError("Run from the RenderVerseX repository root on Windows")
    if not re.fullmatch(r"[a-z][a-z0-9-]{0,47}", tag):
        raise ValueError("Expected a new build/G28 directory tag")
    base = ROOT / "build/G28"
    if base.resolve(strict=True) != base:
        raise ValueError("Expected a local build/G28 directory")
    includes = sorted(path for path in HERE.glob("*.hlsli") if path.is_file())
    if not {"BayRay.hlsli", "BayCompose.hlsli"}.issubset(path.name for path in includes):
        raise ValueError("Missing Northline ray or compose input")

    inputs = {str(path): digest(path) for path in (
        Path(__file__).resolve(), HERE / "descriptors.py", *includes, COOKER,
        *sorted(COOKER.parent.glob("*.dll")),
    )}
    shader_inputs = files_under(SHADERS)
    work = base / tag
    work.mkdir(exist_ok=False)
    source = work / "source"
    shaders = work / "shaders"
    shutil.copytree(SHADERS, source)
    make_variant(source, includes)
    layout = source / "RayTracing/BayLayout.hlsli"
    if spp != 128:
        text = descriptors.replace(layout.read_text("utf8"), "BAY_REFERENCE_SPP = 128;",
                                   f"BAY_REFERENCE_SPP = {spp};")
        layout.write_text(text, encoding="utf8", newline="\n")
    variant = files_under(source)

    argv = list(map(str, [COOKER, "--source", source, "--output", shaders,
                        "--shader-catalog", source / CATALOG, "--shader-backend", "DX12",
                        "--fail-on-errors"]))
    result = subprocess.run(argv, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            timeout=480, check=False)
    if result.returncode:
        sys.stdout.buffer.write(result.stdout)
        raise RuntimeError(f"RVXCook exited {result.returncode}")

    artifact_root = shaders / "DX12"
    packed = {path.name: digest(path) for path in sorted(artifact_root.glob("*.rvxshader"))}
    catalog = json.loads((source / CATALOG).read_text(encoding="utf-8-sig"))
    expected = sum("DX12" in program["backends"] for program in catalog["programs"])
    if not expected or len(packed) != expected:
        raise RuntimeError(f"Expected {expected} DX12 cooked programs, got {len(packed)}")
    if files_under(SHADERS) != shader_inputs or files_under(source) != variant:
        raise RuntimeError("Shader inputs changed during the cook")
    if any(digest(Path(path)) != value for path, value in inputs.items()):
        raise RuntimeError("Local shader dependencies changed during the cook")
    evidence = {
        "schema": "RVX.BayCamera.Cook.v1",
        "inputs": inputs,
        "samplesPerPixel": spp,
        "shaderInputs": shader_inputs,
        "variantSource": variant,
        "commands": {"cook": {"argv": argv, "cwd": str(ROOT), "exitCode": result.returncode,
                              "stdoutSHA256": hashlib.sha256(result.stdout).hexdigest()}},
        "files": packed,
        "artifactRoot": str(artifact_root),
    }
    with (work / "result.json").open("x", encoding="utf8", newline="\n") as output:
        json.dump(evidence, output, indent=2)
        output.write("\n")
    print(f"Cooked {len(packed)} DX12 programs")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag", help="New output directory under build/G28")
    parser.add_argument("--spp", type=int, choices=[128, 512], default=128)
    args = parser.parse_args()
    cook(args.tag, args.spp)

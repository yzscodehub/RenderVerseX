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


def variant_defines(coverage, split, layout, motion, layers=None):
    if layers is not None and (
        layers not in ("stop", "single", "opacity") or coverage or motion or not split or layout != "uniform"
    ):
        raise ValueError("--layers requires stop, single or opacity, --split, and the uniform layout")
    if motion and (coverage or not split or layout not in ("uniform", "wide")):
        raise ValueError("--motion requires --split with a uniform or wide layout, without --coverage")
    use_coverage = coverage or motion or layers is not None
    define = "#define RVX_BAY_COVERAGE 1\n" if use_coverage else ""
    if motion:
        define += "#define RVX_BAY_CART 1\n"
    if layers is not None:
        define += "#define RVX_BAY_LAYERS 1\n"
        if layers == "single":
            define += "#define RVX_BAY_SINGLE_LAYER 1\n"
        if layers == "opacity":
            define += "#define RVX_BAY_OPACITY 1\n"
    if split:
        if not use_coverage:
            raise ValueError("--split requires --coverage, --motion, or --layers")
        define += "#define RVX_BAY_SPLIT 1\n"
    if layout != "uniform":
        if not split or layout not in ("wide", "guard", "grazing"):
            raise ValueError("Alternative layouts require split coverage sampling")
        define += f"#define RVX_BAY_{layout.upper()} 1\n"
    return define


def make_variant(source, includes, coverage=False, split=False, layout="uniform", motion=False, layers=None, sweep=False, budget=False):
    ray = source / "RayTracing"
    diffuse = ray / "RayTracedDiffuseGI.hlsl"
    define = variant_defines(coverage, split, layout, motion, layers)
    if budget:
        define += "#define RVX_BAY_BUDGET 1\n"
    if sweep:
        define += "#define RVX_BAY_SWEEP 1\n"
    ray_source = diffuse.read_text(encoding="utf-8-sig")
    if layers is not None:
        ray_source = descriptors.ray_source(ray_source, coverage=True, layers=True)
        if layers == "opacity":
            # Keep physical thin throughput intact. Only the distinct
            # coverage sensitivity arm carries uncovered fraction on blend.
            bind = "payload.transport = transmissive ? surface.transmission : surface.diffuse;"
            ray_source = descriptors.replace(ray_source, bind, bind + """
    if (transmissive && GIMaterials[InstanceID()].ClearcoatAndTransmission.w == 0)
        payload.transport = (1.0-alpha).xxx;""")
    elif motion:
        ray_source = descriptors.ray_source(ray_source, coverage=True, motion=True)
    elif coverage:
        ray_source = descriptors.ray_source(ray_source, coverage=True)
    else:
        ray_source = descriptors.ray_source(ray_source)
    diffuse.write_text(define + ray_source, encoding="utf8", newline="\n")
    composite = ray / "DiffuseGIComposite.hlsl"
    text = composite.read_text(encoding="utf-8-sig")
    marker = "[numthreads"
    if text.count(marker) != 1:
        raise ValueError("Cannot locate the start of the stock GI composite compute shader")
    composite.write_text(define + text[:text.index(marker)] + '#include "BayCompose.hlsli"\n',
                         encoding="utf8", newline="\n")
    for path in includes:
        with (ray / path.name).open("xb") as target:
            target.write(path.read_bytes())


def cook(tag, spp, coverage=False, split=False, layout="uniform", motion=False, layers=None, sweep=False, budget=False):
    if budget and (not motion or sweep or spp != 128):
        raise ValueError("--budget requires the uninstrumented 128-sample motion variant")
    if sweep and (not motion or spp != 128):
        raise ValueError("--sweep requires the 128-sample --motion variant")
    variant_defines(coverage, split, layout, motion, layers)
    layered = layers is not None
    if os.name != "nt" or Path.cwd().resolve() != ROOT:
        raise RuntimeError("Run from the RenderVerseX repository root on Windows")
    folder = "G295" if budget else "G293" if layered else "G292" if motion else "G291" if coverage else "G28"
    base = ROOT / "build" / folder
    if not re.fullmatch(r"[a-z][a-z0-9-]{0,47}", tag):
        raise ValueError(f"Expected a new {base.name} directory tag")
    if (coverage or motion or layered) and base.resolve() == base:
        base.mkdir(exist_ok=True)
    if base.resolve(strict=True) != base:
        raise ValueError(f"Expected a local build/{base.name} directory")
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
    make_variant(source, includes, coverage=coverage, split=split, layout=layout, motion=motion, layers=layers, sweep=sweep, budget=budget)
    shader_layout = source / "RayTracing/BayLayout.hlsli"
    if spp != 128:
        text = descriptors.replace(shader_layout.read_text("utf8"), "BAY_REFERENCE_SPP = 128;",
                                   f"BAY_REFERENCE_SPP = {spp};")
        shader_layout.write_text(text, encoding="utf8", newline="\n")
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
    schema = ("RVX.BayBudget" if budget else "RVX.BayLayer" if layered else "RVX.BayMotion" if motion
              else "RVX.BayCoverage" if coverage else "RVX.BayCamera")
    evidence = {
        "schema": schema + ".Cook.v1",
        "inputs": inputs,
        "samplesPerPixel": spp,
        "shaderInputs": shader_inputs,
        "variantSource": variant,
        "commands": {"cook": {"argv": argv, "cwd": str(ROOT), "exitCode": result.returncode,
                              "stdoutSHA256": hashlib.sha256(result.stdout).hexdigest()}},
        "files": packed,
        "artifactRoot": str(artifact_root),
    }
    if coverage or motion or layered:
        evidence["referenceSlices"] = 8 if split else 1
        evidence["layout"] = layout
    if layered:
        evidence["layerPolicy"] = layers
    if budget:
        evidence["budget"] = True
    if sweep:
        evidence["sweep"] = True
    with (work / "result.json").open("x", encoding="utf8", newline="\n") as output:
        json.dump(evidence, output, indent=2)
        output.write("\n")
    print(f"Cooked {len(packed)} DX12 programs")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag", help="New output directory tag")
    experiment = parser.add_mutually_exclusive_group()
    experiment.add_argument("--coverage", action="store_true", help="Cook the three-panel experiment under build/G291")
    experiment.add_argument("--motion", action="store_true", help="Cook the moving-cart experiment under build/G292")
    experiment.add_argument("--layers", choices=["stop", "single", "opacity"], help="Cook layer transport under build/G293")
    parser.add_argument("--budget", action="store_true", help="Remove pixel audit stores and independent calibration rays")
    parser.add_argument("--sweep", action="store_true", help="Measure both segment intersections with the cart sweep")
    parser.add_argument("--split", action="store_true", help="Divide the per-pixel reference into eight equal groups")
    parser.add_argument("--layout", choices=["uniform", "wide", "guard", "grazing"], default="uniform")
    parser.add_argument("--spp", type=int, choices=[128, 512], default=128)
    args = parser.parse_args()
    cook(args.tag, args.spp, coverage=args.coverage, split=args.split, layout=args.layout,
         motion=args.motion, layers=args.layers, sweep=args.sweep, budget=args.budget)

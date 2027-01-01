"""Validate raw motion vectors and matching GT/GPU frame identities on a real Gorge capture."""
import argparse
import csv
from pathlib import Path
import os
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "GorgeGeometry"))
import run_gorge as gorge
from run_gorge import (HOME as N0, RELEASE, ROOT, STEM, STOCK, TREE, digest, read, require, verify_pins, write)


HOME = ROOT/"build/C7"
VIEWS = {"hero": ("post-hero", 24), "forest": ("post-forest", 24), "walkthrough": ("cross-control", 1800)}


def exact_motion(path, frames):
    with path.open(encoding="ascii", newline="") as stream:
        reader = csv.DictReader(stream, strict=True)
        require(reader.fieldnames == "sequence,request,completion,width,height,format,rowBytes,sha256,nonzero".split(","),
                "Wrong velocity table")
        rows = list(reader)
    out, point = [], 0
    for raw, frame in zip(rows, frames, strict=True):
        require(raw["format"] == "RG16_FLOAT" and int(raw["rowBytes"]) == 10240 and
                (int(raw["width"]), int(raw["height"])) == (2560, 1440) and
                int(raw["sequence"]) == frame["frameSequence"] and int(raw["request"]) == frame["requestId"] and
                point < int(raw["completion"]) < 2**64-1 and re.fullmatch("[0-9a-f]{64}", raw["sha256"]) and
                0 < int(raw["nonzero"]) <= 2560*1440, "Wrong frame, format or empty velocity evidence")
        point = int(raw["completion"])
        require(frame["vegetationVelocityDraws"] > 0, "The masked vegetation path did not draw")
        out.append(dict(tick=frame["tick"], velocity=raw["sha256"], active=int(raw["nonzero"]),
                        draws=frame["vegetationVelocityDraws"], color=frame["imageSha256"].lower()))
    require(len(out) == 3, "Incomplete velocity window")
    return out


def capture(tag, host, view, compare, *, paired=False):
    require(__debug__ and Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and
            all(re.fullmatch(gorge.NAME_PATTERN, x) for x in (tag, host, compare) if x is not None),
            "Use new checkout-local tags")
    directory, build = HOME / tag, HOME / host
    if directory.exists():
        raise FileExistsError(directory)
    program = read(build/"result.json")
    exe = Path(program["image"])
    require(program["schema"] == "RVX.Velocity.Host.v1" and exe.parent == build and
            Path(program["stockPath"]) == STOCK and program["stock"] == digest(STOCK),
            "Host not derived from the current sample")
    from velocity_run import shader_inputs
    shaders, library = shader_inputs(paired)
    pins = {STOCK: digest(STOCK), build/"result.json": digest(build/"result.json"), exe: program["imageSHA256"],
            **library, **gorge.pinned_assets(view), **gorge.launcher_pins(Path(__file__).resolve())}
    for name, checksum in program["sources"].items():
        pins[Path(name)] = checksum
    for unit in program["objects"].values():
        pins[Path(unit["source"])] = unit["sourceSHA256"]
        pins[Path(unit["generated"])] = unit["generatedSHA256"]
    ref, end = VIEWS[view]
    old = N0/ref
    baseline = read(old/"result.json")
    pins[old/"result.json"] = digest(old/"result.json")
    for file, value in baseline["files"].items():
        if file.endswith((".ppm", ".json")):
            pins[old/file] = value
    if compare:
        other = HOME / compare
        proof = read(other/"result.json")
        require(proof["schema"] == "RVX.Velocity.Capture.v1" and proof["view"] == view and
                proof["passed"] is True and not proof["compare"], "Invalid velocity reference")
        pins[other/"result.json"] = digest(other/"result.json")
        require(set(proof["files"]) == {p.name for p in other.iterdir() if p.name != "result.json"},
                "Reference evidence inventory changed")
        for name, sha in proof["files"].items():
            pins[other/name] = sha
        gorge.stock_control.validate_native(other)
        prior = read(other/"launch.json")
        old_frames = gorge.validate_window(other, prior["settings"], shaders, view, ticks=(end-2, end-1, end))
        require(old_frames == proof["frames"] and exact_motion(other/"velocity.csv", old_frames) == proof["motion"],
                "Archived velocity summary does not match the raw color and motion evidence")
    verify_pins(pins)
    source = gorge.revision()
    settings = {"RVX_VALIDATION_PRESET": gorge.PRESET, "RVX_VALIDATION_SOURCE_COMMIT": source,
                "RVX_VALIDATION_RUN_ID": f"c7-{tag}", "RVX_C7_OUTPUT": str(directory/"velocity.csv"),
                "RVX_DX12_DEBUG_QUEUE_REPORT_PATH": str(directory/"native.json")}
    scene = gorge.stock_control.Scene(gorge.SCENE_ID, view, end, 3, gorge.PACKAGE.name, gorge.ASSET_ID, gorge.SEED)
    args = gorge.stock_control.arguments(scene, directory)
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(TREE/"vcpkg_installed/x64-windows/bin"), env["PATH"]])
    directory.mkdir(exist_ok=False)
    write(directory/"launch.json", dict(executable=str(exe), args=args, settings=settings,
          inputPins={str(path): checksum for path, checksum in pins.items()}))
    with (directory/"stdout.log").open("xb") as stream:
        subprocess.run(args, executable=str(exe), cwd=RELEASE, env={**env, **settings},
                       stdout=stream, stderr=subprocess.STDOUT, check=True, timeout=800,
                       creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    gorge.stock_control.validate_native(directory)
    require(not re.search(rb"\[(?:RHI|CORE|RENDER)\]\s+\[(?:error|critical)\]", (directory/"stdout.log").read_bytes(), re.I),
            "Renderer errors during velocity capture")
    frames = gorge.validate_window(directory, settings, shaders, view, ticks=(end-2, end-1, end))
    gorge.compare_frames(frames, baseline["frames"], False)
    motion = exact_motion(directory/"velocity.csv", frames)
    if compare:
        require(motion == proof["motion"], "Motion attachment, draw count or color changed")
    verify_pins(pins)
    require(gorge.revision() == source, "Checkout changed during capture")
    files = {p.name: digest(p) for p in directory.iterdir() if p.is_file()}
    write(directory/"result.json", dict(schema="RVX.Velocity.Capture.v1", passed=True, view=view,
          hostSha256=program["imageSHA256"], compare=compare, motion=motion, frames=frames, files=files))
    print(tag, "three full native frames", [row["active"] for row in motion], "verified")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--view", choices=VIEWS, required=True)
    parser.add_argument("--compare")
    capture(**vars(parser.parse_args()))

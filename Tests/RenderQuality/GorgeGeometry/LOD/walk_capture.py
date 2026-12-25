"""Capture the held three-tick transition of Gorge's moving camera at tick 1800."""
import argparse
import os
from pathlib import Path
import re
import subprocess

from run_bounds import profile_gorge as profile, support_pins
import run_gorge as gorge
from run_gorge import HOME, ROOT, RELEASE, TREE, PRESET, NAME_PATTERN, STEM, digest, require, revision, verify_pins, write
from run_order import cascades

TICKS = (1798, 1799, 1800)


def launch(tag, host, variant):
    require(__debug__ and Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and
            all(re.fullmatch(NAME_PATTERN, s) for s in (tag, host)), "Invalid walking capture request")
    folder = HOME / tag
    if folder.exists():
        raise FileExistsError(folder)
    exe, shaders, pins, changed = profile.inputs(host, "walkthrough", None)
    require(not changed, "Motion capture requires stock shaders")
    pins.update(support_pins(pins))
    pins[Path(__file__).resolve()] = digest(__file__)
    verify_pins(pins)
    commit = revision()
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(TREE / "vcpkg_installed/x64-windows/bin"), env["PATH"]])
    settings = {"RVX_VALIDATION_PRESET": PRESET, "RVX_VALIDATION_SOURCE_COMMIT": commit,
                "RVX_VALIDATION_RUN_ID": f"n0-{tag}", "RVX_N0_MODE": "stats", "RVX_N1_BOUNDS": variant,
                "RVX_N0_RASTER_SCOPE": "original", "RVX_N0_OUTPUT": str(folder / "queries.csv"),
                "RVX_DX12_DEBUG_QUEUE_REPORT_PATH": str(folder / "native.json")}
    scene = gorge.stock_control.Scene(gorge.SCENE_ID, "walkthrough", TICKS[-1], len(TICKS),
                                     gorge.PACKAGE.name, gorge.ASSET_ID, gorge.SEED)
    args = gorge.stock_control.arguments(scene, folder)
    require(Path(args[args.index("--cooked-shader-root")+1]) == shaders, "Wrong shader inventory")
    folder.mkdir(exist_ok=False)
    write(folder/"launch.json", dict(args=args, executable=str(exe), settings=settings,
          executableSha256=pins[exe], inputPins={str(p): sha for p, sha in pins.items()}))
    with (folder / "stdout.log").open("xb") as stream:
        subprocess.run(args, executable=str(exe), cwd=RELEASE, env={**env, **settings}, stdout=stream,
                       stderr=subprocess.STDOUT, check=True, timeout=800)
    gorge.stock_control.validate_native(folder)
    log = (folder / "stdout.log").read_text(encoding="utf-8")
    require(not re.search(r"\[(?:RHI|CORE|RENDER)\]\s+\[(?:error|critical)\]", log, re.I), "Motion capture error")
    verify_pins(pins)
    require(revision() == commit, "Revision changed during the walk")
    frames = gorge.validate_window(folder, settings, shaders, "walkthrough", ticks=TICKS)
    files = {"launch.json", "native.json", "queries.csv", "bounds.csv", "members.csv", "stdout.log",
             STEM+".json", STEM+"-window.json"}
    for frame in frames:
        request = frame["requestId"]
        files.add(frame["image"])
        files.add(f"csm-{request}.csv")
        cascades(folder / f"csm-{request}.csv", allow_clear_first=True)
        for index in range(5):
            files.add(f"gbuffer-{request}-{index}.bin")
    require({p.name for p in folder.iterdir()} == files, "Unexpected motion capture output")
    write(folder/"result.json", dict(schema="RVX.GorgeGeometry.Crossing.v1", variant=variant,
          frames=frames, files={n: digest(folder/n) for n in sorted(files)}))
    print(tag, [(f["tick"], f["frameSequence"], f["opaqueDraws"]) for f in frames])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--variant", choices=("base", "dop"), required=True)
    launch(**vars(parser.parse_args()))

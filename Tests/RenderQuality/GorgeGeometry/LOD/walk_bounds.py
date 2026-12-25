"""Time the authored walkthrough while preserving per-frame culling decisions."""
import argparse
import os
from pathlib import Path
import re
import subprocess

from run_bounds import profile_gorge as profile, support_pins
from run_gorge import HOME, ROOT, RELEASE, TREE, PRESET, NAME_PATTERN, read, write, require, digest, revision, verify_pins


def launch(tag, host, variant, end, *, diagnostic=False):
    require(__debug__ and Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and
            all(re.fullmatch(NAME_PATTERN, s) for s in (tag, host)) and 360 <= end <= 3600,
            "Invalid walkthrough launch")
    folder = HOME / tag
    if folder.exists():
        raise FileExistsError(folder)
    count = end - profile.bench.WARMUP
    exe, shaders, pins, changed = profile.inputs(host, "walkthrough", None)
    require(not changed, "Unexpected shader changes")
    pins.update(support_pins(pins))
    pins[Path(__file__).resolve()] = digest(__file__)
    verify_pins(pins)
    commit = revision()
    run = f"n0-{tag}"
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(TREE / "vcpkg_installed/x64-windows/bin"), env["PATH"]])
    settings = {"RVX_VALIDATION_PRESET": PRESET, "RVX_VALIDATION_SOURCE_COMMIT": commit,
                "RVX_VALIDATION_RUN_ID": run, "RVX_N0_MODE": "profile", "RVX_N1_BOUNDS": variant,
                "RVX_N0_RASTER_SCOPE": "original", "RVX_N0_OUTPUT": str(folder / "guards.csv")}
    if diagnostic:
        script = Path(__file__).with_name("trace_walk.py")
        pins[script] = digest(script)
        settings["RVX_SHOWCASE_SETUP_TIMING"] = "1"
    args = profile.arguments(folder, shaders, "bench", "walkthrough")
    args[args.index("--frames")+1] = str(count)
    folder.mkdir(exist_ok=False)
    write(folder/"launch.json", dict(args=args, executable=str(exe), settings=settings,
          executableSha256=pins[exe], inputPins={str(p): sha for p, sha in pins.items()}))
    with (folder / "stdout.log").open("xb") as stream:
        subprocess.run(args, executable=str(exe), cwd=RELEASE, env={**env, **settings}, stdout=stream,
                       stderr=subprocess.STDOUT, check=True, timeout=800)
    log = (folder / "stdout.log").read_text(encoding="utf-8")
    require(f"Selected GPU: {profile.ADAPTER}" in log and "DX12 SwapChain created: 2560x1440" in log and
            not re.search(r"\[(?:RHI|CORE|RENDER)\]\s+\[(?:error|critical)\]", log, re.I),
            "Missing walkthrough GPU proof")
    verify_pins(pins)
    require(revision() == commit, "Revision changed during the walk")
    final = profile.check_sample(folder, dict(runId=run, kind="bench", view="walkthrough", shaderRoot=shaders))
    if diagnostic:
        import trace_walk
        return trace_walk.capture_profile(folder, variant, run, count, final)
    timing, sequences, _ = profile.check_bench(read(folder/"frames.json"), run, "walkthrough", final, count=count)
    files = {"launch.json", "sample.json", "assessment.json", "frames.json", "guards.csv",
             "members.csv", "bounds.csv", "stdout.log"}
    require({p.name for p in folder.iterdir()} == files and all((folder/n).stat().st_size > 0 for n in files),
            "Incomplete walkthrough output")
    write(folder/"result.json", dict(schema="RVX.GorgeGeometry.Walk.v1", variant=variant, runId=run,
          first=sequences[0], last=sequences[-1], endTick=end, measured=count, timing=timing,
          files={n: digest(folder/n) for n in sorted(files)}))
    print(tag, count, "ordered benchmarks", "FPS", timing["meanFps"], "P95", timing["presentReturnIntervalMs"]["p95"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--variant", choices=("base", "dop"), required=True)
    parser.add_argument("--end", type=int, required=True)
    launch(**vars(parser.parse_args()))

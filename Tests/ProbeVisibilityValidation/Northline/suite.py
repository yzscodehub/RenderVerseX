"""Reproduce the isolated Bay measurement with a fresh output prefix.

Pass --run to execute. Requires an existing matching VS 2022 Release build,
the installed cooked station and RVXCook, DX12 hardware, debug layer and NumPy.
"""
import argparse
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
HOME = HERE.parents[2] / "build/G28"


def matrix(prefix):
    host = prefix + "-host"
    shaders = prefix + "-rgb"
    high = prefix + "-high"
    yield "cook.py", shaders
    yield "cook.py", high, "--spp", "512"
    yield "build_bay.py", host
    for seed, arms in ((9457, ("reference", "cache")), (2603, ("cache", "reference")),
                       (17389, ("reference", "cache")), (42131, ("cache", "reference"))):
        for variant in arms:
            yield ("run.py", host, shaders, f"{prefix}-{variant}-{seed}", "--variant", variant,
                   "--mode", "cycle", "--seed", str(seed))
    for variant in ("single", "lean", "baseline"):
        yield "run.py", host, shaders, f"{prefix}-{variant}", "--variant", variant, "--mode", "cycle"
    yield "run.py", host, high, f"{prefix}-hi", "--mode", "cycle"
    yield "run.py", host, shaders, f"{prefix}-repeat", "--mode", "cycle", "--seed", "9457"
    yield "analyze.py", prefix + "-", prefix + "-verified"
    yield "test_audit.py", prefix + "-"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("--run", action="store_true")
    args = parser.parse_args()
    if not __debug__ or not re.fullmatch("[a-z][a-z0-9-]{0,18}", args.prefix):
        raise ValueError("Use assertions and a fresh lowercase tag")
    if args.run:
        import numpy  # Check this dependency before launching any capture.
        if Path.cwd() != HERE.parents[2] or HOME.resolve() != HOME:
            raise ValueError("Run from the checkout with a local build directory")
        HOME.mkdir(exist_ok=True)
        if any(HOME.glob(args.prefix + "-*")):
            raise FileExistsError("Use a new output prefix, existing evidence will not be overwritten")
    for script, *parameters in matrix(args.prefix):
        argv = [sys.executable, "-B", "-X", "utf8", str(HERE / script), *parameters]
        print(subprocess.list2cmdline(argv), flush=True)
        if args.run:
            subprocess.run(argv, check=True)


if __name__ == "__main__":
    main()

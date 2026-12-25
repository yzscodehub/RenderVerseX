"""Show or run the G2.9.2 cart motion qualification on a cooked Release tree."""
import argparse
from pathlib import Path
import re
import subprocess
import sys

from run import MOTION_HOME, ROOT


HERE = Path(__file__).resolve().parent
ARMS = (
    (9457, ("reference", "cache", "settled")),
    (2603, ("settled", "cache", "reference")),
    (17389, ("cache", "reference", "settled")),
    (42131, ("settled", "reference", "cache")),
)


def matrix(prefix, stills=False):
    host = prefix+"-host"
    yield "build_bay.py", host, "--motion"
    for panel in ("floor", "seam"):
        layout = "uniform" if panel == "floor" else "wide"
        shaders = f"{prefix}-{panel}-rgb"
        yield "cook.py", shaders, "--motion", "--split", "--layout", layout
        for seed, arms in ARMS:
            for arm in arms:
                yield ("run.py", host, shaders, f"{prefix}-{panel}-{arm}-{seed}",
                       "--motion", "--panel", panel, "--mode", "static", "--variant", arm,
                       "--seed", str(seed))
    yield "cook.py", prefix+"-hi", "--motion", "--split", "--layout", "wide", "--spp", "512"
    for seed, _ in ARMS:
        yield ("run.py", host, prefix+"-hi", f"{prefix}-seam-high-{seed}",
               "--motion", "--panel", "seam", "--mode", "static", "--variant", "reference",
               "--seed", str(seed))
    if stills:
        yield "build_bay.py", prefix+"-parked", "--motion", "--parked"
        for panel, suffix in (("floor", "parked"), ("seam", "hold")):
            yield ("run.py", prefix+"-parked", f"{prefix}-{panel}-rgb", f"{prefix}-{panel}-{suffix}",
                   "--motion", "--panel", panel, "--mode", "static", "--variant", "settled",
                   "--seed", "2603", "--parked")
        yield "motion_stills.py", prefix, prefix+"-holds"
    yield "test_motion_geometry.py",
    yield "motion_compare.py", prefix, prefix+"-results"
    yield "test_motion_audit.py", prefix


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("--run", action="store_true")
    parser.add_argument("--stills", action="store_true", help="Add the two independently checked B-pose images")
    args = parser.parse_args()
    if not __debug__ or not re.fullmatch("[a-z][a-z0-9-]{0,11}", args.prefix):
        raise ValueError("Use assertions and a fresh lowercase prefix of at most 12 characters")
    if args.run:
        import numpy  # Check the analysis dependency before starting the native runs.

        if Path.cwd() != ROOT or MOTION_HOME.resolve() != MOTION_HOME:
            raise ValueError("Expected a local build directory and checkout root")
        MOTION_HOME.mkdir(exist_ok=True)
        if any(MOTION_HOME.glob(args.prefix+"-*")):
            raise FileExistsError("Use a fresh prefix")
    for script, *args_for_step in matrix(args.prefix, args.stills):
        command = [sys.executable, "-B", "-X", "utf8", str(HERE/script), *args_for_step]
        print(subprocess.list2cmdline(command), flush=True)
        if args.run:
            subprocess.run(command, check=True)


if __name__ == "__main__":
    main()

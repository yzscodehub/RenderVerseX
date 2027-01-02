"""Reproduce the G2.9.1 static Bay study on Windows. Dry-run unless --run is supplied."""
import argparse
from pathlib import Path
import re
import subprocess
import sys

from run import COVERAGE_HOME, ROOT


HERE = Path(__file__).resolve().parent
SEEDS = (9457, 2603, 17389, 42131)
PANELS = ("seam", "wall", "floor")


def matrix(prefix):
    host, split, serial, high = (f"{prefix}-{part}" for part in ("host", "split", "serial", "high"))
    yield "build_bay.py", host, "--coverage"
    yield "cook.py", split, "--coverage", "--split"
    for panel in PANELS:
        def run(cook, suffix, mode, seed):
            return ("run.py", host, cook, f"{prefix}-{panel}-{suffix}", "--mode", "cycle",
                    "--variant", mode, "--panel", panel, "--seed", str(seed))

        for i, seed in enumerate(SEEDS):
            # Alternate both orderings. Compare the same logical script ticks.
            arms = ("reference", "cache") if i%2 == 0 else ("cache", "reference")
            for arm in arms:
                yield run(split, f"{arm}-{seed}", arm, seed)
            if panel == PANELS[0] and i == 0:
                yield "cook.py", serial, "--coverage"
                yield "cook.py", high, "--coverage", "--split", "--spp", "512"
        yield run(serial, "serial-reference", "reference", SEEDS[0])
        yield run(serial, "serial-cache", "cache", SEEDS[0])
        yield run(high, "high", "reference", SEEDS[1])
        for arm in ("lean", "baseline"):
            yield run(split, arm, arm, SEEDS[1])
    for seed in (SEEDS[0], *SEEDS[2:]):
        yield ("run.py", host, high, f"{prefix}-seam-high-{seed}", "--mode", "cycle",
               "--variant", "reference", "--panel", "seam", "--seed", str(seed))
    for layout in ("wide", "guard", "grazing"):
        cook = prefix+"-"+layout
        yield "cook.py", cook, "--coverage", "--split", "--layout", layout
        for seed in SEEDS:
            yield ("run.py", host, cook, f"{prefix}-seam-{layout}-{seed}", "--mode", "cycle",
                   "--variant", "cache", "--panel", "seam", "--seed", str(seed))
    yield "test_coverage_projection.py",
    yield "test_coverage_taps.py",
    yield "test_coverage_metrics.py",
    yield "coverage_compare.py", prefix, f"{prefix}-results"
    yield "test_coverage_audit.py", prefix


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("--run", action="store_true")
    args = parser.parse_args()
    if not __debug__ or not re.fullmatch(r"[a-z][a-z0-9-]{0,15}", args.prefix):
        raise ValueError("Use assertions and a fresh lowercase prefix (1 to 16 characters)")
    if args.run:
        import numpy  # Verify the replay dependency before capturing the first frame.

        if Path.cwd() != ROOT or COVERAGE_HOME.resolve() != COVERAGE_HOME:
            raise ValueError("Run from the checkout with a local build directory")
        COVERAGE_HOME.mkdir(exist_ok=True)
        if any(COVERAGE_HOME.glob(args.prefix + "-*")):
            raise FileExistsError("Use a fresh prefix to protect earlier evidence")
    for script, *parameters in matrix(args.prefix):
        argv = [sys.executable, "-B", "-X", "utf8", str(HERE / script), *parameters]
        print(subprocess.list2cmdline(argv), flush=True)
        if args.run:
            subprocess.run(argv, check=True)


if __name__ == "__main__":
    main()

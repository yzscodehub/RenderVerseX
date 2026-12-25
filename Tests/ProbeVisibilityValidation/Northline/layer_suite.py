"""Replayable, isolated G2.9.3 Northline finite-segment experiment."""
import argparse
from pathlib import Path
import re
import subprocess
import sys

from run import LAYER_HOME, ROOT


HERE = Path(__file__).resolve().parent
SEEDS = (9457, 2603, 17389, 42131)
PANELS = ("wall", "floor")


def matrix(prefix):
    host = prefix + "-host"
    yield "build_bay.py", host, "--layers"
    for policy in ("stop", "single", "opacity"):
        yield "cook.py", f"{prefix}-{policy}", "--layers", policy, "--split"
    for panel in PANELS:
        for i, seed in enumerate(SEEDS):
            arms = ("stop", "single") if i % 2 == 0 else ("single", "stop")
            for arm in arms:
                yield ("run.py", host, f"{prefix}-{arm}", f"{prefix}-{panel}-{arm}-{seed}",
                       "--layers", arm, "--panel", panel, "--variant", "reference",
                       "--mode", "cycle", "--seed", str(seed))
    # This diagnostic was added after the paired measurements. Keep
    # its order explicit and avoid treating it as a balanced speed test.
    for i, seed in enumerate(SEEDS):
        for panel in (PANELS if i % 2 == 0 else reversed(PANELS)):
            yield ("run.py", host, prefix+"-opacity", f"{prefix}-{panel}-opacity-{seed}",
                   "--layers", "opacity", "--panel", panel, "--variant", "reference",
                   "--mode", "cycle", "--seed", str(seed))
    yield "test_layer_materials.py",
    yield "test_layer_witness.py",
    yield "test_layer_compare.py", prefix
    yield "layer_compare.py", prefix, prefix+"-results"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("--run", action="store_true")
    args = parser.parse_args()
    if not __debug__ or not re.fullmatch("[a-z][a-z0-9-]{0,12}", args.prefix):
        raise ValueError("Use assertions and a fresh lowercase prefix")
    if args.run:
        import numpy  # Check before starting any build or hardware capture.

        if Path.cwd() != ROOT or LAYER_HOME.resolve() != LAYER_HOME:
            raise ValueError("Run at the repository root with a local build directory")
        LAYER_HOME.mkdir(exist_ok=True)
        if any(LAYER_HOME.glob(args.prefix+"-*")):
            raise FileExistsError("Use a new prefix and preserve prior records")
    for script, *params in matrix(args.prefix):
        command = [sys.executable, "-B", "-X", "utf8", str(HERE/script), *params]
        print(subprocess.list2cmdline(command), flush=True)
        if args.run:
            subprocess.run(command, check=True)


if __name__ == "__main__":
    main()

"""Print or run the Northline whole-frame budget matrix on the existing Release tree."""
import argparse
from pathlib import Path
import re
import subprocess
import sys

from budget_run import HOME
from run import MOTION_HOME, ROOT


HERE = Path(__file__).resolve().parent
ORDER = (
    (9457, ("off", "reference", "settled", "restore")),
    (2603, ("reference", "restore", "off", "settled")),
    (17389, ("settled", "off", "restore", "reference")),
    (42131, ("restore", "settled", "reference", "off")),
)
PANELS = ("floor", "seam")


def measurements():
    for i, (seed, variants) in enumerate(ORDER):
        for panel in (PANELS if i%2 == 0 else reversed(PANELS)):
            for variant in variants:
                yield panel, variant, seed


def matrix(prefix):
    # A fresh prefix can reproduce the pixel comparison independently of
    # the archived G292 and G294 runs used by the original research.
    host = prefix+"-host"
    yield "budget_build.py", host
    yield "build_bay.py", host, "--motion"
    for panel in PANELS:
        layout = "uniform" if panel == "floor" else "wide"
        cook = prefix+"-"+panel
        yield "cook.py", cook, "--motion", "--budget", "--split", "--layout", layout
        yield "cook.py", cook, "--motion", "--split", "--layout", layout
        for arm in ("reference", "settled", "restore"):
            inputs = ("--panel", panel, "--variant", arm, "--seed", "2603")
            yield ("run.py", host, cook, f"{prefix}-{panel}-{arm}-2603",
                   "--motion", "--mode", "static", *inputs)
            yield ("budget_run.py", host, cook, f"{prefix}-control-{panel}-{arm}", *inputs, "--capture")
    yield "test_budget_frames.py",
    yield "test_budget_binding.py",
    yield "budget_compare.py", "--controls", "--prefix", prefix
    for panel, arm, seed in measurements():
        yield ("budget_run.py", host, prefix+"-"+panel, f"{prefix}-{panel}-{arm}-{seed}",
               "--panel", panel, "--variant", arm, "--seed", str(seed))
    yield "budget_compare.py", "--measure", "--prefix", prefix


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("--run", action="store_true")
    args = parser.parse_args()
    if not __debug__ or not re.fullmatch("[a-z][a-z0-9-]{0,11}", args.prefix):
        raise ValueError("Use a fresh lowercase prefix and enable assertions")
    if args.run:
        import numpy
        if ROOT != Path.cwd().resolve():
            raise ValueError("Run from the checkout root")
        for root in (HOME, MOTION_HOME):
            if root.resolve() != root or any(root.glob(args.prefix+"-*")):
                raise FileExistsError("Use a fresh prefix and a local build directory")
    for script, *params in matrix(args.prefix):
        command = [sys.executable, "-B", "-X", "utf8", str(HERE/script), *params]
        print(subprocess.list2cmdline(command), flush=True)
        if args.run:
            subprocess.run(command, check=True)


if __name__ == "__main__":
    main()

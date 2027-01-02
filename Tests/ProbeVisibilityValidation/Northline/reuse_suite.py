"""Dry-run by default. G2.9.4 uses the same Bay host ABI and data tree as G2.9.2."""
import argparse
from pathlib import Path
import re
import subprocess
import sys

from run import MOTION_HOME, ROOT
from motion_suite import ARMS


HERE = Path(__file__).resolve().parent


def matrix(prefix):
    host = prefix+"-host"
    yield "build_bay.py", host, "--motion"
    for position, (panel, layout) in enumerate((("floor", "uniform"), ("seam", "wide"))):
        def run(recipe, mode, seed, label=None):
            return ("run.py", host, recipe, f"{prefix}-{panel}-{label or mode}-{seed}",
                    "--motion", "--panel", panel, "--mode", "static", "--variant", mode, "--seed", str(seed))

        audit, plain = (f"{prefix}-{panel}-{suffix}" for suffix in ("audit", "rgb"))
        yield "cook.py", audit, "--motion", "--split", "--layout", layout, "--sweep"
        yield "cook.py", plain, "--motion", "--split", "--layout", layout
        for seed, _ in ARMS:
            yield run(audit, "settled", seed, "audit")
        for i, (seed, _) in enumerate(ARMS):
            modes = ("restore", "settled") if (position+i)%2 else ("settled", "restore")
            for mode in modes:
                yield run(plain, mode, seed)
        yield run(plain, "reject", 2603)
    yield "test_sweep_analysis.py",
    yield "test_return_study.py", prefix
    yield "sweep_analysis.py", prefix, prefix+"-risk"
    yield "return_study.py", prefix, prefix+"-returns"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("--run", action="store_true")
    args = parser.parse_args()
    if not __debug__ or not re.fullmatch("[a-z][a-z0-9-]{0,11}", args.prefix):
        raise ValueError("Use assertions and a fresh lowercase prefix")
    if args.run:
        import numpy

        if Path.cwd() != ROOT or MOTION_HOME.resolve() != MOTION_HOME:
            raise ValueError("Use a local build directory and checkout root")
        if any(MOTION_HOME.glob(args.prefix+"-*")) or any((MOTION_HOME.parent/"G294").glob(args.prefix+"-*")):
            raise FileExistsError("Keep previous data and choose a new prefix")
    for script, *params in matrix(args.prefix):
        command = [sys.executable, "-B", "-X", "utf8", str(HERE/script), *params]
        print(subprocess.list2cmdline(command), flush=True)
        if args.run:
            subprocess.run(command, check=True)


if __name__ == "__main__":
    main()

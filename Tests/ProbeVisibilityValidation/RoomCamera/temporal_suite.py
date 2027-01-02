"""Run the isolated G2.7.1 qualification matrix in fresh measurement directories.

The caller builds the host and two shader packages first. This program runs
the captures serially and never reuses an existing output directory.
"""
import argparse
import json
import re
from pathlib import Path
import subprocess
import sys

from run import HOME, SEEDS


def plan(prefix, host, original, candidate):
    if not all(re.fullmatch("[a-z0-9-]+", value) for value in (prefix, host, original, candidate)):
        raise ValueError("Expected local tags")
    manifest = {}
    for phase in ("series", "single", "motion", "wall"):
        seeds = SEEDS if phase in ("series", "single") else SEEDS[:1]
        manifest[phase] = {}
        for arm in ("reference", "baseline", "candidate"):
            partition = 0
            if phase == "wall":
                partition = 1 if arm == "reference" else 2
            manifest[phase][arm] = [
                dict(name=f"{prefix}-{phase}-{arm}-{seed}", seed=seed,
                     apply=int(arm != "reference"), host=host, partition=partition,
                     cook=candidate if arm == "candidate" else original)
                for seed in seeds]
    manifest["disabled"] = dict(name=f"{prefix}-disabled", seed=SEEDS[0], apply=0,
                                host=host, cook=candidate, partition=0)
    return manifest


def runs(manifest):
    for phase, mode in (("series", 1), ("single", 0), ("motion", 2), ("wall", 1)):
        arms = manifest[phase]
        for index, entries in enumerate(zip(arms["reference"], arms["baseline"],
                                            arms["candidate"], strict=True)):
            for row in (entries[::-1] if index % 2 else entries):
                yield row, mode
    yield manifest["disabled"], 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix")
    parser.add_argument("host")
    parser.add_argument("original")
    parser.add_argument("candidate")
    parser.add_argument("--run", action="store_true",
                        help="Execute all 31 hardware trials and the numerical analysis")
    args = parser.parse_args()
    manifest = plan(args.prefix, args.host, args.original, args.candidate)
    here = Path(__file__).resolve().parent
    path = HOME / (args.prefix + "-manifest.json")
    output = HOME / (args.prefix + "-metrics.json")
    commands = [
        [sys.executable, "-B", str(here/"run.py"), item["host"], item["cook"],
         item["name"], str(item["seed"]), "1", str(item["apply"]),
         str(item["partition"]), str(mode)]
        for item, mode in runs(manifest)]
    commands.append([sys.executable, "-B", str(here/"temporal_metrics.py"), str(path), str(output)])
    if args.run:
        with path.open("x",encoding="utf8") as stream:
            json.dump(manifest,stream,indent=2)
    for cmd in commands:
        print(subprocess.list2cmdline(cmd),flush=True)
        if args.run:
            subprocess.run(cmd,check=True)


if __name__ == "__main__":
    main()

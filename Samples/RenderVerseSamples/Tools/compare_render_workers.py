"""Compare scheduling observations without treating processor samples as residency time."""

import argparse
import collections
import json
from pathlib import Path
import statistics
import sys

from compare_gpu_variants import deltas, process_window
from diagnose_showcase import digest, gpu, parse, require, study, uint

POINTS = ("apply", "prepare", "policy", "build", "record", "end")


def observe(rows, requested):
    priorities = {"default": -1, "normal": 0, "performance": 0}
    expected = priorities[requested]
    by_class = collections.defaultdict(list)
    frame_classes = collections.defaultdict(list)
    changed = 0
    cycles = []
    previous = 0
    for frame in rows:
        worker = frame["graphSetup"]["worker"]
        points = worker["points"]
        require(worker["requested"] == requested and set(points) == set(POINTS), "Wrong worker observation")
        cpus = set()
        classes = set()
        for name in POINTS:
            point = points[name]
            require(point["available"] is True and type(point["priority"]) is int and
                    point["priority"] == expected, "Unverified worker priority")
            cpus.add((uint(point, "group", 16), uint(point, "processor", 8)))
            efficiency = point["efficiencyClass"]
            require(type(efficiency) is int and -1 <= efficiency <= 255, "Invalid processor class")
            require(requested != "performance" or efficiency >= 0,
                    "Performance class observation is unavailable")
            classes.add(efficiency)
            now = uint(point, "threadCycles")
            require(now >= previous, "Thread cycle counter regressed")
            previous = now
        cycles.append(previous - points["apply"]["threadCycles"])
        changed += len(cpus) > 1
        if "accepted" in frame["cpuNs"]:
            class_key = ",".join(map(str, sorted(classes)))
            frame_classes[class_key].append(uint(frame["cpuNs"], "accepted", minimum=1) / 1e6)
        label = str(points["prepare"]["efficiencyClass"])
        by_class[label].append(frame["cpuNs"]["prepare"] / 1e6)
    return dict(measuredPriority=expected, differentProcessorAtSamplePoints=changed,
                medianCyclesPerFrame=statistics.median(cycles),
                acceptedBySampledClasses={k: dict(frames=len(v), **gpu.distribution(v))
                                          for k, v in sorted(frame_classes.items())},
                preparationByStartingClass={k: dict(frames=len(v), **gpu.distribution(v))
                                            for k, v in sorted(by_class.items())})


def load(root, expected, *, motion=False):
    identity, info, tokens = study(root, True, motion=motion)
    identity["configuration"] = tokens
    directory = root / f"{identity['scene']}-pair-1-{identity['backend']}"
    raw = (directory / "frames.json").read_bytes()
    meta = (directory / "launch.json").read_bytes()
    require(digest(raw) == info["sha256"]["frames.json"] and
            digest(meta) == info["sha256"]["launch.json"], "Frame evidence changed")
    summary = (root / "summary.json").read_bytes()
    require(digest(summary) == info["sha256"]["summary.json"] and
            parse(summary)["workerObservation"] == expected, "Summary changed or identifies a different policy")
    launch = parse(meta)
    require(launch["environment"]["RVX_SHOWCASE_WORKER_OBSERVATION"] == expected, "Wrong priority request")
    start, end = process_window(launch)
    rows = parse(raw)["rows"]
    identity["work"] = info["work"]
    statistics_by_phase = dict(presentInterval=info["presentInterval"], accepted=info["renderThread"]["accepted"],
                               prepare=info["renderThread"]["prepare"], policy=info["renderThread"]["policy"],
                               graphBuild=info["renderThread"]["graphBuild"], graphRecord=info["renderThread"]["graphRecord"],
                               engineTick=info["mainThread"]["engineTick"],
                               gpuTerminal=gpu.distribution([f["gpu"]["terminalCriticalPathMs"] for f in rows]))
    return dict(identity=identity, start=start, end=end,
                run=dict(runId=info["runId"], sha256=info["sha256"], policy=expected, metrics=statistics_by_phase,
                         **observe(rows, expected)))


def compare(pairs, *, motion=False):
    require(len(pairs) >= 4 and len(pairs) % 2 == 0, "Supply at least four balanced pairs")
    previous_end, results, seen = None, [], set()
    reference, candidate = ("normal", "performance") if motion else ("default", "normal")
    for i, (a, b) in enumerate(pairs):
        if motion:
            left, right = load(a, reference, motion=True), load(b, candidate, motion=True)
        else:
            left, right = load(a, reference), load(b, candidate)
        if not i:
            key = left["identity"]
            left_first = left["start"] < right["start"]
        require(key == left["identity"] == right["identity"], "Worker study workload changed")
        first, last = (left, right) if left_first != bool(i % 2) else (right, left)
        require((not previous_end or first["start"] >= previous_end) and first["end"] <= last["start"],
                "Worker comparisons must be serial and alternate order")
        previous_end = last["end"]
        for record in (left, right):
            run = record["run"]["runId"]
            require(run not in seen, "Duplicate worker run")
            seen.add(run)
        results.append({"first": first["run"]["policy"], reference: left["run"], candidate: right["run"]})
    metrics = {k: deltas([(pair[reference]["metrics"][k], pair[candidate]["metrics"][k])
                          for pair in results]) for k in results[0][reference]["metrics"]}
    return dict(schema="RVX.RenderWorkerStudy", schemaVersion=1, diagnosticOnly=True,
                scope=f"{candidate} minus {reference}. Positions are snapshots. Class -1 means unavailable. "
                      "Cycle counts are not elapsed durations. No FPS qualification.",
                identity=key, pairs=results, metrics=metrics)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pair", action="append", nargs=2, type=Path, required=True,
                        metavar=("REFERENCE", "CANDIDATE"))
    parser.add_argument("--motion", action="store_true",
                        help="Compare normal and performance CPU placement on a prepared Bistro tour. "
                             "Fixed views compare default and normal thread priorities.")
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args(argv)
    try:
        result = compare(args.pair, motion=args.motion)
        encoded = json.dumps(result, allow_nan=False, indent=2)
        with args.output.open("x", encoding="utf-8") as output:
            output.write(encoded + "\n")
        for phase, row in result["metrics"].items():
            print(f"{phase}: {row['referenceMeanMs']:.3f} -> {row['candidateMeanMs']:.3f} ms"
                  f"  faster {row['fasterPairs']}/{len(args.pair)}")
    except (OSError, ValueError, KeyError, IndexError, TypeError, OverflowError, AttributeError) as exc:
        print(f"Worker study rejected: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

"""Rank CPU render setup work in detailed Release frame series without counting nested scopes twice."""

import argparse
from collections import defaultdict
import hashlib
import json
import math
from pathlib import Path
import statistics


def require(ok, message):
    if not ok:
        raise ValueError(message)


def integer(value):
    require(type(value) is int and value >= 0, f"Expected a nonnegative integer, got {value!r}")
    return value


def dist(values, scale=1):
    ordered = sorted(value / scale for value in values)
    return {"mean": statistics.fmean(ordered), "p95": ordered[math.ceil(.95 * len(ordered)) - 1],
            "max": ordered[-1]}


def summarize(frames):
    rows = frames["rows"]
    require(frames["schema"] == "RVX.SampleBenchmarkFrameSeries" and frames["schemaVersion"] == 1 and
            frames["showcaseProfile"] in ("realtime", "cinematic") and
            len(rows) == frames["requestedMeasuredFrames"] == frames["cpuSampleCount"] ==
            frames["gpuSampleCount"] and rows, "Missing measured frames")
    first = rows[0]["sourceFrameSequence"]
    totals = defaultdict(lambda: [0] * len(rows))
    creations = defaultdict(lambda: defaultdict(lambda: [0] * len(rows)))
    presence = defaultdict(set)
    counts = defaultdict(lambda: [0] * len(rows))
    for i, row in enumerate(rows):
        sequence = row["sourceFrameSequence"]
        require(sequence == first + i and row["tick"] == frames["warmupFrames"] + i + 1,
                "Discontinuous measurement")
        trace = row["graphSetup"]
        require(trace["sequence"] == sequence and trace["events"], "Stale or absent graph setup capture")
        for event in trace["events"]:
            kind, name = event["scope"], event["name"]
            require(kind in ("phase", "feature", "pass", "record") and isinstance(name, str) and name,
                    "Invalid setup scope")
            key = kind, name
            totals[key][i] += integer(event["ns"])
            counts[key][i] += 1
            presence[key].add(i)
            for resource, counters in event["create"].items():
                detail = creations[key][resource]
                calls = integer(counters["calls"])
                require(calls > 0, "Resource event has no creation attempts")
                if not detail[i]:
                    detail[i] = [0, 0, 0]
                detail[i][0] += calls
                detail[i][1] += integer(counters["ns"])
                detail[i][2] += integer(counters["requestedBytes"])
        graph = ("phase", "BuildRenderGraph")
        render = ("phase", "RenderAcceptedFrame")
        require(counts[graph][i] == counts[render][i] == 1 and
                0 < totals[graph][i] <= integer(row["cpuNs"]["graphBuild"]) and
                totals[graph][i] <= totals[render][i] <= row["cpuNs"]["accepted"],
                "Incoherent graph/owner timings")

    result = {"runId": frames["runId"], "measuredFrames": len(rows)}
    if "hostNs" in rows[0]:
        result["hostMs"] = {key: dist([integer(row["hostNs"][key]) for row in rows], 1e6)
                            for key in rows[0]["hostNs"]}
    for scope in ("phase", "feature", "pass", "record"):
        metrics = []
        for key, values in totals.items():
            if key[0] != scope:
                continue
            resources = {}
            for name, records in creations[key].items():
                calls, ns, size = zip(*(record or (0, 0, 0) for record in records))
                resources[name] = {"calls": dist(calls), "inclusiveMs": dist(ns, 1e6),
                                   "requestedBytes": dist(size)}
            metrics.append({"name": key[1], "inclusiveMs": dist(values, 1e6),
                            "framesPresent": len(presence[key]), "events": dist(counts[key]),
                            "creations": resources})
        result[scope] = sorted(metrics, key=lambda entry: -entry["inclusiveMs"]["mean"])
    return result


def summarize_study(root):
    root = root.resolve(strict=True)
    summary = json.loads((root / "summary.json").read_bytes())
    require(summary["schema"] == "RVX.ShowcasePerformance" and summary["runId"] == root.name and
            summary.get("traceSetup") is True and summary["runs"], "Expected a detailed setup study")
    entries = []
    path_name = summary.get("renderPath", "direct")
    pipeline = summary.get("pipeline", "deferred")
    require(path_name in ("direct", "gpu-driven") and pipeline in ("deferred", "forward-plus"),
            "Unknown pipeline or submission path")
    for run in summary["runs"]:
        directory = (root / run["artifacts"]).resolve(strict=True)
        require(directory.parent == root, "Measurement outside the study")
        path = directory / "frames.json"
        data = path.read_bytes()
        require(hashlib.sha256(data).hexdigest() == run["frameSeriesSha256"].lower(), "Frame series changed")
        frames = json.loads(data)
        require(frames["runId"] == f"{root.name}-{directory.name}" and frames["sample"] == run["scene"] and
                frames["showcaseProfile"] == summary["showcaseProfile"] and
                frames["renderPath"] == path_name == run.get("renderPath", "direct") and
                run.get("pipeline", "deferred") == pipeline and
                frames["warmupFrames"] == summary["warmupFrames"] and
                len(frames["rows"]) == summary["measuredFrames"], "Unexpected setup series identity")
        if "renderPath" in summary:
            tiers = ("IndirectGrouped", "GPUResidentScene") if path_name == "gpu-driven" else ("Direct",)
            require(run["executedTier"] in tiers and
                    all(frame["submission"]["executedTier"] == run["executedTier"] for frame in frames["rows"]),
                    "Inconsistent submission tier")
        result = summarize(frames)
        result.update(scene=run["scene"], backend=run["backend"], pair=run["pair"],
                      pipeline=pipeline, renderPath=path_name, executedTier=run.get("executedTier"),
                      frameSeriesSha256=run["frameSeriesSha256"])
        entries.append(result)
    return {"schema": "RVX.RenderSetupBreakdown", "schemaVersion": 1,
            "executableSha256": summary["executableSha256"],
            "scope": "Synchronous render-thread CPU. Costs include nested calls. Samples outside a scope contribute zero.",
            "runs": entries}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    result = summarize_study(args.directory)
    with (args.directory / "setup.json").open("x", encoding="utf-8") as output:
        json.dump(result, output, indent=2, allow_nan=False)
        output.write("\n")
    for run in result["runs"]:
        print(run["scene"], run["backend"], run["pair"])
        for category in ("phase", "feature", "pass", "record"):
            print("  " + category, " ".join(f"{item['name']}={item['inclusiveMs']['mean']:.3f}ms"
                                           for item in run[category][:5]))

"""Compare four or more alternating A/B pairs of fixed Graphics-only GPU studies."""

import argparse
from datetime import datetime, timedelta
import json
import math
from pathlib import Path
import statistics
import sys

from diagnose_showcase import digest, parse, require, study


def process_window(launch):
    start, end = (datetime.fromisoformat(launch[k].replace("Z", "+00:00"))
                  for k in ("processStartedAtUtc", "processExitedAtUtc"))
    elapsed = launch["elapsedMs"]
    require(start.utcoffset() == end.utcoffset() == timedelta(0) and end > start and
            type(elapsed) in (float, int) and math.isfinite(elapsed) and elapsed > 0, "Invalid run window")
    return start, end


def launch_window(launch):
    if "processStartedAtUtc" in launch or "processExitedAtUtc" in launch:
        require("processStartedAtUtc" in launch and "processExitedAtUtc" in launch,
                "Incomplete process window")
        return (*process_window(launch), "process")
    # Historic launch records predate process-level UTC capture. This is an
    # estimate from the setup start and process elapsed time, not a proof
    # of hardware exclusivity. Keep it explicitly labelled for old studies.
    start = datetime.fromisoformat(launch["startedAtUtc"].replace("Z", "+00:00"))
    ms = launch["elapsedMs"]
    require(start.utcoffset() == timedelta(0) and type(ms) in (float, int) and
            math.isfinite(ms) and ms > 0, "Invalid launch timing")
    return start, start + timedelta(milliseconds=ms), "legacy-estimate"


def load_run(root):
    identity, info, timing = study(root, False)
    # Bind chronology to the original launch. The absolute timestamps of two
    # processes never enter the GPU duration calculations.
    raw = (root / f"{identity['scene']}-pair-1-{identity['backend']}" / "launch.json").read_bytes()
    require(digest(raw) == info["sha256"]["launch.json"], "Launch record changed after validation")
    launch = parse(raw)
    start, end, clock = launch_window(launch)
    identity["chronology"] = clock
    identity["readyLimits"] = info["readyLimits"]
    variant = identity.pop("shaderInventorySha256")
    identity.update({key: timing[key] for key in (
        "seed", "fixedNumerator", "fixedDenominator", "startTick", "capabilityHash",
        "timestampFrequency", "timestampValidBits", "passSchemaHash", "work", "osBuild")})
    identity["orderedPasses"] = [p["passName"] for p in sorted(timing["passes"],
                                                              key=lambda v: v["executionIndex"])]
    values = {p["passName"]: p for p in timing["perFrameTotalsByName"]}
    return dict(identity=identity, variant=variant, start=start,
                end=end, runId=info["runId"], hashes=info["sha256"],
                terminal=timing["terminal"], values=values)


def deltas(pairs):
    a = [x["meanMs"] for x, _ in pairs]
    b = [x["meanMs"] for _, x in pairs]
    changes = [y - x for x, y in zip(a, b)]
    # Equal frame count per process. Report per-run P95s separately. The
    # mean of percentiles is not a percentile of the entire frame series.
    return dict(referenceMeanMs=statistics.fmean(a), candidateMeanMs=statistics.fmean(b),
                medianPairedDeltaMs=statistics.median(changes), pairedDeltaMs=changes,
                fasterPairs=sum(t < 0 for t in changes),
                referenceP95Ms=[x["p95Ms"] for x, _ in pairs],
                candidateP95Ms=[x["p95Ms"] for _, x in pairs])


def compare(pairs):
    require(len(pairs) >= 4 and len(pairs) % 2 == 0, "Use at least four order-balanced pairs")
    seen = set()
    previous_end = None
    ids, references, candidates = [], [], []
    for index, (left, right) in enumerate(pairs):
        a, b = load_run(left), load_run(right)
        for run in (a, b):
            require(run["runId"] not in seen, "Repeated run in shader study")
            seen.add(run["runId"])
        if index == 0:
            expected = a["identity"]
            variants = a["variant"], b["variant"]
            require(variants[0] != variants[1], "Both shader inventories are identical")
            starts_with_a = a["start"] < b["start"]
        require(a["identity"] == b["identity"] == expected, "Different device, workload or graph")
        require((a["variant"], b["variant"]) == variants, "Shader inventory drift")
        first, last = (a, b) if starts_with_a != bool(index % 2) else (b, a)
        require((previous_end is None or first["start"] >= previous_end) and
                last["start"] >= first["end"], "Expected non-overlapping, alternating run order")
        previous_end = last["end"]
        ids.append(dict(order="AB" if first is a else "BA",
                        runs=[dict(runId=run["runId"], sha256=run["hashes"],
                                   startedAtUtc=run["start"].isoformat(), endedAtUtc=run["end"].isoformat()) for run in (a, b)]))
        references.append(a)
        candidates.append(b)
    terminal = deltas([(a["terminal"], b["terminal"]) for a, b in zip(references, candidates)])
    passes = [dict(passName=name, **deltas([(a["values"][name], b["values"][name])
              for a, b in zip(references, candidates)])) for name in references[0]["values"]]
    return dict(schema="RVX.ShowcaseGpuVariantComparison", schemaVersion=1, diagnosticOnly=True,
                queueMode="GraphicsOnly", identity=expected, referenceShaderSha256=variants[0],
                candidateShaderSha256=variants[1], pairs=ids, measuredFramesPerRun=300,
                scope="Candidate minus reference. No FPS, Auto decision or visual approval.",
                terminal=terminal, passes=sorted(passes, key=lambda p: -abs(p["medianPairedDeltaMs"])))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pair", action="append", nargs=2, type=Path,
                        metavar=("REFERENCE", "CANDIDATE"), required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        result = compare(args.pair)
        encoded = json.dumps(result, ensure_ascii=False, allow_nan=False, indent=2)
        with args.output.open("x", encoding="utf-8", newline="\n") as stream:
            stream.write(encoded + "\n")
        for row in [dict(passName="Graphics terminal", **result["terminal"]), *result["passes"][:6]]:
            print(f"{row['passName']}  {row['referenceMeanMs']:.3f} -> {row['candidateMeanMs']:.3f} ms"
                  f"  median delta {row['medianPairedDeltaMs']:+.3f} ms"
                  f"  faster {row['fasterPairs']}/{len(args.pair)}")
    except (OSError, ValueError, KeyError, IndexError, TypeError, OverflowError, AttributeError) as error:
        print(f"GPU variant comparison rejected: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

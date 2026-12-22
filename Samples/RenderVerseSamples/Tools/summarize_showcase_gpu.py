"""Validate Graphics-only showcase traces and rank measured GPU pass intervals."""

import argparse
from collections import Counter, defaultdict
import hashlib
import json
import math
from pathlib import Path
import re
import statistics


WARMUP = 60
MEASURED = 300
SAMPLES = ("bistro-showcase", "rainfall-gorge", "authored-living-room", "roadside-station")
IDENTITY = ("runId", "sample", "view", "backend", "adapterName", "driverVersion", "osBuild",
            "capabilityHash", "manifestSha256", "pipeline", "showcaseProfile", "renderPath",
            "sourceCommit", "preset", "quality")
COUNTERS = ("directOpaqueDraws", "indirectOpaqueBatches", "indirectSourcePackets",
            "visibleObjects", "directionalShadowDraws", "localShadowDraws")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def unique_object(items):
    result = {}
    for key, value in items:
        require(key not in result, f"Duplicate JSON key {key!r}")
        result[key] = value
    return result


def reject_constant(token):
    raise ValueError(f"Non-finite JSON number {token}")


def uint(row, key, bits=64, minimum=0):
    value = row.get(key)
    require(type(value) is int and minimum <= value < 1 << bits, f"Invalid {key}")
    return value


def text(row, key):
    value = row.get(key)
    require(isinstance(value, str) and value.strip() and "\0" not in value, f"Invalid {key}")
    value.encode("utf-8")
    return value


def sha256(value, field):
    require(re.fullmatch("[a-f0-9]{64}", value) and value != "0" * 64, f"Invalid {field}")


def schema_hash(names):
    """HashPassSchema uses FNV-1a over decimal values and UTF-8 names, each terminated by FF."""
    value = 14695981039346656037
    fields = [str(len(names))]
    for index, name in enumerate(names):
        fields.extend((str(index), name))
    for field in fields:
        for byte in field.encode("utf-8") + b"\xff":
            value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return value


def header(report):
    require(isinstance(report, dict) and report.get("schema") == "RVX.ShowcaseGpuPassReport" and
            uint(report, "schemaVersion") == 1 and report.get("diagnosticOnly") is True and
            report.get("queueMode") == "GraphicsOnly", "Expected a GraphicsOnly diagnostic report v1")
    identity = {key: text(report, key) for key in IDENTITY}
    for key in ("capabilityHash", "manifestSha256"):
        sha256(identity[key], key)
    require(re.fullmatch("[a-f0-9]{40}|[a-f0-9]{64}", identity["sourceCommit"]) and
            re.fullmatch("[a-zA-Z0-9_.-]{1,128}", identity["preset"]), "Invalid build identity")
    require(identity["sample"] in SAMPLES and identity["backend"] in ("dx12", "vulkan") and
            identity["view"] not in ("play", "walkthrough") and
            identity["quality"] == "high" and
            identity["pipeline"] in ("deferred", "forward-plus") and
            identity["showcaseProfile"] in ("realtime", "cinematic") and
            identity["renderPath"] in ("direct", "gpu-driven"), "Invalid showcase configuration")
    require(identity["sample"] != "rainfall-gorge" or identity["renderPath"] == "direct",
            "Rainfall Gorge requires Direct")
    for key in ("width", "height", "seed", "fixedNumerator", "fixedDenominator"):
        identity[key] = uint(report, key, 32, 1)
    for key in ("startTick", "passSchemaHash"):
        identity[key] = uint(report, key, minimum=1)
    require((identity["width"], identity["height"]) == (2560, 1440), "Unexpected output extent")
    require(uint(report, "warmupFrames") == WARMUP and uint(report, "measuredFrames") == MEASURED and
            isinstance(report.get("frames"), list) and len(report["frames"]) == MEASURED,
            "Expected 60 warmup and 300 measured frames")
    return identity


def milliseconds(row, key, ticks, frequency):
    observed = row.get(key)
    expected = ticks * 1000.0 / frequency
    require(type(observed) in (int, float) and 0 <= observed <= (1 << 64) * 1000 and
            abs(observed - expected) <= max(1e-9, expected * 1e-9),
            f"{key} disagrees with device timestamps")
    return expected


def span(row, prefix, frequency):
    start, end = uint(row, prefix + "Start"), uint(row, prefix + "End")
    require(0 < end and start <= end, f"Invalid {prefix} timestamp span")
    return start, end, milliseconds(row, prefix + "Ms", end - start, frequency)


def distribution(values):
    ordered = sorted(values)
    return {"meanMs": statistics.fmean(ordered), "p50Ms": statistics.median(ordered),
            "p95Ms": ordered[math.ceil(.95 * len(ordered)) - 1]}


def summarize(raw):
    report = json.loads(raw.decode("utf-8"), object_pairs_hook=unique_object, parse_constant=reject_constant)
    identity = header(report)
    direct = identity["renderPath"] == "direct"
    tiers = ("Direct",) if direct else ("IndirectGrouped", "GPUResidentScene")
    receipts = set()
    ordered_names = None
    per_pass, by_name = defaultdict(list), defaultdict(list)
    terminal, graph = [], []
    work = {field: [] for field in COUNTERS}
    previous_completion = 0
    previous_terminal_end = 0
    for i, frame in enumerate(report["frames"]):
        try:
            require(isinstance(frame, dict) and uint(frame, "sampleIndex") == i and
                    uint(frame, "submittedFrame") == uint(frame, "completedFrame") == WARMUP + i + 1,
                    "Incorrect submission or completion ordinal")
            sequence = uint(frame, "sourceFrameSequence", minimum=1)
            completion = uint(frame, "completionValue", minimum=1)
            frequency = uint(frame, "timestampFrequency", minimum=1)
            bits = uint(frame, "timestampValidBits", 8, 1)
            receipt = text(frame, "receiptSha256")
            sha256(receipt, "receiptSha256")
            require(receipt not in receipts, "Repeated receipt identity")
            receipts.add(receipt)
            if i == 0:
                first_sequence, clock, tier = sequence, frequency, text(frame, "executedTier")
            require(sequence == first_sequence + i and completion > previous_completion,
                    "Discontinuous source frame or non-increasing completion")
            previous_completion = completion
            require(frequency == clock and bits == 64, "Inconsistent device clock")
            require(tier in tiers and frame.get("selectedTier") == frame.get("executedTier") == tier and
                    frame.get("tierFallbackReason") == "None", "Tier change, fallback or wrong path")
            for field in COUNTERS:
                work[field].append(uint(frame, field, 32))
            draws, batches, packets = (frame[k] for k in COUNTERS[:3])
            require((direct and draws > 0 and batches == packets == 0) or
                    (not direct and draws == 0 and 0 < batches <= packets), "Inconsistent lane work")

            ts, te, terminal_ms = span(frame, "terminal", frequency)
            gs, ge, graph_ms = span(frame, "graph", frequency)
            require(ts >= previous_terminal_end, "Terminal command intervals overlap or regress")
            require(ts <= gs <= ge <= te, "Graph is outside the terminal command interval")
            previous_terminal_end = te
            terminal.append(terminal_ms)
            graph.append(graph_ms)
            passes = frame.get("passes")
            require(isinstance(passes, list) and passes, "Missing pass timings")
            names, totals = [], defaultdict(int)
            previous_end = gs
            for j, item in enumerate(passes):
                require(isinstance(item, dict) and uint(item, "executionIndex") == j,
                        f"Wrong execution index at pass {j}")
                name = text(item, "passName")
                names.append(name)
                start, end = uint(item, "startTimestamp"), uint(item, "endTimestamp")
                ticks = uint(item, "elapsedTimestampTicks")
                require(previous_end <= start <= end <= ge and end > 0 and end - start == ticks and
                        (j != 0 or start == gs), f"Invalid pass timestamps at index {j}")
                previous_end = end
                per_pass[j].append(milliseconds(item, "durationMs", ticks, frequency))
                totals[name] += ticks
            require(previous_end == ge, "Graph does not end at the last pass")
            if ordered_names is None:
                require(schema_hash(names) == identity["passSchemaHash"], "Wrong passSchemaHash")
                ordered_names = names
            require(names == ordered_names, "Pass order or names changed")
            for name, ticks in totals.items():
                by_name[name].append(ticks * 1000.0 / frequency)
        except ValueError as exc:
            raise ValueError(f"Sample {i}: {exc}") from exc

    ranked = [{"executionIndex": j, "passName": name, **distribution(per_pass[j])}
              for j, name in enumerate(ordered_names)]
    counts = Counter(ordered_names)
    grouped = [{"passName": name, "executionsPerFrame": counts[name], **distribution(values)}
               for name, values in by_name.items()]
    return {
        "schema": "RVX.ShowcaseGpuPassSummary", "schemaVersion": 1, "diagnosticOnly": True,
        "queueMode": "GraphicsOnly", "sourceSha256": hashlib.sha256(raw).hexdigest(), **identity,
        "warmupFrames": WARMUP, "measuredFrames": MEASURED,
        "firstSourceFrameSequence": first_sequence, "lastSourceFrameSequence": sequence,
        "timestampFrequency": clock, "timestampValidBits": bits,
        "selectedTier": tier, "executedTier": tier, "tierFallbackReason": "None",
        "scope": "Graphics-only GPU timestamps. Terminal spans prelude through terminal commands. "
                 "Graph spans first through last pass. Neither includes CPU work or Present.",
        "percentiles": "P50 median, P95 nearest rank",
        "terminal": distribution(terminal), "graph": distribution(graph),
        "passes": sorted(ranked, key=lambda p: -p["meanMs"]),
        "perFrameTotalsByName": sorted(grouped, key=lambda p: -p["meanMs"]),
        "work": {k: {"min": min(v), "max": max(v), "mean": statistics.fmean(v)} for k, v in work.items()},
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        summary = summarize(args.report.read_bytes())
        encoded = json.dumps(summary, indent=2, ensure_ascii=False, allow_nan=False) + "\n"
        with args.output.open("x", encoding="utf-8", newline="\n") as stream:
            stream.write(encoded)
    except (OSError, ValueError) as exc:
        parser.exit(1, f"{exc}\n")


if __name__ == "__main__":
    main()

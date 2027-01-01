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
GI_FIELDS = ("sceneGI", "sceneGISamples", "sceneGISamplingFlags")
# Cache verification permits GraphicsOnly diagnostics. Screen verification
# and mask audits still require screenshot-only launches.
GI_TIMING_FLAGS = (0, 1, 2, 3, 16, 17, 18, 19, 64, 65, 192, 193, 320, 321, 576, 577)
CACHE_MODES = ("source", "fill", "verify", "reuse")
GI_MODES = {"sceneGISurfaceMode": ((192, 193), CACHE_MODES, "--scene-gi-surface"),
            "sceneGIRadianceMode": ((320, 321), CACHE_MODES, "--scene-gi-radiance"),
            "sceneGIAdaptiveMode": ((576, 577), ("observe", "reuse"), "--scene-gi-adaptive")}
GI_PHASES = {
    "trace": ("RayTracedDiffuseGI",),
    "selection": ("DiffuseGIProbeSelection",),
    "spatial": ("DiffuseGISpatial1", "DiffuseGISpatial2"),
    "temporal": ("DiffuseGITemporalResolve",),
    "composite": ("DiffuseGIReplacement",),
    "clear": ("DiffuseGICounterClear",),
    "diagnostics": ("DiffuseGIDiagnosticReadback",),
    "rtBuild": ("RayTracingSceneBuild",),
}
GATHER_PHASES = GI_PHASES | {"selection": ("DiffuseGIProbePlan8",), "gather": ("DiffuseGIProbeGather8",)}
STATIC_VIEWS = {"rainfall-gorge": ("hero", "shore", "forest", "cascade", "vista"),
                "roadside-station": ("hero", "bay", "detail"), "authored-living-room": ("hero",),
                "bistro-showcase": ("hero", "street", "overview", "interior")}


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


def sampling_mode(record, flags):
    selected = (None, None)
    for field, (allowed, modes, _) in GI_MODES.items():
        if flags in allowed:
            mode = text(record, field)
            require(mode in modes, f"Invalid {field}")
            selected = (field, mode)
        else:
            require(field not in record, f"Unexpected {field}")
    return selected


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
    if any(k in report for k in GI_FIELDS):
        require(report.get("sceneGI") == "diffuse" and uint(report, "sceneGISamples") == 1 and
                uint(report, "sceneGISamplingFlags", 32) in GI_TIMING_FLAGS, "Invalid SceneGI mode or audit flags")
        require(identity["pipeline"] == "deferred" and identity["renderPath"] == "direct" and
                identity["showcaseProfile"] == "realtime" and identity["view"] in STATIC_VIEWS[identity["sample"]],
                "SceneGI requires a static Realtime Deferred Direct profile")
        identity.update({key: report[key] for key in GI_FIELDS})
    key, mode = sampling_mode(report, identity.get("sceneGISamplingFlags"))
    if mode:
        identity[key] = mode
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


def validate_scene_gi_passes(names, flags):
    require(type(flags) is int and flags in GI_TIMING_FLAGS, "Invalid SceneGI timing flags")
    phases = GATHER_PHASES if flags & 64 else GI_PHASES
    counts = Counter(names)
    required = {name for group, group_names in phases.items() if group != "rtBuild"
                for name in group_names if group != "selection" or flags & (2 | 64)}
    actual = {n for n in names if n.startswith(("DiffuseGI", "RayTracedDiffuseGI"))}
    require(actual == required and all(counts[name] == 1 for name in required) and
            counts["RayTracingSceneBuild"] <= 1,
            "Missing, repeated or unexpected SceneGI work")
    # Legacy selection is independent of clear. Plan8 writes diagnostics
    # after clear, and the atlas must be gathered before either spatial pass.
    trace = names.index("RayTracedDiffuseGI")
    require(all(i < trace for i, name in enumerate(names)
                if name in ("DiffuseGICounterClear", "DiffuseGIProbeSelection", "RayTracingSceneBuild")),
            "SceneGI prerequisite follows the trace")
    chain = ("clear", "selection", "trace", "gather") if flags & 64 else ("trace",)
    chain += ("spatial", "temporal", "composite", "diagnostics")
    chain = [name for group in chain for name in phases[group]]
    require(all(names.index(a) < names.index(b) for a, b in zip(chain, chain[1:])),
            "SceneGI dependency order violated")
    return phases


def scene_gi_timings(names, samples, terminal, phases=GI_PHASES):
    def measured(count, values):
        result = dict(measured=bool(count), executionsPerFrame=count)
        if not count:
            return dict(result, zeroTickFrames=None, meanMs=None, p50Ms=None, p95Ms=None)
        require(len(values) == MEASURED, "Incomplete SceneGI interval coverage")
        return dict(result, zeroTickFrames=values.count(0), **distribution(values))

    groups = {group: measured(sum(names.count(n) for n in passes), samples[group])
              for group, passes in phases.items()}
    total = sum(v["executionsPerFrame"] for k, v in groups.items() if k != "rtBuild")
    groups["total"] = measured(total, samples["total"])
    groups["terminal"] = measured(1, terminal)
    return groups


def validate_scene_gi_launch(summary, launch, path):
    """The native report includes zero flags. The launch omits zero flags."""
    require(isinstance(launch, dict) and launch.get("sceneGI") == "diffuse" and
            uint(launch, "sceneGISamples") == 1 and launch.get("timedOut") is False and
            uint(launch, "exitCode") == 0 and launch.get("traceSetup") is False,
            "Incomplete SceneGI launch")
    flags = uint(summary, "sceneGISamplingFlags", 32)
    require(flags in GI_TIMING_FLAGS, "Invalid SceneGI timing flags")
    field, mode = sampling_mode(summary, flags)
    require(sampling_mode(launch, flags) == (field, mode), "Wrong SceneGI sampling launch mode")
    if mode in ("verify", "observe"):
        require(summary.get("queueMode") == "GraphicsOnly" and summary.get("diagnosticOnly") is True,
                "Verification or observation requires a dedicated GPU pass diagnostic")
    require((uint(launch, "sceneGISamplingFlags", 32) == flags if flags else "sceneGISamplingFlags" not in launch),
            "Wrong SceneGI launch flags")
    require(launch.get("scene") == summary["sample"] and
            all(launch.get(k) == summary[k] for k in ("backend", "pipeline", "showcaseProfile", "renderPath")) and
            text(launch, "manifestSha256").lower() == summary["manifestSha256"] and
            launch.get("camera") == {"view": summary["view"], "mode": "static", "showcaseTour": False} and
            launch["camera"]["showcaseTour"] is False, "SceneGI launch identity changed")
    env = launch.get("environment")
    require(isinstance(env, dict) and env.get("RVX_VALIDATION_RUN_ID") == summary["runId"] and
            env.get("RVX_VALIDATION_SOURCE_COMMIT") == summary["sourceCommit"] and
            env.get("RVX_VALIDATION_PRESET") == summary["preset"] and
            env.get("RVX_SHOWCASE_PREPARE_AHEAD") == env.get("RVX_SHOWCASE_SETUP_TIMING") == "0" and
            env.get("RVX_SHOWCASE_WORKER_OBSERVATION") == "", "Unexpected SceneGI launch environment")
    start = summary["startTick"]
    require(launch.get("measuredTickRange") == [start + WARMUP + 1, start + WARMUP + MEASURED],
            "Wrong SceneGI launch ticks")
    arguments = launch.get("arguments")
    require(isinstance(arguments, list) and all(type(a) is str for a in arguments), "Invalid SceneGI arguments")
    values = {"--sample": summary["sample"], "--backend": summary["backend"], "--pipeline": "deferred",
              "--showcase-profile": "realtime", "--quality": "high", "--render-path": "direct",
              "--width": "2560", "--height": "1440", "--view": summary["view"],
              "--report": str(path.with_name("sample.json")), "--showcase-gpu-pass-report": str(path),
              "--cooked-shader-root": text(launch, "shaderRoot"), "--capture-tick": str(start),
              "--frames": str(start), "--scene-gi": "diffuse", "--scene-gi-samples": "1"}
    switches = {"--smoke", "--no-validation", "--wait-ready"}
    if "--borderless-window" in arguments:
        switches.add("--borderless-window")
    if flags & 1:
        values["--scene-gi-mask"] = "alpha"
    if flags & 2:
        switches.add("--scene-gi-probes")
    if flags & (16 | 64):
        group = ["--scene-gi", "diffuse", "--scene-gi-samples", "1"]
        if flags & 1:
            group.extend(("--scene-gi-mask", "alpha"))
        if flags & 2:
            group.append("--scene-gi-probes")
        if flags & 64:
            switches.add("--scene-gi-gather")
            group.append("--scene-gi-gather")
            if mode:
                option = GI_MODES[field][2]
                values[option] = mode
                group.extend((option, mode))
        else:
            values["--scene-gi-screen"] = "trace"
            group.extend(("--scene-gi-screen", "trace"))
        start = arguments.index("--scene-gi")
        require(arguments[start:start + len(group)] == group, "Wrong SceneGI sampling timing launch")
    limits = {"--ready-timeout-ms": (30000, 3600000), "--ready-max-frames": (512, 10000)}
    args = iter(arguments)
    for option in args:
        if option in switches:
            switches.remove(option)
        elif option in limits:
            low, high = limits.pop(option)
            raw = next(args, "")
            require(re.fullmatch("[1-9][0-9]{0,6}", raw) and low <= int(raw) <= high, "Bad " + option)
        else:
            require(option in values and next(args, None) == values.pop(option),
                    "Unexpected, repeated or mismatched SceneGI argument: " + option)
    require(not values and not switches and not limits, "Missing SceneGI launch arguments")


def summarize(raw):
    report = json.loads(raw.decode("utf-8"), object_pairs_hook=unique_object, parse_constant=reject_constant)
    identity = header(report)
    direct = identity["renderPath"] == "direct"
    tiers = ("Direct",) if direct else ("IndirectGrouped", "GPUResidentScene")
    receipts = set()
    ordered_names = None
    per_pass, by_name = defaultdict(list), defaultdict(list)
    terminal, graph = [], []
    scene_gi = "sceneGI" in identity
    phase_times = defaultdict(list)
    work = {field: [] for field in COUNTERS}
    previous_completion = 0
    previous_terminal_end = 0
    for i, frame in enumerate(report["frames"]):
        try:
            require(isinstance(frame, dict) and uint(frame, "sampleIndex") == i and
                    uint(frame, "submittedFrame") == uint(frame, "completedFrame") == WARMUP + i + 1,
                    "Incorrect submission or completion ordinal")
            if scene_gi:
                require(frame.get("sceneGIExecuted") is True, "Missing actual SceneGI execution")
                uint(frame, "sceneRevision", minimum=1)
                for key in ("surfaceGeneration", "configurationRevision"):
                    require(uint(frame, key, minimum=1) == report["frames"][0][key],
                            f"SceneGI {key} changed during pass profiling")
            else:
                require("sceneGIExecuted" not in frame, "Undeclared SceneGI execution")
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
                if scene_gi:
                    phases = validate_scene_gi_passes(names, identity["sceneGISamplingFlags"])
                else:
                    require(not {"DiffuseGIProbeSelection", "DiffuseGIProbePlan8", "DiffuseGIProbeGather8"}.intersection(names),
                            "Undeclared SceneGI probes")
                ordered_names = names
            require(names == ordered_names, "Pass order or names changed")
            if scene_gi:
                # Aggregate integer device ticks inside each frame before
                # calculating distributions. Do not add independent percentiles.
                gi_ticks = 0
                for group, members in phases.items():
                    ticks = sum(totals.get(n, 0) for n in members)
                    if group != "rtBuild":
                        gi_ticks += ticks
                    if any(n in totals for n in members):
                        phase_times[group].append(ticks * 1000.0 / frequency)
                phase_times["total"].append(gi_ticks * 1000.0 / frequency)
            for name, ticks in totals.items():
                by_name[name].append(ticks * 1000.0 / frequency)
        except ValueError as exc:
            raise ValueError(f"Sample {i}: {exc}") from exc

    ranked = [{"executionIndex": j, "passName": name, **distribution(per_pass[j])}
              for j, name in enumerate(ordered_names)]
    counts = Counter(ordered_names)
    grouped = [{"passName": name, "executionsPerFrame": counts[name], **distribution(values)}
               for name, values in by_name.items()]
    summary = {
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
    if scene_gi:
        summary["sceneGITimings"] = scene_gi_timings(ordered_names, phase_times, terminal, phases)
    return summary


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        summary = summarize(args.report.read_bytes())
        if "sceneGI" in summary:
            path = args.report.absolute()
            launch = json.loads(path.with_name("launch.json").read_text(encoding="utf-8-sig"),
                                object_pairs_hook=unique_object, parse_constant=reject_constant)
            validate_scene_gi_launch(summary, launch, path)
        encoded = json.dumps(summary, indent=2, ensure_ascii=False, allow_nan=False) + "\n"
        with args.output.open("x", encoding="utf-8", newline="\n") as stream:
            stream.write(encoded)
    except (OSError, ValueError) as exc:
        parser.exit(1, f"{exc}\n")


if __name__ == "__main__":
    main()

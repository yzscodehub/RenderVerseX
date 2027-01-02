"""Match slow Present intervals to equivalent work in archived showcase repetitions."""

import argparse
from collections import defaultdict
import json
import math
from pathlib import Path
import re
import statistics

from diagnose_showcase import CPU_PHASES, checksum, digest, parse, same_path
from showcase_asset_identity import asset_location
from summarize_showcase_gpu import require, text, uint


FRAME_BUDGET_NS = 16_670_000
MINIMUM_REALTIME_FPS = 60
CLOCK = "render-steady-clock-present-return"
WORK_COUNTERS = ("visibleObjects", "directionalShadowDraws", "localShadowDraws",
                 "gpuSceneAllocationBytes", "gpuSceneUploadBytes")
SUBMISSION_COUNTERS = ("directOpaqueDraws", "indirectOpaqueBatches", "indirectSourcePackets")


def read_artifact(directory, name, sha256):
    path = directory / name
    require(path.resolve(strict=True) == path and path.is_file(), f"Invalid artifact path {path}")
    raw = path.read_bytes()
    require(digest(raw) == checksum(sha256, name), f"{name} SHA-256 mismatch in {directory.name}")
    return parse(raw)


def validate_summary(summary):
    require(summary["schema"] == "RVX.ShowcasePerformance" and uint(summary, "schemaVersion") == 1 and
            summary["traceSetup"] is False and summary.get("diagnosticOnly", False) is False and
            summary["presentClock"] == CLOCK and summary["configuration"] == "Release",
            "Expected a normal-queue Release showcase summary")
    require(re.fullmatch(r"[0-9a-f]{40}|[0-9a-f]{64}", text(summary, "sourceCommit")),
            "Invalid source commit")
    profile = summary["showcaseProfile"]
    require(profile in ("realtime", "cinematic"), "Unknown showcase profile")
    realtime = profile == "realtime"
    budget = FRAME_BUDGET_NS / 1e6 if realtime else None
    minimum_fps = MINIMUM_REALTIME_FPS if realtime else None
    require(summary.get("evaluatesRealtimeBudget", realtime) is realtime and
            summary.get("frameBudgetMs", budget) == budget and summary.get("minimumFps", minimum_fps) == minimum_fps,
            "Budget settings disagree with the showcase profile")
    backends, scenes = summary["backends"], summary["cameras"]
    require(isinstance(backends, list) and backends and len(backends) == len(set(backends)) and
            isinstance(scenes, dict) and scenes, "Invalid showcase groups")
    pairs = uint(summary, "pairs", 32, minimum=1)
    require(len(summary["runs"]) == len(scenes) * len(backends) * pairs, "Incomplete showcase runs")
    expected = {(scene, backend, pair) for scene in scenes for backend in backends
                for pair in range(1, pairs + 1)}
    actual = {(r["scene"], r["backend"], uint(r, "pair", 32, minimum=1)) for r in summary["runs"]}
    require(actual == expected and len(summary["runs"]) == len(expected),
            "Incomplete showcase runs or repeated scene/backend/pair")
    warmup = uint(summary, "warmupFrames", 32)
    count = uint(summary, "measuredFrames", 32, minimum=1)
    require(summary["measuredTickRange"] == [warmup + 1, warmup + count],
            "Invalid summary measurement window")
    return realtime


def read_run(root, summary, run):
    scene, backend, pair = run["scene"], run["backend"], run["pair"]
    label = text(run, "artifacts")
    require(label == f"{scene}-pair-{pair}-{backend}" and re.fullmatch(r"[A-Za-z0-9_.-]+", label),
            "Invalid run artifact label")
    directory = root / label
    require(directory.resolve(strict=True) == directory, f"Invalid run directory {directory}")
    launch = read_artifact(directory, "launch.json", run["launchSha256"])
    report = read_artifact(directory, "sample.json", run["reportSha256"])
    assessment = read_artifact(directory, "assessment.json", run["assessmentSha256"])
    series = read_artifact(directory, "frames.json", run["frameSeriesSha256"])
    env = launch["environment"]
    run_id = f"{text(summary, 'runId')}-{label}"
    require(uint(launch, "exitCode") == 0 and launch["timedOut"] is False and launch["traceSetup"] is False and
            env["RVX_SHOWCASE_SETUP_TIMING"] == "0" and
            env["RVX_VALIDATION_RUN_ID"] == report["validationRunId"] == series["runId"] == run_id and
            env["RVX_VALIDATION_SOURCE_COMMIT"] == summary["sourceCommit"] and
            env["RVX_VALIDATION_PRESET"] == summary["preset"] and
            checksum(launch["executableSha256"], "executable") ==
            checksum(summary["executableSha256"], "executable"), f"Launch provenance mismatch for {run_id}")
    ahead = summary["prepareAhead"]
    require(type(ahead) is bool and env["RVX_SHOWCASE_PREPARE_AHEAD"] == str(int(ahead)),
            f"Preparation mode mismatch for {run_id}")
    require(launch["scene"] == report["sampleName"] == series["sample"] == scene and
            launch["backend"] == report["backend"] == report["requestedBackend"] == backend and
            run["pipeline"] == launch["pipeline"] == summary["pipeline"] and
            run["renderPath"] == launch["renderPath"] == series["renderPath"] ==
            report["actualRenderPath"] == report["requestedRenderPath"] == summary["renderPath"] and
            run["camera"] == launch["camera"] == summary["cameras"][scene] and
            series["view"] == launch["camera"]["view"] and
            launch["showcaseProfile"] == series["showcaseProfile"] == report["showcaseProfile"] ==
            summary["showcaseProfile"] and report.get("showcaseTour", False) is launch["camera"]["showcaseTour"] and
            launch["measuredTickRange"] == run["measuredTickRange"] == summary["measuredTickRange"],
            f"Run settings mismatch for {run_id}")
    require(report["schemaId"] == "RVX.SampleReport" and report["pass"] is True and
            report["readiness"]["ready"] is True and report["fallbackReasons"] == [] and
            [report["width"], report["height"]] == summary["extent"] and report["quality"] == "high",
            f"Invalid sample report for {run_id}")
    runtime = report["runtimeComposition"]
    require(runtime["runtimeOnlyComposition"] is True and runtime["qualifiedCookedShaderProvider"] is True and
            runtime["cookedResourcePolicy"] is True and runtime["sourceShaderFallbackEnabled"] is False and
            same_path(runtime["cookedShaderRoot"], launch["shaderRoot"]),
            f"Cooked shader provider or root mismatch for {run_id}")
    catalog = summary["catalogs"][scene]
    for launch_key, expected in (("catalogSha256", catalog["sha256"]),
                                 ("manifestSha256", catalog["manifestSha256"]),
                                 ("shaderInventorySha256", summary["shaderInventoryHashes"][backend])):
        require(checksum(launch[launch_key], launch_key) == checksum(expected, launch_key),
                f"{launch_key} mismatch for {run_id}")
    asset = asset_location(report, catalog["path"], declared_root=catalog["root"],
                           manifest=catalog.get("manifest"))
    fingerprint = assessment["metadata"]["fingerprint"]
    require(report["assessment"]["pass"] is True and assessment["schema"] == "RVX.FrameworkAssessmentReport" and
            uint(assessment, "schemaVersion") == 2 and assessment["blocked"] is False and
            fingerprint["sampleId"] == scene and fingerprint["backend"] == backend and
            fingerprint["device"] == run["device"] and
            report["renderDiagnostics"]["renderPolicyExecutedTier"] == run["executedTier"],
            f"Assessment and executed configuration mismatch for {run_id}")
    tokens = text(fingerprint, "renderConfiguration").split("|")
    width, height = summary["extent"]
    require(tokens[:4] == [run["pipeline"], run["renderPath"], "high", f"{width}x{height}"] and
            {f"view={series['view']}", "validation=off", "assessment-profile=benchmark",
             f"sample-manifest-sha256={launch['manifestSha256'].lower()}"}.issubset(tokens),
            f"Assessment render configuration mismatch for {run_id}")
    args = launch["arguments"]
    require(isinstance(args, list) and all(isinstance(arg, str) for arg in args) and
            "--showcase-gpu-pass-report" not in args and "--capture-tick" not in args,
            f"Unexpected diagnostic launch for {run_id}")
    # Ignore output destinations when checking the launch across repetitions.
    outputs = {"--report", "--assessment-report", "--benchmark-frame-series"}
    input_args = [arg for i, arg in enumerate(args) if i == 0 or args[i - 1] not in outputs]
    measured_identity = tuple(text(fingerprint, key) for key in
                              ("sampleRevision", "engineBuild", "device", "renderConfiguration", "assetSet", "platform"))
    group_identity = (measured_identity, run["executedTier"], launch["shaderRoot"], input_args, asset)
    rows = series["rows"]
    count = summary["measuredFrames"]
    require(series["schema"] == "RVX.SampleBenchmarkFrameSeries" and uint(series, "schemaVersion") == 1 and
            series["presentIntervalClock"] == CLOCK and uint(series, "surfaceGeneration", minimum=1) and
            uint(series, "warmupFrames") == summary["warmupFrames"] and
            all(uint(series, key) == count for key in ("requestedMeasuredFrames", "cpuSampleCount", "gpuSampleCount")) and
            isinstance(rows, list) and len(rows) == count and
            uint(rows[-1], "sourceFrameSequence") <= uint(report, "presentedFrameSequence"),
            f"Incomplete frame series for {run_id}")
    return run_id, group_identity, rows


def make_frames(summary, run, run_id, rows):
    first_sequence = uint(rows[0], "sourceFrameSequence", minimum=1)
    first_tick = summary["measuredTickRange"][0]
    frequency = uint(rows[0]["gpu"], "timestampFrequency", minimum=1)
    valid_bits = uint(rows[0]["gpu"], "timestampValidBits", bits=8, minimum=1)
    require(valid_bits <= 64, f"Invalid GPU clock for {run_id}")
    previous_completion = 0
    frames = []
    for index, row in enumerate(rows):
        tick = uint(row, "tick")
        sequence = uint(row, "sourceFrameSequence")
        require(tick == first_tick + index and sequence == first_sequence + index and
                "graphSetup" not in row and row.get("preparedAhead", False) is summary["prepareAhead"],
                f"Trace or frame identity mismatch for {run_id} at tick {tick}")
        present_ns = uint(row, "presentIntervalNs", minimum=1)
        phases = {phase: uint(row["cpuNs"], phase) / 1e6 for phase in CPU_PHASES}
        require(phases["accepted"] > 0, f"Missing accepted frame time for {run_id} at tick {tick}")
        clock = row["gpu"]
        completion = uint(clock, "completionValue", minimum=1)
        elapsed = uint(clock, "elapsedTimestampTicks", minimum=1)
        start = uint(clock, "startTimestamp")
        end = uint(clock, "endTimestamp")
        gpu_ms = elapsed * 1000.0 / frequency
        observed_ms = clock["terminalCriticalPathMs"]
        require(previous_completion < completion and uint(clock, "timestampFrequency") == frequency and
                uint(clock, "timestampValidBits") == valid_bits and
                (end - start) % (1 << valid_bits) == elapsed and
                type(observed_ms) in (int, float) and abs(observed_ms - gpu_ms) <= 1e-6,
                f"Invalid GPU timing for {run_id} at tick {tick}")
        previous_completion = completion
        submission, work = row["submission"], row["work"]
        require(submission["executedTier"] == run["executedTier"] and
                submission["selectedTier"] == run["executedTier"] and submission["tierFallbackReason"] == "None",
                f"Submission tier mismatch for {run_id} at tick {tick}")
        for stats, keys in ((work, WORK_COUNTERS), (submission, SUBMISSION_COUNTERS)):
            for key in keys:
                uint(stats, key)
        present_ms = present_ns / 1e6
        metrics = dict(presentInterval=present_ms, cpu=phases, gpuTerminal=gpu_ms,
                       presentIntervalMinusAccepted=present_ms - phases["accepted"])
        work_key = json.dumps([work, submission], sort_keys=True, separators=(",", ":"))
        frames.append({"tick": tick, "sourceFrameSequence": sequence, "metrics": metrics,
                       "presentIntervalNs": present_ns,
                       "overBudget": present_ns > FRAME_BUDGET_NS,
                       "matchKey": (run["scene"], run["backend"], tick, work_key)})
    return frames


def mean_metrics(values):
    return {key: ({phase: statistics.fmean(v[key][phase] for v in values) for phase in CPU_PHASES}
                  if key == "cpu" else statistics.fmean(v[key] for v in values))
            for key in values[0]}


def subtract(left, right):
    return {key: (subtract(value, right[key]) if isinstance(value, dict) else value - right[key])
            for key, value in left.items()}


def check_present_clock(recorded, total_ns, p95_ns):
    # Older studies report only floating-point milliseconds. New studies
    # include both clock fields and cannot discard just one of them.
    if "totalPresentIntervalNs" in recorded or "p95PresentIntervalNs" in recorded:
        for key, expected in (("totalPresentIntervalNs", total_ns), ("p95PresentIntervalNs", p95_ns)):
            require(type(recorded.get(key)) is int and recorded[key] == expected,
                    f"{key} disagrees with the measured frame clock")


def summarize_intervals(ordered, run, realtime):
    """Compatibility entry for offline callers supplying sorted milliseconds."""
    return summarize_intervals_ns([round(ms * 1e6) for ms in ordered], run, realtime)


def summarize_intervals_ns(ordered, run, realtime):
    """Evaluate the budget in integer clock units before computing display values."""
    total_ns = sum(ordered)
    elapsed_limit = len(ordered) * 1_000_000_000
    fps = elapsed_limit / total_ns
    p95_ns = ordered[math.ceil(.95 * len(ordered)) - 1]
    p95 = p95_ns / 1e6
    p99 = ordered[math.ceil(.99 * len(ordered)) - 1] / 1e6
    meets = (elapsed_limit >= MINIMUM_REALTIME_FPS * total_ns and
             p95_ns <= FRAME_BUDGET_NS) if realtime else None
    if "timings" in run:
        recorded = run["timings"]
        check_present_clock(recorded, total_ns, p95_ns)
        if "p99PresentIntervalNs" in recorded or "overRealtimeBudgetFrames" in recorded:
            require(uint(recorded, "p99PresentIntervalNs", minimum=1) == ordered[math.ceil(.99 * len(ordered)) - 1]
                    and recorded["presentReturnIntervalMs"]["p99"] == p99
                    and uint(recorded, "overRealtimeBudgetFrames") ==
                    sum(x > FRAME_BUDGET_NS for x in ordered), "Reported presentation tail disagrees with frames")
        for actual, claimed in ((fps, recorded["meanFps"]), (p95, recorded["presentReturnIntervalMs"]["p95"])):
            require(type(claimed) in (int, float) and math.isclose(actual, claimed, rel_tol=1e-10),
                    f"Recorded timings disagree with the frames for {run['artifacts']}")
    require(run.get("meetsBudget", meets) is meets,
            f"Recorded budget verdict disagrees with the frames for {run['artifacts']}")
    return dict(meanFps=fps, p95Ms=p95, p99Ms=p99, maxMs=ordered[-1] / 1e6, recomputedMeetsRealtimeBudget=meets)


def budget_failures(summary, results=None):
    """Preserve the historical harness verdict while reporting Vulkan separately in new SceneGI runs."""
    roles = "sceneGIBudgetPolicy" in summary
    require(roles == ("referenceMisses" in summary), "Partial timing policy")
    if roles:
        require(summary["sceneGIBudgetPolicy"] == "dx12-hard-vulkan-reference-v1" and
                summary.get("sceneGI") in ("diffuse", "lit") and summary.get("showcaseProfile") == "realtime"
                and summary.get("evaluatesRealtimeBudget") is True, "Invalid SceneGI budget policy")
    failures, references = [], []
    for index, run in enumerate(summary["runs"]):
        # Some archived runs omit a verdict. Their raw intervals still decide.
        measured = results[index]["recomputedMeetsRealtimeBudget"] if results is not None else None
        missing = run.get("meetsBudget", measured) is False
        if roles:
            api = run["backend"]
            times = run["timings"]
            count = uint(times["presentReturnIntervalMs"], "count", minimum=1)
            reasons = []
            if count * 1_000_000_000 < MINIMUM_REALTIME_FPS * uint(times, "totalPresentIntervalNs", minimum=1):
                reasons.append("meanFps")
            if uint(times, "p95PresentIntervalNs", minimum=1) > FRAME_BUDGET_NS:
                reasons.append("presentP95")
            require(api in ("dx12", "vulkan") and run["budgetRole"] == ("hard" if api == "dx12" else "reference")
                    and run["meetsBudget"] is (not reasons) and run["budgetMissReasons"] == reasons,
                    "Wrong SceneGI timing role or budget attribution")
            if missing and api == "vulkan":
                references.append(run["artifacts"])
                continue
        if missing:
            failures.append(f"{run['artifacts']} missed the real-time FPS or P95 presentation budget.")
    if roles:
        require(summary["referenceMisses"] == references, "Incomplete Vulkan deadline observations")
    return failures


def analyze_summary(path):
    path = path.resolve(strict=True)
    raw = path.read_bytes()
    summary = parse(raw)
    realtime = validate_summary(summary)
    identities, controls = {}, defaultdict(list)
    runs = []
    for run in summary["runs"]:
        run_id, identity, rows = read_run(path.parent, summary, run)
        group = (run["scene"], run["backend"])
        require(identities.setdefault(group, identity) == identity,
                f"Launch inputs or executed configuration changed for {group}")
        frames = make_frames(summary, run, run_id, rows)
        runs.append((run, run_id, frames))
        for frame in frames:
            if not frame["overBudget"]:
                controls[frame["matchKey"]].append(frame["metrics"])
    results, all_deltas = [], []
    for run, run_id, frames in runs:
        ordered = sorted(f["presentIntervalNs"] for f in frames)
        timing = summarize_intervals_ns(ordered, run, realtime)
        if "sceneGIBudgetPolicy" in summary:
            require("p99PresentIntervalNs" in run["timings"], "Missing measured SceneGI tail")
        slow = []
        run_deltas = []
        for frame in frames:
            if not frame["overBudget"]:
                continue
            matches = controls.get(frame["matchKey"], [])
            delta = subtract(frame["metrics"], mean_metrics(matches)) if matches else None
            if delta is not None:
                run_deltas.append(delta)
            slow.append(dict(tick=frame["tick"], sourceFrameSequence=frame["sourceFrameSequence"],
                             presentIntervalMs=frame["metrics"]["presentInterval"],
                             controlCount=len(matches), slowMinusControlMs=delta))
        all_deltas.extend(run_deltas)
        results.append(dict(runId=run_id, scene=run["scene"], backend=run["backend"], pair=run["pair"],
                            frameSeriesSha256=run["frameSeriesSha256"].lower(), frames=len(frames),
                            overBudgetFrames=len(slow), matchedFrames=len(run_deltas),
                            unmatchedFrames=len(slow) - len(run_deltas), slowFrames=slow,
                            meanSlowMinusControlMs=mean_metrics(run_deltas) if run_deltas else None, **timing))
    # Keep complete budget misses. A provenance or runner error invalidates the study.
    errors = budget_failures(summary, results)
    require(summary["errors"] == errors and summary["passed"] is (not errors),
            "Recorded summary result disagrees with the frame budgets or contains a runner error")
    over = sum(run["overBudgetFrames"] for run in results)
    return dict(runId=summary["runId"], summarySha256=digest(raw), sourceCommit=summary["sourceCommit"],
                executableSha256=summary["executableSha256"].lower(), recordedSummaryPassed=summary["passed"],
                evaluatesRealtimeBudget=realtime,
                frames=sum(run["frames"] for run in results), overBudgetFrames=over,
                matchedFrames=len(all_deltas), unmatchedFrames=over - len(all_deltas),
                meanSlowMinusControlMs=mean_metrics(all_deltas) if all_deltas else None, runs=results)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("summaries", metavar="summary.json", type=Path, nargs="+")
    parser.add_argument("--output", type=Path, help="Also save the report to a new JSON file")
    args = parser.parse_args(argv)
    try:
        results = [analyze_summary(path) for path in args.summaries]
        output = json.dumps(dict(schema="RVX.ShowcaseFrameTails", schemaVersion=1,
                                 frameBudgetMs=FRAME_BUDGET_NS / 1e6,
                                 matchingRule=("Same summary, scene, backend, tick, work counters and submission. "
                                               "Controls at or below budget. Each slow frame has equal weight."),
                                 budgetScope=("The 16.67 ms matching threshold applies to every series. "
                                              "The recomputed FPS and P95 verdict applies to realtime runs only."),
                                 timingScope=("CPU phases may nest. GPU and CPU intervals may overlap. "
                                              "Present interval minus accepted CPU time is a signed difference "
                                              "between distinct measurements without a direct wait attribution."),
                                 summaries=results), indent=2, ensure_ascii=False, allow_nan=False)
        if args.output:
            with args.output.open("x", encoding="utf-8", newline="\n") as handle:
                handle.write(output + "\n")
    except (OSError, ValueError, TypeError, KeyError, AttributeError) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")
    print(output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

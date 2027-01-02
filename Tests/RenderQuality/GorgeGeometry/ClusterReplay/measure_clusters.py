"""Measure a verified Gorge raster replay in both orders on ordinary DX12 frames."""

import argparse
from collections import Counter, defaultdict
import os
from pathlib import Path
import re
import subprocess
import time

import capture
import profile_gorge as profile

HOME, ROOT, RELEASE, STOCK, TREE = capture.HOME, capture.ROOT, capture.RELEASE, capture.STOCK, capture.TREE
require, read, write, digest = capture.require, capture.read, capture.write, capture.digest
MEASURED = 720
ORDER = (("source-1", "source"), ("replay-1", "replay"), ("replay-2", "replay"), ("source-2", "source"))
REVERSE = (("replay-1", "replay"), ("source-1", "source"), ("source-2", "source"), ("replay-2", "replay"))
GPU_SCENE = {"gpuSceneAllocationBytes", "gpuSceneUploadBytes"}
PROFILE_UNITS = {"RainfallGorgeSample", "OpaquePass", "RenderSubsystem", "RenderUploadProcessor"}
DRAW_STAMPS = ("node", "mesh", "inputCount", "submittedCount", "firstIndex", "decision")


def stages(directory, result):
    require(set(result["arms"]) == {"source", "replay"}, "Expected both optical control arms")
    pins = {}
    for arm, item in result["arms"].items():
        path = directory/arm
        require(path.resolve(strict=True) == path and item["files"] and
                set(item["files"]) == {p.name for p in path.iterdir() if p.is_file()}, "Incomplete optical control files")
        for name, sha in item["files"].items():
            require(Path(name).name == name and capture.SHA.fullmatch(sha), "Invalid optical control file identity")
            pins[path/name] = sha
    return pins


def draw_shape(draws):
    return [tuple(row[name] for name in DRAW_STAMPS) for row in draws]


def image_control(view, tag, plan_tag):
    directory = HOME/tag
    path = directory/"result.json"
    require(directory.resolve(strict=True) == directory, "Optical control directory is redirected")
    passed = read(path)
    require(passed["schema"] == "RVX.Gorge.ClusterCapture.v1" and passed["view"] == view and
            passed["passed"] is True and not passed["errors"] and
            passed["selectedFrames"] == passed["expectedSelectedFrames"] == len(capture.TICKS),
            "A fully active same-view attachment control must pass before timing")
    control_files = stages(directory, passed)
    control_files[path] = digest(path)
    capture.verify_pins(control_files)
    launches = {arm:read(directory/arm/"launch.json") for arm in ("source", "replay")}
    captured_exe = Path(launches["source"]["executable"])
    require(captured_exe.parent.parent == HOME and captured_exe.name == "GorgeCluster.exe",
            "Optical control was not produced by the private Gorge executable")
    exe, plan_path, plan, shader_root, pins, commit = capture.preflight(view, captured_exe.parent.name, plan_tag)
    require(exe == captured_exe and pins[exe] == passed["hostSha256"] and passed["sourceCommit"] == commit and
            passed["planSha256"] == plan["planSha256"] and passed["planReportSha256"] == pins[plan_path.parent/"result.json"],
            "Optical control used another build or index plan")
    checked = {}
    for arm, launch in launches.items():
        settings = launch["settings"]
        require(Path(launch["executable"]) == exe and launch["executableSha256"] == pins[exe] and
                settings["RVX_VALIDATION_SOURCE_COMMIT"] == commit and settings["RVX_GORGE_CLUSTER_MODE"] == arm and
                settings["RVX_GORGE_CLUSTER_PLAN"] == str(plan_path) and
                settings["RVX_GORGE_CLUSTER_SHA256"] == plan["planSha256"], "Mixed optical control launches")
        prior_pins = {Path(name):sha for name, sha in launch["inputPins"].items()}
        relevant = [p for p in pins if p in (STOCK, exe, plan_path) or shader_root in p.parents or
                    capture.gorge.PACKAGE in p.parents or (RELEASE in p.parents and p.suffix.lower() == ".dll")]
        require(all(prior_pins.get(p) == pins[p] for p in relevant), "A previously captured input changed")
        checked[arm] = {}
        capture.audit_arm(directory/arm, view, arm, shader_root, plan, checked[arm])
    comparisons, errors = capture.compare(directory/"source", directory/"replay", **checked)
    require(not errors and comparisons == passed["comparisons"], "Re-audited optical evidence does not match its receipt")
    shapes = {}
    for arm, report in checked.items():
        values = [draw_shape(frame["draws"]) for frame in report["evidence"]]
        require(values and all(value == values[0] for value in values), "Optical control is not a static draw population")
        shapes[arm] = values[0]
    counts = {}
    for name, source in (("visibleObjects", "visibleObjects"), ("opaqueDraws", "opaqueDraws"),
                         ("directionalShadowDraws", "shadowDraws"), ("localShadowDraws", "localShadowDraws")):
        values = {frame[source] for report in checked.values() for frame in report["frames"]}
        require(len(values) == 1, "Optical scene work changed")
        counts[name] = values.pop()
    pins.update(control_files)
    return shapes, counts, exe, plan_path, plan, shader_root, pins, commit


def admit_profile(host, capture_exe, pins):
    folder = HOME/host
    require(folder.resolve(strict=True) == folder and folder != capture_exe.parent, "Need a separate ordinary-frame host")
    exe = capture.gorge.executable_for(host, pins)
    metadata = read(folder/"result.json")
    image_control = read(capture_exe.parent/"result.json")
    require(exe.name == "GorgeCluster.exe" and not list(folder.glob("*.dll")) and set(metadata["objects"]) == PROFILE_UNITS and
            metadata["stock"] == image_control["stock"] == pins[STOCK] and metadata["imageSHA256"] != pins[capture_exe],
            "Invalid ordinary-frame Release host")
    for name in PROFILE_UNITS:
        a, b = metadata["objects"][name], image_control["objects"][name]
        require(a["source"] == b["source"] and a["sourceSHA256"] == b["sourceSHA256"],
                "Ordinary-frame and optical hosts were built from different renderer or scenario sources")
        artifact = Path(a["object"])
        require(artifact.parent == folder, "Unexpected timing replacement object path")
        pins[artifact] = a["objectSHA256"]
    for key in ("build_cluster.py", "ClusterReplay.h", "ClusterUpload.h"):
        path = str(Path(__file__).resolve().with_name(key))
        require(metadata["sources"].get(path) == image_control["sources"].get(path) == pins[Path(path)],
                "Capture and timing hosts use different cluster recording code")
    pins[exe.with_suffix(".map")] = metadata["mapSHA256"]
    for name, sha in metadata["inputs"].items():
        path = Path(name)
        require(pins.get(path, sha) == sha, "Profile and capture compile or link inputs differ")
        pins[path] = sha
    pins.update(capture.gorge.launcher_pins(Path(__file__).resolve(), Path(profile.__file__).resolve(),
                                         Path(profile.bench.__file__).resolve()))
    capture.verify_pins(pins)
    return exe


def check_work(row, control_counts):
    work = profile.bench.scene_work(row)
    require(all(work[field] == count for field, count in control_counts.items()), "Draw totals changed from the optical control")
    return work


def check_native_ranges(document, parsed, sequences, expected_shape, control_counts):
    work, reductions = [], []
    seen = defaultdict(list)
    for (frame, _), draw in parsed.items():
        seen[frame].append(draw)
    require(len(sequences) == len(document["rows"]), "Missing timing frames or native draw records")
    for row, sequence in zip(document["rows"], sequences, strict=True):
        records = seen.get(sequence, [])
        require(records and draw_shape(records) == expected_shape and
                all(r["qualified"] == 1 and not r["decision"].endswith("fallback") and
                    r["completion"] == row["gpu"]["completionValue"] for r in records),
                f"Gorge IB binding, frame completion or eligible node drift at tick {row['tick']}")
        work.append(check_work(row, control_counts))
        reductions.append(sum(r["inputCount"]-r["submittedCount"] for r in records)//3)
    return work, reductions


def ordinary_run(directory, view, arm, exe, shader_root, plan_path, plan, pins, commit, shape, control_counts):
    require(profile.bench.WARMUP == 60 and MEASURED >= 600, "Expected 60 warmup frames and at least 600 measurements")
    directory.mkdir()
    run_id = f"gorge-cluster-timing-{directory.parent.name}-{directory.name}"
    args = profile.arguments(directory, shader_root, "bench", view)
    args[args.index("--frames")+1] = str(MEASURED)
    capture_flags = {"--diagnostics", "--validation", "--screenshot", "--capture-tick", "--showcase-gpu-pass-report",
                     "--showcase-tour"}
    require(not capture_flags.intersection(args) and "--no-validation" in args, "Optical or GPU query mode in timing args")
    settings = dict(RVX_VALIDATION_PRESET=capture.gorge.PRESET, RVX_VALIDATION_SOURCE_COMMIT=commit,
                    RVX_VALIDATION_RUN_ID=run_id, RVX_GORGE_CLUSTER_PLAN=str(plan_path),
                    RVX_GORGE_CLUSTER_SHA256=plan["planSha256"], RVX_GORGE_CLUSTER_MODE=arm,
                    RVX_GORGE_CLUSTER_REPORT=str(directory/"clusters.csv"))
    env = {k:v for k, v in os.environ.items() if not k.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(RELEASE), str(TREE/"vcpkg_installed/x64-windows/bin"), env["PATH"]])
    write(directory/"launch.json", dict(args=args, settings=settings, executable=str(exe), executableSha256=pins[exe],
                                       workDirectory=str(directory), inputPins={str(p):sha for p, sha in pins.items()}))
    capture.verify_pins(pins)
    begin = time.perf_counter_ns()
    with (directory/"stdout.log").open("xb") as stream:
        subprocess.run(args, executable=str(exe), cwd=directory, env={**env, **settings},
                       stdout=stream, stderr=subprocess.STDOUT, check=True, timeout=600)
    end = time.perf_counter_ns()
    log = (directory/"stdout.log").read_text(encoding="utf-8")
    require(f"Selected GPU: {profile.ADAPTER}" in log and "DX12 SwapChain created: 2560x1440" in log and
            "PSO cache initialized (empty)" in log and not re.search(
                r"\[(?:RHI|CORE|RENDER)\]\s+\[(?:error|critical)\]", log, re.I),
            "Wrong hardware lane, renderer error or inherited DX12 PSO cache")
    presented = profile.check_sample(directory, dict(runId=run_id, kind="bench", view=view, shaderRoot=shader_root))
    document = read(directory/"frames.json")
    timing, sequences, _ = profile.check_bench(document, run_id, view, presented, count=MEASURED)
    device = read(directory/"assessment.json")["metadata"]["fingerprint"]["device"]
    upload = read(directory/"cluster-upload.json")
    parsed, decisions = capture.check_draws(capture.csv_rows(directory/"clusters.csv", capture.DRAW_COLUMNS),
                                            upload, plan, arm)
    work, reductions = check_native_ranges(document, parsed, sequences, shape, control_counts)
    measured = set(sequences)
    selected = [r for (seq, _), r in parsed.items() if seq in measured and r["decision"] == "selected"]
    hits = sum(r["proofReused"] for r in selected)
    require(arm == "source" or hits > 0, "No positive proof reused")
    require((arm == "replay" and min(reductions) > 0) or (arm == "source" and max(reductions) == 0),
            "The measured arm did not produce its expected workload")
    capture.verify_pins(pins)
    files = {p.relative_to(directory).as_posix():digest(p) for p in directory.rglob("*") if p.is_file()}
    required = {"launch.json", "stdout.log", "sample.json", "assessment.json", "frames.json", "cluster-upload.json",
                "clusters.csv"}
    require(required <= files.keys() and not any(p.startswith("gbuffer-") or p.endswith(".ppm") or "velocity" in p
                                                for p in files), "Missing timing artifacts or unexpected capture files")
    return dict(tag=directory.name, arm=arm, device=device, wallStartNs=begin, wallEndNs=end,
                sequences=[sequences[0], sequences[-1]],
                upload=upload, decisions=decisions, measured=timing, proofHits=hits, proofQueries=len(selected),
                savedTriangles=dict(min=min(reductions), max=max(reductions), sum=sum(reductions)), files=files), work


def compare_pair(label, source, replay):
    a, b = source["measured"], replay["measured"]
    delta = {field:{metric:b[field][metric]-a[field][metric] for metric in ("mean", "p95", "p99", "max")}
             for field in ("presentReturnIntervalMs", "gpuTerminalCriticalPathMs", "cpuAcceptedMs")}
    return dict(pair=label, source=source["tag"], replay=replay["tag"], meanFpsChangePercent=100*(b["meanFps"]/a["meanFps"]-1),
                deltaMs=delta, peakObservedBytesChange=b["deviceLocalMemory"]["peakObservedUsageBytes"]-
                a["deviceLocalMemory"]["peakObservedUsageBytes"])


def compare_runs(runs, work, reverse=False):
    order = REVERSE if reverse else ORDER
    require([(r["tag"], r["arm"]) for r in runs] == list(order) and [r["tag"] for r in runs] == list(work) and
            all(0 < r["wallStartNs"] < r["wallEndNs"] for r in runs) and
            all(a["wallEndNs"] <= b["wallStartNs"] for a, b in zip(runs, runs[1:])),
            "The forward/reverse runs were out of order or overlapped")
    first = runs[0]
    for row in runs:
        require(row["device"] == first["device"] and
                row["measured"]["timestampFrequency"] == first["measured"]["timestampFrequency"] and
                row["upload"]["bufferSha256"] == first["upload"]["bufferSha256"] and
                row["upload"]["selectedBytes"] == first["upload"]["selectedBytes"] and
                row["upload"]["ranges"] == first["upload"]["ranges"],
                "The measured adapter, clock or resident candidate indices changed")
    work_reference = work[first["tag"]]
    fields = set(profile.bench.WORK_COUNTERS) - GPU_SCENE
    for sequence in work.values():
        require(all(all(a[key] == b[key] for key in fields) for a, b in zip(work_reference, sequence, strict=True)),
                "Compared logical ticks changed non-geometry scene work")
    memory = {r["tag"]: {key:sum(a[key] != b[key] for a, b in zip(work_reference, work[r["tag"]], strict=True))
                          for key in GPU_SCENE} for r in runs}
    pairs = [compare_pair("replay-first", runs[1], runs[0]), compare_pair("source-first", runs[2], runs[3])] if reverse else [
        compare_pair("source-first", runs[0], runs[1]), compare_pair("replay-first", runs[3], runs[2])]
    return pairs, memory


def main(view, tag, host, plan, control, reverse=False):
    require(__debug__ and os.name == "nt" and Path.cwd().resolve() == ROOT and HOME.resolve() == HOME and
            len({tag, host, plan, control}) == 4 and
            all(re.fullmatch(capture.gorge.NAME_PATTERN, word) for word in (tag, host, plan, control)),
            "Use separate local N0 tags at the Windows checkout root")
    folder = HOME/tag
    folder.mkdir()
    order = REVERSE if reverse else ORDER
    result = dict(schema="RVX.Gorge.ClusterTiming.v1", view=view, verified=False, errors=[], runs=[],
                  measuredIntervals=MEASURED, warmup=60, order=list(order))
    work = {}
    try:
        shape, counts, capture_exe, path, expected, shader_root, pins, commit = image_control(view, control, plan)
        exe = admit_profile(host, capture_exe, pins)
        result.update(control=control, controlSha256=pins[HOME/control/"result.json"], host=host,
                      hostSha256=pins[exe], stockSha256=pins[STOCK], sourceCommit=commit,
                      planSha256=expected["planSha256"], planReportSha256=pins[path.parent/"result.json"])
        for run_tag, arm in order:
            try:
                record, work[run_tag] = ordinary_run(folder/run_tag, view, arm, exe, shader_root, path, expected,
                                                     pins, commit, shape[arm], counts)
                result["runs"].append(record)
                print(run_tag, f'{record["measured"]["meanFps"]:.2f} FPS', record["savedTriangles"], flush=True)
            except (OSError, ValueError, KeyError, AssertionError, subprocess.SubprocessError) as error:
                result["errors"].append(f"{run_tag}: {type(error).__name__}: {error}")
        capture.verify_pins(pins)
        require(capture.gorge.revision() == commit, "Source revision changed during timing")
        if not result["errors"]:
            result["pairs"], result["gpuSceneWorkTickMismatchFromFirstRun"] = compare_runs(result["runs"], work, reverse)
            result["verified"] = True
    except (OSError, ValueError, KeyError, AssertionError, subprocess.SubprocessError) as error:
        result["errors"].append(f"{type(error).__name__}: {error}")
    finally:
        write(folder/"result.json", result)
    for error in result["errors"]:
        print(error)
    print(folder/"result.json")
    return 0 if result["verified"] else 1


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("view", choices=("forest",))
    parser.add_argument("tag")
    parser.add_argument("--host", required=True)
    parser.add_argument("--plan", required=True)
    parser.add_argument("--control", required=True)
    parser.add_argument("--reverse", action="store_true")
    raise SystemExit(main(**vars(parser.parse_args())))

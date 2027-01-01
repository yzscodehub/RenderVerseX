"""Run the archived production exe on the fixed Gorge velocity workload."""

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import subprocess
import sys


GEO = Path(__file__).resolve().parent.parent / "GorgeGeometry"
sys.path.insert(0, str(GEO))
import profile_gorge as profile
import run_gorge as gorge
import summarize_render_setup as setup_report


HOME = gorge.ROOT / "build/C7"
VIEW = "walkthrough"
FIRST_TICK = 61
LAST_TICK = 2109
COUNT = LAST_TICK - FIRST_TICK + 1
FILES = {"launch.json", "stdout.log", "sample.json", "assessment.json", "frames.json"}
SHA = re.compile(r"[0-9a-f]{64}")
COMMIT = re.compile(r"[0-9a-f]{40}|[0-9a-f]{64}")
TRACE_KEYS = {"graphSetup", "hostNs", "handoffNs"}
HOST_FIELDS = {"sampleUpdate", "engineTick", "frameWait", "toMeasurement", "extractionWithinTick"}
HANDOFF_FIELDS = {"publishToAcquire", "acquireToConsume"}
SCOPES = (("phase", "BuildRenderGraph"), ("pass", "ObjectVelocityPass"), ("record", "ObjectVelocityPass"))
GPU_SCENE_WORK = ("gpuSceneAllocationBytes", "gpuSceneUploadBytes")
DIRECT_WORK = tuple(field for field in profile.bench.WORK_COUNTERS if field not in GPU_SCENE_WORK)
require = gorge.require


def identity_for(arm):
    require(arm in ("before", "after", "final") or re.fullmatch(r"pair-[a-z][a-z0-9-]{0,11}-(on|off)", arm),
            "Invalid C7 production arm")
    directory = HOME / arm
    exe = directory / gorge.STOCK.name
    path = directory / "identity.json"
    raw = path.read_bytes()
    identity = json.loads(raw)
    require(COMMIT.fullmatch(identity["sourceCommit"]) and SHA.fullmatch(identity["sourceDigest"]) and
            SHA.fullmatch(identity["imageSHA256"]) and Path(identity["stock"]) == gorge.STOCK and
            isinstance(identity["dlls"], dict) and identity["dlls"], "Invalid archived production identity")
    dlls = {Path(name): value for name, value in identity["dlls"].items()}
    require(len(dlls) == len(identity["dlls"]) and
            all(path.is_absolute() and path.suffix.lower() == ".dll" and SHA.fullmatch(value)
                for path, value in dlls.items()) and set(directory.glob("*.dll")) <= dlls.keys(),
            "Unpinned or invalid production DLL dependency")
    pins = {path: sha256(raw).hexdigest(), exe: identity["imageSHA256"], **dlls}
    gorge.verify_pins(pins)
    return exe, identity, pins


def shader_inputs(paired=False):
    directory, pins, changed = gorge.pinned_shaders(gorge.read_reference(), None)
    require(not changed, "C7 must use the stock shader package")
    if paired:
        pins = current_shaders(pins)
    return directory, pins


def current_shaders(pins):
    # Both complete packs were checked by catalog_parity.py. The second
    # pack updates source metadata only. Do not admit mixtures of the two.
    previous = {
        "41297b79bbdf1838": "f7c71dbeae54088f3e45c42c44d1552e06b95c41412a8a53c8a60519326a00c2",
        "42d9903151d5a027": "559150021ab5ba1275c7bea22d6f28ed91c543bc976545c468437e8812dc03fa",
        "768c615157ca35a7": "8399f8537796db8f18174209dc2007d5a356f55b5a1e71fcfc022778da578e5f",
        "768f05c95d1c1ace": "112567868967e4cefa1a0d847c8ae1e3e2e2f26254958eb1fb681a336111a0c2",
        "8ff542d19b2af3f6": "d1bb6801a9f4a8aa2a530ce2c6ef4229d758783d9fa4f06aa3f1f67816b9ada6",
    }
    updated = {
        "41297b79bbdf1838": "acb96278080b506f16e02ee7f5d950b51a3cb9d27715255d39f7b7b7be69caa0",
        "42d9903151d5a027": "a07ed92ab67c3b4215714fed412e9b00ff7cf36cce5440cbc44fcd72d292b9bb",
        "768c615157ca35a7": "125a989d4f7aa5ec10b3866a07c91acb871f33a49fa0e4ab5e64483e14525301",
        "768f05c95d1c1ace": "ebb97079a98f4fec2b6c1c75756e0814f79e07eb61892b06cbf079949a8ec85d",
        "8ff542d19b2af3f6": "6cdf14d8548c49c10e0db0f27004384aac522f046bd5ad167a7ca8a8b158e2f8",
    }
    files = {name:gorge.STOCK_SHADERS/"DX12"/(name+".rvxshader") for name in previous}
    require(set(files.values()) <= pins.keys(), "Incomplete GI shader set")
    actual = {name:gorge.digest(path) for name, path in files.items()}
    require(actual in (previous, updated), "Unexpected or mixed GI shader inventory")
    result = dict(pins)
    result.update({path:actual[name] for name, path in files.items()})
    return result


def arguments(directory, shaders):
    args = profile.arguments(directory, shaders, "bench", VIEW)
    args[args.index("--frames") + 1] = str(COUNT)
    return args


def settings_for(kind, run_id, identity):
    require(kind in ("bench", "trace"), "Invalid C7 measurement kind")
    settings = {"RVX_VALIDATION_PRESET": gorge.PRESET, "RVX_VALIDATION_RUN_ID": run_id,
                "RVX_VALIDATION_SOURCE_COMMIT": identity["sourceCommit"]}
    if kind == "trace":
        settings["RVX_SHOWCASE_SETUP_TIMING"] = "1"
    return settings


def require_timeline(rows):
    ticks = [row["tick"] for row in rows]
    require(ticks == list(range(FIRST_TICK, LAST_TICK + 1)), "C7 must cover logical tick 61–2109 exactly")
    return rows


def workload_rows(document):
    """Return official workloads keyed by logical tick, independent of startup sequence."""
    return [{"tick": row["tick"], "work": profile.bench.scene_work(row)}
            for row in require_timeline(document["rows"])]


def digest_json(value):
    return sha256(json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False).encode("utf-8")).hexdigest()


def workload(document):
    rows = workload_rows(document)
    direct = [[row["tick"], *(row["work"][field] for field in DIRECT_WORK)] for row in rows]
    memory = [[row["tick"], *(row["work"][field] for field in GPU_SCENE_WORK)] for row in rows]
    return {"directFields": list(DIRECT_WORK), "directSha256": digest_json(direct),
            "gpuSceneFields": list(GPU_SCENE_WORK), "gpuSceneSha256": digest_json(memory),
            "opaqueDrawChanges": sum(a["work"]["opaqueDraws"] != b["work"]["opaqueDraws"]
                                     for a, b in zip(rows, rows[1:]))}


def check_trace_row(row):
    trace = row["graphSetup"]
    require(set(trace) == {"sequence", "events"} and trace["sequence"] == row["sourceFrameSequence"] and
            isinstance(trace["events"], list) and trace["events"], "C7 setup trace has the wrong frame or scope")
    for section, expected in (("hostNs", HOST_FIELDS), ("handoffNs", HANDOFF_FIELDS)):
        values = row[section]
        require(set(values) == expected, f"Missing C7 {section} scope")
        for name in expected:
            profile.bench.uint(values, name)
    chosen = {}
    for scope, name in SCOPES:
        events = [event for event in trace["events"] if (event["scope"], event["name"]) == (scope, name)]
        require(len(events) == 1, f"Expected exactly one C7 {scope} {name} event")
        require(profile.bench.uint(events[0], "ns", minimum=1) > 0, "Missing traced velocity duration")
        chosen[scope] = events[0]
    require(chosen["pass"]["ns"] <= chosen["phase"]["ns"] <= row["cpuNs"]["graphBuild"] and
            chosen["record"]["ns"] <= row["cpuNs"]["graphRecord"], "Incoherent C7 velocity and graph scopes")
    for scope in ("pass", "record"):
        # Missing creation keys are real zero-creation frames, provided the
        # enclosing ObjectVelocityPass event is present and valid.
        for value in chosen[scope]["create"].values():
            require(profile.bench.uint(value, "ns") <= chosen[scope]["ns"],
                    "Velocity creation time exceeds its recorded scope")
    return chosen


def check_profile(document, run_id, presented, kind):
    rows = require_timeline(document["rows"])
    diagnostic = kind == "trace"
    require(kind in ("bench", "trace"), "Invalid C7 measurement kind")
    if diagnostic:
        for row in rows:
            check_trace_row(row)
        # The official regular-series validator rejects diagnostic fields.
        # Project just that shared envelope in memory. The original diagnostic
        # document is retained and independently checked by the setup parser.
        common = {**document, "rows": [{k: v for k, v in row.items() if k not in TRACE_KEYS} for row in rows]}
    else:
        common = document
    timing, sequences, _ = profile.check_bench(common, run_id, VIEW, presented, count=COUNT)
    if diagnostic:
        official = setup_report.summarize(document)
        timing = {
            output: next(event for event in official[scope] if event["name"] == name)
            for output, (scope, name) in zip(("graphBuild", "velocitySetup", "velocityRecord"), SCOPES, strict=True)
        }
        timing["scope"] = "Diagnostic CPU setup intervals and API creation attempts"
        timing["graphBuildWallMs"] = profile.bench.timing_summary([r["cpuNs"]["graphBuild"] / 1.e6 for r in rows])
    return timing, sequences, workload(document)


def summarize_periods(document, periods, *, kind="bench"):
    """Aggregate identical inclusive logical tick intervals across independently validated runs."""
    require(kind in ("bench", "trace"), "Invalid C7 measurement kind")
    rows = require_timeline(document["rows"])
    output = {}
    for name, (first, last) in periods.items():
        require(type(first) is int and type(last) is int and FIRST_TICK <= first <= last <= LAST_TICK,
                f"Invalid C7 fixed period {name!r}")
        segment = rows[first-FIRST_TICK:last-FIRST_TICK+1]
        result = {"tickRange": [first, last], "count": len(segment)}
        if kind == "trace":
            measures = [check_trace_row(row) for row in segment]
            result.update(graphBuildMs=profile.bench.timing_summary([m["phase"]["ns"] / 1.e6 for m in measures]),
                          velocitySetupMs=profile.bench.timing_summary([m["pass"]["ns"] / 1.e6 for m in measures]),
                          velocityRecordMs=profile.bench.timing_summary([m["record"]["ns"] / 1.e6 for m in measures]),
                          velocitySetupBufferCalls=profile.bench.timing_summary(
                              [m["pass"]["create"].get("buffer", {}).get("calls", 0) for m in measures]))
        else:
            require(all(not TRACE_KEYS.intersection(row) for row in segment), "Diagnostic frames cannot qualify FPS")
            intervals = [row["presentIntervalNs"] for row in segment]
            result.update(presentReturnIntervalMs=profile.bench.timing_summary([value / 1.e6 for value in intervals]),
                          meanFps=len(intervals) * 1.e9 / sum(intervals),
                          cpuAcceptedMs=profile.bench.timing_summary([row["cpuNs"]["accepted"] / 1.e6 for row in segment]),
                          graphBuildMs=profile.bench.timing_summary([row["cpuNs"]["graphBuild"] / 1.e6 for row in segment]),
                          gpuTerminalCriticalPathMs=profile.bench.timing_summary(
                              [row["gpu"]["terminalCriticalPathMs"] for row in segment]))
        output[name] = result
    return output


def read_result(directory):
    """Verify persisted hashes before returning the unchanged official frame series."""
    directory = Path(directory).resolve(strict=True)
    receipt = gorge.read(directory / "result.json")
    require(receipt["schema"] == "RVX.Velocity.ProductionRun.v1" and receipt["passed"] is True and
            receipt["diagnosticOnly"] is (receipt["kind"] == "trace") and set(receipt["files"]) == FILES,
            "Invalid C7 run receipt")
    gorge.verify_pins({directory / name: value for name, value in receipt["files"].items()})
    launch = gorge.read(directory / "launch.json")
    require(launch["imageSHA256"] == receipt["imageSHA256"] and launch["sourceCommit"] == receipt["sourceCommit"] and
            launch["launchCommit"] == receipt["launchCommit"] and launch["sourceDigest"] == receipt["sourceDigest"] and
            launch["arm"] == receipt["arm"] and launch["kind"] == receipt["kind"] and launch["settings"] ==
            settings_for(receipt["kind"], receipt["runId"], receipt), "C7 receipt does not match its launch")
    document = gorge.read(directory / "frames.json")
    require(document["runId"] == receipt["runId"] and workload(document) == receipt["workload"],
            "C7 workload evidence does not match its receipt")
    return receipt, document


def launch(tag, arm, kind):
    require(__debug__ and os.name == "nt" and Path.cwd().resolve() == gorge.ROOT and HOME.resolve(strict=True) == HOME and
            re.fullmatch(gorge.NAME_PATTERN, tag), "Use a fresh C7 tag at the Windows checkout root")
    directory = HOME / tag
    if directory.exists():
        raise FileExistsError(f"Preserving {directory}")
    exe, identity, pins = identity_for(arm)
    shaders, shader_pins = shader_inputs(arm.startswith("pair-"))
    pins.update(gorge.pinned_assets(VIEW))
    pins.update(gorge.launcher_pins(Path(__file__).resolve(), Path(profile.__file__).resolve(),
                                   Path(profile.bench.__file__).resolve(), Path(setup_report.__file__).resolve()))
    pins.update(shader_pins)
    gorge.verify_pins(pins)
    launch_commit = gorge.revision()
    run_id = "c7-" + tag
    settings = settings_for(kind, run_id, identity)
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("RVX_")}
    env["PATH"] = os.pathsep.join([str(gorge.RELEASE), str(gorge.TREE / "vcpkg_installed/x64-windows/bin"), env["PATH"]])
    argv = arguments(directory, shaders)
    run_identity = {key: identity[key] for key in ("sourceCommit", "sourceDigest", "imageSHA256")}
    directory.mkdir(exist_ok=False)
    gorge.write(directory / "launch.json", dict(args=argv, executable=str(exe), cwd=str(gorge.RELEASE),
                settings=settings, launchCommit=launch_commit, arm=arm, kind=kind, **run_identity,
                inputPins={str(path): digest for path, digest in pins.items()}))
    with (directory / "stdout.log").open("xb") as output:
        subprocess.run(argv, executable=str(exe), cwd=gorge.RELEASE, env={**env, **settings},
                       stdout=output, stderr=subprocess.STDOUT, check=True, timeout=800,
                       creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    log = (directory / "stdout.log").read_text(encoding="utf-8")
    require(f"Selected GPU: {profile.ADAPTER}" in log and "DX12 SwapChain created: 2560x1440" in log and
            not re.search(r"\[(?:RHI|CORE|RENDER)\]\s+\[(?:error|critical)\]", log, re.IGNORECASE),
            "C7 did not record a clean native DX12 launch")
    require({path.name for path in directory.iterdir()} == FILES, "Unexpected C7 output inventory")
    presented = profile.check_sample(directory, dict(runId=run_id, kind="bench", view=VIEW, shaderRoot=shaders))
    document = gorge.read(directory / "frames.json")
    timing, sequences, work = check_profile(document, run_id, presented, kind)
    gorge.verify_pins(pins)
    require(gorge.revision() == launch_commit, "Launch checkout changed during the C7 production run")
    gorge.write(directory / "result.json", dict(schema="RVX.Velocity.ProductionRun.v1", passed=True, runId=run_id,
                diagnosticOnly=kind == "trace", arm=arm, kind=kind, launchCommit=launch_commit, **run_identity,
                timeline={"measuredTicks": [FIRST_TICK, LAST_TICK], "warmupFrames": FIRST_TICK-1,
                          "measuredFrames": COUNT, "sourceFrameSequences": [sequences[0], sequences[-1]]},
                workload=work, timing=timing, files={name: gorge.digest(directory / name) for name in sorted(FILES)}))
    print(f"{tag}: {COUNT} checked {kind} frames")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--arm", choices=("before", "after", "final"), required=True)
    parser.add_argument("--kind", choices=("bench", "trace"), required=True)
    launch(**vars(parser.parse_args()))

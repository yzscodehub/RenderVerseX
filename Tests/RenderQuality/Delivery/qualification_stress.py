"""Replay the independent Vulkan UHD 4 spp stress launches for one bound host."""
import argparse
from datetime import datetime, timedelta
from pathlib import Path
import subprocess

import cinematic_uhd as uhd
import display_programs
import gallery_host_pair as pair
import matrix
from matrix import checked_bytes, expect, parse, require, uint
import profile_stability as optical
import scene_transport as scene
import vulkan_recovery as recovery
import vulkan_segments as segments


LAB = scene.ROOT / "build/RVXBatch01"
PREFIX = "joint09b"
ORDERED_PREFIX = "joint09c"
ARCHIVE_SHA256 = "16f42c41839e78326b0c13f2728d1de0b0cf169a06c3b279d45992f7f3f5c1ed"
HOST_SHA256 = "0b94a511552118d7fa40c9880aabc1166c50a4c5d0cbe6114aa905fe3f82905a"
PREPARE_SHA256 = "2a8f69560d2da9b99d413a809343d9a047b6e37840ab657b0223c29063fc797f"
TICK = 120
LABEL = "high09-qualification"
RUNS = optical.HIGH_STRESS_SCENES
CAMPAIGNS = {PREFIX: (LABEL, RUNS),
             ORDERED_PREFIX: ("high09c-qualification", optical.ORDERED_HIGH_STRESS_SCENES)}
ERRORS = (ValueError, KeyError, TypeError, IndexError, OSError, RuntimeError,
          OverflowError, subprocess.SubprocessError)


def bind_inputs(ledger, prefix=PREFIX):
    require(prefix in CAMPAIGNS, "Unknown stress qualification generation")
    joint = display_programs.joint_reader()
    identity = joint.product(ledger, prefix, "gallery56d", live=True)
    if prefix == PREFIX:
        expect(identity, host=HOST_SHA256, indexSha256=ARCHIVE_SHA256, finalExactPerBackend=172)
        require(identity["priorExecutableSha256"] != HOST_SHA256, "The prior qualification host is not joint09b")
    else:
        # joint.product verifies every live input and requires joint09c to
        # bind the rebuilt host, both exact cooker receipts and all unchanged runtime programs.
        expect(identity, priorExecutableSha256=HOST_SHA256, priorArchiveSha256=ARCHIVE_SHA256,
               finalExactPerBackend=172)
        require(identity["host"] != HOST_SHA256 and identity["indexSha256"] != ARCHIVE_SHA256,
                "joint09c must have a distinct executable and input receipt")
        joint.registered_task(ledger, prefix, "prepare")
    host, archive_pin = identity["host"], identity["indexSha256"]
    archive = LAB / (prefix + "-inputs") / "index.json"
    files = parse(checked_bytes(archive, archive_pin))["files"]
    expect(files, **{recovery.HOST: host})
    require(len(files) == 357, "Wrong stress input count")
    prepare_label = joint.preparation_label(prefix)
    prepare = LAB / (prepare_label + ".json")
    proof = joint.load_evidence(ledger, prepare_label, prepare)
    prepare_pin = PREPARE_SHA256 if prefix == PREFIX else scene.history.registered_hash(prepare, ledger, prepare_label)
    checked_bytes(prepare, prepare_pin)
    expect(proof, prefix=prefix, evidenceComplete=True, passed=True, errors=[], **identity)
    if prefix == ORDERED_PREFIX:
        fixtures = {api.lower(): files[f"Tests/Fixtures/Gfx25CandidateShaders/{api}.sha256"]
                    for api in ("DX12", "Vulkan")}
        expect(proof, schema="RVX.JointSceneInputs.v1", verifiedFixtures=fixtures)
    commit = proof["commit"]
    require(type(commit) is str and len(commit) == 40 and all(c in "0123456789abcdef" for c in commit),
            "Wrong stress commit identity")
    return dict(prefix=prefix, sourceCommit=commit, executableSha256=host,
                inputArchiveSha256=archive_pin, prepareSha256=prepare_pin, inputCount=len(files),
                shaderProgramsPerBackend=identity["finalExactPerBackend"],
                mediaProgramSha256=identity["mediaProgramSha256"]), files


def utc(value):
    instant = datetime.fromisoformat(value)
    require(instant.utcoffset() == timedelta(0), "Missing UTC launch time")
    return instant


def invocation(launch, capture):
    first, last = (launch[k] for k in ("invocationStartedAtUtc", "invocationExitedAtUtc"))
    start, end = utc(first), utc(last)
    require(utc(capture["start"]) <= start < end <= utc(capture["end"]), "Unbound native invocation interval")
    elapsed = uint(launch, "processElapsedMs", minimum=1)
    require(abs((end - start).total_seconds() * 1000 - elapsed) <= 1000,
            "Native invocation and elapsed clock disagree")
    return first, last


def terminal_queue(text, capture):
    # Queue markers identify a ring slot, not a source frame. Relate the final
    # group by order to the unique terminal GPU band readback of the capture.
    queue = segments.check_segments(text)
    require(TICK <= queue["groups"] <= capture["frame"] + 2, "Implausible segment frame coverage")
    lines = text.splitlines()
    positions = [i for i, line in enumerate(lines) if segments.MARKER in line]
    markers = [i for i, line in enumerate(lines) if scene.BAND_TAG in line]
    require(len(markers) == 1 and positions[-1] < markers[0], "Queue waits do not precede the terminal band receipt")
    terminal = optical.BAND_LOG.fullmatch(lines[markers[0]])
    require(terminal is not None, "Malformed terminal band receipt")
    bands = dict(zip(optical.BAND_FIELDS, map(int, terminal.groups()), strict=True))
    optical.check_bands(bands, capture["frame"], capture["work"])
    expect(capture, bands=bands)
    group = [segments.RECORD.fullmatch(lines[i]) for i in positions[-8:]]
    require(len(group) == 8 and all(group), "Incomplete terminal queue group")
    return dict(**queue, terminal=dict(frameSequence=capture["frame"], completed=8, route=group[0][1],
                                      slot=int(group[0][2]), bufferCounts=[int(row[3]) for row in group]))


def display_events(first, last):
    window = recovery.windows(first, last)
    expect(window, start=first, end=last)
    beginning, end = utc(first), utc(last)
    seen = set()
    for row in window["events"]:
        require(type(row) is dict and set(row) == {"time", "provider", "id", "record"}, "Malformed display event")
        require((row["provider"], uint(row, "id")) in {("Display", 4101), ("nvlddmkm", 153)},
                "Unexpected display event category")
        record = uint(row, "record", minimum=1)
        require(beginning <= utc(row["time"]) <= end and record not in seen, "Stray or repeated display event")
        seen.add(record)
    return window


def capture_run(ledger, run, name, identity, files):
    captured = recovery.capture(ledger, run, TICK, identity["executableSha256"], files, name)
    root = scene.CAPTURES / run
    stem = name + "-deferred"
    study = parse(checked_bytes(root / "study.json", captured["studySha256"]))
    expect(study, sourceCommit=identity["sourceCommit"])
    item, = study["results"]
    catalog = scene.EXE.parent / "Assets" / matrix.PACKAGES[name] / "catalog.json"
    expect(item, catalog=str(catalog))
    require(item["catalogSha256"].lower() == files[catalog.relative_to(scene.BUILD).as_posix()],
            "Capture used a foreign asset catalog")
    sample = parse(checked_bytes(root / (stem + ".json"), captured["reportSha256"].lower()))
    expect(sample["visualContractReceipt"]["renderExecutionReceipt"]["build"],
           sourceCommit=identity["sourceCommit"], preset=matrix.PRESET)
    expect(sample["runtimeComposition"], cookedResourceRoot=str(catalog.parent),
           cookedResourcePolicy=True, shaderProgramProvider="CookedShaderArtifactV2")
    launch = parse(checked_bytes(root / (stem + "-launch.json"), captured["launchSha256"].lower()))
    expect(launch, qualificationInputArchiveSha256=identity["inputArchiveSha256"])
    if identity["prefix"] == ORDERED_PREFIX:
        expect(launch, qualificationPrepareSha256=identity["prepareSha256"])
    first, last = invocation(launch, captured)
    raw_log = checked_bytes(root / (stem + ".log"), captured["logSha256"].lower())
    return dict(**captured, scene=name, queues=terminal_queue(raw_log.decode("utf8", errors="replace"), captured),
                driverEvents=display_events(first, last))


def image_difference(left, right):
    images = (uhd.pixels(checked_bytes(scene.CAPTURES / row["run"] / (row["scene"] + "-deferred.ppm"),
                                      row["imageSha256"])) for row in (left, right))
    return scene.rgb_difference(*images)


def summarize(runs, roles=RUNS):
    require([(row["run"], row["scene"]) for row in runs] == list(roles.items()), "Missing or reordered stress runs")
    intervals = [(utc(row["driverEvents"]["start"]), utc(row["driverEvents"]["end"])) for row in runs]
    require(all(left[1] <= right[0] for left, right in zip(intervals, intervals[1:])),
            "Stress invocations overlapped or ran out of order")
    require(len({row["launchSha256"].lower() for row in runs}) == len(roles), "Repeated native launch receipt")
    comparisons = {}
    for name in (pair.GORGE, pair.BISTRO):
        left, right = [row for row in runs if row["scene"] == name]
        delta = image_difference(left, right)
        exact = left["imageSha256"] == right["imageSha256"]
        require(exact == (delta["differentPixels"] == 0), "RGB8 measurement disagrees with its checksum")
        comparisons[name] = dict(runs=[left["run"], right["run"]], imageExact=exact,
                                 workExact=left["work"] == right["work"], rgb8=delta)
    images = all(row["imageExact"] for row in comparisons.values())
    work = all(row["workExact"] for row in comparisons.values())
    clean = all(not row["driverEvents"]["events"] for row in runs)
    return dict(repeat=comparisons, imageExact=images, workExact=work, windowsClean=clean,
                evidenceComplete=True, passed=images and work and clean)


def collect(ledger, prefix=PREFIX):
    require(prefix in CAMPAIGNS, "Unknown stress qualification generation")
    _, roles = CAMPAIGNS[prefix]
    result = dict(schema="RVX.VulkanQualificationStress.v1", hostGeneration=prefix, backend="vulkan",
                  width=3840, height=2160, spp=4, captureTick=TICK, runs=[], errors=[],
                  evidenceComplete=False, passed=False, performanceQualification=False,
                  migrationQualification=False, visualApproval=False)
    try:
        identity, files = bind_inputs(ledger, prefix)
        result["inputs"] = identity
        for run, name in roles.items():
            try:
                result["runs"].append(capture_run(ledger, run, name, identity, files))
            except ERRORS as error:
                result["errors"].append(f"{run}: {type(error).__name__}: {error}")
        if not result["errors"]:
            checks = summarize(result["runs"], roles)
            require(bind_inputs(ledger, prefix) == (identity, files), f"{prefix} inputs changed during review")
            result.update(checks)
    except ERRORS as error:
        result["errors"].append(f"{type(error).__name__}: {error}")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", choices=tuple(CAMPAIGNS), default=PREFIX)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    output = args.output.absolute()
    label, _ = CAMPAIGNS[args.prefix]
    require(output == LAB / (label + ".json"), "Unexpected stress report location")
    result = collect(parse(checked_bytes(scene.ROOT / "feature_list.json")), args.prefix)
    matrix.write_output(output, result)
    print(result["errors"] or dict(evidenceComplete=result["evidenceComplete"], passed=result["passed"]))
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())

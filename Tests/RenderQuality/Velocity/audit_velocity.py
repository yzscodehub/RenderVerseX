"""Audit C7 color, motion, frame timing and upload proofs without rerunning the engine."""
import argparse
from collections import Counter
from pathlib import Path
import statistics

from velocity_capture import HOME, VIEWS, exact_motion
import velocity_run as measurement
import run_gorge as gorge
from run_gorge import STEM, digest, read, require, verify_pins, write

PERIODS = {"approach": (61, 720), "middle": (721, 1440), "exit": (1441, 2109)}


def colors_and_motion(record, candidate="new", reference="old", baseline_host="legacy"):
    windows = {}
    for view, (control, end) in VIEWS.items():
        pair = []
        for name, host in ((reference+"-", baseline_host), (candidate+"-", candidate+"-host")):
            folder = HOME/(name+view)
            receipt = read(folder/"result.json")
            program = read(HOME/host/"result.json")
            require(receipt["schema"] == "RVX.Velocity.Capture.v1" and receipt["passed"] and
                    receipt["view"] == view and receipt["hostSha256"] == program["imageSHA256"] ==
                    digest(Path(program["image"])), "Mixed motion executable or camera")
            require(receipt["compare"] == (None if host == baseline_host else reference+"-"+view), "Wrong baseline arm")
            verify_pins({folder/n: h for n, h in receipt["files"].items()})
            launch = read(folder/"launch.json")
            gorge.stock_control.validate_native(folder)
            frame = gorge.validate_window(folder, launch["settings"], gorge.STOCK_SHADERS, view,
                                           ticks=(end-2, end-1, end))
            require(frame == receipt["frames"], "Frame window mismatch")
            gorge.compare_frames(frame, read(gorge.HOME/control/"result.json")["frames"], False)
            raw = exact_motion(folder/"velocity.csv", frame)
            require(raw == receipt["motion"] and len({m["velocity"] for m in raw}) == 3,
                    "Stale, repeated or mismatched motion capture")
            record[folder.name] = digest(folder/"result.json")
            pair.append(raw)
        require(pair[0] == pair[1], "Raw RG16, draw population or colors changed")
        windows[view] = pair[0]
    return windows


def verify_stock(record, expected, tag="stock"):
    folder = HOME/tag
    report = read(folder/"result.json")
    require(report["passed"] and report["image"] == expected, "The production color control does not use the candidate")
    count = 0
    for scene in gorge.stock_control.SCENES:
        row = report["scenes"][scene.name]
        target = folder/scene.name
        verify_pins({target/n: h for n, h in row["files"].items()})
        gorge.stock_control.validate_native(target)
        require(len(row["matched"]) == scene.window, "Incomplete production color control")
        for sample in row["matched"]:
            require(digest(target/sample["image"]) == sample["sha256"], "Changed production image")
            count += 1
    require(count == 19, "Unexpected stock window count")
    record["stock"] = digest(folder/"result.json")
    return count


def trace_stats(document):
    entries = [measurement.check_trace_row(r)["pass"] for r in document["rows"]]
    buffers = [e["create"].get("buffer", {}) for e in entries]
    descriptors = [e["create"].get("descriptorSet", {}).get("calls", 0) for e in entries]
    attempts = [e.get("calls", 0) for e in buffers]
    ns = [e.get("ns", 0) for e in buffers]
    require(all(v >= 2 for v in descriptors), "Missing frame or object descriptor")
    # Two mandatory sets for view/object, then one independent descriptor
    # for each unique recorded masked material. The original path created
    # an aligned 768-byte buffer for every one of these material sets.
    material_sets = sum(v-2 for v in descriptors)
    return dict(setupMs=metric([e["ns"]/1.e6 for e in entries]),
                bufferMs=metric([n/1.e6 for n in ns]),
                totalCalls=sum(attempts), frequencies=dict(Counter(attempts)),
                totalBytes=sum(e.get("requestedBytes", 0) for e in buffers),
                totalCreationMs=sum(ns)/1.e6, materialSets=material_sets,
                worstCreationTick=measurement.FIRST_TICK+ns.index(max(ns)),
                worstCreationMs=max(ns)/1.e6,
                descriptorDigest=measurement.digest_json(descriptors))


def metric(values):
    return dict(**measurement.profile.bench.timing_summary(values), p50=statistics.median(values))


def check_run(tag, arm, kind, identity, record):
    d = HOME/tag
    receipt, document = measurement.read_result(d)
    launch = read(d/"launch.json")
    archive, real, archive_inputs = measurement.identity_for(arm)
    require(arm == receipt["arm"] and kind == receipt["kind"] and real == identity and
            all(launch[k] == identity[k] for k in ("imageSHA256", "sourceDigest", "sourceCommit")) and
            Path(launch["executable"]) == archive and Path(launch["cwd"]) == gorge.RELEASE and
            launch["args"] == measurement.arguments(d, gorge.STOCK_SHADERS), "Run did not use the matched production path")
    expected = {**archive_inputs, **gorge.pinned_assets("walkthrough")}
    _, shaders = measurement.shader_inputs(arm.startswith("pair-"))
    expected.update(shaders)
    require(all(launch["inputPins"].get(str(p)) == value for p, value in expected.items()),
            "Unexpected DLLs, geometry or shader inputs")
    report = read(d/"sample.json")
    require("Gorge terrain chunks=64, mesh LOD switches=131" in report["resourceDiagnostics"] and
            "Gorge tour elapsed seconds=35.142857" in report["resourceDiagnostics"], "Incomplete Gorge route")
    observed, seq, _ = measurement.check_profile(document, receipt["runId"], report["presentedFrameSequence"], kind)
    require(receipt["timing"] == observed and [seq[0], seq[-1]] == receipt["timeline"]["sourceFrameSequences"],
            "Timing projection or presented identity mismatch")
    record[tag] = digest(d/"result.json")
    return document, observed


def compare_work(left, right):
    require(len(left) == len(right) == measurement.COUNT and
            all(a["tick"] == b["tick"] == i+measurement.FIRST_TICK for i, (a, b) in enumerate(zip(left, right))),
            "A/B sequences differ")
    for key in measurement.DIRECT_WORK:
        require(all(a["work"][key] == b["work"][key] for a, b in zip(left, right)),
                f"Primary camera work differs at {key}")
    return {key: sum(a["work"][key] != b["work"][key] for a, b in zip(left, right))
            for key in measurement.GPU_SCENE_WORK}


def normal_stats(doc, validated):
    series = doc["rows"]
    stats = dict(fps=validated["meanFps"], presentMs=validated["presentReturnIntervalMs"],
                 cpuMs=validated["cpuAcceptedMs"], graphBuildMs=validated["cpuPhaseMs"]["graphBuild"],
                 gpuMs=validated["gpuTerminalCriticalPathMs"], sampledLocalPeakBytes=
                 validated["deviceLocalMemory"]["peakObservedUsageBytes"])
    stats["overBudget"] = [dict(tick=r["tick"], presentMs=r["presentIntervalNs"]/1.e6,
                                graphMs=r["cpuNs"]["graphBuild"]/1.e6, gpuMs=r["gpu"]["terminalCriticalPathMs"])
                           for r in series if r["presentIntervalNs"] > measurement.profile.bench.PRESENT_BUDGET_NS]
    require(len(stats["overBudget"]) == validated["presentFramesAbove16_67Ms"], "Tail count drift")
    stats["periods"] = measurement.summarize_periods(doc, PERIODS)
    return stats


def difference(old, new):
    return dict(throughputChangePercent=100*(new["fps"]/old["fps"]-1),
                **{key: {stat: new[key][stat]-old[key][stat] for stat in ("mean", "p95")}
                   for key in ("presentMs", "cpuMs", "graphBuildMs", "gpuMs")},
                peakLocalDeltaBytes=new["sampledLocalPeakBytes"]-old["sampledLocalPeakBytes"])


def audit(final=False, *, pair=None):
    pins, trace, timing = {}, {}, {}
    arms = {"before": "before", "after": "final" if final else "after"}
    candidate = "final" if final else "new"
    prefix = "final-" if final else ""
    reference, host = "old", "legacy"
    if pair:
        require(not final, "Choose one C7 audit mode")
        prefix = pair+"-"
        reference, candidate = pair+"-off", pair+"-on"
        arms = {"before": "pair-"+reference, "after": "pair-"+candidate}
        host = reference+"-host"
    identities = {key: measurement.identity_for(arm)[1] for key, arm in arms.items()}
    old, new = identities["before"], identities["after"]
    require(old["imageSHA256"] != new["imageSHA256"] and old["dlls"] == new["dlls"],
            "The original and new images must differ, with the same dependencies")
    for arm, program in (("before", host), ("after", candidate+"-host")):
        manifest = HOME/program/"result.json"
        source = "after" if pair else arm
        require(read(manifest)["stock"] == identities[source]["imageSHA256"], "Motion control binary provenance")
        pins[program] = digest(manifest)
    images = colors_and_motion(pins, candidate, reference, host)
    stock = verify_stock(pins, new["imageSHA256"], prefix+"stock")
    workload = {}
    for arm in ("before", "after"):
        document, _ = check_run(prefix+arm+"-trace", arms[arm], "trace", identities[arm], pins)
        workload[arm + "-trace"] = measurement.workload_rows(document)
        trace[arm] = trace_stats(document)
        del document
    require(trace["before"]["descriptorDigest"] == trace["after"]["descriptorDigest"],
            "Descriptor construction count changed, not a storage-only comparison")
    require(trace["after"]["totalCalls"] < trace["before"]["totalCalls"], "No physical allocation reduction")
    differences = {}
    for i in (1, 2):
        for arm in ("before", "after"):
            tag = f"{arm}-{i}"
            doc, verified = check_run(prefix+tag, arms[arm], "bench", identities[arm], pins)
            workload[tag] = measurement.workload_rows(doc)
            timing[tag] = normal_stats(doc, verified)
        differences[str(i)] = difference(timing[f"before-{i}"], timing[f"after-{i}"])
    reference = workload["before-trace"]
    for other in workload.values():
        compare_work(reference, other)
    memory = {str(pair): compare_work(workload[f"before-{pair}"], workload[f"after-{pair}"])
              for pair in (1, 2, "trace")}
    return dict(schema="RVX.Velocity.Study.v1", verified=True, runs=pins, motion=images,
                stockFrameCount=stock, velocityTrace=trace, standardRuns=timing, change=differences,
                gpuSceneMismatchCounts=memory, programs={k: {f: v[f] for f in
                ("imageSHA256", "sourceCommit", "sourceDigest")} for k, v in identities.items()})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--final", action="store_true", help="Audit the post-review replay against a fresh baseline run")
    args = parser.parse_args()
    audit_result = audit(args.final)
    write(args.output, audit_result)
    print("Verified raw velocity, stock images, work parity and both independent timing modes", digest(args.output))

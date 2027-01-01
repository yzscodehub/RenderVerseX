"""Correlate actual Gorge counter copies and submissions with the six-launch optical controls."""
import argparse
from collections import Counter
from datetime import datetime
from itertools import combinations, product
import json
from pathlib import Path
import re

import numpy as np

import gi_velocity_repeat as velocity
import gorge_window_shift as windows
from matrix import checked_bytes, digest, expect, parse, require
import occlusion_programs as occlusion
import pack_equivalence as inventory
import scene_transport as scene


PREFIX = "RVX_Q56_"
FIELDS = {
    "HOST": ("tick", "frame", "capture", "wait", "completed"),
    "COPY": ("tick", "frame", "capture", "queue", "rhiSlot"),
    "SUBMIT": ("frame", "contextSlot", "rhiSlot", "serial"),
    "VK": ("serial", "rhiSlot", "graphics", "compute", "copy", "batches", "terminal", "edges", "cross"),
}
FORMATS = {name: re.compile(PREFIX + name + "".join(" " + k + r"=(0|[1-9][0-9]*)" for k in fields))
           for name, fields in FIELDS.items()}
MODES = ("control", "copy", "wait")
TICKS = tuple(range(1, 901))
CAPTURE = (898, 899, 900)
HOME = scene.ROOT / "build/RVXBatch01"


def records(raw):
    data = {name: {} for name in FIELDS}
    queues = re.findall(rb"Command queues created \(Graphics family (\d+), Compute family (\d+), Copy family (\d+)\)", raw)
    require(len(queues) == 1 and re.findall(rb"FrameSynchronizer initialized with (\d+) frames", raw) == [b"2"],
            "Missing or ambiguous queue creation and frame synchronizer")
    data["families"] = dict(zip(("graphics", "compute", "copy"), map(int, queues[0]), strict=True))
    for index, line in enumerate(raw.decode("utf-8-sig", "replace").splitlines()):
        if PREFIX not in line:
            continue
        head, _, body = line.partition(PREFIX)
        name = body.partition(" ")[0]
        source = {"HOST":"CORE", "COPY":"RENDER", "SUBMIT":"CORE", "VK":"RHI"}.get(name)
        require(source and re.fullmatch(r"\[(?:[01]\d|2[0-3]):[0-5]\d:[0-5]\d\] \["+source+r"\] \[info\] ", head),
                "Unexpected Q56 record")
        match = FORMATS[name].fullmatch(PREFIX + body)
        require(match, "Malformed Q56 " + name)
        values = dict(zip(FIELDS[name], map(int, match.groups()), strict=True))
        key = values["serial" if name == "VK" else "frame"]
        require(key > 0 and key not in data[name], "Duplicate or zero Q56 " + name)
        data[name][key] = dict(values, line=index+1)
    return data


def correlate(data, mode, frames):
    """The public tick is one-based. Adaptive GI uses the zero-based simulation tick."""
    require(mode in MODES and tuple(r["tick"] for r in frames) == CAPTURE, "Unexpected cohort or window")
    host, copies, submitted, vk = (data[k] for k in FIELDS)
    start = frames[0]["frameSequence"] - CAPTURE[0]
    require(start >= 0 and tuple(host) == tuple(start + t for t in TICKS), "Missing or reordered presented tick")
    require(set(copies) == set(host), "Missing or unbound counter copy")
    for i, row in enumerate(frames):
        expect(row, requestId=i+1, frameSequence=start+CAPTURE[i])
    observations = []
    for tick in TICKS:
        frame = start + tick
        h, c, s = host[frame], copies[frame], submitted[frame]
        capture = int(tick in CAPTURE)
        wait = 2 if capture else int(mode == "wait")
        expect(h, tick=tick, frame=frame, capture=capture, wait=wait)
        require(0 <= h["completed"] <= frame and (not wait or h["completed"] == frame),
                "GI completion was not for the requested presentation")
        expect(c, tick=tick-1, frame=frame, capture=capture, rhiSlot=s["rhiSlot"])
        # First TLAS publication uses GraphicsOnly, and D32 capture always needs Graphics.
        expected_queue = 0 if tick == 1 or capture or mode == "copy" else 2
        expect(c, queue=expected_queue)
        expect(s, frame=frame)
        require(0 <= s["rhiSlot"] < 3 and 0 <= s["contextSlot"] < 2 and s["serial"] > 0,
                "Invalid frame slot or terminal serial")
        require(c["line"] < s["line"] < h["line"], "Copy, presentation and host observation are out of order")
        if observations:
            last = observations[-1]
            require(s["serial"] > last["serial"] and c["line"] > last["hostLine"],
                    "Reused or reversed submission")
            expect(s, contextSlot=(last["contextSlot"]+1) % 2, rhiSlot=(last["rhiSlot"]+1) % 3)
        physical = vk.get(s["serial"])
        require((physical is None) == (tick == 1), "Missing or unexpected multi-queue plan")
        if physical:
            expect(physical, serial=s["serial"], rhiSlot=s["rhiSlot"], **data["families"])
            require(c["line"] < physical["line"] < s["line"] and
                    physical["terminal"] == physical["batches"]-1 and
                    0 < physical["cross"] <= physical["edges"] and
                    physical["graphics"] != physical["copy"] and
                    all(0 <= physical[k] < 0xffffffff for k in ("graphics", "compute", "copy")),
                    "Invalid queue plan")
        observations.append(dict(s, tick=tick, capture=bool(capture), wait=wait, completed=h["completed"],
                                 queue=c["queue"], plan=physical, copyLine=c["line"], hostLine=h["line"]))
    return observations


def totals(rows):
    return dict(count=len(rows), actualQueues=dict(Counter(str(r["queue"]) for r in rows)),
                explicitWaits=sum(r["wait"] != 0 for r in rows),
                exactCompletions=sum(r["completed"] == r["frame"] for r in rows),
                physicalPlans=sum(r["plan"] is not None for r in rows),
                rhiSlots=dict(Counter(str(r["rhiSlot"]) for r in rows)),
                contextSlots=dict(Counter(str(r["contextSlot"]) for r in rows)))


def input_files(host):
    files = velocity.ao.repeat.archive_files(host)
    require(len(files) == 353 and inventory.HOST in files, "Incomplete queue-control archive")
    for path, expected in files.items():
        checked_bytes(Path(host["archive"])/path, expected)
    return files


def compare_hosts(initial, current):
    require(initial.keys() == current.keys() and len(initial) == 353 and
            initial[inventory.HOST] != current[inventory.HOST], "Missing independent observer host")
    require(all(initial[k] == current[k] for k in initial if k != inventory.HOST),
            "Shader program, publication proof or scene input changed between observers")


def build_chain(feature, prefix):
    # Keep the original build logs and verify the actual publication predated every launch.
    previous = None
    receipts = {}
    for suffix in ("host", "cook", "input-archive", *(f"r{i}-window-adaptive-observe-vulkan" for i in range(1, 7))):
        key = prefix+"-"+suffix
        task, = (t for t in feature["verification"] if t["id"] == key)
        proof, = (p for p in feature["evidence"] if p["verificationId"] == key)
        expect(task, required=True)
        expect(proof, command=task["command"], artifact=task["expectedArtifact"], result="passed", exitCode=0)
        if suffix in ("host", "cook"):
            target = ("RenderVerseSamplesCooked" if suffix == "host" else
                      "RVXGfx25CandidateCookedShadersDX12 RVXGfx25CandidateCookedShadersVulkan")
            expect(task, command="cmake --build build/win_x64_release --config Release --parallel 6 --target "+target,
                   expectedArtifact=f"build/RVXBatch01/{key}.log")
        checked_bytes(scene.ROOT/proof["artifact"], proof["artifactSha256"])
        raw = checked_bytes(HOME/(key+".json"))
        receipt = parse(raw)
        expect(receipt, command=task["command"], exitCode=0, end=proof["recordedAt"], sha256=proof["artifactSha256"])
        start, end = (datetime.fromisoformat(receipt[k]) for k in ("start", "end"))
        require(start.utcoffset() is not None and end.utcoffset() is not None and
                start < end and (previous is None or previous <= start), "Overlapping build or capture identities")
        previous = end
        receipts[suffix] = dict(runSha256=digest(raw), artifactSha256=receipt["sha256"], start=receipt["start"],
                                end=receipt["end"])
    return receipts


def stage_delta(prefixes):
    snapshots = {}
    for mode, prefix in prefixes.items():
        root = HOME/(prefix+"-stage")
        index = checked_bytes(root/"index.json")
        files = parse(index)
        require(len(files) == 12 and all((root/k).resolve().is_relative_to(root) for k in files),
                "Unexpected staged source inventory")
        for path, pin in files.items():
            checked_bytes(root/path, pin)
        snapshots[mode] = dict(indexSha256=digest(index), files=files)
    base = snapshots["control"]["files"]
    for mode, path, switch in (
            ("copy", "Source/Runtime/Render/Private/RayTracing/DiffuseGI.cpp", "RVX_Q56_GRAPHICS_COUNTERS"),
            ("wait", "Samples/Common/Private/SampleRunner.cpp", "RVX_Q56_WAIT_ORDINARY")):
        other = snapshots[mode]["files"]
        require(other.keys() == base.keys() and {k for k in base if base[k] != other[k]} == {path},
                "More than one factor changed")
        old, new = (checked_bytes(HOME/(prefixes[m]+"-stage")/path, snapshots[m]["files"][path])
                    for m in ("control", mode))
        off, on = (("constexpr bool "+switch+" = "+v+";").encode() for v in ("false", "true"))
        require(old.count(off) == 1 and old.replace(off, on) == new, "Unexpected queue-factor edit")
    return snapshots


def replay(ledger, mode, prefix, baseline):
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    key = prefix+"-velocity"
    task, = (t for t in feature["verification"] if t["id"] == key)
    proof, = (p for p in feature["evidence"] if p["verificationId"] == key)
    path = HOME/(key+".json")
    relative = path.relative_to(scene.ROOT).as_posix()
    expect(task, required=True, expectedArtifact=relative)
    require(re.fullmatch(r"& '[^']+' -B -X utf8 Tests/RenderQuality/Delivery/gi_velocity_repeat\.py --prefix " +
                         re.escape(prefix+" --count 6 --output "+relative), task["command"]), "Wrong observation command")
    expect(proof, command=task["command"], artifact=relative)
    saved = parse(checked_bytes(path, proof["artifactSha256"]))
    host = velocity.ao.capture.first.product(prefix, "vulkan", ledger)
    expect(saved, schema="RVX.GorgeVelocityRepeat.v1", count=6, prefix=prefix, backend="vulkan",
           evidenceComplete=True, diagnosticOnly=True, errors=[], performanceQualification=False, visualApproval=False,
           executableSha256=host["executableSha256"], archiveSha256=host["archiveSha256"], pairFrames=45)
    compare_hosts(input_files(baseline), input_files(host))
    raw = [velocity.read(prefix, i, ledger, host) for i in range(1, 7)]
    runs = []
    for observed, ((state, _, _), _) in zip(saved["observations"], raw, strict=True):
        require(inventory.fingerprint(json.loads(json.dumps(state, allow_nan=False))) == inventory.fingerprint(observed),
                "Registered observation differs from the raw evidence")
        log = scene.CAPTURES/state["run"]/(velocity.ao.capture.SHOTS["window"]+"-deferred.log")
        rows = correlate(records(checked_bytes(log, state["logSha256"])), mode, state["frames"])
        runs.append(dict(run=state["run"], logSha256=state["logSha256"], launchSha256=state["launchSha256"],
                         studySha256=state["studySha256"], ordinary=totals(rows[:-3]),
                         captures=totals(rows[-3:]), timeline=rows))
    pairs = [velocity.compare(a, b) for a, b in combinations(raw, 2)]
    require(inventory.fingerprint(pairs) == inventory.fingerprint(saved["comparisons"]), "Pair replay failed")
    history = windows.check_windows([item[0][0] for item in raw], CAPTURE)
    require(history.pop("frames") == 18, "Incomplete history coverage")
    expect(saved, history=history, **velocity.summary([f for p in pairs for f in p["frames"]]))
    passed = all(p["passed"] for p in pairs)
    expect(saved, passed=passed)
    expect(proof, exitCode=0 if passed else 1, result="passed" if passed else "failed")
    require(velocity.ao.capture.first.product(prefix, "vulkan", ledger) == host, "Archive changed during audit")
    summary = summarize(pairs)
    return raw, dict(runs=runs, prefix=prefix, builds=build_chain(feature, prefix), archiveSha256=host["archiveSha256"],
                     executableSha256=host["executableSha256"],
                     velocitySha256=proof["artifactSha256"], passed=passed, **summary)


def summarize(pairs):
    frames = [r for p in pairs for r in p["frames"]]
    require(len(pairs) in (15, 36) and all(tuple(f["tick"] for f in p["frames"]) == CAPTURE for p in pairs) and
            all(set(f["planes"]) == set(occlusion.PLANES) for f in frames), "Incomplete paired frames")
    return dict(inputMismatchPairs=sum(bool(p["inputDifferences"]) for p in pairs),
                differingPredecessors=sum(not p["previousViewAt897Exact"] for p in pairs),
                byTick={str(t):velocity.summary([r for r in frames if r["tick"] == t]) for t in CAPTURE},
                **velocity.summary(frames))


def serial_arms(arms):
    for left, right in zip(MODES, MODES[1:]):
        last = arms[left]["builds"]["r6-window-adaptive-observe-vulkan"]
        first = arms[right]["builds"]["host"]
        require(datetime.fromisoformat(last["end"]) <= datetime.fromisoformat(first["start"]),
                "Queue experiments overlap or changed order")


def collect(result):
    prefixes = result["prefixes"]
    require(len(set(prefixes.values())) == 3 and all(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", k)
            for k in prefixes.values()), "Expected three independent prefixes")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    result["staging"] = stage_delta(prefixes)
    base = velocity.ao.capture.first.product("horizon56e", "vulkan", ledger)
    result["referenceArchiveSha256"] = base["archiveSha256"]
    groups = {}
    for mode in MODES:
        groups[mode], result["arms"][mode] = replay(ledger, mode, prefixes[mode], base)
    arms = result["arms"]
    serial_arms(arms)
    require(len({arm["executableSha256"] for arm in arms.values()}) == 3, "Observer hosts must be independent")
    runs = [item[0][0] for group in groups.values() for item in group]
    windows.check_digests(runs)
    families = {tuple(row["plan"][name] for name in ("graphics", "compute", "copy"))
                for arm in arms.values() for r in arm["runs"] for row in r["timeline"] if row["plan"]}
    require(len(families) == 1, "Physical queue families differ across trials")
    result["queueFamilies"] = dict(zip(("graphics", "compute", "copy"), families.pop(), strict=True))
    for mode in ("copy", "wait"):
        pairs = [velocity.compare(x, y) for x, y in product(groups["control"], groups[mode])]
        result["comparisons"][mode] = dict(passed=all(p["passed"] for p in pairs), **summarize(pairs))
    require(velocity.ao.capture.first.product("horizon56e", "vulkan", ledger) == base, "Reference archive changed")
    ordinary = {mode:[t for run in arm["runs"] for t in run["timeline"] if not t["capture"]]
                for mode, arm in arms.items()}
    baseline = {r["queue"] for r in ordinary["control"]}
    result["observed"] = dict(ordinaryFramesPerArm=6*897, capturedFramesPerArm=18,
        copyQueueChanged=baseline != {r["queue"] for r in ordinary["copy"]},
        waitUsedControlQueues=baseline == {r["queue"] for r in ordinary["wait"]},
        completionCheckedOnAllWaitFrames=all(r["completed"] == r["frame"] for r in ordinary["wait"]))
    result.update(evidenceComplete=True, passed=all(s["passed"] for s in (*arms.values(), *result["comparisons"].values())))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in MODES:
        parser.add_argument("--"+name, required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeQueueStudy.v1", prefixes={m:getattr(args, m) for m in MODES},
                  evidenceComplete=False, passed=False, errors=[], arms={}, comparisons={}, diagnosticOnly=True,
                  performanceQualification=False, visualApproval=False,
                  scope="Per-frame queue and completion observations. A successful completion check need not block. "
                        "The first TLAS uses GraphicsOnly. Queue families are checked against device creation. "
                        "The exposure policy is fixed but exposure buffer bytes are not read here. "
                        "Source deltas and build receipts are checked separately, without a reproducible-build claim. "
                        "Instrumentation can change execution timing. "
                        "No queue-causation or speed inference. Image comparisons cover ticks 898 through 900 only.")
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except (*velocity.ao.capture.first.BAD_EVIDENCE, np.linalg.LinAlgError) as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    print(result.get("observed", result["errors"]))
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

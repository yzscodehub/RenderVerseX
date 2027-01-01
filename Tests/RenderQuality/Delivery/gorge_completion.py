"""Verify real Vulkan SceneGI capture history on the uninstrumented sample host."""
import argparse
from itertools import combinations, product
import json
from pathlib import Path
import re

import gorge_history_repeat as history
from matrix import checked_bytes, expect, parse, require
import pack_equivalence as inventory
import scene_transport as scene
import station_repeat as repeat


PREFIX = b"Scene GI capture history:"
LINE = re.compile(rb"\[(?:[01]\d|2[0-3]):[0-5]\d:[0-5]\d\] \[CORE\] \[info\] Scene GI capture history: "
                  rb"ticks=([1-9]\d*) lastFrame=([1-9]\d*) firstCapture=([1-9]\d*)")
PRIVATE = (b"RVX_Q56_", b"RVX_MID_", b"RVX_GIH_", b"RVX_CAM_", b"RVX_AO_RESULT",
           b"RVX_LINEAR_RESULT", b"RVX_POST_RESULT", b"RVX_PLAN_HISTORY", b"RVX_VIS_CERT")
IDENTITY = ("sourceCommit", "route", "assets", "profileHash", "finalViewIdentity", "shaderInventorySha256",
            "shaderFixtureSha256", "deterministicSeed")


def boundary(raw, rows):
    require(len(rows) in (3, 32), "Unsupported completion witness")
    require(not any(tag in raw for tag in PRIVATE), "Private probe in standard capture")
    matches = [LINE.fullmatch(line) for line in raw.splitlines() if PREFIX in line]
    require(len(matches) == 1 and matches[0], "Missing, repeated or malformed completion witness")
    count, prior, first = map(int, matches[0].groups())
    require(first == prior+1 and count == 900-len(rows) and prior >= count,
            "Incomplete pre-window history or stale target")
    for i, row in enumerate(rows):
        expect(row, tick=count+i+1, requestId=i+1, frameSequence=first+i)
    return dict(completedTicks=count, lastCompletedSequence=prior, firstCapturedSequence=first,
                firstTick=count+1, lastTick=900)


def read(ledger, host, prefix, n, length):
    require(length in (3, 32), "Unexpected study size")
    tag = prefix if length == 3 else prefix+"tail"
    key = f"{tag}-r{n}-window-adaptive-observe-vulkan"
    data = (repeat.read_run(key, "vulkan", "window", ledger, host) if length == 3
            else history.read_run(key, ledger, host))
    state, maps = data
    expect(state, run=key)
    require(len(state["frames"]) == len(maps) == length, "Wrong number of requests or adaptive maps")
    log = scene.CAPTURES/key/"rainfall-gorge-deferred.log"
    state["completion"] = boundary(checked_bytes(log, state["logSha256"]), state["frames"])
    return data


def compare(left, right):
    a, tx = left
    b, ty = right
    first, second = len(a["frames"]), len(b["frames"])
    require((first, second) in ((3, 3), (3, 32), (32, 32)), "Unexpected history pair")
    if first == second == 3:
        return repeat.compare(a, b, tx, ty)
    diff = history.audit.differences(a, b, IDENTITY)
    offset = second-first
    fn = repeat.compare_history_overlap if offset else repeat.compare_frame
    frames = []
    for x, y, u, v in zip(a["frames"], b["frames"][offset:], tx, ty[offset:], strict=True):
        frame = fn(a, b, x, y, u, v)
        frame["requestIds"] = [x["requestId"], y["requestId"]]
        frames.append(frame)
    require(len(frames) == first and [r["tick"] for r in frames] == list(range(901-first, 901)),
            "Incomplete corresponding ticks")
    return dict(reference=a["run"], trial=b["run"], inputDifferences=diff, frames=frames,
                passed=not diff and all(r["passed"] for r in frames))


def summarize(pairs, expected, labels):
    frames = [row for pair in pairs for row in pair["frames"]]
    actual = {(p["reference"],p["trial"]) for p in pairs}
    require(len(frames) == expected and actual == labels and len(actual) == len(pairs),
            "Incomplete matrix")
    return dict(pairs=len(pairs), pairFrames=len(frames), inputMismatchPairs=sum(bool(p["inputDifferences"]) for p in pairs),
                failedChecks={name:sum(not row["checks"][name] for row in frames) for name in frames[0]["checks"]},
                maxDifferentPixels=max(f["differentPixels"] for f in frames), maxChannel=max(f["maxChannel"] for f in frames),
                passed=all(p["passed"] for p in pairs))


def collect(result):
    prefix = result["prefix"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid prefix")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    host = history.capture.first.product(prefix, "vulkan", ledger)
    exe = checked_bytes(Path(host["archive"])/inventory.HOST, host["executableSha256"])
    require(PREFIX in exe and not any(tag in exe for tag in PRIVATE), "Wrong observer host")
    result.update(executableSha256=host["executableSha256"], archiveSha256=host["archiveSha256"])
    short = [read(ledger, host, prefix, i, 3) for i in range(1, 7)]
    long = [read(ledger, host, prefix, i, 32) for i in (1, 2)]
    states = [s for s, _ in short+long]
    repeat.independent(states)
    result["observations"] = states
    ids = [r["run"] for r in states]
    for name, matrix, expected, labels in (
            ("short", combinations(short, 2), 45, combinations(ids[:6], 2)),
            ("long", combinations(long, 2), 32, combinations(ids[6:], 2)),
            ("overlap", product(short, long), 36, product(ids[:6], ids[6:]))):
        pairs = [compare(a, b) for a, b in matrix]
        result[name] = dict(comparisons=pairs, summary=summarize(pairs, expected, set(labels)))
    require(history.capture.first.product(prefix, "vulkan", ledger) == host, "Archive changed during review")
    result.update(evidenceComplete=True, passed=all(result[n]["summary"]["passed"] for n in ("short","long","overlap")))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeCompletion.v1", prefix=args.prefix, backend="vulkan", errors=[],
                  evidenceComplete=False, passed=False, visualApproval=False, performanceQualification=False,
                  scope="Standard host. Six three-frame windows, two 32-frame windows, all 12 cross-window pairs. "
                        "Only observed material, motion, sample, physical work, raw GI and RGB8 controls are compared. "
                        "The completion boundary does not identify an implementation cause or establish timing.")
    with args.output.open("x", encoding="utf8") as stream:
        try:
            collect(result)
        except history.capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, stream, indent=2, allow_nan=False)
        stream.write("\n")
    print([result[k]["summary"] for k in ("short", "long", "overlap") if k in result] or result["errors"])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

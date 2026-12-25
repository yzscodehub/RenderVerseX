"""Time and validate the entire camera route, without treating captures as benchmarks."""
import argparse
from collections import Counter
import csv
import math
from pathlib import Path
import statistics

from walk_capture import TICKS
from run_bounds import profile_gorge as profile, support_pins
from run_gorge import HOME, STEM, digest, read, require, write
from run_order import cascades

WALL = sum(1 << i for i in range(0, 18, 2))
MASK = (1 << 24) - 1
END = 2109


def keyed(directory, name, *keys):
    data = {}
    with (directory/name).open(encoding="ascii", newline="") as stream:
        for row in csv.DictReader(stream, strict=True):
            key = tuple(int(row[n]) for n in keys)
            require(key not in data, "Ambiguous frame proof")
            data[key] = row
    return data


def verify_run(directory, variant, receipts):
    manifest = read(directory/"result.json")
    launch = read(directory/"launch.json")
    require(manifest["variant"] == launch["settings"]["RVX_N1_BOUNDS"] == variant and
            launch["settings"]["RVX_N0_RASTER_SCOPE"] == "original" and
            launch["args"][launch["args"].index("--view")+1] == "walkthrough", "Unexpected camera or index substitution")
    support_pins({Path(p): h for p, h in launch["inputPins"].items()})
    for filename, expected in manifest["files"].items():
        require(Path(filename).name == filename and digest(directory/filename) == expected, filename)
    receipts[directory.name] = digest(directory/"result.json")
    return manifest, launch


def check_counts(work, guard, layers):
    main = layers[0]
    mask = main["members"]
    wall = (mask & WALL).bit_count()
    other = (mask & ~WALL).bit_count()
    require(guard == dict(valid=1, opaque=main["draws"], wall=wall, control=other,
                          wallIndices=wall * 460416, controlIndices=other * 60522,
                          wallSlot=453 if wall else 0, controlSlot=454 if other else 0),
            "Actual recorded geometry does not match the guard")
    require(main["draws"] == work["opaqueDraws"] == work["visibleObjects"] and
            sum(r["draws"] for r in layers[1:]) == work["directionalShadowDraws"] and
            work["localShadowDraws"] == 0, "Unreported draw or local shadow")


def check_pair(before, after):
    dropped = after["rejected"]
    require(before["before"] == before["after"] == after["before"] and before["rejected"] == before["tested"] == 0,
            "Camera disagreement or an active baseline")
    require((before["members"] & WALL) == after["tested"] and not dropped & ~after["tested"] and
            before["members"] & ~dropped == after["members"] and
            before["after"] - after["after"] == dropped.bit_count(),
            "Visible set differs from the object-level rejection proof")
    require(before["shadows"] == after["shadows"], "Camera culling leaked into shadow membership")


def evidence(directory, variant, sequences, completions):
    rows = keyed(directory, "bounds.csv", "sequence")
    batches = keyed(directory, "members.csv", "sequence", "layer")
    selected = []
    for seq in sequences:
        bound = rows[seq,]
        require(int(bound["evaluated"]) == seq, "The moving camera reused another frame's classification")
        layers = [{k: int(x) for k, x in batches[seq, i].items()} for i in range(4)]
        require(all(q["valid"] == 1 and q["completion"] == completions[seq] and q["bindings"] == 0 and
                    0 <= q["members"] <= MASK for q in layers), "Invalid pass membership or mixed completion")
        row = {key: int(bound[key]) for key in ("costNs", "before", "after", "tested", "rejected")}
        upper, error = float(bound["upper"]), float(bound["tolerance"])
        require(math.isfinite(upper) and math.isfinite(error) and row["after"] == layers[0]["draws"] and
                (upper < -error < 0 if row["rejected"] else upper == error == 0) and
                (variant == "dop" or row["costNs"] == 0), "Missing conservative margin")
        row.update(sequence=seq, members=layers[0]["members"], upper=upper, tolerance=error,
                   shadows=[(layer["draws"], layer["members"]) for layer in layers[1:]])
        selected.append((row, layers))
    return selected


def profile_run(tag, variant, receipts):
    directory = HOME/tag
    manifest, launch = verify_run(directory, variant, receipts)
    require(manifest["measured"] == END-60 and manifest["endTick"] == END, "Incomplete motion")
    document = read(directory/"frames.json")
    report = read(directory/"sample.json")
    require("Gorge terrain chunks=64, mesh LOD switches=131" in report["resourceDiagnostics"] and
            "Gorge tour elapsed seconds=35.142857" in report["resourceDiagnostics"], "The route did not finish")
    summary, sequences, _ = profile.check_bench(document, manifest["runId"], "walkthrough",
                                                report["presentedFrameSequence"], count=END-60)
    require(summary == manifest["timing"], "Motion timing drift")
    completions = {f["sourceFrameSequence"]: f["gpu"]["completionValue"] for f in document["rows"]}
    guards = profile.read_guards(directory/"guards.csv")
    decisions = evidence(directory, variant, sequences, completions)
    result, tails = [], []
    for frame, (decision, layers) in zip(document["rows"], decisions, strict=True):
        check_counts(frame["work"], guards[decision["sequence"]], layers)
        work = frame["work"]
        row = dict(tick=frame["tick"], **decision, gpuSceneBytes=work["gpuSceneAllocationBytes"],
                   gpuUploadBytes=work["gpuSceneUploadBytes"], gpuMs=frame["gpu"]["terminalCriticalPathMs"],
                   presentMs=frame["presentIntervalNs"]/1.e6, graphMs=frame["cpuNs"]["graphBuild"]/1.e6,
                   cpuMs=frame["cpuNs"]["accepted"]/1.e6, packetCount=work["packetReferenceCount"],
                   packetBytes=work["packetReferenceBytes"])
        if row["presentMs"] > 16.67:
            tails.append({key: row[key] for key in ("tick", "presentMs", "cpuMs", "graphMs", "gpuMs")})
        result.append(row)
    return result, dict(image=launch["executableSha256"], fps=summary["meanFps"],
                        p95Ms=summary["presentReturnIntervalMs"]["p95"], gpu=summary["gpuTerminalCriticalPathMs"],
                        refinementUs=profile.bench.timing_summary([f["costNs"]/1000 for f in result]),
                        allocationBytes=Counter(f["gpuSceneBytes"] for f in result), overBudget=tails)

def camera_signature(row):
    return tuple(row[k] for k in ("tick", "before", "after", "tested", "rejected", "members", "shadows",
                                  "packetCount", "packetBytes"))


def crossing(tag, mode, route, receipts):
    root = HOME / tag
    manifest, launch = verify_run(root, mode, receipts)
    frames = manifest["frames"]
    require(read(root/"native.json")["messageCount"] == 0 and [f["tick"] for f in frames] == list(TICKS),
            "Invalid native crossing")
    queries = keyed(root, "queries.csv", "sequence", "layer", "draw")
    seq = [f["frameSequence"] for f in frames]
    completed = {s: int(queries[s, 1, 0]["completion"]) for s in seq}
    proof = evidence(root, mode, seq, completed)
    summary = []
    for frame, (row, layers) in zip(frames, proof, strict=True):
        tick, request = frame["tick"], frame["requestId"]
        match = route[tick-61]
        require(match["tick"] == tick and all(row[k] == match[k] for k in
                ("tested", "before", "after", "rejected", "members", "shadows")), "Camera membership drift")
        require(frame["opaqueDraws"] == row["after"] and frame["shadowDraws"] ==
                sum(x["draws"] for x in layers[1:]), "Wrong crossing draw counts")
        shadow = cascades(root/f"csm-{request}.csv", allow_clear_first=True)
        for i, layer in enumerate(layers, 1):
            seen = [d for (s, group, _), d in queries.items() if group == i and s == row["sequence"]]
            require(len(seen) == layer["draws"] and all(int(d["completion"]) == completed[row["sequence"]]
                    and int(d["request"]) == request for d in seen), "Crossing lacks a recorded draw")
            targets = [d for d in seen if d["mesh"] != "0"]
            require(sum(1 << (int(d["node"])-66) for d in targets) == layer["members"],
                    "Query and membership identities differ")
            for draw in targets:
                count = 460416 if draw["mesh"] == "211" else 60522
                require(draw["mesh"] in ("211", "212") and int(draw["iaPrimitives"]) == count//3 and
                        int(draw["iaVertices"]) == count == int(draw["indexCount"]) and int(draw["vs"]) > 0,
                        "Actual crossing geometry differs")
                if mode == "base" and i == 1 and route[tick-61].get("removed", 0) & (1 << (int(draw["node"])-66)):
                    require(draw["clipOut"] == draw["samples"] == "0", "Removed raster draw was visible")
        summary.append(dict(tick=tick, draws=row["after"], rejected=row["rejected"], members=row["members"],
                            csmCovered=[int(s["covered"]) for s in shadow]))
    return manifest, launch, summary


def study():
    receipts, timings, pairs = {}, {}, []
    for suffix in ("", "-r"):
        pair = []
        for mode in ("base", "dop"):
            key = "walk-"+mode+suffix
            frames, stats = profile_run(key, mode, receipts)
            timings[key] = stats
            pair.append(frames)
        left, right = pair
        for a, b in zip(left, right, strict=True):
            check_pair(a, b)
            require((a["tick"], a["packetCount"], a["packetBytes"]) ==
                    (b["tick"], b["packetCount"], b["packetBytes"]), "Original packet population changed")
            a["removed"] = b["rejected"]
        pairs.append(pair)
    require(len({row["image"] for row in timings.values()}) == 1, "Walk profile host changed")
    for arm in range(2):
        require([camera_signature(r) for r in pairs[0][arm]] == [camera_signature(r) for r in pairs[1][arm]],
                "Walk sequence, source identities or visibility changed between repetitions")

    controls = [crossing(tag, mode, pairs[0][i], receipts)
                for i, (tag, mode) in enumerate((("cross-control", "base"), ("cross-dop", "dop")))]
    images = [q[0]["files"] for q in controls]
    exact = {k for k in images[0] if k.endswith((".bin", ".ppm")) or k.startswith("csm-")}
    require(len(exact) == 21 and all(images[0][name] == images[1][name] for name in exact),
            "Crossing imagery, depth or shadow layers changed")
    require(controls[0][1]["executableSha256"] == controls[1][1]["executableSha256"], "Mixed crossing hosts")
    for f, g in zip(controls[0][0]["frames"], controls[1][0]["frames"], strict=True):
        require(all(f[k] == g[k] for k in ("tick", "jitterX", "jitterY", "shadowDraws", "localShadowDraws",
                "vegetationVelocityDraws", "historyResetReasons", "historySampled", "historyCommitted")),
                "Different motion, temporal or shadow epoch")
    histogram = Counter(row["rejected"].bit_count() for row in pairs[0][1])
    nodes = Counter(i+65 for row in pairs[0][1] for i in range(24) if row["rejected"] & (1 << i))
    capacity = [{key: [a["tick"] for a, b in zip(*pair) if a[key] != b[key]]
                 for key in ("gpuSceneBytes", "gpuUploadBytes")} for pair in pairs]
    comparisons = []
    for a, b in pairs:
        comparison = {}
        for label, indices in (("noReject", [i for i, row in enumerate(b) if not row["rejected"]]),
                               ("rejected", [i for i, row in enumerate(b) if row["rejected"]])):
            require(indices, "Missing comparison group")
            comparison[label] = dict(frames=len(indices),
                medianGpuDeltaMs=statistics.median(b[i]["gpuMs"]-a[i]["gpuMs"] for i in indices),
                medianPresentDeltaMs=statistics.median(b[i]["presentMs"]-a[i]["presentMs"] for i in indices))
        comparisons.append(comparison)
    return dict(schema="RVX.GorgeGeometry.MotionStudy.v1", receipts=receipts,
                skippedInstances=sum(nodes.values()), avoidedMainTriangles=153472*sum(nodes.values()),
                byNode=nodes, skippedPerTick=histogram, matchedAttachmentFiles=sorted(exact),
                crosses=[r[2] for r in controls], timings=timings, differentGPUSceneTicks=capacity,
                pairedDeltas=comparisons)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    report = study()
    write(args.output, report)
    print("Verified both route pairs and the transition window", digest(args.output))


if __name__ == "__main__":
    main()

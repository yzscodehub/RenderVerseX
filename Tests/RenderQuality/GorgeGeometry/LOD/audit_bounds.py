"""Reconcile fixed-view CPU support bounds with rendered packets and measured frame sequences."""
import argparse
import csv
import math
from pathlib import Path

import run_bounds as launcher
from audit_gorge import check_profile
from query_rows import read_capture
from run_gorge import HOME, digest, read, require, write
from run_order import LAYERS, masks


def proof(directory, view, enabled, frames, support):
    layer_draws, nodes = LAYERS[view][0]
    rejected = support["views"][view]["newlyRejectedNodes"] if enabled else []
    bitset = sum(1 << (n - 65) for n in rejected)
    tested = masks(nodes, 0, "main")[1] if enabled else 0
    with (directory / "bounds.csv").open(encoding="ascii", newline="") as stream:
        rows = list(csv.DictReader(stream))
    checks = {int(q["sequence"]): q for q in rows}
    require(len(rows) == len(checks), "Duplicate visibility trace")
    evaluated = {}
    for seq in frames:
        q = checks[seq]
        original = int(q["evaluated"])
        require(0 < original <= seq and original in checks and
                all(v == checks[original][k] for k, v in q.items() if k != "sequence"),
                "Visibility decision was not linked to its original evaluation")
        require(int(q["before"]) == layer_draws and int(q["after"]) == layer_draws-len(rejected) and
                int(q["tested"]) == tested and int(q["rejected"]) == bitset, f"Unexpected object selection at {seq}")
        cost_ns = int(q["costNs"])
        upper, tolerance = float(q["upper"]), float(q["tolerance"])
        require(cost_ns >= 0 and math.isfinite(upper) and math.isfinite(tolerance), "Invalid evaluation trace")
        if bitset:
            oracle = next(n for n in support["views"][view]["nodes"] if n["nodeIndex"] == rejected[0])
            plane = next(p for p in oracle["planes"] if p["rejected"])
            require(upper < -tolerance < 0 and abs(upper - plane["upperWithOffset"]) < tolerance,
                    "Engine plane no longer agrees with the source-vertex oracle")
        else:
            require(upper == tolerance == 0, "Unexpected rejection proof")
        evaluated[original] = cost_ns
    return dict(measured=len(frames), evaluatedWithinWindow=sum(s in frames for s in evaluated),
                sourceCostsNs=list(evaluated.values()), sourceSequences=list(evaluated),
                before=layer_draws, after=layer_draws-len(rejected), testedMask=tested, rejectedNodes=rejected)


def load_run(tag, view, mode, support, receipts):
    d = HOME / tag
    raw = read(d / "result.json")
    launch = read(d / "launch.json")
    require(raw["passed"] and raw["view"] == view and not raw["changedPrograms"] and
            launch["settings"]["RVX_N1_BOUNDS"] == mode and
            launch["executableSha256"] == raw["executableSha256"], f"Wrong bound trial {tag}")
    for name, expected in raw["files"].items():
        require(Path(name).name == name and digest(d/name) == expected, f"Changed {tag}/{name}")
    launcher.support_pins({Path(p): sha for p, sha in launch["inputPins"].items()})
    require(launch["inputPins"][str(HOME/"supports/result.json")] == digest(HOME/"supports/result.json"),
            "Support certificate changed")
    receipts[tag] = digest(d/"result.json")
    trial = launcher.BoundTrial(mode, view)
    if "frames" in raw:
        require(read(d/"native.json")["messageCount"] == 0 and raw["imageParity"]["status"] == "matched",
                "Missing optical or native proof")
        sequences = [f["frameSequence"] for f in raw["frames"]]
        data = read_capture(d, read(HOME/f"post-projection-{view}.json"), omit_wall=trial.omit_wall)
    else:
        first, last = raw["timeline"]["sourceFrameSequences"]
        sequences = list(range(first, last+1))
        data = check_profile(d, raw, omit_wall=trial.omit_wall)
    require(trial.check(d, view, sequences, raw.get("frames")) <= set(raw["files"]), "Missing member trace")
    trace = proof(d, view, mode == "dop", sequences, support)
    return d, raw, data, trace


def visible_draws(directory, omit_wall):
    rows = []
    excluded = []
    with (directory/"queries.csv").open(encoding="ascii", newline="") as stream:
        for row in csv.DictReader(stream):
            if omit_wall and row["layer"] == "1" and row["node"] == "80":
                require(row["mesh"] == "211" and row["clipOut"] == row["samples"] == "0",
                        "Rejected node had visible raster coverage")
                excluded.append(int(row["request"]))
                continue
            rows.append(tuple(row[k] for k in ("request", "layer", "geometryAsset", "materialAsset", "object",
                "meshSlot", "meshGeneration", "materialSlot", "materialGeneration", "submesh", "source", "ordinal",
                "indexCount", "instances", "firstIndex", "vertexOffset", "firstInstance", "mesh", "node",
                "iaVertices", "iaPrimitives", "clipIn", "clipOut", "samples", "reverse", *(f"m{i}" for i in range(16)))))
    require(excluded == ([1, 2, 3] if omit_wall else []), "Unexpected cull witness")
    return rows


def compare(view, support, receipts):
    a, b = [load_run(f"bound-{m}-{view}", view, m, support, receipts) for m in ("base", "dop")]
    require(a[1]["executableSha256"] == b[1]["executableSha256"], "Mixed capture hosts")
    matched = [name for name in a[1]["files"] if name.endswith((".ppm", ".bin")) or name.startswith("csm-")]
    require(len(matched) == 21 and all(a[1]["files"][n] == b[1]["files"][n] for n in matched),
            "Color, GBuffer, depth or CSM changed")
    require(visible_draws(a[0], view == "forest") == visible_draws(b[0], False),
            "Remaining indexed draws changed identity, order or coverage")
    counters = {label: [f["layers"]["gbuffer"]["byMesh"]["211"]["counters"] for f in row[2]["frames"]]
                for label, row in zip(("base", "dop"), (a, b))}
    timings = {}
    hosts = set()
    for repeat in (("", "-r") if view == "forest" else ("",)):
        for kind in ("pass", "bench"):
            for mode in ("base", "dop"):
                _, raw, data, trace = load_run(f"bound-{kind}-{mode}-{view}{repeat}", view, mode, support, receipts)
                hosts.add(raw["executableSha256"])
                if kind == "pass":
                    passes = {p["passName"]: p for p in data["perFrameTotalsByName"]}
                    data = dict(terminal=data["terminal"], gbuffer=passes["GBufferPass"], shadow=passes["ShadowPass"])
                timings[f"{kind}-{mode}{repeat}"] = dict(trace=trace, data=data)
    require(len(hosts) == 1, "Timing executable drift")
    return dict(counters=counters, timing=timings, before=a[3], after=b[3], matchedArtifacts=matched)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    support = read(HOME/"supports/result.json")
    receipts = {"support": digest(HOME/"supports/result.json")}
    views = {v: compare(v, support, receipts) for v in ("hero", "forest")}
    write(args.output, dict(schema="RVX.GorgeGeometry.BoundsStudy.v1", evidenceChecked=True,
                            views=views, receipts=receipts))
    print("Verified geometry, owner masks, three CSM layers and presentation samples", digest(args.output))


if __name__ == "__main__":
    main()

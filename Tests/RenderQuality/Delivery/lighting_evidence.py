"""Separate Vulkan visibility inputs, deferred exports and SceneGI replacement in an isolated host."""
import argparse
import json
from pathlib import Path
import re

import adaptive_capture as capture
import adaptive_pairs as pairs
import gi_stages
import gorge_ray_source as trace
from matrix import checked_bytes, expect, parse, require
import scene_transport as scene
import station_repeat


PLANES = gi_stages.STAGES + ("sceneColor", "diffuseBaseline", "response")
VISIBILITY = {20: "position", 21: "normal", 22: "target", 24: "origin", 25: "direction",
              26: "intervalLight", 27: "selected", 28: "blocker", 29: "transport"}


def visibility(data):
    require(int(data[0]) == 0x52565832, "Visibility requires v2")
    result = {name: data[4+2*i:6+2*i].tolist() for i, name in VISIBILITY.items()}
    require(all(any(values) for values in result.values()), "Missing shadow probe data")
    return result


def read(prefix, i, ledger, host):
    run = f"{prefix}-r{i}-window-adaptive-observe-vulkan"
    root = scene.CAPTURES / run
    study, pin = trace.audit.registered(root/"study.json", ledger, run)
    expect(study, runId=run, backend="vulkan", view="walkthrough", captureTick=900, captureWindow=3,
           sceneGISamplingFlags=577, sceneGI="diffuse", sceneGISamples=1, sceneGIAdaptiveMode="observe",
           showcaseProfile="realtime", renderPath="direct", width=2560, height=1440, visualApproval=False,
           configuration="Release", preset="win_x64_release", probe="none")
    shader = scene.ROOT/"build/RVXBatch01"/(prefix+"-stage-vulkan-out")
    catalog = trace.validate_catalog(study, shader)
    item, rows, report, log = trace.read_evidence(root, study, host, 3)
    capture.validate_frames(rows, "window", capture.OBSERVE)
    state = dict(run=run, studySha256=pin, shaderSha256=catalog, sourceCommit=study["sourceCommit"],
                 deterministicSeed=item["deterministicSeed"], frames=rows, **{k: item[k] for k in trace.audit.event.PINS})
    state.update(trace.route_identity(report, item, host))
    maps, _ = pairs.analyze_arm(log, state, "observe")
    require(state["sameFramePassed"], "Unobserved held-out positions")
    for row, data, tiles in zip(rows, trace.words(log, rows, version=2), maps, strict=True):
        trace.audit.read_rgb(state, row)
        row["trace"] = trace.evidence(data, tiles)
        row["visibility"] = visibility(data)
    trace.require_sources(rows)
    grids = gi_stages.decode(log, rows, PLANES)
    return state, grids


def collect(result):
    prefix, host_id = result["prefix"], result["host"]
    require(all(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", v) for v in (prefix, host_id)), "Invalid diagnostic label")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    host = capture.first.product(host_id, "vulkan", ledger)
    result.update(archiveSha256=host["archiveSha256"], executableSha256=host["executableSha256"])
    runs, grids = result["observations"], []
    for i in range(1, result["count"]+1):
        state, observed = read(prefix, i, ledger, host)
        runs.append(state)
        grids.append(observed)
    station_repeat.independent(runs)
    for i in range(1, len(runs)):
        pair = trace.compare(runs[0], runs[i])
        for j, (r, x, y) in enumerate(zip(pair["frames"], runs[0]["frames"], runs[i]["frames"], strict=True)):
            r["visibilityChanges"] = trace.audit.differences(x["visibility"], y["visibility"], VISIBILITY.values())
            r["planeChanges"] = {}
            for plane in PLANES:
                delta = gi_stages.changed_tiles(grids[0][j][plane], grids[i][j][plane])
                source, dest = x["linear"][plane], y["linear"][plane]
                require((delta["changedTiles"] == 0) == (source["grid"] == dest["grid"]), "Wrong tile digest")
                if source["plane"] != dest["plane"]:
                    r["planeChanges"][plane] = delta
                else:
                    require(not delta["changedTiles"], "Inconsistent attachment digest")
            r["passed"] = r["passed"] and not r["planeChanges"] and not r["visibilityChanges"]
        pair["passed"] = all(frame["passed"] for frame in pair["frames"])
        result["comparisons"].append(pair)
    result["evidenceComplete"] = True
    result["passed"] = all(x["passed"] for x in result["comparisons"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--count", type=int, choices=(3, 6), default=3)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeLightingDiagnostic.v1", prefix=args.prefix, host=args.host,
                  count=args.count, diagnosticOnly=True,
                  passed=False, evidenceComplete=False, observations=[], comparisons=[], errors=[])
    with args.output.open("x", encoding="utf8") as out:
        try:
            collect(result)
        except capture.first.BAD_EVIDENCE as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result, out, indent=2, allow_nan=False)
        out.write("\n")
    for pair in result["comparisons"]:
        for f in pair["frames"]:
            print(pair["trial"], f["tick"], f["changedReductions"], f["visibilityChanges"],
                  list(f["planeChanges"]), f["checks"]["rgb8"])
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()

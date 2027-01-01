"""Compare fixed 4 spp and the dual-history policy with one extra edge direction."""
import argparse
from contextlib import contextmanager
import os
from collections import Counter, defaultdict
import csv
import json
from pathlib import Path
import re
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
ADAPTIVE = HERE.parent/"Adaptive"
# The sibling scripts have local imports. Keep their search roots out of callers.
previous_path = sys.path.copy()
try:
    sys.path[:0] = [str(HERE), str(ADAPTIVE), str(HERE.parent)]
    import compare_adaptive as base
    from budget import COLUMNS as PRESENT, epoch, validate
    from lights import delta
    from reduced import MODES, detail_pass
    from response import THRESHOLDS, captured, static_detail
    from room import SEEDS, check, sha, write
finally:
    sys.path[:] = previous_path

check(Path(base.__file__).resolve() == ADAPTIVE/"compare_adaptive.py", "Foreign adaptive runner")
COLUMNS = "frame nominal receivers edges directions rays hits visible truncated".split()
BUDGETS = {"fixed":"fixed", "edge":"adaptive"}
MARGIN = {"rays":.01, "hits":.01, "visible":.03, "emitted":.03}


def read(path):
    return json.loads(path.read_bytes())


def decode(stream, columns):
    rows = []
    for fields in csv.reader(stream, strict=True):
        check(len(fields) == len(columns) and all(re.fullmatch(r"[0-9]{1,20}", x) for x in fields),
              "Malformed edge or Present ledger")
        rows.append(dict(zip(columns, map(int,fields), strict=True)))
    return rows


def bind(rows, presented, selected, adaptive, timing=False):
    validate(presented,adaptive)
    by_frame = {r["frame"]:r for r in presented}
    seen = {}
    for r in rows:
        seq = r["frame"]
        check(r.keys() == set(COLUMNS) and all(type(x) is int and 0 <= x < 2**32 for k,x in r.items()
                                              if k != "frame") and type(seq) is int and 0 < seq < 2**64 and
              seq in by_frame and seq not in seen, "Foreign or duplicate completed edge frame")
        n, receivers, edges = r["nominal"], r["receivers"], r["edges"]
        check(n == by_frame[seq]["n"] and receivers <= 2560*1440 and
              ((n == 4 and edges == 0) or (n == 1 and 0 < edges < receivers)) and
              r["directions"] == receivers*n+edges, f"Wrong nominal or edge direction count at frame {seq}")
        check(r["truncated"] == 0 and max(r["directions"],r["hits"],r["visible"]) <= r["rays"],
              f"Invalid ray or shadow counts at frame {seq}")
        seen[seq] = r
    check(selected and seen and max(seen) <= selected[-1]["frame"], "Missing or foreign edge timeline")
    missing = selected[-1]["frame"]-max(seen)
    check(0 <= missing <= (10 if timing else 0), "Missing GPU-complete edge tail")
    prefix = selected[:len(selected)-missing]
    check(prefix and all(by_frame.get(r["frame"]) == r and r["frame"] in seen for r in prefix),
          "Missing interior edge evidence")
    output = [seen[r["frame"]] for r in prefix]
    check(all(min(x["receivers"],x["hits"],x["visible"]) > 0 for x in output), "Zero deterministic work")
    check(any(r["edges"] for r in output) == any(p["n"]==1 for p in selected), "Missing adaptive edge work")
    return output


def totals(rows):
    check(rows, "Missing phase observations")
    sums = {key:sum(r[key] for r in rows) for key in COLUMNS[2:]}
    return dict(frames=len(rows), nominalHistogram=dict(Counter(r["nominal"] for r in rows)), **sums,
                directionsPerReceiver=sums["directions"]/sums["receivers"],
                edgeFraction=sums["edges"]/sums["receivers"])


def phases(selected, rows):
    check(len(selected) == base.FRAMES+60, "Invalid benchmark length")
    groups = defaultdict(list)
    moved = False
    for i,(p,r) in enumerate(zip(selected[:len(rows)],rows,strict=True)):
        check(p["frame"] == r["frame"], "Phase joined a different edge frame")
        moved |= bool(p["motion"])
        name = ("moving" if p["motion"] else "stable" if p["before"] >= 256 else
                "recovering" if moved else "cold")
        groups["warmup" if i < 60 else name].append(r)
    return {k:totals(v) for k,v in groups.items()}


def endpoint(row, doc):
    d = doc["renderDiagnostics"]
    check(row["frame"] == doc["presentedFrameSequence"] == d["diffuseGIFrameSequence"] ==
          d["diffuseGIHistoryFrameSequence"] == d["diffuseGIEnvironmentHistoryFrameSequence"] and
          d["diffuseGICompleted"] and d["diffuseGIHistoryCommitted"] and d["diffuseGIEnvironmentHistoryCommitted"]
          and d["diffuseGIEnvironmentHistorySampled"] and d["diffuseGIInvalidSamples"] == 0 and
          d["pointLightsEnabled"] and d["pointLightCount"] == 2 and
          (row["rays"], row["hits"], row["visible"], row["truncated"]) ==
          (d["diffuseGIRays"], d["diffuseGIHits"], d["pointLightVisible"], d["pointLightTruncated"]) and
          0 < row["visible"] <= d["pointLightRays"] <= row["rays"], "Wrong native edge endpoint")
    return dict(row,emitted=d["pointLightRays"],directionsPerReceiver=row["directions"]/row["receivers"])


def audit(root, item, selected, timing):
    folder = root/item["directory"]
    present, edge = folder/"present.csv", folder/"edge.csv"
    check(sha(present) == item["files"]["present.csv"], "Present log changed")
    item["files"]["edge.csv"] = sha(edge)
    if (folder/"coverage.csv").is_file():
        item["files"]["coverage.csv"] = sha(folder/"coverage.csv")
    with present.open("r",encoding="ascii",newline="") as f:
        presented = decode(f,PRESENT)
    with edge.open("r",encoding="ascii",newline="") as f:
        completed = decode(f,COLUMNS)
    rows = bind(completed,presented,selected,item["policy"]=="adaptive",timing)
    doc = read(folder/("sample.json" if timing else "report.json"))
    missing = len(selected)-len(rows)
    check(doc["presentedFrameSequence"] == selected[-1]["frame"], "Unpaired sample and Present")
    final = endpoint(rows[-1],doc) if not missing else None
    check(bool(selected[-1]["point"]) == doc["renderDiagnostics"]["diffuseGIHistorySampled"] and
          bool(selected[-1]["environment"]) == doc["renderDiagnostics"]["diffuseGIEnvironmentHistorySampled"],
          "Mismatch between dual-Present state and endpoint")
    item["edgeBudget"] = dict(endpoint=final, deterministic=totals(rows),
                              completedRows=len(completed), presentRows=len(presented), missingTailFrames=missing,
                              measuredRows=len(rows)-60 if timing else None, lastCompleteFrame=rows[-1]["frame"])
    if timing:
        grouped = phases(selected,rows)
        for name,intervals in item["phases"]["measured"].items():
            expected = intervals["gpu"]["count"]
            check(expected == intervals["present"]["count"] and grouped[name]["frames"] ==
                  expected-(missing if name == "stable" else 0), "Phase and telemetry durations are unpaired")
        item["edgeBudget"]["phases"] = grouped
    # The original policy log describes the global nominal budget only.
    summary = item["trajectory"]
    summary["nominalSamplesPerPixel"] = summary.pop("samplesPerPixel")
    summary["finalNominal"] = summary.pop("finalSamples")
    item["arm"] = "edge" if item["policy"] == "adaptive" else "fixed"
    return rows


def contrast(fixed, edge):
    check(fixed["nominal"] == 4 and fixed["edges"] == 0 and
          abs(edge["receivers"]-fixed["receivers"]) <= THRESHOLDS["counterRelativeTolerance"]*fixed["receivers"],
          "Fixed budget or receiver workload changed")
    ratio = edge["directions"]/fixed["directions"]
    metrics = {}
    for key,margin in MARGIN.items():
        if key == "emitted" and key not in edge and key not in fixed:
            continue
        before,after = fixed[key],edge[key]
        check(before>0 and after>0, "Missing endpoint work: "+key)
        relative = after/before
        # Each adaptive receiver takes one or two directions. The subset of
        # edges can have a different per-direction cost from the flat region.
        density = edge["directions"]/edge["receivers"]
        low,high = (1.,1.) if edge["nominal"] == 4 else (1./density,2./density)
        normalized = relative/ratio
        check(low*(1-margin) <= normalized <= high*(1+margin),
              f"Implausible {key} per measured direction: {normalized}, direction ratio {ratio}")
        metrics[key] = dict(fixed=before,edge=after,ratio=relative,perDirectionRatio=normalized,
                            expectedAtUniformCost=before*ratio)
    return dict(directionRatio=ratio,work=metrics)


def quality(root, backend, seed, index, controls, evidence):
    images, receipts = {}, {}
    for arm in tuple(BUDGETS) if index%2 == 0 else tuple(BUDGETS)[::-1]:
        images[arm],receipts[arm] = {},{}
        budget = BUDGETS[arm]
        for mode in MODES:
            with base.policy(budget) as env:
                record,image = captured(root,arm,seed,mode,mode,controls,evidence,layers=True,backend=backend,
                                        samples=4,shared=True)
            item = evidence[-1]
            selected = base.trajectory(root,item,budget,env,record["frame"],120,seed,base.MOVES.get(mode,[]))
            audit(root,item,selected,False)
            receipts[arm][mode] = item
            images[arm][mode] = image
    fixed,edge = images["fixed"],images["edge"]
    reference = fixed["moved"]
    roi = np.abs(fixed["both"][:,2].astype(np.int16)-reference[:,2]) >= THRESHOLDS["changedBlueThreshold8Bit"]
    check(roi.any() and not roi.all(), "Missing moving-light ROI")
    detail,work = {},{}
    for mode in MODES:
        a,b = receipts["fixed"][mode],receipts["edge"][mode]
        check(a["sceneRevision"] == b["sceneRevision"] and a["lights"] == b["lights"] == 2,
              "Capture fixture changed")
        first,last = a["edgeBudget"]["endpoint"],b["edgeBudget"]["endpoint"]
        check((last["edges"] > 0) == (mode in ("both","moved")), "Wrong endpoint for variable work")
        work[mode] = contrast(first,last)
        detail[mode] = static_detail(fixed[mode],edge[mode])
    scores = {arm:{m:dict(full=delta(x,reference), changed=delta(x[roi],reference[roi]),
                          rest=delta(x[~roi],reference[~roi])) for m,x in images[arm].items()} for arm in BUDGETS}
    sweep = {arm:static_detail(reference,images[arm]["sweep"]) for arm in BUDGETS}

    def blue(arm,mode,region="full"):
        return scores[arm][mode][region]["mae"][2]

    early,late = blue("edge","sweep"),blue("edge","settle")
    gates = dict(static=all(detail_pass(detail[m]) for m in ("both","moved")),
                 early=early < min(blue(a,"both") for a in BUDGETS),
                 immediate=blue("edge","jump","changed") < blue("edge","both","changed"),
                 late=late < early and late <= blue("fixed","settle")+THRESHOLDS["lateBlueMaeSlack8Bit"],
                 transientDetail=sweep["edge"]["highContrastLumaMae"] <=
                    sweep["fixed"]["highContrastLumaMae"]+THRESHOLDS["highContrastMaeSlack8Bit"])
    print(seed,"edge visual gates",gates,flush=True)
    return dict(seed=seed,changedPixels=int(roi.sum()),scores=scores,vsFixed=detail,sweepDetail=sweep,
                gates=gates,work=work)


def benchmark(root,backend,timing,sweep):
    start = len(timing)
    deltas = base.benchmark(root,backend,timing,sweep)
    group = timing[start:]
    check([r["policy"] for r in group] == ["fixed","adaptive","adaptive","fixed"], "Wrong timing order")
    traces = []
    for item in group:
        folder = root/item["directory"]
        frames = read(folder/"frames.json")["rows"]
        selected,_ = epoch(folder,frames[-1]["sourceFrameSequence"],base.FRAMES+60,2603,
                           item["policy"]=="adaptive",range(101,141) if sweep else [])
        check(all(r["sourceFrameSequence"] == p["frame"] and r["tick"] == p["tick"]+1 and
                  r["submission"] == dict(directOpaqueDraws=r["work"]["opaqueDraws"],selectedTier="Direct",
                   executedTier="Direct",indirectOpaqueBatches=0,indirectSourcePackets=0,tierFallbackReason="None")
                  for r,p in zip(frames,selected[60:],strict=True)), "Unpaired measured frame or workload")
        traces.append(audit(root,item,selected,True))
    for d,(a,b) in zip(deltas,((0,1),(3,2)),strict=True):
        count = min(len(traces[a]),len(traces[b]))
        left,right = traces[a][60:count],traces[b][60:count]
        check(all(abs(x["receivers"]-y["receivers"]) <= THRESHOLDS["counterRelativeTolerance"]*x["receivers"]
                  for x,y in zip(left,right,strict=True)), "Drifted measured receiver population")
        check(right[-1]["edges"] > 0, "No steady-state edge work at last matched tick")
        d["work"] = dict(comparedFrames=count-60,lastMatchedTick=count-1,fixed=totals(left),edge=totals(right),
                         lastMatched=contrast(left[-1],right[-1]))
        fa,fb = (group[i]["edgeBudget"]["endpoint"] for i in (a,b))
        d["finalNative"] = contrast(fa,fb) if fa and fb else None
    return deltas


@contextmanager
def tiles(value):
    key = "RENDERVERSE_EDGE_TILES"
    before = os.environ.get(key)
    try:
        if value is not None:
            os.environ[key] = str(value)
        yield
    finally:
        if before is None:
            os.environ.pop(key,None)
        else:
            os.environ[key] = before


def paired_reference(root,backend,controls):
    evidence = []
    with tiles(0), base.policy("adaptive") as env:
        record,_ = captured(root,"edge",2603,"both","fullcontrol",controls,evidence,
                            layers=True,backend=backend,samples=4,shared=True)
    item, = evidence
    selected = base.trajectory(root,item,"adaptive",env,record["frame"],120,2603,[])
    audit(root,item,selected,False)
    item["tilePolicy"] = 0
    item["files"]["coverage.csv"] = sha(root/item["directory"]/"coverage.csv")
    return item


def main(tag,host,backend,pilot,alternate_tiles=False,paired_tiles=False):
    from package_edge import HOME, ROOT, stage, verify
    check(not (paired_tiles and alternate_tiles),"Choose one schedule experiment")

    check(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and tag!=host and
          all(re.fullmatch("[a-z][a-z0-9-]{0,28}",s) for s in (tag,host)), "Expected fresh isolated tags")
    root,built = HOME/tag,HOME/host
    root.mkdir()
    tools = {str(p.relative_to(ROOT)):sha(p) for directory in (HERE,ADAPTIVE,HERE.parent)
             for p in directory.glob("*.py")}
    controls,quality_rows,timing,evidence = {},[],[],[]
    result = dict(schema="RVX.G3.EdgeBudget.v1",backend=backend,host=host,pilot=pilot,status="invalid",
                  qualified=False,thresholds=THRESHOLDS,tools=tools,controls=controls,quality=quality_rows,
                  timing=timing,evidence=evidence,framesPerTimingRun=base.FRAMES,edgeColumns=COLUMNS,
                  policy="Adaptive global 4 to 1 spp. At nominal 1, boundary receivers take a second direction.",
                  transportMargin=MARGIN,policyNames=BUDGETS,
                  timingScope="180 Present and GPU intervals after 60 warmup frames. Cold commit intervals use CPU timestamps.",
                  workScope="Completed readbacks only. Per-direction costs may vary with depth and normal edges.")
    try:
        result["alternateTiles"] = alternate_tiles or paired_tiles
        result["pairedTiles"] = paired_tiles
        if alternate_tiles or paired_tiles:
            result["policy"] = "Adaptive 4 to 1 spp with an extra direction at edges on alternating 8x8 tiles."
        if paired_tiles:
            from Coverage import verify_coverage
            tools.update({str(p.relative_to(ROOT)):sha(p) for p in (HERE/"Coverage").glob("*.py")})
        pins = stage(root,built,backend,alternate_tiles=alternate_tiles,paired_tiles=paired_tiles)
        manifest = root/"edge-inputs.json"
        write(manifest,pins)
        result["inputs"] = sha(manifest)
        verify(root,built,pins)
        if paired_tiles:
            result["reference"] = paired_reference(root,backend,controls)
        with tiles(1 if paired_tiles else None):
            for i,seed in enumerate(SEEDS[:1] if pilot else SEEDS):
                quality_rows.append(quality(root,backend,seed,i,controls,evidence))
            verify(root,built,pins)
            result["delta"] = {}
            for sweep in (False,True):
                result["delta"]["sweep" if sweep else "static"] = benchmark(root,backend,timing,sweep)
        verify(root,built,pins)
        check(sha(manifest)==result["inputs"] and all(sha(ROOT/name)==value for name,value in tools.items()),
              "Changed edge manifest or tools")
        for item in (*evidence,*timing):
            if paired_tiles:
                check("coverage.csv" in item["files"],"Missing simultaneous coverage evidence")
                item["tilePolicy"] = 1
            check(all(sha(root/item["directory"]/k)==v for k,v in item["files"].items()), "Changed measurement evidence")
        if paired_tiles:
            ref = result["reference"]
            check(all(sha(root/ref["directory"]/k)==v for k,v in ref["files"].items()),"Changed full-tile reference")
            result["coverageProof"] = verify_coverage.audit(root,result,ref)
            check(result["coverageProof"]["passed"],"Per-phase coverage does not reproduce the same-shader control")
        if alternate_tiles:
            import interleave
            result["phaseProof"] = interleave.audit(root,result)
        result["visual"] = all(all(row["gates"].values()) for row in quality_rows)
        result["fast"] = {w:all(r["fps"]>=60 and r["presentP95"]<=1000/60 for r in timing
                               if r["arm"]=="edge" and r["workload"]==w) for w in ("static","sweep")}
        result["qualified"] = not pilot and result["visual"] and all(result["fast"].values()) and all(
            r["phases"]["coldCommitIntervals"]["p95Ms"]<=1000/60 and
            all(t["present"]["p95Ms"]<=1000/60 for t in r["phases"]["measured"].values())
            for r in timing if r["arm"]=="edge")
        result["status"] = "pilot-measured" if pilot else "measured"
        print(result["status"],"visual",result["visual"],"fast",result["fast"],flush=True)
    except Exception as error:
        result["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        write(root/"result.json",result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    parser.add_argument("--pilot",action="store_true")
    parser.add_argument("--alternate-tiles",action="store_true")
    parser.add_argument("--paired-tiles",action="store_true")
    main(**vars(parser.parse_args()))

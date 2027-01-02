"""Test independent environment continuation budgets on a paired 2K point-light sweep."""
import argparse
from collections import Counter, defaultdict
from contextlib import contextmanager
import os
from pathlib import Path
import re
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
EDGE = HERE.parent/"EdgeBudget"
previous_path = sys.path.copy()
try:
    sys.path[:0] = [str(EDGE),str(HERE.parent)]
    import compare_edges as edge
    from compare_edges import MODES, SEEDS, THRESHOLDS, base, captured, check, delta, detail_pass, read, sha, static_detail, write
finally:
    sys.path[:] = previous_path
check(Path(edge.__file__).resolve() == EDGE/"compare_edges.py","Unexpected edge comparison module")

ARMS = ("fixed","coupled","split")
PREFIX_ARMS = (*ARMS,"prefix")
PREFIX = "frame enabled prefixDirections prefixContributors".split()
PREFIX_SWITCH = "RENDERVERSE_PREFIX_REUSE"
PLAN = "frame split before nEnv after".split()
RAYS = "frame nominalEnv directionsEnv edgeExtraEnv pointOnlyDirections terminated".split()
TOLERANCE = THRESHOLDS["counterRelativeTolerance"]
SEPARATED = {"both":0,"moved":0,"jump":1,"sweep":56,"settle":56,"timing":103}


def point_policy(arm):
    check(arm in PREFIX_ARMS,"Unknown split-budget mode")
    return "fixed" if arm == "fixed" else "adaptive"


@contextmanager
def policy(arm,sweep=False):
    switches = {"RENDERVERSE_SPLIT_BUDGET":str(int(arm in ("split","prefix"))),
                PREFIX_SWITCH:str(int(arm=="prefix"))}
    old = {k:os.environ.get(k) for k in switches}
    with base.policy(point_policy(arm),sweep) as env:
        try:
            os.environ.update(switches)
            yield {**env,**switches}
        finally:
            for key,value in old.items():
                if value is None:
                    os.environ.pop(key,None)
                else:
                    os.environ[key] = value


def index(rows,columns):
    result = {}
    for row in rows:
        seq = row["frame"]
        check(row.keys()==set(columns) and type(seq) is int and 0<seq<2**64 and seq not in result and
              all(type(row[k]) is int and 0<=row[k]<2**32 for k in columns[1:]),"Invalid or duplicate budget row")
        result[seq] = row
    return result


def validate_plan(presents,plans,split):
    lookup = index(plans,PLAN)
    check(presents and len(lookup)==len(presents),"Missing environment Present plan")
    previous = None
    mass = 0
    for p in presents:
        seq = p["frame"]
        check(seq in lookup and (not previous or seq>previous["frame"]),"Missing or unordered Present")
        plan = lookup[seq]
        valid = (previous and p["environment"] and seq==previous["frame"]+1 and
                 p["tick"]==previous["tick"]+1 and p["seed"]==previous["seed"])
        before = mass if valid else 0
        n = (1 if before>=256 else 4) if split else p["n"]
        mass = min(1024,before+n)
        check(n in (1,4) and n<=p["n"] and
              (plan["split"],plan["before"],plan["nEnv"],plan["after"]) == (int(split),before,n,mass),
              f"Environment history or budget mismatch at frame {seq}")
        previous = p
    return lookup


def join(presents,plans,point_rows,environment_rows,selected,arm,mode,prefix_rows=None):
    split = arm in ("split","prefix")
    planned = validate_plan(presents,plans,split)
    point = index(point_rows,edge.COLUMNS)
    environment = index(environment_rows,RAYS)
    check(arm!="prefix" or prefix_rows is not None,"Missing prefix evidence")
    if prefix_rows is not None:
        prefix = index(prefix_rows,PREFIX)
        check(prefix.keys()==environment.keys(),"Prefix and environment completions differ")
    check(point.keys() == environment.keys() and point.keys() <= planned.keys(),
          "Point and environment completions are unpaired")
    for seq,r in point.items():
        e = environment[seq]
        n,extra = e["nominalEnv"],e["edgeExtraEnv"]
        separate = n < r["nominal"]
        if prefix_rows is not None:
            proof = prefix[seq]
            directions = r["directions"] if separate and arm=="prefix" else 0
            check(proof["enabled"] == int(arm=="prefix") and proof["prefixDirections"] == directions and
                  proof["prefixContributors"] <= min(directions,e["pointOnlyDirections"]),
                  f"Invalid prefix accounting at frame {seq}")
        check(n == planned[seq]["nEnv"] and n<=r["nominal"] and
              (extra==0 if n==4 else 0<extra<r["receivers"]) and
              e["directionsEnv"] == n*r["receivers"]+extra and
              e["pointOnlyDirections"] == r["directions"]-e["directionsEnv"] and
              0<=e["terminated"]<=e["pointOnlyDirections"] and
              ((e["terminated"]>0 and e["pointOnlyDirections"]>0) if separate else
               (e["pointOnlyDirections"]==0 and extra==r["edges"])),
              f"Unbound edge extras, primary directions or continuation counts at frame {seq}")
    check(selected and all(p["frame"] in point for p in selected) and
          planned[selected[0]["frame"]]["before"]==0,"Incomplete epoch or carried pre-roll mass")
    rows = []
    moved = False
    for p in selected:
        seq = p["frame"]
        moved |= bool(p["motion"])
        phase = ("moving" if p["motion"] else "stable" if p["before"]>=256 else
                 "recovering" if moved else "cold")
        rows.append(dict(point[seq],**{k:v for k,v in environment[seq].items() if k!="frame"},
                         tick=p["tick"],seed=p["seed"],phase=phase,motion=p["motion"],
                         environmentBefore=planned[seq]["before"],environmentAfter=planned[seq]["after"]))
        if prefix_rows is not None:
            rows[-1].update(prefix[seq])
    actual = sum(r["nominalEnv"] < r["nominal"] for r in rows)
    check(actual == (SEPARATED[mode] if split else 0), f"Wrong number of split frames in {mode}: {actual}")
    return rows


def summarize(rows):
    totals = {k:sum(r[k] for r in rows) for k in ("receivers","directions","edges","directionsEnv",
              "edgeExtraEnv","pointOnlyDirections","terminated","rays","hits","visible")}
    if "prefixDirections" in rows[0]:
        totals.update({k:sum(r[k] for r in rows) for k in PREFIX[2:]})
    return dict(frames=len(rows),totals=totals,
                environmentHistogram=dict(Counter(r["nominalEnv"] for r in rows)),
                pointHistogram=dict(Counter(r["nominal"] for r in rows)),
                separatedFrames=sum(r["nominalEnv"]<r["nominal"] for r in rows),
                meanPointDirectionsPerReceiver=totals["directions"]/totals["receivers"],
                meanEnvDirectionsPerReceiver=totals["directionsEnv"]/totals["receivers"])


def audit(root,item,arm,env,mode,last,seed,prefix=False):
    loc = root/item["directory"]
    timing = mode=="timing"
    moves = range(101,141) if timing else base.MOVES.get(mode,[])
    selected = base.trajectory(root,item,point_policy(arm),env,last,base.FRAMES+60 if timing else 120,seed,moves)
    if timing:
        series = read(loc/"frames.json")["rows"]
        item["phases"] = base.phases(selected,series)
        check(all(row["tick"] == p["tick"]+1 and row["sourceFrameSequence"]==p["frame"] and
                  row["submission"] == dict(directOpaqueDraws=row["work"]["opaqueDraws"],selectedTier="Direct",
                      executedTier="Direct",indirectOpaqueBatches=0,indirectSourcePackets=0,tierFallbackReason="None")
                  for row,p in zip(series,selected[60:],strict=True)), "Timing frame or submission changed")
    edge.audit(root,item,selected,timing)
    item["arm"] = arm
    check(item["edgeBudget"]["missingTailFrames"] == 0, "Expected complete point-light readback")
    check(not (loc/"coverage.csv").exists(), "Unexpected interleaved coverage path")

    def load(name,columns):
        path = loc/name
        digest = sha(path)
        check(item["files"].get(name,digest)==digest, "Changed "+name)
        item["files"][name] = digest
        with path.open("r",encoding="ascii",newline="") as stream:
            return edge.decode(stream,columns)

    prefix_rows = load("prefix.csv",PREFIX) if prefix or (loc/"prefix.csv").is_file() else None
    rows = join(load("present.csv",edge.PRESENT),load("env-plan.csv",PLAN),load("edge.csv",edge.COLUMNS),
                load("env-rays.csv",RAYS),selected,arm,mode,prefix_rows)
    groups = defaultdict(list)
    for r in rows[60:] if timing else rows:
        groups[r["phase"]].append(r)
    item["environmentBudget"] = dict(epoch=summarize(rows),endpoint=rows[-1],
                                     phases={k:summarize(v) for k,v in groups.items()})
    if timing:
        item["environmentBudget"]["warmup"] = summarize(rows[:60])
    return rows


def drift(values):
    check(values and all(a>=0 and b>=0 for a,b in values),"Invalid paired work")
    diffs = [b-a for a,b in values]
    maximum = max(abs(b-a)/max(1,a) for a,b in values)
    return dict(changedFrames=sum(v!=0 for v in diffs),maxAbsolute=max(map(abs,diffs)),maxRelative=maximum,
                exact=not any(diffs),withinTolerance=maximum<=TOLERANCE,totalDelta=sum(diffs))


def paired(coupled,split,left,right):
    check(coupled and len(coupled)==len(split),"Missing comparison ticks")
    phases = defaultdict(list)
    delta = []
    for a,b in zip(coupled,split,strict=True):
        check(all(a[k]==b[k] for k in ("tick","seed","nominal","phase","motion")) and
              a["nominalEnv"]==a["nominal"],"Point-light schedule changed")
        different = b["nominalEnv"]<b["nominal"]
        saved = a["rays"]-b["rays"]
        if different:
            check(b["terminated"]>0 and saved>0, f"No continuation savings at simulation tick {b['tick']}")
        phases[b["phase"]].append((a,b))
        delta.append(dict(tick=b["tick"],coupledFrame=a["frame"],splitFrame=b["frame"],raysSaved=saved,
                          coupledRays=a["rays"],splitRays=b["rays"],visibleDelta=b["visible"]-a["visible"],
                          pointDirectionsDelta=b["directions"]-a["directions"],terminated=b["terminated"]))
    same = [(a,b) for a,b in zip(coupled,split) if b["nominal"]==b["nominalEnv"]]
    metrics = {k:drift([(a[k],b[k]) for a,b in zip(coupled,split)])
               for k in ("receivers","directions","edges","visible","truncated")}
    metrics["endpointEmitted"] = drift([(left["emitted"],right["emitted"])])
    for k in ("rays","hits","directionsEnv","edgeExtraEnv"):
        metrics["sameBudget_"+k] = drift([(a[k],b[k]) for a,b in same])
    check(all(m["withinTolerance"] for m in metrics.values()), f"Matched workload drift: {metrics}")
    by_phase = {name:dict(frames=len(pairs),raysSaved=sum(a["rays"]-b["rays"] for a,b in pairs),
                          terminated=sum(b["terminated"] for a,b in pairs))
                for name,pairs in phases.items()}
    return dict(frames=len(delta),raysSaved=sum(d["raysSaved"] for d in delta),perTick=delta,phases=by_phase,
                comparisons=metrics,exact=all(m["exact"] for m in metrics.values()))


def prefix_pair(left,right,a,b):
    check(left and len(left)==len(right),"Unpaired prefix timeline")
    keys = ("receivers","directions","edges","directionsEnv","edgeExtraEnv","pointOnlyDirections",
            "terminated","rays","hits","visible","truncated")
    phases = defaultdict(list)
    ticks = []
    for x,y in zip(left,right,strict=True):
        check(x["enabled"]==0 and y["enabled"]==1 and
              all(x[k]==y[k] for k in ("seed","tick","nominal","nominalEnv","phase","motion",
                                        "environmentBefore","environmentAfter")),"Changed prefix schedule")
        phases[x["phase"]].append((x,y))
        ticks.append(dict(tick=x["tick"],splitFrame=x["frame"],prefixFrame=y["frame"],
                          prefixDirections=y["prefixDirections"],prefixContributors=y["prefixContributors"],
                          splitRays=x["rays"],prefixRays=y["rays"],delta={k:y[k]-x[k] for k in keys}))
    metrics = {k:drift([(x[k],y[k]) for x,y in zip(left,right,strict=True)]) for k in keys}
    metrics["endpointEmitted"] = drift([(a["emitted"],b["emitted"])])
    check(all(m["withinTolerance"] for m in metrics.values()),f"Prefix transport work changed: {metrics}")
    by_phase = {name:dict(frames=len(group),raysSaved=sum(x["rays"]-y["rays"] for x,y in group),
                          prefixDirections=sum(y["prefixDirections"] for _,y in group),
                          prefixContributors=sum(y["prefixContributors"] for _,y in group))
                for name,group in phases.items()}
    return dict(frames=len(ticks),comparisons=metrics,perTick=ticks,phases=by_phase,
                exact=all(m["exact"] for m in metrics.values()),raysSaved=-metrics["rays"]["totalDelta"])


def quality(root,backend,seed,order,controls,evidence,prefix=False):
    arms = PREFIX_ARMS if prefix else ARMS
    images,items,logs = {},{},{}
    for arm in arms[order:]+arms[:order]:
        images[arm],items[arm],logs[arm] = {},{},{}
        for mode in MODES:
            with policy(arm) as env:
                record,image = captured(root,arm,seed,mode,mode,controls,evidence,layers=True,backend=backend,
                                        samples=4,shared=True)
            item = evidence[-1]
            logs[arm][mode] = audit(root,item,arm,env,mode,record["frame"],seed,prefix)
            images[arm][mode],items[arm][mode] = image,item
    fixed = images["fixed"]
    reference = fixed["moved"]
    mask = np.abs(fixed["both"][:,2].astype(np.int16)-reference[:,2]) >= THRESHOLDS["changedBlueThreshold8Bit"]
    check(mask.any() and not mask.all(),"Missing common light-change region")

    def scores(arm,target):
        return {m:dict(full=delta(x,target),changed=delta(x[mask],target[mask]),rest=delta(x[~mask],target[~mask]))
                for m,x in images[arm].items()}

    common = {arm:scores(arm,reference) for arm in arms}
    own = {arm:scores(arm,images[arm]["moved"]) for arm in arms[1:]}
    comparisons,work,prefix_work,pixels = {},{},{},{}
    for mode in MODES:
        first,a,b = (items[arm][mode] for arm in ARMS)
        check(first["sceneRevision"]==a["sceneRevision"]==b["sceneRevision"] and
              first["lights"]==a["lights"]==b["lights"]==2,"Changed point-light fixture")
        full,left,right = (x["edgeBudget"]["endpoint"] for x in (first,a,b))
        work[mode] = paired(logs["coupled"][mode],logs["split"][mode],left,right)
        work[mode]["fixedToCoupled"] = edge.contrast(full,left)
        work[mode]["fixedToSplitEndpoint"] = {k:dict(fixed=full[k],split=right[k],ratio=right[k]/full[k])
                                               for k in ("directions","rays","hits","visible","emitted")}
        comparisons[mode] = delta(images["split"][mode],images["coupled"][mode])
        if prefix:
            candidate = items["prefix"][mode]
            check(candidate["sceneRevision"]==b["sceneRevision"] and candidate["lights"]==2,
                  "Prefix fixture changed")
            prefix_work[mode] = prefix_pair(logs["split"][mode],logs["prefix"][mode],right,
                                            candidate["edgeBudget"]["endpoint"])
            pixels[mode] = static_detail(images["split"][mode],images["prefix"][mode])
    detail = {arm:{m:static_detail(fixed[m],images[arm][m]) for m in MODES} for arm in arms[1:]}
    sweep = {arm:static_detail(reference,images[arm]["sweep"]) for arm in arms}

    def blue(arm,mode,region="full"):
        return common[arm][mode][region]["mae"][2]

    gates = {}
    for arm in arms[1:]:
        early,late = blue(arm,"sweep"),blue(arm,"settle")
        gates[arm] = dict(static=all(detail_pass(detail[arm][m]) for m in ("both","moved")),
                          early=early < min(blue("fixed","both"),blue(arm,"both")),
                          immediate=blue(arm,"jump","changed") < blue(arm,"both","changed"),
                          late=late < early and late <= blue("fixed","settle")+THRESHOLDS["lateBlueMaeSlack8Bit"],
                          transientDetail=sweep[arm]["highContrastLumaMae"] <=
                              sweep["fixed"]["highContrastLumaMae"]+THRESHOLDS["highContrastMaeSlack8Bit"])
    if prefix:
        gates["prefix"]["inactiveExact"] = all(
            np.array_equal(images["prefix"][m],images["split"][m]) for m in ("both","moved"))
        gates["prefix"]["recoveredSignal"] = all(
            any(r["prefixContributors"] > 0 for r in logs["prefix"][m]) for m in ("jump","sweep","settle"))
    print(seed,"split visual gates",gates,flush=True)
    result = dict(seed=seed,changedPixels=int(mask.sum()),scores=common,vsOwnMoved=own,vsFixed=detail,
                  sweepDetail=sweep,gates=gates,work=work,splitVsCoupled=comparisons)
    if prefix:
        result.update(prefixVsSplit=pixels,prefixWork=prefix_work)
    return result


def timing_pair(a,b,first,second,prefix=False):
    check((a["arm"],b["arm"]) == (("split","prefix") if prefix else ("coupled","split")),"Unpaired timing arms")
    compare = prefix_pair if prefix else paired
    accounting = compare(first,second,a["edgeBudget"]["endpoint"],b["edgeBudget"]["endpoint"])
    phase_delta = {}
    for name in ("cold","stable","moving","recovering"):
        before,after = (item["phases"]["measured"][name] for item in (a,b))
        check(before["gpu"]["count"]==after["gpu"]["count"]==accounting["phases"][name]["frames"],
              "Changed timing phase length")
        phase_delta[name] = {k:{metric:after[k][metric]-before[k][metric] for metric in ("meanMs","p95Ms")}
                             for k in ("gpu","present")}
    return dict({a["arm"]:a["directory"],b["arm"]:b["directory"]},transport=accounting,phaseDelta=phase_delta,
                overallDelta={k:b[k]-a[k] for k in ("meanGpuMs","gpuP95","fps","presentP95","peakLocalBytes")},
                coldCommitP95DeltaMs=b["phases"]["coldCommitIntervals"]["p95Ms"]-
                                     a["phases"]["coldCommitIntervals"]["p95Ms"])


def benchmark(root,backend,timing,prefix=False):
    logs = []
    pair = ("split","prefix") if prefix else ("coupled","split")
    for i,arm in enumerate((*pair,*pair[::-1])):
        folder = root/f"time-sweep-{i}-{arm}"
        with policy(arm,True) as env:
            item,work = base.run(root/"baseline",folder,backend=backend,lights=True,layers=True,samples=4)
        item.update(mode=arm,directory=folder.name,workload="sweep")
        timing.append(item)
        series = read(folder/"frames.json")["rows"]
        runtime = read(folder/"sample.json")["runtimeComposition"]
        check(runtime["qualifiedCookedShaderProvider"] and not runtime["sourceShaderFallbackEnabled"] and
              Path(runtime["cookedShaderRoot"]) == root/"baseline/Shaders","Timing package changed")
        logs.append(audit(root,item,arm,env,"timing",series[-1]["sourceFrameSequence"],2603,prefix))
        if i==0:
            baseline = work
        check(item["controls"] == timing[0]["controls"] and item["adapter"] == timing[0]["adapter"] and
              all(a[k]==b[k] for a,b in zip(work,baseline,strict=True) for k in base.PERF_FIELDS),
              "Changed timing workload, device or configuration")
        item["memoryWorkDifferences"] = {k:sum(a[k]!=b[k] for a,b in zip(work,baseline,strict=True))
                                         for k in ("gpuSceneAllocationBytes","gpuSceneUploadBytes")}
    return [timing_pair(timing[i],timing[j],logs[i][60:],logs[j][60:],prefix) for i,j in ((0,1),(3,2))]


def main(tag,host,backend,prefix=False):
    from package_split import ROOT, HOME, stage, verify

    check(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and tag!=host and
          all(re.fullmatch("[a-z][a-z0-9-]{0,28}",s) for s in (tag,host)),"Expected isolated G3 tags")
    root,built = HOME/tag,HOME/host
    root.mkdir()
    tools = {str(p.relative_to(ROOT)):sha(p) for directory in (HERE,EDGE,edge.ADAPTIVE,HERE.parent)
             for p in directory.glob("*.py")}
    controls,quality_rows,timing,evidence = {},[],[],[]
    arms = PREFIX_ARMS if prefix else ARMS
    timed = arms[-2:]
    result = dict(schema="RVX.G3.SplitBudget.v1",backend=backend,host=host,status="invalid",qualified=False,
                  thresholds=THRESHOLDS,tools=tools,controls=controls,quality=quality_rows,timing=timing,
                  evidence=evidence,framesPerTimingRun=base.FRAMES,edgeColumns=edge.COLUMNS,
                  environmentPlanColumns=PLAN,environmentRayColumns=RAYS,
                  timingScope="Moving light, 60 warmup and 180 measured intervals. Cold commit timing uses CPU timestamps.",
                  workScope="Primary directions and point visibility per frame. Emitted light samples only at native endpoints.",
                  qualityScope="Common fixed moved endpoint and ROI. Independent within-arm moved comparisons.")
    if prefix:
        result.update(prefix=True,prefixColumns=PREFIX,comparison="Same host and shaders. Timing deltas are prefix minus split.",
                      prefixContributors="Point-only directions with strictly positive recovered prefix radiance.")
    try:
        pins = stage(root,built,backend)
        path = root/"split-inputs.json"
        write(path,pins)
        result["inputs"] = sha(path)
        verify(root,built,pins)
        for i,seed in enumerate(SEEDS):
            quality_rows.append(quality(root,backend,seed,i%len(arms),controls,evidence,prefix))
        verify(root,built,pins)
        result["pairs"] = benchmark(root,backend,timing,prefix)
        verify(root,built,pins)
        check(sha(path)==result["inputs"] and all(sha(ROOT/k)==v for k,v in tools.items()),"Changed tools or package")
        for item in (*evidence,*timing):
            check(all(sha(root/item["directory"]/name)==v for name,v in item["files"].items()),"Output evidence drift")
        result["visual"] = {a:all(all(r["gates"][a].values()) for r in quality_rows) for a in arms[1:]}
        result["fast"] = {a:all(r["fps"]>=60 and r["presentP95"]<=1000/60 for r in timing if r["arm"]==a)
                          for a in timed}
        result["phaseBudget"] = {a:all(r["phases"]["coldCommitIntervals"]["p95Ms"]<=1000/60 and
                                      all(t["present"]["p95Ms"]<=1000/60 for t in r["phases"]["measured"].values())
                                      for r in timing if r["arm"]==a) for a in timed}
        result["matchedWorkExact"] = (all(x["exact"] for r in quality_rows for x in r["work"].values()) and
                                      all(x["transport"]["exact"] for x in result["pairs"]))
        if prefix:
            result["prefixWorkExact"] = (all(x["exact"] for r in quality_rows for x in r["prefixWork"].values()) and
                                         all(x["transport"]["exact"] for x in result["pairs"]))
            result["matchedWorkExact"] &= result["prefixWorkExact"]
        result["qualified"] = all(result[key][arms[-1]] for key in ("visual","fast","phaseBudget"))
        result["status"] = "measured"
        print(result["status"],"visual",result["visual"],"fast",result["fast"],"qualified",result["qualified"],flush=True)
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
    parser.add_argument("--prefix",action="store_true")
    main(**vars(parser.parse_args()))

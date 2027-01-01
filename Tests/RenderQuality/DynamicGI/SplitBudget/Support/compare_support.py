"""Compare split transport, a fully traced support witness, and finite-light ray culling."""
import argparse
from collections import defaultdict
from contextlib import contextmanager
import os
from pathlib import Path
import re
import sys

HERE = Path(__file__).resolve().parent
previous_path = sys.path.copy()
try:
    sys.path.insert(0,str(HERE.parent))
    import compare_split as split
    from compare_split import MODES, SEEDS, base, captured, check, delta, edge, read, sha, write
finally:
    sys.path[:] = previous_path
check(Path(split.__file__).resolve()==HERE.parent/"compare_split.py","Unbound split comparison helper")

ARMS = ("control","witness","cull")
SWITCH = "RENDERVERSE_RAY_SUPPORT"
SUPPORT = "frame mode candidates skipped witnessRays witnessHits witnessTerminated violations".split()
SAME_WORK = ("receivers","directions","edges","directionsEnv","edgeExtraEnv","pointOnlyDirections",
             "visible","truncated")
EFFECTS = {"rays":"witnessRays","hits":"witnessHits","terminated":"witnessTerminated"}
SCHEDULE = ("tick","seed","nominal","nominalEnv","environmentBefore","environmentAfter","phase","motion")


@contextmanager
def policy(arm,timing=False):
    check(arm in ARMS,"Unknown support mode")
    old = os.environ.get(SWITCH)
    with split.policy("split",timing) as env:
        try:
            os.environ[SWITCH] = str(ARMS.index(arm))
            yield {**env,SWITCH:os.environ[SWITCH]}
        finally:
            if old is None:
                os.environ.pop(SWITCH,None)
            else:
                os.environ[SWITCH] = old


def bind(arm,mode,presents,plans,point,environment,prefix,support,selected):
    """Audit scheduled and actually traced directions separately, without editing any receipt."""
    check(arm in ARMS,"Unknown support mode")
    edge.validate(presents,True)
    by_frame = {p["frame"]:p for p in presents}
    table = split.index(support,SUPPORT)
    hardware = split.index(point,edge.COLUMNS)
    env = split.index(environment,split.RAYS)
    check(table.keys()==env.keys()==hardware.keys() and table and selected and
          max(table)==selected[-1]["frame"] and all(by_frame.get(p["frame"])==p for p in selected),
          "Unpaired completed support data")
    rows = split.join(presents,plans,point,environment,selected,"split",mode,prefix)
    for seq,r in hardware.items():
        n,receivers,extra = r["nominal"],r["receivers"],r["edges"]
        check(n==by_frame[seq]["n"] and receivers<=2560*1440 and
              ((n==4 and extra==0) or (n==1 and 0<extra<receivers)) and
              r["directions"]==n*receivers+extra, f"Wrong point-light budget at frame {seq}")
        proof = table[seq]
        candidates,skipped = proof["candidates"],proof["skipped"]
        remaining = env[seq]["pointOnlyDirections"]
        check(proof["mode"]==ARMS.index(arm) and proof["violations"]==0 and
              candidates<=remaining and (arm!="control" or candidates==0) and
              skipped==(candidates if arm=="cull" else 0), f"Unsafe or foreign support evidence at frame {seq}")
        rays,hits,terminated = (proof[k] for k in EFFECTS.values())
        if arm=="witness" and candidates:
            check(candidates<=rays<=r["rays"] and rays+terminated<=32*candidates and hits<=min(rays,r["hits"]) and
                  rays-hits+terminated<=candidates and
                  terminated<=min(hits,candidates,env[seq]["terminated"]),
                  f"Impossible candidate transport at frame {seq}")
        else:
            check(rays==hits==terminated==0, f"Unrequested witness work at frame {seq}")
        # The nominal primary count includes skipped rays. A traced direction
        # may traverse several transmission segments or spawn shadow rays.
        check(r["truncated"]==0 and r["rays"]>=max(r["directions"]-skipped,r["hits"],r["visible"])
              and env[seq]["terminated"]<=remaining-skipped, f"Impossible native ray counts at frame {seq}")
    for row in rows:
        check(min(row["receivers"],row["visible"],row["hits"])>0, "Missing deterministic transport")
        row.update(table[row["frame"]])
    return rows


def summarize(rows):
    result = split.summarize(rows)
    result["totals"].update({k:sum(r[k] for r in rows) for k in SUPPORT[2:]})
    result["totals"]["tracedInitialDirections"] = result["totals"]["directions"]-result["totals"]["skipped"]
    return result


def audit(root,item,arm,env,mode,last,seed):
    folder = root/item["directory"]
    timing = mode=="timing"
    moves = range(101,141) if timing else base.MOVES.get(mode,())
    selected = base.trajectory(root,item,"adaptive",env,last,base.FRAMES+60 if timing else 120,seed,moves)
    if timing:
        series = read(folder/"frames.json")["rows"]
        item["phases"] = base.phases(selected,series)
        check(all(row["tick"]==p["tick"]+1 and row["sourceFrameSequence"]==p["frame"] and
                  row["submission"]==dict(directOpaqueDraws=row["work"]["opaqueDraws"],selectedTier="Direct",
                     executedTier="Direct",indirectOpaqueBatches=0,indirectSourcePackets=0,tierFallbackReason="None")
                  for row,p in zip(series,selected[60:],strict=True)), "Timing frame or submission changed")
    check(not (folder/"coverage.csv").exists(),"Unexpected interleaved edge path")

    def load(name,columns):
        path = folder/name
        digest = sha(path)
        check(item["files"].get(name,digest)==digest,"Changed "+name)
        item["files"][name] = digest
        with path.open("r",encoding="ascii",newline="") as f:
            return edge.decode(f,columns)

    logs = bind(arm,mode,load("present.csv",edge.PRESENT),load("env-plan.csv",split.PLAN),
                load("edge.csv",edge.COLUMNS),load("env-rays.csv",split.RAYS),
                load("prefix.csv",split.PREFIX),
                load("support.csv",SUPPORT),selected)
    doc = read(folder/("sample.json" if timing else "report.json"))
    runtime = doc["runtimeComposition"]
    check(runtime["qualifiedCookedShaderProvider"] and not runtime["sourceShaderFallbackEnabled"] and
          Path(runtime["cookedShaderRoot"])==root/"baseline/Shaders" and
          bool(selected[-1]["point"])==doc["renderDiagnostics"]["diffuseGIHistorySampled"] and
          bool(selected[-1]["environment"])==doc["renderDiagnostics"]["diffuseGIEnvironmentHistorySampled"],
          "Unbound shader package or terminal history")
    endpoint = edge.endpoint(logs[-1],doc)
    grouped = defaultdict(list)
    for row in logs[60:] if timing else logs:
        grouped[row["phase"]].append(row)
    item.update(arm=arm,supportMode=ARMS.index(arm),endpoint=endpoint,epoch=summarize(logs),
                phaseWork={k:summarize(v) for k,v in grouped.items()})
    if timing:
        item.update(warmup=summarize(logs[:60]),measuredWork=summarize(logs[60:]))
    return logs


def compare_work(control,cull,endpoints,witness=None):
    """Only a fully traced witness can predict the actual debit on each hardware counter."""
    arms = {"control":control,"cull":cull}
    if witness is not None:
        arms["witness"] = witness
    check(control and set(arms)==set(endpoints) and all(len(group)==len(control) for group in arms.values()),
          "Incomplete paired timelines")
    comparisons = {}
    for name,group in arms.items():
        if name=="control":
            continue
        check(all(a[k]==b[k] for a,b in zip(control,group,strict=True) for k in SCHEDULE),
              "Changed deterministic sampling or motion")
        keys = (*SAME_WORK,*EFFECTS) if name=="witness" else SAME_WORK
        metrics = {k:split.drift([(a[k],b[k]) for a,b in zip(control,group)]) for k in keys}
        metrics["endpointEmitted"] = split.drift([(endpoints["control"]["emitted"],endpoints[name]["emitted"])])
        comparisons[name] = metrics
    mismatches,per_tick = [],[]
    for i,(full,cut) in enumerate(zip(control,cull,strict=True)):
        actual = {k:full[k]-cut[k] for k in EFFECTS}
        record = dict(tick=full["tick"],controlFrame=full["frame"],cullFrame=cut["frame"],
                      phase=full["phase"],skipped=cut["skipped"],hardwareSavings=actual,
                      controlRays=full["rays"],cullRays=cut["rays"],visibleDelta=cut["visible"]-full["visible"])
        if witness is not None:
            w = witness[i]
            expected = {k:w[metric] for k,metric in EFFECTS.items()}
            residual = {k:w[k]-cut[k]-expected[k] for k in EFFECTS}
            record.update(witnessFrame=w["frame"],candidates=w["candidates"],witnessDebit=expected,
                          witnessMinusCullResidual=residual)
            if w["candidates"]!=cut["skipped"] or any(residual.values()) or actual!=expected:
                mismatches.append(full["tick"])
        else:
            # No witness is recorded during timing. One culled path has
            # 1..32 segments and cannot end in both a miss and an early stop.
            n = cut["skipped"]
            rays,hits,terminated = (actual[k] for k in ("rays","hits","terminated"))
            if not (n<=rays and rays+terminated<=32*n and 0<=terminated<=hits<=rays and rays-hits+terminated<=n):
                mismatches.append(full["tick"])
        per_tick.append(record)
    exact = all(m["exact"] for group in comparisons.values() for m in group.values())
    tolerance = all(m["withinTolerance"] for group in comparisons.values() for m in group.values())
    active = sum(r["pointOnlyDirections"]>0 for r in control)
    skipped = sum(r["skipped"] for r in cull)
    saved = sum(r["hardwareSavings"]["rays"] for r in per_tick)
    reduced = all(r["skipped"]>0 and r["hardwareSavings"]["rays"]>=r["skipped"]
                  for r,x in zip(per_tick,control) if x["pointOnlyDirections"])
    return dict(frames=len(control),activeTicks=active,skippedDirections=skipped,hardwareRaysSaved=saved,
                rayReductionFraction=saved/sum(r["rays"] for r in control),savingsObserved=bool(active and reduced),
                sameWork=comparisons,withinTolerance=tolerance and not mismatches,
                matchedCountersExact=exact,witnessDebitExact=not mismatches if witness is not None else None,
                exact=exact and not mismatches,
                witnessed=witness is not None,debitMismatchTicks=mismatches,perTick=per_tick)


def quality(root,backend,seed,order,controls,evidence):
    images,receipts,traces = {},{},{}
    for arm in ARMS[order:]+ARMS[:order]:
        images[arm],receipts[arm],traces[arm] = {},{},{}
        for mode in MODES:
            with policy(arm) as env:
                record,image = captured(root,arm,seed,mode,mode,controls,evidence,layers=True,
                                        backend=backend,samples=4,shared=True)
            item = evidence[-1]
            traces[arm][mode] = audit(root,item,arm,env,mode,record["frame"],seed)
            images[arm][mode],receipts[arm][mode] = image,item
    results = {}
    for mode in MODES:
        records = {arm:receipts[arm][mode] for arm in ARMS}
        check(len({r["sceneRevision"] for r in records.values()})==1 and all(r["lights"]==2 for r in records.values()),
              "Changed lighting fixture")
        endpoints = {arm:r["endpoint"] for arm,r in records.items()}
        work = compare_work(traces["control"][mode],traces["cull"][mode],endpoints,traces["witness"][mode])
        pixels = {arm:delta(images[arm][mode],images["control"][mode]) for arm in ("witness","cull")}
        for arm,metrics in pixels.items():
            check((metrics["pixels"]==0)==(records[arm]["files"]["frame.ppm"]==records["control"]["files"]["frame.ppm"]),
                  "Image hash and pixel comparison disagree")
        results[mode] = dict(transport=work,vsControl=pixels,pixelsExact=all(x["pixels"]==0 for x in pixels.values()))
    print(seed,"matching support work and pixels",
          {k:(v["transport"]["exact"],v["pixelsExact"]) for k,v in results.items()},flush=True)
    return dict(seed=seed,modes=results)


def timing_pair(before,after,left,right):
    check((before["arm"],after["arm"])==("control","cull"),"Wrong timing comparison")
    endpoints = {r["arm"]:r["endpoint"] for r in (before,after)}
    work = compare_work(left[60:],right[60:],endpoints)
    phase_delta = {}
    for name in ("cold","stable","moving","recovering"):
        a,b = (r["phases"]["measured"][name] for r in (before,after))
        check(a["gpu"]["count"]==b["gpu"]["count"]==sum(r["phase"]==name for r in left[60:]),
              "Timing phase length mismatch")
        phase_delta[name] = {k:{field:b[k][field]-a[k][field] for field in ("meanMs","p95Ms")}
                             for k in ("gpu","present")}
    return dict(control=before["directory"],cull=after["directory"],transport=work,phaseDelta=phase_delta,
                overallDelta={k:after[k]-before[k] for k in ("meanGpuMs","gpuP95","fps","presentP95","peakLocalBytes")},
                coldCommitP95DeltaMs=after["phases"]["coldCommitIntervals"]["p95Ms"]-
                                     before["phases"]["coldCommitIntervals"]["p95Ms"])


def benchmark(root,backend,timing):
    traces = []
    for i,arm in enumerate(("control","cull","cull","control")):
        folder = root/f"time-sweep-{i}-{arm}"
        with policy(arm,True) as env:
            item,work = base.run(root/"baseline",folder,backend=backend,lights=True,layers=True,samples=4)
        item.update(mode=arm,directory=folder.name,workload="sweep")
        timing.append(item)
        last = read(folder/"frames.json")["rows"][-1]["sourceFrameSequence"]
        traces.append(audit(root,item,arm,env,"timing",last,2603))
        if not i:
            baseline = work
        check(item["adapter"]==timing[0]["adapter"] and item["controls"]==timing[0]["controls"] and
              all(a[k]==b[k] for a,b in zip(work,baseline,strict=True) for k in base.PERF_FIELDS),
              "Timing workload or device drift")
        item["memoryWorkDifferences"] = {k:sum(a[k]!=b[k] for a,b in zip(work,baseline,strict=True))
                                         for k in ("gpuSceneAllocationBytes","gpuSceneUploadBytes")}
    return [timing_pair(timing[i],timing[j],traces[i],traces[j]) for i,j in ((0,1),(3,2))]


def decisions(result):
    cases = [row["modes"][m] for row in result["quality"] for m in MODES]
    timings = result["timing"]
    pairs = result["pairs"]
    all_work = [r["transport"] for r in (*cases,*pairs)]
    result["pixelsExact"] = all(r["pixelsExact"] for r in cases)
    result["matchedCountersExact"] = all(w["matchedCountersExact"] for w in all_work)
    result["witnessDebitExact"] = all(r["transport"]["witnessDebitExact"] is True for r in cases)
    result["timingDebitPlausible"] = all(not p["transport"]["debitMismatchTicks"] for p in pairs)
    result["countsExact"] = result["matchedCountersExact"] and result["witnessDebitExact"]
    result["workWithinTolerance"] = all(r["withinTolerance"] for r in all_work)
    result["raySavings"] = all(w["savingsObserved"] if w["activeTicks"] else
                               w["skippedDirections"]==w["hardwareRaysSaved"]==0 for w in all_work)
    result["fasterBothOrders"] = all(p["overallDelta"]["meanGpuMs"]<0 and p["overallDelta"]["fps"]>0 for p in pairs)
    result["frameBudget"] = {arm:all(
        r["fps"]>=60 and r["presentP95"]<=1000/60 and r["phases"]["coldCommitIntervals"]["p95Ms"]<=1000/60
        and all(v["present"]["p95Ms"]<=1000/60 for v in r["phases"]["measured"].values())
        for r in timings if r["arm"]==arm) for arm in ("control","cull")}
    result["qualified"] = (result["pixelsExact"] and result["countsExact"] and result["timingDebitPlausible"] and
                           result["raySavings"] and
                           result["fasterBothOrders"] and result["frameBudget"]["cull"])


def main(tag,host,backend):
    from package_support import ROOT, HOME, stage, verify

    check(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and tag!=host and
          all(re.fullmatch("[a-z][a-z0-9-]{0,28}",s) for s in (tag,host)),"Expected fresh local tags")
    root,built = HOME/tag,HOME/host
    root.mkdir()
    tools = {str(p.relative_to(ROOT)):sha(p) for directory in (HERE,HERE.parent,split.EDGE,edge.ADAPTIVE,HERE.parents[1])
             for p in directory.glob("*.py")}
    controls,quality_rows,timing,evidence = {},[],[],[]
    result = dict(schema="RVX.G3.RaySupport.v1",backend=backend,host=host,status="invalid",qualified=False,
                  tools=tools,controls=controls,quality=quality_rows,timing=timing,evidence=evidence,
                  arms=ARMS,supportColumns=SUPPORT,framesPerTimingRun=base.FRAMES,counterTolerance=split.TOLERANCE,
                  scope="Split-budget control versus finite light support culling. History display in 8-bit codes.",
                  timingScope="Moving light. All 180 intervals after 60 warmup frames. Deltas are cull minus control.",
                  workScope="Skipped directions and hardware rays are separate. Emitted light counts are endpoint-only.")
    try:
        pins = stage(root,built,backend)
        path = root/"support-inputs.json"
        write(path,pins)
        result["inputs"] = sha(path)
        verify(root,built,pins)
        for i,seed in enumerate(SEEDS):
            quality_rows.append(quality(root,backend,seed,i%len(ARMS),controls,evidence))
        verify(root,built,pins)
        result["pairs"] = benchmark(root,backend,timing)
        verify(root,built,pins)
        check(sha(path)==result["inputs"] and all(sha(ROOT/k)==v for k,v in tools.items()),"Changed package or tools")
        for item in (*evidence,*timing):
            check(all(sha(root/item["directory"]/name)==v for name,v in item["files"].items()),"Evidence drift")
        decisions(result)
        result["status"] = "measured"
        print("Measured",backend,"exact counts",result["countsExact"],"exact pixels",result["pixelsExact"],
              "savings",result["raySavings"],"qualified",result["qualified"],flush=True)
    except Exception as error:
        result["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        write(root/"result.json",result)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--host",required=True)
    parser.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    main(**vars(parser.parse_args()))

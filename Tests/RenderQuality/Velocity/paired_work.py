"""Inspect matched C7 work strata, retaining gaps and order-specific population differences."""
import argparse
import math
from pathlib import Path
import re
import statistics

import velocity_run as run
from run_gorge import ROOT, digest, read, require, write


def groups(runs):
    n = len(runs[0])
    require(len(runs)==4 and n>0 and all(len(s)==n for s in runs), "Incomplete ABBA sequence")
    result = {"all":list(range(n)), "order1":[], "order2":[], "shared":[], "neighbors":[]}
    for index, frame in enumerate(zip(*runs,strict=True)):
        require(all(v["tick"]==index+run.FIRST_TICK for v in frame) and
                len({v["direct"] for v in frame})==1,"Different tick or scene work")
        for name,i in (("order1",0),("order2",2)):
            if frame[i]["memory"]==frame[i+1]["memory"]:
                result[name].append(index)
        if len({v["memory"] for v in frame})==1:
            result["shared"].append(index)
    shared = set(result["shared"])
    # Exclude boundaries. This is a sensitivity analysis, not a queue-latency model.
    result["neighbors"] = [i for i in result["shared"] if all(j in shared for j in range(i-2,i+3))]
    return result


def inspect(receipt,tag,arm,order):
    path = run.HOME/f"{tag}-{arm}-{order}"
    require(digest(path/"result.json")==receipt["runs"][path.name],"Mixed C7 receipt")
    proof,doc = run.read_result(path)
    program = receipt["programs"][arm]
    require(proof["kind"]=="bench" and proof["arm"]==f"pair-{tag}-"+("off" if arm=="before" else "on") and
            all(proof[k]==program[k] for k in ("imageSHA256","sourceDigest","sourceCommit")),
            "Mixed production programs")
    rows = []
    for a,b in zip(run.workload_rows(doc),doc["rows"],strict=True):
        t = (b["presentIntervalNs"]/1.e6,b["cpuNs"]["accepted"]/1.e6,
             b["cpuNs"]["graphBuild"]/1.e6,b["gpu"]["terminalCriticalPathMs"])
        require(all(math.isfinite(x) and x>0 for x in t),"Invalid timing field")
        rows.append(dict(tick=b["tick"],direct=tuple(a["work"][k] for k in run.DIRECT_WORK),
                         memory=tuple(a["work"][k] for k in run.GPU_SCENE_WORK),timing=t))
    return rows


def summary(a,b,ids):
    if not ids:
        return None
    result = {}
    for k,name in enumerate(("present","cpu","graph","gpu")):
        left,right = ([r[i]["timing"][k] for i in ids] for r in (a,b))
        def describe(values):
            return dict(meanMs=statistics.fmean(values),p95Ms=sorted(values)[math.ceil(.95*len(values))-1])
        result[name]=dict(before=describe(left),after=describe(right),
                          decreased=sum(y<x for x,y in zip(left,right,strict=True)))
    return result


def main(tag):
    require(ROOT==Path.cwd().resolve() and run.HOME.resolve()==run.HOME and
            re.fullmatch("[a-z][a-z0-9-]{0,11}",tag),"Unknown local tag")
    path = run.HOME/(tag+"-pair")/"audit.json"
    pin = digest(path)
    doc = read(path)
    require(doc["schema"]=="RVX.Velocity.Study.v1" and doc["verified"] and
            doc["programs"]["before"]["sourceDigest"]==doc["programs"]["after"]["sourceDigest"],
            "Unverified or mixed snapshot")
    runs = [inspect(doc,tag,arm,i) for i in (1,2) for arm in ("before","after")]
    selections = groups(runs)
    result = dict(schema="RVX.C7.Work.v1",audit=pin,programs=doc["programs"],source=digest(Path(__file__)),
                  workFields=[*run.DIRECT_WORK,*run.GPU_SCENE_WORK],groups={},
                  scope="Matched measured ticks, not a controlled change to GPUScene. No causal extrapolation.")
    for name,ids in selections.items():
        ticks = [i+run.FIRST_TICK for i in ids]
        orders = {}
        for order,i in ((1,0),(2,2)):
            if name in ("order1","order2") and name!="order"+str(order):
                continue
            orders[order] = summary(runs[i],runs[i+1],ids)
        result["groups"][name] = dict(count=len(ids),ticks=ticks,orders=orders)
        print(name,len(ids),[(k,round(o["present"]["before"]["meanMs"],4),
                              round(o["present"]["after"]["meanMs"],4))for k,o in orders.items() if o])
    require(digest(path)==pin, "Changed C7 audit")
    target = run.HOME/(tag+"-work")
    target.mkdir()
    write(target/"result.json",result)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(parser.parse_args().tag)

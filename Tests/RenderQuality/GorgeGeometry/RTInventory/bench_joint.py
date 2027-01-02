"""DX12 Gorge benchmark. Five conditions in forward and reverse order."""
import argparse
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "Scripts"))
from render_evidence import load_index

import re

import retention
from retention import (BUDGET, HOME, ROOT, combo, digest, gorge, inventory, live, read,
                       require, verify_pins, write)

ORDER = ("source-off","stream-off","source-retain","stream-retain","stream-cold")
PAIRS = (("source-off","stream-off"),("source-retain","stream-retain"),
         ("source-off","source-retain"),("stream-off","stream-retain"),
         ("stream-cold","stream-retain"))
WARM, COUNT = 60, 2049
TOTAL = WARM+COUNT
signature = live.query_rows.signature
GPU_SCENE = live.clusters.GPU_SCENE
FIELDS = set(live.profile.bench.WORK_COUNTERS)


def receipt(entries,name,pins):
    path = HOME/name/"result.json"
    entry, = [e for e in entries if e["verificationId"]==name]
    require(entry["result"]=="passed" and entry["exitCode"]==0 and ROOT/entry["artifact"]==path and
            path.resolve(strict=True)==path and digest(path)==entry["artifactSha256"], "Wrong receipt: "+name)
    pins[path] = entry["artifactSha256"]
    return read(path)


def optical(doc,joint,shared,commit):
    require(doc["passed"] is True and doc["pageBudget"]==BUDGET and
            doc["schema"]==("RVX.Gorge.JointLighting.v1" if joint else "RVX.Gorge.Retained.v1") and
            doc["sourceCommit" if joint else "commit"]==commit and
            all(doc["pins"][str(p)]==v for p,v in shared.items()),"Foreign optical control or input")
    runs = doc["runs"]
    if joint:
        require([(r["arm"],r["enabled"]) for r in runs]==[(a,e) for e in (False,True)
                for a in ("source","stream")] and [g["enabled"] for g in doc["geometry"]]==[False,True]
                and all(g["passed"] for g in doc["geometry"]), "Missing joint optical pair")
        checks = [g["exact"] for g in doc["geometry"]]
    else:
        require([r["tag"] for r in runs]==["cold","retain"] and all(r["enabled"] and r["arm"]=="stream"
                for r in runs) and runs[0]["retention"]["hits"]==0<runs[1]["retention"]["hits"] and
                all(r["geometryWorkExact"] for r in doc["frames"]), "Missing matched retention control")
        checks = [doc["exact"]]
    for rows in checks:
        require([r["tick"] for r in rows]==combo.TICKS and any(r["savedMainTriangles"]>0 for r in rows)
                and all(r["colorExact"] and r["velocityExact"] and r["csmExact"] and
                        r["drawIdentityExact"] and not any(r["pixelDifferences"].values()) for r in rows),
                "Missing exact optical evidence")


def setup(host,archive,proof,commit,result):
    location = HOME/archive/"v2/geometry.rvpages"
    companion = HOME/archive/"v1/geometry.rvvg"
    require(all(p.resolve(strict=True)==p for p in (location,companion,HOME/host)), "Redirected inputs")
    src,exe,shaders,pins = live.inputs(host,location,True,companion=companion,joint=True)
    src.budget = BUDGET
    for path in (Path(__file__),Path(combo.__file__),Path(retention.__file__),Path(combo.native.__file__)):
        path = path.resolve()
        pins.setdefault(path,digest(path))
    ledger = load_index(ROOT)
    plan = receipt(ledger["evidence"],"gorge-pack-run",pins)
    require(plan["schema"]==combo.native.ASSET_SCHEMA and plan["passed"],"Invalid packed source")
    shared = {p:v for p,v in pins.items() if p in (location,companion,live.STOCK,combo.native.PACK)
              or gorge.PACKAGE in p.parents or shaders in p.parents or p.suffix.lower()==".dll"}
    for name in ("joint-lighting",proof):
        old = receipt(ledger["evidence"],name,pins)
        optical(old,name=="joint-lighting",shared,commit)
        result["proofs"][name] = dict(schema=old["schema"],sha256=pins[HOME/name/"result.json"],
                                      windows=[r["tag"] for r in old["runs"]])
    verify_pins(pins)
    result.update(executable=str(exe),pins={str(p):v for p,v in pins.items()},sharedInputCount=len(shared))
    return src,exe,shaders,pins,location


def gi_snapshot(report,frames,first,last,enabled):
    d = report["renderDiagnostics"]
    seq = d["diffuseGIFrameSequence"]
    rays,hits = d["diffuseGIRays"],d["diffuseGIHits"]
    require(report["presentedFrameSequence"]==last and d["diffuseGIRequested"] is enabled and
            d["diffuseGICompleted"] is enabled and d["diffuseGIInvalidSamples"]==d["litReflectionRays"]==0
            and not d.get("pointLightsEnabled") and d["diffuseGIHistorySampled"] is enabled and
            d["diffuseGIHistoryCommitted"] is enabled and d["diffuseGIHistoryFrameSequence"]==seq,
            "Incorrect GI, light mode or history")
    if not enabled:
        require(seq==rays==hits==0,"Transport in disabled run")
        return dict(enabled=False,completedSamples=0)
    require(first<=seq<=last and frames[seq]["qualified"]==1 and frames[seq]["tick"]==seq-first+WARM and
            0<hits<=rays<=2560*1440*32,"GI readback missing or outside measured route")
    # Only one completed diagnostic is exposed, even if the journal spans the entire route.
    return dict(enabled=True,completedSamples=1,sequence=seq,completion=frames[seq]["completion"],
                tick=frames[seq]["tick"]+1,lagFrames=last-seq,rays=rays,hits=hits,
                historySampled=True,historyCommitted=True)


def packing(raw,frames,last,mode):
    if mode=="off":
        require(raw is None, "Unexpected disabled packing journal")
        return None
    require(raw is not None,"Missing packing journal")
    events = retention.totals(retention.checked_journal(raw),frames,last,mode,intervals=TOTAL)
    start = last-COUNT+1
    rows = [events["rows"][s] for s in range(start,last+1)]
    measured = dict(intervals=COUNT,hits=sum(r["hit"] for r in rows),
                    totalCopyBytes=sum(r["bytes"] for r in rows if not r["hit"]),
                    fullCopyBytes=sum(r["bytes"] for r in rows),
                    peakSetBytes=max(r["bytes"] for r in rows))
    require(mode=="cold" or 0<measured["hits"]<COUNT,"Retention did not exercise both paths while measured")
    return dict(allFrames={k:events[k] for k in ("intervals","hits","totalCopyBytes","fullCopyBytes","peakSetBytes")},
                measured=measured,populationSha256=signature(events["population"]),
                measuredRebuildTicks=[t for t in events["rebuildTicks"] if t>WARM])


def metrics(m):
    require(m["queueScope"]=="normal" and m["meanFps"]>0,"Not an ordinary benchmark")
    return dict(meanFps=m["meanFps"],presentMeanMs=m["presentReturnIntervalMs"]["mean"],
                presentP95Ms=m["presentReturnIntervalMs"]["p95"],gpuMeanMs=m["gpuTerminalCriticalPathMs"]["mean"],
                gpuP95Ms=m["gpuTerminalCriticalPathMs"]["p95"],cpuMeanMs=m["cpuAcceptedMs"]["mean"],
                cpuP95Ms=m["cpuAcceptedMs"]["p95"],peakObservedUsageBytes=m["deviceLocalMemory"]["peakObservedUsageBytes"])


def differences(left,right):
    require(len(left)==len(right)==COUNT,"Missing scene sample")
    return {k:sum(a[k]!=b[k] for a,b in zip(left,right,strict=True)) for k in sorted(FIELDS)}


def verify_run(runs,work):
    r,first = runs[-1],runs[0]
    i = len(runs)-1
    require(r["condition"]==(ORDER+ORDER[::-1])[i] and
            0<r["wallStartNs"]<r["wallEndNs"] and (not i or runs[-2]["wallEndNs"]<=r["wallStartNs"]),
            "Changed or overlapping trial order")
    require(r["fingerprint"]==first["fingerprint"] and r["routeHash"]==first["routeHash"] and
            r["measured"]["timestampFrequency"]==first["measured"]["timestampFrequency"],
            "Adapter, route or timestamp drift")
    r["workDifferencesFromFirst"] = diff = differences(work[0],work[i])
    r["gpuScene"] = dict(peakAllocationBytes=max(w["gpuSceneAllocationBytes"] for w in work[i]),
                         totalUploadBytes=sum(w["gpuSceneUploadBytes"] for w in work[i]))
    require(not any(diff[k] for k in FIELDS-GPU_SCENE),"Non-streamed workload drift")
    if r["packing"]:
        require(len({row["packing"]["populationSha256"] for row in runs if row["packing"]})==1,
                "Different packed geometry byte demand")


def paired(runs,work,shapes):
    require(len(runs)==len(work)==len(shapes)==10, "Incomplete forward/reverse benchmark")
    pairs = []
    for base in (0,5):
        lookup = {runs[i]["condition"]:i for i in range(base,base+5)}
        for left,right in PAIRS:
            i,j = lookup[left],lookup[right]
            a,b = runs[i],runs[j]
            data = live.clusters.compare_pair("forward" if base==0 else "reverse",a,b)
            diff = differences(work[i],work[j])
            changed = sum(x!=y for x,y in zip(shapes[i],shapes[j],strict=True))
            data.update(workDifferences=diff,submittedSliceDifferences=changed,
                        sameGpuSceneWork=not any(diff[k] for k in GPU_SCENE),
                        gpuSceneDelta={k:b["gpuScene"][k]-v for k,v in a["gpuScene"].items()},
                        streamDelta={k:b["measuredStream"][k]-a["measuredStream"][k] for k in
                                     ("readBytes","uploadedBytes","selectedDraws","activatedFrames")},
                        savedTriangleDelta=b["measuredStream"]["savedMainTriangles"]-
                                           a["measuredStream"]["savedMainTriangles"])
            if a["packing"] and b["packing"]:
                data["logicalPackCopyBytesDelta"] = (b["packing"]["measured"]["totalCopyBytes"]-
                                                     a["packing"]["measured"]["totalCopyBytes"])
            pairs.append(data)
    return pairs


def run(root,item,inputs,commit):
    src,exe,shaders,pins,location = inputs
    arm,mode = item["condition"].split("-")
    enabled = mode!="off"
    folder = root/item["tag"]
    settings,t0,t1 = live.launch(folder,exe,shaders,pins,commit,location,arm,0,BUDGET,
                                 packed=enabled,retention=mode if enabled else None)
    require(settings["RVX_GORGE_PACK"]==str(int(enabled)) and settings.get("RVX_GORGE_REUSE")==
            (mode if enabled else None) and settings["RVX_LIVE_MODE"]==arm and
            settings["RVX_LIVE_PAGE_BUDGET"]==str(BUDGET),"Wrong benchmark controls")
    upload = read(folder/"live.json")
    item.update(arm=arm,enabled=enabled,upload=upload,wallStartNs=t0,wallEndNs=t1)
    frames,draws = live.trace(live.numbers(folder/"frames.csv",live.FRAMES),
                             live.numbers(folder/"draws.csv",live.DRAWS),upload,src,arm)
    item["files"] = inventory(folder)
    require(not any(n.endswith((".ppm",".bin")) and n!="cameras.bin" or
                    n in ("queries.csv","velocity.csv","native.json","gpu-passes.json") for n in item["files"]),
            "Optical or special pass readback in benchmark")
    sample = read(folder/"sample.json")
    item["diagnostics"] = {k:v for k,v in sample["renderDiagnostics"].items()
                           if k.startswith("diffuseGI") or k in ("litReflectionRays","pointLightsEnabled")}
    work = live.timed(folder,settings,shaders,frames,draws,item,packed=enabled)
    item["metrics"] = metrics(item["measured"])
    first,last = item["sequences"]
    # Teardown may present extra frames after the assessment has stopped.
    require(last-first+1==COUNT and last==sample["presentedFrameSequence"],"Unexpected final submission")
    raw = (folder/"packing.txt").read_text(encoding="ascii") if "packing.txt" in item["files"] else None
    item["packing"] = packing(raw,frames,last,mode)
    item["gi"] = gi_snapshot(sample,frames,first,last,enabled)
    shapes = [signature(combo.work(item,dict(telemetry=frames[s],draws=list(draws[s].values()))))
              for s in range(first,last+1)]
    item["submittedSliceSha256"] = signature(shapes)
    item["upload"] = {k:v for k,v in upload.items() if k!="requests"}
    return work,shapes


def main(tag,host,archive,proof):
    names = (tag,host,archive,proof,"joint-lighting","gorge-pack-run")
    require(__debug__ and Path.cwd().resolve()==ROOT and HOME.resolve(strict=True)==HOME and
            len(set(names))==len(names) and all(re.fullmatch(gorge.NAME_PATTERN,n) for n in names),
            "Expected separate local input and output tags")
    root = HOME/tag
    root.mkdir()
    runs,work,shapes = [],[],[]
    result = dict(schema="RVX.Gorge.JointBenchmark.v1",passed=False,host=host,archive=archive,proofs={},
                  order=ORDER+ORDER[::-1],runs=runs,pairs=[],pageBudget=BUDGET,warmup=WARM,measuredIntervals=COUNT,
                  scope="Whole-frame benchmark. Packing records logical copies, not bus traffic. VRAM is sampled. "
                        "Only the reported GI snapshot has ray counts. Optical evidence uses separate hosts.")
    try:
        result["commit"] = commit = gorge.revision()
        inputs = setup(host,archive,proof,commit,result)
        for i,condition in enumerate(result["order"],1):
            item = dict(tag=f"{i:02d}-{condition}",condition=condition)
            runs.append(item)
            w,s = run(root,item,inputs,commit)
            work.append(w)
            shapes.append(s)
            verify_run(runs,work)
            path = root/(item["tag"]+".json")
            write(path,{k:item[k] for k in ("tag","condition","metrics","gi","measuredStream","packing","gpuScene",
                                            "sequences","workDifferencesFromFirst","routeHash","device")})
            item["summarySha256"] = digest(path)
            print(item["tag"],item["metrics"],flush=True)
        result["pairs"] = paired(runs,work,shapes)
        verify_pins(inputs[3])
        require(gorge.revision()==commit and all(inventory(root/r["tag"])==r["files"] and
                digest(root/(r["tag"]+".json"))==r["summarySha256"] for r in runs),"Changed timing evidence")
        result["passed"] = True
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        if runs and (root/runs[-1]["tag"]).is_dir():
            runs[-1].setdefault("files",inventory(root/runs[-1]["tag"]))
        raise
    finally:
        write(root/"result.json",result)
    print("Verified",root/"result.json",flush=True)
    return result


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    for flag in ("host","archive","proof"):
        parser.add_argument("--"+flag,required=True)
    main(**vars(parser.parse_args()))

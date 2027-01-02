"""Paired native-queue Present and separately instrumented graphics-only timings."""
import argparse
import math
import os
from pathlib import Path
import re
import shutil
import subprocess

import numpy as np

import capture
import evidence
import timing_host
from capture import (HOME, ROOT, PACKAGE, STOCK, SCENE, assets, cook, read, digest, finish, verify,
                     write_json, require, destination)

SCHEMA="RVX.Specular.Timing.v1"


def delta(a,b,bits):
    require(isinstance(bits,int) and 0<bits<=64 and min(a,b)>=0, "Invalid timestamp domain")
    return (b-a) % (1<<bits)


def audit_clock(row,stamp,frequency,bits):
    g=row["gpu"]
    require(stamp["frameSequence"]==row["sourceFrameSequence"] and
            stamp["completion"]==g["completionValue"] and stamp["simulationTick"]+1==row["tick"] and
            g["timestampFrequency"]==frequency>0 and g["timestampValidBits"]==bits,
            "Foreign pass time")
    parts=[g["startTimestamp"],*[stamp[k] for k in ("rayBegin","rayEnd","filterBegin","filterEnd")],g["endTimestamp"]]
    ticks=[delta(a,b,bits) for a,b in zip(parts,parts[1:])]
    require(sum(ticks)==g["elapsedTimestampTicks"] and ticks[1]>0 and ticks[3]>0 and
            math.isclose(ticks[1]*1000/frequency,stamp["rayMs"],abs_tol=1e-7) and
            math.isclose(ticks[3]*1000/frequency,stamp["filterMs"],abs_tol=1e-7),"Invalid GPU ordering")


def describe(values):
    v=np.asarray(values,dtype=np.float64)
    require(np.isfinite(v).all() and v.size and v.min()>0,"Invalid samples")
    return dict(mean=float(v.mean()),median=float(np.median(v)),p95=float(np.percentile(v,95)),
                p99=float(np.percentile(v,99)),peak=float(v.max()))


def execution_proof(log,settings,first,last,passes):
    reports = re.findall(r"RVX_COAT_EXECUTED ([0-9]+) ([0-9]+) ([0-9]+) ([0-9]+) ([01])(?:\r?$)",log,re.M)
    if passes or "RVX_COAT_MODE" not in settings:
        require(not reports, "Unexpected instrumented or stock marker")
        return None
    require(len(reports)==1,"Missing ordinary queue execution proof")
    key,start,end,count,ok=map(int,reports[0])
    expected=int(settings["RVX_COAT_MODE"]) | int(settings["RVX_COAT_SPP"])<<8 | int(settings["RVX_COAT_ADAPTIVE"])<<16
    require(ok and key==expected and 0<start<=first<=last<=end and count==end-start+1,
            "Incomplete, discontinuous or different policy execution")
    return dict(key=key,first=start,last=end,count=count)


def measure(folder,api,run_id,count,passes,tour):
    log=(folder/"host.log").read_text(encoding="utf8",errors="replace")
    require(re.findall(r"Selected GPU: ([^\r\n]+)",log)==[finish.compare.TARGET] and
            not re.search(r"\[(?:error|critical)\]|Present occluded",log,re.I),"Not a clean physical run")
    doc,series,assessment=[read(folder/name) for name in ("sample.json","frames.json","assessment.json")]
    fingerprint=assessment["metadata"]["fingerprint"]
    config=fingerprint["renderConfiguration"].split("|")
    require(not assessment["blocked"] and {"validation=off","fixed-time=1/60","deterministic-seed=2603",
            "view=hero"}<=set(config) and doc["pass"] and doc["requestedBackend"]==doc["backend"]==api and
            doc["sampleName"]==SCENE and doc["actualRenderPath"]=="direct" and not doc["fallbackReasons"] and
            doc["quality"]=="high" and doc["width"]==2560 and doc["height"]==1440 and
            not doc["runtimeComposition"]["sourceShaderFallbackEnabled"] and doc["assetLoaded"] and
            all(x["verified"] for x in doc["assets"]) and doc.get("showcaseTour",False)==tour and
            "RayTracedDiffuseGI" in doc["enabledFeatures"] and capture.finish.compare.MARKER in doc["enabledFeatures"] and
            "IncidentLitSelectedLobeReflections" not in doc["enabledFeatures"] and
            doc["validationRunId"]==series["runId"]==run_id,"Mismatched timed scene")
    require(not any((folder/f).exists() for f in ("frame.ppm","camera.bin","retrace.bin","age.bin")) and
            (folder/"coat-timing.json").exists()==passes,"Diagnostic readback in unexpected lane")
    rows=series["rows"]
    require(series["schema"]=="RVX.SampleBenchmarkFrameSeries" and series["schemaVersion"]==1 and
            series["showcaseProfile"]=="cinematic" and series["sample"]==SCENE and series["view"]=="hero" and
            series["presentIntervalClock"]=="render-steady-clock-present-return" and series["renderPath"]=="direct" and
            series["warmupFrames"]==60 and series["cpuSampleCount"]==series["gpuSampleCount"]==len(rows)==count and
            [r["tick"] for r in rows]==list(range(61,61+count)) and
            all(a["sourceFrameSequence"]+1==b["sourceFrameSequence"] and
                a["gpu"]["completionValue"]<b["gpu"]["completionValue"] for a,b in zip(rows,rows[1:])),
            "Missing paired frame sequence")
    for r in rows:
        gpu=r["gpu"]
        require(gpu["timestampFrequency"]>0 and delta(gpu["startTimestamp"],gpu["endTimestamp"],
                gpu["timestampValidBits"])==gpu["elapsedTimestampTicks"]>0 and
                math.isclose(gpu["terminalCriticalPathMs"],1000*gpu["elapsedTimestampTicks"]/gpu["timestampFrequency"],
                             abs_tol=1.e-5),"Invalid full frame timestamps")
    present=[r["presentIntervalNs"]*1e-6 for r in rows]
    result=dict(presentMs=describe(present),gpuMs=describe([r["gpu"]["terminalCriticalPathMs"] for r in rows]),
                fps=1000/float(np.mean(present)),overBudget=sum(t>16.67 for t in present),
                first=rows[0]["sourceFrameSequence"],last=rows[-1]["sourceFrameSequence"],count=count,
                frequency=rows[0]["gpu"]["timestampFrequency"],bits=rows[0]["gpu"]["timestampValidBits"])
    proof=execution_proof(log,read(folder/"command.json")["settings"],result["first"],result["last"],passes)
    if proof:
        result["workProof"]=proof
    if passes:
        diag=read(folder/"coat-timing.json")
        measured={r["frameSequence"]:r for r in diag["rows"]}
        require(diag["schema"]==timing_host.TIMESTAMPS and diag["queuePolicy"]=="GraphicsOnly" and
                diag["backend"]==api and len(measured)==len(diag["rows"])>=count, "Unbound GPU diagnostic")
        selected=[]
        for row in rows:
            stamp=measured[row["sourceFrameSequence"]]
            audit_clock(row,stamp,diag["frequency"],diag["validBits"])
            selected.append(stamp)
        for k in ("rayMs","filterMs"):
            result[k]=describe([s[k] for s in selected])
        result["combinedMs"]=describe([s["rayMs"]+s["filterMs"] for s in selected])
    memory=[r["deviceLocalMemory"]["usageBytes"] for r in rows if "deviceLocalMemory" in r]
    if memory: result["deviceLocalMiB"]=describe(np.array(memory)/2**20)
    return result,[dict(work=r["work"],submission=r["submission"]) for r in rows]


def launch(root,app,cfg,index,arm,passes,tour):
    name=f"{index:02d}-{arm}-"+("passes" if passes else "ordinary")
    path=root/name
    path.mkdir()
    run_id=root.name+"-"+name
    api,count=cfg["backend"],cfg["frames"]
    args=[str(app/timing_host.EXE),"--sample",SCENE,"--backend",api,"--cooked-shader-root",str(app/"Shaders"),
          "--pipeline","deferred","--render-path","direct","--quality","high","--view","hero","--smoke",
          "--borderless-window","--fixed-delta","0.0166666666666667","--wait-ready","--ready-timeout-ms","240000",
          "--ready-max-frames","2400","--width","2560","--height","1440","--no-validation","--showcase-profile",
          "cinematic","--room-gi","--room-gi-ssr","--room-gi-seed","2603","--room-exposure-ev100","1",
          "--frames",str(count),"--assessment-profile","benchmark","--assessment-report",str(path/"assessment.json"),
          "--benchmark-frame-series",str(path/"frames.json"),"--report",str(path/"sample.json")]
    if tour: args.append("--showcase-tour")
    env=dict(RVX_VALIDATION_RUN_ID=run_id,RVX_VALIDATION_PRESET="win_x64_release",
             RVX_VALIDATION_SOURCE_COMMIT=cfg["commit"])
    if arm!="stock":
        samples=cfg["budget"] if arm=="candidate" else 16
        env.update(RVX_COAT_MODE="0" if arm=="raw" else "3",RVX_COAT_SPP=str(samples),
                   RVX_COAT_ADAPTIVE="1" if arm=="candidate" and cfg["adaptive"] else "0")
    if passes:
        require(arm!="stock","Only instrument the paired coat programs")
        env["RVX_COAT_TIMING"]="1"
    write_json(path/"command.json",dict(args=args,settings=env))
    clean={k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
    print(name,api,count,"tour" if tour else "fixed",flush=True)
    with (path/"host.log").open("xb") as out:
        subprocess.run(args,cwd=path,env={**clean,**env},stdout=out,stderr=subprocess.STDOUT,
                       check=True,timeout=720,creationflags=subprocess.CREATE_NO_WINDOW)
    result,work=measure(path,api,run_id,count,passes,tour)
    doc=read(path/"sample.json")
    require(Path(doc["assetRoot"])==app/"Assets/AuthoredLivingRoomCooked" and
            Path(doc["runtimeComposition"]["cookedShaderRoot"])==app/"Shaders","Wrong host")
    result.update(name=name,arm=arm,passes=passes,files=finish.inventory(path))
    print(name,round(result["fps"],3),round(result["presentMs"]["p95"],3),
          round(result.get("combinedMs",{}).get("mean",0),3),flush=True)
    return result,work


def plan(suite):
    if suite=="pilot":
        return [("filtered",False),("candidate",True)]
    if suite=="passes":
        return [(k,True) for k in ("filtered","candidate","candidate","filtered")]
    arms=("stock","raw","filtered","candidate")
    return [(k,False) for k in (*arms,*reversed(arms))]


def main(tag,build,package,suite,budget,adaptive,tour):
    root=destination(tag)
    require(all(re.fullmatch("[a-z][a-z0-9-]{0,35}",n) for n in (build,package)),"Local run tags only")
    _,pins=assets()
    hp=HOME/build/"result.json"
    pins[hp]=digest(hp)
    require(hp.resolve(strict=True)==hp and (hp.relative_to(ROOT).as_posix(),pins[hp]) in evidence.receipts(),
            "Unverified timing binary")
    host=read(hp)
    pack=evidence.bind(package,pins)
    exe=HOME/build/timing_host.EXE
    require(host["schema"]==timing_host.SCHEMA and host["stock"]==digest(STOCK) and
            Path(host["image"])==exe and digest(exe)==host["imageSHA256"] and pack["schema"]==cook.SCHEMA,
            "Wrong timing program")
    for table in (host["sources"],host["inputs"],pack["pins"]):
        for k,h in table.items():
            p=ROOT/k
            require(p.resolve(strict=True)==p and pins.setdefault(p,h)==h,"Mixed package input")
    for p in (Path(__file__).resolve(),Path(capture.__file__),Path(capture.station.__file__),Path(evidence.__file__),exe,STOCK,*STOCK.parent.glob("*.dll")):
        require(pins.setdefault(p,digest(p))==digest(p),"Input changed")
    for unit in timing_host.UNITS:
        path=ROOT/unit[0]
        generated=HOME/build/(path.stem+".coat-timing.cpp")
        require(generated.read_text(encoding="utf8")==timing_host.transform(path,path.read_text(encoding="utf-8-sig")),
                "Stale timing adapter")
    shaders=HOME/package/"Perf/Shaders"
    stock=cook.TREE/"Tests/Fixtures/Gfx25CandidateShaders"/("DX12" if pack["backend"]=="dx12" else "Vulkan")
    require(cook.inventory(shaders)==pack["perfShaders"] and cook.inventory(stock)==pack["stock"], "Shader drift")
    cook.check_package(pack["stock"],pack["perfShaders"],pack["perfChanged"],
                       *(pack[k] for k in ("primary","producer","resolve","extra","filter")),
                       trace=pack.get("trace"),recovery=pack.get("recovery"))
    verify(pins)
    cfg=dict(backend=pack["backend"],frames={"pilot":30,"ordinary":300,"passes":180}[suite],
             budget=budget,adaptive=adaptive,tour=tour,build=build,package=package,
             commit=subprocess.check_output(["git","rev-parse","HEAD"],text=True,creationflags=subprocess.CREATE_NO_WINDOW).strip())
    result=dict(schema=SCHEMA,passed=False,suite=suite,runs=[],pins={str(p):v for p,v in pins.items()},**cfg)
    root.mkdir()
    try:
        stages={}
        work=None
        for index,(arm,passes) in enumerate(plan(suite)):
            stage="original" if arm=="stock" else "app"
            app=root/stage
            if stage not in stages:
                files=finish.room.stage(app,stock if arm=="stock" else shaders)
                if arm!="stock":
                    shutil.copyfile(exe,app/exe.name)
                    files[exe.name]=digest(exe)
                require(files[STOCK.name]==(pins[STOCK] if arm=="stock" else pins[exe]) and
                        all(files["Assets/AuthoredLivingRoomCooked/"+p.relative_to(PACKAGE).as_posix()]==h
                            for p,h in pins.items() if p.is_relative_to(PACKAGE)),"Different stage inputs")
                stages[stage]=files
            require(finish.inventory(app)==stages[stage],"Stale timing stage")
            with capture.station.activate(app,stages[stage]) as live:
                row,actual=launch(root,live,cfg,index,arm,passes,tour)
            result["runs"].append(row)
            if work is None:
                work=actual
            require(work==actual,"Non-equivalent frame work or submission")
        verify(pins)
        require(all(finish.inventory(root/r["name"])==r["files"] for r in result["runs"]) and
                all(finish.inventory(root/k)==v for k,v in stages.items()),"Changed timing evidence")
        result.update(stages=stages,sensor=str(capture.station.LIVE),passed=True)
    finally:
        write_json(root/"result.json",result)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--build",required=True)
    cli.add_argument("--package",required=True)
    cli.add_argument("--suite",required=True,choices=("pilot","ordinary","passes"))
    cli.add_argument("--budget",type=int,default=4,choices=(1,2,4,8,16))
    cli.add_argument("--adaptive",action="store_true")
    cli.add_argument("--tour",action="store_true")
    main(**vars(cli.parse_args()))

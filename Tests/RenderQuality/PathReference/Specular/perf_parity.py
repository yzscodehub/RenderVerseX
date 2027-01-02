"""Prove the non-instrumented compute and raygen paths still render the same optical policies."""
import argparse
from collections import Counter
import os
from pathlib import Path
import re
import shutil
import subprocess

import numpy as np

import capture
import evidence
import timing_host
from capture import HOME,ROOT,STOCK,PACKAGE,read,require,verify,write_json,destination,digest,cook,finish


def validate(folder,reference,settings):
    log=(folder/"host.log").read_text(encoding="utf8",errors="replace")
    require(re.findall(r"Selected GPU: ([^\r\n]+)",log)==[finish.compare.TARGET] and
            not re.search(r"\[(?:error|critical)\]",log,re.I),"Dirty capture")
    require(not any((folder/k).exists() for k in ("camera.bin","retrace.bin","coat-timing.json")),
            "Instrumentation enabled in timing package")
    actual,old=[read(p/"sample.json") for p in (folder,reference)]
    v,d=actual["visualContractReceipt"],actual["renderDiagnostics"]
    e,frame=v["renderExecutionReceipt"],actual["presentedFrameSequence"]
    pp=d["postProcessActualExecution"]
    require(actual["pass"] and v["satisfied"] and actual["validationRunId"]==settings["RVX_VALIDATION_RUN_ID"] and
            e["presented"] and e["executionSucceeded"] and frame==v["captureCarryingFrameSequence"]==
            e["frameIdentity"]["frameSequence"]==d["diffuseGIFrameSequence"]==d["diffuseGIHistoryFrameSequence"] and
            all(actual.get(k)==old.get(k) for k in ("sampleName","backend","requestedBackend","actualRenderPath",
                "quality","width","height","showcaseProfile","showcaseTour","fallbackReasons","enabledFeatures")) and
            all(v[k]==old["visualContractReceipt"][k] for k in ("cameraBookmarkId","captureTick",
                "manifestContentSha256","deterministicSeed")) and not actual["runtimeComposition"]["sourceShaderFallbackEnabled"]
            and all(a["verified"] for a in actual["assets"]) and len(actual["assets"])==2 and
            all(d["nativeValidation"+s] for s in ("Available","Enabled","ReadComplete")) and
            not any(d["nativeValidation"+s+"Count"] for s in ("Warning","Error","Corruption")) and
            d["diffuseGICompleted"] and not d["diffuseGIInvalidSamples"] and d["diffuseGIHistorySampled"] and
            d["diffuseGIHistoryCommitted"],"Wrong presentation, native or GI evidence")
    require(finish.compare.exposure(pp)==finish.compare.exposure(old["renderDiagnostics"]["postProcessActualExecution"]),
            "Exposure or jitter mismatch")
    work=max(abs(d[k]/old["renderDiagnostics"][k]-1) for k in ("diffuseGIRays","diffuseGIHits"))
    passes=[p for f in e["features"] for p in f["graphPassNames"]]
    require([p for p in passes if p in capture.PASSES]==capture.PASSES[:-1] and work<=.001 and
            finish.compare.ssr_trace(d,actual["enabledFeatures"],Counter(passes),frame,True)["hiZMipCount"]==12,
            "Missing pass or inconsistent workload")
    if actual["backend"]=="dx12":
        q=read(folder/"dx12-queue.json")
        require(q["readComplete"] and q["criticalMessagesVisible"] and q["messageCount"]==0,
                "Native queue is not clean")
    delta=np.abs(evidence.rgb(folder).astype(np.float32)-evidence.rgb(reference))
    require(delta.mean(dtype=np.float64)<=.1,"Shipped and diagnostic code differ beyond repeatability")
    return dict(mae=float(delta.mean(dtype=np.float64)),peak=int(delta.max()),p99=float(np.percentile(delta,99)),
                overOne=int((delta.max(axis=2)>1).sum()),workDrift=work,frame=frame,files=finish.inventory(folder))


def run(tag,build,reference,filtered):
    root=destination(tag)
    require(re.fullmatch("[a-z][a-z0-9-]{0,36}",build),"Bad host tag")
    hp=HOME/build/"result.json"
    _,pins=capture.assets()
    pins[hp]=digest(hp)
    require(hp.resolve(strict=True)==hp and (hp.relative_to(ROOT).as_posix(),pins[hp]) in evidence.receipts(),
            "Unbound timer")
    host=read(hp)
    exe=HOME/build/timing_host.EXE
    require(host["schema"]==timing_host.SCHEMA and host["imageSHA256"]==digest(exe) and
            host["stock"]==digest(STOCK) and Path(host["image"])==exe, "Stale binary")
    for table in (host["inputs"],host["sources"]):
        for p,h in table.items():
            require(pins.setdefault(Path(p),h)==h,"Conflicting build")
    for p in (Path(__file__).resolve(),Path(capture.__file__),Path(capture.station.__file__),Path(evidence.__file__),exe,STOCK,*STOCK.parent.glob("*.dll")):
        require(pins.setdefault(p,digest(p))==digest(p),"Stale dependencies")
    trial,base=[evidence.bind(t,pins) for t in (reference,filtered)]
    recipe=evidence.bind(trial["package"],pins)
    api=trial["backend"]
    require(recipe["schema"]==cook.SCHEMA and api==base["backend"]==recipe["backend"] and
            all(d["mode"]==3 and d["suite"]=="quality" and d["schema"]==capture.SCHEMA for d in (trial,base))
            and trial["adaptive"] and not base["adaptive"] and base["samples"]==16,"Unexpected matched arm")
    shaders=HOME/trial["package"]/"Perf/Shaders"
    require(cook.inventory(shaders)==recipe["perfShaders"],"Wrong timing package")
    verify(pins)
    root.mkdir()
    report=dict(schema="RVX.Specular.PerfParity.v1",passed=False,build=build,reference=reference,
                filtered=filtered,backend=api,runs={})
    try:
        app=root/"app"
        files=finish.room.stage(app,shaders)
        shutil.copyfile(exe,app/exe.name)
        files[exe.name]=digest(exe)
        require(all(files["Assets/AuthoredLivingRoomCooked/"+p.relative_to(PACKAGE).as_posix()]==h
                    for p,h in pins.items() if p.is_relative_to(PACKAGE)) and finish.inventory(app)==files,
                "Stale camera or geometry")
        for arm,label,doc in (("filtered",filtered,base),("candidate",reference,trial)):
            for pose in ("fixed","move"):
                row,=[r for r in doc["runs"] if r["name"]==pose+"-120-2603"]
                original=evidence.frame(HOME/label,row,pins)
                require(doc["commit"]==subprocess.check_output(["git","rev-parse","HEAD"],text=True,
                        creationflags=subprocess.CREATE_NO_WINDOW).strip(),"Working commit drift")
                name=arm+"-"+pose
                folder=root/name
                folder.mkdir()
                with capture.station.activate(app,files) as live:
                    cmd=capture.command(root,folder,live,pose,120,2603,doc)
                    cmd["settings"].pop("RVX_ROOM_RETRACE",None)
                    cmd["settings"].pop("RVX_HYBRID_END",None)
                    write_json(folder/"command.json",cmd)
                    clean={k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
                    with (folder/"host.log").open("xb") as f:
                        subprocess.run(cmd["args"],cwd=folder,env={**clean,**cmd["settings"]},stdout=f,
                                       stderr=subprocess.STDOUT,creationflags=subprocess.CREATE_NO_WINDOW,timeout=420,check=True)
                    require(Path(read(folder/"sample.json")["assetRoot"])==live/capture.station.ROOM,
                            "Unexpected absolute room resource path")
                row=validate(folder,original,cmd["settings"])
                report["runs"][name]=row
                print(api,name,row["mae"],flush=True)
        require(finish.inventory(app)==files and all(finish.inventory(root/n)==r["files"]
                for n,r in report["runs"].items()),"Changed observation")
        verify(pins)
        report.update(passed=True,pins={str(p):h for p,h in pins.items()})
    finally:
        write_json(root/"result.json",report)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    for key in ("build","reference","filtered"):
        cli.add_argument("--"+key,required=True)
    run(**vars(cli.parse_args()))

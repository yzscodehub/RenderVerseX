"""Paired stage-by-stage motion replay on an identical absolute deployment path."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import numpy as np

import drift_host as host

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
import capture
import evidence
from capture import HOME, ROOT, PACKAGE, require, digest, finish
SCHEMA="RVX.Irradiance.DriftSweep.v1"


def launch(root,app,commit,api,enabled,isolate):
    folder=root/("on" if enabled else "base")
    folder.mkdir()
    settings=dict(backend=api,commit=commit,mode=3,samples=8,adaptive=True,recovery=enabled)
    cmd=capture.command(root,folder,app,"move",120,2603,settings)
    cmd["settings"]["RVX_ROOM_ISOLATE"]=isolate
    capture.write_json(folder/"command.json",cmd)
    env={k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
    print(api,"recovery",enabled,isolate,flush=True)
    with (folder/"host.log").open("xb") as out:
        subprocess.run(cmd["args"],cwd=folder,env={**env,**cmd["settings"]},
                       stdout=out,stderr=subprocess.STDOUT,timeout=720,
                       creationflags=subprocess.CREATE_NO_WINDOW,check=True)
    log=(folder/"host.log").read_text(encoding="utf8",errors="replace")
    s=capture.read(folder/"sample.json")
    d=s["renderDiagnostics"]
    frame=s["presentedFrameSequence"]
    require(s["backend"]==s["requestedBackend"]==api and s["quality"]=="high" and s["showcaseTour"] and
            s["actualRenderPath"]=="direct" and not s["fallbackReasons"] and s["sampleName"]==capture.SCENE and
            not re.search(r"\[(error|critical)\]|Present occluded",log,re.I) and
            re.findall(r"Selected GPU: ([^\r\n]+)",log)==[finish.compare.TARGET] and
            Path(s["assetRoot"])==app/capture.station.ROOM and
            Path(s["runtimeComposition"]["cookedShaderRoot"])==app/"Shaders" and
            not s["runtimeComposition"]["sourceShaderFallbackEnabled"] and
            s["validationRunId"]==cmd["settings"]["RVX_VALIDATION_RUN_ID"] and
            all(a["verified"] for a in s["assets"]) and d["diffuseGIHistoryCommitted"] and
            d["diffuseGIHistoryFrameSequence"]==d["diffuseGIFrameSequence"]==frame and
            not d["diffuseGIInvalidSamples"] and all(d["nativeValidation"+x] for x in
            ("Enabled","Available","ReadComplete")) and not any(d["nativeValidation"+x+"Count"] for x in
            ("Warning","Error","Corruption")), "Unverified motion capture")
    if api=="dx12":
        q=capture.read(folder/"dx12-queue.json")
        require(q["debugLayerEnabled"] and q["readComplete"] and not q["messageCount"],"Dirty DX12 queue")
    camera=capture.parent.camera(folder,frame,120,2603,"move",log)
    dr=host.read(folder,frame)
    signal=capture.readback.validate(folder,frame,3,8,True)
    records=list(capture.parent.CAMERA.iter_unpack((folder/"camera.bin").read_bytes()))
    end,=[i+1 for i,v in enumerate(records) if v[0]==frame]
    series=records[end-120:end]
    require(len(series)==120 and all(r[:2]==(frame-119+i,i) for i,r in enumerate(series)), "Missing trajectory")
    return dict(name=folder.name,frame=frame,camera=camera,signal=signal,files=finish.inventory(folder)),dr,series


def compare(a,b):
    require(len(a)==len(b)==120, "Incomplete sweep")
    fields=("raw","spatial2","depth","constants","candidate")
    differences={k:[] for k in fields}
    for i,(x,y) in enumerate(zip(a,b,strict=True),1):
        require(x["tick"]==y["tick"]==i and all(x[k]==y[k] for k in ("age","forced","historySampled","resetReasons")),
                "Different view epoch or history policy")
        for k in fields:
            if x["hashes"][k]!=y["hashes"][k]:
                differences[k].append(i)
    return dict(changedTicks=differences,first={k:(v[0] if v else None) for k,v in differences.items()})


def main(tag,build,package,isolate,reverse):
    root=capture.destination(tag)
    exe,recipe,pins=capture.input_files(build,package,host=host,suffix="drift")
    hp=HOME/build/"result.json"
    require((hp.relative_to(ROOT).as_posix(),pins[hp]) in evidence.receipts() and
            recipe==evidence.bind(package,pins) and recipe["recovery"] and recipe["grid"],"Unverified programs")
    for p in (Path(__file__).resolve(),Path(evidence.__file__)):
        pins[p]=digest(p)
    commit=subprocess.check_output(["git","rev-parse","HEAD"],text=True,creationflags=subprocess.CREATE_NO_WINDOW).strip()
    api=recipe["backend"]
    result=dict(schema=SCHEMA,passed=False,build=build,package=package,isolate=isolate,backend=api,commit=commit,
                sensor=str(capture.station.LIVE),pins={str(k):v for k,v in pins.items()},runs=[])
    root.mkdir()
    try:
        app=root/"app"
        files=finish.room.stage(app,HOME/package/"Shaders")
        shutil.copyfile(exe,app/exe.name)
        files[exe.name]=digest(exe)
        require(capture.cook.inventory(app/"Shaders")==recipe["shaders"] and
                all(files["Assets/AuthoredLivingRoomCooked/"+p.relative_to(PACKAGE).as_posix()]==h
                    for p,h in pins.items() if p.is_relative_to(PACKAGE)), "Unmatched stage")
        groups=[]
        with capture.station.activate(app,files) as live:
            for enabled in ((True,False) if reverse else (False,True)):
                record,sweep,track=launch(root,live,commit,api,enabled,isolate)
                groups.append((sweep["rows"],track))
                result["runs"].append(record)
        require([r[1:] for r in groups[0][1]]==[r[1:] for r in groups[1][1]], "Different moving camera")
        result.update(compare(groups[0][0],groups[1][0]))
        capture.verify(pins)
        require(all(finish.inventory(root/r["name"])==r["files"] for r in result["runs"]), "Changed drift data")
        result.update(passed=True,stage=files)
        print("First divergence",result["first"],flush=True)
    except Exception as exc:
        result["failure"]=f"{type(exc).__name__}: {exc}"
        raise
    finally:
        capture.write_json(root/"result.json",result)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--build",required=True)
    cli.add_argument("--package",required=True)
    cli.add_argument("--isolate",choices=("normal","reset119"),required=True)
    cli.add_argument("--reverse",action="store_true")
    main(**vars(cli.parse_args()))

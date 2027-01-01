"""Controlled 2K specular signal experiments in the archived authored room."""
import argparse
from collections import Counter
from dataclasses import dataclass
from typing import Callable
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

import numpy as np
import cook
import events
import host
import readback
import station

HERE = Path(__file__).resolve().parent
HYBRID = HERE.parent/"Hybrid"
# The parent driver uses two modules with the same names as local modules.
saved = {k:sys.modules.pop(k,None) for k in ("host","cook")}
sys.path.insert(0,str(HYBRID))
try:
    import capture_series as parent
    from capture_series import (ROOT,HOME,STOCK,PACKAGE,SEEDS,assets,destination,digest,read,require,verify,
                                write_json,finish,SCENE)
finally:
    for k,v in saved.items():
        sys.modules[k] = v
sys.path.insert(0,str(HERE))
require(Path(parent.__file__).resolve()==HYBRID/"capture_series.py" and
        Path(finish.compare.__file__).resolve()==cook.hybrid.GI/"Reflections/compare.py" and
        Path(host.__file__).resolve()==HERE/"host.py","Unrelated capture imports")

SCHEMA = "RVX.Specular.Capture.v1"
PASSES = ["RayTracedDiffuseGI","DiffuseGIReplacement","SSRProbeIBLResolve",
          "CoatCounterClear","CoatTrace","CoatFilterResolve","CoatReadback"]
MODES = ("raw","spatial","temporal","filtered")
NORMAL = [("fixed",120),("move",118),("move",119),("move",120),("hold",120)]
LATE = [("move",360),("hold",360)]
CUT = [(p,t) for p in ("cut","mark") for t in (118,119,120)]
OBJECT = [("object",t) for t in (117,118,119,120)]
SUITES = dict(pilot=[NORMAL[0],NORMAL[3]],fixed=NORMAL[:1],motion=NORMAL[1:],quality=NORMAL,
              late=LATE,cut=CUT,object=OBJECT,events=CUT+OBJECT,reset=[("cut",118)],step=[("object",118)],
              probe=[("move",120)],static=[("fixed",120)],turn=LATE[:1])
PAIRED = {"quality","fixed","motion","late"}
EFFECTS = ("cut","mark","object")


def input_files(build,package,host=host,suffix="specular"):
    require(all(re.fullmatch("[a-z][a-z0-9-]{0,36}",s) for s in (build,package)),"Invalid tag")
    hp,cp = HOME/build/"result.json",HOME/package/"result.json"
    proof,recipe = read(hp),read(cp)
    exe = HOME/build/host.EXE
    _,pins = assets()
    require(proof["schema"]==host.SCHEMA and proof["stock"]==digest(STOCK) and
            Path(proof["image"])==exe and proof["imageSHA256"]==digest(exe) and
            recipe["schema"]==cook.SCHEMA and recipe["passed"] and recipe["backend"] in ("dx12","vulkan"),
            "Expected matched specular experiment")
    for table in (proof["sources"],proof["inputs"],recipe["pins"]):
        for name,h in table.items():
            p = ROOT/name
            tool = table is proof["inputs"] and p.is_absolute() and p.suffix.lower() in (".exe",".lib")
            require((p.is_relative_to(ROOT) or tool) and p.resolve(strict=True)==p and
                    pins.setdefault(p,h)==h, "Unrelated path or hash: "+str(name))
    for p in (hp,cp,exe,STOCK,*STOCK.parent.glob("*.dll"),Path(__file__).resolve(),Path(readback.__file__),Path(station.__file__),
              Path(parent.__file__),Path(finish.__file__),Path(finish.compare.__file__),Path(finish.room.__file__),
              HERE.parent/"run.py"):
        require(pins.setdefault(p,digest(p))==digest(p),"Capture dependency drift")
    units = {Path(u[0]).stem for u in host.UNITS}
    require(set(proof["objects"])==units and set(proof["sources"])=={str(p) for p in host.SOURCES},
            "Host units or sources differ")
    for unit in host.UNITS:
        p=ROOT/unit[0]
        obj=proof["objects"][p.stem]
        generated=HOME/build/(p.stem+"."+suffix+".cpp")
        require(generated.read_text(encoding="utf8")==host.transform(p,p.read_text(encoding="utf-8-sig")),
                "Source transform drift")
        pins[generated]=obj["generatedSHA256"]
        pins[HOME/build/(p.stem+"."+suffix+".obj")]=obj["objectSHA256"]
    pins[exe.with_suffix(".map")]=proof["mapSHA256"]
    cook.check_package(recipe["stock"],recipe["shaders"],recipe["changed"],
                       *(recipe[k] for k in ("primary","producer","resolve","extra","filter")),
                       trace=recipe.get("trace"),recovery=recipe.get("recovery"))
    target = {"dx12":"DX12","vulkan":"Vulkan"}[recipe["backend"]]
    require(cook.inventory(HOME/package/"Shaders")==recipe["shaders"] and
            recipe["stock"]==cook.inventory(cook.TREE/"Tests/Fixtures/Gfx25CandidateShaders"/target),
            "Changed offline package")
    verify(pins)
    return exe,recipe,pins


def command(root,folder,app,pose,tick,seed,settings):
    end = str(120 if tick<=120 else 360)
    args = [str(app/host.EXE),"--sample",SCENE,"--backend",settings["backend"],
            "--cooked-shader-root",str(app/"Shaders"),"--pipeline","deferred","--render-path","direct",
            "--quality","high","--view","hero","--smoke","--borderless-window","--frames",end,
            "--capture-tick",end,"--fixed-delta","0.0166666666666667","--wait-ready",
            "--ready-timeout-ms","240000","--ready-max-frames","2400","--width","2560","--height","1440",
            "--screenshot",str(folder/"frame.ppm"),"--report",str(folder/"sample.json"),
            "--diagnostics","--validation","--showcase-profile","cinematic","--room-gi","--room-gi-ssr",
            "--room-gi-seed",str(seed),"--room-exposure-ev100","1","--exposure-qualification-probe"]
    env = dict(RVX_ROOM_RETRACE="copy",RVX_VALIDATION_PRESET="win_x64_release",
               RVX_VALIDATION_RUN_ID=root.name+"-"+folder.name,RVX_VALIDATION_SOURCE_COMMIT=settings["commit"],
               RVX_COAT_MODE=str(settings["mode"]),RVX_COAT_SPP=str(settings["samples"]),
               RVX_COAT_ADAPTIVE=str(int(settings["adaptive"])))
    if settings["backend"]=="dx12":
        env["RVX_DX12_DEBUG_QUEUE_REPORT_PATH"]=str(folder/"dx12-queue.json")
    if "box" in settings:
        env["RVX_ROOM_BOX"]=str(int(settings["box"]))
        env["RVX_ROOM_GLASS"]=str(int(settings["glass"]))
    if "recovery" in settings:
        env["RVX_IRRADIANCE_RECOVERY"]=str(int(settings["recovery"]))
    if pose not in ("fixed","object","warmobject"):
        args.append("--showcase-tour")
    if pose!="fixed":
        env["RVX_HYBRID_END"]=str(tick)
    if pose=="hold":
        env["RVX_HYBRID_HOLD"]=str(tick)
    if pose in EFFECTS or pose in ("warmcut","warmobject"):
        env["RVX_COAT_EVENT"]=pose
    return dict(args=args,settings=env)


def validate_owners(features):
    """A flattened pass list alone cannot establish which history may commit."""
    owners = {f["featureId"]: f for f in features}
    require(len(owners) == len(features) and {13, 9} <= owners.keys(), "Missing or repeated feature")
    for index,phase in ((13, "lighting"), (9, "reflection")):
        f = owners[index]
        require(f["phase"] == phase and f["featureSchemaVersion"] == 1 and f["requirement"] == "required" and
                f["selected"] and f["readiness"]["executed"] and not f["fallbackUsed"] and
                not f["contractCompletedWithoutGraphWork"] and
                0 < f["graphPassCount"] == f["executedGraphPassCount"] == len(f["graphPassNames"]),
                "Incomplete GI or reflection history owner")
    passes = []
    for feature in features:
        for name in feature["graphPassNames"]:
            if name.startswith(("DiffuseGI", "IrradianceRecovery")) or name == "RayTracedDiffuseGI":
                require(feature["featureId"] == 13, "Indirect work outside GI")
            if name.startswith(("Coat", "SSR")):
                require(feature["featureId"] == 9, "Reflection work outside reflection resolve")
            passes.append(name)
    require([p for p in passes if p in PASSES] == PASSES, "Incorrect split transport order")
    return passes


def inspect(root,app,pose,tick,seed,settings,recovery_events=None):
    folder = root/f"{pose}-{tick}-{seed}"
    cmd = command(root,folder,app,pose,tick,seed,settings)
    log = (folder/"host.log").read_text(encoding="utf8",errors="replace")
    require(read(folder/"command.json")==cmd and re.findall(r"Selected GPU: ([^\r\n]+)",log)==[finish.compare.TARGET]
            and not re.search(r"\[(?:error|critical)\]",log,re.I),"Unexpected GPU, command or errors")
    s=read(folder/"sample.json")
    if settings["backend"]=="dx12":
        queue=read(folder/"dx12-queue.json")
        require(queue["available"] and queue["debugLayerEnabled"] and queue["readComplete"] and
                queue["criticalMessagesVisible"] and not queue["messageCount"], "Unclean native queue")
    v,d=s["visualContractReceipt"],s["renderDiagnostics"]
    e=v["renderExecutionReceipt"]
    frame=s["presentedFrameSequence"]
    pp=d["postProcessActualExecution"]
    require(s["pass"] and s["sampleName"]==SCENE and s["showcaseProfile"]=="cinematic" and
            s["backend"]==s["requestedBackend"]==settings["backend"] and
            s.get("showcaseTour",False)==(pose not in ("fixed","object","warmobject")) and
            s["quality"]=="high" and s["actualRenderPath"]==s["requestedRenderPath"]=="direct" and
            not s["fallbackReasons"] and s["validationRunId"]==cmd["settings"]["RVX_VALIDATION_RUN_ID"] and
            s["assetLoaded"] and Path(s["assetRoot"])==app/"Assets/AuthoredLivingRoomCooked" and
            Path(s["runtimeComposition"]["cookedShaderRoot"])==app/"Shaders" and
            not s["runtimeComposition"]["sourceShaderFallbackEnabled"] and v["satisfied"] and
            v["manifestContentSha256"]==digest(PACKAGE/"renderverse-samples.json") and
            v["cameraBookmarkId"]=="hero" and v["deterministicSeed"]==seed and v["captureTick"]==tick and
            frame==v["captureCarryingFrameSequence"]==e["frameIdentity"]["frameSequence"] and
            e["presented"] and e["executionSucceeded"] and len(s["assets"])==2 and
            all(a["verified"] for a in s["assets"]),"Unbound capture")
    event = pose in EFFECTS or pose in ("warmcut","warmobject")
    schedule = recovery_events or events
    camera = (schedule.verify(folder,frame,tick,seed,pose) if event else
              parent.camera(folder,frame,tick,seed,pose,log))
    trigger = schedule.trigger(pose) if event and recovery_events else 118
    cut=pose in ("cut","mark","warmcut") and tick==trigger
    changed=(pose in ("object","warmobject") and tick>=trigger and
             camera["frames"][-1]["sceneRevision"]!=camera["frames"][-2]["sceneRevision"])
    require(all(d["nativeValidation"+k] for k in ("Available","Enabled","ReadComplete")) and
            not any(d["nativeValidation"+k+"Count"] for k in ("Warning","Error","Corruption")) and
            d["diffuseGIFrameSequence"]==d["diffuseGIHistoryFrameSequence"]==frame and
            d["diffuseGICompleted"] and d["diffuseGIHistorySampled"]==(not (cut or changed)) and
            d["diffuseGIHistoryCommitted"] and 0<d["diffuseGIHits"]<=d["diffuseGIRays"] and
            not d["diffuseGIInvalidSamples"] and not d["renderSceneLightCount"] and
            not d["renderSceneValueLightCount"],"Native diagnostics, history or transport mismatch")
    finish.check_local(d,frame,True)
    # Exposure.hlsl publishes (new scale, producer scale, prior producer
    # scale). A cut resets the committed state to identity for one frame.
    expected=1/2.4
    producer=1.0 if cut else expected
    prior=1.0 if pose in ("cut","mark","warmcut") and tick in (trigger,trigger+1) else expected
    require(pp["mainView"] and pp["presentedFrameAligned"] and pp["targetEV100"]==pp["adaptedEV100"]==1 and
            pp["frameFeatureSequence"]==pp["receiptFrameSequence"]==pp["lastPresentedFrameSequence"]==frame and
            pp["exposureProbeReady"] and pp["taaExecuted"] and pp["historyCommitted"] and
            pp["historySampled"]==(not cut) and pp["exposureMode"]=="manual-ev100" and
            abs(pp["exposureScale"]-expected)<1.e-6 and abs(pp["preExposure"]-producer)<1.e-6 and
            abs(pp["previousPreExposure"]-prior)<1.e-6 and bool(pp["historyResetReasons"] & (1<<5))==cut and
            pp["exposureStateContentHash"]==pp["taaExposureStateHash"]==
            pp["toneMapExposureStateHash"]!=0,"Exposure mismatch or missing presentation")
    passes=validate_owners(e["features"])
    require(all(f["selected"] and not f["fallbackUsed"] and f["executedGraphPassCount"]==
                f["graphPassCount"]==len(f["graphPassNames"]) for f in e["features"]) and
            passes.count("DiffuseGITemporalResolve")==passes.count("TAAResolve")==1 and
            finish.compare.ssr_trace(d,s["enabledFeatures"],Counter(passes),frame,True)["hiZMipCount"]==12,
            "Incorrect pass order or missing SSR")
    controls=dict(jitter=pp["currentJitterPixels"],previousJitter=pp["previousJitterPixels"],preExposure=pp["preExposure"],
                  camera=camera,primaryRays=d["diffuseGIRays"],primaryHits=d["diffuseGIHits"])
    signal=readback.validate(folder,frame,settings["mode"],settings["samples"],settings["adaptive"])
    require(signal["sampled"]["route32"]==0,"Invalid SSR qualification route in captured region")
    require(abs(signal["exposure"]-pp["preExposure"])<1.e-6,"Reconstruction used wrong exposure")
    expect_history=settings["mode"]>=2 and not (cut or changed)
    require(bool(signal["offered"])==expect_history and bool(signal["reuse"])==expect_history,
            "Coat history promotion or rejection mismatch")
    finish.pixels(folder/"frame.ppm")
    return dict(name=folder.name,pose=pose,tick=tick,seed=seed,frame=frame,controls=controls,
                sceneRevision=v["captureSceneRevision"],cutRevision=d["activeCameraCutRevision"],
                historyReset=pp["historyResetReasons"],signal=signal,files=finish.inventory(folder))


@dataclass(frozen=True)
class Observations:
    schema: str
    cases: tuple
    seeds: tuple
    inspect: Callable
    mode: int
    samples: int
    adaptive: bool
    room: Path = PACKAGE


def run(tag,build,package,suite,mode,samples,adaptive):
    plan = Observations(SCHEMA,tuple(SUITES[suite]),SEEDS if suite in PAIRED else SEEDS[:1],
                        inspect,mode,samples,adaptive)
    record(tag,build,package,suite,input_files(build,package),plan)


def record(tag,build,package,suite,program,plan,**switches):
    root=destination(tag)
    exe,recipe,pins=program
    mode,samples,adaptive=plan.mode,plan.samples,plan.adaptive
    require(not adaptive or mode==3,"Adaptive trial requires full filtering")
    require(set(switches) in (set(),{"recovery"},{"box","glass"}) and
            all(type(v) is bool for v in switches.values()) and plan.cases and plan.seeds,"Invalid study")
    commit=subprocess.check_output(["git","rev-parse","HEAD"],text=True,creationflags=subprocess.CREATE_NO_WINDOW).strip()
    root.mkdir()
    settings=dict(backend=recipe["backend"],commit=commit,mode=mode,samples=samples,adaptive=adaptive,**switches)
    report=dict(schema=plan.schema,passed=False,build=build,package=package,suite=suite,sensor=str(station.LIVE),**settings,
                pins={str(p):h for p,h in pins.items()},runs=[])
    try:
        app=root/"app"
        files=finish.room.stage(app,HOME/package/"Shaders")
        shutil.copyfile(exe,app/exe.name)
        files[exe.name]=digest(exe)
        if plan.room!=PACKAGE:
            station.substitute_room(app,files,plan.room,pins)
        require(finish.inventory(app)==files and cook.inventory(app/"Shaders")==recipe["shaders"] and
                all(files["Assets/AuthoredLivingRoomCooked/"+p.relative_to(plan.room).as_posix()]==h
                    for p,h in pins.items() if p.is_relative_to(plan.room)),"Unmatched private stage")
        report["stage"]=files
        with station.activate(app,files) as live:
            for pose,tick in plan.cases:
                for seed in plan.seeds:
                    folder=root/f"{pose}-{tick}-{seed}"
                    folder.mkdir()
                    cmd=command(root,folder,live,pose,tick,seed,settings)
                    write_json(folder/"command.json",cmd)
                    env={k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","GTEST_"))}
                    start=time.monotonic()
                    print("Capturing",folder.name,settings,flush=True)
                    with (folder/"host.log").open("xb") as f:
                        subprocess.run(cmd["args"],cwd=folder,stdout=f,stderr=subprocess.STDOUT,
                                       env={**env,**cmd["settings"]},creationflags=subprocess.CREATE_NO_WINDOW,
                                       check=True,timeout=420)
                    row=plan.inspect(root,live,pose,tick,seed,settings)
                    stats=row["signal"]
                    print(folder.name,"rays",stats["rays"],"reuse",stats["reuse"],"active",stats["active"],
                      "elapsed",round(time.monotonic()-start,2),flush=True)
                    report["runs"].append(row)
        require(finish.inventory(app)==files and all(finish.inventory(root/r["name"])==r["files"]
                for r in report["runs"]),"Changed staging or observations")
        verify(pins)
        report["passed"]=True
    except Exception as exc:
        report["failure"]=f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write_json(root/"result.json",report)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    for name in ("build","package"):
        cli.add_argument("--"+name,required=True)
    cli.add_argument("--suite",required=True,choices=SUITES)
    cli.add_argument("--mode",type=int,choices=range(4),required=True)
    cli.add_argument("--samples",type=int,choices=(1,2,4,8,16),required=True)
    cli.add_argument("--adaptive",action="store_true")
    run(**vars(cli.parse_args()))

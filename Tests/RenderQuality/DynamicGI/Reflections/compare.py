"""Matched layered room beauty captures with and without a presented SSR trace."""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import subprocess
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0,str(HERE.parent))
from layered import catalog
from lights import delta
from probes import HOME, verify
from response import MODES
from room import HEADER, ROOT, SEEDS, check, sha, write

ARMS = ("control","ssr")
UPDATES = {"jump":1,"sweep":40,"settle":40}
MARKER = "RoomGIScreenSpaceTraceExecuted"
GI = {"RayTracedDiffuseGI","DiffuseGISpatial1","DiffuseGISpatial2","DiffuseGIPointSpatial1",
      "DiffuseGIPointSpatial2","DiffuseGIEnvironmentResolve","DiffuseGITemporalResolve","DiffuseGIReplacement"}
COUNTERS = ("rays","hits","emitted","visible","truncated","litReflectionRays")
TARGET = "NVIDIA GeForce RTX 4070 Ti"
LUMA = np.array([.2126,.7152,.0722],dtype=np.float32)


def command(host,folder,backend,seed,mode,arm,samples=4):
    check(arm in ARMS and backend in ("dx12","vulkan") and mode in (*MODES,"off","red","blue") and
          seed in SEEDS and type(samples) is int and samples in (1,2,4),"Invalid capture")
    args = [str(host/"RenderVerseSamplesCooked.exe"),"--sample","authored-living-room","--backend",backend,
            "--cooked-shader-root",str(host/"Shaders"),"--pipeline","deferred","--render-path","direct",
            "--quality","high","--view","hero","--smoke","--borderless-window","--frames","120",
            "--capture-tick","120","--fixed-delta","0.0166666666666667","--wait-ready",
            "--ready-timeout-ms","180000","--ready-max-frames","900","--width","2560","--height","1440",
            "--screenshot",str(folder/"frame.ppm"),"--report",str(folder/"report.json"),
            "--diagnostics","--validation","--showcase-profile","cinematic","--room-gi",
            "--room-gi-view","beauty","--room-gi-seed",str(seed),"--room-exposure-ev100","1",
            "--exposure-qualification-probe","--room-gi-lights",mode,"--room-gi-layers","--room-gi-samples",str(samples)]
    return args+["--room-gi-ssr"] if arm=="ssr" else args


def require_true(record,fields,reason):
    check(all(record.get(k) is True for k in fields),reason)


def positive(*values):
    return all(type(x) is int and x>0 for x in values)


def ssr_trace(d,features,passes,frame,enabled):
    check("IncidentLitSelectedLobeReflections" not in features and type(d["litReflectionRays"]) is int and
          d["litReflectionRays"]==0,"Unexpected incident-lit reflection rays")
    check(features.count(MARKER)==int(enabled) and ("presentedSSRTrace" in d)==enabled,
          "SSR feature and diagnostic presence disagree with command")
    check(passes["SSRHiZTrace"]==int(enabled),"Wrong screen-space trace pass count")
    if not enabled:
        return None
    trace = d["presentedSSRTrace"]
    require_true(trace,("presented","graphExecutionFinalized","executed","hiZBuilt","traceScheduled"),
                 "Incomplete presented SSR trace")
    check(positive(trace["frameSequence"],trace["hiZMipCount"],trace["hiZPassCount"],
                   trace["tracePassCount"],trace["resolvePassCount"]) and
          trace["frameSequence"]==frame and trace["hiZPassCount"]==trace["hiZMipCount"] and
          trace["tracePassCount"]==trace["resolvePassCount"]==1 and
          passes["SSRHiZBase"]==passes["SSRProbeIBLResolve"]==1 and not passes["SSRNeutralReflectionInputs"] and
          passes["SSRHiZReduce"]+1==trace["hiZPassCount"],"Wrong SSR frame, Hi-Z chain or resolve")
    return trace


def transport(d,frame,mode):
    check(mode in (*MODES,"off","red","blue"),"Unknown lighting input")
    count = 0 if mode=="off" else 1 if mode in ("red","blue") else 2
    require_true(d,("diffuseGIRequested","diffuseGICompleted","pointLightsEnabled","diffuseGIHistoryCommitted",
                    "diffuseGIEnvironmentHistoryCommitted","diffuseGIEnvironmentHistorySampled"),
                 "Missing GI or environment history")
    check(d["diffuseGIFrameSequence"]==d["diffuseGIHistoryFrameSequence"]==
          d["diffuseGIEnvironmentHistoryFrameSequence"]==frame and
          d["diffuseGIHistorySampled"] is (mode!="jump"),"Unbound or stale point-light history")
    point = (positive(d["pointLightRays"],d["pointLightVisible"]) if count else
             d["pointLightRays"]==d["pointLightVisible"]==0)
    check(positive(d["diffuseGIRays"],d["diffuseGIHits"]) and point and
          d["diffuseGIRays"]>=d["diffuseGIHits"] and d["pointLightVisible"]<=d["pointLightRays"]<=d["diffuseGIRays"]
          and d["pointLightRequestedCount"]==d["pointLightAdmittedCount"]==d["pointLightCount"]==count
          and d["pointLightOverflowCount"]==d["pointLightTruncated"]==d["diffuseGIInvalidSamples"]==0,
          "Empty, invalid or truncated point-light transport")
    return dict(rays=d["diffuseGIRays"],hits=d["diffuseGIHits"],emitted=d["pointLightRays"],
                visible=d["pointLightVisible"],truncated=d["pointLightTruncated"],litReflectionRays=d["litReflectionRays"],
                pointSampled=d["diffuseGIHistorySampled"],pointCommitted=d["diffuseGIHistoryCommitted"],
                environmentSampled=d["diffuseGIEnvironmentHistorySampled"],
                environmentCommitted=d["diffuseGIEnvironmentHistoryCommitted"])


def exposure(pp):
    require_true(pp,("exposureProbeReady","taaExecuted","historySampled","historyCommitted"),
                 "Missing exposure or TAA history")
    check(pp["exposureMode"]=="manual-ev100" and abs(pp["exposureScale"]-1/2.4)<1.e-6 and
          pp["exposureScale"]==pp["preExposure"]==pp["previousPreExposure"] and
          positive(pp["exposureStateContentHash"]) and
          pp["exposureStateContentHash"]==pp["taaExposureStateHash"]==pp["toneMapExposureStateHash"],
          "Changed physical exposure or unbound exposure buffer")
    for k in ("currentJitterPixels","previousJitterPixels"):
        check(len(pp[k])==2 and all(abs(x)<=.5 for x in pp[k]),"Invalid jitter")
    return dict(jitter=pp["currentJitterPixels"],previousJitter=pp["previousJitterPixels"],preExposure=pp["preExposure"])


def inspect(doc,host,backend,seed,mode,arm,samples=4):
    v,d = doc["visualContractReceipt"],doc["renderDiagnostics"]
    e,runtime = v["renderExecutionReceipt"],doc["runtimeComposition"]
    features,messages = doc["enabledFeatures"],doc["resourceDiagnostics"]
    assets = host/"Assets/AuthoredLivingRoomCooked"
    check(doc["schemaId"]=="RVX.SampleReport" and doc["schemaVersion"]>=36 and doc["pass"] is True and
          doc["sampleName"]=="authored-living-room" and doc["backend"]==doc["requestedBackend"]==backend and
          doc["actualRenderPath"]==doc["requestedRenderPath"]=="direct" and doc["showcaseProfile"]=="cinematic"
          and doc["quality"]=="high" and [doc["width"],doc["height"]]==[2560,1440] and
          doc["fallbackReasons"]==[] and doc["readiness"]["waitRequested"] and doc["readiness"]["ready"],
          "Wrong native room configuration")
    require_true(runtime,("runtimeOnlyComposition","cookedShaderProvider","cookedResourcePolicy",
                          "qualifiedCookedShaderProvider"),"Incomplete cooked runtime")
    check(runtime["sourceShaderFallbackEnabled"] is False and Path(runtime["cookedShaderRoot"])==host/"Shaders" and
          Path(runtime["cookedResourceRoot"])==Path(doc["assetRoot"])==assets and
          Path(doc["catalogPath"])==assets/"catalog.json" and doc["assetLoaded"] is True and
          doc["assetId"]=="grey-white-room-v1" and
          Path(doc["assetPath"])==assets/"cooked/grey-white-room-v1/living_room_extended.rva" and
          {"CompleteAuthoredScene","RayTracedDiffuseGI","TextureIBL","DirectDrawSubmission"}<=set(features) and
          v["manifestContentSha256"]==sha(assets/"renderverse-samples.json"),"Wrong room asset or package")
    check(v["satisfied"] and v["cameraBookmarkId"]=="hero" and v["captureTick"]==120 and
          v["deterministicSeed"]==seed and v["requestedPipeline"]==v["observedPipeline"]=="deferred" and
          (v["fixedTimeNumerator"],v["fixedTimeDenominator"])==(1,60) and
          f"Separate point GI samples per pixel={samples}" in messages and
          not any("Opaque GI diagnostic display " in x for x in messages),"Wrong beauty capture contract")
    updates = UPDATES.get(mode)
    motion = [x for x in messages if x.startswith("GI motion tick=")]
    check(motion==([f"GI motion tick=120 blue light updates={updates}"] if updates else []),"Wrong light trajectory")
    require_true(e,("available","graphComposed","succeeded","executionSucceeded","presented"),
                 "Incomplete render execution")
    frame = v["captureCarryingFrameSequence"]
    identity = dict(frameSequence=frame,sceneRevision=v["captureSceneRevision"],
                    surfaceGeneration=v["captureSurfaceGeneration"],configurationRevision=v["captureConfigurationRevision"])
    check(positive(*identity.values(),v["captureSceneRuntimeId"],v["captureCameraEntityPacked"]) and
          e["backend"]==backend and e["frameIdentity"]==identity and frame==doc["presentedFrameSequence"] and
          e["viewIdentity"]==dict(sceneRuntimeId=v["captureSceneRuntimeId"],cameraEntityPacked=v["captureCameraEntityPacked"],
                                  role="main",subViewIndex=0),"Wrong presented frame, camera or scene revision")
    passes = Counter()
    for f in e["features"]:
        check(f["selected"] and not f["fallbackUsed"] and
              f["graphPassCount"]==f["executedGraphPassCount"]==len(f["graphPassNames"]),
              "Partial or fallback feature execution")
        passes.update(f["graphPassNames"])
    check(all(passes[k]==1 for k in GI),"Missing or repeated dual-history GI passes")
    require_true(d,("nativeValidationAvailable","nativeValidationEnabled","nativeValidationReadComplete"),
                 "Missing native validation")
    check(all(d["nativeValidation"+k+"Count"]==0 for k in ("Warning","Error","Corruption")),
          "Unclean validation queue")
    pp = d["postProcessActualExecution"]
    controls = dict(exposure(pp),manifest=v["manifestContentSha256"],camera=e["viewIdentity"],
                    surfaceGeneration=identity["surfaceGeneration"],adapter=TARGET,backend=backend)
    trace = ssr_trace(d,features,passes,frame,arm=="ssr")
    entry = dict(transport(d,frame,mode),frame=frame,identity=identity,updates=updates,
                 exposureStateHash=pp["exposureStateContentHash"],trace=trace)
    return controls,entry


def image(path):
    raw = path.read_bytes()
    check(raw.startswith(HEADER) and len(raw)==len(HEADER)+2560*1440*3,"Invalid 2K PPM")
    rgb = np.frombuffer(raw,np.uint8,offset=len(HEADER)).reshape(-1,3)
    y = rgb@LUMA
    check(y.max()>y.min(),"Blank or single-color image")
    return rgb


def capture(root,backend,seed,mode,arm,repeat,controls,records,samples=4):
    host = root/"baseline"
    folder = root/(f"{seed}-{arm}-{mode}"+("-repeat" if repeat else ""))
    folder.mkdir()
    args = command(host,folder,backend,seed,mode,arm,samples)
    write(folder/"command.json",args)
    entry = dict(directory=folder.name,arm=arm,mode=mode,seed=seed,repeat=repeat,validated=False,samples=samples)
    records.append(entry)
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith(("RVX_","RENDERVERSE_"))}
    try:
        with (folder/"host.log").open("xb") as log:
            subprocess.run(args,cwd=folder,env=env,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=500)
        log = (folder/"host.log").read_text(encoding="utf8",errors="replace")
        native = ("Vulkan validation layers enabled" in log and "Raytracing=true" in log if backend=="vulkan"
                  else "DX12 SwapChain created: 2560x1440" in log)
        check(native and re.findall(r"Selected GPU: ([^\r\n]+)",log)==[TARGET] and
              not re.search(r"\[(?:error|critical)\]",log,re.I),"Wrong device or unclean native log")
        doc = json.loads((folder/"report.json").read_bytes())
        actual,record = inspect(doc,host,backend,seed,mode,arm,samples)
        check(not controls or controls==actual,"Camera, jitter, exposure, manifest or GPU drift")
        controls.update(actual)
        rgb = image(folder/"frame.ppm")
        entry.update(record,validated=True)
        print(folder.name,entry["frame"],entry["rays"],entry["visible"],flush=True)
        return entry,rgb
    finally:
        entry["files"] = {k:sha(folder/k) for k in ("command.json","frame.ppm","report.json","host.log")
                          if (folder/k).is_file()}


def differences(candidate,reference):
    summary = delta(candidate,reference)
    luma = (candidate.astype(np.float32)-reference)@LUMA
    return dict(rgb=summary,blueMae=summary["mae"][2],blueBias=summary["mean"][2],
                lumaMae=float(np.abs(luma).mean(dtype=np.float64)),
                lumaBias=float(luma.mean(dtype=np.float64)),lumaMax=float(np.abs(luma).max()))


def compare(first,second):
    a,ref = first
    b,test = second
    check(a["seed"]==b["seed"] and a["mode"]==b["mode"] and
          a["identity"]["sceneRevision"]==b["identity"]["sceneRevision"] and
          a["identity"]["surfaceGeneration"]==b["identity"]["surfaceGeneration"],
          "Unmatched seed, scene revision or surface")
    diffs = {k:b[k]-a[k] for k in COUNTERS}
    return dict(before=a["directory"],after=b["directory"],beforeFrame=a["frame"],afterFrame=b["frame"],
                counterDelta=diffs,countersExact=not any(diffs.values()),display=differences(test,ref))


def schedule(index):
    for j,mode in enumerate(MODES):
        order = ARMS if (index+j)%2==0 else ARMS[::-1]
        for arm in order:
            yield mode,arm,False
        if index==0 and mode=="moved":
            for arm in order[::-1]:
                yield mode,arm,True


def evaluate(root,backend,seed,index,controls,records):
    captures,noise = {},{}
    for mode,arm,repeat in schedule(index):
        current = capture(root,backend,seed,mode,arm,repeat,controls,records)
        if repeat:
            noise[arm] = compare(captures[arm,mode],current)
        else:
            captures[arm,mode] = current
    toggles = {m:compare(captures["control",m],captures["ssr",m]) for m in MODES}
    check(all(r["display"]["rgb"]["pixels"]>0 for r in toggles.values()),"No display effect for a requested SSR mode")
    recovery = {}
    for arm in ARMS:
        endpoint = captures[arm,"moved"][1]
        scores = {m:differences(captures[arm,m][1],endpoint) for m in ("both","jump","sweep","settle")}
        check(scores["both"]["blueMae"]>0 and scores["both"]["lumaMae"]>0,"No point light response")
        recovery[arm] = dict(endpoint=captures[arm,"moved"][0]["directory"],errors=scores,
                             monotone={k:scores["jump"][k]>scores["sweep"][k]>scores["settle"][k]
                                       for k in ("lumaMae","blueMae")})
    return dict(seed=seed,ssrMinusControl=toggles,repeat=noise,recovery=recovery)


def main(tag,backend):
    check(Path.cwd().resolve()==ROOT and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,39}",tag),
          "Use a fresh checkout-local G3 tag")
    root = HOME/tag
    root.mkdir()
    controls,rows,records = {},[],[]
    report = dict(schema="RVX.G3.LayerSSR.v1",backend=backend,status="invalid",passed=False,
                  controls=controls,rows=rows,evidence=records,runner=sha(Path(__file__)),
                  scope="Layered 4 spp beauty at 2560x1440. RGB and Rec.709 luma in 8-bit display codes.",
                  recoveryTicks=dict(jump=0,sweep=20,settle=60),
                  interpretation="Each arm uses its own static moved endpoint. Repeat noise is measured only at seed 2603 moved. No timing or physical accuracy claim.")
    try:
        pins = catalog(root,backend,shared=True)
        check(pins["sharedRoot"] and set(pins["binaries"])=={"baseline"},"Expected a single shared host")
        report["inputs"] = sha(root/"inputs.json")
        verify(root,pins)
        for i,seed in enumerate(SEEDS):
            rows.append(evaluate(root,backend,seed,i,controls,records))
        check(len(records)==42 and all(r["validated"] and len(r["files"])==4 for r in records),
              "Incomplete layered room series")
        for item in records:
            directory = root/item["directory"]
            check(all(sha(directory/k)==v for k,v in item["files"].items()),"Output changed: "+directory.name)
        verify(root,pins)
        check(sha(root/"inputs.json")==report["inputs"] and sha(Path(__file__))==report["runner"],
              "Measurement code or input manifest changed")
        paired = [r for row in rows for r in row["ssrMinusControl"].values()]
        report["counterMismatchPairs"] = sum(not r["countersExact"] for r in paired)
        report["maxAbsoluteCounterDelta"] = {k:max(abs(r["counterDelta"][k]) for r in paired) for k in COUNTERS}
        report["meanDisplayChange"] = {k:sum(r["display"][k] for r in paired)/len(paired)
                                        for k in ("lumaMae","blueMae")}
        report["recoveryMeans"] = {a:{m:{k:sum(r["recovery"][a]["errors"][m][k] for r in rows)/len(rows)
                                         for k in ("lumaMae","blueMae")} for m in ("both","jump","sweep","settle")}
                                   for a in ARMS}
        for key in ("lumaMae","blueMae"):
            moved = rows[0]["ssrMinusControl"]["moved"]["display"][key]
            noise = max(rows[0]["repeat"][a]["display"][key] for a in ARMS)
            report.setdefault("movedSignalVsRepeat",{})[key] = dict(signal=moved,maxRepeat=noise,
                                                                    exceedsRepeat=moved>noise)
        report.update(status="measured",passed=True)
        print(report["meanDisplayChange"],report["movedSignalVsRepeat"],flush=True)
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        write(root/"result.json",report)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--backend",choices=("dx12","vulkan"),required=True)
    main(**vars(parser.parse_args()))

"""One registered Gorge sampling arm, compared with its forced Graphics replay."""
import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import subprocess
import time

import gorge_inputs as inputs
import gorge_plan_repeats as repeats
import gorge_sampling as audit
import history_parity as history
import matrix
import scene_transport as scene
from matrix import checked_bytes, digest, expect, parse, require, uint
from scene_outliers import HOME


STEM = audit.STEM
IMAGE,REPORT,NATIVE,LOG,WINDOW,LAUNCH = (STEM+s for s in
    (".ppm",".json","-native.json",".log","-window.json","-launch.json"))
IMAGES = [STEM+"-frame-898.ppm",STEM+"-frame-899.ppm",IMAGE]
FILES = {REPORT,NATIVE,LOG,WINDOW,LAUNCH,*IMAGES}
SWITCH = "--scene-gi-graphics-only"
QUEUE = "RVX_SCENE_GI_SELECTION_QUEUE"
FORCED = "RVX_SCENE_GI_GRAPHICS_ONLY"
QUEUE_LINE = re.compile(inputs.replay.PREFIX+QUEUE+r" frame=([1-9][0-9]*) request=([1-3]) queue=([01])")
MODE_LINE = re.compile(inputs.replay.PREFIX.replace("RENDER","CORE")+FORCED+r" enabled=1")


def now():
    return datetime.now(timezone.utc).isoformat()


def proof(raw,arm,frames,seed,forced):
    found,other,modes = {},[],0
    for i,line in enumerate(raw.decode("utf-8-sig",errors="replace").splitlines(),1):
        if QUEUE in line:
            match = QUEUE_LINE.fullmatch(line)
            require(match,f"Malformed queue marker on line {i}")
            frame,request,queue = map(int,match.groups())
            require(request not in found,f"Repeated queue request {request}")
            found[request] = dict(frame=frame,request=request,queue=queue)
        elif FORCED in line:
            require(MODE_LINE.fullmatch(line),f"Malformed Graphics switch on line {i}")
            modes += 1
        else:
            other.append(line)
    require(modes == int(forced),"Missing, duplicate or unrequested Graphics switch")
    require(set(found)=={1,2,3},"Missing selection queue evidence")
    for row in frames:
        entry = found[row["requestId"]]
        expect(entry,frame=row["frameSequence"],request=row["requestId"])
        require(not forced or entry["queue"]==0,f"Expected Graphics for request {row['requestId']}")
    # The queue marker shares its prefix with the existing four-slot proof.
    # Pass only its other records to that validator after checking the new rows.
    result = repeats.same_frame("\n".join(other).encode(),arm,frames,seed)
    result.update(graphicsOnly=forced,queues=[found[i] for i in (1,2,3)])
    return result


def retarget(args,original,root,arm,shader):
    require(arm in repeats.ARMS,"Unexpected sharing arm")
    expected = ["--sample",audit.NAME,"--backend","vulkan","--cooked-shader-root",str(shader),
                "--pipeline","deferred","--render-path","direct","--quality","high","--view","walkthrough",
                "--smoke","--frames","900","--capture-tick","900","--fixed-delta","0.0166666666666667",
                "--wait-ready","--ready-timeout-ms",1200000,"--ready-max-frames","2400",
                "--width","2560","--height","1440","--screenshot",str(original/IMAGE),"--report",str(original/REPORT),
                "--diagnostics","--validation","--showcase-profile","realtime","--scene-gi","diffuse",
                "--scene-gi-samples","1"]
    if arm=="both":
        expected.extend(("--scene-gi-mask","alpha"))
    expected.extend(("--scene-gi-probes","--scene-gi-mask-audit","--capture-window","3","--borderless-window"))
    require(args==expected and type(args[args.index("--ready-timeout-ms")+1]) is int,"Unexpected source command")
    result = args.copy()
    for option,name in (("--screenshot",IMAGE),("--report",REPORT)):
        result[result.index(option)+1] = str(root/name)
    return result+[SWITCH]


def execute(root,launch):
    # Use the same native working directory and validation report routing as
    # CaptureRealScenes. Nothing in the saved command selects another binary.
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith("RVX_")}
    env.update(launch["environment"])
    start = time.monotonic()
    launch["startedAtUtc"] = now()
    try:
        with (root/LOG).open("xb") as out:
            with subprocess.Popen([str(scene.EXE),*map(str,launch["arguments"])],cwd=scene.EXE.parent,env=env,
                                  stdout=out,stderr=subprocess.STDOUT,creationflags=subprocess.CREATE_NO_WINDOW) as child:
                launch.update(processId=child.pid,processStartedAtUtc=now())
                try:
                    launch["exitCode"] = child.wait(timeout=launch["readyTimeoutMs"]/1000+120)
                except subprocess.TimeoutExpired:
                    launch["timedOut"] = True
                    raise
                finally:
                    if child.poll() is None:
                        child.kill()
                        child.wait(timeout=10)
                    launch["processExitedAtUtc"] = now()
        require(launch["exitCode"]==0,"Graphics-only sample failed")
    finally:
        launch["processElapsedMs"] = round((time.monotonic()-start)*1000)
        matrix.write_output(root/LAUNCH,launch)


def validate_window(root,rows,report,arm,pins):
    temporal = audit.temporal
    view,d = report["visualContractReceipt"],report["renderDiagnostics"]
    frame = uint(report,"presentedFrameSequence",minimum=900)
    audit.validate_frames(rows,arm)
    revision = 1
    for i,(row,image) in enumerate(zip(rows,IMAGES,strict=True)):
        expect(row,image=image,requestId=i+1,frameSequence=frame-2+i,sceneGISamplingFlags=audit.ARMS[arm])
        temporal.validate_history(row,i)
        temporal.same_positive("epoch",row["temporalEpoch"],d["temporalEpoch"])
        for key,field in (("surfaceGeneration","captureSurfaceGeneration"),("configurationRevision","captureConfigurationRevision"),
                          ("sceneRuntimeId","captureSceneRuntimeId"),("cameraIdentity","captureCameraEntityPacked")):
            temporal.same_positive(key,row[key],view[field])
        revision = uint(row,"sourceSceneRevision",minimum=revision)
        for key in ("drawPlanHash","transparentOrderHash","transparentDraws"):
            uint(row,key)
        if row["executedObjectIdHash"] is not None:
            uint(row,"executedObjectIdHash",minimum=1)
        temporal.jitter(row["jitterX"])
        temporal.jitter(row["jitterY"])
        require(temporal.sha(row["imageSha256"])==pins[image],"Window image changed")
    expect(view,captureSceneRevision=revision)
    temporal.validate_final_frame(rows,report)


def validate_capture(root,launch,study,product,arm,regular,pins):
    temporal = audit.temporal
    report = parse(checked_bytes(root/REPORT,pins[REPORT]))
    native = parse(checked_bytes(root/NATIVE,pins[NATIVE]))
    window = parse(checked_bytes(root/WINDOW,pins[WINDOW]))
    expect(window,schema="RVX.TemporalCaptureWindow",schemaVersion=1,width=2560,height=1440)
    rows = window["frames"]
    raw = checked_bytes(root/LOG,pins[LOG])
    scene.check_log(raw.decode("utf-8-sig","replace"),"vulkan")
    require(matrix.check_log(root/LOG)==pins[LOG],"Graphics log changed")
    scene.check_native(native,"vulkan")
    d = report["renderDiagnostics"]
    temporal.validate_native(native,d,"vulkan")
    expect(report,assetId=scene.SCENES[audit.NAME][0],assetLoaded=True,diagnostics=True,
           screenshotPath=str(root/IMAGE),validationRunId=launch["runId"])
    expect(report["readiness"],minimumFrames=900,maximumFrames=2400,timeoutMs=1200000)
    expect(report["visualContractReceipt"],manifestContentSha256=product["manifestSha256"],
           fixedTimeNumerator=1,fixedTimeDenominator=60)
    expect(d,sceneGISamplingFlags=audit.ARMS[arm],renderSceneObjectCount=scene.SCENES[audit.NAME][2][0],
           renderSceneLightCount=1,renderSceneValueLightCount=1,materialUsedFallback=False,
           directionalShadowSamplingEnabled=True,directionalShadowOutputReady=True)
    # Reuse the acquisition checks for the common launch only after requiring
    # the exact final switch. This projection is never saved as a launch.
    require(launch["arguments"][-1]==SWITCH and launch["arguments"].count(SWITCH)==1,"Wrong Graphics request")
    result = dict(scene=audit.NAME,pipeline="deferred",runId=launch["runId"],report=str(root/REPORT),
                  catalog=product["catalog"],deterministicSeed=product["fixedTime"]["deterministicSeed"],
                  roomGI=False,diffuseGIFeatureId=13,screenSpaceReflections=False,sceneGIRequest="diffuse",
                  sceneGISamples=1,sceneGISamplingFlags=audit.ARMS[arm],sceneGI=d["sceneGI"],
                  presentedFrameSequence=report["presentedFrameSequence"],
                  submission=dict(tier="Direct",directOpaqueDraws=d["gpuDrivenOpaqueDirectDrawCount"],
                      indirectOpaqueBatches=0,indirectOpaquePackets=0,executedOpaqueDraws=d["opaqueExecutedDrawCount"]))
    observed = dict(study,runId=root.name,results=[result])
    temporal.validate_launch(dict(launch,arguments=launch["arguments"][:-1]),observed,result,report,STEM,
                             sampling_flags=audit.ARMS[arm])
    temporal.validate_presentation(observed,result,report)
    validate_window(root,rows,report,arm,pins)
    temporal.validate_submission(observed,report,rows)
    temporal.validate_scene_history(observed,result,report,rows,sampling_flags=audit.ARMS[arm])
    matrix.asset_location(report,product["catalog"],declared_root=product["package"],manifest=product["manifest"])
    assets = history.check_assets(report,Path(product["package"]))
    require(sorted(assets)==product["assetIds"],"Missing Gorge assets")
    shader = inputs.SHADER_BASE/"Vulkan"
    proof_hash = history.check_shaders(study,shader,dict(inventorySha256=regular["shaderInventorySha256"]),False)
    require(proof_hash==product["shaderFixtureSha256"],"Shader generation changed")
    execution = report["visualContractReceipt"]["renderExecutionReceipt"]
    scene.check_history(execution,d,rows[-1]["frameSequence"])
    expect(execution["lighting"],csmExecutionReady=True,iblExecutionReady=True)
    expect(execution["deferredOpaque"],available=True,status="completed",executedPacketCount=rows[-1]["opaqueDraws"])
    expect(d,vegetationVelocityDraws=rows[-1]["vegetationVelocityDraws"])
    route = audit.event.route(report)
    require(route["chunks"]==64 and abs(route["elapsedSeconds"]-15)<.001 and route["cumulativeMeshLODSwitches"]>0,
            "Wrong walkthrough endpoint")
    forced = dict(run=root.name,frames=rows,assets=assets,route=route,sourceCommit=study["sourceCommit"],
                  shaderInventorySha256=regular["shaderInventorySha256"],shaderFixtureSha256=proof_hash,
                  profileHash=uint(execution,"profileHash",minimum=1),passes=audit.raster_passes(execution,arm),
                  finalRasterWork={k:uint(d,k) for k in regular["finalRasterWork"]},
                  finalViewIdentity=execution["viewIdentity"],finalFrameIdentity=execution["frameIdentity"])
    return forced,proof(raw,arm,rows,product["fixedTime"]["deterministicSeed"],True)


def compare_frame(x,y,a,b,ordinary,forced,display,arm,changed_inputs):
    expect(x,tick=y["tick"],requestId=y["requestId"])
    expect(ordinary,frame=x["frameSequence"],request=x["requestId"])
    expect(forced,frame=y["frameSequence"],request=y["requestId"],queue=0)
    left,right = x["incidentInputs"],y["incidentInputs"]
    expect(right,flags=left["flags"],seed=left["seed"],tick=left["tick"])
    hashes = {key:[left[key],right[key]] for key in inputs.DIGESTS}
    hashes["constants"] = [a["slots"][0]["constants"],b["slots"][0]["constants"]]
    checks = {k:p==q for k,(p,q) in hashes.items()}
    work = audit.matched_frame(x,y)
    xs,ys = x["sceneGI"],y["sceneGI"]
    xp,yp = xs["sampling"],ys["sampling"]
    receivers = {k:yp[k]-xp[k] for k in ("tracedReceivers","sharedReceivers")}
    candidates = {k:yp[k]-xp[k] for k in audit.CANDIDATES}
    paths = {k:y["diffuseGI"][k]-x["diffuseGI"][k] for k in ("rays","hits","reflectedRays")}
    paths.update({k:ys[k]-xs[k] for k in scene.WORK if k!="receivers"})
    checks.update(work=not changed_inputs and not work,
                  receivers=not any(receivers.values()) and xp["sharedReceivers"]>0,
                  candidates=not any(candidates.values()) and xp["maskCandidates"]>0 and
                             (xp["fastMaskCandidates"]>0)==(arm=="both"),
                  paths=not any(paths.values()) and xs["shadowVisible"]>0,
                  display=display["differentPixels"]==0 and display["nonEmpty"])
    layers = [k for k in repeats.ORDER if not checks[k]]
    return dict(tick=x["tick"],effectTick=left["tick"],request=x["requestId"],
                regularFrame=x["frameSequence"],graphicsFrame=y["frameSequence"],
                regularQueue=ordinary["queue"],graphicsQueue=forced["queue"],
                queueChanged=ordinary["queue"]!=forced["queue"],checks=checks,
                hashes=hashes,workDifferences=work,receiverDelta=receivers,candidateDelta=candidates,
                pathDelta=paths,display=display,differentLayers=layers,firstDifference=next(iter(layers),None),
                sameFramePassed=a["passed"] and b["passed"],crossProcessPassed=not layers,
                passed=not layers and a["passed"] and b["passed"])


def compare(regular,graphics,first,second,arm,root):
    changed = audit.matched_inputs(regular,graphics)
    if regular["finalViewIdentity"]!=graphics["finalViewIdentity"]:
        changed.append("viewIdentity")
    if regular["passes"]!=graphics["passes"]:
        changed.append("passes")
    frames = []
    for x,y,a,b,q,r in zip(regular["frames"],graphics["frames"],first["frames"],second["frames"],
                           first["queues"],second["queues"],strict=True):
        display = inputs.display_delta(audit.read_rgb(regular,x),
            scene.image_bytes(root/y["image"],y["imageSha256"]).reshape(1440,2560,3))
        frames.append(compare_frame(x,y,a,b,q,r,display,arm,changed))
    changed_ticks = [f["tick"] for f in frames if f["queueChanged"]]
    return dict(inputDifferences=changed,frames=frames,queueChanged=changed_ticks==list(audit.TICKS),
                changedTicks=changed_ticks,queueContrastAvailable=bool(changed_ticks),
                workMatched=all(f["checks"]["work"] for f in frames),
                sameFramePassed=first["passed"] and second["passed"],
                crossProcessPassed=all(f["crossProcessPassed"] for f in frames),
                failedTicks=[f["tick"] for f in frames if not f["passed"]])


def run(prefix,api,arm,output):
    require(os.name=="nt" and api=="vulkan" and arm in repeats.ARMS and
            re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*",prefix),"Invalid Graphics control selection")
    name = f"{prefix}-graphics-{arm}-{api}"
    root = output.absolute()
    require(root==HOME/name and root.parent.resolve(strict=True)==HOME and not root.exists(),"Expected a new control directory")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    feature, = [f for f in ledger["features"] if f["id"]=="gfx-24"]
    task, = [t for t in feature["verification"] if t["id"]==name]
    expect(task,required=True,expectedArtifact=(root/"receipt.json").relative_to(scene.ROOT).as_posix())
    require(task["command"].endswith(f"gorge_graphics_control.py --prefix {prefix} --backend {api} "
                                     f"--arm {arm} --output build/RVXBatch01/{name}"),"Unexpected registered launch")
    root.mkdir()
    result = dict(schema="RVX.GorgeGraphicsControl.v1",runId=name,prefix=prefix,backend=api,arm=arm,
                  startedAtUtc=now(),evidenceComplete=False,passed=False,visualApproval=False,
                  performanceQualification=False,errors=[],scope="One audited sharing arm, ticks 898–900. "
                  "Queue evidence describes selection only. A change to Graphics also affects other passes. "
                  "Observed deltas do not establish a specific scheduling or hardware cause.")
    try:
        product = result["product"] = inputs.archive(prefix,api,ledger)
        seed = uint(product["fixedTime"],"deterministicSeed",32,1)
        source = f"{prefix}-window-{arm}-{api}"
        original,study,pin = audit.study_for(source,api,arm,ledger)
        regular = result["regular"] = audit.capture(source,api,arm,ledger,product)
        expect(regular,studySha256=pin,shaderFixtureSha256=product["shaderFixtureSha256"])
        first = result["regularProof"] = proof(checked_bytes(original/LOG,regular["logSha256"]),
                                              arm,regular["frames"],seed,False)
        old = parse(checked_bytes(original/LAUNCH,regular["launchSha256"]))
        expect(old,runId=source+"-"+STEM,executableSha256=study["executableSha256"],exitCode=0,
               readyTimeoutMs=1200000,sceneGISamplingFlags=audit.ARMS[arm])
        args = retarget(old["arguments"],original,root,arm,inputs.SHADER_BASE/"Vulkan")
        run_id = name+"-"+STEM
        env = dict(RVX_VALIDATION_RUN_ID=run_id,RVX_VALIDATION_SOURCE_COMMIT=study["sourceCommit"],
                   RVX_VALIDATION_PRESET=study["preset"],RVX_VULKAN_VALIDATION_REPORT_PATH=str(root/NATIVE))
        launch = dict(runId=run_id,arguments=args,environment=env,executable=str(scene.EXE),
                      executableSha256=old["executableSha256"],workingDirectory=str(scene.EXE.parent),
                      timedOut=False,readyTimeoutMs=old["readyTimeoutMs"],sceneGISamplingFlags=audit.ARMS[arm])
        execute(root,launch)
        require({p.name for p in root.iterdir()}==FILES,"Incomplete Graphics control inventory")
        pins = {name:digest(checked_bytes(root/name)) for name in sorted(FILES)}
        require(launch==parse(checked_bytes(root/LAUNCH,pins[LAUNCH])),"Changed launch")
        graphics,second = validate_capture(root,launch,study,product,arm,regular,pins)
        result.update(graphics=graphics,graphicsProof=second)
        result.update(compare(regular,graphics,first,second,arm,root))
        expect(product,**audit.product())
        require(pins=={k:digest(checked_bytes(root/k)) for k in pins},"Graphics evidence changed during audit")
        result["evidenceComplete"] = True
        result["passed"] = result["sameFramePassed"] and result["crossProcessPassed"] and result["queueChanged"]
    except Exception as exc:
        result["errors"].append(f"{type(exc).__name__}: {exc}")
        raise
    finally:
        result["finishedAtUtc"] = now()
        result["sha256"] = {p.name:digest(checked_bytes(p)) for p in root.iterdir() if p.is_file()}
        matrix.write_output(root/"receipt.json",result)
    print(name,"queue changed:",result["changedTicks"],"mismatched:",result["failedTicks"])
    if not result["passed"]:
        raise SystemExit(1)


if __name__=="__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix",required=True)
    parser.add_argument("--backend",choices=["vulkan"],required=True)
    parser.add_argument("--arm",choices=repeats.ARMS,required=True)
    parser.add_argument("--output",type=Path,required=True)
    options = parser.parse_args()
    run(options.prefix,options.backend,options.arm,options.output)

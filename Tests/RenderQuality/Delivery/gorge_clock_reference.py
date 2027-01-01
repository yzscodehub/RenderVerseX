"""No-validation screenshot control for the Gorge timing discrepancy. Never native qualification."""
import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import subprocess
import time

import numpy as np

import gorge_sampling as optical
import gorge_sampling_cost as timing
import history_parity as history
import matrix
import scene_transport as scene
from matrix import checked_bytes, digest, expect, parse, require, uint
from scene_outliers import HOME, registered


STEM = optical.STEM
IMAGES = [STEM + suffix + ".ppm" for suffix in ("-frame-898", "-frame-899", "")]
SAMPLE = STEM + ".json"
WINDOW = STEM + "-window.json"
FILES = {"launch.json","stdout.log","stderr.log",SAMPLE,WINDOW,*IMAGES}
SCOPE = ("Offline screenshot control only. Native validation, diagnostics and mask audit are off. "
         "The screenshot and window requests replace benchmark collection. No native or timing qualification.")


def now():
    return datetime.now(timezone.utc).isoformat()


def context(prefix, api):
    timing.schedule(prefix,api)
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    feature, = [f for f in ledger["features"] if f["id"] == "gfx-24"]
    gate,pin,_ = timing.optical_gate(prefix,api,ledger,feature)
    return ledger,feature,gate,pin


def control_id(prefix, api, arm):
    return f"{prefix}-clock-view-{arm}-{api}"


def control_args(original, root):
    args = original.copy()
    for flag in ("--assessment-profile","--assessment-report","--benchmark-frame-series"):
        require(args.count(flag)==1,"Not a benchmark launch: "+flag)
        i = args.index(flag)
        del args[i:i+2]
    for flag in ("--report","--frames","--no-validation","--smoke","--wait-ready"):
        require(args.count(flag)==1,"Missing original argument: "+flag)
    require(not set(args).intersection(("--validation","--diagnostics","--scene-gi-mask-audit","compare",
            "--capture-window","--capture-tick","--screenshot","--fixed-delta")), "Unexpected capture overrides")
    args[args.index("--report")+1] = str(root/SAMPLE)
    start = args.index("--frames")
    require(args[start+1] == "840","Wrong benchmark window")
    args[start:start+2] = ["--frames","900","--capture-tick","900","--capture-window","3",
                           "--screenshot",str(root/IMAGES[-1])]
    return args


def launch_for(prefix,api,arm,root,feature,gate,optical_pin,benchmark=None):
    label = control_id(prefix,api,arm)
    require(root == HOME/label, "Expected a new run-specific clock view directory")
    task, = [t for t in feature["verification"] if t["id"] == label]
    expect(task,required=True,expectedArtifact=(root/"receipt.json").relative_to(scene.ROOT).as_posix())
    require(task["command"].endswith(f"gorge_clock_reference.py capture --prefix {prefix} --backend {api} "
                                     f"--arm {arm} --output build/RVXBatch01/{label}"),"Wrong capture registration")
    source = f"{prefix}-cost-{api}-1-{arm}"
    if benchmark is None:
        benchmark,_ = timing.read_round(feature,api,1,arm,source,gate["product"],gate["observations"][arm])
    expect(benchmark,study=source,arm=arm,round=1)
    directory = scene.BUILD/"ShowcasePerformance"/source/f"{optical.NAME}-pair-1-{api}"
    launch = parse(checked_bytes(directory/"launch.json",benchmark["evidenceSha256"]["launch.json"]))
    expect(launch,exitCode=0,timedOut=False,executable=str(scene.EXE))
    env = dict(launch["environment"], RVX_VALIDATION_RUN_ID=label)
    return dict(schema="RVX.GorgeClockLaunch.v1",runId=label,arm=arm,backend=api,sourceRunId=benchmark["runId"],
                opticalSha256=optical_pin,sourceSummarySha256=benchmark["summarySha256"],
                sourceEvidenceSha256=benchmark["evidenceSha256"],workingDirectory=str(scene.EXE.parent),
                arguments=control_args(launch["arguments"],root),environment=env,nativeValidation=False,
                **{k:launch[k] for k in ("executable","executableSha256","shaderRoot","shaderInventorySha256",
                                         "shaderFixtureSha256","catalogSha256","manifestSha256")})


def check_logs(root,pins):
    for file in ("stdout.log","stderr.log"):
        require(matrix.check_log(root/file,require_adapter=file=="stdout.log")==pins[file],"Changed log")
    log = checked_bytes(root/"stdout.log",pins["stdout.log"]).decode("utf-8-sig","replace")
    require(re.findall(r"Selected GPU: ([^\r\n]+)",log)==[matrix.GPU],"Incorrect GPU selection")
    require("RenderVerseX Engine Shutdown Complete" in log and "RenderVerseX Logger Shutdown" in log,
            "Incomplete engine shutdown")


def capture(prefix,api,arm,output):
    root = output.absolute()
    require(os.name=="nt" and root.parent.resolve(strict=True)==HOME and not root.exists(),
            "Expected a fresh Windows clock view directory")
    _,feature,gate,pin = context(prefix,api)
    launch = launch_for(prefix,api,arm,root,feature,gate,pin)
    root.mkdir()
    matrix.write_output(root/"launch.json",launch)
    info = dict(schema="RVX.GorgeClockReceipt.v1",runId=root.name,backend=api,arm=arm,scope=SCOPE,
                nativeValidation=False,visualApproval=False,performanceQualification=False,
                passed=False,startedAtUtc=now(),timedOut=False)
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith("RVX_")}
    env.update(launch["environment"])
    start = time.monotonic()
    try:
        with (root/"stdout.log").open("xb") as stdout, (root/"stderr.log").open("xb") as stderr:
            with subprocess.Popen([launch["executable"],*launch["arguments"]], cwd=launch["workingDirectory"],
                                  env=env,stdout=stdout,stderr=stderr,creationflags=subprocess.CREATE_NO_WINDOW) as child:
                info.update(processStartedAtUtc=now(),processId=child.pid)
                try:
                    info["exitCode"] = child.wait(timeout=660)
                except subprocess.TimeoutExpired:
                    info["timedOut"] = True
                    raise
                finally:
                    if child.poll() is None:
                        child.kill()
                        child.wait(timeout=10)
                    info.update(processExitedAtUtc=now(),elapsedMs=(time.monotonic()-start)*1000)
        require(info["exitCode"]==0,"Capture process failed")
        require({p.name for p in root.iterdir()}==FILES,"Missing or unexpected capture output")
        pins = {name:digest(checked_bytes(root/name)) for name in sorted(FILES)}
        check_logs(root,pins)
        sample = parse(checked_bytes(root/SAMPLE,pins[SAMPLE]))
        expect(sample,validationRunId=root.name,diagnostics=False,backend=api,sampleName=optical.NAME,
               screenshotPath=str(root/IMAGES[-1]),**{"pass":True})
        expect(sample["renderDiagnostics"],nativeValidationEnabled=False)
        require(optical.product()==gate["product"],"Capture deployment changed")
        info.update(passed=True,sha256=pins)
    except BaseException as error:
        info["error"] = f"{type(error).__name__}: {error}"
        info["sha256"] = {p.name:digest(checked_bytes(p)) for p in root.iterdir() if p.is_file()}
        raise
    finally:
        info["finishedAtUtc"] = now()
        matrix.write_output(root/"receipt.json",info)
    print(root.name,"offline capture completed",info["elapsedMs"],"ms")


def prior_failures(feature,prefix,api,pin):
    """Keep every unsuccessful audit, and require one complete discrepancy to reproduce."""
    base = f"{prefix}-cost-{api}-audit"
    failed,complete = [],[]
    for record in feature["evidence"]:
        name = record["verificationId"]
        if not re.fullmatch(re.escape(base)+r"(?:-r[1-9][0-9]*)?",name):
            continue
        task, = [v for v in feature["verification"] if v["id"]==name]
        path = HOME/(name+".json")
        expect(task,required=True,expectedArtifact=path.relative_to(scene.ROOT).as_posix())
        expect(record,artifact=task["expectedArtifact"],command=task["command"],exitCode=1,result="failed")
        raw = checked_bytes(path,record["artifactSha256"])
        old = parse(raw)
        expect(old,schema="RVX.GorgeSamplingCost.v1",prefix=prefix,backend=api,passed=False,
               opticalSha256=pin,performanceQualification=False)
        failed.append(dict(run=name,sha256=digest(raw),errors=old["errors"],evidenceComplete=old["evidenceComplete"]))
        if old["evidenceComplete"] is True:
            expect(old,matched=False,contrastsEligible=False,totalIntervals=8*timing.COUNT)
            complete.append(old)
    require(complete and all(doc["rounds"]==complete[0]["rounds"] for doc in complete),
            "Missing or inconsistent recorded timing discrepancy")
    return failed,complete[0]


def reproduce_rounds(prefix,api,feature,gate,prior):
    records = prior["rounds"]
    timing.check_order(records,prefix,api,datetime.fromisoformat(prior["opticalRecordedAt"]))
    evidence = {arm:[] for arm in timing.ORDER}
    reference = None
    for recorded,(n,arm,label) in zip(records,timing.schedule(prefix,api),strict=True):
        fresh,work = timing.read_round(feature,api,n,arm,label,gate["product"],gate["observations"][arm])
        expect(recorded,**fresh)
        if reference is None:
            reference = work
        require(work==reference and not fresh["opticalRasterDifferences"] and
                not recorded["configurationDifferences"] and not recorded["workloadDifferences"],
                "Timing workload is not a matched reference")
        diffs = fresh["endpoint"]["differences"]
        require(set(diffs)=={"transport"} and diffs["transport"]["rays"]["delta"]!=0,
                "Expected the original transport-only discrepancy")
        evidence[arm].append((fresh,work))
    return evidence


def validate_receipt(info,label,api,arm):
    expect(info,schema="RVX.GorgeClockReceipt.v1",runId=label,backend=api,arm=arm,scope=SCOPE,
           passed=True,timedOut=False,exitCode=0,nativeValidation=False,visualApproval=False,
           performanceQualification=False)
    require(set(info["sha256"])==FILES and "error" not in info,"Unexpected clock file inventory")
    uint(info,"processId",minimum=1)
    interval = matrix.check_time(info)
    finished = datetime.fromisoformat(info["finishedAtUtc"])
    require(finished.utcoffset()==timezone.utc.utcoffset(None) and interval[1]<=finished, "Bad receipt time")
    return interval


def validate_window(rows,sample,arm,pins):
    temporal = optical.temporal
    d,view = sample["renderDiagnostics"],sample["visualContractReceipt"]
    frame = uint(sample,"presentedFrameSequence",minimum=900)
    require(type(rows) is list and len(rows)==3,"Expected three clock frames")
    timing.check_flags(d,arm)
    last_revision = 1
    for index,(tick,row,name) in enumerate(zip(optical.TICKS,rows,IMAGES,strict=True)):
        timing.check_flags(row,arm)
        expect(row,tick=tick,requestId=index+1,frameSequence=frame+index-2,image=name,
               sceneGIRequest="diffuse",sceneGISamples=1,historySampled=True,historyCommitted=True,
               historyResetReasons=0,taaExecuted=True,aoExecuted=True,aoConsumed=True,iblExecuted=True,
               fallbackUsed=False,localShadowDraws=0)
        require(matrix.checksum(row["imageSha256"],name)==pins[name],"Unbound window image")
        temporal.validate_history(row,index)
        temporal.same_positive("epoch",row["temporalEpoch"],d["temporalEpoch"])
        for key,target in (("configurationRevision","captureConfigurationRevision"),
                           ("surfaceGeneration","captureSurfaceGeneration"),("cameraIdentity","captureCameraEntityPacked"),
                           ("sceneRuntimeId","captureSceneRuntimeId")):
            temporal.same_positive(key,row[key],view[target])
        last_revision = uint(row,"sourceSceneRevision",minimum=last_revision)
        for k in ("visibleObjects","opaqueDraws","shadowDraws","vegetationVelocityDraws"):
            uint(row,k,minimum=1)
        for k in ("transparentDraws","transparentOrderHash","drawPlanHash"):
            uint(row,k)
        if row["executedObjectIdHash"] is not None:
            uint(row,"executedObjectIdHash",minimum=1)
        temporal.jitter(row["jitterX"])
        temporal.jitter(row["jitterY"])
        uint(row["sceneGI"],"shadowVisible",minimum=1)
        temporal.validate_scene_counters(row["sceneGI"],row["diffuseGI"],row["frameSequence"],"diffuse",1,
                                         sampling_flags=timing.FLAGS[arm] or None)
    expect(view,captureSceneRevision=last_revision)
    temporal.validate_final_frame(rows,sample)


def verify_sample(sample,launch,rows,arm,gate,root,pins):
    temporal = optical.temporal
    product = gate["product"]
    native = gate["observations"][arm]
    expect(sample,diagnostics=False,screenshotPath=str(root/IMAGES[-1]),assetLoaded=True,assetId=scene.SCENES[optical.NAME][0])
    expect(sample["assessment"],enabled=False,reportPath="")
    expect(sample["readiness"],waitRequested=True,ready=True,minimumFrames=900,maximumFrames=2400,timeoutMs=600000)
    d = sample["renderDiagnostics"]
    expect(d,nativeValidationEnabled=False,nativeValidationReadComplete=False,nativeValidationWarningCount=0,
           nativeValidationErrorCount=0,nativeValidationCorruptionCount=0,materialUsedFallback=False,
           directionalShadowSamplingEnabled=True,directionalShadowOutputReady=True)
    require("sceneGIExecutionReceipt" not in d, "Unexpected benchmark-only receipt")
    expect(sample["runtimeComposition"],cookedShaderRoot=launch["shaderRoot"],cookedResourceRoot=product["package"],
           runtimeOnlyComposition=True,qualifiedCookedShaderProvider=True,cookedResourcePolicy=True,
           sourceShaderFallbackEnabled=False)
    matrix.asset_location(sample,product["catalog"],declared_root=product["package"],manifest=product["manifest"])
    require(history.check_assets(sample,Path(product["package"]))==native["assets"], "Wrong loaded clock assets")
    view = sample["visualContractReceipt"]
    expect(view,manifestContentSha256=product["manifestSha256"],fixedTimeNumerator=1,fixedTimeDenominator=60)
    execution = view["renderExecutionReceipt"]
    frame = uint(sample,"presentedFrameSequence",minimum=900)
    # Adapt the verified launch and observed sample to the temporal validators.
    # No native validation result is constructed or consumed for this control.
    item = dict(runId=launch["runId"],scene=optical.NAME,pipeline="deferred",roomGI=False,
                deterministicSeed=product["fixedTime"]["deterministicSeed"],presentedFrameSequence=frame,
                diffuseGIFeatureId=13,screenSpaceReflections=False,sceneGIRequest="diffuse",sceneGISamples=1,
                sceneGI=d["sceneGI"],submission=dict(tier="Direct",directOpaqueDraws=d["gpuDrivenOpaqueDirectDrawCount"],
                    indirectOpaqueBatches=0,indirectOpaquePackets=0,executedOpaqueDraws=d["opaqueExecutedDrawCount"]))
    study = dict(backend=launch["backend"],showcaseProfile="realtime",renderPath="direct",view="walkthrough",
                 sourceCommit=native["sourceCommit"],preset=matrix.PRESET,captureTick=900,sceneGI="diffuse",
                 sceneGISamples=1,roomGI=False,roomGIView="beauty",roomGISeed=None,roomExposureEV100=None,
                 shortDiagnostic=False,results=[item])
    temporal.validate_presentation(study,item,sample)
    validate_window(rows,sample,arm,pins)
    temporal.validate_submission(study,sample,rows)
    temporal.validate_scene_history(study,item,sample,rows,sampling_flags=timing.FLAGS[arm] or None)
    scene.check_history(execution,d,frame)
    expect(execution["lighting"],csmExecutionReady=True,iblExecutionReady=True)
    expect(execution["deferredOpaque"],available=True,status="completed",executedPacketCount=rows[-1]["opaqueDraws"])
    expect(d,vegetationVelocityDraws=rows[-1]["vegetationVelocityDraws"])
    passes = {str(k):v for k,v in optical.raster_passes(execution,arm).items()}
    return dict(run=launch["runId"],frames=rows,route=optical.event.route(sample),passes=passes,
                finalFrameIdentity=execution["frameIdentity"],finalViewIdentity=execution["viewIdentity"],
                profileHash=uint(execution,"profileHash",minimum=1),
                work={k:uint(d,k) for k in (*native["finalRasterWork"],"renderSceneObjectCount","renderSceneLightCount",
                                           "renderSceneValueLightCount","vegetationVelocityDraws","transparentExecutedDrawCount")})


def read_control(prefix,api,arm,ledger,feature,gate,pin,rounds):
    label = control_id(prefix,api,arm)
    root = HOME/label
    info,receipt_pin = registered(root/"receipt.json",ledger,label)
    interval = validate_receipt(info,label,api,arm)
    require({p.name for p in root.iterdir()}==FILES|{"receipt.json"},"Unexpected clock evidence")
    pins = info["sha256"]
    for name in FILES:
        checked_bytes(root/name,pins[name])
    check_logs(root,pins)
    launch = parse(checked_bytes(root/"launch.json",pins["launch.json"]))
    original = launch_for(prefix,api,arm,root,feature,gate,pin,rounds[0][0])
    require(json.dumps(launch,sort_keys=True)==json.dumps(original,sort_keys=True),"Unmatched clock launch")
    sample = parse(checked_bytes(root/SAMPLE,pins[SAMPLE]))
    window = parse(checked_bytes(root/WINDOW,pins[WINDOW]))
    expect(window,schema="RVX.TemporalCaptureWindow",schemaVersion=1,width=2560,height=1440)
    observed = verify_sample(sample,launch,window["frames"],arm,gate,root,pins)
    observed.update(receiptSha256=receipt_pin,sha256=pins,started=info["processStartedAtUtc"],
                    exited=info["processExitedAtUtc"],sourceRunId=launch["sourceRunId"])
    return observed,interval


def counters(row):
    return timing.transport(row["sceneGI"],row["diffuseGI"])


def timing_deltas(observation, rounds):
    rows = observation["frames"]
    compared = []
    for record,work in rounds:
        end = record["endpoint"]
        changes = dict(transport=timing.changes(end["transport"],counters(rows[-1])),
                       finalWork=timing.changes(end["work"],observation["work"]),
                       raster=timing.optical_work(work,rows))
        compared.append(dict(runId=record["runId"],round=record["round"],summarySha256=record["summarySha256"],
                             finalFrameIdentity=end["frameIdentity"],matched=not any(changes.values()),
                             differences=changes,originalMismatch=end["differences"]["transport"]))
    require([r["round"] for r in compared]==[1,2],"Both timing rounds required")
    return compared


def load_image(root,row):
    rgb = scene.image_bytes(root/row["image"],row["imageSha256"]).reshape(1440,2560,3)
    require(int(rgb.max())-int(rgb.min())>16,"No usable image contrast")
    return rgb


def native_deltas(control,native):
    inputs = optical.differences(control,native,("profileHash","passes","route","finalViewIdentity"))
    work = timing.changes(native["finalRasterWork"],{k:control["work"][k] for k in native["finalRasterWork"]})
    frames = []
    for raw,ref in zip(control["frames"],native["frames"],strict=True):
        a = load_image(scene.CAPTURES/native["run"],ref)
        b = load_image(HOME/control["run"],raw)
        frames.append(dict(tick=raw["tick"],rasterDifferences=optical.matched_frame(ref,raw),
                           counterDifferences=timing.changes(counters(ref),counters(raw)),
                           rgb8=scene.rgb_difference(a.reshape(-1,3),b.reshape(-1,3))))
    matched_work = not inputs and not work and all(not f["rasterDifferences"] for f in frames)
    return dict(nativeRun=native["run"],studySha256=native["studySha256"],nativeSha256=native["nativeSha256"],
                differences=inputs,workDifferences=work,frames=frames,matchedRaster=matched_work,
                sameCounters=all(not f["counterDifferences"] for f in frames),
                sameImages=all(not f["rgb8"]["differentPixels"] for f in frames))


def compare(left,right,observations):
    a,b = observations[left],observations[right]
    same = (left,right) in optical.EXACT
    require(same or (left,right) in optical.DENSITY,"Invalid density comparison")
    differences = optical.differences(a,b,("profileHash","route","work","finalViewIdentity"))
    if {k:v for k,v in a["passes"].items() if k!="13"} != {k:v for k,v in b["passes"].items() if k!="13"}:
        differences.append("nonGiPasses")
    frames = []
    previous = None
    for x,y in zip(a["frames"],b["frames"],strict=True):
        src,trial = load_image(HOME/a["run"],x),load_image(HOME/b["run"],y)
        fields = optical.matched_frame(x,y)
        first,second = counters(x),counters(y)
        delta = timing.changes(first,second)
        checks = dict(matchedInputs=not differences and not fields)
        frame = dict(tick=x["tick"],checks=checks,rasterDifferences=fields,counterDifferences=delta,
                     rayFraction=second["rays"]/first["rays"])
        if same:
            frame["differentPixels"] = int(np.count_nonzero(np.any(src != trial,axis=2)))
            checks.update(rgb8Exact=frame["differentPixels"]==0,transportExact=not delta)
        else:
            metric,rgb = optical.errors(src,trial)
            frame["error"] = metric
            if previous is not None:
                frame["temporal"] = optical.residual(previous,rgb)
            previous = rgb
            checks.update(quality=metric["passed"],shared=second["sharedReceivers"]>0,
                          fewerTraced=0<second["tracedReceivers"]<first["tracedReceivers"],
                          fewerRays=second["rays"]<first["rays"])
        frame["passed"] = all(checks.values())
        frames.append(frame)
    return dict(reference=left,trial=right,sameDensity=same,inputDifferences=differences,
                frames=frames,passed=all(f["passed"] for f in frames))


def verdict(result):
    states = result["observations"]
    require(set(states)==set(timing.ORDER) and len(result["comparisons"])==4 and not result["errors"],
            "Missing or rejected clock observations")
    result["evidenceComplete"] = True
    result["markerIdentityComplete"] = True
    result["nativeRasterMatched"] = all(s["nativeComparison"]["matchedRaster"] for s in states.values())
    result["sameNativeCounters"] = all(s["nativeComparison"]["sameCounters"] for s in states.values())
    result["sameNativeImages"] = all(s["nativeComparison"]["sameImages"] for s in states.values())
    result["qualityPassed"] = all(p["passed"] for p in result["comparisons"])
    result["timingEquivalent"] = all(len(s["timingComparisons"])==2 and
                                     all(r["matched"] for r in s["timingComparisons"]) for s in states.values())
    result["passed"] = result["timingEquivalent"] and result["qualityPassed"] and result["nativeRasterMatched"]


def collect(result):
    prefix,api = result["prefix"],result["backend"]
    ledger,feature,gate,pin = context(prefix,api)
    failed,prior = prior_failures(feature,prefix,api,pin)
    result.update(opticalSha256=pin,product=gate["product"],recordedFailures=failed,
                  originalCostPassed=prior["passed"],originalOpticalPassed=gate["passed"])
    evidence = reproduce_rounds(prefix,api,feature,gate,prior)
    states, intervals = result["observations"],[]
    after = datetime.fromisoformat(prior["rounds"][-1]["processExitedAtUtc"])
    for arm in timing.ORDER:
        try:
            state,interval = read_control(prefix,api,arm,ledger,feature,gate,pin,evidence[arm])
            require(interval[0]>=after,"Control predates the measured comparison")
            intervals.append(interval)
            state["timingComparisons"] = timing_deltas(state,evidence[arm])
            state["nativeComparison"] = native_deltas(state,gate["observations"][arm])
            states[arm] = state
        except Exception as exc:
            result["errors"].append(f"{arm}: {type(exc).__name__}: {exc}")
    matrix.validate_intervals(intervals)
    for left,right in optical.EXACT + optical.DENSITY:
        if left in states and right in states:
            result["comparisons"].append(compare(left,right,states))
    require(optical.product()==gate["product"],"Clock control deployment changed during audit")
    verdict(result)


def check(prefix,api,output):
    result = dict(schema="RVX.GorgeClockComparison.v1",prefix=prefix,backend=api,scope=SCOPE,passed=False,
                  nativeValidation=False,performanceQualification=False,visualApproval=False,qualityPassed=False,
                  evidenceComplete=False,markerIdentityComplete=False,timingEquivalent=False,
                  observations={},comparisons=[],errors=[],limits=optical.LIMITS,
                  attribution="Only the joint capture configuration is controlled. No single cause is inferred. "
                              "Native mask coverage relies on the original registered optical report.")
    with output.open("x",encoding="utf8") as out:
        try:
            collect(result)
        except Exception as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
            raise
        finally:
            json.dump(result,out,indent=2,allow_nan=False)
            out.write("\n")
    print(api,"clock references",result["evidenceComplete"],"image gate",result["qualityPassed"],
          "matched timing endpoints",result["timingEquivalent"])
    if not result["passed"]:
        raise SystemExit(1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command",required=True)
    for command in ("capture","check"):
        sub = commands.add_parser(command)
        sub.add_argument("--prefix",required=True)
        sub.add_argument("--backend",required=True,choices=scene.APIS)
        sub.add_argument("--output",required=True,type=Path)
        if command=="capture":
            sub.add_argument("--arm",required=True,choices=timing.ORDER)
    args = parser.parse_args()
    if args.command=="capture":
        capture(args.prefix,args.backend,args.arm,args.output)
    else:
        check(args.prefix,args.backend,args.output)


if __name__=="__main__":
    main()

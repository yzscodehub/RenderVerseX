"""Compare the four DX12 single screenshots at tick 900 with both measured endpoints."""
import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import re

import numpy as np

import gorge_clock_reference as clock
import gorge_sampling as optical
import gorge_sampling_cost as timing
import history_parity as history
import matrix
import scene_transport as scene
from matrix import checked_bytes, digest, expect, parse, require, uint
from scene_outliers import HOME, registered


PREFIX,API = "sample05","dx12"
IMAGE = clock.IMAGES[-1]
PAIRS = (("full","alpha"),("shared","both"),("full","shared"),("alpha","both"))


def clock_failure(feature,pin):
    label = PREFIX+"-clock-view-"+API
    path = HOME/(label+".json")
    task, = [t for t in feature["verification"] if t["id"] == label]
    evidence, = [e for e in feature["evidence"] if e["verificationId"] == label]
    expect(task,required=True,expectedArtifact=path.relative_to(scene.ROOT).as_posix())
    expect(evidence,command=task["command"],artifact=task["expectedArtifact"],exitCode=1,result="failed")
    raw = checked_bytes(path,evidence["artifactSha256"])
    result = parse(raw)
    expect(result,schema="RVX.GorgeClockComparison.v1",prefix=PREFIX,backend=API,passed=False,
           performanceQualification=False,nativeValidation=False,opticalSha256=pin,errors=[],
           markerIdentityComplete=True,evidenceComplete=True,nativeRasterMatched=True,qualityPassed=True,
           timingEquivalent=False,originalCostPassed=False,originalOpticalPassed=True,limits=optical.LIMITS)
    require(set(result["observations"])==set(timing.ORDER),"Incomplete prior acquisition controls")
    return result,digest(raw)


def sources(output):
    ledger,feature,gate,pin = clock.context(PREFIX,API)
    failed,prior = clock.prior_failures(feature,PREFIX,API,pin)
    original,clock_pin = clock_failure(feature,pin)
    expect(original,recordedFailures=failed,product=gate["product"])
    rounds = clock.reproduce_rounds(PREFIX,API,feature,gate,prior)
    require(len(prior["rounds"])==8 and all(r["identity"]==prior["rounds"][0]["identity"] and
            r["workloadSha256"]==prior["rounds"][0]["workloadSha256"] for r in prior["rounds"]),
            "Normal-queue work or configuration changed")
    require(timing.factorial(prior["rounds"])==prior["contrastsByRound"],"Changed normal-queue contrasts")
    intervals,windows = [],{}
    for arm in timing.ORDER:
        current,interval = clock.read_control(PREFIX,API,arm,ledger,feature,gate,pin,rounds[arm])
        intervals.append(interval)
        current["timingComparisons"] = clock.timing_deltas(current,rounds[arm])
        current["nativeComparison"] = clock.native_deltas(current,gate["observations"][arm])
        require(current==original["observations"][arm] and all(not c["matched"] for c in current["timingComparisons"]),
                "Could not reproduce the previous three-frame discrepancy for "+arm)
        windows[arm] = current
    matrix.validate_intervals(intervals)
    require([clock.compare(a,b,windows) for a,b in PAIRS]==original["comparisons"],
            "Failed to reproduce the previous optical comparisons")
    output.update(product=gate["product"],sourceCommit=prior["sourceCommit"],opticalSha256=pin,
                  clockWindowSha256=clock_pin,priorCostFailures=failed,originalCostPassed=False,
                  originalWindowPassed=False,normalWorkMatched=True,normalQueueRounds=prior["rounds"],
                  contrastsByRound=prior["contrastsByRound"],budgetMisses=prior["budgetMisses"],
                  observedDx12BudgetMet=prior["observedDx12BudgetMet"],totalIntervals=prior["totalIntervals"])
    return ledger,feature,gate,windows,rounds,max(i[1] for i in intervals)


def endpoint_name(arm,mode):
    require(arm in timing.ORDER and (mode=="single" or (mode=="finite" and arm=="alpha")),"Unknown endpoint")
    return f"{PREFIX}-endpoint-{mode}" + ("" if arm=="alpha" else "-"+arm)


def validate_launch(info,base,root,arm,mode):
    name = endpoint_name(arm,mode)
    require(root.name==name,"Unexpected endpoint directory")
    expect(info,schema="RVX.GorgeEndpoint.v1",mode=mode,source=base["runId"],program=base["executableSha256"],
           passed=True,visualApproval=False,performanceQualification=False,exitCode=0,
           environment=dict(base["environment"],RVX_VALIDATION_RUN_ID=name))
    args = base["arguments"].copy()
    args[args.index("--report")+1] = str(root/clock.SAMPLE)
    for option in (("--capture-window",) if mode=="single" else ("--capture-window","--capture-tick","--screenshot")):
        require(args.count(option)==1,"Invalid acquisition source")
        index = args.index(option)
        del args[index:index+2]
    files = {"stdout.log","stderr.log",clock.SAMPLE}
    if mode=="single":
        args[args.index("--screenshot")+1] = str(root/IMAGE)
        files.add(IMAGE)
        expect(info,image=info["files"][IMAGE])
    else:
        require("image" not in info,"Finite control claims an image")
    require(info["arguments"]==args and set(info["files"])==files,"Endpoint argument or file substitution")
    require(all(option not in args for option in ("--validation","--diagnostics","--capture-window",
            "--scene-gi-mask-audit","compare","--fixed-delta","--assessment-profile","--benchmark-frame-series"))
            and args.count("--no-validation")==1 and args[args.index("--frames")+1]=="900","Not an endpoint control")
    start,end = (datetime.fromisoformat(info[key]) for key in ("started","finished"))
    require(start.utcoffset()==end.utcoffset()==timezone.utc.utcoffset(None) and start<end,"Bad endpoint time")
    return start,end


def read_transport(d,info,arm,seq):
    timing.check_flags(d,arm)
    expect(d,sceneGIRequest="diffuse",sceneGISamples=1,diffuseGIRequested=True,diffuseGICompleted=True,
           diffuseGIFrameSequence=seq,diffuseGIHistoryFrameSequence=seq,diffuseGIHistoryCommitted=True,
           diffuseGIInvalidSamples=0,diffuseGIFailureMask=0,litReflectionRays=0)
    require("sceneGIExecutionReceipt" not in d and "presentedSSRTrace" not in d,"Unexpected alternate route")
    stats = d["sceneGI"]
    post = d["postProcessActualExecution"]
    exposure = uint(post,"exposureStateContentHash",minimum=1)
    expect(post,available=True,receiptFrameSequence=seq,executionReceiptSucceeded=True,mainView=True,
           taaExecuted=True,exposureExecuted=True,taaExposureStateHash=exposure,toneMapExposureStateHash=exposure,
           historyCommitted=True,historyAbandoned=False,fallbackUsed=False)
    expect(info,frame=seq,rays=d["diffuseGIRays"],hits=d["diffuseGIHits"],work=stats,jitter=post["currentJitterPixels"])
    gi = dict(featureId=13,frameSequence=seq,historyFrameSequence=seq,requested=True,completed=True,
              historySampled=d["diffuseGIHistorySampled"],historyCommitted=True,exposureStateContentHash=exposure,
              invalidSamples=0,failureMask=0,reflectedRays=0,rays=d["diffuseGIRays"],hits=d["diffuseGIHits"])
    for src in (stats,info["work"]):
        optical.temporal.validate_scene_counters(src,gi,seq,"diffuse",1,sampling_flags=timing.FLAGS[arm] or None)
    uint(stats,"shadowVisible",minimum=1)
    return timing.transport(stats,gi)


def observe(sample,info,base,root,arm,mode,gate,rounds):
    product,native = gate["product"],gate["observations"][arm]
    seq = uint(sample,"presentedFrameSequence",minimum=900)
    expect(sample,schemaId="RVX.SampleReport",sampleName=optical.NAME,diagnostics=False,submittedFrameSequence=seq,
           validationRunId=root.name,assetLoaded=True,assetId=scene.SCENES[optical.NAME][0],backend=API,
           requestedBackend=API,requestedRenderPath="direct",actualRenderPath="direct",quality="high",
           showcaseProfile="realtime",width=2560,height=1440,fallbackReasons=[],**{"pass":True})
    expect(sample["assessment"],enabled=False,reportPath="")
    expect(sample["readiness"],waitRequested=True,ready=True,minimumFrames=900,maximumFrames=2400,timeoutMs=600000)
    expect(sample["runtimeComposition"],cookedShaderRoot=base["shaderRoot"],cookedResourceRoot=product["package"],
           runtimeOnlyComposition=True,qualifiedCookedShaderProvider=True,cookedResourcePolicy=True,
           sourceShaderFallbackEnabled=False)
    matrix.asset_location(sample,product["catalog"],declared_root=product["package"],manifest=product["manifest"])
    require(history.check_assets(sample,Path(product["package"]))==native["assets"],"Changed loaded assets")
    d = sample["renderDiagnostics"]
    expect(d,nativeValidationEnabled=False,nativeValidationReadComplete=False,nativeValidationWarningCount=0,
           nativeValidationErrorCount=0,nativeValidationCorruptionCount=0,materialUsedFallback=False,
           renderPolicyReportFrameSequence=seq,engineRequiredSceneFrameSequence=seq,renderSceneFrameSequence=seq,
           completedPresentedFrameSequence=seq,renderPolicySelectedTier="Direct",renderPolicyExecutedTier="Direct",
           renderPolicyTierFallbackReason="None",renderPolicyExecutionStatus="Completed",textureIBLEnabled=True,
           opaqueExecutionCompleted=True,opaqueExecutedDrawCountAvailable=True,gpuDrivenEnabled=False,
           gpuDrivenOpaqueDirectDrawCount=uint(d,"opaqueExecutedDrawCount",minimum=1),
           gpuDrivenOpaqueIndirectBatchCount=0,gpuDrivenOpaqueSubmittedSourcePacketCount=0,
           directionalShadowSamplingEnabled=True,directionalShadowOutputReady=True,
           renderSceneRequiredRevision=uint(d,"engineRequiredSceneRevision",minimum=1))
    for name in ("lastSubmittedFrameSequence","lastPresentedFrameSequence"):
        expect(d[name],available=True,value=seq)
    expect(d["ambientOcclusionActualExecution"],executed=True,lightingConsumerExecuted=True,
           receiptFrameSequence=seq,executionReceiptSucceeded=True,fallbackUsed=False)
    tr = read_transport(d,info,arm,seq)
    final_work = {k:uint(d,k) for k in rounds[0][0]["endpoint"]["work"]}
    raster = dict(visibleObjects=d["visibleObjectCount"],opaqueDraws=d["opaqueExecutedDrawCount"],
                  directionalShadowDraws=d["directionalShadowDrawCount"],localShadowDraws=d["localShadowCasterDrawCount"],
                  gpuSceneAllocationBytes=d["gpuSceneAllocationBytes"],gpuSceneUploadBytes=d["gpuSceneFrameUploadBytes"])
    post = d["postProcessActualExecution"]
    camera = {k:post[k] for k in ("currentJitterPixels","previousJitterPixels","exposureMode","historySampled",
                                  "historyCommitted","historyResetReasons")}
    camera.update(entity=d["activeCameraIdentity"],cut=d["activeCameraCutRevision"])
    endpoint = dict(run=root.name,frame=seq,route=optical.event.route(sample),work=final_work,raster=raster,
                    camera=camera,transport=tr,exposureStateContentHash=post["exposureStateContentHash"])
    if mode=="finite":
        expect(sample,visualContractReceipt=None,screenshotPath="")
        return endpoint
    expect(sample,screenshotPath=str(root/IMAGE))
    optical.temporal.validate_presentation(
        dict(showcaseProfile="realtime",backend=API,renderPath="direct",view="walkthrough",captureTick=900,
             sourceCommit=native["sourceCommit"],preset=matrix.PRESET),
        dict(scene=optical.NAME,runId=root.name,pipeline="deferred",deterministicSeed=product["fixedTime"]["deterministicSeed"]),
        sample)
    view = sample["visualContractReceipt"]
    expect(view,manifestContentSha256=product["manifestSha256"],fixedTimeNumerator=1,fixedTimeDenominator=60)
    execution = view["renderExecutionReceipt"]
    scene.check_history(execution,d,seq)
    expect(execution,profileHash=native["profileHash"],viewIdentity=native["finalViewIdentity"])
    expect(execution["deferredOpaque"],available=True,status="completed",executedPacketCount=raster["opaqueDraws"])
    expect(execution["lighting"],csmExecutionReady=True,iblExecutionReady=True)
    require({str(k):v for k,v in optical.raster_passes(execution,arm).items()}==native["passes"],
            "Changed optical pass sequence")
    endpoint.update(imageSha256=info["image"],frameIdentity=execution["frameIdentity"])
    return endpoint


def compare_rounds(observed,rounds):
    result = []
    for record,work in rounds:
        point = record["endpoint"]
        root = scene.BUILD/"ShowcasePerformance"/record["study"]/f"{optical.NAME}-pair-1-dx12"
        timed = parse(checked_bytes(root/"sample.json",record["evidenceSha256"]["sample.json"]))
        d = timed["renderDiagnostics"]
        post = d["postProcessActualExecution"]
        camera = {k:post[k] for k in observed["camera"] if k not in ("entity","cut")}
        camera.update(entity=d["activeCameraIdentity"],cut=d["activeCameraCutRevision"])
        expected = dict(work=point["work"],transport=point["transport"],camera=camera,
                        raster={k:work[900][k] for k in observed["raster"]},route=optical.event.route(timed))
        diffs = {k:timing.changes(v,observed[k]) for k,v in expected.items()}
        result.append(dict(round=record["round"],runId=record["runId"],summarySha256=record["summarySha256"],
                           timingFrame=point["frameIdentity"],matched=not any(diffs.values()),differences=diffs))
    require([r["round"] for r in result]==[1,2],"Need both measured processes for this arm")
    return result


def window_comparison(observed,image,window,root):
    final = window["frames"][-1]
    expected = clock.load_image(root,final)
    return dict(run=window["run"],imageSha256=final["imageSha256"],frameSequence=final["frameSequence"],
                actualMinusWindow=timing.changes(clock.counters(final),observed["transport"]),
                rgb8=scene.rgb_difference(expected.reshape(-1,3),image.reshape(-1,3)))


def read_endpoint(arm,mode,ledger,feature,gate,window,rounds):
    label = endpoint_name(arm,mode)
    root = HOME/label
    info,pin = registered(root/"receipt.json",ledger,label)
    task, = [t for t in feature["verification"] if t["id"]==label]
    option = "" if arm=="alpha" else f" --arm {arm}"
    require(task["command"].endswith(f"gorge_endpoint_control.py --mode {mode}{option} --output build/RVXBatch01/{label}"),
            "Wrong registered endpoint command")
    old = HOME/window["run"]
    base = parse(checked_bytes(old/"launch.json",window["sha256"]["launch.json"]))
    interval = validate_launch(info,base,root,arm,mode)
    pins = info["files"]
    require({p.name for p in root.iterdir()}==set(pins)|{"receipt.json"},"Unexpected endpoint artifacts")
    clock.check_logs(root,pins)
    sample = parse(checked_bytes(root/clock.SAMPLE,pins[clock.SAMPLE]))
    endpoint = observe(sample,info,base,root,arm,mode,gate,rounds)
    endpoint.update(arm=arm,mode=mode,started=info["started"],finished=info["finished"],receiptSha256=pin,
                    files=pins,timingComparisons=compare_rounds(endpoint,rounds))
    endpoint["timingEquivalent"] = all(r["matched"] for r in endpoint["timingComparisons"])
    image = None
    if mode=="single":
        image = scene.image_bytes(root/IMAGE,pins[IMAGE]).reshape(1440,2560,3)
        require(int(image.max())-int(image.min())>16,"Empty endpoint image")
        native = gate["observations"][arm]
        endpoint["priorWindow"] = window_comparison(endpoint,image,window,old)
        endpoint["priorNative"] = window_comparison(endpoint,image,native,scene.CAPTURES/native["run"])
    return endpoint,image,interval


def compare(left,right,states,images):
    require((left,right) in PAIRS,"Unexpected comparison")
    a,b = states[left],states[right]
    first,second = a["transport"],b["transport"]
    same = (left,right) in optical.EXACT
    inputs = optical.differences(a,b,("work","raster","camera","route"))
    common = (*scene.TABLES,*scene.LIGHTS,"lightContentKey","receivers","tablesReused","historySampled","historyCommitted")
    inputs.extend("transport."+k for k in optical.differences(first,second,common))
    diff = timing.changes(first,second)
    checks = dict(matchedInputs=not inputs)
    pair = dict(reference=left,trial=right,sameDensity=same,inputDifferences=inputs,checks=checks,
                counterDifferences=diff,rayFraction=second["rays"]/first["rays"])
    if same:
        pair["differentPixels"] = int(np.count_nonzero(np.any(images[left]!=images[right],axis=2)))
        checks.update(rgb8Exact=pair["differentPixels"]==0,transportExact=not diff)
    else:
        error,_ = optical.errors(images[left],images[right])
        pair["error"] = error
        checks.update(quality=error["passed"],shared=second["sharedReceivers"]>0,
                      fewerTraced=0<second["tracedReceivers"]<first["tracedReceivers"],fewerRays=pair["rayFraction"]<1)
    pair["passed"] = all(checks.values())
    return pair


def cost_changes(records):
    contrasts = timing.factorial(records)
    for section in contrasts:
        members = {r["arm"]:r for r in records if r["round"]==section["round"]}
        controls = section["armsMs"]["full"]
        section["relativeToFull"] = {}
        for arm in timing.ORDER:
            current = section["armsMs"][arm]
            delta = {k:current[k]-v for k,v in controls.items()}
            percent = {k:100*delta[k]/v if v else None for k,v in controls.items()}
            section["relativeToFull"][arm] = dict(deltaMs=delta,percent=percent,
                deltaFps=members[arm]["timings"]["meanFps"]-members["full"]["timings"]["meanFps"])
    return contrasts


def finish(result):
    states = result["single"]
    require(not result["errors"] and set(states)==set(timing.ORDER) and "finiteAlpha" in result and
            [(p["reference"],p["trial"]) for p in result["comparisons"]]==list(PAIRS),"Incomplete endpoint data")
    result["evidenceComplete"] = True
    result["qualityPassed"] = all(p["passed"] for p in result["comparisons"])
    result["singleTimingEquivalent"] = all(s["timingEquivalent"] for s in states.values())
    result["finiteAlphaEquivalent"] = result["finiteAlpha"]["timingEquivalent"]
    result["passed"] = result["qualityPassed"] and result["singleTimingEquivalent"] and result["normalWorkMatched"]
    result["endpointCostComparisonEligible"] = result["passed"]


def collect(result):
    ledger,feature,gate,windows,rounds,after = sources(result)
    images,intervals = {},[]
    result["costByRound"] = cost_changes(result["normalQueueRounds"])
    for mode,arm in [("single",arm) for arm in timing.ORDER]+[("finite","alpha")]:
        try:
            entry,img,interval = read_endpoint(arm,mode,ledger,feature,gate,windows[arm],rounds[arm])
            require(interval[0]>=after,"Endpoint predates the previous clock windows")
            intervals.append(interval)
            if mode=="single":
                result["single"][arm] = entry
                images[arm] = img
            else:
                result["finiteAlpha"] = entry
                if arm in result["single"]:
                    entry["vsSingle"] = {k:timing.changes(result["single"][arm][k],entry[k])
                                         for k in ("work","raster","camera","route","transport")}
        except Exception as exc:
            result["errors"].append(f"{arm}/{mode}: {type(exc).__name__}: {exc}")
    matrix.validate_intervals(intervals)
    for left,right in PAIRS:
        if left in images and right in images:
            result["comparisons"].append(compare(left,right,result["single"],images))
    require(optical.product()==gate["product"],"Changed deployment during audit")
    finish(result)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output",required=True,type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeEndpointCheck.v1",prefix=PREFIX,backend=API,tick=900,
                  evidenceComplete=False,passed=False,qualityPassed=False,singleTimingEquivalent=False,
                  endpointCostComparisonEligible=False,visualApproval=False,performanceQualification=False,
                  nativeValidation=False,limits=optical.LIMITS,single={},comparisons=[],errors=[],
                  scope="Tick 900 only. The no-validation single frames are compared to both normal-queue "
                        "endpoints. Earlier three-frame mismatches remain failed. The finite run is a separate "
                        "observation without an image. No inference of quality at other ticks or of a root cause. "
                        "Normal-queue measurements cover ticks 61–900. GPU costs are whole-frame. CPU activeProxy "
                        "subtracts acquisition and Present from accepted time. These may include work.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            collect(result)
        except Exception as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
            raise
        finally:
            json.dump(result,out,indent=2,allow_nan=False)
            out.write("\n")
    print("Single endpoint",result["passed"],"finite",result["finiteAlphaEquivalent"])
    if not result["passed"]:
        raise SystemExit(1)


if __name__=="__main__":
    main()

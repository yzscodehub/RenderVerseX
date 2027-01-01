"""Compare two archived builds on the same Gorge and Bistro motion workloads."""
import argparse
import json
from pathlib import Path
import re
from statistics import fmean, median

import gorge_sampling_cost as timing
import history_parity as history
import matrix
import scene_transport as scene
import transport_cost as cost
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
from scene_outliers import HOME, registered
from analyze_temporal_window import validate_gi_owners, validate_scene_counters, validate_split_readiness


SCENES = ("rainfall-gorge","bistro-showcase")
SHADERS = scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders/DX12"
EXE = scene.EXE.relative_to(scene.BUILD)
COUNT = 300


def archive(prefix,ledger,feature):
    index = HOME/(prefix+"-inputs")/"index.json"
    task, = [t for t in feature["verification"] if t.get("expectedArtifact")==index.relative_to(scene.ROOT).as_posix()]
    doc,pin = registered(index,ledger,task["id"])
    root = cost.replay_root(prefix,task["id"],ledger)
    inputs = {name:sha for name,sha in doc["files"].items() if name!=EXE.as_posix()}
    inventory = digest(json.dumps(inputs,sort_keys=True,separators=(",",":")).encode())
    return root,dict(indexSha256=pin,verification=task["id"],programSha256=doc["files"][EXE.as_posix()],
                     otherInputsSha256=inventory)


def check_generation(before,after):
    require(before["programSha256"]!=after["programSha256"],"Expected a new executable")
    for key in ("sourceCommit","device","shaderInventorySha256","otherInputsSha256"):
        require(before[key]==after[key],"Changed "+key)


def check_inputs(summary,root,archive_info,name):
    program = digest(checked_bytes(root/EXE))
    expect(archive_info,programSha256=program)
    expect(summary,executableSha256=program.upper())
    folder = scene.BIN/"Assets"/matrix.PACKAGES[name]
    catalog,manifest = folder/"catalog.json",folder/"renderverse-samples.json"
    data = {}
    for path in catalog,manifest:
        raw = checked_bytes(root/path.relative_to(scene.BUILD))
        checked_bytes(path,digest(raw))
        data[path] = raw
    expect(summary,catalogs={name:dict(root=str(folder),path=str(catalog),sha256=digest(data[catalog]).upper(),
                                      manifest=str(manifest),manifestSha256=digest(data[manifest]).upper())})
    entries = summary["shaderHashes"]["dx12"]
    inventory = digest(json.dumps(entries,separators=(",",":")).encode())
    expect(summary,shaderInventoryHashes={"dx12":inventory.upper()})
    shader = root/SHADERS.relative_to(scene.BUILD)
    proof = history.check_shaders(dict(shaders=entries,cookedShaderRoot=str(shader),
        shaderFixtureSha256=summary["shaderFixtureSha256"]["dx12"]),shader,dict(inventorySha256=inventory),False)
    return inventory,proof,matrix.read_fixed_time(parse(data[manifest]),name),folder,parse(data[catalog])


def check_options(launch,config,name,folder,fixed):
    expect(launch,executable=str(scene.EXE),shaderRoot=str(SHADERS),sceneGISamplingFlags=3,
           measuredTickRange=[61,360],camera=matrix.camera_for(name,True))
    expect(launch["environment"],RVX_SHOWCASE_WORKER_OBSERVATION="")
    require(set(launch["environment"])=={"RVX_SHOWCASE_PREPARE_AHEAD","RVX_SHOWCASE_SETUP_TIMING",
            "RVX_SHOWCASE_WORKER_OBSERVATION","RVX_VALIDATION_RUN_ID","RVX_VALIDATION_SOURCE_COMMIT",
            "RVX_VALIDATION_PRESET"},"Unexpected timing environment")
    matrix.check_fixed_time(config,fixed)
    require([v for v in config.split("|") if v.startswith(("scene-gi","room-"))]==
            ["scene-gi=diffuse","scene-gi-samples=1","scene-gi-sampling=3"],"Wrong GI fingerprint")
    normalized = cost.benchmark_options(launch,config)
    args = normalized["arguments"]
    i = args.index("--scene-gi-mask")
    require(args[i:i+3]==timing.OPTIONS["both"] and args[args.index("--ready-timeout-ms")+1]=="600000",
            "Wrong comparison options")
    del args[i:i+3]
    matrix.check_args(normalized,name,"dx12","realtime",SHADERS,folder/"sample.json",matrix.camera_for(name,True))


def endpoint(report,run,series,commit):
    name = run["scene"]
    last = series["rows"][-1]
    seq = uint(last,"sourceFrameSequence",minimum=360)
    matrix.check_last_frame(run,report,last)
    asset,lights,tables,_ = scene.SCENES[name]
    expect(report,visualContractReceipt=None,screenshotPath="",diagnostics=False,assetId=asset,assetLoaded=True)
    expect(report["readiness"],waitRequested=True,ready=True,minimumFrames=300,maximumFrames=2400,timeoutMs=600000)
    d = report["renderDiagnostics"]
    receipt = d["sceneGIExecutionReceipt"]
    expect(receipt,schemaVersion=13,backend="dx12",quality="high",requestedRecipe="deferred",resolvedRecipe="deferred",
           available=True,graphComposed=True,executionSucceeded=True,presented=True,succeeded=True,diagnostic="")
    expect(receipt["build"],sourceCommit=commit,preset=matrix.PRESET)
    expect(receipt["frameIdentity"],frameSequence=seq,surfaceGeneration=series["surfaceGeneration"],
           sceneRevision=uint(d,"engineRequiredSceneRevision",minimum=1))
    uint(receipt["frameIdentity"],"configurationRevision",minimum=1)
    expect(receipt["viewIdentity"],role="main",subViewIndex=0,cameraEntityPacked=uint(d,"activeCameraIdentity",minimum=1))
    draws = last["work"]["opaqueDraws"]
    expect(d,renderSceneRequiredRevision=d["engineRequiredSceneRevision"],renderSceneFrameSequence=seq,
           engineRequiredSceneFrameSequence=seq,renderPolicyReportFrameSequence=seq,materialUsedFallback=False,
           renderPolicySelectedTier="Direct",renderPolicyExecutedTier="Direct",renderPolicyTierFallbackReason="None",
           renderPolicyExecutionStatus="Completed",opaqueExecutionCompleted=True,opaqueExecutedDrawCountAvailable=True,
           gpuDrivenOpaqueDirectDrawCount=draws,gpuDrivenEnabled=False,renderSceneObjectCount=tables[0],
           renderSceneLightCount=sum(lights),renderSceneValueLightCount=sum(lights),sceneGIRequest="diffuse",
           sceneGISamples=1,textureIBLEnabled=True,diffuseGIRequested=True,diffuseGICompleted=True,
           diffuseGIFrameSequence=seq,diffuseGIHistoryFrameSequence=seq,diffuseGIHistoryCommitted=True,
           diffuseGIInvalidSamples=0,diffuseGIFailureMask=0,litReflectionRays=0,**{k:0 for k in history.NO_LOSS})
    expect(receipt["deferredOpaque"],available=True,status="completed",executedPacketCount=draws)
    require(uint(receipt["deferredOpaque"],"plannedPacketCount")>=draws,"Inconsistent Deferred packet inventory")
    plan = receipt["lighting"]
    expect(plan,csmExecutionReady=True,iblExecutionReady=True,pointLightRequestedCount=lights[1],
           pointLightAdmittedCount=lights[1],spotLightRequestedCount=lights[2],spotLightAdmittedCount=lights[2],
           pointLightOverflowCount=0,spotLightOverflowCount=0)
    uint(plan,"primaryDirectionalLightId",minimum=1)
    exposure = scene.check_history(receipt,d,seq)
    proof = run["sceneGI"]
    trace = d.get("presentedSSRTrace")
    gorge = name==SCENES[0]
    require(("presentedSSRTrace" in d)==(not gorge),"Unexpected SSR route")
    if not gorge:
        expect(trace,frameSequence=seq,presented=True,graphExecutionFinalized=True,executed=True,hiZBuilt=True,
               traceScheduled=True,hiZMipCount=12,hiZPassCount=12,tracePassCount=1,resolvePassCount=1)
    expect(proof,frameSequence=seq,mode="diffuse",samples=1,diffuseGIFeatureId=13,rays=d["diffuseGIRays"],
           hits=d["diffuseGIHits"],reflectedRays=0,historySampled=d["diffuseGIHistorySampled"],
           historyCommitted=True,lighting=plan,exposureStateContentHash=exposure,sceneGI=d["sceneGI"],
           presentedSSRTrace=trace,sceneGISamplingFlags=3)
    timing.check_flags(d,"both")
    gi = dict(proof,featureId=13,requested=True,completed=True,historyFrameSequence=seq,invalidSamples=0,failureMask=0)
    for stats in (d["sceneGI"],proof["sceneGI"]):
        validate_scene_counters(stats,gi,seq,"diffuse",1,sampling_flags=3)
        expect(stats,**dict(zip(scene.TABLES,tables,strict=True)),**dict(zip(scene.LIGHTS,lights,strict=True)))
        expect(stats["sampling"],maskCandidates=0,fastMaskCandidates=0,ignoredMaskCandidates=0)
        uint(stats,"shadowVisible",minimum=1)
    features = receipt["features"]
    validate_gi_owners(features,proof,ssr_mips=0 if gorge else 12,probes=True)
    passes = {}
    for row,(owner,phase) in zip(features,history.SPLIT,strict=True):
        names = row["graphPassNames"]
        expect(row,featureId=owner,phase=phase,requirement="required",graphPassCount=len(names),
               executedGraphPassCount=len(names),contractCompletedWithoutGraphWork=not names)
        validate_split_readiness(row)
        passes[str(owner)] = names
    for owner,key in ((4,"GBufferPass"),(4,"ShadowPass"),(4,"CameraVelocityPass"),(5,"DeferredLightingPass"),
                      (2,"TAAResolve"),(2,"ToneMapping"),(6,"RiverSurface") if gorge else (11,"TransparentSortedAndAdditive")):
        require(passes[str(owner)].count(key)==1,"Wrong render work: "+key)
    work = {k:uint(d,k) for k in ("activeCameraCutRevision","renderSceneObjectCount","opaqueInstancingExecutedPacketCount",
            "directionalShadowCasterCount","directionalShadowMapSize","gpuSceneFrameUploadRangeCount",*history.STAGED,
            *history.EXECUTED,"transparentAlphaBlendDrawCount","transparentThinTransmissionDrawCount")}
    if gorge:
        work["vegetationVelocityDraws"] = uint(d,"vegetationVelocityDraws",minimum=1)
        route = timing.optical.event.route(report)
        expect(route,chunks=64,cumulativeMeshLODSwitches=75)
        require(abs(route["elapsedSeconds"]-6)<.001,"Gorge movement differs")
    else:
        require(report["showcaseTour"] is True and work["transparentExecutedDrawCount"]>0,"Missing Bistro tour or draws")
        route = "showcase-tour"
    post = receipt["postProcess"]
    return dict(work=work,route=route,passes=passes,transport=timing.transport(d["sceneGI"],gi),
                view=receipt["viewIdentity"],profileHash=uint(receipt,"profileHash",minimum=1),
                jitter=post["currentJitterPixels"],previousJitter=post["previousJitterPixels"],exposureMode=post["exposureMode"])


def metrics(rows):
    require(len(rows)==COUNT,"Missing measured frames")
    first = uint(rows[0],"sourceFrameSequence",minimum=1)
    for i,row in enumerate(rows):
        expect(row,tick=61+i,sourceFrameSequence=first+i)
    result = timing.cpu_gpu(rows)
    for k in ("graphBuild","graphCompile","graphRecord","presentInterval"):
        data = sorted(uint(r,"presentIntervalNs",minimum=1) if k=="presentInterval" else uint(r["cpuNs"],k)
                      for r in rows)
        result[k] = dict(mean=fmean(data)/1e6,median=median(data)/1e6,p95=data[284]/1e6,p99=data[296]/1e6,
                         max=data[-1]/1e6)
    return result


def read_run(ledger,feature,label,name,root,info):
    base = scene.BUILD/"ShowcasePerformance"/label
    task, = [t for t in feature["verification"] if t["id"]==label]
    record, = [e for e in feature["evidence"] if e["verificationId"]==label]
    command = (f"& ./Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId {label} "
               f"-BuildDir build/win_x64_release -Preset win_x64_release -Backend dx12 -Scenes {name} "
               "-ShowcaseProfile realtime -Pipeline deferred -RenderPath direct -View hero -BorderlessWindow -PythonExe ")
    require(re.fullmatch(re.escape(command)+r"[^ |;&]+ -Motion -SceneGI diffuse -SceneGISamples 1 "
                         r"-SceneGIComparisonRound -SceneGIMask alpha -SceneGIProbes",task["command"]),
            "Unexpected registered timing command")
    summary,pin = cost.pin_summary(ledger,base/"summary.json",label)
    matrix.tails.validate_summary(summary)
    timing.check_policy(summary,record,"dx12")
    camera = matrix.camera_for(name,True)
    expect(summary,**matrix.COMMON,motion=True,cameras={name:camera},showcaseProfile="realtime",extent=[2560,1440],
           warmupFrames=60,measuredFrames=COUNT,measuredTickRange=[61,360],pipeline="deferred",prepareAhead=False,
           workerObservation="",deferredInstancing=False,sceneGISamplingFlags=3)
    require(not set(summary).intersection(("queueMode","shaderRootOverride","readyLimits")),"Diagnostic mode")
    inventory,proof,fixed,package,catalog = check_inputs(summary,root,info,name)
    run, = summary["runs"]
    run_id,identity,rows = matrix.tails.read_run(base,summary,run)
    folder = base/run["artifacts"]
    require({p.name for p in base.iterdir()}=={"summary.json",folder.name} and
            {p.name for p in folder.iterdir()}==cost.FILES,"Unexpected artifact inventory")
    cost.proof_files(folder,run)
    pins = run["evidenceSha256"]
    def read(filename):
        return parse(checked_bytes(folder/filename,pins[filename]))
    launch,sample,series = map(read,("launch.json","sample.json","frames.json"))
    expect(launch,executableSha256=info["programSha256"].upper(),shaderFixtureSha256=summary["shaderFixtureSha256"]["dx12"])
    matrix.check_device(run["device"])
    check_options(launch,identity[0][3],name,folder,fixed)
    interval = matrix.check_time(launch)
    expect(sample["assessment"],enabled=True,reportPath=str(folder/"assessment.json"))
    assets = history.check_assets(sample,package)
    require(set(assets)=={r["id"] for r in catalog["assets"]},"Incomplete asset bindings")
    asset_keys = []
    for item in sample["assets"]:
        content = item["observedContentIdentity"]
        asset_keys.append(f"{item['kind']}:{item['id']}@cooked-artifact:self-contained-artifact:sha256:"
                          f"{content['digest']}:bytes={content['byteCount']}:files=1")
    require(identity[0][4]=="rvx-asset-set-v1|"+"|".join(sorted(asset_keys)) and identity[0][5]=="windows-x64",
            "Wrong benchmark asset or platform identity")
    times = matrix.timings(summary,run,run_id,rows)
    uint(run["timings"],"p99PresentIntervalNs",minimum=1)
    matrix.tails.summarize_intervals_ns(sorted(r["presentIntervalNs"] for r in rows),run,True)
    paths = cost.path_messages(checked_bytes(folder/"stdout.log",pins["stdout.log"]).decode("utf8","replace"),
                               times["firstMeasuredFrame"],times["lastMeasuredFrame"])
    require(paths["observedMessages"] and not paths["reportedTruncations"],"Missing or truncated scene paths")
    final = endpoint(sample,run,series,summary["sourceCommit"])
    for key,value in (("sourceCommit",summary["sourceCommit"]),("engineBuild",identity[0][1]),
                      ("device",run["device"]),("shaderInventorySha256",inventory),("shaderFixtureSha256",proof)):
        require(info.setdefault(key,value)==value,"Mixed program generation: "+key)
    inputs = dict(scene=name,sampleRevision=identity[0][0],configuration=identity[0][3],assets=assets,
                  catalog=summary["catalogs"][name],fixedTime=fixed,camera=camera,
                  memoryQuerySupported=times["memoryQuerySupported"])
    work = timing.workloads(rows)
    return dict(runId=run_id,summarySha256=pin,evidenceSha256=pins,inputs=inputs,endpoint=final,
                timedInterval=[t.isoformat() for t in interval],runnerExitCode=record["exitCode"],
                meetsBudget=run["meetsBudget"],budgetMissReasons=run["budgetMissReasons"],
                transparentOrderHash=uint(sample["renderDiagnostics"],"transparentOrderHash"),
                workloadSha256=digest(json.dumps(work,sort_keys=True,separators=(",",":")).encode()),
                timings=times,phaseMs=metrics(rows)),work,interval


def compare(before,after,left,right):
    changed = timing.workload_changes(left,right)
    inputs = timing.changes(before["inputs"],after["inputs"])
    final = timing.changes(before["endpoint"],after["endpoint"])
    shifts = {}
    for name,data in before["phaseMs"].items():
        difference = {k:after["phaseMs"][name][k]-v for k,v in data.items()}
        shifts[name] = dict(deltaMs=difference,percent={k:100*difference[k]/v if v else None for k,v in data.items()})
    return dict(matched=not (changed or inputs or final),changedTickCount=len(changed),changedTicks=changed,
                inputDifferences=inputs,endpointDifferences=final,changes=shifts,
                sameProcessLocalOrderHash=before["transparentOrderHash"]==after["transparentOrderHash"],
                fpsAfterMinusBefore=after["timings"]["meanFps"]-before["timings"]["meanFps"])


def collect(prefix,report):
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*",prefix),"Invalid study prefix")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    feature, = [f for f in ledger["features"] if f["id"]=="gfx-24"]
    workloads,intervals = {},{}
    for generation,archive_name in (("before","sample05x"),("after",prefix)):
        root,info = archive(archive_name,ledger,feature)
        report["generations"][generation] = info
        for name in SCENES:
            label = f"{prefix}-{generation}-{name}"
            try:
                entry,work,interval = read_run(ledger,feature,label,name,root,info)
                report["runs"][label] = entry
                workloads[label] = work
                intervals[label] = interval
            except Exception as exc:
                report["errors"].append(f"{label}: {type(exc).__name__}: {exc}")
    require(not report["errors"],"Missing or invalid recording evidence")
    check_generation(**report["generations"])
    matrix.validate_intervals(intervals.values())
    require(max(intervals[f"{prefix}-before-{s}"][1] for s in SCENES) <=
            min(intervals[f"{prefix}-after-{s}"][0] for s in SCENES),"Overlapping build generations")
    for name in SCENES:
        a,b = (f"{prefix}-{gen}-{name}" for gen in ("before","after"))
        report["comparisons"][name] = compare(report["runs"][a],report["runs"][b],workloads[a],workloads[b])
    misses = [label for label,row in report["runs"].items() if not row["meetsBudget"]]
    report.update(evidenceComplete=True,budgetMisses=misses,allObservedRoundsMeetBudget=not misses,
                  passed=all(r["matched"] for r in report["comparisons"].values()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix",required=True)
    parser.add_argument("--output",required=True,type=Path)
    args = parser.parse_args()
    report = dict(schema="RVX.SceneRecordingCost.v1",prefix=args.prefix,passed=False,evidenceComplete=False,
                  performanceQualification=False,visualApproval=False,generations={},runs={},comparisons={},errors=[],
                  scope="One motion run per DX12 build and scene, 60 warmup frames and 300 Present intervals. "
                        "A pass means matched evidence only. GI counters describe the last presentation. "
                        "The process-local transparent order hash is reported separately from work. "
                        "Changes are after minus before. The active CPU estimate subtracts acquisition and Present "
                        "from accepted time. These stages can include work. GPU time covers the whole frame.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            collect(args.prefix,report)
        except Exception as exc:
            report["errors"].append(f"{type(exc).__name__}: {exc}")
            raise
        finally:
            json.dump(report,out,indent=2,allow_nan=False)
            out.write("\n")
    print("Recording workload parity:",report["passed"],"missed deadlines:",report["budgetMisses"])
    if not report["passed"]:
        raise SystemExit(1)


if __name__=="__main__":
    main()

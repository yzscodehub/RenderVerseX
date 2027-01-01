"""Locate the earliest observed same-density difference in registered Gorge captures."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import gorge_retrace as replay
import gorge_sampling as audit
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import scene_transport as scene
import transport_cost


ARMS = ("full","alpha","shared","both")
PAIRS = (("full","alpha"),("shared","both"))
TICKS = {"single": (900,), "window":audit.TICKS}
MARKER = "RVX_SCENE_GI_INPUTS"
DIGESTS = ("inputs","depth","normal","material","partition","response","plan","raw")
FIELDS = ("frame","request","tick","flags","width","height","seed",*DIGESTS,"traced","shared","rays","hits")
FORMATS = {k:replay.SHA for k in DIGESTS}
FORMATS["plan"] = f"(?:{replay.SHA}|none)"
LINE = re.compile(replay.PREFIX + MARKER + "".join(
    f" {k}=(?P<{k}>{FORMATS.get(k,'[0-9]+')})" for k in FIELDS))
LAYERS = ("work","inputs","depth","normal","material","partition","response","plan",
          "receivers","candidates","paths","raw","display")
STEM, NAME = audit.STEM, audit.NAME
SHADER_BASE = scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders"


def archive(prefix, api, ledger):
    label = prefix+"-input-archive"
    folder = transport_cost.replay_root(prefix,label,ledger)
    index,pin = audit.registered(folder/"index.json",ledger,label)
    files = index["files"]
    def archived(path):
        return files[path.relative_to(scene.BUILD).as_posix()]
    product = audit.product()
    expect(product,executableSha256=archived(scene.EXE),catalogSha256=archived(Path(product["catalog"])),
           manifestSha256=archived(Path(product["manifest"])))
    shader = SHADER_BASE/scene.history.BACKENDS[api]
    product.update(archiveSha256=pin,shaderFixtureSha256=archived(shader.with_suffix(".sha256")))
    return product


def parse_log(raw, mode):
    found = {}
    for number,line in enumerate(raw.decode("utf-8-sig",errors="replace").splitlines(),1):
        if MARKER not in line:
            continue
        match = LINE.fullmatch(line)
        require(match,f"Malformed input audit at line {number}")
        record = match.groupdict()
        for key in FIELDS:
            if key not in DIGESTS:
                record[key] = int(record[key])
                uint(record,key,bits=64 if key in ("frame","request","tick") else 32)
        request = record["request"]
        require(request not in found,f"Duplicate colour capture request {request}")
        found[request] = record
    expected = set(range(1,len(TICKS[mode])+1))
    require(set(found) == expected,f"Missing requests {sorted(expected-found.keys())}, unexpected {sorted(found.keys()-expected)}")
    return found


def bind_inputs(raw, mode, arm, rows, seed):
    require(arm in ARMS,"Unexpected input arm")
    entries = parse_log(raw,mode)
    seen = {"inputs":set(),"plan":set()}
    flags = audit.ARMS[arm]
    for i,(tick,row) in enumerate(zip(TICKS[mode],rows,strict=True),1):
        expect(row,tick=tick,requestId=i,sceneGIRequest="diffuse",sceneGISamples=1,sceneGISamplingFlags=flags)
        frame = uint(row,"frameSequence",minimum=tick)
        gi,stats = row["diffuseGI"],row["sceneGI"]
        audit.temporal.validate_scene_counters(stats,gi,frame,"diffuse",1,sampling_flags=flags)
        _,lights,tables,_ = scene.SCENES[NAME]
        expect(stats,**dict(zip(scene.LIGHTS,lights,strict=True)),**dict(zip(scene.TABLES,tables,strict=True)))
        sampling = stats["sampling"]
        record = entries[i]
        expect(record,frame=frame,request=i,tick=tick-1,flags=flags,width=2560,height=1440,
               seed=replay.sampling_phase(tick-1,seed),traced=sampling["tracedReceivers"],
               shared=sampling["sharedReceivers"],rays=gi["rays"],hits=gi["hits"])
        require((record["plan"] != "none") == bool(flags & 2),f"Unexpected plan at {tick}")
        for key in (("inputs","plan") if flags & 2 else ("inputs",)):
            require(record[key] not in seen[key],f"Repeated {key} digest at {tick}")
            seen[key].add(record[key])
        row["incidentInputs"] = record


def single_study(root, api, arm, ledger):
    run = root.name
    study,pin = audit.registered(root/"study.json",ledger,run)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == run)
    expect(task,command=f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
           f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
           "-Scenes rainfall-gorge -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
           "-View walkthrough -CaptureTick 900 -Width 2560 -Height 1440 -BorderlessWindow "
           "-SceneGI diffuse -SceneGISamples 1 "+audit.OPTIONS[arm])
    expect(study,schema="RVX.RealSceneStudy",schemaVersion=1,configuration="Release",preset=audit.matrix.PRESET,
           backend=api,runId=run,view="walkthrough",renderPath="direct",sceneGI="diffuse",probe="none",
           sceneGISamples=1,sceneGISamplingFlags=audit.ARMS[arm],captureTick=900,showcaseProfile="realtime",
           visualApproval=False,width=2560,height=1440,shortDiagnostic=False)
    require(re.fullmatch("[0-9a-f]{40}",study["sourceCommit"]) and study.get("showcaseTour",False) is False and
            not any(k in study for k in ("captureWindow","deferredInstancing","instancingDisabled","renderBudgetMiB",
                                         "shaderRootOverride")),"Unexpected single-capture controls")
    item, = study["results"]
    require("windowSha256" not in item,"Single capture unexpectedly has a window")
    return study,pin,item


def single_launch(launch, root, shader, api, arm, exe):
    mask = audit.ARMS[arm]
    expect(launch,runId=root.name+"-"+STEM,exitCode=0,readyTimeoutMs=1200000,sceneGISamplingFlags=mask)
    require(checksum(launch["executableSha256"],"program") == exe,"Changed launched program")
    uint(launch,"processElapsedMs",minimum=1)
    args = ["--sample",NAME,"--backend",api,"--cooked-shader-root",str(shader),"--pipeline","deferred",
            "--render-path","direct","--quality","high","--view","walkthrough","--smoke","--frames","900",
            "--capture-tick","900","--fixed-delta","0.0166666666666667","--wait-ready","--ready-timeout-ms",
            1200000,"--ready-max-frames","2400","--width","2560","--height","1440",
            "--screenshot",str(root/(STEM+".ppm")),"--report",str(root/(STEM+".json")),"--diagnostics",
            "--validation","--showcase-profile","realtime","--scene-gi","diffuse","--scene-gi-samples","1"]
    if mask & 1:
        args.extend(("--scene-gi-mask","alpha"))
    if mask & 2:
        args.append("--scene-gi-probes")
    args.extend(("--scene-gi-mask-audit","--borderless-window"))
    require(launch["arguments"] == args and type(launch["arguments"][args.index(1200000)]) is int,
            "Unexpected single launch arguments")


def single_frame(study, item, sample, arm):
    """Project only fields actually available at the presented endpoint. No synthetic history frames."""
    audit.temporal.validate_presentation(study,item,sample)
    d = sample["renderDiagnostics"]
    execution = sample["visualContractReceipt"]["renderExecutionReceipt"]
    post = execution["postProcess"]
    frame = uint(sample,"presentedFrameSequence",minimum=900)
    exposure = scene.check_history(execution,d,frame)
    expect(item,diffuseGIFeatureId=13,sceneGISamplingFlags=audit.ARMS[arm])
    expect(d,sceneGISamplingFlags=audit.ARMS[arm],renderSceneObjectCount=scene.SCENES[NAME][2][0],
           renderSceneLightCount=1,renderSceneValueLightCount=1,opaqueExecutedDrawCountAvailable=True,
           directionalShadowSamplingEnabled=True,directionalShadowOutputReady=True,materialUsedFallback=False)
    expect(execution["lighting"],csmExecutionReady=True,iblExecutionReady=True)
    expect(execution["deferredOpaque"],available=True,status="completed",executedPacketCount=d["opaqueExecutedDrawCount"])
    jitter_x,jitter_y = post["currentJitterPixels"]
    gi = {k:d["diffuseGI"+k[0].upper()+k[1:]] for k in ("requested","completed","frameSequence",
          "historyFrameSequence","historySampled","historyCommitted","rays","hits","invalidSamples","failureMask")}
    gi.update(featureId=item["diffuseGIFeatureId"],reflectedRays=d["litReflectionRays"],exposureStateContentHash=exposure)
    lane = dict(selectedTier=d["renderPolicySelectedTier"],executedTier=d["renderPolicyExecutedTier"],
                tierFallbackReason=d["renderPolicyTierFallbackReason"],directOpaqueDraws=d["gpuDrivenOpaqueDirectDrawCount"],
                indirectOpaqueBatches=d["gpuDrivenOpaqueIndirectBatchCount"],
                indirectSourcePackets=d["gpuDrivenOpaqueSubmittedSourcePacketCount"])
    # SampleTemporalCapture::RequestId returns 1 for a single colour capture.
    row = dict(tick=study["captureTick"],requestId=1,frameSequence=frame,cameraIdentity=d["activeCameraIdentity"],
               sourceSceneRevision=execution["frameIdentity"]["sceneRevision"],temporalEpoch=uint(d,"temporalEpoch",minimum=1),
               jitterX=audit.temporal.jitter(jitter_x),jitterY=audit.temporal.jitter(jitter_y),
               historySampled=post["historySampled"],historyResetReasons=post["historyResetReasons"],
               sceneGIRequest=d["sceneGIRequest"],sceneGISamples=d["sceneGISamples"],
               sceneGISamplingFlags=d["sceneGISamplingFlags"],sceneGI=d["sceneGI"],diffuseGI=gi,
               visibleObjects=uint(d,"visibleObjectCount",minimum=1),opaqueDraws=uint(d,"opaqueExecutedDrawCount",minimum=1),
               shadowDraws=uint(d,"directionalShadowDrawCount",minimum=1),localShadowDraws=uint(d,"localShadowCasterDrawCount"),
               vegetationVelocityDraws=uint(d,"vegetationVelocityDraws",minimum=1),
               transparentDraws=uint(d,"transparentExecutedDrawCount"),submission=lane,
               image=STEM+".ppm",imageSha256=checksum(item["imageSha256"],"display"))
    expect(row,localShadowDraws=0)
    audit.temporal.validate_scene_history(study,item,sample,[row],sampling_flags=audit.ARMS[arm])
    audit.temporal.validate_submission(study,sample,[row])
    return row


def single_capture(run, api, arm, ledger, context):
    root = scene.CAPTURES/run
    study,pin,item = single_study(root,api,arm,ledger)
    require(checksum(study["executableSha256"],"program") == context["executableSha256"] and
            checksum(item["catalogSha256"],"catalog") == context["catalogSha256"],"Changed program or catalog")
    report = root/(STEM+".json")
    expect(item,scene=NAME,pipeline="deferred",runId=run+"-"+STEM,report=str(report),
           catalog=context["catalog"],deterministicSeed=context["fixedTime"]["deterministicSeed"])
    shader = SHADER_BASE/scene.history.BACKENDS[api]
    inventory = digest(json.dumps(study["shaders"],separators=(",",":")).encode())
    proof = scene.history.check_shaders(study,shader,{"inventorySha256":inventory},False)
    launch = parse(checked_bytes(root/(STEM+"-launch.json"),item["launchSha256"]))
    single_launch(launch,root,shader,api,arm,context["executableSha256"])
    sample = parse(checked_bytes(report,item["reportSha256"]))
    expect(sample,schemaVersion=36,diagnostics=True,assetId=scene.SCENES[NAME][0],assetLoaded=True,
           screenshotPath=str(root/(STEM+".ppm")))
    expect(sample["readiness"],ready=True,waitRequested=True,minimumFrames=900,maximumFrames=2400,timeoutMs=1200000)
    expect(sample["runtimeComposition"],runtimeOnlyComposition=True,cookedShaderProvider=True,
           qualifiedCookedShaderProvider=True,cookedResourcePolicy=True,sourceShaderFallbackEnabled=False,
           cookedShaderRoot=str(shader),shaderProgramProvider="CookedShaderArtifactV2",diagnostic="")
    view = sample["visualContractReceipt"]
    expect(view,manifestContentSha256=context["manifestSha256"],fixedTimeNumerator=1,fixedTimeDenominator=60,
           deterministicSeed=item["deterministicSeed"])
    native = parse(checked_bytes(root/(STEM+"-native.json"),item["nativeSha256"]))
    scene.check_native(native,api)
    audit.temporal.validate_native(native,sample["renderDiagnostics"],api)
    log = root/(STEM+".log")
    scene.check_log(checked_bytes(log,item["logSha256"]).decode("utf8","replace"),api)
    require(audit.matrix.check_log(log) == item["logSha256"].lower(),"Changed single log")
    audit.matrix.asset_location(sample,context["catalog"],declared_root=context["package"],manifest=context["manifest"])
    assets = scene.history.check_assets(sample,Path(context["package"]))
    require(sorted(assets) == context["assetIds"],"Incomplete Gorge assets")
    route = audit.event.route(sample)
    expect(route,chunks=64)
    require(abs(route["elapsedSeconds"]-15.0) < .001 and route["cumulativeMeshLODSwitches"]>0,"Wrong route")
    row = single_frame(study,item,sample,arm)
    execution = view["renderExecutionReceipt"]
    d = sample["renderDiagnostics"]
    work = {k:uint(d,k) for k in ("activeCameraCutRevision","directionalShadowCasterCount","directionalShadowMapSize",
            "directionalShadowProducedCascadeCount","directionalShadowResolvedCascadeCount",
            "opaqueInstancingExecutedPacketCount","gpuSceneAttemptedObjectCount","gpuScenePublishedObjectCount",
            "gpuSceneFrameUploadBytes","gpuSceneFrameUploadRangeCount","directRasterInstanceUploadBytes",
            "directRasterInstanceIndexUploadBytes")}
    return dict(run=run,studySha256=pin,sourceCommit=study["sourceCommit"],assets=assets,route=route,
                shaderInventorySha256=inventory,shaderFixtureSha256=proof,finalRasterWork=work,
                passes=audit.raster_passes(execution,arm),profileHash=uint(execution,"profileHash",minimum=1),
                finalFrameIdentity=execution["frameIdentity"],finalViewIdentity=execution["viewIdentity"],
                frames=[row],**{k:item[k] for k in audit.event.PINS if k!="windowSha256"})


def display_delta(before, after):
    require(before.shape == after.shape and before.ndim == 3 and before.shape[2] == 3 and before.size and
            before.dtype == after.dtype == np.uint8,"Expected matching RGB8 images")
    delta = np.abs(after.astype(np.int16)-before)
    largest = delta.max(axis=2)
    count = int(np.count_nonzero(largest))
    point = None
    if count:
        y,x = divmod(int(largest.argmax()),largest.shape[1])
        point = dict(x=x,y=y,left=before[y,x].tolist(),right=after[y,x].tolist())
    return dict(differentPixels=count,maxChannel=int(largest.max()),meanAbsoluteChannelError=float(delta.mean()),
                nonEmpty=all(int(image.max())-int(image.min())>16 for image in (before,after)),peak=point)


def compare_frame(x, y, mode, display, input_differences):
    a,b = x["incidentInputs"],y["incidentInputs"]
    left,right = x["sceneGI"],y["sceneGI"]
    px,py = left["sampling"],right["sampling"]
    require((a["flags"],b["flags"]) in ((4,5),(6,7)), "Different density or wrong opacity policy")
    # There is no stationaryRasterCoverage observation outside the temporal
    # capture window. Keep that field absent in single-frame evidence.
    fields = [k for k in audit.RASTER if mode == "window" or k != "stationaryRasterCoverage"]
    work = audit.differences(x,y,fields)
    work.extend("sceneGI."+k for k in audit.differences(left,right,
                (*scene.TABLES,*scene.LIGHTS,"lightContentKey","tablesReused")))
    work.extend("diffuseGI."+k for k in audit.differences(x["diffuseGI"],y["diffuseGI"],
                ("historySampled","historyCommitted")))
    receiver = dict(receivers=right["receivers"]-left["receivers"],traced=b["traced"]-a["traced"],
                    shared=b["shared"]-a["shared"])
    candidates = {k:py[k]-px[k] for k in audit.CANDIDATES}
    paths = {k:y["diffuseGI"][k]-x["diffuseGI"][k] for k in ("rays","hits","reflectedRays")}
    paths.update({k:right[k]-left[k] for k in scene.WORK if k!="receivers"})
    checks = {key:a[key] == b[key] for key in DIGESTS}
    checks.update(work=not input_differences and not work,
                  receivers=not any(receiver.values()) and (not a["flags"] & 2 or a["shared"]>0),
                  candidates=px["maskCandidates"]>0 and px["fastMaskCandidates"]==0 and py["fastMaskCandidates"]>0
                  and candidates["maskCandidates"]==candidates["ignoredMaskCandidates"]==0,
                  paths=not any(paths.values()) and left["shadowVisible"]>0,
                  display=display["differentPixels"]==0 and display["nonEmpty"])
    failed = [key for key in LAYERS if not checks[key]]
    return dict(tick=x["tick"],effectTick=a["tick"],request=x["requestId"],
                frames=[x["frameSequence"],y["frameSequence"]],checks=checks,passed=not failed,
                firstDifference=next(iter(failed),None),differentLayers=failed,workDifferences=work,
                hashDifferences={k:[a[k],b[k]] for k in DIGESTS if a[k]!=b[k]},
                physicalMaterialEqual=checks["material"],partitionEqual=checks["partition"],
                receiverDelta=receiver,candidateDelta=candidates,pathDelta=paths,display=display)


def compare(left, right, mode, runs):
    require((left,right) in PAIRS, "Only fixed-density comparisons are defined")
    a,b = runs[left],runs[right]
    inputs = audit.matched_inputs(a,b)
    frames = []
    for tick,x,y in zip(TICKS[mode],a["frames"],b["frames"],strict=True):
        expect(x,tick=tick)
        expect(y,tick=tick)
        display = display_delta(audit.read_rgb(a,x),audit.read_rgb(b,y))
        frames.append(compare_frame(x,y,mode,display,inputs))
    first = next((f for f in frames if not f["passed"]),None)
    return dict(reference=left,trial=right,inputDifferences=inputs,frames=frames,passed=first is None,
                firstFailedTick=first["tick"] if first else None,
                firstDifference=first["firstDifference"] if first else None,
                failedTicks={key:[f["tick"] for f in frames if not f["checks"][key]] for key in LAYERS})


def collect(result):
    prefix,api,mode = result["prefix"],result["backend"],result["mode"]
    require(re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*",prefix),"Invalid capture prefix")
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    product = result["product"] = archive(prefix,api,ledger)
    seed = uint(product["fixedTime"],"deterministicSeed",bits=32,minimum=1)
    runs = result["observations"]
    capture = single_capture if mode=="single" else audit.capture
    for arm in ARMS:
        run = f"{prefix}-{mode}-{arm}-{api}"
        try:
            state = capture(run,api,arm,ledger,product)
            expect(state,shaderFixtureSha256=product["shaderFixtureSha256"])
            raw = checked_bytes(scene.CAPTURES/run/(STEM+".log"),state["logSha256"])
            bind_inputs(raw,mode,arm,state["frames"],seed)
            runs[arm] = state
        except (ValueError,KeyError,OSError,IndexError,TypeError,AttributeError,OverflowError) as exc:
            result["errors"].append(f"{run}: {type(exc).__name__}: {exc}")
    for left,right in PAIRS:
        if left in runs and right in runs:
            try:
                result["comparisons"].append(compare(left,right,mode,runs))
            except (ValueError,KeyError,OSError,IndexError,TypeError,AttributeError,OverflowError) as exc:
                result["errors"].append(f"{left}/{right}: {type(exc).__name__}: {exc}")
    if result["errors"]:
        return
    require(set(runs) == set(ARMS) and len(result["comparisons"]) == len(PAIRS),"Incomplete capture matrix")
    for state in runs.values():
        expect(state,**{key:runs["full"][key] for key in
                        ("sourceCommit","assets","shaderInventorySha256","shaderFixtureSha256")})
    expect(product,**audit.product())
    result["evidenceComplete"] = True
    result["passed"] = all(pair["passed"] for pair in result["comparisons"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix",required=True)
    parser.add_argument("--mode",required=True,choices=TICKS)
    parser.add_argument("--backend",required=True,choices=scene.APIS)
    parser.add_argument("--output",required=True,type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.GorgeIncidentInputs.v1",prefix=args.prefix,mode=args.mode,backend=args.backend,
                  evidenceComplete=False,passed=False,visualApproval=False,performanceQualification=False,
                  observations={},comparisons=[],errors=[],layerOrder=LAYERS,
                  scope="Only registered colour requests at the listed logical ticks. Effect tick is logical tick minus "
                        "one. The first difference follows the listed observation order and does not imply causality. "
                        "Material is the physical slot digest. Partition renumbers slots in first-pixel order and "
                        "cannot establish identical material properties. Both must match. Inputs and raw irradiance "
                        "are log digests. Only the final displayed PPM has pixel-level differences here. Candidate "
                        "totals and ignored counts must match. Fast evaluations must be absent on the reference and "
                        "nonzero on the alpha arm. Deltas are trial minus reference. No cross-density, timing, "
                        "long-term stability or production qualification is inferred.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            collect(result)
        except Exception as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        finally:
            json.dump(result,out,allow_nan=False,indent=2)
            out.write("\n")
    for error in result["errors"]:
        print(error)
    for pair in result["comparisons"]:
        print(pair["reference"],pair["trial"],[(f["tick"],f["differentLayers"]) for f in pair["frames"]])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

"""Compare six explicitly registered native Gorge sampling windows at ticks 898–900."""
import argparse
import json
from pathlib import Path
import re

import numpy as np

import gorge_lod_event as event
import history_parity as history
import matrix
import scene_transport as scene
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
from scene_outliers import registered
import analyze_temporal_window as temporal


NAME, STEM = event.NAME, event.STEM
ARMS = temporal.GORGE_SAMPLING
OPTIONS = {"full":"-SceneGIMaskAudit", "alpha":"-SceneGIMask alpha -SceneGIMaskAudit",
           "compare":"-SceneGIMask compare", "shared":"-SceneGIProbes -SceneGIMaskAudit",
           "both":"-SceneGIMask alpha -SceneGIProbes -SceneGIMaskAudit",
           "compare-shared":"-SceneGIMask compare -SceneGIProbes"}
TICKS = (898,899,900)
EXACT = (("full","alpha"), ("full","compare"), ("shared","both"), ("shared","compare-shared"))
DENSITY = (("full","shared"), ("alpha","both"), ("compare","compare-shared"))
LIMITS = dict(mae=1.0, maxBias=0.5, p95=4, p99=12, largeFraction=0.001)
CANDIDATES = ("maskCandidates","fastMaskCandidates","ignoredMaskCandidates")
RASTER = ("tick","requestId","cameraIdentity","jitterX","jitterY","stationaryRasterCoverage",
          "historySampled","historyResetReasons","visibleObjects","opaqueDraws","transparentDraws",
          "shadowDraws","localShadowDraws","vegetationVelocityDraws","submission")


def selected_runs(prefix, api, overrides):
    require(api in scene.APIS and re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*",prefix), "Invalid run selection")
    runs = {arm:f"{prefix}-window-{arm}-{api}" for arm in ARMS}
    seen = set()
    for spec in overrides:
        arm, sep, run = spec.partition("=")
        require(sep and arm in ARMS and arm not in seen and re.fullmatch(
            r"[A-Za-z0-9][A-Za-z0-9-]*" + re.escape(f"-window-{arm}-{api}") + r"(?:-r[1-9][0-9]*)?",run),
            f"Invalid or duplicate explicit run {spec}")
        runs[arm] = run
        seen.add(arm)
    return runs


def study_for(run, api, arm, ledger):
    root = scene.CAPTURES / run
    study, pin = registered(root/"study.json",ledger,run)
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    task, = (v for v in feature["verification"] if v["id"] == run)
    expect(task,command=f"& ./Samples/RenderVerseSamples/Tools/CaptureRealScenes.ps1 -RunId {run} "
           f"-BuildDir build/win_x64_release -Preset win_x64_release -Configuration Release -Backend {api} "
           "-Scenes rainfall-gorge -ShowcaseProfile realtime -Pipelines deferred -RenderPath direct "
           "-View walkthrough -CaptureTick 900 -Width 2560 -Height 1440 -BorderlessWindow "
           "-SceneGI diffuse -SceneGISamples 1 -CaptureWindow 3 " + OPTIONS[arm])
    expect(study,backend=api,runId=run,view="walkthrough",renderPath="direct",sceneGI="diffuse",
           sceneGISamples=1,sceneGISamplingFlags=ARMS[arm],captureTick=900,captureWindow=3,
           showcaseProfile="realtime",preset=matrix.PRESET,configuration="Release",visualApproval=False,
           width=2560,height=1440)
    return root,study,pin


def product():
    root = scene.BIN/"Assets"/matrix.PACKAGES[NAME]
    catalog, manifest = root/"catalog.json",root/"renderverse-samples.json"
    raw, source = checked_bytes(catalog), checked_bytes(manifest)
    doc = parse(source)
    entry, = (s for s in doc["samples"] if s["id"] == NAME)
    camera, = (c for c in entry["cameraBookmarks"] if c["id"] == "walkthrough")
    require(TICKS[-1] in entry["captureTicks"], "Missing Gorge walkthrough endpoint")
    return dict(executableSha256=digest(checked_bytes(scene.EXE)),package=str(root),catalog=str(catalog),
                catalogSha256=digest(raw),manifest=str(manifest),manifestSha256=digest(source),
                fixedTime=matrix.read_fixed_time(doc,NAME),camera=camera,adapter=matrix.GPU,
                assetIds=sorted(x["id"] for x in parse(raw)["assets"]))


def raster_passes(execution, arm):
    # Keep the actual pass sequence, including the probe selection when requested.
    features = execution["features"]
    names = {}
    for row, (owner,phase) in zip(features,history.SPLIT,strict=True):
        passes = row["graphPassNames"]
        require(type(passes) is list and all(type(k) is str and k for k in passes), "Invalid graph pass names")
        expect(row,featureId=owner,phase=phase,requirement="required",graphPassCount=len(passes),
               executedGraphPassCount=len(passes),contractCompletedWithoutGraphWork=not passes)
        temporal.validate_split_readiness(row)
        names[owner] = passes
    temporal.validate_gi_owners(features,dict(diffuseGIFeatureId=13),probes=bool(ARMS[arm] & 2))
    for owner, name in ((4,"GBufferPass"),(4,"ShadowPass"),(4,"CameraVelocityPass"),(4,"ObjectVelocityPass"),
                        (5,"DeferredLightingPass"),(7,"GTAOTemporalResolve"),(6,"RiverSurface"),
                        (2,"ExposureAdaptation"),(2,"TAAResolve"),(2,"ToneMapping")):
        require(names[owner].count(name) == 1, "Incomplete or duplicate pass " + name)
    return names


def validate_frames(rows, arm):
    require(len(rows) == 3, "Expected three sampling frames")
    _, lights, tables, _ = scene.SCENES[NAME]
    initial = uint(rows[0],"frameSequence",minimum=TICKS[0])
    light = uint(rows[0]["sceneGI"],"lightContentKey",minimum=1)
    for i,(tick,row) in enumerate(zip(TICKS,rows,strict=True)):
        expect(row,tick=tick,requestId=i+1,frameSequence=initial+i,sceneGIRequest="diffuse",sceneGISamples=1,
               sceneGISamplingFlags=ARMS[arm],historySampled=True,historyCommitted=True,historyResetReasons=0,
               taaExecuted=True,aoExecuted=True,aoConsumed=True,iblExecuted=True,fallbackUsed=False,
               localShadowDraws=0,cameraIdentity=rows[0]["cameraIdentity"])
        stats = row["sceneGI"]
        expect(stats,lightContentKey=light,**dict(zip(scene.LIGHTS,lights,strict=True)),
               **dict(zip(scene.TABLES,tables,strict=True)))
        temporal.validate_scene_counters(stats,row["diffuseGI"],initial+i,"diffuse",1,sampling_flags=ARMS[arm])
        for key in ("cameraIdentity","visibleObjects","opaqueDraws","shadowDraws","vegetationVelocityDraws"):
            uint(row,key,minimum=1)
        uint(stats,"shadowVisible",minimum=1)


def capture(run, api, arm, ledger, context):
    root,study,pin = study_for(run,api,arm,ledger)
    require(re.fullmatch("[0-9a-f]{40}", study["sourceCommit"]) and
            checksum(study["executableSha256"],"executable") == context["executableSha256"],
            "Missing source or changed executable")
    current, rows = temporal.read_gorge_sampling(root,arm)
    require(current == study, "Study changed during audit")
    validate_frames(rows,arm)
    item, = study["results"]
    report = root/(STEM+".json")
    expect(item,scene=NAME,pipeline="deferred",report=str(report),catalog=context["catalog"],
           deterministicSeed=context["fixedTime"]["deterministicSeed"])
    require(checksum(item["catalogSha256"],"catalog") == context["catalogSha256"],"Changed asset catalog")
    sample = parse(checked_bytes(report,item["reportSha256"]))
    expect(sample,assetId=scene.SCENES[NAME][0],assetLoaded=True,diagnostics=True,
           screenshotPath=str(root/(STEM+".ppm")))
    expect(sample["readiness"],minimumFrames=900,maximumFrames=2400)
    view = sample["visualContractReceipt"]
    expect(view,manifestContentSha256=context["manifestSha256"],fixedTimeNumerator=1,fixedTimeDenominator=60,
           deterministicSeed=item["deterministicSeed"])
    launch = parse(checked_bytes(root/(STEM+"-launch.json"),item["launchSha256"]))
    expect(launch,readyTimeoutMs=1200000,sceneGISamplingFlags=ARMS[arm])
    require("--borderless-window" in launch["arguments"], "Missing borderless capture")
    uint(launch,"processElapsedMs",minimum=1)
    scene.check_native(parse(checked_bytes(root/(STEM+"-native.json"),item["nativeSha256"])),api)
    log = root/(STEM+".log")
    scene.check_log(checked_bytes(log,item["logSha256"]).decode("utf8","replace"),api)
    require(matrix.check_log(log) == item["logSha256"].lower(), "Log changed")
    shader = scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders"/history.BACKENDS[api]
    inventory = digest(json.dumps(study["shaders"],separators=(",",":")).encode())
    proof = history.check_shaders(study,shader,{"inventorySha256":inventory},False)
    matrix.asset_location(sample,context["catalog"],declared_root=context["package"],manifest=context["manifest"])
    assets = history.check_assets(sample,Path(context["package"]))
    require(sorted(assets) == context["assetIds"],"Incomplete Gorge assets")
    route = event.route(sample)
    expect(route,chunks=64)
    require(abs(route["elapsedSeconds"] - 15.0) < .001 and route["cumulativeMeshLODSwitches"] > 0,
            "Wrong walkthrough endpoint")
    execution, d = view["renderExecutionReceipt"], sample["renderDiagnostics"]
    scene.check_history(execution,d,rows[-1]["frameSequence"])
    passes = raster_passes(execution,arm)
    expect(execution["lighting"],csmExecutionReady=True,iblExecutionReady=True)
    expect(execution["deferredOpaque"],available=True,status="completed",executedPacketCount=rows[-1]["opaqueDraws"])
    expect(d,renderSceneObjectCount=scene.SCENES[NAME][2][0],renderSceneLightCount=1,renderSceneValueLightCount=1,
           vegetationVelocityDraws=rows[-1]["vegetationVelocityDraws"],materialUsedFallback=False,
           directionalShadowSamplingEnabled=True,directionalShadowOutputReady=True)
    work = {k:uint(d,k) for k in ("activeCameraCutRevision","directionalShadowCasterCount","directionalShadowMapSize",
            "directionalShadowProducedCascadeCount","directionalShadowResolvedCascadeCount",
            "opaqueInstancingExecutedPacketCount","gpuSceneAttemptedObjectCount","gpuScenePublishedObjectCount",
            "gpuSceneFrameUploadBytes","gpuSceneFrameUploadRangeCount","directRasterInstanceUploadBytes",
            "directRasterInstanceIndexUploadBytes")}
    return dict(run=run,studySha256=pin,sourceCommit=study["sourceCommit"],assets=assets,route=route,
                shaderInventorySha256=inventory,shaderFixtureSha256=proof,finalRasterWork=work,passes=passes,
                profileHash=uint(execution,"profileHash",minimum=1),finalFrameIdentity=execution["frameIdentity"],
                finalViewIdentity=execution["viewIdentity"],frames=rows,**{key:item[key] for key in event.PINS})


def differences(a, b, keys):
    return [k for k in keys if type(a[k]) is not type(b[k]) or a[k] != b[k]]


def non_gi_passes(passes):
    # Owner IDs are integers in memory and decimal object keys after JSON.
    owners = {}
    for key, names in passes.items():
        require(type(key) in (int, str) and re.fullmatch("[1-9][0-9]*", str(key)) and
                int(key) not in owners, "Invalid or repeated render owner")
        owners[int(key)] = names
    require(13 in owners, "Missing scene illumination owner")
    del owners[13]
    return owners


def matched_inputs(reference, trial):
    fields = differences(reference,trial,("sourceCommit","assets","route","shaderInventorySha256",
                                         "shaderFixtureSha256","profileHash","finalRasterWork"))
    if non_gi_passes(reference["passes"]) != non_gi_passes(trial["passes"]):
        fields.append("nonGiPasses")
    return fields


def matched_frame(a, b):
    result = differences(a,b,RASTER)
    result.extend("sceneGI."+k for k in differences(a["sceneGI"],b["sceneGI"],
                  (*scene.TABLES,*scene.LIGHTS,"lightContentKey","receivers","tablesReused")))
    result.extend("diffuseGI."+k for k in differences(a["diffuseGI"],b["diffuseGI"],
                  ("historySampled","historyCommitted")))
    return result


def errors(before, after):
    """GorgeProbes thresholds and full-density edge mask from RTInventory/Probe/evaluate.py."""
    require(before.shape == after.shape and before.ndim == 3 and min(before.shape[:2]) >= 2 and
            before.shape[2] == 3 and before.dtype == after.dtype == np.uint8,"Expected matching RGB8")
    delta = after.astype(np.int16)-before
    absolute = np.abs(delta)
    worst = absolute.max(axis=2)
    bias = delta.mean(axis=(0,1))
    y = (before.astype(np.int32) @ np.array([54,183,19],np.int32)) >> 8
    edge = np.zeros_like(y,dtype=bool)
    vertical = np.abs(np.diff(y,axis=0)) >= 12
    horizontal = np.abs(np.diff(y,axis=1)) >= 12
    edge[1:] |= vertical
    edge[:-1] |= vertical
    edge[:,1:] |= horizontal
    edge[:,:-1] |= horizontal
    p95,p99 = np.percentile(worst,[95,99])
    values = dict(mae=float(absolute.mean()),maxBias=float(np.abs(bias).max()),p95=float(p95),p99=float(p99),
                  largeFraction=float(np.mean(worst>32)))
    gates = {k:values[k] <= limit for k,limit in LIMITS.items()}
    return dict(values=values,gates=gates,passed=all(gates.values()),meanRGB=bias.tolist(),pixels=int(worst.size),
                differentPixels=int(np.count_nonzero(worst)),maxChannel=int(worst.max()),outliers=int((worst>32).sum()),
                edgePixels=int(edge.sum()),edgeMae=float(absolute[edge].mean()) if edge.any() else None,
                smoothMae=float(absolute[~edge].mean()) if not edge.all() else None), delta


def residual(previous, delta):
    diff = np.abs(delta-previous)
    return dict(meanAbsRGB=float(diff.mean()),maxChannel=int(diff.max()),p99=float(np.percentile(diff.max(axis=2),99)))


def read_rgb(state, row):
    return scene.image_bytes(scene.CAPTURES/state["run"]/row["image"],row["imageSha256"]).reshape(1440,2560,3)


def compare(left, right, runs):
    require((left,right) in EXACT+DENSITY, "Unknown comparison")
    a,b = runs[left],runs[right]
    same = (left,right) in EXACT
    inputs = matched_inputs(a,b)
    previous = None
    frames = []
    for tick,x,y in zip(TICKS,a["frames"],b["frames"],strict=True):
        expect(x,tick=tick)
        expect(y,tick=tick)
        src,trial = read_rgb(a,x),read_rgb(b,y)
        sx,sy = x["sceneGI"],y["sceneGI"]
        gx,gy = x["diffuseGI"],y["diffuseGI"]
        px,py = sx["sampling"],sy["sampling"]
        diffs = matched_frame(x,y)
        gates = dict(matchedInputs=not inputs and not diffs,
                     nonEmptyReadbacks=all(int(p.max())-int(p.min()) > 16 for p in (src,trial)),
                     auditedMasks=px["maskCandidates"]>0 and py["maskCandidates"]>0,
                     fastCandidates=all(not (ARMS[tag] & 1) or data["fastMaskCandidates"] > 0
                                        for tag,data in ((left,px),(right,py))))
        frame = dict(tick=tick,workDifferences=diffs,checks=gates,
                     candidateDelta={k:py[k]-px[k] for k in CANDIDATES},
                     rayDelta=gy["rays"]-gx["rays"],hitDelta=gy["hits"]-gx["hits"],
                     rayFraction=gy["rays"]/gx["rays"],
                     sameDrawPlanHash=x["drawPlanHash"] == y["drawPlanHash"],
                     sameObjectHash=x["executedObjectIdHash"] == y["executedObjectIdHash"])
        if same:
            frame["differentPixels"] = int(np.count_nonzero(np.any(src != trial,axis=2)))
            frame["counterDifferences"] = (differences(gx,gy,("rays","hits","reflectedRays")) +
                differences(sx,sy,scene.WORK) + differences(px,py,("tracedReceivers","sharedReceivers")))
            gates.update(rgb8Exact=frame["differentPixels"] == 0,transportExact=not frame["counterDifferences"])
        else:
            error,delta = errors(src,trial)
            frame["error"] = error
            if previous is not None:
                frame["temporal"] = residual(previous,delta)
            previous = delta
            gates.update(quality=error["passed"],shared=py["sharedReceivers"]>0,
                         fewerTraced=0<py["tracedReceivers"]<px["tracedReceivers"],fewerRays=frame["rayDelta"]<0)
        frame["passed"] = all(gates.values())
        frames.append(frame)
    return dict(reference=left,trial=right,sameDensity=same,inputDifferences=inputs,
                frames=frames,passed=all(f["passed"] for f in frames))


def collect(result):
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    context = result["product"] = product()
    runs = result["observations"]
    for arm,run in result["selection"].items():
        try:
            runs[arm] = capture(run,result["backend"],arm,ledger,context)
        except (ValueError,TypeError,KeyError,OSError,IndexError,AttributeError,OverflowError) as exc:
            result["errors"].append(f"{run}: {type(exc).__name__}: {exc}")
    for left,right in EXACT+DENSITY:
        if left in runs and right in runs:
            result["comparisons"].append(compare(left,right,runs))
    require(not result["errors"] and set(runs) == set(ARMS), "Incomplete audited windows")
    require(product() == context, "Product changed during audit")
    result["evidenceComplete"] = True
    result["qualityPassed"] = all(pair["passed"] for pair in result["comparisons"])
    result["passed"] = result["qualityPassed"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix",required=True)
    parser.add_argument("--backend",required=True,choices=scene.APIS)
    parser.add_argument("--run",action="append",default=[],metavar="ARM=RUN_ID",
                        help="Explicitly select a registered rerun, e.g. full=sample05-window-full-dx12-r1")
    parser.add_argument("--output",required=True,type=Path)
    args = parser.parse_args()
    selection = selected_runs(args.prefix,args.backend,args.run)
    result = dict(schema="RVX.GorgeSampling.v1",backend=args.backend,prefix=args.prefix,selection=selection,
                  passed=False,evidenceComplete=False,qualityPassed=False,visualApproval=False,
                  performanceQualification=False,observations={},comparisons=[],limits=LIMITS,errors=[],
                  scope="Only ticks 898–900 on this walkthrough. Camera identity, tick, jitter, route, history "
                        "and raster counts are proxies. No equality of camera matrices, depth, velocity or material "
                        "attachments is claimed. Draw hashes are process-local. Candidate counters include repeated "
                        "traversals and visibility rays. Edge and fixed-pixel temporal residuals are descriptive. "
                        "The 1 spp reference includes noise. No timing or long-term stability conclusion.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            collect(result)
        except Exception as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
            raise
        finally:
            json.dump(result,out,indent=2,allow_nan=False)
            out.write("\n")
    for pair in result["comparisons"]:
        print(pair["reference"],pair["trial"],pair["passed"],[r["rayFraction"] for r in pair["frames"]])
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()

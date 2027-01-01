"""Audit the two counterbalanced full / alpha / shared / both Gorge sampling rounds."""
import argparse
from datetime import datetime
import json
from pathlib import Path
import re
from statistics import median

import gorge_sampling as optical
import history_parity as history
import matrix
import scene_transport as scene
import transport_cost as cost
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
from scene_outliers import HOME, registered


NAME = optical.NAME
CAMERA = matrix.camera_for(NAME, True)
ORDER = ("full", "alpha", "both", "shared")
FLAGS = {"full":0, "alpha":1, "shared":2, "both":3}
OPTIONS = {"full":[], "alpha":["--scene-gi-mask","alpha"], "shared":["--scene-gi-probes"],
           "both":["--scene-gi-mask","alpha","--scene-gi-probes"]}
COUNT = 840
WINDOW = [61, 900]


def schedule(prefix, api):
    require(api in scene.APIS and re.fullmatch("[A-Za-z0-9][A-Za-z0-9-]*", prefix), "Invalid selection")
    return [(n, arm, f"{prefix}-cost-{api}-{n}-{arm}") for n, order in ((1,ORDER),(2,ORDER[::-1]))
            for arm in order]


def check_order(rounds, prefix, api, optical_time):
    require([(r["round"],r["arm"],r["study"]) for r in rounds] == schedule(prefix,api),
            "Expected all eight independent processes in counterbalanced order")
    previous = optical_time
    for r in rounds:
        start, end = (datetime.fromisoformat(r[k]) for k in ("processStartedAtUtc","processExitedAtUtc"))
        require(previous <= start < end, "Overlapping, reordered or premature timing run: " + r["study"])
        previous = end


def check_optical(result, prefix, api):
    expect(result, schema="RVX.GorgeSampling.v1", backend=api, prefix=prefix, evidenceComplete=True,
           passed=True, qualityPassed=True, errors=[], visualApproval=False, performanceQualification=False,
           limits=optical.LIMITS)
    selected = result["selection"]
    require(set(selected) == set(result["observations"]) == set(optical.ARMS), "Missing optical arm")
    optical.selected_runs(prefix,api,[f"{k}={v}" for k,v in selected.items()])
    pairs = optical.EXACT + optical.DENSITY
    require(len(result["comparisons"]) == len(pairs), "Incomplete optical comparisons")
    for pair, (left,right) in zip(result["comparisons"],pairs,strict=True):
        same = (left,right) in optical.EXACT
        expect(pair, reference=left, trial=right, passed=True, sameDensity=same, inputDifferences=[])
        for tick, frame in zip(optical.TICKS, pair["frames"], strict=True):
            expect(frame, tick=tick, passed=True, workDifferences=[])
            expect(frame["checks"], matchedInputs=True, nonEmptyReadbacks=True, auditedMasks=True, fastCandidates=True)
            if same:
                expect(frame["checks"], rgb8Exact=True, transportExact=True)
                expect(frame, differentPixels=0, counterDifferences=[])
            else:
                expect(frame["checks"], quality=True, shared=True, fewerTraced=True, fewerRays=True)
                expect(frame["error"], passed=True)
                for k,limit in optical.LIMITS.items():
                    value = frame["error"]["values"][k]
                    require(type(value) in (float,int) and 0 <= value <= limit and frame["error"]["gates"][k] is True,
                            "Optical threshold failed: " + k)


def optical_gate(prefix, api, ledger, feature):
    label = f"{prefix}-optical-{api}"
    artifact, pin = registered(HOME/(label+".json"),ledger,label)
    check_optical(artifact,prefix,api)
    context = optical.product()
    expect(artifact,product=context)
    first = artifact["observations"]["full"]
    for arm, item in artifact["observations"].items():
        run = artifact["selection"][arm]
        root, study, study_pin = optical.study_for(run,api,arm,ledger)
        expect(item,run=run,studySha256=study_pin,sourceCommit=study["sourceCommit"])
        optical.validate_frames(item["frames"],arm)
        require(not optical.matched_inputs(first,item), "Mixed optical studies")
        row, = study["results"]
        expect(row,**{k:item[k] for k in optical.event.PINS})
        window = parse(checked_bytes(root/(optical.STEM+"-window.json"),item["windowSha256"]))
        expect(window,frames=item["frames"])
    record, = [e for e in feature["evidence"] if e["verificationId"] == label]
    when = datetime.fromisoformat(record["recordedAt"])
    require(when.utcoffset() is not None, "Missing optical verification time zone")
    return artifact, pin, when


def check_flags(source, arm):
    if FLAGS[arm]:
        expect(source,sceneGISamplingFlags=FLAGS[arm])
    else:
        require("sceneGISamplingFlags" not in source, "Sampling flags on unmodified control")


def check_policy(summary, evidence, api):
    expect(summary,sceneGIComparisonRound=True,performanceQualification=False,pairs=1,
           sceneGIBudgetPolicy="dx12-hard-vulkan-reference-v1",backends=[api],
           evaluatesRealtimeBudget=True,minimumFps=60,frameBudgetMs=16.67)
    row, = summary["runs"]
    expect(row,backend=api,budgetRole="hard" if api == "dx12" else "reference",pair=1)
    cost.check_outcome(summary,evidence)


def read_summary(root, feature, api, arm, context, anchor):
    label = root.name
    task, = [t for t in feature["verification"] if t["id"] == label]
    record, = [e for e in feature["evidence"] if e["verificationId"] == label]
    path = root/"summary.json"
    expect(task,expectedArtifact=path.relative_to(scene.ROOT).as_posix(),required=True)
    expect(record,artifact=task["expectedArtifact"],command=task["command"])
    prefix = (f"& ./Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId {label} "
              f"-BuildDir build/win_x64_release -Preset win_x64_release -Backend {api} -Scenes {NAME} "
              "-ShowcaseProfile realtime -Pipeline deferred -RenderPath direct -View hero -BorderlessWindow -PythonExe ")
    suffix = " -Motion -SceneGI diffuse -SceneGISamples 1 -MotionEndTick 900 -SceneGIComparisonRound"
    if FLAGS[arm] & 1:
        suffix += " -SceneGIMask alpha"
    if FLAGS[arm] & 2:
        suffix += " -SceneGIProbes"
    require(re.fullmatch(re.escape(prefix)+r"[^ |;&]+"+re.escape(suffix),task["command"]),
            "Wrong registered comparison command")
    pin = checksum(record["artifactSha256"],label)
    summary = parse(checked_bytes(path,pin))
    matrix.tails.validate_summary(summary)
    check_policy(summary,record,api)
    check_flags(summary,arm)
    catalog = dict(root=context["package"], path=context["catalog"], sha256=context["catalogSha256"].upper(),
                   manifest=context["manifest"], manifestSha256=context["manifestSha256"].upper())
    expect(summary,**matrix.COMMON,runId=label,sourceCommit=anchor["sourceCommit"],
           executableSha256=context["executableSha256"].upper(),catalogs={NAME:catalog},motion=True,
           cameras={NAME:CAMERA},showcaseProfile="realtime",extent=[2560,1440],warmupFrames=60,
           measuredFrames=COUNT,measuredTickRange=WINDOW,pipeline="deferred",prepareAhead=False,
           workerObservation="",deferredInstancing=False,sceneGI="diffuse",sceneGISamples=1,
           sceneGIDiagnosticReadbackBytesPerFrame=128,
           shaderInventoryHashes={api:anchor["shaderInventorySha256"].upper()})
    require(not set(summary).intersection(("queueMode","shaderRootOverride","readyLimits")),
            "Unexpected diagnostic mode")
    shader = scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders"/history.BACKENDS[api]
    proof = history.check_shaders(dict(shaders=summary["shaderHashes"][api],cookedShaderRoot=str(shader),
                                     shaderFixtureSha256=summary["shaderFixtureSha256"][api]),shader,
                                  dict(inventorySha256=anchor["shaderInventorySha256"]),False)
    require(proof == anchor["shaderFixtureSha256"], "Timing and optical shaders differ")
    return summary, pin, shader, record["exitCode"]


def check_launch(launch, api, arm, directory, shader, fixed, config):
    check_flags(launch,arm)
    expect(launch,executable=str(scene.EXE),shaderRoot=str(shader),sceneGI="diffuse",sceneGISamples=1,
           camera=CAMERA,measuredTickRange=WINDOW,traceSetup=False)
    expected = ["--sample",NAME,"--backend",api,"--pipeline","deferred","--showcase-profile","realtime",
                "--quality","high","--render-path","direct","--width","2560","--height","1440","--view","walkthrough",
                "--cooked-shader-root",str(shader),"--smoke","--no-validation","--wait-ready",
                "--report",str(directory/"sample.json"),"--ready-timeout-ms","600000","--ready-max-frames","2400",
                "--frames",str(COUNT),"--assessment-profile","benchmark","--assessment-report",str(directory/"assessment.json"),
                "--benchmark-frame-series",str(directory/"frames.json"),"--scene-gi","diffuse","--scene-gi-samples","1",
                *OPTIONS[arm],"--borderless-window"]
    require(launch["arguments"] == expected, "Unexpected native arguments or audit instrumentation")
    env = launch["environment"]
    require(set(env) == {"RVX_SHOWCASE_PREPARE_AHEAD","RVX_SHOWCASE_SETUP_TIMING","RVX_SHOWCASE_WORKER_OBSERVATION",
                         "RVX_VALIDATION_RUN_ID","RVX_VALIDATION_PRESET","RVX_VALIDATION_SOURCE_COMMIT"},
            "Unexpected environment override")
    expect(env,RVX_SHOWCASE_PREPARE_AHEAD="0",RVX_SHOWCASE_SETUP_TIMING="0",RVX_SHOWCASE_WORKER_OBSERVATION="")
    matrix.check_fixed_time(config,fixed)
    parts = config.split("|")
    sampling = [f"scene-gi-sampling={FLAGS[arm]}"] if FLAGS[arm] else []
    require([p for p in parts if p.startswith("scene-gi")] == ["scene-gi=diffuse","scene-gi-samples=1",*sampling]
            and not any(p.startswith("room-") for p in parts), "Wrong sampling fingerprint")
    return [p for p in parts if p not in sampling]


def changes(reference, actual):
    result = {}
    for k in sorted(reference.keys() | actual.keys()):
        a,b = reference.get(k), actual.get(k)
        if k not in reference or k not in actual or type(a) is not type(b) or a != b:
            result[k] = dict(reference=a, observed=b)
            if type(a) is type(b) is int:
                result[k]["delta"] = b-a
    return result


def transport(stats, gi):
    # Optical captures count AnyHit invocations. Timing removes that
    # instrumentation, retaining the same receiver population and rays.
    sample = stats.get("sampling",{})
    return dict({k:v for k,v in stats.items() if k != "sampling"},
                tracedReceivers=sample.get("tracedReceivers",stats["receivers"]),
                sharedReceivers=sample.get("sharedReceivers",0),
                **{k:gi[k] for k in ("rays","hits","reflectedRays","historySampled","historyCommitted")})


def gi_evidence(d, run, seq, receipt, exposure, arm):
    proof = run["sceneGI"]
    for obj in (proof,d):
        check_flags(obj,arm)
    expect(d,sceneGIRequest="diffuse",sceneGISamples=1,textureIBLEnabled=True,diffuseGIFrameSequence=seq,
           diffuseGIHistoryFrameSequence=seq,diffuseGIRequested=True,diffuseGICompleted=True,
           diffuseGIHistoryCommitted=True,diffuseGIInvalidSamples=0,diffuseGIFailureMask=0,litReflectionRays=0)
    require("presentedSSRTrace" not in d and "pointBounce" not in d, "Unexpected reflection or light probe")
    stats = d["sceneGI"]
    expect(proof,frameSequence=seq,mode="diffuse",samples=1,diffuseGIFeatureId=13,rays=d["diffuseGIRays"],
           hits=d["diffuseGIHits"],reflectedRays=0,historySampled=d["diffuseGIHistorySampled"],
           historyCommitted=True,lighting=receipt["lighting"],exposureStateContentHash=exposure,
           sceneGI=stats,presentedSSRTrace=None)
    gi = dict(featureId=13,requested=True,completed=True,frameSequence=seq,historyFrameSequence=seq,
              historySampled=proof["historySampled"],historyCommitted=True,invalidSamples=0,failureMask=0,
              exposureStateContentHash=exposure,rays=proof["rays"],hits=proof["hits"],reflectedRays=0)
    expected = FLAGS[arm] or None
    for source in (stats,proof["sceneGI"]):
        optical.temporal.validate_scene_counters(source,gi,seq,"diffuse",1,sampling_flags=expected)
        if expected:
            expect(source["sampling"],maskCandidates=0,fastMaskCandidates=0,ignoredMaskCandidates=0)
    return transport(stats,gi)


def endpoint(sample, run, series, anchor, api, arm):
    last = series["rows"][-1]
    seq = uint(last,"sourceFrameSequence",minimum=900)
    expect(last,tick=900)
    matrix.check_last_frame(run,sample,last)
    expect(sample,visualContractReceipt=None,screenshotPath="",diagnostics=False,assetLoaded=True,
           assetId=scene.SCENES[NAME][0])
    expect(sample["readiness"],waitRequested=True,ready=True,minimumFrames=COUNT,maximumFrames=2400,timeoutMs=600000)
    d = sample["renderDiagnostics"]
    receipt = d["sceneGIExecutionReceipt"]
    expect(receipt,schemaVersion=13,backend=api,requestedRecipe="deferred",resolvedRecipe="deferred",quality="high",
           available=True,graphComposed=True,executionSucceeded=True,presented=True,succeeded=True,diagnostic="")
    expect(receipt["build"],sourceCommit=anchor["sourceCommit"],preset=matrix.PRESET)
    revision = uint(d,"engineRequiredSceneRevision",minimum=1)
    expect(receipt["frameIdentity"],frameSequence=seq,surfaceGeneration=series["surfaceGeneration"],sceneRevision=revision)
    uint(receipt["frameIdentity"],"configurationRevision",minimum=1)
    expect(receipt["viewIdentity"],role="main",subViewIndex=0,cameraEntityPacked=uint(d,"activeCameraIdentity",minimum=1))
    expect(d,renderSceneRequiredRevision=revision,engineRequiredSceneFrameSequence=seq,renderSceneFrameSequence=seq,
           renderPolicyReportFrameSequence=seq,directionalShadowSamplingEnabled=True,directionalShadowOutputReady=True,
           materialUsedFallback=False,opaqueExecutionCompleted=True,opaqueExecutedDrawCountAvailable=True,
           gpuDrivenOpaqueDirectDrawCount=last["work"]["opaqueDraws"],renderPolicySelectedTier="Direct",
           renderPolicyExecutedTier="Direct",renderPolicyTierFallbackReason="None",renderPolicyExecutionStatus="Completed")
    expect(receipt["lighting"],csmExecutionReady=True,iblExecutionReady=True,pointLightRequestedCount=0,
           pointLightAdmittedCount=0,spotLightRequestedCount=0,spotLightAdmittedCount=0,
           pointLightOverflowCount=0,spotLightOverflowCount=0)
    uint(receipt["lighting"],"primaryDirectionalLightId",minimum=1)
    expect(receipt["deferredOpaque"],available=True,status="completed",executedPacketCount=last["work"]["opaqueDraws"])
    require(uint(receipt["deferredOpaque"],"plannedPacketCount") >= last["work"]["opaqueDraws"], "Missing opaque work")
    exposure = scene.check_history(receipt,d,seq)
    observed = gi_evidence(d,run,seq,receipt,exposure,arm)
    passes = optical.raster_passes(receipt,arm)
    capture = parse(checked_bytes(scene.CAPTURES/anchor["run"]/(optical.STEM+".json"),anchor["reportSha256"]))
    original = capture["visualContractReceipt"]["renderExecutionReceipt"]
    final = anchor["frames"][-1]
    expected = transport(final["sceneGI"],final["diffuseGI"])
    keys = (*anchor["finalRasterWork"],"renderSceneObjectCount","renderSceneLightCount","renderSceneValueLightCount",
            "vegetationVelocityDraws","transparentExecutedDrawCount")
    work = {k:uint(d,k) for k in keys}
    expected_work = {k:uint(capture["renderDiagnostics"],k) for k in keys}
    def view(execution):
        post = execution["postProcess"]
        return dict(view=execution["viewIdentity"],profileHash=uint(execution,"profileHash",minimum=1),
                    **{k:post[k] for k in ("currentJitterPixels","previousJitterPixels","exposureMode")})
    diffs = dict(transport=changes(expected,observed),raster=changes(expected_work,work),
                 camera=changes(view(original),view(receipt)),route=changes(anchor["route"],optical.event.route(sample)),
                 passes=changes(anchor["passes"],{str(k):v for k,v in passes.items()}))
    return dict(frameIdentity=receipt["frameIdentity"],opticalFrameIdentity=anchor["finalFrameIdentity"],
                opticalRun=anchor["run"],exposureStateContentHash=exposure,work=work,transport=observed,
                differences={k:v for k,v in diffs.items() if v})


def workloads(rows):
    result = {}
    for row in rows:
        work = row["work"]
        require(set(work) == {*matrix.tails.WORK_COUNTERS,"opaqueDraws","packetReferenceBytes","packetReferenceCount"},
                "Unexpected workload schema")
        for key in work:
            uint(work,key)
        require("hostNs" not in row and "preparedAhead" not in row, "Unexpected host trace or preparation mode")
        result[row["tick"]] = {**work, **{"submission."+k:v for k,v in row["submission"].items()}}
    return result


def optical_work(actual, frames):
    differences = []
    for row in frames:
        tick = row["tick"]
        expected = dict(visibleObjects=row["visibleObjects"],opaqueDraws=row["opaqueDraws"],
                        directionalShadowDraws=row["shadowDraws"],localShadowDraws=row["localShadowDraws"],
                        **{"submission."+k:v for k,v in row["submission"].items()})
        delta = changes(expected,{k:actual[tick][k] for k in expected})
        if delta:
            differences.append(dict(tick=tick,fields=delta))
    return differences


def workload_changes(control, trial):
    require(control.keys() == trial.keys(), "Unmatched workload ticks")
    changes_by_tick = []
    for tick, before in control.items():
        delta = changes(before,trial[tick])
        if delta:
            changes_by_tick.append(dict(tick=tick,fields=delta))
    return changes_by_tick


def cpu_gpu(rows):
    metrics = {k:[] for k in ("accepted","beginAcquire","present","activeProxy","waitProxy","gpu")}
    for row in rows:
        c = row["cpuNs"]
        accepted, begin, present = (uint(c,k) for k in ("accepted","frameBeginAcquire","present"))
        require(accepted >= begin+present, "Acquisition and presentation exceed the accepted CPU interval")
        for k,v in (("accepted",accepted),("beginAcquire",begin),("present",present),
                    ("activeProxy",accepted-begin-present),("waitProxy",begin+present)):
            metrics[k].append(v/1e6)
        metrics["gpu"].append(row["gpu"]["terminalCriticalPathMs"])
    def distribution(values):
        ordered = sorted(values)
        n = len(values)
        return dict(mean=sum(values)/n,median=median(values),p95=ordered[(95*n+99)//100-1],
                    p99=ordered[(99*n+99)//100-1],max=ordered[-1])
    return {k:distribution(v) for k,v in metrics.items()}


def read_round(feature, api, n, arm, label, context, anchor):
    root = scene.BUILD/"ShowcasePerformance"/label
    summary, pin, shader, exit_code = read_summary(root,feature,api,arm,context,anchor)
    run, = summary["runs"]
    run_id, identity, rows = matrix.tails.read_run(root,summary,run)
    directory = root/run["artifacts"]
    require({p.name for p in root.iterdir()} == {"summary.json",directory.name} and
            {p.name for p in directory.iterdir()} == cost.FILES, "Unexpected timing artifact inventory")
    cost.proof_files(directory,run)
    pins = run["evidenceSha256"]
    def read(file):
        return parse(checked_bytes(directory/file,pins[file]))
    launch,sample,series = map(read,("launch.json","sample.json","frames.json"))
    expect(launch,shaderFixtureSha256=summary["shaderFixtureSha256"][api])
    fingerprint = read("assessment.json")["metadata"]["fingerprint"]
    expect(fingerprint,platform="windows-x64")
    config = check_launch(launch,api,arm,directory,shader,context["fixedTime"],identity[0][3])
    matrix.check_time(launch)
    matrix.check_device(run["device"])
    expect(sample["assessment"],enabled=True,reportPath=str(directory/"assessment.json"))
    matrix.asset_location(sample,context["catalog"],declared_root=context["package"],manifest=context["manifest"])
    assets = history.check_assets(sample,Path(context["package"]))
    require(assets == anchor["assets"] and sorted(assets) == context["assetIds"], "Wrong loaded assets")
    asset_keys = []
    for asset in sample["assets"]:
        content = asset["observedContentIdentity"]
        asset_keys.append(f"{asset['kind']}:{asset['id']}@cooked-artifact:self-contained-artifact:sha256:"
                          f"{content['digest']}:bytes={content['byteCount']}:files=1")
    require(fingerprint["assetSet"] == "rvx-asset-set-v1|"+"|".join(sorted(asset_keys)), "Wrong asset fingerprint")
    times = matrix.timings(summary,run,run_id,rows)
    uint(run["timings"],"p99PresentIntervalNs",minimum=1)
    matrix.tails.summarize_intervals_ns(sorted(row["presentIntervalNs"] for row in rows),run,True)
    work = workloads(rows)
    paths = cost.path_messages(checked_bytes(directory/"stdout.log",pins["stdout.log"]).decode("utf8","replace"),
                               times["firstMeasuredFrame"],times["lastMeasuredFrame"])
    require(paths["observedMessages"] and not paths["reportedTruncations"], "Missing or truncated transport")
    record = dict(study=label,runId=run_id,round=n,arm=arm,summarySha256=pin,evidenceSha256=pins,
                  runnerExitCode=exit_code,budgetRole=run["budgetRole"],meetsBudget=run["meetsBudget"],
                  budgetMissReasons=run["budgetMissReasons"],processStartedAtUtc=launch["processStartedAtUtc"],
                  processExitedAtUtc=launch["processExitedAtUtc"],timings=times,phaseMs=cpu_gpu(rows),
                  identity=dict(device=run["device"],engineBuild=fingerprint["engineBuild"],
                                revision=fingerprint["sampleRevision"],configuration=config,
                                memoryQuerySupported=times["memoryQuerySupported"]),
                  pathObservations=paths,endpoint=endpoint(sample,run,series,anchor,api,arm),
                  opticalRasterDifferences=optical_work(work,anchor["frames"]),
                  workloadSha256=digest(json.dumps(work,sort_keys=True,separators=(",",":")).encode()))
    return record,work


def effects(values):
    full,alpha,both,shared = (values[arm] for arm in ORDER)
    return dict(alphaAtFull=alpha-full,alphaAtShared=both-shared,sharingAtDefault=shared-full,
                sharingAtAlpha=both-alpha,bothMinusFull=both-full,
                meanAlphaEffect=((alpha-full)+(both-shared))/2,
                meanSharingEffect=((shared-full)+(both-alpha))/2,
                interaction=(both-shared)-(alpha-full))


def factorial(rounds):
    results = []
    for n in (1,2):
        members = {r["arm"]:r for r in rounds if r["round"] == n}
        metrics = {}
        for arm in ORDER:
            phase, times = members[arm]["phaseMs"], members[arm]["timings"]
            present = times["presentReturnIntervalMs"]
            metrics[arm] = dict(intervalMean=present["mean"],intervalP95=present["p95"],intervalP99=present["p99"],
                                **{k+"Mean":v["mean"] for k,v in phase.items()},
                                **{k+"Median":v["median"] for k,v in phase.items()})
        results.append(dict(round=n,armsMs=metrics,contrastsMs={
            k:effects({arm:metrics[arm][k] for arm in ORDER}) for k in metrics["full"]}))
    return results


def collect(prefix, api, report):
    plan = schedule(prefix,api)
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    feature, = [f for f in ledger["features"] if f["id"] == "gfx-24"]
    audit,pin,when = optical_gate(prefix,api,ledger,feature)
    context = audit["product"]
    reference = audit["observations"]["full"]
    report.update(opticalSha256=pin,opticalRecordedAt=when.isoformat(),product=context,
                  sourceCommit=reference["sourceCommit"],shaderFixtureSha256=reference["shaderFixtureSha256"],
                  shaderInventorySha256=reference["shaderInventorySha256"],measurementTicks=WINDOW,warmupFrames=60,
                  plannedOrder=[label for _,_,label in plan])
    records = report["rounds"]
    control = None
    for n,arm,label in plan:
        try:
            row, work = read_round(feature,api,n,arm,label,context,audit["observations"][arm])
            if control is None:
                control = work
            delta = workload_changes(control,work)
            row.update(workloadDifferences=delta,changedTicks=len(delta),
                       configurationDifferences=changes(records[0]["identity"],row["identity"]) if records else {})
            records.append(row)
        except Exception as error:
            report["errors"].append(f"{label}: {type(error).__name__}: {error}")
    require(not report["errors"], "Incomplete or invalid comparison inputs")
    check_order(records,prefix,api,when)
    require(optical.product() == context, "Program or staged package changed during the comparison")
    misses = [r["study"] for r in records if not r["meetsBudget"]]
    unmatched = [r["study"] for r in records if r["workloadDifferences"] or r["configurationDifferences"]
                 or r["endpoint"]["differences"] or r["opticalRasterDifferences"]]
    report.update(totalIntervals=len(records)*COUNT,workloadReference=records[0]["study"],
                  evidenceComplete=True,unmatched=unmatched,matched=not unmatched,budgetMisses=misses,
                  observedDx12BudgetMet=not misses if api=="dx12" else None,
                  contrastDefinition="Milliseconds. Negative is faster. Interaction = both - shared - alpha + full.",
                  contrastsEligible=not unmatched,contrastsByRound=factorial(records))
    require(not unmatched,"Mismatched workloads, configuration or optical endpoints. Contrasts are descriptive only.")
    report["passed"] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix",required=True)
    parser.add_argument("--backend",required=True,choices=scene.APIS)
    parser.add_argument("--output",required=True,type=Path)
    args = parser.parse_args()
    report = dict(schema="RVX.GorgeSamplingCost.v1",backend=args.backend,prefix=args.prefix,passed=False,
                  evidenceComplete=False,performanceQualification=False,visualApproval=False,rounds=[],errors=[],
                  scope="Two counterbalanced walkthrough rounds per arm. A pass certifies comparable evidence only. "
                        "DX12 deadline misses are retained, Vulkan is a reference. Terminal GPU time covers the frame. "
                        "CPU activeProxy = accepted - frameBeginAcquire - present. The latter two stages form waitProxy "
                        "and can include work. No pure wait, exclusive GI cost or CPU/GPU sum is inferred. "
                        "The 128-byte diagnostic copy runs every frame. Only the last frame has GI counters. "
                        "Camera and raster evidence do not establish pixel or matrix identity across processes.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            collect(args.prefix,args.backend,report)
        except Exception as error:
            report["errors"].append(f"{type(error).__name__}: {error}")
            raise
        finally:
            json.dump(report,out,indent=2,allow_nan=False)
            out.write("\n")
    print(args.backend,report["totalIntervals"],"intervals,",len(report["budgetMisses"]),"deadline misses")


if __name__ == "__main__":
    main()

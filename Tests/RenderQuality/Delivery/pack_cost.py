"""Replay four ordered Gather timing rounds, independently of static optical equivalence."""
import argparse
from dataclasses import dataclass
from itertools import combinations
import json
from pathlib import Path
import re
from statistics import median
from types import MappingProxyType

import adaptive_capture as capture
import adaptive_cost as clocks
import gather_schedule
import gorge_sampling as audit
import gorge_sampling_cost as timing
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require, uint
import pack_equivalence as optical
import scene_transport as scene
import summarize_showcase_gpu as gpu
import transport_cost as cost
import visibility_certificate as visibility


@dataclass(frozen=True)
class Study:
    prefix: str
    comparison: str
    reference: str
    repeat: str
    trial: str
    certificate: bool = False

    @property
    def rounds(self):
        return {k:self.prefix+suffix for k,suffix in (("a1","a"),("b1","b"),("b2","b"),("a2","r"))}

    @property
    def images(self):
        return dict(reference=self.reference, repeat=self.repeat, trial=self.trial)


PACK = Study("time56", "pack56", "pack56a", "pack56r", "pack56b")
UV = Study("timeuv56", "uv56", "pack56a", "pack56r", "uv56b")
VIS = Study("timevis56", "vis56", "vis56a", "vis56r", "vis56b", True)
STUDIES = (PACK, UV, VIS)
ROUNDS = MappingProxyType(PACK.rounds)
GROUPS = ("authored-living-room", "roadside-station", "rainfall-gorge", "bistro-showcase")
MODES = (("profile", "dx12"), ("profile", "vulkan"), ("motion", "dx12"))
OPTICAL = MappingProxyType(PACK.images)
LOCAL = ("frameSequence", "exposureStateContentHash", "lightingPlanIdentity")
PROGRAM = ("shaderInventorySha256", "shaderFixtureSha256")
ENVIRONMENT = frozenset(("RVX_SHOWCASE_PREPARE_AHEAD", "RVX_SHOWCASE_SETUP_TIMING", "RVX_SHOWCASE_WORKER_OBSERVATION",
                         "RVX_VALIDATION_RUN_ID", "RVX_VALIDATION_PRESET", "RVX_VALIDATION_SOURCE_COMMIT"))


def configuration(prefix):
    for study in STUDIES:
        if study.prefix == prefix:
            return study
    raise ValueError("Unknown timing prefix")


def campaign_name(prefix, new_cohort, repeat_visibility):
    configuration(prefix)
    if repeat_visibility:
        require(new_cohort and prefix == VIS.prefix, "Only the visibility campaign was interrupted")
        return prefix+"q"
    return prefix + ("p" if new_cohort else "")


def schedule(prefix, *, new_cohort=False, repeat_visibility=False):
    study = configuration(prefix)
    launch_prefix = campaign_name(prefix,new_cohort,repeat_visibility)
    return [(round_id, mode, api, name, f"{launch_prefix}-{round_id}-{mode}-{name}-{api}")
            for round_id in study.rounds for name in GROUPS for mode, api in MODES]


def validate_optical(report, record, api, study=PACK):
    expect(report, schema="RVX.GatherScheduleEquivalence.v1", backend=api, evidenceComplete=True, errors=[],
           diagnosticOnly=True, performanceQualification=False, visualApproval=False, **study.images)
    require(set(report["shots"]) == set(optical.SHOTS), "Incomplete optical inventory")
    passed = all(s["passed"] for s in report["shots"].values())
    expect(report, passed=passed)
    expect(record, exitCode=0 if passed else 1, result="passed" if passed else "failed")


def check_replay(rebuilt, report):
    for key, value in json.loads(json.dumps(rebuilt, allow_nan=False)).items():
        require(optical.fingerprint(value) == optical.fingerprint(report[key]), "Changed optical evidence: "+key)


def verify_certificate(replay, report, receipt, original, pin):
    require(replay["evidenceComplete"] and not replay["errors"], "Incomplete visibility replay")
    check_replay(replay, report)
    expect(replay["optical"], sha256=pin, passed=original["passed"])
    require(set(replay["shots"]) == set(original["shots"]) == set(optical.SHOTS), "Wrong certificate inventory")
    for k, shot in replay["shots"].items():
        expect(shot, opticalPassed=original["shots"][k]["passed"])
    gates = replay["summary"]
    expected = original["passed"] and gates["coveragePassed"] and gates["stableCertificates"] and all(
        s["passed"] for s in replay["shots"].values())
    expect(replay, passed=expected)
    expect(receipt, exitCode=0 if expected else 1, result="passed" if expected else "failed")


def certificate_report(feature, api, original, pin):
    label = f"vis56-proof-{api}"
    path = f"build/RVXBatch01/{label}.json"
    task, = (v for v in feature["verification"] if v["id"] == label)
    receipt, = (v for v in feature["evidence"] if v["verificationId"] == label)
    expect(task, required=True, expectedArtifact=path)
    expect(receipt, command=task["command"], artifact=path)
    raw = checked_bytes(scene.ROOT/path, receipt["artifactSha256"])
    report = parse(raw)
    expect(report, schema="RVX.GatherVisibilityCertificate.v1", prefix=VIS.comparison, backend=api,
           diagnosticOnly=True, performanceQualification=False, visualApproval=False, evidenceComplete=True, errors=[])
    # collect replays pack_equivalence against all original planes and images, then
    # binds each GPU echo to the exact frame, request and five optical digests.
    replay = dict(prefix=VIS.comparison, backend=api, errors=[], shots={}, evidenceComplete=False, passed=False)
    visibility.collect(replay)
    verify_certificate(replay,report,receipt,original,pin)
    return dict(sha256=digest(raw), exitCode=receipt["exitCode"], passed=replay["passed"],
                summary=replay["summary"], shots=replay["shots"],
                scope="Optical launches only. GAT2 forces AnyHit. Only GVS2 with trial arm 1 permits native "
                      "classification. Echoes and shadow counts cannot measure AnyHit calls or certify timed frames.")


def read_optical(feature, api, study=PACK):
    label = study.comparison+"-compare-"+api
    path = "build/RVXBatch01/"+label+".json"
    task, = (v for v in feature["verification"] if v["id"] == label)
    receipt, = (v for v in feature["evidence"] if v["verificationId"] == label)
    expect(task, required=True, expectedArtifact=path)
    require(task["command"].endswith(f" Tests/RenderQuality/Delivery/pack_equivalence.py --reference {study.reference} "
            f"--repeat {study.repeat} --trial {study.trial} --backend {api} --output {path}"), "Wrong optical command")
    expect(receipt, command=task["command"], artifact=path)
    raw = checked_bytes(scene.ROOT/path, receipt["artifactSha256"])
    report = parse(raw)
    validate_optical(report, receipt, api, study)
    result = dict(sha256=digest(raw), exitCode=receipt["exitCode"], passed=report["passed"], summary=report["summary"],
                shots={k:dict(passed=s["passed"], comparisons=s["comparisons"]) for k,s in report["shots"].items()},
                sourceCommit=report["shots"]["hero-room"]["observations"]["reference"]["sourceCommit"])
    if study.certificate:
        result["visibility"] = certificate_report(feature, api, report, result["sha256"])
    else:
        rebuilt = dict(**study.images, backend=api, archives={}, isolation={}, shots={}, summary={}, errors=[])
        optical.collect(rebuilt)
        check_replay(rebuilt, report)
    return result


def visibility_seal(formal, timed, diagnostic):
    (stock, reference), (files, programs), (images, _) = formal, timed, diagnostic
    require(stock.keys() == files.keys() == images.keys() and len(stock) == 353, "Visibility archive layout changed")
    require(len({inventory[optical.HOST] for inventory in (stock, files, images)}) == 3,
            "Visibility clocks require a separate host from both optical and production")
    packages = [k for k in stock if k.startswith("Samples/") and k != optical.HOST]
    require(len(packages) == 8 and all(stock[k] == files[k] == images[k] for k in packages),
            "Visibility package differs from production")
    return dict(passed=True, distinctHosts=True, formalHost=stock[optical.HOST], timedHost=files[optical.HOST],
                opticalHost=images[optical.HOST], programs=optical.program_delta(reference, programs))


def inputs(ledger, api, study=PACK):
    products, archives = {}, {}
    a, b, _, r = study.rounds.values()
    for label in ("align56seal", a, b, r, *study.images.values()):
        product = products[label] = capture.first.product(label, api, ledger)
        archives[label] = optical.archive(product, api)
    controls = optical.compare_archives(archives[a], archives[r], True)
    trial = optical.compare_archives(archives[a], archives[b], False)
    if study.certificate:
        seal = {t:visibility_seal(archives["align56seal"], archives[t], archives[o])
                for t,o in ((a,study.reference), (r,study.repeat), (b,study.trial))}
    else:
        seal = optical.compare_archives(archives["align56seal"], archives[a], True)
    proofs = {}
    for timed, images in ((a,study.reference), (b,study.trial), (r,study.repeat)):
        files, stages = archives[timed]
        reference, programs = archives[images]
        require(files.keys() == reference.keys() and files[optical.HOST] != reference[optical.HOST],
                "Expected a distinct optical host and identical file inventory")
        require(all(files[k] == reference[k] for k in controls["packages"]), "Optical package drift")
        proof = optical.programs.identical(stages, programs)
        proofs[timed] = dict(optical=images, runtime=proof,
                            containerOnly=[k for k in stages if files[k] != reference[k]])
    return products, dict(identities={k:{key:v[key] for key in ("archiveSha256","executableSha256","shaderFixtureSha256")}
                                      for k,v in products.items()}, controls=controls, trial=trial, seal=seal,
                          opticalPrograms=proofs)


def profile_product(product, name):
    root = Path(product["archive"])
    package = scene.BIN/"Assets"/matrix.PACKAGES[name]
    catalog, manifest = package/"catalog.json", package/"renderverse-samples.json"
    def read(path):
        raw = checked_bytes(root/path.relative_to(scene.BUILD))
        checked_bytes(path, digest(raw))
        return parse(raw), digest(raw)
    assets, catalog_hash = read(catalog)
    samples, manifest_hash = read(manifest)
    sample, = (s for s in samples["samples"] if s["id"] == name)
    start = sample["captureTicks"][0]
    require(type(start) is int and start > 0, "Missing first capture tick")
    return dict(product, package=str(package), catalog=str(catalog), manifest=str(manifest),
                catalogSha256=catalog_hash, manifestSha256=manifest_hash,
                fixedTime=matrix.read_fixed_time(samples,name), startTick=start,
                assetIds=sorted(a["id"] for a in assets["assets"]))


def gpu_inputs(summary, launch, sample, product, name, api):
    folder = Path(product["archive"])/Path(product["shaderRoot"]).relative_to(scene.BUILD)
    inventory = checksum(summary["shaderInventoryHashes"][api], "inventory")
    fixture = scene.history.check_shaders(dict(shaders=summary["shaderHashes"][api], cookedShaderRoot=str(folder),
            shaderFixtureSha256=summary["shaderFixtureSha256"][api]), folder, dict(inventorySha256=inventory), False)
    expect(product, shaderFixtureSha256=fixture, executableSha256=checksum(summary["executableSha256"], "host"))
    expect(launch, executable=str(scene.EXE), shaderRoot=product["shaderRoot"], shaderInventorySha256=inventory.upper(),
           shaderFixtureSha256=fixture, executableSha256=summary["executableSha256"],
           catalogSha256=product["catalogSha256"].upper(), manifestSha256=product["manifestSha256"].upper())
    expect(summary, catalogs={name:dict(root=product["package"], path=product["catalog"],
           sha256=launch["catalogSha256"], manifest=product["manifest"], manifestSha256=launch["manifestSha256"])})
    matrix.asset_location(sample, product["catalog"], declared_root=product["package"], manifest=product["manifest"])
    assets = scene.history.check_assets(sample, Path(product["package"]))
    require(sorted(assets) == product["assetIds"], "Missing asset")
    return optical.fingerprint(assets)


def gpu_endpoint(sample, run, detail, last, product, *, ready_limit=2400):
    name, api = run["scene"], run["backend"]
    seq = uint(last,"sourceFrameSequence", minimum=1)
    expect(sample, schemaId="RVX.SampleReport", validationRunId=run["runId"], sampleName=name,
           requestedBackend=api, backend=api, quality="high", requestedRenderPath="direct", actualRenderPath="direct",
           showcaseProfile="realtime", width=2560, height=1440, fallbackReasons=[], visualContractReceipt=None,
           screenshotPath="", diagnostics=False, assetId=scene.SCENES[name][0], assetLoaded=True, **{"pass":True})
    expect(sample["readiness"], waitRequested=True, ready=True, minimumFrames=product["startTick"],
           maximumFrames=ready_limit, timeoutMs=600000)
    expect(sample["assessment"], enabled=False)
    expect(sample["runtimeComposition"], cookedShaderProvider=True, qualifiedCookedShaderProvider=True,
           sourceShaderFallbackEnabled=False, cookedShaderRoot=product["shaderRoot"])
    d, proof = sample["renderDiagnostics"], run["sceneGI"]
    for doc in (d, proof):
        clocks.check_mode(doc, capture.BASE)
    gather_schedule.final_work(sample, detail, run, capture.BASE)
    _, lights, tables, _ = scene.SCENES[name]
    stats, receipt = d["sceneGI"], d["sceneGIExecutionReceipt"]
    expect(stats, tablesReused=True, **dict(zip(scene.TABLES,tables,strict=True)), **dict(zip(scene.LIGHTS,lights,strict=True)))
    expect(receipt["build"], sourceCommit=detail["sourceCommit"], preset=matrix.PRESET)
    expect(receipt["frameIdentity"], **{k:last[k] for k in ("sceneRevision","surfaceGeneration","configurationRevision")})
    expect(receipt["viewIdentity"], role="main", subViewIndex=0, cameraEntityPacked=d["activeCameraIdentity"])
    expect(d, engineRequiredSceneRevision=last["sceneRevision"], renderSceneRequiredRevision=last["sceneRevision"],
           renderSceneObjectCount=tables[0], sceneGISamples=1, **{field:last[k] for k,field in clocks.RASTER.items()},
           **dict.fromkeys(scene.history.NO_LOSS,0))
    audit.temporal.validate_gi_owners(receipt["features"],proof,ssr_mips=0 if name == audit.NAME else 12,gather=True)
    plan = receipt["lighting"]
    stable = dict(profile=uint(receipt,"profileHash",minimum=1), camera=run["camera"], lightContentKey=stats["lightContentKey"],
                  lighting={k:v for k,v in plan.items() if k != "lightingPlanIdentity"},
                  passes=[r["graphPassNames"] for r in receipt["features"]],
                  jitter=receipt["postProcess"]["currentJitterPixels"],
                  **{k:d[k] for k in (*clocks.first.RASTER_WORK,*scene.history.STAGED,*scene.history.EXECUTED)},
                  **{k:detail[k] for k in ("osBuild","capabilityHash","timestampFrequency","timestampValidBits",
                                           "seed","passSchemaHash","manifestSha256","startTick")})
    state = dict(frameSequence=seq, sceneRevision=last["sceneRevision"], view=receipt["viewIdentity"],
                 sceneLightStateHash=plan["sceneLightStateHash"], lightingPlanIdentity=plan["lightingPlanIdentity"],
                 exposureStateContentHash=proof["exposureStateContentHash"], transparentOrderHash=d["transparentOrderHash"])
    return dict(endpoint=stable, observedState=state, finalSceneGI=capture.work(dict(sceneGI=stats,diffuseGI=proof)))


def check_stdio(files):
    markers = (b"RVX_LINEAR_", b"RVX_GI_GATHER_REJECTIONS", b"RVX_CUT_", b"RVX_AO_",
               b"RVX_CAM_", b"RVX_AOPATH", b"RVX_POST_", b"RVX_MID_", b"RVX_PATH_TRACE", b"RVX_VIS_CERT")
    for name in ("stdout.log", "stderr.log"):
        clocks.check_timing_log(files[name])
        require(not any(k in files[name] for k in markers), "Readback instrumentation in timed launch")


def accept_run(entry, sample, launch, work, *, ready_limit=2400):
    require(set(launch["environment"]) == ENVIRONMENT, "Unexpected launch environment")
    args = launch["arguments"]
    require(ready_limit in (2400,10000) and args.count("--borderless-window") == 1 and
            args.count("--ready-timeout-ms") == args.count("--ready-max-frames") == 1 and
            args[args.index("--ready-timeout-ms")+1] == "600000" and
            args[args.index("--ready-max-frames")+1] == str(ready_limit), "Wrong window or readiness settings")
    bindings = optical.materials(sample)
    state = entry["observedState"]
    state.update(fullMetadataSha256=bindings["fullMetadataSha256"],
                 contentRevisionsSha256=optical.fingerprint(bindings["contentRevisions"]))
    stable = entry["endpoint"]
    stable.update(orderedMaterials=bindings["orderedContentSha256"], materialCount=bindings["count"],
                  assetClosureSha256=optical.fingerprint(sample["assets"]))
    # Source frame, plan handle and exposure chain carry process-local identities.
    stable.update({k:v for k,v in state.items() if k not in (*LOCAL, "fullMetadataSha256","contentRevisionsSha256")})
    entry.update(environment=launch["environment"], arguments=args, workloadSha256=optical.fingerprint(work),
                 physicalCoverage="last presentation only")


def profile(feature, label, name, api, product):
    root = scene.BUILD/"ShowcaseGpuPasses"/label
    summary, run, pin, code = clocks.summary_for(feature,root,name,api,capture.BASE,True)
    folder, files = clocks.artifacts(root,run,True)
    check_stdio(files)
    raw, detail, launch, sample = (parse(files[k]) for k in
                                  ("gpu-passes.json","gpu-summary.json","launch.json","sample.json"))
    for doc in (launch,raw,detail):
        clocks.check_mode(doc,capture.BASE)
    expected = profile_product(product,name)
    closure = gpu_inputs(summary,launch,sample,expected,name,api)
    # This validator recomputes every pass and terminal clock, enforces source
    # sequence continuity, unique receipts, pass order, and per-frame GI totals.
    require(gpu.summarize(files["gpu-passes.json"]) == detail, "Changed native GPU pass summary")
    gpu.validate_scene_gi_launch(detail,launch,folder/"gpu-passes.json")
    start = expected["startTick"]
    expect(detail, runId=run["runId"], backend=api, sample=name, view="hero", pipeline="deferred", quality="high",
           renderPath="direct", showcaseProfile="realtime", width=2560, height=1440, queueMode="GraphicsOnly",
           warmupFrames=60, measuredFrames=300, fixedNumerator=1, fixedDenominator=60, sceneGI="diffuse",
           sceneGISamples=1, seed=expected["fixedTime"]["deterministicSeed"], startTick=start,
           sourceCommit=summary["sourceCommit"], manifestSha256=expected["manifestSha256"],
           sceneGITimings=run["sceneGITimings"])
    expect(run, measuredTickRange=[start+61,start+360], device=detail["adapterName"]+"|"+detail["driverVersion"],
           pipeline="deferred", renderPath="direct", mostExpensivePasses=detail["passes"][:8])
    phases = detail["sceneGITimings"]
    expect(phases["total"], measured=True, executionsPerFrame=9)
    for k in ("trace","total","terminal"):
        require(0 < phases[k]["p50Ms"] <= phases[k]["p95Ms"], "Invalid GPU phase "+k)
    frames = raw["frames"]
    ready_limit = clocks.ready_frame_limit(label,name,api,capture.BASE,True)
    end = gpu_endpoint(sample,run,detail,frames[-1],expected,ready_limit=ready_limit)
    end["endpoint"].update(assetBindingsSha256=closure,shaderInventorySha256=launch["shaderInventorySha256"],
                           shaderFixtureSha256=launch["shaderFixtureSha256"])
    require(not cost.path_messages(files["stdout.log"].decode("utf8","replace"),
            detail["firstSourceFrameSequence"],detail["lastSourceFrameSequence"])["reportedTruncations"],
            "Truncated profiled path")
    work = {start+61+f["sampleIndex"]:{k:f[k] for k in (*gpu.COUNTERS,"sceneRevision","surfaceGeneration",
            "configurationRevision","sceneGIExecuted","executedTier","selectedTier","tierFallbackReason")} for f in frames}
    require(set(work) == set(range(start+61,start+361)), "Wrong GraphicsOnly work window")
    entry = dict(label=label, runId=run["runId"], sourceCommit=summary["sourceCommit"], device=run["device"],
                 summarySha256=pin, evidenceSha256=run["evidenceSha256"], runnerExitCode=code,
                 nativeExitCode=launch["exitCode"], diagnosticBytes=192, samplingFlags=65,
                 measuredTickRange=run["measuredTickRange"], timing=phases,
                 passes=[p for p in detail["passes"] if p["passName"] in capture.gather.ORDER],
                 receiptSetSha256=optical.fingerprint([f["receiptSha256"] for f in frames]), **end)
    accept_run(entry,sample,launch,work,ready_limit=ready_limit)
    return entry, work, matrix.check_time(launch)


def present(rows):
    require(len(rows) == 300, "Incomplete Present window")
    ordered = sorted(uint(r,"presentIntervalNs",minimum=1) for r in rows)
    return dict(meanFps=300e9/sum(ordered), p50=median(ordered)/1e6, p95=ordered[284]/1e6,
                p99=ordered[296]/1e6, max=ordered[-1]/1e6, over=sum(n > 16670000 for n in ordered))


def motion(feature, label, name, product):
    info = dict(programSha256=product["executableSha256"])
    entry, work, interval = clocks.read_motion(feature,label,name,capture.BASE,Path(product["archive"]),info)
    folder = scene.BUILD/"ShowcasePerformance"/label/(name+"-pair-1-dx12")
    files = {k:checked_bytes(folder/k,pin) for k,pin in entry["evidenceSha256"].items()}
    check_stdio(files)
    launch, sample, assessment, series = (parse(files[k]) for k in
                                          ("launch.json","sample.json","assessment.json","frames.json"))
    rows = series["rows"]
    require(set(work) == set(range(61,361)), "Invalid motion ticks")
    metrics = present(rows)
    require(abs(entry["meanFps"]-metrics["meanFps"]) < 1.e-6 and
            all(entry["presentMs"][k] == metrics[k] for k in ("p50","p95","p99","max")) and
            entry["overBudgetFrames"] == metrics["over"], "Incorrect Present tails")
    clocks_used = {(r["gpu"]["timestampFrequency"],r["gpu"]["timestampValidBits"]) for r in rows}
    require(len(clocks_used) == 1, "Changed GPU clock during motion")
    frequency,bits = clocks_used.pop()
    entry["endpoint"].update(timestampFrequency=frequency,timestampValidBits=bits,presentClock=series["presentIntervalClock"],
                             renderConfiguration=assessment["metadata"]["fingerprint"]["renderConfiguration"])
    entry["measuredTickRange"] = [61,360]
    accept_run(entry,sample,launch,work)
    return entry,work,interval


def delta(before, after, mode):
    if mode == "motion":
        return dict(fps=after["meanFps"]-before["meanFps"], overBudgetFrames=after["overBudgetFrames"]-before["overBudgetFrames"],
                    presentMs={k:after["presentMs"][k]-before["presentMs"][k] for k in ("p50","p95","p99","max")})
    return {k:{metric:after["timing"][k][metric]-v[metric] for metric in ("p50Ms","p95Ms")}
            for k,v in before["timing"].items() if v["measured"] and after["timing"][k]["measured"]}


def pair(a, b, x, y, mode, same_variant):
    require(len(x) == len(y) == 300, "Incomplete paired work")
    mismatches = timing.workload_changes(x,y)
    changes = timing.changes(a["endpoint"],b["endpoint"])
    shader = {k:changes.pop(k) for k in PROGRAM if k in changes and not same_variant}
    physics = timing.changes(a["finalSceneGI"],b["finalSceneGI"])
    observed = timing.changes(a["observedState"],b["observedState"])
    conditions = dict(recordedFrameWork=not mismatches, endpoint=not changes, finalSceneGI=not physics)
    return dict(matched=all(conditions.values()), conditions=conditions, causalAttribution=False,
                changedTicks=mismatches, changedTickCount=len(mismatches),
                endpointDifferences=changes, expectedProgramDelta=shader, finalPhysicalDifferences=physics,
                orderedBindingRevisionsExact="contentRevisionsSha256" not in observed,
                observedStateDifferences=observed, delta=delta(a,b,mode))


def compare_group(group, work, mode, images, ordered, *, ordered_blocks=True, same_build_device=True, complete=True):
    runs = group["runs"]
    comparisons = {}
    for a,b in combinations(ROUNDS,2):
        if a in runs and b in runs:
            comparisons[a+"-"+b] = pair(runs[a],runs[b],work[a],work[b],mode,a[0] == b[0])
    unmatched = [key for key,item in comparisons.items() if not item["matched"]]
    matched = len(comparisons) == 6 and not unmatched
    controls = dict(globalComplete=complete, sixPairs=len(comparisons) == 6, groupOrder=ordered, blockOrder=ordered_blocks,
                    sameBuildAndDevice=same_build_device, relatedOpticalControls=bool(images) and all(images.values()))
    for field in ("recordedFrameWork", "endpoint", "finalSceneGI"):
        controls[field] = controls["sixPairs"] and all(item["conditions"][field] for item in comparisons.values())
    coverage = dict(sceneGICounters="last presentation only", completeWindowPhysicalCounts=False,
                    materialBindings="last presentation only", opticalDuringTiming=False,
                    independentOpticalTicks={k:[898,899,900] if k == "window" else [118,119,120] for k in images},
                    physicalCounterTick={k:run["measuredTickRange"][-1] for k,run in runs.items()},
                    timedMotionOpticalCoverage="none" if mode == "motion" else "not a motion run",
                    workScope="raster and submission" if mode == "motion" else "raster, generations and pass execution")
    result = dict(comparisons=comparisons, unmatched=unmatched, optical=images,
                  timingMatched=matched, ordered=ordered, controlChecks=controls, controlsMatched=all(controls.values()),
                  coverage=coverage, causalAttribution=False)
    if len(comparisons) != 6:
        return result
    # Keep both orderings in the same B minus A direction. Never pool the
    # 300 intervals of independent launches into one fictitious long round.
    result["trialMinusControl"] = {key:delta(runs[a],runs[b],mode)
                                   for key,a,b in (("AB","a1","b1"),("BA","a2","b2"))}
    result["regressions"] = {}
    for key,d in result["trialMinusControl"].items():
        if mode == "profile":
            worse = [phase+"."+p for phase,v in d.items() for p,x in v.items() if x > 0]
        else:
            worse = [p for p,x in d["presentMs"].items() if x > 0]
            if d["fps"] < 0:
                worse.append("fps")
            if d["overBudgetFrames"] > 0:
                worse.append("overBudgetFrames")
        result["regressions"][key] = worse
    return result


def confirm_order(intervals):
    matrix.validate_intervals(list(intervals.values()))
    if set(intervals) != set(ROUNDS):
        return False
    return all(intervals[x][1] <= intervals[y][0] for x,y in combinations(ROUNDS,2))


def block_order(groups):
    blocks = {}
    for role in ROUNDS:
        times = [trials[role] for trials in groups.values() if role in trials]
        if len(times) != 12:
            return False
        blocks[role] = min(t[0] for t in times), max(t[1] for t in times)
    return all(blocks[a][1] <= blocks[b][0] for a,b in combinations(ROUNDS,2))


def visibility_restarted(feature):
    # Only this complete 48-launch cohort can supersede an occluded
    # visibility control. Preserve the unrelated completed measurements.
    planned = [item for item in feature["verification"] if item["id"].startswith(VIS.prefix+"q-")]
    if not planned:
        return False
    expected = {v[-1] for v in schedule(VIS.prefix,new_cohort=True,repeat_visibility=True)}
    require(len(planned)==len(expected)==48 and {x["id"] for x in planned}==expected and
            all(v["required"] is True for v in planned), "Incomplete visibility replacement")
    return True


def extended_cohort(feature):
    # One coherent plan across all three studies. A partial replacement
    # cannot be filled from an earlier control or a launch without timing.
    repeated = visibility_restarted(feature)
    expected = {row[-1] for study in STUDIES for row in schedule(study.prefix, new_cohort=True,
                repeat_visibility=repeated and study.certificate)}
    selected = [item for item in feature["verification"] if item["id"] in expected]
    if not selected:
        return False
    require(len(selected) == len(expected) == 144 and {t["id"] for t in selected} == expected and
            all(t["required"] is True for t in selected), "Incomplete extended readiness cohort")
    return True


def registered_timing(feature, label, name, api, mode, study=PACK, *, new_cohort=False, repeat_visibility=False):
    launch_prefix = campaign_name(study.prefix,new_cohort,repeat_visibility)
    require(label in {f"{launch_prefix}-{r}-{mode}-{name}-{api}" for r in study.rounds},
            "Timing command belongs to a different experiment")
    task = clocks.command(feature,label,name,api,capture.BASE,mode=="profile")
    owner, = (v for v in feature["verification"] if v["id"] == study.prefix+"-cost")
    interpreter = re.match(r"^& '([^']+)' -B -X utf8 ",owner["command"])
    require(interpreter and f" -PythonExe {interpreter[1]} " in task["command"], "Unknown registered Python executable")
    receipt, = (v for v in feature["evidence"] if v["verificationId"] == label)
    expect(receipt,command=task["command"],artifact=task["expectedArtifact"])
    return dict(label=label,command=task["command"],exitCode=receipt["exitCode"],result=receipt["result"],
                artifact=receipt["artifact"],sha256=receipt["artifactSha256"])


def host_build(feature):
    label = "timevis56a-host"
    task, = (v for v in feature["verification"] if v["id"] == label)
    receipt, = (v for v in feature["evidence"] if v["verificationId"] == label)
    path = f"build/RVXBatch01/{label}.log"
    expect(task, command="cmake --build build/win_x64_release --config Release --parallel 6 --target RenderVerseSamplesCooked",
           required=True, expectedArtifact=path)
    expect(receipt, command=task["command"], artifact=path, result="passed", exitCode=0)
    data = checked_bytes(scene.ROOT/path,receipt["artifactSha256"])
    require(data, "Empty visibility timing build log")
    return dict(label=label,sha256=digest(data),command=task["command"])


def seal_controls(result, complete, study=PACK):
    # A partial run or later archive mismatch must never leave a local positive decision behind.
    result["evidenceComplete"] = complete
    global_checks = result["globalChecks"] = dict(globalComplete=complete, sameBuildAndDevice=result["sameBuildAndDevice"],
                                                  blockOrder=result["orderedBlocks"])
    groups = result["groups"].values()
    for group in groups:
        group["controlChecks"].update(global_checks)
        group["controlsMatched"] = all(group["controlChecks"].values())
    result["evidenceMatched"] = all(global_checks.values()) and all(g["timingMatched"] and g["ordered"] for g in groups)
    result["opticalPassed"] = all(p["passed"] for p in result["optical"].values())
    result["controlsMatched"] = result["evidenceMatched"] and result["opticalPassed"] and all(g["controlsMatched"] for g in groups)
    if study.certificate:
        result["visibilityPassed"] = all(result["optical"][api]["visibility"]["passed"] for api in scene.APIS)
        result["controlsMatched"] &= result["visibilityPassed"]
    result["passed"] = result["controlsMatched"] and not result["budgetMisses"]


def collect(result):
    ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    new_cohort = extended_cohort(feature)
    restart = result["prefix"] == VIS.prefix and visibility_restarted(feature)
    plan = schedule(result["prefix"],new_cohort=new_cohort,repeat_visibility=restart)
    result["launchPrefix"] = campaign_name(result["prefix"],new_cohort,restart)
    result["bistroProfileReadyFrames"] = 10000 if new_cohort else 2400
    study = configuration(result["prefix"])
    rounds = study.rounds
    if study.certificate:
        result["visibilityHostBuild"] = host_build(feature)
        result["visibilityScope"] = ("Three independent hosts. The optical certificate identifies the echoed tag "
            "and arm for its own frames only. The timed qualification build emits no certificate log or optical "
            "planes. Neither its SHA nor successful final counters establish which timed frames echoed GVS2.")
    products = {}
    for api in scene.APIS:
        products[api], result["archives"][api] = inputs(ledger,api,study)
        result["optical"][api] = read_optical(feature,api,study)
    work, intervals, devices, commits = {}, {}, {}, set()
    for role, mode, api, name, label in plan:
        key = f"{mode}-{name}-{api}"
        group = result["groups"].setdefault(key,dict(mode=mode,scene=name,backend=api,runs={},receipts={}))
        product = products[api][rounds[role]]
        try:
            group["receipts"][role] = registered_timing(
                feature,label,name,api,mode,study,new_cohort=new_cohort,repeat_visibility=restart)
            if mode == "profile":
                entry, rows, interval = profile(feature,label,name,api,product)
            else:
                entry, rows, interval = motion(feature,label,name,product)
            require(entry["sourceCommit"] == result["optical"][api]["sourceCommit"], "Different optical source commit")
            entry.update(archive=rounds[role],archiveSha256=product["archiveSha256"],
                         measuredIntervalUtc=[t.isoformat() for t in interval])
            group["runs"][role] = entry
            work.setdefault(key,{})[role] = rows
            intervals.setdefault(key,{})[role] = interval
            devices.setdefault(api,set()).add(entry["device"])
            commits.add(entry["sourceCommit"])
            if mode == "motion":
                result["intervalCount"] += len(rows)
                if not entry["meetsBudget"]:
                    result["budgetMisses"].append(label)
            else:
                result["profileFrameCount"] += len(rows)
        except optical.BAD as exc:
            result["errors"].append(f"{label}: {type(exc).__name__}: {exc}")
    all_times = [x for group in intervals.values() for x in group.values()]
    matrix.validate_intervals(all_times)
    result["orderedBlocks"] = block_order(intervals)
    launches = [v for group in result["groups"].values() for v in group["runs"].values()]
    result["sameBuildAndDevice"] = (len(commits) == 1 and all(len(devices.get(k,set())) == 1 for k in scene.APIS))
    for key in ("runId","summarySha256"):
        require(len({v[key] for v in launches}) == len(launches), "Repeated launch "+key)
    for key,group in result["groups"].items():
        shots = result["optical"][group["backend"]]["shots"]
        related = {k:shots[k]["passed"] for k,name in capture.SHOTS.items() if name == group["scene"] and
                   (k != "window" or group["mode"] == "motion")}
        require(related, "No corresponding optical control")
        group.update(compare_group(group,work.get(key,{}),group["mode"],related,confirm_order(intervals.get(key,{})),
                                   ordered_blocks=result["orderedBlocks"],same_build_device=result["sameBuildAndDevice"],
                                   complete=False))
        if study.certificate:
            proof = result["optical"][group["backend"]]["visibility"]
            group["controlChecks"]["relatedVisibilityCertificates"] = all(proof["shots"][k]["passed"] for k in related)
            group["coverage"].update(timedVisibilityEcho=False, timedCertifiedFrames=None,
                                     opticalZeroShadowControl=group["scene"] == "authored-living-room")
        for receipt in group["receipts"].values():
            checked_bytes(scene.ROOT/receipt["artifact"],receipt["sha256"])
    for api in scene.APIS:
        for label,product in products[api].items():
            require(capture.first.product(label,api,ledger) == product, "Input archive changed during replay")
    complete = (not result["errors"] and len(result["groups"]) == 12 and len(launches) == 48 and
                result["intervalCount"] == 4800 and result["profileFrameCount"] == 9600)
    seal_controls(result,complete,study)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, choices=tuple(study.prefix for study in STUDIES))
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = dict(schema="RVX.GatherPackingCost.v1",prefix=args.prefix, passed=False, evidenceComplete=False,
                  evidenceMatched=False, controlsMatched=False, causalAttribution=False,
                  performanceQualification=False, visualApproval=False, jointGeometry=False,
                  archives={}, optical={}, groups={}, intervalCount=0, profileFrameCount=0, errors=[], budgetMisses=[],
                  scope="Two launches per variant, A1/B1/B2/A2. Each GraphicsOnly phase uses raw device ticks "
                        "within a frame before its distribution. Terminal excludes Present. Motion uses Present-return "
                        "intervals, nearest rank P95/P99 and the 60 FPS / 16.67 ms single-run checks. Six ordered "
                        "pair deltas are right minus left. AB and BA summaries both use trial minus control. "
                        "Final GI counters and material bindings cover only the last presentation. Launch flags, "
                        "environment and motion fingerprints are checked without an independent runtime CVar dump. "
                        "Optical witnesses use separate executables and windows. No timed frame has synchronized "
                        "optical evidence. Static Hero images do not cover motion, and the Gorge walkthrough "
                        "witness at 898-900 lies outside the measured 61-360 motion ticks. All timing deltas are "
                        "descriptive even if all observed controls match. Full-window physical work is unknown. "
                        "Neither four-round acceptance nor virtual geometry qualification is attempted.")
    with args.output.open("x",encoding="utf8") as out:
        try:
            collect(result)
        except optical.BAD as exc:
            result["errors"].append(f"{type(exc).__name__}: {exc}")
        json.dump(result,out,indent=2,allow_nan=False)
        out.write("\n")
    print("Complete",result["evidenceComplete"], "controls matched",result["controlsMatched"],
          "budget misses",len(result["budgetMisses"]))
    if not result["passed"]:
        print(result["errors"])
        raise SystemExit(1)


if __name__ == "__main__":
    main()

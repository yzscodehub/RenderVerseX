"""Audit four fixed-view Direct-only GPU timestamp sessions, independently of the joint budget."""
import argparse
from collections import Counter
from pathlib import Path
import struct
import sys

for _parent in Path(__file__).resolve().parents:
    _quality = _parent/"Tests/RenderQuality"
    if (_quality/"VirtualGeometry/Delivery/joint_run.py").is_file():
        sys.path[:0] = [str(_quality/"VirtualGeometry/Delivery"), str(_quality/"Delivery")]
        break

import joint_run as joint
import adaptive_cost
import cinematic_cost as clock
import cinematic_uhd as uhd
import matrix
from matrix import checked_bytes, expect, parse, require, uint
import media_programs
import pack_cost
import pack_equivalence
import scene_transport as scene
import summarize_showcase_gpu as gpu
import transport_cost


PREFIX = joint.QUALIFICATION_PREFIX
ORDERED_PREFIX = joint.ORDERED_QUALIFICATION_PREFIX
PREFIXES = (PREFIX, ORDERED_PREFIX)
LABEL = PREFIX+"-direct-attribution"
NAMES = clock.NAMES
ERRORS = clock.KNOWN_ERRORS + (RuntimeError, struct.error)
START = dict(room=120, station=120, gorge=24, bistro=24)
GI = frozenset(scene.gi_passes())
SCOPE = ("Four separate 2560x1440 DX12 Hero sessions, full-density diffuse 1 spp, ordinary Direct geometry. "
         "GraphicsOnly timestamps exclude CPU, acquisition and Present. Gaps are unassigned GPU timeline spans, "
         "not measurements of stalls. Only the last measured presentation has physical GI counters. "
         "Replay checks the archive and current Cooked files. The non-GI remainder includes the shared "
         "RayTracingSceneBuild, which is also reported separately. No VG, motion, visual equivalence, "
         "normal-queue attribution or FPS qualification.")


def ready(tag):
    return 10000 if tag == "bistro" else 2400


def task(tag, prefix=PREFIX):
    require(tag in NAMES and prefix in PREFIXES, "Unknown Direct diagnostic scene or prefix")
    key = f"{prefix}-direct-pass-{tag}-dx12"
    command = (f"& ./Samples/RenderVerseSamples/Tools/MeasureShowcasePerformance.ps1 -RunId {key} "
               f"-BuildDir build/win_x64_release -Preset win_x64_release -Backend dx12 -Scenes {NAMES[tag]} "
               f"-ShowcaseProfile realtime -Pipeline deferred -RenderPath direct -View hero -BorderlessWindow "
               f"-PythonExe {clock.PYTHON} -SceneGI diffuse -SceneGISamples 1 -TraceGpuPasses")
    if tag == "bistro":
        command += " -GpuReadyMaxFrames 10000"
    return key, command, f"build/win_x64_release/ShowcaseGpuPasses/{key}/summary.json"


def product(ledger, prefix=PREFIX, *, live=None):
    """Bind the Direct route to its registered generation, or verify the installed host."""
    require(prefix in PREFIXES, "Unknown Direct diagnostic prefix")
    if live is None:
        live = prefix == ORDERED_PREFIX
    identity = joint.product(ledger, prefix, "gallery56d", live=live)
    media_programs.validate_final(ledger, identity)
    label = joint.registered_task(ledger, prefix, "prepare")
    path = joint.LAB/(label+".json")
    prepared = joint.load_evidence(ledger, label, path)
    expect(prepared, schema="RVX.JointSceneInputs.v1", prefix=prefix, evidenceComplete=True, passed=True,
           errors=[], performanceQualification=False, **identity)
    if live:
        expect(prepared, commit=joint.current_commit())
    return dict(**identity, prepareSha256=scene.history.registered_hash(path, ledger, label),
                sourceCommit=prepared["commit"], shaderFixtureSha256=prepared["verifiedFixtures"]["dx12"],
                executableSha256=identity["host"], archive=str(joint.LAB/(prefix+"-inputs")),
                shaderRoot=str(scene.BUILD/"Tests/Fixtures/Gfx25CandidateShaders/DX12"))


def plain(doc, *, explicit_zero=False):
    require(not any(k.startswith(("virtualGeometry", "sceneGISurface", "sceneGIRadiance", "sceneGIAdaptive"))
                    or k in ("geometryPageActivity", "geometrySurfaces", "workBudget", "shutdownWorkBudget",
                             "gpuSceneBudget", "sceneGIComparisonRound", "diffuseGITransmissionSegments")
                    for k in doc), "Unexpected geometry, budget or GI experiment")
    if explicit_zero:
        expect(doc, sceneGISamplingFlags=0)
    else:
        require("sceneGISamplingFlags" not in doc, "Unexpected sampler override")


def study(summary, tag, identity, prefix=PREFIX):
    key, _, _ = task(tag, prefix)
    name = NAMES[tag]
    camera = matrix.camera_for(name, False)
    start = START[tag]
    plain(summary)
    expect(summary, schema="RVX.ShowcaseGpuPassStudy", **matrix.COMMON, runId=key,
           sourceCommit=identity["sourceCommit"], executableSha256=identity["host"].upper(),
           showcaseProfile="realtime", pipeline="deferred", extent=[2560,1440], backends=["dx12"],
           motion=False, prepareAhead=False, deferredInstancing=False, cameras={name:camera},
           traceSetup=False, workerObservation="", pairs=1, warmupFrames=60, measuredFrames=300,
           diagnosticOnly=True, queueMode="GraphicsOnly", shaderRootOverride=False, evaluatesRealtimeBudget=False,
           sceneGI="diffuse", sceneGISamples=1, sceneGIDiagnosticReadbackBytesPerFrame=128, errors=[], passed=True,
           readyLimits=dict(maxFrames=ready(tag), timeoutMs=600000))
    require(not set(summary).intersection(("frameBudgetMs", "minimumFps", "presentClock", "measuredTickRange",
                                           "sceneGIBudgetPolicy", "memoryScope")), "Mixed clock protocols")
    run, = summary["runs"]
    folder = name+"-pair-1-dx12"
    expect(run, runId=key+"-"+folder, scene=name, backend="dx12", pipeline="deferred", renderPath="direct",
           camera=camera, executedTier="Direct", artifacts=folder, measuredTickRange=[start+61,start+360])
    matrix.check_device(run["device"])
    plain(run)
    plain(run["sceneGI"])
    return run


def replay(files, directory, run, tag, expected):
    raw, saved, launch, sample = (parse(files[name]) for name in
                                ("gpu-passes.json", "gpu-summary.json", "launch.json", "sample.json"))
    for doc in (raw, saved):
        plain(doc, explicit_zero=True)
    plain(launch)
    plain(sample)
    plain(sample["renderDiagnostics"])
    detail = gpu.summarize(files["gpu-passes.json"])
    require(pack_equivalence.fingerprint(detail) == pack_equivalence.fingerprint(saved),
            "GPU summary differs from complete timestamp replay")
    gpu.validate_scene_gi_launch(detail, launch, directory/"gpu-passes.json")
    expect(detail, runId=run["runId"], sample=NAMES[tag], backend="dx12", view="hero", pipeline="deferred",
           renderPath="direct", quality="high", showcaseProfile="realtime", sourceCommit=expected["sourceCommit"],
           preset=matrix.PRESET, manifestSha256=expected["manifestSha256"], startTick=START[tag],
           seed=expected["fixedTime"]["deterministicSeed"], fixedNumerator=1, fixedDenominator=60,
           sceneGI="diffuse", sceneGISamples=1, sceneGITimings=run["sceneGITimings"])
    expect(run, device=detail["adapterName"]+"|"+detail["driverVersion"], mostExpensivePasses=detail["passes"][:8])
    expect(detail["sceneGITimings"]["total"], measured=True, executionsPerFrame=7)
    expect(detail["sceneGITimings"]["selection"], measured=False)
    require("gather" not in detail["sceneGITimings"], "Unexpected gather phase")
    args = launch["arguments"]
    require(set(launch["environment"]) == pack_cost.ENVIRONMENT and args.count("--borderless-window") == 1
            and args[args.index("--ready-max-frames")+1] == str(ready(tag))
            and args[args.index("--ready-timeout-ms")+1] == "600000", "Unexpected readiness or environment")
    expect(launch, measuredTickRange=run["measuredTickRange"])
    return raw["frames"], detail, launch, sample


def physical(sample, run, last, tag, expected):
    seq = last["sourceFrameSequence"]
    expect(sample, schemaId="RVX.SampleReport", sampleName=NAMES[tag], validationRunId=run["runId"],
           requestedBackend="dx12", backend="dx12", quality="high", requestedRenderPath="direct",
           actualRenderPath="direct", renderPath="direct", width=2560, height=1440, showcaseProfile="realtime",
           submittedFrameSequence=seq, presentedFrameSequence=seq, fallbackReasons=[], unsupportedFeatures=[],
           **{"pass":True})
    expect(sample["readiness"], waitRequested=True, ready=True, minimumFrames=START[tag],
           maximumFrames=ready(tag), timeoutMs=600000)
    expect(sample["assessment"], enabled=False)
    expect(sample["runtimeComposition"], runtimeOnlyComposition=True, cookedShaderProvider=True,
           qualifiedCookedShaderProvider=True, cookedResourcePolicy=True, sourceShaderFallbackEnabled=False,
           cookedShaderRoot=expected["shaderRoot"], cookedResourceRoot=expected["package"])
    d = sample["renderDiagnostics"]
    expect(d, completedPresentedFrameSequence=seq, engineRequiredSceneFrameSequence=seq, gpuDrivenEnabled=False,
           renderPolicySelectedTier="Direct", renderPolicyExecutedTier="Direct", renderPolicyTierFallbackReason="None",
           renderPolicyExecutionStatus="Completed", renderPolicyRequestFrameSequence=seq, renderPolicyPlanFrameSequence=seq,
           gpuDrivenOpaqueIndirectSubmitted=False, gpuDrivenOpaqueIndirectBatchCount=0, materialUsedFallback=False,
           gpuDrivenOpaqueSubmittedSourcePacketCount=0, nativeValidationEnabled=False, **dict.fromkeys(scene.history.NO_LOSS,0),
           visibleObjectCount=last["visibleObjects"], directionalShadowDrawCount=last["directionalShadowDraws"],
           localShadowCasterDrawCount=last["localShadowDraws"], engineRequiredSceneRevision=last["sceneRevision"],
           renderSceneRequiredRevision=last["sceneRevision"])
    for field in ("lastSubmittedFrameSequence", "lastPresentedFrameSequence"):
        expect(d[field], available=True, value=seq)
    receipt = d["sceneGIExecutionReceipt"]
    expect(receipt["viewIdentity"], cameraEntityPacked=uint(d,"activeCameraIdentity",minimum=1), subViewIndex=0)
    expect(receipt["frameIdentity"], sceneRevision=last["sceneRevision"],
           configurationRevision=last["configurationRevision"])
    require(not any(name.startswith("VirtualGeometry") for f in receipt["features"] for name in f["graphPassNames"]),
            "Geometry graph owner appeared in Direct study")
    # The native profile has only Direct packets. measured_work first checks
    # this count against both actual opaque counters and their availability.
    source = dict(sourceFrameSequence=seq, work=dict(opaqueDraws=last["directOpaqueDraws"]))
    return transport_cost.measured_work(sample, run, source, expected["sourceCommit"], last["surfaceGeneration"])


def spans(frames):
    """Subtract integer clock endpoints per source before computing statistics."""
    names = [p["passName"] for p in frames[0]["passes"]]
    require(not any(k.startswith("VirtualGeometry") for k in names) and
            all(names.count(k) == 1 for k in GI), "Missing Direct GI or unexpected geometry work")
    totals = {k:[] for k in ("terminalOutsideGraph", "interPassGaps", "nonGIPasses", "terminalExcludingGI")}
    trace_share, gi_share = [], []
    for row in frames:
        plain(row)
        terminal = row["terminalEnd"] - row["terminalStart"]
        graph = row["graphEnd"] - row["graphStart"]
        elapsed = Counter()
        for item in row["passes"]:
            elapsed[item["passName"]] += item["elapsedTimestampTicks"]
        gi = sum(elapsed[k] for k in GI)
        trace = elapsed["RayTracedDiffuseGI"]
        covered = sum(elapsed.values())
        require(0 < trace <= gi <= covered <= graph <= terminal, "Inconsistent GPU intervals")
        for k,v in zip(totals, (terminal-graph, graph-covered, covered-gi, terminal-gi), strict=True):
            totals[k].append(1000*v/row["timestampFrequency"])
        trace_share.append(100*trace/terminal)
        gi_share.append(100*gi/terminal)
    return dict(ms={k:gpu.distribution(v) for k,v in totals.items()},
                medianTracePercentOfTerminal=gpu.distribution(trace_share)["p50Ms"],
                medianGIPercentOfTerminal=gpu.distribution(gi_share)["p50Ms"])


def record(ledger, tag, identity, prefix=PREFIX):
    key, command, artifact = task(tag, prefix)
    expect(identity, archive=str(joint.LAB/(prefix+"-inputs")))
    path = scene.ROOT/artifact
    summary, pin = uhd.registered(ledger, key, path, command)
    run = study(summary, tag, identity, prefix)
    directory, files = adaptive_cost.artifacts(path.parent, run, True)
    pack_cost.check_stdio(files)
    expected = pack_cost.profile_product(identity, NAMES[tag])
    expect(expected, startTick=START[tag])
    frames, detail, launch, sample = replay(files, directory, run, tag, expected)
    assets = pack_cost.gpu_inputs(summary, launch, sample, expected, NAMES[tag], "dx12")
    work = physical(sample, run, frames[-1], tag, expected)
    events = transport_cost.path_messages(files["stdout.log"].decode("utf8","replace"),
        frames[0]["sourceFrameSequence"],frames[-1]["sourceFrameSequence"])
    require(not events["reportedTruncations"], "Unresolved shadow path")
    raw_clock = [[f["terminalStart"], f["terminalEnd"]] for f in frames]
    refs = [f["receiptSha256"] for f in frames]
    ordered = [p["passName"] for p in frames[0]["passes"]]
    other = [p for p in detail["perFrameTotalsByName"] if p["passName"] not in GI]
    return dict(runId=run["runId"], scene=NAMES[tag], summarySha256=pin, evidenceSha256=run["evidenceSha256"],
                assetsSha256=assets, orderedMaterialSha256=pack_equivalence.materials(sample)["orderedContentSha256"],
                measuredTickRange=run["measuredTickRange"], device=run["device"],
                capabilityHash=detail["capabilityHash"], timestampFrequency=detail["timestampFrequency"],
                firstSource=frames[0]["sourceFrameSequence"], lastSource=frames[-1]["sourceFrameSequence"],
                receiptSetSha256=pack_equivalence.fingerprint(refs), timelineSha256=pack_equivalence.fingerprint(raw_clock),
                passSchemaHash=detail["passSchemaHash"], orderedPassNames=ordered, sceneGI=detail["sceneGITimings"],
                terminal=detail["terminal"], graph=detail["graph"], unassignedAndShares=spans(frames),
                nonGIByMeanMs=other, lastPresentation=work, pathEvents=events), matrix.check_time(launch)


def collect(report, ledger):
    prefix = report.get("prefix", PREFIX)
    identity = product(ledger, prefix, live=False)
    report["archive"] = identity
    windows = []
    for tag in NAMES:
        row, interval = record(ledger, tag, identity, prefix)
        windows.append(interval)
        report["scenes"][tag] = row
    rows = list(report["scenes"].values())
    ordered = sorted(windows)
    require(len(rows) == 4 and all(a[1] <= b[0] for a,b in zip(ordered,ordered[1:])), "Overlapping diagnostics")
    for field in ("receiptSetSha256", "timelineSha256", "runId"):
        require(len({row[field] for row in rows}) == 4, "Repeated "+field)
    for field in ("device", "capabilityHash", "timestampFrequency"):
        require(len({row[field] for row in rows}) == 1, "Different device or clock")
    report.update(evidenceComplete=True, passed=True, measuredFrames=1200)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--prefix", required=True, choices=PREFIXES)
    cli.add_argument("--output", required=True, type=Path)
    args = cli.parse_args()
    require(args.output.absolute() == joint.LAB/(args.prefix+"-direct-attribution.json"), "Wrong attribution report path")
    report = dict(schema="RVX.JointDirectAttribution.v1", prefix=args.prefix, scope=SCOPE, scenes={}, diagnosticOnly=True,
                  performanceQualification=False, visualApproval=False, jointGeometry=False, queueMode="GraphicsOnly",
                  evidenceComplete=False, passed=False, errors=[])
    try:
        collect(report, parse(checked_bytes(scene.ROOT/"feature_list.json")))
    except ERRORS as exc:
        report["errors"].append(f"{type(exc).__name__}: {exc}")
    matrix.write_output(args.output, report)
    print(report["errors"] or list(report["scenes"]))
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())

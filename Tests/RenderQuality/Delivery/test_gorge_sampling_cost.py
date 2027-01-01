"""Synthetic controls for the narrow Gorge timing audit. No executable or GPU is required."""
import copy
from datetime import datetime, timedelta, timezone
from pathlib import Path
import unittest

import gorge_sampling_cost as audit


def optical_gate():
    comparisons = []
    for left,right in audit.optical.EXACT+audit.optical.DENSITY:
        same = (left,right) in audit.optical.EXACT
        frames = []
        for tick in audit.optical.TICKS:
            checks = dict(matchedInputs=True,nonEmptyReadbacks=True,auditedMasks=True,fastCandidates=True)
            frame = dict(tick=tick,passed=True,workDifferences=[],checks=checks)
            if same:
                checks.update(rgb8Exact=True,transportExact=True)
                frame.update(differentPixels=0,counterDifferences=[])
            else:
                checks.update(quality=True,shared=True,fewerTraced=True,fewerRays=True)
                frame["error"] = dict(passed=True,values=dict(audit.optical.LIMITS),
                                      gates={k:True for k in audit.optical.LIMITS})
            frames.append(frame)
        comparisons.append(dict(reference=left,trial=right,passed=True,sameDensity=same,
                                inputDifferences=[],frames=frames))
    selected = audit.optical.selected_runs("sample05","dx12",[])
    return dict(schema="RVX.GorgeSampling.v1",backend="dx12",prefix="sample05",qualityPassed=True,
                passed=True,evidenceComplete=True,visualApproval=False,performanceQualification=False,
                selection=selected,observations=dict.fromkeys(selected),comparisons=comparisons,
                limits=audit.optical.LIMITS,errors=[])


def budget(api, miss=False):
    hard = api == "dx12"
    timing = dict(presentReturnIntervalMs=dict(count=840),totalPresentIntervalNs=14_000_000_000+int(miss),
                  p95PresentIntervalNs=16_670_000)
    row = dict(pair=1,backend=api,timings=timing,artifacts="round",meetsBudget=not miss,
               budgetRole="hard" if hard else "reference",budgetMissReasons=["meanFps"] if miss else [])
    rejected = hard and miss
    summary = dict(sceneGIComparisonRound=True,performanceQualification=False,pairs=1,backends=[api],
                   sceneGIBudgetPolicy="dx12-hard-vulkan-reference-v1",evaluatesRealtimeBudget=True,
                   minimumFps=60,frameBudgetMs=16.67,runs=[row],sceneGI="diffuse",showcaseProfile="realtime",
                   referenceMisses=["round"] if miss and not hard else [],passed=not rejected,
                   errors=["round missed the real-time FPS or P95 presentation budget."] if rejected else [])
    return summary, dict(exitCode=int(rejected),result="failed" if rejected else "passed")


def sampling():
    counters = dict(version=1,flags=3,samples=1,segmentLimit=64,tracedReceivers=10,sharedReceivers=150,
                    maskCandidates=0,fastMaskCandidates=0,ignoredMaskCandidates=0)
    stats = dict(lightContentKey=1,directionalCount=1,pointCount=0,spotCount=0,receivers=160,lightEvaluations=10,
                 shadowRays=5,shadowVisible=3,shadowTruncated=0,litReflections=False,tablesReused=True,
                 materials=7,textures=2,indexBuffers=5,normalBuffers=5,uvBuffers=4,tangentBuffers=3,sampling=counters)
    d = dict(sceneGIRequest="diffuse",sceneGISamples=1,sceneGISamplingFlags=3,textureIBLEnabled=True,
             diffuseGIFrameSequence=1500,diffuseGIHistoryFrameSequence=1500,diffuseGIRequested=True,
             diffuseGICompleted=True,diffuseGIHistoryCommitted=True,diffuseGIInvalidSamples=0,
             diffuseGIFailureMask=0,litReflectionRays=0,diffuseGIRays=25,diffuseGIHits=17,
             diffuseGIHistorySampled=True,sceneGI=stats)
    proof = dict(frameSequence=1500,mode="diffuse",samples=1,diffuseGIFeatureId=13,rays=25,hits=17,
                 reflectedRays=0,historySampled=True,historyCommitted=True,lighting={},exposureStateContentHash=1,
                 sceneGISamplingFlags=3,sceneGI=copy.deepcopy(stats),presentedSSRTrace=None)
    return d,dict(sceneGI=proof),1500,dict(lighting={}),1,"both"


class GorgeSamplingCostTests(unittest.TestCase):
    def test_all_six_optical_arms_and_every_frame_are_required(self):
        valid = optical_gate()
        audit.check_optical(valid,"sample05","dx12")
        for change in (lambda d:d.update(backend="vulkan"),lambda d:d.update(qualityPassed=False),
                       lambda d:d["observations"].pop("both"),lambda d:d["comparisons"].pop(),
                       lambda d:d["comparisons"][0]["frames"].pop(),
                       lambda d:d["comparisons"][1]["frames"][1].update(differentPixels=1),
                       lambda d:d["comparisons"][-1]["frames"][-1]["error"]["values"].update(p99=13)):
            forged = copy.deepcopy(valid)
            change(forged)
            with self.assertRaises(ValueError):
                audit.check_optical(forged,"sample05","dx12")

    def test_interleaving_and_gate_precedence(self):
        base = datetime(2026,1,1,tzinfo=timezone.utc)
        plan = audit.schedule("sample05","vulkan")
        self.assertEqual([arm for _,arm,_ in plan],["full","alpha","both","shared","shared","both","alpha","full"])
        rows = [dict(round=n,arm=arm,study=label,processStartedAtUtc=(base+timedelta(minutes=i)).isoformat(),
                     processExitedAtUtc=(base+timedelta(minutes=i,seconds=55)).isoformat())
                for i,(n,arm,label) in enumerate(plan)]
        audit.check_order(rows,"sample05","vulkan",base)
        for bad in (rows[:-1],rows[::-1],rows[:3]+[rows[2]]+rows[4:],
                    [rows[0],dict(rows[1],processStartedAtUtc=rows[0]["processStartedAtUtc"]),*rows[2:]]):
            with self.assertRaises(ValueError):
                audit.check_order(bad,"sample05","vulkan",base)
        with self.assertRaises(ValueError):
            audit.check_order(rows,"sample05","vulkan",base+timedelta(seconds=1))

    def test_budget_roles_and_exact_boundaries(self):
        for api in ("dx12","vulkan"):
            for miss in (True,False):
                s,e = budget(api,miss)
                audit.check_policy(s,e,api)
                for key,val in (("exitCode",1-e["exitCode"]),("result","passed" if e["exitCode"] else "failed")):
                    with self.assertRaises(ValueError):
                        audit.check_policy(s,dict(e,**{key:val}),api)
                s["runs"][0]["budgetRole"] = "hard" if api=="vulkan" else "reference"
                with self.assertRaises(ValueError):
                    audit.check_policy(s,e,api)
            s,e = budget(api,True)
            row = s["runs"][0]
            row["timings"].update(totalPresentIntervalNs=14_000_000_000,p95PresentIntervalNs=16_670_001)
            with self.assertRaises(ValueError):
                audit.check_policy(s,e,api)
            row.update(budgetMissReasons=["presentP95"])
            audit.check_policy(s,e,api)
            with self.assertRaises(ValueError):
                audit.check_policy(dict(s,performanceQualification=True),e,api)

    def test_audit_counters_stale_frames_and_disguised_controls(self):
        self.assertEqual(audit.gi_evidence(*sampling())["tracedReceivers"],10)
        for name,val in (("flags",7),("maskCandidates",1),("sharedReceivers",149),("version",True)):
            args = sampling()
            for source in (args[0],args[1]["sceneGI"]):
                source["sceneGI"]["sampling"][name] = val
            with self.assertRaises(ValueError):
                audit.gi_evidence(*args)
        for name,val in (("diffuseGIHistoryFrameSequence",1499),("diffuseGIFrameSequence",1501),
                         ("sceneGISamplingFlags",1),("diffuseGIInvalidSamples",1),("presentedSSRTrace",None)):
            args = sampling()
            args[0][name] = val
            with self.assertRaises(ValueError):
                audit.gi_evidence(*args)
        for val in (None,0,1,False):
            with self.assertRaises(ValueError):
                audit.check_flags({"sceneGISamplingFlags":val},"full")
        audit.check_flags({},"full")

    def test_only_registered_native_flags(self):
        folder = Path("timing")
        env = dict(RVX_SHOWCASE_PREPARE_AHEAD="0",RVX_SHOWCASE_SETUP_TIMING="0",RVX_SHOWCASE_WORKER_OBSERVATION="",
                   RVX_VALIDATION_RUN_ID="study",RVX_VALIDATION_PRESET="win_x64_release",RVX_VALIDATION_SOURCE_COMMIT="sha")
        args = ["--sample","rainfall-gorge","--backend","dx12","--pipeline","deferred","--showcase-profile",
                "realtime","--quality","high","--render-path","direct","--width","2560","--height","1440",
                "--view","walkthrough","--cooked-shader-root","shader","--smoke","--no-validation","--wait-ready",
                "--report",str(folder/"sample.json"),"--ready-timeout-ms","600000","--ready-max-frames","2400",
                "--frames","840","--assessment-profile","benchmark","--assessment-report",str(folder/"assessment.json"),
                "--benchmark-frame-series",str(folder/"frames.json"),"--scene-gi","diffuse","--scene-gi-samples","1"]
        launch = dict(arguments=args+["--borderless-window"],environment=env,camera=audit.CAMERA,traceSetup=False,
                      sceneGI="diffuse",sceneGISamples=1,executable=str(audit.scene.EXE),shaderRoot="shader",
                      measuredTickRange=[61,900])
        config = "scene-gi=diffuse|scene-gi-samples=1|fixed-time=1/60|deterministic-seed=2713"
        def check(doc,arm="full",fp=config):
            audit.check_launch(doc,"dx12",arm,folder,Path("shader"),dict(numerator=1,denominator=60,deterministicSeed=2713),fp)
        check(launch)
        for option in ("--scene-gi-mask-audit","--scene-gi-probes","--scene-gi-comparison-round","--validation"):
            with self.assertRaises(ValueError):
                check(dict(launch,arguments=launch["arguments"]+[option]))
        shared = dict(launch,sceneGISamplingFlags=2,arguments=args+["--scene-gi-probes","--borderless-window"])
        check(shared,"shared",config+"|scene-gi-sampling=2")
        for suffix in ("","|scene-gi-sampling=6","|scene-gi-sampling=2|scene-gi-sampling=2"):
            with self.assertRaises(ValueError):
                check(shared,"shared",config+suffix)

    def test_keep_differences_and_measure_interaction(self):
        baseline = {61:dict(opaqueDraws=43),62:dict(opaqueDraws=44)}
        trial = {61:dict(opaqueDraws=43),62:dict(opaqueDraws=42)}
        delta, = audit.workload_changes(baseline,trial)
        self.assertEqual((delta["tick"],delta["fields"]["opaqueDraws"]["delta"]),(62,-2))
        effect = audit.effects(dict(full=40,alpha=39,shared=22,both=19))
        self.assertEqual((effect["interaction"],effect["meanAlphaEffect"],effect["meanSharingEffect"]),(-2,-2,-19))
        rows = [dict(cpuNs=dict(accepted=15_000_000,frameBeginAcquire=4_000_000,present=1_000_000),
                     gpu=dict(terminalCriticalPathMs=13))]
        stats = audit.cpu_gpu(rows)
        self.assertEqual((stats["activeProxy"]["mean"],stats["waitProxy"]["median"]),(10,5))
        series = [dict(round=n, arm=arm, phaseMs=stats,
                       timings=dict(presentReturnIntervalMs=dict(mean=16, p95=17, p99=18)))
                  for n in (1,2) for arm in audit.ORDER]
        times = audit.factorial(series)[0]["armsMs"]["full"]
        self.assertEqual((times["intervalMean"],times["presentMean"]),(16,1))
        rows[0]["cpuNs"]["accepted"] = 4_999_999
        with self.assertRaises(ValueError):
            audit.cpu_gpu(rows)


if __name__ == "__main__":
    unittest.main()

"""Synthetic attribution protocol tests. All inputs stay in memory."""
from copy import deepcopy
import json
import unittest
from unittest.mock import patch

import joint_attribution as audit


def fixture():
    names = ["GBufferPass", *audit.scene.gi_passes(), "ToneMapping", "ToneMapping"]
    frames = []
    for i in range(300):
        base = 1 + 40*i
        passes = []
        for j,name in enumerate(names):
            start = base + 2 + 3*j
            passes.append(dict(executionIndex=j, passName=name, startTimestamp=start, endTimestamp=start+2,
                               elapsedTimestampTicks=2, durationMs=2))
        frames.append(dict(sampleIndex=i, sourceFrameSequence=i+95, submittedFrame=i+61, completedFrame=i+61,
                           selectedTier="Direct", executedTier="Direct", tierFallbackReason="None",
                           completionValue=123+i, timestampFrequency=1000, timestampValidBits=64,
                           surfaceGeneration=1, sceneRevision=21, configurationRevision=1, sceneGIExecuted=True,
                           directOpaqueDraws=23, indirectOpaqueBatches=0, indirectSourcePackets=0, visibleObjects=23,
                           directionalShadowDraws=0, localShadowDraws=0, receiptSha256=f"{i+1:064x}",
                           terminalStart=base, terminalEnd=base+35, terminalMs=35, graphStart=base+2,
                           graphEnd=base+31, graphMs=29, passes=passes))
    return dict(schema="RVX.ShowcaseGpuPassReport", schemaVersion=1, diagnosticOnly=True, queueMode="GraphicsOnly",
                runId="test", sample=audit.NAMES["room"], view="hero", backend="dx12", adapterName=audit.matrix.GPU,
                driverVersion="1", osBuild="2", capabilityHash="1"*64, manifestSha256="2"*64,
                pipeline="deferred", showcaseProfile="realtime", renderPath="direct", sourceCommit="3"*40,
                preset="win_x64_release", quality="high", width=2560, height=1440, seed=91, startTick=120,
                fixedNumerator=1, fixedDenominator=60, passSchemaHash=audit.gpu.schema_hash(names),
                warmupFrames=60, measuredFrames=300, sceneGI="diffuse", sceneGISamples=1, sceneGISamplingFlags=0,
                frames=frames)


class Attribution(unittest.TestCase):
    def test_ordered_tasks_change_only_the_registered_generation(self):
        for tag in audit.NAMES:
            previous = audit.task(tag)
            revised = audit.task(tag, prefix="joint09c")
            self.assertEqual(revised, tuple(field.replace("joint09b","joint09c") for field in previous))
        with self.assertRaises(ValueError):
            audit.task("room", prefix="joint09")
        with self.assertRaises(ValueError):
            audit.record({}, "room", {"archive": str(audit.joint.LAB/"joint09b-inputs")}, prefix="joint09c")

    def test_archive_replay_and_ordered_live_admission_use_distinct_modes(self):
        identity = dict(host="a"*64, indexSha256="b"*64)
        commit = "c"*40

        def load_prepared(_ledger, label, _path):
            return dict(**identity, schema="RVX.JointSceneInputs.v1", prefix=label.removesuffix("-prepare"),
                        passed=True, evidenceComplete=True, errors=[], performanceQualification=False,
                        commit=commit, verifiedFixtures={"dx12":"d"*64})

        with patch.object(audit.joint,"product",return_value=identity) as verify, \
             patch.object(audit.media_programs,"validate_final") as media, \
             patch.object(audit.joint,"registered_task",side_effect=lambda _db,prefix,mode: f"{prefix}-{mode}"), \
             patch.object(audit.joint,"load_evidence",side_effect=load_prepared), \
             patch.object(audit.scene.history,"registered_hash",return_value="e"*64), \
             patch.object(audit.joint,"current_commit",return_value=commit) as live_commit:
            old = audit.product({})
            new = audit.product({}, prefix="joint09c")
            self.assertEqual(audit.product({}, prefix="joint09c", live=False), new)
            self.assertEqual(old["archive"], str(audit.joint.LAB/"joint09b-inputs"))
            self.assertEqual(new["archive"], str(audit.joint.LAB/"joint09c-inputs"))
            self.assertEqual([call.kwargs["live"] for call in verify.call_args_list],[False,True,False])
            self.assertEqual(media.call_count,3)
            live_commit.assert_called_once_with()
            live_commit.return_value = "f"*40
            with self.assertRaises(ValueError):
                audit.product({}, prefix="joint09c", live=True)

    def test_tasks_keep_vg_and_normal_clocks_out(self):
        for tag, name in audit.NAMES.items():
            key, command, path = audit.task(tag)
            self.assertEqual(key, f"joint09b-direct-pass-{tag}-dx12")
            self.assertIn("-Scenes "+name+" -ShowcaseProfile realtime", command)
            self.assertIn("-SceneGI diffuse -SceneGISamples 1 -TraceGpuPasses", command)
            self.assertEqual(command.endswith("-GpuReadyMaxFrames 10000"), tag == "bistro")
            self.assertEqual(path, f"build/win_x64_release/ShowcaseGpuPasses/{key}/summary.json")
            for flag in ("Motion","VirtualGeometry","SceneGIMask","SceneGIGather","SceneGIProbes"):
                self.assertNotIn("-"+flag, command)
        with self.assertRaises(ValueError):
            audit.task("unknown")

    def test_no_mixed_mode(self):
        audit.plain({})
        audit.plain(dict(sceneGISamplingFlags=0), explicit_zero=True)
        for key in ("sceneGISamplingFlags", "virtualGeometryInput", "workBudget", "sceneGIAdaptiveMode",
                    "geometryPageActivity", "sceneGISurfaceMode", "virtualGeometryBatches"):
            with self.assertRaises(ValueError):
                audit.plain({key:0})
        for v in (65, True, None):
            with self.assertRaises(ValueError):
                audit.plain(dict(sceneGISamplingFlags=v), explicit_zero=True)

    def test_complete_clock_and_repeated_pass_names(self):
        f = fixture()
        result = audit.gpu.summarize(json.dumps(f).encode())
        self.assertEqual(result["sceneGITimings"]["total"]["executionsPerFrame"], 7)
        self.assertEqual(result["sceneGITimings"]["total"]["p50Ms"], 14)
        summary = audit.spans(f["frames"])
        self.assertEqual(summary["medianGIPercentOfTerminal"], 40)
        self.assertEqual(summary["ms"]["interPassGaps"]["p95Ms"], 9)
        self.assertEqual(summary["ms"]["terminalOutsideGraph"]["p95Ms"], 6)
        self.assertEqual(summary["ms"]["nonGIPasses"]["p95Ms"], 6)
        f["frames"][0]["passes"][0]["passName"] = "VirtualGeometryCullLeaves"
        with self.assertRaises(ValueError):
            audit.spans(f["frames"])

    def test_wrong_clock_receipt_or_order(self):
        base = fixture()
        for mutate in (lambda r:r.pop(), lambda r:r[1].update(sourceFrameSequence=98),
                       lambda r:r[2].update(receiptSha256=r[0]["receiptSha256"]),
                       lambda r:r[2]["passes"][0].update(elapsedTimestampTicks=7),
                       lambda r:r[2]["passes"][1].update(passName="Other"),
                       lambda r:r[-1].update(sceneGIExecuted=False),
                       lambda r:r[-1].update(terminalEnd=r[-1]["terminalEnd"]+1)):
            bad = deepcopy(base)
            mutate(bad["frames"])
            with self.assertRaises(ValueError):
                audit.gpu.summarize(json.dumps(bad).encode())

    def test_never_reuse_budget_clock_window(self):
        for tag, name in audit.NAMES.items():
            key, _, _ = audit.task(tag)
            camera = audit.matrix.camera_for(name, False)
            folder = name+"-pair-1-dx12"
            start = 24 if tag in ("gorge","bistro") else 120
            run = dict(runId=key+"-"+folder, scene=name, backend="dx12", pipeline="deferred", renderPath="direct",
                       camera=camera, executedTier="Direct", artifacts=folder, measuredTickRange=[start+61,start+360],
                       device=audit.matrix.GPU+"|1", sceneGI={})
            summary = dict(schema="RVX.ShowcaseGpuPassStudy", **audit.matrix.COMMON, runId=key, sourceCommit="a"*40,
                           executableSha256="A"*64, showcaseProfile="realtime", pipeline="deferred", extent=[2560,1440],
                           backends=["dx12"], motion=False, prepareAhead=False, deferredInstancing=False, cameras={name:camera},
                           traceSetup=False, workerObservation="", pairs=1, warmupFrames=60, measuredFrames=300,
                           diagnosticOnly=True, queueMode="GraphicsOnly", shaderRootOverride=False, evaluatesRealtimeBudget=False,
                           sceneGI="diffuse", sceneGISamples=1, sceneGIDiagnosticReadbackBytesPerFrame=128, errors=[],
                           passed=True, readyLimits=dict(maxFrames=audit.ready(tag),timeoutMs=600000), runs=[run])
            identity = dict(sourceCommit="a"*40, host="a"*64)
            self.assertEqual(audit.study(summary, tag, identity), run)
            ordered = audit.task(tag, prefix="joint09c")[0]
            ordered_run = dict(run, runId=ordered+"-"+folder)
            ordered_summary = dict(summary, runId=ordered, runs=[ordered_run])
            self.assertEqual(audit.study(ordered_summary, tag, identity, prefix="joint09c"), ordered_run)
            with self.assertRaises(ValueError):
                audit.study(summary, tag, identity, prefix="joint09c")
            for change in (dict(runs=[dict(run, measuredTickRange=[61,360])]), dict(extent=[1280,720]),
                           dict(sceneGIDiagnosticReadbackBytesPerFrame=192), dict(evaluatesRealtimeBudget=True),
                           dict(readyLimits=dict(maxFrames=600,timeoutMs=600000)), dict(motion=True)):
                with self.assertRaises(ValueError):
                    audit.study({**summary,**change}, tag, identity)


if __name__ == "__main__":
    unittest.main()

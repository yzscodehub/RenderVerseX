"""Offline controls for archived SceneGI recording comparisons."""
import copy
from pathlib import Path
import tempfile
import unittest

import scene_recording_cost as audit


def series():
    return [dict(tick=61+i,sourceFrameSequence=1200+i,presentIntervalNs=(i+1)*100000,
                 cpuNs=dict(accepted=12_000_000,frameBeginAcquire=3_000_000,present=1_000_000,
                            graphBuild=2_000_000,graphCompile=1_000_000,graphRecord=3_000_000),
                 gpu=dict(terminalCriticalPathMs=13)) for i in range(300)]


def budget():
    label = "bistro-showcase-pair-1-dx12"
    row = dict(pair=1,backend="dx12",artifacts=label,budgetRole="hard",budgetMissReasons=["meanFps"],
               meetsBudget=False,timings=dict(totalPresentIntervalNs=5_000_000_001,
                   p95PresentIntervalNs=16_670_000,presentReturnIntervalMs=dict(count=300)))
    return dict(sceneGIComparisonRound=True,performanceQualification=False,pairs=1,backends=["dx12"],
                sceneGIBudgetPolicy="dx12-hard-vulkan-reference-v1",evaluatesRealtimeBudget=True,
                minimumFps=60,frameBudgetMs=16.67,runs=[row],sceneGI="diffuse",showcaseProfile="realtime",
                referenceMisses=[],passed=False,errors=[label+" missed the real-time FPS or P95 presentation budget."])


class SceneRecordingTests(unittest.TestCase):
    def test_cpu_estimate_and_interval_ranks(self):
        values = audit.metrics(series())
        self.assertEqual(values["activeProxy"]["median"],8)
        self.assertEqual(values["graphRecord"]["p95"],3)
        self.assertEqual(values["presentInterval"]["median"],15.05)
        self.assertEqual(values["presentInterval"]["p95"],28.5)
        self.assertEqual(values["presentInterval"]["p99"],29.7)
        with self.assertRaises(ValueError):
            audit.metrics(series()[:-1])
        for key,value in (("sourceFrameSequence",1200),("tick",61),("presentIntervalNs",0)):
            rows = series()
            rows[1][key] = value
            with self.subTest(key=key),self.assertRaises(ValueError):
                audit.metrics(rows)
        for field in ("graphRecord","graphBuild","graphCompile","frameBeginAcquire","present","accepted"):
            rows = series()
            rows[230]["cpuNs"][field] = -1
            with self.subTest(field=field),self.assertRaises(ValueError):
                audit.metrics(rows)

    def test_only_program_change_is_permitted(self):
        first = dict(programSha256="a"*64,sourceCommit="c"*40,device="4070",shaderInventorySha256="d"*64,otherInputsSha256="e"*64)
        second = dict(first,programSha256="b"*64)
        audit.check_generation(first,second)
        with self.assertRaises(ValueError):
            audit.check_generation(first,first)
        for name in ("sourceCommit","device","shaderInventorySha256","otherInputsSha256"):
            with self.assertRaises(ValueError):
                audit.check_generation(first,dict(second,**{name:"changed"}))

    def test_program_bytes_and_bound_output_hashes(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            host = root/audit.EXE
            host.parent.mkdir(parents=True)
            host.write_bytes(b"other binary")
            with self.assertRaisesRegex(ValueError,"programSha256"):
                audit.check_inputs({},root,dict(programSha256="a"*64),audit.SCENES[0])
            info = dict(programSha256=audit.digest(host.read_bytes()))
            with self.assertRaisesRegex(ValueError,"executableSha256"):
                audit.check_inputs(dict(executableSha256="a"*64),root,info,audit.SCENES[0])
            pins = {}
            for file in audit.cost.FILES:
                raw = b"Selected GPU: NVIDIA GeForce RTX 4070 Ti\n" if file=="stdout.log" else b""
                (root/file).write_bytes(raw)
                pins[file] = audit.digest(raw)
            run = dict(evidenceSha256=pins,launchSha256=pins["launch.json"],assessmentSha256=pins["assessment.json"],
                       reportSha256=pins["sample.json"],frameSeriesSha256=pins["frames.json"])
            audit.cost.proof_files(root,run)
            (root/"frames.json").write_bytes(b"changed")
            with self.assertRaises(ValueError):
                audit.cost.proof_files(root,run)

    def test_same_mean_does_not_hide_workload_drift(self):
        a = dict(inputs=dict(profile="realtime"),endpoint=dict(rays=4),transparentOrderHash=1,
                 timings=dict(meanFps=25),phaseMs=audit.metrics(series()))
        b = copy.deepcopy(a)
        b["phaseMs"]["graphBuild"]["median"] = 1
        before = {61:dict(opaqueDraws=2),62:dict(opaqueDraws=4)}
        matched = audit.compare(a,b,before,before)
        self.assertTrue(matched["matched"])
        self.assertEqual(matched["changes"]["graphBuild"]["percent"]["median"],-50)
        result = audit.compare(a,b,before,{61:before[62],62:before[61]})
        self.assertFalse(result["matched"])
        self.assertEqual(result["changedTickCount"],2)
        b["endpoint"]["rays"] += 1
        self.assertFalse(audit.compare(a,b,before,before)["matched"])
        b["endpoint"]["rays"] -= 1
        b["inputs"]["profile"] = "cinematic"
        self.assertFalse(audit.compare(a,b,before,before)["matched"])

    def test_deadline_misses_are_retained_with_exact_runner_status(self):
        report = budget()
        fail = dict(result="failed",exitCode=1)
        audit.timing.check_policy(report,fail,"dx12")
        with self.assertRaises(ValueError):
            audit.timing.check_policy(report,dict(result="passed",exitCode=0),"dx12")
        for forged in (dict(report,errors=[]),dict(report,passed=True),dict(report,performanceQualification=True)):
            with self.assertRaises(ValueError):
                audit.timing.check_policy(forged,fail,"dx12")
        run = report["runs"][0]
        run["timings"].update(totalPresentIntervalNs=5_000_000_000,p95PresentIntervalNs=16_670_001)
        with self.assertRaises(ValueError):
            audit.timing.check_policy(report,fail,"dx12")
        run["budgetMissReasons"] = ["presentP95"]
        audit.timing.check_policy(report,fail,"dx12")
        run["timings"]["p95PresentIntervalNs"] -= 1
        run.update(meetsBudget=True,budgetMissReasons=[])
        report.update(passed=True,errors=[])
        audit.timing.check_policy(report,dict(result="passed",exitCode=0),"dx12")


if __name__=="__main__":
    unittest.main()

"""Synthetic controls for registered single frames and temporal input fingerprints."""
from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

import gorge_inputs as check
from test_gorge_sampling import rgb, window


SEED = 2713
PREFIX = "[09:03:17] [RENDER] [info] RVX_SCENE_GI_INPUTS "


def evidence(mode,arm):
    state = window(arm)
    if mode == "single":
        state["frames"] = state["frames"][-1:]
        state["frames"][0].pop("stationaryRasterCoverage")
    records = []
    for i,row in enumerate(state["frames"],1):
        row["requestId"] = i
        plan = row["sceneGI"]["sampling"]
        plan.update(maskCandidates=100,ignoredMaskCandidates=20)
        tick = row["tick"]-1
        records.append(dict(frame=row["frameSequence"],request=i,tick=tick,flags=plan["flags"],width=2560,height=1440,
            seed=(SEED*2654435769 % 2**32)^tick,inputs=str(i)*64,depth="a"*64,normal="b"*64,material="c"*64,
            partition="d"*64,response="e"*64,plan="456"[i-1]*64 if plan["sharedReceivers"] else "none",raw="f"*64,
            traced=plan["tracedReceivers"],shared=plan["sharedReceivers"],rays=row["diffuseGI"]["rays"],
            hits=row["diffuseGI"]["hits"]))
    state["logSha256"] = arm
    return state,records


def log(records):
    return ("\r\n".join(PREFIX+" ".join(f"{k}={v}" for k,v in row.items()) for row in records)+"\r\n").encode()


def bound(mode):
    result = {}
    for arm in check.ARMS:
        state,records = evidence(mode,arm)
        check.bind_inputs(log(records),mode,arm,state["frames"],SEED)
        result[arm] = state
    return result


class InputAuditTests(unittest.TestCase):
    def test_exact_capture_set_and_zero_based_ticks(self):
        for mode,ticks in (("single",[899]),("window",[897,898,899])):
            runs = bound(mode)
            for arm,state in runs.items():
                records = [r["incidentInputs"] for r in state["frames"]]
                self.assertEqual([r["tick"] for r in records],ticks)
                self.assertEqual([r["request"] for r in records],list(range(1,len(ticks)+1)))
                self.assertEqual(records[0]["flags"],dict(full=4,alpha=5,shared=6,both=7)[arm])
            with patch.object(check.audit,"read_rgb",rgb):
                for a,b in check.PAIRS:
                    pair = check.compare(a,b,mode,runs)
                    self.assertTrue(pair["passed"],pair)
                    self.assertEqual(pair["frames"][0]["candidateDelta"]["fastMaskCandidates"],70)
                with self.assertRaises(ValueError):
                    check.compare("full","shared",mode,runs)

    def test_reject_unknown_missing_extra_or_malformed_log_lines(self):
        _,records = evidence("window","both")
        source = log(records)
        first = source.splitlines()[0]
        for changed in (source.replace(first,b""),source+first,source+first.replace(b"request=1",b"request=4"),
                        source.replace(b"[09:03:17]",b"[25:03:17]",1),source.replace(b"[info]",b"[warn]",1),
                        source.replace(b"seed=",b"seed=-",1),source.replace(b"hits=145",b"hits=4294967296",1),
                        source.replace(b"depth=a",b"depth=A",1),source.replace(b"normal=",b"normal=1",1),
                        source.replace(b"partition=",b"material=",1),source.replace(b"raw=",b"raw=none ",1),
                        source.replace(b"hits=145",b"hits=145 duplicate=1",1)):
            with self.subTest(size=len(changed)),self.assertRaises(ValueError):
                check.parse_log(changed,"window")
        with self.assertRaises(ValueError):
            check.parse_log(source,"single")
        with self.assertRaises(ValueError):
            check.parse_log(log(records[:1]),"window")

    def test_frame_seed_counts_and_plan_are_bound(self):
        state,records = evidence("window","both")
        for key,value in (("frame",900),("request",1),("tick",899),("seed",0),("flags",6),("width",1280),
                          ("height",720),("traced",59),("shared",89),("rays",191),("hits",144),
                          ("inputs",records[0]["inputs"]),("plan",records[2]["plan"]),("plan","none")):
            with self.subTest(key=key),patch.dict(records[1],{key:value}),self.assertRaises(ValueError):
                check.bind_inputs(log(records),"window","both",state["frames"],SEED)
        state,records = evidence("single","full")
        records[0]["plan"] = "7"*64
        with self.assertRaises(ValueError):
            check.bind_inputs(log(records),"single","full",state["frames"],SEED)
        state,records = evidence("single","shared")
        with patch.dict(state["frames"][0]["sceneGI"]["sampling"],tracedReceivers=59),self.assertRaises(ValueError):
            check.bind_inputs(log(records),"single","shared",state["frames"],SEED)

    def test_single_launch_is_not_a_window_or_a_surrogate_backend(self):
        root = Path("sample05i-single-both-vulkan")
        shader = Path("shaders")
        stem = check.STEM
        args = ["--sample","rainfall-gorge","--backend","vulkan","--cooked-shader-root",str(shader),
                "--pipeline","deferred","--render-path","direct","--quality","high","--view","walkthrough",
                "--smoke","--frames","900","--capture-tick","900","--fixed-delta","0.0166666666666667",
                "--wait-ready","--ready-timeout-ms",1200000,"--ready-max-frames","2400","--width","2560",
                "--height","1440","--screenshot",str(root/(stem+".ppm")),"--report",str(root/(stem+".json")),
                "--diagnostics","--validation","--showcase-profile","realtime","--scene-gi","diffuse",
                "--scene-gi-samples","1","--scene-gi-mask","alpha","--scene-gi-probes","--scene-gi-mask-audit",
                "--borderless-window"]
        launch = dict(arguments=args,runId=root.name+"-"+stem,exitCode=0,readyTimeoutMs=1200000,
                      sceneGISamplingFlags=7,processElapsedMs=20,executableSha256="a"*64)
        def verify():
            check.single_launch(launch,root,shader,"vulkan","both","a"*64)
        verify()
        for changed in (dict(sceneGISamplingFlags=6),dict(executableSha256="b"*64),dict(exitCode=1),
                        dict(arguments=args+["--capture-window","3"]),dict(arguments=args[:-1]),
                        dict(arguments=["dx12" if a=="vulkan" else a for a in args]),
                        dict(arguments=[a for a in args if a!="--scene-gi-probes"])):
            with patch.dict(launch,changed),self.assertRaises(ValueError):
                verify()

    @patch.object(check.audit,"read_rgb",rgb)
    def test_slot_renumbering_and_semantic_changes_both_fail(self):
        runs = bound("window")
        source = runs["both"]["frames"][1]["incidentInputs"]
        for key in check.DIGESTS:
            with self.subTest(key=key),patch.dict(source,{key:"0"*64}):
                pair = check.compare("shared","both","window",runs)
                self.assertFalse(pair["passed"])
                self.assertEqual(pair["firstFailedTick"],899)
                self.assertEqual(pair["firstDifference"],key)
                self.assertEqual(pair["failedTicks"][key],[899])
                frame = pair["frames"][1]
                self.assertEqual(frame["physicalMaterialEqual"],key!="material")
                self.assertEqual(frame["partitionEqual"],key!="partition")
                self.assertEqual(frame["hashDifferences"][key][1],"0"*64)
        with patch.dict(source,material="1"*64,depth="2"*64,partition="3"*64,raw="4"*64):
            frame = check.compare("shared","both","window",runs)["frames"][1]
            self.assertEqual(frame["firstDifference"],"depth")
            self.assertEqual(frame["differentLayers"],["depth","material","partition","raw"])

    @patch.object(check.audit,"read_rgb",rgb)
    def test_candidate_ray_work_and_resource_mismatches_are_not_absorbed(self):
        runs = bound("single")
        state = runs["alpha"]
        row = state["frames"][0]
        stats = row["sceneGI"]
        for obj,changes,expected in (
                (state,dict(shaderFixtureSha256="1"*64),"work"),(state,dict(assets={}),"work"),
                (row,dict(opaqueDraws=300),"work"),(row,dict(jitterY=.125),"work"),
                (stats["sampling"],dict(maskCandidates=101),"candidates"),
                (stats["sampling"],dict(ignoredMaskCandidates=21),"candidates"),
                (stats["sampling"],dict(fastMaskCandidates=0),"candidates"),
                (row["diffuseGI"],dict(hits=354),"paths"),(stats,dict(shadowRays=21),"paths")):
            with self.subTest(changes=changes),patch.dict(obj,changes):
                self.assertEqual(check.compare("full","alpha","single",runs)["firstDifference"],expected)

    def test_single_changed_display_pixel_and_report_exit(self):
        def changed(state,row):
            pixels = rgb(state,row)
            if state["run"]=="alpha":
                pixels[2,3,0] = 255
            return pixels
        for outcome in ("pass","display","missing"):
            states,logs = {},{}
            for arm in check.ARMS:
                states[arm],records = evidence("single",arm)
                logs[arm] = b"" if outcome=="missing" and arm=="alpha" else log(records)
            product = dict(shaderFixtureSha256="b"*64,fixedTime=dict(deterministicSeed=SEED))
            with self.subTest(outcome=outcome),tempfile.TemporaryDirectory() as temp:
                path = Path(temp)/"report.json"
                with patch.object(sys,"argv",["gorge_inputs.py","--mode","single","--prefix","sample05i",
                        "--backend","vulkan","--output",str(path)]), \
                        patch.object(check,"archive",return_value=product), \
                        patch.object(check.audit,"product",return_value=product), \
                        patch.object(check,"single_capture",side_effect=lambda run,api,arm,*args:states[arm]), \
                        patch.object(check,"checked_bytes",side_effect=lambda file,pin=None:logs[pin] if pin else b"{}"), \
                        patch.object(check.audit,"read_rgb",changed if outcome=="display" else rgb), \
                        redirect_stdout(StringIO()):
                    if outcome=="pass":
                        check.main()
                    else:
                        with self.assertRaises(SystemExit) as rejected:
                            check.main()
                        self.assertEqual(rejected.exception.code,1)
                    with self.assertRaises(FileExistsError):
                        check.main()
                report = json.loads(path.read_text(encoding="utf8"))
                self.assertEqual(report["passed"],outcome=="pass")
                self.assertEqual(report["evidenceComplete"],outcome!="missing")
                if outcome=="missing":
                    self.assertIn("Missing requests [1]",report["errors"][0])
                    self.assertEqual(report["comparisons"][0]["reference"],"shared")
                if outcome=="display":
                    frame = report["comparisons"][0]["frames"][0]
                    self.assertEqual(frame["firstDifference"],"display")
                    self.assertEqual(frame["display"]["differentPixels"],1)
                    self.assertEqual(frame["display"]["peak"]["x"],3)
                    self.assertEqual(frame["display"]["peak"]["y"],2)
        with self.assertRaises(ValueError):
            check.display_delta(np.zeros((2,2)),np.zeros((2,2)))


if __name__ == "__main__":
    unittest.main()

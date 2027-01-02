"""Positive and negative controls for the native same-frame replay audit."""
from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

import gorge_retrace as replay
from test_gorge_sampling import window


SEED = 2713
PREFIX = "[13:57:08] [RENDER] [info] RVX_SCENE_GI_REPLAY "


def records(arm):
    shared = arm == "compare-shared"
    rows = window(arm)["frames"]
    slots = {}
    for row in rows:
        row["imageSha256"] = str(row["requestId"])*64
        scene,gi = row["sceneGI"],row["diffuseGI"]
        p = scene["sampling"]
        for i,flag in enumerate((13,4,5,5,4)):
            request = row["requestId"]
            slots[request,i] = dict(frame=row["frameSequence"],request=request,tick=row["tick"]-1,slot=i,
                flags=flag+2*shared,width=2560,height=1440,seed=(row["tick"]-1) ^ (SEED*2654435769 % 2**32),
                inputs=str(request)*64,plan="abc"[request-1]*64 if shared else "none",raw="c"*64,
                traced=p["tracedReceivers"],shared=p["sharedReceivers"],rays=gi["rays"],hits=gi["hits"],
                transmission=7,evaluations=scene["lightEvaluations"],shadows=scene["shadowRays"],
                visible=scene["shadowVisible"],candidates=p["maskCandidates"],
                fast=p["fastMaskCandidates"] if flag & 1 else 0,ignored=p["ignoredMaskCandidates"],different=0,first=0)
    return rows,slots


def log(slots):
    lines = ["[13:57:05] [RHI] [info] sample"]
    lines.extend(PREFIX+" ".join(f"{k}={v}" for k,v in slot.items()) for slot in slots.values())
    return ("\r\n".join(lines)+"\r\n").encode()


class ReplayTests(unittest.TestCase):
    def test_only_two_explicit_windows_and_no_automatic_rerun_selection(self):
        self.assertEqual(replay.select("sample05x","vulkan",[]),{
            "compare":"sample05x-window-compare-vulkan",
            "compare-shared":"sample05x-window-compare-shared-vulkan"})
        override = "compare-shared=sample05x-window-compare-shared-dx12-r1"
        self.assertEqual(replay.select("sample05x","dx12",[override])["compare-shared"],override.split("=")[1])
        for bad in ([override,override],["full=sample05x-window-full-dx12"],
                    ["compare=sample05x-window-compare-vulkan"],["compare=../x-window-compare-dx12"],
                    ["compare=earlier-window-compare-dx12-r2"]):
            with self.subTest(bad=bad),self.assertRaises(ValueError):
                replay.select("sample05x","dx12",bad)

    def test_all_slots_at_both_densities_and_every_pair_compared(self):
        for arm in replay.ARMS:
            rows,slots = records(arm)
            self.assertEqual(tuple(slots[1,0]),replay.FIELDS)
            result = replay.verify_window(log(slots),rows,arm,SEED)
            self.assertTrue(result["passed"])
            self.assertEqual([f["tick"] for f in result["frames"]],[898,899,900])
            self.assertEqual([f["effectTick"] for f in result["frames"]],[897,898,899])
            for frame in result["frames"]:
                groups = frame["comparisons"]
                self.assertEqual(len(groups["fullAlpha"]["pairs"]),4)
                pairs = {tuple(sorted([p["left"],p["right"]])) for g in groups.values() for p in g["pairs"]}
                self.assertEqual(len(pairs),10)
                self.assertTrue(all(frame["checks"].values()))
                self.assertFalse(groups["fullAlpha"]["pairs"][0]["fastComparable"])
                self.assertEqual(frame["slots"][1]["fast"],0)
                self.assertIsNone(frame["slots"][0]["firstXY"])

    def test_log_shape_domain_and_duplicate_guards(self):
        _,slots = records("compare")
        raw = log(slots)
        line = raw.splitlines()[1]
        for bad in (raw.replace(line,b""),raw+line,raw+line.replace(b"slot=0",b"slot=5"),
                    raw.replace(b"[RENDER]",b"[RHI]",1),raw.replace(b"[13:57:08]",b"[24:57:08]",1),
                    raw.replace(b"inputs=",b"inputs=G",1),raw.replace(b"raw=",b"raw=0",1),
                    raw.replace(b"tick=898",b"tick=-1",1),raw.replace(b"shared=0",b"shared=4294967296",1),
                    raw.replace(b"request=1",b"request=0",1),raw.replace(b"slot=0",b"slot=0 slot=0",1),
                    raw.replace(b"first=0",b"first=0 extra=1",1),raw.replace(b"first=0",b"first=0.0",1),
                    raw.replace(b"first=0",b"first=+0",1),raw.replace(b"candidates=",b"maskCandidates=",1)):
            with self.subTest(size=len(bad)),self.assertRaises(ValueError):
                replay.parse_log(bad)

    def test_primary_readback_must_match_the_presented_window(self):
        rows,slots = records("compare")
        for key in ("traced","shared","rays","hits","evaluations","shadows","visible","candidates","fast","ignored"):
            with self.subTest(key=key),patch.dict(slots[2,0],{key:slots[2,0][key]+1}),self.assertRaises(ValueError):
                replay.verify_window(log(slots),rows,"compare",SEED)
        with self.assertRaises(ValueError):
            replay.verify_window(log(slots),rows,"compare",SEED+1)
        with self.assertRaises(ValueError):
            replay.verify_window(log(slots),rows,"compare-shared",SEED)

    def test_no_repeated_input_or_shared_plan_across_ticks(self):
        for arm,key in (("compare","inputs"),("compare-shared","inputs"),("compare-shared","plan")):
            for first,last in ((1,2),(2,3),(1,3)):
                rows,slots = records(arm)
                for i in range(5):
                    slots[last,i][key] = slots[first,i][key]
                with self.subTest(arm=arm,key=key,first=first,last=last),self.assertRaisesRegex(
                        ValueError,f"Repeated {key} digest at logical ticks {897+first} and {897+last}"):
                    replay.verify_window(log(slots),rows,arm,SEED)

    def test_effect_tick_and_seed_must_not_use_the_one_based_logical_tick(self):
        rows,slots = records("compare")
        for i in range(5):
            slots[2,i].update(tick=899,seed=replay.sampling_phase(899,SEED))
        with self.assertRaisesRegex(ValueError,"Tick 899 request 2 slot 0"):
            replay.verify_window(log(slots),rows,"compare",SEED)

    def test_malformed_replays_are_not_quality_measurements(self):
        rows,slots = records("compare-shared")
        for changes in (dict(flags=5),dict(tick=899),dict(frame=1),dict(width=1280),dict(height=1441),
                        dict(seed=1),dict(plan="none"),dict(plan="e"*64),dict(inputs="e"*64),
                        dict(traced=91),dict(traced=61,shared=89),dict(traced=1,shared=149),dict(visible=21),dict(hits=200),
                        dict(rays=1),dict(evaluations=61),dict(transmission=116),dict(shadows=195),
                        dict(ignored=120),dict(fast=116),dict(raw="d"*64),dict(different=1,first=1),
                        dict(raw="d"*64,different=0,first=1),dict(raw="d"*64,different=1,first=0),
                        dict(raw="d"*64,different=2,first=2560*1440)):
            with self.subTest(changes=changes),patch.dict(slots[2,2],changes),self.assertRaises(ValueError):
                replay.verify_window(log(slots),rows,"compare-shared",SEED)
        with patch.dict(slots[2,1],fast=1),self.assertRaises(ValueError):
            replay.verify_window(log(slots),rows,"compare-shared",SEED)
        with patch.dict(slots[2,2],raw="e"*64,different=2,first=1), \
                patch.dict(slots[2,3],raw="e"*64,different=2,first=2),self.assertRaises(ValueError):
            replay.verify_window(log(slots),rows,"compare-shared",SEED)

    def test_raw_pixel_origin_and_independent_equal_replays(self):
        rows,slots = records("compare")
        for index in (2,3):
            slots[1,index].update(raw="f"*64,different=5,first=2561)
            slots[3,index].update(raw="a"*64,different=1,first=2560*1440)
        result = replay.verify_window(log(slots),rows,"compare",SEED)
        self.assertFalse(result["passed"])
        self.assertEqual(result["failedTicks"]["rawEqual"],[898,900])
        first,_,last = result["frames"]
        self.assertEqual(first["slots"][2]["firstXY"],[0,1])
        self.assertEqual(last["slots"][3]["firstXY"],[2559,1439])
        self.assertTrue(first["comparisons"]["alphaRepeat"]["rawEqual"])
        self.assertFalse(first["comparisons"]["fullAlpha"]["rawEqual"])
        self.assertTrue(first["comparisons"]["fullAlpha"]["pathEqual"])

    def test_counts_are_independent_even_when_irradiance_matches(self):
        rows,slots = records("compare-shared")
        for key in (*replay.PATH[2:],*replay.CANDIDATES):
            changes = {key:slots[2,3][key]+1}
            with self.subTest(key=key),patch.dict(slots[2,3],changes):
                verdict = replay.verify_window(log(slots),rows,"compare-shared",SEED)
                self.assertFalse(verdict["passed"])
                frame = verdict["frames"][1]
                self.assertTrue(frame["checks"]["rawEqual"])
                self.assertEqual(frame["checks"]["candidatesEqual"],key not in replay.CANDIDATES)
                self.assertEqual(frame["checks"]["pathEqual"],key not in replay.PATH)
                self.assertTrue(frame["comparisons"]["fullRepeat"]["pathEqual"])
        with patch.dict(slots[2,3],traced=61,shared=89,raw="f"*64,different=1,first=8):
            frame = replay.verify_window(log(slots),rows,"compare-shared",SEED)["frames"][1]
            self.assertFalse(frame["checks"]["rawEqual"])
            self.assertFalse(frame["checks"]["pathEqual"])

    def test_exit_and_report_distinguish_missing_evidence_from_measured_differences(self):
        for mode in ("clean","candidate","missing","display","pairing","repeated"):
            captures,logs = {},{}
            for arm in replay.ARMS:
                rows,slots = records(arm)
                if arm == "compare":
                    if mode == "candidate":
                        slots[2,2]["ignored"] += 1
                    if mode == "missing":
                        del slots[2,2]
                elif mode in ("pairing","repeated"):
                    for i in range(5):
                        slots[2,i]["inputs"] = ("e" if mode == "pairing" else "1")*64
                captures[arm] = dict(frames=rows,logSha256=arm)
                logs[arm] = log(slots)
            with self.subTest(mode=mode),tempfile.TemporaryDirectory() as temp:
                path = Path(temp)/"result.json"
                with patch.object(sys,"argv",["gorge_retrace.py","--prefix","sample05x","--backend","dx12",
                                               "--output",str(path)]), \
                        patch.object(replay.audit,"product",return_value={"fixedTime":{"deterministicSeed":SEED}}), \
                        patch.object(replay.audit,"capture",side_effect=lambda run,api,arm,*args:captures[arm]), \
                        patch.object(replay,"checked_bytes",side_effect=lambda file,pin=None:logs[pin] if pin else b"{}"), \
                        patch.object(replay.audit,"compare",return_value=dict(passed=mode!="display")), \
                        redirect_stdout(StringIO()):
                    if mode == "clean":
                        replay.main()
                    else:
                        with self.assertRaises(SystemExit) as error:
                            replay.main()
                        self.assertEqual(error.exception.code,1)
                    with self.assertRaises(FileExistsError):
                        replay.main()
                result = json.loads(path.read_text(encoding="utf8"))
                self.assertEqual(result["passed"],mode == "clean")
                incomplete = mode in ("missing","repeated")
                self.assertEqual(result["evidenceComplete"],not incomplete)
                self.assertEqual(bool(result["errors"]),incomplete)
                if incomplete:
                    expected = "Missing [(2, 2)]" if mode == "missing" else "Repeated inputs digest"
                    self.assertIn(expected,result["errors"][0])
                    self.assertNotIn("inputPairing",result)
                else:
                    pairing = result["inputPairing"]
                    self.assertEqual(pairing["passed"],mode != "pairing")
                    self.assertEqual(pairing["failedTicks"],[899] if mode == "pairing" else [])
                if mode == "pairing":
                    self.assertTrue(result["displayPassed"] and result["replayPassed"])
                    self.assertEqual(pairing["frames"][1],dict(tick=899,effectTick=898,fullInputs="2"*64,
                                                              sharedInputs="e"*64,passed=False))
                if mode == "candidate":
                    self.assertTrue(result["pathEqual"])
                    self.assertFalse(result["candidatesEqual"])
                    self.assertEqual(result["replays"]["compare"]["failedTicks"]["candidatesEqual"],[899])


if __name__ == "__main__":
    unittest.main()

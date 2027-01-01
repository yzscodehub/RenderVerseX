"""CPU-only mutation checks for finite light support and fully traced witness counts."""
import json
import os
import sys
import unittest
from unittest.mock import patch

import compare_support as s

sys.path.insert(0,str(s.HERE.parent))
from test_split import fixture
sys.path.pop(0)


def inputs(arm,mode="timing"):
    present,plan,point,env,selected,_,_ = fixture("split",mode)
    prefix,support = [],[]
    for p,e in zip(point,env,strict=True):
        prefix.append(dict(frame=p["frame"],enabled=0,prefixDirections=0,prefixContributors=0))
        entry = dict.fromkeys(s.SUPPORT,0)
        entry.update(frame=p["frame"],mode=s.ARMS.index(arm))
        if e["pointOnlyDirections"]:
            # Each candidate traces one primary plus zero or more transmitted
            # segments. The culled ray total is below the direction count.
            p.update(hits=38000)
            if arm=="witness":
                entry.update(candidates=22000,witnessRays=24000,witnessHits=18000,witnessTerminated=12000)
            elif arm=="cull":
                entry.update(candidates=22000,skipped=22000)
                p["rays"] -= 24000
                p["hits"] -= 18000
                e["terminated"] -= 12000
        support.append(entry)
    return arm,mode,present,plan,point,env,prefix,support,selected


def work(mode="timing"):
    rows = {arm:s.bind(*inputs(arm,mode)) for arm in s.ARMS}
    endpoints = {arm:dict(emitted=2000) for arm in s.ARMS}
    return rows["control"],rows["cull"],endpoints,rows["witness"]


class SupportTests(unittest.TestCase):
    def test_transmission_accounting(self):
        for mode,count in s.split.SEPARATED.items():
            args = work(mode)
            proof = s.compare_work(*args)
            self.assertTrue(proof["exact"])
            self.assertEqual(proof["activeTicks"],count)
            self.assertEqual(proof["skippedDirections"],count*22000)
            self.assertEqual(proof["hardwareRaysSaved"],count*24000)
            self.assertEqual(proof["savingsObserved"],bool(count))
            json.dumps(proof,allow_nan=False)
        self.assertLess(args[1][100]["rays"],args[1][100]["directions"])

    def test_bad_witness_or_cull(self):
        for arm,key,value in (("control","candidates",1),("witness","mode",0),("witness","violations",1),
                              ("witness","skipped",1),("witness","witnessRays",21999),
                              ("witness","witnessHits",24001),("witness","witnessTerminated",15001),
                              ("cull","witnessHits",1),("cull","skipped",0),("cull","candidates",30000),
                              ("cull","frame",650),("cull","violations",-1)):
            args = inputs(arm)
            args[7][100][key] = value
            with self.subTest(arm=arm,key=key),self.assertRaises(ValueError):
                s.bind(*args)

    def test_no_candidates_before_split(self):
        args = inputs("witness")
        args[7][0].update(candidates=1,witnessRays=1)
        with self.assertRaises(ValueError):
            s.bind(*args)
        args = inputs("cull")
        args[7].pop()
        with self.assertRaises(ValueError):
            s.bind(*args)
        args = inputs("cull")
        args[6][0]["enabled"] = 1
        with self.assertRaises(ValueError):
            s.bind(*args)

    def test_impossible_work(self):
        args = inputs("cull")
        args[4][100].update(rays=17999,hits=12000)
        with self.assertRaises(ValueError):
            s.bind(*args)
        args = inputs("cull")
        args[5][100]["terminated"] = 8000
        with self.assertRaises(ValueError):
            s.bind(*args)

    def test_paired_not_aggregate(self):
        for key in ("rays","hits","terminated"):
            args = work()
            args[1][100][key] += 1
            args[1][101][key] -= 1
            result = s.compare_work(*args)
            self.assertFalse(result["exact"])
            self.assertEqual(result["debitMismatchTicks"],[100,101])
        args = work()
        args[3][100]["candidates"] -= 1
        self.assertFalse(s.compare_work(*args)["exact"])

    def test_nonfatal_image_and_light_drift(self):
        args = work()
        args[1][100]["visible"] -= 1
        args[2]["witness"]["emitted"] += 1
        drift = s.compare_work(*args)
        self.assertFalse(drift["exact"])
        self.assertTrue(drift["withinTolerance"])
        clean = s.compare_work(*work())
        case = dict(transport=clean,pixelsExact=False)
        single = dict(transport=clean,overallDelta=dict(meanGpuMs=-1,fps=1))
        timing = [dict(arm=a,fps=70,presentP95=12,phases=dict(coldCommitIntervals=dict(p95Ms=10),
                      measured={"moving":dict(present=dict(p95Ms=12))})) for a in ("control","cull","cull","control")]
        report = dict(quality=[dict(modes=dict.fromkeys(s.MODES,case))],pairs=[single,single],timing=timing)
        s.decisions(report)
        self.assertFalse(report["qualified"])
        self.assertTrue(report["fasterBothOrders"])
        case.update(pixelsExact=True,transport=drift)
        s.decisions(report)
        self.assertFalse(report["qualified"])

    def test_timing_has_no_witness(self):
        c,d,ends,_ = work()
        ends.pop("witness")
        proof = s.compare_work(c[60:],d[60:],ends)
        self.assertFalse(proof["witnessed"])
        self.assertEqual(proof["frames"],180)
        self.assertEqual(proof["activeTicks"],103)
        self.assertIsNone(proof["witnessDebitExact"])
        self.assertFalse(proof["debitMismatchTicks"])

    def test_unwitnessed_savings_are_bounded(self):
        for key,delta in (("hits",-1),("hits",25000),("terminated",-10),("terminated",17000)):
            c,d,ends,_ = work()
            ends.pop("witness")
            d[100][key] = c[100][key]-delta
            proof = s.compare_work(c,d,ends)
            self.assertFalse(proof["exact"])
            self.assertFalse(proof["withinTolerance"])
            self.assertEqual(proof["debitMismatchTicks"],[100])

    def test_witness_cannot_report_more_path_ends_than_candidates(self):
        args = inputs("witness")
        args[7][100]["witnessHits"] = 12500
        with self.assertRaisesRegex(ValueError, "Impossible candidate transport"):
            s.bind(*args)

    def test_at_segment_limit_no_saved_continuation_remains(self):
        args = inputs("witness")
        args[7][100].update(candidates=1,witnessRays=32,witnessHits=32,witnessTerminated=1)
        with self.assertRaisesRegex(ValueError, "Impossible candidate transport"):
            s.bind(*args)
        c,d,ends,_ = work()
        ends.pop("witness")
        d[100].update(skipped=1,rays=c[100]["rays"]-32,hits=c[100]["hits"]-32,
                      terminated=c[100]["terminated"]-1)
        self.assertEqual(s.compare_work(c,d,ends)["debitMismatchTicks"],[100])

    def test_mode_scope(self):
        with patch.dict(os.environ,{s.SWITCH:"previous"}):
            for i,arm in enumerate(s.ARMS):
                with s.policy(arm,True) as env:
                    self.assertEqual(env[s.SWITCH],str(i))
                    self.assertEqual(env["RENDERVERSE_SPLIT_BUDGET"],"1")
                    self.assertEqual(env["RENDERVERSE_PREFIX_REUSE"],"0")
                    self.assertEqual(env["RENDERVERSE_BUDGET_SWEEP"],"1")
                self.assertEqual(os.environ[s.SWITCH],"previous")


if __name__=="__main__":
    unittest.main()

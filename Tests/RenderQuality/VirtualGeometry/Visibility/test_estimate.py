"""Small CPU-only controls for fit policy, all-view identity and matched GPU orders."""
from contextlib import redirect_stdout
from copy import deepcopy
from io import StringIO
import unittest

import estimate as e
from test_benchmark import timeline
from test_study import sample


def report():
    doc = sample()
    doc["triangles"] = e.TRIANGLES
    return dict(view="hero",mode="motion",adapter="GPU",audit=doc,files={"view.bin":"view"},
                correction=dict(packed="b"*64,corrected=23,uncertain=0,clipped=0,nonuniformTriangles=0,
                                badByCode=[0,0,0,0]))


def trials():
    return [dict(report(),fit=fit,trial=i,startNs=2*i,endNs=2*i+1,qualified=True,
                 timing=e.bench.summarize(timeline())) for i,fit in enumerate(e.SERIES)]


class EstimateTests(unittest.TestCase):
    def test_independent_fit_and_background(self):
        log = ("Selected GPU: GPU\nRVX_VISIBILITY_SETUP corrected\nRVX_VISIBILITY_FIT estimated\n"
               f"RVX_VISIBILITY_DONE 2560 1440 {e.TRIANGLES}\n[  PASSED  ] 1 test.\n")
        self.assertEqual(e.signals(log,"estimated",False),"GPU")
        timed = log+"RVX_VISIBILITY_BACKGROUND discard\n"
        self.assertEqual(e.signals(timed,"estimated",True),"GPU")
        for bad in (log,timed.replace("estimated","exhaustive"),timed.replace("discard","write"),
                    timed.replace("corrected","analytic"),timed+"RVX_VISIBILITY_FIT estimated\n"):
            with self.assertRaises(ValueError):
                e.signals(bad,"estimated",True)

    def test_all_eight_required(self):
        rows = [dict(view=v,mode=m) for v,m in e.SCENES]
        self.assertEqual(len(e.scene_index(rows)),8)
        for bad in (rows[:-1],rows[:-1]+rows[:1],rows+rows[:1],[r for r in rows if r["mode"]=="motion"]):
            with self.assertRaises(ValueError):
                e.scene_index(bad)

    def test_packed_and_resolved_drift(self):
        old = report()
        for field in ("resolvedNormalU","resolvedVelocityV","resolvedGradients","visibility"):
            changed = deepcopy(old)
            changed["audit"]["sha256"][field]="f"*64
            e.assess(old,changed,"a"*64)
            self.assertFalse(changed["qualified"])
            self.assertEqual(changed["identityDrift"],[field])
        changed = deepcopy(old)
        changed["correction"]["packed"]="c"*64
        e.assess(old,changed,"a"*64)
        self.assertFalse(changed["qualified"])

    def test_fallback_is_not_clean(self):
        for key in ("uncertain","clipped","nonuniformTriangles"):
            old = report()
            old["correction"][key] = 1
            new = deepcopy(old)
            e.assess(old,new,"a"*64)
            self.assertFalse(new["identityDrift"])
            self.assertFalse(new["qualified"])

    def test_ordered_deltas_and_slow_candidate(self):
        group = trials()
        for i,r in enumerate(group):
            for order in e.bench.ORDERS:
                r["timing"]["orders"][order]["resolve"]["mean"] += i
        with redirect_stdout(StringIO()):
            pairs = e.paired(group)
        for order in e.bench.ORDERS:
            self.assertAlmostEqual(pairs[0]["orders"][order]["resolve"]["mean"],1)
            self.assertAlmostEqual(pairs[1]["orders"][order]["resolve"]["mean"],-1)

    def test_foreign_clock_camera_and_trial(self):
        for key,value in (("trial",3),("fit","exhaustive"),("startNs",0),("adapter","foreign"),
                          ("view","forest"),("mode","still"),("qualified",False)):
            group = trials()
            group[1][key] = value
            with self.subTest(key=key),self.assertRaises(ValueError):
                e.paired(group)
        group = trials()
        group[-1]["timing"]["bits"] = 32
        with self.assertRaises(ValueError):
            e.paired(group)
        with self.assertRaises(ValueError):
            e.bench.summarize(timeline()[:-1])


if __name__=="__main__":
    unittest.main()

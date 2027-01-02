"""CPU-only tests for dual ledgers and continuation accounting."""
import os
import unittest
from unittest.mock import patch

import compare_split as s


def fixture(arm="split",mode="timing"):
    moves = range(101,141) if mode=="timing" else s.base.MOVES.get(mode,())
    points,plans,edges,rays = [],[],[],[]
    mass = env_mass = 0
    for tick in range(240 if mode=="timing" else 120):
        seq = 650+tick
        motion = tick+1 in moves
        if motion:
            mass = 0
        n = 1 if arm!="fixed" and mass>=256 else 4
        env_n = (1 if env_mass>=256 else 4) if arm=="split" else n
        points.append(dict(frame=seq,tick=tick,seed=2603,adaptive=int(arm!="fixed"),environment=int(tick>0),
                           point=int(tick>0 and not motion),motion=int(motion),before=mass,n=n,
                           after=min(1024,mass+n),ns=seq*1000))
        plans.append(dict(frame=seq,split=int(arm=="split"),before=env_mass,nEnv=env_n,after=min(1024,env_mass+env_n)))
        mass,env_mass = points[-1]["after"],plans[-1]["after"]
        extra = 300 if n==1 else 0
        env_extra = 300 if env_n==1 else 0
        all_dirs,env_dirs = n*10000+extra,env_n*10000+env_extra
        edges.append(dict(frame=seq,nominal=n,receivers=10000,edges=extra,directions=all_dirs,
                          rays=all_dirs+2*env_dirs,hits=all_dirs+env_dirs,visible=all_dirs//5,truncated=0))
        rays.append(dict(frame=seq,nominalEnv=env_n,directionsEnv=env_dirs,edgeExtraEnv=env_extra,
                         pointOnlyDirections=all_dirs-env_dirs,terminated=(all_dirs-env_dirs)//2))
    return points,plans,edges,rays,points,arm,mode


def joined(arm,mode="timing"):
    return s.join(*fixture(arm,mode))


class SplitTests(unittest.TestCase):
    def test_windows_and_edge_extras(self):
        for mode,count in {"both":0,"moved":0,"jump":1,"sweep":56,"settle":56,"timing":103}.items():
            for arm in s.ARMS:
                rows = joined(arm,mode)
                with self.subTest(arm=arm,mode=mode):
                    summary = s.summarize(rows)
                    self.assertEqual(summary["separatedFrames"],count if arm=="split" else 0)
                    self.assertEqual(summary["totals"]["terminated"]>0,bool(count and arm=="split"))
        rows = joined("split")
        self.assertEqual([rows[i]["nominal"] for i in (63,64,99,100,139,202,203)],[4,1,1,4,4,4,1])
        self.assertEqual(rows[100]["nominalEnv"],1)

    def test_history_only_from_valid_predecessor(self):
        for k,v in (("seed",42),("tick",4),("environment",0),("frame",900)):
            pts,plans,*_ = fixture()
            pts[10][k] = v
            plans[10]["frame"] = pts[10]["frame"]
            with self.subTest(key=k),self.assertRaises(ValueError):
                s.validate_plan(pts[:11],plans[:11],True)
            plans[10].update(before=0,nEnv=4,after=4)
            s.validate_plan(pts[:11],plans[:11],True)
        pts,plans,*_ = fixture()
        plans[0].update(before=100,after=104)
        with self.assertRaises(ValueError):
            s.validate_plan(pts,plans,True)

    def test_foreign_or_missing_work(self):
        for index,key,val in ((1,"split",0),(1,"nEnv",4),(1,"before",0),(1,"after",0),(3,"directionsEnv",40000),
                              (3,"nominalEnv",4),(3,"edgeExtraEnv",0),(3,"pointOnlyDirections",0),
                              (3,"terminated",0),(3,"terminated",30000),(3,"frame",650)):
            args = fixture()
            args[index][101][key] = val
            with self.subTest(key=key),self.assertRaises(ValueError):
                s.join(*args)
        for i in (1,2,3):
            args = fixture()
            args[i].pop()
            with self.assertRaises(ValueError):
                s.join(*args)

    def test_cannot_skip_both_ledgers(self):
        args = fixture()
        args[2].pop(124)
        args[3].pop(124)
        with self.assertRaises(ValueError):
            s.join(*args)

    def test_static_schedule(self):
        for mode in ("both","moved"):
            baseline,stream = (joined(arm,mode) for arm in ("coupled","split"))
            self.assertEqual(baseline,stream)

    def test_drift_and_savings(self):
        baseline,stream = (joined(a) for a in ("coupled","split"))
        end = dict(emitted=3000)
        result = s.paired(baseline,stream,end,end)
        self.assertTrue(result["exact"])
        self.assertGreater(result["phases"]["moving"]["raysSaved"],0)
        stream[100]["visible"] -= 1
        self.assertFalse(s.paired(baseline,stream,end,end)["exact"])
        stream[100]["visible"] -= 100
        with self.assertRaises(ValueError):
            s.paired(baseline,stream,end,end)
        stream[100]["visible"] += 101
        stream[101]["rays"] = baseline[101]["rays"]
        with self.assertRaisesRegex(ValueError,"No continuation"):
            s.paired(baseline,stream,end,end)

    def test_modes_and_restore(self):
        key = "RENDERVERSE_SPLIT_BUDGET"
        with patch.dict(os.environ,{key:"previous"}):
            for arm in s.ARMS:
                with s.policy(arm,True) as env:
                    self.assertEqual(env[key],str(int(arm=="split")))
                    self.assertEqual(env["RENDERVERSE_ADAPTIVE"],str(int(arm!="fixed")))
                    self.assertEqual(env["RENDERVERSE_BUDGET_SWEEP"],"1")
                self.assertEqual(os.environ[key],"previous")


if __name__ == "__main__":
    unittest.main()

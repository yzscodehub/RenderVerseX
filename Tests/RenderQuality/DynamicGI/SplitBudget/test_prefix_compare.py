"""CPU-only controls for the shared-program prefix trial and leave-one-out analysis."""
import json
import os
import unittest
from unittest.mock import patch

import numpy as np

import compare_split as s
from test_split import fixture
from Analysis import holdout


def sample(arm="prefix",mode="timing"):
    args = list(fixture("split" if arm=="prefix" else arm,mode))
    args[5] = arm
    rows = []
    for p,e in zip(args[2],args[3],strict=True):
        count = p["directions"] if arm=="prefix" and e["nominalEnv"]<p["nominal"] else 0
        rows.append(dict(frame=p["frame"],enabled=int(arm=="prefix"),prefixDirections=count,
                         prefixContributors=count//3))
    return [*args,rows]


class PrefixTests(unittest.TestCase):
    def test_directions_and_timeline(self):
        for mode,count in s.SEPARATED.items():
            for arm in s.PREFIX_ARMS:
                args = sample(arm,mode)
                args[-1].reverse()
                joined = s.join(*args)
                self.assertEqual(sum(r["prefixDirections"]>0 for r in joined),count if arm=="prefix" else 0)
                self.assertEqual(s.summarize(joined)["totals"]["prefixDirections"],
                                 count*40000 if arm=="prefix" else 0)

    def test_negative_and_misbound(self):
        for tick,key,value in ((0,"prefixDirections",1),(65,"prefixContributors",1),(100,"enabled",0),
                               (101,"prefixDirections",10300),(102,"prefixContributors",40001),
                               (103,"prefixContributors",-1),(104,"frame",650),(105,"frame",9000)):
            args = sample()
            args[-1][tick][key] = value
            with self.subTest(tick=tick,key=key), self.assertRaises(ValueError):
                s.join(*args)
        args = sample()
        args[-1].pop()
        with self.assertRaises(ValueError):
            s.join(*args)
        with self.assertRaises(ValueError):
            s.join(*args[:-1])

    def test_contributor_limits(self):
        args = sample()
        args[-1][100]["prefixContributors"] = 0
        args[-1][101]["prefixContributors"] = 29700
        self.assertEqual(s.join(*args)[101]["prefixDirections"],40000)
        args[-1][101]["prefixContributors"] += 1
        with self.assertRaisesRegex(ValueError, "Invalid prefix accounting"):
            s.join(*args)

    def test_work_tolerance(self):
        a,b = (s.join(*sample(name)) for name in ("split","prefix"))
        endpoint = dict(emitted=5000)
        self.assertTrue(s.prefix_pair(a,b,endpoint,endpoint)["exact"])
        b[100]["rays"] += 1
        proof = s.prefix_pair(a,b,endpoint,endpoint)
        self.assertFalse(proof["exact"])
        self.assertEqual(proof["perTick"][100]["delta"]["rays"],1)
        self.assertTrue(proof["comparisons"]["rays"]["withinTolerance"])
        json.dumps(proof,allow_nan=False)
        b[101]["visible"] += 100
        with self.assertRaises(ValueError):
            s.prefix_pair(a,b,endpoint,endpoint)

    def test_same_program_switch(self):
        with patch.dict(os.environ,{s.PREFIX_SWITCH:"previous"}):
            for arm in s.PREFIX_ARMS:
                with s.policy(arm) as env:
                    self.assertEqual(os.environ[s.PREFIX_SWITCH],str(int(arm=="prefix")))
                    self.assertEqual(env["RENDERVERSE_SPLIT_BUDGET"],str(int(arm in ("prefix","split"))))
                self.assertEqual(os.environ[s.PREFIX_SWITCH],"previous")

    def test_independent_holdout(self):
        records = []
        for seed in s.SEEDS:
            for arm in s.PREFIX_ARMS:
                with s.policy(arm) as env:
                    for mode in s.MODES:
                        records.append(dict(seed=seed,arm=arm,mode=mode,captureTick=120,lights=2,
                                            directory=f"{seed}-{arm}-{mode}",environment=env,files={"prefix.csv":"sha"}))
        doc = dict(schema="RVX.G3.SplitBudget.v1",backend="dx12",status="measured",prefix=True,
                   quality=[dict(seed=k) for k in s.SEEDS],evidence=records)
        self.assertEqual(len(holdout.inventory(doc,"dx12",True)),80)
        with self.assertRaises(ValueError):
            holdout.inventory(doc,"dx12")
        records[-1]["environment"][s.PREFIX_SWITCH]="0"
        with self.assertRaises(ValueError):
            holdout.inventory(doc,"dx12",True)
        images = {k:np.full((2,3,3),i,dtype=np.uint8) for i,k in enumerate(s.SEEDS)}
        target = holdout.heldout_endpoints(images,2603)
        images[2603][:] = 250
        np.testing.assert_array_equal(holdout.heldout_endpoints(images,2603),target)
        self.assertTrue((target==6).all())


if __name__=="__main__":
    unittest.main()

"""Timing identity, ordering, frame wrapping and summary controls."""
import importlib.util
from pathlib import Path
import unittest

spec=importlib.util.spec_from_file_location("specular_profile",Path(__file__).with_name("profile.py"))
profile=importlib.util.module_from_spec(spec)
spec.loader.exec_module(profile)


class Timing(unittest.TestCase):
    def setUp(self):
        self.row=dict(tick=62,sourceFrameSequence=70,gpu=dict(completionValue=170,timestampFrequency=1000,
            timestampValidBits=8,startTimestamp=250,endTimestamp=10,elapsedTimestampTicks=16))
        self.stamp=dict(frameSequence=70,simulationTick=61,completion=170,rayBegin=251,rayEnd=1,
                        filterBegin=3,filterEnd=9,rayMs=6.,filterMs=6.)

    def test_ordinary_proof_covers_every_measured_dispatch(self):
        cfg = dict(RVX_COAT_MODE="3",RVX_COAT_SPP="8",RVX_COAT_ADAPTIVE="1")
        key = 3 | 8<<8 | 1<<16
        marker = f"RVX_COAT_EXECUTED {key} 22 390 369 1\n"
        self.assertEqual(profile.execution_proof(marker,cfg,76,375,False)["count"],369)
        for text in ("",marker*2,marker.replace("369","368"),marker.replace(" 1\n"," 0\n"),
                     marker.replace(str(key),"3"),marker.replace("390","374")):
            with self.assertRaises(RuntimeError):
                profile.execution_proof(text,cfg,76,375,False)
        for settings,passes in ((cfg,True),({},False)):
            self.assertIsNone(profile.execution_proof("",settings,76,375,passes))
            with self.assertRaises(RuntimeError):
                profile.execution_proof(marker,settings,76,375,passes)

    def test_timestamps(self):
        profile.audit_clock(self.row,self.stamp,1000,8)
        for k,bad in (("frameSequence",71),("simulationTick",62),("completion",169),("rayMs",5.),
                      ("filterMs",7.),("filterBegin",252),("filterEnd",11),("rayBegin",1)):
            with self.subTest(field=k), self.assertRaises(RuntimeError):
                profile.audit_clock(self.row,{**self.stamp,k:bad},1000,8)

    def test_equal_samples(self):
        for lane in ("passes","ordinary"):
            order=profile.plan(lane)
            self.assertEqual(order,list(reversed(order)))
            self.assertEqual({order.count(x) for x in order},{2})
            self.assertEqual({x[1] for x in order},{lane=="passes"})
        with self.assertRaises(RuntimeError):profile.describe([1.,float("nan")])
        with self.assertRaises(RuntimeError):profile.describe([1.,0.])


if __name__=="__main__":
    unittest.main()

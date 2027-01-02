"""CPU-only tests for joint capture identity, contrasts and rejection."""
from copy import deepcopy
import unittest
from unittest.mock import patch

import numpy as np

import combo


def sample(enabled=True):
    window,evidence,probes = [],[],[]
    for i,tick in enumerate(combo.TICKS):
        seq = 1000+i
        window.append(dict(tick=tick,frameSequence=seq,requestId=i+1,imageSha256="a"*64))
        f = dict(frame=seq,tick=tick-1,qualified=1,completion=seq+100,resident=-1)
        evidence.append(dict(sequence=seq,telemetry=f,motion=dict(color="a"*64)))
        if enabled:
            probes.append(dict(sequence=seq,request=i+1,completion=seq+100,slots=[1]*4,bindings=887,
                               ranges=1068,masked=388,bytes=[12,24,36,48],addressSha256="f"*64,
                               metadataSha256="b"*64,landscape=[0]*64))
    gi = dict(frame=1002,history=enabled,rays=17 if enabled else 0,hits=12 if enabled else 0)
    return dict(enabled=enabled,window=window,evidence=evidence,transport=dict(gi=gi,probes=probes))


def contrast():
    return dict(tick=898,color=dict(changedPixels=137,afterRange=250),sceneDifferences=[],
                matrixExact=True,layersExact=True,csmExact=True,velocityExact=True,attachmentsExact=True,
                geometryWorkExact=True)


class Joint(unittest.TestCase):
    def test_binding(self):
        combo.bind(sample())
        combo.bind(sample(False))
        for key,value in dict(request=1,sequence=1002,completion=1102,bindings=886,slots=[1]*3,
                              ranges=1,masked=387,addressSha256="z"*64,bytes=[1,2,3,0]).items():
            row = sample()
            row["transport"]["probes"][1][key] = value
            with self.subTest(key=key):
                self.assertRaises(ValueError,combo.bind,row)

    def test_missing_or_extra_transport(self):
        for enabled in (True,False):
            row = sample(enabled)
            row["transport"]["probes"] = sample(not enabled)["transport"]["probes"]
            self.assertRaises(ValueError,combo.bind,row)
        for key,value in dict(frame=1001,rays=0,hits=0,history=False).items():
            row = sample()
            row["transport"]["gi"][key] = value
            self.assertRaises(ValueError,combo.bind,row)
        row = sample()
        row["evidence"][2]["telemetry"]["tick"] += 1
        self.assertRaises(ValueError,combo.bind,row)

    def test_lighting_identity(self):
        row = contrast()
        combo.lighting([row],"source")
        self.assertTrue(row["matchedWork"])
        for field in ("matrixExact","layersExact","csmExact","velocityExact","attachmentsExact"):
            self.assertRaises(ValueError,combo.lighting,[dict(row,**{field:False})],"stream")
        self.assertRaises(ValueError,combo.lighting,[dict(row,sceneDifferences=["opaqueDraws"])],"source")
        self.assertRaises(ValueError,combo.lighting,[dict(row,color=dict(changedPixels=0,afterRange=220))],"stream")
        row["geometryWorkExact"] = False
        self.assertRaises(ValueError,combo.lighting,[row],"source")
        combo.lighting([row],"stream")
        self.assertFalse(row["matchedWork"])
        self.assertIn("cannot isolate",row["limitation"])

    def test_equal_counts_not_equal_indices(self):
        item = dict(upload=dict(requests=[dict(ranges=[dict(node=80,omissions="01")])]))
        row = dict(draws=[dict(node=80,mesh=211,inputCount=460416,submittedCount=460032,firstIndex=0,
                               decision="selected")],telemetry=dict(resident=1))
        before = combo.work(item,row)
        other = deepcopy(item)
        other["upload"]["requests"][0]["ranges"][0]["omissions"] = "02"
        self.assertNotEqual(before,combo.work(other,row))

    def test_one_level_stays_a_failure(self):
        first = np.zeros((2,3,3),dtype=np.uint8)
        second = first.copy()
        second[0,1,2] = 1
        delta = combo.color_delta(first,second)
        self.assertEqual((delta["changedPixels"],delta["changedChannels"],delta["peak"]),(1,1,1))
        report = dict(geometry=[],lighting={})
        arms = {(arm,enabled):sample(enabled) for arm in ("source","stream") for enabled in (True,False)}
        responses = [[contrast()],[dict(contrast(),color=delta)],[contrast()],[contrast()]]
        with patch.object(combo,"compare_frames",side_effect=responses), \
             patch.object(combo.live,"compare",side_effect=[[dict(savedMainTriangles=128,selected=[80])],
                                                            ValueError("Final color differs")]):
            self.assertRaisesRegex(ValueError,"Final color",combo.comparisons,None,arms,report)
        self.assertTrue(report["geometry"][0]["passed"])
        self.assertFalse(report["geometry"][1]["passed"])
        self.assertEqual(report["geometry"][1]["frames"][0]["color"],delta)
        self.assertEqual(set(report["lighting"]),{"source","stream"})

    def test_no_activation_or_overwrite(self):
        arms = {(arm,enabled):sample(enabled) for arm in ("source","stream") for enabled in (True,False)}
        with patch.object(combo,"compare_frames",side_effect=lambda *_:[contrast()]), \
             patch.object(combo.live,"compare",return_value=[dict(savedMainTriangles=0,selected=[])]):
            self.assertRaisesRegex(ValueError,"shortened",combo.comparisons,None,arms,dict(geometry=[],lighting={}))
        with patch.object(combo.Path,"mkdir",side_effect=FileExistsError) as mkdir, \
             patch.object(combo.Path,"resolve",lambda p,**kwargs:p),patch.object(combo.Path,"cwd",return_value=combo.ROOT):
            self.assertRaises(ValueError,combo.main,"../escape","host","archive")
            mkdir.assert_not_called()
            self.assertRaises(FileExistsError,combo.main,"used","host","archive")
            mkdir.assert_called_once_with()

    def test_packed_drift_despite_equal_color(self):
        arms = {(arm,enabled):sample(enabled) for arm in ("source","stream") for enabled in (True,False)}
        arms["stream",True]["transport"]["probes"][1]["landscape"][0] = 2
        report = dict(geometry=[],lighting={})
        with patch.object(combo,"compare_frames",side_effect=lambda *_:[contrast()]), \
             patch.object(combo.live,"compare",return_value=[dict(savedMainTriangles=128,selected=[80])]):
            self.assertRaisesRegex(ValueError,"Packed geometry",combo.comparisons,None,arms,report)
        self.assertEqual(report["geometry"][1]["tableDifferences"],[[],["landscape"],[]])


if __name__=="__main__":
    unittest.main()

"""CPU controls for the isolated local-volume shader experiment."""
import unittest

import numpy as np

import support as s


class SupportTests(unittest.TestCase):
    def test_target_permutation(self):
        entry = dict(asset=s.PROGRAM,stage="Compute",entry="CSMain",backends=["DX12","Vulkan"],defines=s.DEFINE)
        ordinary = dict(entry,defines=[])
        original = dict(version=2,programs=[ordinary,entry,dict(entry,asset="DefaultLit.hlsl")])
        for target in ("DX12","Vulkan"):
            self.assertEqual(s.catalog(original,target)["programs"],[entry])
        self.assertEqual(len(original["programs"]),3)
        for wrong in ([ordinary],[entry,entry],[dict(entry,stage="Pixel")],[dict(entry,backends=["Vulkan"])]):
            with self.assertRaises(ValueError):
                s.catalog(dict(programs=wrong),"DX12")

    def test_only_retry_unsupported_receivers(self):
        original = (s.SOURCE/s.INCLUDE).read_text(encoding="utf-8-sig")
        variants = [s.variant(original,name) for name in s.VARIANTS]
        for code in variants:
            self.assertEqual(code.count("float3 RVX_LocalIrradiance("),1)
            self.assertEqual(code.count("float3 RoomSupportLookup("),1)
            self.assertEqual(code.count("tail.z < 0.5"),1)
            self.assertIn("support = total;",code)
            order = [code.index(k) for k in ("if (support > 1.0e-7)", "any(field < -0.6)",
                     "position + normal * stepLength","neighbourWeight >= 0.1","lerp(1.0, neighbourSky")]
            self.assertEqual(order,sorted(order))
            self.assertNotIn("register(",code)
            with self.assertRaises(ValueError):
                s.variant(code,"normal")
        self.assertNotEqual(*variants)
        self.assertNotIn("smoothstep(0.0, 0.5, neighbourSky)",variants[0])
        self.assertIn("smoothstep(0.0, 0.5, neighbourSky)",variants[1])
        for source in (original+original,original.replace("total <= 1.0e-7","false")):
            with self.assertRaises(ValueError):
                s.variant(source,"normal")

    def test_signed_metrics(self):
        black = np.zeros((2,2,3),dtype=np.uint8)
        white = black.copy()
        white[0,1] = 255
        metrics = s.stats(black,white)
        self.assertEqual(metrics["changedPixels"],1)
        self.assertEqual(metrics["rgbMean"],[-63.75]*3)
        self.assertEqual(metrics["maxChannel"],255)
        self.assertAlmostEqual(metrics["lumaMae"],63.75,places=4)
        self.assertAlmostEqual(metrics["lumaBias"],-63.75,places=4)
        with self.assertRaises(ValueError):
            s.stats(black,white[:1])

    def test_real_opening_is_independently_required(self):
        old = {k:dict(lumaMae=11) for k in s.REGIONS}
        new = {k:dict(lumaMae=10) for k in s.REGIONS}
        change = {k:dict(maxChannel=0) for k in s.REGIONS}
        points = {k:dict(error=1,stockError=2,maxChannelChange=0) for k in s.POINTS}
        self.assertTrue(all(s.gates(points,old,new,change).values()))
        points["opening"]["maxChannelChange"] = 10
        self.assertFalse(s.gates(points,old,new,change)["opening"])
        points["panelA"]["error"] = 2
        self.assertFalse(s.gates(points,old,new,change)["panels"])
        change["floor"]["maxChannel"] = 5
        self.assertFalse(s.gates(points,old,new,change)["protected"])
        self.assertNotEqual(s.POINTS["panelA"],s.POINTS["opening"])


if __name__=="__main__":
    unittest.main()

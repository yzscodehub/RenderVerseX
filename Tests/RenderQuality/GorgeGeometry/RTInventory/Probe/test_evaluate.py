import unittest

import numpy as np

import evaluate as lab


class TestReceiverMetrics(unittest.TestCase):
    def test_identical_rgb_is_a_valid_window(self):
        rows=[dict(tick=n,sceneDifferences=[],matrixExact=True,layersExact=True,csmExact=True,
                   velocityExact=True,attachmentsExact=True,geometryWorkExact=True,
                   color=dict(changedPixels=0,afterRange=180)) for n in lab.combo.TICKS]
        lab.check_scene(rows)
        self.assertTrue(all(r["matchedWork"] for r in rows))
        rows[1]["velocityExact"]=False
        with self.assertRaises(ValueError):
            lab.check_scene(rows)

    def test_match(self):
        a=np.full((8,8,3),80,dtype=np.uint8)
        a[:4]=120
        row=lab.errors(a,a)
        self.assertTrue(row["passed"])
        self.assertEqual((row["edgePixels"],row["edgeMae"],row["smoothMae"]),(16,0.,0.))

    def test_uint8_comparison_is_signed(self):
        a=np.full((16,16,3),255,dtype=np.uint8)
        row=lab.errors(a,np.zeros_like(a))
        self.assertFalse(row["passed"])
        self.assertEqual(row["maxChannel"],255)
        self.assertEqual(row["meanRGB"],[-255.]*3)
        self.assertEqual(row["outliers"],16*16)

    def test_flat_average_cannot_hide_outliers_or_bias(self):
        a=np.zeros((100,100,3),dtype=np.uint8)
        b=a.copy()
        b[:1,:11,2]=33
        row=lab.errors(a,b)
        self.assertTrue(row["gates"]["mae"])
        self.assertFalse(row["gates"]["largeFraction"])
        b=a.copy()
        b[:,:,1]=1
        self.assertFalse(lab.errors(a,b)["gates"]["maxBias"])

    def test_malformed_controls(self):
        a=np.zeros((4,5,3),dtype=np.uint8)
        for b in (a[:,:-1],a.astype(np.float32),a[:,:,:2]):
            with self.assertRaises(ValueError):
                lab.errors(a,b)
        with self.assertRaises(ValueError):
            lab.proof_valid(dict(schema=lab.SCHEMA,passed=True,quality=False))
        with self.assertRaises(ValueError):
            lab.timed([],[],[])

    def test_two_private_programs_only(self):
        old={"DX12/0123456789abcdef.rvxshader":"a","DX12/1000000000000000.rvxshader":"b","marker":"ok"}
        new={k:k if k!="marker" else v for k,v in old.items()}
        self.assertEqual(len(lab.program_change(old,new)),2)
        for bad in (old,dict(new,marker="extra"),dict(new,third="added")):
            with self.assertRaises(ValueError):
                lab.program_change(old,bad)


if __name__=="__main__":
    unittest.main()

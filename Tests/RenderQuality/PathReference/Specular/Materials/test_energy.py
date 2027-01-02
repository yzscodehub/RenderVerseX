"""Synthetic controls for energy conservation, mix confidence, complete coverage and exchange."""
import unittest
import numpy as np

import energy as e


def fixture():
    # Probe outdoors, transition, interior, and full SSR confidence.
    c0=np.array([.5,.5,.1,1.])
    c=np.array([.25,.5,.1,1.])
    p=np.array([0.,.5,1.,.75])
    scene=np.array([[2.,1.,3.]]*4)
    baseline=np.full((4,3),.5)
    s=np.full((4,3),.75)
    l=np.full((4,3),1.75)
    reference=scene-baseline+((1-c)*(1-p))[:,None]*baseline+((1-c)*p)[:,None]*l+c[:,None]*s
    residual=np.rint((1-p)*(1-c)*219)/219
    return [reference,baseline,np.column_stack([scene,c0]),np.column_stack([s,c]),np.column_stack([l,p]),residual]


class Tests(unittest.TestCase):
    def test_unbiased(self):
        data=fixture()
        stats=e.energy(*data)
        self.assertTrue(all(s["outside"]==0 for s in stats.values()))
        self.assertEqual(data[-1][-1],0.)
        self.assertEqual(data[-1][2],0.)
        self.assertAlmostEqual(float(e.ulp(0.)),2.**-24)

    def test_no_double_count(self):
        for bias in (-1,1):
            data=fixture()
            data[0]+=bias*data[1]
            self.assertEqual(e.energy(*data)["hdr"]["outside"],12)

    def test_screen_overlap_and_quantization(self):
        data=fixture()
        data[-1][1]=.5
        data[3][0,-1]=.5
        stats=e.energy(*data)
        self.assertEqual(stats["confidence"]["outside"],1)
        self.assertEqual(stats["residual"]["outside"],2)
        self.assertEqual(stats["hdr"]["outside"],3)

    def test_reject_invalid_probe(self):
        data=fixture()
        for value in (1.01,-.01,float("nan")):
            data[4][0,-1]=value
            with self.assertRaises(RuntimeError):
                e.energy(*data)

    def test_direction_agnostic_box(self):
        view=np.eye(4)
        view[:3,3]=e.probe.CENTER
        row={"controls":{"camera":{"inverse":list(view.T.flatten())}}}
        m=np.zeros((360,640),bool)
        m[180,320]=True
        d=np.zeros_like(m,dtype=np.float32)
        p,_=e.geometry(row,d,m)
        self.assertEqual(p[0],1.)
        d[m]=1.
        p,_=e.geometry(row,d,m)
        self.assertAlmostEqual(p[0],1/3,places=5)


if __name__=="__main__":
    unittest.main()

import unittest
import numpy as np

import alignment as a


class Replay(unittest.TestCase):
    def test_all_outliers_count(self):
        x = np.zeros((100,100,3))
        y = x.copy()
        y[1,1,1] = 1
        self.assertEqual(a.signal(x,y)["changed"],1)
        self.assertEqual(a.signal(x,y)["peak"],1)
        y[0,0] = 2
        with self.assertRaises(ValueError): a.signal(x,y)
        y[0,0] = np.nan
        with self.assertRaises(ValueError): a.signal(x,y)

    def test_disjoint_work_and_camera(self):
        q = dict(primaryRays=10000,primaryHits=5000,eye=[1],scale=1)
        self.assertAlmostEqual(a.controls(q,dict(q,primaryHits=5005))["primaryHits"],.001)
        for k,v in (("primaryHits",5006),("scale",1.00001),("eye",[1.0000001])):
            with self.assertRaises(ValueError): a.controls(q,{**q,k:v})

    def test_capacity(self):
        x = np.zeros((100,100))
        p = dict.fromkeys(("depth","guide","tag","eligible","weight","route","before","baseline","scene"),x)
        y = x.copy()
        y[0,:10] = 1
        self.assertEqual(a.paired(p,dict(p,guide=y))["geometry"],10)
        with self.assertRaises(ValueError): a.paired(p,dict(p,guide=y,route=y.T))


if __name__ == "__main__":
    unittest.main()

import copy
import unittest

import numpy as np

import capture as lab


class Tests(unittest.TestCase):
    def test_absolute_error_and_bias_are_separate(self):
        a=lab.values(np.array([9,11]),np.array([10,10]))
        self.assertEqual(a["mae"],1)
        self.assertEqual(a["bias"],0)
        with self.assertRaises(RuntimeError):
            lab.values(np.array([1]),np.array([1,2]))
        with self.assertRaises(RuntimeError):
            lab.values(np.array([np.nan]),np.array([1]))

    def test_reject_tradeoffs_and_missing_second_seed(self):
        def results():
            return {(seed,arm):{name:dict(mae=n,bias=-n) for name in lab.REGIONS} for seed in lab.SEEDS
                    for arm,n in (("stock",4),("candidate",3))}
        scatter={arm:dict.fromkeys(lab.REGIONS,1.) for arm in ("candidate","stock")}
        self.assertTrue(lab.grade(results(),scatter)["passed"])
        for region,key,value in (("rightGloss","mae",5),("leftGloss","bias",-4),("wood","mae",5.01),
                                 ("mirror","mae",20),("ceiling","mae",21)):
            sample=results()
            sample[2617,"candidate"][region][key]=value
            self.assertFalse(lab.grade(sample,scatter)["passed"])
        broken=copy.deepcopy(scatter)
        broken["candidate"]["leftGloss"]=2.1
        self.assertFalse(lab.grade(results(),broken)["passed"])

    def test_actual_crop_keys(self):
        self.assertEqual(len(lab.REGIONS),9)
        self.assertEqual([s for s,_ in lab.ORDER],[2603,2603,2617,2617])
        self.assertEqual([m for _,m in lab.ORDER],["stock","candidate","candidate","stock"])


if __name__=="__main__":
    unittest.main()

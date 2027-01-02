import unittest
import numpy as np

import late


class Transfer(unittest.TestCase):
    def test_independent_gradient(self):
        slope=np.tile(np.arange(30,dtype=float),(2,21,1))
        self.assertAlmostEqual(late.coherent_gradient(slope),np.sqrt(.5))
        slope[1]*=-1
        self.assertEqual(late.coherent_gradient(slope),0.)

    def test_absolute_endpoints(self):
        a=np.array([[[0.,4.]],[[4.,2.]]])
        held=np.array([[[1.,7.]],[[3.,5.]]])
        result=late.stats(a,held,np.array([[True,False]]))
        self.assertEqual(result["bias"],0)
        self.assertEqual(result["endpoint"],1)
        self.assertEqual(result["p95"],1)
        self.assertAlmostEqual(result["movingNoise"],np.sqrt(8))

    def test_gates(self):
        d={"floor":dict(raw=dict(endpoint=2,coherentGradient=1),filtered=dict(endpoint=3,coherentGradient=.9),
                         linear=dict(raw=dict(meanY=1,noiseRMS=2),filtered=dict(noiseRMS=1.5),biasY=.06))}
        self.assertTrue(all(late.qualify(d).values()))
        d["floor"]["filtered"]["endpoint"]=3.01
        self.assertFalse(late.qualify(d)["endpoint"])


if __name__=="__main__":
    unittest.main()

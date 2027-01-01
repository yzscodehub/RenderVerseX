"""Synthetic gate checks. No GPU or previous run is needed."""
import unittest

import score


def view():
    base = dict(mae=7.0)
    raw = {n:base.copy() for n in score.reference.REGIONS}
    fixed = {str(s):{m:{k:dict(mae=5.0 if m=="filtered" else v["mae"])
                        for k,v in raw.items()} for m in score.ARMS} for s in score.SEEDS}
    moving = {n:dict(modes={m:dict(fullMAE=2.0 if m=="filtered" else 5.0,endpointMAE=1.,
             flickerRMS=1.0 if m=="filtered" else 2.,crossSeedGradientGain=1.) for m in score.ARMS})
             for n in (*score.reference.TOUR,"unselected","blended","fallback")}
    hdr = {str(i):dict(coat=dict(raw=dict(noiseRMS=1.,meanY=.2),filtered=dict(noiseRMS=.5),biasY=.01))
           for i in range(5)}
    return fixed,moving,hdr


class Quality(unittest.TestCase):
    def test_gates(self):
        result = score.grade(*view())
        self.assertTrue(result["passed"])
        self.assertEqual(len(result["checks"]),57)
        fixed,moving,hdr=view()
        moving["mirrorEdge"]["modes"]["filtered"]["crossSeedGradientGain"]=.899
        moving["rightGloss"]["modes"]["filtered"]["flickerRMS"]=1.501
        moving["leftGloss"]["modes"]["filtered"]["endpointMAE"]=2.001
        fixed["2603"]["filtered"]["sofa"]["mae"]=8.001
        hdr["1"]["coat"]["biasY"]=-.0201
        hdr["2"]["coat"]["filtered"]["noiseRMS"]=.751
        failed=score.grade(fixed,moving,hdr)
        self.assertFalse(failed["passed"])
        self.assertEqual(set(failed["exceptions"]),{"mirrorEdgeDetail","rightGlossNoiseDrop",
            "leftGlossEndpoint","2603-sofa-static","protected2603","1Linear","2Noise"})

    def test_flat_control_does_not_qualify_detail(self):
        fixed,moving,hdr=view()
        del moving["tableFoot"]["modes"]["raw"]["crossSeedGradientGain"]
        self.assertEqual(score.grade(fixed,moving,hdr)["exceptions"],["tableFootDetail"])


if __name__=="__main__":
    unittest.main()

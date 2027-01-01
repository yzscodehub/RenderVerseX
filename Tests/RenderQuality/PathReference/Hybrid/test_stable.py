import copy
import unittest
import numpy as np

import stabilize as study


class TestConfidence(unittest.TestCase):
    def test_policy_once(self):
        shader = study.cook.SOURCE/study.cook.SSR
        source = study.cook.route(shader.read_bytes()).decode("utf-8-sig")
        candidate = study.confidence.enable(source)
        self.assertTrue(candidate.index("confidence = RVX_CoatScreenConfidence") <
                        candidate.index("const float3 routed =") < candidate.index("output.route = RVX_Encode"))
        with self.assertRaises(ValueError):
            study.confidence.enable(candidate)

    def test_matching(self):
        a = dict(eligible=np.array([False, True, True, True]),weight=np.array([0,.4,.55,1]),
                 scene=np.ones((4,4)),traced=np.ones((4,3)),tag=np.array([1,-1,-.5,-1]),
                 before=1,baseline=1,guide=1,depth=1)
        b = copy.deepcopy(a)
        b["weight"][1] = .64
        self.assertEqual(study.compare_routes(a,b),1)
        for name,index,value in (("tag",2,-1),("weight",1,.68),("weight",1,.2),("traced",3,0),("scene",0,0)):
            bad = copy.deepcopy(b)
            bad[name][index] = value
            with self.assertRaises((ValueError, RuntimeError)):
                study.compare_routes(a,bad)

    def test_endpoint_alignment(self):
        end = [tuple([0]*32+[k,0,0,0]) for k in range(120)]
        tracks = {("move",t):end[:t] for t in study.analyze.TICKS}
        tracks["hold",120] = [end[-1]]*120
        study.analyze.confirm_motion(tracks)
        tracks["move",118][0] = end[1]
        with self.assertRaises((ValueError, RuntimeError)):
            study.analyze.confirm_motion(tracks)


if __name__ == "__main__":
    unittest.main()

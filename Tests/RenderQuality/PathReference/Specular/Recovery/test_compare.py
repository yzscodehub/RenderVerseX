"""Offline checks for recovery judgment, exposure and reset-domain controls."""
import unittest

import numpy as np

import compare_recovery as review
import experiment


def example():
    def stats(a, b):
        def m(value):
            return dict(mae=value, p95=2*value, strongGradientGain=.99)
        return dict(base=m(a), candidate=m(b))
    windows = {k:stats(10.,6.) for k in (*review.QUIET,*review.EDGES)}
    return dict(tick=118, age=1, display=windows, linear={n:stats(.04,.02) for n in review.QUIET},
                equal=dict(input=True,candidate=True,depth=True,output=False))


class TestRecoveryMetrics(unittest.TestCase):
    def test_whole_frame_clock(self):
        self.assertEqual(experiment.expected_age("cut",118,None),1)
        self.assertEqual(experiment.expected_age("mark",119,None),2)
        self.assertEqual(experiment.expected_age("cut",134,None),17)
        self.assertEqual(experiment.expected_age("warmcut",118,None),17)
        self.assertEqual(experiment.expected_age("fixed",120,None),17)
        frames = [dict(tick=i,sceneRevision=1+int(i>=118)) for i in range(1,121)]
        self.assertEqual(experiment.expected_age("object",120,dict(frames=frames)),3)
        for row in frames[118:]:
            row["sceneRevision"] += 1
        self.assertEqual(experiment.expected_age("object",120,dict(frames=frames)),2)
        with self.assertRaisesRegex(RuntimeError,"Incomplete scene revision track"):
            experiment.expected_age("object",119,dict(frames=frames))

    def test_per_plane_and_windows(self):
        self.assertTrue(review.evaluate({"case":example()})["qualified"])
        for field in ("input","candidate","depth"):
            case = example()
            case["equal"][field] = False
            self.assertEqual(review.evaluate({"case":case})["exceptions"], ["case-isolated"])
        for metric in ("mae","p95"):
            case = example()
            case["display"]["wall"]["candidate"][metric] *= 2
            self.assertIn("case-display-"+metric, review.evaluate({"case":case})["exceptions"])
        case = example()
        case["linear"]["sofa"]["candidate"]["mae"] = .10
        self.assertEqual(review.evaluate({"case":case})["exceptions"], ["case-linear-mae"])

    def test_coherent_contrast_and_residual(self):
        for key in review.EDGES:
            case = example()
            case["display"][key]["candidate"].update(strongGradientGain=.88, mae=11.01)
            self.assertEqual(review.evaluate({"case":case})["exceptions"],
                             ["case-"+key+"-contrast","case-"+key+"-error"])

    def test_exposure_domain(self):
        mask = np.ones((64,64), bool)
        rows = [dict(controls=dict(preExposure=float(v))) for v in (1.,1.,.5)]
        planes = []
        for v in (1.,2.,1.):
            data = np.full((16,16,4), v, np.float16)
            data[:,:,3] = 1.
            planes.append(dict(output=data))
        result = review.irradiance(planes,rows,dict(ceiling=mask))
        self.assertAlmostEqual(result["ceiling"]["base"]["mae"],1.,places=6)
        self.assertAlmostEqual(result["ceiling"]["candidate"]["mae"],0.,places=6)
        planes[2]["output"][:,:,3]=0
        with self.assertRaisesRegex(RuntimeError,"Insufficient valid irradiance"):
            review.irradiance(planes,rows,dict(ceiling=mask))

    def test_exit(self):
        case = dict(tick=134,age=17,equal=dict(input=True,candidate=True,depth=True,output=True),
                    passes=[],changed=0)
        self.assertTrue(review.evaluate({"case":case})["qualified"])
        for key,value in (("passes",["IrradianceRecovery4"]),("changed",1)):
            self.assertFalse(review.evaluate({"case":{**case,key:value}})["qualified"])


if __name__ == "__main__":
    unittest.main()

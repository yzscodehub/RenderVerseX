"""Small CPU controls for archived visibility extrema. No capture or package run."""
import hashlib
from pathlib import Path
import unittest

import calibrate as c
import numpy as np


class CalibrationTests(unittest.TestCase):
    def test_evidence_identity(self):
        path = Path(__file__).resolve()
        raw = path.read_bytes()
        self.assertEqual(c.verified(path,hashlib.sha256(raw).hexdigest()),raw)
        with self.assertRaisesRegex(ValueError,"Evidence changed"):
            c.verified(path,"0"*64)

    def test_extrema_deduplicate_groups_not_metrics_and_reflect_vulkan(self):
        group = dict(compared=4,normal=dict(over=0),
                     uvTexels=dict(over=1,worst=[1147,885,387694],max=2.7),
                     gradientTexels=dict(over=1,worst=[1147,885,387694],max=62837.))
        rows = c.extrema(dict(all=group,micro=group,near=dict(compared=0)),"vulkan")
        self.assertEqual(len(rows),2)
        sample = rows[1147,554,387694,"gradientTexels"]
        self.assertEqual(sample["nativeXY"],[1147,885])
        self.assertEqual(sample["groups"],["all","micro"])
        self.assertIn((1147,885,387694,"uvTexels"),c.extrema({"all":group},"dx12"))
        changed = dict(group,uvTexels=dict(group["uvTexels"],max=5.))
        with self.assertRaisesRegex(ValueError,"Conflicting extrema"):
            c.extrema(dict(all=group,boundary=changed),"dx12")

    def test_affine_plane_all_quad_parities(self):
        xy = np.array([[0.,0.],[2560.,0.],[0.,1440.]])
        uv = xy @ np.array([[.25,.125],[-.5,.75]])
        clip = np.column_stack(((xy-abs(c.HALF))/c.HALF,np.ones((3,2)))).astype("f")
        for x in (12,13):
            for y in (24,25):
                q,signs = c.quad(x,y)
                reference = c.raster(xy,clip[:,3],q,signs,uv)
                np.testing.assert_allclose(reference["gradient"],[[.25,.125],[-.5,.75]])
                raw_uv,raw_grad = c.resolve(clip,q,signs,uv)
                np.testing.assert_allclose(raw_uv,reference["uv"],atol=.0002)
                np.testing.assert_allclose(raw_grad,reference["gradient"],atol=.0002)

    def test_hero_sliver_conditioning(self):
        # Rounded independent inspection values, not used by the study itself.
        xy = np.array([[1147.69002474,554.17680041],[1149.45781613,551.13832426],
                       [1147.11408165,555.16203116]])
        w = np.array([55.48197323,55.56252412,55.59772175])
        uv = np.array([[.62728679,.80135727],[.63120675,.80739188],[.6318711,.79908741]])
        clip = np.column_stack(((xy-abs(c.HALF))/c.HALF*w[:,None],w-.1,w))
        result = c.hero_detail(1147,554,clip,np.eye(4),uv)
        raw,snap = result["unsnapped"],result["round256"]
        self.assertEqual(result["canonicalCenters"][1],[1146.5,554.5])
        self.assertAlmostEqual(raw["areaPixelsSquared"],.00415347,places=6)
        self.assertAlmostEqual(snap["areaPixelsSquared"],.0094604492,places=8)
        self.assertLess(abs(raw["reciprocalW"][1]),abs(snap["reciprocalW"][1])/8)
        self.assertGreater(abs(raw["gradientTexels"][0][0]),60000)
        self.assertLess(abs(snap["gradientTexels"][0][0]),4000)

    def test_guards_and_model_reductions(self):
        clip = np.array([[0,0,0,1],[.01,0,.1,1],[0,-.01,.1,1]],dtype="f")
        args = (1280,720,clip,np.eye(4,dtype="f"),np.eye(3,2),np.eye(3),"normal",.01)
        with self.assertRaisesRegex(ValueError,"Near-plane"):
            c.compare(*args)
        clip[0,2] = .1
        models = c.compare(*args)
        self.assertEqual(set(models),set(c.MODELS))
        self.assertFalse(models["round256"]["outside"])
        rows = [dict(models={k:dict(degenerate=True) for k in c.MODELS}),
                dict(models={k:dict(degenerate=False,relativeError=.08,outside=False) for k in c.MODELS})]
        result = c.summarize(rows)["round256"]
        self.assertEqual((result["degenerate"],result["withinTenPercent"],result["outside"]),(1,1,0))
        self.assertEqual(result["medianRelativeError"],.08)


if __name__ == "__main__":
    unittest.main()

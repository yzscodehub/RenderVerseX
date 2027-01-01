"""Independent controls for perspective interpolation on a 1/256-pixel raster grid."""
import copy
from pathlib import Path
import unittest

import numpy as np

import study


def solve(vertices, w, pixel):
    points = np.rint(np.array(vertices)*256)-np.array(pixel)*256
    lengths = np.array(w)
    det = lambda a,b: a[0]*b[1]-a[1]*b[0]
    u,v,z = points
    areas = np.array([det(v,z),det(z,u),det(u,v)])
    if np.any(lengths<=1.e-5) or abs(areas.sum())<.5:
        return None
    values = areas/lengths
    if abs(values.sum())<=1.e-7*np.abs(values).sum():
        return None
    return values/values.sum()


class TestGrid(unittest.TestCase):
    def test_independent_screen_inverse(self):
        points = np.array([[102.033,201.94],[104.098,203.87],[102.44,207.63]])
        w = [1.2,1.9,2.6]
        for p in ((102.5,203.5),(103.5,203.5),(101.5,202.5)):
            linear = np.linalg.solve(np.vstack((np.rint(points*256).T/256,np.ones(3))), [*p,1])
            weighted = linear/w
            np.testing.assert_allclose(solve(points,w,p),weighted/weighted.sum(),atol=1.e-12)
            flipped = points.copy()
            flipped[:,1] = 1440-flipped[:,1]
            np.testing.assert_allclose(solve(flipped,w,(p[0],1440-p[1])),solve(points,w,p),atol=1.e-12)

    def test_helper_extrapolates(self):
        result = solve([[0,0],[1,0],[0,1]],[1,1,1],(1.5,1.5))
        np.testing.assert_array_equal(result,[-2,1.5,1.5])

    def test_collapsed_grid_and_eye_crossing(self):
        self.assertIsNone(solve([[1,1],[1.001,1],[1,1.001]],[2,2,2],(1.5,1.5)))
        self.assertIsNone(solve([[1,1],[3,1],[1,2]],[2,0,2],(1.5,1.5)))

    def test_only_resolve_uses_grid(self):
        source = Path(__file__).with_name("ResolveShader.h").read_text(encoding="utf-8")
        self.assertIn("return round(mad(p.xy * rcp(p.w)",source)
        self.assertIn("const float3 values = area * rcp(clipW);",source)
        self.assertIn("return Weights(a,b,c,NativeNDC(position),weights);",source)
        self.assertNotIn("RasterSubpixels",source[:source.index("float2 RasterSubpixels(")])

    def test_reject_modified_controls(self):
        rows = [dict(view=v,mode=m,adapter="A",files={"view.bin":v+m},
                     audit=dict(sha256={k:"a"*64 for k in study.HASHES}))
                for v in study.VIEWS for m in study.MODES]
        study.reference_match(rows,copy.deepcopy(rows))
        for key in ("sourceNormalU","sourceGradients","visibility","originalDepth","sourceVelocityV"):
            changed = copy.deepcopy(rows)
            changed[2]["audit"]["sha256"][key] = "b"*64
            with self.assertRaises(ValueError):
                study.reference_match(rows,changed)
        with self.assertRaises(ValueError):
            study.reference_match(rows,rows[:7])


if __name__=="__main__":
    unittest.main()

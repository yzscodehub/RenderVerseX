"""CPU cross-checks of homogeneous visibility interpolation, without a graphics API."""
import math
from pathlib import Path
import re
import unittest

SOURCE = Path(__file__).with_name("ResolveShader.h").read_text(encoding="utf8")
UV = ((.15,.3),(.8,.1),(.4,.99))
CLIP = ((-.8,-.7,.2,1.), (1.2,-.9,1.1,2.), (.1,2.1,2.,3.))


def ndc(x, y, sign):
    return (2*x-2560)/2560, sign*(2*y-1440)/1440


def mix(values, weights):
    return tuple(sum(v*w for v,w in zip(axis,weights)) for axis in zip(*values))


def weights(clip, q):
    u,v,w = [(x-q[0]*t,y-q[1]*t) for x,y,_,t in clip]
    def area(a,b):
        return a[0]*b[1]-a[1]*b[0]
    a = (area(v,w),area(w,u),area(u,v))
    s = sum(a)
    if not math.isfinite(s) or abs(s) <= max(1.e-30,1.e-7*sum(map(abs,a))):
        raise ValueError("Degenerate projection")
    return tuple(x/s for x in a)


def perspective(clip, q):
    """Independent raster reference: affine screen coordinates then reciprocal w."""
    (ax,ay),(bx,by),(cx,cy) = [(x/t,y/t) for x,y,_,t in clip]
    det = (bx-ax)*(cy-ay)-(cx-ax)*(by-ay)
    b = ((q[0]-ax)*(cy-ay)-(q[1]-ay)*(cx-ax))/det
    c = ((bx-ax)*(q[1]-ay)-(by-ay)*(q[0]-ax))/det
    scaled = [x/p[3] for x,p in zip((1-b-c,b,c),clip)]
    return tuple(x/sum(scaled) for x in scaled)


def velocity(current, delta):
    old_w = current[3]-delta[3]
    if min(old_w,current[3]) <= 1.e-5:
        return 0.,0.
    return tuple((d-c*(delta[3]/current[3]))/old_w for c,d in zip(current[:2],delta[:2]))


def gradients(x, y, sign):
    def sample(i,j):
        return mix(UV,weights(CLIP,ndc(i+.5,j+.5,sign)))
    sx,sy = (1-2*(v&1) for v in (x,y))
    center = sample(x,y)
    return tuple((v-u)*step for step,partner in ((sx,sample(x+sx,y)),(sy,sample(x,y+sy)))
                 for u,v in zip(center,partner))


class ResolveTests(unittest.TestCase):
    def close(self, actual, expected):
        for a,b in zip(actual,expected,strict=True):
            self.assertAlmostEqual(a,b,places=11)

    def test_perspective_and_raw_normal(self):
        for q in ((0,0),(.4,-.25),(-.75,-.65),(.2,.1)):
            expected = perspective(CLIP,q)
            self.close(weights(CLIP,q),expected)
            self.close(mix(UV,weights(CLIP,q)),mix(UV,expected))
        raw = mix(((1,0,0),(0,1,0),(0,0,1)),weights(CLIP,(0,0)))
        self.assertLess(math.hypot(*raw),1)
        self.assertNotIn("normalize(",SOURCE)

    def test_near_plane_clipped_vertex_and_zero_w(self):
        # The sample survives clipping even when one original vertex cannot
        # be projected by division. Recover the known object-space weights.
        truth = (.2,.35,.45)
        for w in (0.,1.e-16,-.1,.1):
            clip = ((-.6,-.7,-.31,w),*CLIP[1:])
            x,y,z,t = mix(clip,truth)
            self.assertTrue(0 < z < t and abs(x)<t and abs(y)<t)
            self.close(weights(clip,(x/t,y/t)),truth)

    def test_degenerate_and_bad_projections(self):
        for clip in ((CLIP[0],)*3, ((0,0,0,1),(1,1,.1,1),(2,2,.2,1)),
                     ((math.inf,0,0,1),*CLIP[1:])):
            with self.assertRaises(ValueError):
                weights(clip,(.25,0))

    def test_velocity_static_motion_and_previous_behind(self):
        coeff = weights(CLIP,(.27,.18))
        current = mix(CLIP,coeff)
        self.assertEqual(velocity(current,(0,0,0,0)),(0.,0.))
        for dw in (-.25,.41):
            delta = mix(((.18,-.2,0,dw),(-.03,.15,0,dw),(.2,.5,0,dw)),coeff)
            previous = tuple(c-d for c,d in zip(current,delta))
            expected = [c/current[3]-p/previous[3] for c,p in zip(current[:2],previous[:2])]
            self.close(velocity(current,delta),expected)
        self.assertEqual(velocity(current,(1.,2.,3.,current[3]+1)),(0.,0.))

    def test_fine_quad_derivatives_all_parities_and_y_conventions(self):
        for sign in (-1,1):
            def reference(x,y):
                return mix(UV,perspective(CLIP,ndc(x+.5,y+.5,sign)))
            for left,top in ((1278,718),(1320,730),(0,0),(2558,1438)):
                for x in (left,left+1):
                    for y in (top,top+1):
                        # Same primitive's helper values, including extrapolation.
                        right_uv,left_uv = reference(left+1,y),reference(left,y)
                        bottom_uv,top_uv = reference(x,top+1),reference(x,top)
                        expected = (right_uv[0]-left_uv[0],right_uv[1]-left_uv[1],
                                    bottom_uv[0]-top_uv[0],bottom_uv[1]-top_uv[1])
                        self.close(gradients(x,y,sign),expected)
            self.close(ndc(.5,.5,sign),(-1+1/2560,sign*(-1+1/1440)))
            self.close(ndc(2559.5,1439.5,sign),(1-1/2560,sign*(1-1/1440)))

    def test_affine_analytic_quad_gradients(self):
        # U = x/2 + y, V = x - y/4 as functions of native NDC.
        plane = ((-1,-1,0,1),(3,-1,0,1),(-1,3,0,1))
        uv = [(x/2+y,x-y/4) for x,y,_,_ in plane]
        for sign in (-1,1):
            def sample(x,y):
                return mix(uv,weights(plane,ndc(x+.5,y+.5,sign)))
            p,right,bottom = sample(124,600),sample(125,600),sample(124,601)
            self.close([b-a for a,b in zip(p,right)],(1/2560,2/2560))
            self.close([b-a for a,b in zip(p,bottom)],(sign*2/1440,-sign*.5/1440))

    def test_shader_entries_layout_and_fail_closed_access(self):
        self.assertEqual(re.findall(r"register\((t\d+)\)",SOURCE),["t0","t1","t2","t3"])
        for name in ("VSReference","PSReference","VSVisibility","PSVisibility","VSFullScreen","PSResolve"):
            self.assertEqual(SOURCE.count(name+"("),1)
        self.assertEqual(SOURCE.count("vertexId / 3u + 1u"),2)
        self.assertIn("float4(ddx_fine(input.uv), ddy_fine(input.uv))",SOURCE)
        self.assertIn("if (vertex >= vertexCount) return false;",SOURCE)
        self.assertLess(SOURCE.index("vertex >= vertexCount"),SOURCE.index("vertex * 9u"))
        self.assertIn("RVX_VB_Y_SIGN * y",SOURCE)
        resolve = SOURCE[SOURCE.index("Attachments PSResolve("):]
        self.assertEqual(resolve.count("VisibilityIDs.Load("),1)
        self.assertNotIn("ddx",resolve)
        self.assertNotIn("ddy",resolve)
        self.assertIn("if (id == 0u) return (Attachments)0;",resolve)
        self.assertLess(resolve.index("id > indexCount / 3u"),resolve.index("(id - 1u) * 3u"))
        self.assertEqual(resolve.count("Fetch("),3)
        self.assertEqual(resolve.count("AtPixel("),3)
        self.assertIn("return Weights(a,b,c,NativeNDC(position),weights);",SOURCE)
        self.assertIn("previousW > 1.e-5 && currentClip.w > 1.e-5",SOURCE)
        self.assertIn("float4(velocity, uv.y, 1.0)",SOURCE)


if __name__ == "__main__":
    unittest.main()

"""Synthetic controls for fitting the six raster corner offsets within one uint32."""
from pathlib import Path
import unittest

import numpy as np

MASK = (1 << 22)-1
TRITS = (0,1,-1)
DELTAS = np.asarray([[TRITS[k%3],TRITS[k//3%3],TRITS[k//9]] for k in range(27)])


def unpack(value):
    ordinal,code = value & MASK,value >> 22
    if code>730 or (code and not ordinal):
        raise ValueError("Invalid triangle word")
    if code>=729:
        return ordinal,None
    return ordinal,np.stack((DELTAS[code%27],DELTAS[code//27]),axis=1)


def recover(screen,basis,which):
    scale = np.maximum(1.,np.abs(basis[:,1:]).sum(axis=1))
    target = np.array([0.,256.*(which==0),256.*(which==1)])
    errors = (basis @ (screen+DELTAS).T-target[:,None])/scale[:,None]
    costs = (errors**2).sum(axis=0)
    if not np.isfinite(costs).all():
        return 27
    if costs[0]<1.e-6:
        return 0
    best,second = np.argsort(costs)[:2]
    if costs[best]>.0025 or 4*costs[best]>=costs[second] or costs[second]<=costs[best]+1.e-10:
        return 27
    return int(best)


def linear_basis(q):
    inverse = np.linalg.inv(np.vstack((q.T,np.ones(3))))
    return (inverse@np.asarray([[0.,256.,0.],[0.,0.,256.],[1.,1.,1.]])).T


class ScreenGridChecks(unittest.TestCase):
    def test_full_layout(self):
        for x in range(27):
            for y in range(27):
                word = MASK|((x+y*27)<<22)
                self.assertLess(word,2**32)
                ordinal,pair = unpack(word)
                self.assertEqual(ordinal,MASK)
                self.assertEqual(pair[:,0].tolist(),DELTAS[x].tolist())
                self.assertEqual(pair[:,1].tolist(),DELTAS[y].tolist())

    def test_background_and_reserved_codes(self):
        self.assertEqual(unpack(0)[0],0)
        for bad in (1<<22,(731<<22)|1,0xffffffff):
            with self.assertRaises(ValueError):
                unpack(bad)
        self.assertEqual(unpack((730<<22)|11),(11,None))
        self.assertEqual(unpack((729<<22)|18),(18,None))

    def test_every_axis_on_nonuniform_triangles(self):
        for triangle in ([[-3.,1.],[14.,85.],[-5.,-63.]], [[-500.,-2.],[500.,-1.],[3.,12.]],
                         [[-51.,-498.],[572.,270.],[-417.,263.]]):
            q = np.array(triangle)
            basis = linear_basis(q)
            for axis in (0,1):
                for j,delta in enumerate(DELTAS):
                    self.assertEqual(recover(q[:,axis]-delta,basis,axis),j)

    def test_uncertain_is_not_force_fit(self):
        q = np.array([[-5.,0.],[12.,45.],[-9.,-80.]])
        basis = linear_basis(q)
        self.assertEqual(recover(q[:,0]+10,basis,0),27)
        self.assertEqual(recover(q[:,1],np.full((3,3),np.nan),1),27)

    def test_zero_axis_survives_subpixel_noise(self):
        q = np.array([[-500.,-2.],[500.,-1.],[3.,12.]])
        basis = linear_basis(q)
        basis[0] += [-.000002,.000002,0.]
        self.assertGreater(abs(basis[0]@q[:,0]),.001)
        self.assertEqual(recover(q[:,0],basis,0),0)
        self.assertEqual(recover(q[:,1]-DELTAS[3],basis,1),3)

    def test_derivatives_precede_divergence(self):
        body = Path(__file__).with_name("ResolveShader.h").read_text(encoding="utf-8")
        visibility = body[body.index("uint PSVisibility("):body.index("Attachments Invalid(")]
        self.assertIn("noperspective float2 basis",body)
        self.assertLess(visibility.index("ddy_fine"),visibility.index("if (!Layout"))
        self.assertNotIn("VisibilityIDs.Load",visibility)
        self.assertIn("input.id | ((x+27u*y)<<22u)",visibility)
        self.assertIn("const uint id = packed & 0x003fffffu",body)
        self.assertIn("code > 730u",body)


if __name__=="__main__":
    unittest.main()

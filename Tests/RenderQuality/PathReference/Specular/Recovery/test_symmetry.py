"""Affine invariants for incomplete footprints and coverage holes in cold GI."""
from pathlib import Path
import unittest

import numpy as np

import support


class SupportTests(unittest.TestCase):
    def setUp(self):
        n = 65
        y,x = np.mgrid[:n,:n]
        self.m = np.where(x > 31, 7, 11)
        self.data = np.ones((n,n,4))
        self.data[:,:,:3] = (2 + .015*x + .01*y)[...,None]
        self.normal = np.zeros((n,n,3))
        self.normal[:,:,2] = 1.
        self.z = np.full((n,n), .996)

    def model(self,paired=True,age=1):
        return support.model(self.data,self.m,self.z,self.normal,age,paired)

    def test_zero_first_moment_on_asymmetric_support(self):
        # Unequal and missing opposite taps have the same combined centroid.
        rng = np.random.default_rng(2617)
        a,b = support.symmetric(rng.random((521,12)),rng.random((521,12)))
        self.assertTrue((a>0).all())
        self.assertTrue(np.array_equal(a,b))
        self.assertEqual(support.symmetric(.1,0), (0.,0.))
        original = self.data[...,0]
        self.assertGreater(np.abs(self.model(False)-original).max(),.02)
        np.testing.assert_allclose(self.model(),original,rtol=0,atol=1e-12)

    def test_depth_normal_and_coverage_cuts(self):
        self.m[:] = 7
        self.z[20:40,40:45]=.968
        self.normal[:22,15:26,2]=-1
        self.data[10:28,22:35,3]=0
        for age in (1,4,9,16,17):
            np.testing.assert_allclose(self.model(True,age),self.data[...,0],rtol=0,atol=1e-12)

    def test_bright_neighbor_and_no_filter_at_steady_state(self):
        self.data[:,:32,:3] = 32.
        self.data[:,32:,:3] = 0.
        np.testing.assert_allclose(self.model(),self.data[...,0],rtol=0,atol=1e-12)
        self.data[32,40,:3]=5.
        self.assertLess(self.model()[32,40],1.)
        self.assertEqual(self.model(True,17)[32,40],5.)

    def test_current_program_uses_paired_acceptance(self):
        p = Path(__file__).resolve().parents[5]/"Source/Runtime/Render/Shaders/RayTracing/DiffuseGIRecovery.hlsli"
        text = "".join(p.read_text("utf-8-sig").split())
        for term in ("RVX_RecoveryTap(surface,offset,a)", "RVX_RecoveryTap(surface,-offset,b)",
                     "min(forward,backward)", "sum+=(a+b)*weight;", "total+=2.0*weight;"):
            self.assertEqual(text.count(term),1)


if __name__=="__main__":
    unittest.main()

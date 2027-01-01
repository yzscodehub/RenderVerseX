"""Independent failure controls for the sky/coat boundary, stored binary16 and actual glass draws."""
import unittest

import numpy as np
import sample_terms as s


class Boundary(unittest.TestCase):
    def setUp(self):
        self.order=["CoatFilterResolve","CoatReadback","SSRRouteReadback","SkyboxPass","GlassBefore",
                    "TransparentSortedAndAdditive","GlassAfter"]
        self.a=np.zeros((1,3,4),dtype="<f2")
        self.a[:,:,3]=1
        self.a[0,1,:3]=1
        self.mask=dict(active=np.array([[False,True,False]]),depth=np.array([[1.,.2,.3]],dtype="<f4"),
                       route=np.array([[0,.7,1]]),material=np.array([[0,76,7]],dtype="<u4"),output=self.a,
                       scene=self.a.copy(),raw=np.zeros_like(self.a),baseline=np.zeros_like(self.a),
                       weight=np.array([[0,.713,0]],dtype="<f4"))
        self.b=self.a.copy()
        self.b[0,0,:3]=7
    def apply(self,api="dx12"):
        return s.validate_surface(self.mask,self.b,api,0,self.order)
    def test_order_and_surface(self):
        self.assertEqual(self.apply()["skyPixels"],1)
        self.order.remove("SkyboxPass")
        with self.assertRaises(RuntimeError): self.apply()
    def test_unrelated_draw_or_opaque_difference(self):
        for pixel,component in ((0,3),(1,0),(2,2)):
            with self.subTest(pixel=pixel):
                self.b[0,pixel,component]+=1
                with self.assertRaises(RuntimeError): self.apply()
                self.b[0,pixel,component]-=1
    def test_storage_is_not_blindly_allowed_one_ulp(self):
        self.b[0,1,0]=np.nextafter(np.float16(1.),np.float16(0.))
        with self.assertRaises(RuntimeError): self.apply("vulkan")
        # The ideal result falls within one half spacing below one.
        self.mask["baseline"][0,1,0]=np.float16(.0001)
        self.assertEqual(self.apply("vulkan")["adjacentComponents"],1)
        with self.assertRaises(RuntimeError): self.apply("dx12")
    def test_raw_diagnostic_capture_evidence(self):
        # Independent synthetic color above unity fails if not explained by
        # exactly the same raw input, route and material baseline.
        self.mask["raw"][0,1,0]=np.float16(.012)
        with self.assertRaises(RuntimeError): self.apply("vulkan")


if __name__=="__main__":
    unittest.main()

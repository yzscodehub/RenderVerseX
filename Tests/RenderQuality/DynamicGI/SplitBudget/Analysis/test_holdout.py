import unittest

from holdout import heldout_endpoints,masks,score
import numpy as np


class EndpointTests(unittest.TestCase):
    def test_excluded_image_never_affects_target(self):
        controls = {key:np.full((2,3,3),v,dtype=np.uint8) for key,v in enumerate((255,1,2,4))}
        local = heldout_endpoints(controls,0)
        controls[0][:] = 0
        np.testing.assert_array_equal(local,heldout_endpoints(controls,0))
        self.assertTrue((local==7).all())
        with self.assertRaises(ValueError):
            heldout_endpoints(controls,4)
        with self.assertRaises(ValueError):
            heldout_endpoints(dict(list(controls.items())[1:]),1)

    def test_fractional_and_extreme_display_codes(self):
        data = np.array([[[0,0,0],[255,255,255]]],dtype=np.uint8)
        original = data.astype(np.int16)*3
        reference = np.array([[[0,0,25],[765,765,764]]],dtype=np.int16)
        roi,edge = masks(original,reference,8)
        self.assertEqual(roi.tolist(),[[True,False]])
        self.assertTrue(edge.all())
        result = score(data,reference,roi,edge)
        self.assertAlmostEqual(result["lightRegionBlue"],25/3)
        self.assertAlmostEqual(result["backgroundBlue"],1/3)
        self.assertAlmostEqual(result["blue"],13/3)
        with self.assertRaises(ValueError):
            masks(original,original,8)


if __name__=="__main__":
    unittest.main()

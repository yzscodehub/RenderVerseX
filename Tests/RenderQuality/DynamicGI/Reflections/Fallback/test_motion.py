import unittest

import motion
from motion import np
from test_measure import RetraceChecks as ReadbackControls


class MotionDeltaTests(unittest.TestCase):
    def test_radius_does_not_wrap(self):
        active = np.zeros((8,10),bool)
        active[0,9] = True
        near = motion.neighborhood(active)
        self.assertEqual(near.sum(),16)
        self.assertFalse(near[0,0] or near[7,9])

    def test_filter_influence_is_not_direct_shading(self):
        original = np.zeros((12,12,3),np.uint8)
        changed = original.copy()
        changed[0,0],changed[1,1],changed[4,4],changed[2,9] = 120,12,4,1
        mask = np.zeros((12,12),np.uint8)
        mask[0,0],mask[1,1],mask[4,4] = 2,3,4
        diff = motion.spatial_delta(original,changed,mask)
        self.assertEqual([diff[k] for k in ("changed","changedOverOne","changedInside","changedOutside",
                                             "fartherThanThree","maxFar")],[4,3,1,2,1,4])

    def test_reject_invalid_mask_and_unequal_frames(self):
        image = np.zeros((3,4,3),np.uint8)
        for shape,n in [((3,4),1),((3,4),5),((4,3),2)]:
            with self.assertRaises(ValueError):
                motion.spatial_delta(image,image,np.full(shape,n,np.uint8))


if __name__ == "__main__":
    unittest.main()

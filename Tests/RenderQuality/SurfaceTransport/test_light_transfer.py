import unittest

import numpy as np

import check_scene_lab as audit
import scene_lab as lab


class Transfer(unittest.TestCase):
    def setUp(self):
        self.values = {(arm,mode):{k:[55.0,55.0,55.0] for k in lab.RECEIVERS}
                       for arm in lab.VARIANTS for mode in lab.MODES}
        self.values["red","lit"]["mirror"] = [100.0,55.0,55.0]

    def supported(self):
        return audit.classify(self.values)["supported"]

    def test_visible_light_cannot_prove_a_secondary_path(self):
        self.assertTrue(self.supported())
        self.values["red","direct"]["mirror"] = [75.0,55.0,55.0]
        self.assertFalse(self.supported())

    def test_brightness_alone_is_not_the_prescribed_spectrum(self):
        self.values["red","lit"]["mirror"] = [145.0,145.0,145.0]
        self.assertFalse(self.supported())

    def test_actual_blocker_and_distinct_specular_are_required(self):
        self.values["blocked","lit"]["mirror"] = [74.0,55.0,55.0]
        self.assertFalse(self.supported())
        self.values["blocked","lit"]["mirror"] = [55.0,55.0,55.0]
        self.values["red","diffuse"]["mirror"] = [99.0,55.0,55.0]
        self.assertFalse(self.supported())

    def test_worst_display_delta_must_stay_fixed_in_space(self):
        image = np.zeros((1440,2560,3), dtype=np.uint8)
        x,y,w,h = lab.rect(lab.RECEIVERS["mirror"])
        image[y:y+h,x:x+w] = [110,10,30]
        self.assertEqual(audit.region_means(image),dict(mirror=[110,10,30],matte=[0,0,0]))
        with self.assertRaises(ValueError):
            audit.region_means(image[:720])


if __name__ == "__main__":
    unittest.main()

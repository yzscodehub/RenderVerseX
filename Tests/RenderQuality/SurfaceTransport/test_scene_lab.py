import copy
import tempfile
import unittest
from pathlib import Path

import scene_lab as case


class Layout(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.base = case.lab.HOME / "surface-fixture"
        cls.folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.folder.cleanup)
        cls.output = Path(cls.folder.name)
        cls.records = {}
        cls.models = {}
        for variant in case.VARIANTS:
            q = cls.output / variant
            cls.records[variant] = case.create(cls.base,variant,q)
            cls.models[variant] = case.lab.read(q/"source"/case.GLTF)

    def test_only_emissive_radiance_changes_between_dark_and_red(self):
        dark = copy.deepcopy(self.models["dark"])
        red = self.models["red"]
        self.assertEqual(len(dark["nodes"]),16)
        self.assertEqual(dark["materials"][14]["emissiveFactor"],[0,0,0])
        self.assertEqual(red["materials"][14]["emissiveFactor"],[1,0,0])
        dark["materials"][14]["emissiveFactor"] = [1,0,0]
        self.assertEqual(dark,red)
        name = "source/"+case.BIN
        self.assertEqual(self.records["dark"]["files"][name],self.records["red"]["files"][name])

    def test_blocker_changes_only_offscreen_geometry(self):
        red,blocked = self.models["red"],self.models["blocked"]
        self.assertEqual(red["materials"],blocked["materials"])
        self.assertEqual(red["meshes"],blocked["meshes"])
        def positions(scene,ordinal):
            index = scene["meshes"][ordinal]["primitives"][0]["attributes"]["POSITION"]
            return scene["accessors"][index]
        for i in range(15):
            self.assertEqual(positions(red,i),positions(blocked,i))
        for scene in (red,blocked):
            self.assertGreater(positions(scene,14)["min"][2],case.EYE)
            block = positions(scene,15)
            self.assertGreater(block["min"][0],1280 * (case.EYE - block["min"][2]) / case.FOCAL)
            point = case.ray_at(block["min"][2])
            self.assertEqual(block["min"][0] < point[0] < block["max"][0], scene is blocked)

    def test_fixed_measurement_regions_are_visible(self):
        for name, xy in case.RECEIVERS.items():
            x,y,w,h = case.rect(xy)
            self.assertGreater(x, 0)
            self.assertGreater(y, 0)
            self.assertLess(x+w,2560)
            self.assertLess(y+h,1440)
            self.assertEqual((w,h),(128,128))
            self.assertGreater(0.105 * case.FOCAL / case.EYE, 64)
            for doc in self.records.values():
                self.assertEqual(doc["regions"][name],[x,y,w,h])

    def test_no_overwrite_or_extra_variant(self):
        with self.assertRaises(FileExistsError):
            case.create(self.base,"dark",self.output/"dark")
        with self.assertRaises(ValueError):
            case.create(self.base,"unknown",self.output/"unknown")


if __name__ == "__main__":
    unittest.main()

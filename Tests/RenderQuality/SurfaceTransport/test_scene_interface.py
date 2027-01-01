import copy
import json
from pathlib import Path
import struct
import tempfile
import unittest

import numpy as np

import check_scene_interface as audit
import scene_interface as fixture


class InterfaceFixture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.parent = fixture.scene.lab.HOME/"surface-fixture"
        cls.arms = {key:fixture.build(cls.parent,key) for key in fixture.TAU}

    def test_exact_arms_only_transmission_changes(self):
        self.assertEqual(fixture.TAU,dict(opaque=0.0,trace=0.0001,half=0.5,clear=1.0))
        base, original, files, parent = fixture.fixture_inputs(self.parent)
        control, common = self.arms["opaque"]
        opaque = json.loads(common["source/"+fixture.GLTF])
        self.assertEqual(len(opaque["nodes"]),16)
        self.assertEqual(len(opaque["materials"]),16)
        self.assertEqual(opaque["materials"][:12],original["materials"])
        self.assertEqual(control["materials"][:12],base)
        self.assertEqual(control["parentSha256"],parent)
        self.assertTrue(common["source/"+fixture.BIN].startswith(files["source/"+fixture.BIN]))
        self.assertEqual(opaque["materials"][14]["pbrMetallicRoughness"]["baseColorFactor"],[0,0,0,1])
        self.assertEqual(opaque["materials"][14]["pbrMetallicRoughness"]["metallicFactor"],1)
        self.assertEqual(opaque["materials"][15]["pbrMetallicRoughness"]["baseColorFactor"],[1,1,1,1])
        self.assertEqual(opaque["materials"][15]["pbrMetallicRoughness"]["metallicFactor"],0)
        self.assertNotIn("extensions",opaque["materials"][15])
        for arm,(doc,source) in self.arms.items():
            model = json.loads(source["source/"+fixture.GLTF])
            self.assertEqual(common["source/"+fixture.BIN],source["source/"+fixture.BIN])
            self.assertEqual(source["transport.profile"],files["transport.profile"])
            self.assertEqual(doc["transmission"],fixture.TAU[arm])
            self.assertEqual(doc["regions"],dict(mirror=[2209,358,128,128],matte=[2209,937,128,128]))
            for material in model["materials"][12:]:
                self.assertEqual(material["emissiveFactor"],[0,0,0])
            if arm != "opaque":
                self.assertEqual(model["materials"][15].pop("extensions"),{
                    "KHR_materials_ior":{"ior":1.5},
                    "KHR_materials_transmission":{"transmissionFactor":fixture.TAU[arm]}})
            self.assertEqual(model,opaque)

    def test_serialized_triangles_cover_mirror_and_face_the_sun(self):
        doc, source = self.arms["trace"]
        model = json.loads(source["source/"+fixture.GLTF])
        binary = source["source/"+fixture.BIN]

        def attribute(i,name):
            index = model["meshes"][i]["primitives"][0]["attributes"][name]
            view = model["bufferViews"][model["accessors"][index]["bufferView"]]
            offset = view["byteOffset"]
            return np.array(list(struct.iter_unpack("<3f",binary[offset:offset+view["byteLength"]])))

        sun = np.array(doc["geometry"]["toSun"])
        np.testing.assert_allclose(sun,[0.271654,0.766044,0.582563],atol=1e-5)
        for i in (14,15):
            vertices = attribute(i,"POSITION")
            normal = attribute(i,"NORMAL")[0]
            origin, u, v = vertices[0], vertices[1]-vertices[0], vertices[3]-vertices[0]
            cross = np.cross(u,v)
            np.testing.assert_allclose(cross/np.linalg.norm(cross),normal,atol=1e-6)
            if i == 15:
                self.assertGreater(normal @ sun,0.25)
                self.assertGreater(vertices[:,0].min(),1280*(1.05-vertices[:,2].min())/fixture.scene.FOCAL)
            else:
                self.assertGreater(vertices[:,2].min(),1.05)
            for x in (2209,2337):
                for y in (358,486):
                    direction = np.array([(x-1280)/fixture.scene.FOCAL,(720-y)/fixture.scene.FOCAL,1.0])
                    self.assertLess(normal @ direction,0)
                    a,b,t = np.linalg.solve(np.column_stack((u,v,-direction)), np.array([0,0,-1.05])-origin)
                    self.assertTrue(0 < a < 1 and 0 < b < 1 and t > 1.05)

    def test_no_unknown_variant_or_overwrite(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)/"fixture"
            with self.assertRaises(ValueError):
                fixture.create(self.parent,"other",path)
            fixture.create(self.parent,"trace",path)
            with self.assertRaises(FileExistsError):
                fixture.create(self.parent,"half",path)


class ResponseLimits(unittest.TestCase):
    def test_predeclared_thresholds_and_failures(self):
        self.assertEqual(fixture.LIMITS,dict(minimumOpaqueY8=32.0,maximumTraceGap=5.0,
            minimumOpaqueClearGap=16.0,minimumHalfClearGap=8.0,minimumHalfFraction=0.25))
        values = dict(opaque=80,trace=75,half=20,clear=12)
        self.assertTrue(audit.classify(values)["supported"])
        for changes in (dict(trace=74.99),dict(trace=85.01),dict(opaque=31,trace=31),
                        dict(half=19,clear=0),dict(clear=13),dict(half=75,clear=65),
                        dict(trace=0,half=0,clear=0),dict(opaque=0,trace=0,half=0,clear=0)):
            with self.subTest(changes=changes):
                self.assertFalse(audit.classify(values | changes)["supported"])
        for wrong in (dict(),values | dict(clear=float("nan")),values | dict(trace=-1)):
            with self.assertRaises(ValueError):
                audit.classify(wrong)

    def test_independent_mirror_response_on_both_backends(self):
        levels = dict(opaque=80,trace=80,half=40,clear=0)
        source = {arm:dict(regions=dict(mirror=dict(y8=value),matte=dict(y8=80))) for arm,value in levels.items()}
        rows = {api:copy.deepcopy(source) for api in fixture.scene.APIS}
        rows["vulkan"]["trace"]["regions"]["mirror"]["y8"] = 0
        verdict = audit.compare(rows)
        self.assertTrue(verdict["dx12"]["supported"])
        self.assertFalse(verdict["vulkan"]["supported"])


if __name__ == "__main__":
    unittest.main()

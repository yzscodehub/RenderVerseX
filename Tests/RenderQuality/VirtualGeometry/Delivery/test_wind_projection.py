"""Pin wind marker, referenced indices, transforms and the fixed-step convention."""
from types import SimpleNamespace
import unittest

import numpy as np
import wind_projection as audit


class WindProjection(unittest.TestCase):
    def test_marker_must_reach_a_referenced_uv1(self):
        mesh = SimpleNamespace(positions=np.zeros((4,3),dtype="<f4"),indexStride=4,
                 attributes={"uv1":np.array([[-32768,0],[0,1],[-32767.99,.6],[-32768,1]],dtype="<f4")},
                 triangles=np.array([[0,1,2]],dtype="<u4"))
        with self.assertRaises(ValueError):
            audit.referenced(mesh)
        mesh.triangles[0,2] = 3
        positions,weights,affected = audit.referenced(mesh)
        self.assertEqual((len(positions),len(weights),affected),(1,1,1))
        for bad in (2,0):
            mesh.indexStride = bad
            with self.assertRaises(ValueError):
                audit.referenced(mesh)

    def test_fixed_clock_and_weight_squared(self):
        points = np.zeros((3,3),dtype="<f4")
        weights = np.array([0,.5,1],dtype="<f4")
        wind = [.46,0,.23]
        np.testing.assert_array_equal(audit.offset(points,weights,1,wind),np.zeros_like(points))
        next_tick = audit.offset(points,weights,2,wind)
        np.testing.assert_allclose(next_tick[1],next_tick[2]*.25,rtol=1.e-6)
        np.testing.assert_allclose(next_tick[2],np.sin(.03)*np.array([.46,0,.23])*.12,rtol=2.e-6)
        self.assertLessEqual(float(np.linalg.norm(audit.vector([1.,17.,2.]))),.12000002)
        for bad in ([1.,2.],[0.,float("nan"),1.],[True,0.,1.]):
            with self.assertRaises(ValueError):
                audit.vector(bad)

    def test_world_transform_and_out_of_frustum_are_distinct(self):
        point = np.array([[1.,0.,0.]])
        source = np.array([[0.,0.,.5,0.],[0.,2.,0.,0.],[-3.,0.,0.,4.],[0.,0.,0.,1.]])
        np.testing.assert_array_equal(audit.spatial(point,source),[[0,0,1]])
        source[3,0] = 3
        with self.assertRaises(ValueError):
            audit.spatial(point,source)
        xy,valid = audit.pixels(np.array([[1.,0.,1.],[0.,1.,.5],[0.,0.,-.001],[2.,1.,.5]]),np.eye(4))
        self.assertEqual(valid.tolist(),[True,True,False,False])
        self.assertEqual(xy[0,0],1280.)
        self.assertEqual(xy[1,1],720.)


class LaunchIdentity(unittest.TestCase):
    def test_partial_repetitions_cannot_supply_wind_observations(self):
        accepted = ("vg64a", "vg64r", "vg64s", "vg64t", "joint09", "joint09b", "joint09c")
        rejected = ("vg64u", "vg64v", "vg64t-extra", "joint09b-extra", "joint09c-extra", "joint09d")
        self.assertEqual(audit.MATRIX_PREFIXES, accepted)
        for prefix in (*accepted, *rejected):
            row = dict(schema="RVX.JointSceneLaunch.v1", scene=audit.NAME, prefix=prefix, backend="vulkan",
                       role="joint", runId=prefix + "-gorge-joint-vulkan")
            doc = dict(evidenceComplete=True, passed=True, errors=[], performanceQualification=False, data=row)
            if prefix in rejected:
                with self.assertRaises(ValueError):
                    audit.checked_launch(doc, prefix, "vulkan")
            else:
                self.assertIs(audit.checked_launch(doc, prefix, "vulkan"), row)

    def test_validate_envelope_and_inner_launch(self):
        name = "vg64s"
        row = dict(schema="RVX.JointSceneLaunch.v1",scene=audit.NAME,prefix=name,backend="dx12",
                   role="joint",runId="vg64s-gorge-joint-dx12")
        doc = dict(evidenceComplete=True,passed=True,errors=[],performanceQualification=False,data=row)
        self.assertIs(audit.checked_launch(doc,name,"dx12"),row)
        for bad in (dict(doc,passed=False),dict(doc,evidenceComplete=False),dict(doc,data=dict(row,role="pages")),
                    dict(doc,data=dict(row,prefix="joint09")),dict(doc,data=dict(row,backend="vulkan"))):
            with self.assertRaises(ValueError):
                audit.checked_launch(bad,name,"dx12")


if __name__=="__main__":
    unittest.main()

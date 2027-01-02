"""Identity, overlap, screen-space and attribute controls without a GPU."""
import unittest

import mapping as m
import numpy as np


class TestMapping(unittest.TestCase):
    def setUp(self):
        self.q = np.array([.25,.25])
        self.uv = np.array([[0.,0.],[1.,0.],[0.,1.]])
        world = np.column_stack((self.uv-.25+np.array([.5/1280,-.5/720]), np.full(3,.5)))
        self.instance = dict(ordinal=3,world=world,normals=np.tile([0.,0.,1.],(3,1)),
                             original=np.array([[0,1,2]]),budget=np.array([[0,1,2]]),
                             kept=np.array([0]),originalBase=125,budgetBase=90)
        self.a = m.Layer(self.instance,"original",self.uv,{})
        self.matrix = np.eye(4)
        self.images = dict(depth=np.array([[.5]],np.float32), material=np.array([[11]]),
                           uv=self.q.reshape(1,1,2),normal=np.array([[[0.,0.,1.,1.]]]))

    def match(self,other=None,q=None):
        b = m.Layer(self.instance if other is None else other,"budget",self.uv,{})
        s = self.a,self.a.hits(self.q,{}),0
        t = b,b.hits(self.q if q is None else q,{}),0
        return m.remap(s,t,[self.matrix]*2,"dx12")

    def test_slots_are_not_identity(self):
        row = self.match()
        self.assertEqual(row["reason"],"candidate")
        self.assertFalse(row["samePacked"])
        self.assertTrue(row["sameSourceFace"])
        self.assertEqual(row["jacobian"],1.)

    def test_refuse_foreign_instance(self):
        self.assertEqual(self.match(dict(self.instance,ordinal=4))["reason"],"differentInstance")

    def test_reverse_center_must_stay_in_chart(self):
        b = m.Layer(self.instance,"budget",self.uv*1.00015,{})
        x = self.a,self.a.hits(np.array([.499949,.499949]),{}),0
        y = b,b.hits(np.array([.500024,.500024]),{}),0
        row = m.remap(x,y,[self.matrix]*2,"dx12")
        self.assertEqual(row["firstCenter"],"candidate")
        self.assertEqual(row["reason"],"reverse_nonreciprocal")

    def test_large_reprojection(self):
        other = dict(self.instance,world=self.instance["world"]+[.01,0.,0.])
        self.assertEqual(self.match(other)["reason"],"projectedShift")

    def test_surface_and_texture_guards(self):
        self.assertEqual(self.match(q=self.q+.01)["reason"],"textureShift")
        other = dict(self.instance,normals=-self.instance["normals"])
        self.assertEqual(self.match(other)["reason"],"normal")
        other = dict(self.instance,world=self.instance["world"]*np.array([3.,1.,1.]))
        self.assertEqual(self.match(other)["reason"],"areaScale")

    def test_unique_visible_match(self):
        camera = self.matrix.copy()
        camera[0,3],camera[1,3] = -1.,1.
        self.assertIsNotNone(m.identify([self.a],self.images,0,0,camera,"dx12"))
        self.assertIsNone(m.identify([self.a,self.a],self.images,0,0,camera,"dx12"))
        self.assertIsNone(m.identify([self.a],self.images,0,0,camera,"vulkan"))
        self.images["depth"][0,0] = .7
        self.assertIsNone(m.identify([self.a],self.images,0,0,camera,"dx12"))

    def test_depth_and_w_rejection(self):
        q = np.array([[0.,0.,1.],[1.,1.,-1.],[0.,0.,1.1]])
        _,valid = m.project(q,self.matrix,"dx12")
        self.assertEqual(valid.tolist(),[True,False,False])
        self.matrix[3,3] = 0.
        self.assertFalse(m.project(q,self.matrix,"vulkan")[1].any())

    def test_conservation(self):
        rows = [self.match(),dict(reason="unconfirmedSource"),self.match(q=self.q+.01)]
        x = m.summary(rows)
        self.assertEqual((x["pixels"],x["sameInstance"],x["reciprocal"],x["candidates"]),(3,2,2,1))


if __name__=="__main__":
    unittest.main()

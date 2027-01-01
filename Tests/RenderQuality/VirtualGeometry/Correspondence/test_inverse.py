"""Synthetic preimage, ambiguity and area controls. No scene assets required."""
import unittest

import numpy as np

from inverse import BLOCK, MAX_FACES, MAX_VERTICES, UVIndex, area_ratio, mutual


UV = np.array([[0.,0.],[1.,0.],[0.,1.],[1.,1.]])
XYZ = np.column_stack((UV[:3],np.zeros(3)))


class UVTests(unittest.TestCase):
    def check_query(self, index, uv, faces, q, expected):
        ids,weights = index.query(q)
        self.assertEqual(ids.dtype,np.dtype(np.int64))
        self.assertEqual(weights.dtype,np.dtype(np.float64))
        self.assertEqual(weights.shape,(len(expected),3))
        self.assertEqual(ids.tolist(),expected)
        if len(ids):
            self.assertTrue((weights >= 0).all())
            np.testing.assert_allclose(weights.sum(axis=1),1.)
            recovered = np.einsum("ij,ijk->ik",weights,uv[faces[ids]])
            np.testing.assert_allclose(recovered,np.broadcast_to(q,recovered.shape),atol=1.e-12)

    def test_overlap_mirror_shared_edges_and_repeated_rows(self):
        faces = np.array([[0,1,2],[2,1,0],[1,3,2],[0,1,2]],dtype=np.uint32)
        index = UVIndex(UV,faces)
        self.check_query(index,UV,faces,(.1,.2),[0,1,3])
        self.check_query(index,UV,faces,(.5,.5),[0,1,2,3])
        self.check_query(index,UV,faces,(0,1),[0,1,2,3])
        self.check_query(index,UV,faces,(1,1),[2])
        ids,w = index.query((.1,.2))
        np.testing.assert_allclose(w[0],w[1,::-1])
        self.assertIsNone(mutual(w @ XYZ, np.array([[.1,.2,0.]]),0))

    def test_continuous_uv_and_index_snapshot(self):
        uv,faces = UV+[-3.,2.],np.array([[0,1,2]])
        index = UVIndex(uv,faces)
        self.check_query(index,uv,faces,(.1,.2),[])
        self.check_query(index,uv,faces,(-2.9,2.2),[0])
        uv.fill(0)
        faces.fill(0)
        self.assertEqual(index.query((-2.9,2.2))[0].tolist(),[0])
        for q in ((np.nan,0),(0,np.inf),(1.e300,0),(-2.1,2.8)):
            self.check_query(index,uv,faces,q,[])

    def test_degenerate_and_empty(self):
        flat = UV.copy()
        flat[2] = [.5,1.e-15]
        faces = np.array([[0,1,2],[0,0,0],[0,1,3]])
        self.check_query(UVIndex(flat,faces),flat,faces,(.5,0),[2])
        for f in (faces[:2],faces[:0]):
            self.check_query(UVIndex(flat,f),flat,f,(.5,0),[])

    def test_invalid_layout_extreme_bounds_and_caps(self):
        for faces in ([[0,-1,1]],[[0,1,4]],[[0,1.,2]],[[0,1]],np.array([[0,1,2**64-1]],dtype=np.uint64),
                      np.broadcast_to([0,1,2],(MAX_FACES+1,3))):
            with self.assertRaises(ValueError):
                UVIndex(UV,faces)
        for uv in (UV[:,0],np.full_like(UV,np.inf),np.full_like(UV,np.nan),UV*1.e300,
                   np.broadcast_to([0.,1.],(MAX_VERTICES+1,2))):
            with self.assertRaises(ValueError):
                UVIndex(uv,[[0,1,2]])

    def test_chunked_worst_case_does_not_truncate_candidates(self):
        faces = np.tile([0,1,2],(BLOCK+17,1))
        index = UVIndex(UV,faces)
        self.assertLessEqual(sum(len(rows) for _,_,rows in index._levels),4*len(faces))
        ids,weights = index.query((.25,.25))
        np.testing.assert_array_equal(ids,np.arange(len(faces)))
        np.testing.assert_allclose(weights,np.tile([.5,.25,.25],(len(faces),1)))

    def test_against_independent_exhaustive_linear_solves(self):
        rng = np.random.default_rng(291)
        origins = rng.uniform(-4,4,(400,1,2))
        triangles = origins + rng.normal(size=(400,3,2))*np.geomspace(.0001,4.,400)[:,None,None]
        uv = triangles.reshape(-1,2)
        faces = np.arange(len(uv)).reshape(-1,3)
        index = UVIndex(uv,faces)
        self.assertGreater(len(index._levels),1)
        matrices = np.concatenate((triangles.transpose(0,2,1),np.ones((len(faces),1,3))),axis=1)
        inverse = np.linalg.inv(matrices)
        for q in np.vstack((triangles[::9].mean(axis=1),rng.uniform(-5,5,(30,2)))):
            w = inverse @ np.r_[q,1.]
            expected = np.flatnonzero((w >= -1.e-10).all(axis=1))
            ids,actual = index.query(q)
            np.testing.assert_array_equal(ids,expected)
            np.testing.assert_allclose(actual,w[ids],atol=1.e-9)


class MatchTests(unittest.TestCase):
    def test_reciprocal_and_array_order(self):
        a = np.array([[0.,0.,0.],[3.,0.,0.],[8.,0.,0.]])
        b = np.array([[8.,1.,0.],[1.,0.,0.]])
        self.assertEqual(mutual(a,b,0),1)
        self.assertEqual(mutual(a,b[::-1],np.int64(0)),0)
        self.assertEqual(mutual(a[::-1],b,0),0)
        self.assertIsNone(mutual(a,b,1))  # row 1 chooses b[1], which prefers row 0

    def test_duplicate_and_near_ties_in_both_directions(self):
        a = np.zeros((1,3))
        for delta in (0.,1.e-14):
            b = np.array([[1.,0.,0.],[-1.-delta,0.,0.]])
            for choices in (b,b[::-1],b[[0,0]]):
                self.assertIsNone(mutual(a,choices,0))
                self.assertIsNone(mutual(choices,a,0))
        for i in (-1,1,True,0.5):
            self.assertIsNone(mutual(a,a,i))
        for bad in (a[:0],np.full((1,3),np.nan),np.full((1,3),1.e300),a[:,:2]):
            self.assertIsNone(mutual(a,bad,0))
            self.assertIsNone(mutual(bad,a,0))

    def test_area_density_orientation_and_reversal(self):
        src = XYZ + [1.,-2.,5.]
        target = np.array([[0.,0.,0.],[0.,2.,0.],[0.,0.,3.]])
        target_uv = UV[:3,::-1]*2
        self.assertAlmostEqual(area_ratio(src,UV[:3],target,target_uv),1.5)
        self.assertAlmostEqual(area_ratio(target,target_uv,src,UV[:3]),2/3)
        self.assertAlmostEqual(area_ratio(src,UV[:3],target[::-1],target_uv[::-1]),1.5)

    def test_bad_area_on_either_surface(self):
        args = [XYZ,UV[:3],XYZ,UV[:3]]
        for i,value in enumerate(args):
            thin = value.copy()
            thin[2] = value[1]*.5+value[2]*1.e-15
            for bad in (thin,value*1.e-12,value*1.e300,value[:2],np.full_like(value,np.inf),
                        np.full_like(value,np.nan),value[[0,0,1]]):
                with self.subTest(i=i):
                    self.assertIsNone(area_ratio(*args[:i],bad,*args[i+1:]))


if __name__ == "__main__":
    unittest.main()

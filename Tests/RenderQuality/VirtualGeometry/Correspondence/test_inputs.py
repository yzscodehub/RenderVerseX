"""Small in-memory checks for distant Gorge surface correspondence inputs."""
import unittest

import numpy as np

import inputs as source


def stream():
    text = "RVX_MESH_211_BEGIN\nmesh.211.vertexCount=2\nmesh.211.attributeCount=2\n"
    for i,(name,width) in enumerate((("normal",3),("uv",2))):
        for k,v in (("name",name),("type","Float"),("components",width),("normalized",0),("byteSize",width*8)):
            text += f"mesh.211.attribute.{i}.{k}={v}\n"
    return (text.encode()+b"RVX_MESH_211_INDEX_DATA_BEGIN\n"
            +b"RVX_MESH_211_ATTRIBUTE_0_DATA_BEGIN name=normal\n"
            +np.array([[1,0,0],[0,1,0]],dtype="<f4").tobytes()
            +b"\nRVX_MESH_211_ATTRIBUTE_1_DATA_BEGIN name=uv\n"
            +np.array([[-1,2],[.5,4]],dtype="<f4").tobytes())


class InputTests(unittest.TestCase):
    def test_attributes(self):
        uv,n = source.attributes(stream(),2)
        self.assertEqual(uv.dtype,np.float64)
        self.assertEqual(n.dtype,np.float64)
        np.testing.assert_array_equal(uv,[[-1,2],[.5,4]])
        np.testing.assert_array_equal(n,[[1,0,0],[0,1,0]])
        for before,after in ((b"normalized=0",b"normalized=1"),(b"components=3",b"components=2"),
                             (b"type=Float",b"type=UInt"),(b"name=uv",b"name=uv0"),
                             (b"byteSize=16",b"byteSize=12")):
            with self.subTest(before=before),self.assertRaises(ValueError):
                source.attributes(stream().replace(before,after),2)
        with self.assertRaises(ValueError):
            source.attributes(stream()[:-4]+np.array([np.nan],"<f4").tobytes(),2)

    def test_inverse_transpose(self):
        normals = np.array([[2,3,4],[-1,.5,0]],float)
        matrix = np.array([[0,0,-3,100],[0,2,.1,-8],[1,.2,0,45],[0,0,0,1]],float)
        observed = source.transform_normals(normals,matrix)
        expected = normals @ np.linalg.inv(matrix[:3,:3])
        expected /= np.linalg.norm(expected,axis=1)[:,None]
        np.testing.assert_allclose(observed,expected,atol=1.e-6)
        with self.assertRaises(ValueError):
            source.transform_normals(normals,np.zeros((4,4)))
        with self.assertRaises(ValueError):
            source.transform_normals(np.zeros((1,3)),matrix)

    def test_preserve_source_order(self):
        original = np.array([[0,1,2],[2,3,4],[0,2,3],[3,1,4]])
        region = source.rock_cut.Group(np.array([3,0,2]),coarse=np.array([[3,0,4],[0,2,3]]),
                                       coarse_pairs=np.array([[0,1]]))
        static = source.rock_cut.Group(np.array([1]))
        budget,kept = source.contract(original,[region,static],["coarse","original"],5)
        np.testing.assert_array_equal(kept,[1,2,3])
        np.testing.assert_array_equal(budget,[[2,3,4],[0,2,3],[3,0,4]])
        np.testing.assert_array_equal(original[3],[3,1,4])
        for bad in ([1,1],[2],[4],[-1]):
            with self.subTest(bad=bad),self.assertRaises(ValueError):
                source.contract(original,[region,source.rock_cut.Group(np.array(bad))],["coarse","original"],5)
        region.coarse[0,0] = 0
        with self.assertRaisesRegex(ValueError,"survivors"):
            source.contract(original,[region,static],["coarse","original"],5)

    def test_attachment_consistency(self):
        receipt = dict(supportedPixels=2,surface=dict(materials={"11":1,"12":1}))
        arrays = dict(depth=np.array([[.5,1.,.4]]),material=np.array([[11,0,12]]),
                      uv=np.zeros((1,3,2)),normal=np.ones((1,3,4)),velocity=np.zeros((1,3,2)))
        source.validate_buffers(arrays,receipt)
        for k,v in (("depth",np.array([[.5,.6,.4]])),("material",np.array([[11,0,11]])),
                    ("normal",np.zeros((1,3,4))),("uv",np.full((1,3,2),np.inf))):
            with self.subTest(k=k),self.assertRaises(ValueError):
                source.validate_buffers(dict(arrays,**{k:v}),receipt)


if __name__=="__main__":
    unittest.main()

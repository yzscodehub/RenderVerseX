"""Small synthetic address and receipt failures. No native execution or output files."""
import struct
import unittest
from unittest.mock import patch

import pack as lab


def mesh(stride, tangent, wind):
    # Signed zero is intentionally different from numeric equality.
    streams = dict(index=struct.pack("<3"+("I" if stride == 4 else "H"),2,0,1),
                   uv=struct.pack("<6f",-0.,1.,2.,3.,4.,5.),normal=bytes(range(36)))
    if tangent:
        streams["tangent"] = bytes(range(48))
    if wind:
        streams["uv1"] = struct.pack("<2f",-32768.,.75)*3
    return lab.Mesh(3,stride,streams,wind,wind)


class AddressProof(unittest.TestCase):
    def setUp(self):
        self.meshes = {7:mesh(2,False,False),3:mesh(4,True,True),8:mesh(2,True,False)}
        self.rows,self.buffers = lab.pack(self.meshes)

    def verify(self):
        lab.verify(self.meshes,self.rows,self.buffers)

    def test_mixed_width_and_tangent_hole(self):
        self.verify()
        self.assertEqual([r["indexElementOffset"] for r in self.rows.values()],[0,2,10])
        self.assertEqual([r["baseVertex"] for r in self.rows.values()],[0,3,6])
        self.assertEqual(self.buffers["index"][6:8],bytes(2))
        self.assertEqual(len(self.buffers["index"]),28)
        self.assertFalse(self.rows[7]["tangent"])
        self.assertEqual(self.rows[7]["tableIndices"]["tangent"],0xffffffff)
        self.assertEqual(self.buffers["tangent"][:48],bytes(48))
        report = lab.summarize(self.meshes)
        self.assertEqual(report["paddingBytes"],52)
        self.assertEqual(report["optionalUV1Bytes"],24)
        self.assertEqual(report["combinedBytes"],2*report["originalBytes"]+52)

    def test_metadata(self):
        for field,value in dict(indexElementOffset=1,baseVertex=2,indexStride=2,indexCount=6,
                                tangent=False,masked=False,wind=False,uv1Offset=4,vertices=2).items():
            with self.subTest(field=field),patch.dict(self.rows[3],{field:value}):
                self.assertRaises(ValueError,self.verify)
        with patch.dict(self.rows[7]["tableIndices"],tangent=0):
            self.assertRaises(ValueError,self.verify)
        del self.rows[7]["baseVertex"]
        self.assertRaises(ValueError,self.verify)
        del self.rows[7]
        self.assertRaises(ValueError,self.verify)

    def test_corrupt_packed_words_padding_wind_and_signed_zero(self):
        for stream,offset in (("index",2),("index",6),("index",12),("index",24),
                              ("uv",3),("normal",37),("tangent",1),("tangent",50),("uv1",6)):
            with self.subTest(stream=stream,offset=offset):
                self.buffers[stream][offset] ^= 128
                self.assertRaises(ValueError,self.verify)
                self.buffers[stream][offset] ^= 128
        self.buffers["index"].pop()
        self.assertRaises(ValueError,self.verify)

    def test_corrupt_source_even_when_copy_matches(self):
        for name,value in (("index",struct.pack("<3H",0,1,3)),("index",b"\0"*4),
                           ("uv",bytes(16)),("uv1",struct.pack("<2f",-32768.,1.)*3)):
            with self.subTest(name=name),patch.dict(self.meshes[7].streams,{name:value}):
                self.rows,self.buffers = lab.pack(self.meshes)
                self.assertRaises(ValueError,self.verify)
        del self.meshes[7].streams["normal"]
        self.assertRaises(ValueError,lab.pack,self.meshes)

    def test_bound(self):
        with patch.object(lab,"LIMIT",64):
            self.assertRaises(ValueError,lab.pack,self.meshes)

    def test_inventory_drift(self):
        summary = dict(lab.summarize(self.meshes),instances=4,maskedInstances=1)
        obs = [dict(tick=t,enumeratedInputsAccounted=True,metadataChecksPassed=True,objects=4,
                    represented=4,instances=4,blas=3,masked=1,
                    streams={k:dict(v,matches=1) for k,v in summary["streams"].items()})
               for t in (22,23,24)]
        lab.compare(summary,obs)
        self.assertRaises(ValueError,lab.compare,summary,obs[:2])
        with patch.dict(obs[1],instances=3):
            self.assertRaises(ValueError,lab.compare,summary,obs)
        obs[2]["streams"]["uv"]["bytes"] += 8
        self.assertRaises(ValueError,lab.compare,summary,obs)

    def test_identity_and_no_overwrite(self):
        with patch.object(lab,"REPORT_SHA","0"*64),patch.object(lab,"digest",return_value="1"*64):
            self.assertRaises(ValueError,lab.analyze)
        with patch.object(lab,"HOME",lab.HERE),patch.object(lab.Path,"cwd",return_value=lab.ROOT), \
             patch.object(lab.Path,"mkdir",side_effect=FileExistsError) as mkdir:
            self.assertRaises(ValueError,lab.main,"../escape")
            mkdir.assert_not_called()
            self.assertRaises(FileExistsError,lab.main,"already-exists")
            mkdir.assert_called_once_with()


if __name__ == "__main__":
    unittest.main()

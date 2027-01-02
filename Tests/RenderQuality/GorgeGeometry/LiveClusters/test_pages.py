"""In-memory V2 audits including authenticated but incorrect records."""
from hashlib import sha256
import struct
import unittest

import numpy as np

import audit_pages as audit


SOURCE = sha256(b"small LOD0 archive").hexdigest()


def seal(data):
    directory, = struct.unpack_from("<Q",data,40)
    data[88:120] = bytes(32)
    data[88:120] = sha256(data[:directory]).digest()


def seal_payload(data, page):
    record = 128+page*80
    offset,size = struct.unpack_from("<QI",data,record+32)
    data[record+48:record+80] = sha256(data[offset:offset+size]).digest()
    seal(data)


def fixture(sizes=(4097,2),limit=128):
    meshes,descriptors,blocks = [],[],[]
    clusters,ordinals = bytearray(),bytearray()
    first = 0
    for i,n in enumerate(sizes):
        positions = np.array([[0,0,0],[1,0,0],[0,1,0],[0,0,i+1]],dtype="<f4")
        indices = np.tile(np.array([[0,1,2],[1,2,3]],dtype="<u4"),((n+1)//2,1))[:n]
        mesh = audit.gorge.geo.Mesh(i,f"test{i}",9+i,positions,indices,"UInt32")
        meshes.append(mesh)
        order = np.arange(n,dtype="<u4")[::-1]
        ordinals.extend(order.tobytes())
        # Group complete reference clusters into pages by collecting records
        # until adding the next cluster would exceed the payload ceiling.
        for start in range(0,n,limit):
            ids = order[start:start+limit]
            points = positions[indices[ids]].reshape(-1,3)
            payload = np.column_stack((ids,indices[ids])).astype("<u4").tobytes()
            if start == 0 or len(blocks[-1])+len(payload)>65536:
                blocks.append(bytearray())
                descriptors.append([i,0,9+i,len(clusters)//44,0,4,0,n])
            blocks[-1].extend(payload)
            descriptors[-1][4] += 1
            clusters.extend(struct.pack("<5I6f",i,0,9+i,first,len(ids),*points.min(0),*points.max(0)))
            first += len(ids)
    count = len(clusters)//44
    v1 = bytearray(struct.pack("<8s6I32s",b"RVXVGEO\0",1,0,limit,count,first,0,bytes.fromhex(SOURCE)))
    v1.extend(clusters)
    v1.extend(ordinals)
    v1.extend(sha256(v1).digest())
    directory = 128+80*len(blocks)+len(clusters)
    data = bytearray(struct.pack("<8s8I2Q32s40x",b"RVXVGPG2",2,128,65536,limit,len(blocks),count,first,
                                 len(meshes),directory,directory+16*first,bytes.fromhex(SOURCE)))
    offset = directory
    for desc,block in zip(descriptors,blocks,strict=True):
        data.extend(struct.pack("<8IQ2I32s",*desc,offset,len(block),len(block)//16,sha256(block).digest()))
        offset += len(block)
    data.extend(clusters)
    seal(data)
    for block in blocks:
        data.extend(block)
    return data,v1,meshes,SOURCE,limit


class PageTests(unittest.TestCase):
    def test_page_boundaries(self):
        for limit in (64,128):
            for triangles,pages in ((4095,1),(4096,1),(4097,2),(8193,3)):
                with self.subTest(triangles=triangles,limit=limit):
                    args = fixture((triangles,),limit)
                    result = audit.inspect(*args)
                    self.assertEqual(result["pageCount"],pages)
                    self.assertEqual(result["triangleCount"],triangles)
                    self.assertEqual(result["archiveBytes"],len(args[0]))
                    self.assertEqual(result["fullPages"],triangles//4096)

    def test_mesh_local_numbering(self):
        result = audit.inspect(*fixture())
        self.assertEqual(result["pageTriangleHistogram"],{4096:1,1:1,2:1})
        self.assertEqual(result["meshCount"],2)
        self.assertEqual(result["clusterCount"],34)

    def test_wrong_header_and_extent(self):
        args = fixture()
        for offset in (0,8,12,16,20,24,28,32,36,40,48,56,88,119,120,127):
            blob = args[0].copy()
            blob[offset] ^= 1
            with self.subTest(offset=offset),self.assertRaises(ValueError):
                audit.inspect(blob,*args[1:])
        for truncated in (args[0][:-1],args[0]+b"\0",b""):
            with self.assertRaises(ValueError):
                audit.inspect(truncated,*args[1:])

    def test_resealed_descriptors(self):
        args = fixture()
        for offset in (0,4,8,12,16,20,24,28,32,40,44):
            blob = args[0].copy()
            blob[128+80+offset] ^= 1
            seal(blob)
            with self.subTest(offset=offset),self.assertRaisesRegex(ValueError,"descriptor"):
                audit.inspect(blob,*args[1:])
        blob = args[0].copy()
        blob[128:208],blob[208:288] = blob[208:288],blob[128:208]
        seal(blob)
        with self.assertRaisesRegex(ValueError,"descriptor"):
            audit.inspect(blob,*args[1:])

    def test_changed_page_payload(self):
        args = fixture()
        start, = struct.unpack_from("<Q",args[0],40)
        for offset,reason in ((0,"source order"),(4,"indices"),(8,"indices"),(12,"indices")):
            blob = args[0].copy()
            blob[start+offset] ^= 1
            with self.assertRaisesRegex(ValueError,"digest"):
                audit.inspect(blob,*args[1:])
            seal_payload(blob,0)
            with self.assertRaisesRegex(ValueError,reason):
                audit.inspect(blob,*args[1:])

    def test_duplicate_even_with_updated_v1(self):
        data,v1,*rest = fixture((2,))
        v1[-40:-36] = v1[-36:-32]
        v1[-32:] = sha256(v1[:-32]).digest()
        data[-32:-16] = data[-16:]
        seal_payload(data,0)
        with self.assertRaisesRegex(ValueError,"duplicated"):
            audit.inspect(data,v1,*rest)

    def test_bounds_against_source(self):
        data,v1,*rest = fixture((3,))
        struct.pack_into("<f",data,128+80+20,-9.)
        seal(data)
        with self.assertRaisesRegex(ValueError,"cluster table"):
            audit.inspect(data,v1,*rest)
        struct.pack_into("<f",v1,64+20,-9.)
        v1[-32:] = sha256(v1[:-32]).digest()
        with self.assertRaisesRegex(ValueError,"bounds"):
            audit.inspect(data,v1,*rest)


if __name__ == "__main__":
    unittest.main()

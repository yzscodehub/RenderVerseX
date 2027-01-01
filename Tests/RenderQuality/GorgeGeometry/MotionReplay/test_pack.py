"""Small in-memory controls, independent of the cooked package and graphics APIs."""
from dataclasses import replace
from io import BytesIO
import json
import struct
import sys
import unittest

import pack
import numpy as np

sys.path.insert(0, str(pack.HERE.parent/"ClusterReplay"))
import make_plan


class MemoryFile:
    def __init__(self, data):
        self.data = data

    def read_bytes(self):
        return self.data

    def open(self, mode):
        assert mode == "rb"
        return BytesIO(self.data)


class MemoryDirectory(dict):
    def __truediv__(self, name):
        return MemoryFile(self[name])


class PackTests(unittest.TestCase):
    def setUp(self):
        worlds = {node: np.eye(4, dtype="<f4") for node in (66, 68)}
        worlds[68][0, 3] = 10
        triangles = np.arange(3*128*3, dtype="<u4").reshape(-1, 3)
        leaves = np.arange(3*128, dtype="<u4").reshape(128, 3).T
        boxes = np.array([[x, 0, .4, x+.1, .1, .5] for x in (0, 2, 4)], dtype="<f4")
        cameras = np.repeat(np.eye(4, dtype="<f4")[None], pack.TICKS, axis=0)
        cameras[7, 0, 3] = -2
        self.src = pack.Source(triangles, leaves, boxes, worlds, cameras, {"source": "fixture"})
        self.selected = pack.selection(self.src, 0)

    def test_all_ticks_union_whole_node_priority_and_retained_order(self):
        self.assertEqual(self.selected[66].tolist(), [False, False, True])
        self.assertEqual(self.selected[68].tolist(), [False, True, True])
        self.assertEqual(list(pack.selection(self.src, 0, cap=4+60+48+1536)), [68])
        self.assertEqual(pack.selection(self.src, 0, cap=4+60+48+1535), {})
        data, sha, ranges = pack.encode_page(self.src, self.selected)
        self.assertEqual(pack.audit_page(data, self.src, pack.selection(self.src, 0, audit=True)), (sha, ranges))
        self.assertEqual([r["firstIndex"] for r in ranges], [0, 768])
        self.assertEqual([r["indexCount"] for r in ranges], [768, 384])

    def test_support_agrees_with_independent_eight_corners(self):
        rng = np.random.default_rng(11)
        lo = rng.uniform(-5, 5, (80, 3))
        boxes = np.column_stack((lo, lo+rng.uniform(.1, 2, (80, 3))))
        cameras = rng.normal(size=(4, 4, 4))
        world = self.src.worlds[66]
        expected = np.logical_and.reduce([make_plan.outside(boxes, c.T, world) for c in cameras])
        self.assertTrue(expected.any() and not expected.all())
        for audit in (False, True):
            np.testing.assert_array_equal(pack.omitted(boxes, cameras, world, audit=audit), expected)

    def test_no_omissions_no_node(self):
        src = replace(self.src, boxes=self.src.boxes[[0, 0, 0]], worlds={66: self.src.worlds[66]})
        self.assertEqual(pack.selection(src, 70), {})
        self.assertEqual(pack.encode_page(src, {}), (bytearray(4), pack.sha(b""), []))
        self.assertEqual(pack.audit_page(bytes(4), src, {}), (pack.sha(b""), []))

    def test_tampered_bounds_index_order_transform_and_duplicate_node(self):
        data, _, _ = pack.encode_page(self.src, self.selected)
        for offset, reason in ((8, "instance"), (64, "bounds"), (88, "complement"),
                               (88+768*4, "instance")):
            broken = bytearray(data)
            if offset == 88:
                broken[88:112] = data[100:112]+data[88:100]
            elif offset > 88:
                struct.pack_into("<I", broken, offset, 66)
            else:
                broken[offset] ^= 1
            with self.assertRaisesRegex(ValueError, reason):
                pack.audit_page(broken, self.src, self.selected)
        for broken in (data[:-1], data+b"x"):
            with self.assertRaises(ValueError):
                pack.audit_page(broken, self.src, self.selected)

    def test_camera_and_asset_binding_missing_page_and_bad_offsets(self):
        src = replace(self.src, worlds={})
        count = len(range(0, pack.TICKS, pack.STRIDE))
        pages = bytes(count*4)
        index = pack.header()+b"".join(pack.ENTRY.pack(i*4, 4, 0, bytes.fromhex(pack.sha(bytes(4))))
                                      for i in range(count))
        records = [dict(page=i, offset=i*4, size=4, sha256=pack.sha(bytes(4)),
                        bufferSha256=pack.sha(b""), ranges=[]) for i in range(count)]
        manifest = pack.metadata(src, index, pack.sha(pages), records)
        directory = MemoryDirectory({"index.bin": index, "pages.bin": pages,
                                     "manifest.json": json.dumps(manifest).encode()})
        pack.verify(directory, src)
        for bad in (replace(src, cameras=src.cameras[::-1].copy()), replace(src, pins={})):
            with self.assertRaisesRegex(ValueError, "identity"):
                pack.verify(directory, bad)
        for name, offset in (("index.bin", 8), ("index.bin", 84), ("pages.bin", 0)):
            broken = MemoryDirectory(directory)
            broken[name] = bytearray(directory[name])
            broken[name][offset] ^= 1
            with self.assertRaises(ValueError):
                pack.verify(broken, src)
        directory["pages.bin"] = pages[:-4]
        with self.assertRaisesRegex(ValueError, "digest or size"):
            pack.verify(directory, src)


if __name__ == "__main__":
    unittest.main()

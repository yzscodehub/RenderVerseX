"""Adversarial controls for the geometry workload and the independent V1 reader."""
import hashlib
import struct
from tempfile import TemporaryDirectory
import unittest
from pathlib import Path

from cooked import arrays, audit
from leaves import decode, planes
from stage import HOME, route


class GeometryControls(unittest.TestCase):
    def test_camera_track(self):
        track = route([[0, 0, 0], [140, 8, 32]], [108, 0, 0])
        self.assertEqual([r["tick"] for r in track["poses"]], list(range(1, 421)))
        self.assertEqual([r["tick"] for r in track["poses"] if r["cut"]], [1, 331])
        for row in track["poses"]:
            n, d = planes(row, track)
            self.assertTrue(((n @ row["target"]+d) > 0).all())

    def test_invalid_integrity_and_counts(self):
        source = bytes(range(32))
        header = struct.pack("<8s6I32s", b"RVXVGEO\0", 1, 0, 64, 1, 1, 0, source)
        record = struct.pack("<5I6fI", 0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 1, 0)
        def seal(data):
            return data+hashlib.sha256(data).digest()
        valid = seal(header+record)
        decode(valid, source.hex(), 64, 1)
        for bad in (valid[:-1], valid+b"x", valid[:-1]+bytes([valid[-1]^1]),
                    seal(header[:20]+b"\xff"*4+header[24:]+record),
                    seal(header+record[:12]+b"\x01"+record[13:])):
            with self.assertRaises(ValueError):
                decode(bad, source.hex(), 64, 1)

    def test_malformed_cooked_range(self):
        root = HOME/"smoke/package/cooked/vg-32-2-2-v1"
        data = (root/"scene.rvdeps/meshes.rva").read_bytes()
        with TemporaryDirectory() as folder:
            path = Path(folder)/"mutated.rva"
            marker = b"RVX_MESH_0_INDEX_DATA_BEGIN\n"
            offset = data.index(marker)+len(marker)
            for bad in (data[:-1], data+b"trailing", data[:offset]+b"\xff"*4+data[offset+4:],
                        data.replace(b"mesh.0.subMesh.0.baseVertex=0", b"mesh.0.subMesh.0.baseVertex=1")):
                path.write_bytes(bad)
                with self.assertRaises(ValueError):
                    list(arrays(path, 32, 2))
            path.write_text("node.1.meshIndex.0=0\n")
            with self.assertRaisesRegex(ValueError, "sharing"):
                audit(path, root/"scene.rvdeps/meshes.rva", dict(tiles=2, copies=2))


if __name__ == "__main__":
    unittest.main()

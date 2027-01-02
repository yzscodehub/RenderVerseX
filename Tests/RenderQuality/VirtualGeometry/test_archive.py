"""Native parser rejection controls. Requires library/sector-000, hierarchy and RVXVirtualGeometryLab."""
from hashlib import sha256
from pathlib import Path
import struct
import subprocess
from tempfile import TemporaryDirectory
import unittest

from resident import EXE
from stage import HOME


class GridArchiveValidation(unittest.TestCase):
    def reject(self, version, reason, index_edit=None, data_edit=None, cut_edit=None):
        archive = HOME/("library/sector-000" if version == 2 else "hierarchy")
        index = bytearray((archive/"hierarchy.bin").read_bytes())
        count, = struct.unpack_from("<I", index, 12)
        if index_edit:
            index_edit(index, 64+count*4*88)
            index[-32:] = sha256(index[:-32]).digest()
        cut = bytearray(b"RVXCUT01"+index[32:64]+sha256(index).digest()+bytes(64)+struct.pack("<I", count)+
                        bytes([3])+bytes([255])*(count-1))
        if cut_edit:
            cut_edit(cut)
        with TemporaryDirectory(dir=HOME) as temp:
            folder = Path(temp)
            (folder/"hierarchy.bin").write_bytes(index)
            (folder/"cut.bin").write_bytes(cut)
            # Write only the selected root, keeping other pages as unused holes.
            source = archive/"pages.bin"
            offset, = struct.unpack_from("<Q", index, 64+3*88)
            with (folder/"pages.bin").open("wb") as stream, source.open("rb") as payload:
                stream.truncate(source.stat().st_size)
                payload.seek(offset)
                page = bytearray(payload.read(274 if version == 2 else 2508))
                if data_edit:
                    data_edit(page)
                stream.seek(offset)
                stream.write(page)
            result = subprocess.run([EXE, "vulkan", "--grid", folder, folder/"cut.bin", folder/"output"],
                                    capture_output=True, cwd=folder, timeout=30)
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn(reason, result.stderr.decode("utf-8", errors="replace"))
            self.assertFalse((folder/"output").exists())

    def test_corrupt_pinned_roots(self):
        for version in (1, 2):
            self.reject(version, "Grid page digest mismatch", data_edit=lambda p:p.__setitem__(0,p[0]^1))

    def test_overlapping_pages(self):
        self.reject(2, "Invalid grid page range", index_edit=lambda a,t:struct.pack_into("<Q", a, 64+88, 0))

    def test_out_of_bounds_index(self):
        self.reject(2, "template index out of range",
                    index_edit=lambda a,t:struct.pack_into("<H", a, t+2*1089, 1089))

    def test_repeated_grid_ordinal(self):
        self.reject(2, "Invalid packed grid template ordinal", index_edit=lambda a,t:struct.pack_into("<H", a, t+2, 0))

    def test_wrong_cut(self):
        self.reject(2, "Index differs", cut_edit=lambda p:p.__setitem__(40,p[40]^1))


if __name__ == "__main__":
    unittest.main()

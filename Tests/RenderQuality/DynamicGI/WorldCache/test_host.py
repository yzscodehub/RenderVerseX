"""CPU controls for the private host substitutions and binary package admission."""

from pathlib import Path
import struct
import tempfile
import unittest

from build_cache import ROOT, UNITS, transform
from package_cache import EXE, inventory, sections, verify_host


class GridHostTests(unittest.TestCase):
    def test_private_transforms_fail_closed(self):
        for source, *_ in UNITS:
            path = ROOT/source
            original = path.read_text(encoding="utf-8-sig")
            converted = transform(path, original)
            self.assertNotEqual(original, converted)
            with self.subTest(source=source):
                with self.assertRaises((ValueError,RuntimeError,AssertionError)):
                    transform(path, original+original)

    def test_cache_lifetime_is_presented_and_completed(self):
        paths = {Path(x[0]).stem:ROOT/x[0] for x in UNITS}
        host = transform(paths["DiffuseGI"], paths["DiffuseGI"].read_text(encoding="utf-8-sig"))
        poll = host.split("void DiffuseGI::Poll()",1)[1]
        readback = poll.index("frame->grid.Complete(")
        for condition in ("GPUCompletionStatus::Completed", "frame->abandoned", "!frame->presented",
                          "PointLightGI::Matches(counts"):
            self.assertLess(poll.index(condition), readback)
        self.assertLess(readback, poll.index("frame->readback->Unmap"))
        self.assertIn("WorldCache::Shutdown(m_device)", host)
        self.assertIn("counters.size = WorldCache::HeaderBytes;", host)
        self.assertNotIn("0, 0, d.frame->CounterBytes()", host)
        self.assertIn("std::memcpy(counts.data(), bytes, static_cast<size_t>(frame->CounterBytes()))", host)
        path = paths["DiffuseGIHistory"]
        prepared = transform(path,path.read_text(encoding="utf-8-sig"))
        self.assertIn("SelectSplitDiffuseGIReprojection(history.m_committed",prepared)
        self.assertEqual(prepared.count("WorldCache::Presented("),1)
        self.assertLess(prepared.index("WorldCache::Presented("),prepared.index("m_transport->NotifyPresented("))

    def test_malformed_packages_and_backend_mismatch(self):
        with tempfile.TemporaryDirectory() as temp:
            p = Path(temp)/"sample.rvxshader"
            raw = bytearray(216)
            raw[:8] = b"RVXSHD2\0"
            struct.pack_into("<Q",raw,32,len(raw))
            for j,offset in enumerate((72,88,104,120)):
                struct.pack_into("<QQ",raw,offset,200+j*4,4)
            raw[208:212] = b"DXBC"
            p.write_bytes(raw)
            self.assertEqual(sections(p,"dx12")[2],b"DXBC")
            with self.assertRaises(ValueError):
                sections(p,"vulkan")
            for offset in (0,32,72,104,128):
                broken = raw[:]
                broken[offset] ^= 128
                p.write_bytes(broken)
                with self.subTest(offset=offset), self.assertRaises(ValueError):
                    sections(p,"dx12")

    def test_foreign_host_manifest(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root/"result.json").write_text('{"schema":"invalid"}', encoding="utf-8")
            with self.assertRaises(ValueError):
                verify_host(root)
            initial = inventory(root)
            (root/EXE).write_bytes(b"")
            self.assertNotEqual(initial,inventory(root))


if __name__ == "__main__":
    unittest.main()

"""CPU controls for the private G4 reader, pairing, and held-out key claims."""
import struct
import unittest
from unittest import mock

import numpy as np

import evidence as e
from overlay import host_transform, ROOT, HOST_SOURCE, SHADER_SOURCE, shader_transform


def hits(values=(.3, .4), frac=(.3, .4)):
    instance, bucket = 0, 16|(16 << 8)
    primitive = next(i for i in range(100000) if e.selected(instance, i, bucket))
    data = np.zeros((len(values), 28), dtype="<u4")
    data[:, :6] = (instance, primitive, 1, 100, 8, 0)
    data[:, 8:16] = (0, 2, 2, 0, 0, 1, 0, 1)
    data[:, 27] = bucket
    fields = data.view("<f4")
    fields[:, 6:8] = .25
    fields[:, 16] = frac
    fields[:, 16:20] = (.3, .6, .3, .6)
    fields[:, 16] = frac
    fields[:, 20] = values
    fields[:, 21:26] = (1, 1, 1, 1, 0)
    return data


def package(data, *, frame=10, tick=119, stamp=None, overflow=0, texrev=7):
    seed = 2603
    echo = tick ^ ((seed * 0x9e3779b9) & 0xffffffff)
    identity = (frame, tick, 4, 2, 9, frame, frame, frame, 12, 13, 20+frame,
                seed, 2560, 1440, echo, 1)
    table = (1, 1, 7, 0, 19, 26, 62, 0, 8, 0, *([0] * 16))
    gpu = (100, 0, 50, 0, *([0] * 8), e.SHADER_MAGIC,
           len(data)+overflow, overflow, echo if stamp is None else stamp)
    return b"".join((e.HEADER.pack(e.FILE_MAGIC, 64, e.STRIDE, e.CAPACITY, 1, 1, 1),
                     e.IDENTITY.pack(*identity), struct.pack("<2Q", 0, frame),
                     struct.pack("<26Q", *table), struct.pack("<3Q", 23, texrev, 30),
                     e.GPU_HEADER.pack(*gpu), data.tobytes()))


class DemandEvidence(unittest.TestCase):
    def test_no_records_only_for_explicit_inactive_control(self):
        blank = package(hits()[:0])
        with self.assertRaises(ValueError):
            e.parse(blank)
        self.assertEqual(len(e.parse(blank, inactive=True)["rows"]), 0)
        with self.assertRaises(ValueError):
            e.parse(package(hits()), inactive=True)

    def test_adjacent_instances_and_unchanged_texture(self):
        first = e.parse(package(hits()))
        second = e.parse(package(hits((.3, .45), (.3, .6)), frame=11, tick=120))
        e.adjacent(first, second, 11, 2603)
        report = e.summarize(first, second)
        self.assertEqual(report["cohorts"]["texturedOpaque"]["curves"]["footprint"]["earlierFrameCoverage"], 1)
        self.assertEqual(report["cohorts"]["texturedOpaque"]["curves"]["exact"]["earlierFrameCoverage"], .5)
        self.assertGreater(report["texturedOpaqueHoldout"]["cell"]["sampledValueLInf"]["max"], .09)
        self.assertEqual(report["texturedOpaqueHoldout"]["exact"]["sampledValueLInf"]["max"], 0)

    def test_capture_is_fail_closed(self):
        data = hits()
        with self.assertRaisesRegex(ValueError, "GPU demand stamp"):
            e.parse(package(data, stamp=15))
        with self.assertRaisesRegex(ValueError, "Truncated"):
            e.parse(package(data)[:-1])
        with mock.patch.object(e, "CAPACITY", 2):
            with self.assertRaisesRegex(ValueError, "overflowed"):
                e.parse(package(data, overflow=1))
        bad = data.copy()
        bad[0, 12] = 2
        with self.assertRaisesRegex(ValueError, "Out-of-bounds"):
            e.parse(package(bad))
        bad = data.copy()
        bad[0, 1] = next(i for i in range(100000) if not e.selected(0, i, int(bad[0, 27])))
        with self.assertRaisesRegex(ValueError, "Wrong sampling membership"):
            e.parse(package(bad))

    def test_prior_frame_and_resource_identity(self):
        first = e.parse(package(hits()))
        with self.assertRaisesRegex(ValueError, "preceding frame"):
            e.adjacent(first, e.parse(package(hits(), frame=13, tick=120)), 13, 2603)
        with self.assertRaisesRegex(ValueError, "texture identity"):
            e.adjacent(first, e.parse(package(hits(), frame=11, tick=120, texrev=8)), 11, 2603)

    def test_rejects_hidden_exact_lookup_error(self):
        a = e.parse(package(hits()))
        b = e.parse(package(hits((.8, .9)), frame=11, tick=120))
        with self.assertRaisesRegex(ValueError, "Exact texture sampling key"):
            e.summarize(a, b)

    def test_overlays_keep_current_anchors(self):
        cpp = ROOT/HOST_SOURCE
        transformed = host_transform(cpp, cpp.read_text(encoding="utf-8-sig"))
        self.assertIn("frame->StandardCounterBytes()", transformed)
        self.assertIn("!frame->presented", transformed)
        shader = ROOT/"Source/Runtime/Render/Shaders"/SHADER_SOURCE
        transformed = shader_transform(shader.read_text(encoding="utf-8-sig"))
        self.assertIn("SurfaceDemandRecord(stage", transformed)
        self.assertIn("GIDiagnostics : register(u778)", transformed)
        with self.assertRaises(ValueError):
            shader_transform("")


if __name__ == "__main__":
    unittest.main()

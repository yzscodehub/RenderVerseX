"""Paired synthetic ray/compute submissions on a compact 4-pixel grid."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

import readback as r


class Readback(unittest.TestCase):
    def setUp(self):
        sizes = patch.multiple(r, HEIGHT=8, WIDTH=32)
        sizes.start()
        self.addCleanup(sizes.stop)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.prepare()

    def prepare(self, mode=3, budget=4, adaptive=False, cold=False):
        self.options = (701, mode, budget, adaptive)
        d = self.data = np.zeros(16, dtype=r.RECORD)
        w = self.words = [0]*64
        # Each sampled pixel represents sixteen identical sensor pixels.
        d["depth"] = .7
        d["material"] = 6
        d["scene"] = [5, 5, 5, .75]
        d["baseline"][:, :3] = 1
        d["output"] = d["scene"]
        d["tag"] = 1
        d["tag"][2:] = -.5
        d["guide"][2:] = [.5, .5, .25, 2]
        d["route"][:5] = np.array([32, 85, 33, 34, 86])/255
        d["route"][5:] = 254/255
        d["weight"][3:5] = np.array([1, 52])/219
        d["weight"][5:] = 1
        d["raw"][3:] = [3, 3, 3, 2]
        d["raw"][7] = [0, 0, 0, -65504]
        d["raw"][8, 3] = -2
        d["raw"][9, 3] = 65504
        d["spatial"][:, :3] = d["raw"][:, :3]
        d["localWeight"][3:] = 2 if mode & 1 else 1
        d["history"] = d["spatial"]
        d["history"][3:, 3] = 1
        offered = bool(mode & 2) and not cold
        if offered:
            d["reason"][3:8] = [2, 3, 4, 5, 7]
            d["reason"][8:] = 6
            samples = np.flatnonzero((d["reason"] >= 3) & (d["reason"] <= 6))
            d["prevPixel"][samples] = np.column_stack((samples % 8, samples // 8))*4 + 2
            d["coverage"][6:] = 1
            d["coverage"][7] = 0
            d["coverage"][5] = .25
            matched = d["coverage"] > 0
            d["hit"][matched] = d["raw"][matched, 3]
            d["previousMaterial"][matched] = 6
            d["prior"][6] = [10, 10, 10, 4]
            d["prior"][8:] = [3.25, 3.25, 3.25, 2]
            d["beta"][8:] = d["packedBeta"][8:] = .5
            d["history"][8:] = [3.125, 3.125, 3.125, 2]
        else:
            d["reason"][3:] = 1
        d["output"][:, :3] = 5 + d["weight"][:, None]*(d["history"][:, :3]-1)
        half = budget//2 if adaptive else 0
        if adaptive:
            d["baseline"][3:,3] = budget
            if half:
                d["baseline"][3:5,3] = half
                d["guide"][3:5,2] = .42
        proposals = 16*(13*budget - 2*half)
        accepted = proposals-16*budget
        w[0:3] = [256, 0, 14*16]
        w[8:11] = [accepted+16*budget, accepted-16*budget, 16*budget]
        w[12:17] = [16, 11*16, 2*16, 13*16, 0x434f4154]
        w[17:24] = [proposals, 16*budget, accepted-32*budget, 16*budget, 16*budget, 16, 16]
        w[24:29] = [256, 0, 16, 13*16, 0]
        w[29:36] = [int((d["reason"] == i).sum())*16 for i in range(1, 8)]
        w[36:44] = [0x53504631, mode, int(offered), 701, 19, budget,
                    mode | budget << 8 | int(adaptive) << 16, 0x3f000000]

    def write(self):
        header = [701, 1, 802, *self.words]
        (self.folder/"retrace.bin").write_bytes(r.HEADER.pack(*header) + self.data.tobytes())
        (self.folder/"host.log").write_text("RVX_RETRACE " + " ".join(map(str, header)), encoding="utf8")

    def validate(self):
        self.write()
        return r.validate(self.folder, *self.options)

    def test_layout_and_modes(self):
        self.assertEqual((r.HEADER.size, r.RECORD.itemsize), (280, 112))
        self.assertEqual([r.RECORD.fields[k][1] for k in ("material", "raw", "history", "prevPixel", "beta")],
                         [24, 48, 72, 96, 108])
        for mode in range(4):
            for budget in (1, 2, 4, 8, 16):
                for adaptive in (False, True):
                    self.prepare(mode, budget, adaptive)
                    if adaptive and mode != 3:
                        with self.assertRaisesRegex(ValueError, "policy"):
                            self.validate()
                        continue
                    result = self.validate()
                    self.assertEqual(result["reduced"], 32 if adaptive and budget > 1 else 0)
                    self.assertEqual(result["sampled"]["thinReuse"], int(mode >= 2))
                    self.assertEqual(result["sampled"]["route32"], 1)
                    self.assertEqual(result["offered"], mode >= 2)
                    json.dumps(result, allow_nan=False)
        self.prepare(cold=True)
        self.assertEqual(self.validate()["cold"], 208)
        p = r.read(self.folder)
        self.assertEqual(p["raw"].shape, (2, 8, 4))
        self.assertEqual(p["prevPixel"].shape, (2, 8, 2))
        self.assertEqual(p["eligible"].sum(), 14)
        self.assertEqual(p["active"].sum(), 13)

    def test_identity_and_global_conservation(self):
        for index in (0, 1, 2, 3, 4, 5, 6, 7, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21,
                      24, 25, 26, 27, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 41, 42, 63):
            with self.subTest(index=index):
                self.words[index] += 1
                with self.assertRaises(ValueError):
                    self.validate()
                self.words[index] -= 1
        for index, value in ((8, 0), (9, 0), (10, 0), (22, 256), (23, 0), (28, 257),
                             (40, 6), (43, 0), (43, 0x7fc00000)):
            with self.subTest(index=index, value=value):
                self.prepare()
                self.words[index] = value
                with self.assertRaises(ValueError):
                    self.validate()

    def test_corrupt_grid(self):
        for key, index, value in (
            ("depth", 3, 1), ("tag", 4, .5), ("weight", 6, np.nextafter(np.float32(1), np.float32(0))),
            ("weight", 2, 1e-8), ("route", 0, 18/255), ("material", 5, 19), ("previousMaterial", 8, 4),
            ("hit", 8, 2), ("hit", 9, 1), ("hit", 11, 20), ("hit", 10, -65504),
            ("coverage", 8, .5), ("coverage", 4, 1), ("prevPixel", 10, (31, 0)),
            ("prevPixel", 5, (-1, 0)), ("reason", 7, 6), ("reason", 0, 8), ("localWeight", 11, 22),
            ("beta", 10, .8), ("packedBeta", 9, .7), ("beta", 3, .1), ("beta", 11, np.nan),
            ("raw", (7, 0), 2), ("raw", (0, 3), 1), ("raw", (11, 3), 0),
            ("history", (9, 3), 3), ("prior", (8, 3), .5), ("prior", (4, 0), .1),
            ("history", (8, 0), 4), ("history", (3, 3), 1.001), ("baseline", (8, 0), -.5),
            ("spatial", (9, 3), -1), ("output", (0, 0), 5.004), ("output", (2, 0), 5.004),
            ("output", (8, 3), 1), ("output", (8, 1), 6), ("scene", (11, 0), np.inf)):
            with self.subTest(key=key, index=index):
                self.prepare()
                self.data[key][index] = value
                with self.assertRaises(ValueError):
                    self.validate()

    def test_submission_and_truncation(self):
        self.write()
        with self.assertRaises(ValueError):
            r.validate(self.folder, 700, 3, 4)
        log = self.folder/"host.log"
        log.write_bytes(log.read_bytes() + b"\n" + log.read_bytes())
        with self.assertRaises(ValueError):
            r.validate(self.folder, *self.options)
        path = self.folder/"retrace.bin"
        path.write_bytes(path.read_bytes()[:-1])
        with self.assertRaises(ValueError):
            r.read(self.folder)

    def test_disabled_spatial_and_budget(self):
        self.prepare(2)
        self.data["spatial"][9, 0] = 3.1
        with self.assertRaisesRegex(ValueError, "Spatial"):
            self.validate()
        self.prepare(adaptive=True)
        self.words[17] += 1
        self.words[18] += 1
        with self.assertRaisesRegex(ValueError, "budget"):
            self.validate()
        for i,value in ((0,1),(4,0),(4,1),(8,2),(9,5)):
            self.prepare(adaptive=True)
            self.data["baseline"][i,3]=value
            with self.assertRaisesRegex(ValueError,"budget"):
                self.validate()


if __name__ == "__main__":
    unittest.main()

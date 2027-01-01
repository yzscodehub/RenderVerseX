"""Synthetic StageProof captures. No GPU or issued artifacts required."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

import planes


class Planes(unittest.TestCase):
    def setUp(self):
        sizes = patch.multiple(planes, HEIGHT=4, WIDTH=48)
        sizes.start()
        self.addCleanup(sizes.stop)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folders = {}
        self.frames = {}
        self.data = {}
        self.words = {}
        for i, key in enumerate(planes.MODES):
            folder = self.folders[key] = Path(tmp.name) / key
            folder.mkdir()
            self.frames[key] = 601
            d = self.data[key] = np.zeros(12, dtype=planes.RECORD)
            d["depth"] = 0.8
            codes = np.array([0, 17, 32, 85, 170, 255, 33, 84, 86, 169, 171, 254])
            d["route"] = codes / 255
            d["weight"][6:] = np.array([0, 51, 52, 135, 136, 219]) / 219
            d["tag"][:6] = 1
            d["tag"][6:] = -0.75
            d["guide"][6:, 3] = 2
            d["before"][:, :3] = 5
            d["before"][6:, 3] = 1
            d["baseline"][:, :3] = 1
            d["scene"][:, :3] = 6
            d["scene"][:, 3] = 0.625
            d["output"] = d["scene"]
            if key == "hybrid":
                d["traced"][7:, :3] = 3
                d["output"][7:, :3] = 6 + 2 * d["weight"][7:, None]
            if key == "full":
                d["traced"][6:, :3] = 3
                d["output"][6:, :3] = 7
            if key == "off":
                d["output"][6:, :3] = 4
            w = self.words[key] = [0] * 64
            w[:4] = [192, 0, 96, 12]
            w[12:15] = [16, 16, 64]
            w[16] = 0x48594230 + i
            if key in ("hybrid", "full"):
                w[8:11] = [1280 if key == "hybrid" else 1536, 300, 10]
            self.write(key)

    def write(self, key):
        folder = self.folders[key]
        header = [601, 2, 819, *self.words[key]]
        (folder / "retrace.bin").write_bytes(planes.HEADER.pack(*header) + self.data[key].tobytes())
        line = "RVX_RETRACE " + " ".join(map(str, header))
        (folder / "host.log").write_text("preamble\n" + line + "\n", encoding="utf-8")

    def validate(self):
        return planes.validate(self.folders, self.frames)

    def test_layout_and_four_arms(self):
        self.assertEqual(planes.RECORD.itemsize, 64)
        self.assertEqual(planes.HEADER.size, 280)
        data = planes.read(self.folders["hybrid"] / "retrace.bin")
        self.assertEqual(data["eligible"].dtype, np.bool_)
        self.assertEqual(data["scene"].shape, (1, 12, 4))
        self.assertEqual(data["traced"].shape, (1, 12, 3))
        result = self.validate()
        self.assertEqual(result["sampled"], dict(eligible=6, protected=6, zero=1, one=1,
                                                 partial=4, route32=1))
        self.assertEqual(result["modes"]["hybrid"]["rays"], 1280)
        self.assertEqual(result, json.loads(json.dumps(result, allow_nan=False)))

    def test_observed_weights_need_not_include_both_endpoints(self):
        for key in planes.MODES:
            d = self.data[key]
            d["route"][11] = 84 / 255
            d["weight"][11] = 51 / 219
            d["route"][6] = 84 / 255
            d["weight"][6] = 51 / 219
            if key == "hybrid":
                d["traced"][6, :3] = 3
                d["output"][6, :3] = 6 + 2 * 51 / 219
                d["output"][11, :3] = 6 + 2 * 51 / 219
            self.words[key][12:15] = [0, 0, 96]
            self.write(key)
        sampled = self.validate()["sampled"]
        self.assertEqual(sampled["partial"], 6)

    def test_endpoint_reciprocal_drift_is_invalid(self):
        for idx, endpoint in ((6, 0), (11, 1)):
            d = self.data["ssr"]
            d["weight"][idx] = np.nextafter(np.float32(endpoint), np.float32(1 - endpoint))
            self.write("ssr")
            with self.assertRaisesRegex(ValueError, "fallback weight"):
                self.validate()
            d["weight"][idx] = endpoint

    def test_submission(self):
        log = self.folders["full"] / "host.log"
        log.write_bytes(log.read_bytes() * 2)
        with self.assertRaises(ValueError):
            self.validate()
        self.write("full")
        self.frames["hybrid"] = 600
        with self.assertRaises(ValueError):
            self.validate()
        path = self.folders["off"] / "retrace.bin"
        path.write_bytes(path.read_bytes()[:-1])
        with self.assertRaises(ValueError):
            planes.read(path)

    def test_counters(self):
        for i in (0, 1, 2, 3, 4, 5, 6, 7, 8, 11, 12, 13, 14, 16, 63):
            with self.subTest(word=i):
                self.words["ssr"][i] += 1
                self.write("ssr")
                with self.assertRaises(ValueError):
                    self.validate()
                self.words["ssr"][i] -= 1
        self.write("ssr")
        self.words["hybrid"][15] = 3
        self.write("hybrid")
        self.assertEqual(self.validate()["modes"]["hybrid"]["clamped"], 3)

    def test_bad_code_weights_and_source_mismatch(self):
        for field, index, value in (("route", 1, 18/255), ("route", 8, 85/255),
                                    ("weight", 9, 0.5), ("tag", 8, 1), ("depth", 4, np.nan),
                                    ("depth", 4, 0.9), ("route", 0, 0.0001)):
            with self.subTest(field=field, index=index):
                values = self.data["ssr"][field]
                old = values[index]
                values[index] = value
                self.write("ssr")
                with self.assertRaises(ValueError):
                    self.validate()
                values[index] = old

    def test_protection_and_rounding(self):
        d = self.data["hybrid"]
        d["output"][11, 0] = np.nextafter(np.float16(8), np.float16(0))
        self.write("hybrid")
        self.assertGreater(self.validate()["modes"]["hybrid"]["maxAbsError"], 0)
        for field, index, channel, value in (("output", 11, 0, 8.1), ("output", 2, 1, 6.004),
                                             ("output", 6, 1, 6.004), ("output", 10, 3, 1),
                                             ("traced", 6, 0, 0.0001), ("baseline", 2, 3, 1),
                                             ("before", 8, 3, 0.5)):
            with self.subTest(field=field, index=index):
                old = d[field][index, channel]
                d[field][index, channel] = value
                self.write("hybrid")
                with self.assertRaises(ValueError):
                    self.validate()
                d[field][index, channel] = old

    def test_disagreeing_proposals(self):
        self.data["hybrid"]["traced"][11, 0] = 4
        self.data["hybrid"]["output"][11, 0] = 9
        self.write("hybrid")
        with self.assertRaisesRegex(ValueError, "proposals"):
            self.validate()


if __name__ == "__main__":
    unittest.main()

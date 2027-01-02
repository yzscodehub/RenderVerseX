"""Reject partial or misattributed pre-display observations."""
import unittest

import numpy as np

import gi_stages as read


class PlaneTests(unittest.TestCase):
    def setUp(self):
        self.row = dict(frameSequence=1197, requestId=1, adaptiveResult=dict(raw="a"*64))
        self.records = []
        grid = np.zeros(read.GRID, "<i8")
        grid[2, 1, 0] = 1 << 24
        data = grid.tobytes()
        for stage in range(5):
            prefix = "[12:13:14] [RENDER] [info] RVX_LINEAR_"
            ids = f" frame=1197 request=1 stage={stage}"
            for offset in range(0, len(data), 1440):
                self.records.append(f"{prefix}GRID{ids} first={offset//24} data={data[offset:offset+1440].hex()}")
            self.records.append(f"{prefix}RESULT{ids} plane={'a'*64} grid={read.digest(data)}")

    def decode(self, lines):
        return read.decode("\n".join(lines).encode(), [self.row])

    def test_exact_unsigned_and_signed_half_sums(self):
        data, = self.decode(self.records)
        self.assertEqual(self.row["linear"]["raw"]["sumRGB"], [1, 0, 0])
        changed = data["temporal"].copy()
        changed[4, 6, 2] -= 1
        change = read.changed_tiles(data["temporal"], changed)
        self.assertEqual(change["changedTiles"], 1)
        self.assertEqual(change["firstTile"], [6, 4])
        self.assertEqual(change["maxAbsTileSum"], 2**-24)

    def test_reject_missing_extra_reordered_or_wrong_phase(self):
        for invalid in (self.records[:-1], self.records+self.records[:1], self.records[1:]+self.records[:1]):
            with self.assertRaises(ValueError):
                self.decode(invalid)
        for key in ("frame=1197", "request=1", "stage=0", "first=0", "data=0000"):
            bad = [self.records[0].replace(key, key[:-1]+"2")]+self.records[1:]
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.decode(bad)
        self.row["adaptiveResult"]["raw"] = "1"*64
        with self.assertRaises(ValueError):
            self.decode(self.records)


if __name__ == "__main__":
    unittest.main()

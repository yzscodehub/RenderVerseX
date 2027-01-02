"""Synthetic colour requests and Plan8 fallback logs."""
import unittest

import gather_rejections as check
from gorge_gather import GATHER
from test_gorge_gather import counters
from test_gorge_sampling import window


def line(row, seed=2713):
    tick = row["tick"] - 1
    phase = (tick ^ (seed * 0x9e3779b9)) & 0xffffffff
    return (f"[23:59:59] [RENDER] [info] RVX_GI_GATHER_REJECTIONS frame={row['frameSequence']} "
            f"request={row['requestId']} tick={tick} seed={phase} receivers=150 fallback=30 "
            "partial=0 surface=1 masked=12 material=2 motion=0 noAnchor=3 otherSlot=4 plane=6 disconnected=2")


class RejectionTests(unittest.TestCase):
    def setUp(self):
        self.rows = window("alpha")["frames"]
        for row in self.rows:
            counters(row, GATHER)
        self.log = "\n".join(map(line, self.rows))

    def read(self, text):
        return check.bind(text.encode(), self.rows, 2713, (898, 899, 900))

    def test_window_identity_and_fractions(self):
        frames = self.read("unrelated\n" + self.log)
        self.assertEqual([r["effectTick"] for r in frames], [897, 898, 899])
        for frame in frames:
            self.assertEqual(sum(v["count"] for v in frame["reasons"].values()), 30)
            self.assertEqual(frame["reasons"]["masked"], dict(count=12, fractionOfFallback=.4, fractionOfReceivers=.08))
            self.assertEqual(frame["reasons"]["motion"]["fractionOfFallback"], 0)

    def test_single_zero_fallback(self):
        row = self.rows[0]
        row.update(tick=8)
        counters(row, GATHER, active=1, gathered=64, receivers=64)
        text = line(row, 2603).split("receivers=")[0] + "receivers=64 fallback=0"
        text += "".join(f" {k}=0" for k in check.REASONS)
        frame, = check.bind(text.encode(), [row], 2603, (8,))
        self.assertEqual(frame["effectTick"], 7)
        for reason in frame["reasons"].values():
            self.assertEqual(reason, dict(count=0, fractionOfFallback=None, fractionOfReceivers=0))

    def test_missing_duplicate_or_malformed(self):
        first = self.log.splitlines()[0]
        for text in ("", first, self.log+"\n"+first, self.log+"\nRVX_GI_GATHER_REJECTIONS",
                     self.log.replace("partial=0 surface=1", "surface=1 partial=0"),
                     self.log.replace("motion=0", "motion=-1"), self.log.replace("plane=6", "plane=4294967296"),
                     self.log.replace("info", "warning"), self.log.replace("request=2", "request=4")):
            with self.subTest(text=text[:70]), self.assertRaises(ValueError):
                self.read(text)

    def test_wrong_frame_seed_count_and_conservation(self):
        for original, changed in (("tick=898", "tick=899"), ("frame=", "frame=1"), ("seed=", "seed=1"),
                                  ("receivers=150", "receivers=151"), ("noAnchor=3", "noAnchor=2")):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                self.read(self.log.replace(original, changed, 1))
        with self.assertRaises(ValueError):
            self.read(self.log.replace("fallback=30", "fallback=31").replace("motion=0", "motion=1"))
        self.rows[1]["sceneGI"]["sampling"]["gather"]["resolvedFallback"] -= 1
        with self.assertRaises(ValueError):
            self.read(self.log)


if __name__ == "__main__":
    unittest.main()

"""Mutation checks for retained, evicted, stale and damaged geometry slots."""
import unittest

import numpy as np

from zones import DTYPE, LIMIT, POOL, ROOT_BYTES, SlotLedger, cameras


class LedgerTest(unittest.TestCase):
    def setUp(self):
        self.table = np.zeros((2,4),dtype=DTYPE)
        self.table["bytes"] = 64
        self.table["indices"] = 3
        self.ledger = SlotLedger(self.table, "retain", None)
        self.frame(1, (3,3), cut=True)

    @staticmethod
    def event(tick=2, group=0, **changes):
        return dict(dict(tick=tick,completion=tick,epoch=1,group=group,level=0,
                         vertexBase=274,firstIndex=864,indexCount=3), **changes)

    def frame(self, tick, selected, *uploads, cut=False, evicted=0, resident=None):
        count = self.ledger.published+len(uploads)
        row = dict(tick=tick, completion=tick, rootBytes=2*ROOT_BYTES if tick==1 else 0,
                   resident=int(count != 0) if resident is None else resident, peak=int(count != 0),
                   published=count, evicted=evicted, uploads=len(uploads), detailBytes=64*len(uploads))
        feedback = np.column_stack(([0,0], selected))
        self.ledger.step(dict(tick=tick,cut=cut), row, uploads, feedback)

    def test_camera_epoch_retains_only_published_content(self):
        self.frame(2, (0,3), self.event())
        self.frame(3, (0,3), cut=True)
        self.frame(4, (3,0), self.event(4,1,epoch=2), evicted=1)
        self.assertEqual(self.ledger.overwrites, 1)

    def test_flush_removes_mapping(self):
        self.ledger.policy = "discard"
        self.frame(2, (0,3), self.event())
        self.frame(3, (3,3), cut=True, evicted=1, resident=0)
        self.assertEqual(self.ledger.overwrites, 0)

    def test_recycled_slot_cannot_disguise_resident_page(self):
        self.frame(2, (0,3), self.event())
        with self.assertRaisesRegex(ValueError, "already resident"):
            self.frame(3, (0,0), self.event(3,1),
                       self.event(3,0,vertexBase=274+1089,firstIndex=864+6144))

    def test_two_slots_for_one_key(self):
        with self.assertRaisesRegex(ValueError, "Duplicate batch key"):
            self.frame(2, (0,3), self.event(), self.event(vertexBase=274+1089,firstIndex=864+6144))

    def test_stale_epoch(self):
        self.frame(2, (3,3), cut=True)
        with self.assertRaisesRegex(ValueError, "stale"):
            self.frame(3, (0,3), self.event(3))

    def test_unmapped_alias(self):
        with self.assertRaisesRegex(ValueError, "unavailable"):
            self.frame(2, (0,3), self.event(group=1))

    def test_evicted_not_reusable(self):
        self.frame(2, (0,3), self.event())
        with self.assertRaisesRegex(ValueError, "unavailable"):
            self.frame(3, (0,0), self.event(3,1), evicted=1)

    def test_invalid_slot(self):
        with self.assertRaisesRegex(ValueError, "physical slot"):
            self.frame(2, (0,3), self.event(firstIndex=865))

    def test_quarantine(self):
        self.ledger.damaged = (0,0)
        with self.assertRaisesRegex(ValueError, "quarantined"):
            self.frame(2, (0,3), self.event())

    def test_reject_upload_on_cut(self):
        with self.assertRaisesRegex(ValueError, "publication on a cut"):
            self.frame(2, (0,3), self.event(), cut=True)

    def test_bookmarks(self):
        route = cameras()["poses"]
        self.assertEqual([p["tick"] for p in route], list(range(1,421)))
        self.assertEqual([r["eye"] for r in route[:60]], [r["eye"] for r in route[60:120]])
        self.assertEqual(POOL, 66110208)
        self.assertEqual(LIMIT, 32)


if __name__ == "__main__":
    unittest.main()

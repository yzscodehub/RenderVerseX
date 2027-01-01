import unittest

from pressure import choose,estimate,touch,uncapped
from collections import Counter


class PressureTests(unittest.TestCase):
    def test_capped_stream_cannot_estimate_larger_budgets(self):
        for doc in ({},{"pageBudget":12},{"pageBudget":38,"runs":[dict(arm="stream",upload=dict(pageBudget=12))]}):
            with self.assertRaises(ValueError):
                uncapped(doc,"changed")

    def test_shared_pages_beat_unshared_greedy_choice(self):
        candidates = [(66,{1,2},100,42),(68,{3,4},80,90),(70,{3},55,95)]
        self.assertEqual(choose(candidates,2),((68,70),{3,4},185))
        self.assertEqual(choose(candidates,4),((66,68,70),{1,2,3,4},227))
        self.assertEqual(choose(candidates[:1],1),((),set(),0))

    def test_equal_utility_prefers_lower_traffic_then_smaller_id(self):
        entries = [(70,{3},10,20),(68,{2},10,20),(66,{1},10,30)]
        self.assertEqual(choose(entries,1)[0],(68,))

    def test_reuse_existing_hits_before_eviction(self):
        order = {11:True,12:True}
        self.assertEqual(touch(order,{10,11},2),([10],[11]))
        self.assertEqual(set(order),{10,11})

    def test_inflight_upload_does_not_charge_new_io(self):
        transaction = dict(generation=9,issueFrame=57,settledFrame=61,status="ready")
        result = estimate([(transaction,[(74,{3},12,48)])],12,12,range(61,62),{3:64},Counter({(9,74):12}))
        self.assertEqual(result["savedMainTriangles"],12)
        self.assertEqual(result["uploadedBytes"],48)
        self.assertEqual(result.get("readBytes",0),0)

    def test_unlimited_reference_must_match_actual_read_order(self):
        transaction = dict(generation=1,issueFrame=1,settledFrame=2,status="ready",hits=[3],reads=[])
        with self.assertRaisesRegex(ValueError,"reproduce"):
            estimate([(transaction,[(74,{3},12,48)])],12,38,range(0,5),{3:64},Counter())


if __name__=="__main__":
    unittest.main()

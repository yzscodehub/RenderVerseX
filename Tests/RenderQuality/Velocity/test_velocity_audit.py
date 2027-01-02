"""Counterexamples for the C7 replay audit. No GPU or captures required."""
import unittest
from copy import deepcopy
from unittest.mock import patch

import audit_velocity as audit


class VelocityAudit(unittest.TestCase):
    def setUp(self):
        run = audit.measurement
        self.rows = [dict(tick=i + run.FIRST_TICK,
                          work=dict.fromkeys(run.DIRECT_WORK + run.GPU_SCENE_WORK, 1))
                     for i in range(run.COUNT)]
        self.other = deepcopy(self.rows)

    def test_detect_missing_frame(self):
        with self.assertRaisesRegex(ValueError, "sequences"):
            audit.compare_work(self.rows, self.other[:-1])

    def test_detect_matching_but_shifted_timeline(self):
        self.rows[2]["tick"] += 1
        with self.assertRaisesRegex(ValueError, "sequences"):
            audit.compare_work(self.rows, self.rows)

    def test_direct_counter_drift_invalidates_pair(self):
        self.other[7]["work"]["opaqueDraws"] += 1
        with self.assertRaisesRegex(ValueError, "opaqueDraws"):
            audit.compare_work(self.rows, self.other)

    def test_memory_drift_is_reported_separately(self):
        self.other[7]["work"]["gpuSceneAllocationBytes"] += 671744
        self.other[8]["work"]["gpuSceneUploadBytes"] += 656
        self.other[9]["work"]["gpuSceneUploadBytes"] += 656
        self.assertEqual(dict(gpuSceneAllocationBytes=1, gpuSceneUploadBytes=2),
                         audit.compare_work(self.rows, self.other))

    def test_missing_object_descriptor(self):
        entry = dict(ns=10, create=dict(descriptorSet=dict(calls=1)))
        with patch.object(audit.measurement, "check_trace_row", return_value={"pass": entry}):
            with self.assertRaisesRegex(ValueError, "descriptor"):
                audit.trace_stats(dict(rows=[{}]))

    def test_wrong_stock_binary(self):
        with patch.object(audit, "read", return_value=dict(passed=True, image="baseline")):
            with self.assertRaisesRegex(ValueError, "candidate"):
                audit.verify_stock({}, "candidate")


if __name__ == "__main__":
    unittest.main()

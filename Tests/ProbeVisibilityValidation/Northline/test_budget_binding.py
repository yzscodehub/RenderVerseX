"""Independent negative checks for frame-series/control associations."""
import unittest
from unittest.mock import patch

import numpy as np

from budget_compare import check_completion_signals, verify_control_bindings


class Bindings(unittest.TestCase):
    def test_frame_receipts_are_not_interchangeable(self):
        rows = [{"gpu": {"completionValue": x}} for x in range(50, 170)]
        meta = np.zeros((120, 12), dtype="<u8")
        meta[:, 8] = np.arange(50, 170)
        check_completion_signals(meta, {"rows": rows})
        meta[:, 8] += 1
        with self.assertRaisesRegex(AssertionError, "completion"):
            check_completion_signals(meta, {"rows": rows})

    def test_duplicate_validation_does_not_cover_another_mode(self):
        row = {"panel": "seam", "variant": "settled"}
        with self.assertRaisesRegex(AssertionError, "missing optical"):
            verify_control_bindings(dict(schema="RVX.BayBudget.Parity.v1", passed=True, records=[row]*6))

    def test_edited_manifest_rejected(self):
        rows = [dict(tag=f"x-control-{p}-{a}", panel=p, variant=a, seed=2603, result="known",
                     priorReceipt="pinned", pairedWith=f"x-{p}-{a}-2603")
                for p in ("floor", "seam") for a in ("reference", "settled", "restore")]
        parity = dict(schema="RVX.BayBudget.Parity.v1", passed=True, records=rows)
        with patch("budget_compare.digest", return_value="changed"):
            with self.assertRaisesRegex(AssertionError, "changed optical"):
                verify_control_bindings(parity, "x")
        with patch("budget_compare.digest", side_effect=["known", "changed"]):
            with self.assertRaisesRegex(AssertionError, "changed full"):
                verify_control_bindings(parity, "x")


if __name__ == "__main__":
    unittest.main()

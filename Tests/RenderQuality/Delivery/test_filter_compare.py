"""In-memory spatial comparison controls. No rendering, archive writes or live captures."""
from copy import deepcopy
import struct
import unittest
from unittest.mock import patch

import numpy as np

import filter_compare as audit


SHADER = "Tests/Fixtures/Gfx25CandidateShaders/DX12/DX12/3c3fbeba1b829269.rvxshader"


def header(abi=17):
    data = bytearray(204)
    struct.pack_into("<6I", data, 8, 2, 0x01020304, 200, 3, 32, 0)
    struct.pack_into("<QQ", data, 40, abi, 0x3c3fbeba1b829269)
    for i in range(4):
        struct.pack_into("<QQ", data, 72+16*i, 200+i, 1)
    return data


def programs(side):
    entries = {str(i): dict(runtimeIdentity=i) for i in range(169)}
    for item in entries.values():
        item["asset"] = "other"
    entries[SHADER] = dict(asset=audit.ASSET, entry="CSMain", target="cs_6_0", export="CSMain", defines=[],
                           containerSha256=side, runtimeIdentity=side, keySha256="key", codeSha256=side,
                           permutationSha256="none", reflectionSha256="same")
    return dict(prefix=side), {}, entries


def frame():
    data = {k: np.ones(audit.stages.GRID, dtype=np.int64) for k in audit.stages.STAGES}
    row = dict(linear={k: dict(plane=k, grid=k) for k in data}, imageSha256="image", tick=118)
    match = dict(tick=118, checks={"previousGate": True}, before={"probeRays": 90}, after={"probeRays": 90})
    return match, row, deepcopy(row), data, deepcopy(data)


class FilterTests(unittest.TestCase):
    def test_only_one_spatial_runtime_change(self):
        left, right = programs("old"), programs("new")
        with patch.object(audit, "checked_bytes", return_value=header()):
            self.assertTrue(audit.program_delta(left, right)["passed"])
            self.assertFalse(audit.program_delta(left, left)["passed"])
            for k in ("keySha256", "reflectionSha256", "permutationSha256"):
                changed = deepcopy(right)
                changed[2][SHADER][k] = "unrelated"
                self.assertFalse(audit.program_delta(left, changed)["passed"])
            right[2]["3"]["runtimeIdentity"] = "unrelated"
            self.assertFalse(audit.program_delta(left, right)["passed"])

    def test_abi_and_entry_are_mandatory(self):
        left, right = programs("old"), programs("new")
        with patch.object(audit, "checked_bytes", side_effect=[header(), header(16)]):
            with self.assertRaises(ValueError):
                audit.program_delta(left, right)
        right[2][SHADER]["entry"] = "Other"
        with patch.object(audit, "checked_bytes", return_value=header()):
            with self.assertRaises(ValueError):
                audit.program_delta(left, right)

    def test_alpha_marker_exception_only_applies_to_probe_arms(self):
        for arm in audit.strata.ARMS:
            f, x, y, a, b = frame()
            y["linear"]["spatial1"]["plane"] = "alpha"
            audit.check_frame(f, arm, x, y, a, b)
            self.assertEqual(f["passed"], arm != audit.FULL)
            self.assertFalse(f["planeExact"]["spatial1"])

    def test_same_global_sum_different_tiles_fails(self):
        f, x, y, a, b = frame()
        b["spatial1"][0, 0, 1] += 1
        b["spatial1"][0, 1, 1] -= 1
        self.assertEqual(a["spatial1"].sum(), b["spatial1"].sum())
        audit.check_frame(f, audit.BASE, x, y, a, b)
        self.assertFalse(f["passed"] or f["checks"]["spatial1Grid"])

    def test_corrupt_raw_changed_work_or_existing_failure_block_pair(self):
        for case in ("raw", "work", "previous"):
            f, x, y, a, b = frame()
            if case == "raw":
                y["linear"]["raw"]["plane"] = "different"
            elif case == "work":
                f["after"]["probeRays"] += 1
            else:
                f["checks"]["previousGate"] = False
            audit.check_frame(f, audit.REUSE, x, y, a, b)
            self.assertFalse(f["passed"])

    def test_later_spatial_change_does_not_change_input_gate(self):
        f, x, y, a, b = frame()
        for k in ("spatial2", "temporal", "replacement"):
            y["linear"][k]["plane"] = "changed"
            b[k][0, 1] += 1
        audit.check_frame(f, audit.BASE, x, y, a, b)
        self.assertTrue(f["passed"])
        self.assertEqual(f["directLinearChange"]["temporal"]["changedTiles"], 1)

    def test_empty_regions_never_count_as_passed_or_recovered(self):
        ok = dict(pixels=10, passed=True, values=dict.fromkeys(audit.audit.LIMITS, 0))
        bad = dict(pixels=10, passed=False, values={**ok["values"], "p99": 25})
        empty = dict(pixels=0, passed=None)
        risks = audit.region_risks(dict(a=ok, b=bad, c=bad), dict(a=bad, b=empty, c=ok))
        self.assertEqual(risks["a"]["worsened"], ["p99"])
        self.assertTrue(risks["a"]["newlyFailed"] and risks["c"]["recovered"])
        self.assertFalse(risks["b"]["observedBoth"] or risks["b"]["recovered"])

    def test_new_isolation_failure_suppresses_trend(self):
        f, x, y, a, b = frame()
        y["imageSha256"] = "changed"
        side = lambda r: {"observations": {audit.FULL: {"frames": [r]}}}
        report = dict(arms={audit.FULL: dict(frames=[f], passed=True)}, improved=True, comparable=True, passed=True)
        with patch.object(audit, "grids", side_effect=[[a], [b]]):
            audit.compare_arms("x", report, side(x), side(y))
        self.assertFalse(report["passed"] or report["comparable"])
        self.assertIsNone(report["improved"])


if __name__ == "__main__":
    unittest.main()

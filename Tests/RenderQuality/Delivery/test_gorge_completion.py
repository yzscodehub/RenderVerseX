"""Reject premature, missing or private Vulkan completion evidence and incomplete overlaps."""
from copy import deepcopy
import unittest
from unittest.mock import patch

import numpy as np

import gorge_completion as check
from test_adaptive_capture import OBSERVE, synthetic
from test_gorge_sampling import rgb


def sample(length):
    count = 900-length
    log = f"[14:59:00] [CORE] [info] Scene GI capture history: ticks={count} lastFrame={count+100} firstCapture={count+101}"
    rows = [dict(tick=t, requestId=t-count, frameSequence=t+100) for t in range(count+1, 901)]
    return log.encode(), rows


class CompletionTests(unittest.TestCase):
    def test_both_windows_bind_the_first_capture(self):
        for length in (3, 32):
            log, rows = sample(length)
            result = check.boundary(log, rows)
            self.assertEqual(result["firstTick"], 901-length)
            self.assertEqual(result["completedTicks"], 900-length)

    def test_private_or_ambiguous_log_is_rejected(self):
        raw, rows = sample(3)
        for log in (b"", raw+b"\n"+raw, raw+b"\nRVX_Q56_SUBMIT", raw+b"\nRVX_LINEAR_RESULT",
                    raw.replace(b"CORE", b"RHI"), raw.replace(b"897", b"868"),
                    raw.replace(b"lastFrame=997", b"lastFrame=996"),
                    raw.replace(b"firstCapture=998", b"firstCapture=999")):
            with self.subTest(log=log), self.assertRaises(ValueError):
                check.boundary(log, rows)

    def test_unchanged_endpoint_does_not_hide_gaps(self):
        log, rows = sample(32)
        for field in ("tick", "requestId", "frameSequence"):
            changed = deepcopy(rows)
            changed[2][field] -= 1
            with self.subTest(field=field), self.assertRaises(ValueError):
                check.boundary(log, changed)
        for size in (2, 4, 5, 31):
            with self.assertRaises(ValueError):
                check.boundary(*sample(size))

    def pair(self):
        state = synthetic(OBSERVE)
        state.update(run="short", studySha256="1"*64, launchSha256="2"*64,
                     finalViewIdentity=dict(cameraEntityPacked=1))
        for i, row in enumerate(state["frames"], 1):
            row.update(tick=897+i, requestId=i, sceneRuntimeId=1, surfaceGeneration=1, configurationRevision=3,
                       sourceSceneRevision=7, temporalEpoch=5, transparentOrderHash=333,
                       pairEvidence=dict(pairs="a"*64, unchanged="b"*64), imageSha256="7"*64)
            row["adaptiveResult"].update(seed=112, tick=row["tick"]-1)
        other = deepcopy(state)
        other.update(run="long", studySha256="3"*64, launchSha256="4"*64)
        for row in other["frames"]:
            row["requestId"] += 29
        other["frames"][:0] = [dict(tick=i) for i in range(869, 898)]
        maps = [np.zeros((4,8), np.uint32) for _ in range(32)]
        return (state, maps[:3]), (other, maps)

    def test_shifted_overlap_has_independent_ids_and_preserves_work_checks(self):
        a, b = self.pair()
        with patch.object(check.history.audit, "read_rgb", rgb):
            pair = check.compare(a, b)
            self.assertTrue(pair["passed"])
            self.assertEqual([r["requestIds"] for r in pair["frames"]], [[1,30],[2,31],[3,32]])
            b[0]["frames"][-1]["sourceSceneRevision"] += 1
            self.assertFalse(check.compare(a, b)["passed"])
            b[0]["frames"][-1]["requestId"] = 3
            with self.assertRaises(ValueError):
                check.compare(a, b)

    def test_three_and_five_frame_readers_do_not_admit_long_request_ids(self):
        a, b = self.pair()
        args = (a[0], b[0], a[0]["frames"][-1], b[0]["frames"][-1], a[1][-1], b[1][-1])
        for fn in (check.repeat.compare_frame, check.repeat.compare_shift_overlap):
            with self.assertRaises(ValueError):
                fn(*args)

    def test_duplicate_pairs_or_incomplete_matrix_rejected(self):
        a, b = self.pair()
        with patch.object(check.history.audit, "read_rgb", rgb):
            pair = check.compare(a, b)
        self.assertTrue(check.summarize([pair], 3, {("short", "long")})["passed"])
        with self.assertRaises(ValueError):
            check.summarize([pair], 36, {("short", "long")})
        with self.assertRaises(ValueError):
            check.summarize([pair]*12, 36, {("short", "long")})
        with self.assertRaises(ValueError):
            check.summarize([pair], 3, {("short", "wrong")})


if __name__ == "__main__":
    unittest.main()

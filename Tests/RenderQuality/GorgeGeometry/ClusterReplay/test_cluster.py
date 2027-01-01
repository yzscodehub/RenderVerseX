"""Offline admission tests for the Gorge attachment capture."""
from copy import deepcopy
from pathlib import Path
import unittest
from unittest.mock import patch

import capture


def example():
    rows = [dict(node=node, firstIndex=0, indexCount=0, omittedClusters=0) for node in sorted(capture.WALL_NODES)]
    count = capture.TARGETS[211] - 3
    rows[1].update(indexCount=count, omittedClusters=1)
    rows[2].update(indexCount=count, firstIndex=count, omittedClusters=1)
    plan = dict(planSha256="a"*64, bufferSha256="b"*64, ranges=rows)
    report = dict(schema="RVX.Gorge.ClusterReplay.v1", valid=True, mode="replay", planSha256=plan["planSha256"],
                  bufferSha256=plan["bufferSha256"], ranges=deepcopy(rows),
                  selectedBytes=2*count*4, meshSlot=400, meshGeneration=1, sourceRevision=4, contentRevision=79,
                  uploadCompletion=50, originalBuffer=101, selectedBuffer=205, frames=1, draws=4)
    return plan, report


def rows(plan, report, phase="replay"):
    args = [
        (66, 211, "full-range", 0),
        (67, 212, "control", 0),
        (68, 211, "selected", 1),
        (70, 211, "selected", 2),
    ]
    result = []
    for node, mesh, decision, row in args:
        original = report["originalBuffer"] if mesh == 211 else 312
        submitted = capture.TARGETS[mesh]
        selected, first = original, 0
        if phase == "source" and mesh == 211:
            decision = "source"
        if decision == "selected":
            submitted, first, selected = plan["ranges"][row]["indexCount"], plan["ranges"][row]["firstIndex"], 205
        result.append(dict(frame=6, completion=55, node=node, mesh=mesh, materialSlot=453 if mesh == 211 else 454,
                           meshSlot=report["meshSlot"] if mesh == 211 else 401, meshGeneration=report["meshGeneration"],
                           inputCount=capture.TARGETS[mesh], submittedCount=submitted, firstIndex=first,
                           originalBuffer=original, boundBuffer=selected, decision=decision, qualified=1, proofReused=0))
    return [{k:str(v) for k, v in d.items()} for d in result]


class ClusterReplay(unittest.TestCase):
    def test_cannot_reuse_proof_on_source_arm(self):
        plan, report = example()
        original = rows(plan, report, "source")
        original[0]["proofReused"] = "1"
        with self.assertRaisesRegex(ValueError, "Reused exclusion proof"):
            capture.check_draws(original, dict(report, mode="source"), plan, "source")

    def test_stable_ranges_and_same_buffer_id_only_for_replay(self):
        plan, report = example()
        a, counts = capture.check_draws(rows(plan, report), report, plan, "replay")
        self.assertGreater(a[6, 70]["firstIndex"], 0)
        self.assertEqual(counts, {"full-range":1, "control":1, "selected":2})
        _, counts = capture.check_draws(rows(plan, report, "source"), dict(report, mode="source"), plan, "source")
        self.assertEqual(counts, {"source":3, "control":1})

    def test_plan_rejects_aliases_misalignment_and_unproven_reduction(self):
        plan, _ = example()
        for field, value in (("firstIndex", 0), ("firstIndex", 900_001),
                             ("node", 68), ("indexCount", 0), ("omittedClusters", 0)):
            broken = deepcopy(plan["ranges"])
            broken[2][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                capture.ranges(broken)

    def test_host_rejects_drift_replay_alias_or_extra_historical_draw(self):
        plan, report = example()
        for field, value in (("bufferSha256", "c"*64), ("meshSlot", 3), ("selectedBuffer", 101),
                             ("uploadCompletion", 55), ("draws", 5)):
            with self.subTest(field=field), self.assertRaises(ValueError):
                capture.check_draws(rows(plan, report), dict(report, **{field:value}), plan, "replay")

    def test_actual_bound_buffer_and_nonzero_first_index_must_match(self):
        plan, report = example()
        for field, value in (("firstIndex", "0"), ("boundBuffer", "101"), ("submittedCount", "460416"),
                             ("materialSlot", "0"), ("meshGeneration", "2"), ("decision", "source")):
            broken = rows(plan, report)
            broken[-1][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                capture.check_draws(broken, report, plan, "replay")

    def test_projection_fallback_uses_the_whole_original_range(self):
        plan, report = example()
        runtime = rows(plan, report)
        runtime[-1].update(decision="projection-fallback", firstIndex="0", submittedCount="460416", boundBuffer="101")
        _, counts = capture.check_draws(runtime, report, plan, "replay")
        self.assertEqual(counts["projection-fallback"], 1)

    def test_audit_failure_keeps_a_result_and_still_attempts_other_arm(self):
        exe = capture.HOME/"fake-host"/"GorgeCluster.exe"
        argv = (exe, capture.HOME/"fake-plan"/"plan.bin", {"planSha256":"a"*64}, capture.HOME,
                {exe:"b"*64, capture.HOME/"fake-plan"/"result.json":"c"*64}, "x")
        with patch.object(Path, "mkdir"), patch.object(capture.os, "name", "nt"), \
             patch.object(capture, "preflight", return_value=argv), \
             patch.object(capture, "run_arm", side_effect=ValueError("Injected evidence failure")) as launch, \
             patch.object(capture, "verify_pins"), patch.object(capture.gorge, "revision", return_value="x"), \
             patch.object(capture, "write") as save:
            self.assertEqual(capture.run("hero", "fake-output", "fake-host", "fake-plan"), 1)
            self.assertEqual(launch.call_count, 2)
            path, doc = save.call_args.args
            self.assertEqual(path.name, "result.json")
            self.assertEqual(len(doc["errors"]), 2)
            self.assertFalse(doc["passed"])


if __name__ == "__main__":
    unittest.main()

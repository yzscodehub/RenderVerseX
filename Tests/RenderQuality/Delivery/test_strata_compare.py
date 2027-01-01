"""Synthetic failures for the cross-archive sampling comparison. No native launches."""
from copy import deepcopy
import json
import unittest
from unittest.mock import patch

import numpy as np

import strata_compare as compare


def inventory():
    expected = [(a, e) for a in compare.RAY_LIBS for e in compare.programs.ENTRIES] + [(compare.RESOLVE, "CSMain")]
    original = {}
    for i in range(170):
        a, entry = expected[i] if i < 17 else ("other", str(i))
        original[str(i)] = dict(asset=a, entry=entry, target="test", export=entry, defines=[],
                                keySha256=i, codeSha256=a, permutationSha256=i, reflectionSha256=i, runtimeIdentity=i)
    updated = deepcopy(original)
    for i in range(17):
        updated[str(i)]["runtimeIdentity"] += 200
        updated[str(i)]["codeSha256"] += "-new"
    return original, updated


def shot(error, passes):
    frames = [dict(tick=t, checks={}, error=dict(gates={"mae": passes}, passed=passes,
                   values={k: error for k in compare.audit.LIMITS})) for t in (118, 119, 120)]
    signal = [dict(tick=f["tick"], planes={k: dict(absoluteTileChange=error) for k in compare.energy.stages.STAGES})
              for f in frames]
    return dict(observations=dict.fromkeys(compare.ARMS), passed=passes,
                checks=dict(gatherObserveRawExact=True, inputsAndWork=True, observed=True, attributed=True),
                linear=[dict(before=compare.FULL, after=compare.BASE, frames=signal)],
                display=[dict(reference=a, trial=b, checks={}, passed=True, frames=frames, baselineOnly=b == compare.BASE)
                         for a, b in compare.capture.PAIRS])


class ComparisonTests(unittest.TestCase):
    def test_failed_audit_must_be_complete_and_registered(self):
        path = "build/RVXBatch01/control-energy-dx12.json"
        command = "python Tests/RenderQuality/Delivery/gi_energy.py --prefix control --backend dx12 --output " + path
        task = dict(id="control-energy-dx12", command=command, required=True, expectedArtifact=path)
        record = dict(verificationId=task["id"], command=command, result="failed", exitCode=1,
                      artifact=path, artifactSha256="a"*64)
        ledger = dict(features=[dict(id="gfx-24", verification=[task], evidence=[record])])
        report = dict(schema="RVX.SceneGIEnergy.v1", backend="dx12", prefix="control", evidenceComplete=True,
                      shots=dict.fromkeys(compare.energy.SHOTS), passed=False, errors=[], diagnosticOnly=True,
                      visualApproval=False, performanceQualification=False)
        with patch.object(compare, "checked_bytes", side_effect=lambda *args: json.dumps(report).encode()) as read:
            self.assertFalse(compare.registered("control", ledger)[0]["passed"])
            read.assert_called_once_with(compare.scene.ROOT/path, record["artifactSha256"])
            report["evidenceComplete"] = False
            with self.assertRaises(ValueError):
                compare.registered("control", ledger)
            report["evidenceComplete"] = True
            record["exitCode"] = 0
            with self.assertRaises(ValueError):
                compare.registered("control", ledger)

    def test_summary_cannot_replace_native_replay(self):
        rebuilt = dict(prefix="p", backend="dx12", shots={"x": {"passes": {4: [], 13: []}}}, passed=False)
        stored = json.loads(json.dumps(rebuilt))
        stored["passed"] = True
        with patch.object(compare, "registered", return_value=(stored, "pin")), \
             patch.object(compare.energy, "collect", side_effect=lambda d: d.update(rebuilt)):
            with self.assertRaisesRegex(ValueError, "differs: passed"):
                compare.reproduce("p", {})

    def test_programs_must_change_exactly_the_expected_exports(self):
        old, new = inventory()
        self.assertTrue(compare.program_delta(old, new)["passed"])
        for key in ("0", "16"):
            self.assertFalse(compare.program_delta(old, {**new, key: old[key]})["passed"])
        for key, field in (("0", "reflectionSha256"), ("16", "entry"), ("169", "runtimeIdentity")):
            changed = deepcopy(new)
            changed[key][field] = "unexpected"
            self.assertFalse(compare.program_delta(old, changed)["passed"])

    def test_quad_checks_do_not_merge_donor_and_target(self):
        a = {k: np.zeros(3, dtype=np.uint16) for k in
             ("ids", "positions", "diagonal", "masked", "donors", "held", "estimate")}
        for key in a:
            delta = compare.sample_checks(a, {**a, key: a[key]+1})
            self.assertEqual([k for k, v in delta.items() if not v], [key])

    def test_full_control_requires_work_raw_and_final_image(self):
        row = dict.fromkeys(compare.repeat.ORDER + compare.repeat.IDENTITY, 0)
        row.update(tick=118, frameSequence=500, imageSha256="a", linear={"raw": {"plane": "base"}},
                   sceneGI={"sampling": dict.fromkeys((*compare.audit.CANDIDATES, "flags", "version", "samples"), 1)})
        work = dict(directions=10, physicalFallback=0, sharedReceivers=0, tracedReceivers=10, segmentLimit=64)
        for key, change in (("work", {}), ("raw", {"linear": {"raw": {"plane": "changed"}}}),
                            ("rgb8", {"imageSha256": "b"})):
            other = dict(work, physicalHits=1) if key == "work" else work
            with patch.object(compare.audit, "matched_frame", return_value=[]), \
                 patch.object(compare.capture, "work", side_effect=[work, other]):
                f = compare.match_frame(compare.FULL, row, {**row, **change}, None, None)
                self.assertFalse(f["checks"][key] or f["passed"])

    def test_plan_material_fallback_and_adaptive_bits_are_independent(self):
        row = dict.fromkeys(compare.repeat.ORDER + compare.repeat.IDENTITY, 0)
        sampling = dict.fromkeys((*compare.audit.CANDIDATES, "flags", "version", "samples"), 1)
        sampling.update(gather={"probeRays": 5, "fallbackRays": 7}, adaptive={"sourceFrame": 2, "safeQuads": 1})
        row.update(tick=118, frameSequence=3, imageSha256="a", linear={"raw": {"plane": "base"}},
                   sceneGI={"sampling": sampling}, adaptiveResult=dict(seed=2, plan="plan", map="m"),
                   pairEvidence=dict(pairs="a", count=1, donorSha256="d"))
        sample = {k: np.zeros(3, dtype=np.uint16) for k in
                  ("ids", "positions", "diagonal", "masked", "donors", "held", "estimate")}
        words = np.zeros((2, 8), dtype=np.uint32)
        work = dict(directions=10, physicalFallback=6, sharedReceivers=2, tracedReceivers=7,
                    segmentLimit=64, probeRays=5, fallbackRays=7)
        for word, check in ((3, "plan128"), (0, "fallbackMask"), (7, "decisions"), (None, "fallbackRays")):
            trial = words.copy()
            if word is not None:
                trial[1, word] ^= 1
            after = dict(work, probeRays=9, fallbackRays=8 if word is None else 7)
            with patch.object(compare.audit, "matched_frame", return_value=[]), \
                 patch.object(compare.capture, "work", side_effect=[work, after]):
                f = compare.match_frame(compare.OBSERVE, row, row, (words, sample), (trial, sample))
                self.assertFalse(f["checks"][check] or f["passed"])
                self.assertTrue(f["checks"]["planCounts"] and f["checks"]["samples"])

    def test_host_change_keeps_report_but_blocks_attribution(self):
        programs = inventory()
        captures = dict.fromkeys(compare.energy.SHOTS, shot(.1, True))
        inputs = [(dict(executableSha256=key, packages={}), captures, shaders)
                  for key, shaders in zip(("before", "after"), programs, strict=True)]
        result = dict(before="old", after="new", shots={})
        with patch.object(compare, "checked_bytes", return_value=b"{}"), \
             patch.object(compare, "reproduce", side_effect=inputs), \
             patch.object(compare, "match_arm", return_value={"passed": True}):
            compare.collect(result)
        self.assertTrue(result["evidenceComplete"])
        self.assertFalse(result["inputChecks"]["host"] or result["comparable"] or result["passed"])
        self.assertIsNone(result["shots"]["hero-room"]["improved"])

    def test_improvement_is_separate_from_comparability_and_quality(self):
        old, new = shot(3.0, False), shot(2.0, False)
        with patch.object(compare, "match_arm", return_value={"passed": True}):
            result = compare.compare_shot("x", old, new, True)
            self.assertTrue(result["comparable"] and result["improved"])
            self.assertFalse(result["passed"])
            self.assertIsNone(compare.compare_shot("x", old, new, False)["improved"])
            new["checks"]["gatherObserveRawExact"] = False
            self.assertFalse(compare.compare_shot("x", old, new, True)["comparable"])
            new = shot(.1, True)
            self.assertTrue(compare.compare_shot("x", old, new, True)["passed"])


if __name__ == "__main__":
    unittest.main()

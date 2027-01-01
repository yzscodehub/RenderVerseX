"""Replay synthetic donor packets, exact decision bits and independently drifting sources."""
from copy import deepcopy
import unittest
from unittest.mock import patch

import numpy as np

import adaptive_guard as check
from test_adaptive_capture import synthetic


def fixture(guarded=False):
    # Two rejected groups share one decision word, including its highest pair.
    # A third, masked group keeps a single positive subnormal in each donor.
    words = np.zeros((2, 8), dtype="<u4")
    records = np.zeros(3, dtype=check.pairs.RECORD)
    records["id"] = [0, 15, 17]
    records["rgba"][:, :, 3] = 0x3c00
    for i, group in enumerate(records["id"].tolist()):
        tile, q = divmod(group, 16)
        words[tile, 4+q//8] |= (6 if i == 2 else 5) << (4*(q%8))
        decision = 2 if guarded and i != 2 else 3
        words[tile, 6] |= decision << (2*q)
    words[1, 7] = (1 << 1) | (1 << 17)
    rgba = records["rgba"]
    rgba[0, 0, :3] = 0x8000
    rgba[0, 1:3, :3] = 0x3c00
    rgba[1, 3, 0] = 1
    rgba[2, 1, 0] = rgba[2, 2, 1] = 1
    rgba[2, 3, 0] = 0x3800
    if guarded:
        records = records[2:]
    return words, check.pairs.extract(records.tobytes(), words)


def observation(guarded):
    state = synthetic(check.OBSERVE)
    maps, samples = [], []
    for row in state["frames"]:
        row["imageSha256"] = "f"*64
        row["adaptiveResult"].update(tick=row["tick"]-1, request=row["requestId"], seed=row["tick"]+123,
                                     previous=row["frameSequence"]-1)
        data, sample = fixture(guarded)
        maps.append(data)
        samples.append(sample)
    return state, maps, samples


def controls(dark, drift=False):
    # The guarded fixture's sole remaining safe pair is bright. Reuse
    # that input on both sides to construct a valid no-transition control.
    before, after = observation(True), observation(True)
    if dark:
        before[1][0], before[2][0] = fixture(False)
    if drift:
        after[0]["frames"][0]["adaptiveResult"]["raw"] = "d"*64
    frames = check.pair_frames(before, after)
    passed = all(f["passed"] for f in frames)
    return dict(frames=frames, strictPairPassed=passed, passed=passed, evidenceComplete=True, errors=[],
                before=dict(independentLaunchPassed=True), after=dict(rulePassed=True, independentLaunchPassed=True))


def programs():
    def stage(asset, entry):
        return dict(asset=asset, entry=entry, export=entry, target="lib_6_3", defines=[], runtimeIdentity="old",
                    **{k: "old" for k in check.programs.FIELDS})
    result = {str(i): stage("unrelated", "other") for i in range(165)}
    result["plan"] = stage(check.programs.ADAPTIVE_PLAN, "CSMain")
    for name in check.programs.ENTRIES:
        result[name] = stage(check.programs.ADAPTIVE, name)
    new = deepcopy(result)
    for name in check.programs.ENTRIES:
        new[name].update(codeSha256="candidate", runtimeIdentity="updated")
    return result, new


class GuardTests(unittest.TestCase):
    def test_one_export_from_a_third_library_is_rejected_on_either_side(self):
        before, after = programs()
        for inventory in (before, after):
            with patch.dict(inventory["DiffuseGIClosestHit"], codeSha256="third"), \
                    self.assertRaisesRegex(ValueError, "Mixed .* adaptive library"):
                check.verify_programs(before, after)

    def test_bright_only_does_not_exercise_the_guard_even_when_replay_passes(self):
        bright = controls(False)
        self.assertTrue(all(f["passed"] for f in bright["frames"]))
        result = check.summarize_backend([bright])
        self.assertTrue(result["strictPairPassed"] and result["rulePassed"])
        self.assertFalse(result["darkCoveragePassed"] or result["passed"])
        for category in ("oneDark", "bothDark"):
            self.assertEqual(result["darkCoverage"][category],
                             dict(predicted=0, actual=0, verified=0, covered=False))

    def test_only_drifted_frame_has_dark_samples(self):
        drifted = controls(True, drift=True)
        self.assertIsNone(drifted["frames"][0]["replay"])
        result = check.summarize_backend([drifted])
        self.assertEqual(result["pairableFrames"], 2)
        self.assertFalse(result["darkCoveragePassed"] or result["passed"])
        result = check.summarize_backend([drifted, controls(True)])
        for category in ("oneDark", "bothDark"):
            self.assertEqual(result["darkCoverage"][category],
                             dict(predicted=1, actual=1, verified=1, covered=True))
        self.assertTrue(result["darkCoveragePassed"])
        self.assertFalse(result["strictPairPassed"] or result["passed"])

    def test_coverage_cannot_be_borrowed_from_another_backend(self):
        def inspect(prefixes, api, shot, products, ledger):
            return controls(api == "dx12")

        report = dict(before="old", after="new", backends={}, errors=[])
        with patch.object(check, "checked_bytes", return_value=b"{}"), \
                patch.object(check, "packages", return_value=dict(archives=["old", "new"])), \
                patch.object(check.first, "product", side_effect=lambda p, *_: dict(archiveSha256=p)), \
                patch.dict(check.capture.SHOTS, {"window": "rainfall-gorge"}, clear=True), \
                patch.object(check, "inspect_shot", inspect):
            check.collect(report)
        self.assertTrue(report["evidenceComplete"] and report["strictPairPassed"])
        self.assertTrue(report["backends"]["dx12"]["passed"])
        self.assertFalse(report["backends"]["vulkan"]["passed"])
        self.assertFalse(report["darkCoveragePassed"] or report["passed"])

    def test_only_four_adaptive_exports_can_change(self):
        before, after = programs()
        self.assertEqual(check.verify_programs(before, after)["unchangedRuntimeIdentities"], 166)
        for name, mutation in (("0", dict(runtimeIdentity="drift")), ("plan", dict(codeSha256="different")),
                               ("DiffuseGIRayGen", dict(codeSha256="old")),
                               ("DiffuseGIMiss", dict(reflectionSha256="changed")),
                               ("DiffuseGIAnyHit", dict(defines=["other"])),
                               ("DiffuseGIClosestHit", dict(entry="DiffuseGIMiss"))):
            with self.subTest(name=name), patch.dict(after[name], mutation), self.assertRaises(ValueError):
                check.verify_programs(before, after)
        del before["0"], after["0"]
        with self.assertRaises(ValueError):
            check.verify_programs(before, after)

    def test_dark_is_an_entire_donor_not_a_zero_channel_or_signed_zero(self):
        _, original = fixture()
        _, guarded = fixture(True)
        self.assertEqual(check.dark_count(original).tolist(), [2, 1, 0])
        row = dict(tick=120, pairEvidence=dict(passed=True))
        self.assertEqual(check.rule(original, row)["zeroDonorQuads"], 2)
        self.assertTrue(check.rule(guarded, row)["passed"])
        stats = check.classify([original])
        self.assertEqual((stats["oneDark"], stats["bothDark"], stats["predictedSafe"]), (1, 1, 1))
        self.assertEqual(stats["originalSites"]["pixels"], 6)
        self.assertEqual(stats["dark"]["all"]["actualEnergy"], 6.0)
        self.assertEqual(stats["bothDarkSites"]["all"]["actualEnergy"], 6.0)
        self.assertEqual(stats["oneDarkSites"]["all"]["actualEnergy"], 0.0)
        self.assertEqual(stats["kept"]["all"]["actualEnergy"], .5)
        self.assertEqual(stats["originalSites"]["originalError"], -6.5)
        self.assertEqual(stats["originalSites"]["removedError"], -6.0)
        self.assertEqual(stats["originalSites"]["predictedRemainingError"], -.5)
        self.assertEqual(stats["originalSites"]["predictedRelativeChange"], -.5/6.5)
        self.assertFalse(stats["dark"]["masked"]["observed"])
        self.assertFalse(stats["kept"]["opaque"]["observed"])

    def test_replay_binds_every_bit_including_rejected_groups_and_both_diagonals(self):
        before, old = fixture()
        after, new = fixture(True)
        replay = check.replay(before, after, old, new)
        self.assertTrue(replay["passed"])
        self.assertEqual(replay["predictedRejected"], 2)
        self.assertEqual(replay["observedRejectedFromOldSafe"], 2)
        for word, shift in ((0, 30), (3, 0), (4, 4), (5, 28), (6, 0), (6, 30), (7, 15), (7, 31)):
            changed = after.copy()
            changed[0, word] ^= 1 << shift
            with self.subTest(word=word, shift=shift):
                self.assertFalse(check.replay(before, changed, old, new)["passed"])
        for field in ("ids", "masked", "diagonal", "held", "donors"):
            changed = deepcopy(new)
            changed[field].flat[0] = 0 if field in ("masked", "diagonal") else 9
            with self.subTest(field=field):
                self.assertFalse(check.replay(before, after, old, changed)["passed"])

    def test_drift_is_not_reclassified_as_policy_failure_or_success(self):
        before, after = observation(False), observation(True)
        first = after[0]["frames"][0]
        second = after[0]["frames"][1]
        for target, changes in ((first["adaptiveResult"], dict(raw="2"*64)),
                                (first["adaptiveResult"], dict(plan="3"*64)),
                                (first["adaptiveResult"], dict(seed=0)),
                                (first, dict(sourceSceneRevision=2)),
                                (first["diffuseGI"], dict(hits=100))):
            with self.subTest(changes=changes), patch.dict(target, changes):
                drifted, paired, _ = check.pair_frames(before, after)
                self.assertFalse(drifted["passed"] or drifted["pairable"])
                self.assertIsNone(drifted["replay"])
                self.assertTrue(paired["passed"])
        after[1][0][0, 0] ^= 1
        after[1][1][0, 6] ^= 1
        second["adaptiveResult"]["map"] = "e"*64
        drifted, failed, passed = check.pair_frames(before, after)
        self.assertFalse(drifted["pairable"])
        self.assertTrue(failed["pairable"] and not failed["passed"])
        self.assertTrue(passed["passed"])

    def test_empty_population_has_no_rule_credit(self):
        empty = check.pairs.extract(b"", np.zeros((2, 8), dtype="<u4"))
        self.assertFalse(check.rule(empty, dict(tick=119, pairEvidence=dict(passed=True)))["passed"])
        self.assertFalse(check.classify([empty])["all"]["all"]["observed"])

    def test_complete_independent_drift_is_distinct_from_missing_input(self):
        def version(prefix, api, shot, product, ledger, guarded):
            state = observation(guarded)
            if guarded:
                state[0]["frames"][1]["adaptiveResult"]["raw"] = "d"*64
            return dict(evidenceComplete=True, passed=True, errors=[]), state

        with patch.object(check, "observe_version", version):
            result = check.inspect_shot(["old", "new"], "vulkan", "window", [{}, {}], {})
            self.assertTrue(result["evidenceComplete"] and result["matchedReplayPassed"])
            self.assertFalse(result["passed"] or result["strictPairPassed"])
            self.assertEqual(result["driftTicks"], [899])
        with patch.object(check.capture, "capture", side_effect=ValueError("missing study")):
            result = check.inspect_shot(["old", "new"], "dx12", "window", [{}, {}], {})
            self.assertFalse(result["evidenceComplete"])
            self.assertTrue(result["errors"])


if __name__ == "__main__":
    unittest.main()

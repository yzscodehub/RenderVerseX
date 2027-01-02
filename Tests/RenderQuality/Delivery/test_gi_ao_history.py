"""Offline controls for ordered and asynchronously delivered Gorge AO readbacks."""
from copy import deepcopy
import json
import unittest
from unittest.mock import patch

import numpy as np

import gi_ao_history as audit


def sha(index):
    return f"{index:064x}"


def constants(enabled=True):
    data = np.zeros(64, dtype="<f4")
    data[:4] = (2560, 1440, 1/2560, 1/1440)
    data[7] = 1.
    data[19] = float(enabled)
    data[32:] = np.tile(np.eye(4).ravel(), 2)
    return data.tobytes().hex()


def planes(tick, enabled=True):
    data = {name: sha(10000+i) for i, name in enumerate(audit.PLANES)}
    data.update(preparedDepth=sha(1000+tick), temporalVisibility=sha(2000+tick),
                previousDepth=sha(999+tick) if enabled else audit.ZERO,
                previousVisibility=sha(1999+tick) if enabled else audit.ZERO)
    return data


def line(tick, start=401, enabled=True, **changes):
    data = planes(tick, enabled)
    data.update(changes)
    prefix = f"[00:23:44] [RENDER] [info] RVX_AOPATH frame={start+tick-1} tick={tick} data={constants(enabled)}"
    return (prefix+"".join(f" {key}={value}" for key, value in data.items())).encode()


def tail(start=401):
    result = []
    for tick in (898, 899, 900):
        textures = {k: dict(plane=v) for k, v in planes(tick).items()}
        textures["gbuffer1"] = textures.pop("normal")
        textures["gbuffer0"] = dict(plane=sha(99999))
        result.append(dict(tick=tick, requestId=tick-897, frameSequence=start+tick-1,
                           aoConstants=audit.ao.constants(constants()), ao=textures))
    return result


class AOPathTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lines = [line(t, enabled=t != 1) for t in range(1, 898)]
        cls.log = b"\n".join(cls.lines)
        cls.reference = audit.timeline(cls.log, tail())[0]

    def test_out_of_order_completions_and_late_warmup_are_not_formal_ticks(self):
        warm = line(1, start=400, enabled=False)
        records = self.lines[1::2]+self.lines[::2]+[warm]
        path, info = audit.timeline(b"\n".join(records), tail())
        self.assertEqual(path, self.reference)
        self.assertEqual(info["warmup"]["frames"], 1)
        self.assertIsNone(info["warmup"]["bridgeToFormal"]["passed"])
        self.assertEqual(info["disabledTicks"], [1])
        self.assertEqual((info["observedLinks"], info["matchedLinks"]), (899, 899))
        self.assertTrue(info["linksValid"] and info["bridge897To898"]["passed"])
        self.assertTrue(info["startReset"] and info["all899Observed"] and info["all899Matched"])
        self.assertTrue(info["independentChain"])
        self.assertEqual(path[897]["planes"]["normal"], planes(898)["normal"])
        self.assertEqual(path[897]["frame"], 1298)
        self.assertIsNone(info["initial"]["passed"])

    def test_unobserved_first_previous_is_not_verified_and_warmup_is_separate(self):
        entries = [line(1), *self.lines[1:]]
        _, info = audit.timeline(b"\n".join(entries), tail())
        self.assertTrue(info["initial"]["enabled"])
        self.assertFalse(info["initial"]["observed"])
        self.assertIsNone(info["initial"]["passed"])
        self.assertEqual(info["observedLinks"], 899)
        self.assertFalse(info["startReset"] or info["independentChain"])
        warm = line(1, start=400, enabled=False, preparedDepth=sha(1000), temporalVisibility=sha(2000))
        _, info = audit.timeline(b"\n".join([warm, *entries]), tail())
        self.assertTrue(info["warmup"]["bridgeToFormal"]["passed"])
        self.assertTrue(info["linksValid"] and info["all899Matched"])
        self.assertFalse(info["startReset"] or info["independentChain"])
        self.assertIsNone(info["initial"]["passed"])
        _, info = audit.timeline(b"\n".join([line(1, start=400, enabled=False), *entries]), tail())
        self.assertFalse(info["linksValid"] or info["warmup"]["bridgeToFormal"]["passed"])

    def test_duplicate_frame_and_bad_width_case_or_tag_are_rejected(self):
        record = self.lines[1]
        for bad in (record+b"\n"+record, record[:-1], record.replace(b"normal=", b"normal=A"),
                    record.replace(b"data=", b"data=0"), record.replace(b"frame=402", b"frame=0"),
                    record.replace(b"tick=2 ", b"tick=898 "), record.replace(b"velocity=", b"normal="),
                    record.replace(b"data=", b"unknown="), record.replace(b"frame=402", b"frame="+b"9"*25)):
            with self.subTest(record=bad[:80]), self.assertRaises(ValueError):
                audit.decode(bad)

    def test_gap_or_alias_cannot_be_filled_by_another_tick_or_duplicate_warmup(self):
        for data in (self.lines[:-1], [line(1, start=400), *self.lines[1:]],
                     [*self.lines[:49], line(49, start=402), *self.lines[50:]],
                     [*self.lines[:-1], line(897, start=402)]):
            with self.assertRaises(ValueError):
                audit.timeline(b"\n".join(data), tail())
        for key, value in (("frameSequence", 1302), ("tick", 900), ("requestId", 3)):
            rows = tail()
            rows[1][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                audit.timeline(self.log, rows)
        with self.assertRaises(ValueError):
            audit.timeline(self.log, tail()[:-1])

    def test_disabled_reads_require_both_sentinels_and_never_create_a_link(self):
        for key in audit.ao.PREVIOUS:
            for enabled in (False, True):
                with self.subTest(key=key, enabled=enabled), self.assertRaises(ValueError):
                    audit.decode(line(57, enabled=enabled, **{key: audit.ZERO if enabled else sha(42)}))
        for k in ("normal", "velocity", *audit.ao.AO):
            with self.subTest(field=k), self.assertRaises(ValueError):
                audit.decode(line(25, **{k: audit.ZERO}))
        revised = self.lines.copy()
        revised[399] = line(400, enabled=False)
        path, info = audit.timeline(b"\n".join(revised), tail())
        self.assertEqual(info["disabledTicks"], [1, 400])
        self.assertEqual((info["observedLinks"], info["matchedLinks"]), (898, 898))
        self.assertTrue(info["linksValid"])
        self.assertTrue(info["startReset"])
        self.assertFalse(info["all899Observed"] or info["all899Matched"] or info["independentChain"])
        diff = audit.differences(self.reference, path)
        self.assertEqual(diff["fields"]["filterParams"]["first"], 400)
        self.assertEqual(diff["groups"]["historyState"]["intervals"], [[400, 400]])
        self.assertEqual(diff["comparableHistory"]["count"], 898)
        self.assertEqual(diff["groups"]["priorAO"]["count"], 0)
        self.assertFalse(diff["passed"])

    def test_skipped_history_is_not_compared_to_real_bytes_even_if_output_changes(self):
        trial = deepcopy(self.reference)
        trial[400] = audit.decode(line(401, enabled=False, temporalVisibility=sha(875)))[0]
        for a, b in ((self.reference, trial), (trial, self.reference)):
            diff = audit.differences(a, b)
            self.assertFalse(diff["passed"])
            self.assertEqual(diff["groups"]["historyState"]["count"], 1)
            self.assertEqual(diff["groups"]["temporal"]["count"], 1)
            for k in audit.ao.PREVIOUS:
                self.assertEqual(diff["fields"][k]["count"], 0)
            for k in ("incomingAndOutgoingVisibility", "incomingVisibilityAlone", "incomingWithoutOutgoingVisibility"):
                self.assertEqual(diff[k]["count"], 0)

    def test_failing_links_are_retained_across_compact_full_boundary(self):
        lines = self.lines.copy()
        lines[243] = line(244, previousDepth=sha(875))
        rows = tail()
        rows[0]["ao"]["previousVisibility"]["plane"] = sha(875)
        rows[2]["ao"]["previousDepth"]["plane"] = sha(875)
        _, info = audit.timeline(b"\n".join(lines), rows)
        self.assertEqual([v["toTick"] for v in info["failures"]], [244, 898, 900])
        self.assertTrue(info["all899Observed"])
        self.assertFalse(info["all899Matched"] or info["independentChain"])
        self.assertFalse(info["linksValid"] or info["bridge897To898"]["passed"])
        self.assertFalse(info["bridge897To898"]["checks"]["previousVisibility"])
        self.assertTrue(info["bridge897To898"]["checks"]["previousDepth"])

    def test_early_changes_and_temporal_intervals_survive_a_matching_endpoint(self):
        path = deepcopy(self.reference)
        for tick in (3, 4, 5, 100, 101):
            path[tick-1]["planes"]["temporalVisibility"] = sha(890)
            path[tick]["planes"]["previousVisibility"] = sha(890)
        path[5]["planes"]["normal"] = sha(880)
        path[6]["planes"]["vertical"] = sha(880)
        path[8]["fields"]["previousInverseViewProjection"] = sha(775)
        path[8]["constants"] = sha(565)
        diff = audit.differences(self.reference, path)
        self.assertFalse(diff["passed"])
        self.assertEqual(diff["groups"]["ao"]["first"], 3)
        self.assertEqual(diff["groups"]["priorAO"]["first"], 4)
        self.assertEqual(diff["groups"]["geometry"]["first"], 6)
        self.assertEqual(diff["groups"]["spatial"]["first"], 7)
        self.assertEqual(diff["firstChanges"]["constants"]["constantFields"], ["previousInverseViewProjection"])
        self.assertEqual(diff["groups"]["temporal"]["intervals"], [[3, 5], [100, 101]])
        self.assertEqual(diff["temporalOutputAlone"]["intervals"], [[3, 3], [100, 100]])
        self.assertEqual(diff["incomingAndOutgoingVisibility"]["count"], 3)
        self.assertEqual(diff["incomingWithoutOutgoingVisibility"]["count"], 2)
        self.assertEqual(diff["incomingVisibilityAlone"]["count"], 1)

    def test_local_absolute_sequences_do_not_override_tick_and_content(self):
        b = deepcopy(self.reference)
        for r in b:
            r["frame"] += 10
        self.assertTrue(audit.differences(self.reference, b)["passed"])
        b[7]["constants"] = sha(42)
        with self.assertRaises(ValueError):
            audit.differences(self.reference, b)

    def test_matching_warmup_carry_and_identical_runs_cannot_pass_without_epoch_reset(self):
        warm = line(1, start=400, enabled=False, preparedDepth=sha(1000), temporalVisibility=sha(2000))
        path, info = audit.timeline(b"\n".join([warm, line(1), *self.lines[1:]]), tail())
        self.assertTrue(info["warmup"]["bridgeToFormal"]["passed"] and info["linksValid"])
        def read(_, i, *args):
            return (dict(run=i, studySha256=i, launchSha256=i, longHistory=info, frames=[]), [], []), path
        def compare(a, b):
            return dict(reference=a[0]["run"], trial=b[0]["run"], passed=True, frames=[dict(checks=dict(rgb8=True))]*3)
        result = dict(prefix="example", count=3, comparisons=[])
        with patch.object(audit, "checked_bytes", return_value=b"{}"), \
             patch.object(audit.ao.capture.first, "product", return_value=dict(archiveSha256="a", executableSha256="b")), \
             patch.object(audit, "read", side_effect=read), patch.object(audit.ao, "compare", side_effect=compare):
            audit.collect(result)
        self.assertTrue(result["evidenceComplete"] and result["history"]["all899Matched"])
        self.assertFalse(result["history"]["startReset"] or result["history"]["valid"] or result["passed"])
        for pair in result["comparisons"]:
            self.assertTrue(pair["path"]["passed"] and pair["terminal"]["passed"])
            self.assertFalse(pair["passed"])

    def test_all_pairs_preserve_terminal_failure_independently_of_early_differences(self):
        def read(_, i, *args):
            path = deepcopy(self.reference)
            if i == 1:
                path[19]["planes"]["horizon"] = sha(44)
            history = audit.chain(path)
            history.update(linksValid=True, independentChain=True, bridge897To898=dict(passed=True))
            return (dict(run=i, studySha256=i, launchSha256=i, longHistory=history, frames=[]), [], []), path
        def compare(a, b):
            i, j = a[0]["run"], b[0]["run"]
            ok = (i, j) != (3, 4)
            return dict(reference=i, trial=j, passed=ok, frames=[dict(checks=dict(rgb8=ok))]*3)
        result = dict(prefix="example", count=4, comparisons=[])
        host = dict(archiveSha256="index", executableSha256="host")
        with patch.object(audit, "checked_bytes", return_value=b"{}"), \
             patch.object(audit.ao.capture.first, "product", return_value=host), \
             patch.object(audit, "read", side_effect=read), patch.object(audit.ao, "compare", side_effect=compare):
            audit.collect(result)
        self.assertTrue(result["evidenceComplete"] and result["history"]["valid"])
        self.assertFalse(result["passed"])
        self.assertEqual((result["pairCount"], result["pairTicks"], result["terminalPairFrames"]), (6, 5400, 18))
        self.assertEqual(result["changes"]["spatial"]["changedPairTicks"], 3)
        self.assertEqual(result["changes"]["spatial"]["multiplePairs"]["count"], 1)
        self.assertEqual(result["terminalFailedChecks"]["rgb8"], 3)
        self.assertTrue(result["comparisons"][-1]["path"]["passed"])
        self.assertFalse(result["comparisons"][-1]["terminal"]["passed"])
        json.dumps(result, allow_nan=False)


if __name__ == "__main__":
    unittest.main()

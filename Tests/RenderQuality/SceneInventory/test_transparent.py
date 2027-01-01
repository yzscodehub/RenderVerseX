"""Offline tests for ordered projection evidence. No build tree or native launches."""
import unittest

import transparent as probe


LINE = (probe.MARKER + "staged 1 0 9440208456169062139 2 "
        "-1 1065353216 42 1 12 3 15 2 9 9 1935977541405618918 "
        "0 1101004800 4611686018427387915 0 14 1 16 1 10 10 5184264044030934452")


def line_for(*rows):
    encoded = [dict(row, sortKey=probe.sort_key(row)) for row in rows]
    value = probe.mix([len(rows), *(r["sortKey"] for r in encoded)])
    return (probe.MARKER + f"staged 2 0 {value} {len(rows)} " +
            " ".join(str(r[k]) for r in encoded for k in probe.FIELDS))


class ProjectionTests(unittest.TestCase):
    def setUp(self):
        self.record = probe.decode(LINE)
        self.a, self.b = self.record["draws"]
        self.order = self.record["hash"]

    def test_same_hash_same_records_including_negative_priority(self):
        self.assertEqual(self.a["priority"], -1)
        self.assertEqual(self.b["objectId"], (1 << 62) + 11)
        text = LINE + "\n" + line_for(self.a, self.b)
        result = probe.final_projection(text, self.order, 2, 2)
        self.assertEqual(result["recordingCount"], 2)
        self.assertEqual(result["frameSequence"], 2)
        self.assertEqual(result["draws"], [self.a, self.b])

    def test_every_word_is_bound(self):
        for index in range(3, len(LINE.split())):
            with self.subTest(index=index), self.assertRaises(ValueError):
                fields = LINE.split()
                fields[index] = str(int(fields[index]) + 1)
                probe.decode(" ".join(fields))
        for line in (LINE+" 3", LINE.rsplit(" ", 1)[0], "unexpected "+LINE):
            with self.assertRaises(ValueError):
                probe.decode(line)

    def test_exact_frame_rejects_ambiguous_or_unrelated_records(self):
        later = line_for(self.a)
        for log, count in (("", 2), (LINE, 1), ("log intrusion\n"+LINE, 2),
                           (LINE+"\n"+LINE, 2), (later+"\n"+LINE, 2),
                           (LINE.replace("staged 1", "staged 0"), 2), (later, 2)):
            with self.assertRaises(ValueError):
                probe.final_projection(log, self.order, count, 1)
        self.assertEqual(probe.final_projection(LINE+"\n"+later, self.order, 2, 1)["draws"],
                         [self.a, self.b])
        with self.assertRaises(ValueError):
            probe.final_projection(LINE+"\n"+later, self.order, 2, 2)

    def test_valid_hash_alone_does_not_prove_sort(self):
        for rows in ((self.b, self.a), (self.a, self.a), (self.a | dict(depthBits=0x7fc00000),),
                     (self.a | dict(priority=2**31),), (self.a | dict(objectIndex=11),),
                     (self.a | dict(objectId=0),)):
            with self.assertRaises(ValueError):
                probe.decode(line_for(*rows))
        same_priority = self.a | dict(priority=0)
        probe.decode(line_for(self.b, same_priority))
        with self.assertRaises(ValueError):
            probe.decode(line_for(same_priority, self.b))
        tie = self.a | dict(submesh=2)
        probe.decode(line_for(self.a, tie))
        with self.assertRaises(ValueError):
            probe.decode(line_for(tie, self.a))

    def test_resource_shift_is_not_order_change(self):
        rows = [dict(self.a, meshSlot=101, materialGeneration=102), self.b]
        result = probe.compare([self.a, self.b], rows)
        self.assertTrue(result["sameLogicalSequence"])
        self.assertFalse(result["sameTupleSequence"])
        self.assertEqual(result["changedOrdinals"], [])
        self.assertEqual(result["changedFields"]["meshSlot"], [0])
        self.assertEqual(result["changedFields"]["materialGeneration"], [0])
        self.assertEqual(result["changedFields"]["depthBits"], [])

    def test_correspondence_uses_logical_keys_not_positions(self):
        other = [self.b, dict(self.a, priority=1, depthBits=1)]
        result = probe.compare([self.a, self.b], other)
        self.assertFalse(result["sameLogicalSequence"])
        self.assertEqual(result["changedOrdinals"], [0, 1])
        self.assertEqual(result["changedFields"]["priority"], [0])
        self.assertEqual(result["changedFields"]["depthBits"], [0])
        self.assertEqual(result["changedFields"]["meshSlot"], [])

    def test_missing_or_duplicate_identities_stay_unresolved(self):
        for left, right in (([self.a], [self.b]), ([self.a, self.a], [self.a, self.a])):
            result = probe.compare(left, right)
            self.assertFalse(result["uniqueCorrespondence"])
            self.assertIsNone(result["changedFields"])
            self.assertIsNone(result["changedOrdinals"])

    def runs(self):
        return [dict(runId=f"run-{i}", rgb8=dict(differentPixels=0),
                     projected=dict(draws=[self.a.copy(), self.b.copy()], orderHash=self.order),
                     materialKeys=[dict(slot=12, generation=3, descriptor=101),
                                   dict(slot=14, generation=1, descriptor=202)]) for i in range(4)]

    def test_descriptor_association_follows_the_object_across_slot_changes(self):
        runs = self.runs()
        draws = runs[2]["projected"]["draws"]
        draws[0].update(materialSlot=14, materialGeneration=2)
        runs[2]["materialKeys"][0].update(slot=14, generation=2)
        runs[2]["materialKeys"].reverse()
        decoded = probe.decode(line_for(*draws))
        runs[2]["projected"].update(draws=decoded["draws"], orderHash=decoded["hash"])
        summary = probe.summarize(runs)
        self.assertTrue(summary["allLogicalSequencesMatch"])
        self.assertFalse(summary["allTupleSequencesMatch"])
        self.assertEqual(summary["distinctOrderHashes"], 2)
        self.assertEqual(summary["historicalAttribution"], "unresolved")

    def test_equal_descriptor_multiset_cannot_hide_an_object_swap(self):
        for index in range(4):
            runs = self.runs()
            keys = runs[index]["materialKeys"]
            keys[0]["descriptor"], keys[1]["descriptor"] = keys[1]["descriptor"], keys[0]["descriptor"]
            self.assertEqual(sorted(k["descriptor"] for k in keys), [101, 202])
            with self.subTest(index=index), self.assertRaisesRegex(ValueError, "Object/submesh descriptor"):
                probe.summarize(runs)

    def test_incomplete_or_ambiguous_descriptor_correspondence(self):
        runs = self.runs()
        with self.assertRaises(ValueError):
            probe.summarize(runs[:-1])
        runs[1]["runId"] = runs[0]["runId"]
        with self.assertRaises(ValueError):
            probe.summarize(runs)
        for change in ("missing", "generation", "duplicate", "identity"):
            run = self.runs()[0]
            keys = run["materialKeys"]
            if change == "missing":
                keys.pop()
            elif change == "generation":
                keys[0]["generation"] += 1
            elif change == "duplicate":
                keys.append(keys[0].copy())
            else:
                run["projected"]["draws"][1].update(objectId=self.a["objectId"], submesh=self.a["submesh"])
            with self.subTest(change=change), self.assertRaises(ValueError):
                probe.object_descriptors(run)

    def test_audit_rejects_an_unrelated_study_before_accessing_the_archive(self):
        with self.assertRaisesRegex(ValueError, "Wrong frozen projection study"):
            probe.audit_evidence("history02-trans-check-r2")

    def test_overlay_only_appends_the_frame_bound_observation(self):
        source = probe.SOURCE.read_text(encoding="utf-8-sig")
        result = probe.transform(probe.SOURCE, source)
        self.assertEqual(result.count("ObserveTransparentProjection("), 1)
        self.assertIn("ObserveTransparentProjection(context.identity, context.frameSnapshot->transparentDrawItems);",
                      result)
        self.assertEqual([line for line in result.splitlines()
                          if "ObserveTransparentProjection(" not in line and "TransparentOrder.inl" not in line],
                         source.splitlines())
        with self.assertRaises((RuntimeError, ValueError)):
            probe.transform(probe.SOURCE, source + source)


if __name__ == "__main__":
    unittest.main()

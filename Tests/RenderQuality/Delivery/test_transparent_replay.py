"""Offline controls for the Northline draw audit."""
import copy
import unittest
from unittest.mock import patch

import transparent_replay as replay


FRAME = 0x10000000B
ONE = 0x3f800000


def fixture(offset=0):
    bindings = [dict(materialSlot=slot+offset, materialGeneration=1, descriptorContentKey=2**63+slot,
                     parameterLayoutHash=133, textureEntryCount=slot%3, shadingModel=3 if slot >= 6 else 0,
                     frameSequence=FRAME, presentationSequence=FRAME, fallbackUsed=False,
                     surfacePathEligibility="ForwardTranslucency") for slot in range(8)]
    candidates = []
    for i in range(26):
        slot = {2:6, 15:7}.get(i, i%6)
        draw = dict(frame=FRAME, request=1, source=i, weighted=int(slot < 6), priority=0xffffffff,
                    depth=ONE+25-i, object=2**32+i, submesh=0, material=slot+offset, materialGen=1,
                    mesh=63, meshGen=1, primitive=i, objectIndex=i, descriptor=2**63+slot, layout=133,
                    textures=slot%3, first=42, count=18, base=-2, world=[ONE,0,0,0,ONE,0,0,0,ONE,i,0,0])
        draw["key"] = replay.sort_key(draw)
        candidates.append(draw)
    rows = sorted(candidates, key=lambda d: -d["weighted"])
    for i, row in enumerate(rows):
        row["ordinal"] = i
    return dict(runId=f"capture-{offset}", frame=FRAME, orderHash=replay.order_hash(candidates),
                draws=rows, bindings=bindings, imageSha256="b"*64)


def lines(rows):
    def line(draw):
        values = dict(draw, world=",".join(map(str, draw["world"])))
        return "[21:35:44] [RENDER] [debug] " + replay.MARK + " " + " ".join(
            f"{k}={values[k]}" for k in replay.FIELDS)
    return "\n".join(line(r) for r in rows)


def verify(shot):
    return replay.verify_draws(lines(shot["draws"]), FRAME, shot["orderHash"], shot["bindings"])


class ReplayTests(unittest.TestCase):
    def test_word_mix_and_signed_priority(self):
        record = dict(zip(replay.KEY, (0xffffffff, ONE, 4294967312, 3, 7, 1, 19, 2, 5, 5), strict=True))
        self.assertEqual(replay.sort_key(record), 8437005124597260853)
        self.assertEqual(replay.order_hash([record]), 4104917174513911278)
        self.assertLess(replay.comparator(record), replay.comparator(dict(record,priority=0)))
        self.assertLess(replay.comparator(record), replay.comparator(dict(record,depth=0xbf800000)))

    def test_stages_preserve_each_subsequence(self):
        shot = fixture()
        self.assertEqual(verify(shot), shot["draws"])
        self.assertNotEqual(shot["orderHash"], replay.order_hash(shot["draws"]))
        for name in ("missing", "extra", "reordered", "sameKey", "depth", "duplicateSource", "hash"):
            sample = copy.deepcopy(shot)
            rows = sample["draws"]
            if name == "missing":
                rows.pop()
            elif name == "extra":
                rows.append(rows[-1])
            elif name == "hash":
                sample["orderHash"] ^= 1
            elif name == "reordered":
                rows[0], rows[1] = rows[1], rows[0]
                rows[0]["ordinal"], rows[1]["ordinal"] = 0, 1
            elif name == "duplicateSource":
                rows[0]["source"] = 1
            else:
                if name == "depth":
                    rows[0]["depth"] = ONE
                else:
                    for field in replay.KEY:
                        rows[0][field] = rows[1][field]
                    rows[0].update(descriptor=rows[1]["descriptor"], textures=rows[1]["textures"])
                rows[0]["key"] = replay.sort_key(rows[0])
                sample["orderHash"] = replay.order_hash(sorted(rows, key=lambda r:r["source"]))
            with self.subTest(name=name), self.assertRaises(ValueError):
                verify(sample)

    def test_malformed_or_stale_payload(self):
        for field, value in (("frame",11), ("request",2), ("ordinal",1), ("weighted",0), ("key",2),
                             ("world",[0]*11), ("world",[0x7f800000]*12), ("depth",0x7fc00000),
                             ("descriptor",2**64), ("descriptor",1), ("layout",3), ("textures",3),
                             ("count",0), ("first",2**32-1), ("base",-2**31-1), ("base",2**31),
                             ("materialGen",0), ("meshGen",0), ("primitive",1), ("depth","01")):
            sample = fixture()
            sample["draws"][0][field] = value
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                verify(sample)
        line = lines(fixture()["draws"]).splitlines()[0]
        for bad in (line+" key=1",line.replace(" source="," unknown="),line.replace(" base=-2",""),
                    "copied: "+line, line.replace("request=1","request=+1")):
            with self.assertRaises(ValueError):
                replay.parse_line(bad)

    def test_disagreeing_material_receipts(self):
        for field,value in (("frameSequence",11), ("presentationSequence",11), ("fallbackUsed",True),
                            ("descriptorContentKey",1), ("shadingModel",3), ("materialSlot",1)):
            sample = fixture()
            sample["bindings"][0][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                verify(sample)

    def test_only_local_fields_can_explain_a_replay(self):
        a,b = fixture(), fixture(32)
        verify(b)
        result = replay.compare(a,b)
        self.assertTrue(result["reproducedByObservedLocalChanges"])
        self.assertEqual(result["changedLocalFields"], ["material"])
        self.assertEqual(result["singleFieldHashes"], {"material":b["orderHash"]})
        for field in replay.SIGNATURE:
            altered = copy.deepcopy(b)
            altered["draws"][0][field] = None
            self.assertNotIn("substitutedHash", replay.compare(a,altered))

    def test_missing_target_is_not_evidence_of_attribution(self):
        a,b = fixture(), fixture(32)
        with patch.object(replay, "TARGETS", (a["orderHash"], b["orderHash"])):
            other = fixture(63)
            result = replay.summarize([a]*5+[other], [a,b])
            self.assertFalse(result["localIdentityAttributionVerified"])
            self.assertEqual(result["missingHistoricalHashes"], [b["orderHash"]])
            self.assertEqual(result["otherHashRuns"], [other["runId"]])
            result = replay.summarize([a]*5+[b], [a,b])
            self.assertTrue(result["localIdentityAttributionVerified"])
            self.assertFalse(replay.summarize([a]*4+[b], [a,b])["evidenceComplete"])
            b["imageSha256"] = "a"*64
            self.assertFalse(replay.summarize([a]*5+[b], [a,b])["evidenceComplete"])


if __name__ == "__main__":
    unittest.main()

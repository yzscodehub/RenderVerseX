"""Synthetic selection logs and cross-process controls, using the J input fixtures."""
import unittest
from unittest.mock import patch

import gorge_plan_repeats as check
from test_gorge_inputs import SEED, evidence, log
from test_gorge_sampling import rgb


def fixture(arm):
    state,rows = evidence("window",arm)
    slots = {}
    for row in rows:
        request = row["request"]
        for i in range(4):
            slots[request,i] = dict(frame=row["frame"],request=request,tick=row["tick"],slot=i,
                flags=row["flags"],seed=row["seed"],constants=str(request)*64,plan=row["plan"],
                shared=row["shared"],gained=0,lost=0,first=4294967295,target=18+i)
    return state,rows,slots


def blob(rows,slots):
    selections = log(slots.values()).replace(b"RVX_SCENE_GI_INPUTS",b"RVX_SCENE_GI_SELECTION")
    return log(rows)+selections


class RepeatTests(unittest.TestCase):
    def test_twelve_entries_and_target_reuse_only_between_frames(self):
        for arm in check.ARMS:
            state,rows,slots = fixture(arm)
            doc = check.same_frame(blob(rows,slots),arm,state["frames"],SEED)
            self.assertTrue(doc["passed"])
            self.assertEqual([f["tick"] for f in doc["frames"]],[898,899,900])
            self.assertEqual([f["effectTick"] for f in doc["frames"]],[897,898,899])
            self.assertTrue(all(len(f["slots"]) == 4 for f in doc["frames"]))
            self.assertIsNone(doc["frames"][0]["slots"][0]["firstCellXY"])

    def test_queue_evidence_is_not_an_extra_classifier_slot(self):
        state,rows,slots = fixture("both")
        raw = blob(rows,slots)
        queue = log([dict(frame=1234,request=1,queue=0)]).replace(b"GI_INPUTS",b"GI_SELECTION_QUEUE")
        self.assertTrue(check.same_frame(queue+raw,"both",state["frames"],SEED)["passed"])
        with self.assertRaises(ValueError):
            check.parse_log(queue.replace(b"queue=0",b"queue=2")+raw)

    def test_malformed_or_unbound_selection_is_not_evidence(self):
        state,rows,slots = fixture("both")
        raw = blob(rows,slots)
        line = raw.splitlines()[-1]
        for bad in (raw+line,raw.replace(line,b""),raw.replace(b"slot=3",b"slot=4",1),
                    raw.replace(b"constants=1",b"constants=G",1),raw.replace(b"gained=0",b"gained=-1",1),
                    raw.replace(b"target=18",b"target=18 extra=0",1),raw.replace(b"lost=0",b"lost=4294967296",1)):
            with self.subTest(length=len(bad)),self.assertRaises(ValueError):
                check.parse_log(bad)
        for obj,changes in ((slots[1,0],dict(plan="f"*64)),(slots[1,0],dict(shared=91)),
                (slots[2,3],dict(target=0)),(slots[2,3],dict(target=19)),(slots[2,3],dict(frame=901)),
                (slots[2,3],dict(flags=6)),(slots[2,3],dict(seed=3)),(slots[2,3],dict(tick=899)),
                (slots[2,3],dict(first=0)),(slots[2,3],dict(plan="a"*64,first=1)),
                (slots[2,3],dict(plan="a"*64,gained=1,first=5)),
                (slots[2,3],dict(plan="a"*64,first=230400,gained=1,shared=91)),
                (slots[2,3],dict(plan="a"*64,first=230399,gained=15,shared=105)),
                (slots[2,3],dict(plan="a"*64,first=7,lost=91,gained=2,shared=1)),
                (rows[1],dict(traced=1)),(rows[1],dict(plan="a"*64))):
            with self.subTest(changes=changes),patch.dict(obj,changes),self.assertRaises(ValueError):
                check.same_frame(blob(rows,slots),"both",state["frames"],SEED)
        for i in range(4):
            slots[2,i]["constants"] = slots[1,i]["constants"]
        with self.assertRaisesRegex(ValueError,"Repeated primary b4"):
            check.same_frame(blob(rows,slots),"both",state["frames"],SEED)

    def test_balanced_bit_swaps_cannot_hide_different_plans(self):
        state,rows,slots = fixture("shared")
        slots[1,1].update(plan="f"*64,gained=1,lost=1,first=0)
        slots[3,3].update(plan="a"*64,gained=2,lost=1,shared=91,first=230399)
        doc = check.same_frame(blob(rows,slots),"shared",state["frames"],SEED)
        self.assertFalse(doc["passed"])
        self.assertEqual(doc["failedTicks"],[898,900])
        self.assertEqual(doc["frames"][0]["slots"][1]["firstCellXY"],[0,0])
        self.assertEqual(doc["frames"][2]["slots"][3]["firstCellXY"],[639,359])
        slots[1,2].update(plan="f"*64,gained=2,lost=2,first=0)
        with self.assertRaisesRegex(ValueError,"Conflicting counts"):
            check.same_frame(blob(rows,slots),"shared",state["frames"],SEED)

    def test_a_distinct_byte_digest_fails_even_when_decoded_masks_match(self):
        state,rows,slots = fixture("both")
        slots[2,2]["plan"] = "e"*64
        doc = check.same_frame(blob(rows,slots),"both",state["frames"],SEED)
        self.assertEqual(doc["failedTicks"],[899])
        self.assertFalse(doc["frames"][1]["planEqual"])
        self.assertIsNone(doc["frames"][1]["slots"][2]["firstCellXY"])

    def test_same_frame_and_cross_process_failures_are_independent(self):
        for change in ("clean","slot","constants","plan","raw","paths","display"):
            runs,logs = {},{}
            for arm in check.ARMS:
                state,rows,slots = fixture(arm)
                if arm == "both":
                    if change == "slot":
                        slots[2,1]["constants"] = "f"*64
                    if change == "constants":
                        for i in range(4):
                            slots[2,i]["constants"] = "f"*64
                    if change == "plan":
                        rows[1]["plan"] = "a"*64
                        for i in range(4):
                            slots[2,i]["plan"] = rows[1]["plan"]
                    if change == "raw":
                        rows[1]["raw"] = "e"*64
                    if change == "paths":
                        rows[1]["hits"] -= 1
                        state["frames"][1]["diffuseGI"]["hits"] -= 1
                runs[arm],logs[arm] = state,blob(rows,slots)
            def pixels(state,row):
                image = rgb(state,row)
                if change == "display" and state["run"] == "both" and row["tick"] == 899:
                    image[1,2,0] += 1
                return image
            result = dict(prefix="sample05k",backend="vulkan",errors=[],observations={},sameFrame={})
            product = dict(shaderFixtureSha256="b"*64,fixedTime=dict(deterministicSeed=SEED))
            with self.subTest(change=change),patch.object(check.inputs,"archive",return_value=product), \
                    patch.object(check.audit,"product",return_value=product), \
                    patch.object(check.audit,"capture",side_effect=lambda run,api,arm,*args:runs[arm]), \
                    patch.object(check,"checked_bytes",side_effect=lambda path,pin=None:logs[pin] if pin else b"{}"), \
                    patch.object(check.audit,"read_rgb",pixels):
                check.collect(result)
                self.assertEqual(result["errors"],[])
                self.assertTrue(result["evidenceComplete"])
                self.assertEqual(result["sameFramePassed"],change!="slot")
                self.assertEqual(result["crossProcessPassed"],change in ("clean","slot"))
                self.assertEqual(result["passed"],change=="clean")
                if not result["crossProcessPassed"]:
                    self.assertEqual(result["crossProcess"]["firstDifference"],change)
                    self.assertEqual(result["crossProcess"]["failedTicks"][change],[899])


if __name__ == "__main__":
    unittest.main()

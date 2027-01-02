"""Pure CPU mutations for single-group recovery and D32 attribution."""
from copy import deepcopy
import struct
import unittest
from unittest.mock import patch

import numpy as np

import revisit_zones as study


def timeline(wanted=0, recovered=0, arrival=234, warm=5, slot=124, new_slot=866, group=3146):
    pairs = np.full((420, 2), 4, np.uint8)
    pairs[:warm-1] = (wanted, 3)
    pairs[warm-1:20] = (wanted, recovered)
    pairs[60:80] = (wanted, recovered)
    pairs[231:266] = (wanted, 3)
    if arrival is not None:
        pairs[arrival-1:266] = (wanted, recovered)

    def event(tick, group, level, address, epoch):
        return [dict(tick=tick, group=group, level=level, slot=address, completion=tick+500, epoch=epoch)]

    events = {warm: event(warm, group, recovered, slot, 1),
              147: event(147, 7656, 0, slot, 6)}
    if arrival is not None:
        events[arrival] = event(arrival, group, recovered, new_slot, 6)
    return pairs, events


class RevisitEvidence(unittest.TestCase):
    def test_variable_arrival_and_reuse_of_the_same_physical_slot(self):
        for warm, recovery, address in ((4,233,124), (5,234,866), (12,242,1087)):
            pairs, events = timeline(warm=warm, arrival=recovery, new_slot=address)
            r = study.chain(3146, 0, 0, pairs, events)
            self.assertEqual(r["delayTicks"], recovery-232)
            self.assertEqual(r["rootTicks"], list(range(232, recovery)))
            self.assertEqual(r["samePhysicalSlot"], address == 124)
            self.assertEqual(r["original"]["tick"], warm)
            self.assertEqual(r["recoveryStatus"], "recovered-in-depth-window")

    def test_late_3146_is_page_evidence_without_a_depth_claim(self):
        for arrival in (243, 254, 266):
            pairs, events = timeline(arrival=arrival)
            result = study.chain(3146, 0, 0, pairs, events)
            self.assertEqual(result["recoveryStatus"], "recovered-after-depth-window")
            self.assertEqual(result["depthWindowLastTick"], 242)
            self.assertEqual(result["recovered"]["tick"], arrival)
            self.assertEqual(result["delayTicks"], arrival-232)
        pairs, events = timeline(arrival=None)
        result = study.chain(3146, 0, 0, pairs, events)
        self.assertEqual(result["recoveryStatus"], "unrecovered-under-demand")
        self.assertEqual(result["demandLastTick"], 266)
        self.assertEqual(result["rootTicks"], list(range(232, 267)))
        self.assertIsNone(result["recovered"])
        self.assertIsNone(result["delayTicks"])

    def test_1775_keeps_its_original_recovery_deadline(self):
        pairs, events = timeline(wanted=1, recovered=2, group=1775, arrival=243)
        result = study.chain(1775, 1, 2, pairs, events)
        self.assertEqual(result["recoveryStatus"], "unrecovered-under-demand")
        self.assertEqual(result["recoveryDeadlineTick"], 242)
        self.assertEqual(result["demandLastTick"], 242)
        self.assertIsNone(result["recovered"])

    def test_demand_dropout_ends_the_original_recovery_opportunity(self):
        pairs, events = timeline(arrival=250)
        pairs[244:266] = (4, 4)
        result = study.chain(3146, 0, 0, pairs, events)
        self.assertEqual(result["recoveryStatus"], "unrecovered-under-demand")
        self.assertEqual(result["demandLastTick"], 244)
        self.assertIsNone(result["recovered"])

    def test_route_binding_records_every_matrix_and_readback_bit(self):
        route = dict(poses=[dict(tick=t, cut=t in (1, 61)) for t in range(1, 421)])
        metadata = dict(source="11"*32, files={"hierarchy.bin":"22"*32})
        wanted = (1, 61, 232, 242)
        with patch.object(study, "projection",
                          side_effect=lambda pose, _: np.eye(4, dtype="<f4")*pose["tick"]):
            raw = study.encoded_route(route, 15360, metadata, wanted)
            self.assertEqual(raw[:72], b"RVXFLOW1" + b"\x11"*32 + b"\x22"*32)
            self.assertEqual(struct.unpack_from("<4I",raw,72), (15360, 420, 1088, 32))
            self.assertEqual(len(raw), 88+420*80)
            for t in range(1, 421):
                offset = 88+(t-1)*80
                self.assertEqual(struct.unpack_from("<4I",raw,offset), (t, int(t in (1, 61)), int(t in wanted), 0))
                self.assertEqual(struct.unpack_from("<f",raw,offset+16)[0], t)
            for bad in ((421,), (61,61), (0,)):
                with self.assertRaises(ValueError):
                    study.encoded_route(route,15360,metadata,bad)

    def test_counterfactuals_never_substitute_another_frame_for_late_depth(self):
        def event(status, tick, level):
            return dict(recoveryStatus=status, recovered=None if tick is None else {"tick":tick},
                        recoveredLevel=level, returnTick=232)

        observed = {str(t):{} for t in (61,232,236)}
        early = "recovered-in-depth-window"
        late = "recovered-after-depth-window"
        reports = {"retain":dict(depth=observed, watched={"3146":event(late,250,0),"1775":event(early,236,1)}),
                   "damaged":dict(depth=observed, watched={"1775":event(early,236,2)})}
        plan, missing = study.subject_plan(reports)
        self.assertEqual(len(plan), 9)
        self.assertEqual(missing, [dict(arm="retain",group=3146,tick=250,
                                        reason="late-recovery-without-depth",other=3)])
        self.assertFalse(any(t == 250 for _, _, t, _ in plan))
        reports["damaged"]["watched"]["1775"] = event("unrecovered-under-demand",None,2)
        plan, missing = study.subject_plan(reports)
        self.assertEqual(len(plan), 7)
        self.assertEqual([r["reason"] for r in missing],
                         ["late-recovery-without-depth","no-recovery-under-demand","no-recovery-under-demand"])
        reports["retain"]["watched"]["3146"] = event(early,234,0)
        with self.assertRaises(ValueError):
            study.subject_plan(reports)

    def test_final_control_review_requires_original_results(self):
        plan = [("retain",3146,61,3)]
        report = dict(arm="retain",group=3146,tick=61,selected=0)
        with patch.object(study,"subject_plan",return_value=(plan,[])), \
             patch.object(study,"control",return_value={"group":3146,"tick":61,"selected":0}) as check:
            rows, missing = study.subjects(study.ARCHIVE,None,None,"vulkan",
                                           {"retain":{}},{"retain":None},recorded=[report])
            self.assertEqual(rows,[report])
            self.assertEqual(missing,[])
            self.assertIs(check.call_args.args[-1],report)
            check.return_value = dict(group=3146,tick=61,selected=1)
            with self.assertRaises(ValueError):
                study.subjects(study.ARCHIVE,None,None,"vulkan",
                               {"retain":{}},{"retain":None},recorded=[report])
            check.reset_mock()
            with self.assertRaises(ValueError):
                study.subjects(study.ARCHIVE,None,None,"vulkan",
                               {"retain":{}},{"retain":None},recorded=[None])
            check.assert_not_called()

    def test_detect_eviction_loss_wrong_cut_and_invalid_recovery(self):
        pairs, events = timeline()
        for tick, updates in ((147, dict(slot=123)), (147, dict(completion=505)),
                              (234, dict(level=1)), (234, dict(epoch=1)), (234, dict(completion=647))):
            bad = deepcopy(events)
            bad[tick][0].update(updates)
            with self.subTest(tick=tick, updates=updates), self.assertRaises(ValueError):
                study.chain(3146, 0, 0, pairs, bad)
        for tick in events:
            with self.subTest(absent=tick), self.assertRaises(ValueError):
                study.chain(3146, 0, 0, pairs, {k:v for k,v in events.items() if k != tick})
        for tick, changed in ((1,(0,0)), (61,(0,3)), (232,(0,0)), (233,(4,4)), (234,(0,3))):
            bad = pairs.copy()
            bad[tick-1] = changed
            with self.subTest(tick=tick), self.assertRaises(ValueError):
                study.chain(3146, 0, 0, bad, events)

    def test_parent_is_not_a_recovered_fine_page(self):
        pairs, events = timeline(wanted=1, recovered=2, arrival=240)
        result = study.chain(3146, 1, 2, pairs, events)
        self.assertEqual(result["recoveredLevel"], 2)
        self.assertEqual(result["wanted"], 1)
        with self.assertRaises(ValueError):
            study.chain(3146, 1, 1, pairs, events)

    def test_publication_must_bind_both_streams_and_exact_completion(self):
        count = [dict(completion=801)]
        source = dict(tick=1, completion=801, group=7, level=2, epoch=1,
                      vertexBase=137*study.GROUPS+1089*9, firstIndex=432*study.GROUPS+6144*9)
        self.assertEqual(study.physical_rows([source],count)[1][0]["slot"],9)
        for field, step in (("tick",1), ("completion",-1), ("vertexBase",1), ("firstIndex",1),
                            ("firstIndex",6144), ("vertexBase",1089), ("vertexBase",-10890)):
            with self.subTest(field=field), self.assertRaises(ValueError):
                study.physical_rows([{**source,field:source[field]+step}],count)
        overflow = dict(source, vertexBase=137*study.GROUPS+1089*1088, firstIndex=432*study.GROUPS+6144*1088)
        with self.assertRaises(ValueError):
            study.physical_rows([overflow],count)

    def test_replay_changes_selected_only_and_keeps_culled_groups_out(self):
        pairs = np.array([[0,3],[1,2],[4,4],[0,0]],np.uint8)
        original = pairs.copy()
        self.assertEqual(study.levels_at(pairs,0,0).tolist(), [0,2,-1,0])
        self.assertEqual(study.levels_at(pairs,1,-1).tolist(), [3,-1,-1,0])
        np.testing.assert_array_equal(pairs,original)
        for group, level in ((2,1),(0,3),(0,4),(4,0),(-1,1)):
            with self.assertRaises(ValueError):
                study.levels_at(pairs,group,level)

    def test_damaged_parent_and_fine_controls_do_not_share_omission(self):
        names = [study.control_name(1775,239,other,level)
                 for other in (0,3) for level in (other,-1)]
        self.assertEqual(len(set(names)),4)
        with self.assertRaises(ValueError):
            study.control_name(1775,239,0,1)

    def test_unchanged_depth_preserves_both_visibility_outcomes(self):
        a = np.array([[1., .5], [.75, .25]],dtype="<f4")
        self.assertEqual(study.depth_delta(a,a)["changedPixels"], 0)
        b = np.array([[.125, 1.], [.5, .25]],dtype="<f4")
        self.assertEqual(study.depth_delta(a,b),
                         dict(changedPixels=3,lost=1,gained=1,maxDeviceDepthDelta=.875))
        self.assertEqual(study.evidence_kind(3,None),"level-change-observed")
        self.assertEqual(study.evidence_kind(0,4),"equal-depth-with-contribution")
        self.assertEqual(study.evidence_kind(0,0),"no-distinguishable-depth-contribution")
        with self.assertRaises(ValueError):
            study.evidence_kind(0,None)
        for value in (np.nan, np.inf, -0.5, 1.25):
            bad = b.copy()
            bad[0,0] = value
            with self.assertRaises(ValueError):
                study.depth_delta(a,bad)
        with self.assertRaises(ValueError):
            study.depth_delta(a,b[:, :1])


if __name__ == "__main__":
    unittest.main()

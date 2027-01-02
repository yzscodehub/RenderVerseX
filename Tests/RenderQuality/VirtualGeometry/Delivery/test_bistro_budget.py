"""CPU-only synthetic controls for the expanded Bistro budget replay."""
from copy import deepcopy
from dataclasses import replace
import json
import math
import struct
import unittest

import numpy as np

import bistro_budget as study
from test_cut_budget import make_case
from test_parent_geometry import grid
from test_scene_page_inputs import companions


def scene():
    obj = grid()
    _, v2 = companions([obj])
    struct.pack_into("<I", v2, 128+5*4, len(obj.positions))
    groups = study.parent.source_groups(v2, obj, 0)
    level, _ = study.parent.simplify(obj, groups)
    rows, payload, pin = study.parent.build_payload(obj, groups, level)
    info = dict(meshIndex=0, material=0, section=0, sourceTriangles=len(obj.triangles), state="parent",
                parentTriangles=len(payload)//16, parentBytes=len(payload), framedIndexSha256=pin, groups=rows)
    verified, blocks = study.cut.geometry(info, obj, v2, payload)
    instances = [dict(meshIndex=0, mesh=obj, groups=verified, node=i, ordinal=0) for i in (1, 2)]
    source, raw, control = make_case(15)
    children, page = study.cut.geometry(control, source, raw, b"")
    for index in range(1, 14):
        blocks[index] = page[0]
        instances.append(dict(meshIndex=index, mesh=source, groups=[replace(children[0], page=index)],
                              node=2+index, ordinal=0))
    total = 2*len(obj.triangles) + 13*len(source.triangles)
    population = dict(replayedTriangles=total, untestedRetainedTriangles=3000, fullSceneSourceTriangles=total+3000)
    return instances, blocks, population


def projected(value):
    return [[value], [value]] + [[math.inf] for _ in range(13)]


class BistroBudgetTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.instances, cls.pages, cls.population = scene()
        camera = dict(position=[0, 0, 5], target=[0, 0, 0], verticalFieldOfViewDegrees=50, nearPlane=.1, farPlane=10)
        cls.visits, _ = study.camera_path({v: camera for v in study.VIEWS})

    def test_untouched_ranking_and_unobserved_parent_faults(self):
        bounds = {v: projected(.5) for v in study.VIEWS}
        for slots in study.cut.SLOTS:
            opens = []
            case = study.replay(self.instances, self.pages, self.visits, bounds, slots,
                                lambda: opens.append(True), self.population, {})
            self.assertEqual(len(opens), 4)
            self.assertTrue(case["passed"])
            self.assertEqual({row["view"] for row in case["frames"]}, set(study.VIEWS))
            self.assertIsNone(case["observations"]["parentReducedDuringFault"])
            self.assertFalse(case["observations"]["parentBearingFaultObserved"])
            self.assertGreater(case["observations"]["parentReducedVisits"], 0)
            self.assertEqual(case["observations"]["deliveredParentPages"], [])
            for frame in case["frames"]:
                start = 2 if frame["event"] in study.PRIME else 1
                self.assertEqual(frame["wanted"], list(range(start, start+slots)))
                self.assertEqual(frame["parentUse"]["parentPageRanks"]["0"], 14)
                self.assertEqual(frame["parentUse"]["reducingInstances"], 2)
                self.assertEqual(frame["fullSceneEffectiveTriangles"], frame["triangles"]+3000)
                self.assertEqual(frame["fullSceneFractionRemoved"],
                                 frame["removed"]/self.population["fullSceneSourceTriangles"])
                self.assertLessEqual(frame["consumerCopyBytes"], slots*65536)
            json.dumps(case, allow_nan=False)

    def test_actual_shared_page_usage_and_mandatory_l0_recovery(self):
        bounds = {v: projected(1.001) for v in study.VIEWS}
        result = study.replay(self.instances, self.pages, self.visits, bounds, 2, lambda: None, self.population, {})
        self.assertTrue(result["passed"])
        self.assertEqual(result["observations"]["parentReducedVisits"], 0)
        self.assertTrue(result["observations"]["parentBearingFaultObserved"])
        self.assertFalse(result["observations"]["parentReducedDuringFault"])
        self.assertEqual(result["observations"]["sharedDeliveredPages"], [0])
        for event, recovery in result["recovery"].items():
            failed, restored = (result["frames"][recovery[k]] for k in ("index", "firstRecovery"))
            self.assertEqual(failed["orderedCutSha256"], restored["orderedCutSha256"])
            self.assertEqual(restored["fineUses"]["0"], 2)
            self.assertEqual([r["level"] for r in failed["parentUse"]["failedPageGroups"]], ["source", "source"])
            self.assertNotIn(0, failed["available"])
            self.assertEqual(restored["activity"]["readPages"].count(0), 1)
            self.assertEqual(failed["removed"], 0)
            self.assertEqual(restored["epoch"]-failed["epoch"], int(event == "corrupt"))

    def test_previous_camera_blocks_a_reducing_parent(self):
        a, b = projected(.01), projected(1.01)
        original = study.frame_facts(self.instances, a, a, set(), {})
        changed = study.frame_facts(self.instances, a, b, set(), {})
        self.assertGreater(original["removed"], 0)
        self.assertEqual(changed["removed"], 0)
        self.assertEqual(changed["previousVeto"], 2)
        self.assertEqual(changed["triangles"], self.population["replayedTriangles"])
        self.assertNotEqual(changed["orderedCutSha256"], original["orderedCutSha256"])
        self.assertEqual(changed["orderedCutSha256"],
                         study.cut.frame(self.instances, {}, a, b)["orderedCutSha256"])

    def test_isolated_faults_do_not_change_rank_or_claim_a_reduction_when_clipped(self):
        low, high = projected(.25), projected(math.inf)
        before = study.ranking(self.instances, low, low, 12)
        controls = study.independent_controls(self.instances, self.pages,
                                              {"a":low, "b":high}, lambda: None, {})
        self.assertEqual(controls["pageCount"], 1)
        self.assertEqual(controls["summaries"]["a"]["reducingPages"], 1)
        self.assertEqual(controls["summaries"]["b"]["reducingPages"], 0)
        self.assertTrue(controls["summaries"]["b"]["fallbackToL0Observed"])
        self.assertFalse(controls["summaries"]["a"]["fallbackToL0Observed"])
        self.assertEqual(study.ranking(self.instances, low, low, 12), before)
        self.assertEqual([event["epoch"] for event in controls["cases"][0]["events"]], [1, 1, 1, 2, 2, 3, 3])
        json.dumps(controls, allow_nan=False)

    def test_defective_recovery_denominator_and_tampered_parent(self):
        faulty = self.pages.copy()
        data, _ = faulty[0]
        faulty[0] = data, bytes(32)
        with self.assertRaises(ValueError):
            study.single_page_events(faulty, 0, lambda: None)
        with self.assertRaises(ValueError):
            study.full_work(dict(triangles=20, removed=0), self.population)
        with self.assertRaises(ValueError):
            study.full_work(dict(triangles=self.population["replayedTriangles"], removed=0),
                            dict(self.population, untestedRetainedTriangles=0))
        bad = deepcopy(self.instances[0])
        group, = bad["groups"]
        damaged = group.parent.copy()
        damaged[0, 0] = len(bad["mesh"].triangles)
        bad["groups"] = [replace(group, parent=damaged)]
        with self.assertRaises(ValueError):
            study.ordered_hash(bad, [0], {})

    def test_no_claim_when_only_identity_parents_were_used(self):
        obj = self.instances[0]
        g, = obj["groups"]
        src = np.column_stack((g.ordinals, obj["mesh"].triangles[g.ordinals]))
        placeholder = replace(g, parent=src, pairs=np.empty((0, 2), dtype=int))
        facts = study.frame_facts([dict(obj, groups=[placeholder])], [[0.]], [[0.]], set(), {})
        self.assertEqual(facts["parentGroupInstances"], 1)
        self.assertEqual(facts["reducingGroupInstances"], 0)
        self.assertEqual(facts["removed"], 0)


if __name__ == "__main__":
    unittest.main()

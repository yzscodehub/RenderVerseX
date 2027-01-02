"""Synthetic radiance generation and actual recovery controls."""
from copy import deepcopy
import unittest

from radiance_events import evaluate


def frame(tick, generation, previous, uses, *, lighting=True):
    cache = dict(generation=generation, sourceFrame=previous, reused=uses,
                 queries=20 if previous else 0, hits=uses, written=20-uses)
    return dict(tick=tick, frameSequence=tick+40, sourceSceneRevision=generation,
                diffuseGI=dict(historySampled=bool(previous)),
                sceneGI=dict(lightContentKey=generation if lighting else 71,
                             tablesReused=lighting or previous != 0, sampling=dict(radianceCache=cache)))


class EventTests(unittest.TestCase):
    def test_light_change_overrides_geometry_reuse(self):
        for event in (390, 540):
            rows = [frame(event-1, 4, event+38, 8), frame(event, 5, 0, 0), frame(event+1, 5, event+40, 7)]
            result = evaluate(rows, event)
            self.assertTrue(result["passed"])
            self.assertEqual(result["recoveredAt"], event+1)
            for i, key, value in ((0, "reused", 0), (1, "generation", 4), (1, "queries", 1),
                                  (1, "sourceFrame", event+39), (1, "written", 0),
                                  (2, "sourceFrame", event+38), (2, "reused", 0)):
                with self.subTest(event=event, key=key):
                    bad = deepcopy(rows)
                    bad[i]["sceneGI"]["sampling"]["radianceCache"][key] = value
                    self.assertFalse(evaluate(bad, event)["passed"])
            rows[1]["sceneGI"]["lightContentKey"] = rows[0]["sceneGI"]["lightContentKey"]
            self.assertFalse(evaluate(rows, event)["passed"])

    def test_geometry_boundary_is_not_recovery(self):
        rows = [frame(359, 2, 397, 3, lighting=False), frame(360, 3, 0, 0, lighting=False)]
        result = evaluate(rows, 360)
        self.assertTrue(result["passed"])
        self.assertFalse(result["recoveryObserved"])
        self.assertIsNone(result["recoveredAt"])
        rows[1]["sceneGI"]["tablesReused"] = True
        self.assertFalse(evaluate(rows, 360)["passed"])

    def test_missing_and_unpaired_transitions(self):
        rows = [frame(388, 3, 427, 2), frame(390, 4, 0, 0)]
        for event in (388, 389, 390):
            with self.assertRaises(ValueError):
                evaluate(rows, event)


if __name__ == "__main__":
    unittest.main()

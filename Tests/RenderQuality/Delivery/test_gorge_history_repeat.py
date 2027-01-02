"""Check that longer history windows retain failures before the normal endpoint."""
import unittest

import gorge_history_repeat as history


class HistoryWindowTests(unittest.TestCase):
    def setUp(self):
        self.frames = [dict(tick=i, checks=dict(rawIrradiance=True, physicalWork=True, rgb8=True),
                            passed=True, maxChannel=0, differentPixels=0) for i in range(869, 901)]

    def test_earlier_samples_and_display_are_independent(self):
        self.frames[0]["checks"]["rawIrradiance"] = False
        self.frames[0]["passed"] = False
        self.frames[11]["checks"]["rgb8"] = False
        self.frames[11].update(passed=False, maxChannel=1, differentPixels=25)
        result = history.summary(self.frames)
        self.assertFalse(result["passed"])
        self.assertEqual(result["firstMismatch"], dict(rawIrradiance=869, physicalWork=None, rgb8=880))
        self.assertEqual(result["differentFrames"]["rgb8"], 1)
        self.assertEqual(result["maxDifferentPixels"], 25)

    def test_missing_or_duplicate_ticks_are_rejected(self):
        self.assertTrue(history.summary(self.frames)["passed"])
        for rows in (self.frames[1:], self.frames[:-1]+self.frames[-2:-1]):
            with self.assertRaises(ValueError):
                history.summary(rows)

    def test_only_observed_terrain_events_can_drop_the_guide(self):
        rows = []
        for tick in range(869, 901):
            cold = tick in (884, 892)
            stats = dict(sourceFrame=0 if cold else tick+199, plannedQuads=0, safeQuads=0, sharedQuads=0)
            rows.append(dict(tick=tick, frameSequence=tick+200,
                             sourceSceneRevision=34+int(tick>=884)+int(tick>=892),
                             sceneGI=dict(tablesReused=not cold, sampling=dict(adaptive=stats)),
                             diffuseGI=dict(historySampled=not cold),
                             pairEvidence=dict(count=int(not cold), passed=not cold)))
        self.assertEqual(history.coverage(rows), [884, 892])
        rows[0]["pairEvidence"]["passed"] = False
        with self.assertRaises(ValueError):
            history.coverage(rows)
        rows[0]["pairEvidence"]["passed"] = True
        rows[15]["diffuseGI"]["historySampled"] = True
        with self.assertRaises(ValueError):
            history.coverage(rows)


if __name__ == "__main__":
    unittest.main()

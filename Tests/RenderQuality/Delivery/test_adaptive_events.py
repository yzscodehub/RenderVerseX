from unittest import TestCase, main
from unittest.mock import patch

from adaptive_events import evaluate


def observation(tick,revision,light,source):
    a = dict(sourceFrame=source, plannedQuads=int(bool(source)), testedQuads=int(bool(source)),
             sharedQuads=int(bool(source)), physicalFallback=4-2*int(bool(source)))
    g = dict(fallbackReceivers=4)
    return dict(tick=tick, frameSequence=tick+50, sourceSceneRevision=revision,
                diffuseGI=dict(historySampled=bool(source)),
                sceneGI=dict(lightContentKey=light, tablesReused=bool(source), sampling=dict(adaptive=a,gather=g)))


class Changes(TestCase):
    def test_never_borrow_after_the_switch(self):
        for t in (390,540):
            rows = [observation(t-1,3,71,t+48),observation(t,4,80,0),observation(t+1,4,80,t+50)]
            result = evaluate(rows,t)
            self.assertTrue(result["passed"])
            self.assertEqual(result["recoveredAt"],t+1)
            for i,edit in ((0,dict(sharedQuads=0)),(1,dict(sourceFrame=t+49)),(1,dict(physicalFallback=0)),
                           (2,dict(sourceFrame=t+49)),(2,dict(sharedQuads=0))):
                with patch.dict(rows[i]["sceneGI"]["sampling"]["adaptive"], edit):
                    self.assertFalse(evaluate(rows,t)["passed"])
            with patch.dict(rows[1]["sceneGI"],lightContentKey=71):
                self.assertFalse(evaluate(rows,t)["passed"])

    def test_final_event_without_recovery(self):
        rows = [observation(359,2,10,408),observation(360,3,10,0)]
        self.assertTrue(evaluate(rows,360)["passed"])
        self.assertIsNone(evaluate(rows,360)["recoveredAt"])
        with patch.dict(rows[1]["sceneGI"],tablesReused=True):
            self.assertFalse(evaluate(rows,360)["passed"])
        with self.assertRaises(ValueError):
            evaluate(rows,390)


if __name__ == "__main__":
    main()

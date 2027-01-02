"""Small offline controls for layered beauty receipts and display comparisons."""
from collections import Counter
from pathlib import Path
import unittest

import numpy as np

import compare as c


def trace():
    record = dict(frameSequence=160,presented=True,graphExecutionFinalized=True,executed=True,hiZBuilt=True,
                  traceScheduled=True,hiZMipCount=12,hiZPassCount=12,tracePassCount=1,resolvePassCount=1)
    passes = Counter(SSRHiZBase=1,SSRHiZReduce=11,SSRHiZTrace=1,SSRProbeIBLResolve=1)
    return dict(presentedSSRTrace=record,litReflectionRays=0),[c.MARKER],passes,160,True


def gi():
    return dict(diffuseGIRequested=True,diffuseGICompleted=True,pointLightsEnabled=True,
                diffuseGIHistorySampled=True,diffuseGIHistoryCommitted=True,
                diffuseGIEnvironmentHistorySampled=True,diffuseGIEnvironmentHistoryCommitted=True,
                diffuseGIFrameSequence=160,diffuseGIHistoryFrameSequence=160,diffuseGIEnvironmentHistoryFrameSequence=160,
                diffuseGIRays=1000,diffuseGIHits=700,pointLightRays=140,pointLightVisible=100,
                pointLightRequestedCount=2,pointLightAdmittedCount=2,pointLightCount=2,pointLightOverflowCount=0,
                pointLightTruncated=0,diffuseGIInvalidSamples=0,litReflectionRays=0)


class ReflectionTests(unittest.TestCase):
    def test_zero_and_single_point_light(self):
        off = dict(gi(),pointLightRays=0,pointLightVisible=0,pointLightRequestedCount=0,
                   pointLightAdmittedCount=0,pointLightCount=0)
        self.assertEqual(c.transport(off,160,"off")["emitted"],0)
        for mode in ("blue","red"):
            one = dict(gi(),pointLightRequestedCount=1,pointLightAdmittedCount=1,pointLightCount=1)
            self.assertEqual(c.transport(one,160,mode)["visible"],100)
            with self.assertRaises(ValueError):
                c.transport(one,160,"off")
        with self.assertRaises(ValueError):
            c.transport(dict(off,pointLightRays=1),160,"off")

    def test_no_neutral_fallback(self):
        args = trace()
        args[2]["SSRNeutralReflectionInputs"] = 1
        with self.assertRaises(ValueError):
            c.ssr_trace(*args)

    def test_toggle_and_schedule(self):
        total = 0
        for i,seed in enumerate(c.SEEDS):
            schedule = list(c.schedule(i))
            total += len(schedule)
            firsts = [(mode,arm) for mode,arm,repeat in schedule if not repeat]
            self.assertEqual(len(set(firsts)),10)
            self.assertEqual([arm for _,arm,r in schedule if r],list(c.ARMS) if i==0 else [])
            self.assertEqual(firsts[0][1],c.ARMS[i%2])
            for mode in c.MODES:
                a,b = (c.command(Path("baseline"),Path("out"),"dx12",seed,mode,arm) for arm in c.ARMS)
                self.assertEqual(a+["--room-gi-ssr"],b)
                self.assertEqual(a[a.index("--room-gi-view")+1],"beauty")
                self.assertEqual(a[a.index("--room-gi-samples")+1],"4")
        self.assertEqual(total,42)

    def test_trace(self):
        self.assertEqual(c.ssr_trace(*trace())["hiZMipCount"],12)
        for key in ("presented","graphExecutionFinalized","executed","hiZBuilt","traceScheduled",
                    "frameSequence","hiZMipCount","hiZPassCount","tracePassCount","resolvePassCount"):
            args = trace()
            args[0]["presentedSSRTrace"][key] = 0
            with self.subTest(key=key),self.assertRaises(ValueError):
                c.ssr_trace(*args)
        for key in trace()[2]:
            args = trace()
            args[2][key] -= 1
            with self.assertRaises(ValueError):
                c.ssr_trace(*args)

    def test_control_rejects_optional_diagnostics(self):
        d = dict(litReflectionRays=0)
        self.assertIsNone(c.ssr_trace(d,[],Counter(),160,False))
        for doc,features,passes in ((trace()[0],[],Counter()),(d,[c.MARKER],Counter()),(d,[],trace()[2]),
                                    (dict(litReflectionRays=1),[],Counter())):
            with self.assertRaises(ValueError):
                c.ssr_trace(doc,features,passes,160,False)

    def test_jump_and_history(self):
        for mode in c.MODES:
            d = dict(gi(),diffuseGIHistorySampled=mode!="jump")
            r = c.transport(d,160,mode)
            self.assertEqual(r["pointSampled"],mode!="jump")
            for key in ("diffuseGIHistorySampled","diffuseGIEnvironmentHistorySampled",
                        "diffuseGIHistoryCommitted","diffuseGIEnvironmentHistoryCommitted"):
                with self.assertRaises(ValueError):
                    c.transport(dict(d,**{key:not d[key]}),160,mode)

    def test_missing_or_wrong_work(self):
        for key,value in (("diffuseGIFrameSequence",161),("diffuseGIHistoryFrameSequence",159),
                          ("diffuseGIEnvironmentHistoryFrameSequence",159),("pointLightVisible",0),
                          ("diffuseGIHits",0),("pointLightTruncated",1),("pointLightOverflowCount",1),
                          ("pointLightRequestedCount",1),("diffuseGIInvalidSamples",1)):
            with self.subTest(key=key),self.assertRaises(ValueError):
                c.transport(dict(gi(),**{key:value}),160,"both")

    def test_exposure(self):
        pp = dict(exposureProbeReady=True,taaExecuted=True,historySampled=True,historyCommitted=True,
                  exposureMode="manual-ev100",exposureScale=1/2.4,preExposure=1/2.4,previousPreExposure=1/2.4,
                  exposureStateContentHash=40,taaExposureStateHash=40,toneMapExposureStateHash=40,
                  currentJitterPixels=[.125,-.25],previousJitterPixels=[0,.12])
        self.assertEqual(c.exposure(pp)["preExposure"],1/2.4)
        for k in ("toneMapExposureStateHash","exposureScale","previousPreExposure","historyCommitted"):
            with self.assertRaises(ValueError):
                c.exposure(dict(pp,**{k:0}))

    def test_signed_difference(self):
        image = np.array([[0,0,255],[255,0,0]],np.uint8)
        diff = c.differences(image,image[::-1])
        self.assertEqual(diff["blueMae"],255)
        self.assertEqual(diff["blueBias"],0)
        self.assertAlmostEqual(diff["lumaMae"],255*(.2126-.0722),places=4)
        a = dict.fromkeys(c.COUNTERS,100)
        a.update(identity=dict(sceneRevision=3,surfaceGeneration=1),directory="left",frame=142,seed=2603,mode="both")
        b = dict(a,directory="right",frame=148,hits=95)
        self.assertEqual(c.compare((a,image),(b,image))["counterDelta"]["hits"],-5)
        b["identity"] = dict(b["identity"],sceneRevision=4)
        with self.assertRaises(ValueError):
            c.compare((a,image),(b,image))


if __name__=="__main__":
    unittest.main()

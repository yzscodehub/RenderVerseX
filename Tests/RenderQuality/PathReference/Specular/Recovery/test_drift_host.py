"""Guard determinism, stage identity, reset injection, and the first-difference report."""
from copy import deepcopy
from hashlib import sha256
import unittest

import numpy as np

import drift
import drift_host as d


def series(forced):
    rows=[]
    for t in range(1,121):
        reset=forced and t==119
        sampled=t>1 and not reset
        data=np.zeros(44,dtype="<f4")
        data[:2]=(2560,1440)
        data[11]=float(sampled)
        data[18:20]=[1,2 if sampled else 0]
        b=data.tobytes()
        rows.append(dict(tick=t,frame=t+23,completion=2*t+1,age=min(t-118 if forced and t>=119 else t,17),
                         historySampled=sampled,resetReasons=int(not sampled),forced=reset,request=int(t==120),
                         presented=True,retired=True,sceneRevision=2,configurationRevision=1,surfaceGeneration=1,
                         cameraCutRevision=1,temporalEpoch=1,graph=t,recordingGeneration=t,committedIndex=t&1,
                         producerExposureHash=37,presentationExposureHash=41,serial=[1,2,3,4,5],
                         hashes={k:sha256(b).hexdigest() for k in ("raw","spatial2","candidate","depth","constants")},
                         constantBytes=b.hex()))
    return rows


class Sweep(unittest.TestCase):
    def test_only_isolated_units(self):
        for unit in d.UNITS:
            path=d.ROOT/unit[0]
            text=path.read_text("utf-8-sig")
            observed=d.transform(path,text)
            self.assertNotEqual(observed,text)
            self.assertNotIn("RecoveryStudy::",observed)
            with self.assertRaises(ValueError):
                d.transform(path,observed)
            if path==d.ROOT/d.common.RECORDER[0]:
                order=["m_transport->Filter(","DriftStudy::Arm(","m_history->Record(","DriftStudy::Record(",
                       "m_transport->FilterForDisplay(","m_transport->Composite("]
                self.assertEqual([observed.index(s) for s in order],sorted(observed.index(s) for s in order))
            if path==d.ROOT/d.common.TAA[0]:
                self.assertLess(observed.index("shot->Upload("),observed.index('"TAAResolvePassConstants"'))

    def test_invalid_epoch_commit_and_constants(self):
        for reset in (False,True):
            rows=series(reset)
            d.validate_rows(rows,143,reset)
            with self.assertRaises((RuntimeError,ValueError)):
                d.validate_rows(rows,143,not reset)
            for field,bad in (("age",0),("tick",7),("frame",143),("presented",False),("completion",1),
                              ("serial",[1,3,2,4,5]),("constantBytes","00"),("request",7)):
                with self.subTest(field=field):
                    damaged=deepcopy(rows)
                    damaged[11][field]=bad
                    with self.assertRaises((RuntimeError,ValueError)):
                        d.validate_rows(damaged,143,reset)

    def test_first_divergence(self):
        a=series(False)
        b=deepcopy(a)
        b[118]["hashes"]["candidate"]="e"*64
        self.assertEqual(drift.compare(a,b)["first"]["candidate"],119)
        self.assertEqual(drift.compare(a,b)["first"]["raw"],None)
        with self.assertRaises(RuntimeError):
            drift.compare(a,series(True))


if __name__=="__main__":
    unittest.main()

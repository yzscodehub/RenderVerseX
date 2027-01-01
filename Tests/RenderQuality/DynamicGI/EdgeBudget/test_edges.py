"""CPU-only checks for per-receiver exposure of the actual ray budget."""
from io import StringIO
import unittest

import compare_edges as c


def records(count=120, adaptive=True, moving=False):
    presented, edges = [], []
    mass = 0
    for i in range(count):
        motion = int(moving and 100 <= i < 140)
        if motion:
            mass = 0
        nominal = 1 if adaptive and mass >= 256 else 4
        frame = 500+i
        row = dict(frame=frame,tick=i,seed=2603,adaptive=int(adaptive),environment=int(i>0),
                   point=int(i>0 and not motion),motion=motion,before=mass,n=nominal,
                   after=min(1024,mass+nominal),ns=frame*500)
        mass = row["after"]
        presented.append(row)
        extra = 100 if nominal == 1 else 0
        directions = nominal*1000+extra
        edges.append(dict(frame=frame,nominal=nominal,receivers=1000,edges=extra,directions=directions,
                          rays=3*directions,hits=2*directions,visible=directions//10,truncated=0))
    return presented,edges


class EdgeTests(unittest.TestCase):
    def test_csv(self):
        p,e = records()
        line = ",".join(map(str,e[0].values()))
        self.assertEqual(c.decode(StringIO(line),c.COLUMNS),[e[0]])
        for bad in (line+",0",line[:-2],line.replace("500","-1"),"frame,nominal",line.replace("500","5.0")):
            with self.subTest(line=bad), self.assertRaises(ValueError):
                c.decode(StringIO(bad),c.COLUMNS)

    def test_out_of_order(self):
        for adaptive in (False,True):
            p,e = records(adaptive=adaptive)
            self.assertEqual(c.bind(e[::-1],p,p,adaptive),e)
            self.assertEqual(c.totals(e)["edges"],5600 if adaptive else 0)
        self.assertEqual(e[63]["nominal"],4)
        self.assertEqual(e[64]["directions"],1100)

    def test_bad_budget(self):
        for i,key,value in ((0,"edges",1),(64,"directions",1000),(64,"edges",0),(64,"edges",1000),
                            (65,"nominal",4),(65,"rays",10),(65,"hits",4096),(65,"receivers",2**32),
                            (65,"visible",0),(65,"truncated",1),(66,"frame",501),(70,"frame",1000)):
            p,e = records()
            e[i][key] = value
            with self.subTest(index=i,key=key), self.assertRaises(ValueError):
                c.bind(e,p,p,True)

    def test_timing_completion_prefix(self):
        p,e = records(240)
        for n in (0,1,10):
            rows = c.bind(e[:240-n],p,p,True,True)
            self.assertEqual(len(rows)-60,180-n)
            self.assertEqual(c.phases(p,rows)["stable"]["frames"],176-n)
        for broken in (e[:-11],e[:200]+e[201:],e[1:],e+[e[-1]]):
            with self.assertRaises(ValueError):
                c.bind(broken,p,p,True,True)
        with self.assertRaises(ValueError):
            c.bind(e[:-1],p,p,True)

    def test_moving(self):
        p,e = records(240,moving=True)
        grouped = c.phases(p,c.bind(e,p,p,True,True))
        self.assertEqual(grouped["cold"]["frames"],4)
        self.assertEqual(grouped["moving"]["frames"],40)
        self.assertEqual(grouped["recovering"]["frames"],63)
        self.assertEqual(grouped["moving"]["edges"],0)
        self.assertEqual(grouped["warmup"]["edges"],0)
        self.assertGreater(grouped["stable"]["edges"],0)

    def test_endpoint(self):
        row = records()[1][-1]
        diagnostics = dict(diffuseGIFrameSequence=619,diffuseGIHistoryFrameSequence=619,
                           diffuseGIEnvironmentHistoryFrameSequence=619,diffuseGICompleted=True,
                           diffuseGIHistoryCommitted=True,diffuseGIEnvironmentHistoryCommitted=True,
                           diffuseGIEnvironmentHistorySampled=True,diffuseGIInvalidSamples=0,
                           pointLightsEnabled=True,pointLightCount=2,diffuseGIRays=3300,diffuseGIHits=2200,
                           pointLightVisible=110,pointLightTruncated=0,pointLightRays=120)
        doc = dict(presentedFrameSequence=619,renderDiagnostics=diagnostics)
        self.assertEqual(c.endpoint(row,doc)["emitted"],120)
        for name in ("diffuseGIFrameSequence","diffuseGIRays","diffuseGIHits","pointLightVisible","pointLightTruncated"):
            with self.subTest(name=name),self.assertRaises(ValueError):
                c.endpoint(row,dict(doc,renderDiagnostics=dict(diagnostics,**{name:diagnostics[name]+1})))

    def test_direction_ratio(self):
        a,b = records(adaptive=False)[1][-1],records()[1][-1]
        row = c.contrast(a,b)
        self.assertAlmostEqual(row["directionRatio"],.275)
        self.assertEqual(row["work"]["rays"]["perDirectionRatio"],1)
        c.contrast(a,dict(b,visible=150))
        for key,value in (("visible",1),("hits",60),("rays",12000),("receivers",2000)):
            with self.subTest(key=key),self.assertRaises(ValueError):
                c.contrast(a,dict(b,**{key:value}))


if __name__ == "__main__":
    unittest.main()

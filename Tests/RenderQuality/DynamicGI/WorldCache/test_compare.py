"""CPU-only adversarial tests for G5 cache lineage and paired comparisons."""
from io import StringIO
import json
import os
from pathlib import Path
import unittest
from unittest.mock import patch

import compare_cache as c


def receipt(arm="reuse", count=120, offset=20):
    rows = []
    for i in range(count):
        r = dict.fromkeys(c.COLUMNS, 0)
        r.update(frame=i+offset, tick=i, seed=2603, mode=c.ARMS.index(arm), epoch=2,
                 proof=int(i>0), ns=100000-i, rays=40000, rayHits=35000, visible=3000)
        if arm != "source":
            r.update(eligible=120, stored=97, collisions=15, rejected=7, overflow=1)
        if arm == "reuse" and i:
            r.update(prior=offset+i-1, probes=30, hits=10, stored=87, rays=37000, rayHits=33000)
        rows.append(r)
    return rows


class CacheTests(unittest.TestCase):
    def test_csv(self):
        line = ",".join(str(x) for x in receipt(count=1)[0].values())
        self.assertEqual(c.parse(StringIO(line)),receipt(count=1))
        for bad in (line+",0",line[:-3]+"-1",line.replace(",0,",",0.0,",1),line[1:]+",",",", "frame,tick"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                c.parse(StringIO(bad))

    def test_reordered_and_preroll(self):
        for arm in c.ARMS:
            rows = receipt(arm)
            before = dict.fromkeys(c.COLUMNS,0)
            before.update(frame=19, epoch=1, mode=c.ARMS.index(arm))
            order = rows if arm=="reuse" else list(reversed(rows))
            actual, summary = c.window([*order,before],arm,139,2603)
            self.assertEqual(rows,actual)
            self.assertEqual(summary["preRollRows"],1)
            self.assertEqual(summary["completed"]["totals"]["overflow"],0 if arm=="source" else 120)

    def test_read_cannot_outrun_publication(self):
        with self.assertRaisesRegex(ValueError,"before its completion"):
            c.validate(list(reversed(receipt())),"reuse")

    def test_quality_requires_actual_reuse_during_each_phase(self):
        source, cached = receipt("source"), receipt()
        for mode in c.MODES:
            self.assertTrue(all(row["active"] for row in c.activity(source,cached,mode).values()))
        for row in cached[100:]:
            row.update(hits=0,prior=0,rays=40000)
        self.assertFalse(c.activity(source,cached,"jump")["jump"]["active"])
        phases = c.activity(source,cached,"sweep")
        self.assertTrue(phases["motion"]["active"])
        self.assertFalse(phases["settled"]["active"])
        self.assertEqual(phases["settled"]["noTable"],20)
        cached[-1].update(hits=100,prior=138)
        self.assertFalse(c.activity(source,cached,"jump")["jump"]["active"])

    def test_lineage(self):
        for i,key,value in ((0,"proof",1),(1,"epoch",3),(5,"frame",24),(6,"seed",2609),(7,"tick",4),
                            (8,"proof",0),(9,"prior",20),(10,"prior",30),(11,"prior",32),
                            (12,"prior",0),(13,"epoch",0),(14,"mode",0)):
            rows = receipt()
            rows[i][key] = value
            with self.subTest(i=i,key=key), self.assertRaises(ValueError):
                c.window(rows,"reuse",139,2603)
        rows = receipt()
        rows[8]["prior"] = 20
        c.validate(rows,"reuse")
        for row in rows[9:]:
            row["epoch"] = 3
        rows[9].update(proof=0, prior=0, hits=0, probes=0, stored=97)
        c.validate(rows,"reuse")
        rows[10]["prior"] = 28
        with self.assertRaisesRegex(ValueError,"Stale"):
            c.validate(rows,"reuse")

    def test_counters(self):
        for key,value in (("rays",0),("visible",0),("visible",40001),("rayHits",0),("rayHits",40001),
                          ("invalid",1),("overflow",2),("probes",9),("probes",121),("eligible",0),
                          ("collisions",-1),("stored",2**32),("ns",2**64),("truncated",1)):
            rows = receipt()
            rows[-1][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                c.window(rows,"reuse",139,2603)
        for arm in ("source","fill"):
            rows = receipt(arm)
            rows[1].update(prior=20)
            with self.assertRaises(ValueError):
                c.validate(rows,arm)
        rows = receipt("source")
        rows[1].update(eligible=1,stored=1)
        with self.assertRaises(ValueError):
            c.validate(rows,"source")

    def test_partial_readback(self):
        rows = receipt(count=240)
        for missing in (0,1,10):
            actual,s = c.window(rows[:240-missing],"reuse",259,2603,True)
            self.assertEqual(s["measured"]["count"],180-missing)
            self.assertEqual(s["missingTailFrames"],missing)
            self.assertEqual(s["warmup"]["count"],60)
            self.assertEqual(actual[-1]["tick"],239-missing)
        for broken in (rows[:-11],rows[:80]+rows[81:],rows[1:],rows+[rows[0]]):
            with self.assertRaises(ValueError):
                c.window(broken,"reuse",259,2603,True)
        with self.assertRaises(ValueError):
            c.window(receipt()[:-1],"reuse",139,2603)

    def test_transport(self):
        baseline, fill, reuse = (receipt(arm) for arm in c.ARMS)
        self.assertTrue(c.contrast(baseline,fill,"fill")["strictCounters"])
        reuse_result = c.contrast(baseline,reuse[:-1],"reuse")
        self.assertEqual(reuse_result["comparedTicks"],119)
        self.assertEqual(reuse_result["raysSaved"],118*3000)
        self.assertTrue(reuse_result["strictCounters"])
        fill[4]["rayHits"] += 1
        self.assertFalse(c.contrast(baseline,fill,"fill")["strictCounters"])
        reuse[2]["visible"] += 1
        self.assertFalse(c.contrast(baseline,reuse,"reuse")["strictCounters"])
        for candidate,arm,key in ((fill,"fill","rays"),(reuse,"reuse","visible"),(reuse,"reuse","tick")):
            candidate[10][key] += 1000
            with self.assertRaises(ValueError):
                c.contrast(baseline,candidate,arm)
            candidate[10][key] -= 1000

    def test_native_binding(self):
        d = dict(diffuseGICompleted=True,diffuseGIFrameSequence=139,diffuseGIInvalidSamples=0,
                 pointLightsEnabled=True,pointLightCount=2,pointLightRays=3100,pointLightVisible=3000,
                 pointLightTruncated=0,diffuseGIRays=37000,diffuseGIHits=33000)
        row = receipt()[-1]
        c.check_report(row,d)
        for key in ("diffuseGIFrameSequence","pointLightVisible","pointLightTruncated","diffuseGIRays","diffuseGIHits"):
            with self.subTest(key=key),self.assertRaises(ValueError):
                c.check_report(row,dict(d,**{key:d[key]+1}))

    def test_environment_isolation(self):
        key = "RENDERVERSE_G5_MODE"
        with patch.dict(os.environ,{key:"previous"}):
            with self.assertRaises(RuntimeError), c.policy("reuse"):
                self.assertEqual(os.environ[key],"reuse")
                raise RuntimeError()
            self.assertEqual(os.environ[key],"previous")
            del os.environ[key]
            with c.policy("fill"):
                self.assertEqual(os.environ[key],"fill")
            self.assertNotIn(key,os.environ)

    def test_paired_timing_prefixes(self):
        arms = []
        work = dict.fromkeys((*c.PERF_FIELDS, "gpuSceneAllocationBytes","gpuSceneUploadBytes"),1)
        rows = [dict(sourceFrameSequence=t+64,tick=t,submission=dict(selectedTier="Direct",executedTier="Direct",
                     tierFallbackReason="None",directOpaqueDraws=1,indirectOpaqueBatches=0,indirectSourcePackets=0),
                     work=work) for t in range(61,241)]

        def fake_run(host,folder,**kwargs):
            arms.append(os.environ["RENDERVERSE_G5_MODE"])
            return dict(adapter="test",controls={},fps=40,meanGpuMs=25,gpuP95=27,presentP95=28,
                        peakLocalBytes=100),[work]*180

        def fake_telemetry(root,item,arm,last,seed,timing):
            self.assertTrue(timing)
            self.assertEqual(last,304)
            self.assertEqual(seed,2603)
            item["finalNative"] = dict(pointLightVisible=3000,pointLightRays=3100,pointLightTruncated=0,
                                       diffuseGIRays=40000,diffuseGIHits=35000)
            return receipt(arm,230 if arm == "reuse" else 240,65)

        with patch.object(c,"run",fake_run), patch.object(c,"telemetry",fake_telemetry), \
                patch.object(Path,"read_bytes",return_value=json.dumps({"rows":rows}).encode()):
            timing = []
            pairs = c.benchmark(Path("dry"),"dx12",timing)
        self.assertEqual(arms,["source","fill","reuse","reuse","fill","source"])
        for pair in pairs:
            self.assertEqual(pair["reuseVsSource"]["counts"]["comparedTicks"],170)
            self.assertEqual(pair["fillVsSource"]["counts"]["comparedTicks"],180)
            self.assertEqual(pair["reuseVsFill"]["delta"]["fps"],0)


if __name__ == "__main__":
    unittest.main()

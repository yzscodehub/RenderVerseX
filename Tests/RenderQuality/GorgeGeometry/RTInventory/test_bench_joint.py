"""In-memory tests for normal-queue Gorge performance evidence."""
import unittest
from unittest.mock import patch

import bench_joint as b


def sample(enabled=True):
    seq = 72 if enabled else 0
    return dict(presentedFrameSequence=74,renderDiagnostics=dict(
        diffuseGIRequested=enabled,diffuseGICompleted=enabled,diffuseGIInvalidSamples=0,
        diffuseGIHistorySampled=enabled,diffuseGIHistoryCommitted=enabled,
        diffuseGIFrameSequence=seq,diffuseGIHistoryFrameSequence=seq,
        litReflectionRays=0,diffuseGIRays=19 if enabled else 0,diffuseGIHits=14 if enabled else 0))


def run(i):
    condition = (b.ORDER+b.ORDER[::-1])[i]
    timing = dict(mean=8,p95=10,p99=12,max=13)
    m = dict(queueScope="normal",meanFps=125.,timestampFrequency=10**9,
             presentReturnIntervalMs=timing,cpuAcceptedMs=timing,gpuTerminalCriticalPathMs=timing,
             deviceLocalMemory=dict(peakObservedUsageBytes=2000000))
    return dict(condition=condition,tag=str(i),wallStartNs=10*i+1,wallEndNs=10*i+9,
                measured=m,fingerprint={"adapter":"A"},routeHash="123",
                measuredStream=dict(savedMainTriangles=i,readBytes=0,uploadedBytes=0,selectedDraws=0,activatedFrames=0),
                packing=None if condition.endswith("-off") else
                dict(populationSha256="abc",measured=dict(totalCopyBytes=100+i)))


class Benchmark(unittest.TestCase):
    def test_completion_is_one_historical_sample(self):
        frames = {72:dict(qualified=1,tick=71,completion=185)}
        s = b.gi_snapshot(sample(),frames,61,74,True)
        self.assertEqual((s["tick"],s["lagFrames"],s["completedSamples"],s["completion"]),(72,2,1,185))
        self.assertEqual(b.gi_snapshot(sample(False),frames,61,74,False)["completedSamples"],0)
        for name,value in dict(diffuseGIHistoryFrameSequence=74,diffuseGIHits=0,diffuseGICompleted=False,
                               pointLightsEnabled=True,diffuseGIInvalidSamples=3,litReflectionRays=1,
                               diffuseGIHistoryCommitted=False,diffuseGIHistorySampled=False).items():
            doc = sample()
            doc["renderDiagnostics"][name] = value
            with self.subTest(name=name):
                self.assertRaises(ValueError,b.gi_snapshot,doc,frames,61,74,True)
        for seq in (60,75):
            doc = sample()
            doc["renderDiagnostics"].update(diffuseGIFrameSequence=seq,diffuseGIHistoryFrameSequence=seq)
            self.assertRaises(ValueError,b.gi_snapshot,doc,frames,61,74,True)

    def test_ledger_and_warmup(self):
        frames = {i:dict(qualified=1,tick=i-1,completion=i+100) for i in range(1,6)}
        lines = [f"RVX_PACK_USE {i} {i-1} {100+i} {s} {100+s} 20 {int(i!=s)}"
                 for i,s in enumerate((1,1,1,4,4),1)]
        journal = "\n".join(lines+["RVX_PACK_END 5"])
        with patch.multiple(b,COUNT=3,WARM=2,TOTAL=5):
            d = b.packing(journal,frames,5,"retain")
            self.assertEqual(d["allFrames"]["totalCopyBytes"],40)
            self.assertEqual(d["measured"]["totalCopyBytes"],20)
            self.assertEqual(d["measured"]["hits"],2)
            self.assertEqual(d["measuredRebuildTicks"],[4])
            for text in (None,journal.replace("END 5","END 4"),journal.replace("5 4 105","5 4 106"),
                         journal.replace("4 104 20 1","3 103 20 1"),"\n".join(lines[:-1]+["RVX_PACK_END 4"])):
                self.assertRaises(ValueError,b.packing,text,frames,5,"retain")
            self.assertRaises(ValueError,b.packing,journal,frames,5,"cold")
            self.assertRaises(ValueError,b.packing,journal,frames,5,"off")
            self.assertIsNone(b.packing(None,frames,5,"off"))

    def test_order_route_work_and_allocation(self):
        with patch.object(b,"COUNT",1):
            runs = [run(i) for i in range(10)]
            work = [[dict.fromkeys(b.FIELDS,2)] for _ in runs]
            work[1][0]["gpuSceneAllocationBytes"] += 1
            for i in range(1,11):
                b.verify_run(runs[:i],work[:i])
            pairs = b.paired(runs,work,[[str(i)] for i in range(10)])
            self.assertEqual(len(pairs),10)
            self.assertFalse(pairs[0]["sameGpuSceneWork"])
            self.assertEqual(pairs[0]["submittedSliceDifferences"],1)
            self.assertEqual((pairs[5]["source"],pairs[5]["replay"]),("9","8"))
            for field,value in dict(fingerprint={},routeHash="1234",condition="source-retain",
                                    wallStartNs=1).items():
                with patch.dict(runs[-1],{field:value}):
                    self.assertRaises(ValueError,b.verify_run,runs,work)
            work[-1][0]["opaqueDraws"] += 1
            self.assertRaises(ValueError,b.verify_run,runs,work)
            self.assertRaises(ValueError,b.paired,runs[:-1],work,[])

    def test_population_and_queue(self):
        rs = [run(i) for i in range(4)]
        self.assertEqual(b.metrics(rs[0]["measured"])["presentP95Ms"],10)
        rs[0]["measured"]["queueScope"] = "special"
        self.assertRaises(ValueError,b.metrics,rs[0]["measured"])
        rs[-1]["packing"]["populationSha256"] = "foreign"
        with patch.object(b,"COUNT",1):
            self.assertRaises(ValueError,b.verify_run,rs,[[dict.fromkeys(b.FIELDS,1)]]*4)

    def test_optical_identity(self):
        rows = [dict(tick=t,savedMainTriangles=128,colorExact=True,velocityExact=True,csmExact=True,
                     drawIdentityExact=True,pixelDifferences=dict(depth=0)) for t in b.combo.TICKS]
        doc = dict(passed=True,pageBudget=12,schema="RVX.Gorge.Retained.v1",commit="abc",
                   pins={"mesh":"bound","old.py":"old"},frames=[dict(geometryWorkExact=True)]*3,exact=rows,
                   runs=[dict(tag=t,enabled=True,arm="stream",retention=dict(hits=n))
                         for t,n in (("cold",0),("retain",42))])
        b.optical(doc,False,{"mesh":"bound"},"abc")
        self.assertRaises(ValueError,b.optical,doc,False,{"mesh":"new"},"abc")
        rows[2]["colorExact"] = False
        self.assertRaises(ValueError,b.optical,doc,False,{"mesh":"bound"},"abc")

    def test_receipt_and_fresh_tags(self):
        name = "journal-route"
        entry = dict(verificationId=name,result="passed",exitCode=0,artifact=f"build/N0/{name}/result.json",
                     artifactSha256="a"*64)
        with patch.object(b.Path,"resolve",lambda p,**kwargs:p),patch.object(b,"digest",return_value="b"*64), \
             patch.object(b.Path,"cwd",return_value=b.ROOT),patch.object(b.Path,"mkdir",side_effect=FileExistsError) as mkdir:
            self.assertRaises(ValueError,b.receipt,[entry],name,{})
            self.assertRaises(ValueError,b.main,"../bad","host","archive",name)
            mkdir.assert_not_called()
            self.assertRaises(FileExistsError,b.main,"used","host","archive",name)
            mkdir.assert_called_once_with()


if __name__=="__main__":
    unittest.main()

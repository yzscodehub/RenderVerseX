"""Read-only controls for the observer, its binding checks and paired analysis."""
import io
import unittest

import study as cpu
import build_cpu


def sample(seq):
    checkpoint = seq%64==0
    return dict(sequence=seq,acceptedNs=5000,process=104,thread=7,
                beginGroup=0,beginCpu=3,beginClass=1,beginPriority=0,beginCycles=seq*100,
                endGroup=0,endCpu=3,endClass=1,endPriority=0,endCycles=seq*100+80,
                timeNs=seq*10000 if checkpoint else 0,kernel100ns=seq*10 if checkpoint else 0,
                user100ns=seq*40 if checkpoint else 0)


def parse(rows):
    payload = [",".join(cpu.FIELDS)]+[",".join(str(r[k]) for k in cpu.FIELDS) for r in rows]
    return cpu.samples(io.StringIO("\n".join(payload)+"\n"))


def frame(seq,ns=5000,upload=0):
    return dict(sourceFrameSequence=seq,tick=seq-3,submission={"executedTier":"Direct"},
                cpuNs={"accepted":ns,"visibility":100},gpu={"terminalCriticalPathMs":.003},
                work={"opaqueDraws":1,"gpuSceneAllocationBytes":671744,"gpuSceneUploadBytes":upload})


class ReplayTests(unittest.TestCase):
    def test_profile_anchors_and_no_worker_policy_changes(self):
        units,files,_ = build_cpu.settings()
        self.assertTrue(all(path.is_file() for path in files))
        for relative,*_ in units:
            p = cpu.ROOT/relative
            source = p.read_text(encoding="utf-8-sig")
            output = build_cpu.transform(p,source)
            normal = build_cpu.live.transform(p,source,attachments=False)
            if p.name!="RenderSubsystem.cpp":
                self.assertEqual(output,normal)
                continue
            before = output.index("const auto cpuReplayBegin")
            start = output.index("const auto acceptedFrameStart")
            end = output.index("ElapsedNanoseconds(acceptedFrameStart);")
            after = output.index("GorgeLab::CpuReplay::Record(")
            self.assertTrue(before<start<end<after)
            self.assertEqual(output.count("GorgeLab::CpuReplay::Flush();"),1)
            for call in ("TryPreferPerformanceRenderCores(", "TryUseNormalRenderWorkerPriority("):
                self.assertEqual(output.count(call),normal.count(call))
            with self.assertRaises(Exception):
                build_cpu.transform(p,source.replace("ElapsedNanoseconds(acceptedFrameStart);",""))
        header = (cpu.HERE/"Samples.h").read_text(encoding="utf8")
        for forbidden in ("SetThreadPriority","SetThreadAffinity","SetThreadSelectedCpuSets","SetPriorityClass"):
            self.assertNotIn(forbidden,header)
        self.assertEqual(cpu.RUNS,6)
        self.assertEqual(cpu.COUNT,2049)

    def test_64_frame_windows_and_endpoint_movement(self):
        rows = [sample(i) for i in range(64,129)]
        rows[18].update(endCpu=4,endClass=0)
        observed = parse(rows)
        summary = cpu.correlate(observed,[frame(i) for i in range(64,129)])
        self.assertEqual(summary["allFrames"]["differentProcessor"],1)
        self.assertEqual(summary["byClassEndpoints"]["1->0"]["frames"],1)
        self.assertEqual(summary["allFrames"]["medianThreadCycles"],80)
        self.assertEqual(summary["threadWindows"][0]["classes"],{"1->1":63,"1->0":1})
        self.assertAlmostEqual(summary["threadWindows"][0]["threadShare"],.5)
        with self.assertRaises(ValueError):
            cpu.correlate(observed,[frame(64,1234)])
        with self.assertRaises(ValueError):
            cpu.correlate(observed,[frame(129)])

    def test_outer_consumer_brackets_the_observed_inner_interval(self):
        observed = parse([sample(1),sample(2)])
        result = cpu.correlate(observed,[frame(1,7200),frame(2,6800)])["allFrames"]
        self.assertEqual(result["medianOuterMinusInnerNs"],2000)
        self.assertEqual(result["maxOuterMinusInnerNs"],2200)
        bad = frame(1,7000)
        bad["cpuNs"]["visibility"] = 5100
        for frames in ([bad],[frame(1),frame(1)],[frame(2),frame(1)]):
            with self.assertRaises(ValueError):
                cpu.correlate(observed,frames)

    def test_csv_rejects_owner_or_counter_drift(self):
        for name,value in (("process",0),("thread",10),("sequence",63),("beginCycles",3),
                           ("endCycles",6100),("beginPriority",1),("beginCpu",64),("endClass",0),
                           ("endClass",256),("timeNs",0),("kernel100ns",-1),("acceptedNs",0)):
            with self.subTest(name=name,value=value),self.assertRaises(ValueError):
                parse([sample(63),dict(sample(64),**{name:value})])
        with self.assertRaises(ValueError):
            parse([sample(64),dict(sample(128),kernel100ns=0)])
        with self.assertRaises(ValueError):
            parse([dict(sample(65),timeNs=55)])
        with self.assertRaises(ValueError):
            cpu.samples(io.StringIO("sequence,cycles\n1,700\n"))

    def test_constant_work_and_upload_filter(self):
        a,b = [frame(70,9000),frame(71,8000)], [frame(70,5000),frame(71,9000,42)]
        b[0]["work"]["gpuSceneAllocationBytes"] *= 2
        comparison = cpu.compare(a,b)
        self.assertEqual(comparison["zeroUploadFrames"],1)
        self.assertEqual(comparison["allocationDifferences"],1)
        self.assertAlmostEqual(comparison["medianCpuRatio"]["accepted"],1.8)
        b[1]["work"]["opaqueDraws"] += 1
        with self.assertRaises(ValueError):
            cpu.compare(a,b)
        with self.assertRaises(ValueError):
            cpu.compare(a,a[::-1])

    def test_original_index_identity(self):
        f = {7:dict(requested=-1,resident=-1,selected=0,buffer=0)}
        group = {mesh:dict(mesh=mesh,decision="source" if mesh==211 else "control",originalBuffer=mesh,
                           boundBuffer=mesh,inputCount=count,submittedCount=count,firstIndex=0)
                 for mesh,count in cpu.live.cap.TARGETS.items()}
        self.assertEqual(cpu.full_source(f,{7:group},{7:sample(7)}),{211:1,212:1})
        for k,v in (("decision","selected"),("boundBuffer",17),("submittedCount",384),("firstIndex",3)):
            with self.subTest(key=k),self.assertRaises(ValueError):
                cpu.full_source(f,{7:{**group,211:dict(group[211],**{k:v})}},{7:sample(7)})


if __name__ == "__main__":
    unittest.main()

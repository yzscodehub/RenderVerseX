"""Offline recovery host overlay and binary receipt checks. No launch or file creation."""
from hashlib import sha256
from io import BytesIO
import json
from pathlib import Path
import struct
import unittest
from unittest.mock import patch

import numpy as np

import history_host as h


def original(unit):
    path = h.ROOT / unit[0]
    return path, path.read_text("utf-8-sig")


HEADER = (h.HERE / "HistoryCapture.h").read_text("utf-8-sig")


class RecoveryHostTests(unittest.TestCase):
    def test_exact_units_and_inputs(self):
        with patch.object(h.parent,"build_host") as build:
            h.main("spec-recovery-host")
        args = build.call_args.kwargs
        self.assertEqual(args["base"],h.ROOT/"build/Reference")
        self.assertEqual(args["schema"],"RVX.Specular.RecoveryHost.v1")
        self.assertEqual(args["image_stem"]+".exe",h.parent.EXE)
        self.assertEqual(args["replacements"],(*h.parent.UNITS,h.HISTORY,h.RECORDER,h.TAA))
        self.assertTrue(set(h.schedule.SOURCES+h.parent.SOURCES) <= set(args["source_files"]))
        self.assertTrue(all(p.is_file() for p in args["source_files"]))
        for unit in h.UNITS:
            path,text = original(unit)
            out = h.transform(path,text)
            self.assertNotEqual(text,out)
            for bad in ("",text+text,out):
                with self.subTest(path=path), self.assertRaises(ValueError):
                    h.transform(path,bad)

    def test_schedule_and_original_camera_still_bound(self):
        composition = h.transform(*original(h.parent.COMPOSITION))
        self.assertIn("std::make_shared<CoatStudy::Capture>(*dependencies.device)",composition)
        self.assertIn('ReadSetting("RVX_IRRADIANCE_RECOVERY", recoveryMode)',composition)
        self.assertIn("recoveryMode > 1u",composition)
        self.assertLess(composition.index("EnableIrradianceRecovery("),composition.index("if (!EnsureDefaultFeatures("))
        runner = h.transform(h.ROOT/h.schedule.RUNNER,(h.ROOT/h.schedule.RUNNER).read_text("utf8"))
        self.assertIn("RVX_COAT_FRAME ",runner)
        self.assertIn("RVX_HYBRID_CAMERA ",runner)
        self.assertIn("CoatEvent::RecoveryEndpoint(",runner)
        self.assertIn("CoatEvent::MoveTable(",h.transform(*original(h.schedule.UNITS[0])))

    def test_copy_and_presentation_lifetime(self):
        recorder = h.transform(*original(h.RECORDER))
        anchors = ["RecoveryStudy::Arm(context)", "m_history->Record(",
                   "RecoveryStudy::Record(builder, context, filtered, filtered, m_history->CandidateAge(), true)",
                   "m_transport->FilterForDisplay(", "RecoveryStudy::Record(builder, context, filtered, compositeInput",
                   "m_transport->Composite(builder, context, lighting, compositeInput"]
        self.assertEqual([recorder.index(k) for k in anchors],sorted(recorder.index(k) for k in anchors))
        self.assertIn("shot->Finalize(m_recording.MatchesExecution(evidence))",recorder)
        taa = h.transform(*original(h.TAA))
        self.assertLess(taa.index("colorDesc.usage = colorDesc.usage | RHITextureUsage::CopySrc;"),
                        taa.index("RHITextureDesc depthDesc = colorDesc;"))
        self.assertIn("historyColorWrite, historyDepthWrite, output, writeHistoryIndex",taa)
        self.assertLess(taa.index("m_lastResolveStats.historyCommitted = true;"),taa.index("shot->Commit("))
        history = h.transform(*original(h.HISTORY))
        self.assertLess(history.index("m_committedRecording = true;"),history.index("shot->Present("))
        self.assertEqual(history.count("shot->Cancel()"),2)
        for clause in ("request.kind!=RenderFrameCaptureKind::Color", "RenderGraphQueueAffinity::Graphics",
                       "token.count!=1","token.points[0].domain!=GPUQueueDomain::Graphics",
                       "color.Get()!=candidate.Get()", "z.Get()!=depth.Get()", "stats.historySampled!=sampled",
                       "id!=identity", "!retired || !presented || !committed", "OnRenderGraphAborted()",
                       "OnRenderGraphDeviceLost()", "ctx.identity.graph->ObserveExecution(s)"):
            self.assertIn(clause,HEADER)
        self.assertEqual(HEADER.count("->Map()"),1)
        self.assertNotIn("WaitIdle",HEADER)

    def test_disjoint_images_and_actual_queue_order(self):
        self.assertIn("BeforeOffset = 28*Pixels",HEADER)
        self.assertIn("BufferBytes = BeforeOffset + 20*Pixels",HEADER)
        self.assertIn("copy.bufferOffset = (data.before ? BeforeOffset : 0) + Offset[i]",HEADER)
        self.assertEqual(HEADER.count("builder.ImportBuffer(s->readback"),1)
        self.assertIn("b.Write(s->destination,RHIResourceState::CopyDest)",HEADER)
        self.assertIn("physicalInputs[0]!=physicalInputs[1]",HEADER)
        self.assertIn("prior.executionSerial >= p.executionSerial",HEADER)
        self.assertIn("edge.sourceBatchIndex==src && edge.targetBatchIndex==dst",HEADER)
        self.assertIn("std::memcmp(prior,source,Pixels*step)!=0",HEADER)
        self.assertIn("before[i]!=hashes[i]",HEADER)
        self.assertLess(HEADER.index("!retired || !presented || !committed || !ordered"),HEADER.index("readback->Map()"))
        self.assertLess(HEADER.index("std::memcmp("),HEADER.index('Write("recovery.bin"'))
        self.assertIn(h.CAPTURE_SCHEMA,HEADER)
        pixels = 2560*1440
        base = [0,8,12,20,28,36,40]
        sizes = [8,4,8,8,8,4,8]
        self.assertEqual([start+size for start,size in zip(base,sizes,strict=True)],base[1:]+[48])
        self.assertTrue(all(start*pixels % 512 == 0 for start in base))

    def probe(self, sampled=False, applied=False, fault=None, legacy=False):
        frame,request,completion = 145,2,561
        frame_id = dict(sceneRevision=4,configurationRevision=5,surfaceGeneration=1,frameSequence=frame)
        view = dict(cameraEntityPacked=1,sceneRuntimeId=1)
        jitter = dict(currentJitterPixels=[0,-1/6],previousJitterPixels=[1/8,5/18])
        filters = ["IrradianceRecovery4","IrradianceRecovery8","IrradianceRecovery16"] if applied else []
        passes = ["DiffuseGITemporalResolve",*([] if legacy else [h.BEFORE]),*filters,h.PASS,"DiffuseGIReplacement"]
        execution = dict(frameIdentity=frame_id,viewIdentity=view,presented=True,executionSucceeded=True,
                         features=[dict(graphPassNames=passes)])
        pp = dict(**jitter,receiptFrameSequence=frame,exposureStateContentHash=132)
        doc = {"pass":True,"backend":"vulkan","presentedFrameSequence":frame,
               "visualContractReceipt":dict(captureTick=118,deterministicSeed=2603,satisfied=True,
                   captureCarryingFrameSequence=frame,renderExecutionReceipt=execution),
               "renderDiagnostics":dict(diffuseGIFrameSequence=frame,diffuseGIHistoryFrameSequence=frame,
                   activeCameraCutRevision=2,diffuseGIHistoryCommitted=True,diffuseGIHistorySampled=sampled,
                   postProcessActualExecution=pp)}
        payload = bytearray(h.SIZE)
        payload[:2] = np.float16(7).tobytes()
        payload[8*360*640:8*360*640+4] = np.float32(9).tobytes()
        if applied:
            payload[-2:] = np.float16(1).tobytes()
        stamp = dict(schema=h.CAPTURE_SCHEMA,backend="vulkan",frame=frame,request=request,completion=completion,
                     tick=117,seed=2603,domain="graphics",**frame_id,**view,**jitter,cameraCutRevision=2,
                     enabled=applied,applied=applied,historySampled=sampled,historyCommitted=True,
                     presented=True,retired=True,graph=2,recordingGeneration=3,recordEpoch=1,temporalEpoch=3,
                     producerExposureHash=135,presentationExposureHash=132,committedIndex=1,age=2 if sampled else 1,
                     bytes=len(payload),sha256=sha256(payload).hexdigest(),
                     fullHashes=dict(candidate="a"*64,depth="b"*64,input="c"*64,output=("d" if applied else "c")*64))
        if legacy:
            stamp["schema"] = h.LEGACY_SCHEMA
        else:
            stamp.update(beforeSerial=17,afterSerial=18+len(filters),
                         beforeHashes={k:stamp["fullHashes"][k] for k in ("candidate","depth","input")})
        if fault in ("candidate","depth","input"):
            stamp["beforeHashes"][fault] = "e"*64
        if fault=="unbound":
            stamp.pop("beforeHashes")
        if fault=="missing":
            passes.remove(h.BEFORE)
        if fault=="duplicate":
            passes.insert(1,h.BEFORE)
        if fault=="shifted":
            passes[1],passes[2] = passes[2],passes[1]
        if fault=="serial":
            stamp["afterSerial"] = stamp["beforeSerial"]
        if fault=="downgrade":
            stamp["schema"] = h.LEGACY_SCHEMA
        if fault=="upgrade":
            stamp["schema"] = h.CAPTURE_SCHEMA
        if fault=="hash":
            payload[0] ^= 1
        if fault=="stale":
            stamp["completion"] += 1
        if fault=="order":
            passes.reverse()
        if fault=="history":
            stamp["historySampled"] = not sampled
        if fault=="bypass":
            stamp["fullHashes"]["output"] = "d"*64
        if fault=="exposure":
            stamp["presentationExposureHash"] = 135
        files = {"recovery.json":json.dumps(stamp).encode(),"sample.json":json.dumps(doc).encode(),"recovery.bin":payload}
        with patch.object(Path,"read_bytes",lambda p:files[p.name]), \
             patch.object(Path,"read_text",return_value=f"RVX_RECOVERY {frame} {request} {completion}\n"), \
             patch.object(Path,"open",return_value=BytesIO(struct.pack("<3Q",frame,request,completion))):
            return h.read(Path("case"),frame)

    def test_reset_and_reuse_packing(self):
        self.assertEqual(h.SIZE,6451200)
        for sampled in (False,True):
            for applied in (False,True):
                stamp,fields = self.probe(sampled,applied)
                self.assertEqual(stamp["historySampled"],sampled)
                self.assertEqual(fields["candidate"][0,0,0],7)
                self.assertEqual(fields["depth"][0,0],9)
                self.assertEqual(fields["output"][-1,-1,-1],int(applied))
                self.assertEqual(fields["input"].shape,(360,640,4))

    def test_foreign_evidence(self):
        for fault in ("hash","stale","order","history","bypass","exposure"):
            with self.subTest(fault=fault),self.assertRaises(ValueError):
                self.probe(fault=fault)

    def test_dual_snapshot_or_explicit_archive(self):
        for applied in (True,False):
            legacy,old = self.probe(applied=applied,legacy=True)
            current,new = self.probe(applied=applied)
            self.assertNotIn("beforeHashes",legacy)
            self.assertEqual(legacy["schema"],"RVX.Irradiance.Recovery.v1")
            self.assertEqual(current["schema"],"RVX.Irradiance.Recovery.v2")
            self.assertEqual(set(current["beforeHashes"]),{"candidate","depth","input"})
            for k in old:
                self.assertTrue(np.array_equal(old[k],new[k]))
        for fault in ("candidate","depth","input","unbound","missing","duplicate","shifted","serial","downgrade","upgrade"):
            with self.subTest(fault=fault),self.assertRaises(ValueError):
                self.probe(applied=True,fault=fault,legacy=fault=="upgrade")


if __name__ == "__main__":
    unittest.main()

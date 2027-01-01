"""Verify the private glass recording overlays and synthetic paired HDR evidence."""
from hashlib import sha256
import importlib.util
from io import BytesIO
import json
from pathlib import Path
import struct
import unittest
from unittest.mock import patch

import numpy as np
import transparency as t


SPEC = importlib.util.spec_from_file_location("glass_route_host",t.HERE.parent/"Routes/host.py")
routes = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(routes)
HEADER = (t.HERE/"GlassCapture.h").read_text("utf8")


def generated(relative):
    path = t.ROOT/relative
    text = path.read_text("utf-8-sig")
    if relative==t.COAT:
        text = routes.transform(path,text)
    return t.transform(path,text)


def synthetic(fault=None):
    frame,request,completion = 375,7,582
    fid = dict(sceneRevision=3,surfaceGeneration=1,configurationRevision=3)
    view = dict(sceneRuntimeId=1,cameraEntityPacked=1)
    passes = ["TransparentMeshReactiveClear",t.BEFORE,t.DRAW,t.AFTER,
              "TransparentTemporalCandidates","TransparentTemporalResolve"]
    feature = dict(graphPassNames=passes,selected=True,fallbackUsed=False,executedGraphPassCount=6,graphPassCount=6)
    execution = dict(presented=True,executionSucceeded=True,frameIdentity=dict(**fid,frameSequence=frame),
                     viewIdentity=dict(**view,role="main",subViewIndex=0),features=[feature])
    diag = dict(transparentReceiptFrameSequence=frame,transparentFrameFeatureSequence=frame,
                transparentLastPresentedFrameSequence=frame,transparentAvailable=True,transparentOrderValid=True,
                transparentPresentedFrameAligned=True,transparentExecutedDrawCount=3,transparentThinTransmissionDrawCount=3,
                transparentOpaqueSceneColorPyramidReady=True,transparentOpaqueSceneColorPyramidBuilt=True,
                transparentExecutionFailed=False,transparentFallbackCount=0,transparentAlphaBlendDrawCount=0,
                transparentPremultipliedDrawCount=0,transparentAdditiveDrawCount=0,transparentSkippedExecutionDrawCount=0,
                transparentSkippedMaterialBindingCount=0,transparentSkippedResourceCount=0)
    receipt = dict(satisfied=True,renderExecutionReceipt=execution,captureCarryingFrameSequence=frame,
                   captureTick=360,deterministicSeed=2603)
    doc = {"pass":True,"backend":"vulkan","presentedFrameSequence":frame,
           "visualContractReceipt":receipt,"renderDiagnostics":diag}
    colors = np.zeros((2,360,640,4),"<f2")
    colors[0,0,0,2] = 5
    colors[1,7,10,3] = 1
    if fault=="invalid":
        colors[1,0,0,2] = np.nan
    payload = colors.tobytes()
    stamp = dict(schema=t.SCHEMA,backend="vulkan",**view,**fid,frame=frame,request=request,completion=completion,
                 tick=359,seed=2603,domain="graphics",graph=1,recordingGeneration=123,recordEpoch=3,textureIndex=8,
                 producerExposureHash=111,beforeSerial=7,drawSerial=9,afterSerial=13,format="RGBA16_FLOAT",
                 width=2560,height=1440,presented=True,retired=True,samePhysical=True,
                 fullHashes=dict(before="a"*64,after="b"*64),changed=20,rgbChanged=13,alphaChanged=10,
                 sampledRgbChanged=1,bytes=len(payload),sha256=sha256(payload).hexdigest())
    if fault=="submission": stamp["completion"] -= 1
    if fault=="serial": stamp["beforeSerial"] = 10
    if fault=="identity": stamp["samePhysical"] = False
    if fault=="hash": stamp["fullHashes"]["after"] = "a"*64
    if fault=="corrupt": payload = payload[:-1]+b"\x01"
    if fault=="count": stamp["sampledRgbChanged"] += 1
    if fault=="frame": diag["transparentReceiptFrameSequence"] -= 1
    if fault=="extra": diag["transparentAdditiveDrawCount"] = 1
    if fault=="pass": passes[1],passes[2] = passes[2],passes[1]
    if fault=="retired": stamp["retired"] = False
    files = {"glass.json":json.dumps(stamp).encode(),"sample.json":json.dumps(doc).encode(),"glass.bin":payload}
    with patch.object(Path,"read_bytes",lambda p:files[p.name]), \
         patch.object(Path,"open",return_value=BytesIO(struct.pack("<3Q",frame,request,completion))), \
         patch.object(Path,"read_text",return_value=f"RVX_GLASS {frame} {request} {completion}\n"):
        return t.read(Path("fixture"),frame)


class GlassTests(unittest.TestCase):
    def test_overlays(self):
        self.assertTrue(all(p.is_file() for p in t.SOURCES))
        self.assertEqual(t.COAT,routes.COAT[0])
        coat = generated(t.COAT)
        self.assertLess(coat.index("GlassStudy::Arm("),coat.index("m_filter.Record("))
        self.assertEqual(coat.count("RouteStudy::Record("),1)
        self.assertEqual(coat.count("glass->Present(identity)"),1)
        self.assertEqual(coat.count("glass->Cancel()"),1)
        self.assertIn("glass->Finalize(m_accepted)",coat)
        fragment = generated(t.TRANSPARENT[0])
        before = fragment.index("GlassStudy::Record(builder,context,activeSceneColor,false)")
        draw = fragment.index("transparentPass->RecordDirect(")
        after = fragment.index("GlassStudy::Record(builder,context,activeSceneColor,true)")
        self.assertLess(before,draw)
        self.assertLess(draw,after)
        self.assertIn("if (GlassStudy::pending.load())\n            desc.usage = desc.usage | RHITextureUsage::CopySrc;",
                      generated(t.FILTER[0]))
        with self.assertRaises(ValueError):
            t.transform(t.ROOT/t.COAT,(t.ROOT/t.COAT).read_text("utf8"))
        for unit in (*t.UNITS,routes.COAT):
            with self.assertRaises(ValueError):
                t.transform(t.ROOT/unit[0],generated(unit[0]))

    def test_gpu_ownership(self):
        for anchor in ("RenderGraphQueueAffinity::Graphics","physical[0]!=physical[1]",
                       "Graph::DiagnosticAccessType::ReadWrite", "pass.dependencies.begin()",
                       "RGTextureHandle color","AreSameGraphTextureHandle(color,s->color)",
                       "token.count!=1","token.points[0].domain!=GPUQueueDomain::Graphics",
                       "id.previousFrame!=frame","id.view!=view","!presented || !retired || !completion || !ordered",
                       "OnRenderGraphAborted()", "OnRenderGraphDeviceLost()", "b.Read(color,RHIResourceState::CopySource)"):
            self.assertIn(anchor,HEADER)
        self.assertNotIn("b.Write(color",HEADER)
        self.assertNotIn("WaitIdle",HEADER)
        self.assertLess(HEADER.index("!retired || !completion"),HEADER.index("buffer->Map()"))

    def test_samples(self):
        stamp,planes = synthetic()
        self.assertEqual(stamp["bytes"],3686400)
        self.assertEqual(planes["before"].shape,(360,640,4))
        self.assertEqual(planes["before"][0,0,2],5)
        self.assertEqual(planes["after"][7,10,3],1)
        self.assertEqual(planes["after"][0,0,2],0)

    def test_mismatched_evidence(self):
        for fault in ("invalid","submission","serial","identity","hash","corrupt","count","frame","extra","pass","retired"):
            with self.subTest(fault=fault),self.assertRaises(ValueError):
                synthetic(fault)


if __name__ == "__main__":
    unittest.main()

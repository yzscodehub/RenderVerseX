"""Offline shader, binding and display metric controls for the contact study."""
from copy import deepcopy
import re
import unittest

import contact as c

SOURCE = (c.SOURCE/c.PROGRAM).read_text(encoding="utf-8-sig")


def receipt(ray):
    pp = dict(exposureMode="manual-ev100",exposureExecuted=True,taaExecuted=True,
              historyCommitted=True,historySampled=True,currentJitterPixels=[-.4375,.388889],
              previousJitterPixels=[.375,.0555556],exposureProbeReady=not ray)
    d = dict(postProcessActualExecution=pp,diffuseGIFrameSequence=9,diffuseGIHistoryFrameSequence=9,
             diffuseGICompleted=True,diffuseGIInvalidSamples=0,diffuseGIHistorySampled=True,
             diffuseGIHistoryCommitted=True,litReflectionRays=31 if ray else 0,diffuseGIRays=123,diffuseGIHits=110)
    if not ray:
        d["presentedSSRTrace"] = {"frameSequence":9}
    execution = dict(frameIdentity=dict(frameSequence=9,sceneRevision=3),executionSucceeded=True,presented=True,
                     viewIdentity={"role":"main"})
    v = dict(renderExecutionReceipt=execution,satisfied=True,cameraBookmarkId="hero",captureTick=120,
             deterministicSeed=2603,fixedTimeNumerator=1,fixedTimeDenominator=60,observedPipeline="deferred",
             captureCarryingFrameSequence=9,captureSurfaceGeneration=1,manifestContentSha256="0"*64)
    result = dict(renderDiagnostics=d,visualContractReceipt=v,presentedFrameSequence=9,backend="dx12",
                  requestedBackend="dx12",fallbackReasons=[],width=2560,height=1440,quality="high",
                  actualRenderPath="direct",sampleName=c.SCENE,showcaseProfile="cinematic",
                  enabledFeatures=["IncidentLitSelectedLobeReflections"] if ray else [],
                  assets=[dict(verified=True,id=name,observedContentIdentity=dict(digest=name)) for name in ("a","b")])
    result["pass"] = True
    return result


class ContactTests(unittest.TestCase):
    def test_only_trace_body_and_same_interface(self):
        self.assertEqual(c.change(SOURCE,"stock"),SOURCE)
        a,b = "SSRTraceOutput PSTrace(", "float RVX_ProbeInfluence("
        for arm in ("front","near"):
            text = c.change(SOURCE,arm)
            self.assertEqual(SOURCE[:SOURCE.index(a)],text[:text.index(a)])
            self.assertEqual(SOURCE[SOURCE.index(b):],text[text.index(b):])
            self.assertEqual(re.findall(r"register\([^)]*\)",text),re.findall(r"register\([^)]*\)",SOURCE))
            self.assertEqual(text.count("hasVerifiedFront = true;"),2)
            self.assertIn("bool hasVerifiedFront = false;",text)
            self.assertIn("if (!hasVerifiedFront)",text)
            self.assertIn("mip == 0u ? frontMargin : TraceParameters.y",text)
            self.assertIn("entryRayDepth < sceneDepth - frontMargin",text)
            self.assertIn("candidateSceneDepth - frontMargin",text)
            self.assertIn("if (!projected)",text)
            self.assertIn("if (refinedProjected)",text)
            self.assertIn("RVX_ConfirmedSSRHitConfidence(hitUV, hitDistance, roughness)",text)

    def test_launch_and_final_guards(self):
        front,near = (c.change(SOURCE,k) for k in ("front","near"))
        for fragment in ("world + normal * (TraceParameters.y * 2.0);","TraceParameters.y * 0.5,",
                         "abs(refinedDelta) <= TraceParameters.y)"):
            self.assertIn(fragment,front)
            self.assertNotIn(fragment,near)
        for fragment in ("RVX_TexelCenterUV(sourcePixel, renderExtent)", "dot(rayDirection, normal) > 0.025",
                         "const float fineStep = 2.0 * contactBias;", "world + normal * contactBias;",
                         "any(refinedPixel != sourcePixel)", "!RVX_IsBackgroundDepth(StageSource.Load(",
                         "back > front && back >= fineStep && refinedDelta >= -frontMargin",
                         "abs(refinedDelta) <= min(TraceParameters.y, 4.0 * contactBias)"):
            self.assertIn(fragment,near)
        for depth in (.01,1.,4.,5.,12.,100.):
            bias = min(.1,max(.002,min(depth*.001,.01)))
            self.assertTrue(0 < .5*bias < 2*bias < .05)
            self.assertLessEqual(4*bias,.1)

    def test_increasing_depth_keeps_stock_for_other_directions(self):
        for arm in ("forward", "short"):
            text = c.change(SOURCE, arm)
            self.assertIn("dot(rayDirection, CameraForward.xyz) > 0.0", text)
            self.assertIn("advance ? 0.5 * contactBias : TraceParameters.y", text)
            self.assertIn("abs(refinedDelta) <= TraceParameters.y", text)
            self.assertIn("const float3 world = RVX_ReconstructWorld(uv, deviceDepth);", text)
            self.assertEqual(text.count("hasVerifiedFront = true;"), 2)
        self.assertIn("!advance || (any(refinedPixel != sourcePixel)", c.change(SOURCE,"short"))

    def test_supplemental_interval_and_original_bracket_are_separate(self):
        for arm, primary in (("fill","OriginalTrace"),("first","ContactTrace")):
            text = c.change(SOURCE, arm)
            self.assertIn("SSRTraceOutput primary = "+primary+"(input);", text)
            self.assertEqual(text.count("SSRTraceOutput PSTrace("), 1)
            self.assertEqual(text.count("bool hasVerifiedFront = false;"), 2)
            self.assertEqual(text.count("if (travel > stop)"), 1)
            self.assertEqual(text.count("if (travel > TraceParameters.x)"), 1)
            self.assertIn("back <= stop && dot(rayDirection",text)
            self.assertIn("const float cellExitTravel = min(\n            stop,",text)

    def test_missing_duplicate_and_repeated_edits(self):
        with self.assertRaises(ValueError):
            c.change(SOURCE,"unsupported")
        for arm in ("front","near"):
            for broken in (SOURCE+SOURCE,c.change(SOURCE,arm),SOURCE.replace("entryRayDepth <", "entryRayDepth <=")):
                with self.assertRaises(ValueError):
                    c.change(broken,arm)

    def test_signed_region_scores_and_exact_baseline(self):
        ray = c.np.full((1,3,3),100,dtype=c.np.uint8)
        stock = ray.copy()
        stock[0,0] = 255
        candidate = ray.copy()
        candidate[0,1] = 130
        result = c.score(stock,candidate,ray)
        self.assertEqual([result[k] for k in ("improved","worsened","changed","pixels")],[1,1,2,3])
        self.assertAlmostEqual(result["deltaMae"],-125/3,places=4)
        self.assertEqual(result["stockWhite"],1)
        self.assertEqual(c.score(stock,stock,ray)["deltaMae"],0)
        with self.assertRaises(ValueError):
            c.score(stock[:,:1],candidate,ray)

    def test_quality_is_not_automatic(self):
        regions = {name:dict(deltaMae=0.) for name in c.ROIS}
        self.assertFalse(c.grade(regions)["passed"])
        regions["hearth"]["deltaMae"] = -5.
        self.assertTrue(c.grade(regions)["passed"])
        for name in ("pot","window","full","hearthWide","mirror"):
            changed = deepcopy(regions)
            changed[name]["deltaMae"] = 1.
            self.assertFalse(c.grade(changed)["passed"])

    def test_reference_requires_real_incident_lighting(self):
        a,b = receipt(True),receipt(False)
        self.assertEqual(c.capture_identity(a,"dx12",True)["identity"],
                         c.capture_identity(b,"dx12",False)["identity"])
        for key,value in (("diffuseGIFrameSequence",3),("litReflectionRays",0),("presentedSSRTrace",{}),
                          ("diffuseGIInvalidSamples",1),("diffuseGIHistoryCommitted",False)):
            altered = deepcopy(a)
            altered["renderDiagnostics"][key] = value
            with self.subTest(key=key),self.assertRaises(ValueError):
                c.capture_identity(altered,"dx12",True)
        for key,value in (("cameraBookmarkId","other"),("captureTick",360),("deterministicSeed",2617)):
            altered = deepcopy(a)
            altered["visualContractReceipt"][key] = value
            with self.assertRaises(ValueError):
                c.capture_identity(altered,"dx12",True)


if __name__ == "__main__":
    unittest.main()

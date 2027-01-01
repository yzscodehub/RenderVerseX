"""Offline ABI, routing and energy checks. No device, compiler, or cooked assets."""
import ast
from itertools import product
import json
import math
import re
import struct
import unittest

import cook_retrace as cook

RAY = (cook.SOURCE/cook.RAY).read_text(encoding="utf-8-sig")
SSR = (cook.SOURCE/cook.SSR).read_text(encoding="utf-8-sig")
BODY = cook.BODY.read_text(encoding="utf8")


def replace_lobe(scene,baseline,response,pre_exposure,samples):
    # Independent direct weighted blend: keep the old term for each miss.
    total = matched = 0.
    for weight,hits,thin,radiance in samples:
        if not (0<=thin<=hits and math.isfinite(radiance) and radiance>=0 and math.isfinite(weight)):
            raise ValueError("invalid sample")
        if weight<=0:
            continue
        matched += weight*(response*radiance*pre_exposure if hits>thin else baseline)
        total += weight
    return scene-baseline+matched/total if total else scene


def fake_parts(asset,entry):
    def field(name):
        return struct.pack("<I",len(name))+name.encode()
    return [field(asset)+field(entry),b"permutation",b"bytecode",b"reflection"]


class RetraceTests(unittest.TestCase):
    def test_modes_keep_original_raygen_and_bindings(self):
        out = cook.shader(cook.RAY,RAY)
        self.assertIn("GIEnvironmentAndBias.w == 2.0 || GIEnvironmentAndBias.w == 3.0",out)
        self.assertIn("const bool trace = GIEnvironmentAndBias.w == 3.0;",out)
        self.assertLess(out.index("RetraceGlobalFallback(pixel);"),out.index("GIOutput[pixel]=0;"))
        self.assertEqual(out[out.index("    GIOutput[pixel]=0;"):],RAY[RAY.index("    GIOutput[pixel]=0;"):])
        for pattern in (r"register\(\w+\)",r'#include "[^"]+"',r'\[shader\("\w+"\)\]'):
            self.assertEqual(re.findall(pattern,out),re.findall(pattern,RAY))
        self.assertIn("bytes != 256u && bytes != 256u + maskBytes",out)
        self.assertIn("allMiss = valid && !applied && rayCount > 0u;",out)
        self.assertIn("!applied && any(asuint(outputColor) != asuint(scene))",out)
        self.assertIn("GIPointLightHeader.x != 0u",out)
        for anchor in ("GITextures[254].Load(texel)", "GITextures[255].Load(texel)",
                       "GINormal.Load(texel)", "GIReceiverResponse.Load(texel).x"):
            self.assertIn(anchor,BODY)

    def test_resolve_classifies_only_zero_confidence(self):
        changed = cook.shader(cook.SSR,SSR)
        self.assertEqual(changed.replace("const bool screenSpaceRoute = confidence != 0.0;",
                                         "const bool screenSpaceRoute = confidence > 0.001;"),SSR)
        self.assertIn("probeTotal > RVX_SSR_EPSILON ? 0.66666667 : 1.0",changed)
        self.assertIn("route == 1.0 && guide.w == 1.0",BODY)
        self.assertIn("guide.z >= 0.0 && guide.z <= 0.1 && surface.w >= 0.95",BODY)
        self.assertIn("if (trace && eligible)",BODY)
        for confidence,probe,lobe,rough,metal in product((0.,.0001,.1), (False,True), (1,2),
                                                         (.04,.10,.11), (.93,.95,1.)):
            route = 1/3 if confidence!=0 else 2/3 if probe else 1.
            eligible = route==1 and lobe==1 and rough<=.10 and metal>=.95
            self.assertEqual(eligible,not confidence and not probe and lobe==1 and rough!=.11 and metal!=.93)

    def test_misses_thin_segments_and_unequal_weights(self):
        scene,baseline,response,scale = 12.,8.,.5,.25
        samples = [(1.,0,0,10000.),(.6,2,2,300.),(.4,2,1,16.),(0.,1,0,200.)]
        self.assertEqual(replace_lobe(scene,baseline,response,scale,[]),scene)
        self.assertEqual(replace_lobe(scene,baseline,response,scale,samples[:2]),scene)
        self.assertAlmostEqual(replace_lobe(scene,baseline,response,scale,samples),10.8)
        self.assertEqual(replace_lobe(scene,baseline,response,scale,[(1.,1,0,0.)]),4.)
        self.assertEqual(replace_lobe(scene,baseline,response,scale,[(1.,1,0,64.)]),scene)
        self.assertIn("hitCount - beforeHits > transmissionCount - beforeThin",BODY)
        self.assertIn("scene.rgb + contactWeight * (replacement - baseline * hitWeight) / weightSum",BODY)
        self.assertEqual(BODY.count("RVXExposureProducerScale("),1)
        self.assertIn("float4 outputColor = scene;",BODY)
        self.assertNotIn("outputColor.a =",BODY)
        for invalid in ((1,0,1,4),(1,1,0,math.nan),(1,1,0,-1)):
            with self.assertRaises(ValueError):
                replace_lobe(scene,baseline,response,scale,[invalid])

    def test_counter_layout_and_statistical_regions(self):
        self.assertEqual(len(cook.COUNTERS),28)
        self.assertIn("RetraceCounters(0u, uint4(rayCount, valid ? 0u : 1u, hitCount, transmissionCount))",BODY)
        self.assertIn("RetraceCounters(32u, classification);",BODY)
        self.assertIn("WaveActiveSum(counts)",BODY)
        self.assertIn("WaveIsFirstLane()",BODY)
        self.assertEqual(BODY.count("GIDiagnostics.InterlockedAdd(byteOffset"),4)
        # Use the declared rectangles, never screenshot-derived thresholds.
        source = cook.GI/"Reflections/RoomFinish/study_finish.py"
        assignment, = (n.value for n in ast.parse(source.read_text(encoding="utf8")).body
                       if isinstance(n,ast.Assign) and any(getattr(t,"id",None)=="ROIS" for t in n.targets))
        boxes = {k.arg:ast.literal_eval(k.value) for k in assignment.keywords}
        for index,region in enumerate(cook.REGIONS[1:],3):
            rect = ",".join(map(str,boxes[region]))
            call = f"RetraceRegion(pixel, uint4({rect}), {16*index}u, classification);"
            self.assertEqual(BODY.count(call),1)
            self.assertGreater(BODY.index(call),BODY.index("GIOutput[pixel] = outputColor;"))
            self.assertEqual(cook.COUNTERS[index*4],region+".examined")

    def test_strict_source_and_entry_anchors(self):
        for program,text in ((cook.RAY,RAY),(cook.SSR,SSR)):
            for broken in (text+text,cook.shader(program,text),""):
                with self.assertRaises(ValueError):
                    cook.shader(program,broken)
        with self.assertRaises(ValueError):
            cook.shader("RayTracing/LayeredDiffuseGI.hlsl",RAY)
        spec = json.loads((cook.SOURCE/"Programs.rvxshadercatalog.json").read_bytes())
        for api in ("DX12","Vulkan"):
            slim = cook.selected(spec,api)
            self.assertEqual({row["entry"] for row in slim["programs"]},{"DiffuseGIRayGen","PSResolve"})
            for bad in (slim["programs"][:1],slim["programs"]*2):
                with self.assertRaises(ValueError):
                    cook.selected(dict(programs=bad),api)

    def test_reject_layout_drift_and_wrong_ray_entry(self):
        original = fake_parts(cook.RAY,"DiffuseGIRayGen")
        updated = original.copy()
        updated[2] = b"changed"
        self.assertEqual(cook.validate_parts(original,updated),cook.RAY)
        for i in range(4):
            bad = updated.copy()
            bad[i] = original[i] if i==2 else b"other"
            with self.assertRaises(ValueError):
                cook.validate_parts(original,bad)
        wrong = fake_parts(cook.RAY,"DiffuseGIAnyHit")
        with self.assertRaises(ValueError):
            cook.validate_parts(wrong,[*wrong[:2],b"changed",wrong[3]])

    def test_only_existing_t10_range_can_become_visible_in_raygen(self):
        other = struct.pack("<I7s4I",7,b"GIDepth",0,2,4,1)
        table = struct.pack("<I10s4I",10,b"GITextures",0,10,4,256)
        original = struct.pack("<2I",1,1)+other+bytes(12)
        fresh = struct.pack("<2I",1,2)+other+table+bytes(12)
        self.assertTrue(cook.compatible_layout(cook.RAY,original,fresh))
        self.assertFalse(cook.compatible_layout(cook.SSR,original,fresh))
        for value in (fresh[:-1],fresh+table,fresh.replace(table,table[:-4]+struct.pack("<I",128)),
                      fresh.replace(other,b"garbage"),fresh.replace(table,table.replace(b"GITextures",b"GhostTable"))):
            self.assertFalse(cook.compatible_layout(cook.RAY,original,value))

    def test_only_two_replacements(self):
        baseline = dict(a="1",b="2",c="3")
        changed = dict(a="new",c="new2")
        good = {**baseline,**changed}
        cook.check_package(baseline,good,changed)
        for bad in (baseline,dict(good,b="drift"),dict(good,extra="new"),changed):
            with self.assertRaises(ValueError):
                cook.check_package(baseline,bad,changed)

    def test_private_asset_cannot_replace_primary(self):
        row = fake_parts(cook.SECONDARY,"DiffuseGIRayGen")
        self.assertEqual(cook.original_asset(row),fake_parts(cook.RAY,"DiffuseGIRayGen"))
        with self.assertRaises(ValueError):
            cook.original_asset(fake_parts(cook.RAY,"DiffuseGIRayGen"))
        stock = dict(ray="control",ssr="before")
        additions = dict(extra="retrace",ssr="strict")
        cook.check_package(stock,{**stock,**additions},additions,extra="extra")
        for invalid in (additions,dict(ray="changed",**additions),dict(ray="control",injected="?",**additions)):
            with self.assertRaises(ValueError):
                cook.check_package(stock,invalid,additions,extra="extra")

    def test_contact_horizon_applies_only_before_first_hit(self):
        bounded = cook.shader(cook.RAY,RAY,"contact")
        self.assertIn("GIEnvironmentAndBias.w==3.0 && segment==0u",bounded)
        self.assertEqual(bounded.count("shortSegment ? min(GICameraAndDistance.w,0.20)"),1)
        self.assertNotIn("shortSegment",cook.shader(cook.RAY,RAY,"full"))
        with self.assertRaises(ValueError):
            cook.shader(cook.RAY,RAY,"unknown")

    def test_grazing_fades_without_screen_coordinates(self):
        grazing = cook.shader(cook.RAY,RAY,"grazing")
        self.assertEqual(grazing.replace("#define RVX_CONTACT_GRAZING 1\n",""),cook.shader(cook.RAY,RAY,"contact"))
        block = grazing.split("#if defined(RVX_CONTACT_GRAZING)")[1].split("#endif")[0]
        self.assertIn("1.0-smoothstep(0.2,0.35,cosine)",block)
        self.assertIn("cosine > 0.0 && contactWeight > 0.0",block)
        self.assertNotIn("uint4(",block)
        self.assertNotIn("pixel.",block)


if __name__=="__main__":
    unittest.main()

"""Offline geometry, reconstruction, source and package checks."""
import json
import math
import struct
import unittest
from unittest.mock import patch

import cook_probe as cook

TEXT = {a:(cook.SOURCE/a).read_text(encoding="utf-8-sig") for a in cook.ENTRIES}
RAY = cook.shader(cook.RAY,TEXT[cook.RAY])
FILTER = cook.shader(cook.SPATIAL,TEXT[cook.SPATIAL])


def anchor(p,phase):
    return ((p[0]&~3)+1+(phase&1),(p[1]&~3)+1+(phase>>1))


def compatible(x,z,agreement=1,distance=10):
    # Synthetic fronto-parallel receiver at (0,0,distance).
    d = math.hypot(x,distance+z)
    scale = min(d,distance)
    return (agreement>=.98 and math.isfinite(d) and distance+z>.2*d and abs(d-distance)<.005*scale
            and math.hypot(x,z)<min(.40,.005*scale) and abs(z)<min(.035,.0006*scale))


class Probe(unittest.TestCase):
    def test_grid_no_cycles_or_offscreen_taps(self):
        for base in ((0,0),(740,124),(2556,1436)):
            for x in range(base[0],base[0]+4):
                for y in range(base[1],base[1]+4):
                    p = x,y
                    for scramble in range(4):
                        visited = set()
                        for tick in range(4):
                            phase = tick ^ scramble
                            q = anchor(p,phase)
                            visited.add(q)
                            self.assertEqual(q,anchor(q,phase))
                            self.assertTrue(0<q[0]<2559 and 0<q[1]<1439)
                            self.assertLessEqual(max(abs(x-q[0]),abs(y-q[1])),2)
                            tag, = struct.unpack("<e",struct.pack("<e",phase+2))
                            self.assertEqual(q,anchor(p,int(tag)-2))
                        self.assertEqual(len(visited),4)
        self.assertIn("all(pixel == anchor)",RAY)
        self.assertIn("GIExtentSamplesSeed.w ^ GIHash(cell.x+640u*cell.y)",RAY)

    def test_distance_and_plane_rejection(self):
        self.assertTrue(compatible(.012,.001))
        self.assertTrue(compatible(.20,.01,distance=100))
        for args in ((.012,.008),(.01,.001,.97),(.08,0),(.41,0,1,200),
                     (0,.04,1,200),(math.inf,0),(0,math.nan),(0,-10)):
            self.assertFalse(compatible(*args))
        for term in ("dot(normal,n) < 0.98","abs(d-distanceToEye) < 0.005*scale",
                     "max(abs(dot(delta,normal)),abs(dot(delta,n)))","depth > 0 && depth < 1",
                     "response.a != 1.0","dot(normal,eye) <= 0.2*d","GIInverseViewProjection",
                     "int2(pixel)+steps[i]","int2(anchor)+steps[i]","!GorgeCompatible(anchor,"):
            self.assertIn(term,RAY)

    def test_traced_sequence_and_material_response(self):
        original = TEXT[cook.RAY]
        self.assertEqual(RAY[RAY.index("        uint seed=GIHash(pixel.x"):RAY.index("    GIOutput[pixel]=sharedProbe")],
                         original[original.index("        uint seed=GIHash(pixel.x"):original.index("    GIOutput[pixel]=float4(irradiance,1);")])
        self.assertIn("if (valid && !backfacing) sharedProbe = GorgeShare",RAY)
        self.assertIn("!sharedProbe && valid && sampleIndex",RAY)
        self.assertIn("GIEnvironmentAndBias.w != 0.0 || GIPointLightHeader.x != 0u",RAY)
        self.assertIn("GIExtentSamplesSeed.z != 1u",RAY)
        self.assertNotIn("response.rgb*",RAY)
        self.assertNotIn("GIReceiverResponse",FILTER.split("#else")[1])
        self.assertIn("WaveActiveCountBits(true)",RAY)

    def test_first_step_and_invalid_neighbor_guards(self):
        self.assertLess(FILTER.index("if (!GorgeRestore("),FILTER.index("float3 sum=0"))
        self.assertIn("ExtentAndStep.z != 1u || ExtentAndStep.w != 0u",FILTER)
        self.assertIn("center.a != floor(center.a)",FILTER)
        self.assertIn("any(source >= ExtentAndStep.xy) || all(source == pixel)",FILTER)
        self.assertIn("return GorgeValid(center);",FILTER)
        self.assertIn("value.a == 1.0 && all(isfinite(value.rgb))",FILTER)
        self.assertIn("value = center;",FILTER)
        self.assertIn("|| !GorgeValid(value)",FILTER)
        self.assertIn("? filtered : center.rgb,1.0)",FILTER)
        self.assertIn("MaterialIdentity.Load",FILTER)

    def test_catalog_and_unique_anchors(self):
        spec = json.loads((cook.SOURCE/"Programs.rvxshadercatalog.json").read_bytes())
        rows = cook.selection(spec)["programs"]
        self.assertEqual({p["entry"] for p in rows},{"DiffuseGIRayGen","CSMain"})
        for bad in (rows[:1],rows*2):
            self.assertRaises(ValueError,cook.selection,dict(programs=bad))
        for asset,text in TEXT.items():
            for bad in ("",text+text,cook.shader(asset,text)):
                self.assertRaises(ValueError,cook.shader,asset,bad)
        self.assertRaises(ValueError,cook.shader,"LayeredDiffuseGI.hlsl",TEXT[cook.RAY])

    def test_binary_delta_and_hits(self):
        for asset in cook.ENTRIES:
            stock = [cook.key(asset),bytes(4),b"DXBCoriginal",b"layout"]
            candidate = [*stock[:2],b"DXBCprobe",stock[3]]
            self.assertEqual(cook.validate(stock,candidate),asset)
            for i in range(4):
                bad = candidate.copy()
                bad[i] = stock[i] if i==2 else b"other"
                self.assertRaises(ValueError,cook.validate,stock,bad)
        overrides = {"DX12/768c615157ca35a7.rvxshader":cook.RAY,"DX12/3c3fbeba1b829269.rvxshader":cook.SPATIAL}
        baseline = {cook.MARKER:"marker","anyhit":"stock","closesthit":"stock",**dict.fromkeys(overrides,"original")}
        changes = dict.fromkeys(overrides,"new")
        merged = {**baseline,**changes}
        cook.check_package(baseline,merged,changes,overrides)
        for bad in (baseline,changes,dict(merged,anyhit="alpha"),dict(merged,closesthit="changed"),dict(merged,extra="x")):
            self.assertRaises(ValueError,cook.check_package,baseline,bad,changes,overrides)

    def test_fresh_only(self):
        with patch.object(cook,"HOME",cook.HERE),patch.object(cook.Path,"cwd",return_value=cook.ROOT), \
             patch.object(cook.Path,"mkdir",side_effect=FileExistsError) as mkdir:
            self.assertRaises(ValueError,cook.main,"../unsafe")
            mkdir.assert_not_called()
            self.assertRaises(FileExistsError,cook.main,"existing")
            mkdir.assert_called_once_with()


if __name__=="__main__":
    unittest.main()

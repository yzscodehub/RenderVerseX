"""Offline source admission, alpha semantics and artifact delta checks."""
from itertools import product
import json
import struct
import unittest
from unittest.mock import patch

import cook_alpha as cook

RAY = (cook.SOURCE/cook.RAY).read_text(encoding="utf-8-sig")
BODY = cook.BODY.read_text(encoding="utf8").rstrip()
KEY = "DX12/42d9903151d5a027.rvxshader"


class MaskedAlpha(unittest.TestCase):
    def test_only_anyhit(self):
        private = cook.shader(RAY)
        self.assertEqual(private.replace(BODY,cook.ORIGINAL),RAY)
        for term in ("uint3 indices; if (!GILoadIndices(g,indices)) return false;",
                     "float3 bary = float3(1-hit.barycentrics.x-hit.barycentrics.y,hit.barycentrics);",
                     "float4 base = m.BaseColorFactor, sampled;",
                     "if (!GISample(m.BaseColorTextureTableIndex,m.BaseColorTextureSampling,g,indices,bary,sampled)) return false;",
                     "base *= sampled;", "alpha = base.a;"):
            self.assertEqual(BODY.count(term),1)
            self.assertIn(term,RAY)
        self.assertEqual(BODY.count("GISample("),1)
        for term in ("GIResolve(","GINormals","GITangents","NormalTexture","EmissiveTexture",
                     "MetallicRoughnessTexture","AcceptHit","TraceRay("):
            self.assertNotIn(term,BODY)
        for text in ("",private,RAY+RAY,RAY.replace("~31u","~63u"),RAY.replace("IgnoreHit();","return;")):
            self.assertRaises(ValueError,cook.shader,text)

    def test_masked_only_fail_closed(self):
        self.assertLess(BODY.index("id >= count || id >= geometryCount"),BODY.index("GIMaterials[id]"))
        for term in ("count != 887u","geometryCount != 887u","RT_ALPHA_TEST_ENABLED",
                     "RT_ALPHA_HAS_RESOLVED_BASE_COLOR_TEXTURE","RT_ALPHA_INDEX_FORMAT_UINT32",
                     "RT_MATERIAL_ALPHA_TEST) == 0","RT_MATERIAL_TRANSPARENT) != 0",
                     "RT_MATERIAL_HAS_BASE_COLOR_TEXTURE) == 0","g.IndexBufferTableIndex != 0u",
                     "g.UVBufferTableIndex != 0u","g.BaseColorUVSet != 0u","m.BaseColorTextureTableIndex >= 42u",
                     "g.BaseColorTextureTableIndex >= 6u","(g.Flags & required) != required"):
            self.assertLess(BODY.index(term),BODY.index("GILoadIndices("))
        self.assertIn("if (!GorgeResolveAlpha(hit,alpha,cutoff)) { payload.valid=0; return; }",BODY)
        self.assertIn("return isfinite(alpha) ? true : GIInvalid(8);",BODY)
        self.assertNotIn("payload.valid=1",BODY)

    def test_alpha_factor_and_strict_cutoff(self):
        self.assertIn("cutoff = m.MaterialFactors.z;",BODY)
        self.assertIn("if (alpha < cutoff) IgnoreHit();",BODY)
        self.assertEqual(BODY.count("IgnoreHit()"),1)
        def f32(x):
            return struct.unpack("<f",struct.pack("<f",x))[0]
        for factor,sampled,cutoff in product((0,.25,.5,1),(0,.5-2**-25,.5,.5+2**-24,1),(.25,.5,1)):
            stock = [f32(a*b) for a,b in zip((.2,.1,.9,factor),(.4,.5,.2,sampled))]
            self.assertEqual(stock[3]<cutoff,f32(factor*sampled)<cutoff)

    def test_unique_catalog_entry(self):
        spec = json.loads((cook.SOURCE/"Programs.rvxshadercatalog.json").read_bytes())
        row, = cook.selection(spec)["programs"]
        self.assertEqual((row["stage"],row["entry"]),("AnyHit","DiffuseGIAnyHit"))
        for bad in ([],[row,row],[dict(row,stage="ClosestHit")],[dict(row,backends=["Vulkan"])]):
            self.assertRaises(ValueError,cook.selection,dict(programs=bad))

    def test_reflection_subset_and_original_key(self):
        control = [b"".join(map(cook.field,(cook.RAY,cook.ENTRY,"lib_6_3",cook.ENTRY))),
                   bytes(4),b"DXBCstock",cook.reflection(cook.BINDINGS)]
        def private(bindings):
            return [*control[:2],b"DXBCcandidate",cook.reflection(bindings)]
        for removed in ((),(522,),(650,),(522,650)):
            rows = [r for r in cook.BINDINGS if r[1] not in removed]
            self.assertEqual(cook.validate(control,private(rows)),list(removed))
        for bad in (rows[:-1],rows[1:],rows[::-1],rows+[rows[0]],rows+[("Extra",1,1,1)],
                    [("GIMaterials",8,8,2),*rows[1:]]):
            self.assertRaises(ValueError,cook.validate,control,private(bad))
        for i,corrupt in enumerate((b"different entry",b"other permutation",control[2],control[3]+b"x")):
            candidate = private(rows)
            candidate[i] = corrupt
            self.assertRaises(ValueError,cook.validate,control,candidate)

    def test_only_one_delta_with_marker(self):
        stock = {cook.MARKER:"marker",KEY:"original","raygen":"control","closest":"control2"}
        changed = {KEY:"candidate"}
        good = {**stock,**changed}
        cook.check_package(stock,good,changed,KEY)
        for bad in (stock,changed,dict(good,raygen="x"),dict(good,closest="x"),dict(good,extra="x"),
                    {k:v for k,v in good.items() if k!=cook.MARKER}):
            self.assertRaises(ValueError,cook.check_package,stock,bad,changed,KEY)

    def test_no_overwrite(self):
        with patch.object(cook,"HOME",cook.HERE),patch.object(cook.Path,"cwd",return_value=cook.ROOT), \
             patch.object(cook.Path,"mkdir",side_effect=FileExistsError) as mkdir:
            self.assertRaises(ValueError,cook.main,"../unsafe")
            mkdir.assert_not_called()
            self.assertRaises(FileExistsError,cook.main,"existing")
            mkdir.assert_called_once_with()


if __name__=="__main__":
    unittest.main()

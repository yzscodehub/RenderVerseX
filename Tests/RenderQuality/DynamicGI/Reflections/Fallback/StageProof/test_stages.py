"""Static tests for the private stage capture ABI. No cook or device."""
import json
import re
import struct
import unittest

import cook_stages as stage

RAY = (stage.SOURCE/stage.RAY).read_text(encoding="utf-8-sig")
BODY = stage.BODY.read_text(encoding="utf8")


def program(asset,code,layout):
    def field(s):
        return struct.pack("<I",len(s))+s.encode()
    return [field(asset)+field("DiffuseGIRayGen"),b"key",code,layout]


class StageProof(unittest.TestCase):
    def test_only_copy_branch(self):
        private = stage.shader(RAY)
        self.assertEqual(private.replace(BODY+"\n","",1).replace(stage.BRANCH,"",1),RAY)
        self.assertIn("GIEnvironmentAndBias.w == 2.0",stage.BRANCH)
        self.assertIn("StageReadback(pixel);\n        return;",stage.BRANCH)
        self.assertEqual(BODY.count("GIOutput[pixel]"),1)
        self.assertIn("const float4 scene = GITextures[254].Load(texel);\n    GIOutput[pixel] = scene;",BODY)
        for bad in (private,RAY+RAY,"",RAY.replace("register(t10)","register(t11)")):
            with self.assertRaises(ValueError):
                stage.shader(bad)

    def test_grid_exact_coverage(self):
        self.assertNotIn("DispatchRaysDimensions(",BODY)
        self.assertIn("capture && all((pixel & 3u) == 2u)",BODY)
        self.assertIn("256u + ((pixel.y >> 2u) * 640u + (pixel.x >> 2u)) * 64u",BODY)
        self.assertIn("bytes == 256u + 640u * 360u * 64u",BODY)
        self.assertIn("!capture && bytes != 256u",BODY)
        cursor = 256
        for y in range(2,1440,4):
            for x in range(2,2560,4):
                if 256+((y>>2)*640+(x>>2))*64 != cursor:
                    self.fail("hole or duplicate")
                cursor += 64
        self.assertEqual(cursor,stage.CAPTURE_BYTES)
        self.assertEqual(cursor,14745856)

    def test_stage_order_and_little_endian_halves(self):
        self.assertIn("halves.xz | (halves.yw << 16u)",BODY)
        self.assertIn("uint4(asuint(depth), normal, guide)",BODY)
        self.assertIn("GIReflectionGuide.Load(texel).xy",BODY)
        self.assertIn("StageHalf4(GINormal.Load(texel), valid)",BODY)
        values = (-0.,1.,-2.,65504.)
        halves = struct.unpack("<4H",struct.pack("<4e",*values))
        words = [halves[i] | (halves[i+1]<<16) for i in (0,2)]
        self.assertEqual(words,[0x3c008000,0x7bffc000])
        self.assertEqual(struct.unpack("<4e",struct.pack("<2I",*words)),values)
        slots = re.findall(r"Store2\(offset \+ (\d+)u, StageHalf4\((.*?), valid\)\);",BODY)
        self.assertEqual(slots,[(str(16+8*i),"scene" if i==4 else f"GITextures[{250+i}].Load(texel)")
                                for i in range(6)])

    def test_header_only(self):
        self.assertIn("WaveActiveSum(uint3(1u, valid ? 0u : 1u, samplePixel ? 1u : 0u))",BODY)
        self.assertIn("GIDiagnostics.Store(12u, GIExtentSamplesSeed.z)",BODY)
        self.assertEqual(re.findall(r"GIDiagnostics.InterlockedAdd\((\d+)u, counts\.(\w)",BODY),
                         [("0","x"),("4","y"),("8","z")])
        self.assertEqual(set(re.findall(r"GIDiagnostics\.\w+\((\d+)u,",BODY)),{"0","4","8","12"})

    def test_pair_catalog(self):
        spec = json.loads((stage.SOURCE/"Programs.rvxshadercatalog.json").read_bytes())
        for target in ("Vulkan","DX12"):
            primary,private = stage.selection(spec,target)["programs"]
            self.assertEqual(primary["asset"],stage.RAY)
            self.assertEqual(private,dict(primary,asset=stage.SECONDARY))
            for rows in ([],[primary,primary],[primary,private]):
                with self.assertRaises(ValueError):
                    stage.selection(dict(programs=rows),target)

    def test_key_and_reflection(self):
        layout = struct.pack("<2I",1,0)+bytes(12)
        table = struct.pack("<I10s4I",10,b"GITextures",0,10,4,256)
        extended = struct.pack("<2I",1,1)+table+bytes(12)
        primary = program(stage.RAY,b"old",layout)
        def validate(row):
            return stage.base.validate_parts(primary,stage.base.original_asset(row))
        self.assertEqual(validate(program(stage.SECONDARY,b"new",extended)),stage.RAY)
        for bad in (program(stage.RAY,b"new",extended),program(stage.SECONDARY,b"old",layout),
                    program(stage.SECONDARY,b"new",extended[:-1])):
            with self.assertRaises(ValueError):
                validate(bad)

    def test_only_one_new_program(self):
        stock = dict(gi="ray",ssr="pixel")
        change = dict(extra="proof")
        full = {**stock,**change}
        stage.check_package(stock,full,change)
        for invalid in (stock,change,dict(full,gi="new"),dict(full,ssr="new"),dict(full,other="new")):
            with self.assertRaises(ValueError):
                stage.check_package(stock,invalid,change)
        with self.assertRaises(ValueError):
            stage.check_package(stock,stock,dict(gi="ray"))


if __name__ == "__main__":
    unittest.main()

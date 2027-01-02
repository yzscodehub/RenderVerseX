"""In-memory counterexamples for lossless part addresses and conditional hit policies."""
from io import BytesIO
import struct
import unittest
from unittest.mock import patch

import numpy as np

import rt_parts as rt


def fixture():
    # Vertices 0 and 3 share position but differ in UV, tangent handedness and normal.
    attrs = dict(position=[[0,0,0],[1,0,0],[0,1,0],[0,0,0],[-1,0,0]],
                 uv=[[0,0],[1,0],[0,1],[1,1],[0,0]], normal=[[0,0,1]]*3+[[0,1,0]]*2,
                 tangent=[[1,0,0,1]]*3+[[1,0,0,-1]]*2)
    attrs = {k:np.array(v,"<f4") for k,v in attrs.items()}
    return rt.pages.Mesh("synthetic", np.array([[0,1,2],[3,2,4]],"<u4"), attrs, 0, 4, False)


def split(m):
    return rt.partition(m.triangles, len(m.positions), [np.array([1]), np.array([0])], capacity=3)


class PartTests(unittest.TestCase):
    def test_odd_triangle_word_tail_and_nonzero_part_base(self):
        m = fixture()
        groups = split(m)
        data, parts, stride = rt.pack(m.triangles, 5, groups, "parts16")
        self.assertEqual((len(data), parts[1]["first"], parts[1]["base"]), (16, 4, 3))
        self.assertEqual(rt.load_indices(data, 4, 3, stride).tolist(), [0,1,2])
        self.assertEqual(rt.load_indices(data, 1, 3, stride).tolist(), [0,2,0])
        with self.assertRaises(ValueError):
            rt.load_indices(data[:6], 0, 3, stride)
        info = rt.replay(m.triangles, m.attributes, (data, parts, stride))
        self.assertEqual(info["paddingBytes"], 4)
        data[6] = 1
        with self.assertRaisesRegex(ValueError, "padding"):
            rt.replay(m.triangles, m.attributes, (data, parts, stride))

    def test_width_control_and_mapping_identity(self):
        m = fixture()
        faces = m.triangles
        cases = [rt.replay(faces, m.attributes, rt.pack(faces, 5, split(m), name)) for name in rt.LAYOUTS[1:]]
        self.assertEqual(cases[0]["domainSha256"], cases[1]["domainSha256"])
        self.assertEqual(cases[0]["streamSha256"], cases[1]["streamSha256"])
        self.assertNotEqual(cases[0]["indexSha256"], cases[1]["indexSha256"])
        self.assertEqual(cases[0]["renumberedPrimitives"], 1)
        raw = bytearray(struct.pack("<4H", 65535, 1, 2, 0))
        self.assertEqual(int(rt.load_indices(raw,0,3,2)[0]), 65535)

    def test_coincident_vertices_are_not_interchangeable(self):
        m = fixture()
        uv = m.attributes["uv"]
        self.assertEqual(m.positions[0].tolist(), m.positions[3].tolist())
        self.assertFalse(np.array_equal(rt.interpolate(uv[[3,2,4]]), rt.interpolate(uv[[0,2,4]])))
        data, parts, stride = rt.pack(m.triangles, 5, [np.array([0,1])], "parts16")
        data[6:8] = b"\x00\x00"
        with self.assertRaisesRegex(ValueError, "source remap"):
            rt.replay(m.triangles,m.attributes,(data,parts,stride))

    def test_invalid_ordinals_and_addresses(self):
        m = fixture()
        for bad in ([0], [0,0], [0,2]):
            with self.assertRaises(ValueError):
                rt.partition(m.triangles,5,[np.array(bad)])
        for field in ("base", "first"):
            packed = rt.pack(m.triangles,5,split(m),"parts16")
            packed[1][1][field] += 1
            with self.assertRaises(ValueError):
                rt.replay(m.triangles,m.attributes,packed)

    def test_material_override_shadow_and_alpha_threshold(self):
        m = fixture()
        image = dict(usage="Color",format="BC7",width=8,height=8,depth=1,arrayLayers=1,mipLevels=4,srgb=1)
        material = dict(shading=0, workflow=0, alpha=1, blend=1, transmission=0., textureFlags=1,
                        bindings={"0":dict(uv=0, image=image, srgb=1, usage=0)})
        material["giIssues"] = rt.material_issues(material)
        row = dict(material=0, reason="non-opaque-material", world=np.eye(4))
        self.assertEqual(rt.classify(row,m,material), "masked-inputs-only")
        self.assertEqual(rt.classify(dict(row,material=3),m,material), "material-remap")
        self.assertEqual(rt.classify(row,m,dict(material,shading=3,transmission=.5)), "transmission")
        self.assertTrue(rt.opacity(.5,.5,.25,True,True))
        self.assertFalse(rt.opacity(.5,.5,.25,False,True))
        self.assertTrue(rt.opacity(.5,.5,.25,False,False))
        self.assertFalse(rt.opacity(.5,.49,.25,True,False))
        material["bindings"]["9"] = dict(material["bindings"]["0"],uv=1)
        material["giIssues"] = rt.material_issues(material)
        self.assertEqual(rt.classify(row,m,material), "mixed-or-unsupported-uv")

    def test_cook_fields_are_not_scene_gi_admission(self):
        m = dict(shading=0, workflow=0, alpha=0, blend=0, transmission=0., textureFlags=0, bindings={})
        self.assertEqual(rt.material_issues(m), [])
        self.assertEqual(rt.material_issues(dict(m,shading=2,workflow=2)), [])
        for fields, reason in ((dict(workflow=1),"unsupported-workflow"),
                              (dict(shading=1,textureFlags=32),"unsupported-shading"),
                              (dict(textureFlags=32),"unsupported-texture-slots"),
                              (dict(textureFlags=64),"nonthin-transmission"),
                              (dict(textureFlags=128),"nonthin-transmission"),
                              (dict(transmission=.1),"nonthin-transmission"),
                              (dict(shading=3),"unsupported-transparency"),
                              (dict(alpha=2,blend=3,translucencyPhase=1),"unsupported-transparency")):
            self.assertIn(reason, rt.material_issues(dict(m,**fields)))
        self.assertEqual(rt.material_issues(dict(m,shading=3,alpha=2,blend=2,translucencyPhase=1,
                                               transmission=.5,textureFlags=0xc0)), [])

    def test_table_capacity_and_level_zero_sampler(self):
        self.assertEqual(rt.sampler_flags((1,2,5,0)), 8|2|4)
        self.assertEqual(rt.sampler_flags((3,1,0,1)), 1|16)
        self.assertEqual(rt.sampler_flags((0,0,0,1)), 0)
        data = dict(uniqueMeshes=640, verifiedTextures=639, requestedUVStreams=640,
                    attributes={"uv":640, "uv1":200, "normal":640})
        layout = rt.tables([data])
        self.assertTrue(layout["oneLayout"]["withinCapacity"])
        self.assertEqual(layout["bothBound"]["excess"]["index"], 640)
        self.assertNotIn("textures", layout["bothBound"]["excess"])
        data["verifiedTextures"] = 641
        self.assertEqual(rt.tables([data])["oneLayout"]["excess"], {"textures":1})
        mats = [dict(alpha=0, bindings={}), dict(alpha=0,bindings={"0":dict(uv=1)})]
        self.assertEqual(rt.requested_uv([fixture()],mats,[]), 1)
        self.assertEqual(rt.requested_uv([fixture()],mats,[dict(mesh=0,material=1)]), 2)
        mats[0]["alpha"] = 1
        self.assertEqual(rt.requested_uv([fixture()],mats,[]), 0)

    def test_real_cook_abi_and_scene_gi_evaluate_different_contracts(self):
        from test_scene_page_inputs import definition, envelope
        data = envelope(definition((0,1), workflow=1))
        m = rt.pages.material_fields(data)
        self.assertEqual(m["bindings"], {str(k):v for k,v in rt.bindings(data, 3).items()})
        for value in m["bindings"].values():
            value["image"] = dict(width=1,height=1,depth=1,arrayLayers=1,mipLevels=1,format="RGBA8",
                                  usage=("Color","Normal")[value["usage"]],srgb=value["srgb"])
        self.assertEqual(rt.material_issues(m), ["unsupported-workflow","mixed-or-unsupported-uv"])

    def test_srgb_usage_and_extent_mismatch(self):
        image = dict(usage="Data",format="BC5",width=1048577,height=8,depth=1,arrayLayers=1,mipLevels=1,srgb=1)
        m = dict(shading=0, workflow=0, alpha=0, blend=0, transmission=0., textureFlags=1,
                 bindings={"0":dict(uv=0, image=image, srgb=1, usage=0)})
        self.assertEqual(set(rt.material_issues(m)), {"texture-extent", "texture-colorspace-or-usage"})
        image.update(width=8, usage="Color", format="RGB8")
        self.assertIn("unsupported-texture-format", rt.material_issues(m))

    @staticmethod
    def texture(name="BC7", compression="BC7", size=96):
        header = ("RVX_TEXTURE_PREBAKE_V1\nwidth=7\nheight=5\ndepth=1\nmipLevels=3\narrayLayers=1\n"
                  f"format={name}\nusage=Data\nsrgb=0\ncompression={compression}\ndataSize={size}\n"
                  "RVX_TEXTURE_DATA_BEGIN\n")
        return header.encode() + bytes(size) + b"\nRVX_TEXTURE_PREBAKE_END\n"

    def test_odd_mips_and_final_one_by_one_block(self):
        for name, sizes in (("RGBA8",[140,24,4]), ("BC1",[32,8,8]), ("BC3",[64,16,16]),
                            ("BC5",[64,16,16]), ("BC7",[64,16,16])):
            data = self.texture(name, "UncompressedRGBA" if name == "RGBA8" else name, sum(sizes))
            self.assertEqual(rt.texture_layout(BytesIO(data))["mipBytes"], sizes)

    def test_truncated_payload_compression_and_tail(self):
        data = self.texture()
        start = data.index(b"RVX_TEXTURE_DATA_BEGIN\n")+len(b"RVX_TEXTURE_DATA_BEGIN\n")
        for corrupted in (data[:start+5], data[:start+95]+data[start+96:], data[:-1], data+b"x",
                          data.replace(b"PREBAKE_END", b"PREBAKE_BAD"), self.texture(size=95),
                          self.texture(compression="BC3"), data.replace(b"depth=1", b"depth=2"),
                          data.replace(b"mipLevels=3", b"mipLevels=33")):
            with self.assertRaises(ValueError):
                rt.texture_layout(BytesIO(corrupted))
        for name in ("RGB8", "RG8", "RGBA16F", "unknown"):
            with self.assertRaises(rt.UnsupportedTextureFormat):
                rt.texture_layout(BytesIO(self.texture(name, "", 0)))

    def test_basis_world_transform_nonzero_tie_and_parallel_cases(self):
        m = fixture()
        world = np.diag([2.,1.,.5,1.])
        self.assertEqual(rt.basis_issues(m, world, True), [])
        m.attributes["tangent"][0] = [0,0,1,1]
        self.assertIn("vertex-tangent",rt.basis_issues(m, world, True))
        self.assertEqual(rt.basis_issues(m, world, False), [])
        m.attributes["tangent"][0,0] = 1.e-28
        self.assertEqual(rt.basis_issues(m, world, True), [])
        m.attributes["normal"][0] = 0
        self.assertIn("vertex-normal",rt.basis_issues(m, world, False))
        m.attributes["normal"][:3] = [[0,0,1],[0,0,2],[0,0,-1]]
        self.assertIn("interior-normal",rt.basis_issues(m, world, False))

    def test_fp32_tangent_orientation_must_be_finite_and_nonzero(self):
        mesh = fixture()
        for scale in (1.e15, 1.e-16):
            world = np.diag([scale, scale, scale, 1.])
            self.assertTrue(np.isfinite(np.linalg.inv(world)).all())
            self.assertEqual(rt.basis_issues(mesh, world, True), ["invalid-tangent-orientation"])
            self.assertEqual(rt.basis_issues(mesh, world, False), [])
        self.assertEqual(rt.basis_issues(mesh, np.diag([-2.,1.,3.,1.]), True), [])

    def test_versions_cannot_share_report_or_output(self):
        root = rt.pages.HOME
        for label in ("vg61", "vg61b"):
            self.assertEqual(rt.version(root/(label+"-pages.json"),root/(label+"-proxy.json")),label)
        with self.assertRaises(ValueError):
            rt.version(root/"vg61b-pages.json",root/"vg61-proxy.json")
        with self.assertRaises(ValueError):
            rt.version(root/"vg61c-pages.json")
        bad = dict(schema="RVX.RealScenePages.v1",passed=True,evidenceComplete=True,errors=[],
                   offlineOnly=True,visualApproval=False,performanceQualification=False,
                   root="build/RVXBatch01/vg61-pages-source")
        with patch.object(rt,"registered",return_value=(bad,"a"*64)) as read:
            with self.assertRaises(ValueError):
                rt.source(root/"vg61b-pages.json",{})
            read.assert_called_once_with(root/"vg61b-pages.json",{}, "vg61b-pages")

    def test_instance_coverage_and_solid_exit(self):
        self.assertTrue(all(rt.counterexamples()["coverageFlips"].values()))
        self.assertFalse(rt.solid_exit(0,1,True))
        self.assertFalse(rt.solid_exit(0,0,False))
        self.assertTrue(rt.solid_exit(0,0,True))

    def test_budgets_separate_duplicated_and_unshared_streams(self):
        m = fixture()
        cases = rt.mesh_layouts(m,[np.array([1,0])])
        self.assertEqual(cases["source32"]["renumberedPrimitives"], 0)
        budgets = rt.totals([m],[cases],[dict(mesh=0),dict(mesh=0)])
        narrow = budgets["parts16"]
        self.assertEqual(narrow["unsharedExpandedBytes"], 2*narrow["streamAndIndexBytes"])
        self.assertGreater(narrow["retainedL0PlusPrivateCopyAndMaps"], budgets["originalStreamBytes"])
        model = dict(uniqueMeshes=1, uniqueTriangles=2, budgets=budgets,
                     instances=dict(classes={"opaque-inputs-only":2}, classTriangles={"opaque-inputs-only":4},
                                    expandedTriangles=4, proxyInstances=dict.fromkeys(rt.LAYOUTS,2)))
        totals = rt.aggregate([model,model])
        self.assertEqual(totals["uniqueTriangles"],4)
        self.assertEqual(totals["instanceTriangles"],8)
        self.assertEqual(totals["rawStreamSavingsVsSource32"],24)
        model["instances"]["expandedTriangles"] = 3
        with self.assertRaises(ValueError):
            rt.aggregate([model])

    def test_page_ownership_and_corner_identity_even_with_rehashed_payload(self):
        mesh = fixture()
        def artifact(slot, corner):
            header = bytearray(rt.pages.HEADER.size)
            struct.pack_into("<I",header,24,1)
            payload = np.array([[1,3,2,4],[0,0,1,corner]],"<u4").tobytes()
            record = rt.pages.PAGE.pack(0,0,slot,0,1,5,0,2,len(header)+rt.pages.PAGE.size,
                                         len(payload),2,rt.sha256(payload).digest())
            return header+record+payload
        self.assertEqual(rt.pages_for(artifact(0,2),[mesh],rt.pages)[0][0].tolist(), [1,0])
        for bad in (artifact(1,2),artifact(0,4)):
            with self.assertRaises(ValueError):
                rt.pages_for(bad,[mesh],rt.pages)

    def test_material_payload_binds_slot_sampler_and_mapping(self):
        def string(b):
            return struct.pack("<I",len(b))+b
        prefix = bytes(68) + string(b"ABI") + string(b"id") + bytes(18) + string(b"family") + bytes(159)
        metadata = struct.pack("<32s4B5f4B", b"a"*32, 0,1,0,1, .5,1,2,3,4, 0,1,2,3)
        data = prefix + struct.pack("<IB",1,0) + string(b"tex") + metadata + bytes(32)
        result = rt.bindings(data,1)[0]
        self.assertEqual((result["uv"],result["transform"],result["sampler"]), (1,[.5,1,2,3,4],[0,1,2,3]))
        with self.assertRaises(ValueError):
            rt.bindings(data,2)
        with self.assertRaises(ValueError):
            rt.bindings(data[:-1],1)

    def test_report_requires_real_ledger_receipt(self):
        path = rt.pages.HOME/"vg61-pages.json"
        with self.assertRaises(ValueError):
            rt.source(path, dict(verification=[], evidence=[]))
        bad = dict(schema="RVX.RealScenePages.v1",passed=False)
        with patch.object(rt,"registered",return_value=(bad,"a"*64)):
            with self.assertRaises(ValueError):
                rt.source(path,{})
        for p in ("../x", "build/../x", "C:/x", "x\\y"):
            with self.assertRaises(ValueError):
                rt.pinned(p, "a"*64)


if __name__ == "__main__":
    unittest.main()
